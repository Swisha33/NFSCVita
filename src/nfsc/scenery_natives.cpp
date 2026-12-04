// Native scenery tree walk (generate.py NATIVE_OVERRIDES), after the valentinorzusa fork's render_natives.cpp but
// following the game's code instruction by instruction (the fork also culls by its own size thresholds and keeps
// crane-like objects; this one draws exactly what the game draws).
//
// 0079fdb0 (thiscall section, view parameters; ret 4): walks the section's box tree (nodes of 48 bytes from
//   [this + 0x2c]: min, max, child count at +0x0c, children int16 at +0x1c: >= 0 an instance, < 0 a node at
//   tree - child * 48) with its own stack of 64 (node, visibility) pairs, last in first out. A node still crossing
//   the view (visibility 1) is tested against the 6 planes (0071b630); children inherit the result.
// 0079fa60 (thiscall section; instance index, view parameters, visibility; ret 0xc): one instance (96 bytes from
//   [this + 0x20]): occlusion group bit, flag tests against the view flags (view + 4), the plane test when still
//   crossing, the on-screen size (0079f9c0, radius = info + 0x38 + 6), the model by size and detail level (info at
//   [this + 0x18] + index * 72: +0x28 high, +0x30 low, +0x34 reflection), then one 12-byte entry (model + visibility,
//   matrix, instance) at the view's cursor (view + 0x0c, end view + 0x10), the matrix from the frame pool 00402850.
// Per instance the translated code went through six calls and the x87 stack; the walk was about 3.3 ms of a race
// frame on the game thread (sampler, High).
//
// Settings: native_scenery=off runs the translated bodies; native_scenery_check=N compares the first N walks with
// the translated walk on the same input (entries and matrices) and logs any difference.

#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <recomp.h>
#include <x86.h>

#include "scenery_natives.h"

#include <cmath>
#include <cstring>
#include <vector>

