// The HUD map's line mesh draw natively (generate.py NATIVE_OVERRIDES).
//
// 00742df0 (thiscall, 9 stack arguments, ret 0x24): data, bytes, unused, colours, texture, mask texture (or 0), map
// matrix, offset (x, y), scale (x, y). The data is a list of triangle fans: a header word (bits 0-23 one colour bit
// per vertex, bits 24-31 the vertex count n) and n points (x, y floats). The game locks the vertex buffer [0xb43044]
// (discard), and per vertex transforms (x, y, 1) twice through D3DXVec3Transform (wrapper 0046efe0 -> 0070e080 ->
// the d3dx9 import): by the map matrix (argument 7) and by the object's matrix (this + 0x10). It writes 32-byte
// vertices: the second result scaled to clip space (x * [0x9e8f8c] - 1, -(y * [0x9e8f88] - 1), 1), a colour word
// and a colour pair chosen by the vertex's bit (set: colours +0x10, +0, +4; clear: +0x14, +8, +0xc), and the first
// result less the offset times the scale (the mask's texture coordinate). At most 5000 vertices: a fan that would pass
// that ends the list. Then it unlocks, binds the buffer (stream 0, stride 0x20), ends the current effect wrapper
// [0xab0ba4] (00713920), sets the HUD wrapper's [0xb42fd8] textures 0x26 and 0x3d (00713aa0), starts it
// (0071e4e0), draws each fan (DrawPrimitive, triangle fan, n - 2), ends it and starts the previous wrapper again.
//
// About 2.9 ms of a race frame (Challenge profile, 2026-12-12), most of it the two guest calls per vertex. Here the
// fill runs in one native loop: the transform is D3DXVec3Transform's own NEON form (d3dx9_30.cpp), the rest the
// translated x87 code's double steps with float stores, so the vertices are bit-identical; every other call is the
// guest's, in its order. Setting native_hud=off runs the translated body; native_hud_check=N compares the first N
// calls' vertices with the translated body's (read back from the vertex buffer).

#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <recomp.h>
#include <x86.h>

#include "nfsc_reloc.h"

#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <vector>

