// Native solid lookup (generate.py NATIVE_OVERRIDES): loading hitches after load_slice (run slice15: 89 of the
// 111 hitches left were single streaming chunks of 30-90 ms; in the solids list loader 0055f490 about half of the
// time is 0055c830, called once per solid the chunk references).
//
// 00558360 (cdecl: key, table, count, offset, stride): binary search of a table sorted by the unsigned key at
// entry + offset; returns the first entry with that key (it walks back over equal keys) or 0. 0 too when table is
// 0, count <= 0 or offset + 4 > stride.
//
// 0055c830 (cdecl: key, pack): 0 when byte 00a901ac[key & 0x1fff] is 0 (no loaded solid has a key with these low
// bits). With a pack: its table (+0x74, count +0xc, 8-byte entries) is searched, the result is the entry's +4 or 0.
// Without: each pack of the list 00a9017c (+0 next, +4 prev) in turn; the first entry with a non-zero +4 is the
// result and its pack moves to the front of the list. The game also adds the time it took to the float 00a8ffa8,
// which nothing reads: left out (two timer calls per lookup).
//
// Setting native_solids=off runs the translated bodies.

#include <lib/winapp.h>
#include <platform/config.h>
#include <recomp.h>
#include <x86.h>

namespace nfsc
{

void sub_558360_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_55c830_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

using x86::reg32;

const reg32 KeyFilter = 0x00a901ac;
const reg32 PackList = 0x00a9017c;

bool nativeOff()
{
    static pf::LazyBool setting;
    return !setting.get("native_solids", true);
}

reg32 search(reg32 key, reg32 table, int32_t count, reg32 offset, reg32 stride)
{
    if (!table || count <= 0 || offset + 4 > stride)
        return 0;
    int32_t lo = 0, hi = count - 1;
    while (lo <= hi)
    {
        const int32_t mid = (lo + hi) / 2;
        const reg32 entry = table + reg32(mid) * stride;
        const reg32 value = rc::ld32(entry + offset);
        if (key < value)
            hi = mid - 1;
        else if (key > value)
            lo = mid + 1;
        else
        {
            reg32 found = entry;
            for (int32_t i = mid; i > 0 && rc::ld32(found - stride + offset) == key; --i)
                found -= stride;
            return found;
        }
    }
    return 0;
}

}

namespace native
{

void sub_558360(win32::WinApplication* app, x86::CPU& cpu)
{
    if (nativeOff())
        return sub_558360_guest(app, cpu);
    const reg32 esp = cpu.esp;
    cpu.eax = search(rc::ld32(esp + 4), rc::ld32(esp + 8), int32_t(rc::ld32(esp + 12)), rc::ld32(esp + 16),
                     rc::ld32(esp + 20));
    cpu.esp = esp + 4;
}

void sub_55c830(win32::WinApplication* app, x86::CPU& cpu)
{
    if (nativeOff())
        return sub_55c830_guest(app, cpu);
    const reg32 esp = cpu.esp;
    const reg32 key = rc::ld32(esp + 4);
    const reg32 pack = rc::ld32(esp + 8);
    cpu.esp = esp + 4;
    if (rc::ld8(KeyFilter + (key & 0x1fff)) == 0)
    {
        cpu.eax = 0;
        return;
    }
    if (pack)
    {
        const reg32 entry = search(key, rc::ld32(pack + 0x74), int32_t(rc::ld32(pack + 0xc)), 0, 8);
        cpu.eax = entry ? rc::ld32(entry + 4) : 0;
        return;
    }
    reg32 result = 0;
    for (reg32 node = rc::ld32(PackList); node != PackList; node = rc::ld32(node))
    {
        const reg32 entry = search(key, rc::ld32(node + 0x74), int32_t(rc::ld32(node + 0xc)), 0, 8);
        if (!entry || rc::ld32(entry + 4) == 0)
            continue;
        result = rc::ld32(entry + 4);
        // Move the pack to the front of the list, as the game does.
        const reg32 next = rc::ld32(node), prev = rc::ld32(node + 4);
        rc::st32(prev, next);
        rc::st32(next + 4, prev);
        const reg32 first = rc::ld32(PackList);
        rc::st32(PackList, node);
        rc::st32(first + 4, node);
        rc::st32(node + 4, PackList);
        rc::st32(node, first);
        break;
    }
    cpu.eax = result;
}

}

}
