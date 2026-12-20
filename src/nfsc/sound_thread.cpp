// EAXSound::Update (0x521fe0) on a guest thread of its own, beside the game thread (docs/OVERLAP-PLAN.md, "The sound
// update").
//
// In a race frame the update costs the game thread 4-15 ms, 2-11 ms of it waiting for EA's sound lock, which the EA
// audio thread holds ~6.5 ms of each 10.67 ms mixing tick (runs sndlock_off, 2026-12-13). Core 1 has 29-51 ms free per
// frame (core_probe). Setting sound_thread (default off; runs sp_* 2026-12-15, AI race, 5 rounds: next_flush with sound_priority=64 24.6 vs 24.3 fps, noise) moves MainLoop's update (the call at 0x6b7b65, right after the
// frame's second event flush) to a worker on core sound_core (default 1), without the execution lock; the game thread
// waits for it at a later point of the frame (the barrier):
//   inorder        at once (tests the thread, the unlocked calls and the hand-overs; no overlap)
//   display        before the display call 0x699230
//   after_display  after the display call
//   next_flush     at the next event flush 0x5612c0 (the next frame's sim)
// The game thread also waits before any other update call and before the functions in SOUND_SITES below (chunk,
// section and stream unloads, loading callbacks, effect and vehicle render connection lifetimes; the list the other
// Carbon Vita port uses for its parallel audio update, refs/NFSCVITA_ndr/src/nfsc/overlap.cpp: ideas only, GPL-3, no
// code taken). When the worker itself calls one of them, the call is handed to the game thread, which runs it at its
// barrier. The game's small-block allocators (FastMem, slot pools, bMalloc / bFree) have no locks of their own: with
// the setting on, every thread runs them under one host lock.
//
// Only race frames start the worker (GameFlowState 6) and only on the update's plain path: sound on, no skipped or
// pending frame, no in-game reinit, countdown revs or speech flag 0x20 (they call other code before the bank loader),
// no joylog. EAXAemsManager::Update 0x521860 (the bank loader: file reads, allocations) runs on the game thread before
// the worker starts; the worker skips its call.
// The worker's thread block carries the game thread's guest thread id (code that checks for the main thread sees it;
// critical sections are host mutexes and do not care), a copy of its TLS slots and last error.

#include <algorithm>
#include <lib/memmap.h>
#include <lib/scheduler.h>
#include <lib/teb.h>
#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/perf.h>
#include <platform/sync.h>
#include <platform/time.h>
#include <recomp.h>
#include <x86.h>

#include <psp2/kernel/threadmgr.h>

#include <atomic>
#include <cstdio>
#include <cstring>

// Barrier sites: the game thread waits for a running update; the worker hands them to the game thread. (006ad8f0 is
// one too, written out in load_slice.cpp.)
// 007e55e0 (overlap audit 2026-12-17): the render object 007e6410 builds when a car appears; 007bee10 links it into
// the list 00b4cf20 that the display call walks (00746230).
#define SOUND_SITES(X) \
    X(55bf70) X(7e3580) X(7e4700) X(7da310) X(7e3b40) X(7e3be0) X(7bf630) X(55bb60) X(45d830) X(79f150) \
    X(759510) X(750e30) X(7a2a20) X(699d20) X(6a8ad0) X(7a2ed0) X(6b7be0) X(7d9320) X(7a7060)
// Slot pool changes (flush, cleanup, delete): as the sites, then under the allocator lock.
#define SOUND_POOL_CHANGES(X) X(46f470) X(4770c0) X(477210) X(4778b0)
// Allocator bodies: under the allocator lock.
#define SOUND_ALLOCATORS(X) \
    X(60ba70) X(609e80) X(60a020) X(60a150) X(60d520) X(46f400) X(46f420) X(477740) X(4777a0) X(477540) X(4775b0) \
    X(477860) X(477b80) X(477c10) X(476d70) X(476b20) X(477230)