namespace nfsc
{

void sub_742df0_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

using x86::reg32;

const reg32 HudVertexBuffer = 0x00b43044;
const reg32 DevicePointer = 0x00ab0abc;
const reg32 CurrentWrapper = 0x00ab0ba4;

// A relocated word as cpu's translated code reads it (generate.py RELOC_GROUPS: the HUD runner of
// display_thread.cpp hud_ahead reads its copy of the current wrapper).
reg32 relocated(const x86::CPU& cpu, reg32 address)
{
    for (const reloc::Range& r : reloc::Ranges)
        if (address >= r.lo && address < r.hi)
            return address + cpu.reloc[r.group];
    return address;
}
const reg32 HudWrapper = 0x00b42fd8;
const reg32 ClipScaleX = 0x009e8f8c;    // written at run time (RDATA_WRITTEN): read per call
const reg32 ClipScaleY = 0x009e8f88;
const reg32 One = 0x009c2478;
const reg32 WrapperEnd = 0x00713920;
const reg32 WrapperTexture = 0x00713aa0;
const reg32 WrapperBegin = 0x0071e4e0;
const uint32_t MaxVertices = 5000;
const uint32_t VertexBytes = 32;

bool hudNative()
{
    static pf::LazyBool s_on;
    return s_on.get("native_hud", true);
}

inline double ldf(reg32 address)
{
    return double(rc::ldf32(address));
}

// Calls a guest function or method below the current stack (thiscall: ecx; stdcall or cdecl arguments in order),
// keeping the registers; returns eax.
reg32 call(win32::WinApplication* app, x86::CPU& cpu, reg32 fn, reg32 ecx, std::initializer_list<reg32> args)
{
    const reg32 ebx = cpu.ebx, edx = cpu.edx, esi = cpu.esi, edi = cpu.edi, ebp = cpu.ebp, esp = cpu.esp;
    cpu.esp = (cpu.esp - 0x100) & ~0xfu;
    for (auto it = args.end(); it != args.begin();)
    {
        cpu.esp -= 4;
        rc::st32(cpu.esp, *--it);
    }
    cpu.esp -= 4;
    rc::st32(cpu.esp, fn);
    cpu.ecx = ecx;
    app->dynamic_call(fn, cpu);
    const reg32 result = cpu.eax;
    cpu.ebx = ebx, cpu.edx = edx, cpu.esi = esi, cpu.edi = edi, cpu.ebp = ebp;
    cpu.esp = esp;
    return result;
}

reg32 method(reg32 object, reg32 offset)
{
    return rc::ld32(rc::ld32(object) + offset);
}

// (x, y, 1, 1) * m as D3DXVec3Transform computes it (d3dx9_30.cpp transformNeon).
inline void transform(float x, float y, const float* m, float* out)
{
#ifdef __ARM_NEON
    const float32x2_t lo = vset_lane_f32(y, vdup_n_f32(x), 1);
    const float32x2_t hi = vdup_n_f32(1.0f);
    float32x4_t r = vmulq_lane_f32(vld1q_f32(m), lo, 0);
    r = vmlaq_lane_f32(r, vld1q_f32(m + 4), lo, 1);
    r = vmlaq_lane_f32(r, vld1q_f32(m + 8), hi, 0);
    r = vmlaq_lane_f32(r, vld1q_f32(m + 12), hi, 1);
    vst1q_f32(out, r);
#else
    const float v[4] = { x, y, 1.0f, 1.0f };
    for (int j = 0; j < 4; ++j)
        out[j] = v[0] * m[j] + v[1] * m[4 + j] + v[2] * m[8 + j] + v[3] * m[12 + j];
#endif
}

struct Args
{
    reg32 data, bytes, colours, texture, mask, map, offset, scale;
};

Args readArgs(const x86::CPU& cpu)
{
    const reg32 a = cpu.esp + 4;
    Args r;
    r.data = rc::ld32(a);
    r.bytes = rc::ld32(a + 4);
    r.colours = rc::ld32(a + 12);
    r.texture = rc::ld32(a + 16);
    r.mask = rc::ld32(a + 20);
    r.map = rc::ld32(a + 24);
    r.offset = rc::ld32(a + 28);
    r.scale = rc::ld32(a + 32);
    return r;
}

struct Counts
{
    uint32_t vertices = 0, fans = 0;
};

// The vertex fill of 00742df0 into dst (host, MaxVertices * 32 bytes; null: count only).
Counts fill(const Args& a, reg32 self, uint32_t* dst)
{
    Counts c;
    float m1[16], m2[16];
    memcpy(m1, rc::host(a.map), sizeof(m1));
    memcpy(m2, rc::host(self + 0x10), sizeof(m2));
    const double kx = ldf(ClipScaleX), ky = ldf(ClipScaleY), one = ldf(One);
    const double ox = ldf(a.offset), oy = ldf(a.offset + 4), sx = ldf(a.scale), sy = ldf(a.scale + 4);
    const uint32_t set0 = rc::ld32(a.colours), set1 = rc::ld32(a.colours + 4), set4 = rc::ld32(a.colours + 0x10);
    const uint32_t clear2 = rc::ld32(a.colours + 8), clear3 = rc::ld32(a.colours + 0xc),
                   clear5 = rc::ld32(a.colours + 0x14);
    const reg32 end = a.data + a.bytes;
    reg32 rec = a.data;
    while (rec < end)
    {
        const uint32_t head = rc::ld32(rec);
        const uint32_t n = head >> 24;
        if (c.vertices + n > MaxVertices)
            break;
        if (dst)
        {
            uint32_t bits = head & 0xffffff;
            uint32_t* out = dst + size_t(c.vertices) * (VertexBytes / 4);
            reg32 p = rec + 4;
            for (uint32_t k = 0; k < n; ++k, p += 8, out += VertexBytes / 4, bits >>= 1)
            {
                const float x = rc::ldf32(p), y = rc::ldf32(p + 4);
                float o1[4], o2[4];
                transform(x, y, m1, o1);
                transform(x, y, m2, o2);
                const float v0 = float(double(o2[0]) * kx - one);
                const float v1 = float(-(double(o2[1]) * ky - one));
                const float v2 = 1.0f;
                const float t0 = float((double(o1[0]) - ox) * sx);
                const float t1 = float((double(o1[1]) - oy) * sy);
                memcpy(out + 0, &v0, 4);
                memcpy(out + 1, &v1, 4);
                memcpy(out + 2, &v2, 4);
                const bool bit = bits & 1;
                out[3] = bit ? set4 : clear5;
                out[4] = bit ? set0 : clear2;
                out[5] = bit ? set1 : clear3;
                memcpy(out + 6, &t0, 4);
                memcpy(out + 7, &t1, 4);
            }
        }
        c.vertices += n;
        ++c.fans;
        rec += 4 + 8 * n;
    }
    return c;
}

uint32_t s_vertices[MaxVertices * (VertexBytes / 4)];

// The calls after the fill, as the guest makes them.
reg32 drawFans(win32::WinApplication* app, x86::CPU& cpu, const Args& a, uint32_t fans)
{
    const reg32 vb = rc::ld32(HudVertexBuffer);
    const reg32 device = rc::ld32(DevicePointer);
    call(app, cpu, method(device, 0x190), rc::ld32(device), { device, 0, vb, 0, VertexBytes });
    const reg32 previous = rc::ld32(relocated(cpu, CurrentWrapper));
    if (previous)
        call(app, cpu, WrapperEnd, previous, {});
    call(app, cpu, WrapperTexture, rc::ld32(HudWrapper), { 0x26, rc::ld32(rc::ld32(a.texture) + 0x10) });
    call(app, cpu, WrapperTexture, rc::ld32(HudWrapper), { 0x3d, a.mask ? rc::ld32(rc::ld32(a.mask) + 0x10) : 0 });
    call(app, cpu, WrapperBegin, rc::ld32(HudWrapper), { 0 });
    reg32 rec = a.data, start = 0;
    for (uint32_t f = 0; f < fans; ++f)
    {
        const uint32_t n = rc::ld8(rec + 3);
        const reg32 dev = rc::ld32(DevicePointer);
        call(app, cpu, method(dev, 0x144), rc::ld32(dev), { dev, 6, start, reg32(n - 2) });
        start += rc::ld8(rec + 3);
        rec += 4 + 8 * n;
    }
    reg32 result = call(app, cpu, WrapperEnd, rc::ld32(relocated(cpu, CurrentWrapper)), {});
    if (previous)
        result = call(app, cpu, WrapperBegin, previous, { 0 });
    return result;
}

// native_hud_check: the translated body runs; its vertices, read back from the buffer, are compared with ours.
void checked(win32::WinApplication* app, x86::CPU& cpu, int& left)
{
    --left;
    const Args a = readArgs(cpu);
    std::vector<uint32_t> mine(MaxVertices * (VertexBytes / 4));
    const Counts c = fill(a, cpu.ecx, mine.data());
    sub_742df0_guest(app, cpu);
    if (cpu.terminate)
        return;
    static int s_calls = 0, s_differ = 0;
    ++s_calls;
    const reg32 vb = rc::ld32(HudVertexBuffer);
    const reg32 slot = (cpu.esp - 0x20) & ~3u;
    rc::st32(slot, 0);
    call(app, cpu, method(vb, 0x2c), rc::ld32(vb), { vb, 0, 0, slot, 0x10 });     // D3DLOCK_READONLY
    const reg32 data = rc::ld32(slot);
    bool same = data != 0;
    uint32_t at = 0;
    if (data)
    {
        const uint8_t* theirs = rc::host(data);
        for (at = 0; at < c.vertices * VertexBytes; ++at)
            if (theirs[at] != reinterpret_cast<const uint8_t*>(mine.data())[at])
            {
                same = false;
                break;
            }
    }
    call(app, cpu, method(vb, 0x30), rc::ld32(vb), { vb });
    if (!same && ++s_differ <= 8)
        pf::logError("native hud: map mesh differs at byte %u of %u (%u fans; buffer 0x%08x)", unsigned(at),
                     unsigned(c.vertices * VertexBytes), unsigned(c.fans), unsigned(data));
    if (left == 0)
        pf::logInfo("native check: hud map mesh 0x742df0: %d calls, %d differ (last %u vertices, %u fans)", s_calls,
                    s_differ, unsigned(c.vertices), unsigned(c.fans));
}

}

