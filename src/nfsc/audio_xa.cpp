// Native versions of the EA XA ADPCM stream reader of NFSC.exe's engine and skid sounds (generate.py
// NATIVE_OVERRIDES), the top of the EA audio thread's profile (run audprof2, 2026-12-14: 0x537310 9.1 %, 0x536c40
// 3.6 % of its samples; the audio thread holds the sound lock 0x00bc9a50 while it runs them, and the game thread
// waits for that lock 10-17 % of its time in races).
//
// 0x536c40 (thiscall, block): decodes 19-byte block `block` of [this + 0x24] into 32 floats at this + 0x30 and keeps
//   the block number at this + 0x2c. Header: two 16-bit starting samples (high nibble of byte 0 and 2 plus the next
//   byte), coefficient pair index (byte 0 & 15: A = [0xa5b664 + 4i], B = [0xa5b654 + 4i]) and shift (byte 2 & 15:
//   nibble values [0xa5b678 + 64 shift + 4 nibble]); 15 bytes of two nibbles each. Each sample is
//   A * older + B * newer + nibble value, in the translated x87 code's order of additions (it differs by position in
//   the 5-byte groups) and with the newer sample unrounded where the x87 code keeps it in a register, so the results
//   match the translated body bit for bit (computed in double as the translator does).
// 0x537310 (thiscall, start, count, out): converts `count` samples from `start` to int16 (x87 fistp in the current
//   rounding mode, overflow to 0x7fff / 0x8000 by the float's sign), decoding blocks as it crosses them; returns
//   al = 1, or 0 for a range outside [0, [this + 0x14]).
//
// Setting audio_xa_native (default on): off runs the translated bodies. audio_kernel_check=N (shared with
// audio_kernels.cpp's budget idea, own counter) compares the first N block decodes with the translated body.

#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <recomp.h>
#include <x86.h>

#include <cstring>

namespace nfsc
{

void sub_536c40_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_537310_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

using x86::reg32;

bool nativeOn()
{
    static const bool s_on = pf::Config::getBool("audio_xa_native", true);
    return s_on;
}

int s_checks = -1;

inline float ldf(reg32 address)
{
    float v;
    memcpy(&v, rc::host(address), 4);
    return v;
}

void decodeBlock(reg32 self, reg32 block)
{
    rc::st32(self + 0x2c, block);
    const uint8_t* b = rc::host(rc::ld32(self + 0x24) + block * 19);
    float* out = reinterpret_cast<float*>(rc::host(self + 0x30));
    out[0] = float(int32_t((b[0] & 0xf0) + (int32_t(int8_t(b[1])) << 8)));
    out[1] = float(int32_t((b[2] & 0xf0) + (int32_t(int8_t(b[3])) << 8)));
    const reg32 coef = b[0] & 0xf;
    const double B = ldf(0xa5b654 + coef * 4);
    const double A = ldf(0xa5b664 + coef * 4);
    const reg32 table = 0xa5b678 + (b[2] & 0xf) * 64;
    float nib[16];
    memcpy(nib, rc::host(table), sizeof(nib));
    const uint8_t* p = b + 4;
    float* o = out + 2;
    for (int group = 0; group < 3; ++group)
    {
        for (int k = 0; k < 5; ++k, ++p, o += 2)
        {
            const double older = o[-2];
            const double newer = o[-1];
            const double hiNib = nib[*p >> 4];
            const double loNib = nib[*p & 0xf];
            double hi;
            if (k == 1)
                hi = (B * newer + hiNib) + A * older;
            else
                hi = (A * older + hiNib) + B * newer;
            o[0] = float(hi);
            const double older2 = o[-1];
            double lo;
            if (k < 2)
                lo = (A * older2 + loNib) + B * hi;
            else
                lo = (B * hi + loNib) + A * older2;
            o[1] = float(lo);
        }
    }
}

void checkDecode(win32::WinApplication* app, x86::CPU& cpu, reg32 self, reg32 block)
{
    uint8_t before[0x30 + 128 - 0x2c], mine[sizeof(before)];
    memcpy(before, rc::host(self + 0x2c), sizeof(before));
    decodeBlock(self, block);
    memcpy(mine, rc::host(self + 0x2c), sizeof(mine));
    memcpy(rc::host(self + 0x2c), before, sizeof(before));
    const x86::CPU saved = cpu;
    cpu.ecx = self;
    cpu.esp -= 4;
    rc::st32(cpu.esp, block);
    cpu.esp -= 4;
    rc::st32(cpu.esp, 0);
    sub_536c40_guest(app, cpu);
    const bool terminate = cpu.terminate;
    cpu = saved;
    cpu.terminate = terminate;
    const int differ = memcmp(mine, rc::host(self + 0x2c), sizeof(mine));
    if (differ)
    {
        int n = 0;
        for (size_t i = 0; i < sizeof(mine); i += 4)
            n += memcmp(mine + i, rc::host(self + 0x2c + reg32(i)), 4) != 0;
        pf::logInfo("audio_xa: block decode differs in %d of 33 words (block %u)", n, unsigned(block));
    }
    if (--s_checks == 0)
        pf::logInfo("audio_xa: last block decode check done");
    memcpy(rc::host(self + 0x2c), mine, sizeof(mine));
}

void decode(win32::WinApplication* app, x86::CPU& cpu, reg32 self, reg32 block)
{
    if (s_checks < 0)
        s_checks = pf::Config::getInt("audio_kernel_check", 0);
    if (s_checks > 0)
        checkDecode(app, cpu, self, block);
    else
        decodeBlock(self, block);
}

}

