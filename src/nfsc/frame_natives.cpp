// Native overrides of per-frame guest functions (generate.py NATIVE_OVERRIDES).
//
// 0072e460 draws one view of the world. The car environment map loop (0072ecea..0072ed1a, in 0072eba0 while
// g_CarEnvironmentMapEnable [0xa65340] is on and the game flow [0xa99bbc] is 6) calls it for the six cube-face views
// at 0xb4ba10 + 0x80 * face with [0xab0b98] = 1: ~1.9 ms of a ~44 ms frame (stack profile, run 377). Setting
// envmap_interval=n (1..6, default 3; 1 = every face every frame, as the game) redraws a face only when its picture
// is at least n frames old, and at most ceil(6 / n) faces a frame; the other faces keep the previous picture.
// The game itself picks the faces by detail level (scheduler 00721a68, divisor table 0xa63b18, rows 0xa63b28): High
// all six every frame, Medium faces 3 and 5 every frame plus one of 0 / 1 / 2 / 4, Low one face a frame
// ([0xab0a78] % 6). An age rule (counting only views that recorded draws) keeps High at two faces a frame and leaves Low as the
// game draws it. The rule before
// (face f only in frames where f % n == frame % n) locked onto the phase between Low's counter and ours: depending
// on that phase Low drew all six faces or none (a black car reflection).
// No face is drawn while no fragment program samples the cube map (win32::d3d9::g_carCubeSampled): the Carbon car
// path (ccar_f) leaves the environment map out, and nothing else reads it, so the game's 2-6 world views a frame were
// drawn for nothing. Setting envmap_unused=draw keeps drawing them.
//
// 0046cec0 reads QueryPerformanceCounter and shifts it right by [0xa8534c] (0087edf0: arithmetic 64-bit shift; 64 or
// more gives the sign). The section loader calls it per resource; natively it skips the import thunk.

#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/time.h>
#include <recomp.h>
#include <x86.h>

#include <algorithm>
#include <cstring>

namespace nfsc { namespace frameparts {
uint32_t begin(const x86::CPU& cpu);
void end(const x86::CPU& cpu, uint32_t address, uint32_t t0);
void noteGame(const x86::CPU& cpu);
}}


namespace nfsc
{

void sub_72e460_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_46cec0_guest(win32::WinApplication* app, x86::CPU& cpu);

uint32_t g_presentedFrames = 0;     // main.cpp framePresent

}

namespace win32 { namespace d3d9 { extern bool g_carCubeSampled; extern uint32_t g_drawsIssued; } }

