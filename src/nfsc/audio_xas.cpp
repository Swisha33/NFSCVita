// Native version of the EA XAS decoder 0x8ab884 (generate.py NATIVE_OVERRIDES), the EA audio thread's second guest
// function by self time after the XA reader (run audprof4, 2026-12-14: 6.1 % of its samples).
//
// 0x8ab884 (cdecl: decoder state, output descriptor; returns 128): for each of the state's channels (byte +0x2e) it
// decodes one 76-byte block at [state + 0x34] into 128 floats at [desc + 4] + 4 * channel * (word [desc + 0xe]) and
// moves [state + 0x34] on by 76; then [state + 0x38] (samples left in the chunk) goes down by 128. With [state + 0x38]
// <= 0 it first fetches the next chunk (0x8a3d74): that call and the SSE path (byte 0xbc6e88, set by CPUID; ours
// reports no SSE) stay in the translated body.
// A block: four headers of 4 bytes, one per interleaved sub-block k of 32 samples (out[32k..32k+31]): byte 0 low
// nibble selects the predictor pair (c1 = [0xa04330 + 8i], c2 = [0xa04334 + 8i]), byte 2 low nibble the scale
// ([0xa04350 + 4j]); the two starting samples are (byte 0 & 0xf0) + int8(byte 1) * 256 and (byte 2 & 0xf0) +
// int8(byte 3) * 256, times [0x9e6224]. Then 15 rows of 4 bytes (byte k of a row is sub-block k): the high nibble
// gives sample 2r + 2, the low nibble 2r + 3:
//   s = (hi * scale + out[2r] * c2) + out[2r + 1] * c1
//   t = (s * c1 + out[2r + 1] * c2) + lo * scale          (s unrounded, as the x87 code keeps it)
// with the nibbles as int32 (nibble << 28) and every step in double like the translated x87 code, so the floats
// match it bit for bit.
//
// Setting audio_xas_native (default on); audio_kernel_check=N compares the first N calls with the translated body.

#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <recomp.h>
#include <x86.h>

#include <cstring>
#include <vector>

namespace nfsc
{

void sub_8ab884_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

using x86::reg32;

const reg32 SseFlag = 0x00bc6e88;
const reg32 Predictors = 0x00a04330;
const reg32 Scales = 0x00a04350;
const reg32 StartScale = 0x009e6224;

int s_checks = -1;

inline float ldf(reg32 address)
{
    float v;
    memcpy(&v, rc::host(address), 4);
    return v;
}

// One channel's block into 128 floats (out may be unaligned guest memory: memcpy-free float access is fine on the
// Vita, guest floats are 4-byte aligned here).
void decodeBlock(const uint8_t* src, float* out)
{
    double c1[4], c2[4], scale[4];
    const double k0 = ldf(StartScale);
    for (int k = 0; k < 4; ++k, src += 4)
    {
        const reg32 pair = src[0] & 0xf;
        c1[k] = ldf(Predictors + pair * 8);
        c2[k] = ldf(Predictors + pair * 8 + 4);
        scale[k] = ldf(Scales + (src[2] & 0xf) * 4);
        const int32_t s0 = (int32_t(int8_t(src[1])) << 8) + int32_t(src[0] & 0xf0);
        const int32_t s1 = (int32_t(int8_t(src[3])) << 8) + int32_t(src[2] & 0xf0);
        out[32 * k] = float(double(s0) * k0);
        out[32 * k + 1] = float(double(s1) * k0);
    }
    for (int row = 0; row < 15; ++row)
    {
        for (int k = 0; k < 4; ++k, ++src)
        {
            const uint8_t b = *src;
            const double lo = double(int32_t(uint32_t(b) << 28)) * scale[k];
            const double hi = double(int32_t(uint32_t(b >> 4) << 28)) * scale[k];
            float* o = out + 32 * k + 2 * row;
            const double x = o[0], y = o[1];
            const double s = (hi + x * c2[k]) + y * c1[k];
            o[2] = float(s);
            o[3] = float((s * c1[k] + y * c2[k]) + lo);
        }
    }
}

bool nativeOn()
{
    static const bool s_on = pf::Config::getBool("audio_xas_native", true);
    return s_on;
}

// The whole call's effect: blocks into the outputs, the state's pointer and count.
void run(reg32 state, reg32 desc)
{
    const unsigned channels = rc::ld8(state + 0x2e);
    const reg32 base = rc::ld32(desc + 4);
    const reg32 stride = reg32(rc::ld16(desc + 0xe));
    for (unsigned ch = 0; ch < channels; ++ch)
    {
        const reg32 src = rc::ld32(state + 0x34);
        decodeBlock(rc::host(src), reinterpret_cast<float*>(rc::host(base + ch * stride * 4)));
        rc::st32(state + 0x34, src + 0x4c);
    }
    rc::st32(state + 0x38, rc::ld32(state + 0x38) - 0x80);
}

void check(win32::WinApplication* app, x86::CPU& cpu, reg32 state, reg32 desc)
{
    const unsigned channels = rc::ld8(state + 0x2e);
    const reg32 base = rc::ld32(desc + 4);
    const reg32 stride = reg32(rc::ld16(desc + 0xe));
    // The outputs (128 floats per channel) and the state's pointer and count, before and after the native.
    std::vector<uint8_t> before, mine;
    auto save = [&](std::vector<uint8_t>& v)
    {
        v.clear();
        for (unsigned ch = 0; ch < channels; ++ch)
        {
            const uint8_t* p = rc::host(base + ch * stride * 4);
            v.insert(v.end(), p, p + 512);
        }
        const uint8_t* s = rc::host(state + 0x34);
        v.insert(v.end(), s, s + 8);
    };
    auto load = [&](const std::vector<uint8_t>& v)
    {
        for (unsigned ch = 0; ch < channels; ++ch)
            memcpy(rc::host(base + ch * stride * 4), v.data() + ch * 512, 512);
        memcpy(rc::host(state + 0x34), v.data() + channels * 512, 8);
    };
    save(before);
    run(state, desc);
    save(mine);
    load(before);
    sub_8ab884_guest(app, cpu);
    std::vector<uint8_t> guest;
    save(guest);
    if (guest != mine)
    {
        int words = 0;
        for (size_t i = 0; i < guest.size(); i += 4)
            words += memcmp(guest.data() + i, mine.data() + i, 4) != 0;
        pf::logInfo("audio_xas: decode differs in %d of %u words (%u channels)", words, unsigned(guest.size() / 4),
                    channels);
    }
    if (--s_checks == 0)
        pf::logInfo("audio_xas: last decode check done");
}

}

namespace native
{

void sub_8ab884(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 state = rc::ld32(cpu.esp + 4);
    const reg32 desc = rc::ld32(cpu.esp + 8);
    if (!nativeOn() || rc::ld8(SseFlag) != 0 || int32_t(rc::ld32(state + 0x38)) <= 0)
        return sub_8ab884_guest(app, cpu);
    if (s_checks < 0)
        s_checks = pf::Config::getInt("audio_kernel_check", 0);
    if (s_checks > 0)
    {
        check(app, cpu, state, desc);   // the translated body ran last (its ret included)
        return;
    }
    run(state, desc);
    cpu.eax = 0x80;
    cpu.esp += 4;   // ret (cdecl)
}

}

}
