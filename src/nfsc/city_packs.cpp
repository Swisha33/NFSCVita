// The city's texture section loaded pack by pack (setting city_packs, default on).
//
// Section 2500 of STREAML5RA.BUN is 74,368,384 bytes: eleven texture packs (top-level 0xB3300000 chunks of 4 to
// 11.5 MB, each a small header chunk 0xB3310000 and the texel data 0xB3320000). The game reads it into one buffer
// from the main heap (0079ebf4, a malloc here: generate.py PATCHES), then 006adbc0 keeps a copy without the texel
// data (145,792 bytes), loads both, and frees the buffer. On PC that is 74 MB for a few seconds. Here it meant a
// range of 72.6 MB of the 260 MB arena had to stay empty all the time (memmap.cpp soft reservation, main.cpp
// reserveTop), while the track pool next to it had 52 MB instead of the PC's 70 and dropped sections it needed.
//
// With city_packs the section never exists in one piece:
//   - malloc of its size (msvcr71 large-allocation hook) returns a 4 KB placeholder; the streamer keeps that as the
//     section's buffer.
//   - The streamer's read of the whole section into the placeholder (007a43f0 -> 006b48b0, done by the game's file
//     thread with ReadFile) is skipped (kernel32 read-skip hook) and reported as done.
//   - The read's callback 007a2a80 (called through a pointer: replaceMethod) then walks the section's chunk headers
//     in the file, sizes the copy exactly as 00699420 would, and reads the packs one after the other through the
//     game's own queued reads into one buffer of the largest pack's size, with itself as the callback. Each pack
//     that arrives goes through the steps of 006adbc0 for that pack alone: 00699420 copies its non-texel chunks to
//     the end of the copy, 00699570 clears them in the buffer, 006ad8f0 loads the buffer (texel data pending) and
//     the new part of the copy (the headers take their data: the textures are made), 006a83a0 unloads the buffer.
//   - After the last pack the game's callback runs (0079e780 -> 0079e670 -> 006adbc0); 006adbc0's native
//     (load_slice.cpp) gets the finished copy from handOver() instead of compacting the placeholder.
// From then on the section is what the game would have made: one block with the non-texel chunks, unloaded and
// freed by the game's own code. The copy's bytes are the same as the game's: 00699420 pads by the chunk's address
// modulo 0x80, and each pack sits in the buffer at its section offset modulo 0x80.
//
// Every step runs where the game loads sections itself: in the read callback on the game thread.

#include <lib/file.h>
#include <lib/guest.h>
#include <lib/heap.h>
#include <lib/memmap.h>
#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/time.h>
#include <recomp.h>
#include <winapi/kernel32.h>
#include <winapi/msvcr71.h>
#include <x86.h>

#include <atomic>
#include <cstring>
#include <vector>

