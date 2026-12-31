// Direct3D resources: textures (2D, cube, render targets), surfaces, vertex and index buffers, vertex
// declarations. Guest locks go to guest memory; unlocks write the GPU copy (a new one when frames in flight
// still read the current one), swizzled on a job worker. The lock buffer of a level is kept after its unlock, so
// the next lock of the level returns it instead of reading the GPU copy back.

#include <winapi/d3d9_internal.h>
#include <winapi/d3d9_native.h>
#include <platform/config.h>
#include <platform/gxm.h>
#include <platform/log.h>
#include <platform/perf.h>
#include <platform/sync.h>
#include <platform/time.h>
#include <algorithm>
#include <psp2/kernel/processmgr.h>
#include <unordered_set>

namespace win32 { namespace d3d9
{

namespace
{

pf::gxm::Device& gpu()
{
    return pf::gxm::Device::get();
}

uint8_t* host(x86::reg32 address)
{
    return g_guestBase + address;
}

x86::reg32 guestOf(Object* object)
{
    return object ? object->guest() : 0;
}

// Setting texture_async=off: unlocks swizzle on the game thread.
bool asyncUploads()
{
    static pf::LazyBool async_setting;
    const bool async = async_setting.get("texture_async", true);
    return async;
}

// Game thread: waits until the upload is done.
void waitTicket(uint32_t ticket)
{
    if (gpu().uploadDone(ticket))
        return;
    const bool timed = pf::perf::timed();
    const uint32_t start = timed ? pf::perf::now() : 0;
    gpu().waitUpload(ticket);
    if (timed)
    {
        pf::perf::upload(pf::perf::UploadGameWaits, 1);
        pf::perf::upload(pf::perf::UploadGameWaitUs, pf::perf::now() - start);
    }
}

}

// ---- Kept linear copies --------------------------------------------------------------------------------------------

// A level's lock buffer after its unlock, with the upload that reads it.
struct KeptLevel
{
    Texture*    owner;
    uint32_t    index;
    MemMap*     memory;
    uint32_t    bytes;
    uint32_t    ticket;
    KeptLevel*  newer;
    KeptLevel*  older;
};

// Every kept level, most recently unlocked first, within a byte cap (setting texture_cache_mb, default 12).
// The buffers lie high in guest memory (MemMap::High); on guest memory exhaustion all of them are dropped. The
// reclaim may run on any thread, so the list and Texture::m_kept are guarded by the mutex.
struct KeptLevels
{
    pf::LwMutex     mutex{"d3d9_kept"};
    KeptLevel*      newest = nullptr;
    KeptLevel*      oldest = nullptr;
    uint32_t        bytes = 0;
    uint32_t        count = 0;
    uint32_t        cap;

    KeptLevels()
        :   cap(uint32_t(std::max(0, pf::Config::getInt("texture_cache_mb", 12))) * 1024 * 1024)
    {
        MemMap::setReclaim(&reclaim);
    }

    static KeptLevels& get()
    {
        static KeptLevels s_levels;
        return s_levels;
    }

    // mutex held.
    void link(KeptLevel* level)
    {
        level->older = newest;
        level->newer = nullptr;
        if (newest)
            newest->newer = level;
        else
            oldest = level;
        newest = level;
        bytes += level->bytes;
        ++count;
        level->owner->m_kept[level->index] = level;
    }

    void unlink(KeptLevel* level)
    {
        if (level->newer)
            level->newer->older = level->older;
        else
            newest = level->older;
        if (level->older)
            level->older->newer = level->newer;
        else
            oldest = level->newer;
        bytes -= level->bytes;
        --count;
        level->owner->m_kept[level->index] = nullptr;
    }

    // Frees the buffer once its upload is done; mutex held.
    void drop(KeptLevel* level, bool evicted)
    {
        unlink(level);
        waitTicket(level->ticket);
        delete level->memory;
        delete level;
        if (evicted && pf::perf::enabled())
            pf::perf::upload(pf::perf::UploadEvictions, 1);
    }

    // Oldest first, only levels whose upload is done: levels locked once before levels locked again. Game
    // thread, mutex held.
    void trim()
    {
        for (int pass = 0; pass < 2 && bytes > cap; ++pass)
        {
            for (KeptLevel* level = oldest; level && bytes > cap; )
            {
                KeptLevel* newer = level->newer;
                if ((pass == 1 || level->owner->m_lockCounts[level->index] < 2) && gpu().uploadDone(level->ticket))
                    drop(level, true);
                level = newer;
            }
        }
        report();
    }

    void report()
    {
        if (pf::perf::enabled())
            pf::perf::uploadCache(bytes, count);
    }

