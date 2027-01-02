#include <platform/corelend.h>
#include <platform/cores.h>
#include <platform/config.h>
#include <platform/gxm.h>
#include <platform/ime.h>
#include <platform/log.h>
#include <platform/perf.h>
#include <platform/timeline.h>
#include <platform/sampler.h>
#include <platform/sync.h>
#include "gxm_render.h"
#include "gpu_time.h"
#include <psp2/gxm.h>
#include <psp2/display.h>
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <malloc.h>

// Embedded shader binaries (generated from shaders/*.cg, cmake/shaders.cmake).
extern "C" {
extern const unsigned char shader_blit_v[];
extern const unsigned char shader_blit_f[];
extern const unsigned char shader_blitlut_f[];
extern const unsigned char shader_clear_v[];
extern const unsigned char shader_clear_f[];
}

// Setting console_gamma (default on): the blit applies the PC mod's console contrast curve (blit_f.cg).
static const float& consoleGamma()
{
    static const float s_console = pf::Config::getBool("console_gamma", true) ? 1.0f : 0.0f;
    return s_console;
}

namespace pf { namespace gxm {

static void corelendNote();

void Rect::unite(const Rect& r)
{
    if (r.empty())
        return;
    if (empty())
    {
        *this = r;
        return;
    }
    x0 = r.x0 < x0 ? r.x0 : x0;
    y0 = r.y0 < y0 ? r.y0 : y0;
    x1 = r.x1 > x1 ? r.x1 : x1;
    y1 = r.y1 > y1 ? r.y1 : y1;
}

namespace
{

const uint32_t DisplayBuffers       = 3;
const uint32_t DisplayStride        = DisplayWidth;
const uint32_t WindowStride         = MaxWindowWidth;      // pixels per row of the front image
const uint32_t PatcherBufferSize    = 64 * 1024;
const uint32_t PatcherUsseSize      = 256 * 1024;
const uint32_t QuadRingVertices     = 4096;                 // present quads, reused in a ring
const uint32_t LayerBuffers         = 2;
const uint32_t DialogRefreshMs      = 50;   // longest wait for a game frame while a system dialog is up
const uint32_t GpuDoneGapUs         = 1000; // display callback started this long after the previous one returned
const SceUID   InvalidUid           = -1;

struct DisplayData
{
    void*       address;
    uint32_t    vblanks;
    uint32_t    frameIndex;     // game image shown by this display buffer; 0: a repeat
    uint32_t    endSceneTime;   // perf::now() after the image's sceGxmEndScene
};

struct QuadVertex
{
    float x, y;
    float u, v;
};

uint32_t alignUp(uint32_t value, uint32_t alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

void* memBlockBase(SceUID uid)
{
    void* mem = nullptr;
    const int result = sceKernelGetMemBlockBase(uid, &mem);
    if (result < 0)
        fatal("sceKernelGetMemBlockBase failed: 0x%08x", result);
    return mem;
}

void* gpuAlloc(SceKernelMemBlockType type, uint32_t size, uint32_t alignment, uint32_t attribs, SceUID* uid)
{
    const uint32_t granularity = (type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW) ? 256 * 1024 : 4096;
    size = alignUp(size, granularity);
    SceKernelAllocMemBlockOpt opt;
    memset(&opt, 0, sizeof(opt));
    opt.size = sizeof(opt);
    opt.attr = SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_ALIGNMENT;
    opt.alignment = alignment;
    *uid = sceKernelAllocMemBlock("gxm_gpu", type, size, alignment > granularity ? &opt : nullptr);
    if (*uid < 0)
        fatal("sceKernelAllocMemBlock(%u bytes, type 0x%08x) failed: 0x%08x", size, type, *uid);
    void* mem = memBlockBase(*uid);
    int result = sceGxmMapMemory(mem, size, SceGxmMemoryAttribFlags(attribs));
    if (result < 0)
        fatal("sceGxmMapMemory failed: 0x%08x", result);
    return mem;
}

void gpuFree(SceUID uid)
{
    if (uid < 0)
        return;
    void* mem = nullptr;
    sceKernelGetMemBlockBase(uid, &mem);
    sceGxmUnmapMemory(mem);
    sceKernelFreeMemBlock(uid);
}

void* gpuUsseAlloc(uint32_t size, SceUID* uid, unsigned int* offset, bool vertex)
{
    size = alignUp(size, 4096);
    *uid = sceKernelAllocMemBlock(vertex ? "gxm_vusse" : "gxm_fusse", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_NC_RW, size,
                                  nullptr);
    if (*uid < 0)
        fatal("sceKernelAllocMemBlock(%u bytes, USSE) failed: 0x%08x", size, *uid);
    void* mem = memBlockBase(*uid);
    const int result = vertex ? sceGxmMapVertexUsseMemory(mem, size, offset)
                              : sceGxmMapFragmentUsseMemory(mem, size, offset);
    if (result < 0)
        fatal("sceGxmMap%sUsseMemory failed: 0x%08x", vertex ? "Vertex" : "Fragment", result);
    return mem;
}

void gpuUsseFree(SceUID uid, bool vertex)
{
    if (uid < 0)
        return;
    void* mem = nullptr;
    sceKernelGetMemBlockBase(uid, &mem);
    if (vertex)
        sceGxmUnmapVertexUsseMemory(mem);
    else
        sceGxmUnmapFragmentUsseMemory(mem);
    sceKernelFreeMemBlock(uid);
}

std::atomic<uint32_t> s_patcherBytes{0};     // host heap the shader patcher holds (setting-free diagnostics)

void* patcherHostAlloc(void*, SceSize size)
{
    void* p = malloc(size);
    if (p)
        s_patcherBytes.fetch_add(uint32_t(malloc_usable_size(p)), std::memory_order_relaxed);
    return p;
}

void patcherHostFree(void*, void* mem)
{
    if (mem)
        s_patcherBytes.fetch_sub(uint32_t(malloc_usable_size(mem)), std::memory_order_relaxed);
    free(mem);
}

// Display queue thread only: the last two callbacks' end times, the last start, and whether that start was
// the GPU's completion time of its frame.
uint32_t s_lastCallbackStart = 0;
uint32_t s_lastCallbackEnd = 0;
uint32_t s_secondLastCallbackEnd = 0;
bool     s_lastStartWasGpuDone = false;

uint32_t later(uint32_t a, uint32_t b)
{
    return int32_t(a - b) > 0 ? a : b;
}

// Setting screenshot_every=N: every Nth frame (up to 6) is written to ux0:data/NFSCVITA/shot_<frame>.bmp as the
// display shows it (the callback runs once the GPU finished the frame). For checking runs without a camera.
// The display callback runs on a system thread with a small stack (run 59 crashed writing the file there): it only
// copies the pixels; a thread of its own writes the file.
struct Shot
{
    uint8_t*    pixels = nullptr;   // DisplayStride * DisplayHeight * 4
    uint32_t    frame = 0;
};
std::atomic<Shot*> s_pendingShot{nullptr};
std::atomic<Shot*> s_pendingPair{nullptr};    // screenshot_pairs: the second frame of a pair
SceUID s_shotThread = -1;

void writeShot(const Shot& shot);
bool (*s_descriptorRelief)() = nullptr;

// Pixel buffers are kept and reused: in a race main memory can be used up (free user 0 KB, fork-review run fx_boss),
// and a fresh 2 MB malloc per shot then fails, so the shots stopped once the race began. One is made at the first
// screenshot call, while memory is still free (test runs only: screenshot_every or fe_bot). Two kept the newlib heap
// 4 MB fuller than v0.4.0 and a career test ran out of it loading a race (runs mem_soak3-5); a shot taken while
// the spare is in use mallocs its own.
std::atomic<uint8_t*> s_spareShots[1] = {};

uint8_t* shotPixels()
{
    for (std::atomic<uint8_t*>& spare : s_spareShots)
        if (uint8_t* p = spare.exchange(nullptr))
            return p;
    return static_cast<uint8_t*>(malloc(size_t(DisplayStride) * DisplayHeight * 4));
}

void releaseShotPixels(uint8_t* p)
{
    for (std::atomic<uint8_t*>& spare : s_spareShots)
    {
        uint8_t* expected = nullptr;
        if (spare.compare_exchange_strong(expected, p))
            return;
    }
    free(p);
}

int shotThread(SceSize, void*)
{
    for (;;)
    {
        for (std::atomic<Shot*>* slot : { &s_pendingShot, &s_pendingPair })
        {
            Shot* shot = slot->exchange(nullptr);
            if (shot)
            {
                writeShot(*shot);
                releaseShotPixels(shot->pixels);
                delete shot;
            }
        }
        sceKernelDelayThread(200 * 1000);
    }
    return 0;
}

std::atomic<int> s_shotRequests{0};

void screenshot(const DisplayData* display)
{
    // requestScreenshot (test bot): the next frame, whatever screenshot_every says (at most 300 per run).
    static int requested = 0;
    static bool s_reserved = false;
    if (!s_reserved)
    {
        s_reserved = true;
        if (Config::getInt("screenshot_every", 0) > 0 || Config::getString("fe_bot", "")[0])
            // One (2 MB): two kept the newlib heap 4 MB fuller for the whole run, and a career test ran out of it
            // loading the next race (run mem_soak3, v0.4.0 22 MB in races vs 26 MB). A second shot mallocs.
            releaseShotPixels(static_cast<uint8_t*>(malloc(size_t(DisplayStride) * DisplayHeight * 4)));
    }
    if (s_shotRequests.load() > 0 && !s_pendingShot.load() && display->frameIndex && requested < 300)
    {
        if (s_shotThread < 0)
        {
            s_shotThread = sceKernelCreateThread("screenshot", shotThread, 0x10000100, 0x10000, 0, 0, nullptr);
            if (s_shotThread >= 0)
                sceKernelStartThread(s_shotThread, 0, nullptr);
        }
        uint8_t* pixels = s_shotThread >= 0 ? shotPixels() : nullptr;
        if (pixels)
        {
            memcpy(pixels, display->address, size_t(DisplayStride) * DisplayHeight * 4);
            --s_shotRequests;
            ++requested;
            s_pendingShot.store(new Shot{ pixels, 100000u + uint32_t(requested) });   // shot_1000NN: in request order
            return;
        }
    }
    static const int every = Config::getInt("screenshot_every", 0);
    // screenshot_from: first frame considered; screenshot_count: how many (default 6).
    static const uint32_t from = uint32_t(Config::getInt("screenshot_from", 0));
    static const int count = Config::getInt("screenshot_count", 6);
    // screenshot_pairs: also the frame after each one (debug_post_ab draws it without the post effects).
    static const uint32_t pairs = Config::getBool("screenshot_pairs", false) ? 1u : 0u;
    static int taken = 0;
    if (every <= 0 || taken >= count || !display->frameIndex || display->frameIndex < from
        || display->frameIndex % uint32_t(every) > pairs)
        return;
    const bool second = display->frameIndex % uint32_t(every) == 1;
    std::atomic<Shot*>& slot = second ? s_pendingPair : s_pendingShot;
    if (slot.load())
        return;
    if (s_shotThread < 0)
    {
        s_shotThread = sceKernelCreateThread("screenshot", shotThread, 0x10000100, 0x10000, 0, 0, nullptr);
        if (s_shotThread < 0)
            return;
        sceKernelStartThread(s_shotThread, 0, nullptr);
    }
    const size_t bytes = size_t(DisplayStride) * DisplayHeight * 4;
    uint8_t* pixels = shotPixels();
    if (!pixels)
        return;
    memcpy(pixels, display->address, bytes);
    ++taken;
    Shot* shot = new Shot{ pixels, display->frameIndex };
    slot.store(shot);
}

void writeShot(const Shot& shot)
{
    char path[64];
    snprintf(path, sizeof(path), "ux0:data/NFSCVITA/shot_%05u.bmp", unsigned(shot.frame));
    FILE* f = fopen(path, "wb");
    for (int attempt = 0; !f && attempt < 4 && s_descriptorRelief && s_descriptorRelief(); ++attempt)
        f = fopen(path, "wb");
    if (!f)
    {
        static int s_failures = 0;
        if (s_failures++ < 4)
            logInfo("gxm: screenshot %s could not be opened", path);
        return;
    }
    const uint32_t w = DisplayWidth, h = DisplayHeight, row = w * 3, size = 54 + row * h;
    uint8_t header[54] = { 'B', 'M' };
    auto put32 = [&header](int at, uint32_t v) { memcpy(header + at, &v, 4); };
    put32(2, size);
    put32(10, 54);
    put32(14, 40);
    put32(18, w);
    put32(22, h);
    header[26] = 1;
    header[28] = 24;
    put32(34, row * h);
    fwrite(header, 1, sizeof(header), f);
    std::vector<uint8_t> line(row);
    const uint8_t* pixels = shot.pixels;
    for (uint32_t y = 0; y < h; ++y)
    {
        const uint8_t* src = pixels + size_t(h - 1 - y) * DisplayStride * 4;    // BMP rows bottom-up
        for (uint32_t x = 0; x < w; ++x)
        {
            line[x * 3 + 0] = src[x * 4 + 2];
            line[x * 3 + 1] = src[x * 4 + 1];
            line[x * 3 + 2] = src[x * 4 + 0];
        }
        fwrite(line.data(), 1, row, f);
    }
    fclose(f);
    logInfo("gxm: screenshot %s at %.1f s", path, double(sceKernelGetProcessTimeWide()) / 1.0e6);
}

void displayCallback(const void* data)
{
    const DisplayData* display = static_cast<const DisplayData*>(data);
    screenshot(display);
    const bool perfOn = perf::enabled();
    const bool timed = display->frameIndex && perfOn;
    const uint32_t start = perfOn ? perf::now() : 0;
    // The callback runs once the frame is rendered and the previous callback returned. Starting clearly after
    // that return, it starts at the GPU's completion of the frame.
    const bool startIsGpuDone = perfOn && int32_t(start - s_lastCallbackEnd) > int32_t(GpuDoneGapUs);
    if (timed)
    {
        perf::add(perf::GpuLatency, start - display->endSceneTime);
        if (startIsGpuDone && s_lastStartWasGpuDone)
        {
            const uint32_t gpuStart = later(later(display->endSceneTime, s_lastCallbackStart), s_secondLastCallbackEnd);
            perf::gpuBusy(start - gpuStart);
            timeline::span(timeline::KindGpu, gpuStart, start, display->frameIndex);
        }
    }
    SceDisplayFrameBuf frameBuffer;
    memset(&frameBuffer, 0, sizeof(frameBuffer));
    frameBuffer.size = sizeof(frameBuffer);
    frameBuffer.base = display->address;
    frameBuffer.pitch = DisplayStride;
    frameBuffer.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    frameBuffer.width = DisplayWidth;
    frameBuffer.height = DisplayHeight;
    // flip_hold (default on): every picture of a 30 fps frame stands two refreshes. The wait below counts from
    // the end of the last one, so after a frame that came a refresh late it ends one refresh after the picture is taken
    // and the next frame, if it is ready, replaces it after 16.7 ms: a long picture and a short one. Held one refresh
    // more, the late frame moves the grid by one refresh instead and the frames behind it are that much ahead.
    static const bool s_hold = Config::getBool("flip_hold", true);
    const bool counted = perfOn || s_hold;
    const uint32_t vcountBefore = counted ? uint32_t(sceDisplayGetVcount()) : 0;
    sceDisplaySetFrameBuf(&frameBuffer, SCE_DISPLAY_SETBUF_NEXTFRAME);
    sceDisplayWaitVblankStartMulti(display->vblanks ? display->vblanks : 1);
    if (s_hold && display->vblanks == 2 && ((uint32_t(sceDisplayGetVcount()) - vcountBefore) & 0xffff) == 1)
        sceDisplayWaitVblankStart();
    if (perfOn)
    {
        const uint32_t end = perf::now();
        // What the screen shows (timing_log, "flip:" every 10 s): the picture is taken at the refresh after
        // sceDisplaySetFrameBuf, so the refreshes between two of those are how long the earlier picture stood. The
        // hitch log's late presents are counted on the render thread, two queue places before this.
        {
            static uint32_t s_shown = 0, s_since = 0, s_stood[5] = {}, s_waited[4] = {}, s_gapUs = 0, s_count = 0;
            const uint32_t shown = (vcountBefore + 1) & 0xffff;
            const uint32_t stood = s_count || s_shown ? (shown - s_shown) & 0xffff : 2;
            const uint32_t waited = (uint32_t(sceDisplayGetVcount()) - vcountBefore) & 0xffff;
            s_shown = shown;
            ++s_stood[stood > 4 ? 4 : stood];
            ++s_waited[waited > 3 ? 3 : waited];
            s_gapUs += start - s_lastCallbackEnd < 1000000u ? start - s_lastCallbackEnd : 0;
            ++s_count;
            if (!s_since)
                s_since = end;
            if (end - s_since >= 10000000u)
            {
                logInfo("flip: 10 s, %u pictures; stood 1 / 2 / 3 / 4 or more refreshes (and 0): %u / %u / %u / %u (%u); "
                        "the wait ended 1 / 2 / 3 or more refreshes after its start (and 0): %u / %u / %u (%u); started "
                        "%.1f ms after the one before ended", s_count, s_stood[1], s_stood[2], s_stood[3], s_stood[4],
                        s_stood[0], s_waited[1], s_waited[2], s_waited[3], s_waited[0], s_gapUs / 1000.0 / s_count);
                for (uint32_t& n : s_stood)
                    n = 0;
                for (uint32_t& n : s_waited)
                    n = 0;
                s_gapUs = s_count = 0;
                s_since = end;
            }
        }
        if (timed)
        {
            perf::add(perf::FlipWait, end - start);
            timeline::span(timeline::KindFlip, start, end, display->frameIndex);
        }
        s_lastCallbackStart = start;
        s_secondLastCallbackEnd = s_lastCallbackEnd;
        s_lastCallbackEnd = end;
        s_lastStartWasGpuDone = startIsGpuDone;
    }
}

unsigned int resourceIndex(const SceGxmProgram* program, const char* name)
{
    const SceGxmProgramParameter* parameter = sceGxmProgramFindParameterByName(program, name);
    if (!parameter)
        fatal("shader parameter %s not found", name);
    return sceGxmProgramParameterGetResourceIndex(parameter);
}

}

struct Device::Impl
{
    // Core
    SceGxmContext*          context = nullptr;
    void*                   hostMem = nullptr;
    SceUID                  vdmRingUid = InvalidUid;
    SceUID                  vertexRingUid = InvalidUid;
    SceUID                  fragmentRingUid = InvalidUid;
    SceUID                  fragmentUsseRingUid = InvalidUid;
    SceGxmRenderTarget*     displayTarget = nullptr;