namespace native
{

void sub_536c40(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!nativeOn())
        return sub_536c40_guest(app, cpu);
    decode(app, cpu, cpu.ecx, rc::ld32(cpu.esp + 4));
    // As the guest leaves them: eax points past the samples, edx past the block data.
    cpu.esp += 8;   // ret 4
}

void sub_537310(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!nativeOn())
        return sub_537310_guest(app, cpu);
    const reg32 self = cpu.ecx;
    const int32_t start = int32_t(rc::ld32(cpu.esp + 4));
    const int32_t count = int32_t(rc::ld32(cpu.esp + 8));
    const reg32 out = rc::ld32(cpu.esp + 12);
    cpu.esp += 16;  // ret 0xc
    if (start < 0)
    {
        cpu.eax &= 0xffffff00u;
        return;
    }
    if (start + count - 1 >= int32_t(rc::ld32(self + 0x14)))
    {
        cpu.eax = reg32(start + count - 1) & 0xffffff00u;
        return;
    }
    reg32 block = reg32(start) >> 5;
    if (block != rc::ld32(self + 0x2c))
        decode(app, cpu, self, block);
    reg32 index = reg32(start) & 31;
    const reg32 mode = cpu.fpu.control.rc;
    const float* samples = reinterpret_cast<const float*>(rc::host(self + 0x30));
    uint16_t* dst = reinterpret_cast<uint16_t*>(rc::host(out));
    for (int32_t i = 0; i < count; ++i)
    {
        const float f = samples[index];
        uint16_t v;
        if (mode == 0)
        {
            // Round to nearest even in one vcvtr (FPSCR is round-to-nearest, as roundIntegral assumes); it saturates
            // out-of-range values and gives 0 for NaN, so those take the x87 overflow rule below.
            float converted;
            asm("vcvtr.s32.f32 %0, %1" : "=t"(converted) : "t"(f));
            int32_t r;
            memcpy(&r, &converted, 4);
            v = (r >= -32767 && r <= 32767 && f == f) ? uint16_t(r) : 0x8000;
        }
        else
            v = uint16_t(x86::fistInteger<x86::sreg16>(x86::roundIntegral(double(f), mode)));
        if (v == 0x8000)
        {
            uint32_t bits;
            memcpy(&bits, &f, 4);
            v = uint16_t((bits >> 31) + 0x7fff);
        }
        if (s_checks > 0)
        {
            uint16_t slow = uint16_t(x86::fistInteger<x86::sreg16>(x86::roundIntegral(double(f), mode)));
            if (slow == 0x8000)
            {
                uint32_t bits;
                memcpy(&bits, &f, 4);
                slow = uint16_t((bits >> 31) + 0x7fff);
            }
            if (slow != v)
                pf::logInfo("audio_xa: sample %g converts to %04x, x87 %04x", double(f), v, slow);
        }
        dst[i] = v;
        if (++index == 32)
        {
            block = rc::ld32(self + 0x2c) + 1;
            decode(app, cpu, self, block);
            index = 0;
        }
    }
    cpu.eax = 1;
}

}

}