    // The texture cache first; once it is empty, the guest copies of static vertex / index buffers.
    static bool reclaim()
    {
        {
            KeptLevels& k = get();
            pf::LwLockGuard guard(k.mutex);
            if (k.oldest)
            {
                pf::logInfo("d3d9: guest memory exhausted, %u kept texture levels (%u bytes) dropped", k.count,
                            k.bytes);
                while (k.oldest)
                    k.drop(k.oldest, true);
                k.report();
                return true;
            }
        }
        return Buffer::evictShadows();
    }
};

void Texture::trimKept()
{
    KeptLevels& k = KeptLevels::get();
    pf::LwLockGuard guard(k.mutex);
    if (k.bytes > k.cap)
        k.trim();
}

MemMap* Texture::takeKept(uint32_t index, uint32_t* ticket)
{
    KeptLevels& k = KeptLevels::get();
    KeptLevel* level;
    {
        pf::LwLockGuard guard(k.mutex);
        level = m_kept[index];
        if (!level)
            return nullptr;
        k.unlink(level);
        k.report();
    }
    MemMap* memory = level->memory;
    *ticket = level->ticket;
    delete level;
    if (pf::perf::enabled())
        pf::perf::upload(pf::perf::UploadCacheHits, 1);
    return memory;
}

void Texture::keep(uint32_t index, MemMap* memory, uint32_t ticket)
{
    if (!MemMap::isGuestRange(memory->getBlockStart(), memory->getBlockSize()))
    {
        // A buffer outside the arena (memmap.cpp placeOutside: the arena is full) goes back once its upload is done.
        waitTicket(ticket);
        delete memory;
        return;
    }
    KeptLevels& k = KeptLevels::get();
    KeptLevel* level = new KeptLevel{ this, index, memory, memory->getBlockSize(), ticket, nullptr, nullptr };
    pf::LwLockGuard guard(k.mutex);
    k.link(level);
    k.trim();
}

// ---- Texture -------------------------------------------------------------------------------------------------------

Texture::Texture(Device* device, const render::TextureDesc& desc, DWORD format, DWORD usage, DWORD pool)
    :   Object(desc.cube ? KindCubeTexture : KindTexture)
    ,   m_device(device)
    ,   m_desc(desc)
    ,   m_format(format)
    ,   m_usage(usage)
    ,   m_pool(pool)
    ,   m_storage(gpu().createTexture(desc))
{
    device->addRef();
    KeptLevels::get();
    const uint32_t count = (desc.cube ? 6 : 1) * desc.levels;
    m_locks.assign(count, nullptr);
    m_tickets.assign(count, 0);
    m_lockFlags.assign(count, 0);
    m_written.assign(count, false);
    m_lockCounts.assign(count, 0);
    m_kept.assign(count, nullptr);
    m_surfaces.assign(count, nullptr);
}

// Lent surface references (below): a texture that goes takes its entries along.
static void forgetLendable(const Object* texture);
// A word of guest memory (the caller's argument slots).
static inline x86::reg32 guestWord(x86::reg32 address)
{
    x86::reg32 word;
    memcpy(&word, g_guestBase + address, 4);
    return word;
}

Texture::~Texture()
{
    {
        KeptLevels& k = KeptLevels::get();
        pf::LwLockGuard guard(k.mutex);
        for (KeptLevel* level : m_kept)
        {
            if (level)
                k.drop(level, false);
        }
        k.report();
    }
    for (size_t i = 0; i < m_locks.size(); ++i)
    {
        if (!m_locks[i])
            continue;
        waitTicket(m_tickets[i]);
        delete m_locks[i];
    }
    forgetLendable(this);
    for (Surface* surface : m_surfaces)
        delete surface;
    for (Texture* mip : m_targetMips)
    {
        if (mip)
            mip->release();
    }
    if (m_storage)
        gpu().release(m_storage);
    m_device->release();
}

void Texture::fillDesc(UINT level, D3DSURFACE_DESC* desc) const
{
    desc->Format = m_format;
    desc->Type = D3DRTYPE_SURFACE;
    desc->Usage = m_usage;
    desc->Pool = m_pool;
    desc->MultiSampleType = 0;
    desc->MultiSampleQuality = 0;
    desc->Width = texture::levelDim(m_desc.width, level);
    desc->Height = texture::levelDim(m_desc.height, level);
}

Surface* Texture::surface(WinApplication* app, uint32_t face, uint32_t level)
{
    const uint32_t index = face * m_desc.levels + level;
    Surface*& s = m_surfaces[index];
    if (!s)
    {
        s = new Surface(m_device, Surface::RoleLevel, texture::levelDim(m_desc.width, level),
                        texture::levelDim(m_desc.height, level), m_format);
        s->setContainer(this, face, level);
        publish(app, s);
    }
    s->addRef();
    return s;
}

HRESULT Texture::GetDevice(WinApplication* app, x86::CPU& cpu, x86::reg32* device)
{
    RC_USE(app);
    RC_USE(cpu);
    m_device->addRef();
    *device = m_device->guest();
    return D3D_OK;
}

DWORD Texture::SetPriority(WinApplication* app, x86::CPU& cpu, DWORD priority)
{
    RC_USE(app);
    RC_USE(cpu);
    RC_USE(priority);
    return 0;
}

DWORD Texture::GetPriority(WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    RC_USE(cpu);
    return 0;
}

void Texture::PreLoad(WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    RC_USE(cpu);
}

DWORD Texture::GetType(WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    RC_USE(cpu);
    return m_desc.cube ? D3DRTYPE_CUBETEXTURE : D3DRTYPE_TEXTURE;
}

DWORD Texture::SetLOD(WinApplication* app, x86::CPU& cpu, DWORD lod)
{
    RC_USE(app);
    RC_USE(cpu);
    RC_USE(lod);
    return 0;
}

DWORD Texture::GetLOD(WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    RC_USE(cpu);
    return 0;
}

DWORD Texture::GetLevelCount(WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    RC_USE(cpu);
    return levelCount();
}

HRESULT Texture::GetLevelDesc(WinApplication* app, x86::CPU& cpu, UINT level, D3DSURFACE_DESC* desc)
{
    RC_USE(app);
    RC_USE(cpu);
    if (level >= levelCount() || !desc)
        return D3DERR_INVALIDCALL;
    fillDesc(level, desc);
    return D3D_OK;
}

// ---- Lent surface references (setting surface_lend, default on) ----
//
// The game's blur chain (0x71d440 -> 0x7486b0, active at a race start, on the post-race screen and while paused)
// calls GetSurfaceLevel on a render target and releases the surface again, twice per frame. Both calls change the
// texture's reference count, which queued calls change too (bindings), so both waited for the deferred-call queue:
// 4-7 ms per frame on the display thread (work/agents/fps/report.md, run fps2). A surface of a render target that
// exists already is lent instead: the guest gets its handle and no count changes; its Release takes the loan back.
// The pair then touches nothing the queue thread reads. A loan becomes a counted reference (settleLent) before the
// guest changes the texture's count itself, so the texture cannot go while a lent surface is out. Guest threads
// only, under a lock of the table's own (the display thread runs the chain while the game thread works on the next
// frame; its Direct3D calls wait for the display call today, the lock does not rely on it); the queue thread never
// reads the table.
namespace
{

struct Loan
{
    x86::reg32  texture = 0;        // guest handle GetSurfaceLevel is called on
    uint32_t    level = 0;
    x86::reg32  surface = 0;        // guest handle of the level's surface
    Object*     counted = nullptr;  // the object whose count a real reference changes (the texture, or its level's own)
    Object*     parent = nullptr;   // the texture
    uint32_t    out = 0;            // loans not yet released
};
const uint32_t LoanSlots = 48;   // 15 targets exist on the Low preset (run long1)
Loan s_loans[LoanSlots];
std::atomic<uint32_t> s_loanCount{0};   // written under the lock; read without it only as "any at all"
pf::LwMutex& loanLock()
{
    static pf::LwMutex lock("d3d9 loans");
    return lock;
}

// debug_ab=lend: lends in every second group of 16 pairs (each burst starts with the other mode), and the time between two level 0 calls (one per frame while
// the chain runs) per mode: "surface_lend: lent N calls, mean M ms | waited ...".
struct LendStats { uint32_t calls = 0; uint64_t us = 0; };
LendStats s_lendStats[2];       // [0] lent, [1] waited
bool s_abLends = true;
bool lendAb()
{
    static const bool ab = strcmp(pf::Config::getString("debug_ab", ""), "lend") == 0;
    return ab;
}
bool lendSetting()
{
    static const bool on = pf::Config::getBool("surface_lend", true);
    return on || lendAb();
}

}

std::atomic<uint32_t> g_lentOut{0};     // loans not yet released, all textures

// A render target's level surface exists: later GetSurfaceLevel calls can lend it.
static void noteLendable(x86::reg32 texture, uint32_t level, x86::reg32 surface, Object* counted, Object* parent)
{
    if (!lendSetting())
        return;
    pf::LwLockGuard guard(loanLock());
    const uint32_t count = s_loanCount.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < count; ++i)
        if (s_loans[i].texture == texture && s_loans[i].level == level)
            return;
    if (count == LoanSlots)
    {
        D3D_LOG_ONCE("d3d9: surface_lend: no slot left for render target 0x%08x (its calls wait as before)",
                     unsigned(texture));
        return;
    }
    Loan& loan = s_loans[count];
    loan.texture = texture;
    loan.level = level;
    loan.surface = surface;
    loan.counted = counted;
    loan.parent = parent;
    loan.out = 0;
    s_loanCount.store(count + 1, std::memory_order_release);
    pf::logInfo("d3d9: surface_lend: level %u of render target 0x%08x (surface 0x%08x) is lent from now on", level,
                unsigned(texture), unsigned(surface));
}

// Turns the loans of a texture into counted references, before the guest changes its count (a surface stands for
// the texture that holds it).
void settleLent(const Object* object)
{
    if (object->kind() == KindSurface)
    {
        object = static_cast<const Surface*>(object)->container();
        if (!object)
            return;
    }
    pf::LwLockGuard guard(loanLock());
    const uint32_t count = s_loanCount.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < count; ++i)
    {
        Loan& loan = s_loans[i];
        if ((loan.counted != object && loan.parent != object) || !loan.out)
            continue;
        static uint32_t s_logged = 0;
        if (++s_logged <= 8)
            pf::logInfo("d3d9: surface_lend: %u lent reference(s) of render target 0x%08x level %u are counted now "
                        "(the guest changes the count of object 0x%08x)", unsigned(loan.out), unsigned(loan.texture),
                        unsigned(loan.level), unsigned(object->guest()));
        for (; loan.out; --loan.out, g_lentOut.fetch_sub(1))
            loan.counted->addRef();
    }
}

// The texture goes: its entries go too (loans were settled when its last reference was released).
static void forgetLendable(const Object* texture)
{
    if (!s_loanCount.load(std::memory_order_acquire))
        return;
    pf::LwLockGuard guard(loanLock());
    uint32_t count = s_loanCount.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < count; )
    {
        if (s_loans[i].counted == texture || s_loans[i].parent == texture)
        {
            static uint32_t s_logged = 0;
            if (++s_logged <= 8)
                pf::logInfo("d3d9: surface_lend: render target 0x%08x level %u goes (%u lent reference(s) out)",
                            unsigned(s_loans[i].texture), unsigned(s_loans[i].level), unsigned(s_loans[i].out));
            g_lentOut.fetch_sub(s_loans[i].out);
            s_loans[i] = s_loans[--count];
        }
        else
            ++i;
    }
    s_loanCount.store(count, std::memory_order_release);
}

