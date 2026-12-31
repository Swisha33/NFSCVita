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
#include <platform/timeline.h>
#include <recomp.h>
#include <x86.h>

#include <psp2/kernel/threadmgr.h>

#include "nfsc_reloc.h"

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
void sub_55cfd0_guest(win32::WinApplication* app, x86::CPU& cpu);
namespace display { extern std::atomic<int> g_probeQueueUs; }      // delay_probe (display_thread.cpp)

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
// Texture lookup 0x55cfd0 (hash cache 0xa8f208, most-recently-used pack list 0xa90084): one thread at a time while
// flush jobs run beside the game thread.
pf::LwMutex* s_lookupLock = nullptr;
// HUD ahead: the thread inside a lookup (tracked while s_lookupTrack), its depth (the owner's).
bool s_lookupTrack = false;
std::atomic<int> s_lookupOwner{0};
int s_lookupDepth = 0;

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
    br::logNativeDrains();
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
    // Per call index of the frame (0..7): time, count, return address of the last.
    uint64_t indexUs[8] = {}, indexCount[8] = {};
    reg32 indexCaller[8] = {};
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

namespace
{

// Globals probe (flush_globals_probe, flush on the game thread): which .data globals of the flush's call tree
// (work/flush_globals.py 727230 plus the effect-wrapper vtables, --follow) the game thread changes between two
// flushes, and which the flush changes.
const x86::reg32 s_probeGlobals[] = {
    0x00a4e298, 0x00a62f04, 0x00a650e0, 0x00a650e4, 0x00a651a4, 0x00a6523c, 0x00a65370, 0x00a65398,
    0x00a6b980, 0x00a6c204, 0x00a6c208, 0x00a6c210, 0x00a6c214, 0x00a6c224, 0x00a6c228, 0x00a71258,
    0x00a84a10, 0x00a84b24, 0x00a84c18, 0x00a84c20, 0x00a84c24, 0x00a84c28, 0x00a84c2c, 0x00a84c30,
    0x00a84c60, 0x00a84cdf, 0x00a85340, 0x00a85344, 0x00a85348, 0x00a8534c, 0x00a85350, 0x00a85368,
    0x00a8536c, 0x00a85370, 0x00a85374, 0x00a85384, 0x00a8539c, 0x00a853a0, 0x00a87dd9, 0x00a8f208,
    0x00a8f608, 0x00a8fa08, 0x00a8faa8, 0x00a8ff5c, 0x00a8ffb0, 0x00a90084, 0x00a921b4, 0x00a996f8,
    0x00a99720, 0x00a99bbc, 0x00a99c3c, 0x00a99c60, 0x00ab08f4, 0x00ab0920, 0x00ab0954, 0x00ab095c,
    0x00ab09ac, 0x00ab09d0, 0x00ab09e4, 0x00ab09e8, 0x00ab0abc, 0x00ab0af0, 0x00ab0b88, 0x00ab0b8c,
    0x00ab0b98, 0x00ab0ba4, 0x00ab0bb4, 0x00ab0bb8, 0x00ab0bec, 0x00ab0bf0, 0x00ab0bf8, 0x00ab0c04,
    0x00ab0c0c, 0x00ab2780, 0x00b1db70, 0x00b1db78, 0x00b1db7c, 0x00b1db80, 0x00b1db84, 0x00b1db88,
    0x00b1db90, 0x00b1def0, 0x00b1df44, 0x00b1df48, 0x00b1df4c, 0x00b1df54, 0x00b1df60, 0x00b1df64,
    0x00b1f2e4, 0x00b1f2e8, 0x00b4295c, 0x00b42ea8, 0x00b43030, 0x00b4303c, 0x00b47a90, 0x00b4af10,
    0x00b4cfa8, 0x00b4cfac, 0x00b4cfb0, 0x00b4cfb4, 0x00b77f34
};
const uint32_t ProbeGlobalCount = sizeof(s_probeGlobals) / sizeof(s_probeGlobals[0]);
struct GlobalsProbe
{
    reg32 atEnd[ProbeGlobalCount] = {}, atStart[ProbeGlobalCount] = {};
    uint32_t byGame[ProbeGlobalCount] = {}, byFlush[ProbeGlobalCount] = {};
    bool haveEnd = false;
    uint32_t flushes = 0;
};
GlobalsProbe* s_globals = nullptr;

void globalsBefore(win32::WinApplication* app)
{
    GlobalsProbe& g = *s_globals;
    for (uint32_t i = 0; i < ProbeGlobalCount; ++i)
    {
        g.atStart[i] = app->getMemory<reg32>(s_probeGlobals[i]);
        if (g.haveEnd && g.atStart[i] != g.atEnd[i])
            ++g.byGame[i];
    }
}

void globalsAfter(win32::WinApplication* app)
{
    GlobalsProbe& g = *s_globals;
    for (uint32_t i = 0; i < ProbeGlobalCount; ++i)
    {
        g.atEnd[i] = app->getMemory<reg32>(s_probeGlobals[i]);
        if (g.atEnd[i] != g.atStart[i])
            ++g.byFlush[i];
    }
    g.haveEnd = true;
    if (++g.flushes % 1500 != 0)
        return;
    std::string game, flush;
    char buf[32];
    for (uint32_t i = 0; i < ProbeGlobalCount; ++i)
    {
        if (g.byGame[i])
        {
            snprintf(buf, sizeof(buf), " %06x:%u", unsigned(s_probeGlobals[i]), unsigned(g.byGame[i]));
            game += buf;
        }
        if (g.byFlush[i])
        {
            snprintf(buf, sizeof(buf), " %06x:%u", unsigned(s_probeGlobals[i]), unsigned(g.byFlush[i]));
            flush += buf;
        }
    }
    pf::logInfo("flush_globals: of %u flushes, changed between flushes:%s", unsigned(g.flushes), game.c_str());
    pf::logInfo("flush_globals: changed by flushes:%s", flush.c_str());
}

}

struct Async;
extern Async* s_async;
void submitAsync(win32::WinApplication* app, x86::CPU& cpu);

