// Diagnostic wrappers around the game's callback queue and the car loader (generate.py NATIVE_OVERRIDES), for the
// quick race freeze when the teammate's car finished loading in the menu (STATUS runs 302-309): the car loader
// 0xb77018 waits with its busy flag [+0x14] set while no callback is queued to clear it.
//
// Setting load_trace=on logs, at most TraceLines lines:
//   006997a0 queue(callback, argument, defer)   cdecl: the entry, the queue counts, the caller
//   006b68d0 run the queue                      entry/exit counts when there is work, and the nesting depth
//   007d7440 car preview start (thiscall; car)  the car, its done byte +0x19, the loader flag
//   007e6e00 car loader re-check (thiscall; car) the loader flag before and after, the preview state
//   007e4b30 race start: unload cars            entry and exit
// Off (default), each calls the translated body and nothing else.
//
// After each outermost run of the queue (006b68d0) the GPU memory the game keeps for later is handed back sooner
// (idea from the valentinorzusa fork, checked against the code and written anew):
//   drain_deferred_textures (on)  the texture release list 0xb1eab0, which 00726090 empties 3 a frame
//   drain_deferred_vbs (on)       the vertex buffer release list 0xb1dbf8, which 00725b40 empties 3 a frame
//   car_cache_trim (on)           unused cars the car loader 0xb77018 keeps, unloaded by its own 007e46c0
// and a log line when the track streamer drops sections it needs (out of track pool memory).

#include <lib/memmap.h>
#include <lib/winapp.h>
#include <winapi/kernel32.h>
#include <platform/config.h>
#include <platform/gxm.h>
#include <platform/log.h>
#include <platform/time.h>
#include <recomp.h>
#include <x86.h>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <initializer_list>

namespace nfsc { namespace frameparts {
uint32_t begin(const x86::CPU& cpu);
void end(const x86::CPU& cpu, uint32_t address, uint32_t t0);
void noteGame(const x86::CPU& cpu);
}
namespace display {
void siteBarrier(win32::WinApplication* app, x86::CPU& cpu, x86::reg32 site);
}}


namespace win32
{
uint64_t lastFrameUs();     // src/lib/winapp.cpp
}