    // Display
    void*                   displayData[DisplayBuffers] = {};
    SceUID                  displayUid[DisplayBuffers] = { InvalidUid, InvalidUid, InvalidUid };
    SceGxmColorSurface      displaySurface[DisplayBuffers];
    SceGxmSyncObject*       displaySync[DisplayBuffers] = {};
    uint32_t                backBuffer = 0;
    uint32_t                frontBuffer = DisplayBuffers - 1;

    // Front image: master copy (host, guarded by layerLock) and GPU copies (render thread)
    LwMutex                 layerLock{"gxm_layer"};
    std::vector<uint16_t>   layerMaster;                    // WindowStride x MaxWindowHeight
    uint32_t                layerWidth = 0, layerHeight = 0;
    Rect                    layerStale[LayerBuffers] = {};  // master pixels not yet copied into each GPU copy
    void*                   layerData[LayerBuffers] = {};
    SceUID                  layerUid[LayerBuffers] = { InvalidUid, InvalidUid };
    SceGxmNotification      layerDone[LayerBuffers] = {};
    bool                    layerUsed[LayerBuffers] = {};
    uint32_t                layerNext = 0;

    // Shader patcher and programs
    SceGxmShaderPatcher*    patcher = nullptr;
    SceUID                  patcherBufferUid = InvalidUid;
    SceUID                  patcherVertexUsseUid = InvalidUid;
    SceUID                  patcherFragmentUsseUid = InvalidUid;
    SceGxmShaderPatcherId   blitVId = nullptr, blitFId = nullptr, clearVId = nullptr, clearFId = nullptr;
    SceGxmVertexProgram*    blitV = nullptr;
    SceGxmFragmentProgram*  blitF = nullptr;
    SceGxmVertexProgram*    clearV = nullptr;
    SceGxmFragmentProgram*  clearF = nullptr;
    const SceGxmProgramParameter* blitGammaParam = nullptr;
    const SceGxmProgramParameter* blitConsoleParam = nullptr;   // setting console_gamma
    // The same curve from a table (setting blit_table, default on; checked against blit_f inside one run with debug_ab:
    // at most 1 of 255 off): blitlut_f, a ring of tables, a new one per change.
    static const uint32_t CurveTables = 8;
    SceGxmShaderPatcherId   blitTableFId = nullptr;
    SceGxmFragmentProgram*  blitTableF = nullptr;
    uint8_t*                curveTables = nullptr;
    SceUID                  curveTablesUid = InvalidUid;
    uint32_t                curveNext = 0, curveBits = 0;
    bool                    curveValid = false;
    SceGxmTexture           curveTexture;
    uint32_t                blitTableTextureUnit = 0, blitTableCurveUnit = 0;
    void                    bindBlit();
    bool                    blitTableOn = false;    // setting blit_table
    bool                    blitAb = false;         // debug_ab=blit / both: the other path every second 150 frames
    bool                    blitTableNow = false;   // the path bindBlit chose for this frame
    uint32_t                blitFrame = 0;          // the frame being presented
    const SceGxmProgramParameter* clearColorParam = nullptr;
    unsigned int            blitTextureUnit = 0;

