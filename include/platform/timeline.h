#ifndef PLATFORM_TIMELINE_H_
#define PLATFORM_TIMELINE_H_

#include <cstdint>

// Timeline recorder (setting timeline=on, 2026-12-17): spans of every thread with start, length, kind and an
// argument, in one fixed buffer. It starts when the game asks (start(), the nfsc side: timeline_delay seconds into a
// race), stops when the buffer is full or after timeline_seconds, and is written once to
// ux0:data/NFSCVITA/timeline.bin. tools/timeline.py turns it into a Chrome / Perfetto trace and a per-frame summary
// of what the game thread waited for. All times are sceKernelGetProcessTimeLow microseconds.
namespace pf { namespace timeline {

enum Kind : uint16_t
{
    KindPart = 1,           // game thread: a MainLoop call (frame_parts), arg = guest address
    KindLockWait,           // a guest thread without the execution lock (released .. re-taken), arg = perf::Block
    KindDisplayCall,        // display thread: Main_DisplayFrame 0x699230
    KindBarrier,            // game thread waiting for the display call, arg = site
    KindCritWait,           // waiting for a critical section, arg = guest address of the section
    KindCritHold,           // holding a critical section (>= HoldMinUs), arg = guest address
    KindRender,             // render thread: building and queueing a frame, arg = frame index
    KindQueueWait,          // render thread: sceGxmDisplayQueueAddEntry
    KindGpu,                // GPU busy on a frame (estimated from the display callback), arg = frame index
    KindFlip,               // display callback: frame buffer set and vblank wait
    KindSlotWait,           // game thread: waiting for a free frame slot (FenceWait included)
    KindPresent,            // game thread: an instant at each present (length 0), arg = frame count
    KindSoundUpdate,        // audio side: one mixing tick of EA's audio thread
    KindSleep,              // Sleep, arg = requested ms (low 16 bits), caller's return address low 16 bits (high)
    KindMovie,              // a movie from its first frame to its end, arg = frames decoded
    KindQueueRun,           // Direct3D queue thread: running published records (flush jobs inside), arg = words
    KindQueueJob,           // Direct3D queue thread: one flush job (flush_offload.cpp), arg = its records
    KindDrain,              // a producer waiting for the queue thread to run its records (waitRead)
    KindHudRun,             // game thread: the HUD runner (display_thread.cpp hud_ahead)
    KindExecHold,           // a thread other than the game's holding the execution lock (>= HoldMinUs), arg = cpu.ip
    KindRelock,             // game thread waiting for the execution lock (>= HoldMinUs), arg = the first holder's guest
                            // thread id, bit 16 set when its priority was raised (lock_boost)
    KindGpuVertex = 22,     // GPU vertex work of a scene (gpu_time=on), arg = width << 16 | height
    KindGpuFragment,        // GPU fragment work of a scene
    KindCount
};

const uint32_t HoldMinUs = 300;

extern volatile bool g_recording;

inline bool recording() { return g_recording; }

// Read the settings (timeline, timeline_events, timeline_seconds); allocate the buffer when on.
void configure();
bool enabled();
// Begin recording (idempotent); the nfsc side decides when.
void start();
// A finished span of the calling thread.
void span(Kind kind, uint32_t startUs, uint32_t endUs, uint32_t arg = 0);
// Game thread, once per present: stops after timeline_seconds and writes the file when stopped.
void poll();

}}

#endif
