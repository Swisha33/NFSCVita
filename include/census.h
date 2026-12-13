#ifndef NFSC_CENSUS_H_
#define NFSC_CENSUS_H_

// Memory census (census builds only: cmake -DNFSC_CENSUS=ON, tools/build.ps1 -Census): which guest memory the
// game's display call (Main_DisplayFrame 0x699230) and the rest of the frame read and write, to find the state a
// display call running on another core beside the game thread would share with it (src/nfsc/census.cpp).
//
// Every guest load and store of the translated code (recomp.h), the rep string helpers and MemoryAccessor
// (WinApplication::getMemory) report here while a census window is open. Native code that uses host pointers
// (rc::host, MemoryAccessor's operator&) is not seen: census runs turn the display path's natives off (native_math,
// native_scenery, native_hud, flush_offload settings) so that their translated bodies run.

#include <x86.h>
#include <cstddef>

namespace census
{

#ifdef NFSC_CENSUS

// True while the census records (a window is open); a plain global for the inline checks.
extern volatile bool g_recording;

// Records one access of size bytes at address; the site is this function's return address, in the function the
// inline checks below were inlined into (translated code, the rep helpers' callers, MemoryAccessor's users).
[[gnu::noinline]] void access(x86::reg32 address, x86::reg32 size, bool write);

inline void load(x86::reg32 address, x86::reg32 size)
{
    if (g_recording) [[unlikely]]
        access(address, size, false);
}

inline void store(x86::reg32 address, x86::reg32 size)
{
    if (g_recording) [[unlikely]]
        access(address, size, true);
}

#else

inline void load(x86::reg32, x86::reg32) {}
inline void store(x86::reg32, x86::reg32) {}

#endif

}

#endif
