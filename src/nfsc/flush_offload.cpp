// Carbon's draw-list flush 0x00727230 on a worker core (NFSUG2_VITA's offload idea, v0.8.5).
//
// The renderer queues visible meshes into a list (8-byte entries at [0xb1db90], count [0xab0bf0]; each entry's first
// word indexes the 0x68-byte record table at 0xab2780), sorts it (0072bc30) and flushes it: 0x00727230 walks the list,
// switches the effect wrapper [0xab0ba4] (guest C++ objects whose methods set the shader constants: 0071e660,
// 00729320, 00727930, ...), sets lights, streams and indices and draws; each drawn record's node goes back to the
// pool [0xab09ac]; at the end the list and record counts are 0. The main view flushes three times (0072e5b0), ~10 ms
// of a ~40 ms frame (run fps10). Plan (docs/STATUS.md, 2026-12-02): 1 the flush on a worker while the game thread
// waits (this file: proves guest code on another core); 2 a device clone recording into a segment spliced into the
// frame; 3 the flush's globals relocated per context by the generator; 4 the game thread continues.
//
// Stage 1. Setting flush_offload (default off): on, the flush runs on a host thread on core 3 with its own guest
// CPU, thread block and stack and without the execution lock; the game thread holds the lock and waits, so nothing
// runs beside it yet.

#include <lib/memmap.h>
#include <lib/scheduler.h>
#include <lib/teb.h>
#include <lib/thread.h>
#include <lib/winapp.h>
#include <winapi/d3d9_native.h>
#include <platform/config.h>
#include <platform/cores.h>
#include <platform/log.h>
#include <platform/sync.h>
#include <platform/time.h>
#include <recomp.h>
#include <x86.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace nfsc
{

void sub_727230_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

using x86::reg32;

const reg32 Flush = 0x00727230;

struct Worker
{
    win32::WinApplication* app = nullptr;
    x86::CPU cpu;
    reg32 stackTop = 0;
    pf::Thread* thread = nullptr;
    pf::Semaphore* go = nullptr;
    pf::Semaphore* done = nullptr;
    uint32_t fpscr = 0;
    uint16_t fpuControl = 0;
    // Counters for the 10 s log line.
    uint32_t jobs = 0, waitUs = 0, runUs = 0;
};

Worker* s_worker = nullptr;
bool s_on = false;

// Setting d3d_defer (default off): the game thread's Direct3D and effect calls wait on the queue thread
// (d3d9_native.cpp deferral, UG1VITA's flush_async) from the first flush on; Present runs at once.
bool s_defer = false;
bool s_deferOpen = false;
const reg32 DevicePointer = 0x00ab0abc;

void deferStatsLine()
{
    namespace br = win32::d3d9::bridge;
    static uint32_t s_since = 0;
    const uint32_t now = pf::ticksUsLow();
    if (!s_since)
        s_since = now;
    if (now - s_since < 10000000u)
        return;
    s_since = now;
    const br::DeferStats st = br::takeDeferStats();
    char sites[512];
    size_t at = 0;
    sites[0] = 0;
    for (uint32_t i = 0; i < br::DeferSiteCount && at < sizeof(sites) - 64; ++i)
        if (st.sites[i].count)
            at += size_t(snprintf(sites + at, sizeof(sites) - at, " %s %u/%.1fms", br::drainSiteName(st.sites[i].address),
                                  unsigned(st.sites[i].count), double(st.sites[i].us) / 1000.0));
    pf::logInfo("d3d_defer: %u calls (%u KB), queue ran %.0f ms; %u drains waited %.0f ms (%u in window), %u fallbacks, "
                "%u mismatches, %u deletes; drains by site:%s", unsigned(st.calls), unsigned(st.words / 256),
                double(st.runUs) / 1000.0, unsigned(st.drains), double(st.waitUs) / 1000.0,
                unsigned(st.windowDrains), unsigned(st.fallbacks), unsigned(st.mismatches), unsigned(st.deletes),
                sites);
    for (uint32_t i = 0; i < br::DeferOpCount; ++i)
        if (st.errors[i])
            pf::logInfo("d3d_defer: %u queued %s calls returned 0x%08x", unsigned(st.errors[i]), br::deferOpName(i),
                        unsigned(st.errorCodes[i]));
}

void openDefer(win32::WinApplication* app, x86::CPU& cpu)
{
    s_deferOpen = win32::d3d9::bridge::deferBegin(app, cpu, app->getMemory<reg32>(DevicePointer));
    pf::logInfo("d3d_defer: %s", s_deferOpen ? "the game thread's calls go to the queue thread"
                                             : "the queue window did not open");
    if (!s_deferOpen)
        s_defer = false;
}

// Frame timing (flush_timing): where the flushes sit in the frame, to size what a worker can overlap.
struct FrameTiming
{
    uint32_t firstUs = 0, busyUs = 0, calls = 0;      // this frame: first flush entry, time in flushes, calls
    uint32_t lastPresentUs = 0;
    uint32_t endUs = 0, freeUs = 0;                     // last flush end; game work after flushes before a d3d call
    uint64_t freeSum = 0;
    uint64_t frames = 0, frameUs = 0, beforeUs = 0, flushUs = 0, afterUs = 0, callSum = 0;
    uint32_t sinceUs = 0;
};
FrameTiming s_frame;
bool s_timing = false;

inline uint32_t readFpscr()
{
    uint32_t v;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(v));
    return v;
}

