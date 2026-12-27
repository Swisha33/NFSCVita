#ifndef PLATFORM_GXM_GPU_TIME_H_
#define PLATFORM_GXM_GPU_TIME_H_

// GPU time of every scene (setting gpu_time=on with timing_log=on, development): each sceGxmEndScene gets a vertex and
// a fragment notification; two threads wait for them in order and note when the GPU wrote them. Unlike perf::gpuBusy
// (the display callback's estimate, known only for frames the display had to wait for) this covers every frame.
// A scene's vertex work runs from the later of its submission and the previous scene's vertex end, its fragment work
// from the later of its own vertex end and the previous scene's fragment end (the GPU runs each kind in order).
#include <psp2/gxm.h>
#include <cstdint>

namespace pf { namespace gxm { namespace gputime {

// Render thread, before a frame's scenes: its number (render::Frame::index), for the "gpu_group:" lines.
void beginFrame(uint32_t index);
// Render thread, before the first scene.
void init(volatile unsigned int* notifications);
// sceGxmEndScene; fragmentDone: the caller's own notification or null. last: the frame's last scene.
void endScene(SceGxmContext* context, const SceGxmNotification* fragmentDone, uint32_t width, uint32_t height,
              uint32_t draws, bool depth, bool last);

}}}

#endif