namespace native
{

void sub_55cfd0(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!s_lookupLock)
        return sub_55cfd0_guest(app, cpu);
    s_lookupLock->lock();
    if (__builtin_expect(s_lookupTrack, 0) && s_lookupDepth++ == 0)
        s_lookupOwner.store(sceKernelGetThreadId(), std::memory_order_relaxed);
    sub_55cfd0_guest(app, cpu);
    if (__builtin_expect(s_lookupTrack, 0) && s_lookupDepth > 0 && --s_lookupDepth == 0)
        s_lookupOwner.store(0, std::memory_order_relaxed);
    s_lookupLock->unlock();
}

void sub_727230(win32::WinApplication* app, x86::CPU& cpu)
{
    if (__builtin_expect(s_defer, 0))
    {
        if (!s_deferOpen)
            openDefer(app, cpu);
        deferStatsLine();
        if (s_async && s_deferOpen && win32::d3d9::bridge::deferringFrame(cpu))
            return submitAsync(app, cpu);
    }
    if (!s_on || !s_worker)
    {
        const uint32_t t0 = pf::ticksUsLow();
        if (!s_frame.firstUs)
            s_frame.firstUs = t0;
        const reg32 caller = app->getMemory<reg32>(cpu.esp);
        if (s_globals)
            globalsBefore(app);
        sub_727230_guest(app, cpu);
        if (s_globals)
            globalsAfter(app);
        s_frame.endUs = pf::ticksUsLow();
        if (s_frame.calls < 8)
        {
            s_frame.indexUs[s_frame.calls] += s_frame.endUs - t0;
            ++s_frame.indexCount[s_frame.calls];
            s_frame.indexCaller[s_frame.calls] = caller;
        }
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

// ---- Asynchronous flush (flush_offload=async, with d3d_defer) ----
//
// The flush is queued as a guest job on the Direct3D queue thread (bridge::queueGuestCall), after the calls the game
// thread queued before it and before the ones it queues later, so device and effect calls stay in order and only the
// queue thread runs them. The job's CPU has relocation offsets (generate.py RELOC_GROUPS): in the flush's call tree
// the relocated globals are the job context's copies, made when the job was queued. The game thread does what the
// flush's end does to its copies (counts, current wrapper and index buffer 0) and forgets the caches both use
// (71e660's texture and material, 7234a0's), so its next draws set their state again after the job's in queue order.
// The flush returns each drawn record's node to the pool [0xab09ac] (inline: next = head, head = node, count - 1); the
// job frees into a private pool header, whose chain the game thread links into the pool once the job ran. Present
// drains the queue (setPresentAtOnce): every job of a frame ends before its Present.

const reg32 RecordTable = 0x00ab2780, RecordSize = 0x68, RecordCapacity = 0x1000;
const reg32 RecordCount = 0x00ab0bf0, ListCount = 0x00ab0bec, ListPointer = 0x00b1db90, PoolPointer = 0x00ab09ac;
const reg32 CurrentWrapper = 0x00ab0ba4, CurrentIndices = 0x00ab0bb8, CurrentDraw = 0x00ab0bb4;
const reg32 PoolHead = 0x10, PoolCount = 0x18, PoolHeaderBytes = 0x40;
const reg32 Forgotten = 0xdeadbee0;
// The per-view blocks 0xb47a90 + 0x1e0 * view (camera position +0x40, view matrix +0x100, projection +0x140), read
// through 0073eae0 only. The game thread sets them up for the next views while queued jobs still draw (flush_check:
// a fifth of the jobs saw their view's block rewritten before they started; cars drawn with the reflection camera
// inside the car, wheels and a ghost body off the car), so each job draws with a copy made when it was queued.
const reg32 ViewBlocks = 0x00b47a90, ViewBlockSize = 0x1e0, ViewBlockCount = (0x00b4af10 - 0x00b47a90) / 0x1e0;
// A skinned record's pose (+0x3c: matrices of 64 bytes, read by 00714cc0 when the record is drawn, 16 of them picked by
// the index bytes at +0x1e of its mesh entry, +0x1c) is the character's own, and the animation writes the next frame's
// into it while the job draws: single body parts of the start girl left her for one frame, 16 to 24 times per race
// intro (user; run bg2, debug_bone_check). Each job draws with the poses as they were when it was queued: every pose
// once, up to PoseMatrices matrices in all.
const reg32 RecordMesh = 0x1c, RecordEffectDraw = 0x20, RecordPose = 0x3c, MeshBoneIndices = 0x1e, MeshBoneCount = 16;
const uint32_t PoseMatrices = 512, PoseCount = 16;
// Caches both the job and the game thread use: forgotten on the game thread's side when a job is queued.
const reg32 ForgetOnSubmit[] = { 0x00ab0b88, 0x00ab0b8c, 0x00a651a4, 0x00b1f2e4, 0x00b1f2e8 };
const uint32_t TableGroup = 3;
// Relocation groups from 5 on are the HUD runner's (display_thread.cpp): jobs use those ranges live (offset 0).
const uint32_t JobGroups = 5;
static_assert(reloc::GroupCount >= JobGroups, "the flush's relocation groups");
const uint32_t MaxContexts = 4;

// Setting flush_check=on (diagnostics): the 64 bytes behind each record's pointer fields are hashed when the job is
// queued and again when it runs; changes are counted per field (data the game thread rewrote meanwhile).
const uint32_t CheckFields[] = { 0x1c, 0x24, 0x28, 0x2c, 0x30, 0x34, 0x38, 0x3c, 0x60 };
const uint32_t CheckFieldCount = sizeof(CheckFields) / sizeof(CheckFields[0]);
// The view (+0x2c) whole: its camera matrices lie deep inside (it reads +0x1774).
const uint32_t CheckBytes[CheckFieldCount] = { 64, 64, 64, 0x1780, 64, 64, 64, 64, 64 };
bool s_check = false;
std::atomic<uint32_t> s_checkChanged[CheckFieldCount];
std::atomic<uint32_t> s_checkEnd[CheckFieldCount];     // changed between submit and the job's end
std::atomic<uint32_t> s_checkTotal{0};
// Setting flush_fence (diagnostics): "render" (default) = the jobs of a frame end before the next render pass;
// "present" = already at its Present (every job ends before the game thread goes on: ~17 % fewer fps uncapped).
bool s_fenceAtPresent = false;
std::atomic<uint32_t> s_presentFences{0}, s_presentFenceUs{0};

uint32_t hash64(reg32 address, uint32_t bytes = 64)
{
    if (!address || !win32::MemMap::isGuestRange(address, bytes))
        return 0;
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < bytes; i += 4)
        h = (h ^ rc::ld32(address + i)) * 16777619u;
    return h;
}

// flush_check: the word offsets of the views (+0x2c) that change between submit and the job's end.
const uint32_t ViewCheckBytes = 0x1780;
std::atomic<uint32_t> s_viewWordChanged[ViewCheckBytes / 4];
std::atomic<uint32_t> s_viewSeen[8];
// flush_check: the main view (0xb4af10 + 0x80 * [[0xab08f4] + 4]) and its camera ([view + 0x6c]).
const uint32_t CamCheckBytes = 0x400;
const uint32_t PlatBytes = 0x1e0;
std::atomic<uint32_t> s_vwChanged[PlatBytes / 4], s_vwChangedStart[PlatBytes / 4], s_camChanged[CamCheckBytes / 4];
std::atomic<uint32_t> s_camSeen{0}, s_vwIndex{0};

struct Context
{
    std::vector<uint32_t> hashes;               // flush_check: per record and field
    std::vector<uint32_t> viewWords;            // flush_check: the first record's view at submit
    reg32 viewAt = 0;
    reg32 vwAt = 0, camAt = 0;
    uint32_t vw[PlatBytes / 4] = {}, cam[CamCheckBytes / 4] = {};
    reg32 platAt = 0;
    win32::MemMap* block = nullptr;
    reg32 groupAt[reloc::GroupCount] = {};      // copy of each group's span (the table group: its records)
    reg32 groupLo[reloc::GroupCount] = {};
    reg32 list = 0;                             // list copy, RecordCapacity entries of 8 bytes
    reg32 views = 0;                            // copy of the view blocks (ViewBlocks, ViewBlockCount)
    reg32 poses = 0;                            // copies of the skinned records' poses (PoseMatrices)
    reg32 pool = 0;                             // private pool header
    reg32 realPool = 0;                         // the pool its frees belong to
    reg32 fpscr = 0, fpuControl = 0;
    uint32_t recordCount = 0;
    std::atomic<int> running{0};                // queued until the job ran
    bool frees = false;                         // a chain to link into realPool
};

struct Async
{
    win32::WinApplication* app = nullptr;
    Context contexts[MaxContexts];
    uint32_t count = 2, next = 0;
    // The job CPU (queue thread).
    x86::CPU cpu;
    reg32 stackTop = 0;
    // Statistics for the 10 s line.
    uint32_t jobs = 0, waits = 0, waitUs = 0, submitUs = 0, records = 0, linked = 0, fences = 0, fenceUs = 0;
    std::atomic<uint32_t> runUs{0};
};
Async* s_async = nullptr;
Context* s_jobContext = nullptr;    // the context whose job runs (queue thread)
bool s_viewCopies = true;           // setting flush_view_copies (default on)
bool s_poseCopies = true;           // setting flush_pose_copies (default on)

// Setting flush_wrapper_check=on (diagnostics): the effect of every record's wrapper ([[record + 0x2c] + 0x44]) before a
// job is queued and before it runs. Career run cs36 (2026-12-29) crashed in 0071ecb0 on the queue thread: the wrapper
// 0xe007d0 held the float 0xbf68c550 there. A bad one is logged with its bytes and gets its last good effect back.
bool s_wrapperCheck = false;

struct KnownWrapper { reg32 wrapper, effect; };
KnownWrapper s_known[64];               // written at the queueing only (game thread)
std::atomic<uint32_t> s_knownCount{0};
std::atomic<int> s_pulseLogged{0};

// Any thread: every wrapper seen so far still has its effect (0 is a released one: a device reset). The first call after
// the damage names the step (where, value) it happened in; nothing is repaired here.
void pulseWrappers(const char* where, reg32 value)
{
    const uint32_t count = s_knownCount.load(std::memory_order_acquire);
    for (uint32_t k = 0; k < count; ++k)
    {
        const reg32 now = rc::ld32(s_known[k].wrapper + 0x44);
        if (now == s_known[k].effect || !now || s_pulseLogged.load(std::memory_order_relaxed) >= 40)
            continue;
        s_pulseLogged.fetch_add(1);
        bool running = false;
        for (uint32_t i = 0; s_async && i < s_async->count; ++i)
            running |= s_async->contexts[i].running.load(std::memory_order_acquire) != 0;
        pf::logError("wrapper_check: %s %08x: wrapper 0x%08x has effect 0x%08x (was 0x%08x), %s", where,
                     unsigned(value), unsigned(s_known[k].wrapper), unsigned(now), unsigned(s_known[k].effect),
                     running ? "a job is running" : "no job running");
        for (reg32 at = s_known[k].wrapper - 0x80; at < s_known[k].wrapper + 0x100; at += 32)
            pf::logInfo("wrapper_check:  %08x: %08x %08x %08x %08x %08x %08x %08x %08x", unsigned(at),
                        unsigned(rc::ld32(at)), unsigned(rc::ld32(at + 4)), unsigned(rc::ld32(at + 8)),
                        unsigned(rc::ld32(at + 12)), unsigned(rc::ld32(at + 16)), unsigned(rc::ld32(at + 20)),
                        unsigned(rc::ld32(at + 24)), unsigned(rc::ld32(at + 28)));
    }
}

void checkWrappers(win32::WinApplication* app, reg32 table, uint32_t n, bool queued)
{
    std::atomic<uint32_t>& s_count = s_knownCount;
    static std::atomic<uint32_t> s_logged{0};
    static reg32 s_vtable = 0;
    reg32 last = 0;
    for (uint32_t i = 0; i < n; ++i)
    {
        const reg32 wrapper = rc::ld32(table + i * RecordSize + 0x2c);
        if (!wrapper || wrapper == last)
            continue;
        last = wrapper;
        const bool readable = win32::MemMap::isGuestRange(wrapper, 0x100);
        const reg32 effect = readable ? rc::ld32(wrapper + 0x44) : 0;
        const reg32 vtable = effect && win32::MemMap::isGuestRange(effect, 4) ? rc::ld32(effect) : 0;
        if (!s_vtable && vtable)
            s_vtable = vtable;
        const uint32_t count = s_count.load(std::memory_order_acquire);
        uint32_t k = 0;
        while (k < count && s_known[k].wrapper != wrapper)
            ++k;
        if (vtable && vtable == s_vtable)
        {
            if (!queued)
                continue;
            if (k < count)
                s_known[k].effect = effect;
            else if (k < 64)
            {
                s_known[k] = KnownWrapper{ wrapper, effect };
                s_count.store(k + 1, std::memory_order_release);
                pf::logInfo("wrapper_check: wrapper %u at 0x%08x, effect 0x%08x", unsigned(k), unsigned(wrapper),
                            unsigned(effect));
            }
            continue;
        }
        if (s_logged.fetch_add(1) < 40)
        {
            pf::logError("wrapper_check: %s: record %u of %u, wrapper 0x%08x has effect 0x%08x (was 0x%08x)",
                         queued ? "queueing" : "running", unsigned(i), unsigned(n), unsigned(wrapper), unsigned(effect),
                         unsigned(k < count ? s_known[k].effect : 0));
            for (reg32 at = 0; readable && at < 0x100; at += 32)
                pf::logInfo("wrapper_check:  +%02x %08x %08x %08x %08x %08x %08x %08x %08x", unsigned(at),
                            unsigned(rc::ld32(wrapper + at)), unsigned(rc::ld32(wrapper + at + 4)),
                            unsigned(rc::ld32(wrapper + at + 8)), unsigned(rc::ld32(wrapper + at + 12)),
                            unsigned(rc::ld32(wrapper + at + 16)), unsigned(rc::ld32(wrapper + at + 20)),
                            unsigned(rc::ld32(wrapper + at + 24)), unsigned(rc::ld32(wrapper + at + 28)));
        }
        if (readable && k < count)
            app->getMemory<reg32>(wrapper + 0x44) = s_known[k].effect;
    }
}

// The pool node chain of a context's job, linked into its pool; game thread, job done.
void linkFrees(Context& c)
{
    if (!c.frees)
        return;
    win32::WinApplication& app = *s_async->app;
    const reg32 head = app.getMemory<reg32>(c.pool + PoolHead);
    const reg32 freed = reg32(-int32_t(app.getMemory<reg32>(c.pool + PoolCount)));
    if (head)
    {
        reg32 last = head;
        uint32_t n = 1;
        while (app.getMemory<reg32>(last) && n < 100000)
        {
            last = app.getMemory<reg32>(last);
            ++n;
        }
        app.getMemory<reg32>(last) = app.getMemory<reg32>(c.realPool + PoolHead);
        app.getMemory<reg32>(c.realPool + PoolHead) = head;
        app.getMemory<reg32>(c.realPool + PoolCount) -= freed;
        s_async->linked += n;
    }
    c.frees = false;
}

// Queue thread: the queued flush of context self.
void runJob(win32::WinApplication* app, x86::CPU& queueCpu)
{
    const uint32_t t0 = pf::ticksUsLow();
    if (const int spin = display::g_probeQueueUs.load(std::memory_order_relaxed))    // delay_probe (display_thread.cpp)
        while (int32_t(pf::ticksUsLow() - t0) < spin)
            ;
    Async& a = *s_async;
    const reg32 index = app->getMemory<reg32>(queueCpu.esp + 4);
    Context& c = a.contexts[index];
    x86::CPU& cpu = a.cpu;
    for (uint32_t g = 0; g < reloc::GroupCount; ++g)
        cpu.reloc[g] = g < JobGroups ? c.groupAt[g] - c.groupLo[g] : 0;
    cpu.fpu.init();
    cpu.fpu.control.word = uint16_t(c.fpuControl);
    cpu.terminate = false;
    cpu.esp = a.stackTop - 16;
    app->getMemory<reg32>(cpu.esp) = 0;
    if (s_check)
    {
        const reg32 table = c.groupAt[TableGroup];
        const uint32_t n = uint32_t(c.hashes.size() / CheckFieldCount);
        for (uint32_t i = 0; i < n; ++i)
            for (uint32_t f = 0; f < CheckFieldCount; ++f)
                if (hash64(rc::ld32(table + i * RecordSize + CheckFields[f]), CheckBytes[f]) != c.hashes[i * CheckFieldCount + f])
                    s_checkChanged[f].fetch_add(1, std::memory_order_relaxed);
        s_checkTotal.fetch_add(n, std::memory_order_relaxed);
        if (c.platAt)
            for (uint32_t w = 0; w < PlatBytes / 4; ++w)
                if (rc::ld32(c.platAt + w * 4) != c.vw[w])
                    s_vwChangedStart[w].fetch_add(1, std::memory_order_relaxed);
    }
    if (s_wrapperCheck)
    {
        pulseWrappers("before job", index);
        checkWrappers(app, c.groupAt[TableGroup], c.recordCount, false);
    }
    win32::d3d9::bridge::jobBegin();
    s_jobContext = &c;
    sub_727230_guest(app, cpu);
    s_jobContext = nullptr;
    win32::d3d9::bridge::jobEnd();
    if (s_wrapperCheck)
        pulseWrappers("after job", index);
    if (s_check)
    {
        const reg32 table = c.groupAt[TableGroup];
        const uint32_t n = uint32_t(c.hashes.size() / CheckFieldCount);
        for (uint32_t i = 0; i < n; ++i)
            for (uint32_t f = 0; f < CheckFieldCount; ++f)
                if (hash64(rc::ld32(table + i * RecordSize + CheckFields[f]), CheckBytes[f]) != c.hashes[i * CheckFieldCount + f])
                    s_checkEnd[f].fetch_add(1, std::memory_order_relaxed);
        if (c.platAt)
            for (uint32_t w = 0; w < PlatBytes / 4; ++w)
                if (rc::ld32(c.platAt + w * 4) != c.vw[w])
                    s_vwChanged[w].fetch_add(1, std::memory_order_relaxed);
        if (c.camAt)
            for (uint32_t w = 0; w < CamCheckBytes / 4; ++w)
                if (rc::ld32(c.camAt + w * 4) != c.cam[w])
                    s_camChanged[w].fetch_add(1, std::memory_order_relaxed);
        if (c.viewAt)
            for (uint32_t w = 0; w < ViewCheckBytes / 4; ++w)
                if (rc::ld32(c.viewAt + w * 4) != c.viewWords[w])
                    s_viewWordChanged[w].fetch_add(1, std::memory_order_relaxed);
    }
    if (cpu.terminate)
        pf::logError("flush_offload: a flush job ended with terminate");
    c.frees = true;
    c.running.store(0, std::memory_order_release);
    const uint32_t t1 = pf::ticksUsLow();
    a.runUs.fetch_add(t1 - t0, std::memory_order_relaxed);
    if (__builtin_expect(pf::timeline::recording(), 0))
        pf::timeline::span(pf::timeline::KindQueueJob, t0, t1, index);
    queueCpu.eax = 0;
}

void startAsync(win32::WinApplication& app)
{
    Async* a = new Async();
    a->app = &app;
    a->count = uint32_t(std::min(std::max(pf::Config::getInt("flush_contexts", 4), 1), int(MaxContexts)));
    s_check = pf::Config::getBool("flush_check", false);
    s_wrapperCheck = pf::Config::getBool("flush_wrapper_check", false);
    s_fenceAtPresent = std::string(pf::Config::getString("flush_fence", "render")) == "present";
    s_viewCopies = pf::Config::getBool("flush_view_copies", true);
    s_poseCopies = pf::Config::getBool("flush_pose_copies", true);
    // Group spans and the context layout.
    reg32 lo[reloc::GroupCount], hi[reloc::GroupCount];
    for (uint32_t g = 0; g < reloc::GroupCount; ++g)
    {
        lo[g] = 0xffffffffu;
        hi[g] = 0;
    }
    for (const reloc::Range& r : reloc::Ranges)
    {
        lo[r.group] = std::min(lo[r.group], r.lo);
        hi[r.group] = std::max(hi[r.group], r.hi);
    }
    uint32_t bytes = 0, at[reloc::GroupCount];
    for (uint32_t g = 0; g < reloc::GroupCount; ++g)
    {
        at[g] = bytes;
        if (g < JobGroups)
            bytes += (hi[g] - lo[g] + 15) & ~15u;
    }
    const uint32_t listAt = bytes, poolAt = listAt + RecordCapacity * 8;
    const uint32_t viewsAt = (poolAt + PoolHeaderBytes + 15) & ~15u;
    const uint32_t posesAt = (viewsAt + ViewBlockCount * ViewBlockSize + 15) & ~15u;
    bytes = posesAt + PoseMatrices * 64;
    for (uint32_t i = 0; i < a->count; ++i)
    {
        Context& c = a->contexts[i];
        c.block = new win32::MemMap(bytes, win32::MemMap::Low);
        const reg32 base = c.block->getBlockStart();
        memset(&app.getMemory<x86::reg8>(base), 0, bytes);
        for (uint32_t g = 0; g < reloc::GroupCount; ++g)
        {
            c.groupAt[g] = base + at[g];
            c.groupLo[g] = lo[g];
        }
        c.list = base + listAt;
        c.pool = base + poolAt;
        c.views = base + viewsAt;
        c.poses = base + posesAt;
    }
    // The job CPU: a thread block and stack of its own.
    win32::MemMap* block = new win32::MemMap(win32::teb::Size, win32::MemMap::Low);
    win32::MemMap* stack = new win32::MemMap(256 * 1024, win32::MemMap::Low);
    const reg32 fs = block->getBlockStart();
    a->stackTop = stack->getBlockStart() + stack->getBlockSize();
    memset(&app.getMemory<x86::reg8>(fs), 0, win32::teb::Size);
    a->cpu.init(fs, Flush);
    app.getMemory<reg32>(fs + win32::teb::ExceptionList) = 0xffffffff;
    app.getMemory<reg32>(fs + win32::teb::StackBase) = a->stackTop;
    app.getMemory<reg32>(fs + win32::teb::StackLimit) = stack->getBlockStart();
    app.getMemory<reg32>(fs + win32::teb::Self) = fs;
    app.getMemory<reg32>(fs + win32::teb::ProcessId) = win32::teb::GuestProcessId;
    app.getMemory<reg32>(fs + win32::teb::ThreadId) = win32::Thread::currentThreadId();
    app.getMemory<win32::Mutex*>(fs + win32::teb::HostLock) = nullptr;
    app.getMemory<win32::ThreadControl*>(fs + win32::teb::HostControl) = win32::scheduler::currentControl();
    if (!s_lookupLock)
        s_lookupLock = new pf::LwMutex("nfsc_texlookup", true);
    s_async = a;
    pf::logInfo("flush_offload: asynchronous flush jobs on the Direct3D queue, %u contexts of %u KB, %u relocated "
                "ranges in %u groups", unsigned(a->count), unsigned(bytes / 1024), unsigned(reloc::RangeCount),
                unsigned(reloc::GroupCount));
}

// Copies the poses of the n records in table (a job's copy) and points the records at them. A pose that no longer fits
// keeps its live matrices.
void copyPoses(win32::WinApplication* app, const Context& c, reg32 table, uint32_t n)
{
    struct Pose { reg32 from, to; uint32_t count; };
    Pose poses[PoseCount];
    uint32_t used = 0, matrices = 0, left = 0;
    for (int pass = 0; pass < 2; ++pass)
    {
        for (uint32_t i = 0; i < n; ++i)
        {
            const reg32 record = table + i * RecordSize;
            const reg32 from = rc::ld32(record + RecordPose);
            if (!from || rc::ld32(record + RecordEffectDraw))
                continue;
            uint32_t k = 0;
            while (k < used && poses[k].from != from)
                ++k;
            if (pass == 1)
            {
                if (k < used && poses[k].to)
                    rc::st32(record + RecordPose, poses[k].to);
                continue;
            }
            if (k == used)
            {
                if (used == PoseCount)
                {
                    ++left;
                    continue;
                }
                poses[used++] = Pose{ from, 0, 0 };
            }
            const x86::reg8* const indices = &app->getMemory<x86::reg8>(rc::ld32(record + RecordMesh) + MeshBoneIndices);
            for (uint32_t b = 0; b < MeshBoneCount; ++b)
                poses[k].count = std::max(poses[k].count, uint32_t(indices[b]) + 1);
        }
        if (!used)
            return;
        for (uint32_t k = 0; k < used && pass == 0; ++k)
        {
            if (matrices + poses[k].count > PoseMatrices
                || !win32::MemMap::isGuestRange(poses[k].from, poses[k].count * 64))
            {
                ++left;
                continue;
            }
            poses[k].to = c.poses + matrices * 64;
            memcpy(&app->getMemory<x86::reg8>(poses[k].to), &app->getMemory<x86::reg8>(poses[k].from), poses[k].count * 64);
            matrices += poses[k].count;
        }
    }
    static uint32_t s_most = 0, s_leftLogged = 0;
    if (matrices > s_most + 32 || (left && !s_leftLogged))
    {
        s_most = std::max(s_most, matrices);
        s_leftLogged |= left;
        pf::logInfo("flush_offload: %u poses copied for a job, %u matrices of %u; %u left live", unsigned(used),
                    unsigned(matrices), unsigned(PoseMatrices), unsigned(left));
    }
}

// Game thread: queues the flush the guest called (cpu: its call, return address at esp).
void submitAsync(win32::WinApplication* app, x86::CPU& cpu)
{
    Async& a = *s_async;
    const uint32_t t0 = pf::ticksUsLow();
    Context& c = a.contexts[a.next];
    a.next = (a.next + 1) % a.count;
    if (c.running.load(std::memory_order_acquire))
    {
        ++a.waits;
        win32::d3d9::bridge::drain();
        a.waitUs += pf::ticksUsLow() - t0;
    }
    for (uint32_t i = 0; i < a.count; ++i)
        if (!a.contexts[i].running.load(std::memory_order_acquire))
            linkFrees(a.contexts[i]);
    // The copies: the relocated ranges, the records, the list and the pool.
    for (const reloc::Range& r : reloc::Ranges)
        if (r.group != TableGroup && r.group < JobGroups)
            memcpy(&app->getMemory<x86::reg8>(c.groupAt[r.group] + (r.lo - c.groupLo[r.group])),
                   &app->getMemory<x86::reg8>(r.lo), r.hi - r.lo);
    const auto copyOf = [&](reg32 address) -> reg32& {
        for (const reloc::Range& r : reloc::Ranges)
            if (address >= r.lo && address < r.hi)
                return *&app->getMemory<reg32>(c.groupAt[r.group] + (address - c.groupLo[r.group]));
        pf::fatal("flush_offload: 0x%08x is not relocated", unsigned(address));
        static reg32 s_none = 0;
        return s_none;
    };
    uint32_t n = app->getMemory<reg32>(RecordCount);
    if (n > RecordCapacity)
        n = RecordCapacity;
    memcpy(&app->getMemory<x86::reg8>(c.groupAt[TableGroup]), &app->getMemory<x86::reg8>(RecordTable), n * RecordSize);
    c.recordCount = n;
    if (s_wrapperCheck)
        checkWrappers(app, c.groupAt[TableGroup], n, true);
    if (s_poseCopies)
        copyPoses(app, c, c.groupAt[TableGroup], n);
    if (s_check)
    {
        c.hashes.resize(size_t(n) * CheckFieldCount);
        for (uint32_t i = 0; i < n; ++i)
            for (uint32_t f = 0; f < CheckFieldCount; ++f)
                c.hashes[i * CheckFieldCount + f] = hash64(rc::ld32(RecordTable + i * RecordSize + CheckFields[f]), CheckBytes[f]);
        c.vwAt = c.camAt = 0;
        const reg32 rctx = rc::ld32(0x00ab08f4);
        if (rctx && win32::MemMap::isGuestRange(rctx, 8))
        {
            const reg32 idx = rc::ld32(rctx + 4);
            if (idx < 64)
            {
                c.vwAt = 0x00b4af10 + idx * 0x80;
                c.platAt = 0x00b47a90 + idx * PlatBytes;
                s_vwIndex.store(idx, std::memory_order_relaxed);
                for (uint32_t w = 0; w < PlatBytes / 4; ++w)
                    c.vw[w] = rc::ld32(c.platAt + w * 4);
                const reg32 cam = rc::ld32(c.vwAt + 0x6c);
                if (cam && win32::MemMap::isGuestRange(cam, CamCheckBytes))
                {
                    c.camAt = cam;
                    s_camSeen.store(cam, std::memory_order_relaxed);
                    for (uint32_t w = 0; w < CamCheckBytes / 4; ++w)
                        c.cam[w] = rc::ld32(cam + w * 4);
                }
            }
        }
        c.viewAt = n ? rc::ld32(RecordTable + 0x2c) : 0;
        if (c.viewAt && win32::MemMap::isGuestRange(c.viewAt, ViewCheckBytes))
        {
            c.viewWords.resize(ViewCheckBytes / 4);
            for (uint32_t w = 0; w < ViewCheckBytes / 4; ++w)
                c.viewWords[w] = rc::ld32(c.viewAt + w * 4);
            for (uint32_t k = 0; k < 8; ++k)
            {
                uint32_t seen = s_viewSeen[k].load(std::memory_order_relaxed);
                if (seen == c.viewAt)
                    break;
                if (!seen)
                {
                    s_viewSeen[k].store(c.viewAt, std::memory_order_relaxed);
                    break;
                }
            }
        }
        else
            c.viewAt = 0;
    }
    const reg32 list = app->getMemory<reg32>(ListPointer);
    if (list && n)
        memcpy(&app->getMemory<x86::reg8>(c.list), &app->getMemory<x86::reg8>(list), n * 8);
    copyOf(ListPointer) = c.list;
    c.realPool = app->getMemory<reg32>(PoolPointer);
    memcpy(&app->getMemory<x86::reg8>(c.pool), &app->getMemory<x86::reg8>(c.realPool), PoolHeaderBytes);
    app->getMemory<reg32>(c.pool + PoolHead) = 0;
    app->getMemory<reg32>(c.pool + PoolCount) = 0;
    copyOf(PoolPointer) = c.pool;
    if (s_viewCopies)
        memcpy(&app->getMemory<x86::reg8>(c.views), &app->getMemory<x86::reg8>(ViewBlocks),
               ViewBlockCount * ViewBlockSize);
    // The game thread's side: as the flush leaves it, and the shared caches forgotten.
    app->getMemory<reg32>(CurrentWrapper) = 0;
    app->getMemory<reg32>(CurrentIndices) = 0;
    app->getMemory<reg32>(CurrentDraw) = 0;
    app->getMemory<reg32>(ListCount) = 0;
    app->getMemory<reg32>(RecordCount) = 0;
    for (reg32 address : ForgetOnSubmit)
        app->getMemory<reg32>(address) = Forgotten;
    c.fpuControl = cpu.fpu.control.word;
    c.running.store(1, std::memory_order_release);
    const reg32 args[1] = { 0 };
    win32::d3d9::bridge::queueGuestCall(&runJob, reg32(&c - a.contexts), args, 1, 0xff, nullptr, 0);
    win32::d3d9::bridge::publishQueue();
    ++a.jobs;
    a.records += n;
    a.submitUs += pf::ticksUsLow() - t0;
    cpu.eax = 0;
    cpu.esp += 4;
}

// Before the render pass (load_trace.cpp sub_6b68d0, the call at 006b7b6a): the previous frame's jobs read data the
// render pass rewrites (the records' matrices: wheels drawn at other cars' places), so they end first; the
// simulation before it still runs beside them. Game thread.
void flushFence()
{
    Async* const a = s_async;
    if (!a)
        return;
    bool running = false;
    for (uint32_t i = 0; i < a->count; ++i)
        running |= a->contexts[i].running.load(std::memory_order_acquire) != 0;
    if (!running)
        return;
    const uint32_t t0 = pf::ticksUsLow();
    for (uint32_t i = 0; i < a->count; ++i)
        while (a->contexts[i].running.load(std::memory_order_acquire))
            pf::sleepUs(50);
    ++a->fences;
    a->fenceUs += pf::ticksUsLow() - t0;
}

// Setting load_fence: flushFence before a section's chunks are loaded and before a parked pass goes on (load_slice.cpp).
// 006b4760 finishes loaded files whatever the callback queue holds, so the fence in load_trace.cpp misses them; the
// first buffer the loader made waited for the queue until buffer_queue (career run cs36, 2026-12-29: a crash in a job
// while the game thread loaded solids). That crash came from the dead lock of the object table (std::mutex, d3d9.cpp).
// Default off: it costs 0.7 fps (lf1-lf6), and four career runs without it (fxa1-4) were as clean as three with it.
void loadFence()
{
    static pf::LazyBool setting;
    if (setting.get("load_fence", false))
        flushFence();
}

// flush_wrapper_check: one step of the game thread is over.
void wrapperPulse(const char* where, reg32 value)
{
    if (__builtin_expect(s_wrapperCheck, 0))
        pulseWrappers(where, value);
}

// Present (after its drain: every job ran): the pool chains, and the 10 s line.
void asyncPresent()
{
    Async& a = *s_async;
    bool running = false;
    for (uint32_t i = 0; i < a.count; ++i)
        running |= a.contexts[i].running.load(std::memory_order_acquire) != 0;
    if (running && !s_fenceAtPresent)
        s_presentFences.fetch_add(1, std::memory_order_relaxed);    // jobs still running at Present (not waited)
    if (s_fenceAtPresent)
    {
        if (running)
        {
            const uint32_t t0 = pf::ticksUsLow();
            for (uint32_t i = 0; i < a.count; ++i)
                while (a.contexts[i].running.load(std::memory_order_acquire))
                    pf::sleepUs(50);
            s_presentFences.fetch_add(1, std::memory_order_relaxed);
            s_presentFenceUs.fetch_add(pf::ticksUsLow() - t0, std::memory_order_relaxed);
        }
    }
    for (uint32_t i = 0; i < a.count; ++i)
        if (!a.contexts[i].running.load(std::memory_order_acquire))
            linkFrees(a.contexts[i]);
    static uint32_t s_since = 0;
    const uint32_t now = pf::ticksUsLow();
    if (!s_since)
        s_since = now;
    if (now - s_since < 10000000u)
        return;
    s_since = now;
    const double jobs = a.jobs ? double(a.jobs) : 1.0;
    pf::logInfo("flush_offload: %u jobs in 10 s, %.0f records each; queue ran them %.2f ms each, the game thread "
                "queued each in %.2f ms; %u waits for a context (%.1f ms); %u nodes linked back; %u render fences "
                "waited (%.1f ms); %u Present fences waited (%.1f ms)",
                unsigned(a.jobs), double(a.records) / jobs, double(a.runUs.exchange(0)) / 1000.0 / jobs,
                double(a.submitUs) / 1000.0 / jobs, unsigned(a.waits), double(a.waitUs) / 1000.0, unsigned(a.linked),
                unsigned(a.fences), double(a.fenceUs) / 1000.0, unsigned(s_presentFences.exchange(0)),
                double(s_presentFenceUs.exchange(0)) / 1000.0);
    a.jobs = a.waits = a.waitUs = a.submitUs = a.records = a.linked = a.fences = a.fenceUs = 0;
    if (s_check)
    {
        char line[256];
        int at = snprintf(line, sizeof(line), "flush_check: %u records; changed by field:", unsigned(s_checkTotal.exchange(0)));
        for (uint32_t f = 0; f < CheckFieldCount && at < int(sizeof(line)) - 24; ++f)
            at += snprintf(line + at, sizeof(line) - at, " +0x%02x %u", unsigned(CheckFields[f]),
                           unsigned(s_checkChanged[f].exchange(0)));
        pf::logInfo("%s", line);
        {
            std::string v = "flush_check: views seen:";
            char b[96];
            for (uint32_t k = 0; k < 8; ++k)
                if (uint32_t seen = s_viewSeen[k].load())
                {
                    snprintf(b, sizeof(b), " %08x", unsigned(seen));
                    v += b;
                }
            v += "; changed view words (offset:count):";
            for (uint32_t w = 0; w < ViewCheckBytes / 4; ++w)
                if (uint32_t k = s_viewWordChanged[w].exchange(0))
                {
                    snprintf(b, sizeof(b), " %x:%u", unsigned(w * 4), unsigned(k));
                    v += b;
                }
            pf::logInfo("%s", v.c_str());
            snprintf(b, sizeof(b), "flush_check: view %u camera %08x; view words:", unsigned(s_vwIndex.load()),
                     unsigned(s_camSeen.load()));
            v = b;
            v += " plat at start:";
            for (uint32_t w = 0; w < PlatBytes / 4; ++w)
                if (uint32_t k = s_vwChangedStart[w].exchange(0))
                {
                    snprintf(b, sizeof(b), " %x:%u", unsigned(w * 4), unsigned(k));
                    v += b;
                }
            v += "; plat at end:";
            for (uint32_t w = 0; w < PlatBytes / 4; ++w)
                if (uint32_t k = s_vwChanged[w].exchange(0))
                {
                    snprintf(b, sizeof(b), " %x:%u", unsigned(w * 4), unsigned(k));
                    v += b;
                }
            v += "; camera words:";
            for (uint32_t w = 0; w < CamCheckBytes / 4; ++w)
                if (uint32_t k = s_camChanged[w].exchange(0))
                {
                    snprintf(b, sizeof(b), " %x:%u", unsigned(w * 4), unsigned(k));
                    v += b;
                }
            pf::logInfo("%s", v.c_str());
        }
        at = snprintf(line, sizeof(line), "flush_check: changed by the job's end:");
        for (uint32_t f = 0; f < CheckFieldCount && at < int(sizeof(line)) - 24; ++f)
            at += snprintf(line + at, sizeof(line) - at, " +0x%02x %u", unsigned(CheckFields[f]),
                           unsigned(s_checkEnd[f].exchange(0)));
        pf::logInfo("%s", line);
    }
}

// Present hook: the frame splits into before the first flush, the flushes, and the rest after the first flush
// (queueing of later views, HUD, front end, Present) that an asynchronous flush could run beside.
void flushOffloadPresent(win32::WinApplication* app)
{
    RC_USE(app);
    if (s_async)
        asyncPresent();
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
        char parts[256];
        size_t at = 0;
        parts[0] = 0;
        for (int i = 0; i < 8; ++i)
            if (f.indexCount[i])
                at += size_t(snprintf(parts + at, sizeof(parts) - at, " #%d %.2f ms x%.2f from %06x", i,
                                      double(f.indexUs[i]) / 1000.0 / double(f.indexCount[i]),
                                      double(f.indexCount[i]) / double(f.frames), unsigned(f.indexCaller[i])));
        pf::logInfo("flush_timing: per call of the frame:%s", parts);
        memset(f.indexUs, 0, sizeof(f.indexUs));
        memset(f.indexCount, 0, sizeof(f.indexCount));
        f.frames = f.frameUs = f.beforeUs = f.flushUs = f.afterUs = f.callSum = f.freeSum = 0;
        f.sinceUs = now;
    }
}