// IDirect3DTexture9::GetSurfaceLevel (vtable slot).
void lentGetSurfaceLevel(WinApplication* app, x86::CPU& cpu)
{
    if (s_loanCount.load(std::memory_order_acquire))
    {
        // As every Direct3D method: first the gate (the game thread waits there for the display call).
        bridge::gate(cpu);
        const x86::reg32 self = guestWord(cpu.esp + 4), level = guestWord(cpu.esp + 8), out = guestWord(cpu.esp + 12);
        pf::LwLockGuard guard(loanLock());
        const uint32_t count = s_loanCount.load(std::memory_order_relaxed);
        for (uint32_t i = 0; i < count; ++i)
        {
            Loan& loan = s_loans[i];
            if (loan.texture != self || loan.level != level || !out)
                continue;
            bool lend = true;
            if (lendAb() && level == 0)
            {
                static uint64_t s_last = 0;
                static uint32_t s_pairs = 0, s_lines = 0, s_bursts = 0;
                static int s_lastMode = -1;
                const uint64_t now = pf::ticksUs();
                // A burst (the chain ran, paused 2 s, runs again) starts with the other mode than the one before:
                // a race start gets slower frames first, which must not always fall to the same mode.
                if (now - s_last > 2000000)
                {
                    ++s_bursts;
                    s_pairs = (s_bursts & 1) << 4;
                    // The totals up to here: the difference of two such lines is one burst.
                    pf::logInfo("surface_lend: burst %u begins; so far lent %u frames, %llu us | waited %u frames, "
                                "%llu us", unsigned(s_bursts), unsigned(s_lendStats[0].calls),
                                (unsigned long long)s_lendStats[0].us, unsigned(s_lendStats[1].calls),
                                (unsigned long long)s_lendStats[1].us);
                }
                const int mode = (s_pairs >> 4) & 1;
                s_abLends = mode == 0;
                // Only whole intervals of one mode count; a pause of the chain is not a frame.
                if (mode == s_lastMode && now - s_last < 200000)
                {
                    ++s_lendStats[mode].calls;
                    s_lendStats[mode].us += now - s_last;
                }
                s_last = now;
                s_lastMode = mode;
                ++s_pairs;
                static uint32_t s_total = 0;
                if ((++s_total & 255) == 0 && s_lines++ < 400)
                    pf::logInfo("surface_lend: lent %u frames, mean %.2f ms | waited %u frames, mean %.2f ms",
                                unsigned(s_lendStats[0].calls),
                                s_lendStats[0].calls ? s_lendStats[0].us / 1000.0 / s_lendStats[0].calls : 0.0,
                                unsigned(s_lendStats[1].calls),
                                s_lendStats[1].calls ? s_lendStats[1].us / 1000.0 / s_lendStats[1].calls : 0.0);
            }
            // Both levels of a pair in one mode: the mode of the pair's level 0 call.
            if (lendAb())
                lend = s_abLends;
            if (!lend)
                break;
            ++loan.out;
            g_lentOut.fetch_add(1);
            memcpy(g_guestBase + out, &loan.surface, 4);
            cpu.eax = D3D_OK;
            cpu.esp += 16;
            return;
        }
    }
    drained<&win32::Wrapper<decltype(&Texture::GetSurfaceLevel), &Texture::GetSurfaceLevel>::stdcall>(app, cpu);
}

// IDirect3DSurface9::Release (vtable slot).
void lentSurfaceRelease(WinApplication* app, x86::CPU& cpu)
{
    if (g_lentOut.load(std::memory_order_acquire))
    {
        bridge::gate(cpu);
        const x86::reg32 self = guestWord(cpu.esp + 4);
        pf::LwLockGuard guard(loanLock());
        const uint32_t count = s_loanCount.load(std::memory_order_relaxed);
        for (uint32_t i = 0; i < count; ++i)
        {
            Loan& loan = s_loans[i];
            if (loan.surface != self || !loan.out)
                continue;
            --loan.out;
            g_lentOut.fetch_sub(1);
            cpu.eax = 1;    // the texture's own references remain
            cpu.esp += 8;
            return;
        }
    }
    drained<&win32::Wrapper<decltype(&Object::Release), &Object::Release>::stdcall>(app, cpu);
}

// Setting debug_surface_level=on: the first calls of each burst of GetSurfaceLevel (a burst starts after 2 s without
// one): texture, level, the caller's registers and stack words. The call waits for the deferred-call queue (4-7 ms
// per frame at a race start, work/agents/fps/report.md): this names the game routine that makes it (recompiled
// calls leave no return address; 0x713280 has the texture's holder in edi and the level in esi).
static void logSurfaceLevelCall(const Texture* texture, const render::TextureDesc& desc, x86::CPU& cpu, UINT level)
{
    static pf::LazyBool setting;
    if (!setting.get("debug_surface_level", false))
        return;
    static uint64_t s_last = 0;
    static unsigned s_inBurst = 0, s_lines = 0;
    const uint64_t now = pf::ticksUs();
    if (now - s_last > 2000000)
        s_inBurst = 0;
    s_last = now;
    if (s_inBurst >= 4 || s_lines >= 60)
        return;
    ++s_inBurst;
    ++s_lines;
    x86::reg32 held = 0, words[8] = {};
    if (cpu.edi >= 0x1000 && cpu.edi < MemMap::arenaSize() - 4)
        memcpy(&held, g_guestBase + cpu.edi, 4);
    if (cpu.esp >= 0x1000 && cpu.esp < MemMap::arenaSize() - sizeof(words))
        memcpy(words, g_guestBase + cpu.esp, sizeof(words));
    pf::logInfo("d3d9: GetSurfaceLevel(%u) of texture 0x%08x %ux%u %u levels%s%s; [edi] %s the texture; eax %08x ecx "
                "%08x edx %08x ebx %08x ebp %08x esi %08x edi %08x esp %08x: %08x %08x %08x %08x %08x %08x %08x %08x",
                unsigned(level), unsigned(texture->guest()), unsigned(desc.width), unsigned(desc.height),
                unsigned(desc.levels), desc.target ? ", target" : "", desc.cube ? ", cube" : "",
                held == texture->guest() ? "is" : "is not", unsigned(cpu.eax), unsigned(cpu.ecx), unsigned(cpu.edx),
                unsigned(cpu.ebx), unsigned(cpu.ebp), unsigned(cpu.esi), unsigned(cpu.edi), unsigned(cpu.esp),
                unsigned(words[0]), unsigned(words[1]), unsigned(words[2]), unsigned(words[3]), unsigned(words[4]),
                unsigned(words[5]), unsigned(words[6]), unsigned(words[7]));
}

HRESULT Texture::GetSurfaceLevel(WinApplication* app, x86::CPU& cpu, UINT level, x86::reg32* surface)
{
    logSurfaceLevelCall(this, m_desc, cpu, level);
    if (level >= levelCount() || m_desc.cube || !surface)
    {
        pf::logError("d3d9: GetSurfaceLevel %u of a %ux%u texture with %u levels refused", level,
                     unsigned(m_desc.width), unsigned(m_desc.height), unsigned(levelCount()));
        return D3DERR_INVALIDCALL;
    }
    if (m_desc.target && level > 0)
    {
        if (m_targetMips.size() < m_targetLevels)
            m_targetMips.resize(m_targetLevels, nullptr);
        Texture*& mip = m_targetMips[level];
        if (!mip)
        {
            render::TextureDesc d = m_desc;
            d.width = uint16_t(texture::levelDim(m_desc.width, level));
            d.height = uint16_t(texture::levelDim(m_desc.height, level));
            d.levels = 1;
            mip = new Texture(m_device, d, m_format, m_usage, m_pool);
            if (!mip->valid())
            {
                delete mip;
                mip = nullptr;
                return D3DERR_OUTOFVIDEOMEMORY;
            }
            publish(app, mip);
            pf::logInfo("d3d9: render target %ux%u level %u is a %ux%u target of its own", unsigned(m_desc.width),
                        unsigned(m_desc.height), level, unsigned(d.width), unsigned(d.height));
        }
        *surface = guestOf(mip->surface(app, 0, 0));
        noteLendable(guest(), level, *surface, mip, this);
        return D3D_OK;
    }
    *surface = guestOf(this->surface(app, 0, level));
    if (m_desc.target)
        noteLendable(guest(), level, *surface, this, this);
    return D3D_OK;
}