    // Static geometry
    uint16_t*               indices = nullptr;              // 0, 1, 2, 3
    SceUID                  indicesUid = InvalidUid;
    QuadVertex*             quadRing = nullptr;
    SceUID                  quadRingUid = InvalidUid;
    uint32_t                quadNext = 0;

    // The present waiting for the render thread; writeFront grows its area until it is taken.
    struct Present
    {
        uint32_t    width, height;  // window size of the image
        Rect        area;           // valid area of the image
    };
    Mutex                   jobLock{"gxm_jobs", false};
    CondVar                 jobReady{"gxm_ready", jobLock};
    bool                    pending = false;
    Present                 pendingPresent = {};
    Rect                    layerValid = {};            // valid area of the front image of the current window
    std::atomic<uint32_t>   gammaBits{0x3f800000};      // float

    // Direct3D frames: recorded on the game thread, queued (at most one per slot) for the render thread.
    FrameRenderer           frames;
    render::Frame*          frameJobs[FrameRenderer::Slots] = {};
    uint32_t                frameJobFirst = 0, frameJobCount = 0;
    bool                    frameShown = false;         // the display shows a Direct3D frame, not the layer

    // Render thread
    Thread*                 thread = nullptr;
    volatile bool           running = false;
    uint32_t                endSceneTime = 0;
    uint32_t                presentIndex = 0;           // game presents shown so far
    uint32_t                queueUs = 0;                // render thread: display queue wait of the current present
    std::string             programList;                // usePrograms path
    Present                 shown = {};                 // image last presented

    bool initCore();
    bool initSurfaces();
    bool initPrograms();
    bool initBuffers();

    static int threadEntry(void* self);
    void run();
    void present(const Present& image, uint32_t frameIndex);
    void presentFrame(const render::Frame& frame, uint32_t frameIndex);
    int  updateLayer(uint32_t width, uint32_t height);
    void drawQuad(const Rect& display, float u0, float v0, float u1, float v1, const SceGxmTexture* texture,
                  bool textured);
    void queueDisplay(uint32_t vblanks, uint32_t frameIndex);
};

// ---- Initialisation ------------------------------------------------------------------------------------------------

bool Device::Impl::initCore()
{
    SceGxmInitializeParams init;
    memset(&init, 0, sizeof(init));
    init.flags = 0;
    init.displayQueueMaxPendingCount = 2;
    init.displayQueueCallback = &displayCallback;
    init.displayQueueCallbackDataSize = sizeof(DisplayData);
    // gxm_parameter_buffer_mb (test setting, default 16 = SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE): a scene whose
    // transformed geometry overflows the parameter buffer is rendered in parts (partial renders, each storing and
    // reloading the whole surface).
    const int parameterMb = std::max(4, std::min(64, Config::getInt("gxm_parameter_buffer_mb", 16)));
    init.parameterBufferSize = uint32_t(parameterMb) << 20;
    if (parameterMb != 16)
        logInfo("gxm: parameter buffer %d MB", parameterMb);
    int result = sceGxmInitialize(&init);
    if (result < 0)
    {
        logError("sceGxmInitialize failed: 0x%08x", result);
        return false;
    }

    hostMem = malloc(SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE);
    if (!hostMem)
        fatal("out of memory for the GXM context");
    void* vdmRing = gpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_NC_RW, SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE, 4, SCE_GXM_MEMORY_ATTRIB_READ, &vdmRingUid);
    void* vertexRing = gpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_NC_RW, SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE, 4, SCE_GXM_MEMORY_ATTRIB_READ, &vertexRingUid);
    void* fragmentRing = gpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_NC_RW, SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE, 4, SCE_GXM_MEMORY_ATTRIB_READ, &fragmentRingUid);
    unsigned int fragmentUsseOffset = 0;
    void* fragmentUsseRing = gpuUsseAlloc(SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE, &fragmentUsseRingUid, &fragmentUsseOffset, false);