inline void writeFpscr(uint32_t v)
{
    __asm__ volatile("vmsr fpscr, %0" : : "r"(v));
}

int workerEntry(void* argument)
{
    Worker& w = *static_cast<Worker*>(argument);
    win32::WinApplication& app = *w.app;
    // A thread block and stack of its own, as WinApplication::runThread makes them, without the execution lock.
    win32::MemMap* block = new win32::MemMap(win32::teb::Size, win32::MemMap::Low);
    win32::MemMap* stack = new win32::MemMap(256 * 1024, win32::MemMap::Low);
    const reg32 fs = block->getBlockStart();
    w.stackTop = stack->getBlockStart() + stack->getBlockSize();
    memset(&app.getMemory<x86::reg8>(fs), 0, win32::teb::Size);
    w.cpu.init(fs, Flush);
    app.getMemory<reg32>(fs + win32::teb::ExceptionList) = 0xffffffff;
    app.getMemory<reg32>(fs + win32::teb::StackBase) = w.stackTop;
    app.getMemory<reg32>(fs + win32::teb::StackLimit) = stack->getBlockStart();
    app.getMemory<reg32>(fs + win32::teb::Self) = fs;
    app.getMemory<reg32>(fs + win32::teb::ProcessId) = win32::teb::GuestProcessId;
    app.getMemory<reg32>(fs + win32::teb::ThreadId) = win32::Thread::currentThreadId();
    app.getMemory<win32::Mutex*>(fs + win32::teb::HostLock) = nullptr;
    app.getMemory<win32::ThreadControl*>(fs + win32::teb::HostControl) = win32::scheduler::currentControl();
    pf::logInfo("flush_offload: worker ready, thread block 0x%08x, stack top 0x%08x", unsigned(fs),
                unsigned(w.stackTop));
    for (;;)
    {
        w.go->wait();
        writeFpscr(w.fpscr);
        w.cpu.fpu.init();
        w.cpu.fpu.control.word = w.fpuControl;
        w.cpu.terminate = false;
        w.cpu.esp = w.stackTop - 16;
        app.getMemory<reg32>(w.cpu.esp) = 0;    // return address slot
        sub_727230_guest(&app, w.cpu);
        w.done->post();
    }
}

void start(win32::WinApplication& app)
{
    Worker* w = new Worker();
    w->app = &app;
    w->go = new pf::Semaphore("flush_go", 0);
    w->done = new pf::Semaphore("flush_done", 0);
    const int mask = pf::cores::core3Waited() ? pf::Thread::Cpu3 : pf::Thread::Cpu1;
    w->thread = new pf::Thread("flush_worker", &workerEntry, w, pf::Thread::PriorityHigh, 128 * 1024, mask);
    w->thread->start();
    s_worker = w;
    pf::logInfo("flush_offload: the draw-list flush 0x%08x runs on a worker (core %d), stage 1: the game waits",
                unsigned(Flush), mask == pf::Thread::Cpu3 ? 3 : 1);
}

}