namespace nfsc
{

void sub_521fe0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_521860_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7e55e0_guest(win32::WinApplication* app, x86::CPU& cpu);
#define SOUND_DECLARE(a) void sub_##a##_guest(win32::WinApplication* app, x86::CPU& cpu);
SOUND_SITES(SOUND_DECLARE)
SOUND_POOL_CHANGES(SOUND_DECLARE)
SOUND_ALLOCATORS(SOUND_DECLARE)
#undef SOUND_DECLARE
void sub_732840_guest(win32::WinApplication* app, x86::CPU& cpu);
void flushFence();     // flush_offload.cpp
namespace loadslice
{
void finish(win32::WinApplication* app, x86::CPU& cpu);
}

namespace display
{
void siteBarrier(win32::WinApplication* app, x86::CPU& cpu, x86::reg32 site);
bool auditOn();
void auditCount(int which, uint32_t us);
}

namespace native
{
#define SOUND_DECLARE(a) void sub_##a(win32::WinApplication* app, x86::CPU& cpu);
SOUND_SITES(SOUND_DECLARE)
SOUND_POOL_CHANGES(SOUND_DECLARE)
#undef SOUND_DECLARE
void sub_732840(win32::WinApplication* app, x86::CPU& cpu);
void sub_7e55e0(win32::WinApplication* app, x86::CPU& cpu);
}

namespace sound
{

namespace
{

using x86::reg32;

enum Stage { StageOff, StageInOrder, StageDisplay, StageAfterDisplay, StageNextFlush, StageCount };
const char* const StageNames[StageCount] = { "off", "inorder", "display", "after_display", "next_flush" };

// EAXSound::Update's state (its early outs, 0x521fe0..0x522259) and the game's.
const reg32 SoundEnabled = 0x00a631b8, MinDelta = 0x009c248c, SkipFrames = 0x00a8ba2c, SkipOnce = 0x00a8ba28;
const reg32 Pending = 0x00a8ba94, InGameReinit = 0x00a8ba74, CountdownRevs = 0x00a8ba75, SpeechFlags = 0x00a8bae4;
const reg32 GameFlowState = 0x00a99bbc, JoylogReplaying = 0x00a99660, JoylogCapturing = 0x00a99664;
const reg32 AemsManager = 0x00a8c148;          // EAXAemsManager, ecx of 0x521860
const reg32 MainLoopReturn = 0x006b7b6a;

const uint32_t GuestStackBytes = 512 * 1024;
const uint32_t HostStackBytes = 512 * 1024;

inline uint32_t readFpscr()
{
    uint32_t v;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(v));
    return v;
}

inline void writeFpscr(uint32_t v)
{
    __asm__ volatile("vmsr fpscr, %0" : : "r"(v) : "memory");
}

int currentHostPriority()
{
    SceKernelThreadInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if (sceKernelGetThreadInfo(sceKernelGetThreadId(), &info) < 0)
        return pf::Thread::PriorityNormal;
    return info.currentPriority;
}

struct Worker
{
    win32::WinApplication* app = nullptr;
    win32::MemMap* block = nullptr;
    win32::MemMap* stack = nullptr;
    pf::Thread* thread = nullptr;
    pf::Semaphore* go = nullptr;        // game -> worker: run an update
    pf::Semaphore* toGame = nullptr;    // worker -> game: done, or a hand-over request
    pf::Semaphore* handBack = nullptr;  // game -> worker: the handed-over call ran
    x86::CPU cpu;
    uint32_t fpscr = 0;
    std::atomic<uint32_t> runUs{0}, runs{0}, sndWaits{0}, sndWaitUs{0};

