// Native versions of the hottest EA audio kernels of NFSC.exe (generate.py NATIVE_OVERRIDES), after
// NFSUG2_VITA's audio_kernels.h. Run 71's audio-thread profile: 0x8AD305 15.5 %, 0x89F363 9.2 %, 0x8AD12E 3.8 %.
//
// 0x8AD305 mix    (dst, src, gain, n): dst[i] += src[i] * gain
// 0x8AD12E scale  (dst, src, gain, n): dst[i]  = src[i] * gain
//   Both take an SSE path ([0xBC6E88] set, all three 16-byte aligned) or an x87 one; single precision either way
//   in the result, so float NEON math matches the SSE path exactly and the x87 path to rounding.
// 0x89F4F6 flush filter, 0x8AA340 int16 to float, 0x8B6844 ramp mix: see below (run aprof, 2026-12-15).
// 0x89F363 filter (n, a, b, c, d, x0, in, buf, out1, out2, accumulate): per frame i, with x = x0 then y(i-1):
//   y = in[i] - x * a - b * buf[i + 1]          stored to out1[i] as float, the next x reads it back
//   z = (c * buf[i] + buf[i + 1]) * d           out2[i] = z, or out2[i] += z when accumulate
//   returns the last x in st0 (x0 when n <= 0). Computed in double like the translated x87 code.
//
// Setting audio_kernel_check=N: the first N calls of each kernel also run the translated body on a copy and log
// any difference (then restore the native result).

#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <recomp.h>
#include <x86.h>

#include <arm_neon.h>
#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <cstring>
#include <vector>

