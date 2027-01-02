// Direct3D frames on SceGxm: GPU heaps, resources, frame slots and scene drawing (gxm_render.h).

#include "gxm_render.h"
#include "gpu_time.h"
#include <platform/config.h>
#include <platform/cores.h>
#include <platform/jobs.h>
#include <platform/log.h>
#include <platform/perf.h>

// Diagnostic (debug_slot_poll), defined in perf.cpp and declared here to keep perf.h (and with it every file of the
// game's code) out of the change: what the tracked threads do during one wait of the calling thread. stateBegin
// clears the counts, stateSample reads every tracked thread's state once, stateReport writes them per thread.
namespace pf { namespace perf
{
void stateBegin();
void stateSample();
int stateReport(char* text, int size);
}}
#include <platform/texture.h>
#include <platform/time.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <algorithm>
#include <cstdio>
#include <cstring>

#define NFSU_SHADERS(X) \
    X(ff_v) X(ff_screen_v) X(world_v) X(world_proj_v) X(worldheadlight_v) X(worldreflect_v) \
    X(worldheadlightreflect_v) X(worldbone_v) X(car_v) X(filter_v) X(clearz_v) \
    X(ff_color_f) X(ff_color_f_atest) X(ff_tex_f) X(ff_tex_f_atest) X(ff_proj_f) X(ff_proj_f_atest) \
    X(world_f) X(world_f_atest) X(world_proj_f) X(world_proj_f_atest) X(worldheadlight_f) X(worldheadlight_f_atest) \
    X(worldreflect_f) X(worldreflect_f_atest) X(worldheadlightreflect_f) X(worldheadlightreflect_f_atest) X(car_f) \
    X(car_f_atest) \
    X(filter1_f) X(filter1_f_atest) X(filter2_f) X(filter2_f_atest) X(filter3_f) X(filter3_f_atest) \
    X(filter4_f) X(filter4_f_atest) X(clear_f) \
    X(filter1_f_bfcolor) X(filter1_f_bfalpha) X(filter1_f_bfscale) X(filter2_f_bfcolor) X(filter2_f_bfalpha) \
    X(filter2_f_bfscale) X(filter3_f_bfcolor) X(filter3_f_bfalpha) X(filter3_f_bfscale) X(filter4_f_bfcolor) \
    X(filter4_f_bfalpha) X(filter4_f_bfscale) \
    X(cworld_v) X(cworld_f) X(cworld_f_atest) X(cscreen_v) X(cscreen_f) X(cscreen_f_atest) \
    X(ccar_v) X(ccar_f) X(ccar_f_atest) X(cmask_v) X(cmask_f) X(cmask_f_atest) \
    X(cparticle_v) X(cparticle_f) X(cparticle_f_atest) \
    X(csky_v) X(csky_f) X(csky_f_atest) X(cucap_v) \
    X(cworldhl_v) X(cworldhl_f) X(cworldhl_f_atest) \
    X(cpost_f) X(cpost_f_atest) X(cvt_f) X(cvt_f_atest) X(chlcomb_f) X(chlcomb_f_atest) X(cpip_f) X(cpip_f_atest) \
    X(cfe_v) X(cfe_f) X(cfe_f_atest) X(cworldrf_v) X(cworldrf_f) X(cworldrf_f_atest) \
    X(cvtlut_f) X(cvtlut_f_atest) X(csky2_v) X(csky2_f) X(csky2_f_atest)

extern "C" {
#define NFSU_DECLARE_SHADER(name) extern const unsigned char shader_##name[];
NFSU_SHADERS(NFSU_DECLARE_SHADER)
}