HRESULT Texture::GetCubeMapSurface(WinApplication* app, x86::CPU& cpu, DWORD face, UINT level, x86::reg32* surface)
{
    RC_USE(cpu);
    if (level >= m_desc.levels || !m_desc.cube || face >= 6 || !surface)
        return D3DERR_INVALIDCALL;
    *surface = guestOf(this->surface(app, face, level));
    return D3D_OK;
}

HRESULT Texture::lock(uint32_t face, uint32_t level, D3DLOCKED_RECT* locked, const RECT* rect, DWORD flags)
{
    if (!m_storage || m_desc.target || level >= m_desc.levels || !locked)
        return D3DERR_INVALIDCALL;
    const uint32_t index = face * m_desc.levels + level;
    if (m_locks[index])
        return D3DERR_INVALIDCALL;
    pf::perf::event(pf::perf::EventTextureLocks, 1);
    const texture::Format format = m_desc.format;
    const uint32_t bytes = texture::levelBytes(format, m_desc.width, m_desc.height, level);
    const uint32_t pitch = texture::levelPitch(format, m_desc.width, level);
    // The kept linear copy equals the GPU copy (only unlocks write textures), so the lock needs no read back. The
    // guest may write it once the upload reading it is done.
    uint32_t ticket = 0;
    MemMap* memory = takeKept(index, &ticket);
    if (memory)
    {
        if (!(flags & D3DLOCK_READONLY))
        {
            waitTicket(ticket);
            ticket = 0;
        }
    }
    else
    {
        memory = new MemMap(bytes, MemMap::High, pf::perf::AllocTextureLock);
        if (m_written[index] && !(flags & D3DLOCK_DISCARD))
        {
            const bool timed = pf::perf::timed();
            const uint32_t start = timed ? pf::perf::now() : 0;
            gpu().readTexture(m_storage, face, level, host(memory->getBlockStart()), pitch);
            if (timed)
            {
                pf::perf::upload(pf::perf::UploadReadBacks, 1);
                pf::perf::upload(pf::perf::UploadReadBackBytes, bytes);
                pf::perf::upload(pf::perf::UploadReadBackUs, pf::perf::now() - start);
            }
        }
    }
    m_tickets[index] = ticket;
    if (m_lockCounts[index] < 2)
        ++m_lockCounts[index];
    m_locks[index] = memory;
    m_lockFlags[index] = flags;
    x86::reg32 bits = memory->getBlockStart();
    if (rect)
    {
        const uint32_t unit = texture::isBlock(format) ? 4 : 1;
        bits += uint32_t(rect->top) / unit * pitch + uint32_t(rect->left) / unit * texture::unitBytes(format);
    }
    locked->Pitch = LONG(pitch);
    locked->pBits = bits;
    return D3D_OK;
}

HRESULT Texture::unlock(uint32_t face, uint32_t level)
{
    if (level >= m_desc.levels)
        return D3DERR_INVALIDCALL;
    const uint32_t index = face * m_desc.levels + level;
    MemMap* memory = m_locks[index];
    if (!memory)
        return D3DERR_INVALIDCALL;
    if (!(m_lockFlags[index] & D3DLOCK_READONLY))
    {
        const bool powerOfTwo = !(m_desc.width & (m_desc.width - 1)) && !(m_desc.height & (m_desc.height - 1));
        if (m_lockCounts[index] >= 2 && !m_desc.linear && m_locks.size() == 1 && !m_desc.target
            && !texture::isBlock(m_desc.format) && powerOfTwo)
        {
            // Rewritten over and over: continue in linear storage, written with a row copy instead of a swizzle.
            render::TextureDesc desc = m_desc;
            desc.linear = true;
            if (render::TextureStorage* streamed = gpu().createTexture(desc))
            {
                gpu().release(m_storage);
                m_storage = streamed;
                m_desc = desc;
            }
        }
        // Frames in flight still read this copy: continue in a new one. A single level is rewritten whole
        // just below, so only textures with more levels or faces copy the old contents. Without a new copy the
        // level is written in place at once.
        bool async = asyncUploads();
        if (gpu().busy(*m_storage))
        {
            render::TextureStorage* fresh = gpu().createTexture(m_desc);
            if (fresh)
            {
                if (m_locks.size() > 1)
                {
                    if (async)
                        gpu().copyTextureAsync(fresh, m_storage);
                    else
                        gpu().copyTexture(fresh, m_storage);
                }
                gpu().release(m_storage);
                m_storage = fresh;
            }
            else
            {
                async = false;
            }
        }
        const void* data = host(memory->getBlockStart());
        const uint32_t pitch = texture::levelPitch(m_desc.format, m_desc.width, level);
        // Bring-up: the first 40 level-0 uploads with a fingerprint of their bytes (uniform data draws as blocks).
        static uint32_t traced = 0;
        if (level == 0 && traced < 40)
        {
            ++traced;
            const uint8_t* b = static_cast<const uint8_t*>(data);
            const uint32_t bytes = texture::levelBytes(m_desc.format, m_desc.width, m_desc.height, 0);
            uint32_t same = 1;
            for (uint32_t i = 1; i < bytes && same; ++i)
                same = b[i] == b[0];
            pf::logInfo("d3d9: upload %u: %ux%u format %u (d3d 0x%lx), %u bytes, first %02x %02x %02x %02x %02x %02x %02x "
                        "%02x%s", unsigned(traced), unsigned(m_desc.width), unsigned(m_desc.height),
                        unsigned(m_desc.format), (unsigned long)m_format, unsigned(bytes), b[0], b[1], b[2], b[3], b[4],
                        b[5], b[6], b[7], same ? " (all bytes equal)" : "");
        }
        if (async)
            m_tickets[index] = gpu().writeTextureAsync(m_storage, face, level, data, pitch);
        else
            gpu().writeTexture(m_storage, face, level, data, pitch);
        m_written[index] = true;
    }
    m_locks[index] = nullptr;
    keep(index, memory, m_tickets[index]);
    m_tickets[index] = 0;
    return D3D_OK;
}

// Large level-0 rewrites (movie pictures: 2 MB a frame) wait for and copy into GPU memory without the execution
// lock, so the other guest threads run meanwhile (run movsmp: ~12 ms a movie frame with all of them stopped). The
// display thread already uses textures without that lock (display_thread=overlap). texture_upload_unlocked=off keeps it.
namespace
{
bool unlockForUpload(WinApplication* app, x86::CPU& cpu, const render::TextureDesc& desc, UINT level)
{
    static pf::LazyBool s_on;
    return level == 0 && !desc.cube && texture::levelBytes(desc.format, desc.width, desc.height, 0) >= (1u << 20)
        && s_on.get("texture_upload_unlocked", true) && app->holdsContext(cpu);
}
}

HRESULT Texture::LockRect(WinApplication* app, x86::CPU& cpu, UINT level, D3DLOCKED_RECT* locked, const RECT* rect,
                          DWORD flags)
{
    if (m_desc.cube)
        return D3DERR_INVALIDCALL;
    const bool unlocked = unlockForUpload(app, cpu, m_desc, level);
    if (unlocked)
        app->unlockContext(cpu);
    const HRESULT hr = lock(0, level, locked, rect, flags);
    if (unlocked)
        app->lockContext(cpu);
    return hr;
}

HRESULT Texture::UnlockRect(WinApplication* app, x86::CPU& cpu, UINT level)
{
    if (m_desc.cube)
        return D3DERR_INVALIDCALL;
    const bool unlocked = unlockForUpload(app, cpu, m_desc, level);
    if (unlocked)
        app->unlockContext(cpu);
    const HRESULT hr = unlock(0, level);
    if (unlocked)
        app->lockContext(cpu);
    return hr;
}

