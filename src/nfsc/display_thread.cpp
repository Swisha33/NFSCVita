// Main_DisplayFrame (0x699230) on a guest thread of its own (overlap plan step 2, docs/OVERLAP-PLAN.md).
//
// Setting display_thread=on (default off): the game thread hands each display call to a host thread on core
// display_core (default 0, the game thread's: it waits meanwhile) and waits for it, so the frame still runs in order. The display thread has a guest thread
// block and stack of its own and takes the execution lock as the game thread would (the game thread gives it up while
// it waits); its thread block carries the game thread's guest thread id, TLS slots and last error, which go back with
// the call, its CPU a copy of the game thread's registers and x87 state, and the host thread the game thread's FPSCR.
// The Direct3D queue (d3d9_native.cpp deferral) treats the two thread blocks as one owner (bridge::setDeferAlias).
// On core 2 (run disp_qr_on, 2026-12-13) the display thread shared the core with the EA audio thread at the same
// priority: a race call took 120-146 ms (21 ms of it running) instead of ~10, and the audio thread, preempted while
// holding the sound lock 0x00bc9a50, held it 5.3 s per 10 s instead of ~0.5. An overlapping display call needs a core
// with time to spare.
// On core 0 (runs disp_*_on) the handover cost 5-13 ms per call: the game thread gave the execution lock up before
// the call and took it back after it, both at the normal level, and a helper thread (core 3) waiting for it took it
// in each gap for its whole stretch (helper holds ~1 -> ~5 ms per frame, the game thread's relock 0.1-1.4 -> 3-5 ms).
// Taking the lock at the above-normal level (display thread, and the game thread taking it back through the display
// thread's control; runs disp2_qr_*) made it worse: 16.9 fps against 20.6 off, the game thread's relock 8-15 ms per
// call, other threads yielding ~75 times a second to the above-normal waiters. While the display call holds the lock
// for 15-20 ms, the timer service (sound callbacks) and the other threads queue for it; the handover gap runs their
// backlog on the game thread's critical path, where inline the game thread keeps the lock. So the in-order mode stays
// a test of the mechanism (shims, Direct3D queue, thread block state from another thread: 0 errors, pictures right)
// and stays off; the overlap (step 4) runs the display call without the execution lock while the game thread keeps
// it, so it has no such gap.
// Nothing runs beside the game thread yet: this tests the handover, the shims on another thread and the Direct3D
// queue from there. Step 4 starts the call early and lets the game thread go on.
//
// Design reference (ideas only, GPL-3, no code taken): refs/NFSCVITA_ndr/src/nfsc/display.cpp.

#include <lib/memmap.h>
#include <lib/scheduler.h>
#include <lib/teb.h>
#include <lib/thread.h>
#include <lib/winapp.h>
#include <winapi/d3d9_native.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/perf.h>
#include <platform/timeline.h>
#include <platform/sampler.h>
#include <platform/sync.h>
#include <platform/time.h>
#include <recomp.h>
#include <x86.h>

#include <psp2/kernel/threadmgr.h>

#include <atomic>
#include <cstring>
#include <string>

namespace win32 { extern x86::reg32 g_d3dGateAddress; }

namespace nfsc
{

void sub_699230_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_725b40_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace frameparts
{
bool isGame(const x86::CPU& cpu);
int depth();
}

void botAfterDisplay(win32::WinApplication* app, x86::CPU& cpu);     // main.cpp

namespace sound
{
void enableAllocLock();     // sound_thread.cpp
int allocWaitText(char* text, int size);
bool holdsAllocLock(const x86::CPU& cpu);
}

namespace display
{

namespace
{

using x86::reg32;

const uint32_t GuestStackBytes = 1024 * 1024;
const uint32_t HostStackBytes = 1024 * 1024;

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
        return pf::Thread::PriorityHigh;
    return info.currentPriority;
}

struct DisplayThread
{
    win32::WinApplication* app = nullptr;
    win32::MemMap* block = nullptr;
    win32::MemMap* stack = nullptr;
    pf::Thread* thread = nullptr;
    pf::Semaphore* go = nullptr;
    pf::Semaphore* done = nullptr;
    x86::CPU cpu;
    uint32_t fpscr = 0;                 // in: the game thread's; out: the display thread's at the call's end
    bool unlocked = false;              // overlap: the thread runs without the execution lock
    int hostThread = 0;
    uint32_t postUs = 0;                        // game thread: when it posted go
    std::atomic<uint32_t> runUs{0}, wakeUs{0}, lockUs{0};
    // Statistics for the 10 s line (game thread).
    uint32_t calls = 0, waitUs = 0, sinceUs = 0, inline_ = 0, relockUs = 0;

