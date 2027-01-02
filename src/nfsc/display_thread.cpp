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
#include <platform/corelend.h>
#include <platform/log.h>
#include <platform/perf.h>
#include <platform/timeline.h>
#include <platform/sampler.h>
#include <platform/sync.h>
#include <platform/time.h>
#include <recomp.h>
#include <x86.h>

#include "nfsc_reloc.h"

#include <psp2/kernel/threadmgr.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>
#include <vector>


namespace pf { extern std::atomic<int> g_probeRenderUs; }     // gxm_device.cpp: delay_probe on the render thread
namespace win32 { namespace d3d9 { extern x86::reg32 g_methodCaller; } }   // d3d9.cpp noteMethod

namespace nfsc
{

void sub_699230_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_725b40_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_6a2610_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_5915d0_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace frameparts
{
bool isGame(const x86::CPU& cpu);
int depth();
}

void botAfterDisplay(win32::WinApplication* app, x86::CPU& cpu);     // main.cpp

namespace flushoffload
{
void ensureLookupLock();    // flush_offload.cpp
bool lookupHeldHere();
}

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

void hudAheadDisplayEnd();
void hudAheadLine();

// delay_probe=US (test only, 0 = off): what is a millisecond of a thread worth? Blocks of 24 race frames take turns:
// nothing, the display call US longer, nothing, the game thread US longer (before it starts the call, so beside
// nothing). One line per round gives the mean frame of each block; the first 4 frames of a block are not counted.
int s_probeUs = 0;
std::atomic<bool> s_probeDisplay{false};
}
// The queue thread spins this long in each flush job (flush_offload.cpp runJob): US / 8, about eight jobs a frame.
std::atomic<int> g_probeQueueUs{0};
namespace
{

void probeSpin(int us)
{
    const uint32_t t0 = pf::ticksUsLow();
    while (int32_t(pf::ticksUsLow() - t0) < us)
        ;
}

// Game thread, at the start of each overlapped display call.
void probeFrame()
{
    static uint32_t s_last = 0, s_sum[8] = {}, s_n[8] = {};
    static unsigned s_mode = 0, s_frame = 0;
    const uint32_t now = pf::ticksUsLow(), us = now - s_last;
    s_last = now;
    if (us > 300000)    // a load or a pause: the round starts again
    {
        s_mode = s_frame = 0;
        memset(s_sum, 0, sizeof(s_sum));
        memset(s_n, 0, sizeof(s_n));
    }
    else
    {
        if (s_frame >= 4 && us < 90000)
        {
            s_sum[s_mode] += us;
            ++s_n[s_mode];
        }
        if (++s_frame == 24)
        {
            s_frame = 0;
            if (++s_mode == 8)
            {
                s_mode = 0;
                double ms[8];
                for (int i = 0; i < 8; ++i)
                    ms[i] = s_n[i] ? s_sum[i] / 1000.0 / s_n[i] : 0.0;
                pf::logInfo("delay_probe: +%d us: none %.2f display %.2f none %.2f game %.2f none %.2f queue %.2f none %.2f render %.2f ms per frame",
                            s_probeUs, ms[0], ms[1], ms[2], ms[3], ms[4], ms[5], ms[6], ms[7]);
                memset(s_sum, 0, sizeof(s_sum));
                memset(s_n, 0, sizeof(s_n));
            }
        }
    }
    s_probeDisplay.store(s_mode == 1, std::memory_order_relaxed);
    g_probeQueueUs.store(s_mode == 5 ? s_probeUs / 8 : 0, std::memory_order_relaxed);
    pf::g_probeRenderUs.store(s_mode == 7 ? s_probeUs : 0, std::memory_order_relaxed);
    if (s_mode == 3)
        probeSpin(s_probeUs);
}

// buffer_queue=off|on|ab|ab2 (d3d9.cpp createFresh; default on): the solid loader's new buffers do not wait for the
// Direct3D queue. ab: off and on in turns of 2.5 s of race frames inside one run, counted apart (ab2: on first), so that one
// race gives its own comparison; the first 4 frames of a turn are not counted. "buffer_queue:" every 10 s, totals
// since the start; work/agents/fps_next/ab_eval.py reads them.
enum { BufferQueueOff, BufferQueueOn, BufferQueueTurns };
int s_bufferQueueMode = BufferQueueOff;
bool s_bufferQueueTurn = false;     // game thread: this turn has it on

// Game thread, at the start of each overlapped display call.
void bufferQueueFrame()
{
    static uint32_t s_last = 0, s_turnUs = 0, s_skip = 4, s_lineUs = 0;
    static uint32_t s_n[2] = {}, s_late[2] = {}, s_more[2] = {};
    static uint64_t s_us[2] = {};
    const uint32_t now = pf::ticksUsLow(), us = now - s_last;
    s_last = now;
    const bool turns = s_bufferQueueMode == BufferQueueTurns;
    const int k = s_bufferQueueTurn ? 1 : 0;
    if (us > 300000)            // a load, a pause or the first frame
    {
        s_turnUs = 0;
        s_skip = 4;
    }
    else
    {
        s_turnUs += us;
        if (s_skip)
        {
            --s_skip;
        }
        else
        {
            ++s_n[k];
            s_us[k] += us;
            if (us > 58300)
                ++s_more[k];
            else if (us > 41700)
                ++s_late[k];
        }
        if (turns && s_turnUs >= 2500000)
        {
            s_turnUs = 0;
            s_skip = 4;
            s_bufferQueueTurn = !s_bufferQueueTurn;
        }
    }
    win32::d3d9::bridge::setBufferQueue(s_bufferQueueTurn);
    if (now - s_lineUs >= 10000000u)
    {
        s_lineUs = now;
        uint32_t buffers = 0, bytes = 0;
        win32::d3d9::bridge::takeBufferQueueStats(buffers, bytes);
        const auto mean = [&](int i) { return s_n[i] ? double(s_us[i]) / 1000.0 / s_n[i] : 0.0; };
        pf::logInfo("buffer_queue: off %u calls, %u late by one refresh, %u by more, %.3f ms | on %u calls, %u, %u, "
                    "%.3f ms | %u buffers (%u KB) without waiting since the last line", unsigned(s_n[0]),
                    unsigned(s_late[0]), unsigned(s_more[0]), mean(0), unsigned(s_n[1]), unsigned(s_late[1]),
                    unsigned(s_more[1]), mean(1), unsigned(buffers), unsigned(bytes / 1024));
    }
}

const reg32 RoadReflectionLevel = 0x00a65358;   // g_RoadReflectionEnable (0 off, 1 Medium / High, 2 with scenery)
int s_reflInterval = 1;
uint32_t s_reflCalls = 0;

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
        // road_reflection_interval=N (default 1): the road reflection (view 0x00b4b110: added to the scenery walk at
        // 00710482, drawn by 0072e0f0 from 0072ecaf, then its blur chain: five small scenes on Medium) runs in every
        // Nth call only; in the calls between g_RoadReflectionEnable reads 0 and the road keeps the last picture.
        const reg32 reflLevel = s_reflInterval > 1 ? rc::ld32(RoadReflectionLevel) : 0;
        const bool reflOff = reflLevel != 0 && ++s_reflCalls % s_reflInterval != 0;
        if (reflOff)
            rc::st32(RoadReflectionLevel, 0);
        sub_699230_guest(&app, d.cpu);
        if (reflOff && rc::ld32(RoadReflectionLevel) == 0)
            rc::st32(RoadReflectionLevel, reflLevel);
        hudAheadDisplayEnd();
        if (__builtin_expect(s_probeDisplay.load(std::memory_order_relaxed), 0))
            probeSpin(s_probeUs);
        if (!d.unlocked)
            app.unlockContext(d.cpu);
        const uint32_t t1 = pf::ticksUsLow();
        d.runUs.fetch_add(t1 - t0, std::memory_order_relaxed);
        pf::timeline::span(pf::timeline::KindDisplayCall, t0, t1);
        d.fpscr = readFpscr();
        std::atomic_thread_fence(std::memory_order_seq_cst);
        // The game thread runs again on its core: the render thread goes back to this one first.
        pf::corelend::lend(false);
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
    // display_priority: on the render core (default) above the GXM render thread (render_priority 65), which otherwise
    // preempted overlapped display calls (timelines tl_ha1 / tl_r72h1 with render at 72, 2026-12-21: call 18.9 -> 16.9
    // ms; race frames per 10 s 207-221 -> 231-242 with hud_ahead, batch ab_*). On another core 96, below the audio
    // thread (72).
    // Applications may use 64..191 (sceKernelCreateThread fails with 0x80028023 outside).
    const int priority = s_overlapOn ? std::min(std::max(pf::Config::getInt("display_priority", s_core == 1 ? 64 : 96), 64), 191)
                                     : currentHostPriority();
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
const reg32 HudRenderFlag = 0x00a5e20c;     // the front end renders while set

bool& s_overlap = s_overlapOn;
int s_start = 0;                            // 0: after 0x5bb510, 1: after 0x521fe0
reg32 s_gameBlock = 0;
std::atomic<bool> s_running{false};
bool s_started = false;                     // game thread: this frame's display call was started early
uint32_t s_stepEarly = 0, s_stepLate = 0;   // display calls started with this frame's step there / not yet there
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
    reg32 d3dCallers[8] = {};           // the guest return address of each Direct3D call that ended the window
    reg32 d3dCallerTarget[8] = {};
    uint32_t d3dCallerN[8] = {};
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

// hud_probe=1 (option A measurements, 2026-12-21, Fable's review): the HUD body 0x5915d0's time on the display
// thread, its Direct3D calls that queued no record (each would stop a HUD run on the game thread), and the game
// thread's barrier wait per display call. Projected saving per frame if the game thread ran the HUD itself: at the
// first barrier it reaches, when its wait there exceeds the HUD time (min(HUD, wait - HUD)); the same only at the frame
// end 0x726310; or always right after the display call starts (min(HUD, wait - HUD), negative: a loss).
bool s_hudProbe = false;
bool s_inHud = false;                       // display thread: inside 0x5915d0
std::atomic<uint32_t> s_hudUs{0};           // this display call's HUD time (display thread; read after the barrier)
struct HudProbe
{
    uint32_t frames = 0, hudFrames = 0, hudUs = 0, waitUs = 0, idle2x = 0, at726 = 0;
    int64_t saveBarrierUs = 0, save726Us = 0, saveStartUs = 0;
};
HudProbe s_hp;
// Display thread counters; the game thread reads and resets them after its barrier (the display thread waits then).
std::atomic<uint32_t> s_hudRuns{0}, s_hudCalls{0}, s_hudDirect{0}, s_hudDrains{0};
reg32 s_hudDirectTarget[16] = {};
uint32_t s_hudDirectN[16] = {};
reg32 s_hudDrainTarget[16] = {};            // the HUD's calls that drained the queue (on the display thread)
uint32_t s_hudDrainN[16] = {};
// The HUD's other runtime calls (WinApplication call probe): by kind (0 lock-free method, 1 lock-free target, 2 lock
// held, 3 lock taken), and the targets of kinds 2 and 3.

// Every target of the HUD's Direct3D calls, with the queue words they wrote.
reg32 s_hudAllTarget[64] = {};
uint32_t s_hudAllN[64] = {};
uint32_t s_hudAllWords[64] = {};
uint32_t s_hudWords = 0, s_hudMaxWords = 0, s_hudRunWords = 0;

void noteTarget(reg32* targets, uint32_t* counts, reg32 target, unsigned size = 16)
{
    for (unsigned i = 0; i < size; ++i)
        if (targets[i] == target || !counts[i])
        {
            targets[i] = target;
            ++counts[i];
            break;
        }
}

// Game thread, at the display call's barrier (wait: how long it waited there).
void hudProbeFrame(reg32 site, uint32_t waitUs)
{
    const uint32_t hud = s_hudUs.exchange(0, std::memory_order_relaxed);
    ++s_hp.frames;
    s_hp.waitUs += waitUs;
    if (!hud)
        return;
    ++s_hp.hudFrames;
    s_hp.hudUs += hud;
    const int64_t h = hud, w = waitUs;
    const int64_t gain = std::min(h, w - h);
    if (w > h)
        s_hp.saveBarrierUs += gain;
    if (site == 0x726310)
    {
        ++s_hp.at726;
        if (w > h)
            s_hp.save726Us += gain;
    }
    s_hp.saveStartUs += gain;
    if (w >= 2 * h)
        ++s_hp.idle2x;
}

bool onDisplayThread(const x86::CPU& cpu);

// Display thread, a Direct3D or effect method inside the HUD body.
void hudProbeCall(win32::WinApplication* app, x86::CPU& cpu, win32::MethodPtr method, reg32 target)
{
    const uint32_t head = win32::d3d9::bridge::deferHead();
    const uint32_t drains = win32::d3d9::bridge::drainCalls();
    method(app, cpu);
    s_hudCalls.fetch_add(1, std::memory_order_relaxed);
    const uint32_t words = win32::d3d9::bridge::deferHead() - head;
    s_hudRunWords += words;
    for (unsigned i = 0; i < 64; ++i)
        if (s_hudAllTarget[i] == target || !s_hudAllN[i])
        {
            s_hudAllTarget[i] = target;
            ++s_hudAllN[i];
            s_hudAllWords[i] += words;
            break;
        }
    if (win32::d3d9::bridge::drainCalls() != drains)
    {
        s_hudDrains.fetch_add(1, std::memory_order_relaxed);
        noteTarget(s_hudDrainTarget, s_hudDrainN, target);
    }
    if (win32::d3d9::bridge::deferHead() != head)
        return;
    s_hudDirect.fetch_add(1, std::memory_order_relaxed);
    noteTarget(s_hudDirectTarget, s_hudDirectN, target);
}

void hudProbeLine(win32::WinApplication* app)
{
    if (!s_hudProbe)
        return;
    const HudProbe p = s_hp;
    s_hp = HudProbe();
    const uint32_t runs = s_hudRuns.exchange(0), calls = s_hudCalls.exchange(0);
    const uint32_t direct = s_hudDirect.exchange(0), drains = s_hudDrains.exchange(0);
    const double n = p.hudFrames ? double(p.hudFrames) : 1.0, f = p.frames ? double(p.frames) : 1.0;
    pf::logInfo("hud_probe: 10 s, %u display calls (%u with a HUD, %u waited at 0x726310): HUD %.2f ms, game wait %.2f "
                "ms; projected saving per HUD frame: at the first barrier %.2f ms, at 0x726310 only %.2f ms, at the "
                "display start %.2f ms; wait >= 2 x HUD in %u", unsigned(p.frames), unsigned(p.hudFrames),
                unsigned(p.at726), double(p.hudUs) / 1000.0 / n, double(p.waitUs) / 1000.0 / f,
                double(p.saveBarrierUs) / 1000.0 / n, double(p.save726Us) / 1000.0 / n,
                double(p.saveStartUs) / 1000.0 / n, unsigned(p.idle2x));
    const double r = runs ? double(runs) : 1.0;
    char text[700];
    int c = snprintf(text, sizeof(text), "hud_probe: %u HUD runs, per run %.1f Direct3D calls, %.2f queued no record, "
                     "%.2f drained; no record by target:", unsigned(runs), double(calls) / r, double(direct) / r,
                     double(drains) / r);
    for (unsigned i = 0; i < 16 && s_hudDirectN[i] && c > 0 && c < int(sizeof(text)) - 64; ++i)
    {
        const char* name = app ? app->getMethodName(s_hudDirectTarget[i]) : nullptr;
        c += snprintf(text + c, sizeof(text) - c, " %s %u", name ? name : "?", unsigned(s_hudDirectN[i]));
    }
    pf::logInfo("%s", text);
    c = snprintf(text, sizeof(text), "hud_probe: drained by target:");
    for (unsigned i = 0; i < 16 && s_hudDrainN[i] && c > 0 && c < int(sizeof(text)) - 64; ++i)
    {
        const char* name = app ? app->getMethodName(s_hudDrainTarget[i]) : nullptr;
        c += snprintf(text + c, sizeof(text) - c, " %s %u", name ? name : "?", unsigned(s_hudDrainN[i]));
    }
    pf::logInfo("%s", text);
    // All targets, most called first: calls per run, queue words per call.
    unsigned order[64];
    unsigned n64 = 0;
    for (unsigned i = 0; i < 64 && s_hudAllN[i]; ++i)
        order[n64++] = i;
    std::sort(order, order + n64, [](unsigned a, unsigned b) { return s_hudAllN[a] > s_hudAllN[b]; });
    c = snprintf(text, sizeof(text), "hud_probe: queue words per run %.0f (max %u); targets per run (calls/words per "
                 "call):", double(s_hudWords) / r, unsigned(s_hudMaxWords));
    for (unsigned k = 0; k < n64; ++k)
    {
        const unsigned i = order[k];
        const char* name = app ? app->getMethodName(s_hudAllTarget[i]) : nullptr;
        if (c > int(sizeof(text)) - 80)
        {
            pf::logInfo("%s", text);
            c = snprintf(text, sizeof(text), "hud_probe: targets (cont.):");
        }
        c += snprintf(text + c, sizeof(text) - c, " %s %.1f/%.1f", name ? name : "?", double(s_hudAllN[i]) / r,
                      double(s_hudAllWords[i]) / double(s_hudAllN[i]));
    }
    pf::logInfo("%s", text);
    memset(s_hudAllTarget, 0, sizeof(s_hudAllTarget));
    memset(s_hudAllN, 0, sizeof(s_hudAllN));
    memset(s_hudAllWords, 0, sizeof(s_hudAllWords));
    s_hudWords = s_hudMaxWords = 0;
    memset(s_hudDirectTarget, 0, sizeof(s_hudDirectTarget));
    memset(s_hudDirectN, 0, sizeof(s_hudDirectN));
    memset(s_hudDrainTarget, 0, sizeof(s_hudDrainTarget));
    memset(s_hudDrainN, 0, sizeof(s_hudDrainN));
}

// ---- HUD ahead (docs/HUD-AHEAD-PLAN.md) ----
// Setting hud_side=1 (test of the Direct3D side producer): the thread that draws the HUD records its calls into the
// side producer and splices them into the ring at once, which must draw the same.
int s_hudSide = 0;
uint32_t s_hudSideRefused = 0;

void hudSideStopSameThread()
{
    win32::d3d9::bridge::sideSplice();
}

void hudSideLine()
{
    if (!s_hudSide)
        return;
    uint32_t splices, stops, words, differs;
    win32::d3d9::bridge::sideStats(splices, stops, words, differs);
    pf::logInfo("hud_side: 10 s, %u splices (%.0f words each), %u stops, %u start bindings differed, %u refused",
                unsigned(splices), splices ? double(words) / splices : 0.0, unsigned(stops), unsigned(differs),
                unsigned(s_hudSideRefused));
    s_hudSideRefused = 0;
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
    unsigned lends = 0, onCore = 0;
    pf::corelend::counts(lends, onCore);
    if (lends && c > 0 && c < int(sizeof(text)) - 64)
        c += snprintf(text + c, sizeof(text) - c, "; core lent to the render thread %u times, on it at %u per mille of "
                      "its checks", lends, onCore);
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
    pf::logInfo("display_overlap: time step there when the call started %u times, not yet %u times",
                unsigned(s_stepEarly), unsigned(s_stepLate));
    s_stepEarly = s_stepLate = 0;
    if (s_ov.d3dCalls[0])
    {
        c = snprintf(text, sizeof(text), "display_overlap: Direct3D calls that ended the window:");
        for (unsigned i = 0; i < 8 && s_ov.d3dCalls[i] && c > 0 && c < int(sizeof(text)) - 64; ++i)
        {
            const char* name = s_app ? s_app->getMethodName(s_ov.d3dCalls[i]) : nullptr;
            c += snprintf(text + c, sizeof(text) - c, " %s %u", name ? name : "?", unsigned(s_ov.d3dCallN[i]));
        }
        pf::logInfo("%s", text);
        c = snprintf(text, sizeof(text), "display_overlap: their guest callers (return address, target, count):");
        for (unsigned i = 0; i < 8 && s_ov.d3dCallerN[i] && c > 0 && c < int(sizeof(text)) - 48; ++i)
            c += snprintf(text + c, sizeof(text) - c, " %08x->%08x %u", unsigned(s_ov.d3dCallers[i]),
                          unsigned(s_ov.d3dCallerTarget[i]), unsigned(s_ov.d3dCallerN[i]));
        pf::logInfo("%s", text);
    }
    hudProbeLine(s_app);
    hudSideLine();
    hudAheadLine();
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

// ---- HUD ahead (setting hud_ahead=1; docs/HUD-AHEAD-PLAN.md) ----
//
// In a race frame the game thread, at its first barrier where the display call still runs, runs the HUD body
// 0x5915d0 itself (the runner) while the display thread draws the 3D view. Its Direct3D calls go to the side producer
// (d3d9_native.cpp sideBegin), the renderer words it shares with the 3D view to copies (relocation groups 2 and 5,
// generate.py RELOC_GROUPS: the current wrapper, the texture and alpha caches, 0xab0aac / 0xab0ab0 / 0xab0aec). When
// the display thread reaches 0x5915d0 (census.cpp native) it splices the side records into the ring, checks the words
// the HUD read against their values there, writes the words the HUD changed back and skips the body. The runner runs
// without the execution lock, as the display thread does (the HUD calls nothing but Direct3D and D3DX: hud_probe).
// A call the side cannot queue stops the runner (hudAheadStop): once the display thread reached 0x5915d0 and
// spliced the records so far, the runner goes on as the main producer while the display thread waits for it.

enum HudState : int
{
    HudFree,        // this display call's HUD not claimed yet
    HudRunning,     // the runner runs it
    HudReady,       // the runner's records wait for the splice
    HudDisplay,     // the display thread runs it (no runner this frame)
    HudStopping,    // the runner waits for the splice of its records so far
    HudHandedOff,   // spliced: the runner goes on as the main producer, the display thread waits
    HudOrphan,      // the display call ended without reaching the HUD: the runner's records are dropped
    HudDone         // the runner finished after a handoff
};

const reg32 HudWrapperPointer = 0x00b42fd4;     // the wrapper 0x730cb0 starts for the HUD
const reg32 HudThis = 0x00a97a7c;               // ecx of 0x730cb0's call of 0x5915d0
const reg32 CurrentWrapperWord = 0x00ab0ba4;
const reg32 DeviceResetWanted = 0x00ab0b25;     // byte: set by the options screens, cleared after the reset
const reg32 ForgottenCache = 0xdeadbee0;        // no texture, wrapper or state value: the HUD's first set runs
const reg32 WrittenSentinel = 0xdeadbee1;       // words the HUD only writes: any write differs
// Words the HUD reads as 0x730cb0 and the 3D view leave them: the runner starts with the values the display thread
// had at the last HUD start, checked at the splice.
const reg32 HudReads[] = { 0x00ab0aac, 0x00ab0ab0, 0x00ab0aec, 0x00ab08f4 };
const uint32_t HudReadCount = sizeof(HudReads) / sizeof(HudReads[0]);
// Caches the HUD compares before setting state (0x714640's texture and wrapper, 0x7141d0's alpha).
const reg32 HudCaches[] = { 0x00ab0b8c, 0x00ab0bc8, 0x00ab0be0 };
// Words it only writes (0x714640, 0x71c770, 0x722090).
const reg32 HudWrites[] = { 0x00ab0bb4, 0x00ab0bcc, 0x00ab0bd0, 0x00ab0bd4, 0x00ab0bd8 };
const uint32_t HudGroups[] = { 2, 5 };
static_assert(reloc::GroupCount >= 6, "relocation group 5 (generate.py RELOC_GROUPS, regenerate)");

namespace teb = win32::teb;

bool s_hudAhead = false;
bool s_hudStrict = true;            // hud_ahead_strict: a differing word turns hud_ahead off for the session
bool s_hudDisabled = false;
bool s_inRunner = false;            // game thread: it runs the HUD
std::atomic<int> s_hudState{HudFree};
pf::Semaphore* s_hudReady = nullptr;    // runner -> display thread: its state changed
pf::Semaphore* s_hudGo = nullptr;       // display thread -> runner: spliced or orphaned
win32::MemMap* s_hudCopies = nullptr;
reg32 s_groupLo[reloc::GroupCount] = {}, s_groupHi[reloc::GroupCount] = {}, s_groupAt[reloc::GroupCount] = {};
std::vector<uint32_t> s_hudStart;       // the copies as the runner started (by word of each group's span)
uint32_t s_hudSnap[HudReadCount] = {};  // HudReads at the display thread's last HUD start
uint16_t s_hudSnapControl = 0;          // its x87 control word there
bool s_hudSnapValid = false;
reg32 s_hudRunThis = 0;
struct HudAheadStats
{
    uint32_t runs = 0, spliced = 0, handoffs = 0, orphans = 0, displayRan = 0, differs = 0, refused = 0;
    uint32_t inLookup = 0, stopInLookup = 0, sinks = 0, outside = 0, runUs = 0, waitUs = 0, waits = 0;
    uint32_t rejected = 0, backoffs = 0, sitOut = 0;
};
HudAheadStats s_ha;
// HUDs in a row the runner drew for nothing (rejected, orphaned): after BadRunLimit it sits out BackoffFrames frames.
std::atomic<uint32_t> s_hudBadRun{0};
std::atomic<uint32_t> s_hudBackoff{0};
const uint32_t BadRunLimit = 3, BackoffFrames = 120;

void hudNoteBad()
{
    if (s_hudBadRun.fetch_add(1, std::memory_order_relaxed) + 1 < BadRunLimit)
        return;
    s_hudBadRun.store(0, std::memory_order_relaxed);
    s_hudBackoff.store(BackoffFrames, std::memory_order_release);
    ++s_ha.backoffs;
    static int s_logged = 0;
    if (s_logged < 4)
    {
        ++s_logged;
        pf::logInfo("hud_ahead: %u HUDs in a row not used: the display thread draws the next %u", unsigned(BadRunLimit),
                    unsigned(BackoffFrames));
    }
}
uint32_t s_hudDiffLogged = 0;
uint32_t s_hudOutsideChecks = 0;    // splices whose other relocated words were compared (the first 2000)
reg32 s_hudOutsideLogged[16] = {};

const char* hudStateName(int st)
{
    static const char* const names[] = { "free", "running", "ready", "display", "stopping", "handed off", "orphan",
                                         "done" };
    return st >= 0 && st <= HudDone ? names[st] : "?";
}

bool hudListed(reg32 address)
{
    for (reg32 a : HudReads)
        if (a == address)
            return true;
    for (reg32 a : HudCaches)
        if (a == address)
            return true;
    for (reg32 a : HudWrites)
        if (a == address)
            return true;
    return address == CurrentWrapperWord;
}

// The runner's copy of a relocated word (groups 2 and 5).
reg32 hudCopyOf(reg32 address)
{
    for (const reloc::Range& r : reloc::Ranges)
        if (address >= r.lo && address < r.hi && (r.group == 2 || r.group == 5))
            return s_groupAt[r.group] + (address - s_groupLo[r.group]);
    pf::fatal("hud_ahead: 0x%08x is not relocated for the HUD", unsigned(address));
}

bool hudRelocated(uint32_t group, reg32 address)
{
    for (const reloc::Range& r : reloc::Ranges)
        if (r.group == group && address >= r.lo && address < r.hi)
            return true;
    return false;
}

void hudAheadSetup()
{
    for (uint32_t g = 0; g < reloc::GroupCount; ++g)
    {
        s_groupLo[g] = 0xffffffffu;
        s_groupHi[g] = 0;
    }
    for (const reloc::Range& r : reloc::Ranges)
    {
        s_groupLo[r.group] = std::min(s_groupLo[r.group], r.lo);
        s_groupHi[r.group] = std::max(s_groupHi[r.group], r.hi);
    }
    uint32_t bytes = 0, words = 0;
    for (uint32_t g : HudGroups)
    {
        bytes += (s_groupHi[g] - s_groupLo[g] + 15) & ~15u;
        words += (s_groupHi[g] - s_groupLo[g]) / 4;
    }
    s_hudCopies = new win32::MemMap(bytes, win32::MemMap::Low);
    reg32 at = s_hudCopies->getBlockStart();
    for (uint32_t g : HudGroups)
    {
        s_groupAt[g] = at;
        at += (s_groupHi[g] - s_groupLo[g] + 15) & ~15u;
    }
    s_hudStart.assign(words, 0);
    for (reg32 a : HudReads)
        hudCopyOf(a);
    for (reg32 a : HudCaches)
        hudCopyOf(a);
    for (reg32 a : HudWrites)
        hudCopyOf(a);
    hudCopyOf(CurrentWrapperWord);
    s_hudReady = new pf::Semaphore("hud_ahead_ready", 0);
    s_hudGo = new pf::Semaphore("hud_ahead_go", 0);
    pf::logInfo("hud_ahead: on (strict %d): the game thread draws the race HUD beside the 3D view; copies of %u bytes",
                int(s_hudStrict), unsigned(bytes));
}

// Runner start: the copies as the display thread will have the words at the HUD's start.
void hudCopiesInit(win32::WinApplication* app)
{
    for (uint32_t g : HudGroups)
        memcpy(&app->getMemory<x86::reg8>(s_groupAt[g]), &app->getMemory<x86::reg8>(s_groupLo[g]),
               s_groupHi[g] - s_groupLo[g]);
    rc::st32(hudCopyOf(CurrentWrapperWord), rc::ld32(HudWrapperPointer));
    for (reg32 c : HudCaches)
        rc::st32(hudCopyOf(c), ForgottenCache);
    for (reg32 c : HudWrites)
        rc::st32(hudCopyOf(c), WrittenSentinel);
    for (uint32_t i = 0; i < HudReadCount; ++i)
        rc::st32(hudCopyOf(HudReads[i]), s_hudSnap[i]);
    uint32_t k = 0;
    for (uint32_t g : HudGroups)
        for (reg32 a = s_groupAt[g]; a < s_groupAt[g] + (s_groupHi[g] - s_groupLo[g]); a += 4)
            s_hudStart[k++] = rc::ld32(a);
}

// Display thread at the HUD start: what the next runner assumes.
void hudSnapshot(const x86::CPU& cpu)
{
    for (uint32_t i = 0; i < HudReadCount; ++i)
        s_hudSnap[i] = rc::ld32(HudReads[i]);
    s_hudSnapControl = cpu.fpu.control.word;
    s_hudSnapValid = true;
}

void hudDiffer(const char* what, reg32 address, uint32_t live, uint32_t runner)
{
    ++s_ha.differs;
    if (s_hudDiffLogged < 12)
    {
        ++s_hudDiffLogged;
        pf::logInfo("hud_ahead: %s 0x%08x is 0x%08x at the HUD start, the runner used 0x%08x", what, unsigned(address),
                    unsigned(live), unsigned(runner));
    }
}

// Display thread at the HUD start: what the runner assumed against the live values; the number that differ.
uint32_t hudCompare(const x86::CPU& cpu, uint32_t techniqueDiffers)
{
    const uint32_t before = s_ha.differs;
    for (uint32_t i = 0; i < HudReadCount; ++i)
        if (rc::ld32(HudReads[i]) != s_hudSnap[i])
            hudDiffer("word", HudReads[i], rc::ld32(HudReads[i]), s_hudSnap[i]);
    if (rc::ld32(CurrentWrapperWord) != rc::ld32(HudWrapperPointer))
        hudDiffer("current wrapper", CurrentWrapperWord, rc::ld32(CurrentWrapperWord), rc::ld32(HudWrapperPointer));
    if (cpu.ecx != s_hudRunThis)
        hudDiffer("this (ecx)", HudThis, cpu.ecx, s_hudRunThis);
    if (cpu.fpu.control.word != s_hudSnapControl)
        hudDiffer("x87 control word", 0, cpu.fpu.control.word, s_hudSnapControl);
    if (techniqueDiffers)
        hudDiffer("effect technique (Begin's pass count)", 0, techniqueDiffers, 0);
    return s_ha.differs - before;
}

// Display thread at the HUD start after the splice: writes back the relocated words the HUD changed. checked: the
// runner's assumptions were compared before the splice (a finished runner); after a handoff they are compared here
// and a difference turns hud_ahead off with hud_ahead_strict (the HUD was drawn with them).
void hudVerifyAndCopyBack(const x86::CPU& cpu, uint32_t techniqueDiffers, bool checked)
{
    const uint32_t differs = checked ? 0 : hudCompare(cpu, techniqueDiffers);
    hudSnapshot(cpu);
    // Relocated words outside the lists start with the live value of the runner's start: count those that differ
    // from the value here (a HUD read of one would see the 3D view's value of another moment).
    const bool outside = s_hudOutsideChecks < 2000;
    if (outside)
        ++s_hudOutsideChecks;
    uint32_t k = 0;
    for (uint32_t g : HudGroups)
        for (reg32 a = s_groupLo[g]; a < s_groupHi[g]; a += 4, ++k)
        {
            if (!hudRelocated(g, a))
                continue;
            const uint32_t now = rc::ld32(s_groupAt[g] + (a - s_groupLo[g]));
            if (outside && !hudListed(a) && rc::ld32(a) != s_hudStart[k])
            {
                ++s_ha.outside;
                for (reg32& slot : s_hudOutsideLogged)
                {
                    if (slot == a)
                        break;
                    if (!slot)
                    {
                        slot = a;
                        pf::logInfo("hud_ahead: relocated word 0x%08x (not in the lists) is 0x%08x at the HUD start, "
                                    "0x%08x at the runner's start%s", unsigned(a), unsigned(rc::ld32(a)),
                                    unsigned(s_hudStart[k]), now != s_hudStart[k] ? "; the HUD wrote it" : "");
                        break;
                    }
                }
            }
            if (now != s_hudStart[k])
                rc::st32(a, now);
        }
    if (differs && s_hudStrict && !s_hudDisabled)
    {
        s_hudDisabled = true;
        pf::logInfo("hud_ahead: off for this session (what the HUD read differed; hud_ahead_strict=0 keeps it on)");
    }
}

// Runner thread (the side producer's stop): waits until the display thread spliced the records so far (the runner
// then goes on as the main producer), or the display call ended without the HUD.
void hudAheadStop()
{
    // Waiting inside a texture lookup would keep its lock while the display thread may need one before the HUD start.
    // It cannot happen: 0x55cfd0 makes no Direct3D calls (it calls only 0x558360, 0x55cbf0 and 0x732860, static
    // disassembly 2026-12-21), and a stop is always a Direct3D call. Counted in case.
    if (flushoffload::lookupHeldHere())
    {
        ++s_ha.stopInLookup;
        static bool s_logged = false;
        if (!s_logged)
        {
            s_logged = true;
            pf::logInfo("hud_ahead: the HUD stops inside a texture lookup (the display thread must not need one now)");
        }
    }
    int st = HudRunning;
    if (!s_hudState.compare_exchange_strong(st, HudStopping, std::memory_order_acq_rel))
    {
        // Orphaned: the display call is over; the rest of the HUD is dropped.
        ++s_ha.sinks;
        win32::d3d9::bridge::sideSink();
        return;
    }
    s_hudReady->post();
    for (uint32_t slow = 1; !s_hudGo->waitFor(2000); ++slow)
        if (slow <= 3)
            pf::logInfo("hud_ahead: the runner waits %u s for the display thread to take its records", unsigned(slow * 2));
    if (s_hudState.load(std::memory_order_acquire) == HudHandedOff)
        ++s_ha.handoffs;
    else
    {
        ++s_ha.sinks;
        win32::d3d9::bridge::sideSink();        // orphaned while it waited
    }
}

// Game thread at a barrier where the display call still runs (execution lock released): runs the HUD; true if it
// ran.
bool hudAheadRun(win32::WinApplication* app, x86::CPU& cpu)
{
    if (s_hudDisabled || !s_hudSnapValid || rc::ld32(HudRenderFlag) == 0 || cpu.terminate)
        return false;
    // The game asked for a device reset (leaving the Video options sets this byte; 0x7311b0, the first thing the
    // display call runs, resets through 0x72b370 and clears it afterwards): the display thread releases and rebuilds
    // every effect meanwhile, and a HUD drawn beside that called through the released effect of the current wrapper
    // (0x7141d0: [[0xab0ba4] + 0x44] = 0; crash of 2026-12-26 on leaving the in-race Video page, runs vidopt1-3).
    if (rc::ld8(DeviceResetWanted) != 0)
    {
        ++s_ha.sitOut;
        return false;
    }
    if (s_hudBackoff.load(std::memory_order_acquire))
    {
        ++s_ha.sitOut;
        return false;
    }
    if (flushoffload::lookupHeldHere())
    {
        ++s_ha.inLookup;    // inside a texture lookup: the HUD's lookups would enter it again
        return false;
    }
    int st = HudFree;
    if (!s_hudState.compare_exchange_strong(st, HudRunning, std::memory_order_acq_rel))
        return false;
    if (!win32::d3d9::bridge::sideBegin(&hudAheadStop, false))
    {
        ++s_ha.refused;
        s_hudState.store(HudFree, std::memory_order_release);
        s_hudReady->post();
        return false;
    }
    const uint32_t t0 = pf::ticksUsLow();
    const x86::CPU saved = cpu;
    const reg32 exceptions = app->getMemory<reg32>(cpu.efs + teb::ExceptionList);
    // The lock is released (barrier) but the thread block still names it: cleared, lockedCall takes it for a runtime
    // call as on the display thread.
    win32::Mutex* const hostLock = app->getMemory<win32::Mutex*>(cpu.efs + teb::HostLock);
    app->getMemory<win32::Mutex*>(cpu.efs + teb::HostLock) = nullptr;
    hudCopiesInit(app);
    cpu.fpu.init();
    cpu.fpu.control.word = s_hudSnapControl;
    for (uint32_t g : HudGroups)
        cpu.reloc[g] = s_groupAt[g] - s_groupLo[g];
    cpu.ecx = rc::ld32(HudThis);
    s_hudRunThis = cpu.ecx;
    cpu.esp = ((saved.esp - 0x800) & ~15u) - 4;
    rc::st32(cpu.esp, 0);
    s_inRunner = true;
    sub_5915d0_guest(app, cpu);
    s_inRunner = false;
    win32::d3d9::bridge::sideEnd();
    pf::timeline::span(pf::timeline::KindHudRun, t0, pf::ticksUsLow());
    const bool terminate = cpu.terminate;
    cpu = saved;
    cpu.terminate = terminate;
    app->getMemory<reg32>(cpu.efs + teb::ExceptionList) = exceptions;
    app->getMemory<win32::Mutex*>(cpu.efs + teb::HostLock) = hostLock;
    ++s_ha.runs;
    s_ha.runUs += pf::ticksUsLow() - t0;
    for (;;)
    {
        st = s_hudState.load(std::memory_order_acquire);
        if (st == HudRunning)
        {
            if (s_hudState.compare_exchange_strong(st, HudReady, std::memory_order_acq_rel))
            {
                s_hudReady->post();
                break;
            }
            continue;
        }
        if (st == HudHandedOff)
        {
            s_hudState.store(HudDone, std::memory_order_release);
            s_hudReady->post();
            break;
        }
        // HudOrphan: the display call is over; its records are dropped.
        win32::d3d9::bridge::sideDiscard();
        ++s_ha.orphans;
        hudNoteBad();
        break;
    }
    return true;
}

// Display thread at 0x5915d0: true when the runner drew the HUD (its records spliced, the body skipped: ret done).
bool hudAheadAtHud(win32::WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    int st = HudFree;
    if (s_hudState.compare_exchange_strong(st, HudDisplay, std::memory_order_acq_rel))
    {
        ++s_ha.displayRan;
        hudSnapshot(cpu);
        return false;
    }
    const uint32_t t0 = pf::ticksUsLow();
    bool waited = false, checked = false;
    uint32_t techniqueDiffers = 0;
    // Waits for the runner's next state change, logging long waits.
    const auto waitRunner = [](const char* what) {
        for (uint32_t slow = 1; !s_hudReady->waitFor(2000); ++slow)
            if (slow <= 3)
                pf::logInfo("hud_ahead: the display thread waits %u s for the runner (%s, state %s)",
                            unsigned(slow * 2), what, hudStateName(s_hudState.load(std::memory_order_acquire)));
    };
    for (;;)
    {
        st = s_hudState.load(std::memory_order_acquire);
        if (st == HudReady)
        {
            // Finished: checked before its records go into the ring; a HUD drawn from other values is dropped and
            // drawn here (hud_ahead stays on).
            if (hudCompare(cpu, win32::d3d9::bridge::sideTechniquesDiffer()))
            {
                win32::d3d9::bridge::sideDiscard();
                s_hudState.store(HudDone, std::memory_order_release);
                ++s_ha.rejected;
                hudNoteBad();
                hudSnapshot(cpu);
                return false;
            }
            checked = true;
        }
        if (st == HudReady || st == HudStopping)
        {
            win32::d3d9::bridge::sideSplice();
            techniqueDiffers = win32::d3d9::bridge::sideLastTechniqueDiffers();
            if (st == HudReady)
            {
                s_hudState.store(HudDone, std::memory_order_release);
                break;
            }
            s_hudState.store(HudHandedOff, std::memory_order_release);
            s_hudGo->post();
            while (s_hudState.load(std::memory_order_acquire) != HudDone)
                waitRunner("handoff");
            break;
        }
        if (st == HudFree)
        {
            // The runner could not start its side producer: drawn here.
            if (s_hudState.compare_exchange_strong(st, HudDisplay, std::memory_order_acq_rel))
            {
                ++s_ha.displayRan;
                hudSnapshot(cpu);
                return false;
            }
            continue;
        }
        if (st != HudRunning)
        {
            // Not expected (0x5915d0 has one caller, 0x731138): drawn here.
            static int s_logged = 0;
            if (s_logged < 4)
            {
                ++s_logged;
                pf::logInfo("hud_ahead: the HUD start found state %s: drawn by the display thread", hudStateName(st));
            }
            return false;
        }
        waited = true;
        waitRunner("running");
    }
    if (waited)
        ++s_ha.waits;
    s_ha.waitUs += pf::ticksUsLow() - t0;
    ++s_ha.spliced;
    s_hudBadRun.store(0, std::memory_order_relaxed);
    // After a handoff too: the runner finished (HudDone), its relocated words are final.
    hudVerifyAndCopyBack(cpu, techniqueDiffers, checked);
    cpu.esp += 4;   // the body's ret
    return true;
}

// Display thread, after the display call: a runner whose HUD start never came drops its records.
void hudAheadDisplayEnd()
{
    if (!s_hudAhead)
        return;
    for (;;)
    {
        int st = s_hudState.load(std::memory_order_acquire);
        if (st == HudRunning || st == HudStopping)
        {
            if (!s_hudState.compare_exchange_strong(st, HudOrphan, std::memory_order_acq_rel))
                continue;
            if (st == HudStopping)
                s_hudGo->post();
        }
        else if (st == HudFree)
        {
            // Closed: a barrier before the done post must not start a runner now.
            if (!s_hudState.compare_exchange_strong(st, HudDisplay, std::memory_order_acq_rel))
                continue;
        }
        else if (st == HudReady)
        {
            // The runner finished (its side producer ended) but the display call never reached the HUD.
            if (!s_hudState.compare_exchange_strong(st, HudDone, std::memory_order_acq_rel))
                continue;
            win32::d3d9::bridge::sideDiscard();
            ++s_ha.orphans;
            hudNoteBad();
        }
        return;
    }
}

// Game thread, before it starts a display call: the next HUD is free (a result never spliced is dropped).
void hudAheadFrameStart()
{
    if (!s_hudAhead)
        return;
    const uint32_t backoff = s_hudBackoff.load(std::memory_order_acquire);
    if (backoff)
        s_hudBackoff.store(backoff - 1, std::memory_order_release);
    const int st = s_hudState.load(std::memory_order_acquire);
    if (st == HudReady)
    {
        win32::d3d9::bridge::sideDiscard();
        ++s_ha.orphans;
    }
    while (s_hudReady->tryWait())
    {
    }
    s_hudState.store(HudFree, std::memory_order_release);
}

void hudAheadLine()
{
    if (!s_hudAhead)
        return;
    const HudAheadStats h = s_ha;
    s_ha = HudAheadStats();
    pf::logInfo("hud_ahead: 10 s, %u runs (%.2f ms each), %u spliced (display thread waited in %u, %.2f ms per "
                "splice), %u handoffs, %u orphans (%u dropping the rest), %u drawn by the display thread, %u refused, "
                "%u in a lookup, %u stops in a lookup, %u differing (%u HUDs rejected, %u back-offs, %u sat out), "
                "%u other words differing%s", unsigned(h.runs),
                h.runs ? double(h.runUs) / 1000.0 / h.runs : 0.0, unsigned(h.spliced), unsigned(h.waits),
                h.spliced ? double(h.waitUs) / 1000.0 / h.spliced : 0.0, unsigned(h.handoffs), unsigned(h.orphans),
                unsigned(h.sinks), unsigned(h.displayRan), unsigned(h.refused), unsigned(h.inLookup),
                unsigned(h.stopInLookup), unsigned(h.differs), unsigned(h.rejected), unsigned(h.backoffs),
                unsigned(h.sitOut), unsigned(h.outside), s_hudDisabled ? " (off)" : "");
}


// lockedCall's gate for Direct3D methods (winapp.cpp): the display thread calls them without the execution lock
// (nothing else calls Direct3D while it runs: the game thread waits for the barrier first); true when done.
bool d3dGate(win32::WinApplication* app, x86::CPU& cpu, win32::MethodPtr method, reg32 target)
{
    if (onDisplayThread(cpu) && s_display->unlocked)
    {
        if (__builtin_expect(s_inHud, 0))
            hudProbeCall(app, cpu, method, target);
        else
            method(app, cpu);
        return true;
    }
    if (__builtin_expect(s_inRunner, 0) && cpu.efs == s_gameBlock)
    {
        method(app, cpu);   // the HUD runner (side producer, no execution lock)
        return true;
    }
    if (s_running.load(std::memory_order_acquire) && cpu.efs == s_gameBlock)
    {
        ++s_ov.d3d;
        for (unsigned i = 0; i < 8; ++i)
            if (s_ov.d3dCalls[i] == target || !s_ov.d3dCalls[i])
            {
                s_ov.d3dCalls[i] = target;
                ++s_ov.d3dCallN[i];
                break;
            }
        barrier(app, cpu, 0xd3d);
        // The method runs here (as lockedCall would next: the game thread holds the lock again), so that its entry
        // (d3d9.cpp noteMethod) names the guest code that called it.
        method(app, cpu);
        const reg32 caller = win32::d3d9::g_methodCaller;
        for (unsigned i = 0; i < 8; ++i)
            if ((s_ov.d3dCallers[i] == caller && s_ov.d3dCallerTarget[i] == target) || !s_ov.d3dCallerN[i])
            {
                s_ov.d3dCallers[i] = caller;
                s_ov.d3dCallerTarget[i] = target;
                ++s_ov.d3dCallerN[i];
                break;
            }
        return true;
    }
    return false;
}

}

// The HUD body 0x5915d0 (census.cpp native): true when it ran here (hud_side).
bool hudBody(win32::WinApplication* app, x86::CPU& cpu)
{
    if (s_hudAhead)
    {
        if (s_display && s_display->unlocked && onDisplayThread(cpu))
            return hudAheadAtHud(app, cpu);
        s_hudSnapValid = false;     // the HUD ran elsewhere: the next runner waits for a new snapshot
    }
    if (s_hudSide != 1)
        return false;
    if (!win32::d3d9::bridge::sideBegin(&hudSideStopSameThread, true))
    {
        ++s_hudSideRefused;
        return false;
    }
    sub_5915d0_guest(app, cpu);
    win32::d3d9::bridge::sideEnd();
    win32::d3d9::bridge::sideSplice();
    return true;
}

// The HUD body 0x5915d0 (census.cpp native) on the display thread: hud_probe's timing and call counts.
bool hudProbeBegin(const x86::CPU& cpu, uint32_t& t0)
{
    if (!s_hudProbe || !onDisplayThread(cpu))
        return false;
    s_inHud = true;
    t0 = pf::ticksUsLow();
    return true;
}

void hudProbeEnd(uint32_t t0)
{
    s_inHud = false;
    s_hudWords += s_hudRunWords;
    s_hudMaxWords = std::max(s_hudMaxWords, s_hudRunWords);
    s_hudRunWords = 0;
    s_hudUs.fetch_add(std::max<uint32_t>(1, pf::ticksUsLow() - t0), std::memory_order_relaxed);
    s_hudRuns.fetch_add(1, std::memory_order_relaxed);
}

// Present hooks (main.cpp): true on the display thread of the overlap, where the test bot's guest calls must not run
// (they go to the game thread's frame end instead, botAfterDisplay).
bool presentOnDisplayThread(const x86::CPU& cpu)
{
    return s_overlapOn && onDisplayThread(cpu);
}

void barrier(win32::WinApplication* app, x86::CPU& cpu, reg32 site)
{
    if (s_inRunner || !s_running.load(std::memory_order_acquire) || cpu.efs != s_gameBlock)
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
        if (s_hudAhead)
            hudAheadRun(app, cpu);
        // This core is idle until the display call ends: the render thread, which stands behind the display thread
        // on core 1, may use it (platform/corelend.h). Only at the frame end, the wait of every race frame.
        const bool lend = site == 0x726310;
        if (lend)
            pf::corelend::lend(true);
        for (uint32_t slow = 1; !d.done->waitFor(2000); ++slow)
            if (slow <= 3)
                pf::logInfo("display_overlap: the game thread waits %u s at 0x%06x for the display call",
                            unsigned(slow * 2), unsigned(site));
        if (lend)
            pf::corelend::lend(false);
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
    const uint32_t ranUs = d.runUs.exchange(0, std::memory_order_relaxed);
    s_ov.runUs += ranUs;
    // One long wait (run hitch2: up to 309 ms while driving): how long the display call itself ran.
    static uint32_t s_longWaits = 0;
    if (us >= 150000 && ++s_longWaits <= 60)
        pf::logInfo("display_overlap: the game thread waited %.1f ms at 0x%06x for the display call, which ran %.1f ms",
                    us / 1000.0, unsigned(site), ranUs / 1000.0);
    noteBarrierSite(site, us);
    if (s_hudProbe)
        hudProbeFrame(site, us);
    if (s_releaseDeferred)
    {
        s_releaseDeferred = false;
        guestCall(app, cpu, &sub_725b40_guest);
    }
}

// The frame's time step [0xa996f8], which the display call reads for everything it animates by itself (the switches of
// blinking lights 0073a1f0, particles, rain, scrolling textures). The world update sets it (006a25f0, only while
// [0xa62f0c] is 1, which it clears); MainLoop's frame end 006a2610, after the display call, adds it to the game clock,
// clears it and sets [0xa62f0c]. With the overlap the display call still runs at the frame end and often read 0: its
// clocks got about half the time and stood for up to 5.7 s (runs bl1, bl2; user: the lamps on the bend signs blink,
// then stop). So the frame end leaves the step in place while the call runs, and it is cleared after the barrier: the
// game thread's own readers (FEManager::Update) see what they saw before. A frame without a world update (about 1 in
// 25) starts with 0, as in the original. Setting display_step (default on).
const reg32 WorldStep = 0x00a996f8, WorldStepUsed = 0x00a62f0c;
bool s_stepCall = false;    // game thread: this frame's call started early (s_started ends at 0x699230, before 006a2610)
bool s_stepKept = false;    // game thread: [0xa996f8] is to be cleared after the barrier

bool keepWorldStep()
{
    static pf::LazyBool s_on;
    return s_on.get("display_step", true);
}

void worldStepStart()
{
    s_stepCall = true;
    ++(rc::ld32(WorldStepUsed) == 0 ? s_stepEarly : s_stepLate);
}

// Game thread: MainLoop's call of 006a2610.
void worldStepEnd(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!s_overlap || !s_stepCall || !keepWorldStep())
    {
        sub_6a2610_guest(app, cpu);
        return;
    }
    const reg32 step = rc::ld32(WorldStep);
    sub_6a2610_guest(app, cpu);
    rc::st32(WorldStep, step);
    s_stepKept = true;
}

