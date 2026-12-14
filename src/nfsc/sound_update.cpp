// EA's sound lock as the game thread sees it (docs/OVERLAP-PLAN.md "The sound lock").
//
// The EA audio thread holds the SND lock (Csis System lock, critical section 0x00bc9a50; SNDlock 0x8cf74b, SNDunlock
// 0x8cf75d) for ~6.5 ms of each 10.67 ms mixing tick in a race, and the game thread waits ~6.8 ms per frame for it.
// Translated calls keep no return addresses on the guest stack, so the waits cannot be placed by stack: these
// overrides measure them by the part of the frame the game thread is in.
//
// - SNDlock 0x8cf74b: on the game thread, the time each take spent (the wait) by part: EAXSound::Update 0x521fe0
//   (MainLoop at 0x6b7b65: sound objects, speech, dynamic mix), the event flushes 0x5612c0 (sim steps), the display
//   call, other. With timing_log=on a "sound_lock:" line every 10 s.
// - EAXSound::Update 0x521fe0: its wall time and the game thread's blocked time inside it.
// (Holding the SND lock across the whole update hung the game in the main menu, run sndlock_on: inside, the update
// waits for the stream service, which needs the same lock.)

#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/perf.h>
#include <platform/time.h>
#include <recomp.h>
#include <x86.h>

#include <atomic>
#include <cstdio>

namespace nfsc { namespace frameparts {
uint32_t begin(const x86::CPU& cpu);
void end(const x86::CPU& cpu, uint32_t address, uint32_t t0);
void noteGame(const x86::CPU& cpu);
}
namespace display {
void afterMainLoopCall(win32::WinApplication* app, x86::CPU& cpu, x86::reg32 address);
}}


namespace nfsc
{

void sub_521fe0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_8cf74b_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace sound
{

// sound_thread.cpp
bool start(win32::WinApplication* app, x86::CPU& cpu);
bool onWorker(const x86::CPU& cpu);
void workerSndWait(uint32_t us);

enum Part { PartUpdate, PartFlush, PartDisplay, PartOther, PartCount };

namespace
{

const char* const s_partNames[PartCount] = { "update", "flush", "display", "other" };

// Game thread only (its guest thread block, set by the first update).
x86::reg32 s_gameBlock = 0;
int s_part = PartOther;

struct Stats
{
    uint32_t takes[PartCount] = {};
    uint32_t waits[PartCount] = {};     // takes that took >= 50 us
    uint32_t waitUs[PartCount] = {};
    uint32_t maxUs[PartCount] = {};
    uint32_t updates = 0, updateUs = 0, updateBlockedUs = 0, updateMaxUs = 0;
    uint32_t sinceUs = 0;
};
Stats s_stats;

void logLine(uint32_t now)
{
    Stats& s = s_stats;
    if (!s.sinceUs)
        s.sinceUs = now;
    if (now - s.sinceUs < 10000000u)
        return;
    char text[512];
    int n = snprintf(text, sizeof(text), "sound_lock: 10 s, game takes / waits / wait ms / max ms:");
    for (int p = 0; p < PartCount && n < int(sizeof(text)); ++p)
        n += snprintf(text + n, sizeof(text) - n, " %s %u/%u/%.1f/%.1f", s_partNames[p], unsigned(s.takes[p]),
                      unsigned(s.waits[p]), double(s.waitUs[p]) / 1000.0, double(s.maxUs[p]) / 1000.0);
    if (n < int(sizeof(text)))
        snprintf(text + n, sizeof(text) - n, " | update: %u calls, %.2f ms each (blocked %.2f), max %.1f",
                 unsigned(s.updates), s.updates ? double(s.updateUs) / 1000.0 / s.updates : 0.0,
                 s.updates ? double(s.updateBlockedUs) / 1000.0 / s.updates : 0.0, double(s.updateMaxUs) / 1000.0);
    pf::logInfo("%s", text);
    s = Stats();
    s.sinceUs = now;
}

}

// Frame part markers from the other overrides (census.cpp); game thread.
void enterPart(int part, int& previous)
{
    previous = s_part;
    s_part = part;
}

void leavePart(int previous)
{
    s_part = previous;
}

}

namespace native
{

// SNDlock: thiscall-free wrapper (push 0xa156dc; mov ecx, 0xbc9a50; call EnterCriticalSection wrapper).
void sub_8cf74b(win32::WinApplication* app, x86::CPU& cpu)
{
    using namespace sound;
    if (onWorker(cpu))
    {
        const uint32_t t0 = pf::ticksUsLow();
        sub_8cf74b_guest(app, cpu);
        const uint32_t us = pf::ticksUsLow() - t0;
        if (us >= 50)
            workerSndWait(us);
        return;
    }
    if (cpu.efs != s_gameBlock || !s_gameBlock || !pf::perf::enabled())
    {
        sub_8cf74b_guest(app, cpu);
        return;
    }
    const uint32_t t0 = pf::ticksUsLow();
    sub_8cf74b_guest(app, cpu);
    const uint32_t us = pf::ticksUsLow() - t0;
    Stats& s = s_stats;
    const int p = s_part;
    ++s.takes[p];
    if (us >= 50)
    {
        ++s.waits[p];
        s.waitUs[p] += us;
        if (us > s.maxUs[p])
            s.maxUs[p] = us;
    }
}

// EAXSound::Update.
void sub_521fe0(win32::WinApplication* app, x86::CPU& cpu);

static void sub_521fe0_timed(win32::WinApplication* app, x86::CPU& cpu)
{
    using namespace sound;
    // A nested update on the worker runs there.
    if (onWorker(cpu))
    {
        sub_521fe0_guest(app, cpu);
        return;
    }
    s_gameBlock = cpu.efs;
    // sound_thread: MainLoop's update of a race frame on the worker.
    if (start(app, cpu))
        return;
    const bool timed = pf::perf::enabled();
    const uint32_t t0 = timed ? pf::ticksUsLow() : 0;
    const uint32_t b0 = timed ? pf::perf::gameBlockedTotal() : 0;
    int previous;
    enterPart(PartUpdate, previous);
    sub_521fe0_guest(app, cpu);
    leavePart(previous);
    if (timed)
    {
        const uint32_t now = pf::ticksUsLow();
        Stats& s = s_stats;
        ++s.updates;
        s.updateUs += now - t0;
        s.updateBlockedUs += pf::perf::gameBlockedTotal() - b0;
        if (now - t0 > s.updateMaxUs)
            s.updateMaxUs = now - t0;
        logLine(now);
    }
}

// frame_parts=on (frame_parts.cpp): the call's wall time on the game thread.
void sub_521fe0(win32::WinApplication* app, x86::CPU& cpu)
{
    const uint32_t t0 = frameparts::begin(cpu);
    sub_521fe0_timed(app, cpu);
    frameparts::end(cpu, 0x521fe0, t0);
    display::afterMainLoopCall(app, cpu, 0x521fe0);
}

}}
