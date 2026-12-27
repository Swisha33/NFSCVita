#include <lib/memmap.h>
#include <lib/mutex.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/perf.h>
#include <game_layout.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/sysmem.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace win32
{

// Guest heap, thread stacks and shim buffers: the free user memory at startup less s_reserveMemory (graphics
// heaps and pools, host thread stacks, system libraries allocated later), between s_minMemory and s_maxMemory.
static const x86::reg32 s_minMemory = 96*1024*1024;
// 236 MB until v0.1.3; +10 MB for the car pool (stream_subpool_kb, via s_reserveMemory): runs 295-299 had 14-20 MB
// of user memory unused outside the arena, and the graphics heaps overflow into CDRAM.
// 246 MB (254 with the DMR plugin) until v0.8.7, of which 72.6 MB stayed empty for the city's texture section. Since
// that section loads pack by pack (city_packs.cpp) the arena is 238 MB with or without DMR and holds the PC's 70 MB
// track pool; the 16 MB left outside go to the graphics heaps, which gave their physically contiguous memory to
// the movie decoder (gxm_render.cpp phycont_reserve_kb), and to the 4 MB larger newlib heap (main.cpp). Runs msoak1
// (238 MB, 64 MB pool: 22 MB of main memory free at least, was 3-4) and msoak2 (246 MB, 70 MB pool: 12 MB).
static const x86::reg32 s_maxMemory = 238*1024*1024;
// The arena's share of the 16 MB the DMR plugin adds (growMemoryBudget below): none any more, all of it stays
// outside; the track streaming pool still grows with DMR (MemMap::dmrTrackBonusKb, main.cpp).
static const x86::reg32 s_dmrGameShare = 0;
static const x86::reg32 s_maxMemoryLimit = s_maxMemory + s_dmrGameShare;
// 64 MB before the vertex/index heap moved to phycont memory, 48 MB until v0.1.3 (10 MB went to the car pool).
#ifdef NFSC_CENSUS
// Census builds: the census maps take ~5.5 MB outside the arena, and the larger executable (every guest access hooked)
// leaves less free memory: 8 MB more stay outside (census runs shrink the track and audio pools: work/census_run.sh).
static const x86::reg32 s_reserveMemory = 46*1024*1024;
#else
static const x86::reg32 s_reserveMemory = 38*1024*1024;
#endif
// End of the highest image section (the generated layout), page-aligned.
static const x86::reg32 s_sectionLimit = (game::layout::imageEnd + 4095) & ~4095u;
// One byte per 4 KB block of the simulated memory, page-aligned.
static x86::reg32 blockMapSize(x86::reg32 memory)
{
    return (memory / 4096 + 4095) & ~4095u;
}
// Set by allocArena. Layout: sections, block map, simulated memory.
static x86::reg32 s_simulatedMemory = 0;
static x86::reg32 s_blockMapSize = 0;
static x86::reg32 s_arenaSize = 0;
static SceKernelFreeMemorySizeInfo s_freeAtStart;

x86::reg8* MemMap::s_blocks = nullptr;
x86::reg32 MemMap::s_blockCount = 0;
x86::reg32 MemMap::s_blockSize = 0;
x86::reg32 MemMap::s_sectionSize = 0;
x86::reg32 MemMap::s_addressOffset = 0;
x86::reg32 MemMap::s_lowFree = 0;
x86::reg32 MemMap::s_highFree = 0;
MemMap::Reclaim MemMap::s_reclaim = nullptr;
Mutex*     MemMap::s_lock = nullptr;
std::vector<MemMap*> MemMap::s_memMaps;

static SceUID s_arenaBlock = -1;

x86::reg32 MemMap::arenaSize()
{
    return s_arenaSize;
}

// The guest address space is one zeroed memblock; pages are always accessible.
// Runs before main, so failure is reported by MemMap::init once logging is up.
static SceUID allocBlock(x86::reg32 memory)
{
    s_simulatedMemory = memory;
    s_blockMapSize = blockMapSize(memory);
    s_arenaSize = s_sectionLimit + s_blockMapSize + memory;
    return sceKernelAllocMemBlock("guest", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_RW, s_arenaSize, nullptr);
}

// sceAppMgrGrowMemory (SceAppMgr, NID 0x842FCE8C; not in VitaSDK's headers) grows the application's MAIN memory
// budget. Retail firmware allows it only for mini apps; the DMR kernel plugin (github.com/GrapheneCt/DMR, 3.65)
// allows it for games, up to a 381 MiB budget (365 MiB without). Without DMR every call fails and nothing changes.
extern "C" int sceAppMgrGrowMemory(unsigned int size, int killMiniApps);

static x86::reg32 s_budgetGrown = 0;
static int s_budgetGrowError = 0;

// Grows the budget as far as it goes, largest steps first (1 MB granularity), before the arena is sized from the
// free user memory. Runs before main: MemMap::init logs the result.
static void growMemoryBudget()
{
    static const x86::reg32 steps[] = {16, 8, 4, 2, 1};
    for (x86::reg32 mb : steps)
    {
        for (int tries = 0; tries < 64; ++tries)
        {
            const int ret = sceAppMgrGrowMemory(mb * 1024 * 1024, 0);
            if (ret < 0)
            {
                if (!s_budgetGrowError)
                    s_budgetGrowError = ret;
                break;
            }
            s_budgetGrown += mb * 1024 * 1024;
        }
    }
}

// arena_shrink_kb: main memory left outside the arena on top of s_reserveMemory, for the graphics heaps. The arena
// is sized before main and before the settings are loaded, so this one is read from the settings file here.
static x86::reg32 s_arenaShrink = 0;

static x86::reg32 earlySetting(const char* key, x86::reg32 fallback)
{
    static char text[16384];
    const SceUID file = sceIoOpen("ux0:data/NFSCVITA/nfscvita.cfg", SCE_O_RDONLY, 0);
    if (file < 0)
        return fallback;
    const int count = sceIoRead(file, text, sizeof(text) - 1);
    sceIoClose(file);
    if (count <= 0)
        return fallback;
    text[count] = 0;
    const size_t length = strlen(key);
    for (const char* line = text; line && *line; line = strchr(line, '\n'))
    {
        while (*line == ' ' || *line == '\t' || *line == '\r' || *line == '\n')
            ++line;
        if (strncmp(line, key, length) != 0)
            continue;
        const char* p = line + length;
        while (*p == ' ' || *p == '\t')
            ++p;
        if (*p == '=')
            return x86::reg32(strtoul(p + 1, nullptr, 10));
    }
    return fallback;
}

static x86::reg8* allocArena()
{
    x86::reg32 memory = s_minMemory;
    // debug_no_dmr=1 (test): the budget is not grown, as on a Vita without the DMR plugin.
    if (!earlySetting("debug_no_dmr", 0))
        growMemoryBudget();
    s_arenaShrink = std::min<x86::reg32>(earlySetting("arena_shrink_kb", 0), 64 * 1024) * 1024;
    memset(&s_freeAtStart, 0, sizeof(s_freeAtStart));
    s_freeAtStart.size = sizeof(s_freeAtStart);
    if (sceKernelGetFreeMemorySize(&s_freeAtStart) >= 0)
    {
        const x86::reg32 cap = s_maxMemory + std::min(s_dmrGameShare, s_budgetGrown / 2);
        const x86::reg32 overhead = s_sectionLimit + blockMapSize(cap) + s_reserveMemory;
        const x86::reg32 free = x86::reg32(std::max(0, s_freeAtStart.size_user));
        if (free > overhead + s_minMemory)
            memory = std::min(cap, (free - overhead) & ~(1024u * 1024 - 1));
        if (s_arenaShrink)
            memory = std::max(s_minMemory, memory - std::min(memory, s_arenaShrink & ~(1024u * 1024 - 1)));
    }
    s_arenaBlock = allocBlock(memory);
    if (s_arenaBlock < 0 && memory > s_minMemory)
        s_arenaBlock = allocBlock(s_minMemory);
    if (s_arenaBlock < 0)
        return nullptr;
    void* base = nullptr;
    sceKernelGetMemBlockBase(s_arenaBlock, &base);
    memset(base, 0, s_arenaSize);
    return static_cast<x86::reg8*>(base);
}

static void freeArena()
{
    if (s_arenaBlock >= 0)
    {
        sceKernelFreeMemBlock(s_arenaBlock);
        s_arenaBlock = -1;
    }
}

x86::reg8* const g_guestBase = allocArena();

// One bit per block of the simulated memory, set while the block is free; kept with s_blocks under s_lock.
static const x86::reg32 s_freeWordCount = s_maxMemoryLimit / 4096 / 32;
static uint32_t s_freeBits[s_freeWordCount];

static void markBlocks(x86::reg32 begin, x86::reg32 count, bool free)
{
    x86::reg32 b = begin;
    const x86::reg32 end = begin + count;
    while (b < end)
    {
        const x86::reg32 bit = b & 31;
        const x86::reg32 n = std::min<x86::reg32>(32 - bit, end - b);
        const uint32_t mask = (n == 32 ? ~0u : ((1u << n) - 1)) << bit;
        if (free)
            s_freeBits[b >> 5] |= mask;
        else
            s_freeBits[b >> 5] &= ~mask;
        b += n;
    }
}

// Soft reservation: the range of the most recently released block of SoftSize or more stays free for the next
// request of about its size. Smaller blocks are placed outside it while anything outside fits, and inside it only
// as a fallback (no reclaim, no fatal error). Carbon's city section (74,368,384 bytes, streaml5ra.bun) is read into
// one buffer, compacted and released, and requested again when the free roam starts after the prologue; in
// between, vertex buffer shadows, heap chunks and texture lock buffers spread into its range and the request
// failed with 74 MB free but no range larger than 54 MB (run 253). Keeping the block itself (run 254) cost the
// texture cache and was taken back within seconds: the game needs that memory between the two loads.
static const x86::reg32 SoftSize = 48 * 1024 * 1024 / 4096;
static x86::reg32 s_softBegin = 0;
static x86::reg32 s_softEnd = 0;
static x86::reg32 s_softIntrusions = 0;     // fallback placements inside the range, and their blocks
static x86::reg32 s_softIntrusionBlocks = 0;
static x86::reg32 s_softEndAt = 0;          // a block of this many blocks ends it; 0: half the range

// First block from b on whose free bit equals free, or limit.
static x86::reg32 nextBlock(x86::reg32 b, x86::reg32 limit, bool free)
{
    if (b >= limit)
        return limit;
    x86::reg32 word = b >> 5;
    uint32_t bits = (free ? s_freeBits[word] : ~s_freeBits[word]) & (~0u << (b & 31));
    while (!bits)
    {
        if (++word >= (limit + 31) >> 5)
            return limit;
        bits = free ? s_freeBits[word] : ~s_freeBits[word];
    }
    return std::min<x86::reg32>((word << 5) + x86::reg32(__builtin_ctz(bits)), limit);
}

// Last block below e whose free bit equals free, plus 1; 0 when there is none.
static x86::reg32 previousBlockEnd(x86::reg32 e, bool free)
{
    if (e == 0)
        return 0;
    x86::reg32 word = (e - 1) >> 5;
    const x86::reg32 top = (e - 1) & 31;
    uint32_t bits = (free ? s_freeBits[word] : ~s_freeBits[word]) & (top == 31 ? ~0u : ((2u << top) - 1));
    while (!bits)
    {
        if (word == 0)
            return 0;
        --word;
        bits = free ? s_freeBits[word] : ~s_freeBits[word];
    }
    return (word << 5) + 32 - x86::reg32(__builtin_clz(bits));
}

// As findLow / findHigh from a given start, without moving the search hints.
static x86::reg32 findLowFrom(x86::reg32 b, x86::reg32 count, x86::reg32 blockCount)
{
    while (b + count <= blockCount)
    {
        b = nextBlock(b, blockCount, true);
        if (b == blockCount)
            break;
        const x86::reg32 end = b + count;
        if (end > blockCount)
            break;
        const x86::reg32 s = nextBlock(b, end, false);
        if (s == end)
            return b;
        b = s + 1;
    }
    return x86::reg32(-1);
}

static x86::reg32 findHighFrom(x86::reg32 e, x86::reg32 count)
{
    while (e >= count)
    {
        e = previousBlockEnd(e, true);
        if (e < count)
            break;
        const x86::reg32 begin = e - count;
        const x86::reg32 s = std::max(previousBlockEnd(e, false), begin);
        if (s == begin)
            return begin;
        e = s - 1;
    }
    return x86::reg32(-1);
}

// Lowest b with [b, b + count) free: the same block plain first fit from block 0 finds.
x86::reg32 MemMap::findLow(x86::reg32 count)
{
    x86::reg32 b = s_lowFree;
    bool first = true;
    while (b + count <= s_blockCount)
    {
        b = nextBlock(b, s_blockCount, true);
        if (b == s_blockCount)
            break;
        if (first)
        {
            s_lowFree = b;
            first = false;
        }
        const x86::reg32 end = b + count;
        if (end > s_blockCount)
            break;
        const x86::reg32 s = nextBlock(b, end, false);
        if (s == end)
            return b;
        b = s + 1;
    }
    return x86::reg32(-1);
}

// Highest b with [b, b + count) free.
x86::reg32 MemMap::findHigh(x86::reg32 count)
{
    x86::reg32 e = s_highFree;
    bool first = true;
    while (e >= count)
    {
        e = previousBlockEnd(e, true);
        if (first)
        {
            s_highFree = e;
            first = false;
        }
        if (e < count)
            break;
        const x86::reg32 begin = e - count;
        const x86::reg32 s = std::max(previousBlockEnd(e, false), begin);
        if (s == begin)
            return begin;
        e = s - 1;
    }
    return x86::reg32(-1);
}

MemMap::MemMap(x86::reg32 size, pf::perf::Alloc kind, Unplaced)
    :   m_block(x86::reg32(-1))
    ,   m_blockCount(size / 4096 + (size % 4096 != 0))
    ,   m_kind(kind)
{
    RC_ASSERT(m_blockCount >= 1);
}

// Texture lock buffers outside the arena, when no free range in it is long enough: a memory block of the Vita's own.
// The guest address is the block's distance from g_guestBase (mod 2^32, as every guest access adds it), so m_block
// lies past s_blockCount and getBlockStart needs no special case. A race load after a long career session (two
// 1024x1024 car skins locked at once, 2026-12-27) found 29 MB free in the arena but no range over 3.1 MB, with 25 MB
// unused outside it. Only for lock buffers: the game writes through the pointer and hands it back, nothing looks the
// block up (findBlock) or keeps it. Not in s_memMaps. s_lock guards the list.
struct OutsideBlock
{
    x86::reg32  block;
    SceUID      uid;
};
static OutsideBlock s_outside[8];

static x86::reg32 placeOutside(Mutex* lock, x86::reg32 blockCount, x86::reg32 addressOffset)
{
    static const struct { SceKernelMemBlockType type; x86::reg32 align; const char* name; } pools[] = {
        { SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, 0x1000, "main memory" },
        { SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW, 0x100000, "the contiguous pool" },
    };
    x86::reg32 result = x86::reg32(-1);
    const char* name = "";
    lock->lock();
    for (OutsideBlock& slot : s_outside)
    {
        if (slot.block)
            continue;
        for (const auto& pool : pools)
        {
            const SceSize size = SceSize((blockCount * 4096 + pool.align - 1) & ~(pool.align - 1));
            const SceUID uid = sceKernelAllocMemBlock("guest texlock", pool.type, size, nullptr);
            void* base = nullptr;
            if (uid < 0)
                continue;
            if (sceKernelGetMemBlockBase(uid, &base) < 0)
            {
                sceKernelFreeMemBlock(uid);
                continue;
            }
            const x86::reg32 address = x86::reg32(static_cast<x86::reg8*>(base) - g_guestBase);
            slot.block = result = (address - addressOffset) / 4096;
            slot.uid = uid;
            name = pool.name;
            break;
        }
        break;
    }
    lock->unlock();
    if (result != x86::reg32(-1))
    {
        static uint32_t s_logged = 0;
        if (s_logged++ < 32)
            pf::logInfo("memory: texture lock buffer of %u KB outside the arena, in %s (guest 0x%08x)",
                        unsigned(blockCount * 4), name, unsigned(addressOffset + result * 4096));
    }
    return result;
}

MemMap::MemMap(x86::reg32 size, Placement placement, pf::perf::Alloc kind)
    :   MemMap(size, kind, Unplaced())
{
    // Setting debug_texlock_outside=on (test): every lock buffer of 3 MB or more goes there.
    static pf::LazyBool s_forceOutside;
    const bool lockBuffer = kind == pf::perf::AllocTextureLock;
    if (lockBuffer && m_blockCount >= 768 && s_forceOutside.get("debug_texlock_outside", false))
        m_block = placeOutside(s_lock, m_blockCount, s_addressOffset);
    if (m_block == x86::reg32(-1) && !place(size, placement)
        && (!lockBuffer || (m_block = placeOutside(s_lock, m_blockCount, s_addressOffset)) == x86::reg32(-1)))
    {
        report(size);
        pf::fatal("guest memory exhausted (requested %u bytes)", size);
    }
}

MemMap* MemMap::tryCreate(x86::reg32 size, Placement placement, pf::perf::Alloc kind)
{
    MemMap* memMap = new MemMap(size, kind, Unplaced());
    if (memMap->place(size, placement))
        return memMap;
    delete memMap;
    return nullptr;
}

bool MemMap::place(x86::reg32 size, Placement placement)
{
    if (m_blockCount > s_blockCount)
        return false;
    const bool timed = pf::perf::timed();
    const bool searchTimed = pf::perf::enabled();
    const uint32_t start = timed ? pf::perf::now() : 0;
    uint32_t searchUs = 0;
    // The margin a large block has (8 MB and more: the 11.2 MB block of every race load): the free ranges before it
    // is placed and before anything is reclaimed for it.
    if (m_blockCount >= 2048)
    {
        x86::reg32 freeBlocks = 0, runs = 0, largestRun = 0, second = 0;
        s_lock->lock();
        for (x86::reg32 b = nextBlock(0, s_blockCount, true); b < s_blockCount; )
        {
            const x86::reg32 end = nextBlock(b, s_blockCount, false);
            freeBlocks += end - b;
            if (end - b > largestRun)
            {
                second = largestRun;
                largestRun = end - b;
            }
            else
            {
                second = std::max(second, end - b);
            }
            ++runs;
            b = nextBlock(end, s_blockCount, true);
        }
        const size_t live = s_memMaps.size();
        s_lock->unlock();
        pf::logInfo("memory: block of %u KB wanted: %u KB free in %u ranges, largest %u KB, second %u KB, %u blocks "
                    "live", unsigned(m_blockCount * 4), unsigned(freeBlocks * 4), unsigned(runs),
                    unsigned(largestRun * 4), unsigned(second * 4), unsigned(live));
    }
    // Outside the soft reservation first, then after the reclaim (the texture cache) outside again, and only then
    // inside it.
    bool intrude = false;
    for (;;)
    {
        s_lock->lock();
        const uint32_t searchStart = searchTimed ? pf::perf::now() : 0;
        const x86::reg32 softCount = s_softEnd - s_softBegin;
        // A released range ends with any block of half its size or more; one reserved from the start
        // (reserveTop) only with a block that fits it (the 82.8 MB streaming pool at boot ended it: run 297).
        const bool ends = s_softEndAt ? m_blockCount >= s_softEndAt && m_blockCount <= softCount
                                      : m_blockCount >= softCount / 2;
        const bool mask = softCount && !ends && !intrude;
        if (mask)
        {
            // The fit that does not overlap the reserved range (as a search with the range marked used, which
            // rewrote its free bits twice per placement: run 415, ~0.4 ms per streaming frame). A low fit that
            // overlaps it leaves only starts at or after its end; a high one only fits that end at its start.
            const x86::reg32 count = m_blockCount;
            const auto overlaps = [&](x86::reg32 b) { return b < s_softEnd && b + count > s_softBegin; };
            if (placement == High)
            {
                m_block = findHighFrom(s_highFree, count);
                if (m_block != x86::reg32(-1) && overlaps(m_block))
                    m_block = findHighFrom(s_softBegin, count);
            }
            else
            {
                m_block = findLowFrom(s_lowFree, count, s_blockCount);
                if (m_block != x86::reg32(-1) && overlaps(m_block))
                    m_block = findLowFrom(s_softEnd, count, s_blockCount);
            }
        }
        else
        {
            m_block = placement == High ? findHigh(m_blockCount) : findLow(m_blockCount);
        }
        if (searchTimed)
            searchUs += pf::perf::now() - searchStart;
        if (m_block != x86::reg32(-1))
        {
            if (softCount && ends)
            {
                pf::logInfo("memory: soft reservation of %u KB at 0x%08x ends, block of %u KB at 0x%08x (%u blocks, "
                            "%u KB placed inside it meanwhile)", softCount * 4, s_addressOffset + s_softBegin * 4096,
                            m_blockCount * 4, s_addressOffset + m_block * 4096, s_softIntrusions,
                            s_softIntrusionBlocks * 4);
                s_softBegin = s_softEnd = s_softEndAt = 0;
            }
            else if (softCount && m_block < s_softEnd && m_block + m_blockCount > s_softBegin)
            {
                if (!s_softIntrusions++)
                    pf::logInfo("memory: soft reservation: first block placed inside it, %u KB", m_blockCount * 4);
                s_softIntrusionBlocks += m_blockCount;
            }
            break;
        }
        s_lock->unlock();
        if (s_reclaim && s_reclaim())
            continue;
        if (!mask)
            return false;
        intrude = true;
    }
    memset(s_blocks + m_block, 1, m_blockCount);
    markBlocks(m_block, m_blockCount, false);
    if (m_block == s_lowFree)
        s_lowFree = m_block + m_blockCount;
    if (m_block + m_blockCount == s_highFree)
        s_highFree = m_block;
    s_memMaps.push_back(this);
    s_lock->unlock();
    if (timed)
        pf::perf::guestBlock(pf::perf::Alloc(m_kind), size, pf::perf::now() - start, searchUs);
    return true;
}

MemMap::~MemMap()
{
    if (m_block == x86::reg32(-1))
        return;
    if (m_block >= s_blockCount)
    {
        s_lock->lock();
        for (OutsideBlock& slot : s_outside)
        {
            if (slot.block == m_block)
            {
                sceKernelFreeMemBlock(slot.uid);
                slot = OutsideBlock{ 0, -1 };
                break;
            }
        }
        s_lock->unlock();
        return;
    }
    s_lock->lock();
    for (std::vector<MemMap*>::iterator it = s_memMaps.begin(); it != s_memMaps.end(); ++it)
    {
        if (*it == this)
        {
            s_memMaps.erase(it);
            break;
        }
    }
    memset(s_blocks + m_block, 0, m_blockCount);
    markBlocks(m_block, m_blockCount, true);
    if (m_blockCount >= SoftSize)
    {
        s_softBegin = m_block;
        s_softEnd = m_block + m_blockCount;
        s_softIntrusions = s_softIntrusionBlocks = s_softEndAt = 0;
        pf::logInfo("memory: soft reservation of %u KB at 0x%08x", m_blockCount * 4, getBlockStart());
    }
    if (m_block < s_lowFree)
        s_lowFree = m_block;
    if (m_block + m_blockCount > s_highFree)
        s_highFree = m_block + m_blockCount;
    s_lock->unlock();
}

void MemMap::setReclaim(Reclaim reclaim)
{
    s_reclaim = reclaim;
}

static MemMap::Report s_reports[4];

void MemMap::addReport(Report report)
{
    for (MemMap::Report& slot : s_reports)
    {
        if (!slot)
        {
            slot = report;
            return;
        }
    }
}

static void logFreeMemory(const char* when)
{
    SceKernelFreeMemorySizeInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if (sceKernelGetFreeMemorySize(&info) >= 0)
        pf::logInfo("memory: free %s: user %d KB, cdram %d KB, phycont %d KB", when, info.size_user / 1024,
                    info.size_cdram / 1024, info.size_phycont / 1024);
}

int MemMap::dmrTrackBonusKb()
{
#ifdef NFSC_CENSUS
    // Census builds (include/census.h) keep DMR's memory for the census maps: the track pool is as without DMR.
    return 0;
#else
    // With DMR's 16 MB outside the arena the graphics heaps need less of the main memory the arena could have:
    // the pool gets the 6 MB that make it the PC's 70 MB.
    return s_budgetGrown >= 16u * 1024 * 1024 && s_simulatedMemory >= s_maxMemory ? 6000 : 0;
#endif
}

// The arena in address order: each free range, and what lies between it and the next one (blocks and KB per
// kind). Shows what splits the free memory when a large block no longer fits (2026-12-23: 48 MB free, the
// largest range 10.4 MB, 11.2 MB wanted).
// The caller holds s_lock.
std::vector<std::string> MemMap::mapLines()
{
    std::vector<std::string> map;
    {
        std::vector<const MemMap*> sorted(s_memMaps.begin(), s_memMaps.end());
        std::sort(sorted.begin(), sorted.end(), [](const MemMap* a, const MemMap* b) { return a->m_block < b->m_block; });
        size_t next = 0;
        const auto between = [&](x86::reg32 from, x86::reg32 to)
        {
            x86::reg32 counts[pf::perf::AllocCount] = {}, blocks[pf::perf::AllocCount] = {};
            while (next < sorted.size() && sorted[next]->m_block < from)
                ++next;
            for (; next < sorted.size() && sorted[next]->m_block < to; ++next)
            {
                const int kind = sorted[next]->m_kind >= 0 && sorted[next]->m_kind < pf::perf::AllocCount
                                 ? sorted[next]->m_kind : 0;
                ++counts[kind];
                blocks[kind] += sorted[next]->m_blockCount;
            }
            std::string text;
            char part[64];
            for (int kind = 0; kind < pf::perf::AllocCount; ++kind)
            {
                if (!counts[kind])
                    continue;
                snprintf(part, sizeof(part), " %s %u/%u KB", pf::perf::allocName(pf::perf::Alloc(kind)),
                         unsigned(counts[kind]), unsigned(blocks[kind] * 4));
                text += part;
            }
            return text.empty() ? std::string(" nothing tracked") : text;
        };
        x86::reg32 used = 0;
        for (x86::reg32 b = nextBlock(0, s_blockCount, true); b < s_blockCount && map.size() < 96; )
        {
            const x86::reg32 end = nextBlock(b, s_blockCount, false);
            const x86::reg32 after = nextBlock(end, s_blockCount, true);
            char head[96];
            if (!map.size() && b > used)
            {
                snprintf(head, sizeof(head), "memory: map 0x%08x used %u KB:", unsigned(s_addressOffset),
                         unsigned(b * 4));
                map.push_back(head + between(0, b));
            }
            snprintf(head, sizeof(head), "memory: map 0x%08x free %u KB, then used %u KB:",
                     unsigned(s_addressOffset + b * 4096), unsigned((end - b) * 4), unsigned((after - end) * 4));
            map.push_back(head + (after > end ? between(end, after) : std::string(" end of the arena")));
            b = after;
        }
    }
    return map;
}

void MemMap::freeSummary(x86::reg32& freeKb, x86::reg32& largestKb)
{
    x86::reg32 freeBlocks = 0, largestRun = 0;
    s_lock->lock();
    for (x86::reg32 b = nextBlock(0, s_blockCount, true); b < s_blockCount; )
    {
        const x86::reg32 end = nextBlock(b, s_blockCount, false);
        freeBlocks += end - b;
        largestRun = std::max(largestRun, end - b);
        b = nextBlock(end, s_blockCount, true);
    }
    s_lock->unlock();
    freeKb = freeBlocks * 4;
    largestKb = largestRun * 4;
}

void MemMap::logMap(const char* when, bool ranges)
{
    x86::reg32 freeBlocks = 0, runs = 0, largestRun = 0;
    s_lock->lock();
    for (x86::reg32 b = nextBlock(0, s_blockCount, true); b < s_blockCount; )
    {
        const x86::reg32 end = nextBlock(b, s_blockCount, false);
        freeBlocks += end - b;
        largestRun = std::max(largestRun, end - b);
        ++runs;
        b = nextBlock(end, s_blockCount, true);
    }
    const size_t live = s_memMaps.size();
    std::vector<std::string> map;
    if (ranges)
        map = mapLines();
    s_lock->unlock();
    pf::logInfo("memory: map %s: %u KB free in %u ranges, largest %u KB, %u blocks live", when, unsigned(freeBlocks * 4),
                unsigned(runs), unsigned(largestRun * 4), unsigned(live));
    for (const std::string& text : map)
        pf::logInfo("%s", text.c_str());
}

void MemMap::report(x86::reg32 requested)
{
    static const int Largest = 8;
    x86::reg32 freeBlocks = 0, runs = 0, largestRun = 0;
    x86::reg32 kindBlocks[pf::perf::AllocCount] = {};
    x86::reg32 kindCounts[pf::perf::AllocCount] = {};
    const MemMap* largest[Largest] = {};
    size_t live = 0;
    s_lock->lock();
    for (x86::reg32 b = nextBlock(0, s_blockCount, true); b < s_blockCount; )
    {
        const x86::reg32 end = nextBlock(b, s_blockCount, false);
        freeBlocks += end - b;
        largestRun = std::max(largestRun, end - b);
        ++runs;
        b = nextBlock(end, s_blockCount, true);
    }
    for (const MemMap* m : s_memMaps)
    {
        const int kind = m->m_kind >= 0 && m->m_kind < pf::perf::AllocCount ? m->m_kind : 0;
        kindBlocks[kind] += m->m_blockCount;
        ++kindCounts[kind];
        for (int i = 0; i < Largest; ++i)
        {
            if (!largest[i] || largest[i]->m_blockCount < m->m_blockCount)
            {
                for (int j = Largest - 1; j > i; --j)
                    largest[j] = largest[j - 1];
                largest[i] = m;
                break;
            }
        }
    }
    live = s_memMaps.size();
    std::vector<std::string> map = mapLines();
    char line[512];
    int length = 0;
    for (int i = 0; i < Largest && largest[i]; ++i)
    {
        length += snprintf(line + length, sizeof(line) - length, " %s %u KB at 0x%08x;",
                           pf::perf::allocName(pf::perf::Alloc(largest[i]->m_kind)),
                           largest[i]->m_blockCount * 4, largest[i]->getBlockStart());
        if (length >= int(sizeof(line)))
            break;
    }
    s_lock->unlock();

    pf::logInfo("memory: guest exhausted, %u bytes requested; arena %u KB, free %u KB in %u ranges, largest %u KB, "
                "%u blocks live", requested, s_simulatedMemory / 1024, freeBlocks * 4, runs, largestRun * 4,
                unsigned(live));
    for (int kind = 0; kind < pf::perf::AllocCount; ++kind)
    {
        if (kindCounts[kind])
            pf::logInfo("memory: %s %u blocks, %u KB", pf::perf::allocName(pf::perf::Alloc(kind)),
                        kindCounts[kind], kindBlocks[kind] * 4);
    }
    pf::logInfo("memory: largest blocks:%s", line);
    for (const std::string& text : map)
        pf::logInfo("%s", text.c_str());
    logFreeMemory("now");
    for (MemMap::Report r : s_reports)
    {
        if (r)
            r();
    }
}

// Null for an address outside every block.
MemMap* MemMap::findBlock(x86::reg32 memIndex)
{
    if (memIndex < s_addressOffset || memIndex >= s_addressOffset + s_simulatedMemory)
        return nullptr;
    MemMap* result = nullptr;
    s_lock->lock();
    for (std::vector<MemMap*>::iterator it = s_memMaps.begin(); it != s_memMaps.end(); ++it)
    {
        if ((*it)->getBlockStart() <= memIndex && (*it)->getBlockStart() + (*it)->getBlockSize() > memIndex)
        {
            RC_ASSERT(!result);
            result = *it;
            break;
        }
    }
    s_lock->unlock();
    return result;
}

bool MemMap::isGuestRange(x86::reg32 address, x86::reg32 size)
{
    return x86::reg64(address) + size <= x86::reg64(s_addressOffset) + s_simulatedMemory;
}

void MemMap::init(x86::reg32 baseAddress, const std::vector<Section>& sections)
{
    if (!g_guestBase)
        pf::fatal("guest memory allocation of %u bytes failed: 0x%08x", s_arenaSize, unsigned(s_arenaBlock));
    if (s_budgetGrown)
        pf::logInfo("memory: budget grown by %u KB (DMR plugin), first refusal 0x%08x", s_budgetGrown / 1024,
                    unsigned(s_budgetGrowError));
    else
        pf::logInfo("memory: budget not grown (0x%08x: DMR plugin not loaded?)", unsigned(s_budgetGrowError));
    pf::logInfo("guest memory:%u bytes at %p, %u KB for blocks (free user memory at startup %d KB, cdram %d KB)",
                s_arenaSize, static_cast<void*>(g_guestBase), s_simulatedMemory / 1024, s_freeAtStart.size_user / 1024,
                s_freeAtStart.size_cdram / 1024);
    if (s_arenaShrink)
        pf::logInfo("memory: arena %u KB smaller (arena_shrink_kb)", s_arenaShrink / 1024);
    logFreeMemory("after the guest memory");
    s_blockCount = s_simulatedMemory / 4096;
    s_blockSize = s_blockMapSize;
    s_lowFree = 0;
    s_highFree = s_blockCount;
    markBlocks(0, s_blockCount, true);
    x86::reg32 maxEnd = 0;
    for (std::vector<Section>::const_iterator it = sections.begin(); it != sections.end(); ++it)
    {
        x86::reg32 end = it->baseAddress + it->size;
        if (end > maxEnd)
            maxEnd = end;
    }
    s_sectionSize = (maxEnd + 4095) & ~4095u;
    if (s_sectionSize > s_sectionLimit)
        pf::fatal("image sections end at 0x%08x, past the guest arena limit 0x%08x", s_sectionSize, s_sectionLimit);
    s_blocks = g_guestBase + s_sectionSize;
    s_addressOffset = s_sectionSize + s_blockSize;
    for (std::vector<Section>::const_iterator it = sections.begin(); it != sections.end(); ++it)
    {
        RC_ASSERT(it->baseAddress >= baseAddress);
        RC_ASSERT(it->baseAddress + it->size <= s_sectionSize);
        if (it->data)
        {
            memcpy(g_guestBase + it->baseAddress, it->data, it->size);
        }
    }
    s_lock = new Mutex("MemMap");
}

void MemMap::fini()
{
    std::vector<MemMap*> memMapsCopy(s_memMaps);
    for (std::vector<MemMap*>::iterator it = memMapsCopy.begin(); it != memMapsCopy.end(); ++it)
    {
        delete *it;
    }
    RC_ASSERT(s_memMaps.empty());
    s_blocks = nullptr;
    s_blockCount = 0;
    s_blockSize = 0;
    s_addressOffset = 0;
    delete s_lock;
    s_lock = nullptr;
    freeArena();
}

void MemMap::fillDebugGraph(x86::reg16* graph)
{
    s_lock->lock();
    const x86::reg32 blocksPerPixel = (s_blockCount+639)/640;
    for (x86::reg32 b = 0; b < s_blockCount; b += blocksPerPixel)
    {
        x86::reg16 c = 0;
        for (x86::reg32 b1 = b; b1 < b+blocksPerPixel; ++b1)
        {
            if (s_blocks[b1])
                c++;
        }
        x86::reg16 r = (0x1f*c/blocksPerPixel) << (5+6);
        x86::reg16 g = (0x3f*(blocksPerPixel-c)/blocksPerPixel) << 5;
        graph[b/blocksPerPixel + 640*0] = r|g;
        graph[b/blocksPerPixel + 640*1] = r|g;
        graph[b/blocksPerPixel + 640*2] = r|g;
    }
    s_lock->unlock();
}

void MemMap::fillDebugGraph(x86::reg32* graph)
{
    s_lock->lock();
    const x86::reg32 blocksPerPixel = (s_blockCount+639)/640;
    for (x86::reg32 b = 0; b < s_blockCount; b += blocksPerPixel)
    {
        x86::reg16 c = 0;
        for (x86::reg32 b1 = b; b1 < b+blocksPerPixel; ++b1)
        {
            if (s_blocks[b1])
                c++;
        }
        x86::reg32 r = (0xff*c/blocksPerPixel) << 24;
        x86::reg32 g = (0xff*(blocksPerPixel-c)/blocksPerPixel) << 16;
        graph[b/blocksPerPixel + 640*0] = r|g;
        graph[b/blocksPerPixel + 640*1] = r|g;
        graph[b/blocksPerPixel + 640*2] = r|g;
    }
    s_lock->unlock();
}

void MemMap::reserveTop(x86::reg32 size)
{
    // 64 KB more than asked for: the heap adds its own header to the block.
    const x86::reg32 need = (size + 4095) / 4096, count = need + 16;
    s_lock->lock();
    if (count < s_blockCount && nextBlock(s_blockCount - count, s_blockCount, false) == s_blockCount)
    {
        s_softBegin = s_blockCount - count;
        s_softEnd = s_blockCount;
        s_softEndAt = need;
        s_softIntrusions = s_softIntrusionBlocks = 0;
    }
    s_lock->unlock();
    if (s_softEndAt == need)
        pf::logInfo("memory: soft reservation of %u KB at the top of the arena (0x%08x) from the start",
                    count * 4, s_addressOffset + s_softBegin * 4096);
    else
        pf::logError("memory: the top %u KB of the arena are not free; no reservation", count * 4);
}

}