namespace nfsc
{

void sub_79fdb0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_79fa60_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_79a910(win32::WinApplication* app, x86::CPU& cpu);
void sub_79a960(win32::WinApplication* app, x86::CPU& cpu);
void sub_7b39b0(win32::WinApplication* app, x86::CPU& cpu);
void sub_46efb0(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

using x86::reg32;

constexpr reg32 RadiusBias = 0x009ee7c8;    // 6.0
constexpr reg32 RaisedZ = 0x009ee7cc;       // 2.0
constexpr reg32 FarDistance = 0x009ee7d0;   // 25.0
constexpr reg32 LowRatio = 0x009ee7dc;      // 8.7
constexpr reg32 SwayRate = 0x009ee7a4;      // 60.0
constexpr reg32 ReflectionMode = 0x00a65398;    // 00712c90: [a65398] < 2
constexpr reg32 DetailLevel = 0x00ab0a38;       // 0070fb50
constexpr reg32 WorldDetail = 0x00a65370;       // 007110c0: 2 when 2 or 3
constexpr reg32 PoolNext = 0x00a8ff34, PoolEnd = 0x00a8ff38, PoolFull = 0x00a8ff44, PoolMissed = 0x00a8ff48;

bool s_guestWalk = false;   // check mode: the translated walk's 0079fa60 calls run translated too

bool nativeOn()
{
    static pf::LazyBool s_on;
    return s_on.get("native_scenery", true);
}

inline double ldf(reg32 address)
{
    return double(rc::ldf32(address));
}

struct View
{
    reg32 params;       // view parameters (the argument)
    reg32 view;         // [params]: the view object (0x7b39b0's argument)
    reg32 planes;       // [[params]]: its first field, the 6 planes at +0x140 (0071b630: mov eax, [this])
    reg32 flags;        // [params + 4]
    int32_t occlusion;  // [params + 0x44]
};

// Calls a guest cdecl function with args below the scratch address; false when the thread ends.
template <size_t N>
bool callGuest(win32::WinApplication* app, x86::CPU& cpu, reg32 scratch, void (*fn)(win32::WinApplication*, x86::CPU&),
               const reg32 (&args)[N])
{
    cpu.esp = scratch - 4 * (N + 1);
    rc::st32(cpu.esp, 0);
    for (size_t i = 0; i < N; ++i)
        rc::st32(cpu.esp + 4 + 4 * reg32(i), args[i]);
    fn(app, cpu);
    return !cpu.terminate;
}

// 0079fa60 for one instance. scratch: 16-aligned guest stack space below which the helper calls go (the sway matrix
// takes the 64 bytes above it). False only when the thread ends.
bool enqueue(win32::WinApplication* app, x86::CPU& cpu, reg32 section, const View& v, int32_t index, reg32 visibility,
             reg32 scratch)
{
    const reg32 inst = rc::ld32(section + 0x20) + reg32(index) * 96;
    if (v.occlusion >= 0)
    {
        const int32_t group = int16_t(rc::ld16(inst + 0x1c));
        const reg32 byte = rc::ld32(section + 0x34) + reg32((group << 7) + (v.occlusion >> 3));
        if (rc::ld8(byte) & uint8_t(1u << (v.occlusion & 7)))
            return true;
    }
    reg32 flags = rc::ld32(inst + 0x0c);
    if ((flags & 0x100) && !(int32_t(rc::ld32(ReflectionMode)) < 2))
        return true;
    if ((flags & 0x8000000) || (flags & 0x80))
        flags |= 0x8000080;
    if (((flags ^ 0xffffffc0u) & v.flags) & 0x80000ff)
        return true;
    if (visibility == 1)
    {
        float lo[3], hi[3];
        memcpy(lo, rc::host(inst), 12);
        memcpy(hi, rc::host(inst + 0x10), 12);
        visibility = reg32(boxInView(v.planes, lo, hi));
        if (visibility == 0)
            return true;
    }
    const reg32 info = rc::ld32(section + 0x18) + reg32(int16_t(rc::ld16(inst + 0x54))) * 72;
    // fld [info+0x38]; fadd [9ee7c8]; fstp dword: the radius argument is rounded to float.
    const double radius = double(float(ldf(info + 0x38) + ldf(RadiusBias)));
    int64_t size64 = 0;
    float distance = 0.0f;
    scenerySize(v.params, inst + 0x20, radius, size64, distance);
    int32_t size = int32_t(size64);
    if (size <= 1)
        return true;
    flags = rc::ld32(inst + 0x0c);
    if (flags & 0x2000000)
        size += 10;

    reg32 model = 0;
    if (v.flags & 0x3000)
    {
        if (size >= 32)
            model = (flags & 0x200) ? rc::ld32(info + 0x30)
                  : (flags & 0x1000100) ? rc::ld32(info + 0x28) : rc::ld32(info + 0x34);
    }
    else if (v.flags & 0x40)
    {
        if (size >= 32)
            model = rc::ld32(info + 0x30);
    }
    else if (int32_t(rc::ld32(DetailLevel)) >= 3)
    {
        if (size >= 23)
            model = rc::ld32(info + 0x30);
    }
    else if (size >= 18)
    {
        bool low = false;
        const reg32 high = rc::ld32(info + 0x28);
        const reg32 geometry = high ? rc::ld32(high + 0x0c) : 0;
        if (geometry && int16_t(rc::ld16(geometry + 0x14)) >= 40)
        {
            // fld [g+0x9c]; fcom 6.0: below 6 takes 6 (NaN stays). fidivr size. fld distance; fcomp 25.0: below 25
            // goes to the detail check (NaN does not); else fcomp 8.7, "test ah, 1": below or NaN takes the low model.
            double r = ldf(geometry + 0x9c);
            if (r < ldf(RadiusBias))
                r = ldf(RadiusBias);
            const double ratio = double(size) / r;
            low = !(double(distance) < ldf(FarDistance)) && !(ratio >= ldf(LowRatio));
        }
        if (low)
            model = rc::ld32(info + 0x30);
        else
        {
            const reg32 world = rc::ld32(WorldDetail);
            model = (world == 2 || world == 3) ? rc::ld32(info + 0x28) : rc::ld32(info + 0x30);
        }
    }

    // 0079a910: bit 0 of info + 0x3c caches the check, bit 1 its result; the first time runs the guest function.
    if (!(rc::ld32(info + 0x3c) & 1))
    {
        if (!callGuest(app, cpu, scratch, &sub_79a910, {info}))
            return false;
    }
    if (rc::ld32(info + 0x3c) & 2)
    {
        if (!callGuest(app, cpu, scratch, &sub_79a960, {v.params, info, inst}))
            return false;
    }
    if (model == 0)
        return true;

    if (rc::ld32(inst + 0x0c) & 0x400)
    {
        const reg32 cursor = rc::ld32(v.params + 0x0c);
        if (cursor >= rc::ld32(v.params + 0x10))
            return true;
        rc::st32(v.params + 0x0c, cursor + 12);
        rc::st32(cursor, model + visibility);
        rc::st32(cursor + 4, 0);
        rc::st32(cursor + 8, inst);
        return true;
    }

    // 00402850(1): 64 bytes from the frame pool.
    const reg32 matrix = rc::ld32(PoolNext);
    if (!(matrix + 64 < rc::ld32(PoolEnd)))
    {
        rc::st32(PoolFull, 1);
        rc::st32(PoolMissed, rc::ld32(PoolMissed) + 64);
        return true;
    }
    rc::st32(PoolNext, matrix + 64);
    // 0070f850: rows from inst + 0x2c (w 0); 0070f820: translation from inst + 0x20 (w 1). Plain copies.
    for (int row = 0; row < 3; ++row)
    {
        for (int k = 0; k < 3; ++k)
            rc::st32(matrix + 16 * row + 4 * k, rc::ld32(inst + 0x2c + 12 * row + 4 * k));
        rc::st32(matrix + 16 * row + 12, 0);
    }
    for (int k = 0; k < 3; ++k)
        rc::st32(matrix + 0x30 + 4 * k, rc::ld32(inst + 0x20 + 4 * k));
    rc::st32(matrix + 0x3c, 0x3f800000);
    if ((rc::ld32(inst + 0x0c) & v.flags) & 0x100)
        rc::stf32(matrix + 0x38, float(ldf(matrix + 0x38) + ldf(RaisedZ)));
    if (v.flags & 0x1000)
        rc::stf32(matrix + 0x28, -rc::ldf32(matrix + 0x28));

    const reg32 cursor = rc::ld32(v.params + 0x0c);
    if (cursor >= rc::ld32(v.params + 0x10))
        return true;
    rc::st32(v.params + 0x0c, cursor + 12);
    rc::st32(cursor, model + visibility);
    if ((rc::ld32(inst + 0x0c) & 0x4000) && (v.flags & 0x8000))
    {
        // fld [m+0x30]; fmul 60.0; _ftol2; cdq; idiv 360: the remainder.
        const int32_t degrees = int32_t(x86::truncInteger64(ldf(matrix + 0x30) * ldf(SwayRate))) % 360;
        const reg32 sway = scratch;
        if (!callGuest(app, cpu, scratch, &sub_7b39b0, {v.view, sway, reg32(degrees), matrix}))
            return false;
        if (!callGuest(app, cpu, scratch, &sub_46efb0, {matrix, matrix, sway}))
            return false;
    }
    rc::st32(cursor + 4, matrix);
    rc::st32(cursor + 8, inst);
    return true;
}

// The guest stack below the caller's: the translated walk used 0x15c bytes there, 0079fa60 0x60 more.
reg32 scratchBelow(reg32 esp)
{
    return ((esp - 0x200) & ~0xfu) - 64;
}

bool walk(win32::WinApplication* app, x86::CPU& cpu, reg32 section, reg32 params)
{
    View v;
    v.params = params;
    v.view = rc::ld32(params);
    v.planes = rc::ld32(v.view);
    v.flags = rc::ld32(params + 4);
    v.occlusion = int32_t(rc::ld32(params + 0x44));
    const reg32 scratch = scratchBelow(cpu.esp);
    const reg32 tree = rc::ld32(section + 0x2c);
    // The game's stack holds 64 pairs (it would overrun past that); 256 here, never reached in practice.
    reg32 nodes[256];
    uint8_t visible[256];
    int top = 0;
    nodes[top] = tree;
    visible[top++] = 1;
    while (top > 0)
    {
        --top;
        const reg32 node = nodes[top];
        uint8_t vis = visible[top];
        if (vis == 1)
        {
            float lo[3], hi[3];
            memcpy(lo, rc::host(node), 12);
            memcpy(hi, rc::host(node + 0x10), 12);
            vis = uint8_t(boxInView(v.planes, lo, hi));
        }
        if (vis == 0)
            continue;
        const int count = int16_t(rc::ld16(node + 0x0c));
        for (int i = 0; i < count; ++i)
        {
            const int32_t child = int16_t(rc::ld16(node + 0x1c + 2 * reg32(i)));
            if (child >= 0)
            {
                if (!enqueue(app, cpu, section, v, child, vis, scratch))
                    return false;
            }
            else if (top < 256)
            {
                nodes[top] = rc::ld32(section + 0x2c) - reg32(child * 48);
                visible[top++] = vis;
            }
        }
    }
    return true;
}

// Check mode: the translated walk first, its entries and matrices kept; then the frame pool and the cursor are put
// back and the native walk runs on the same input. (0079a960, rare, runs twice.)
void checkedWalk(win32::WinApplication* app, x86::CPU& cpu, int& left)
{
    --left;
    const reg32 esp = cpu.esp, section = cpu.ecx, params = rc::ld32(esp + 4);
    const reg32 ebx = cpu.ebx, esi = cpu.esi, edi = cpu.edi, ebp = cpu.ebp;
    const reg32 cursor0 = rc::ld32(params + 0x0c);
    const reg32 pool0 = rc::ld32(PoolNext), full0 = rc::ld32(PoolFull), missed0 = rc::ld32(PoolMissed);
    s_guestWalk = true;
    sub_79fdb0_guest(app, cpu);
    s_guestWalk = false;
    if (cpu.terminate)
        return;
    const reg32 cursorGuest = rc::ld32(params + 0x0c);
    const reg32 poolGuest = rc::ld32(PoolNext), fullGuest = rc::ld32(PoolFull), missedGuest = rc::ld32(PoolMissed);
    std::vector<uint8_t> entries(rc::host(cursor0), rc::host(cursor0) + (cursorGuest - cursor0));
    std::vector<uint8_t> pool(rc::host(pool0), rc::host(pool0) + (poolGuest - pool0));
    rc::st32(params + 0x0c, cursor0);
    rc::st32(PoolNext, pool0);
    rc::st32(PoolFull, full0);
    rc::st32(PoolMissed, missed0);
    cpu.esp = esp;
    cpu.ecx = section;
    cpu.ebx = ebx; cpu.esi = esi; cpu.edi = edi; cpu.ebp = ebp;
    if (!walk(app, cpu, section, params))
        return;
    const reg32 cursorNative = rc::ld32(params + 0x0c);
    const reg32 poolNative = rc::ld32(PoolNext);
    bool same = cursorNative == cursorGuest && poolNative == poolGuest && rc::ld32(PoolFull) == fullGuest
             && rc::ld32(PoolMissed) == missedGuest
             && memcmp(entries.data(), rc::host(cursor0), entries.size()) == 0
             && memcmp(pool.data(), rc::host(pool0), pool.size()) == 0;
    static int s_walks = 0, s_differ = 0;
    ++s_walks;
    if (!same && ++s_differ <= 8)
        pf::logError("native scenery walk differs: entries %u/%u, pool %u/%u bytes (native/guest), section 0x%08x",
                     unsigned((cursorNative - cursor0) / 12), unsigned((cursorGuest - cursor0) / 12),
                     unsigned(poolNative - pool0), unsigned(poolGuest - pool0), unsigned(section));
    if (left == 0)
        pf::logInfo("native check: scenery walk 0x79fdb0: %d walks, %d differ", s_walks, s_differ);
    cpu.esp = esp;
}

}

namespace native
{

void sub_79fdb0(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!nativeOn())
        return sub_79fdb0_guest(app, cpu);
    static int s_checks = -1;
    if (s_checks < 0)
        s_checks = pf::Config::getInt("native_scenery_check", 0);
    const reg32 esp = cpu.esp, section = cpu.ecx;
    const reg32 ebx = cpu.ebx, esi = cpu.esi, edi = cpu.edi, ebp = cpu.ebp;
    if (s_checks > 0)
        checkedWalk(app, cpu, s_checks);
    else if (!walk(app, cpu, section, rc::ld32(esp + 4)))
        return;
    if (cpu.terminate)
        return;
    cpu.ecx = section;
    cpu.ebx = ebx; cpu.esi = esi; cpu.edi = edi; cpu.ebp = ebp;
    cpu.esp = esp + 8;      // ret 4
}

void sub_79fa60(win32::WinApplication* app, x86::CPU& cpu)
{
    if (s_guestWalk || !nativeOn())
        return sub_79fa60_guest(app, cpu);
    const reg32 esp = cpu.esp, section = cpu.ecx;
    const reg32 ebx = cpu.ebx, esi = cpu.esi, edi = cpu.edi, ebp = cpu.ebp;
    const reg32 params = rc::ld32(esp + 8);
    View v;
    v.params = params;
    v.view = rc::ld32(params);
    v.planes = rc::ld32(v.view);
    v.flags = rc::ld32(params + 4);
    v.occlusion = int32_t(rc::ld32(params + 0x44));
    if (!enqueue(app, cpu, section, v, int32_t(rc::ld32(esp + 4)), rc::ld32(esp + 12), scratchBelow(esp)))
        return;
    cpu.ecx = section;
    cpu.ebx = ebx; cpu.esi = esi; cpu.edi = edi; cpu.ebp = ebp;
    cpu.esp = esp + 16;     // ret 0xc
}

}

}