    reg32 blockAt() const { return block->getBlockStart(); }
    reg32 stackTop() const { return stack->getBlockStart() + stack->getBlockSize(); }
};

Stage s_stage = StageOff;
int s_core = 1;
bool s_configured = false;
Worker* s_worker = nullptr;
reg32 s_workerBlock = 0;                // 0 until the worker exists
reg32 s_gameBlock = 0;
std::atomic<bool> s_running{false};
std::atomic<win32::MethodPtr> s_request{nullptr};
x86::CPU* s_requestCpu = nullptr;
bool s_skipLoader = false;              // the worker's next 0x521860 call returns at once
bool s_serving = false;                 // game thread: runs a handed-over call
reg32 s_flushReturnEsp = 0;             // game thread: esp after the last event flush returned
pf::LwMutex* s_allocLock = nullptr;     // recursive
// The allocator lock's holder (thread block) and depth, written by the holder only: a holder neither waits at a
// barrier nor hands a call over (the other thread may need the lock: NewSlotPool flushes the pool it made).
reg32 s_allocOwner = 0;
int s_allocDepth = 0;

bool holdsAlloc(const x86::CPU& cpu)
{
    return s_allocOwner == cpu.efs;
}

// Statistics (game thread), one line per 10 s.
struct SiteStat { reg32 address; uint32_t waits, waitUs; };
const int StateCount = 11;
const char* const StateNames[StateCount] = { "flow", "sound", "dt", "skip", "skiponce", "pending", "reinit", "revs",
                                             "speech", "replay", "capture" };
struct Stats
{
    uint32_t starts = 0, inline_ = 0, notMainLoop = 0, stateNo = 0, handOvers = 0, allocWaits = 0, allocWaitUs = 0;
    uint32_t waitUs = 0, maxWaitUs = 0;
    uint32_t stateFails[StateCount] = {};
    SiteStat sites[24] = {};
    unsigned siteCount = 0;
    uint32_t sinceUs = 0;
};
Stats s_stats;

void noteSite(reg32 site, uint32_t us)
{
    Stats& s = s_stats;
    s.waitUs += us;
    if (us > s.maxWaitUs)
        s.maxWaitUs = us;
    unsigned i = 0;
    while (i < s.siteCount && s.sites[i].address != site)
        ++i;
    if (i == s.siteCount)
    {
        if (s.siteCount == sizeof(s.sites) / sizeof(s.sites[0]))
            return;
        s.sites[s.siteCount++] = SiteStat{site, 0, 0};
    }
    ++s.sites[i].waits;
    s.sites[i].waitUs += us;
}

void statsLine(uint32_t now)
{
    Stats& s = s_stats;
    if (!s.sinceUs)
        s.sinceUs = now;
    if (now - s.sinceUs < 10000000u)
        return;
    Worker* w = s_worker;
    const uint32_t runs = w ? w->runs.exchange(0) : 0, runUs = w ? w->runUs.exchange(0) : 0;
    const uint32_t sndWaits = w ? w->sndWaits.exchange(0) : 0, sndWaitUs = w ? w->sndWaitUs.exchange(0) : 0;
    char text[900];
    int n = snprintf(text, sizeof(text),
                     "sound_thread: 10 s, %u started (%u inline: %u not MainLoop's, %u state), worker %.2f ms per update "
                     "(SND waits %u, %.1f ms), game waited %.2f ms per start (max %.1f), %u hand-overs, allocator "
                     "lock waits %u (%.1f ms); waits by site:", unsigned(s.starts), unsigned(s.inline_),
                     unsigned(s.notMainLoop), unsigned(s.stateNo), runs ? double(runUs) / 1000.0 / runs : 0.0,
                     unsigned(sndWaits), double(sndWaitUs) / 1000.0,
                     s.starts ? double(s.waitUs) / 1000.0 / s.starts : 0.0, double(s.maxWaitUs) / 1000.0,
                     unsigned(s.handOvers), unsigned(s.allocWaits), double(s.allocWaitUs) / 1000.0);
    if (s.stateNo)
        for (int i = 0; i < StateCount && n < int(sizeof(text)); ++i)
            if (s.stateFails[i])
                n += snprintf(text + n, sizeof(text) - n, " [%s %u]", StateNames[i], unsigned(s.stateFails[i]));
    for (unsigned i = 0; i < s.siteCount && n < int(sizeof(text)); ++i)
        n += snprintf(text + n, sizeof(text) - n, " %06x %u/%.1f", unsigned(s.sites[i].address),
                      unsigned(s.sites[i].waits), double(s.sites[i].waitUs) / 1000.0);
    pf::logInfo("%s", text);
    s = Stats();
    s.sinceUs = now;
}

int workerEntry(void* argument)
{
    Worker& w = *static_cast<Worker*>(argument);
    win32::WinApplication& app = *w.app;
    app.getMemory<win32::ThreadControl*>(w.blockAt() + win32::teb::HostControl) = win32::scheduler::currentControl();
    if (pf::perf::enabled())
        pf::perf::trackThread("sound");
    w.toGame->post();   // ready
    for (;;)
    {
        w.go->wait();
        std::atomic_thread_fence(std::memory_order_seq_cst);
        writeFpscr(w.fpscr);
        const uint32_t t0 = pf::ticksUsLow();
        sub_521fe0_guest(&app, w.cpu);
        s_skipLoader = false;
        w.runUs.fetch_add(pf::ticksUsLow() - t0, std::memory_order_relaxed);
        w.runs.fetch_add(1, std::memory_order_relaxed);
        w.fpscr = readFpscr();
        std::atomic_thread_fence(std::memory_order_seq_cst);
        s_running.store(false, std::memory_order_release);
        w.toGame->post();
    }
    return 0;
}

Worker* create(win32::WinApplication* app, const x86::CPU& caller)
{
    namespace teb = win32::teb;
    Worker* w = new Worker();
    w->app = app;
    w->block = new win32::MemMap(teb::Size, win32::MemMap::Low);
    w->stack = new win32::MemMap(GuestStackBytes, win32::MemMap::Low);
    const reg32 fs = w->blockAt();
    memset(&app->getMemory<x86::reg8>(fs), 0, teb::Size);
    app->getMemory<reg32>(fs + teb::ExceptionList) = 0xffffffff;
    app->getMemory<reg32>(fs + teb::StackBase) = w->stackTop();
    app->getMemory<reg32>(fs + teb::StackLimit) = w->stack->getBlockStart();
    app->getMemory<reg32>(fs + teb::Self) = fs;
    app->getMemory<reg32>(fs + teb::ProcessId) = app->getMemory<reg32>(caller.efs + teb::ProcessId);
    app->getMemory<reg32>(fs + teb::ThreadId) = app->getMemory<reg32>(caller.efs + teb::ThreadId);
    app->getMemory<win32::Mutex*>(fs + teb::HostLock) = nullptr;
    app->setUnlocked(fs, true);
    w->go = new pf::Semaphore("sound_go", 0);
    w->toGame = new pf::Semaphore("sound_to_game", 0);
    w->handBack = new pf::Semaphore("sound_hand_back", 0);
    const int mask = s_core == 0 ? pf::Thread::Cpu0 : s_core == 2 ? pf::Thread::Cpu2
                   : s_core == 3 ? pf::Thread::Cpu3 : pf::Thread::Cpu1;
    const int priority = std::min(191, std::max(64, pf::Config::getInt("sound_priority", currentHostPriority())));
    w->thread = new pf::Thread("sound_update", &workerEntry, w, priority, HostStackBytes, mask);
    w->thread->start();
    w->toGame->wait();
    s_workerBlock = fs;
    pf::logInfo("sound_thread: EAXSound::Update runs on its own thread (core %d, priority %d, thread block 0x%08x), "
                "the game thread waits at stage %s", s_core, priority, unsigned(fs), StageNames[s_stage]);
    return w;
}

// Runs a guest function from native code on the caller's thread: ecx as given, a return address slot its ret pops,
// every register kept.
void guestThiscall(win32::WinApplication* app, x86::CPU& cpu, win32::MethodPtr function, reg32 self)
{
    const x86::CPU saved = cpu;
    cpu.ecx = self;
    cpu.esp -= 4;
    rc::st32(cpu.esp, 0);
    function(app, cpu);
    const bool terminate = cpu.terminate;
    cpu = saved;
    cpu.terminate = terminate;
}

// The game thread runs a call the worker handed over: the worker's registers and stack, the game thread's block.
void serve(win32::WinApplication* app, x86::CPU& game, win32::MethodPtr function)
{
    x86::CPU& w = *s_requestCpu;
    x86::CPU c = w;
    c.efs = game.efs;
    s_serving = true;
    app->lockContext(game);
    function(app, c);
    app->unlockContext(game);
    s_serving = false;
    const reg32 efs = w.efs;
    const bool terminate = w.terminate || c.terminate;
    w = c;
    w.efs = efs;
    w.terminate = terminate;
    ++s_stats.handOvers;
    s_worker->handBack->post();
}

bool startable(win32::WinApplication* app, const x86::CPU& cpu)
{
    Stats& s = s_stats;
    // MainLoop's call: right after the second event flush returned (esp: its argument popped, the update's pushed,
    // the return address slot).
    if (cpu.esp + 4 != s_flushReturnEsp || !app->holdsContext(cpu) || app->contextDepth() != 1)
    {
        ++s.notMainLoop;
        return false;
    }
    const float delta = rc::ldf32(cpu.esp + 4);
    const bool fail[StateCount] = {
        rc::ld32(GameFlowState) != 6, !rc::ld32(SoundEnabled), !(delta >= rc::ldf32(MinDelta)),
        rc::ld32(SkipFrames) != 0, rc::ld8(SkipOnce) != 0, rc::ld32(Pending) != 0, rc::ld8(InGameReinit) != 0,
        rc::ld8(CountdownRevs) != 0, (rc::ld8(SpeechFlags) & 0x20) != 0, rc::ld32(JoylogReplaying) != 0,
        rc::ld32(JoylogCapturing) != 0 };
    bool any = false;
    for (int i = 0; i < StateCount; ++i)
        if (fail[i])
        {
            any = true;
            ++s.stateFails[i];
        }
    if (any)
    {
        ++s.stateNo;
        return false;
    }
    return true;
}

void releaseAll(win32::WinApplication* app, const x86::CPU& cpu, int& depth)
{
    depth = app->holdsContext(cpu) ? app->contextDepth() : 0;
    for (int i = 0; i < depth; ++i)
        app->unlockContext(cpu);
}

void retakeAll(win32::WinApplication* app, const x86::CPU& cpu, int depth)
{
    for (int i = 0; i < depth; ++i)
        app->lockContext(cpu);
}

// Waits for the allocator lock by thread block (display_overlap line): written with the lock held.
struct AllocWaits
{
    reg32 block[8] = {};
    uint32_t count[8] = {}, us[8] = {};
};
AllocWaits s_allocWaits;

void noteAllocWait(const x86::CPU& cpu, uint32_t us)
{
    for (int i = 0; i < 8; ++i)
        if (s_allocWaits.block[i] == cpu.efs || s_allocWaits.block[i] == 0)
        {
            s_allocWaits.block[i] = cpu.efs;
            ++s_allocWaits.count[i];
            s_allocWaits.us[i] += us;
            return;
        }
}

}

// True while the calling thread runs an allocator body (it holds the allocator lock). display_thread.cpp: such a
// caller does not wait for the display call at a site, as it does not wait at the barrier below.
bool holdsAllocLock(const x86::CPU& cpu)
{
    return holdsAlloc(cpu);
}

// Text for the display_overlap line: "block count/ms" per waiting thread since the last call.
int allocWaitText(char* text, int size)
{
    if (!s_allocLock)
        return 0;
    s_allocLock->lock();
    const AllocWaits w = s_allocWaits;
    s_allocWaits = AllocWaits();
    s_allocLock->unlock();
    int n = 0;
    for (int i = 0; i < 8 && w.block[i] && n >= 0 && n < size - 32; ++i)
        n += snprintf(text + n, size - n, " %08x %u/%.1f", unsigned(w.block[i]), unsigned(w.count[i]),
                      double(w.us[i]) / 1000.0);
    return n;
}

// The guest small-block allocators under one host lock (sound update thread, display overlap).
void enableAllocLock()
{
    if (!s_allocLock)
        s_allocLock = new pf::LwMutex("guest_alloc", true);
}

void configure()
{
    if (s_configured)
        return;
    s_configured = true;
    const char* stage = pf::Config::getString("sound_thread", "off");
    for (int i = 0; i < StageCount; ++i)
        if (strcmp(stage, StageNames[i]) == 0)
            s_stage = Stage(i);
    s_core = pf::Config::getInt("sound_core", 1);
    if (s_core < 0 || s_core > 3)
        s_core = 1;
    if (s_stage != StageOff)
        enableAllocLock();
}

bool onWorker(const x86::CPU& cpu)
{
    return s_workerBlock && cpu.efs == s_workerBlock;
}

// Game thread: waits for a running update, serving the worker's hand-overs meanwhile, with the execution lock given up.
void barrier(win32::WinApplication* app, x86::CPU& cpu, reg32 site)
{
    if (!s_running.load(std::memory_order_acquire) || cpu.efs != s_gameBlock || s_serving || holdsAlloc(cpu))
        return;
    const uint32_t t0 = pf::ticksUsLow();
    int depth;
    pf::perf::blocking(pf::perf::BlockOther);
    releaseAll(app, cpu, depth);
    uint32_t slow = 0;
    for (;;)
    {
        if (!s_worker->toGame->waitFor(2000))
        {
            if (++slow <= 3)
                pf::logInfo("sound_thread: the game thread waits %u s at 0x%06x for the update", unsigned(slow * 2),
                            unsigned(site));
            continue;
        }
        if (const win32::MethodPtr function = s_request.exchange(nullptr, std::memory_order_acquire))
        {
            serve(app, cpu, function);
            continue;
        }
        if (!s_running.load(std::memory_order_acquire))
            break;
    }
    retakeAll(app, cpu, depth);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (s_worker->cpu.terminate)
        cpu.terminate = true;
    noteSite(site, pf::ticksUsLow() - t0);
}

// Worker: runs function on the game thread (at its next barrier); false elsewhere.
bool handOver(win32::WinApplication*, x86::CPU& cpu, win32::MethodPtr function)
{
    if (!onWorker(cpu) || holdsAlloc(cpu))
        return false;
    s_requestCpu = &cpu;
    s_request.store(function, std::memory_order_release);
    s_worker->toGame->post();
    for (uint32_t slow = 1; !s_worker->handBack->waitFor(2000); ++slow)
        if (slow <= 3)
            pf::logInfo("sound_thread: the worker waits %u s for its hand-over of 0x%08x", unsigned(slow * 2),
                        unsigned(reinterpret_cast<uintptr_t>(function)));
    std::atomic_thread_fence(std::memory_order_seq_cst);
    return true;
}

// The event flush returned (census.cpp, game thread): MainLoop's update call follows it.
void flushReturned(const x86::CPU& cpu)
{
    s_flushReturnEsp = cpu.esp;
}

// Stage barriers (census.cpp): the flush's and the display call's.
void beforeFlush(win32::WinApplication* app, x86::CPU& cpu)
{
    if (s_stage != StageOff)
        barrier(app, cpu, 0x5612c0);
}

void beforeDisplay(win32::WinApplication* app, x86::CPU& cpu)
{
    if (s_stage == StageDisplay)
        barrier(app, cpu, 0x699230);
}

void afterDisplay(win32::WinApplication* app, x86::CPU& cpu)
{
    if (s_stage == StageAfterDisplay)
        barrier(app, cpu, 0x699231);
}

// sub_521fe0's override (sound_update.cpp): true when the update was started on the worker (the call is done for the
// caller: esp as after its ret 4).
bool start(win32::WinApplication* app, x86::CPU& cpu)
{
    configure();
    if (s_stage == StageOff)
        return false;
    s_gameBlock = cpu.efs;
    barrier(app, cpu, 0x521fe0);
    const bool ok = startable(app, cpu);
    s_flushReturnEsp = 0;
    if (!ok)
    {
        ++s_stats.inline_;
        statsLine(pf::ticksUsLow());
        return false;
    }
    if (!s_worker)
        s_worker = create(app, cpu);
    Worker& w = *s_worker;
    while (w.toGame->tryWait())
    {
    }
    namespace teb = win32::teb;
    // The bank loader on the game thread first; the worker skips its call.
    guestThiscall(app, cpu, &sub_521860_guest, AemsManager);
    if (cpu.terminate)
        return false;
    s_skipLoader = true;
    const reg32 fs = w.blockAt();
    memcpy(&app->getMemory<x86::reg8>(fs + teb::TlsSlots), &app->getMemory<x86::reg8>(cpu.efs + teb::TlsSlots),
           4 * teb::TlsSlotCount);
    app->getMemory<reg32>(fs + teb::LastError) = app->getMemory<reg32>(cpu.efs + teb::LastError);
    w.cpu = cpu;
    w.cpu.efs = fs;
    w.cpu.terminate = false;
    w.cpu.esp = w.stackTop() - 16;
    rc::st32(w.cpu.esp, MainLoopReturn);
    rc::st32(w.cpu.esp + 4, rc::ld32(cpu.esp + 4));
    w.fpscr = readFpscr();
    std::atomic_thread_fence(std::memory_order_seq_cst);
    s_running.store(true, std::memory_order_release);
    w.go->post();
    cpu.esp += 8;
    ++s_stats.starts;
    if (s_stage == StageInOrder)
        barrier(app, cpu, 0);
    statsLine(pf::ticksUsLow());
    return true;
}

// The worker's SND lock waits (sound_update.cpp).
void workerSndWait(uint32_t us)
{
    if (s_worker)
    {
        s_worker->sndWaits.fetch_add(1, std::memory_order_relaxed);
        s_worker->sndWaitUs.fetch_add(us, std::memory_order_relaxed);
    }
}

// Allocator bodies: under one host lock while the setting is on; a thread with the execution lock gives it up while
// it waits (the holder may need it).
struct AllocGuard
{
    win32::WinApplication* app;
    const x86::CPU& cpu;
    bool locked = false;
    AllocGuard(win32::WinApplication* a, const x86::CPU& c) : app(a), cpu(c)
    {
        if (!s_allocLock)
            return;
        locked = true;
        if (!s_allocLock->tryLock())
        {
            const uint32_t t0 = pf::ticksUsLow();
            int depth;
            releaseAll(app, cpu, depth);
            s_allocLock->lock();
            retakeAll(app, cpu, depth);
            const uint32_t waited = pf::ticksUsLow() - t0;
            noteAllocWait(cpu, waited);
            if (cpu.efs == s_gameBlock)
            {
                ++s_stats.allocWaits;
                s_stats.allocWaitUs += waited;
            }
        }
        if (s_allocDepth++ == 0)
            s_allocOwner = cpu.efs;
    }
    ~AllocGuard()
    {
        if (!locked)
            return;
        if (--s_allocDepth == 0)
            s_allocOwner = 0;
        s_allocLock->unlock();
    }
};

}