namespace nfsc
{

void sub_8ad305_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_8ad12e_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_89f363_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_89f4f6_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_8aa340_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_8b6844_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

using x86::reg32;

inline reg32 arg(const x86::CPU& cpu, int n)
{
    return rc::ld32(cpu.esp + 4 + 4 * n);
}

inline float argf(const x86::CPU& cpu, int n)
{
    return rc::ldf32(cpu.esp + 4 + 4 * n);
}

void mix(float* dst, const float* src, float gain, int32_t n)
{
    int32_t i = 0;
    const float32x4_t g = vdupq_n_f32(gain);
    for (; i + 4 <= n; i += 4)
        vst1q_f32(dst + i, vaddq_f32(vld1q_f32(dst + i), vmulq_f32(vld1q_f32(src + i), g)));
    for (; i < n; ++i)
        dst[i] = dst[i] + src[i] * gain;
}

void scale(float* dst, const float* src, float gain, int32_t n)
{
    int32_t i = 0;
    const float32x4_t g = vdupq_n_f32(gain);
    for (; i + 4 <= n; i += 4)
        vst1q_f32(dst + i, vmulq_f32(vld1q_f32(src + i), g));
    for (; i < n; ++i)
        dst[i] = src[i] * gain;
}

// The guest loops run while dst < dst + n * 4 (unsigned): n <= 0 does nothing. They use the pointers as given;
// the SSE path requires n to be a multiple of 16 floats, the x87 one of 4 (aligned case) or any n.
float* floats(reg32 address)
{
    return reinterpret_cast<float*>(rc::host(address));
}

int s_checks = -1;

int checksLeft()
{
    if (s_checks < 0)
        s_checks = std::max(0, pf::Config::getInt("audio_kernel_check", 0));
    return s_checks;
}

struct Region
{
    reg32 address;
    reg32 bytes;
};

// Runs the translated body on the current memory after the native one ran on a saved copy; compares, logs,
// and leaves the native result in place.
template <typename Native, typename Guest>
void checked(win32::WinApplication* app, x86::CPU& cpu, const char* name, std::initializer_list<Region> outputs,
             Native native, Guest guest, bool fpuResult)
{
    --s_checks;
    std::vector<std::vector<uint8_t>> before;
    for (const Region& r : outputs)
        before.emplace_back(rc::host(r.address), rc::host(r.address) + r.bytes);
    const reg32 depth = cpu.fpu.count;
    native(app, cpu);
    const double nativeResult = fpuResult ? cpu.fpu.pop() : 0.0;
    std::vector<std::vector<uint8_t>> mine;
    size_t k = 0;
    for (const Region& r : outputs)
    {
        mine.emplace_back(rc::host(r.address), rc::host(r.address) + r.bytes);
        memcpy(rc::host(r.address), before[k++].data(), r.bytes);
    }
    guest(app, cpu);
    const double guestResult = fpuResult ? cpu.fpu.pop() : 0.0;
    reg32 differing = 0;
    float worst = 0.0f;
    k = 0;
    for (const Region& r : outputs)
    {
        const float* g = floats(r.address);
        const float* m = reinterpret_cast<const float*>(mine[k].data());
        for (reg32 i = 0; i < r.bytes / 4; ++i)
        {
            if (memcmp(&g[i], &m[i], 4) != 0)
            {
                ++differing;
                worst = std::max(worst, std::fabs(g[i] - m[i]));
            }
        }
        memcpy(rc::host(r.address), mine[k++].data(), r.bytes);
    }
    // Registers stay as the translated body left them (valid guest state); the x87 stack gets the native result.
    cpu.fpu.count = depth;
    if (fpuResult)
        cpu.fpu.push(nativeResult);
    if (differing || nativeResult != guestResult)
        pf::logInfo("audio kernel %s: %u floats differ (largest gap %g), result %.9g vs %.9g (native vs guest)", name,
                    unsigned(differing), double(worst), nativeResult, guestResult);
    else if (s_checks == 0)
        pf::logInfo("audio kernel check: last check (%s) identical", name);
}

void mixNative(win32::WinApplication*, x86::CPU& cpu)
{
    const int32_t n = int32_t(arg(cpu, 3));
    if (n > 0)
        mix(floats(arg(cpu, 0)), floats(arg(cpu, 1)), argf(cpu, 2), n);
}

void scaleNative(win32::WinApplication*, x86::CPU& cpu)
{
    const int32_t n = int32_t(arg(cpu, 3));
    if (n > 0)
        scale(floats(arg(cpu, 0)), floats(arg(cpu, 1)), argf(cpu, 2), n);
}

void filterNative(win32::WinApplication*, x86::CPU& cpu)
{
    const int32_t n = int32_t(arg(cpu, 0));
    const double a = argf(cpu, 1), b = argf(cpu, 2), c = argf(cpu, 3), d = argf(cpu, 4);
    double x = argf(cpu, 5);
    const float* in = floats(arg(cpu, 6));
    const float* buf = floats(arg(cpu, 7));
    float* out1 = floats(arg(cpu, 8));
    float* out2 = floats(arg(cpu, 9));
    const bool accumulate = arg(cpu, 10) != 0;
    for (int32_t i = 0; i < n; ++i)
    {
        const double y = (double(in[i]) - x * a) - b * double(buf[i + 1]);
        out1[i] = float(y);
        const double z = (c * double(buf[i]) + double(buf[i + 1])) * d;
        out2[i] = accumulate ? float(z + double(out2[i])) : float(z);
        x = double(out1[i]);
    }
    cpu.fpu.push(x);
}

// 0x89F4F6 flush filter (n, a, b, in, state, out1, out2, accumulate), K = [0xA03BB8] (1e-18, denormal flush):
//   s = (state[i] + K) - K, stored to state[i]
//   out1[i] = in[i] - a * s;  t = (out1[i] + K) - K, stored to out1[i] (t itself stays unrounded)
//   out2[i] = (t * a + s) * b, or out2[i] += that when accumulate.  Double like the translated x87 code.
// Each frame is independent: NEON in float (results within float rounding of the x87 double path; audio_kernel_check
// shows gaps around 1e-13).
void flushFilterNative(win32::WinApplication*, x86::CPU& cpu)
{
    const int32_t n = int32_t(arg(cpu, 0));
    const float a = argf(cpu, 1), b = argf(cpu, 2);
    const float k = rc::ldf32(0xa03bb8);
    const float* in = floats(arg(cpu, 3));
    float* state = floats(arg(cpu, 4));
    float* out1 = floats(arg(cpu, 5));
    float* out2 = floats(arg(cpu, 6));
    const bool accumulate = arg(cpu, 7) != 0;
    const float32x4_t va = vdupq_n_f32(a), vb = vdupq_n_f32(b), vk = vdupq_n_f32(k);
    int32_t i = 0;
    for (; i + 4 <= n; i += 4)
    {
        const float32x4_t sv = vsubq_f32(vaddq_f32(vld1q_f32(state + i), vk), vk);
        vst1q_f32(state + i, sv);
        const float32x4_t o = vmlsq_f32(vld1q_f32(in + i), va, sv);
        const float32x4_t t = vsubq_f32(vaddq_f32(o, vk), vk);
        vst1q_f32(out1 + i, t);
        float32x4_t z = vmulq_f32(vmlaq_f32(sv, t, va), vb);
        if (accumulate)
            z = vaddq_f32(z, vld1q_f32(out2 + i));
        vst1q_f32(out2 + i, z);
    }
    for (; i < n; ++i)
    {
        const float sv = (state[i] + k) - k;
        state[i] = sv;
        const float t = ((in[i] - a * sv) + k) - k;
        out1[i] = t;
        const float z = (t * a + sv) * b;
        out2[i] = accumulate ? z + out2[i] : z;
    }
}

// 0x8AA340 (n, int16* src, float* dst): dst[i] = src[i], from the end, odd ones first then groups of 8 while the
// count stays positive (n == 0 converts the 8 samples before both pointers, as the guest does).
void int16ToFloatNative(win32::WinApplication*, x86::CPU& cpu)
{
    int32_t i = int32_t(arg(cpu, 0));
    const int16_t* src = reinterpret_cast<const int16_t*>(rc::host(arg(cpu, 1)));
    float* dst = floats(arg(cpu, 2));
    while (i & 7)
    {
        dst[i - 1] = float(src[i - 1]);
        if (--i == 0)
            return;
    }
    // Backward in blocks of 8, loads before stores: safe for the in-place widening (dst == src) the order allows.
    do
    {
        const int16x8_t v = vld1q_s16(src + i - 8);
        const float32x4_t lo = vcvtq_f32_s32(vmovl_s16(vget_low_s16(v)));
        const float32x4_t hi = vcvtq_f32_s32(vmovl_s16(vget_high_s16(v)));
        vst1q_f32(dst + i - 4, hi);
        vst1q_f32(dst + i - 8, lo);
        i -= 8;
    } while (i > 0);
}

// 0x8B6844 ramp mix (dst, src, gain, step, n): unless step == 0, the first 64 frames get dst += src * gain with
// gain += step after each (gain kept as float), then mix 0x8AD305 does the rest with the last gain.
void rampMixNative(win32::WinApplication*, x86::CPU& cpu)
{
    float* dst = floats(arg(cpu, 0));
    const float* src = floats(arg(cpu, 1));
    float gain = argf(cpu, 2);
    const float step = argf(cpu, 3);
    int32_t n = int32_t(arg(cpu, 4));
    if (step != 0.0f)
    {
        for (int k = 0; k < 64; ++k)
        {
            dst[k] = float(double(gain) * double(src[k]) + double(dst[k]));
            gain = float(double(gain) + double(step));
        }
        dst += 64;
        src += 64;
        n -= 64;
    }
    if (n > 0)
        mix(dst, src, gain, n);
}

}