namespace native
{

void sub_727230(win32::WinApplication* app, x86::CPU& cpu)
{
    if (__builtin_expect(s_defer, 0))
    {
        if (!s_deferOpen)
            openDefer(app, cpu);
        deferStatsLine();
    }
    if (!s_on || !s_worker)
    {
        const uint32_t t0 = pf::ticksUsLow();
        if (!s_frame.firstUs)
            s_frame.firstUs = t0;
        sub_727230_guest(app, cpu);
        s_frame.endUs = pf::ticksUsLow();
        s_frame.busyUs += s_frame.endUs - t0;
        ++s_frame.calls;
        return;
    }
    Worker& w = *s_worker;
    const uint32_t t0 = pf::ticksUsLow();
    w.fpscr = readFpscr();
    w.fpuControl = cpu.fpu.control.word;
    w.go->post();
    w.done->wait();
    const uint32_t t1 = pf::ticksUsLow();
    if (!s_frame.firstUs)
        s_frame.firstUs = t0;
    s_frame.busyUs += t1 - t0;
    s_frame.endUs = t1;
    ++s_frame.calls;
    ++w.jobs;
    w.waitUs += t1 - t0;
    if (w.cpu.terminate)
        cpu.terminate = true;
    // The flush returns 0 (xor eax, eax); ecx and edx are the caller's to lose.
    cpu.eax = 0;
    cpu.esp += 4;   // cdecl: pop the return address
    static uint32_t s_since = 0;
    if (!s_since)
        s_since = t1;
    if (t1 - s_since >= 10000000u)
    {
        pf::logInfo("flush_offload: %u flushes in 10 s, %.1f ms per flush round trip", unsigned(w.jobs),
                    w.jobs ? double(w.waitUs) / 1000.0 / w.jobs : 0.0);
        w.jobs = w.waitUs = 0;
        s_since = t1;
    }
}

}

// Gate hook (flush_timing): the first Direct3D or effect call after a flush ends the time a worker could overlap.
void timingGate(x86::CPU& cpu)
{
    RC_USE(cpu);
    if (s_frame.endUs)
    {
        s_frame.freeUs += pf::ticksUsLow() - s_frame.endUs;
        s_frame.endUs = 0;
    }
}

// Probe (flush_probe, with flush_offload): which Direct3D and effect methods the game thread calls after the first
// flush of a frame, and the effects both the worker's flushes and the game thread (after the first flush) use.
struct Probe
{
    std::set<reg32> workerFx, gameFx;                  // this frame
    std::map<std::string, uint32_t> gameMethods;       // since the last line
    std::map<reg32, uint32_t> workerSlots;              // worker calls by slot (names at the log line)
    std::map<std::string, uint32_t> sharedMethods;     // game-thread calls on effects the worker used this frame
    std::map<reg32, uint32_t> shared;                  // effect -> frames both used it
    uint32_t frames = 0;
};
Probe* s_probe = nullptr;

void probeGate(x86::CPU& cpu)
{
    timingGate(cpu);
    Worker* w = s_worker;
    if (!w)
        return;
    win32::WinApplication& app = *w->app;
    const char* name = app.getMethodName(cpu.ip);
    if (!name)
        name = "?";
    const bool fx = !strncmp(name, "ID3DXEffect::", 13);
    const reg32 self = app.getMemory<reg32>(cpu.esp + 4);
    Probe& p = *s_probe;
    if (&cpu == &w->cpu)
    {
        ++p.workerSlots[cpu.ip];
        if (fx)
            p.workerFx.insert(self);
        return;
    }
    if (!s_frame.firstUs)
        return;
    ++p.gameMethods[name];
    if (fx)
    {
        p.gameFx.insert(self);
        if (p.workerFx.count(self))
            ++p.sharedMethods[name];
    }
}