namespace native
{

void sub_742df0(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!hudNative())
        return sub_742df0_guest(app, cpu);
    static int s_checks = -1;
    if (s_checks < 0)
        s_checks = pf::Config::getInt("native_hud_check", 0);
    if (s_checks > 0)
        return checked(app, cpu, s_checks);
    const reg32 esp = cpu.esp, self = cpu.ecx;
    const Args a = readArgs(cpu);
    const reg32 vb = rc::ld32(HudVertexBuffer);
    const reg32 slot = (esp - 0x20) & ~3u;
    rc::st32(slot, 0);
    // The fill first, then a lock of only the bytes it wrote (the game locks all 160000 bytes): an Unlock over
    // 128 KB does not fit the Direct3D queue and waited for it to run empty, 6-9 ms once a frame in races (run
    // relock_on, native drains by return address: bufferUnlock). DISCARD leaves the rest undefined either way and
    // the fans draw only what was written.
    const Counts c = fill(a, self, s_vertices);
    const uint32_t bytes = std::max<uint32_t>(c.vertices, 1) * VertexBytes;
    call(app, cpu, method(vb, 0x2c), rc::ld32(vb), { vb, 0, bytes, slot, 0x2000 });    // D3DLOCK_DISCARD
    if (cpu.terminate)
        return;
    const reg32 data = rc::ld32(slot);
    if (data)
        memcpy(rc::host(data), s_vertices, size_t(c.vertices) * VertexBytes);
    call(app, cpu, method(vb, 0x30), rc::ld32(vb), { vb });
    cpu.eax = drawFans(app, cpu, a, c.fans);
    cpu.esp = esp + 4 + 0x24;   // ret 0x24
}

}

}