// Game thread, after the barrier: the display call is done.
void worldStepDone()
{
    if (s_stepKept)
        rc::st32(WorldStep, 0);
    s_stepKept = s_stepCall = false;
}

// Game thread, after a call MainLoop made (frame_parts.cpp natives; depth 0): starts the frame's display call.
// The test bot's guest calls (main.cpp botFrame) run outside every MainLoop part, at depth 0. One of them, JumpToSafeHouse
// 0x64b800, runs the game's loading pump 0x6b7890, which calls FEManager::Update and then the frame render 0x7311b0
// itself: a display call started from that FEManager::Update drew the same frame beside the pump's own render, and the
// display thread called through the cleared current wrapper [0xab0ba4] in 0x722090 (career run lsoak 2026-12-22, core
// dump). The game's own uses of the pump are inside a part (depth 1 or more) and never start a call.
int s_holdStarts = 0;       // game thread

void holdStarts(int delta)
{
    s_holdStarts += delta;
}

void afterMainLoopCall(win32::WinApplication* app, x86::CPU& cpu, reg32 address)
{
    if (!s_overlap || address != (s_start == 0 ? 0x5bb510u : 0x521fe0u))
        return;
    if (s_holdStarts > 0)
        return;
    if (s_started || s_running.load(std::memory_order_acquire) || !frameparts::isGame(cpu) || frameparts::depth() != 0)
        return;
    if (rc::ld32(GameFlowState) != 6 || rc::ld8(SkipDisplay) != 0 || !app->holdsContext(cpu)
        || app->contextDepth() != 1 || cpu.terminate)
    {
        ++s_ov.notStarted;
        s_hudSnapValid = false;     // hud_ahead: values of another flow (menus, loading, a new race)
        if (s_bufferQueueMode != BufferQueueOff)
            win32::d3d9::bridge::setBufferQueue(false);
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
    worldStepStart();
    hudAheadFrameStart();
    s_gameBlock = cpu.efs;
    // The game thread's calls to runtime code go through lockedCall's gate while the call runs.
    app->setUnlocked(cpu.efs, true);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (__builtin_expect(s_probeUs > 0, 0))
        probeFrame();
    if (s_bufferQueueMode != BufferQueueOff)
        bufferQueueFrame();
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
        worldStepDone();
        s_started = false;
        overlapLine(app, pf::ticksUsLow());
        botAfterDisplay(app, cpu);
        return false;
    case 0x5bb510:
        // A started call whose frame did not reach its end (another flow): wait for it.
        if (s_started)
        {
            barrier(app, cpu, 0x5bb510);
            worldStepDone();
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
    if (!s_overlap || s_inRunner)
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
    s_reflInterval = std::min(std::max(pf::Config::getInt("road_reflection_interval", 1), 1), 8);
    if (s_reflInterval > 1)
        pf::logInfo("display_thread: road reflection drawn every %d frames (road_reflection_interval)", s_reflInterval);
    s_hudProbe = s_overlapOn && pf::Config::getBool("hud_probe", false);
    s_probeUs = s_overlapOn ? std::min(std::max(pf::Config::getInt("delay_probe", 0), 0), 20000) : 0;
    if (s_overlapOn)
    {
        const std::string queue = pf::Config::getString("buffer_queue", "on");
        s_bufferQueueMode = queue == "on" ? BufferQueueOn : queue == "ab" || queue == "ab2" ? BufferQueueTurns
                                                                                            : BufferQueueOff;
        s_bufferQueueTurn = queue == "on" || queue == "ab2";
    }
    s_hudSide = pf::Config::getInt("hud_side", 0);
    s_hudAhead = s_overlapOn && pf::Config::getBool("hud_ahead", true);
    s_hudStrict = pf::Config::getBool("hud_ahead_strict", true);
    if (s_hudAhead)
    {
        hudAheadSetup();
        flushoffload::ensureLookupLock();
    }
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

// region_stress (test only): a host thread that, from the start of every plan 007a4680 until 0.3 ms after it, moves entries
// of the second list (0xb69ce0) to its front, one per hold of the lock, as 007a0590 does on the display thread; then it
// checks the ring. With region_plan_lock=off the moves meet the plan's own. (Moving all the time from a low priority
// thread met nothing in 400 s: run rs0, 2026-12-30.)
pf::Semaphore* s_stressGo = nullptr;
std::atomic<bool> s_planning{false};

int regionStressEntry(void*)
{
    const reg32 Head = 0x00b69ce0, GameFlow = 0x00a99bbc;
    uint32_t seed = 1, plans = 0, moves = 0, during = 0, met = 0;
    for (;;)
    {
        s_stressGo->wait();
        if (rc::ld32(GameFlow) != 6 || rc::ld32(Head) < 0x10000)
            continue;
        ++plans;
        const uint32_t before = during;
        uint32_t ended = 0;
        const uint32_t start = pf::ticksUsLow();
        for (;;)
        {
            const uint32_t now = pf::ticksUsLow();
            const bool planning = s_planning.load(std::memory_order_acquire);
            if (planning)
                ended = 0;
            else if (!ended)
                ended = now | 1;
            if ((ended && now - ended > 300) || now - start > 20000)
                break;
            s_regionLock.lock();
            seed = seed * 1664525u + 1013904223u;
            reg32 node = rc::ld32(Head);
            for (unsigned k = (seed >> 24) & 7; k && node != Head && win32::MemMap::isGuestRange(node, 8); --k)
                node = rc::ld32(node);
            if (node != Head && win32::MemMap::isGuestRange(node, 8))
            {
                const reg32 next = rc::ld32(node), previous = rc::ld32(node + 4);
                rc::st32(previous, next);
                rc::st32(next + 4, previous);
                const reg32 first = rc::ld32(Head);
                rc::st32(Head, node);
                rc::st32(first + 4, node);
                rc::st32(node + 4, Head);
                rc::st32(node, first);
                ++moves;
                during += s_planning.load(std::memory_order_acquire) ? 1 : 0;
            }
            s_regionLock.unlock();
        }
        met += during != before ? 1 : 0;
        bool good = true;
        reg32 count = 0;
        s_regionLock.lock();
        for (reg32 at = Head; good; )
        {
            const reg32 next = rc::ld32(at);
            good = win32::MemMap::isGuestRange(next, 8) && rc::ld32(next + 4) == at && ++count < 8192;
            at = next;
            if (at == Head)
                break;
        }
        s_regionLock.unlock();
        if (!good)
        {
            pf::logError("region_stress: the ring at 0xb69ce0 is broken after %u entries (plan %u, %u met by moves; %u "
                         "moves, %u of them during a plan)", unsigned(count), unsigned(plans), unsigned(met),
                         unsigned(moves), unsigned(during));
            return 0;
        }
        if (plans % 20 == 0)
            pf::logInfo("region_stress: ring whole, %u entries; %u plans, %u met by moves; %u moves, %u of them during a "
                        "plan", unsigned(count), unsigned(plans), unsigned(met), unsigned(moves), unsigned(during));
    }
}

bool regionPlanLock()
{
    static const bool s_planLock = []
    {
        if (pf::Config::getBool("region_stress", false))
        {
            s_stressGo = new pf::Semaphore("region_stress", 0);
            (new pf::Thread("region_stress", &regionStressEntry, nullptr, 64, 32 * 1024, pf::Thread::Cpu2))->start();
        }
        return pf::Config::getBool("region_plan_lock", true);
    }();
    return s_planLock;
}
}
}

// The streamer's plan 007a4680 (game thread, at every change of the road section) has its own copy of 007a0590 in it
// (007a4798..007a4847) and moves the entry to the front without a call the natives below could lock. The display call
// searched the list meanwhile: run ln4 (2026-12-30) hung with the game thread 100 % in 007a0590, the ring without its
// head. The whole plan runs under the lock: it calls only guest maths and list code (0079a220, 0079e8f0, 007a2fc0),
// nothing that waits. 007a0370 only reads the first list, but misses an entry that moves meanwhile. Neither is on the
// generator's list of natives, so the linker sends their callers here (--wrap in CMakeLists.txt).
extern "C"
{
void __real__ZN4nfsc10sub_7a4680EPN5win3214WinApplicationERN3x863CPUE(win32::WinApplication* app, x86::CPU& cpu);
void __real__ZN4nfsc10sub_7a0370EPN5win3214WinApplicationERN3x863CPUE(win32::WinApplication* app, x86::CPU& cpu);

void __wrap__ZN4nfsc10sub_7a4680EPN5win3214WinApplicationERN3x863CPUE(win32::WinApplication* app, x86::CPU& cpu)
{
    const bool lock = display::regionPlanLock();
    if (display::s_stressGo)
    {
        display::s_planning.store(true, std::memory_order_release);
        display::s_stressGo->post();
    }
    if (lock)
        display::regionCall(app, cpu, &__real__ZN4nfsc10sub_7a4680EPN5win3214WinApplicationERN3x863CPUE);
    else
        __real__ZN4nfsc10sub_7a4680EPN5win3214WinApplicationERN3x863CPUE(app, cpu);
    display::s_planning.store(false, std::memory_order_release);
}

void __wrap__ZN4nfsc10sub_7a0370EPN5win3214WinApplicationERN3x863CPUE(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!display::regionPlanLock())
        return __real__ZN4nfsc10sub_7a0370EPN5win3214WinApplicationERN3x863CPUE(app, cpu);
    display::regionCall(app, cpu, &__real__ZN4nfsc10sub_7a0370EPN5win3214WinApplicationERN3x863CPUE);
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