namespace native
{

// EAXAemsManager::Update (thiscall, no arguments): the worker's call was made by the game thread already.
void sub_521860(win32::WinApplication* app, x86::CPU& cpu)
{
    if (sound::s_skipLoader && sound::onWorker(cpu))
    {
        sound::s_skipLoader = false;
        cpu.esp += 4;
        return;
    }
    sub_521860_guest(app, cpu);
}

#define SOUND_SITE(a)                                                                   \
    void sub_##a(win32::WinApplication* app, x86::CPU& cpu)                             \
    {                                                                                   \
        if (sound::handOver(app, cpu, &native::sub_##a))                                \
            return;                                                                     \
        display::siteBarrier(app, cpu, 0x##a);                                          \
        sound::barrier(app, cpu, 0x##a);                                                \
        sub_##a##_guest(app, cpu);                                                      \
    }
SOUND_SITES(SOUND_SITE)
#undef SOUND_SITE

// 007e55e0 as a site only with overlap_audit (default on), timed for the display_overlap audit line.
void sub_7e55e0(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!display::auditOn())
        return sub_7e55e0_guest(app, cpu);
    if (sound::handOver(app, cpu, &native::sub_7e55e0))
        return;
    const uint32_t t0 = pf::ticksUsLow();
    display::siteBarrier(app, cpu, 0x7e55e0);
    sound::barrier(app, cpu, 0x7e55e0);
    display::auditCount(1, pf::ticksUsLow() - t0);
    sub_7e55e0_guest(app, cpu);
}

// The engine's wait for the end of rendering (empty on PC), called before chunks unload, streaming sections and
// entries are freed, car skins are rewritten and the front end's cars go: a running sound update and the queued
// asynchronous flush jobs (flush_offload.cpp) end first. The jobs run past Present (up to ~270 per 10 s in the
// user's v0.7.1 log); a race restart freed model data (0xeeeeeeee) a job then drew: crash in 0x71e540 on the
// d3d9_queue thread, 2026-12-13.
void sub_732840(win32::WinApplication* app, x86::CPU& cpu)
{
    if (sound::handOver(app, cpu, &native::sub_732840))
        return;
    display::siteBarrier(app, cpu, 0x732840);
    sound::barrier(app, cpu, 0x732840);
    flushFence();
    loadslice::finish(app, cpu);    // a parked streaming pass ends before data goes (load_slice.cpp)
    sub_732840_guest(app, cpu);
}

#define SOUND_POOL_CHANGE(a)                                                            \
    void sub_##a(win32::WinApplication* app, x86::CPU& cpu)                             \
    {                                                                                   \
        if (sound::handOver(app, cpu, &native::sub_##a))                                \
            return;                                                                     \
        display::siteBarrier(app, cpu, 0x##a);                                          \
        sound::barrier(app, cpu, 0x##a);                                                \
        sound::AllocGuard guard(app, cpu);                                              \
        sub_##a##_guest(app, cpu);                                                      \
    }
SOUND_POOL_CHANGES(SOUND_POOL_CHANGE)
#undef SOUND_POOL_CHANGE

#define SOUND_ALLOCATOR(a)                                                              \
    void sub_##a(win32::WinApplication* app, x86::CPU& cpu)                             \
    {                                                                                   \
        sound::AllocGuard guard(app, cpu);                                              \
        sub_##a##_guest(app, cpu);                                                      \
    }
SOUND_ALLOCATORS(SOUND_ALLOCATOR)
#undef SOUND_ALLOCATOR

}}