namespace nfsc
{

void sub_6b48b0(win32::WinApplication* app, x86::CPU& cpu);     // queued read
void sub_699420(win32::WinApplication* app, x86::CPU& cpu);     // part size / copy
void sub_699570(win32::WinApplication* app, x86::CPU& cpu);     // clear the copied chunks
void sub_79e670(win32::WinApplication* app, x86::CPU& cpu);     // streamer: load a section that was read
namespace native
{
void sub_6ad8f0(win32::WinApplication* app, x86::CPU& cpu);     // load_slice.cpp
void sub_6a83a0(win32::WinApplication* app, x86::CPU& cpu);     // chunk_unload.cpp
void sub_477230(win32::WinApplication* app, x86::CPU& cpu);     // sound_thread.cpp (allocator under its lock)
void sub_476d70(win32::WinApplication* app, x86::CPU& cpu);
}

namespace citypacks
{

namespace
{

using x86::reg32;
using Function = void (*)(win32::WinApplication*, x86::CPU&);

const reg32 Streamer = 0x00b70650;          // sections wanted at +0x330 (count +0x32c), file names at +0x30
const reg32 ReadCallback = 0x007a2a80;
const reg32 CompactFlag = 0x00a62b74;       // 00699420 / 00699570 tell texel data apart only while this is set
const reg32 LoadDepth = 0x00a8ff90;         // 0079e670 counts it up around 006adbc0
const reg32 LoadSwitch = 0x00a5e008;        // 0055a0b0: 0 before the load, 1 after
const reg32 PackData = 0xb3320000;
const reg32 SectionId = 0x9c4;              // 2500: the section 0079ebbb sends to the main heap
const reg32 PoolFlags = 0x2087;             // pool 7, as 0079e670 passes to 006adbc0
const reg32 Threshold = 32u * 1024 * 1024;
const reg32 PieceFloor = 8u * 1024 * 1024;
const reg32 Window = 64 * 1024;
const reg32 HeapLarge = 256 * 1024;         // heap.cpp LargeSize: blocks from here on are whole 4 KB pages

struct Piece
{
    reg32 offset, size;     // whole top-level chunks, from the section's start
};

struct State
{
    reg32 section = 0;      // the streamer's entry loading in packs (0: none)
    reg32 placeholder = 0;  // the buffer the streamer holds for it
    reg32 rawSize = 0;
    std::vector<Piece> pieces;
    int next = -1;          // the piece being read; -1: the scan has not run
    reg32 buffer = 0, bufferSize = 0;
    reg32 compact = 0, capacity = 0, sized = 0, used = 0;
    bool done = false;      // every pack loaded: handOver() gives the copy to 006adbc0
    uint32_t startUs = 0, loadUs = 0, maxLoadUs = 0, scanUs = 0;
    unsigned scanReads = 0;
};
State s;
win32::MethodPtr s_original = nullptr;
std::atomic<void*> s_skipBuffer{nullptr};
std::atomic<uint32_t> s_skipCount{0};

reg32 callDirect(win32::WinApplication* app, x86::CPU& cpu, Function function, std::initializer_list<reg32> args)
{
    const reg32 esp = cpu.esp;
    for (const reg32* a = args.end(); a != args.begin();)
        rc::st32(cpu.esp -= 4, *--a);
    cpu.esp -= 4;
    function(app, cpu);
    cpu.esp = esp;
    return cpu.eax;
}

// The piece buffer (the largest pack, 11.2 MB for the city) is taken once and kept (setting city_buffer_keep,
// default on). Taken and released at every load it needs a free range of its size in the guest arena each time, and
// nothing keeps one: 2026-12-23 (run tight3, sixth race load of a career session) 48.5 MB were free in 40 ranges, the
// largest 10.4 MB, and the allocation was fatal. No other block of the arena after boot is that large.
reg32 s_keptBuffer = 0, s_keptSize = 0;

bool keepBuffer()
{
    static pf::LazyBool setting;
    return setting.get("city_buffer_keep", true);
}

reg32 takeBuffer(reg32 size)
{
    if (s_keptBuffer && s_keptSize >= size)
        return s_keptBuffer;
    if (s_keptBuffer)
        win32::heap::release(s_keptBuffer);
    s_keptBuffer = s_keptSize = 0;
    const reg32 buffer = win32::heap::allocate(size, false);
    if (buffer && keepBuffer())
    {
        s_keptBuffer = buffer;
        s_keptSize = size;
        pf::logInfo("city_packs: piece buffer of %u KB at %08x is kept for later loads", unsigned(size / 1024),
                    unsigned(buffer));
    }
    return buffer;
}

void giveBuffer(reg32 buffer)
{
    if (buffer && buffer != s_keptBuffer)
        win32::heap::release(buffer);
}

void freeBlock(win32::WinApplication* app, x86::CPU& cpu, reg32 block)
{
    if (!block)
        return;
    if (win32::heap::size(block) != 0xffffffff)
        win32::heap::release(block);
    else
        callDirect(app, cpu, &native::sub_476d70, {block});
}

// Chunk headers of the section read from the file, 64 KB at a time from wherever one is asked for.
struct Sparse
{
    win32::File& file;
    reg32 base, size;
    std::vector<uint8_t> window;
    reg32 at = 0, have = 0;
    unsigned reads = 0;

