// Wall time of each call MainLoop 0x6b7930 makes, on the game thread (setting frame_parts=on, default off; with
// timing_log the "frame_parts:" line every 10 s, in MainLoop's order). The sampler's stacks miss most of the frame
// (translated calls keep no return addresses), and the overlap plan (docs/OVERLAP-PLAN.md) needs to know how long
// each stretch of the frame around the display call 0x699230 is.
//
// The calls below are timing-only natives (generate.py NATIVE_OVERRIDES); the frame's other calls that already have
// natives (0x46cec0, the event flush 0x5612c0, EAXSound::Update 0x521fe0, the loading service 0x6b68d0, the display
// call 0x699230) report through frameparts::begin / end. Only calls at depth 0 count (made by MainLoop itself, not
// from inside another timed call); the game thread is the one that runs the event flush.

#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/time.h>
#include <platform/timeline.h>
#include <platform/perf.h>
#include <recomp.h>
#include <x86.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

// MainLoop's calls in its order (0x006b7957-0x006b7bcc).
#define FRAME_PART_NATIVES(X) \
    X(6bf290) X(6b4cb0) X(88cc37) X(680510) X(696b60) X(7aa4d0) X(75cf60) X(75cdf0) X(761150) X(561590) \
    X(66b8a0) X(671b00) X(66c280) X(75ce00) X(7aa370) X(818670) X(46b3c0) X(7145b0) X(732a80) X(6b43b0) \
    X(6a8b30) X(7a4ec0) X(837210) X(7dcd20) X(5bb510) X(725b40) X(714bd0) X(740600) X(7a7e10) X(69a030) \
    X(7f09d0) X(761440) X(6b56b0) X(6a2610) X(55a590) X(69a160) X(6ab7a0) X(726310)

