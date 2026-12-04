#ifndef NFSC_SCENERY_NATIVES_H_
#define NFSC_SCENERY_NATIVES_H_

#include <x86.h>

#include <cstdint>

namespace nfsc
{

// native_math.cpp: the arithmetic of 0071b630 (box against the 6 planes at view + 0x140; 0 outside,
// 1 crossing, 2 inside; view = the view object's first field, [this] in 0071b630) and of 0079f9c0 (scenery size for the view parameters at view: false when the centre is
// behind the view, else size and distance), bit-identical to the translated bodies.
int boxInView(x86::reg32 view, const float* lo, const float* hi);
bool scenerySize(x86::reg32 view, x86::reg32 pos, double r, int64_t& size, float& distance);

}

#endif