HRESULT Texture::LockRectCube(WinApplication* app, x86::CPU& cpu, DWORD face, UINT level, D3DLOCKED_RECT* locked,
                              const RECT* rect, DWORD flags)
{
    RC_USE(app);
    RC_USE(cpu);
    return face < 6 ? lock(face, level, locked, rect, flags) : D3DERR_INVALIDCALL;
}

HRESULT Texture::UnlockRectCube(WinApplication* app, x86::CPU& cpu, DWORD face, UINT level)
{
    RC_USE(app);
    RC_USE(cpu);
    return face < 6 ? unlock(face, level) : D3DERR_INVALIDCALL;
}

HRESULT Texture::AddDirtyRect(WinApplication* app, x86::CPU& cpu, const RECT* rect)
{
    RC_USE(app);
    RC_USE(cpu);
    RC_USE(rect);
    return D3D_OK;
}

HRESULT Texture::AddDirtyRectCube(WinApplication* app, x86::CPU& cpu, DWORD face, const RECT* rect)
{
    RC_USE(app);
    RC_USE(cpu);
    RC_USE(face);
    RC_USE(rect);
    return D3D_OK;
}

// ---- Surface -------------------------------------------------------------------------------------------------------

Surface::Surface(Device* device, Role role, uint32_t width, uint32_t height, DWORD format)
    :   Object(KindSurface)
    ,   m_device(device)
    ,   m_role(role)
    ,   m_width(width)
    ,   m_height(height)
    ,   m_format(format)
{
}

Surface::~Surface()
{
    if (m_role == RoleDepth && m_depth)
        gpu().release(m_depth);
}

void Surface::setContainer(Texture* texture, uint32_t face, uint32_t level)
{
    m_container = texture;
    m_face = face;
    m_level = level;
}

ULONG Surface::addRef()
{
    return m_container ? m_container->addRef() : Object::addRef();
}

ULONG Surface::release()
{
    return m_container ? m_container->release() : Object::release();
}

void Surface::bind()
{
    if (m_container)
        m_container->bind();
    else
        Object::bind();
}

ULONG Surface::unbind()
{
    return m_container ? m_container->unbind() : Object::unbind();
}

HRESULT Surface::GetDevice(WinApplication* app, x86::CPU& cpu, x86::reg32* device)
{
    RC_USE(app);
    RC_USE(cpu);
    m_device->addRef();
    *device = m_device->guest();
    return D3D_OK;
}

DWORD Surface::SetPriority(WinApplication* app, x86::CPU& cpu, DWORD priority)
{
    RC_USE(app);
    RC_USE(cpu);
    RC_USE(priority);
    return 0;
}

DWORD Surface::GetPriority(WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    RC_USE(cpu);
    return 0;
}

void Surface::PreLoad(WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    RC_USE(cpu);
}

DWORD Surface::GetType(WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    RC_USE(cpu);
    return D3DRTYPE_SURFACE;
}

HRESULT Surface::GetContainer(WinApplication* app, x86::CPU& cpu, const GUID* iid, x86::reg32* container)
{
    RC_USE(app);
    RC_USE(cpu);
    RC_USE(iid);
    if (!container)
        return D3DERR_INVALIDCALL;
    Object* owner = m_container ? static_cast<Object*>(m_container) : static_cast<Object*>(m_device);
    owner->addRef();
    *container = owner->guest();
    return D3D_OK;
}

HRESULT Surface::GetDesc(WinApplication* app, x86::CPU& cpu, D3DSURFACE_DESC* desc)
{
    RC_USE(app);
    RC_USE(cpu);
    if (!desc)
        return D3DERR_INVALIDCALL;
    if (m_container)
    {
        m_container->fillDesc(m_level, desc);
        return D3D_OK;
    }
    desc->Format = m_format;
    desc->Type = D3DRTYPE_SURFACE;
    desc->Usage = m_role == RoleDepth ? D3DUSAGE_DEPTHSTENCIL : D3DUSAGE_RENDERTARGET;
    desc->Pool = 0;
    desc->MultiSampleType = 0;
    desc->MultiSampleQuality = 0;
    desc->Width = m_width;
    desc->Height = m_height;
    return D3D_OK;
}

HRESULT Surface::LockRect(WinApplication* app, x86::CPU& cpu, D3DLOCKED_RECT* locked, const RECT* rect, DWORD flags)
{
    if (m_container && !m_container->desc().target)
    {
        return m_container->desc().cube
             ? m_container->LockRectCube(app, cpu, m_face, m_level, locked, rect, flags)
             : m_container->LockRect(app, cpu, m_level, locked, rect, flags);
    }
    pf::logError("d3d9: render target and depth surfaces cannot be locked");
    return D3DERR_INVALIDCALL;
}

HRESULT Surface::UnlockRect(WinApplication* app, x86::CPU& cpu)
{
    if (m_container && !m_container->desc().target)
    {
        return m_container->desc().cube ? m_container->UnlockRectCube(app, cpu, m_face, m_level)
                                         : m_container->UnlockRect(app, cpu, m_level);
    }
    return D3DERR_INVALIDCALL;
}

// ---- Buffer --------------------------------------------------------------------------------------------------------

// Every buffer, for evictShadows. The guest copies of vertex / index buffers ("buffer" blocks, ~25 MB in the free
// roam, run 261) are what the game locks; the GPU reads its own copy. Static ones are written once at load, so under
// memory pressure their guest copy can go and come back at the next Lock: Carbon's city section reload (74 MB in one
// block, after the prologue) found the arena full of them (run 261: 80 MB free, largest range 62 MB). Lock, Unlock
// and the eviction hold the recursive mutex (Lock may allocate, and the allocation may reclaim).
namespace
{
struct Buffers
{
    pf::LwMutex                 mutex{"d3d9_buffers", true};
    std::unordered_set<Buffer*> all;
};
Buffers& buffers()
{
    static Buffers s_buffers;
    return s_buffers;
}
const uint64_t EvictAfterUs = 2000000;
const DWORD UsageDynamic = 0x200;   // D3DUSAGE_DYNAMIC
}

static Buffer::UnlockObserver s_unlockObserver = nullptr;

Buffer::Buffer(Device* device, Kind kind, UINT size, DWORD usage, DWORD pool, DWORD format)
    :   Object(kind)
    ,   m_device(device)
    ,   m_size(size)
    ,   m_usage(usage)
    ,   m_pool(pool)
    ,   m_format(format)
    ,   m_shadow(new MemMap(size ? size : 1, MemMap::Low, pf::perf::AllocBuffer))
    ,   m_storage(gpu().createBuffer(size))
{
    device->addRef();
    m_unlockUs = sceKernelGetProcessTimeWide();
    Buffers& b = buffers();
    pf::LwLockGuard guard(b.mutex);
    b.all.insert(this);
}

Buffer::Buffer(Device* device, Kind kind, UINT size, DWORD usage, DWORD pool, DWORD format, MemMap* shadow, Fresh)
    :   Object(kind)
    ,   m_device(device)
    ,   m_size(size)
    ,   m_usage(usage)
    ,   m_pool(pool)
    ,   m_format(format)
    ,   m_shadow(shadow)
    ,   m_storage(nullptr)
{
    m_fresh = true;
    m_deviceRef = false;
    m_locks = 1;        // evictShadows leaves the guest copy alone until storeFresh or endFresh
    m_unlockUs = sceKernelGetProcessTimeWide();
}

HRESULT Buffer::freshLock(UINT offset, UINT size, x86::reg32* data)
{
    if (!data || offset > m_size)
        return D3DERR_INVALIDCALL;
    if (!size || offset + size > m_size)
        size = m_size - offset;
    if (m_freshLocks++ == 0)
    {
        pf::perf::event(pf::perf::EventBufferLocks, 1);
        m_lockOffset = offset;
        m_lockSize = size;
        m_lockFlags = 0;
    }
    else
    {
        const UINT end = std::max(m_lockOffset + m_lockSize, offset + size);
        m_lockOffset = std::min(m_lockOffset, offset);
        m_lockSize = end - m_lockOffset;
    }
    *data = m_shadow->getBlockStart() + offset;
    return D3D_OK;
}