    SceGxmContextParams params;
    memset(&params, 0, sizeof(params));
    params.hostMem = hostMem;
    params.hostMemSize = SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE;
    params.vdmRingBufferMem = vdmRing;
    params.vdmRingBufferMemSize = SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE;
    params.vertexRingBufferMem = vertexRing;
    params.vertexRingBufferMemSize = SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE;
    params.fragmentRingBufferMem = fragmentRing;
    params.fragmentRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE;
    params.fragmentUsseRingBufferMem = fragmentUsseRing;
    params.fragmentUsseRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE;
    params.fragmentUsseRingBufferOffset = fragmentUsseOffset;
    result = sceGxmCreateContext(&params, &context);
    if (result < 0)
    {
        logError("sceGxmCreateContext failed: 0x%08x", result);
        return false;
    }

    SceGxmRenderTargetParams target;
    memset(&target, 0, sizeof(target));
    target.flags = 0;
    target.width = DisplayWidth;
    target.height = DisplayHeight;
    target.scenesPerFrame = 1;
    target.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
    target.multisampleLocations = 0;
    target.driverMemBlock = InvalidUid;
    result = sceGxmCreateRenderTarget(&target, &displayTarget);
    if (result < 0)
    {
        logError("sceGxmCreateRenderTarget failed: 0x%08x", result);
        return false;
    }
    return true;
}

bool Device::Impl::initSurfaces()
{
    for (uint32_t i = 0; i < DisplayBuffers; ++i)
    {
        displayData[i] = gpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, DisplayStride * DisplayHeight * 4,
                                  SCE_GXM_COLOR_SURFACE_ALIGNMENT, SCE_GXM_MEMORY_ATTRIB_RW, &displayUid[i]);
        memset(displayData[i], 0, DisplayStride * DisplayHeight * 4);
        int result = sceGxmColorSurfaceInit(&displaySurface[i], SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
                                            SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
                                            DisplayWidth, DisplayHeight, DisplayStride, displayData[i]);
        if (result < 0)
        {
            logError("sceGxmColorSurfaceInit failed: 0x%08x", result);
            return false;
        }
        result = sceGxmSyncObjectCreate(&displaySync[i]);
        if (result < 0)
        {
            logError("sceGxmSyncObjectCreate failed: 0x%08x", result);
            return false;
        }
    }

    // Front image: 565, read by the present pass.
    layerMaster.assign(WindowStride * MaxWindowHeight, 0);
    for (uint32_t i = 0; i < LayerBuffers; ++i)
    {
        layerData[i] = gpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, WindowStride * MaxWindowHeight * 2,
                                SCE_GXM_TEXTURE_ALIGNMENT, SCE_GXM_MEMORY_ATTRIB_READ, &layerUid[i]);
        memset(layerData[i], 0, WindowStride * MaxWindowHeight * 2);
    }
    return true;
}

bool Device::Impl::initPrograms()
{
    void* patcherBuffer = gpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_NC_RW, PatcherBufferSize, 4, SCE_GXM_MEMORY_ATTRIB_RW, &patcherBufferUid);
    unsigned int vertexUsseOffset = 0, fragmentUsseOffset = 0;
    void* vertexUsse = gpuUsseAlloc(PatcherUsseSize, &patcherVertexUsseUid, &vertexUsseOffset, true);
    void* fragmentUsse = gpuUsseAlloc(PatcherUsseSize, &patcherFragmentUsseUid, &fragmentUsseOffset, false);

    SceGxmShaderPatcherParams params;
    memset(&params, 0, sizeof(params));
    params.hostAllocCallback = &patcherHostAlloc;
    params.hostFreeCallback = &patcherHostFree;
    params.bufferMem = patcherBuffer;
    params.bufferMemSize = PatcherBufferSize;
    params.vertexUsseMem = vertexUsse;
    params.vertexUsseMemSize = PatcherUsseSize;
    params.vertexUsseOffset = vertexUsseOffset;
    params.fragmentUsseMem = fragmentUsse;
    params.fragmentUsseMemSize = PatcherUsseSize;
    params.fragmentUsseOffset = fragmentUsseOffset;
    int result = sceGxmShaderPatcherCreate(&params, &patcher);
    if (result < 0)
    {
        logError("sceGxmShaderPatcherCreate failed: 0x%08x", result);
        return false;
    }

    auto registerProgram = [this](const unsigned char* data, SceGxmShaderPatcherId* id, const char* name) -> const SceGxmProgram*
    {
        const SceGxmProgram* program = reinterpret_cast<const SceGxmProgram*>(data);
        int r = sceGxmProgramCheck(program);
        if (r < 0)
            fatal("shader %s is invalid: 0x%08x", name, r);
        r = sceGxmShaderPatcherRegisterProgram(patcher, program, id);
        if (r < 0)
            fatal("registering shader %s failed: 0x%08x", name, r);
        return program;
    };
    const SceGxmProgram* blitVProgram = registerProgram(shader_blit_v, &blitVId, "blit_v");
    const SceGxmProgram* blitFProgram = registerProgram(shader_blit_f, &blitFId, "blit_f");
    const SceGxmProgram* blitTableFProgram = registerProgram(shader_blitlut_f, &blitTableFId, "blitlut_f");
    const SceGxmProgram* clearVProgram = registerProgram(shader_clear_v, &clearVId, "clear_v");
    const SceGxmProgram* clearFProgram = registerProgram(shader_clear_f, &clearFId, "clear_f");

    // Vertex layout mirrors QuadVertex.
    SceGxmVertexAttribute quadAttributes[2];
    quadAttributes[0] = { 0, 0, SCE_GXM_ATTRIBUTE_FORMAT_F32, 2, uint16_t(resourceIndex(blitVProgram, "aPosition")) };
    quadAttributes[1] = { 0, 8, SCE_GXM_ATTRIBUTE_FORMAT_F32, 2, uint16_t(resourceIndex(blitVProgram, "aTexCoord")) };
    SceGxmVertexStream quadStream = { sizeof(QuadVertex), SCE_GXM_INDEX_SOURCE_INDEX_16BIT };
    result = sceGxmShaderPatcherCreateVertexProgram(patcher, blitVId, quadAttributes, 2, &quadStream, 1, &blitV);
    if (result < 0)
    {
        logError("blit vertex program creation failed: 0x%08x", result);
        return false;
    }
    result = sceGxmShaderPatcherCreateFragmentProgram(patcher, blitFId, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                      SCE_GXM_MULTISAMPLE_NONE, nullptr, blitVProgram, &blitF);
    if (result < 0)
    {
        logError("blit fragment program creation failed: 0x%08x", result);
        return false;
    }
    const std::string ab = Config::getString("debug_ab", "");
    blitAb = ab == "blit" || ab == "both";
    blitTableOn = Config::getBool("blit_table", true);
    if (blitTableOn || blitAb)
    {
        result = sceGxmShaderPatcherCreateFragmentProgram(patcher, blitTableFId, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                          SCE_GXM_MULTISAMPLE_NONE, nullptr, blitVProgram, &blitTableF);
        if (result < 0)
        {
            logError("blit table fragment program creation failed: 0x%08x", result);
            blitTableF = nullptr;
        }
        blitTableTextureUnit = resourceIndex(blitTableFProgram, "uTexture");
        blitTableCurveUnit = resourceIndex(blitTableFProgram, "uCurve");
    }
    blitTextureUnit = resourceIndex(blitFProgram, "uTexture");
    blitGammaParam = sceGxmProgramFindParameterByName(blitFProgram, "uInvGamma");
    blitConsoleParam = sceGxmProgramFindParameterByName(blitFProgram, "uConsole");

    SceGxmVertexAttribute clearAttribute = { 0, 0, SCE_GXM_ATTRIBUTE_FORMAT_F32, 2, uint16_t(resourceIndex(clearVProgram, "aPosition")) };
    result = sceGxmShaderPatcherCreateVertexProgram(patcher, clearVId, &clearAttribute, 1, &quadStream, 1, &clearV);
    if (result < 0)
    {
        logError("clear vertex program creation failed: 0x%08x", result);
        return false;
    }
    result = sceGxmShaderPatcherCreateFragmentProgram(patcher, clearFId, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                      SCE_GXM_MULTISAMPLE_NONE, nullptr, clearVProgram, &clearF);
    if (result < 0)
    {
        logError("clear fragment program creation failed: 0x%08x", result);
        return false;
    }
    clearColorParam = sceGxmProgramFindParameterByName(clearFProgram, "uColor");
    if (!clearColorParam || !blitGammaParam || !blitConsoleParam)
    {
        logError("shader uniforms not found");
        return false;
    }
    return true;
}

