// Native JDLZ decompressor (generate.py NATIVE_OVERRIDES): 0069c5d0 (cdecl; header*, output*) returns the
// uncompressed size, 0 when the header is not "JDLZ" version 2. Streamed track and model data go through it on the
// game thread (race profile qrprof2: 0.6 ms per frame, a byte loop in translated code).
//
// Header: +0 "JDLZ", +4 version byte (2), +8 uncompressed size, +0x0c compressed size (header included). Two flag
// bytes follow at +0x10/+0x11 (each kept with a 0x100 end marker, shifted right once per use, reloaded from the
// input when only the marker is left), then the codes from +0x12. The count of input bytes left (size - 0x12)
// ends the loop when it reaches exactly 0 (the guest tests "!= 0" after each step, so the native one does too).
// Per step, flag 1 clear: one literal byte, copied only while the output is below its end (the input advances only
// then; the count always drops by one). Flag 1 set: a two-byte back reference, copied byte by byte forward (it may
// overlap its own output), with flag 2 choosing the layout:
//   set:   distance (b0 & 0x0f) + 1,                        length ((b0 & 0xf0) << 4 | b1) + 3
//   clear: distance ((b0 & 0xe0) << 3 | b1) + 0x11,         length (b0 & 0x1f) + 3
// and flag 2 shifts. Back references are not checked against the output's end (as in the game).
//
// Settings: native_jdlz=off runs the translated body; native_jdlz_check=N compares the first N calls with the
// translated body on the same input and logs any difference (outputs up to 1 MB).

#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <recomp.h>
#include <x86.h>

#include <algorithm>
#include <cstring>
#include <vector>

namespace nfsc
{

void sub_69c5d0_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

using x86::reg32;

constexpr reg32 Magic = 0x5a4c444a;     // "JDLZ"

struct Result
{
    reg32 eax, ecx, edx;
};

Result decompress(reg32 header, reg32 output)
{
    if (rc::ld32(header) != Magic || rc::ld8(header + 4) != 2)
        return { 0, rc::ld32(header), header };
    const reg32 size = rc::ld32(header + 8);
    const uint8_t* in = static_cast<const uint8_t*>(rc::host(header + 0x12));
    uint8_t* const base = static_cast<uint8_t*>(rc::host(output));
    uint8_t* out = base;
    uint8_t* const end = base + size;
    uint32_t flags1 = uint32_t(rc::ld8(header + 0x10)) | 0x100;
    uint32_t flags2 = uint32_t(rc::ld8(header + 0x11)) | 0x100;
    int32_t left = int32_t(rc::ld32(header + 0x0c) - 0x12);
    while (left != 0)
    {
        if (flags1 & 1)
        {
            const uint32_t b0 = in[0], b1 = in[1];
            uint32_t distance, length;
            if (flags2 & 1)
            {
                distance = (b0 & 0x0f) + 1;
                length = (((b0 & 0xf0) << 4) | b1) + 3;
            }
            else
            {
                distance = (((b0 & 0xe0) << 3) | b1) + 0x11;
                length = (b0 & 0x1f) + 3;
            }
            const uint8_t* from = out - distance;
            for (uint32_t i = 0; i < length; ++i)
                out[i] = from[i];
            out += length;
            flags2 >>= 1;
            in += 2;
            left -= 2;
        }
        else
        {
            if (out < end)
                *out++ = *in++;
            --left;
        }
        flags1 >>= 1;
        if (flags1 == 1)
        {
            flags1 = uint32_t(*in++) | 0x100;
            --left;
        }
        if (flags2 == 1)
        {
            flags2 = uint32_t(*in++) | 0x100;
            --left;
        }
    }
    const reg32 inAddress = header + 0x12 + reg32(in - static_cast<const uint8_t*>(rc::host(header + 0x12)));
    return { size, header + 8, inAddress };
}

void apply(x86::CPU& cpu, const Result& r)
{
    cpu.eax = r.eax;
    cpu.ecx = r.ecx;
    cpu.edx = r.edx;
}

// Compares with the translated body: output bytes, eax, ecx and edx. The native result stays.
void checked(win32::WinApplication* app, x86::CPU& cpu, reg32 header, reg32 output, int left)
{
    const bool jdlz = rc::ld32(header) == Magic && rc::ld8(header + 4) == 2;
    const reg32 size = jdlz ? rc::ld32(header + 8) : 0;
    std::vector<uint8_t> before(size), mine(size);
    if (size)
        memcpy(before.data(), rc::host(output), size);
    const Result r = decompress(header, output);
    if (size)
    {
        memcpy(mine.data(), rc::host(output), size);
        memcpy(rc::host(output), before.data(), size);
    }
    const reg32 esp = cpu.esp;
    sub_69c5d0_guest(app, cpu);
    cpu.esp = esp;
    const bool same = cpu.eax == r.eax && cpu.ecx == r.ecx && cpu.edx == r.edx
                   && (!size || memcmp(mine.data(), rc::host(output), size) == 0);
    if (!same)
        pf::logError("native jdlz 0x69c5d0 differs: header 0x%08x size %u eax 0x%08x/0x%08x ecx 0x%08x/0x%08x "
                     "edx 0x%08x/0x%08x (native/guest)", unsigned(header), unsigned(size), unsigned(r.eax),
                     unsigned(cpu.eax), unsigned(r.ecx), unsigned(cpu.ecx), unsigned(r.edx), unsigned(cpu.edx));
    else if (left == 0)
        pf::logInfo("native check: jdlz 0x69c5d0: last of %d checks identical (size %u)",
                    pf::Config::getInt("native_jdlz_check", 0), unsigned(size));
    if (size)
        memcpy(rc::host(output), mine.data(), size);
    apply(cpu, r);
}

}

namespace native
{

void sub_69c5d0(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyBool s_on;
    if (!s_on.get("native_jdlz", true))
        return sub_69c5d0_guest(app, cpu);
    const reg32 header = rc::ld32(cpu.esp + 4), output = rc::ld32(cpu.esp + 8);
    static int s_checks = -1;
    if (s_checks < 0)
        s_checks = std::max(0, pf::Config::getInt("native_jdlz_check", 0));
    // Check copies of the output come from the small native heap: blocks over 1 MB (up to 14 MB seen) are not checked.
    const bool small = rc::ld32(header) != Magic || rc::ld32(header + 8) <= 0x100000;
    if (s_checks > 0 && small)
        checked(app, cpu, header, output, --s_checks);
    else
        apply(cpu, decompress(header, output));
    cpu.esp += 4;   // ret
}

}

}