namespace flushoffload
{

// HUD ahead (display_thread.cpp): the texture lookup takes its lock without flush jobs too (the game thread draws
// the HUD beside the display thread), and notes the thread inside it.
void ensureLookupLock()
{
    if (!s_lookupLock)
        s_lookupLock = new pf::LwMutex("nfsc_texlookup", true);
    s_lookupTrack = true;
}

bool lookupHeldHere()
{
    return s_lookupOwner.load(std::memory_order_relaxed) == sceKernelGetThreadId();
}

}

void installFlushOffload(win32::WinApplication& app)
{
    s_timing = pf::Config::getBool("flush_timing", false);
    const std::string mode = pf::Config::getString("d3d_defer", "thread");
    if (mode == "thread" || mode == "inline" || mode == "on")
    {
        namespace br = win32::d3d9::bridge;
        const int core = pf::cores::core3Waited() ? 3 : 1;
        br::configureDeferral(mode == "inline" ? br::DeferInline : br::DeferThread, true, core,
                              pf::Thread::PriorityHigh + 6);
        // present_queued=on: Present is queued too (its hook runs on the game thread at once), so the game thread
        // starts the next frame while the queue thread finishes this one.
        br::setPresentAtOnce(!pf::Config::getBool("present_queued", true));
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
    const std::string offload = pf::Config::getString("flush_offload", "async");
    s_on = offload == "on" || offload == "sync";
    if (offload == "async")
    {
        if (s_defer)
            startAsync(app);
        else
            pf::logError("flush_offload=async needs d3d_defer: the flush runs on the game thread");
    }
    if (pf::Config::getBool("flush_globals_probe", false))
        s_globals = new GlobalsProbe();
    if (s_on)
        start(app);
}


namespace native
{

// 0073eae0 (cdecl, view index): the view's block. A flush job reads its context's copy.
void sub_73eae0(win32::WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    const reg32 view = rc::ld32(cpu.esp + 4);
    const Context* c = s_jobContext;
    if (c && s_viewCopies && s_async && &cpu == &s_async->cpu && view < ViewBlockCount)
        cpu.eax = c->views + view * ViewBlockSize;
    else
        cpu.eax = ViewBlocks + view * ViewBlockSize;
    cpu.esp += 4;
}

}

}