bool Device::Impl::initBuffers()
{
    indices = static_cast<uint16_t*>(gpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_NC_RW, sizeof(uint16_t) * 4, 4,
                                              SCE_GXM_MEMORY_ATTRIB_READ, &indicesUid));
    for (uint16_t i = 0; i < 4; ++i)
        indices[i] = i;
    quadRing = static_cast<QuadVertex*>(gpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_NC_RW, sizeof(QuadVertex) * QuadRingVertices, 4,
                                                 SCE_GXM_MEMORY_ATTRIB_READ, &quadRingUid));

    curveTables = static_cast<uint8_t*>(gpuAlloc(SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_NC_RW, 256 * CurveTables, 16,
                                                 SCE_GXM_MEMORY_ATTRIB_READ, &curveTablesUid));

    // Notification words: one per GPU copy of the front image. Values start at 1, so zero never matches.
    volatile unsigned int* notifications = sceGxmGetNotificationRegion();
    for (uint32_t i = 0; i < LayerBuffers; ++i)
    {
        layerDone[i].address = notifications + i;
        *layerDone[i].address = 0;
        layerDone[i].value = 0;
    }
    return true;
}

// ---- Render thread -------------------------------------------------------------------------------------------------

// The calling thread's CPU time in microseconds.
static uint64_t threadClocks()
{
    SceKernelThreadInfo info;
    info.size = sizeof(info);
    return sceKernelGetThreadInfo(sceKernelGetThreadId(), &info) < 0 ? 0 : info.runClocks;
}