bool Buffer::freshUnlock(UINT& offset, UINT& size)
{
    if (--m_freshLocks)
        return false;
    m_fresh = false;
    if (s_unlockObserver)
        s_unlockObserver(guest(), m_shadow->getBlockStart() + m_lockOffset, m_lockSize);
    offset = m_lockOffset;
    size = m_lockSize;
    return true;
}

void Buffer::endFresh()
{
    pf::LwLockGuard guard(buffers().mutex);
    m_fresh = false;
    m_locks = 0;
    m_unlockUs = sceKernelGetProcessTimeWide();
}

void Buffer::finishFresh()
{
    render::BufferStorage* const storage = gpu().createBuffer(m_size);
    if (!storage)
        pf::logError("d3d9: out of memory for a queued %s buffer of %u bytes",
                     kind() == KindVertexBuffer ? "vertex" : "index", unsigned(m_size));
    m_device->addRef();
    m_deviceRef = true;
    Buffers& b = buffers();
    pf::LwLockGuard guard(b.mutex);
    m_storage = storage;
    b.all.insert(this);
    m_freshQueued.fetch_sub(1, std::memory_order_release);
}

void Buffer::storeFresh(UINT offset, UINT size)
{
    pf::LwLockGuard guard(buffers().mutex);
    if (!m_storage)
        m_storage = gpu().createBuffer(m_size);     // another try: draws skip a buffer without a GPU copy
    if (m_storage)
        store(offset, size, 0);
    m_locks = 0;
    m_unlockUs = sceKernelGetProcessTimeWide();
    m_freshQueued.fetch_sub(1, std::memory_order_release);
}

bool Buffer::evictShadows()
{
    Buffers& b = buffers();
    std::vector<MemMap*> freed;
    uint32_t bytes = 0;
    {
        pf::LwLockGuard guard(b.mutex);
        const uint64_t now = sceKernelGetProcessTimeWide();
        for (Buffer* buffer : b.all)
        {
            if (!buffer->m_shadow || buffer->m_locks || !buffer->m_storage || (buffer->m_usage & UsageDynamic)
                || now - buffer->m_unlockUs < EvictAfterUs)
                continue;
            bytes += buffer->m_shadow->getBlockSize();
            freed.push_back(buffer->m_shadow);
            buffer->m_shadow = nullptr;
        }
    }
    if (freed.empty())
        return false;
    pf::logInfo("d3d9: guest memory exhausted, guest copies of %u static buffers (%u KB) freed",
                unsigned(freed.size()), bytes / 1024);
    for (MemMap* shadow : freed)
        delete shadow;
    return true;
}

Buffer::~Buffer()
{
    {
        Buffers& b = buffers();
        pf::LwLockGuard guard(b.mutex);
        b.all.erase(this);
    }
    delete m_shadow;
    delete m_private;
    if (m_storage)
        gpu().release(m_storage);
    if (m_deviceRef)
        m_device->release();
}

HRESULT Buffer::GetDevice(WinApplication* app, x86::CPU& cpu, x86::reg32* device)
{
    RC_USE(app);
    RC_USE(cpu);
    m_device->addRef();
    *device = m_device->guest();
    return D3D_OK;
}

DWORD Buffer::SetPriority(WinApplication* app, x86::CPU& cpu, DWORD priority)
{
    RC_USE(app);
    RC_USE(cpu);
    RC_USE(priority);
    return 0;
}

DWORD Buffer::GetPriority(WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    RC_USE(cpu);
    return 0;
}

void Buffer::PreLoad(WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    RC_USE(cpu);
}

DWORD Buffer::GetType(WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    RC_USE(cpu);
    return kind() == KindVertexBuffer ? D3DRTYPE_VERTEXBUFFER : D3DRTYPE_INDEXBUFFER;
}

HRESULT Buffer::Lock(WinApplication* app, x86::CPU& cpu, UINT offset, UINT size, x86::reg32* data, DWORD flags)
{
    RC_USE(app);
    RC_USE(cpu);
    if (!m_storage || !data || offset > m_size)
        return D3DERR_INVALIDCALL;
    if (!size || offset + size > m_size)
        size = m_size - offset;
    if (m_private && bridge::onQueueThread())
    {
        static bool s_logged = false;
        if (!s_logged)
        {
            s_logged = true;
            pf::logInfo("d3d9: the queue thread locks a buffer the game thread locks privately (%u bytes, flags 0x%x)",
                        unsigned(m_size), unsigned(flags));
        }
    }
    {
        // Setting debug_lock_callers=on: each guest caller of Lock once, with its flags and range (thread, size).
        static pf::LazyBool s_lockLog_setting;
        if (s_lockLog_setting.get("debug_lock_callers", false) && bridge::g_deferOwnerFs)
        {
            static x86::reg32 s_seen[64] = {};
            static uint32_t s_calls = 0;
            ++s_calls;
            const x86::reg32 key = m_size ^ (flags << 8) ^ (m_usage << 20) ^ (bridge::onQueueThread() ? 0x80000000u : 0);
            for (x86::reg32& slot : s_seen)
            {
                if (slot == key)
                    break;
                if (!slot)
                {
                    slot = key;
                    pf::logInfo("lock: call %u caller 0x%08x buffer %u bytes usage 0x%x pool %u, lock %u+%u flags 0x%x%s",
                                unsigned(s_calls), unsigned(g_methodCaller), unsigned(m_size), unsigned(m_usage), unsigned(m_pool),
                                unsigned(offset), unsigned(size), unsigned(flags),
                                bridge::onQueueThread() ? " (queue thread)" : "");
                    break;
                }
            }
        }
    }
    pf::LwLockGuard guard(buffers().mutex);
    if (!m_shadow)
    {
        // Evicted (evictShadows): back from the GPU copy, which holds every byte written so far.
        m_shadow = new MemMap(m_size ? m_size : 1, MemMap::Low, pf::perf::AllocBuffer);
        memcpy(host(m_shadow->getBlockStart()), m_storage->data, std::min<UINT>(m_storage->size, m_size));
    }
    if (m_locks++ == 0)
    {
        pf::perf::event(pf::perf::EventBufferLocks, 1);
        m_lockOffset = offset;
        m_lockSize = size;
        m_lockFlags = flags;
    }
    else
    {
        // Nested locks: one range over all of them.
        const UINT end = std::max(m_lockOffset + m_lockSize, offset + size);
        m_lockOffset = std::min(m_lockOffset, offset);
        m_lockSize = end - m_lockOffset;
        m_lockFlags &= flags;
    }
    *data = m_shadow->getBlockStart() + offset;
    return D3D_OK;
}

x86::reg32 Buffer::shadowAddress() const
{
    return m_shadow ? m_shadow->getBlockStart() : 0;
}