void probePresent()
{
    Probe& p = *s_probe;
    for (reg32 fx : p.gameFx)
        if (p.workerFx.count(fx))
            ++p.shared[fx];
    p.workerFx.clear();
    p.gameFx.clear();
    if (++p.frames < 250)
        return;
    std::vector<std::pair<uint32_t, std::string>> top;
    for (auto& m : p.gameMethods)
        top.push_back({m.second, m.first});
    std::sort(top.rbegin(), top.rend());
    std::string line;
    char buf[96];
    for (size_t i = 0; i < top.size() && i < 30; ++i)
    {
        snprintf(buf, sizeof(buf), " %s %.1f", top[i].second.c_str(), double(top[i].first) / p.frames);
        line += buf;
    }
    pf::logInfo("flush_probe: game-thread calls per frame after the first flush:%s", line.c_str());
    {
        std::map<std::string, uint32_t> byName;
        for (auto& m : p.workerSlots)
        {
            const char* n = s_worker->app->getMethodName(m.first);
            byName[n ? n : "?"] += m.second;
        }
        std::vector<std::pair<uint32_t, std::string>> wt;
        for (auto& m : byName)
            wt.push_back({m.second, m.first});
        std::sort(wt.rbegin(), wt.rend());
        line.clear();
        for (auto& m : wt)
        {
            snprintf(buf, sizeof(buf), " %s %.1f", m.second.c_str(), double(m.first) / p.frames);
            line += buf;
        }
        pf::logInfo("flush_probe: worker calls per frame:%s", line.c_str());
        p.workerSlots.clear();
    }
    line.clear();
    for (auto& m : p.shared)
    {
        snprintf(buf, sizeof(buf), " 0x%08x:%u", unsigned(m.first), unsigned(m.second));
        line += buf;
    }
    pf::logInfo("flush_probe: effects used by both in a frame (frames of %u):%s", unsigned(p.frames), line.c_str());
    line.clear();
    for (auto& m : p.sharedMethods)
    {
        snprintf(buf, sizeof(buf), " %s %.1f", m.first.c_str(), double(m.second) / p.frames);
        line += buf;
    }
    pf::logInfo("flush_probe: game-thread calls per frame on those effects:%s", line.c_str());
    p.gameMethods.clear();
    p.sharedMethods.clear();
    p.shared.clear();
    p.frames = 0;
}

// Present hook: the frame splits into before the first flush, the flushes, and the rest after the first flush
// (queueing of later views, HUD, front end, Present) that an asynchronous flush could run beside.
void flushOffloadPresent(win32::WinApplication* app)
{
    RC_USE(app);
    if (!s_timing)
        return;
    if (s_probe)
        probePresent();
    FrameTiming& f = s_frame;
    const uint32_t now = pf::ticksUsLow();
    if (f.lastPresentUs && f.firstUs)
    {
        const uint32_t frame = now - f.lastPresentUs;
        const uint32_t before = f.firstUs - f.lastPresentUs;
        ++f.frames;
        f.frameUs += frame;
        f.beforeUs += before;
        f.flushUs += f.busyUs;
        f.afterUs += frame - before - f.busyUs;
        f.callSum += f.calls;
        f.freeSum += f.freeUs;
    }
    f.lastPresentUs = now;
    f.firstUs = f.busyUs = f.calls = f.freeUs = 0;
    if (!f.sinceUs)
        f.sinceUs = now;
    if (now - f.sinceUs >= 10000000u && f.frames)
    {
        const double n = double(f.frames) * 1000.0;
        pf::logInfo("flush_timing: %u frames, %.1f ms per frame: %.1f before the first flush, %.1f in %.1f flushes, "
                    "%.1f other work after the first flush, of it %.1f after a flush before a d3d call", unsigned(f.frames),
                    f.frameUs / n, f.beforeUs / n, f.flushUs / n, double(f.callSum) / double(f.frames), f.afterUs / n,
                    f.freeSum / n);
        f.frames = f.frameUs = f.beforeUs = f.flushUs = f.afterUs = f.callSum = f.freeSum = 0;
        f.sinceUs = now;
    }
}

void installFlushOffload(win32::WinApplication& app)
{
    s_timing = pf::Config::getBool("flush_timing", false);
    const std::string mode = pf::Config::getString("d3d_defer", "off");
    if (mode == "thread" || mode == "inline" || mode == "on")
    {
        namespace br = win32::d3d9::bridge;
        const int core = pf::cores::core3Waited() ? 3 : 1;
        br::configureDeferral(mode == "inline" ? br::DeferInline : br::DeferThread, true, core,
                              pf::Thread::PriorityHigh + 6);
        br::setPresentAtOnce(true);
        s_defer = true;
        pf::logInfo("d3d_defer: %s mode, queue thread on core %d", mode.c_str(), core);
    }
    if (s_timing)
        win32::d3d9::bridge::g_gateHook = &timingGate;
    if (s_timing && pf::Config::getBool("flush_probe", false))
    {
        s_probe = new Probe();
        win32::d3d9::bridge::g_gateHook = &probeGate;
    }
    s_on = pf::Config::getBool("flush_offload", false);
    if (s_on)
        start(app);
}

}