namespace nfsc
{

#define DECLARE_GUEST(a) void sub_##a##_guest(win32::WinApplication* app, x86::CPU& cpu);
FRAME_PART_NATIVES(DECLARE_GUEST)
#undef DECLARE_GUEST

namespace frameparts
{

namespace
{

// Display order: MainLoop's, with the calls that have natives elsewhere in their places.
const uint32_t s_order[] =
{
    0x46cec0, 0x6bf290, 0x6b4cb0, 0x88cc37, 0x680510, 0x696b60, 0x7aa4d0, 0x75cf60, 0x75cdf0, 0x761150, 0x561590,
    0x66b8a0, 0x671b00, 0x66c280, 0x5612c0, 0x75ce00, 0x7aa370, 0x818670, 0x46b3c0, 0x7145b0, 0x732a80, 0x6b43b0,
    0x6a8b30, 0x7a4ec0, 0x837210, 0x7dcd20, 0x5bb510, 0x521fe0, 0x6b68d0, 0x725b40, 0x714bd0, 0x740600, 0x7a7e10,
    0x69a030, 0x7f09d0, 0x699230, 0x761440, 0x6b56b0, 0x6a2610, 0x55a590, 0x69a160, 0x6ab7a0, 0x726310,
};
const int PartCount = int(sizeof(s_order) / sizeof(s_order[0]));

int s_on = -1;
x86::reg32 s_game = 0;      // the game thread's thread block
int s_depth = 0;            // game thread only
uint32_t s_us[PartCount] = {};
uint32_t s_calls[PartCount] = {};
uint32_t s_frames = 0, s_sinceUs = 0;
// Hitches (setting hitch_ms, default 70; 0 off): a frame (display call to display call) longer than that logs its
// largest parts ("hitch:" lines, at most 20 per 10 s), to find the 80-1000 ms frames of AI races (runs sr_*).
uint32_t s_frameUs[PartCount] = {};
uint32_t s_lastFrameEnd = 0, s_hitchLogs = 0, s_hitchSince = 0;
uint32_t s_latePresents = 0, s_latePresents4 = 0, s_latePresentMaxUs = 0;

void hitchCheck(uint32_t now)
{
    static int s_limitMs = -1;
    if (s_limitMs < 0)
        s_limitMs = pf::Config::getInt("hitch_ms", 70);
    // The render thread's slow presents (hitch_log=on: platform/perf.h SlowPresent, nobody read them in this
    // game): one line for each present the render thread needed 60 ms or more for, with its parts. Run hitch3: a
    // frame waited 100-220 ms for the GPU to finish the frame three before it, while the GPU's own work per frame
    // never passes ~46 ms (gpu_time): which step holds the frame back.
    static uint32_t s_renderLogs = 0;
    while (const pf::perf::SlowPresent* p = pf::perf::peekSlowPresent())
    {
        if (p->renderUs >= 60000 && ++s_renderLogs <= 300)
        {
            const uint32_t* q = p->parts;
            pf::logInfo("hitch: present of frame %u, %.1f ms after the one before: render thread %.1f ms (usual %.1f): "
                        "resolve %.1f plan %.1f programs %.1f (%u made in %.1f) lists %.1f (wait %.1f) texture writes "
                        "%.1f scenes %.1f display queue %.1f (usual %.1f) | its CPU time %.1f, %u scenes, %u draws",
                        unsigned(p->frame), p->intervalUs / 1000.0, p->renderUs / 1000.0, p->renderAvgUs / 1000.0,
                        q[pf::perf::RenderResolve] / 1000.0, q[pf::perf::RenderPlan] / 1000.0,
                        q[pf::perf::RenderPrograms] / 1000.0, unsigned(q[pf::perf::RenderProgramCreates]),
                        q[pf::perf::RenderProgramCreateUs] / 1000.0, q[pf::perf::RenderLists] / 1000.0,
                        q[pf::perf::RenderListWait] / 1000.0, q[pf::perf::RenderUploadWait] / 1000.0,
                        q[pf::perf::RenderScenes] / 1000.0, p->queueUs / 1000.0, p->queueAvgUs / 1000.0,
                        q[pf::perf::RenderCpu] / 1000.0, unsigned(q[pf::perf::RenderSceneCount]),
                        unsigned(q[pf::perf::RenderDrawCount]));
        }
        // Every late present, whatever held it up: what the screen shows (a picture held for three refreshes or more).
        ++s_latePresents;
        s_latePresentMaxUs = std::max(s_latePresentMaxUs, p->intervalUs);
        if (p->intervalUs >= 58000)
            ++s_latePresents4;
        pf::perf::popSlowPresent();
    }
    const uint32_t frameUs = s_lastFrameEnd ? now - s_lastFrameEnd : 0;
    s_lastFrameEnd = now;
    if (now - s_hitchSince >= 10000000u)
    {
        if (s_hitchSince && pf::perf::hitch())
            pf::logInfo("hitch: 10 s, %u presents came %.1f ms or more after the one before, %u of them 58 ms or more "
                        "(longest %.1f ms)", unsigned(s_latePresents), pf::perf::HitchUs / 1000.0,
                        unsigned(s_latePresents4), s_latePresentMaxUs / 1000.0);
        s_latePresents = s_latePresents4 = s_latePresentMaxUs = 0;
        s_hitchSince = now;
        s_hitchLogs = 0;
    }
    if (s_limitMs > 0 && frameUs >= uint32_t(s_limitMs) * 1000u && frameUs < 5000000u && s_hitchLogs < 20)
    {
        ++s_hitchLogs;
        int top[4] = { -1, -1, -1, -1 };
        uint32_t listed = 0;
        for (int i = 0; i < PartCount; ++i)
        {
            listed += s_frameUs[i];
            for (int k = 0; k < 4; ++k)
                if (top[k] < 0 || s_frameUs[i] > s_frameUs[top[k]])
                {
                    for (int m = 3; m > k; --m)
                        top[m] = top[m - 1];
                    top[k] = i;
                    break;
                }
        }
        char text[300];
        int n = snprintf(text, sizeof(text), "hitch: frame %.1f ms:", frameUs / 1000.0);
        for (int k = 0; k < 4 && top[k] >= 0 && n > 0 && n < int(sizeof(text)) - 30; ++k)
            n += snprintf(text + n, sizeof(text) - n, " %x %.1f", unsigned(s_order[top[k]]), s_frameUs[top[k]] / 1000.0);
        if (n > 0 && n < int(sizeof(text)) - 30)
            snprintf(text + n, sizeof(text) - n, " | outside the calls %.1f",
                     frameUs > listed ? (frameUs - listed) / 1000.0 : 0.0);
        pf::logInfo("%s", text);
    }
    for (int i = 0; i < PartCount; ++i)
        s_frameUs[i] = 0;
}

int slot(uint32_t address)
{
    for (int i = 0; i < PartCount; ++i)
    {
        if (s_order[i] == address)
            return i;
    }
    return -1;
}

void line(uint32_t now)
{
    if (!s_sinceUs)
    {
        s_sinceUs = now;
        return;
    }
    if (now - s_sinceUs < 10000000u)
        return;
    const double frames = s_frames ? double(s_frames) : 1.0;
    const double frameMs = double(now - s_sinceUs) / 1000.0 / frames;
    char text[1400];
    int n = snprintf(text, sizeof(text), "frame_parts: %u frames, %.2f ms each; ms per frame (calls):",
                     unsigned(s_frames), frameMs);
    double sum = 0.0;
    for (int i = 0; i < PartCount && n > 0 && n < int(sizeof(text)) - 40; ++i)
    {
        const double ms = double(s_us[i]) / 1000.0 / frames;
        sum += ms;
        if (ms < 0.05)
            continue;
        if (s_calls[i] > s_frames + s_frames / 2)
            n += snprintf(text + n, sizeof(text) - n, " %x %.2f (%.1f)", unsigned(s_order[i]), ms,
                          double(s_calls[i]) / frames);
        else
            n += snprintf(text + n, sizeof(text) - n, " %x %.2f", unsigned(s_order[i]), ms);
    }
    if (n > 0 && n < int(sizeof(text)) - 40)
        snprintf(text + n, sizeof(text) - n, " | rest %.2f", frameMs - sum);
    pf::logInfo("%s", text);
    for (int i = 0; i < PartCount; ++i)
        s_us[i] = s_calls[i] = 0;
    s_frames = 0;
    s_sinceUs = now;
}

}

bool on()
{
    if (s_on < 0)
        s_on = pf::Config::getBool("frame_parts", false) || pf::timeline::enabled() ? 1 : 0;
    return s_on == 1;
}

// The event flush's native: marks the game thread.
void noteGame(const x86::CPU& cpu)
{
    if (!s_game)
        s_game = cpu.efs;
}

bool isGame(const x86::CPU& cpu)
{
    return s_game && cpu.efs == s_game;
}

// Game thread: how many of the timed calls it is inside (0: in MainLoop itself, between its calls).
int depth()
{
    return s_depth;
}

// 0: not the game thread; 2: nested or timing off (depth only); else the start time (odd).
uint32_t begin(const x86::CPU& cpu)
{
    if (!s_game || cpu.efs != s_game)
        return 0;
    if (s_depth++ != 0 || !on())
        return 2;
    return pf::ticksUsLow() | 1u;
}

void end(const x86::CPU& cpu, uint32_t address, uint32_t t0)
{
    (void)cpu;
    if (!t0)
        return;
    --s_depth;
    if (t0 == 2)
        return;
    const uint32_t now = pf::ticksUsLow();
    pf::timeline::span(pf::timeline::KindPart, t0 & ~1u, now, address);
    const int i = slot(address);
    if (i >= 0)
    {
        // t0 has its low bit set (begin), so it can be 1 us after the real start: an empty call would wrap.
        const int32_t us = int32_t(now - t0);
        s_us[i] += us > 0 ? uint32_t(us) : 0u;
        s_frameUs[i] += us > 0 ? uint32_t(us) : 0u;
        ++s_calls[i];
    }
    if (address == 0x699230)
    {
        ++s_frames;
        hitchCheck(now);
        line(now);
    }
}

}

void wrapperPulse(const char* where, x86::reg32 value);     // flush_offload.cpp

namespace display
{
// display_thread.cpp (overlap): MainLoop's calls.
bool beforeMainLoopCall(win32::WinApplication* app, x86::CPU& cpu, x86::reg32 address);
void afterMainLoopCall(win32::WinApplication* app, x86::CPU& cpu, x86::reg32 address);
void worldStepEnd(win32::WinApplication* app, x86::CPU& cpu);
}

namespace native
{

// Sim step rounding (setting sim_round, default off: runs sr_* 2026-12-15, frames already run 1 or 2 steps, 0-step
// frames are rare; no fps or smoothness change). The sim service 0x761150 adds the frame time to its accumulator
// [0xb4d7ec], runs no step while it is below one step [0x9ebb6c], else trunc(acc * rate [0x9ec0a8]) steps (at least 1,
// at most 8, then acc = 0), carries the rest and clamps it at 0. Frames a little shorter than a step thus ran no sim at
// all and the next one two steps: race frames alternated ~31 ms (0 steps, the picture repeats the world) and ~67 ms
// (2 steps), runs opp_med / opp_low 2026-12-15. A bias of half a step kept in the accumulator turns the truncation
// into rounding: one step per frame near the step rate, the rest carried in [-0.5, 0.5) step, the same game time on
// average. The game writes exactly 0 when it resets the accumulator; the bias goes back on then.
// timing_log: "sim_steps:" frames by steps run, every 10 s.
namespace
{
const x86::reg32 SimAccumulator = 0x00b4d7ec, SimStep = 0x009ebb6c, SimEnabled = 0x00b4cfe0;
uint32_t s_stepFrames[4] = {};
uint32_t s_stepsSince = 0;

// Setting sim_adaptive_ms (default 0 = off; experiment 2026-12-17): one step per frame whose length follows the frame,
// from the sim_hz step up to this many ms. With fixed 30 Hz steps 25-45 % of race frames ran two steps (~70 ms frames,
// the in-race hitches of run hitchqr: 0x5612c0 30-45 ms). Each frame the step constants simRatePresent (main.cpp) sets
// once are rewritten: [0x9ebb6c] step, [0x9ec0a8] rate, [0x9db360] the step loop's copy, and the engine's RPM sync
// gain [0xa63884] for that step length (same formula). Frames shorter than the base step still carry, as before.
const x86::reg32 SimRate = 0x009ec0a8, SimLoopStep = 0x009db360, RpmSyncGain = 0x00a63884;
float s_stepMsSum = 0.0f;
uint32_t s_stepCount = 0;

void simAdaptiveStep(float pending, float base, float maxStep, double inertia)
{
    float step = pending < base ? base : pending > maxStep ? maxStep : pending;
    if (step == pending)
        step = pending * 0.9999f;   // trunc(pending * rate) must give 1, not 0.99999
    if (step < base)
        step = base;
    rc::store<float>(SimStep, step);
    rc::store<float>(SimRate, 1.0f / step);
    rc::store<float>(SimLoopStep, step);
    const double f60 = 20.0 / 60.0 / inertia;
    double gain = 20.0;
    if (f60 < 1.0 && step > 1.0f / 60.0f)
        gain = (1.0 - std::pow(1.0 - f60, 60.0 * step)) * inertia / step;
    rc::store<float>(RpmSyncGain, float(gain));
}

void simServiceRounded(win32::WinApplication* app, x86::CPU& cpu)
{
    static int s_round = -1;
    static float s_base = 0.0f, s_max = 0.0f;
    static double s_inertia = 0.5;
    if (s_round < 0)
    {
        s_round = pf::Config::getBool("sim_round", false) ? 1 : 0;
        const int ms = pf::Config::getInt("sim_adaptive_ms", 0);
        int hz = pf::Config::getInt("sim_hz", 30);
        if (hz < 20 || hz > 120)
            hz = 60;
        if (ms > 0)
        {
            s_base = 1.0f / float(hz);
            s_max = float(ms < 34 ? 34 : ms > 67 ? 67 : ms) / 1000.0f;
            if (s_max < s_base)
                s_max = s_base;
            s_inertia = pf::Config::getInt("sim_sync_inertia_pct", 50) / 100.0;
            s_round = 0;
            pf::logInfo("sim_adaptive: one step per frame, %.1f..%.1f ms", s_base * 1000.0f, s_max * 1000.0f);
        }
    }
    const bool on = rc::ld32(SimEnabled) != 0 && rc::ldf32(SimStep) > 0.0f;
    if (s_max > 0.0f && on)
        simAdaptiveStep(rc::ldf32(SimAccumulator) + rc::ldf32(cpu.esp + 4), s_base, s_max, s_inertia);
    const float step = rc::ldf32(SimStep);
    if (s_round && on && rc::ldf32(SimAccumulator) == 0.0f)
        rc::store<float>(SimAccumulator, 0.5f * step);
    const float before = rc::ldf32(SimAccumulator) + rc::ldf32(cpu.esp + 4);
    sub_761150_guest(app, cpu);
    if (!on)
        return;
    const float after = rc::ldf32(SimAccumulator);
    int steps = int((before - after) / step + 0.5f);
    if (steps < 0)
        steps = 0;
    ++s_stepFrames[steps > 3 ? 3 : steps];
    s_stepMsSum += float(steps) * step * 1000.0f;
    s_stepCount += uint32_t(steps);
    const uint32_t now = pf::ticksUsLow();
    if (now - s_stepsSince >= 10000000u)
    {
        s_stepsSince = now;
        if (pf::perf::enabled())
            pf::logInfo("sim_steps: 10 s, frames with 0 / 1 / 2 / 3+ steps: %u / %u / %u / %u (sim_round %s), "
                        "mean step %.1f ms", unsigned(s_stepFrames[0]), unsigned(s_stepFrames[1]),
                        unsigned(s_stepFrames[2]), unsigned(s_stepFrames[3]), s_round ? "on" : "off",
                        s_stepCount ? s_stepMsSum / float(s_stepCount) : 0.0f);
        s_stepMsSum = 0.0f;
        s_stepCount = 0;
        s_stepFrames[0] = s_stepFrames[1] = s_stepFrames[2] = s_stepFrames[3] = 0;
    }
}
}

#define DEFINE_NATIVE(a)                                                        \
    void sub_##a(win32::WinApplication* app, x86::CPU& cpu)                     \
    {                                                                           \
        if (display::beforeMainLoopCall(app, cpu, 0x##a))                       \
            return;                                                             \
        const uint32_t t0 = frameparts::begin(cpu);                             \
        if (0x##a == 0x761150)                                                  \
            simServiceRounded(app, cpu);                                        \
        else if (0x##a == 0x6a2610)                                             \
            display::worldStepEnd(app, cpu);                                    \
        else                                                                    \
            sub_##a##_guest(app, cpu);                                          \
        frameparts::end(cpu, 0x##a, t0);                                        \
        wrapperPulse("after call", 0x##a);                                      \
        display::afterMainLoopCall(app, cpu, 0x##a);                            \
    }
FRAME_PART_NATIVES(DEFINE_NATIVE)
#undef DEFINE_NATIVE

}

}