namespace native
{

void sub_8ad305(win32::WinApplication* app, x86::CPU& cpu)
{
    if (checksLeft() > 0)
    {
        const int32_t n = int32_t(arg(cpu, 3));
        checked(app, cpu, "mix 0x8ad305", { { arg(cpu, 0), reg32(std::max(n, 0)) * 4 } }, mixNative,
                sub_8ad305_guest, false);
        return;
    }
    mixNative(app, cpu);
    cpu.esp += 4;           // as the guest's ret (see native_math.cpp popReturn)
}

void sub_8ad12e(win32::WinApplication* app, x86::CPU& cpu)
{
    if (checksLeft() > 0)
    {
        const int32_t n = int32_t(arg(cpu, 3));
        checked(app, cpu, "scale 0x8ad12e", { { arg(cpu, 0), reg32(std::max(n, 0)) * 4 } }, scaleNative,
                sub_8ad12e_guest, false);
        return;
    }
    scaleNative(app, cpu);
    cpu.esp += 4;
}

void sub_89f363(win32::WinApplication* app, x86::CPU& cpu)
{
    if (checksLeft() > 0)
    {
        const reg32 bytes = reg32(std::max(int32_t(arg(cpu, 0)), 0)) * 4;
        checked(app, cpu, "filter 0x89f363", { { arg(cpu, 8), bytes }, { arg(cpu, 9), bytes } }, filterNative,
                sub_89f363_guest, true);
        return;
    }
    filterNative(app, cpu);
    cpu.esp += 4;
}

void sub_89f4f6(win32::WinApplication* app, x86::CPU& cpu)
{
    if (checksLeft() > 0)
    {
        const reg32 bytes = reg32(std::max(int32_t(arg(cpu, 0)), 0)) * 4;
        checked(app, cpu, "flush filter 0x89f4f6", { { arg(cpu, 4), bytes }, { arg(cpu, 5), bytes }, { arg(cpu, 6), bytes } },
                flushFilterNative, sub_89f4f6_guest, false);
        return;
    }
    flushFilterNative(app, cpu);
    cpu.esp += 4;
}

void sub_8aa340(win32::WinApplication* app, x86::CPU& cpu)
{
    const int32_t n = int32_t(arg(cpu, 0));
    if (checksLeft() > 0 && n > 0)
    {
        checked(app, cpu, "int16 0x8aa340", { { arg(cpu, 2), reg32(n) * 4 } }, int16ToFloatNative, sub_8aa340_guest,
                false);
        return;
    }
    int16ToFloatNative(app, cpu);
    cpu.esp += 4;
}

void sub_8b6844(win32::WinApplication* app, x86::CPU& cpu)
{
    const int32_t n = int32_t(arg(cpu, 4));
    if (checksLeft() > 0 && n >= 64)
    {
        checked(app, cpu, "ramp mix 0x8b6844", { { arg(cpu, 0), reg32(n) * 4 } }, rampMixNative, sub_8b6844_guest,
                false);
        return;
    }
    rampMixNative(app, cpu);
    cpu.esp += 4;
}

}

}