    reg32 blockAt() const { return block->getBlockStart(); }
    reg32 stackTop() const { return stack->getBlockStart() + stack->getBlockSize(); }
};

DisplayThread* s_display = nullptr;
bool s_on = false;
bool s_overlapOn = false;   // display_thread=overlap (configure)
bool s_auditOn = true;      // overlap_audit: the 2026-12-17 audit's lock (007a0590) and barrier site (007e55e0)
std::atomic<uint32_t> s_auditN[2];      // calls: 007a0590, 007e55e0 (game thread + display thread)
std::atomic<uint32_t> s_auditUs[2];     // time in their lock / barriers
int s_core = 0;

int displayEntry(void* argument)
{
    DisplayThread& d = *static_cast<DisplayThread*>(argument);
    win32::WinApplication& app = *d.app;
    d.hostThread = pf::Thread::currentId();
    // The scheduler's control of this host thread: lockContext reads its level and parks it while suspended.
    app.getMemory<win32::ThreadControl*>(d.blockAt() + win32::teb::HostControl) = win32::scheduler::currentControl();
    if (pf::perf::enabled())
        pf::perf::trackThread("display");
    // sampler=on, sampler_thread=display: profile this thread instead of the game thread.
    if (pf::Config::getBool("sampler", false) && std::string(pf::Config::getString("sampler_thread", "game")) == "display")
        pf::sampler::retarget(sceKernelGetThreadId());
    d.done->post();     // ready
    for (;;)
    {
        d.go->wait();
        std::atomic_thread_fence(std::memory_order_seq_cst);
        writeFpscr(d.fpscr);
        const uint32_t t0 = pf::ticksUsLow();
        d.wakeUs.fetch_add(t0 - d.postUs, std::memory_order_relaxed);
        if (!d.unlocked)
            app.lockContext(d.cpu);
        d.lockUs.fetch_add(pf::ticksUsLow() - t0, std::memory_order_relaxed);
        sub_699230_guest(&app, d.cpu);
        if (!d.unlocked)
            app.unlockContext(d.cpu);
        const uint32_t t1 = pf::ticksUsLow();
        d.runUs.fetch_add(t1 - t0, std::memory_order_relaxed);
        pf::timeline::span(pf::timeline::KindDisplayCall, t0, t1);
        d.fpscr = readFpscr();
        std::atomic_thread_fence(std::memory_order_seq_cst);
        d.done->post();
    }
    return 0;
}

// Game thread, first call: the thread block (the game thread's process and thread ids, the execution lock), the guest
// stack and the host thread.
DisplayThread* create(win32::WinApplication* app, const x86::CPU& caller)
{
    namespace teb = win32::teb;
    DisplayThread* d = new DisplayThread();
    d->app = app;
    d->block = new win32::MemMap(teb::Size, win32::MemMap::Low);
    d->stack = new win32::MemMap(GuestStackBytes, win32::MemMap::Low);
    const reg32 fs = d->blockAt();
    memset(&app->getMemory<x86::reg8>(fs), 0, teb::Size);
    app->getMemory<reg32>(fs + teb::ExceptionList) = 0xffffffff;
    app->getMemory<reg32>(fs + teb::StackBase) = d->stackTop();
    app->getMemory<reg32>(fs + teb::StackLimit) = d->stack->getBlockStart();
    app->getMemory<reg32>(fs + teb::Self) = fs;
    app->getMemory<reg32>(fs + teb::ProcessId) = app->getMemory<reg32>(caller.efs + teb::ProcessId);
    // The game thread's guest id: code that checks for the main thread (and critical section owners) sees it.
    app->getMemory<reg32>(fs + teb::ThreadId) = app->getMemory<reg32>(caller.efs + teb::ThreadId);
    app->getMemory<win32::Mutex*>(fs + teb::HostLock) = app->getMemory<win32::Mutex*>(caller.efs + teb::HostLock);
    if (s_overlapOn)
    {
        // Overlap: no execution lock; calls to runtime code go through lockedCall.
        app->getMemory<win32::Mutex*>(fs + teb::HostLock) = nullptr;
        app->setUnlocked(fs, true);
        d->unlocked = true;
    }
    d->go = new pf::Semaphore("display_go", 0);
    d->done = new pf::Semaphore("display_done", 0);
    const int mask = s_core == 0 ? pf::Thread::Cpu0 : s_core == 1 ? pf::Thread::Cpu1
                   : s_core == 3 ? pf::Thread::Cpu3 : pf::Thread::Cpu2;
    const int priority = s_overlapOn ? pf::Config::getInt("display_priority", 96) : currentHostPriority();
    d->thread = new pf::Thread("display", &displayEntry, d, priority, HostStackBytes, mask);
    d->thread->start();
    d->done->wait();
    win32::d3d9::bridge::setDeferAlias(caller.efs, pf::Thread::currentId(), fs, d->hostThread);
    pf::logInfo("display_thread: Main_DisplayFrame 0x699230 runs on its own thread (core %d, priority %d, thread block "
                "0x%08x, stack top 0x%08x); the game thread waits for it", s_core, priority, unsigned(fs),
                unsigned(d->stackTop()));
    return d;
}

void statsLine(DisplayThread& d, uint32_t now)
{
    if (!d.sinceUs)
        d.sinceUs = now;
    if (now - d.sinceUs < 10000000u)
        return;
    const uint32_t run = d.runUs.exchange(0, std::memory_order_relaxed);
    const uint32_t wake = d.wakeUs.exchange(0, std::memory_order_relaxed);
    const uint32_t lock = d.lockUs.exchange(0, std::memory_order_relaxed);
    const double n = d.calls ? double(d.calls) : 1.0;
    pf::logInfo("display_thread: %u calls in 10 s (%u inline), %.2f ms per call on the display thread (lock %.3f), "
                "%.3f ms handover per call (wake %.3f, game relock %.3f)", unsigned(d.calls), unsigned(d.inline_),
                double(run) / 1000.0 / n, double(lock) / 1000.0 / n, (double(d.waitUs) - double(run)) / 1000.0 / n,
                double(wake) / 1000.0 / n, double(d.relockUs) / 1000.0 / n);
    d.calls = d.waitUs = d.inline_ = d.relockUs = 0;
    d.sinceUs = now;
}

}

void barrier(win32::WinApplication* app, x86::CPU& cpu, reg32 site);

// ---- Overlap (display_thread=overlap; docs/OVERLAP-PLAN.md step 4) ----
//
// In a race frame the display call starts on the display thread right after MainLoop's FEManager::Update 0x5bb510
// (overlap_start=fe, default) or after EAXSound::Update 0x521fe0 (overlap_start=sound; the sound update writes view
// globals 0xb1d560.. that the display call reads, census "Rw-then-Dr", 32-byte granules), and runs beside the second
// event flush, the sound update, the loading service and the frame's end until the barrier. The display thread has
// no execution lock: its calls to runtime code go through WinApplication::lockedCall (lock-free functions as for the
// EA audio thread, Direct3D methods through the gate below without the lock, the rest with the lock). MainLoop's
// display call at 0x6b7ba9 then returns at once.
// The game thread waits for the call (the barrier) before MainLoop's frame end 0x726310 (0x726090 releases
// Direct3D objects, Present), before any Direct3D method of its own (the gate), at the sound sites (chunk loads and
// unloads, section and stream unloads, loading callbacks: sound_thread.cpp SOUND_SITES, 0x732840 and the slot pool
// changes), at loading callbacks (0x6b68d0) and before a display call it runs itself. MainLoop's deferred Direct3D
// release pass 0x725b40 (called beside the running call) runs at the barrier instead. The guest small-block
// allocators run under one host lock (sound_thread.cpp AllocGuard) while the setting is on.
// Design reference (ideas only, GPL-3, no code taken): refs/NFSCVITA_ndr/src/nfsc/display.cpp, overlap.cpp.

namespace
{

const reg32 GameFlowState = 0x00a99bbc;     // 6 while racing
const reg32 SkipDisplay = 0x00a995d4;       // MainLoop skips the frame's display call when set

bool& s_overlap = s_overlapOn;
int s_start = 0;                            // 0: after 0x5bb510, 1: after 0x521fe0
reg32 s_gameBlock = 0;
std::atomic<bool> s_running{false};
bool s_started = false;                     // game thread: this frame's display call was started early
bool s_releaseDeferred = false;             // game thread: MainLoop's 0x725b40 call waits for the barrier
uint32_t s_startUs = 0;

struct OverlapStats
{
    uint32_t starts = 0, notStarted = 0, barriers = 0, barrierUs = 0, maxUs = 0, ready = 0, d3d = 0, runUs = 0;
    uint32_t windowUs = 0, sinceUs = 0;
    reg32 sites[16] = {};
    uint32_t siteUs[16] = {}, siteN[16] = {};
    unsigned siteCount = 0;
    reg32 d3dCalls[8] = {};
    uint32_t d3dCallN[8] = {};
};
OverlapStats s_ov;

void noteBarrierSite(reg32 site, uint32_t us)
{
    unsigned i = 0;
    while (i < s_ov.siteCount && s_ov.sites[i] != site)
        ++i;
    if (i == s_ov.siteCount)
    {
        if (s_ov.siteCount == 16)
            return;
        s_ov.sites[s_ov.siteCount++] = site;
    }
    ++s_ov.siteN[i];
    s_ov.siteUs[i] += us;
}

void overlapLine(win32::WinApplication* s_app, uint32_t now)
{
    if (!s_ov.sinceUs)
        s_ov.sinceUs = now;
    if (now - s_ov.sinceUs < 10000000u)
        return;
    const double n = s_ov.starts ? double(s_ov.starts) : 1.0;
    char text[900];
    int c = snprintf(text, sizeof(text),
                     "display_overlap: 10 s, %u calls overlapped (%u not), display thread %.2f ms per call, window "
                     "%.2f ms, game waited %.2f ms per call (max %.1f, %u already done, %u for Direct3D); waits by "
                     "site:", unsigned(s_ov.starts), unsigned(s_ov.notStarted), double(s_ov.runUs) / 1000.0 / n,
                     double(s_ov.windowUs) / 1000.0 / n, double(s_ov.barrierUs) / 1000.0 / n,
                     double(s_ov.maxUs) / 1000.0, unsigned(s_ov.ready), unsigned(s_ov.d3d));
    for (unsigned i = 0; i < s_ov.siteCount && c > 0 && c < int(sizeof(text)) - 32; ++i)
        c += snprintf(text + c, sizeof(text) - c, " %06x %u/%.1f", unsigned(s_ov.sites[i]), unsigned(s_ov.siteN[i]),
                      double(s_ov.siteUs[i]) / 1000.0);
    if (c > 0 && c < int(sizeof(text)) - 64)
    {
        c += snprintf(text + c, sizeof(text) - c, "; allocator lock waits (block count/ms):");
        if (c > 0 && c < int(sizeof(text)))
            c += sound::allocWaitText(text + c, int(sizeof(text)) - c);
    }
    pf::logInfo("%s", text);
    pf::logInfo("display_overlap: audit %s, 007a0590 %u calls %.1f ms, 007e55e0 %u calls %.1f ms waited",
                s_auditOn ? "on" : "off", unsigned(s_auditN[0].exchange(0)), double(s_auditUs[0].exchange(0)) / 1000.0,
                unsigned(s_auditN[1].exchange(0)), double(s_auditUs[1].exchange(0)) / 1000.0);
    if (s_ov.d3dCalls[0])
    {
        c = snprintf(text, sizeof(text), "display_overlap: Direct3D calls that ended the window:");
        for (unsigned i = 0; i < 8 && s_ov.d3dCalls[i] && c > 0 && c < int(sizeof(text)) - 64; ++i)
        {
            const char* name = s_app ? s_app->getMethodName(s_ov.d3dCalls[i]) : nullptr;
            c += snprintf(text + c, sizeof(text) - c, " %s %u", name ? name : "?", unsigned(s_ov.d3dCallN[i]));
        }
        pf::logInfo("%s", text);
    }
    s_ov = OverlapStats();
    s_ov.sinceUs = now;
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

// Runs a guest function without arguments from native code on the caller's thread, registers kept.
void guestCall(win32::WinApplication* app, x86::CPU& cpu, win32::MethodPtr function)
{
    const x86::CPU saved = cpu;
    cpu.esp -= 4;
    rc::st32(cpu.esp, 0);
    function(app, cpu);
    const bool terminate = cpu.terminate;
    cpu = saved;
    cpu.terminate = terminate;
}

bool onDisplayThread(const x86::CPU& cpu)
{
    return s_display && cpu.efs == s_display->blockAt();
}

// lockedCall's gate for Direct3D methods (winapp.cpp): the display thread calls them without the execution lock
// (nothing else calls Direct3D while it runs: the game thread waits for the barrier first); true when done.
bool d3dGate(win32::WinApplication* app, x86::CPU& cpu, win32::MethodPtr method)
{
    if (onDisplayThread(cpu) && s_display->unlocked)
    {
        method(app, cpu);
        return true;
    }
    if (s_running.load(std::memory_order_acquire) && cpu.efs == s_gameBlock)
    {
        ++s_ov.d3d;
        const reg32 target = win32::g_d3dGateAddress;
        for (unsigned i = 0; i < 8; ++i)
            if (s_ov.d3dCalls[i] == target || !s_ov.d3dCalls[i])
            {
                s_ov.d3dCalls[i] = target;
                ++s_ov.d3dCallN[i];
                break;
            }
        barrier(app, cpu, 0xd3d);
    }
    return false;
}

}

// Present hooks (main.cpp): true on the display thread of the overlap, where the test bot's guest calls must not run
// (they go to the game thread's frame end instead, botAfterDisplay).
bool presentOnDisplayThread(const x86::CPU& cpu)
{
    return s_overlapOn && onDisplayThread(cpu);
}

void barrier(win32::WinApplication* app, x86::CPU& cpu, reg32 site)
{
    if (!s_running.load(std::memory_order_acquire) || cpu.efs != s_gameBlock)
        return;
    DisplayThread& d = *s_display;
    const uint32_t t0 = pf::ticksUsLow();
    s_ov.windowUs += t0 - s_startUs;
    if (d.done->tryWait())
        ++s_ov.ready;
    else
    {
        int depth;
        pf::perf::blocking(pf::perf::BlockOther);
        releaseAll(app, cpu, depth);
        for (uint32_t slow = 1; !d.done->waitFor(2000); ++slow)
            if (slow <= 3)
                pf::logInfo("display_overlap: the game thread waits %u s at 0x%06x for the display call",
                            unsigned(slow * 2), unsigned(site));
        retakeAll(app, cpu, depth);
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    s_running.store(false, std::memory_order_release);
    app->setUnlocked(cpu.efs, false);
    if (d.cpu.terminate)
        cpu.terminate = true;
    const uint32_t us = pf::ticksUsLow() - t0;
    pf::timeline::span(pf::timeline::KindBarrier, t0, t0 + us, site);
    ++s_ov.barriers;
    s_ov.barrierUs += us;
    if (us > s_ov.maxUs)
        s_ov.maxUs = us;
    s_ov.runUs += d.runUs.exchange(0, std::memory_order_relaxed);
    noteBarrierSite(site, us);
    if (s_releaseDeferred)
    {
        s_releaseDeferred = false;
        guestCall(app, cpu, &sub_725b40_guest);
    }
}

// Game thread, after a call MainLoop made (frame_parts.cpp natives; depth 0): starts the frame's display call.
void afterMainLoopCall(win32::WinApplication* app, x86::CPU& cpu, reg32 address)
{
    if (!s_overlap || address != (s_start == 0 ? 0x5bb510u : 0x521fe0u))
        return;
    if (s_started || s_running.load(std::memory_order_acquire) || !frameparts::isGame(cpu) || frameparts::depth() != 0)
        return;
    if (rc::ld32(GameFlowState) != 6 || rc::ld8(SkipDisplay) != 0 || !app->holdsContext(cpu)
        || app->contextDepth() != 1 || cpu.terminate)
    {
        ++s_ov.notStarted;
        return;
    }
    namespace teb = win32::teb;
    if (!s_display)
    {
        s_display = create(app, cpu);
        app->setD3dGate(&d3dGate);
    }
    DisplayThread& d = *s_display;
    while (d.done->tryWait())
    {
    }
    const reg32 fs = d.blockAt();
    memcpy(&app->getMemory<x86::reg8>(fs + teb::TlsSlots), &app->getMemory<x86::reg8>(cpu.efs + teb::TlsSlots),
           4 * teb::TlsSlotCount);
    app->getMemory<reg32>(fs + teb::LastError) = app->getMemory<reg32>(cpu.efs + teb::LastError);
    app->getMemory<reg32>(fs + teb::ExceptionList) = 0xffffffff;
    d.cpu = cpu;
    d.cpu.efs = fs;
    d.cpu.terminate = false;
    d.cpu.esp = d.stackTop() - 16;
    rc::st32(d.cpu.esp, 0x006b7bae);    // MainLoop's return address from its display call
    d.fpscr = readFpscr();
    s_gameBlock = cpu.efs;
    // The game thread's calls to runtime code go through lockedCall's gate while the call runs.
    app->setUnlocked(cpu.efs, true);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    s_running.store(true, std::memory_order_release);
    s_started = true;
    s_startUs = d.postUs = pf::ticksUsLow();
    d.go->post();
    ++s_ov.starts;
}

// Game thread, before a call MainLoop makes: true when the call is skipped (done for the caller).
bool beforeMainLoopCall(win32::WinApplication* app, x86::CPU& cpu, reg32 address)
{
    if (!s_overlap || cpu.efs != s_gameBlock || frameparts::depth() != 0)
        return false;
    switch (address)
    {
    case 0x725b40:
        if (!s_running.load(std::memory_order_acquire))
            return false;
        s_releaseDeferred = true;
        cpu.esp += 4;
        return true;
    case 0x726310:
        barrier(app, cpu, 0x726310);
        s_started = false;
        overlapLine(app, pf::ticksUsLow());
        botAfterDisplay(app, cpu);
        return false;
    case 0x5bb510:
        // A started call whose frame did not reach its end (another flow): wait for it.
        if (s_started)
        {
            barrier(app, cpu, 0x5bb510);
            s_started = false;
        }
        return false;
    default:
        return false;
    }
}

// The sound sites and loading callbacks (sound_thread.cpp, load_trace.cpp): the game thread waits for a running call.
void siteBarrier(win32::WinApplication* app, x86::CPU& cpu, reg32 site)
{
    if (!s_overlap)
        return;
    if (onDisplayThread(cpu))
    {
        static int s_logged = 0;
        if (s_logged < 20)
        {
            ++s_logged;
            pf::logInfo("display_overlap: the display thread calls site 0x%06x", unsigned(site));
        }
        return;
    }
    // A caller inside an allocator body holds the allocator lock (0x477540 NewSlotPool flushes the pool it made
    // through the site 0x46f470): waiting for the display call here would hang both threads as soon as that call
    // allocates. Such a caller goes on, as at sound::barrier (the pool it flushes is the one it just made).
    if (sound::holdsAllocLock(cpu))
    {
        if (s_running.load(std::memory_order_acquire) && cpu.efs == s_gameBlock)
        {
            static uint32_t s_passed = 0;
            if (s_passed++ < 5 || s_passed % 500 == 0)
                pf::logInfo("display_overlap: site 0x%06x reached inside an allocator while the display call runs: "
                            "not waited for (%u times)", unsigned(site), unsigned(s_passed));
        }
        return;
    }
    barrier(app, cpu, site);
}

bool auditOn()
{
    return s_overlap && s_auditOn;
}

void auditCount(int which, uint32_t us)
{
    s_auditN[which].fetch_add(1, std::memory_order_relaxed);
    s_auditUs[which].fetch_add(us, std::memory_order_relaxed);
}

void configure()
{
    // Default overlap: 27.0 vs 26.4 fps (runs ab_*_pgoov 2026-12-16); with the track region lock (below) 23.9 vs 22.5
    // in Quick Races (qov / qoff) and 0 hangs in 6 boot races with 7 opponents (fzl_*), before it 3 of 6.
    const std::string mode = pf::Config::getString("display_thread", "overlap");
    s_on = mode == "on";
    s_overlapOn = mode == "overlap";
    s_auditOn = pf::Config::getBool("overlap_audit", true);
    s_core = pf::Config::getInt("display_core", s_overlapOn ? 1 : 0);
    if (s_core < 0 || s_core > 3)
        s_core = 0;
    s_start = std::string(pf::Config::getString("overlap_start", "fe")) == "sound" ? 1 : 0;
    if (s_overlapOn)
    {
        sound::enableAllocLock();
        pf::logInfo("display_overlap: race frames' display calls start after %s on core %d",
                    s_start == 0 ? "FEManager::Update 0x5bb510" : "EAXSound::Update 0x521fe0", s_core);
    }
}

// Game thread: runs the display call on the display thread and waits for it; false when it has to run here (setting
// off, the execution lock not held exactly once).
bool call(win32::WinApplication* app, x86::CPU& cpu)
{
    if (s_overlapOn)
    {
        if (s_started && cpu.efs == s_gameBlock)
        {
            // Started early (afterMainLoopCall), running or done: done for the caller (its ret).
            s_started = false;
            cpu.esp += 4;
            return true;
        }
        barrier(app, cpu, 0x699230);
        return false;
    }
    if (!s_on)
        return false;
    namespace teb = win32::teb;
    if (!app->holdsContext(cpu) || app->contextDepth() != 1)
    {
        if (s_display)
            ++s_display->inline_;
        return false;
    }
    if (!s_display)
        s_display = create(app, cpu);
    DisplayThread& d = *s_display;
    const reg32 fs = d.blockAt();
    const uint32_t t0 = pf::ticksUsLow();
    // The caller's state: TLS slots, last error, registers (its return address above an empty stack, as after its
    // call instruction), x87 state and FPSCR.
    memcpy(&app->getMemory<x86::reg8>(fs + teb::TlsSlots), &app->getMemory<x86::reg8>(cpu.efs + teb::TlsSlots),
           4 * teb::TlsSlotCount);
    app->getMemory<reg32>(fs + teb::LastError) = app->getMemory<reg32>(cpu.efs + teb::LastError);
    app->getMemory<reg32>(fs + teb::ExceptionList) = 0xffffffff;
    d.cpu = cpu;
    d.cpu.efs = fs;
    d.cpu.terminate = false;
    d.cpu.esp = d.stackTop() - 16;
    app->getMemory<reg32>(d.cpu.esp) = app->getMemory<reg32>(cpu.esp);
    d.fpscr = readFpscr();
    std::atomic_thread_fence(std::memory_order_seq_cst);
    pf::perf::blocking(pf::perf::BlockOther);
    app->unlockContext(cpu);
    d.postUs = pf::ticksUsLow();
    d.go->post();
    d.done->wait();
    const uint32_t r0 = pf::ticksUsLow();
    app->lockContext(cpu);
    d.relockUs += pf::ticksUsLow() - r0;
    std::atomic_thread_fence(std::memory_order_seq_cst);
    memcpy(&app->getMemory<x86::reg8>(cpu.efs + teb::TlsSlots), &app->getMemory<x86::reg8>(fs + teb::TlsSlots),
           4 * teb::TlsSlotCount);
    app->getMemory<reg32>(cpu.efs + teb::LastError) = app->getMemory<reg32>(fs + teb::LastError);
    const reg32 esp = cpu.esp, efs = cpu.efs;
    const bool terminate = cpu.terminate || d.cpu.terminate;
    cpu = d.cpu;
    cpu.esp = esp + 4;      // the callee's ret popped the return address
    cpu.efs = efs;
    cpu.terminate = terminate;
    writeFpscr(d.fpscr);
    const uint32_t t1 = pf::ticksUsLow();
    ++d.calls;
    d.waitUs += t1 - t0;
    statsLine(d, t1);
    return true;
}

}}

// The track region lists (007a03e0 / 007a04a0, thiscall on a circular list with its head at this): both walk the list
// for the node whose box holds a point (0046fcc0, 0079b620) and move the hit to the front. The display call
// (0x7a3290 via 0x7a4924..) and the game thread (0x52f294, 0x5577aa, 0x615fac, 0x74e19f) both look up, so with the
// overlap two threads relinked one list at once: run fzc2 (2026-12-17) hung with the game thread 100 % in 0x7a3290,
// the list a ring that no longer passes its head. Both bodies run under one host lock (recursive: 007a04a0 calls
// 007a03e0); their callees are pure natives and guest maths without runtime calls. The game thread gives up the
// execution lock while it waits.
namespace nfsc
{

void sub_7a03e0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7a04a0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7a0590_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace display
{
namespace
{
pf::LwMutex s_regionLock("track_regions", true);

void regionCall(win32::WinApplication* app, x86::CPU& cpu, win32::MethodPtr body)
{
    if (!s_overlap)
        return body(app, cpu);
    if (!s_regionLock.tryLock())
    {
        int depth;
        releaseAll(app, cpu, depth);
        s_regionLock.lock();
        retakeAll(app, cpu, depth);
    }
    body(app, cpu);
    s_regionLock.unlock();
}
}
}

namespace native
{
void sub_7a03e0(win32::WinApplication* app, x86::CPU& cpu)
{
    display::regionCall(app, cpu, &sub_7a03e0_guest);
}

void sub_7a04a0(win32::WinApplication* app, x86::CPU& cpu)
{
    display::regionCall(app, cpu, &sub_7a04a0_guest);
}

// 007a0590 (thiscall, id): the same object's second list (this + 0x10), found by the node's id (word +0xc) and moved
// to the front; 007a3290 calls it after 007a03e0, outside that call's lock (overlap audit 2026-12-17).
void sub_7a0590(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!display::s_auditOn)
        return sub_7a0590_guest(app, cpu);
    const uint32_t t0 = pf::ticksUsLow();
    display::regionCall(app, cpu, &sub_7a0590_guest);
    display::auditCount(0, pf::ticksUsLow() - t0);
}
}

// The front end's package list (FEngine object +0xd8: count +0xdc, first +0xe0, last +0xe4; links at package +4 and
// +8). The display call's FEngine render 005f9e40 takes every package off the list, puts them back by priority and
// then walks it, calling the game interface (vtable 009d0610 +0x20 = 005982c0) and drawing each package's objects.
// 005fd610 unloads a package (unlinks it, the links become 0xabadcafe, and destroys its objects), 006005f0 loads
// one; game events call both directly. Run csoak4 (2026-12-20, dump psp2core-1797742325): the second event flush
// 005612c0 -> 005699c0 -> ... -> 005a0d90 -> 005e6ee0 -> 005983b0 -> 005fd610 unloaded a package while the display
// thread walked the list (005915d0 -> 005f9e40): 005982c0 got 0xabadcafe as its package, a data abort on the display
// thread at the race's end. Both wait for a running display call first, as the other sites do.
void sub_5fd610_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_6005f0_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace native
{
void sub_5fd610(win32::WinApplication* app, x86::CPU& cpu)
{
    display::siteBarrier(app, cpu, 0x5fd610);
    sub_5fd610_guest(app, cpu);
}

void sub_6005f0(win32::WinApplication* app, x86::CPU& cpu)
{
    display::siteBarrier(app, cpu, 0x6005f0);
    sub_6005f0_guest(app, cpu);
}
}

}