namespace pf { namespace gxm {

namespace
{

struct ShaderBinary
{
    const char*             name;
    const unsigned char*    data;
};

#define NFSU_SHADER_ENTRY(name) { #name, shader_##name },
const ShaderBinary s_binaries[] = { NFSU_SHADERS(NFSU_SHADER_ENTRY) };

const unsigned char* binary(const char* name)
{
    for (const ShaderBinary& b : s_binaries)
    {
        if (strcmp(b.name, name) == 0)
            return b.data;
    }
    return nullptr;
}

uint32_t alignUp(uint32_t value, uint32_t alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

// Hitch log: a pool or heap grew by bytes in us.
void growth(uint32_t bytes, uint32_t us)
{
    perf::event(perf::EventGpuGrowths, 1);
    perf::event(perf::EventGpuGrowthKb, bytes / 1024);
    perf::event(perf::EventGpuGrowthUs, us);
}

const uint32_t SlotVertexBytes = 4 * 1024 * 1024;
const uint32_t SlotDraws = 16384;
const uint32_t SlotConstants = 512 * 1024;      // floats
const uint32_t SlotScenes = 128;
const uint32_t SlotViewports = 512;
const uint32_t NotificationBase = 8;            // notification words 0..7 belong to the present path

SceGxmTextureFormat textureFormat(texture::Format format)
{
    switch (format)
    {
    case texture::FormatBC1: return SCE_GXM_TEXTURE_FORMAT_UBC1_ABGR;
    case texture::FormatBC2: return SCE_GXM_TEXTURE_FORMAT_UBC2_ABGR;
    case texture::FormatBC3: return SCE_GXM_TEXTURE_FORMAT_UBC3_ABGR;
    default:                 return SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ARGB;
    }
}

// One level of a swizzled texture from rows of pitch bytes.
void writeSwizzled(const Texture& t, uint32_t face, uint32_t level, const void* data, uint32_t pitch)
{
    const render::TextureDesc& d = t.desc;
    uint8_t* base = static_cast<uint8_t*>(t.data) + face * t.faceStride;
    texture::swizzleLevel(d.format, d.width, d.height, level, data, pitch,
                          base + texture::levelOffset(d.format, d.width, d.height, level));
}

// The smallest alpha of a written level of a 2D texture (render::TextureStorage::levelAlpha).
void noteAlpha(Texture& t, uint32_t level, const void* data, uint32_t pitch)
{
    const render::TextureDesc& d = t.desc;
    if (d.cube || d.target || level >= 16)
        return;
    t.levelAlpha[level].store(texture::minAlpha(d.format, d.width, d.height, level, data, pitch),
                              std::memory_order_relaxed);
}

void copyAlpha(Texture& to, const Texture& from)
{
    for (uint32_t level = 0; level < 16; ++level)
        to.levelAlpha[level].store(from.levelAlpha[level].load(std::memory_order_relaxed), std::memory_order_relaxed);
}

SceGxmBlendFactor blendFactor(uint8_t factor)
{
    switch (factor)
    {
    case 1:  return SCE_GXM_BLEND_FACTOR_ZERO;
    case 3:  return SCE_GXM_BLEND_FACTOR_SRC_COLOR;
    case 4:  return SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 5:  return SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
    case 6:  return SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 7:  return SCE_GXM_BLEND_FACTOR_DST_ALPHA;
    case 8:  return SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 9:  return SCE_GXM_BLEND_FACTOR_DST_COLOR;
    case 10: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 11: return SCE_GXM_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    default: return SCE_GXM_BLEND_FACTOR_ONE;       // ONE (the layer resolves BLENDFACTOR, INVBLENDFACTOR)
    }
}

// The alpha channel reads the alpha of a colour factor, as in Direct3D.
SceGxmBlendFactor alphaFactor(SceGxmBlendFactor factor)
{
    switch (factor)
    {
    case SCE_GXM_BLEND_FACTOR_SRC_COLOR:           return SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
    case SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case SCE_GXM_BLEND_FACTOR_DST_COLOR:           return SCE_GXM_BLEND_FACTOR_DST_ALPHA;
    case SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_COLOR: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case SCE_GXM_BLEND_FACTOR_SRC_ALPHA_SATURATE:  return SCE_GXM_BLEND_FACTOR_ONE;
    default:                                       return factor;
    }
}

// Program variant: 0 plain, 1 alpha test, 2.. blend factor outputs (FrameRenderer::Variants).
uint32_t variant(const render::DrawState& state)
{
    return state.factorOutput ? 1u + state.factorOutput : state.alphaTest ? 1u : 0u;
}

SceGxmAttributeFormat attributeFormat(uint8_t type, uint8_t* components)
{
    switch (type)
    {
    case render::TypeFloat1:  *components = 1; return SCE_GXM_ATTRIBUTE_FORMAT_F32;
    case render::TypeFloat2:  *components = 2; return SCE_GXM_ATTRIBUTE_FORMAT_F32;
    case render::TypeFloat3:  *components = 3; return SCE_GXM_ATTRIBUTE_FORMAT_F32;
    case render::TypeFloat4:  *components = 4; return SCE_GXM_ATTRIBUTE_FORMAT_F32;
    case render::TypeColor:
    case render::TypeUByte4N: *components = 4; return SCE_GXM_ATTRIBUTE_FORMAT_U8N;
    case render::TypeUByte4:  *components = 4; return SCE_GXM_ATTRIBUTE_FORMAT_U8;
    case render::TypeShort2:  *components = 2; return SCE_GXM_ATTRIBUTE_FORMAT_S16;
    case render::TypeShort4:  *components = 4; return SCE_GXM_ATTRIBUTE_FORMAT_S16;
    default:                  *components = 4; return SCE_GXM_ATTRIBUTE_FORMAT_F32;
    }
}

SceGxmPrimitiveType primitiveType(uint8_t primitive)
{
    return primitive == render::PrimitiveStrip ? SCE_GXM_PRIMITIVE_TRIANGLE_STRIP
         : primitive == render::PrimitiveFan ? SCE_GXM_PRIMITIVE_TRIANGLE_FAN : SCE_GXM_PRIMITIVE_TRIANGLES;
}

bool powerOfTwo(uint32_t v)
{
    return v && !(v & (v - 1));
}

// Default uniform buffer bytes of a program: its own size, and at least what the fields write.
uint32_t uniformBytes(const SceGxmProgram* program, const render::UniformField* fields,
                      const std::vector<const SceGxmProgramParameter*>& parameters)
{
    uint32_t bytes = sceGxmProgramGetDefaultUniformBufferSize(program);
    for (size_t i = 0; i < parameters.size(); ++i)
    {
        if (parameters[i])
            bytes = std::max<uint32_t>(bytes, (sceGxmProgramParameterGetResourceIndex(parameters[i]) + fields[i].count) * 4);
    }
    return alignUp(bytes, 16);
}

}

// ---- HostArena -----------------------------------------------------------------------------------------------------

HostArena::~HostArena()
{
    for (uint8_t* b : m_blocks)
        delete[] b;
}

void* HostArena::allocate(uint32_t size)
{
    size = alignUp(size, 16);
    if (m_block < m_blocks.size() && m_used + size > BlockSize)
    {
        ++m_block;
        m_used = 0;
    }
    if (m_block == m_blocks.size())
        m_blocks.push_back(new uint8_t[BlockSize]);
    void* p = m_blocks[m_block] + m_used;
    m_used += size;
    return p;
}

// ---- FramePool -----------------------------------------------------------------------------------------------------

FramePool::~FramePool()
{
    for (Chunk& c : m_chunks)
    {
        sceGxmUnmapMemory(c.base);
        sceKernelFreeMemBlock(c.uid);
    }
}

void FramePool::begin(uint32_t frameIndex, Finished finished, void* context)
{
    m_frame = frameIndex;
    m_finished = finished;
    m_context = context;
    if (m_current >= 0)
        m_chunks[m_current].lastUse = frameIndex;
}

int FramePool::freeChunk(uint32_t minimum)
{
    for (size_t i = 0; i < m_chunks.size(); ++i)
    {
        Chunk& c = m_chunks[i];
        if (int(i) != m_current && c.size >= minimum && (c.lastUse == 0 || m_finished(m_context, c.lastUse)))
        {
            c.used = 0;
            return int(i);
        }
    }
    const uint32_t size = alignUp(std::max(minimum, m_chunkSize), 4096);
    const bool timed = perf::hitch();
    const uint32_t start = timed ? perf::now() : 0;
    const uint32_t growStart = ticksUsLow();
    const SceUID uid = sceKernelAllocMemBlock(m_name, SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_NC_RW, size, nullptr);
    if (uid < 0)
        fatal("gxm: %s: out of memory for %u KB: 0x%08x", m_name, size / 1024, uid);
    void* base = nullptr;
    sceKernelGetMemBlockBase(uid, &base);
    if (sceGxmMapMemory(base, size, SCE_GXM_MEMORY_ATTRIB_READ) < 0)
        fatal("gxm: %s: sceGxmMapMemory failed", m_name);
    m_chunks.push_back(Chunk{ uid, static_cast<uint8_t*>(base), size, 0, 0 });
    logInfo("gxm: %s pool +%u KB (%.1f ms)", m_name, size / 1024, (ticksUsLow() - growStart) / 1000.0);
    if (timed)
        growth(size, perf::now() - start);
    return int(m_chunks.size() - 1);
}

void* FramePool::allocate(uint32_t size, uint32_t alignment)
{
    if (m_current >= 0)
    {
        Chunk& c = m_chunks[m_current];
        const uint32_t start = alignUp(c.used, alignment);
        if (start + size <= c.size)
        {
            c.used = start + size;
            c.lastUse = m_frame;
            return c.base + start;
        }
    }
    m_current = freeChunk(size + alignment);
    Chunk& c = m_chunks[m_current];
    c.used = size;
    c.lastUse = m_frame;
    return c.base;
}

void* FramePool::take(uint32_t minimum, uint32_t* size)
{
    m_current = freeChunk(minimum);
    Chunk& c = m_chunks[m_current];
    c.used = c.size;
    c.lastUse = m_frame;
    *size = c.size;
    return c.base;
}

// ---- GpuHeap -------------------------------------------------------------------------------------------------------

GpuHeap::GpuHeap(const char* name, SceKernelMemBlockType type, uint32_t chunkSize, uint32_t attributes)
    :   m_name(name), m_type(type), m_chunkSize(chunkSize), m_attributes(attributes)
{
}

GpuHeap::~GpuHeap()
{
    for (Chunk* c : m_chunks)
    {
        sceGxmUnmapMemory(c->base);
        sceKernelFreeMemBlock(c->uid);
        delete c;
    }
}

// One block of the type: the full size first, then halved down to the least that holds the request (UG2 Vita's
// heap does the same). A 16 MB chunk failed with several MB still free and crashed Carbon's career NIS load (issue #8).
static SceUID allocChunk(const char* name, SceKernelMemBlockType type, uint32_t* size, uint32_t minimum)
{
    const uint32_t granularity = type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW ? 256 * 1024
                               : type == SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW ? 1024 * 1024 : 4096;
    const uint32_t least = alignUp(std::max<uint32_t>(minimum, 1024 * 1024), granularity);
    uint32_t s = alignUp(*size, granularity);
    SceUID uid = sceKernelAllocMemBlock(name, type, s, nullptr);
    while (uid < 0 && s > least)
    {
        s = std::max(least, alignUp(s / 2, granularity));
        uid = sceKernelAllocMemBlock(name, type, s, nullptr);
    }
    if (uid >= 0)
        *size = s;
    return uid;
}

// Setting cdram_reserve_kb (default 0 = off): video memory the heaps leave free for the system. On Medium details
// the heaps take all of it in most races (free video memory 0 KB in 13 of 16 Quick Races, 2027-01-01) and the player
// saw the system's "an error occurred" message only in such races; unproven link, this is the test for it. With
// the reserve reached a chunk comes from main memory (at most 2 MB, never below its floor) as when video memory is
// full. False: no chunk may be taken; otherwise *size is cut to what may be taken.
static uint32_t videoMemoryReserve()
{
    static const uint32_t s_reserve = uint32_t(std::max(0, Config::getInt("cdram_reserve_kb", 0))) * 1024u;
    return s_reserve;
}

static bool videoMemoryLeft(uint32_t* size, uint32_t minimum)
{
    const uint32_t s_reserve = videoMemoryReserve();
    if (!s_reserve)
        return true;
    SceKernelFreeMemorySizeInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    const uint32_t free = sceKernelGetFreeMemorySize(&info) >= 0 && info.size_cdram > 0 ? uint32_t(info.size_cdram) : 0u;
    const uint32_t least = alignUp(std::max<uint32_t>(minimum, 1024u * 1024u), 256u * 1024u);
    if (free < s_reserve + least)
        return false;
    *size = std::max(least, std::min(*size, (free - s_reserve) & ~(256u * 1024u - 1u)));
    return true;
}

bool GpuHeap::addChunk(uint32_t minimum)
{
    const bool phycont = m_type == SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW;
    const uint32_t wanted = std::max(minimum, m_chunkSize);
    uint32_t size = wanted;
    const bool timed = perf::hitch();
    const uint32_t start = timed ? perf::now() : 0;
    SceUID uid = -1;
    if (phycont)
    {
        // The movie decoder library (sceVideodecInitLibrary, ~6 MB) needs phycont memory the buffers must not take:
        // after a race they had all of it (buffers 34 MB, phycont 0) and every in-race movie (boss defeat, canyon
        // intro) fell back to the software VP6 decoder at 41-55 ms a frame, slow with broken audio (run csoak3,
        // 2026-12-20). The buffers leave phycont_reserve_kb free and grow in video memory below it. 8 MB covered the
        // library alone: in a career with large skins the decoder's 10 MB of frame memory then found neither
        // phycont nor video memory (7 MB free) and three movies in a row played in software (user's log, 12-20).
        // 18432 KB = library 6144 + frames 10240 + stream 1024 + picture 1024: all a 1024x512 movie needs.
        static const uint32_t s_reserve = uint32_t(std::max(0, Config::getInt("phycont_reserve_kb", 18432))) * 1024u;
        SceKernelFreeMemorySizeInfo info;
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        const uint32_t freePhycont = sceKernelGetFreeMemorySize(&info) >= 0 && info.size_phycont > 0
                                   ? uint32_t(info.size_phycont) : 0u;
        const uint32_t least = alignUp(std::max<uint32_t>(minimum, 1024 * 1024), 1024 * 1024);
        if (freePhycont >= s_reserve + least)
        {
            size = std::min(size, (freePhycont - s_reserve) & ~(1024u * 1024u - 1u));
            uid = allocChunk(m_name, m_type, &size, minimum);
        }
        else if (!m_loggedReserve)
        {
            m_loggedReserve = true;
            logInfo("gxm: %s heap: phycont down to %u KB, the last %u KB stay for the movie decoder", m_name,
                    unsigned(freePhycont / 1024), unsigned(s_reserve / 1024));
        }
    }
    else if (m_type != SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW || videoMemoryLeft(&size, minimum))
        uid = allocChunk(m_name, m_type, &size, minimum);
    if (uid < 0 && phycont)
    {
        // The physically contiguous pool is small (26 MB free at startup): video memory next, main memory last.
        // Main memory first starved the render targets (run 267, career start: free user -2 MB, cdram 39 MB, then
        // sceGxmCreateRenderTarget out of memory).
        size = wanted;
        if (videoMemoryLeft(&size, minimum))
            uid = allocChunk(m_name, SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, &size, minimum);
        if (uid >= 0)
            logInfo("gxm: %s heap: phycont memory used up, chunk in video memory", m_name);
    }
    if (uid < 0 && (phycont || m_type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW))
    {
        // Video memory is shared with the buffer heap's overflow above: main memory as the last resort, in chunks of
        // at most 2 MB and never below a 6 MB floor, which render targets (driver memory from main memory, 0x805b0017
        // for a video-memory block), the shader patcher and host allocations need (idea from the valentinorzusa fork;
        // not reached in our runs so far: the heaps grew in video memory only, fx_high / fx_boss5).
        static constexpr uint32_t UserFloor = 6u * 1024u * 1024u;
        SceKernelFreeMemorySizeInfo info;
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        const uint32_t freeUser = sceKernelGetFreeMemorySize(&info) >= 0 && info.size_user > 0
                                ? uint32_t(info.size_user) : 0u;
        const uint32_t least = alignUp(std::max<uint32_t>(minimum, 64u * 1024u), 4096u);
        if (freeUser >= UserFloor + least)
        {
            size = std::min(std::max(minimum, std::min(wanted, 2u * 1024u * 1024u)), (freeUser - UserFloor) & ~4095u);
            uid = allocChunk(m_name, SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_NC_RW, &size, minimum);
            if (uid >= 0)
                logInfo("gxm: %s heap: video memory used up, +%u KB chunk in main memory (free user %u KB)", m_name,
                        unsigned(size / 1024), unsigned(freeUser / 1024));
        }
        else if (!m_loggedUserFloor)
        {
            m_loggedUserFloor = true;
            logInfo("gxm: %s heap: video memory used up, main memory at its %u KB floor (free user %u KB)", m_name,
                    unsigned(UserFloor / 1024), unsigned(freeUser / 1024));
        }
    }
    if (uid < 0 && (phycont || m_type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW))
    {
        // Everything else is full: the movie decoder's phycont reserve, in the smallest chunks. A vertex buffer that
        // fails ends the game (a race load on Medium details, run cs30 2026-12-28: 173 KB missing, 18 MB in the reserve);
        // a movie without the reserve plays from the software decoder. The chunk goes back once it is empty (trimEmpty).
        // Setting gpu_reserve_borrow (default on).
        static const bool s_borrow = Config::getBool("gpu_reserve_borrow", true);
        size = alignUp(std::max<uint32_t>(minimum, 1024u * 1024u), 1024u * 1024u);
        if (s_borrow)
            uid = allocChunk(m_name, SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, &size, minimum);
        if (uid >= 0)
            logInfo("gxm: %s heap: all other memory used up, +%u KB chunk from the movie decoder's reserve", m_name,
                    unsigned(size / 1024));
    }
    if (uid < 0)
        return false;
    void* base = nullptr;
    sceKernelGetMemBlockBase(uid, &base);
    if (sceGxmMapMemory(base, size, SceGxmMemoryAttribFlags(m_attributes)) < 0)
    {
        sceKernelFreeMemBlock(uid);
        return false;
    }
    Chunk* c = new Chunk{ uid, static_cast<uint8_t*>(base), size, {} };
    c->addHole(0, size);
    m_chunks.push_back(c);
    m_totalBytes += size;
    logInfo("gxm: %s heap +%u KB, %u of %u KB in use", m_name, size / 1024, m_usedBytes / 1024, m_totalBytes / 1024);
    if (timed)
        growth(size, perf::now() - start);
    return true;
}

// Watchdog thread: sizes only, read without the game thread's cooperation (approximate, never walked).
void GpuHeap::appendHostUse(std::string& line, const char* name) const
{
    char text[96];
    snprintf(text, sizeof(text), " %s_blocks %u %s_kb %u", name, unsigned(m_used.size()), name,
             unsigned(m_totalBytes / 1024));
    line += text;
}

uint32_t GpuHeap::largestHole() const
{
    uint32_t largest = 0;
    for (const Chunk* c : m_chunks)
        if (!c->bySize.empty())
            largest = std::max(largest, c->bySize.rbegin()->first);
    return largest;
}

uint32_t GpuHeap::holesFor(uint32_t size) const
{
    uint32_t n = 0;
    for (const Chunk* c : m_chunks)
        for (auto it = c->bySize.lower_bound(std::make_pair(size, 0u)); it != c->bySize.end(); ++it)
            n += it->first / size;
    return n;
}

// addChunk's order: phycont above the reserve, video memory, main memory above its 6 MB floor; then only the reserve.
bool GpuHeap::onlyReserveLeft()
{
    static const int s_reserve = std::max(0, Config::getInt("phycont_reserve_kb", 18432)) * 1024;
    const int megabyte = 1024 * 1024;
    SceKernelFreeMemorySizeInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    // With cdram_reserve_kb the heaps stop that much earlier in video memory: without it in this test no buffer went
    // into a texture heap hole any more and a boss movie lost its decoder again (user's session, 2027-01-01).
    return sceKernelGetFreeMemorySize(&info) >= 0 && info.size_phycont < s_reserve + megabyte
        && info.size_cdram < int(videoMemoryReserve()) + megabyte && info.size_user < 7 * megabyte;
}

void GpuHeap::failed(uint32_t size)
{
    // The first few, then every 64th: a run out of memory can fail every frame.
    if (++m_failures > 4 && m_failures % 64)
        return;
    SceKernelFreeMemorySizeInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    sceKernelGetFreeMemorySize(&info);
    logError("gxm: %s heap: no memory for %u KB (%u of %u KB in use, %u chunks, largest hole %u KB; free user %u KB, "
             "cdram %u KB, phycont %u KB; failure %u)", m_name, size / 1024, m_usedBytes / 1024, m_totalBytes / 1024,
             unsigned(m_chunks.size()), largestHole() / 1024, unsigned(info.size_user / 1024),
             unsigned(info.size_cdram / 1024), unsigned(info.size_phycont / 1024), m_failures);
}

void* GpuHeap::take(Chunk* c, std::map<uint32_t, uint32_t>::iterator hole, uint32_t start, uint32_t size)
{
    const uint32_t holeStart = hole->first, holeEnd = hole->first + hole->second;
    c->eraseHole(hole);
    if (start > holeStart)
        c->addHole(holeStart, start - holeStart);
    if (start + size < holeEnd)
        c->addHole(start + size, holeEnd - (start + size));
    void* p = c->base + start;
    m_used[p] = std::make_pair(c, size);
    m_usedBytes += size;
    return p;
}

// Best fit by hole size in the first chunk that has a big enough hole. Hole offsets are multiples of 16, so a hole of
// size + alignment - 16 bytes always fits. The first-fit walk over every hole (std::map order) cost up to ~1 ms per
// streaming frame with a fragmented heap (run 392); it stays as the fallback for holes that fit only by their
// alignment.
void* GpuHeap::allocate(uint32_t size, uint32_t alignment, bool grow)
{
    size = alignUp(size ? size : 1, 16);
    const uint32_t need = size + (alignment > 16 ? alignment - 16 : 0);
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        for (Chunk* c : m_chunks)
        {
            auto best = c->bySize.lower_bound(std::make_pair(need, 0u));
            if (best != c->bySize.end())
            {
                auto hole = c->holes.find(best->second);
                return take(c, hole, alignUp(hole->first, alignment), size);
            }
        }
        for (Chunk* c : m_chunks)
        {
            for (auto it = c->holes.begin(); it != c->holes.end(); ++it)
            {
                const uint32_t start = alignUp(it->first, alignment);
                if (start + size <= it->first + it->second)
                    return take(c, it, start, size);
            }
        }
        if (attempt == 0 && (!grow || !addChunk(size + alignment)))
            return nullptr;
    }
    return nullptr;
}

void GpuHeap::free(void* pointer)
{
    auto it = m_used.find(pointer);
    if (it == m_used.end())
        return;
    Chunk* c = it->second.first;
    uint32_t start = uint32_t(static_cast<uint8_t*>(pointer) - c->base);
    uint32_t size = it->second.second;
    m_used.erase(it);
    m_usedBytes -= size;
    auto next = c->holes.lower_bound(start);
    if (next != c->holes.end() && next->first == start + size)
    {
        size += next->second;
        next = c->eraseHole(next);
    }
    if (next != c->holes.begin())
    {
        auto previous = std::prev(next);
        if (previous->first + previous->second == start)
        {
            start = previous->first;
            size += previous->second;
            c->eraseHole(previous);
        }
    }
    c->addHole(start, size);
}

// An empty chunk goes back to the system (but the first one stays): the heaps grew in load peaks and kept that
// memory for good, and a later render target found no main memory left (run 266, career start: GXM out of memory
// after a fifth gxm_buffers chunk). Only after it stayed empty for KeepEmptyUs: given back at once, the next load
// grew the heap again within the same second (car select with the deferred-release drains: a 16 MB texture chunk
// and an 8 MB buffer chunk freed and mapped again every few seconds, run cselb_fix).
void GpuHeap::trimEmpty(uint64_t nowUs, bool all)
{
    for (size_t i = 1; i < m_chunks.size();)
    {
        Chunk* c = m_chunks[i];
        if (!c->empty())
            c->emptySince = 0;
        else if (all)
        {
            release(c);
            continue;
        }
        else if (c->emptySince == 0)
            c->emptySince = nowUs ? nowUs : 1;
        else if (nowUs - c->emptySince >= KeepEmptyUs)
        {
            release(c);
            continue;
        }
        ++i;
    }
}

void GpuHeap::release(Chunk* c)
{
    m_chunks.erase(std::find(m_chunks.begin(), m_chunks.end(), c));
    const int unmapped = sceGxmUnmapMemory(c->base);
    const int freed = sceKernelFreeMemBlock(c->uid);
    if (unmapped < 0 || freed < 0)
        logError("gxm: %s heap: chunk at %p (%u KB) not given back cleanly: unmap 0x%08X, free 0x%08X", m_name, c->base,
                 unsigned(c->size / 1024), unsigned(unmapped), unsigned(freed));
    m_totalBytes -= c->size;
    logInfo("gxm: %s heap -%u KB, %u of %u KB in use", m_name, c->size / 1024, m_usedBytes / 1024,
            m_totalBytes / 1024);
    delete c;
}

// ---- Initialisation ------------------------------------------------------------------------------------------------

bool FrameRenderer::init(SceGxmContext* context, SceGxmShaderPatcher* patcher, volatile unsigned int* notifications)
{
    m_context = context;
    m_patcher = patcher;
    m_main.context = context;
    m_uploadLock = new Mutex("gxm_uploads");
    m_uploadDone = new CondVar("gxm_uploads", *m_uploadLock);
    m_precomputed = Config::getBool("gxm_precomputed", true);
    logInfo("gxm: %s draws", m_precomputed ? "precomputed" : "immediate");
    m_cullSwap = Config::getBool("cull_swap", false);
    if (m_cullSwap)
        logInfo("gxm: cull winding swapped (cull_swap=on)");
    static const char* const DrawOrders[] = { "sorted", "game" };
    m_drawSort = Config::getChoice("alpha_draw_order", DrawOrders, 2, 0) == 0;
    logInfo("gxm: alpha-tested draws %s (alpha_draw_order=%s)", m_drawSort ? "after opaque draws" : "in game order",
            m_drawSort ? "sorted" : "game");
    static const char* const SkyOrders[] = { "late", "game" };
    m_skyLate = Config::getChoice("sky_draw_order", SkyOrders, 2, 0) == 0;
    logInfo("gxm: sky draws %s (sky_draw_order=%s)", m_skyLate ? "after the opaque world" : "in game order",
            m_skyLate ? "late" : "game");
    m_sortToggle = uint32_t(std::max(0, Config::getInt("debug_sort_toggle", 0)));
    // Default off: 0.0-0.85 ms of ~29 ms GPU time per frame in a race (run gt159), no fps change.
    m_copyAlias = Config::getBool("copy_alias", false);
    m_aliasToggle = uint32_t(std::max(0, Config::getInt("debug_copy_alias_toggle", 0)));
    if (m_copyAlias)
        logInfo("gxm: scene copies left out while only the passes after them read them (copy_alias=on)");
    // debug_gpu_squat_kb: takes that much video memory out of use, to test what happens when it runs out.
    const int squat = Config::getInt("debug_gpu_squat_kb", 0);
    if (squat > 0)
        logInfo("gxm: debug_gpu_squat_kb: %d KB of video memory taken: 0x%08X", squat,
                unsigned(sceKernelAllocMemBlock("squat", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
                                                alignUp(uint32_t(squat) * 1024u, 256u * 1024u), nullptr)));
    // debug_phycont_squat_kb: the same for physically contiguous memory (the movie decoder's).
    const int phycontSquat = Config::getInt("debug_phycont_squat_kb", 0);
    if (phycontSquat > 0)
        logInfo("gxm: debug_phycont_squat_kb: %d KB taken: 0x%08X", phycontSquat,
                unsigned(sceKernelAllocMemBlock("squat2", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW,
                                                alignUp(uint32_t(phycontSquat) * 1024u, 1024u * 1024u), nullptr)));
    m_textureHeap = new GpuHeap("gxm_textures", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 16 * 1024 * 1024,
                                SCE_GXM_MEMORY_ATTRIB_RW);
    // Phycont memory: nothing else uses that pool, and every MB the buffers leave in main memory goes to the guest
    // arena (memmap.cpp s_reserveMemory).
    m_bufferHeap = new GpuHeap("gxm_buffers", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, 8 * 1024 * 1024,
                               SCE_GXM_MEMORY_ATTRIB_READ);

    // Programs.
    auto registerProgram = [this](const char* name, SceGxmShaderPatcherId* id) -> const SceGxmProgram* {
        const unsigned char* data = binary(name);
        if (!data)
            fatal("shader %s is not linked", name);
        const SceGxmProgram* program = reinterpret_cast<const SceGxmProgram*>(data);
        if (sceGxmProgramCheck(program) < 0 || sceGxmShaderPatcherRegisterProgram(m_patcher, program, id) < 0)
            fatal("shader %s cannot be registered", name);
        return program;
    };
    for (int v = 0; v < render::VpCount; ++v)
    {
        const render::VertexProgramInfo& info = render::vertexProgram(render::VertexProgram(v));
        VertexProgram& p = m_vertexPrograms[v];
        p.program = registerProgram(info.name, &p.id);
        for (uint8_t i = 0; i < info.fieldCount; ++i)
            p.fields.push_back(sceGxmProgramFindParameterByName(p.program, info.fields[i].name));
        p.uniformBytes = uniformBytes(p.program, info.fields, p.fields);
    }
    for (int f = 0; f < render::FpCount; ++f)
    {
        const render::FragmentProgramInfo& info = render::fragmentProgram(render::FragmentProgram(f));
        for (int v = 0; v < Variants; ++v)
        {
            // Without the variant: the plain program (the layer never selects it).
            if ((v == 1 && f == render::FpClear) || (v >= 2 && !info.blendFactor))
            {
                m_fragmentPrograms[f][v] = m_fragmentPrograms[f][0];
                m_fragmentPrograms[f][v].owned = false;
                continue;
            }
            // world_f serves world and worldbone: register it once.
            if (f == render::FpWorldBone)
            {
                m_fragmentPrograms[f][v] = m_fragmentPrograms[render::FpWorld][v];
                m_fragmentPrograms[f][v].owned = false;
                continue;
            }
            char name[64];
            snprintf(name, sizeof(name), "%s%s", info.name,
                     v == 1 ? "_atest" : render::factorSuffix(render::FactorOutput(v >= 2 ? v - 1 : 0)));
            FragmentProgram& p = m_fragmentPrograms[f][v];
            p.owned = true;
            p.program = registerProgram(name, &p.id);
            for (uint8_t i = 0; i < info.fieldCount; ++i)
                p.fields.push_back(sceGxmProgramFindParameterByName(p.program, info.fields[i].name));
            p.uniformBytes = uniformBytes(p.program, info.fields, p.fields);
            for (uint8_t s = 0; s < info.samplers; ++s)
            {
                char sampler[8] = "uTex0";
                sampler[4] = char('0' + s);
                const SceGxmProgramParameter* parameter = sceGxmProgramFindParameterByName(p.program, sampler);
                p.units[s] = parameter ? sceGxmProgramParameterGetResourceIndex(parameter) : 0;
            }
        }
    }

    // 0..65535 for draws without indices.
    m_sequenceUid = sceKernelAllocMemBlock("gxm_sequence", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_NC_RW, 128 * 1024, nullptr);
    if (m_sequenceUid < 0)
        return false;
    void* sequence = nullptr;
    sceKernelGetMemBlockBase(m_sequenceUid, &sequence);
    sceGxmMapMemory(sequence, 128 * 1024, SCE_GXM_MEMORY_ATTRIB_READ);
    m_sequence = static_cast<uint16_t*>(sequence);
    for (uint32_t i = 0; i < 65536; ++i)
        m_sequence[i] = uint16_t(i);

    // Frame slots: host arrays, a GPU-read vertex arena each.
    m_arenaUid = sceKernelAllocMemBlock("gxm_frames", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_NC_RW,
                                        Slots * SlotVertexBytes, nullptr);
    if (m_arenaUid < 0)
        return false;
    void* arena = nullptr;
    sceKernelGetMemBlockBase(m_arenaUid, &arena);
    sceGxmMapMemory(arena, Slots * SlotVertexBytes, SCE_GXM_MEMORY_ATTRIB_READ);
    for (uint32_t i = 0; i < Slots; ++i)
    {
        Slot& s = m_slots[i];
        s.scenes.resize(SlotScenes);
        s.draws.resize(SlotDraws);
        s.viewports.resize(SlotViewports);
        s.constants.resize(SlotConstants);
        s.vertices = static_cast<uint8_t*>(arena) + i * SlotVertexBytes;
        s.done.address = notifications + NotificationBase + i;
        *s.done.address = 0;
        s.done.value = 0;
    }

    render::TextureDesc black = { texture::FormatARGB8888, 1, false, false, 8, 8 };
    m_black = static_cast<Texture*>(createTexture(black));
    if (!m_black)
        return false;
    memset(m_black->data, 0, m_black->bytes);
    for (uint32_t i = 0; i < 64; ++i)
        static_cast<uint8_t*>(m_black->data)[i * 4 + 3] = 0xff;
    render::TextureDesc blackCube = { texture::FormatARGB8888, 1, true, false, 8, 8 };
    m_blackCube = static_cast<Texture*>(createTexture(blackCube));
    if (!m_blackCube)
        return false;
    memset(m_blackCube->data, 0, m_blackCube->bytes);
    initLists();
    return true;
}

void FrameRenderer::shutdown()
{
    if (m_uploadLock)
    {
        LockGuard guard(*m_uploadLock);
        while (!m_uploading.empty())
            m_uploadDone->wait();
    }
    shutdownLists();
    for (auto& v : m_vertexCache)
        sceGxmShaderPatcherReleaseVertexProgram(m_patcher, v.second.program);
    for (auto& f : m_fragmentCache)
        sceGxmShaderPatcherReleaseFragmentProgram(m_patcher, f.second.program);
    for (auto& t : m_targets)
        sceGxmDestroyRenderTarget(t.second);
    for (VertexProgram& p : m_vertexPrograms)
        if (p.id)
            sceGxmShaderPatcherUnregisterProgram(m_patcher, p.id);
    for (int f = 0; f < render::FpCount; ++f)
        for (int v = 0; v < Variants; ++v)
            if (m_fragmentPrograms[f][v].owned && m_fragmentPrograms[f][v].id)
                sceGxmShaderPatcherUnregisterProgram(m_patcher, m_fragmentPrograms[f][v].id);
    delete m_textureHeap;
    delete m_bufferHeap;
    delete m_uploadDone;
    delete m_uploadLock;
    if (m_arenaUid >= 0)
        sceKernelFreeMemBlock(m_arenaUid);
    if (m_sequenceUid >= 0)
        sceKernelFreeMemBlock(m_sequenceUid);
}

// ---- Frames (game thread) ------------------------------------------------------------------------------------------

uint32_t FrameRenderer::completedFrame()
{
    for (Slot& s : m_slots)
    {
        if (s.inFlight && *s.done.address == s.done.value)
        {
            s.inFlight = false;
            m_completed = std::max(m_completed, s.frame.index);
        }
    }
    return m_completed;
}

render::Frame* FrameRenderer::beginFrame(uint32_t width, uint32_t height)
{
    const uint32_t index = m_lastIndex + 1;
    Slot& s = m_slots[index % Slots];
    if (s.inFlight)
    {
        const bool timed = perf::hitch();
        const uint32_t start = timed ? perf::now() : 0;
        // Every 10 s: how often the game thread found the slot's frame still on the GPU, and how long it waited.
        static uint32_t s_waits = 0, s_waitUs = 0, s_maxUs = 0, s_frames = 0, s_windowStart = 0;
        if (*s.done.address != s.done.value)
        {
            const uint32_t t0 = ticksUsLow();
            // debug_slot_poll=on (diagnostic): the wait as a 1 ms poll that reads the tracked threads' states every
            // 10 ms, and a line for waits of 100 ms and more: who ran, who was ready without a core, who waited for
            // what while the frame was late (run hitch4: the render thread's list recording took 130-200 ms with
            // 9-26 ms of CPU time).
            static const bool s_poll = Config::getBool("debug_slot_poll", false);
            if (s_poll)
            {
                perf::stateBegin();
                uint32_t next = t0;
                while (*s.done.address != s.done.value)
                {
                    const uint32_t now = ticksUsLow();
                    if (now - next < 0x80000000u)
                    {
                        perf::stateSample();
                        next = now + 10000;
                    }
                    sceKernelDelayThread(1000);
                }
                static uint32_t s_pollLogs = 0;
                if (ticksUsLow() - t0 >= 100000 && ++s_pollLogs <= 80)
                {
                    char text[1800];
                    perf::stateReport(text, sizeof(text));
                    logInfo("gxm: slot poll: frame %u waited %.1f ms; threads that ran 2 ms or were ready twice (samples "
                            "running/ready/waiting, last wait type:id)%s", unsigned(index), (ticksUsLow() - t0) / 1000.0, text);
                }
            }
            else
                sceGxmNotificationWait(&s.done);
            const uint32_t us = ticksUsLow() - t0;
            ++s_waits;
            s_waitUs += us;
            s_maxUs = std::max(s_maxUs, us);
            // One frame that the GPU took long for (run hitch2: single waits of 117 and 194 ms at a race start).
            static uint32_t s_longLogs = 0;
            if (us >= 100000 && ++s_longLogs <= 60)
                logInfo("gxm: frame %u waited %.1f ms for the GPU to finish frame %u", unsigned(index), us / 1000.0,
                        unsigned(s.frame.index));
        }
        ++s_frames;
        const uint32_t now = ticksUsLow();
        if (!s_windowStart)
            s_windowStart = now;
        else if (now - s_windowStart >= 10000000)
        {
            logInfo("gxm: frame slot waits %u of %u frames, %.1f ms total, max %.1f ms", unsigned(s_waits),
                    unsigned(s_frames), s_waitUs / 1000.0, s_maxUs / 1000.0);
            s_waits = s_waitUs = s_maxUs = s_frames = 0;
            s_windowStart = now;
        }
        if (timed)
            perf::event(perf::EventFenceWaitUs, perf::now() - start);
        s.inFlight = false;
        // A worker whose job was taken over may still read the slot's draws.
        waitRecorders();
        m_completed = std::max(m_completed, s.frame.index);
    }
    completedFrame();
    freePending();
    {
        const uint64_t nowUs = sceKernelGetProcessTimeWide();
        m_textureHeap->trimEmpty(nowUs);
        m_bufferHeap->trimEmpty(nowUs);
    }

    // Back buffers of another size than the display are drawn offscreen and scaled when shown.
    const bool direct = width == 960 && height == 544;
    if (!direct && (!s.offscreen || s.offscreen->desc.width != width || s.offscreen->desc.height != height))
    {
        if (s.offscreen)
            release(s.offscreen);
        render::TextureDesc desc = { texture::FormatARGB8888, 1, false, true, uint16_t(width), uint16_t(height) };
        s.offscreen = static_cast<Texture*>(createTexture(desc));
    }

    m_lastIndex = index;
    render::Frame& f = s.frame;
    f.index = index;
    f.width = uint16_t(width);
    f.height = uint16_t(height);
    f.scenes = s.scenes.data();
    f.sceneCount = 0;
    f.sceneCapacity = uint32_t(s.scenes.size());
    f.draws = s.draws.data();
    f.drawCount = 0;
    f.drawCapacity = uint32_t(s.draws.size());
    f.viewports = s.viewports.data();
    f.viewportCount = 0;
    f.viewportCapacity = uint32_t(s.viewports.size());
    f.constants = s.constants.data();
    f.constantCount = 0;
    f.constantCapacity = uint32_t(s.constants.size());
    f.vertices = static_cast<uint8_t*>(s.vertices);
    f.vertexBytes = 0;
    f.vertexCapacity = SlotVertexBytes;
    f.resolve = nullptr;
    f.commands = nullptr;
    f.commandCount = 0;
    f.uploads = false;
    return &f;
}

// Setting debug_cube_stats (diagnostic): every 300 frames, the mean rgb of each face of the last cube render target
// (the car environment map), read from its memory.
static Texture* s_cubeTarget = nullptr;

static void logCubeStats(uint32_t frame)
{
    static pf::LazyBool stats_setting;
    if (!s_cubeTarget || frame % 300 != 0 || !stats_setting.get("debug_cube_stats", false))
        return;
    const uint32_t n = s_cubeTarget->desc.width * s_cubeTarget->desc.height;
    char line[256];
    int at = snprintf(line, sizeof(line), "cube stats frame %u:", unsigned(frame));
    for (uint32_t face = 0; face < 6; ++face)
    {
        const uint8_t* p = static_cast<const uint8_t*>(s_cubeTarget->data) + face * s_cubeTarget->faceStride;
        uint64_t sum[3] = {};
        uint32_t count = 0;
        for (uint32_t i = 0; i < n; i += 61, ++count)
            for (uint32_t c = 0; c < 3; ++c)
                sum[c] += p[i * 4 + c];
        at += snprintf(line + at, sizeof(line) - at, " f%u %u/%u/%u", unsigned(face), unsigned(sum[2] / count),
                       unsigned(sum[1] / count), unsigned(sum[0] / count));
    }
    pf::logInfo("%s", line);
}

void FrameRenderer::submitted(render::Frame* frame, uint32_t vblanks)
{
    logCubeStats(frame->index);
    Slot& s = m_slots[frame->index % Slots];
    s.vblanks = vblanks;
    s.done.value = frame->index;
    s.inFlight = true;
    m_lastSubmitted.store(frame->index, std::memory_order_release);
    if (s.offscreen)
        s.offscreen->lastUse = frame->index;
}

void FrameRenderer::freePending()
{
    size_t kept = 0;
    for (size_t i = 0; i < m_pending.size(); ++i)
    {
        // A texture is freed once no queued upload touches it either.
        if (m_pending[i].after <= m_completed
            && (m_pending[i].kind != 0 || uploadDone(static_cast<Texture*>(m_pending[i].object)->lastTicket)))
            destroy(m_pending[i].kind, m_pending[i].object);
        else
            m_pending[kept++] = m_pending[i];
    }
    m_pending.resize(kept);
}

void FrameRenderer::destroy(int kind, void* object)
{
    if (kind == 0)
    {
        Texture* t = static_cast<Texture*>(object);
        m_textureHeap->free(t->data);
        delete t;
    }
    else if (kind == 1)
    {
        Depth* d = static_cast<Depth*>(object);
        m_textureHeap->free(d->data);
        m_textureHeap->free(d->stencil);
        delete d;
    }
    else
    {
        Buffer* b = static_cast<Buffer*>(object);
        m_bufferHeap->free(b->data);
        m_textureHeap->free(b->data);          // allocateFrom's last resort; does nothing for another heap's memory
        delete b;
    }
}

void FrameRenderer::release(render::TextureStorage* texture)
{
    if (texture == s_cubeTarget)
        s_cubeTarget = nullptr;
    if (texture)
    {
        // aliasCopies (render thread) drops its entries for it; more than the ring holds: all entries go.
        while (m_releasedLock.test_and_set(std::memory_order_acquire))
        {
        }
        if (m_releasedCount < 8)
            m_releasedTextures[m_releasedCount] = texture;
        ++m_releasedCount;
        m_releasedLock.clear(std::memory_order_release);
        m_pending.push_back(Pending{ 0, texture, m_lastIndex + 1 });
    }
}

void FrameRenderer::release(render::DepthStorage* depth)
{
    if (depth)
        m_pending.push_back(Pending{ 1, depth, m_lastIndex + 1 });
}

void FrameRenderer::release(render::BufferStorage* buffer)
{
    if (buffer)
        m_pending.push_back(Pending{ 2, buffer, m_lastIndex + 1 });
}

// ---- Resources (game thread) ---------------------------------------------------------------------------------------

uint32_t FrameRenderer::texturesFit(uint32_t bytes) const
{
    const uint32_t need = bytes + 256;
    SceKernelFreeMemorySizeInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if (sceKernelGetFreeMemorySize(&info) < 0)
        return m_textureHeap->holesFor(need);
    // addChunk's order and granularity: video memory, main memory above its 6 MB floor, phycont.
    const uint32_t cdram = info.size_cdram > 0 ? uint32_t(info.size_cdram) : 0u;
    const uint32_t user = info.size_user > 6 * 1024 * 1024 ? uint32_t(info.size_user) - 6u * 1024u * 1024u : 0u;
    const uint32_t phycont = info.size_phycont > 0 ? uint32_t(info.size_phycont) : 0u;
    return m_textureHeap->holesFor(need) + cdram / alignUp(need, 256u * 1024u) + user / alignUp(need, 4096u)
         + phycont / alignUp(need, 1024u * 1024u);
}

// Textures the game released wait in m_pending until the frame after their release is finished, so a load that
// releases one world and creates the next can run the heap dry with megabytes about to be freed. Before failing:
// free what is finished, then wait (at most 200 ms) for the submitted frames the rest waits for. The frame being
// recorded cannot finish meanwhile.
void* FrameRenderer::allocateTexture(uint32_t bytes, uint32_t alignment)
{
    return allocateFrom(m_textureHeap, bytes, alignment);
}

// A hole first; then the released resources the GPU is done with, before the heap grows (a new chunk is never given
// back, so growing while finished releases wait for the next frame's freePending only raised the high-water mark;
// idea from the valentinorzusa fork); then growth; then waiting for the GPU.
void* FrameRenderer::allocateFrom(GpuHeap* heap, uint32_t bytes, uint32_t alignment)
{
    void* p = heap->allocate(bytes, alignment, false);
    if (p)
        return p;
    if (!m_pending.empty())
    {
        completedFrame();
        freePending();
        p = heap->allocate(bytes, alignment, false);
        if (p)
        {
            static uint32_t s_reused = 0;
            if (++s_reused <= 4 || s_reused % 256 == 0)
                logInfo("gxm: %u KB placed in released memory instead of growing (%u times)", bytes / 1024,
                        unsigned(s_reused));
            return p;
        }
    }
    // Before a buffer borrows from the movie decoder's reserve: a hole in the texture heap. Three 1 MB chunks of buffers
    // were what the boss movie's decoder lacked, with 6 MB of holes there (user's session, 2026-12-30).
    if (heap == m_bufferHeap && GpuHeap::onlyReserveLeft() && (p = m_textureHeap->allocate(bytes, alignment, false)))
    {
        static uint32_t s_spared = 0;
        if (++s_spared <= 4 || s_spared % 256 == 0)
            logInfo("gxm: %u KB of buffers placed in the texture heap instead of the movie decoder's reserve (%u times)",
                    bytes / 1024, unsigned(s_spared));
        return p;
    }
    p = heap->allocate(bytes, alignment);
    if (p)
        return p;
    if (!m_pending.empty())
    {
        completedFrame();
        freePending();
        p = heap->allocate(bytes, alignment);
        if (!p && waitForPending())
        {
            freePending();
            p = heap->allocate(bytes, alignment);
        }
        if (p)
        {
            static uint32_t s_rescued = 0;
            if (++s_rescued <= 4 || s_rescued % 64 == 0)
                logInfo("gxm: %u KB placed after freeing released resources (%u times)", bytes / 1024,
                        unsigned(s_rescued));
            return p;
        }
    }
    // Empty chunks kept for reuse (trimEmpty) go back at once, so the heap can grow into their memory.
    m_textureHeap->trimEmpty(0, true);
    m_bufferHeap->trimEmpty(0, true);
    p = heap->allocate(bytes, alignment);
    if (p)
        return p;
    // A vertex or index buffer that fails ends the game (call to address 0), a texture that fails is only missing: the
    // buffer takes a hole in the texture heap (run mv2, 2026-12-28: 4 KB missing, 8 MB of holes there). destroy()
    // gives it back to the heap that holds it.
    if (heap == m_bufferHeap && (p = m_textureHeap->allocate(bytes, alignment, false)))
    {
        static uint32_t s_lent = 0;
        if (++s_lent <= 4 || s_lent % 256 == 0)
            logInfo("gxm: buffer memory used up, %u KB placed in the texture heap (%u times)", bytes / 1024,
                    unsigned(s_lent));
        return p;
    }
    heap->failed(bytes);
    return nullptr;
}

void FrameRenderer::appendHostUse(std::string& line) const
{
    char text[128];
    snprintf(text, sizeof(text), " vertex_programs %u fragment_programs %u targets %u pending %u",
             unsigned(m_vertexCache.size()), unsigned(m_fragmentCache.size()), unsigned(m_targets.size()),
             unsigned(m_pending.size()));
    line += text;
    SceKernelFreeMemorySizeInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if (sceKernelGetFreeMemorySize(&info) >= 0)
    {
        snprintf(text, sizeof(text), " free_user_kb %d free_cdram_kb %d free_phycont_kb %d", info.size_user / 1024,
                 info.size_cdram / 1024, info.size_phycont / 1024);
        line += text;
    }
    m_textureHeap->appendHostUse(line, "tex");
    m_bufferHeap->appendHostUse(line, "buf");
}

bool FrameRenderer::waitForPending()
{
    const uint32_t submitted = m_lastSubmitted.load(std::memory_order_acquire);
    uint32_t frame = 0;
    for (const Pending& p : m_pending)
        if (p.after > m_completed && p.after <= submitted)
            frame = std::max(frame, p.after);
    if (!frame)
        return false;
    // Polled: the caller may hold the execution lock.
    for (int i = 0; i < 200 && completedFrame() < frame; ++i)
        sceKernelDelayThread(1000);
    return completedFrame() >= frame;
}

render::TextureStorage* FrameRenderer::createTexture(const render::TextureDesc& desc)
{
    Texture* t = new Texture();
    t->desc = desc;
    const SceGxmTextureFormat format = textureFormat(desc.format);
    if (desc.target && !desc.cube)
    {
        // Linear: rendered to as a colour surface, rows of 8-pixel multiples.
        const uint32_t strideInPixels = alignUp(desc.width, 8);
        t->stride = strideInPixels * 4;
        t->bytes = t->stride * desc.height;
        t->faceStride = t->bytes;
        t->data = allocateTexture(t->bytes, 256);
        if (!t->data)
        {
            delete t;
            return nullptr;
        }
        memset(t->data, 0, t->bytes);
        sceGxmTextureInitLinear(&t->texture, t->data, format, desc.width, desc.height, 1);
        sceGxmColorSurfaceInit(&t->surfaces[0], SCE_GXM_COLOR_FORMAT_A8R8G8B8, SCE_GXM_COLOR_SURFACE_LINEAR,
                               SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, desc.width,
                               desc.height, strideInPixels, t->data);
        return t;
    }
    if (desc.linear && !desc.cube && desc.levels == 1 && !texture::isBlock(desc.format))
    {
        // Streamed: linear rows (8-pixel multiples) the CPU rewrites with a row copy instead of a swizzle.
        t->stride = alignUp(desc.width, 8) * texture::unitBytes(desc.format);
        t->bytes = t->stride * desc.height;
        t->faceStride = t->bytes;
        t->data = allocateTexture(t->bytes, 256);
        if (!t->data)
        {
            delete t;
            return nullptr;
        }
        sceGxmTextureInitLinear(&t->texture, t->data, format, desc.width, desc.height, 1);
        return t;
    }
    t->stride = 0;
    t->faceStride = texture::faceStride(desc.format, desc.width, desc.height, desc.levels);
    t->bytes = texture::totalBytes(desc.format, desc.width, desc.height, desc.levels, desc.cube);
    t->data = allocateTexture(t->bytes, 256);
    if (!t->data)
    {
        delete t;
        return nullptr;
    }
    // Cube mip count 0: one level per face; any other count: faces with mips down to 1x1.
    if (desc.cube)
        sceGxmTextureInitCube(&t->texture, t->data, format, desc.width, desc.height, desc.levels > 1 ? desc.levels : 0);
    else
        sceGxmTextureInitSwizzled(&t->texture, t->data, format, desc.width, desc.height, desc.levels);
    // LOD bias 0, the Direct3D default: the field holds bias * 8 + 31.
    sceGxmTextureSetLodBias(&t->texture, 31);
    if (desc.target)
    {
        // Cube target: each face a swizzled colour surface, black until the game draws it.
        s_cubeTarget = t;
        memset(t->data, 0, t->bytes);
        for (uint32_t face = 0; face < 6; ++face)
            sceGxmColorSurfaceInit(&t->surfaces[face], SCE_GXM_COLOR_FORMAT_A8R8G8B8, SCE_GXM_COLOR_SURFACE_SWIZZLED,
                                   SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, desc.width,
                                   desc.height, desc.width, static_cast<uint8_t*>(t->data) + face * t->faceStride);
    }
    return t;
}

void FrameRenderer::writeTexture(render::TextureStorage* storage, uint32_t face, uint32_t level, const void* data,
                                 uint32_t pitch)
{
    Texture* t = static_cast<Texture*>(storage);
    const render::TextureDesc& d = t->desc;
    if (level >= d.levels || face >= (d.cube ? 6u : 1u))
        return;
    settle(t);
    if (perf::timed())
    {
        perf::upload(perf::UploadLevels, 1);
        perf::upload(perf::UploadBytes, texture::levelBytes(d.format, d.width, d.height, level));
    }
    uint8_t* base = static_cast<uint8_t*>(t->data) + face * t->faceStride;
    if (t->stride)
    {
        // Streamed (movie frames, rewritten every frame): no alpha scan of the whole level; 0 = not known, which
        // keeps the alpha test (render::minAlpha). The scan of a 1024x512 movie frame cost the main thread ~3 ms.
        if (!d.target && level < 16)
            t->levelAlpha[level].store(0, std::memory_order_relaxed);
        const uint32_t rowBytes = d.width * texture::unitBytes(d.format);
        if (pitch == t->stride)
            memcpy(base, data, size_t(rowBytes) + size_t(t->stride) * (d.height - 1));
        else
            for (uint32_t y = 0; y < d.height; ++y)
                memcpy(base + y * t->stride, static_cast<const uint8_t*>(data) + y * pitch, rowBytes);
        return;
    }
    noteAlpha(*t, level, data, pitch);
    writeSwizzled(*t, face, level, data, pitch);
}

void FrameRenderer::readTexture(const render::TextureStorage* storage, uint32_t face, uint32_t level, void* data,
                                uint32_t pitch)
{
    const Texture* t = static_cast<const Texture*>(storage);
    const render::TextureDesc& d = t->desc;
    if (level >= d.levels || face >= (d.cube ? 6u : 1u))
        return;
    settle(t);
    const uint8_t* base = static_cast<const uint8_t*>(t->data) + face * t->faceStride;
    if (t->stride)
    {
        const uint32_t rowBytes = d.width * texture::unitBytes(d.format);
        for (uint32_t y = 0; y < d.height; ++y)
            memcpy(static_cast<uint8_t*>(data) + y * pitch, base + y * t->stride, rowBytes);
        return;
    }
    texture::unswizzleLevel(d.format, d.width, d.height, level,
                            base + texture::levelOffset(d.format, d.width, d.height, level), data, pitch);
}

void FrameRenderer::copyTexture(render::TextureStorage* to, const render::TextureStorage* from)
{
    Texture* dst = static_cast<Texture*>(to);
    const Texture* src = static_cast<const Texture*>(from);
    settle(dst);
    settle(src);
    if (dst->bytes == src->bytes)
    {
        memcpy(dst->data, src->data, dst->bytes);
        copyAlpha(*dst, *src);
    }
}

uint32_t FrameRenderer::writeTextureAsync(render::TextureStorage* storage, uint32_t face, uint32_t level,
                                          const void* data, uint32_t pitch)
{
    Texture* t = static_cast<Texture*>(storage);
    const render::TextureDesc& d = t->desc;
    if (level >= d.levels || face >= (d.cube ? 6u : 1u))
        return 0;
    if (t->stride)
    {
        writeTexture(storage, face, level, data, pitch);
        return 0;
    }
    if (perf::timed())
    {
        perf::upload(perf::UploadLevels, 1);
        perf::upload(perf::UploadBytes, texture::levelBytes(d.format, d.width, d.height, level));
    }
    t->uploads.fetch_add(1, std::memory_order_relaxed);
    const uint32_t ticket = queueUpload(new Upload{ this, 0, t->lastTicket, t, nullptr, face, level, pitch, data });
    t->lastTicket = ticket;
    return ticket;
}

uint32_t FrameRenderer::copyTextureAsync(render::TextureStorage* to, const render::TextureStorage* from)
{
    Texture* dst = static_cast<Texture*>(to);
    Texture* src = const_cast<Texture*>(static_cast<const Texture*>(from));
    if (dst->bytes != src->bytes)
        return 0;
    dst->uploads.fetch_add(1, std::memory_order_relaxed);
    const uint32_t ticket = queueUpload(new Upload{ this, 0, std::max(dst->lastTicket, src->lastTicket), dst, src,
                                                    0, 0, 0, nullptr });
    dst->lastTicket = ticket;
    src->lastTicket = ticket;
    return ticket;
}

uint32_t FrameRenderer::queueUpload(Upload* upload)
{
    const uint32_t ticket = m_nextTicket++;
    upload->ticket = ticket;
    {
        LockGuard guard(*m_uploadLock);
        m_uploading.push_back(ticket);
        m_firstUploading.store(m_uploading.front(), std::memory_order_relaxed);
    }
    if (perf::timed())
        perf::upload(perf::UploadAsync, 1);
    jobs::post(&runUpload, upload);
    return ticket;
}

void FrameRenderer::runUpload(void* argument)
{
    Upload* u = static_cast<Upload*>(argument);
    FrameRenderer* self = u->owner;
    self->waitUpload(u->after, true);
    const bool timed = perf::timed();
    const uint32_t start = timed ? perf::now() : 0;
    if (u->from)
    {
        memcpy(u->to->data, u->from->data, u->to->bytes);
        copyAlpha(*u->to, *u->from);
    }
    else
    {
        writeSwizzled(*u->to, u->face, u->level, u->data, u->pitch);
        noteAlpha(*u->to, u->level, u->data, u->pitch);
    }
    __asm__ volatile("dsb" : : : "memory");
    if (timed)
        perf::upload(perf::UploadWorkerUs, perf::now() - start);
    {
        LockGuard guard(*self->m_uploadLock);
        const auto it = std::lower_bound(self->m_uploading.begin(), self->m_uploading.end(), u->ticket);
        if (it != self->m_uploading.end() && *it == u->ticket)
            self->m_uploading.erase(it);
        self->m_firstUploading.store(self->m_uploading.empty() ? 0xffffffffu : self->m_uploading.front(),
                                     std::memory_order_release);
        u->to->uploads.fetch_sub(1, std::memory_order_release);
        self->m_uploadDone->broadcast();
    }
    delete u;
}

bool FrameRenderer::uploadDone(uint32_t ticket)
{
    if (ticket < m_firstUploading.load(std::memory_order_acquire))
        return true;
    LockGuard guard(*m_uploadLock);
    return !std::binary_search(m_uploading.begin(), m_uploading.end(), ticket);
}

// worker: a write that waits for the one before it on the same texture (no raise: nobody waits for it yet).
void FrameRenderer::waitUpload(uint32_t ticket, bool worker)
{
    if (!ticket)
        return;
    const bool raise = m_uploadBoost && !worker;
    const uint32_t t0 = ticksUsLow();
    // Without the lock (uploadDone may take it): the raise comes before it, as in waitWrites.
    if (ticket < m_firstUploading.load(std::memory_order_acquire))
        return;
    if (raise)
        jobs::raise(true, m_raisePriority);
    bool waited = false;
    {
        LockGuard guard(*m_uploadLock);
        while (std::binary_search(m_uploading.begin(), m_uploading.end(), ticket))
        {
            waited = true;
            m_uploadDone->wait();
        }
    }
    if (raise)
        jobs::raise(false, 0);
    if (!worker && waited)
        noteWriteWait(ticksUsLow() - t0, raise);
}

void FrameRenderer::noteWriteWait(uint32_t us, bool raised)
{
    static std::atomic<uint32_t> s_longLogs{0};
    if (us >= 50000 && s_longLogs.fetch_add(1, std::memory_order_relaxed) < 40)
        logInfo("gxm: a thread waited %.1f ms for the writes of a texture (the job workers %s)", us / 1000.0,
                raised ? "raised to its priority" : "not raised");
    // Every 10 s with a wait: how many, how long, how often the workers were raised.
    static LwMutex s_lock("gxm_write_waits");
    static uint32_t s_waits = 0, s_raises = 0, s_us = 0, s_maxUs = 0, s_since = 0;
    LwLockGuard guard(s_lock);
    ++s_waits;
    s_raises += raised;
    s_us += us;
    s_maxUs = std::max(s_maxUs, us);
    const uint32_t now = ticksUsLow();
    if (!s_since)
        s_since = now;
    if (now - s_since < 10000000u)
        return;
    logInfo("gxm: texture writes: threads waited for them %u times in 10 s or more, %.1f ms in all, longest %.1f ms; "
            "job workers raised %u times (upload_boost %s)", unsigned(s_waits), s_us / 1000.0, s_maxUs / 1000.0,
            unsigned(s_raises), m_uploadBoost ? "on" : "off");
    s_waits = s_raises = s_us = s_maxUs = 0;
    s_since = now;
}

void FrameRenderer::waitWrites(const render::TextureStorage* texture)
{
    if (!texture->uploads.load(std::memory_order_acquire))
        return;
    // Runs hitch7-9: once per run a present waited 280-475 ms here at a race start. The writes are posted tasks of the
    // job workers, which run them at priority 81, below every other thread of cores 2 and 3 (the sound thread at 72
    // keeps core 2 for 100-240 ms). While a thread waits here the workers run at the render thread's priority, as
    // the list workers do (raiseWorkers); jobs::raise holds it through the worker's own priority changes.
    // Raised before the lock is taken: a worker that loses its core while it holds m_uploadLock kept this thread
    // waiting at the lock itself, unraised and in no log line (timeline tl1, 2026-12-28: 251 ms, all cores idle).
    const uint32_t t0 = ticksUsLow();
    if (m_uploadBoost)
        jobs::raise(true, m_raisePriority);
    uint32_t lockUs;
    {
        LockGuard guard(*m_uploadLock);
        lockUs = ticksUsLow() - t0;
        while (texture->uploads.load(std::memory_order_acquire))
            m_uploadDone->wait();
    }
    if (m_uploadBoost)
        jobs::raise(false, 0);
    static std::atomic<uint32_t> s_lockLogs{0};
    if (lockUs >= 20000 && s_lockLogs.fetch_add(1, std::memory_order_relaxed) < 40)
        logInfo("gxm: a thread waited %.1f ms for the lock of the texture writes", lockUs / 1000.0);
    noteWriteWait(ticksUsLow() - t0, m_uploadBoost);
}

void FrameRenderer::settle(const Texture* texture)
{
    if (texture->lastTicket < m_firstUploading.load(std::memory_order_acquire))
        return;
    const bool timed = perf::timed();
    const uint32_t start = timed ? perf::now() : 0;
    waitUpload(texture->lastTicket);
    if (timed)
    {
        perf::upload(perf::UploadGameWaits, 1);
        perf::upload(perf::UploadGameWaitUs, perf::now() - start);
    }
}

render::DepthStorage* FrameRenderer::createDepth(uint32_t width, uint32_t height)
{
    const uint32_t w = alignUp(width, SCE_GXM_TILE_SIZEX), h = alignUp(height, SCE_GXM_TILE_SIZEY);
    Depth* d = new Depth();
    d->width = uint16_t(width);
    d->height = uint16_t(height);
    // Depth plane only, no stencil plane.
    d->data = allocateTexture(w * h * 4, SCE_GXM_DEPTHSTENCIL_SURFACE_ALIGNMENT);
    d->stencil = nullptr;
    if (!d->data)
    {
        delete d;
        return nullptr;
    }
    sceGxmDepthStencilSurfaceInit(&d->surface, SCE_GXM_DEPTH_STENCIL_FORMAT_DF32M, SCE_GXM_DEPTH_STENCIL_SURFACE_TILED,
                                  w, d->data, nullptr);
    return d;
}

render::BufferStorage* FrameRenderer::createBuffer(uint32_t size)
{
    Buffer* b = new Buffer();
    b->size = size;
    b->data = allocateFrom(m_bufferHeap, size, 16);
    if (!b->data)
    {
        delete b;
        return nullptr;
    }
    return b;
}

// ---- Drawing (render thread) ---------------------------------------------------------------------------------------

const SceGxmTexture* FrameRenderer::offscreen(const render::Frame& frame) const
{
    const Slot& s = m_slots[frame.index % Slots];
    return s.direct || !s.offscreen ? nullptr : &s.offscreen->texture;
}

bool FrameRenderer::presentScene(const render::Frame& frame) const
{
    if (offscreen(frame))
        return true;
    for (uint32_t i = 0; i < frame.sceneCount; ++i)
    {
        if (!frame.scenes[i].target.color)
            return false;
    }
    return true;
}

SceGxmRenderTarget* FrameRenderer::renderTarget(uint32_t width, uint32_t height)
{
    const uint32_t key = width << 16 | height;
    auto it = m_targets.find(key);
    if (it != m_targets.end())
        return it->second;
    SceGxmRenderTargetParams params;
    memset(&params, 0, sizeof(params));
    params.width = uint16_t(width);
    params.height = uint16_t(height);
    params.scenesPerFrame = 8;
    params.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
    params.driverMemBlock = -1;
    SceGxmRenderTarget* target = nullptr;
    int result = sceGxmCreateRenderTarget(&params, &target);
    if (result < 0)
    {
        SceKernelFreeMemorySizeInfo info;
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        if (sceKernelGetFreeMemorySize(&info) >= 0)
            logInfo("gxm: render target failed with free user %d KB, cdram %d KB, phycont %d KB",
                    info.size_user / 1024, info.size_cdram / 1024, info.size_phycont / 1024);
        // The driver's memory for the target comes from main memory, the first to run out (runs 266/267, the High
        // preset: a 256x256 target failed with out of memory, free user -2 MB with 7-23 MB of video memory left). A
        // block of video memory is refused (SCE_GXM_ERROR_DRIVER, fork-review run fx_tick), so fewer scenes per frame:
        // a smaller block, and a frame with more scenes into the target waits for the GPU instead of the game ending.
        for (uint8_t scenes = 4; result == int(SCE_GXM_ERROR_OUT_OF_MEMORY) && scenes >= 1; scenes /= 2)
        {
            params.scenesPerFrame = scenes;
            result = sceGxmCreateRenderTarget(&params, &target);
            logInfo("gxm: render target %ux%u with %u scenes per frame: 0x%08x", width, height, unsigned(scenes),
                    unsigned(result));
        }
    }
    if (result < 0)
        fatal("sceGxmCreateRenderTarget(%ux%u) failed: 0x%08x", width, height, result);
    m_targets[key] = target;
    return target;
}

const FrameRenderer::VertexEntry* FrameRenderer::vertexProgram(uint8_t program, uint8_t layoutId)
{
    const uint32_t key = uint32_t(program) << 8 | layoutId;
    auto it = m_vertexCache.find(key);
    if (it != m_vertexCache.end())
        return &it->second;
    const VertexProgram& p = m_vertexPrograms[program < render::VpCount ? program : 0];
    const render::VertexLayout& layout = render::layout(layoutId);
    SceGxmVertexAttribute attributes[render::UsageCount];
    unsigned int count = 0;
    for (uint32_t u = 0; u < render::UsageCount; ++u)
    {
        const SceGxmProgramParameter* parameter = sceGxmProgramFindParameterByName(p.program,
                                                                                    render::inputName(render::Usage(u)));
        if (!parameter)
            continue;
        const render::VertexElement* element = nullptr;
        for (uint32_t i = 0; i < layout.count; ++i)
        {
            if (layout.elements[i].usage == u)
                element = &layout.elements[i];
        }
        SceGxmVertexAttribute& a = attributes[count++];
        a.streamIndex = 0;
        a.regIndex = uint16_t(sceGxmProgramParameterGetResourceIndex(parameter));
        if (element)
        {
            a.offset = element->offset;
            a.format = uint8_t(attributeFormat(element->type, &a.componentCount));
        }
        else
        {
            // The layout lacks the input: read the first element (unused by the program's result).
            logError("gxm: vertex program %s: layout %u has no %s", render::vertexProgram(render::VertexProgram(program)).name,
                     layoutId, render::inputName(render::Usage(u)));
            a.offset = layout.count ? layout.elements[0].offset : 0;
            a.format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
            a.componentCount = 1;
        }
    }
    SceGxmVertexStream stream = { layout.stride, SCE_GXM_INDEX_SOURCE_INDEX_16BIT };
    SceGxmVertexProgram* result = nullptr;
    const bool timed = perf::hitch() && !m_loadingPrograms;
    const uint32_t start = timed ? perf::now() : 0;
    const int error = sceGxmShaderPatcherCreateVertexProgram(m_patcher, p.id, attributes, count, &stream, 1, &result);
    if (timed)
    {
        perf::renderPart(perf::RenderProgramCreates, 1);
        perf::renderPart(perf::RenderProgramCreateUs, perf::now() - start);
    }
    if (error < 0)
        fatal("gxm: vertex program %s for layout %u: 0x%08x", render::vertexProgram(render::VertexProgram(program)).name,
              layoutId, error);
    VertexEntry& entry = m_vertexCache[key];
    entry.program = result;
    entry.source = uint8_t(program < render::VpCount ? program : 0);
    entry.drawSize = sceGxmGetPrecomputedDrawSize(result);
    entry.stateSize = sceGxmGetPrecomputedVertexStateSize(result);
    entry.uniformBytes = p.uniformBytes;
    return &entry;
}

// Fragment program cache key: the programs, the variant, blending and the colour mask.
static uint64_t fragmentKey(uint8_t vertexProgram, uint8_t fragmentProgram, uint32_t variant, bool blend, uint8_t mask,
                            uint8_t srcBlend, uint8_t dstBlend)
{
    return uint64_t(vertexProgram) | uint64_t(fragmentProgram) << 8 | uint64_t(variant) << 16 | uint64_t(blend) << 19
         | uint64_t(mask) << 20 | (blend ? uint64_t(srcBlend) << 24 | uint64_t(dstBlend) << 32 : 0);
}

const FrameRenderer::FragmentEntry* FrameRenderer::fragmentProgram(const render::DrawState& state)
{
    const uint64_t key = fragmentKey(state.vertexProgram, state.fragmentProgram, variant(state),
                                     state.blendEnable != 0, state.colorMask, state.srcBlend, state.dstBlend);
    auto it = m_fragmentCache.find(key);
    if (it != m_fragmentCache.end())
        return &it->second;
    return createFragment(key);
}

const FrameRenderer::FragmentEntry* FrameRenderer::createFragment(uint64_t key)
{
    const uint8_t vertexProgram = uint8_t(key);
    const uint8_t fragmentProgram = uint8_t(key >> 8);
    const uint32_t v = uint32_t(key >> 16) & 7;
    const bool blend = (key >> 19) & 1;
    // With blending the factors follow the mask's 4 bits.
    const uint8_t mask = blend ? uint8_t(key >> 20) & 0xf : uint8_t(key >> 20);
    const uint8_t srcBlend = uint8_t(key >> 24), dstBlend = uint8_t(key >> 32);
    const FragmentProgram& p = m_fragmentPrograms[fragmentProgram < render::FpCount ? fragmentProgram : 0][v];
    SceGxmBlendInfo info;
    memset(&info, 0, sizeof(info));
    info.colorMask = uint8_t(((mask & 1) ? SCE_GXM_COLOR_MASK_R : 0) | ((mask & 2) ? SCE_GXM_COLOR_MASK_G : 0)
                           | ((mask & 4) ? SCE_GXM_COLOR_MASK_B : 0) | ((mask & 8) ? SCE_GXM_COLOR_MASK_A : 0));
    info.colorFunc = SCE_GXM_BLEND_FUNC_ADD;
    info.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
    uint8_t src = blend ? srcBlend : 2, dst = blend ? dstBlend : 1;
    if (src == 12 || src == 13)
    {
        // BOTHSRCALPHA, BOTHINVSRCALPHA.
        dst = src == 12 ? 6 : 5;
        src = src == 12 ? 5 : 6;
    }
    const SceGxmBlendFactor colorSrc = blendFactor(src), colorDst = blendFactor(dst);
    info.colorSrc = colorSrc;
    info.colorDst = colorDst;
    info.alphaSrc = alphaFactor(colorSrc);
    info.alphaDst = alphaFactor(colorDst);
    if (!blend && mask == render::ColorMaskZeroAlpha)
        info.alphaSrc = info.alphaDst = SCE_GXM_BLEND_FACTOR_ZERO;
    const bool plain = !blend && mask == 0xf;
    const SceGxmProgram* vertex = m_vertexPrograms[vertexProgram < render::VpCount ? vertexProgram : 0].program;
    SceGxmFragmentProgram* result = nullptr;
    const bool timed = perf::hitch() && !m_loadingPrograms;
    const uint32_t start = timed ? perf::now() : 0;
    const int error = sceGxmShaderPatcherCreateFragmentProgram(m_patcher, p.id, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                               SCE_GXM_MULTISAMPLE_NONE, plain ? nullptr : &info,
                                                               vertex, &result);
    if (timed)
    {
        perf::renderPart(perf::RenderProgramCreates, 1);
        perf::renderPart(perf::RenderProgramCreateUs, perf::now() - start);
    }
    if (error < 0)
        fatal("gxm: fragment program %u (vertex %u): 0x%08x", fragmentProgram, vertexProgram, error);
    FragmentEntry& entry = m_fragmentCache[key];
    entry.program = result;
    entry.stateSize = sceGxmGetPrecomputedFragmentStateSize(result);
    entry.uniformBytes = p.uniformBytes;
    return &entry;
}

namespace
{

// Program list file (loadPrograms, savePrograms): the header, the vertex entries, then the fragment cache keys.
const char ProgramListMagic[4] = { 'G', 'X', 'P', 'L' };
const uint32_t ProgramListVersion = 1;
const uint32_t ProgramListMaxEntries = 4096;

struct ProgramListHeader
{
    char        magic[4];
    uint32_t    version;
    uint32_t    vertexPrograms, fragmentPrograms, variants, layoutBytes;   // of the build that wrote it
    uint32_t    vertexCount, fragmentCount;
};

struct ProgramListVertex
{
    uint8_t                 program;
    uint8_t                 unused[3];
    render::VertexLayout    layout;
};

}

uint32_t FrameRenderer::loadPrograms(const char* path)
{
    FILE* file = fopen(path, "rb");
    if (!file)
        return 0;
    ProgramListHeader h;
    uint32_t created = 0;
    if (fread(&h, sizeof(h), 1, file) != 1 || memcmp(h.magic, ProgramListMagic, 4) != 0
        || h.version != ProgramListVersion || h.vertexPrograms != render::VpCount
        || h.fragmentPrograms != render::FpCount || h.variants != Variants
        || h.layoutBytes != sizeof(render::VertexLayout) || h.vertexCount > ProgramListMaxEntries
        || h.fragmentCount > ProgramListMaxEntries)
    {
        logInfo("gxm: %s is not a program list of this build, not used", path);
        fclose(file);
        return 0;
    }
    m_loadingPrograms = true;
    for (uint32_t i = 0; i < h.vertexCount; ++i)
    {
        ProgramListVertex e;
        if (fread(&e, sizeof(e), 1, file) != 1)
            break;
        if (e.program >= render::VpCount || e.layout.count > render::MaxVertexElements)
            continue;
        const uint8_t layout = render::registerLayout(e.layout);
        if (m_vertexCache.find(uint32_t(e.program) << 8 | layout) == m_vertexCache.end())
        {
            vertexProgram(e.program, layout);
            ++created;
        }
    }
    for (uint32_t i = 0; i < h.fragmentCount; ++i)
    {
        uint64_t key;
        if (fread(&key, sizeof(key), 1, file) != 1)
            break;
        const uint8_t vertex = uint8_t(key), fragment = uint8_t(key >> 8);
        const uint32_t v = uint32_t(key >> 16) & 7;
        const bool blend = (key >> 19) & 1;
        const uint8_t mask = blend ? uint8_t(key >> 20) & 0xf : uint8_t(key >> 20);
        if (vertex >= render::VpCount || fragment >= render::FpCount || v >= Variants
            || fragmentKey(vertex, fragment, v, blend, mask, uint8_t(key >> 24), uint8_t(key >> 32)) != key
            || m_fragmentCache.find(key) != m_fragmentCache.end())
            continue;
        createFragment(key);
        ++created;
    }
    m_loadingPrograms = false;
    fclose(file);
    return created;
}

void FrameRenderer::savePrograms(const char* path) const
{
    FILE* file = fopen(path, "wb");
    if (!file)
    {
        logError("gxm: %s cannot be written", path);
        return;
    }
    ProgramListHeader h = {};
    memcpy(h.magic, ProgramListMagic, 4);
    h.version = ProgramListVersion;
    h.vertexPrograms = render::VpCount;
    h.fragmentPrograms = render::FpCount;
    h.variants = Variants;
    h.layoutBytes = sizeof(render::VertexLayout);
    h.vertexCount = uint32_t(std::min<size_t>(m_vertexCache.size(), ProgramListMaxEntries));
    h.fragmentCount = uint32_t(std::min<size_t>(m_fragmentCache.size(), ProgramListMaxEntries));
    bool ok = fwrite(&h, sizeof(h), 1, file) == 1;
    uint32_t written = 0;
    for (const auto& v : m_vertexCache)
    {
        if (written++ == h.vertexCount)
            break;
        ProgramListVertex e = {};
        e.program = uint8_t(v.first >> 8);
        e.layout = render::layout(uint8_t(v.first));
        ok = ok && fwrite(&e, sizeof(e), 1, file) == 1;
    }
    written = 0;
    for (const auto& f : m_fragmentCache)
    {
        if (written++ == h.fragmentCount)
            break;
        const uint64_t key = f.first;
        ok = ok && fwrite(&key, sizeof(key), 1, file) == 1;
    }
    ok = fclose(file) == 0 && ok;
    if (ok)
        logInfo("gxm: %u vertex and %u fragment programs listed in %s", unsigned(h.vertexCount),
                unsigned(h.fragmentCount), path);
    else
        logError("gxm: writing %s failed", path);
}

bool FrameRenderer::finished(void* self, uint32_t frameIndex)
{
    const Slot& s = static_cast<FrameRenderer*>(self)->m_slots[frameIndex % Slots];
    return *s.done.address >= frameIndex;
}

void FrameRenderer::preparePrograms(const render::Frame& frame)
{
    m_programs.resize(frame.drawCount);
    DrawPrograms last = { nullptr, nullptr };
    const render::DrawState* previous = nullptr;
    for (uint32_t i = 0; i < frame.drawCount; ++i)
    {
        const render::DrawState& s = frame.draws[i].state;
        if (!frame.draws[i].count)
        {
            m_programs[i] = DrawPrograms{ nullptr, nullptr };
            continue;
        }
        // Programs looked up where the state differs from the previous draw's.
        if (!previous || s.vertexProgram != previous->vertexProgram || s.layout != previous->layout)
            last.vertex = vertexProgram(s.vertexProgram, s.layout);
        if (!previous || s.vertexProgram != previous->vertexProgram || s.fragmentProgram != previous->fragmentProgram
            || s.alphaTest != previous->alphaTest || s.factorOutput != previous->factorOutput
            || s.blendEnable != previous->blendEnable || s.srcBlend != previous->srcBlend
            || s.dstBlend != previous->dstBlend || s.colorMask != previous->colorMask)
            last.fragment = fragmentProgram(s);
        m_programs[i] = last;
        previous = &s;
    }
}

void FrameRenderer::upload(void* buffer, const render::UniformField* fields, uint8_t count,
                           const std::vector<const SceGxmProgramParameter*>& parameters, const float* constants)
{
    for (uint8_t i = 0; i < count && i < parameters.size(); ++i)
    {
        if (parameters[i])
            sceGxmSetUniformDataF(buffer, parameters[i], 0, fields[i].count, constants + fields[i].offset);
    }
}

// Texture of sampler i of a draw with the sampler's modes; black without a texture.
SceGxmTexture FrameRenderer::samplerTexture(const render::DrawState& s, uint32_t i) const
{
    const render::Sampler& sm = s.samplers[i];
    const Texture* t = static_cast<const Texture*>(s.textures[i]);
    if (sm.filter & render::FilterCube)
        t = t && t->desc.cube ? t : m_blackCube;
    else if (!t)
        t = m_black;
    SceGxmTexture texture = t->texture;
    const bool pow2 = powerOfTwo(t->desc.width) && powerOfTwo(t->desc.height);
    auto mode = [pow2](uint8_t a) {
        return !pow2 || a == render::AddressClamp ? SCE_GXM_TEXTURE_ADDR_CLAMP
             : a == render::AddressMirror ? SCE_GXM_TEXTURE_ADDR_MIRROR : SCE_GXM_TEXTURE_ADDR_REPEAT;
    };
    if (!t->desc.cube)
    {
        sceGxmTextureSetUAddrMode(&texture, mode(sm.addressU));
        sceGxmTextureSetVAddrMode(&texture, mode(sm.addressV));
    }
    sceGxmTextureSetMinFilter(&texture, (sm.filter & 1) ? SCE_GXM_TEXTURE_FILTER_LINEAR : SCE_GXM_TEXTURE_FILTER_POINT);
    sceGxmTextureSetMagFilter(&texture, (sm.filter & 2) ? SCE_GXM_TEXTURE_FILTER_LINEAR : SCE_GXM_TEXTURE_FILTER_POINT);
    if (t->desc.levels > 1)
    {
        if (sm.mip == render::MipNone)
            sceGxmTextureSetMipmapCount(&texture, 1);
        sceGxmTextureSetMipFilter(&texture, sm.mip == render::MipLinear ? SCE_GXM_TEXTURE_MIP_FILTER_ENABLED
                                                                         : SCE_GXM_TEXTURE_MIP_FILTER_DISABLED);
    }
    return texture;
}

// Viewport, depth test and culling of a draw, where they changed.
void FrameRenderer::setFixedState(ContextState& c, SceGxmContext* context, const render::Frame& frame,
                                  const render::DrawCall& d, bool first)
{
    const render::DrawState& s = d.state;
    if (first || d.viewport != c.viewport)
    {
        // Direct3D window coordinates moved by half a pixel, scaled by the scene's display scale.
        const render::Viewport& v = frame.viewports[d.viewport];
        const float sx = c.scaleX, sy = c.scaleY;
        sceGxmSetViewport(context, sx * (v.x + 0.5f * v.width + 0.5f), sx * 0.5f * v.width,
                          sy * (v.y + 0.5f * v.height + 0.5f), sy * -0.5f * v.height, v.minZ, v.maxZ - v.minZ);
        c.viewport = d.viewport;
    }
    if (first || s.depthEnable != c.last.depthEnable || s.depthWrite != c.last.depthWrite
        || s.depthFunc != c.last.depthFunc)
    {
        const uint32_t func = s.depthEnable && s.depthFunc >= 1 && s.depthFunc <= 8 ? s.depthFunc - 1u : 7u;
        sceGxmSetFrontDepthFunc(context, SceGxmDepthFunc(func << 22));
        sceGxmSetFrontDepthWriteEnable(context, s.depthEnable && s.depthWrite ? SCE_GXM_DEPTH_WRITE_ENABLED
                                                                               : SCE_GXM_DEPTH_WRITE_DISABLED);
    }
    if (first || s.cullMode != c.last.cullMode)
    {
        const SceGxmCullMode cw = m_cullSwap ? SCE_GXM_CULL_CCW : SCE_GXM_CULL_CW;
        const SceGxmCullMode ccw = m_cullSwap ? SCE_GXM_CULL_CW : SCE_GXM_CULL_CCW;
        sceGxmSetCullMode(context, s.cullMode == 2 ? cw : s.cullMode == 3 ? ccw : SCE_GXM_CULL_NONE);
    }
}

void FrameRenderer::draw(Recorder& r, const render::Frame& frame, uint32_t index)
{
    const render::DrawCall& d = frame.draws[index];
    if (!d.count)
        return;     // dropped by the layer
    if (!d.indices && d.count > 65536)
    {
        logError("gxm: draw of %u vertices without indices skipped", d.count);
        return;
    }
    if (r.precomputed)
    {
        drawPrecomputed(r, frame, index);
        return;
    }
    ContextState& c = r.state;
    SceGxmContext* context = r.context;
    const DrawPrograms& pr = m_programs[index];
    const render::DrawState& s = d.state;
    const bool first = !c.valid;
    const bool programs = first || pr.vertex != c.vertex || pr.fragment != c.fragment;
    if (programs)
    {
        sceGxmSetVertexProgram(context, pr.vertex->program);
        sceGxmSetFragmentProgram(context, pr.fragment->program);
    }
    const render::VertexProgramInfo& vinfo = render::vertexProgram(render::VertexProgram(s.vertexProgram));
    const render::FragmentProgramInfo& finfo = render::fragmentProgram(render::FragmentProgram(s.fragmentProgram));
    if ((programs || d.vertexConstants != c.vertexConstants) && vinfo.fieldCount && d.vertexConstants != render::NoConstants)
    {
        void* buffer = nullptr;
        sceGxmReserveVertexDefaultUniformBuffer(context, &buffer);
        upload(buffer, vinfo.fields, vinfo.fieldCount, m_vertexPrograms[s.vertexProgram].fields,
               frame.constants + d.vertexConstants);
    }
    if ((programs || d.fragmentConstants != c.fragmentConstants) && finfo.fieldCount
        && d.fragmentConstants != render::NoConstants)
    {
        void* buffer = nullptr;
        sceGxmReserveFragmentDefaultUniformBuffer(context, &buffer);
        upload(buffer, finfo.fields, finfo.fieldCount, m_fragmentPrograms[s.fragmentProgram][variant(s)].fields,
               frame.constants + d.fragmentConstants);
    }
    c.vertexConstants = d.vertexConstants;
    c.fragmentConstants = d.fragmentConstants;

    const FragmentProgram& fp = m_fragmentPrograms[s.fragmentProgram][variant(s)];
    for (uint8_t i = 0; i < finfo.samplers; ++i)
    {
        if (!programs && s.textures[i] == c.last.textures[i]
            && memcmp(&s.samplers[i], &c.last.samplers[i], sizeof(render::Sampler)) == 0)
            continue;
        const SceGxmTexture texture = samplerTexture(s, i);
        sceGxmSetFragmentTexture(context, fp.units[i], &texture);
    }
    setFixedState(c, context, frame, d, first);
    c.last = s;
    c.valid = true;
    c.vertex = pr.vertex;
    c.fragment = pr.fragment;

    sceGxmSetVertexStream(context, 0, d.vertices);
    sceGxmDraw(context, primitiveType(s.primitive), SCE_GXM_INDEX_FORMAT_U16, d.indices ? d.indices : m_sequence, d.count);
}

// The same draw with precomputed objects: a vertex state when the vertex constants change, a fragment state when
// its constants, textures or samplers change, and a precomputed draw. Their memory and uniform buffers come from the
// recorder's pool and live until the frame is finished.
void FrameRenderer::drawPrecomputed(Recorder& r, const render::Frame& frame, uint32_t index)
{
    const render::DrawCall& d = frame.draws[index];
    ContextState& c = r.state;
    SceGxmContext* context = r.context;
    FramePool& pool = r.data;
    const DrawPrograms& pr = m_programs[index];
    const render::DrawState& s = d.state;
    const bool first = !c.valid;
    const bool programs = first || pr.vertex != c.vertex || pr.fragment != c.fragment;
    if (programs)
    {
        sceGxmSetVertexProgram(context, pr.vertex->program);
        sceGxmSetFragmentProgram(context, pr.fragment->program);
    }
    const render::VertexProgramInfo& vinfo = render::vertexProgram(render::VertexProgram(s.vertexProgram));
    const render::FragmentProgramInfo& finfo = render::fragmentProgram(render::FragmentProgram(s.fragmentProgram));
    int error = 0;

    if (programs || d.vertexConstants != c.vertexConstants)
    {
        auto* state = static_cast<SceGxmPrecomputedVertexState*>(r.words.allocate(sizeof(SceGxmPrecomputedVertexState)));
        void* memory = pr.vertex->stateSize ? pool.allocate(pr.vertex->stateSize, 16) : nullptr;
        error = sceGxmPrecomputedVertexStateInit(state, pr.vertex->program, memory);
        if (!error && pr.vertex->uniformBytes)
        {
            void* buffer = pool.allocate(pr.vertex->uniformBytes, 16);
            if (vinfo.fieldCount && d.vertexConstants != render::NoConstants)
                upload(buffer, vinfo.fields, vinfo.fieldCount, m_vertexPrograms[s.vertexProgram].fields,
                       frame.constants + d.vertexConstants);
            else
                memset(buffer, 0, pr.vertex->uniformBytes);
            sceGxmPrecomputedVertexStateSetDefaultUniformBuffer(state, buffer);
        }
        if (!error)
            sceGxmSetPrecomputedVertexState(context, state);
    }

    bool textures = programs || d.fragmentConstants != c.fragmentConstants;
    for (uint8_t i = 0; i < finfo.samplers && !textures; ++i)
        textures = s.textures[i] != c.last.textures[i]
                || memcmp(&s.samplers[i], &c.last.samplers[i], sizeof(render::Sampler)) != 0;
    if (!error && textures)
    {
        const FragmentProgram& fp = m_fragmentPrograms[s.fragmentProgram][variant(s)];
        auto* state = static_cast<SceGxmPrecomputedFragmentState*>(r.words.allocate(sizeof(SceGxmPrecomputedFragmentState)));
        void* memory = pr.fragment->stateSize ? pool.allocate(pr.fragment->stateSize, 16) : nullptr;
        error = sceGxmPrecomputedFragmentStateInit(state, pr.fragment->program, memory);
        for (uint8_t i = 0; i < finfo.samplers && !error; ++i)
        {
            const SceGxmTexture texture = samplerTexture(s, i);
            error = sceGxmPrecomputedFragmentStateSetTexture(state, fp.units[i], &texture);
        }
        if (!error && pr.fragment->uniformBytes)
        {
            void* buffer = pool.allocate(pr.fragment->uniformBytes, 16);
            if (finfo.fieldCount && d.fragmentConstants != render::NoConstants)
                upload(buffer, finfo.fields, finfo.fieldCount, fp.fields, frame.constants + d.fragmentConstants);
            else
                memset(buffer, 0, pr.fragment->uniformBytes);
            sceGxmPrecomputedFragmentStateSetDefaultUniformBuffer(state, buffer);
        }
        if (!error)
            sceGxmSetPrecomputedFragmentState(context, state);
    }

    SceGxmPrecomputedDraw* draw = nullptr;
    if (!error)
    {
        draw = static_cast<SceGxmPrecomputedDraw*>(r.words.allocate(sizeof(SceGxmPrecomputedDraw)));
        void* memory = pr.vertex->drawSize ? pool.allocate(pr.vertex->drawSize, 16) : nullptr;
        error = sceGxmPrecomputedDrawInit(draw, pr.vertex->program, memory);
        const void* streams[1] = { d.vertices };
        if (!error)
            error = sceGxmPrecomputedDrawSetAllVertexStreams(draw, streams);
    }
    if (error)
    {
        // Unbinds the precomputed states and draws this and the following draws immediately.
        logError("gxm: precomputed objects failed (0x%08x): immediate draws from now on", error);
        m_precomputed.store(false, std::memory_order_relaxed);
        r.precomputed = false;
        sceGxmSetPrecomputedVertexState(context, nullptr);
        sceGxmSetPrecomputedFragmentState(context, nullptr);
        c.reset(c.scaleX, c.scaleY);
        this->draw(r, frame, index);
        return;
    }
    c.vertexConstants = d.vertexConstants;
    c.fragmentConstants = d.fragmentConstants;
    setFixedState(c, context, frame, d, first);
    c.last = s;
    c.valid = true;
    c.vertex = pr.vertex;
    c.fragment = pr.fragment;

    sceGxmPrecomputedDrawSetParams(draw, primitiveType(s.primitive), SCE_GXM_INDEX_FORMAT_U16,
                                   d.indices ? d.indices : m_sequence, d.count);
    sceGxmDrawPrecomputed(context, draw);
}

void FrameRenderer::planFrame(const render::Frame& frame, bool stretchDirect)
{
    m_plan.resize(frame.sceneCount);
    for (uint32_t i = 0; i < frame.sceneCount; ++i)
    {
        const render::Scene& scene = frame.scenes[i];
        bool used = scene.target.depth && scene.depthCleared;
        for (uint32_t n = 0; n < scene.drawCount && scene.target.depth && !used; ++n)
            used = frame.draws[scene.firstDraw + n].state.depthEnable != 0;
        m_plan[i].depthUsed = used;
        m_plan[i].skipped = false;
        m_plan[i].carriedTo = i;
    }

    // A scene of colour clears alone (the game clears the back buffer right after Present) moves to the start of
    // the next scene on its target when nothing in between samples that target and its depth clear is dead.
    for (uint32_t i = 0; i < frame.sceneCount; ++i)
    {
        const render::Scene& scene = frame.scenes[i];
        bool clears = scene.drawCount != 0;
        for (uint32_t n = 0; n < scene.drawCount && clears; ++n)
        {
            const render::DrawState& s = frame.draws[scene.firstDraw + n].state;
            clears = s.vertexProgram == render::VpClear && !s.depthEnable;
        }
        if (!clears)
            continue;
        uint32_t next = i + 1;
        while (next < frame.sceneCount && (frame.scenes[next].target.color != scene.target.color
                                           || frame.scenes[next].target.face != scene.target.face))
            ++next;
        if (next == frame.sceneCount)
            continue;
        bool sampled = false;
        for (uint32_t k = i + 1; k < next && scene.target.color && !sampled; ++k)
        {
            const render::Scene& between = frame.scenes[k];
            for (uint32_t n = 0; n < between.drawCount && !sampled; ++n)
                for (const render::TextureStorage* t : frame.draws[between.firstDraw + n].state.textures)
                    sampled = sampled || t == scene.target.color;
        }
        if (sampled)
            continue;
        if (scene.target.depth && scene.depthCleared)
        {
            bool dead = true;
            for (uint32_t k = i + 1; k < frame.sceneCount; ++k)
            {
                if (frame.scenes[k].target.depth == scene.target.depth && m_plan[k].depthUsed)
                {
                    dead = frame.scenes[k].depthCleared;
                    break;
                }
            }
            if (!dead)
                continue;
        }
        m_plan[i].skipped = true;
        m_plan[i].carriedTo = next;
        m_plan[i].depthUsed = false;
    }
    // A carried scene that is itself carried passes its clears on.
    for (uint32_t i = frame.sceneCount; i-- > 0;)
    {
        if (m_plan[i].skipped && m_plan[m_plan[i].carriedTo].skipped)
            m_plan[i].carriedTo = m_plan[m_plan[i].carriedTo].carriedTo;
    }

    // A stretched back buffer whose scenes need no depth is drawn to the display at its resolution: no offscreen
    // store and no scaling pass.
    Slot& slot = m_slots[frame.index % Slots];
    slot.direct = frame.width == 960 && frame.height == 544;
    if (!slot.direct && stretchDirect)
    {
        bool any = false, depth = false;
        for (uint32_t i = 0; i < frame.sceneCount; ++i)
        {
            if (frame.scenes[i].target.color || m_plan[i].skipped)
                continue;
            any = true;
            depth = depth || m_plan[i].depthUsed;
        }
        slot.direct = any && !depth;
    }
    aliasCopies(frame);
}

// The entry of a scene that is a plain copy of a render target into another texture of the same size and format
// (one cscreen quad over the whole target, no blending), or -1. create: a new pair gets an entry.
int FrameRenderer::copyScene(const render::Frame& frame, uint32_t index, bool create)
{
    const render::Scene& scene = frame.scenes[index];
    const render::TextureStorage* copy = scene.target.color;
    if (m_plan[index].skipped || scene.drawCount != 1 || !copy || scene.target.face != 0)
        return -1;
    const render::DrawCall& d = frame.draws[scene.firstDraw];
    const render::DrawState& s = d.state;
    const render::TextureStorage* source = s.textures[0];
    if (s.vertexProgram != render::VpCScreen || s.fragmentProgram != render::FpCScreen || s.blendEnable || s.alphaTest
        || s.colorMask != 0xf || d.count != 4 || !d.vertices || !source || source == copy || !source->desc.target
        || source->desc.cube || copy->desc.cube || source->desc.width != copy->desc.width
        || source->desc.height != copy->desc.height || source->desc.format != copy->desc.format)
        return -1;
    // Position (3 floats) and texture coordinate (2) per corner: left top, right top, right bottom, left bottom.
    const float* v = static_cast<const float*>(d.vertices);
    static const float Whole[20] = { -1, 1, 0, 0, 0, 1, 1, 0, 1, 0, 1, -1, 0, 1, 1, -1, -1, 0, 0, 1 };
    for (uint32_t k = 0; k < 20; ++k)
        if (v[k] != Whole[k])
            return -1;
    int free = -1;
    for (uint32_t e = 0; e < CopyAliases; ++e)
    {
        if (m_aliases[e].copy == copy && m_aliases[e].source == source)
            return int(e);
        if (!m_aliases[e].copy && free < 0)
            free = int(e);
    }
    if (!create)
        return -1;
    // Another source for the same copy: the new pair takes the old one's entry.
    for (uint32_t e = 0; e < CopyAliases; ++e)
        if (m_aliases[e].copy == copy)
            free = int(e);
    if (free < 0)
        return -1;
    m_aliases[free] = CopyAlias{ copy, source, false, false, false, 0 };
    return free;
}

void FrameRenderer::aliasCopies(const render::Frame& frame)
{
    m_earlyCopyCount = 0;
    const render::TextureStorage* gone[8];
    while (m_releasedLock.test_and_set(std::memory_order_acquire))
    {
    }
    const uint32_t released = m_releasedCount;
    for (uint32_t k = 0; k < released && k < 8; ++k)
        gone[k] = m_releasedTextures[k];
    m_releasedCount = 0;
    m_releasedLock.clear(std::memory_order_release);
    for (CopyAlias& a : m_aliases)
    {
        bool drop = released > 8;
        for (uint32_t k = 0; k < released && k < 8 && !drop; ++k)
            drop = gone[k] == a.copy || gone[k] == a.source;
        if (drop)
            a = CopyAlias{};
    }
    if (!m_copyAlias)
        return;
    // debug_copy_alias_toggle=N: the copies are drawn / left out in turn for N frames each, with the GPU time of each.
    if (m_aliasToggle && ++m_aliasToggleFrames >= m_aliasToggle)
    {
        // Short windows in turn, summed per side: the scene is the same for both on average.
        static uint64_t s_sum[2] = {};
        static uint32_t s_count[2] = {}, s_windows = 0;
        uint32_t sum = 0, count = 0;
        perf::takeGpuBusyWindow(sum, count);
        s_sum[m_aliasToggledOff ? 1 : 0] += sum;
        s_count[m_aliasToggledOff ? 1 : 0] += count;
        if (++s_windows % 20 == 0)
        {
            logInfo("debug_copy_alias_toggle: %u windows: copies left out: gpu busy %.2f ms (%u frames timed) | drawn: "
                    "%.2f ms (%u frames)", s_windows, s_count[0] ? s_sum[0] / 1000.0 / s_count[0] : 0.0, s_count[0],
                    s_count[1] ? s_sum[1] / 1000.0 / s_count[1] : 0.0, s_count[1]);
            s_sum[0] = s_sum[1] = 0;
            s_count[0] = s_count[1] = 0;
        }
        m_aliasToggledOff = !m_aliasToggledOff;
        m_aliasToggleFrames = 0;
    }

    // First pass, on a copy of the state: is a copy read after its source was drawn to again?
    const uint32_t None = ~0u;
    bool violated[CopyAliases] = {};
    uint32_t firstCopy[CopyAliases];
    CopyAlias state[CopyAliases];
    for (uint32_t e = 0; e < CopyAliases; ++e)
    {
        firstCopy[e] = None;
        state[e] = m_aliases[e];
    }
    for (uint32_t i = 0; i < frame.sceneCount; ++i)
    {
        if (m_plan[i].skipped)
            continue;
        const render::Scene& scene = frame.scenes[i];
        const int entry = copyScene(frame, i, true);
        if (entry >= 0)
        {
            if (state[entry].copy != m_aliases[entry].copy || state[entry].source != m_aliases[entry].source)
            {
                state[entry] = m_aliases[entry];    // made by copyScene just now
                violated[entry] = false;
                firstCopy[entry] = None;
            }
            state[entry].have = true;
            state[entry].dirty = false;
            if (firstCopy[entry] == None)
                firstCopy[entry] = i;
            continue;
        }
        for (uint32_t e = 0; e < CopyAliases; ++e)
        {
            CopyAlias& a = state[e];
            if (!a.copy || !a.have)
                continue;
            if (scene.target.color == a.source)
                a.dirty = true;
            if (scene.target.color == a.copy)
            {
                // Drawn to by something else: with the copy left out its old content would be missing.
                violated[e] = true;
                a.have = false;
            }
        }
        for (uint32_t n = 0; n < scene.drawCount; ++n)
        {
            for (const render::TextureStorage* t : frame.draws[scene.firstDraw + n].state.textures)
            {
                if (!t || !t->desc.target)
                    continue;
                for (uint32_t e = 0; e < CopyAliases; ++e)
                    if (t == state[e].copy && state[e].have && state[e].dirty)
                        violated[e] = true;
            }
        }
    }

    bool leaveOut[CopyAliases];
    for (uint32_t e = 0; e < CopyAliases; ++e)
    {
        CopyAlias& a = m_aliases[e];
        leaveOut[e] = false;
        if (!a.copy)
            continue;
        if (violated[e])
        {
            a.clean = 0;
            if (a.active)
            {
                // The copy that was left out is needed after all: this frame's copy scene is drawn once more before
                // everything else, while the source still holds the picture it should have copied.
                a.active = false;
                if (firstCopy[e] != None)
                {
                    m_earlyCopies[m_earlyCopyCount++] = firstCopy[e];
                    ++m_aliasEarly;
                }
                else
                {
                    static uint32_t s_logged = 0;
                    if (++s_logged <= 8)
                        logError("gxm: copy_alias: frame %u reads a scene copy that was left out and makes no new one "
                                 "(%ux%u): one frame with an old picture in an effect", frame.index,
                                 unsigned(a.copy->desc.width), unsigned(a.copy->desc.height));
                }
            }
        }
        else if (a.clean < 0xffff)
        {
            ++a.clean;
        }
        leaveOut[e] = !violated[e] && a.clean >= 30 && !m_aliasToggledOff;
    }

    // Second pass: leaves the copies out and points their readers at the source.
    for (uint32_t i = 0; i < frame.sceneCount; ++i)
    {
        if (m_plan[i].skipped)
            continue;
        const render::Scene& scene = frame.scenes[i];
        const int entry = copyScene(frame, i, false);
        if (entry >= 0)
        {
            CopyAlias& a = m_aliases[entry];
            a.have = true;
            a.dirty = false;
            a.active = leaveOut[entry];
            if (a.active)
            {
                m_plan[i].skipped = true;
                m_plan[i].carriedTo = i;
                m_plan[i].depthUsed = false;
                ++m_aliasSkipped;
            }
            else
            {
                ++m_aliasDrawn;
            }
            continue;
        }
        for (CopyAlias& a : m_aliases)
        {
            if (!a.copy || !a.have)
                continue;
            if (scene.target.color == a.source)
                a.dirty = true;
            if (scene.target.color == a.copy)
                a.have = a.active = false;
        }
        for (uint32_t n = 0; n < scene.drawCount; ++n)
        {
            for (const render::TextureStorage*& t : frame.draws[scene.firstDraw + n].state.textures)
            {
                if (!t || !t->desc.target)
                    continue;
                for (const CopyAlias& a : m_aliases)
                {
                    if (t == a.copy && a.active && !a.dirty)
                    {
                        t = a.source;
                        const_cast<render::TextureStorage*>(a.source)->lastUse = frame.index;
                        break;
                    }
                }
            }
        }
    }
    if (perf::enabled() && ++m_aliasFrames >= 300)
    {
        logInfo("gxm: copy_alias: 300 frames, %u scene copies left out, %u drawn, %u drawn early", m_aliasSkipped,
                m_aliasDrawn, m_aliasEarly);
        m_aliasFrames = m_aliasSkipped = m_aliasDrawn = m_aliasEarly = 0;
    }
}

namespace
{

enum SortClass
{
    SortFixed,          // stays in place; no draw moves across it
    SortOpaque,
    SortDiscard
};

SortClass sortClass(const render::DrawCall& d, const render::TextureStorage* target)
{
    if (!d.count)
        return SortOpaque;
    const render::DrawState& s = d.state;
    // D3DCMP_LESS 2, D3DCMP_LESSEQUAL 4.
    // RGB written (the game draws its world with D3DRS_COLORWRITEENABLE 7); sortScene only moves draws across
    // draws of the same mask, as the alpha a pixel keeps would otherwise depend on the order.
    if (s.vertexProgram == render::VpClear || s.blendEnable || (s.colorMask & 7) != 7 || !s.depthEnable || !s.depthWrite
        || (s.depthFunc != 2 && s.depthFunc != 4))
        return SortFixed;
    for (const render::TextureStorage* t : s.textures)
        if (t && t == target)
            return SortFixed;
    return s.alphaTest ? SortDiscard : SortOpaque;
}

// Hidden-surface pass of a draw: 2 alpha-tested, 1 blended, 0 opaque.
uint32_t hsrPass(const render::DrawState& s)
{
    return s.alphaTest ? 2 : s.blendEnable ? 1 : 0;
}

uint32_t flushTransitions(const render::Frame& frame, const uint32_t* order, uint32_t count)
{
    uint32_t transitions = 0, previous = 0;
    for (uint32_t n = 0; n < count; ++n)
    {
        const uint32_t pass = hsrPass(frame.draws[order[n]].state);
        transitions += previous == 2 && pass < 2;
        previous = pass;
    }
    return transitions;
}

// A sky draw that may move after the opaque world drawn behind it in game order: it tests depth with LESS or
// LESSEQUAL, so the opaque draws it then follows hide the same pixels of it, and the GPU no longer shades them (the
// game draws the sky first, and its blended layers made the GPU shade the whole dome).
bool lateSky(const render::DrawCall& d, const render::TextureStorage* target)
{
    const render::DrawState& s = d.state;
    if (!d.count || (s.fragmentProgram != render::FpCSky && s.fragmentProgram != render::FpCSky2) || !s.depthEnable || (s.colorMask & 7) != 7
        || (s.depthFunc != 2 && s.depthFunc != 4))
        return false;
    for (const render::TextureStorage* t : s.textures)
        if (t && t == target)
            return false;
    return true;
}

uint64_t geometryBit(const void* vertices)
{
    return uint64_t(1) << ((uintptr_t(vertices) >> 4) & 63);
}

}

void FrameRenderer::sortScene(const render::Frame& frame, uint32_t scene)
{
    const ScenePlan& p = m_plan[scene];
    if (p.skipped || p.orderCount < 2)
        return;
    uint32_t* order = m_order.data() + p.firstOrder;
    const bool timed = perf::enabled();
    const uint32_t before = timed ? flushTransitions(frame, order, p.orderCount) : 0;
    if ((m_drawSort || m_skyLate) && p.depthUsed)
    {
        const render::TextureStorage* target = frame.scenes[scene].target.color;
        m_held.clear();
        m_sky.clear();
        uint64_t held = 0;
        uint32_t out = 0;
        int heldMask = -1;      // colour mask of the held draws, -1 while none is held
        const auto releaseAll = [&]()
        {
            for (uint32_t h : m_held)
                order[out++] = h;
            for (uint32_t k : m_sky)
                order[out++] = k;
            m_held.clear();
            m_sky.clear();
            held = 0;
            heldMask = -1;
        };
        for (uint32_t n = 0; n < p.orderCount; ++n)
        {
            const uint32_t index = order[n];
            const render::DrawCall& d = frame.draws[index];
            if (heldMask >= 0 && d.count && d.state.colorMask != heldMask)
                releaseAll();
            // Sky draws wait, in their order, for the first draw that is not an opaque depth-writing one; the
            // alpha-tested draws held meanwhile go first, as they are world drawn in front of the sky.
            if (m_skyLate && lateSky(d, target))
            {
                m_sky.push_back(index);
                heldMask = d.state.colorMask;
                continue;
            }
            SortClass c = sortClass(d, target);
            if (c == SortDiscard && !m_drawSort)
                c = SortOpaque;
            if (c == SortDiscard)
            {
                m_held.push_back(index);
                held |= geometryBit(d.vertices);
                heldMask = d.state.colorMask;
                continue;
            }
            bool release = c == SortFixed;
            // The same geometry drawn again stays after its alpha-tested draw.
            if (!release && (held & geometryBit(d.vertices)))
            {
                for (uint32_t h : m_held)
                {
                    const render::DrawCall& e = frame.draws[h];
                    if (e.vertices == d.vertices && e.indices == d.indices && e.count == d.count)
                    {
                        release = true;
                        break;
                    }
                }
            }
            if (c == SortFixed)
                releaseAll();
            else if (release)
            {
                for (uint32_t h : m_held)
                    order[out++] = h;
                m_held.clear();
                held = 0;
                if (m_sky.empty())
                    heldMask = -1;
            }
            order[out++] = index;
        }
        releaseAll();
    }
    if (!timed)
        return;
    const uint32_t after = flushTransitions(frame, order, p.orderCount);
    SortStats& s = m_sortStats;
    s.allBefore += before;
    s.allAfter += after;
    if (p.orderCount > s.largest)
    {
        uint32_t discards = 0;
        for (uint32_t n = 0; n < p.orderCount; ++n)
            discards += frame.draws[order[n]].state.alphaTest ? 1 : 0;
        s.largest = p.orderCount;
        s.largestDiscards = discards;
        s.largestBefore = before;
        s.largestAfter = after;
    }
}

FrameRenderer::Shown FrameRenderer::drawFrame(const render::Frame& frame, const SceGxmColorSurface* display,
                                              SceGxmSyncObject* displaySync, bool stretchDirect)
{
    Slot& slot = m_slots[frame.index % Slots];
    // Hitch log: the time since the last mark goes to a part.
    const bool parts = perf::hitch();
    uint32_t mark = parts ? perf::now() : 0;
    const auto lap = [parts, &mark](perf::RenderPart part)
    {
        if (!parts)
            return;
        const uint32_t now = perf::now();
        perf::renderPart(part, now - mark);
        mark = now;
    };
    if (parts)
    {
        perf::renderPart(perf::RenderSceneCount, frame.sceneCount);
        perf::renderPart(perf::RenderDrawCount, frame.drawCount);
    }
    // debug_sort_toggle=N: the draw sorting (alpha-tested and sky draws) flips every N frames, with the GPU time of each window (timing_log=on).
    if (m_sortToggle && ++m_sortToggleFrames >= m_sortToggle)
    {
        uint32_t sum = 0, count = 0;
        perf::takeGpuBusyWindow(sum, count);
        logInfo("debug_sort_toggle: draws %s: gpu busy %.1f ms (%u frames timed)", m_skyLate ? "sorted" : "game",
                count ? sum / 1000.0 / count : 0.0, count);
        m_skyLate = !m_skyLate;
        m_drawSort = m_skyLate;
        m_sortToggleFrames = 0;
    }
    // A worker whose job the previous frame took over may still read the plan, order and programs changed below.
    waitRecorders();
    if (parts)
    {
        const uint32_t now = perf::now();
        perf::renderPart(perf::RenderLists, now - mark);
        perf::renderPart(perf::RenderListWait, now - mark);
        mark = now;
    }
    planFrame(frame, stretchDirect);
    Shown shown = {};
    shown.presentScene = presentScene(frame);
    if (const SceGxmTexture* texture = offscreen(frame))
    {
        shown.offscreen = true;
        shown.texture = *texture;
    }
    shown.done = &slot.done;
    shown.vblanks = slot.vblanks;
    const uint32_t sceneCount = frame.sceneCount;
    lap(perf::RenderPlan);
    preparePrograms(frame);
    lap(perf::RenderPrograms);
    m_main.data.begin(frame.index, &finished, this);
    m_main.words.reset();
    m_main.precomputed = m_precomputed.load(std::memory_order_relaxed);
    for (Worker* w : m_workers)
        w->recorder.precomputed = m_main.precomputed;
    const bool lastWritesDone = !shown.presentScene;

    // Where each scene draws, and its draws in order: the colour clears carried to it first.
    m_order.clear();
    for (uint32_t i = 0; i < frame.sceneCount; ++i)
    {
        ScenePlan& p = m_plan[i];
        const render::Scene& scene = frame.scenes[i];
        p.color = display;
        p.sync = nullptr;
        p.width = scene.width;
        p.height = scene.height;
        p.scaleX = p.scaleY = 1.0f;
        if (scene.target.color)
        {
            const Texture* t = static_cast<const Texture*>(scene.target.color);
            p.color = &t->surfaces[scene.target.face < 6 ? scene.target.face : 0];
        }
        else if (slot.direct)
        {
            p.sync = displaySync;
            p.width = 960;
            p.height = 544;
            p.scaleX = 960.0f / float(scene.width);
            p.scaleY = 544.0f / float(scene.height);
        }
        else if (slot.offscreen)
        {
            p.color = &slot.offscreen->surfaces[0];
        }
        else
        {
            p.sync = displaySync;
        }
        p.firstOrder = uint32_t(m_order.size());
        p.firstJob = p.jobCount = 0;
        if (!p.skipped)
        {
            for (uint32_t c = 0; c < i; ++c)
            {
                if (m_plan[c].skipped && m_plan[c].carriedTo == i)
                    for (uint32_t n = 0; n < frame.scenes[c].drawCount; ++n)
                        m_order.push_back(frame.scenes[c].firstDraw + n);
            }
            for (uint32_t n = 0; n < scene.drawCount; ++n)
                m_order.push_back(scene.firstDraw + n);
        }
        p.orderCount = uint32_t(m_order.size()) - p.firstOrder;
        sortScene(frame, i);
    }
    if (perf::enabled())
    {
        SortStats& s = m_sortStats;
        s.draws += s.largest;
        s.discards += s.largestDiscards;
        s.before += s.largestBefore;
        s.after += s.largestAfter;
        s.largest = s.largestDiscards = s.largestBefore = s.largestAfter = 0;
        if (++s.frames == 300)
        {
            const double n = s.frames;
            logInfo("perf: draw sort %s, per frame: largest scene %.0f draws, %.1f alpha-tested, HSR flush "
                    "transitions %.1f -> %.1f; all scenes %.1f -> %.1f", m_drawSort ? "on" : "off", s.draws / n,
                    s.discards / n, s.before / n, s.after / n, s.allBefore / n, s.allAfter / n);
            s = SortStats();
        }
    }
    lap(perf::RenderPlan);
    const bool lists = recordLists(frame);
    lap(perf::RenderLists);
    if (frame.uploads)
        waitFrameUploads(frame);
    lap(perf::RenderUploadWait);

    // Scene copies that were left out and are needed after all (aliasCopies).
    for (uint32_t k = 0; k < m_earlyCopyCount; ++k)
    {
        const ScenePlan& p = m_plan[m_earlyCopies[k]];
        sceGxmBeginScene(m_context, 0, renderTarget(p.width, p.height), nullptr, nullptr, nullptr, p.color, nullptr);
        sceGxmSetViewportEnable(m_context, SCE_GXM_VIEWPORT_ENABLED);
        sceGxmSetRegionClip(m_context, SCE_GXM_REGION_CLIP_NONE, 0, 0, p.width - 1, p.height - 1);
        sceGxmSetTwoSidedEnable(m_context, SCE_GXM_TWO_SIDED_DISABLED);
        sceGxmSetPrecomputedVertexState(m_context, nullptr);
        sceGxmSetPrecomputedFragmentState(m_context, nullptr);
        m_main.state.reset(1.0f, 1.0f);
        draw(m_main, frame, frame.scenes[m_earlyCopies[k]].firstDraw);
        gputime::endScene(m_context, nullptr, p.width, p.height, 1, false, false);
    }

    for (uint32_t i = 0; i < sceneCount; ++i)
    {
        const ScenePlan& p = m_plan[i];
        if (p.skipped)
            continue;
        const render::Scene& scene = frame.scenes[i];
        // Scenes whose draws never test depth (filter passes, the HUD) neither load nor store it.
        SceGxmDepthStencilSurface depth;
        const Depth* d = m_plan[i].depthUsed ? static_cast<const Depth*>(scene.target.depth) : nullptr;
        if (d)
        {
            depth = d->surface;
            if (scene.depthCleared)
                sceGxmDepthStencilSurfaceSetBackgroundDepth(&depth, scene.clearDepth);
            sceGxmDepthStencilSurfaceSetForceLoadMode(&depth, scene.depthCleared ? SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_DISABLED
                                                                                 : SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_ENABLED);
            // Stored only when the next scene of the frame using this depth continues with it.
            bool store = false;
            for (uint32_t j = i + 1; j < frame.sceneCount; ++j)
            {
                if (frame.scenes[j].target.depth == scene.target.depth && m_plan[j].depthUsed)
                {
                    store = !frame.scenes[j].depthCleared;
                    break;
                }
            }
            sceGxmDepthStencilSurfaceSetForceStoreMode(&depth, store ? SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED
                                                                     : SCE_GXM_DEPTH_STENCIL_FORCE_STORE_DISABLED);
        }
        sceGxmBeginScene(m_context, 0, renderTarget(p.width, p.height), nullptr, nullptr, p.sync, p.color,
                         d ? &depth : nullptr);
        bool recorded = lists && p.jobCount;
        for (uint32_t j = 0; j < p.jobCount && recorded; ++j)
            recorded = m_jobs[p.firstJob + j].ok;
        if (recorded)
        {
            for (uint32_t j = 0; j < p.jobCount; ++j)
            {
                Job& job = m_jobs[p.firstJob + j];
                const int error = sceGxmExecuteCommandList(m_context, &job.list);
                if (error >= 0)
                    continue;
                // A rejected list (0x805b001f seen in Carbon's front end) is drawn again on the immediate context.
                // Each scene shape is logged once, then a count every 1000 rejections.
                static uint32_t rejected = 0;
                static uint32_t shapes[16];
                static uint32_t shapeCount = 0;
                const uint32_t shape = (p.width << 16) ^ (p.height << 4) ^ (d ? 1u : 0u) ^ (uint32_t(error) << 24);
                bool known = false;
                for (uint32_t s = 0; s < shapeCount && !known; ++s)
                    known = shapes[s] == shape;
                if (!known && shapeCount < 16)
                {
                    shapes[shapeCount++] = shape;
                    logError("gxm: sceGxmExecuteCommandList failed: 0x%08x (scene %u of %u, %ux%u, depth %s, job %u of "
                             "%u, draws %u-%u, frame %u); drawn immediately", error, i, sceneCount, p.width, p.height,
                             d ? "yes" : "no", j, p.jobCount, job.begin, job.end, frame.index);
                }
                if (++rejected % 1000 == 0)
                    logError("gxm: %u command lists rejected so far", rejected);
                sceGxmSetViewportEnable(m_context, SCE_GXM_VIEWPORT_ENABLED);
                sceGxmSetRegionClip(m_context, SCE_GXM_REGION_CLIP_NONE, 0, 0, p.width - 1, p.height - 1);
                sceGxmSetTwoSidedEnable(m_context, SCE_GXM_TWO_SIDED_DISABLED);
                sceGxmSetPrecomputedVertexState(m_context, nullptr);
                sceGxmSetPrecomputedFragmentState(m_context, nullptr);
                m_main.state.reset(p.scaleX, p.scaleY);
                for (uint32_t n = job.begin; n < job.end; ++n)
                    draw(m_main, frame, m_order[n]);
            }
        }
        else
        {
            sceGxmSetViewportEnable(m_context, SCE_GXM_VIEWPORT_ENABLED);
            sceGxmSetRegionClip(m_context, SCE_GXM_REGION_CLIP_NONE, 0, 0, p.width - 1, p.height - 1);
            sceGxmSetTwoSidedEnable(m_context, SCE_GXM_TWO_SIDED_DISABLED);
            m_main.state.reset(p.scaleX, p.scaleY);
            for (uint32_t n = 0; n < p.orderCount; ++n)
                draw(m_main, frame, m_order[p.firstOrder + n]);
        }
        const bool last = i + 1 == sceneCount;
        gputime::endScene(m_context, last && lastWritesDone ? &slot.done : nullptr, p.width, p.height, p.orderCount,
                          d != nullptr, last && lastWritesDone);
    }
    // Unbinds the precomputed states.
    sceGxmSetPrecomputedVertexState(m_context, nullptr);
    sceGxmSetPrecomputedFragmentState(m_context, nullptr);
    lap(perf::RenderScenes);
    return shown;
}

void FrameRenderer::waitFrameUploads(const render::Frame& frame)
{
    const bool timed = perf::timed();
    for (uint32_t i = 0; i < frame.drawCount; ++i)
    {
        for (const render::TextureStorage* t : frame.draws[i].state.textures)
        {
            if (!t || !t->uploads.load(std::memory_order_acquire))
                continue;
            const uint32_t start = timed ? perf::now() : 0;
            waitWrites(t);
            if (timed)
            {
                perf::upload(perf::UploadRenderWaits, 1);
                perf::upload(perf::UploadRenderWaitUs, perf::now() - start);
            }
        }
    }
}

// ---- Command lists -------------------------------------------------------------------------------------------------

namespace
{

const uint32_t ListMinimumDraws = 96;   // smaller frames are drawn on the immediate context
const uint32_t JobMinimumDraws = 32;    // smallest range a list records
const uint32_t WorkerHostMem = 16 * 1024;
// 80: below the job workers (76), level with guest threads at THREAD_PRIORITY_HIGHEST, above the other guest threads.
const int ListWorkerPriority = Thread::PriorityHigh + 16;

}

// Memory callbacks of the deferred contexts: a whole chunk of the worker's pool, kept until every frame that used it
// is finished. The chunk a context writes into is its pool's current one.
void* FrameRenderer::listMemory(FramePool& pool, SceSize requested, SceSize* size)
{
    uint32_t granted = 0;
    void* memory = pool.take(requested, &granted);
    *size = granted;
    return memory;
}

void* FrameRenderer::vdmMemory(void* worker, SceSize requested, SceSize* size)
{
    return listMemory(static_cast<Worker*>(worker)->vdm, requested, size);
}

void* FrameRenderer::vertexMemory(void* worker, SceSize requested, SceSize* size)
{
    return listMemory(static_cast<Worker*>(worker)->vertex, requested, size);
}

void* FrameRenderer::fragmentMemory(void* worker, SceSize requested, SceSize* size)
{
    return listMemory(static_cast<Worker*>(worker)->fragment, requested, size);
}

bool FrameRenderer::createWorker(Worker& w)
{
    w.owner = this;
    w.hostMem = malloc(WorkerHostMem);
    SceGxmDeferredContextParams params;
    memset(&params, 0, sizeof(params));
    params.hostMem = w.hostMem;
    params.hostMemSize = WorkerHostMem;
    params.vdmCallback = &vdmMemory;
    params.vertexCallback = &vertexMemory;
    params.fragmentCallback = &fragmentMemory;
    params.callbackData = &w;
    uint32_t size = 0;
    params.vdmRingBufferMem = w.vdm.take(0, &size);
    params.vdmRingBufferMemSize = size;
    params.vertexRingBufferMem = w.vertex.take(0, &size);
    params.vertexRingBufferMemSize = size;
    params.fragmentRingBufferMem = w.fragment.take(0, &size);
    params.fragmentRingBufferMemSize = size;
    const int error = sceGxmCreateDeferredContext(&params, &w.recorder.context);
    if (error < 0)
    {
        logError("gxm: sceGxmCreateDeferredContext failed: 0x%08x", error);
        w.recorder.context = nullptr;
        return false;
    }
    return true;
}

void FrameRenderer::initLists()
{
    if (!Config::getBool("gxm_lists", true))
    {
        logInfo("gxm: command lists off (gxm_lists=off)");
        return;
    }
    // The render thread records too and takes whatever the helpers have not claimed.
    std::vector<int> cores;
    if (cores::core3Waited())
        cores.push_back(3);
    if (Config::getBool("gxm_core2", true))
        cores.push_back(2);
    for (size_t i = 0; i <= cores.size(); ++i)
    {
        Worker* w = new Worker();
        if (!createWorker(*w))
        {
            delete w;
            break;
        }
        w->index = uint8_t(m_workers.size());
        m_workers.push_back(w);
    }
    if (m_workers.empty())
    {
        logError("gxm: command lists off: no deferred context");
        return;
    }
    m_jobLock = new Mutex("gxm_jobs", false);
    m_listBoost = Config::getBool("list_boost", true);
    m_uploadBoost = Config::getBool("upload_boost", true);
    m_raisePriority = std::min(std::max(Config::getInt("render_priority", 65), 64), 191);
    m_raiseLock = new LwMutex("gxm_raise");
    m_jobsDone = new CondVar("gxm_jobs_done", *m_jobLock);
    m_wake = new Semaphore("gxm_wake", 0);
    static const char* const names[] = { "gxm_list_core3", "gxm_list_core2" };
    for (size_t i = 1; i < m_workers.size(); ++i)
    {
        Worker* w = m_workers[i];
        const int core = cores[i - 1];
        w->thread = new Thread(core == 3 ? names[0] : names[1], &workerEntry, w, ListWorkerPriority,
                               64 * 1024, Thread::Cpu0 << core);
        w->thread->start();
    }
    char where[32] = "render core";
    for (size_t i = 1; i < m_workers.size(); ++i)
        snprintf(where + strlen(where), sizeof(where) - strlen(where), ", core %d", cores[i - 1]);
    logInfo("gxm: command lists recorded by %u thread(s): %s", uint32_t(m_workers.size()), where);
}

void FrameRenderer::shutdownLists()
{
    if (m_jobLock)
    {
        {
            LockGuard guard(*m_jobLock);
            m_stop = true;
        }
        m_wake->post(int(m_workers.size()));
    }
    for (Worker* w : m_workers)
    {
        if (w->thread)
        {
            w->thread->join();
            delete w->thread;
        }
        if (w->recorder.context)
            sceGxmDestroyDeferredContext(w->recorder.context);
        free(w->hostMem);
        delete w;
    }
    m_workers.clear();
    delete m_jobsDone;
    delete m_jobLock;
    delete m_wake;
    m_jobsDone = nullptr;
    m_jobLock = nullptr;
    m_wake = nullptr;
}

int FrameRenderer::workerEntry(void* worker)
{
    Worker& w = *static_cast<Worker*>(worker);
    FrameRenderer& r = *w.owner;
    if (perf::enabled())
        perf::trackThread("gxm_list");
    while (true)
    {
        r.m_wake->wait();
        {
            LockGuard guard(*r.m_jobLock);
            if (r.m_stop)
                break;
        }
        r.runJobs(w);
    }
    return 0;
}

void FrameRenderer::beginWorkerFrame(Worker& w, const render::Frame& frame)
{
    if (w.frame == frame.index)
        return;
    w.frame = frame.index;
    w.recorder.data.begin(frame.index, &finished, this);
    w.vdm.begin(frame.index, &finished, this);
    w.vertex.begin(frame.index, &finished, this);
    w.fragment.begin(frame.index, &finished, this);
    w.recorder.words.reset();
}

// Claims jobs until none is left. A worker woken late finds the current frame's jobs, or none.
void FrameRenderer::runJobs(Worker& w)
{
    while (true)
    {
        const render::Frame* frame;
        uint32_t index, generation;
        Job job;
        {
            JobLock guard(*this, w.index == 0);
            if (m_stop || m_nextJob >= m_jobs.size())
                return;
            index = m_nextJob++;
            frame = m_jobFrame;
            generation = m_jobGeneration;
            m_jobs[index].state = JobClaimed;
            m_jobs[index].worker = w.index;
            job = m_jobs[index];
            w.abandon.store(false, std::memory_order_relaxed);
            ++m_recording;
        }
        beginWorkerFrame(w, *frame);
        SceGxmCommandList list;
        const bool ok = recordJob(w, *frame, job, &list);
        finishJob(w, generation, index, ok, list);
    }
}

void FrameRenderer::finishJob(Worker& w, uint32_t generation, uint32_t index, bool ok, const SceGxmCommandList& list)
{
    JobLock guard(*this, w.index == 0);
    --m_recording;
    const bool stolen = m_stealing == index;
    if (w.index == 0 && stolen)
        m_stealing = NoJob;
    if (generation == m_jobGeneration && m_jobs[index].state != JobDone)
    {
        Job& job = m_jobs[index];
        job.ok = ok;
        job.list = list;
        job.state = JobDone;
        // The other recorder of the job stops: the claiming worker, or the render thread stealing it.
        if (stolen)
            m_workers[w.index == 0 ? job.worker : 0]->abandon.store(true, std::memory_order_relaxed);
        ++m_doneJobs;
    }
    m_jobsDone->broadcast();
}

void FrameRenderer::stealJobs(const render::Frame& frame)
{
    Worker& self = *m_workers[0];
    const bool timed = perf::hitch();
    while (true)
    {
        uint32_t index = NoJob, generation;
        Job job;
        {
            JobLock guard(*this, true);
            if (m_doneJobs >= m_jobs.size())
                return;
            for (uint32_t i = 0; i < m_jobs.size() && index == NoJob; ++i)
            {
                if (m_jobs[i].state == JobClaimed && m_jobs[i].worker != 0)
                    index = i;
            }
            if (index == NoJob)
            {
                const uint32_t t0 = ticksUsLow();
                if (m_listBoost)
                    raiseWorkers(true);
                m_jobsDone->wait();
                if (m_listBoost)
                    raiseWorkers(false);
                noteWorkerWait(ticksUsLow() - t0, m_listBoost);
                continue;
            }
            m_stealing = index;
            generation = m_jobGeneration;
            job = m_jobs[index];
            self.abandon.store(false, std::memory_order_relaxed);
            ++m_recording;
        }
        beginWorkerFrame(self, frame);
        SceGxmCommandList list;
        const bool ok = recordJob(self, frame, job, &list);
        if (timed)
        {
            perf::renderPart(perf::RenderListSteals, 1);
            if (!self.abandon.load(std::memory_order_relaxed))
                perf::renderPart(perf::RenderListStealsWon, 1);
        }
        finishJob(self, generation, index, ok, list);
    }
}

void FrameRenderer::waitRecorders()
{
    if (!m_jobLock)
        return;
    JobLock guard(*this, true);
    if (!m_recording)
        return;
    const uint32_t t0 = ticksUsLow();
    if (m_listBoost)
        raiseWorkers(true);
    while (m_recording)
        m_jobsDone->wait();
    if (m_listBoost)
        raiseWorkers(false);
    noteWorkerWait(ticksUsLow() - t0, m_listBoost);
}

// The render thread (and the display thread in beginFrame) never waits long behind a list worker that has no core. A worker's core can belong to a guest
// thread of higher priority for 100-240 ms at a time (run hitch6, 2026-12-24: in every sampled stall the priority 72
// guest thread on core 2 ran the whole time, gxm_list_core2 at priority 80 was ready and did not run, and cores 0, 1
// and 3 were mostly idle). The render thread then waited for the job lock, which the kernel had handed to the
// waiting worker, or in waitRecorders for the worker to leave a job that was already recorded for it: frames of
// 100-350 ms, 22 in 24 min of career races. While a thread waits for a worker, the workers run at the render
// thread's priority: the worker takes its core for the microseconds it needs. Setting list_boost=off: as before.
void FrameRenderer::raiseWorkers(bool on)
{
    LwLockGuard guard(*m_raiseLock);
    if (on ? m_raiseCount++ != 0 : --m_raiseCount != 0)
        return;
    const int priority = on ? m_raisePriority : ListWorkerPriority;
    for (size_t i = 1; i < m_workers.size(); ++i)
        if (m_workers[i]->thread)
            m_workers[i]->thread->setPriority(priority);
}

void FrameRenderer::lockJobs()
{
    // The usual holder is a running worker that lets go within microseconds.
    if (m_jobLock->tryLock())
        return;
    const uint32_t t0 = ticksUsLow();
    while (ticksUsLow() - t0 < 30)
        if (m_jobLock->tryLock())
            return;
    if (m_listBoost)
        raiseWorkers(true);
    m_jobLock->lock();
    if (m_listBoost)
        raiseWorkers(false);
    noteWorkerWait(ticksUsLow() - t0, m_listBoost);
}

void FrameRenderer::noteWorkerWait(uint32_t us, bool raised)
{
    LwLockGuard guard(*m_raiseLock);
    ++m_workerWaits;
    m_workerRaises += raised;
    m_workerWaitUs += us;
    m_workerWaitMaxUs = std::max(m_workerWaitMaxUs, us);
    const uint32_t now = ticksUsLow();
    if (!m_workerWaitSince)
        m_workerWaitSince = now;
    if (now - m_workerWaitSince < 10000000u)
        return;
    logInfo("gxm: list workers: the render and display threads waited for them %u times in 10 s, %.1f ms in all, "
            "longest %.1f ms; raised to its priority %u times (list_boost %s)", unsigned(m_workerWaits), m_workerWaitUs / 1000.0,
            m_workerWaitMaxUs / 1000.0, unsigned(m_workerRaises), m_listBoost ? "on" : "off");
    m_workerWaits = m_workerRaises = m_workerWaitUs = m_workerWaitMaxUs = 0;
    m_workerWaitSince = now;
}

bool FrameRenderer::recordJob(Worker& w, const render::Frame& frame, const Job& job, SceGxmCommandList* list)
{
    SceGxmContext* context = w.recorder.context;
    const ScenePlan& p = m_plan[job.scene];
    int error = sceGxmBeginCommandList(context);
    if (error < 0)
    {
        logError("gxm: sceGxmBeginCommandList failed: 0x%08x", error);
        return false;
    }
    // A list starts from a reset GPU state.
    sceGxmSetDefaultRegionClipAndViewport(context, p.width - 1, p.height - 1);
    sceGxmSetViewportEnable(context, SCE_GXM_VIEWPORT_ENABLED);
    sceGxmSetRegionClip(context, SCE_GXM_REGION_CLIP_NONE, 0, 0, p.width - 1, p.height - 1);
    sceGxmSetTwoSidedEnable(context, SCE_GXM_TWO_SIDED_DISABLED);
    w.recorder.state.reset(p.scaleX, p.scaleY);
    if (!w.recorder.precomputed)
    {
        sceGxmSetPrecomputedVertexState(context, nullptr);
        sceGxmSetPrecomputedFragmentState(context, nullptr);
    }
    for (uint32_t n = job.begin; n < job.end; ++n)
    {
        // Every 8 draws: another recorder finished the job, this list is not used.
        if (((n - job.begin) & 7) == 7 && w.abandon.load(std::memory_order_relaxed))
            break;
        draw(w.recorder, frame, m_order[n]);
    }
    error = sceGxmEndCommandList(context, list);
    if (error < 0)
    {
        logError("gxm: sceGxmEndCommandList failed: 0x%08x", error);
        return false;
    }
    return true;
}

// Splits the frame's scenes into jobs and records them on the workers and this thread; false: draw immediately.
bool FrameRenderer::recordLists(const render::Frame& frame)
{
    if (m_workers.empty() || m_order.size() < ListMinimumDraws)
        return false;
    const uint32_t threads = uint32_t(m_workers.size());
    {
        JobLock guard(*this, true);
        m_jobs.clear();
        for (uint32_t i = 0; i < frame.sceneCount; ++i)
        {
            ScenePlan& p = m_plan[i];
            p.firstJob = uint32_t(m_jobs.size());
            p.jobCount = 0;
            // Scenes below one job's worth of draws are drawn on the immediate context: no list to record, and GXM
            // rejected the lists of Carbon's small filter scenes (80x60, 160x120, 128x128 with 2 draws: 0x805b001f).
            if (p.skipped || p.orderCount < JobMinimumDraws)
                continue;
            // About two ranges per thread.
            const uint32_t size = std::max(JobMinimumDraws, (p.orderCount + 2 * threads - 1) / (2 * threads));
            for (uint32_t begin = 0; begin < p.orderCount; begin += size)
            {
                const uint32_t end = std::min(p.orderCount, begin + size);
                m_jobs.push_back(Job{ i, p.firstOrder + begin, p.firstOrder + end, false, {}, JobFree, 0 });
            }
            p.jobCount = uint32_t(m_jobs.size()) - p.firstJob;
        }
        m_jobFrame = &frame;
        m_nextJob = 0;
        m_doneJobs = 0;
        ++m_jobGeneration;
    }
    if (threads > 1)
        m_wake->post(int(threads - 1));
    runJobs(*m_workers[0]);
    // A worker that stalls in its job (another thread runs on its core) is not waited for: this thread records the
    // job too, and the first to finish gives the job its list.
    const bool timed = perf::hitch();
    const uint32_t start = timed ? perf::now() : 0;
    stealJobs(frame);
    if (timed)
        perf::renderPart(perf::RenderListWait, perf::now() - start);
    return true;
}

}}
