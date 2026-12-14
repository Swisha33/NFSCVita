#include <lib/winapp.h>
#include <lib/heap.h>
#include <lib/memmap.h>
#include <platform/log.h>
#include <platform/perf.h>
#include <platform/sync.h>
#include <cstddef>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace win32 { namespace heap
{

namespace
{

const x86::reg32 Granularity = 16;
const x86::reg32 ChunkSize = 1024 * 1024;
// Blocks up to this size come from size classes; larger ones are guest memory blocks of their own.
const x86::reg32 LargeSize = 256 * 1024;

struct Block
{
    x86::reg32  size;       // requested
    int         sizeClass;  // -1 for a large block
};

// Live blocks by address: open addressing with linear probing and backward-shift deletion, so a guest malloc or
// free costs no host allocation (the node-based std::unordered_map spent ~1.6 ms per race frame in the host free of
// its nodes, run prof1214: thousands of guest allocations and frees per frame, ~4,000 live blocks).
class BlockMap
{
public:
    BlockMap() { rehash(16384); }

    template <typename F> void forEach(F f) const
    {
        for (const Slot& slot : m_slots)
            if (slot.key)
                f(slot.key, slot.block);
    }

    size_t size() const { return m_count; }

    Block* find(x86::reg32 key)
    {
        for (size_t i = home(key);; i = (i + 1) & m_mask)
        {
            Slot& slot = m_slots[i];
            if (slot.key == key)
                return &slot.block;
            if (!slot.key)
                return nullptr;
        }
    }

    void insert(x86::reg32 key, const Block& block)
    {
        if ((m_count + 1) * 2 > m_slots.size())
            rehash(m_slots.size() * 2);
        for (size_t i = home(key);; i = (i + 1) & m_mask)
        {
            Slot& slot = m_slots[i];
            if (slot.key == key || !slot.key)
            {
                if (!slot.key)
                    ++m_count;
                slot.key = key;
                slot.block = block;
                return;
            }
        }
    }

    // Erases the entry that find returned (a pointer into the table).
    void erase(Block* found)
    {
        size_t hole = size_t(reinterpret_cast<Slot*>(reinterpret_cast<char*>(found) - offsetof(Slot, block)) -
                             m_slots.data());
        m_slots[hole].key = 0;
        --m_count;
        // Moves later entries of the run back into the hole when their home position allows it.
        for (size_t i = (hole + 1) & m_mask; m_slots[i].key; i = (i + 1) & m_mask)
        {
            const size_t want = home(m_slots[i].key);
            // The entry may move to the hole when the hole lies cyclically in [want, i).
            if (((i - want) & m_mask) >= ((i - hole) & m_mask))
            {
                m_slots[hole] = m_slots[i];
                m_slots[i].key = 0;
                hole = i;
            }
        }
    }

private:
    struct Slot
    {
        x86::reg32  key = 0;    // block address; 0 = empty (no block lives at guest address 0)
        Block       block{};
    };

    size_t home(x86::reg32 key) const { return size_t(((key >> 4) * 0x9e3779b1u) >> m_shift) & m_mask; }

    void rehash(size_t capacity)
    {
        std::vector<Slot> old;
        old.swap(m_slots);
        m_slots.assign(capacity, Slot());
        m_mask = capacity - 1;
        m_shift = 32;
        for (size_t c = capacity; c > 1; c >>= 1)
            --m_shift;
        m_count = 0;
        for (const Slot& slot : old)
            if (slot.key)
                insert(slot.key, slot.block);
    }

    std::vector<Slot>   m_slots;
    size_t              m_mask = 0;
    unsigned            m_shift = 0;
    size_t              m_count = 0;
};

struct State
{
    pf::LwMutex                                 mutex{"heap", true};    // recursive for the report
    std::vector<x86::reg32>                     classSizes;     // ascending
    std::vector<std::vector<x86::reg32>>        freeLists;      // per class
    BlockMap                                    blocks;         // live blocks by address
    std::unordered_map<x86::reg32, MemMap*>     large;
    std::vector<MemMap*>                        chunks;
    x86::reg32                                  chunkNext = 0;  // next free byte of the last chunk
    x86::reg32                                  chunkEnd = 0;
    x86::reg32                                  used = 0;
    x86::reg32                                  smallChunks = 0;

    State()
    {
        // 16-byte steps to 1 KB, then about 1/8 growth, 16-byte aligned, up to LargeSize.
        for (x86::reg32 size = Granularity; size <= 1024; size += Granularity)
            classSizes.push_back(size);
        for (x86::reg32 size = 1024; size < LargeSize; )
        {
            size = (size + size / 8 + Granularity - 1) & ~(Granularity - 1);
            classSizes.push_back(size < LargeSize ? size : LargeSize);
        }
        freeLists.resize(classSizes.size());
        MemMap::addReport(&report);
    }

    static void report();

    int classOf(x86::reg32 size) const
    {
        size_t low = 0, high = classSizes.size();
        while (low < high)
        {
            const size_t mid = (low + high) / 2;
            if (classSizes[mid] < size)
                low = mid + 1;
            else
                high = mid;
        }
        return int(low);
    }

    // Carves a block of a class out of the current chunk; a new chunk when it does not fit, smaller than ChunkSize
    // when no free range of ChunkSize is left.
    x86::reg32 carve(x86::reg32 size)
    {
        if (chunkEnd - chunkNext < size)
        {
            MemMap* chunk = MemMap::tryCreate(ChunkSize, MemMap::Low, pf::perf::AllocHeapChunk);
            if (!chunk)
            {
                if (!smallChunks++)
                    pf::logInfo("heap: no free range of %u KB in guest memory, chunks of the block size from here",
                                ChunkSize / 1024);
                chunk = new MemMap(size, MemMap::Low, pf::perf::AllocHeapChunk);
            }
            chunks.push_back(chunk);
            chunkNext = chunk->getBlockStart();
            chunkEnd = chunkNext + chunk->getBlockSize();
        }
        const x86::reg32 address = chunkNext;
        chunkNext += size;
        return address;
    }
};

State& state()
{
    static State s_state;
    static bool s_reported = [] {
        addHostReport([](std::string& line) {
            State& s = state();
            pf::LwLockGuard guard(s.mutex);
            size_t freeEntries = 0;
            for (const auto& list : s.freeLists)
                freeEntries += list.capacity();
            char text[96];
            snprintf(text, sizeof(text), " heap_blocks %u heap_free_entries %u", unsigned(s.blocks.size()),
                     unsigned(freeEntries));
            line += text;
        });
        return true;
    }();
    (void)s_reported;
    return s_state;
}

// Called from the guest memory exhaustion report, possibly by the thread that holds the mutex.
void State::report()
{
    State& s = state();
    pf::LwLockGuard guard(s.mutex);
    x86::reg32 chunkBytes = 0, freeBytes = 0, largeBytes = 0;
    for (const MemMap* chunk : s.chunks)
        chunkBytes += chunk->getBlockSize();
    for (size_t c = 0; c < s.freeLists.size(); ++c)
        freeBytes += x86::reg32(s.freeLists[c].size()) * s.classSizes[c];
    for (const auto& block : s.large)
        largeBytes += block.second->getBlockSize();
    pf::logInfo("memory: heap %u KB in live blocks; %u chunks %u KB (%u KB free in size classes, %u KB uncarved, %u "
                "small); %u large blocks %u KB", s.used / 1024, unsigned(s.chunks.size()), chunkBytes / 1024,
                freeBytes / 1024, (s.chunkEnd - s.chunkNext) / 1024, s.smallChunks, unsigned(s.large.size()),
                largeBytes / 1024);
}

}

static void (*s_largeHook)() = nullptr;

void setLargeHook(void (*hook)())
{
    s_largeHook = hook;
}

x86::reg32 allocate(x86::reg32 size, bool zero)
{
    State& s = state();
    const x86::reg32 rounded = size ? (size + Granularity - 1) & ~(Granularity - 1) : Granularity;
    x86::reg32 address;
    int sizeClass = -1;
    {
        pf::LwLockGuard guard(s.mutex);
        if (rounded <= LargeSize)
        {
            sizeClass = s.classOf(rounded);
            std::vector<x86::reg32>& list = s.freeLists[sizeClass];
            if (!list.empty())
            {
                address = list.back();
                list.pop_back();
            }
            else
            {
                address = s.carve(s.classSizes[sizeClass]);
            }
        }
        else
        {
            // Very large blocks go to the top of the arena: a 74 MB track section that is loaded and released
            // several times found its place taken by small blocks when it shared the low end with them (run 43:
            // 110 MB free, largest range 65 MB).
            MemMap* block = new MemMap(rounded, rounded >= 16 * 1024 * 1024 ? MemMap::High : MemMap::Low,
                                       pf::perf::AllocHeapLarge);
            address = block->getBlockStart();
            if (rounded >= 8 * 1024 * 1024)
            {
                pf::logInfo("heap: large block of %u bytes at 0x%08x", unsigned(size), unsigned(address));
                if (s_largeHook)
                    s_largeHook();
            }
            s.large[address] = block;
        }
        s.blocks.insert(address, Block{size, sizeClass});
        s.used += size;
    }
    if (zero)
        memset(g_guestBase + address, 0, size);
    return address;
}

bool release(x86::reg32 address)
{
    State& s = state();
    MemMap* large = nullptr;
    {
        pf::LwLockGuard guard(s.mutex);
        Block* const it = s.blocks.find(address);
        if (!it)
            return false;
        s.used -= it->size;
        if (it->sizeClass >= 0)
        {
            s.freeLists[it->sizeClass].push_back(address);
        }
        else
        {
            const auto block = s.large.find(address);
            large = block->second;
            s.large.erase(block);
            if (it->size >= 8 * 1024 * 1024)
                pf::logInfo("heap: large block of %u bytes at 0x%08x released", unsigned(it->size), unsigned(address));
        }
        s.blocks.erase(it);
    }
    delete large;
    return true;
}

x86::reg32 size(x86::reg32 address)
{
    State& s = state();
    pf::LwLockGuard guard(s.mutex);
    const Block* const it = s.blocks.find(address);
    return it ? it->size : 0xffffffff;
}

x86::reg32 used()
{
    State& s = state();
    pf::LwLockGuard guard(s.mutex);
    return s.used;
}

}}