namespace nfsc
{

namespace
{

using x86::reg32;

const reg32 FirstFaceView = 0x00b4ba10, FaceViewStride = 0x80, FaceCount = 6, InEnvLoop = 0x00ab0b98;

int envmapInterval()
{
    static int s_interval = 0;     // 0: not read yet (a plain static: no guard check per call)
    if (!s_interval)
    {
        s_interval = std::min(std::max(pf::Config::getInt("envmap_interval", 3), 1), 6);
        if (s_interval > 1)
            pf::logInfo("envmap: car environment map faces drawn over %d frames (envmap_interval)", s_interval);
    }
    return s_interval;
}

bool skipUnusedFaces()
{
    static int s_skip = -1;
    if (s_skip < 0)
    {
        s_skip = strcmp(pf::Config::getString("envmap_unused", "skip"), "draw") != 0;
        pf::logInfo("envmap: faces %s while no shader samples the car environment map (envmap_unused)",
                    s_skip ? "skipped" : "drawn");
    }
    return s_skip != 0;
}

}

namespace native
{

void sub_72e460(win32::WinApplication* app, x86::CPU& cpu)
{
    const int interval = envmapInterval();
    if (rc::ld32(InEnvLoop) == 1 && !win32::d3d9::g_carCubeSampled && skipUnusedFaces())
    {
        const reg32 offset = rc::ld32(cpu.esp + 4) - FirstFaceView;
        if (offset < FaceViewStride * FaceCount && offset % FaceViewStride == 0)
        {
            cpu.esp += 4;   // cdecl: pop the return address only
            return;
        }
    }
    if (interval > 1 && rc::ld32(InEnvLoop) == 1)
    {
        const reg32 view = rc::ld32(cpu.esp + 4);
        const reg32 offset = view - FirstFaceView;
        if (offset < FaceViewStride * FaceCount && offset % FaceViewStride == 0)
        {
            const uint32_t face = offset / FaceViewStride;
            const uint32_t frame = g_presentedFrames, n = uint32_t(interval);
            const uint32_t budget = (FaceCount + n - 1) / n;
            static uint32_t s_drawnAt[FaceCount];      // frame each face was last drawn
            static bool s_drawn[FaceCount];             // drawn at least once
            static uint32_t s_frame = ~0u, s_drawnThisFrame = 0;
            // Diagnostics: requests, draws and what the old phase rule would have drawn, for the first 3 x 600 frames.
            static uint32_t s_requests = 0, s_draws = 0, s_phaseRule = 0, s_reportFrom = 0, s_reports = 0;
            if (frame != s_frame)
            {
                s_frame = frame;
                s_drawnThisFrame = 0;
                if (s_reports < 3 && s_requests && frame - s_reportFrom >= 600)
                {
                    pf::logInfo("envmap: %u frames: %u face requests, %u drawn (the old phase rule: %u)",
                                frame - s_reportFrom, s_requests, s_draws, s_phaseRule);
                    ++s_reports;
                    s_requests = s_draws = s_phaseRule = 0;
                    s_reportFrom = frame;
                }
                if (!s_requests && !s_draws)
                    s_reportFrom = s_reports ? s_reportFrom : frame;
            }
            ++s_requests;
            s_phaseRule += face % n == frame % n;
            // The age counts only views that drew something: the game itself skips most face views (Low draws one
            // face a frame), and counting those calls as drawn skipped the game's real draw of that face for good
            // (half or all of the cube stayed black, a random dark car; runs cs1-cs3, 2026-12-08).
            const bool old = !s_drawn[face] || frame - s_drawnAt[face] >= n;
            if (!old || s_drawnThisFrame >= budget)
            {
                cpu.esp += 4;   // cdecl: pop the return address only
                return;
            }
            const uint32_t before = win32::d3d9::g_drawsIssued;
            sub_72e460_guest(app, cpu);
            if (win32::d3d9::g_drawsIssued != before)
            {
                s_drawn[face] = true;
                s_drawnAt[face] = frame;
                ++s_drawnThisFrame;
                ++s_draws;
            }
            return;
        }
    }
    sub_72e460_guest(app, cpu);
}

void sub_46cec0(win32::WinApplication* app, x86::CPU& cpu);

static void sub_46cec0_timed(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyBool s_native_setting;
    const bool s_native = s_native_setting.get("timer_native", true);
    if (!s_native)
        return sub_46cec0_guest(app, cpu);
    const int64_t now = int64_t(pf::ticksUs());
    const reg32 shift = rc::ld32(0x00a8534c);
    const uint32_t cl = shift & 0xff;
    const int64_t result = cl >= 64 ? (now < 0 ? -1 : 0) : (now >> cl);
    cpu.eax = reg32(uint64_t(result));
    cpu.edx = reg32(uint64_t(result) >> 32);
    cpu.ecx = cl >= 32 && cl < 64 ? ((shift & ~0xffu) | (cl & 0x1f)) : shift;
    cpu.esp += 4;
}

// frame_parts=on (frame_parts.cpp): the call's wall time on the game thread.
void sub_46cec0(win32::WinApplication* app, x86::CPU& cpu)
{
    const uint32_t t0 = frameparts::begin(cpu);
    sub_46cec0_timed(app, cpu);
    frameparts::end(cpu, 0x46cec0, t0);
}

}

}