// Setting debug_buffer_copies=on: every 10 s, the unlocks of busy buffers that copy the whole buffer into a fresh one,
// by buffer size, locked size and flags (the five with the most bytes).
static void unlockStats(UINT size, UINT lockSize, DWORD flags, DWORD usage)
{
    static pf::LazyBool s_on_setting;
    const bool s_on = s_on_setting.get("debug_buffer_copies", false);
    if (!s_on)
        return;
    // size 0: an in-place unlock (lockSize bytes copied into the current GPU copy), counted apart.
    static uint64_t s_inPlaceBytes = 0;
    static uint32_t s_inPlace = 0;
    if (!size)
    {
        s_inPlaceBytes += lockSize;
        ++s_inPlace;
        return;
    }
    struct Row { UINT size, lockSize; DWORD flags, usage; uint32_t count; uint64_t bytes; };
    static Row s_rows[64];
    static uint32_t s_used = 0;
    static uint64_t s_since = sceKernelGetProcessTimeWide();
    uint32_t k = 0;
    while (k < s_used && !(s_rows[k].size == size && s_rows[k].lockSize == lockSize && s_rows[k].flags == flags))
        ++k;
    if (k == s_used && s_used < 64)
        s_rows[s_used++] = Row{size, lockSize, flags, usage, 0, 0};
    if (k < s_used)
    {
        ++s_rows[k].count;
        s_rows[k].bytes += (flags & D3DLOCK_DISCARD) ? lockSize : size;
    }
    const uint64_t now = sceKernelGetProcessTimeWide();
    if (now - s_since < 10000000)
        return;
    s_since = now;
    std::sort(s_rows, s_rows + s_used, [](const Row& a, const Row& b) { return a.bytes > b.bytes; });
    uint64_t total = 0;
    for (uint32_t i = 0; i < s_used; ++i)
        total += s_rows[i].bytes;
    pf::logInfo("d3d9: in-place unlocks (10 s): %u, %llu KB", unsigned(s_inPlace), (unsigned long long)(s_inPlaceBytes / 1024));
    s_inPlace = 0;
    s_inPlaceBytes = 0;
    pf::logInfo("d3d9: busy-buffer copies (10 s): %llu KB; top: %u B lock %u flags 0x%x usage 0x%x x%u, %u B lock %u "
                "flags 0x%x usage 0x%x x%u, %u B lock %u flags 0x%x usage 0x%x x%u", (unsigned long long)(total / 1024),
                s_rows[0].size, s_rows[0].lockSize, unsigned(s_rows[0].flags), unsigned(s_rows[0].usage),
                unsigned(s_rows[0].count), s_rows[1].size, s_rows[1].lockSize, unsigned(s_rows[1].flags),
                unsigned(s_rows[1].usage), unsigned(s_rows[1].count), s_rows[2].size, s_rows[2].lockSize,
                unsigned(s_rows[2].flags), unsigned(s_rows[2].usage), unsigned(s_rows[2].count));
    s_used = 0;
}

void Buffer::setUnlockObserver(UnlockObserver observer)
{
    s_unlockObserver = observer;
}

static Buffer::UnlockExtent s_unlockExtent = nullptr;

void Buffer::setUnlockExtent(UnlockExtent extent)
{
    s_unlockExtent = extent;
}

// Set in a lock's flags when the UnlockExtent hook cut it to the bytes written: the rest of the discarded buffer is
// undefined, so its new GPU copy needs room for these bytes only (store). Whole copies filled the GPU buffer heap once the
// glow batch held 512 quads: 88 KB for each view's few dozen (career run cs29, 2026-12-28, over 900 failed allocations).
static const DWORD TrimmedLock = 0x80000000u;

static Buffer::CreateLength s_createLength = nullptr;

void Buffer::setCreateLength(CreateLength length)
{
    s_createLength = length;
}

UINT Buffer::createLength(const x86::CPU& cpu, UINT length)
{
    return s_createLength ? s_createLength(cpu, length) : length;
}

HRESULT Buffer::Unlock(WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    RC_USE(cpu);
    pf::LwLockGuard guard(buffers().mutex);
    if (m_locks == 0 || !m_shadow)
        return D3DERR_INVALIDCALL;
    if (--m_locks)
        return D3D_OK;
    m_unlockUs = sceKernelGetProcessTimeWide();
    if (s_unlockObserver && m_shadow)
        s_unlockObserver(guest(), m_shadow->getBlockStart() + m_lockOffset, m_lockSize);
    if (m_lockFlags & D3DLOCK_READONLY)
        return D3D_OK;
    const bool discard = (m_lockFlags & D3DLOCK_DISCARD) != 0;
    if (discard && s_unlockExtent && m_lockOffset == 0)
    {
        const uint32_t written = s_unlockExtent(cpu, guest(), m_shadow->getBlockStart(), m_lockSize);
        if (written <= m_lockSize)
        {
            m_lockSize = written;
            m_lockFlags |= TrimmedLock;
        }
    }
    store(m_lockOffset, m_lockSize, m_lockFlags);
    return D3D_OK;
}

void Buffer::store(UINT offset, UINT size, DWORD flags)
{
    const uint8_t* shadow = host(m_shadow->getBlockStart());
    const bool discard = (flags & D3DLOCK_DISCARD) != 0;
    if (!(flags & D3DLOCK_NOOVERWRITE) && gpu().busy(*m_storage))
    {
        unlockStats(m_size, size, flags, m_usage);
        // Frames in flight read the current copy: a new one with every byte the guest has written (with
        // D3DLOCK_DISCARD only the locked range: the rest of a discarded buffer is undefined).
        // A trimmed one is as large as its bytes (rounded up to 1 KB, for fewer hole sizes).
        const UINT room = discard && (flags & TrimmedLock) ? std::min((offset + size + 1024) & ~1023u, m_size) : m_size;
        render::BufferStorage* fresh = gpu().createBuffer(room);
        if (fresh)
        {
            if (discard)
                memcpy(static_cast<uint8_t*>(fresh->data) + offset, shadow + offset, size);
            else
                memcpy(fresh->data, shadow, m_size);
            gpu().release(m_storage);
            m_storage = fresh;
            return;
        }
    }
    if (offset + size > m_storage->size)
    {
        // The current copy was made for a shorter trimmed write.
        render::BufferStorage* whole = gpu().createBuffer(m_size);
        if (whole)
        {
            memcpy(whole->data, shadow, m_size);
            gpu().release(m_storage);
            m_storage = whole;
            return;
        }
        if (offset >= m_storage->size)
            return;
        size = m_storage->size - offset;
    }
    unlockStats(0, size, flags, m_usage);
    memcpy(static_cast<uint8_t*>(m_storage->data) + offset, shadow + offset, size);
    m_storage->writes.fetch_add(1, std::memory_order_release);
}

HRESULT Buffer::lockPrivate(UINT offset, UINT size, x86::reg32* data, DWORD flags)
{
    if (!m_storage || !data || offset > m_size)
        return D3DERR_INVALIDCALL;
    if (!size || offset + size > m_size)
        size = m_size - offset;
    if (!m_private)
        m_private = new MemMap(m_size ? m_size : 1, MemMap::Low, pf::perf::AllocBuffer);
    if (m_privateLocks++ == 0)
    {
        pf::perf::event(pf::perf::EventBufferLocks, 1);
        m_privateOffset = offset;
        m_privateSize = size;
        m_privateFlags = flags;
    }
    else
    {
        const UINT end = std::max(m_privateOffset + m_privateSize, offset + size);
        m_privateOffset = std::min(m_privateOffset, offset);
        m_privateSize = end - m_privateOffset;
        m_privateFlags &= flags;
    }
    *data = m_private->getBlockStart() + offset;
    return D3D_OK;
}

bool Buffer::unlockPrivate(const x86::CPU& cpu, UINT& offset, UINT& size, DWORD& flags, const uint8_t*& bytes,
                           HRESULT& result)
{
    result = D3D_OK;
    if (m_privateLocks == 0)
    {
        result = D3DERR_INVALIDCALL;
        return false;
    }
    if (--m_privateLocks)
        return false;
    if (s_unlockObserver)
        s_unlockObserver(guest(), m_private->getBlockStart() + m_privateOffset, m_privateSize);
    if (m_privateFlags & D3DLOCK_READONLY)
        return false;
    if ((m_privateFlags & D3DLOCK_DISCARD) && s_unlockExtent && m_privateOffset == 0)
    {
        const uint32_t written = s_unlockExtent(cpu, guest(), m_private->getBlockStart(), m_privateSize);
        if (written <= m_privateSize)
        {
            m_privateSize = written;
            m_privateFlags |= TrimmedLock;
        }
    }
    offset = m_privateOffset;
    size = m_privateSize;
    flags = m_privateFlags;
    bytes = host(m_private->getBlockStart()) + offset;
    return true;
}

void Buffer::upload(UINT offset, UINT size, DWORD flags, const void* bytes)
{
    pf::LwLockGuard guard(buffers().mutex);
    if (!m_shadow)
    {
        m_shadow = new MemMap(m_size ? m_size : 1, MemMap::Low, pf::perf::AllocBuffer);
        memcpy(host(m_shadow->getBlockStart()), m_storage->data, std::min<UINT>(m_storage->size, m_size));
    }
    memcpy(host(m_shadow->getBlockStart()) + offset, bytes, size);
    m_unlockUs = sceKernelGetProcessTimeWide();
    store(offset, size, flags);
}