    bool header(reg32 offset, reg32& id, reg32& length)
    {
        if (offset > size || size - offset < 8)
            return false;
        if (!have || offset < at || offset + 8 > at + have)
        {
            window.resize(Window);
            const reg32 want = size - offset < Window ? size - offset : Window;
            x86::reg32 got = 0;
            if (file.seek(0, x86::sreg32(base + offset)) == x86::reg32(-1) ||
                !file.read(window.data(), want, &got) || got < 8)
                return false;
            at = offset;
            have = got;
            ++reads;
        }
        memcpy(&id, window.data() + (offset - at), 4);
        memcpy(&length, window.data() + (offset - at) + 4, 4);
        return true;
    }
};

// 00699420 with which = 0 and no destination: where the copy of the non-texel chunks of [o, o + size) ends when it
// starts at `end`. A chunk is padded to its own address modulo 0x80 (a pad of 1 to 8 bytes gets 0x80 more), a
// container is kept only when something inside it is.
bool copyEnd(Sparse& sparse, reg32 o, reg32 size, reg32& end, int depth)
{
    if (depth > 10)
        return false;
    const reg32 limit = o + size;
    while (o < limit)
    {
        reg32 id = 0, length = 0;
        if (!sparse.header(o, id, length) || length > limit - o - 8)
            return false;
        const bool data = id == PackData;
        if (!data)
        {
            reg32 pad = (o - end) & 0x7f;
            if (pad && pad <= 8)
                pad += 0x80;
            end += pad;
            if (id & 0x80000000u)
            {
                reg32 inner = end + 8;
                if (!copyEnd(sparse, o + 8, length, inner, depth + 1))
                    return false;
                if (inner != end + 8)
                    end = inner;
            }
            else
            {
                end += length + 8;
            }
        }
        o += length + 8;
    }
    return o == limit;
}

// The section's top-level chunks grouped into pieces of at most the largest chunk's size (8 MB at least), and the
// size of the copy.
bool scan(reg32 section)
{
    const uint32_t t0 = pf::ticksUsLow();
    const reg32 name = Streamer + 0x30 + rc::ld32(section + 0x10) * 0x40;
    win32::File file(reinterpret_cast<const char*>(::native::host(name)), 0x80000000u, 0, 3);
    if (!file)
        return false;
    Sparse sparse{file, rc::ld32(section + 0x14), s.rawSize, {}};
    std::vector<Piece> chunks;
    reg32 end = 0, largest = 0;
    for (reg32 o = 0; o < s.rawSize;)
    {
        reg32 id = 0, length = 0;
        if (!sparse.header(o, id, length) || length > s.rawSize - o - 8 || chunks.size() >= 4096)
            return false;
        if (!copyEnd(sparse, o, length + 8, end, 0))
            return false;
        chunks.push_back(Piece{o, length + 8});
        if (length + 8 > largest)
            largest = length + 8;
        o += length + 8;
    }
    if (chunks.empty() || !end)
        return false;
    const reg32 cap = largest > PieceFloor ? largest : PieceFloor;
    s.pieces.clear();
    for (const Piece& c : chunks)
    {
        if (!s.pieces.empty() && s.pieces.back().size + c.size <= cap)
            s.pieces.back().size += c.size;
        else
            s.pieces.push_back(c);
    }
    s.bufferSize = cap + 0x100;
    s.sized = end;
    s.capacity = (end + 0x100 + 0x7f) & ~0x7fu;
    s.scanUs = pf::ticksUsLow() - t0;
    s.scanReads = sparse.reads;
    return true;
}

// 00699420 pads the copy by each chunk's address modulo 0x80: a piece sits in the buffer at its section offset
// modulo 0x80, as it would in the game's one buffer (a block of whole 4 KB pages).
reg32 pieceAddress(const Piece& p)
{
    return ((s.buffer + 0x7f) & ~0x7fu) + (p.offset & 0x7f);
}

void startRead(win32::WinApplication* app, x86::CPU& cpu, int index)
{
    const Piece& p = s.pieces[size_t(index)];
    const reg32 name = Streamer + 0x30 + rc::ld32(s.section + 0x10) * 0x40;
    callDirect(app, cpu, &sub_6b48b0,
               {pieceAddress(p), name, rc::ld32(s.section + 0x14) + p.offset, p.size, ReadCallback, s.section, 0});
}

// 006adbc0's steps for one piece.
void loadPiece(win32::WinApplication* app, x86::CPU& cpu, const Piece& p)
{
    const uint32_t t0 = pf::ticksUsLow();
    const reg32 block = pieceAddress(p);
    // 00699420 and 00699570 tell texel data from the rest only while the game's switch is set (00763200 clears it
    // in one loader mode, where the game keeps whole sections: 74 MB that the Vita does not have).
    const uint8_t flag = rc::ld8(CompactFlag);
    if (!flag)
    {
        static bool s_logged = false;
        if (!s_logged)
            pf::logInfo("city_packs: the game's texel-data switch 00a62b74 is off: the section is compacted anyway");
        s_logged = true;
        rc::st8(CompactFlag, 1);
    }
    const reg32 end = callDirect(app, cpu, &sub_699420, {0, block, p.size, 0, s.used, 0});
    if (end > s.capacity)
    {
        rc::st8(CompactFlag, flag);
        pf::logError("city_packs: the copy would reach %u of %u bytes at the piece at %u: its textures are left out",
                     unsigned(end), unsigned(s.capacity), unsigned(p.offset));
        return;
    }
    rc::st32(LoadDepth, rc::ld32(LoadDepth) + 1);
    rc::st32(LoadSwitch, 0);
    callDirect(app, cpu, &sub_699420, {0, block, p.size, s.compact, s.used, 0});
    callDirect(app, cpu, &sub_699570, {block, p.size});
    rc::st8(CompactFlag, flag);
    callDirect(app, cpu, &native::sub_6ad8f0, {block, p.size, s.section});
    if (end > s.used)
        callDirect(app, cpu, &native::sub_6ad8f0, {s.compact + s.used, end - s.used, s.section});
    callDirect(app, cpu, &native::sub_6a83a0, {block, p.size, s.section});
    rc::st32(LoadDepth, rc::ld32(LoadDepth) - 1);
    rc::st32(LoadSwitch, 1);
    s.used = end;
    const uint32_t us = pf::ticksUsLow() - t0;
    s.loadUs += us;
    if (us > s.maxLoadUs)
        s.maxLoadUs = us;
}

// The scan failed (a file that is not laid out as the game's): the section is read whole, as before.
void readWhole(win32::WinApplication* app, x86::CPU& cpu)
{
    pf::logError("city_packs: section at %u (%u bytes) cannot be read in packs: read whole",
                 unsigned(rc::ld32(s.section + 0x14)), unsigned(s.rawSize));
    const reg32 block = win32::heap::allocate(s.rawSize, false);
    const reg32 name = Streamer + 0x30 + rc::ld32(s.section + 0x10) * 0x40;
    win32::File file(reinterpret_cast<const char*>(::native::host(name)), 0x80000000u, 0, 3);
    x86::reg32 got = 0;
    if (block && file && file.seek(0, x86::sreg32(rc::ld32(s.section + 0x14))) != x86::reg32(-1))
    {
        app->unlockContext(cpu);
        file.read(::native::host(block), s.rawSize, &got);
        app->lockContext(cpu);
    }
    if (got != s.rawSize)
        pf::logError("city_packs: read %u of %u bytes", unsigned(got), unsigned(s.rawSize));
    if (block)
    {
        win32::heap::release(s.placeholder);
        rc::st32(s.section + 0x4c, block);
    }
    s = State();
}

// What an earlier load left behind when the streamer asks for the section's buffer again.
void dropLeftovers(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!s.section)
        return;
    if (s.compact)
    {
        pf::logError("city_packs: section %08x asked for again with %u bytes of an earlier copy loaded: unloaded",
                     unsigned(s.section), unsigned(s.used));
        if (s.used)
            callDirect(app, cpu, &native::sub_6a83a0, {s.compact, s.used, s.section});
        freeBlock(app, cpu, s.compact);
    }
    giveBuffer(s.buffer);
    s_skipBuffer.store(nullptr);
    s = State();
}

x86::reg32 allocHook(win32::WinApplication* app, x86::CPU& cpu, x86::reg32 size)
{
    // The streamer's entry this buffer is for: wanted, not loaded, number 2500, stored uncompressed.
    reg32 section = 0;
    const reg32 count = rc::ld32(Streamer + 0x32c);
    for (reg32 i = 0; i < count && i < 4096 && !section; ++i)
    {
        const reg32 e = rc::ld32(Streamer + 0x330 + 4 * i);
        if (e >= 0x10000 && rc::ld32(e + 0xc) == 0 && rc::ld16(e + 8) == SectionId && rc::ld32(e + 0x18) == size &&
            rc::ld32(e + 0x1c) == size)
            section = e;
    }
    if (!section)
        return 0;
    dropLeftovers(app, cpu);
    const reg32 placeholder = win32::heap::allocate(4096, true);
    if (!placeholder)
        return 0;
    s.section = section;
    s.placeholder = placeholder;
    s.rawSize = size;
    s.startUs = pf::ticksUsLow();
    s_skipCount.store(size);
    s_skipBuffer.store(::native::host(placeholder));
    return placeholder;
}

// Any thread (the game's file thread). The placeholder is ours alone: whatever is read into it is that section.
bool readSkipHook(void* buffer, win32::DWORD count)
{
    if (!buffer || buffer != s_skipBuffer.load(std::memory_order_relaxed))
        return false;
    if (count != s_skipCount.load())
        pf::logError("city_packs: the section's read asks for %u bytes, not %u", unsigned(count),
                     unsigned(s_skipCount.load()));
    return true;
}

void readDone(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 section = rc::ld32(cpu.esp + 4);
    if (!s.section || section != s.section || s.done || rc::ld32(section + 0x4c) != s.placeholder)
    {
        s_original(app, cpu);
        return;
    }
    if (s.next < 0)
    {
        // The skipped read of the whole section came back: plan the pieces and start the first.
        s_skipBuffer.store(nullptr);
        if (!scan(section))
        {
            readWhole(app, cpu);
            s_original(app, cpu);
            return;
        }
        {
            static pf::LazyInt poolLog;
            if (poolLog.get("pool_log", 0) > 0)
                win32::MemMap::logMap("at the city section's load");
        }
        s.buffer = takeBuffer(s.bufferSize);
        s.compact = callDirect(app, cpu, &native::sub_477230, {s.capacity, PoolFlags});
        if (!s.compact)
        {
            // No room in the track pool: a guest heap block of whole pages (the pool's blocks are 0x80-aligned).
            s.compact = win32::heap::allocate(s.capacity > HeapLarge ? s.capacity : HeapLarge, false);
            pf::logInfo("city_packs: no room in the track pool for the %u byte copy: on the main heap",
                        unsigned(s.capacity));
        }
        if (!s.buffer || !s.compact || (s.compact & 0x7f))
        {
            pf::logError("city_packs: no memory for the piece buffer (%08x, %u bytes) or the copy (%08x)",
                         unsigned(s.buffer), unsigned(s.bufferSize), unsigned(s.compact));
            giveBuffer(s.buffer);
            freeBlock(app, cpu, s.compact);
            s.buffer = s.compact = 0;
            readWhole(app, cpu);
            s_original(app, cpu);
            return;
        }
        pf::logInfo("city_packs: section %d (%u KB at %u) loads in %u pieces of up to %u KB; copy %u bytes at "
                    "%08x; %u header reads in %.1f ms", int(int16_t(rc::ld16(section + 8))),
                    unsigned(s.rawSize / 1024), unsigned(rc::ld32(section + 0x14)), unsigned(s.pieces.size()),
                    unsigned((s.bufferSize - 0x100) / 1024), unsigned(s.sized), unsigned(s.compact),
                    s.scanReads, double(s.scanUs) / 1000.0);
        s.next = 0;
        startRead(app, cpu, 0);
        cpu.esp += 4;
        return;
    }
    loadPiece(app, cpu, s.pieces[size_t(s.next)]);
    if (++s.next < int(s.pieces.size()))
    {
        startRead(app, cpu, s.next);
        cpu.esp += 4;
        return;
    }
    giveBuffer(s.buffer);
    s.buffer = 0;
    s.done = true;
    // The game's own end of the read: 0079e780, and 0079e670 -> 006adbc0 -> handOver() when the section is wanted.
    s_original(app, cpu);
    if (s.done && s.section == section && rc::ld32(section + 0xc) == 3)
    {
        // Not wanted any more at this moment: the game would keep the bytes read and load them when asked. The
        // packs are loaded already, so the section is made loaded now; the streamer unloads it like any other.
        pf::logInfo("city_packs: section not wanted when its last piece arrived: loaded all the same");
        const reg32 ecx = cpu.ecx;
        cpu.ecx = Streamer;
        callDirect(app, cpu, &sub_79e670, {section});
        cpu.ecx = ecx;
    }
}

}

bool enabled()
{
    static pf::LazyBool setting;
    return setting.get("city_packs", true);
}

// 006adbc0 (load_slice.cpp) for the section loaded in packs: its copy and the copy's size, in place of the
// placeholder the streamer passed.
bool handOver(x86::reg32 owner, x86::reg32 block, x86::reg32& copy, x86::reg32& size)
{
    if (!s.section || owner != s.section || !s.done || block != s.placeholder)
        return false;
    copy = s.compact;
    size = s.used;
    win32::heap::release(s.placeholder);
    pf::logInfo("city_packs: section loaded in %.1f s, %u pieces, loading them took %.0f ms (longest %.0f ms); "
                "copy %u bytes (sized %u)", double(pf::ticksUsLow() - s.startUs) / 1e6, unsigned(s.pieces.size()),
                double(s.loadUs) / 1000.0, double(s.maxLoadUs) / 1000.0, unsigned(s.used),
                unsigned(s.sized));
    s = State();
    return true;
}

void install(win32::WinApplication& app)
{
    if (!enabled())
        return;
    s_original = app.replaceMethod(ReadCallback, &readDone);
    if (!s_original)
    {
        pf::logError("city_packs: read callback 0x%08x not registered: off", unsigned(ReadCallback));
        return;
    }
    win32::msvcr71::setLargeAllocHook(&allocHook, Threshold);
    win32::kernel32::setReadSkipHook(&readSkipHook);
    pf::logInfo("city_packs: the city's texture section loads pack by pack (no 72 MB range kept free)");
}

// False when install() did not take effect: the caller keeps the reservation for the whole section.
bool active()
{
    return s_original != nullptr;
}

// For the freeze report (load_trace.cpp loaderStateReport); any thread.
void stateText(char* text, size_t size)
{
    snprintf(text, size, "section %08x, piece %d of %u, %s, read buffer %08x (%u KB), copy %08x (%u of %u KB)",
             unsigned(s.section), s.next, unsigned(s.pieces.size()), s.done ? "every pack loaded" : "not done",
             unsigned(s.buffer), unsigned(s.bufferSize / 1024), unsigned(s.compact), unsigned(s.used / 1024),
             unsigned(s.capacity / 1024));
}

}

}