// delay_probe (src/nfsc/display_thread.cpp): the render thread spins this long before each Direct3D frame.
}}
namespace pf { std::atomic<int> g_probeRenderUs{0}; }
namespace pf { namespace gxm {

int Device::Impl::threadEntry(void* self)
{
    if (perf::enabled())
        perf::trackThread("render");
    // sampler=on, sampler_thread=render: profile this thread instead of the game thread.
    if (Config::getBool("sampler", false) && strcmp(Config::getString("sampler_thread", "game"), "render") == 0)
        sampler::retarget(sceKernelGetThreadId());
    static_cast<Impl*>(self)->run();
    return 0;
}

void Device::Impl::run()
{
    while (true)
    {
        Present image;
        bool queued = false;
        render::Frame* frame = nullptr;
        {
            LockGuard guard(jobLock);
            while (running && !pending && !frameJobCount)
            {
                if (ime::pending() && !frameShown)
                {
                    // A system dialog needs frames even while the game presents none.
                    if (!jobReady.waitFor(DialogRefreshMs) && !pending)
                        break;
                }
                else
                {
                    jobReady.wait();
                }
            }
            if (!running)
                break;
            if (frameJobCount)
            {
                // Direct3D frames first, in order; a layer present waits for them.
                frame = frameJobs[frameJobFirst];
                frameJobFirst = (frameJobFirst + 1) % FrameRenderer::Slots;
                --frameJobCount;
                queued = true;
            }
            else
            {
                if (!running)
                    break;
                queued = pending;
                image = queued ? pendingPresent : shown;
                pending = false;
            }
        }

        if (frame)
            if (const int spin = g_probeRenderUs.load(std::memory_order_relaxed))
            {
                const uint32_t t0 = perf::now();
                while (int32_t(perf::now() - t0) < spin)
                    ;
            }
        const bool timed = perf::timed() && queued;
        const uint32_t start = timed ? perf::now() : 0;
        const uint32_t index = frame ? frame->index : 0;
        queueUs = 0;
        const bool parts = timed && perf::hitch();
        const uint64_t cpuStart = parts ? threadClocks() : 0;
        if (frame && frame->resolve)
        {
            frame->resolve(*frame);
            corelendNote();
            if (parts)
                perf::renderPart(perf::RenderResolve, perf::now() - start);
        }
        uint32_t calls = 0, triangles = 0;
        if (frame && timed && perf::enabled())
        {
            // Counted before the frame is drawn: its slot may be reused once the GPU is done.
            calls = frame->drawCount;
            for (uint32_t i = 0; i < frame->drawCount; ++i)
            {
                const render::DrawCall& d = frame->draws[i];
                triangles += d.state.primitive == render::PrimitiveTriangles ? d.count / 3 : d.count > 2 ? d.count - 2 : 0;
            }
        }
        if (frame)
            presentFrame(*frame, ++presentIndex);
        else
            present(image, queued ? ++presentIndex : 0);
        if (parts)
            perf::renderPart(perf::RenderCpu, uint32_t(threadClocks() - cpuStart));
        if (timed)
        {
            const uint32_t renderEnd = perf::now();
            const uint32_t renderUs = renderEnd - start;
            perf::add(perf::Render, renderUs);
            timeline::span(timeline::KindRender, start, renderEnd, index);
            perf::framePresented(index, renderUs, queueUs, calls, triangles);
        }
        else if (queued && perf::frameObserved())
        {
            perf::framePresented(index, 0, 0, 0, 0);
        }
    }
}

// Next 4 vertices of the quad ring for a display rectangle.
static void quad(QuadVertex* v, const Rect& r, float u0, float v0, float u1, float v1)
{
    const float x0 = float(r.x0) * 2.0f / DisplayWidth - 1.0f;
    const float x1 = float(r.x1) * 2.0f / DisplayWidth - 1.0f;
    const float y0 = 1.0f - float(r.y0) * 2.0f / DisplayHeight;
    const float y1 = 1.0f - float(r.y1) * 2.0f / DisplayHeight;
    v[0] = { x0, y0, u0, v0 };
    v[1] = { x1, y0, u1, v0 };
    v[2] = { x0, y1, u0, v1 };
    v[3] = { x1, y1, u1, v1 };
}

void Device::Impl::drawQuad(const Rect& display, float u0, float v0, float u1, float v1, const SceGxmTexture* texture,
                            bool textured)
{
    if (quadNext + 4 > QuadRingVertices)
        quadNext = 0;
    QuadVertex* v = quadRing + quadNext;
    quadNext += 4;
    quad(v, display, u0, v0, u1, v1);
    if (textured)
        sceGxmSetFragmentTexture(context, blitTableNow ? blitTableTextureUnit : blitTextureUnit, texture);
    sceGxmSetVertexStream(context, 0, v);
    sceGxmDraw(context, SCE_GXM_PRIMITIVE_TRIANGLE_STRIP, SCE_GXM_INDEX_FORMAT_U16, indices, 4);
}

// Copies the stale part of the master image into the next GPU copy; returns its index.
int Device::Impl::updateLayer(uint32_t width, uint32_t height)
{
    const int index = int(layerNext);
    layerNext = (layerNext + 1) % LayerBuffers;
    if (layerUsed[index])
        sceGxmNotificationWait(&layerDone[index]);
    uint16_t* out = static_cast<uint16_t*>(layerData[index]);
    LwLockGuard guard(layerLock);
    Rect& stale = layerStale[index];
    if (!stale.empty())
    {
        const int x0 = stale.x0, x1 = stale.x1 < int(width) ? stale.x1 : int(width);
        const int y1 = stale.y1 < int(height) ? stale.y1 : int(height);
        for (int y = stale.y0; y < y1 && x0 < x1; ++y)
            memcpy(out + y * WindowStride + x0, &layerMaster[y * WindowStride + x0], size_t(x1 - x0) * 2);
        stale = Rect{};
    }
    return index;
}

// Shows the valid area of the front image in its window rectangle, through the gamma table; the rest is black.
void Device::Impl::present(const Present& image, uint32_t frameIndex)
{
    frameShown = false;
    blitFrame = frameIndex;
    const bool showLayer = !image.area.empty() && image.width && image.height;
    const int layerBuffer = showLayer ? updateLayer(image.width, image.height) : -1;
    const Rect box = Device::windowRect(image.width, image.height);
    const bool fullImage = showLayer && image.area.x0 <= 0 && image.area.y0 <= 0
                        && image.area.x1 >= int(image.width) && image.area.y1 >= int(image.height);

    sceGxmBeginScene(context, 0, displayTarget, nullptr, nullptr, displaySync[backBuffer], &displaySurface[backBuffer], nullptr);
    sceGxmSetViewportEnable(context, SCE_GXM_VIEWPORT_ENABLED);
    sceGxmSetViewport(context, 0.5f * DisplayWidth, 0.5f * DisplayWidth, 0.5f * DisplayHeight, -0.5f * DisplayHeight, 0.0f, 1.0f);
    sceGxmSetRegionClip(context, SCE_GXM_REGION_CLIP_NONE, 0, 0, DisplayWidth - 1, DisplayHeight - 1);
    sceGxmSetCullMode(context, SCE_GXM_CULL_NONE);
    sceGxmSetFrontDepthFunc(context, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(context, SCE_GXM_DEPTH_WRITE_DISABLED);

    if (!fullImage || box.x0 > 0 || box.y0 > 0)
    {
        static const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        sceGxmSetVertexProgram(context, clearV);
        sceGxmSetFragmentProgram(context, clearF);
        void* uniforms = nullptr;
        sceGxmReserveFragmentDefaultUniformBuffer(context, &uniforms);
        sceGxmSetUniformDataF(uniforms, clearColorParam, 0, 4, black);
        if (!fullImage)
        {
            drawQuad(Rect{ 0, 0, DisplayWidth, DisplayHeight }, 0, 0, 0, 0, nullptr, false);
        }
        else
        {
            const Rect bars[2] = { box.x0 > 0 ? Rect{ 0, 0, box.x0, DisplayHeight } : Rect{ 0, 0, DisplayWidth, box.y0 },
                                   box.x0 > 0 ? Rect{ box.x1, 0, DisplayWidth, DisplayHeight } : Rect{ 0, box.y1, DisplayWidth, DisplayHeight } };
            for (const Rect& bar : bars)
                drawQuad(bar, 0, 0, 0, 0, nullptr, false);
        }
    }

    if (showLayer)
    {
        bindBlit();
        // Scaled windows are filtered; a window shown 1:1 (960x544) is copied texel for texel.
        const SceGxmTextureFilter filter = (box.x1 - box.x0 == int(image.width) && box.y1 - box.y0 == int(image.height))
                                         ? SCE_GXM_TEXTURE_FILTER_POINT : SCE_GXM_TEXTURE_FILTER_LINEAR;
        SceGxmTexture texture;
        sceGxmTextureInitLinearStrided(&texture, layerData[layerBuffer], SCE_GXM_TEXTURE_FORMAT_U5U6U5_RGB,
                                       image.width, image.height, WindowStride * 2);
        sceGxmTextureSetMinFilter(&texture, filter);
        sceGxmTextureSetMagFilter(&texture, filter);
        const Rect& layer = image.area;
        const float sx = float(box.x1 - box.x0) / float(image.width);
        const float sy = float(box.y1 - box.y0) / float(image.height);
        const Rect area = { box.x0 + int(float(layer.x0) * sx + 0.5f), box.y0 + int(float(layer.y0) * sy + 0.5f),
                            box.x0 + int(float(layer.x1) * sx + 0.5f), box.y0 + int(float(layer.y1) * sy + 0.5f) };
        drawQuad(area, float(layer.x0) / float(image.width), float(layer.y0) / float(image.height),
                 float(layer.x1) / float(image.width), float(layer.y1) / float(image.height), &texture, true);

        layerUsed[layerBuffer] = true;
        layerDone[layerBuffer].value++;
        sceGxmEndScene(context, nullptr, &layerDone[layerBuffer]);
    }
    else
    {
        sceGxmEndScene(context, nullptr, nullptr);
    }
    if (perf::enabled())
        endSceneTime = perf::now();
    shown = image;

    // A running system dialog is drawn over the finished image.
    if (ime::prepareFrame())
        ime::drawFrame(displayData[backBuffer], DisplayWidth, DisplayHeight, DisplayStride, displaySync[backBuffer]);
    queueDisplay(1, frameIndex);
}

// The blit's programs with the console curve and the gamma: from the table, or computed per pixel (blit_table=off).
void Device::Impl::bindBlit()
{
    sceGxmSetVertexProgram(context, blitV);
    const uint32_t bits = gammaBits.load();
    float gamma;
    memcpy(&gamma, &bits, sizeof(gamma));
    const float invGamma = gamma > 0.0f ? 1.0f / gamma : 1.0f;
    blitTableNow = blitTableF && (blitTableOn != (blitAb && (((blitFrame + 75) / 150) & 1)));
    if (!blitTableNow)
    {
        sceGxmSetFragmentProgram(context, blitF);
        void* uniforms = nullptr;
        sceGxmReserveFragmentDefaultUniformBuffer(context, &uniforms);
        sceGxmSetUniformDataF(uniforms, blitGammaParam, 0, 1, &invGamma);
        sceGxmSetUniformDataF(uniforms, blitConsoleParam, 0, 1, &consoleGamma());
        return;
    }
    if (!curveValid || curveBits != bits)
    {
        // The GPU may still read the last frames' tables: the next one of the ring.
        uint8_t* const table = curveTables + 256 * (curveNext++ % CurveTables);
        for (int i = 0; i < 256; ++i)
        {
            // As blit_f.cg.
            const float x = float(i) / 255.0f;
            const float t = std::min(1.0f, x * 6.56649f + 0.311465f);
            const float low = x * 0.541901f, high = powf(x, 1.13465f) * (1.0f - exp2f(x * -13.5305f));
            const float c = x + (low + (high - low) * t - x) * consoleGamma();
            table[i] = uint8_t(std::min(255.0f, std::max(0.0f, powf(c, invGamma) * 255.0f + 0.5f)));
        }
        sceGxmTextureInitLinear(&curveTexture, table, SCE_GXM_TEXTURE_FORMAT_U8_RRRR, 256, 1, 0);
        sceGxmTextureSetMinFilter(&curveTexture, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetMagFilter(&curveTexture, SCE_GXM_TEXTURE_FILTER_LINEAR);
        sceGxmTextureSetUAddrMode(&curveTexture, SCE_GXM_TEXTURE_ADDR_CLAMP);
        sceGxmTextureSetVAddrMode(&curveTexture, SCE_GXM_TEXTURE_ADDR_CLAMP);
        curveBits = bits;
        curveValid = true;
    }
    sceGxmSetFragmentProgram(context, blitTableF);
    sceGxmSetFragmentTexture(context, blitTableCurveUnit, &curveTexture);
}

// A frame with a scene that clears or tests depth (3D).
static bool usesDepth(const render::Frame& frame)
{
    for (uint32_t i = 0; i < frame.sceneCount; ++i)
    {
        const render::Scene& scene = frame.scenes[i];
        if (!scene.target.depth)
            continue;
        if (scene.depthCleared)
            return true;
        for (uint32_t n = 0; n < scene.drawCount; ++n)
            if (frame.draws[scene.firstDraw + n].state.depthEnable)
                return true;
    }
    return false;
}

// A Direct3D frame: its scenes, then (for a back buffer drawn offscreen, or when nothing drew the back buffer) a scene
// that shows the offscreen back buffer in its window rectangle or black.
void Device::Impl::presentFrame(const render::Frame& frame, uint32_t frameIndex)
{
    frameShown = true;
    blitFrame = frameIndex;
    gputime::beginFrame(frame.index);
    // A stretched back buffer without gamma and without the console curve can be drawn to the display directly.
    // (Before 2026-12-09 the console curve was not checked: Brightness exactly in the middle, ramp = identity, skipped
    // it and the picture jumped brighter there than on either side.)
    const Rect box = Device::windowRect(frame.width, frame.height);
    const bool stretched = box.x0 == 0 && box.y0 == 0 && box.x1 == DisplayWidth && box.y1 == DisplayHeight;
    // A frame at the display's size is drawn into the display buffer, which keeps what an earlier frame left. The
    // game's frames without depth (movies, loading and other 2D-only screens) cover the 4:3 part only: the display
    // buffer is cleared black first.
    if (frame.width == DisplayWidth && frame.height == DisplayHeight && !usesDepth(frame))
    {
        sceGxmBeginScene(context, 0, displayTarget, nullptr, nullptr, displaySync[backBuffer], &displaySurface[backBuffer],
                         nullptr);
        sceGxmSetViewportEnable(context, SCE_GXM_VIEWPORT_ENABLED);
        sceGxmSetViewport(context, 0.5f * DisplayWidth, 0.5f * DisplayWidth, 0.5f * DisplayHeight, -0.5f * DisplayHeight,
                          0.0f, 1.0f);
        sceGxmSetRegionClip(context, SCE_GXM_REGION_CLIP_NONE, 0, 0, DisplayWidth - 1, DisplayHeight - 1);
        sceGxmSetCullMode(context, SCE_GXM_CULL_NONE);
        sceGxmSetFrontDepthFunc(context, SCE_GXM_DEPTH_FUNC_ALWAYS);
        sceGxmSetFrontDepthWriteEnable(context, SCE_GXM_DEPTH_WRITE_DISABLED);
        static const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        sceGxmSetVertexProgram(context, clearV);
        sceGxmSetFragmentProgram(context, clearF);
        void* uniforms = nullptr;
        sceGxmReserveFragmentDefaultUniformBuffer(context, &uniforms);
        sceGxmSetUniformDataF(uniforms, clearColorParam, 0, 4, black);
        drawQuad(Rect{ 0, 0, DisplayWidth, DisplayHeight }, 0, 0, 0, 0, nullptr, false);
        sceGxmEndScene(context, nullptr, nullptr);
    }
    // The frame is not read after drawFrame: its last scene may let the game thread reuse it.
    const FrameRenderer::Shown drawn =
        frames.drawFrame(frame, &displaySurface[backBuffer], displaySync[backBuffer], stretched && gammaBits.load() == 0x3f800000 && consoleGamma() == 0.0f);
        corelendNote();
    if (drawn.presentScene)
    {
        sceGxmBeginScene(context, 0, displayTarget, nullptr, nullptr, displaySync[backBuffer], &displaySurface[backBuffer],
                         nullptr);
        sceGxmSetViewportEnable(context, SCE_GXM_VIEWPORT_ENABLED);
        sceGxmSetViewport(context, 0.5f * DisplayWidth, 0.5f * DisplayWidth, 0.5f * DisplayHeight, -0.5f * DisplayHeight,
                          0.0f, 1.0f);
        sceGxmSetRegionClip(context, SCE_GXM_REGION_CLIP_NONE, 0, 0, DisplayWidth - 1, DisplayHeight - 1);
        sceGxmSetCullMode(context, SCE_GXM_CULL_NONE);
        sceGxmSetFrontDepthFunc(context, SCE_GXM_DEPTH_FUNC_ALWAYS);
        sceGxmSetFrontDepthWriteEnable(context, SCE_GXM_DEPTH_WRITE_DISABLED);
        static const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        sceGxmSetVertexProgram(context, clearV);
        sceGxmSetFragmentProgram(context, clearF);
        void* uniforms = nullptr;
        sceGxmReserveFragmentDefaultUniformBuffer(context, &uniforms);
        sceGxmSetUniformDataF(uniforms, clearColorParam, 0, 4, black);
        drawQuad(Rect{ 0, 0, DisplayWidth, DisplayHeight }, 0, 0, 0, 0, nullptr, false);
        if (drawn.offscreen)
        {
            bindBlit();
            SceGxmTexture texture = drawn.texture;
            sceGxmTextureSetMinFilter(&texture, SCE_GXM_TEXTURE_FILTER_LINEAR);
            sceGxmTextureSetMagFilter(&texture, SCE_GXM_TEXTURE_FILTER_LINEAR);
            drawQuad(box, 0, 0, 1, 1, &texture, true);
        }
        gputime::endScene(context, drawn.done, DisplayWidth, DisplayHeight, drawn.offscreen ? 2 : 1, false, true);
    }
    if (perf::enabled())
        endSceneTime = perf::now();
    shown = Present{};
    if (ime::prepareFrame())
        ime::drawFrame(displayData[backBuffer], DisplayWidth, DisplayHeight, DisplayStride, displaySync[backBuffer]);
    queueDisplay(drawn.vblanks, frameIndex);
}

void Device::Impl::queueDisplay(uint32_t vblanks, uint32_t frameIndex)
{
    sceGxmPadHeartbeat(&displaySurface[backBuffer], displaySync[backBuffer]);
    DisplayData data;
    data.address = displayData[backBuffer];
    data.vblanks = vblanks;
    data.frameIndex = frameIndex;
    data.endSceneTime = endSceneTime;
    const bool timed = frameIndex && perf::timed();
    const uint32_t start = timed ? perf::now() : 0;
    const int result = sceGxmDisplayQueueAddEntry(displaySync[frontBuffer], displaySync[backBuffer], &data);
    if (result < 0)
        fatal("sceGxmDisplayQueueAddEntry failed: 0x%08x", result);
    if (timed)
    {
        const uint32_t queueEnd = perf::now();
        queueUs = queueEnd - start;
        perf::add(perf::QueueWait, queueUs);
        timeline::span(timeline::KindQueueWait, start, queueEnd, frameIndex);
    }
    frontBuffer = backBuffer;
    backBuffer = (backBuffer + 1) % DisplayBuffers;
}

// ---- Device --------------------------------------------------------------------------------------------------------

Device& Device::get()
{
    static Device device;
    return device;
}

Device::Device()
    :   m_impl(nullptr)
{
}

Device::~Device()
{
}

// ---- core lending (platform/corelend.h) --------------------------------------------------------------------------

namespace
{

Thread*     s_lendThread = nullptr;
LwMutex     s_lendLock("render_lend");
bool        s_lent = false;
unsigned    s_lends = 0, s_returns = 0;

std::atomic<unsigned> s_lendOnGameCore{0}, s_lendNotes{0};

void corelendSetup(Thread* thread)
{
    // Without core 3 the Direct3D queue thread shares core 1 and the layout was not measured: off there.
    // Measured 2026-12-27 (same Quick Race entry, on / off / on / off): 2 and 1 presents of 70 ms and more at the race
    // launch against 19 and 23; frames at the launch at most ~80 ms against ~103.
    const bool on = Config::getBool("render_lend", true) && cores::hasCore3()
                 && cores::core(cores::Game) != cores::renderCore();
    logInfo("gxm: render_lend %s: the render thread %s core %d while the game thread waits for the display call",
            on ? "on" : "off", on ? "moves to" : "does not use", cores::core(cores::Game));
    if (on)
        s_lendThread = thread;
}

}

// Render thread, after a frame's resolve and after its draw: which core it is on (the share goes into the log line).
static void corelendNote()
{
    if (!s_lendThread)
        return;
    s_lendNotes.fetch_add(1, std::memory_order_relaxed);
    if (sceKernelGetCpuId() == cores::core(cores::Game))
        s_lendOnGameCore.fetch_add(1, std::memory_order_relaxed);
}

}}

namespace pf { namespace corelend
{

using namespace pf::gxm;

void lend(bool on)
{
    if (!s_lendThread)
        return;
    s_lendLock.lock();
    // The game thread's core alone, not both: with both allowed the kernel left the thread standing by on core 1 and
    // nothing changed (runs lend1 / lend0: 26 against 27 slow presents); a mask without its core moves it at once.
    if (s_lent != on && s_lendThread->setCpuMask(on ? cores::mask(cores::Game) : cores::renderMask()))
    {
        s_lent = on;
        ++(on ? s_lends : s_returns);
    }
    s_lendLock.unlock();
}

void counts(unsigned& lends, unsigned& onGameCorePerMille)
{
    s_lendLock.lock();
    lends = s_lends;
    onGameCorePerMille = s_lendOnGameCore.exchange(0) * 1000u / std::max(1u, s_lendNotes.exchange(0));
    s_lends = s_returns = 0;
    s_lendLock.unlock();
}

}}

namespace pf { namespace gxm {

bool Device::init()
{
    if (m_impl)
        return true;
    m_impl = new Impl();
    if (!m_impl->initCore() || !m_impl->initSurfaces() || !m_impl->initPrograms() || !m_impl->initBuffers()
        || !m_impl->frames.init(m_impl->context, m_impl->patcher, sceGxmGetNotificationRegion()))
    {
        shutdown();
        return false;
    }

    gputime::init(sceGxmGetNotificationRegion());
    m_impl->running = true;
    // render_priority (default 65): just below the overlapped display thread (64, same core: display_thread.cpp), which
    // it preempted before, and still above the Direct3D queue thread (70, on core 1 without core 3) and every guest
    // thread (72 and lower priorities, thread.cpp hostPriorityOf). Applications may use 64..191 (0x80028023 outside).
    const int renderPriority = std::min(std::max(Config::getInt("render_priority", 65), 64), 191);
    m_impl->thread = new Thread("render", &Impl::threadEntry, m_impl, renderPriority, 256 * 1024,
                                cores::renderMask());
    m_impl->thread->start();
    corelendSetup(m_impl->thread);
    logInfo("gxm device ready: %dx%d", DisplayWidth, DisplayHeight);
    return true;
}

void Device::shutdown()
{
    if (!m_impl)
        return;
    Impl& impl = *m_impl;
    if (impl.thread)
    {
        {
            LockGuard guard(impl.jobLock);
            impl.running = false;
            impl.jobReady.signal();
        }
        impl.thread->join();
        delete impl.thread;
        impl.thread = nullptr;
    }
    ime::shutdown();
    if (impl.context)
    {
        sceGxmFinish(impl.context);
        sceGxmDisplayQueueFinish();
    }
    if (impl.patcher)
    {
        if (!impl.programList.empty())
            impl.frames.savePrograms(impl.programList.c_str());
        impl.frames.shutdown();
        if (impl.blitV) sceGxmShaderPatcherReleaseVertexProgram(impl.patcher, impl.blitV);
        if (impl.blitF) sceGxmShaderPatcherReleaseFragmentProgram(impl.patcher, impl.blitF);
        if (impl.blitTableF) sceGxmShaderPatcherReleaseFragmentProgram(impl.patcher, impl.blitTableF);
        if (impl.clearV) sceGxmShaderPatcherReleaseVertexProgram(impl.patcher, impl.clearV);
        if (impl.clearF) sceGxmShaderPatcherReleaseFragmentProgram(impl.patcher, impl.clearF);
        SceGxmShaderPatcherId ids[] = { impl.blitVId, impl.blitFId, impl.blitTableFId, impl.clearVId, impl.clearFId };
        for (SceGxmShaderPatcherId id : ids)
            if (id) sceGxmShaderPatcherUnregisterProgram(impl.patcher, id);
        sceGxmShaderPatcherDestroy(impl.patcher);
    }
    gpuUsseFree(impl.patcherVertexUsseUid, true);
    gpuUsseFree(impl.patcherFragmentUsseUid, false);
    gpuFree(impl.patcherBufferUid);
    gpuFree(impl.indicesUid);
    gpuFree(impl.quadRingUid);
    gpuFree(impl.curveTablesUid);
    for (uint32_t i = 0; i < DisplayBuffers; ++i)
    {
        if (impl.displaySync[i]) sceGxmSyncObjectDestroy(impl.displaySync[i]);
        gpuFree(impl.displayUid[i]);
    }
    for (SceUID uid : impl.layerUid)
        gpuFree(uid);
    if (impl.displayTarget) sceGxmDestroyRenderTarget(impl.displayTarget);
    if (impl.context) sceGxmDestroyContext(impl.context);
    gpuUsseFree(impl.fragmentUsseRingUid, false);
    gpuFree(impl.fragmentRingUid);
    gpuFree(impl.vertexRingUid);
    gpuFree(impl.vdmRingUid);
    free(impl.hostMem);
    sceGxmTerminate();
    delete m_impl;
    m_impl = nullptr;
}

void Device::writeFront(const uint16_t* pixels, uint32_t stride, uint32_t width, uint32_t height, const Rect& area)
{
    Impl& impl = *m_impl;
    width = std::min<uint32_t>(width, MaxWindowWidth);
    height = std::min<uint32_t>(height, MaxWindowHeight);
    Rect r = { area.x0 > 0 ? area.x0 : 0, area.y0 > 0 ? area.y0 : 0,
               area.x1 < int(width) ? area.x1 : int(width), area.y1 < int(height) ? area.y1 : int(height) };
    if (r.empty())
        return;
    bool newWindow = false;
    {
        LwLockGuard guard(impl.layerLock);
        if (width != impl.layerWidth || height != impl.layerHeight)
        {
            // A new window: the old pixels are gone.
            impl.layerWidth = width;
            impl.layerHeight = height;
            std::fill(impl.layerMaster.begin(), impl.layerMaster.end(), 0);
            newWindow = true;
        }
        for (int y = r.y0; y < r.y1; ++y)
            memcpy(&impl.layerMaster[y * WindowStride + r.x0], pixels + y * stride + r.x0, size_t(r.x1 - r.x0) * 2);
        for (Rect& stale : impl.layerStale)
            stale.unite(r);
    }
    LockGuard guard(impl.jobLock);
    if (newWindow)
        impl.layerValid = Rect{};
    impl.layerValid.unite(r);
    impl.pendingPresent = Impl::Present{ width, height, impl.layerValid };
    impl.pending = true;
    impl.jobReady.signal();
}

void Device::setGamma(float gamma)
{
    uint32_t bits;
    memcpy(&bits, &gamma, sizeof(bits));
    m_impl->gammaBits.store(bits);
}

Rect Device::windowRect(uint32_t width, uint32_t height)
{
    static const char* const Fits[] = { "stretch", "pillarbox" };
    static const bool stretch = Config::getChoice("fit_4_3", Fits, 2, 0) == 0;
    if (stretch || !width || !height || (width == DisplayWidth && height == DisplayHeight))
        return Rect{ 0, 0, DisplayWidth, DisplayHeight };
    if (width * DisplayHeight > height * DisplayWidth)
    {
        const int h = int(DisplayWidth * height / width) & ~1;
        const int y = (DisplayHeight - h) / 2;
        return Rect{ 0, y, DisplayWidth, y + h };
    }
    const int w = int(DisplayHeight * width / height) & ~1;
    const int x = (DisplayWidth - w) / 2;
    return Rect{ x, 0, x + w, DisplayHeight };
}

// ---- Direct3D frames -----------------------------------------------------------------------------------------------

render::Frame* Device::beginFrame(uint32_t width, uint32_t height)
{
    return m_impl->frames.beginFrame(width, height);
}

void Device::submitFrame(render::Frame* frame, uint32_t vblanks)
{
    Impl& impl = *m_impl;
    impl.frames.submitted(frame, vblanks);
    LockGuard guard(impl.jobLock);
    // beginFrame waited for the slot, so the queue has room.
    impl.frameJobs[(impl.frameJobFirst + impl.frameJobCount) % FrameRenderer::Slots] = frame;
    ++impl.frameJobCount;
    impl.jobReady.signal();
}

uint32_t Device::completedFrame()
{
    return m_impl->frames.completedFrame();
}

uint32_t Device::lastBegunFrame() const
{
    return m_impl->frames.lastIndex();
}

void Device::usePrograms(const char* path)
{
    Impl& impl = *m_impl;
    impl.programList = path;
    const uint32_t start = perf::now();
    const uint32_t created = impl.frames.loadPrograms(path);
    if (created)
        logInfo("gxm: %u programs created from %s in %.1f ms", unsigned(created), path,
                double(perf::now() - start) / 1000.0);
}

void Device::appendHostUse(std::string& line)
{
    char text[64];
    snprintf(text, sizeof(text), " patcher_kb %u", unsigned(s_patcherBytes.load(std::memory_order_relaxed) / 1024));
    line += text;
    if (m_impl)
        m_impl->frames.appendHostUse(line);
}

void Device::gpuHeapBytes(uint32_t& used, uint32_t& total)
{
    used = total = 0;
    if (m_impl)
        m_impl->frames.heapBytes(used, total);
}

uint32_t Device::texturesFit(uint32_t bytes)
{
    return m_impl ? m_impl->frames.texturesFit(bytes) : 0u;
}

render::TextureStorage* Device::createTexture(const render::TextureDesc& desc)
{
    return m_impl->frames.createTexture(desc);
}

void Device::writeTexture(render::TextureStorage* texture, uint32_t face, uint32_t level, const void* data,
                          uint32_t pitch)
{
    m_impl->frames.writeTexture(texture, face, level, data, pitch);
}

void Device::readTexture(const render::TextureStorage* texture, uint32_t face, uint32_t level, void* data,
                         uint32_t pitch)
{
    m_impl->frames.readTexture(texture, face, level, data, pitch);
}

void Device::copyTexture(render::TextureStorage* to, const render::TextureStorage* from)
{
    m_impl->frames.copyTexture(to, from);
}

uint32_t Device::writeTextureAsync(render::TextureStorage* texture, uint32_t face, uint32_t level, const void* data,
                                   uint32_t pitch)
{
    return m_impl->frames.writeTextureAsync(texture, face, level, data, pitch);
}

uint32_t Device::copyTextureAsync(render::TextureStorage* to, const render::TextureStorage* from)
{
    return m_impl->frames.copyTextureAsync(to, from);
}

bool Device::uploadDone(uint32_t ticket)
{
    return m_impl->frames.uploadDone(ticket);
}

void Device::waitUpload(uint32_t ticket)
{
    m_impl->frames.waitUpload(ticket);
}

render::DepthStorage* Device::createDepth(uint32_t width, uint32_t height)
{
    return m_impl->frames.createDepth(width, height);
}

render::BufferStorage* Device::createBuffer(uint32_t size)
{
    return m_impl->frames.createBuffer(size);
}

void Device::release(render::TextureStorage* texture)
{
    m_impl->frames.release(texture);
}

void Device::release(render::DepthStorage* depth)
{
    m_impl->frames.release(depth);
}

void Device::release(render::BufferStorage* buffer)
{
    m_impl->frames.release(buffer);
}

}}

namespace pf { namespace gxm {
void requestScreenshot()
{
    ++s_shotRequests;
}

void setDescriptorRelief(bool (*relief)())
{
    s_descriptorRelief = relief;
}
} }