HRESULT Buffer::GetVertexDesc(WinApplication* app, x86::CPU& cpu, D3DVERTEXBUFFER_DESC* desc)
{
    RC_USE(app);
    RC_USE(cpu);
    if (!desc)
        return D3DERR_INVALIDCALL;
    *desc = D3DVERTEXBUFFER_DESC{ 100 /* D3DFMT_VERTEXDATA */, D3DRTYPE_VERTEXBUFFER, m_usage, m_pool, m_size,
                                  m_format };
    return D3D_OK;
}

HRESULT Buffer::GetIndexDesc(WinApplication* app, x86::CPU& cpu, D3DINDEXBUFFER_DESC* desc)
{
    RC_USE(app);
    RC_USE(cpu);
    if (!desc)
        return D3DERR_INVALIDCALL;
    *desc = D3DINDEXBUFFER_DESC{ m_format, D3DRTYPE_INDEXBUFFER, m_usage, m_pool, m_size };
    return D3D_OK;
}

// ---- Vertex declaration --------------------------------------------------------------------------------------------

namespace
{

enum : BYTE
{
    D3DDECLUSAGE_POSITION = 0, D3DDECLUSAGE_BLENDWEIGHT = 1, D3DDECLUSAGE_BLENDINDICES = 2, D3DDECLUSAGE_NORMAL = 3,
    D3DDECLUSAGE_TEXCOORD = 5, D3DDECLUSAGE_POSITIONT = 9, D3DDECLUSAGE_COLOR = 10,
    D3DDECLTYPE_UNUSED = 17
};

void add(render::VertexLayout& layout, uint8_t usage, uint8_t type, uint16_t offset)
{
    if (layout.count < render::MaxVertexElements)
        layout.elements[layout.count++] = render::VertexElement{ usage, type, offset };
}

}

VertexDeclaration::VertexDeclaration(Device* device, const D3DVERTEXELEMENT9* elements, uint32_t count, DWORD fvf)
    :   Object(KindVertexDeclaration)
    ,   m_device(device)
    ,   m_elements(elements, elements + count)
    ,   m_fvf(fvf)
{
    memset(&m_layout, 0, sizeof(m_layout));
    if (fvf)
    {
        m_layout = fvfLayout(fvf, &m_texComponents);
        return;
    }
    // The first 40 declarations in the log: offset:type:usage.index per element.
    static uint32_t logged = 0;
    if (logged < 40)
    {
        ++logged;
        char line[512];
        int length = snprintf(line, sizeof(line), "d3d9: vertex declaration %u:", unsigned(logged));
        for (const D3DVERTEXELEMENT9& e : m_elements)
            if (length < int(sizeof(line)) - 24)
                length += snprintf(line + length, sizeof(line) - length, " s%u@%u:t%u:u%u.%u", unsigned(e.Stream),
                                   unsigned(e.Offset), unsigned(e.Type), unsigned(e.Usage), unsigned(e.UsageIndex));
        pf::logInfo("%s", line);
    }
    for (const D3DVERTEXELEMENT9& e : m_elements)
    {
        if (e.Stream != 0)
        {
            D3D_LOG_ONCE("d3d9: vertex elements of stream %u ignored", e.Stream);
            continue;
        }
        if (e.Type > render::TypeUByte4N)
        {
            pf::logError("d3d9: vertex element type %u not supported", e.Type);
            continue;
        }
        uint8_t usage;
        switch (e.Usage)
        {
        case D3DDECLUSAGE_POSITIONT:
            m_layout.positionT = true;
            usage = render::UsagePosition;
            break;
        case D3DDECLUSAGE_POSITION:     usage = render::UsagePosition; break;
        case D3DDECLUSAGE_NORMAL:       usage = render::UsageNormal; break;
        case 6:                         usage = render::UsageTangent; break;    // D3DDECLUSAGE_TANGENT
        case D3DDECLUSAGE_BLENDWEIGHT:  usage = render::UsageWeight; break;
        case D3DDECLUSAGE_BLENDINDICES: usage = render::UsageIndices; break;
        case D3DDECLUSAGE_COLOR:
            if (e.UsageIndex != 0)
                continue;
            usage = render::UsageColor;
            break;
        case D3DDECLUSAGE_TEXCOORD:
            if (e.UsageIndex > 8)
                continue;
            usage = e.UsageIndex <= 3 ? uint8_t(render::UsageTex0 + e.UsageIndex)
                                      : uint8_t(render::UsageTex4 + (e.UsageIndex - 4));
            if (e.UsageIndex == 0)
                m_texComponents = e.Type <= render::TypeFloat4 ? e.Type + 1u : 4u;
            break;
        default:
            D3D_LOG_ONCE("d3d9: vertex element usage %u ignored", e.Usage);
            continue;
        }
        add(m_layout, usage, e.Type, e.Offset);
    }
}

render::VertexLayout VertexDeclaration::fvfLayout(DWORD fvf, uint32_t* texComponents)
{
    render::VertexLayout layout;
    memset(&layout, 0, sizeof(layout));
    uint16_t offset = 0;
    switch (fvf & 0xE)
    {
    case 0x2:   // XYZ
        add(layout, render::UsagePosition, render::TypeFloat3, offset);
        offset += 12;
        break;
    case 0x4:   // XYZRHW
        add(layout, render::UsagePosition, render::TypeFloat4, offset);
        layout.positionT = true;
        offset += 16;
        break;
    default:
        if (fvf & 0xE)
            pf::logError("d3d9: FVF position 0x%x not supported", fvf & 0xE);
        break;
    }
    if (fvf & 0x10)     // NORMAL
    {
        add(layout, render::UsageNormal, render::TypeFloat3, offset);
        offset += 12;
    }
    if (fvf & 0x20)     // PSIZE
        offset += 4;
    if (fvf & 0x40)     // DIFFUSE
    {
        add(layout, render::UsageColor, render::TypeColor, offset);
        offset += 4;
    }
    if (fvf & 0x80)     // SPECULAR
        offset += 4;
    const uint32_t texCount = (fvf >> 8) & 0xF;
    *texComponents = 0;
    for (uint32_t i = 0; i < texCount; ++i)
    {
        static const uint8_t components[4] = { 2, 3, 4, 1 };
        const uint32_t n = components[(fvf >> (16 + 2 * i)) & 3];
        if (i < 4)
            add(layout, uint8_t(render::UsageTex0 + i), uint8_t(render::TypeFloat1 + n - 1), offset);
        if (i == 0)
            *texComponents = n;
        offset += uint16_t(4 * n);
    }
    layout.stride = offset;
    return layout;
}

uint8_t VertexDeclaration::layout(uint32_t stride)
{
    if (stride != m_stride || !m_stride)
    {
        render::VertexLayout layout = m_layout;
        layout.stride = uint16_t(stride);
        m_layoutId = render::registerLayout(layout);
        m_stride = stride;
    }
    return m_layoutId;
}

HRESULT VertexDeclaration::GetDevice(WinApplication* app, x86::CPU& cpu, x86::reg32* device)
{
    RC_USE(app);
    RC_USE(cpu);
    m_device->addRef();
    *device = m_device->guest();
    return D3D_OK;
}

HRESULT VertexDeclaration::GetDeclaration(WinApplication* app, x86::CPU& cpu, D3DVERTEXELEMENT9* elements,
                                          UINT* count)
{
    RC_USE(app);
    RC_USE(cpu);
    if (!count)
        return D3DERR_INVALIDCALL;
    const UINT n = UINT(m_elements.size()) + 1;
    if (elements)
    {
        memcpy(elements, m_elements.data(), m_elements.size() * sizeof(D3DVERTEXELEMENT9));
        elements[m_elements.size()] = D3DVERTEXELEMENT9{ 0xFF, 0, D3DDECLTYPE_UNUSED, 0, 0, 0 };
    }
    *count = n;
    return D3D_OK;
}

}}