namespace nfsc
{

void sub_6997a0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_6b68d0_guest(win32::WinApplication* app, x86::CPU& cpu);
// The anchor of pumpYield's caller line: a function of this file whose address the line prints next to the caller's.
__attribute__((noinline, used)) void sub_6b68d0_anchor()
{
}
void flushFence();     // flush_offload.cpp
namespace loadslice
{
bool run(win32::WinApplication* app, x86::CPU& cpu, void (*function)(win32::WinApplication*, x86::CPU&));
bool parked();
bool insideFiber();
void stateText(char* text, size_t size);
}
}
namespace win32 { namespace d3d9 {
bool blockAlive(x86::reg32 guest);          // d3d9.cpp
void describeBlock(x86::reg32 guest, char* text, size_t size);
} }
namespace nfsc
{
namespace trackorder
{
void frame(win32::WinApplication* app, x86::CPU& cpu);     // track_order.cpp
}
namespace citypacks
{
void stateText(char* text, size_t size);    // city_packs.cpp
}

namespace sound
{
bool handOver(win32::WinApplication* app, x86::CPU& cpu, win32::MethodPtr function);
void barrier(win32::WinApplication* app, x86::CPU& cpu, x86::reg32 site);
}
void sub_7d7440_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7e6e00_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7e4b30_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_725b40(win32::WinApplication* app, x86::CPU& cpu);
void sub_726090(win32::WinApplication* app, x86::CPU& cpu);
void sub_7e46c0(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

using x86::reg32;

const reg32 QueueCount = 0x00a995dc, DeferredCount = 0x00a995e4, Running = 0x00a995e0;
const reg32 LoaderFlag = 0x00b7702c, PreviewState = 0x00b76894;
const reg32 UnpackCount = 0x00a995d8, GameFlow = 0x00a99bbc;
const reg32 CarLoader = 0x00b77018, CarLoaderLoaded = 0x00b77034, CarLoaderUsed = 0x00b77038;
const reg32 TextureReleases = 0x00b1eab0, BufferReleases = 0x00b1dbf8, DeviceLost = 0x00ab09ec;
const reg32 TrackStreamer = 0x00b70650;
const int TraceLines = 30000;

bool tracing()
{
    static pf::LazyBool on_setting;
    const bool on = on_setting.get("load_trace", false);
    static int s_lines = 0;
    if (!on || s_lines >= TraceLines)
        return false;
    if (++s_lines == TraceLines)
        pf::logInfo("load_trace: line limit reached");
    return true;
}

int s_depth = 0;
// True while 007e4b30 (race start: unload cars) runs: it spins `while [LoaderFlag] call 006b68d0` without a wait
// or a Present, so it never gives up the execution lock. Run 313: the car reads it waits for sat queued at EA's job
// worker (thread 6, entry 008d6b40), which thread_normal keeps at normal priority, so yieldContext never hands it
// the lock: deadlock (quick race freeze when the teammate's car loaded in the menu, issue #1).
bool s_raceStartWait = false;

// Setting race_start_yield (default on): in that loop, give up the execution lock for 1 ms per pass.
void raceStartYield(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyBool on_setting;
    const bool on = on_setting.get("race_start_yield", true);
    static bool s_logged = false;
    if (!on || !s_raceStartWait || !rc::ld32(LoaderFlag) || !app->holdsContext(cpu))
        return;
    if (!s_logged)
    {
        s_logged = true;
        pf::logInfo("load_trace: race start waits for the car loader; yielding the execution lock (race_start_yield)");
    }
    app->unlockContext(cpu);
    pf::sleepUs(1000);
    app->lockContext(cpu);
}

// Any wait loop that pumps 006b68d0 without a Present has the same deadlock when what it waits for needs an EA job
// worker: 006b7be0 (close a file handle) spins `while ([handle + 0x30] == 0) call 006b68d0` until its read is done,
// and the read's completion runs on job worker 0 (issue #9: black screen after the Kenji boss race, FEAnyMovie.fng
// open, worker 0 with one job, one issued read, main thread holding the lock for 10+ minutes).
// Setting pump_yield (default on): once the pump ran PumpSpins times since the last Present and that Present is
// PumpIdleUs old, each further pass gives up the lock for 200 us.
// v0.1.8 yielded only while a job worker (entry 008d6b40) had a QUEUED job: issue #9 still hung after Kenji (two
// v0.1.8 logs): the first yield let worker 0 take the read job (queue count 0 afterwards), the worker then needed
// the lock again to finish it, and the pump stopped yielding (one issued read stuck at status 1, both queues empty,
// main thread in 00593550 -> 0074b480 -> 006b7be0). On PC the threads run concurrently, so yielding on every idle
// pass is what the game expects.
const unsigned PumpSpins = 64;
const uint64_t PumpIdleUs = 100000;

bool workerBusy()
{
    static reg32 s_workers[4] = {};
    static unsigned s_found = 0;
    if (s_found < 2)
    {
        s_found = 0;
        for (unsigned i = 0; i < 4; ++i)
        {
            s_workers[i] = win32::kernel32::threadParameter(0x008d6b40, i);
            if (s_workers[i])
                ++s_found;
        }
    }
    for (unsigned i = 0; i < 4; ++i)
        if (s_workers[i] && rc::ld32(s_workers[i] + 0x10))
            return true;
    return false;
}

// The host address the service's caller returns to (sub_6b68d0 below): translated calls leave no return address on
// the guest stack, so this is what names the wait loop. Offline: address - (sub_6b68d0 as printed) + that symbol's
// address in the .elf, then the symbol table.
const void* s_pumpCaller = nullptr;

void pumpYield(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyBool on_setting;
    if (!on_setting.get("pump_yield", true))
        return;
    static uint64_t s_frame = 0;
    static unsigned s_spins = 0;
    static uint32_t s_episodes = 0, s_yields = 0;
    const uint64_t frame = win32::lastFrameUs();
    if (frame != s_frame)
    {
        if (s_yields && s_episodes <= 20)
            pf::logInfo("load_trace: pump_yield: frames again after %u yields", s_yields);
        s_frame = frame;
        s_spins = s_yields = 0;
        return;
    }
    if (++s_spins < PumpSpins || pf::ticksUs() - frame < PumpIdleUs || !app->holdsContext(cpu))
        return;
    const uint32_t yields = s_yields++;
    if (yields == 0 && ++s_episodes <= 20)
        pf::logInfo("load_trace: the loader pump spins without a frame (%u passes, job queued: %s, issued reads %u); "
                    "yielding the execution lock (pump_yield)", s_spins, workerBusy() ? "yes" : "no",
                    unsigned(rc::ld32(0x00a99698)));
    // Which wait this is and whether anything moves (run mixs2, 2026-12-24: 150 s in such a loop after
    // JumpToSafeHouse): at the first yield and after 1000, 10000 and every 50000 further ones.
    if (s_episodes <= 20 && (yields == 0 || yields == 1000 || yields == 10000 || (yields && yields % 50000 == 0)))
    {
        char fiber[256];
        loadslice::stateText(fiber, sizeof(fiber));
        const reg32 s = TrackStreamer;
        pf::logInfo("load_trace: pump_yield after %u yields: the service's caller returns to host %p (anchor %p); "
                    "streamer [+0x1f0] %08x, [+0x24] %u + [+0x28] %u of %u sections, not loaded %u / %u KB; loader "
                    "flag %u, callbacks %u + %u, issued reads %u; guest esi %08x edi %08x ebx %08x; load_slice: %s",
                    unsigned(yields), s_pumpCaller, reinterpret_cast<const void*>(&sub_6b68d0_anchor),
                    unsigned(rc::ld32(s + 0x1f0)), unsigned(rc::ld32(s + 0x24)), unsigned(rc::ld32(s + 0x28)),
                    unsigned(rc::ld32(s + 0x32c)), unsigned(rc::ld32(s + 0x214)), unsigned(rc::ld32(s + 0x210) / 1024),
                    unsigned(rc::ld32(LoaderFlag)), unsigned(rc::ld32(QueueCount)), unsigned(rc::ld32(DeferredCount)),
                    unsigned(rc::ld32(0x00a99698)), unsigned(cpu.esi), unsigned(cpu.edi), unsigned(cpu.ebx), fiber);
    }
    app->unlockContext(cpu);
    pf::sleepUs(200);
    app->lockContext(cpu);
}


// Entries of a circular list with its head at `head` (node +0 = next), at most `limit`.
uint32_t listLength(reg32 head, uint32_t limit)
{
    uint32_t n = 0;
    for (reg32 node = rc::ld32(head); node && node != head && n < limit; node = rc::ld32(node))
        ++n;
    return n;
}

// Before the game's release pass 00725b40 walks its list: a buffer that is deleted already is logged with its past and
// taken out of its node (the game skips an empty node). A buffer that is there twice with flush_wrapper_check=on is logged.
void checkReleaseList()
{
    static uint32_t s_logged = 0;
    static pf::LazyBool s_twice;
    const bool twice = s_twice.get("flush_wrapper_check", false);
    static reg32 s_seen[4096];
    uint32_t n = 0, seen = 0;
    for (reg32 node = rc::ld32(BufferReleases); node && node != BufferReleases && n < 65536; node = rc::ld32(node), ++n)
    {
        const reg32 object = rc::ld32(node + 8);
        if (!object)
            continue;
        if (twice && seen < 4096)
            s_seen[seen++] = object;
        if (win32::d3d9::blockAlive(object))
            continue;
        if (s_logged++ < 60)
        {
            char past[256];
            win32::d3d9::describeBlock(object, past, sizeof(past));
            pf::logError("release_check: entry %u at %08x (next %08x, previous %08x) holds the deleted buffer %08x: %s",
                         unsigned(n), unsigned(node), unsigned(rc::ld32(node)), unsigned(rc::ld32(node + 4)),
                         unsigned(object), past);
        }
        rc::st32(node + 8, 0);
    }
    if (seen < 2)
        return;
    std::sort(s_seen, s_seen + seen);
    for (uint32_t i = 1; i < seen; ++i)
        if (s_seen[i] == s_seen[i - 1] && s_logged++ < 60)
        {
            char past[256];
            win32::d3d9::describeBlock(s_seen[i], past, sizeof(past));
            pf::logError("release_check: buffer %08x is on the list twice (%u entries): %s", unsigned(s_seen[i]),
                         unsigned(n), past);
        }
}

// Calls a cdecl/thiscall guest function below the current stack, keeping every register the native's caller sees.
void callBelow(win32::WinApplication* app, x86::CPU& cpu, void (*fn)(win32::WinApplication*, x86::CPU&), reg32 ecx,
               std::initializer_list<reg32> args)
{
    const reg32 eax = cpu.eax, ebx = cpu.ebx, ecx0 = cpu.ecx, edx = cpu.edx, esi = cpu.esi, edi = cpu.edi,
                ebp = cpu.ebp, esp = cpu.esp;
    const x86::CPU::Flags flags = cpu.flags;
    cpu.esp = (cpu.esp - 0x100) & ~0xfu;
    for (auto it = args.end(); it != args.begin();)
    {
        cpu.esp -= 4;
        rc::st32(cpu.esp, *--it);
    }
    cpu.esp -= 4;     // return address slot, popped by the callee
    rc::st32(cpu.esp, 0);
    cpu.ecx = ecx;
    fn(app, cpu);
    cpu.eax = eax, cpu.ebx = ebx, cpu.ecx = ecx0, cpu.edx = edx, cpu.esi = esi, cpu.edi = edi, cpu.ebp = ebp;
    cpu.esp = esp;
    cpu.flags = flags;
}

// 00726090 / 00725b40 release up to 3 list entries a pass (Release through the vtable, then free the node). The game
// queues instead of releasing at once because a PC driver may still use the resource; ours keeps the GPU memory of a
// released texture or buffer until the frames using it are done (FrameRenderer pending frees), so the whole list can
// go now. Without it, unloading a part of the city or a few cars leaves thousands queued (an unloaded car ~500 vertex
// buffers) for a minute while new ones load.
uint32_t drainList(win32::WinApplication* app, x86::CPU& cpu, reg32 head,
                   void (*drainer)(win32::WinApplication*, x86::CPU&))
{
    if (head == BufferReleases)
        checkReleaseList();
    const uint32_t before = listLength(head, 65536);
    if (before <= 3)
        return 0;     // the game's own pass this frame takes them
    for (uint32_t pass = 0; pass < 65536 / 3; ++pass)
    {
        const reg32 first = rc::ld32(head);
        if (first == head || !first)
            break;
        callBelow(app, cpu, drainer, 0, {});
        if (rc::ld32(head) == first)
            break;     // no progress
    }
    return before - listLength(head, 65536);
}

void drainReleases(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyBool s_textures, s_buffers;
    static uint32_t s_logs = 0;
    uint32_t textures = 0, buffers = 0;
    const uint32_t drainStart = pf::ticksUsLow();
    if (s_textures.get("drain_deferred_textures", true) && !rc::ld8(DeviceLost))     // 00726090 skips while lost
        textures = drainList(app, cpu, TextureReleases, &sub_726090);
    if (s_buffers.get("drain_deferred_vbs", true))
        buffers = drainList(app, cpu, BufferReleases, &sub_725b40);
    if ((textures >= 16 || buffers >= 64) && (++s_logs <= 30 || !(s_logs & (s_logs - 1))))
        pf::logInfo("vram: released %u queued textures and %u queued vertex buffers at once (%.1f ms)",
                    unsigned(textures), unsigned(buffers), (pf::ticksUsLow() - drainStart) / 1000.0);
}

// The car loader keeps cars nobody uses ([+0x1c] loaded - [+0x20] used) until its pool is full, e.g. the opponents
// of the last race. 007e46c0(keep) unloads the oldest unused car while at least `keep` are unused. Only while no car
// is in use (between a race and the world, behind the loading screen: "9 -> 1, 0 in use"), down to 1 unused car.
// While driving the unused cars are traffic models the game streams through the city and loads again as soon as one
// is gone (runs mem_soak3 / mem_soak4, 1 / 2 kept: "cars 11 -> 10, 8 in use" every few seconds, native heap 4 MB
// fuller than v0.4.0). Not in the front end: in the car select screen the car shown counts as unused, and unloading
// any cached car made the screen load it again and again ("LOADING..." for good, runs mem_browse / mem_browse2).
void trimCarCache(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyBool s_on;
    if (!s_on.get("car_cache_trim", true) || s_raceStartWait || rc::ld32(LoaderFlag) || rc::ld32(QueueCount) ||
        rc::ld32(DeferredCount) || rc::ld32(UnpackCount))
        return;
    const reg32 loaded = rc::ld32(CarLoaderLoaded), used = rc::ld32(CarLoaderUsed);
    const int unused = int(loaded) - int(used);
    if (unused <= 0 || used != 0)
        return;
    if (rc::ld32(GameFlow) == 3)
        return;
    const int keep = 1;
    uint32_t heapUsed = 0, heapTotal = 0;
    pf::gxm::Device::get().gpuHeapBytes(heapUsed, heapTotal);
    const uint32_t usedMb = heapUsed >> 20, totalMb = heapTotal >> 20;
    if (unused <= keep)
        return;
    callBelow(app, cpu, &sub_7e46c0, CarLoader, {reg32(keep + 1)});
    const reg32 after = rc::ld32(CarLoaderLoaded);
    if (after < loaded)
    {
        drainReleases(app, cpu);
        pf::logInfo("car_cache_trim: unloaded %u unused car(s) (cars %u -> %u, %u in use, GPU heaps %u of %u MB)",
                    unsigned(loaded - after), unsigned(loaded), unsigned(after),
                    unsigned(used), unsigned(usedMb), unsigned(totalMb));
    }
}

// 007a2a90 (track streamer out of pool memory) adds the size to [+0x210] and the section to [+0x218 + 4 * n],
// n = [+0x214]++: a section it needed is not loaded. Logged when the count changes.
void logDroppedSections()
{
    static reg32 s_count = 0;
    const reg32 count = rc::ld32(TrackStreamer + 0x214);
    if (count == s_count)
        return;
    s_count = count;
    static uint32_t s_logs = 0;
    if (!count || ++s_logs > 200)
        return;
    char ids[128];
    int at = 0;
    ids[0] = 0;
    for (reg32 i = 0; i < count && i < 8 && at < int(sizeof(ids)) - 16; ++i)
    {
        const reg32 section = rc::ld32(TrackStreamer + 0x218 + i * 4);
        if (section)
            at += snprintf(ids + at, sizeof(ids) - size_t(at), " %d", int(int16_t(rc::ld16(section + 8))));
    }
    pf::logInfo("track_stream: out of track pool memory, %u needed section(s) not loaded (%u KB):%s", unsigned(count),
                unsigned(rc::ld32(TrackStreamer + 0x210) / 1024), ids);
}

}

namespace native
{

void sub_6997a0(win32::WinApplication* app, x86::CPU& cpu)
{
    if (tracing())
        pf::logInfo("load_trace: queue %08x(%08x) defer %u from %08x | running %u queue %u deferred %u flag %u",
                    unsigned(rc::ld32(cpu.esp + 4)), unsigned(rc::ld32(cpu.esp + 8)),
                    unsigned(rc::ld8(cpu.esp + 12)), unsigned(rc::ld32(cpu.esp)), unsigned(rc::ld8(Running)),
                    unsigned(rc::ld32(QueueCount)), unsigned(rc::ld32(DeferredCount)), unsigned(rc::ld32(LoaderFlag)));
    sub_6997a0_guest(app, cpu);
}

void sub_6b68d0(win32::WinApplication* app, x86::CPU& cpu);

static void sub_6b68d0_timed(win32::WinApplication* app, x86::CPU& cpu)
{
    // sound_thread.cpp: the worker hands the service to the game thread; queued loading callbacks run after the
    // update (they may load or free what it uses).
    if (sound::handOver(app, cpu, &sub_6b68d0))
        return;
    if (rc::ld32(QueueCount) || rc::ld32(DeferredCount))
    {
        sound::barrier(app, cpu, 0x6b68d0);
        display::siteBarrier(app, cpu, 0x6b68d0);
    }
    // Asynchronous flush jobs of the last frame end first when loading callbacks are queued (they may free what
    // the jobs draw). (This checked for the main loop's return address 0x006b7b6f before; translated calls store no
    // return address on the guest stack, so it never fired: 0 render fences in every log.)
    const reg32 queued = rc::ld32(QueueCount), deferred = rc::ld32(DeferredCount);
    const bool work = queued || deferred;
    if (work)
        flushFence();
    if (work && tracing())
        pf::logInfo("load_trace: run depth %d | queue %u deferred %u, first %08x(%08x)", s_depth, unsigned(queued),
                    unsigned(deferred), unsigned(rc::ld32(0x00a99358)), unsigned(rc::ld32(0x00a9935c)));
    ++s_depth;
    // load_slice.cpp: the outermost call runs as a fiber that can park between chunks and resume next frame.
    if (s_depth != 1 || !loadslice::run(app, cpu, &sub_6b68d0_guest))
    {
        if (loadslice::parked() && !loadslice::insideFiber())
        {
            static unsigned s_nested = 0;
            if (s_nested++ < 20)
                pf::logError("load_slice: service called at depth %d from %08x while a pass is parked", s_depth,
                             unsigned(rc::ld32(cpu.esp)));
        }
        sub_6b68d0_guest(app, cpu);
    }
    --s_depth;
    if (s_depth == 0)
    {
        raceStartYield(app, cpu);
        pumpYield(app, cpu);
        if (app->holdsContext(cpu) && !cpu.terminate)
        {
            drainReleases(app, cpu);
            trimCarCache(app, cpu);
            logDroppedSections();
            trackorder::frame(app, cpu);
        }
    }
    if (work && tracing())
        pf::logInfo("load_trace: run depth %d done | queue %u deferred %u flag %u", s_depth,
                    unsigned(rc::ld32(QueueCount)), unsigned(rc::ld32(DeferredCount)), unsigned(rc::ld32(LoaderFlag)));
}

// frame_parts=on (frame_parts.cpp): the call's wall time on the game thread.
__attribute__((noinline)) void sub_6b68d0(win32::WinApplication* app, x86::CPU& cpu)
{
    s_pumpCaller = __builtin_return_address(0);
    const uint32_t t0 = frameparts::begin(cpu);
    sub_6b68d0_timed(app, cpu);
    frameparts::end(cpu, 0x6b68d0, t0);
}

void sub_7d7440(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 car = rc::ld32(cpu.esp + 4);
    const reg32 self = cpu.ecx;
    if (tracing())
        pf::logInfo("load_trace: preview start this %08x car %08x done %u id %08x from %08x | flag %u state %u",
                    unsigned(self), unsigned(car), car ? unsigned(rc::ld8(car + 0x19)) : 0u,
                    car ? unsigned(rc::ld32(car + 8)) : 0u, unsigned(rc::ld32(cpu.esp)),
                    unsigned(rc::ld32(LoaderFlag)), unsigned(rc::ld32(PreviewState)));
    sub_7d7440_guest(app, cpu);
    if (tracing())
        pf::logInfo("load_trace: preview start returns %u | flag %u", unsigned(cpu.eax), unsigned(rc::ld32(LoaderFlag)));
}

void sub_7e6e00(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 car = rc::ld32(cpu.esp + 4);
    const reg32 before = rc::ld32(LoaderFlag);
    sub_7e6e00_guest(app, cpu);
    if (tracing())
        pf::logInfo("load_trace: re-check car %08x | flag %u -> %u, state %u, car done %u", unsigned(car),
                    unsigned(before), unsigned(rc::ld32(LoaderFlag)), unsigned(rc::ld32(PreviewState)),
                    car ? unsigned(rc::ld8(car + 0x19)) : 0u);
}

void sub_7e4b30(win32::WinApplication* app, x86::CPU& cpu)
{
    if (tracing())
        pf::logInfo("load_trace: unload cars from %08x | flag %u queue %u deferred %u running %u",
                    unsigned(rc::ld32(cpu.esp)), unsigned(rc::ld32(LoaderFlag)), unsigned(rc::ld32(QueueCount)),
                    unsigned(rc::ld32(DeferredCount)), unsigned(rc::ld8(Running)));
    s_raceStartWait = true;
    sub_7e4b30_guest(app, cpu);
    s_raceStartWait = false;
    if (tracing())
        pf::logInfo("load_trace: unload cars done | flag %u", unsigned(rc::ld32(LoaderFlag)));
}

}

// Freeze report (the stall watchdog's memory report, main.cpp): what the track streamer and the loader wait for.
// Run mixs2 (2026-12-24, career soak): after JumpToSafeHouse the game thread stayed in the streamer's wait 007a7e30,
// `while ([s + 0x1f0] || [s + 0x24] + [s + 0x28] < [s + 0x32c]) { 007a7230(s); 006b68d0(); Sleep(8); }`, with no read
// issued, no job queued and 44 MB free in the track part; the log had none of the state below. Reads guest memory
// from another thread without a lock: a picture, not a consistent state.
void loaderStateReport()
{
    const auto word = [](reg32 address) {
        reg32 value = 0;
        if (win32::MemMap::isGuestRange(address, 4))
            memcpy(&value, win32::g_guestBase + address, 4);
        return value;
    };
    const reg32 s = TrackStreamer, count = word(s + 0x32c);
    pf::logInfo("loader: streamer [+0x1f0] %08x, [+0x24] %u + [+0x28] %u of %u sections wanted; holds %u KB, wants %u "
                "KB, not loaded %u sections / %u KB, room %d KB; game flow %u",
                unsigned(word(s + 0x1f0)), unsigned(word(s + 0x24)), unsigned(word(s + 0x28)), unsigned(count),
                unsigned(word(s + 0x734) / 1024), unsigned(word(s + 0x738) / 1024), unsigned(word(s + 0x214)),
                unsigned(word(s + 0x210) / 1024), int(int32_t(word(s + 0x208)) / 1024), unsigned(word(GameFlow)));
    pf::logInfo("loader: callback queue %u, deferred %u, running %u, loader flag %u, issued reads %u, unpack count %u, "
                "load depth %u, load switch %u", unsigned(word(QueueCount)), unsigned(word(DeferredCount)),
                unsigned(word(Running) & 0xff), unsigned(word(LoaderFlag)), unsigned(word(0x00a99698)),
                unsigned(word(UnpackCount)), unsigned(word(0x00a8ff90)), unsigned(word(0x00a5e008)));
    // Sections by state ([section + 0xc]: 1 wanted, 3 data read, 0x103 hidden while a load_slice pass is parked,
    // 4 loaded), and the first that are not loaded with their first words.
    unsigned states[8] = {}, shown = 0;
    for (reg32 i = 0; i < count && i < 4096; ++i)
    {
        const reg32 section = word(s + 0x330 + 4 * i);
        if (section < 0x10000)
        {
            ++states[6];
            continue;
        }
        const reg32 state = word(section + 0xc);
        ++states[state <= 4 ? state : state == 0x103 ? 5 : 7];
        if (state != 4 && shown < 10)
        {
            ++shown;
            pf::logInfo("loader: section %u at %08x in state %x: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x",
                        unsigned(i), unsigned(section), unsigned(state), unsigned(word(section)),
                        unsigned(word(section + 4)), unsigned(word(section + 8)), unsigned(word(section + 0x10)),
                        unsigned(word(section + 0x14)), unsigned(word(section + 0x18)), unsigned(word(section + 0x1c)),
                        unsigned(word(section + 0x20)), unsigned(word(section + 0x24)), unsigned(word(section + 0x28)));
        }
    }
    pf::logInfo("loader: sections by state: 0: %u, 1 wanted: %u, 2: %u, 3 read: %u, 4 loaded: %u, hidden: %u, no "
                "entry: %u, other: %u", states[0], states[1], states[2], states[3], states[4], states[5], states[6],
                states[7]);
    char text[256];
    loadslice::stateText(text, sizeof(text));
    pf::logInfo("loader: load_slice: %s", text);
    citypacks::stateText(text, sizeof(text));
    pf::logInfo("loader: city packs: %s", text);
}

}
