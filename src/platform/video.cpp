// Vita video decoding: MP4 samples to the hardware H.264 decoder (SceVideodec) on a worker thread, frames queued.

#include <platform/video.h>
#include <lib/file.h>
#include <platform/config.h>
#include <platform/cores.h>
#include <platform/gxm.h>
#include <platform/log.h>
#include <platform/mp4.h>
#include <platform/sync.h>

#include <psp2/kernel/dmac.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/sysmodule.h>
#include <psp2/videodec.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace pf { namespace video
{

namespace
{

// Decoded pictures waiting for the game, on the newlib heap (30 MB). Six (UG2's count) took 8 MB for the 1280x720
// attract movie (heap 24 -> 27.6 MB, run mv2_rel; with 4 MB more in use: std::bad_alloc, run mem_soak2); in a memory
// block instead, the decode thread's stack no longer fit (run mem_soak3). The decoder needs 10-13 ms a picture and
// the game takes one every 33 ms, so three are enough: 4 MB at 1280x720.
const int Slots = 3;
const uint32_t Megabyte = 1024 * 1024;
const int RefFrames = 4;

uint32_t roundUp(uint32_t value, uint32_t unit)
{
    return (value + unit - 1) / unit * unit;
}

// Physically contiguous memory, as the decoder needs.
struct Block
{
    SceUID id = -1;
    void* base = nullptr;
    uint32_t size = 0;

    bool alloc(const char* name, uint32_t bytes)
    {
        size = roundUp(bytes, Megabyte);
        id = sceKernelAllocMemBlock(name, SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, size, nullptr);
        if (id < 0)
        {
            // A 1280x720 movie's decoder needs ~13 MB in one physically contiguous piece, which main memory may not
            // have left once the game runs (0x80024302, run movies_mp4): CDRAM is physically contiguous too.
            const SceUID failed = id;
            id = sceKernelAllocMemBlock(name, SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, size, nullptr);
            if (id >= 0)
                pf::logInfo("video: %s memory block of %u bytes in CDRAM (main memory: 0x%08X)", name,
                            unsigned(size), unsigned(failed));
        }
        if (id < 0 || sceKernelGetMemBlockBase(id, &base) < 0)
        {
            pf::logError("video: %s memory block of %u bytes: 0x%08X", name, unsigned(size), unsigned(id));
            release();
            return false;
        }
        return true;
    }

    void release()
    {
        if (id >= 0)
            sceKernelFreeMemBlock(id);
        id = -1;
        base = nullptr;
    }
};

bool s_libraryLoaded = false;

}

}}

// In libSceVideodec_stub but not in VitaSDK's videodec.h: at the end of the stream, hands out the pictures the
// decoder still holds (it keeps numOfRefFrames back, so without this a movie's last 4 pictures were lost).
extern "C" int sceAvcdecDecodeStop(const SceAvcdecCtrl* decoder, SceAvcdecArrayPicture* arrayPicture);
// Also only in the stub: drops the pictures and references the decoder holds, so it can start a new stream.
extern "C" int sceAvcdecDecodeFlush(const SceAvcdecCtrl* decoder);

namespace pf { namespace video
{

namespace
{

// The hardware decoder with its memory: library, frame memory, es buffer, picture buffer. Setting it up took
// 220-330 ms (memory blocks 96-203 ms, library 67 ms, decoder 25 ms: run movstart1), and the game waits for a movie's
// first picture, so every movie started with a visible hitch. A closed movie leaves its decoder in s_cache (flushed)
// and the next one reuses it; with movie_decoder_size=max (default) it is made once at 1280x720 and the 1024x512
// movies decode in it too. Freed when the game leaves the front end (releaseCache), so races never hold it.
struct Decoder
{
    Block decoderMemory, esMemory, pictureMemory;
    SceAvcdecCtrl ctrl = {};
    bool libraryInit = false;
    bool created = false;
    int width = 0, height = 0;

    bool create(int w, int h, int refs = RefFrames);
    void destroy();
};

pf::Mutex s_cacheLock("video cache", false);
Decoder s_cache;                               // created when a decoder waits for the next movie (s_cacheLock)
std::atomic<bool> s_cached{false};

bool Decoder::create(int w, int h, int refFrames)
{
    if (!s_libraryLoaded)
    {
        const int result = sceSysmoduleLoadModule(SCE_SYSMODULE_AVCDEC);
        if (result < 0)
            pf::logError("video: loading the AVC decoder module: 0x%08X (continuing)", unsigned(result));
        s_libraryLoaded = true;
    }
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    SceVideodecQueryInitInfoHwAvcdec init = {};
    init.size = sizeof(init);
    init.horizontal = uint32_t(w);
    init.vertical = uint32_t(h);
    init.numOfRefFrames = uint32_t(refFrames);
    init.numOfStreams = 1;
    auto freePhycontKb = []() -> unsigned {
        SceKernelFreeMemorySizeInfo info;
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        return sceKernelGetFreeMemorySize(&info) >= 0 ? unsigned(info.size_phycont / 1024) : 0u;
    };
    const unsigned phycontBefore = freePhycontKb();
    int result = sceVideodecInitLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC, &init);
    if (result < 0)
    {
        pf::logError("video: sceVideodecInitLibrary: 0x%08X (free phycont %u KB)", unsigned(result), phycontBefore);
        return false;
    }
    pf::logInfo("video: decoder library took %d KB of phycont memory (%u KB free before)",
                int(phycontBefore) - int(freePhycontKb()), phycontBefore);
    libraryInit = true;
    const uint64_t tLibrary = sceKernelGetProcessTimeWide();

    SceAvcdecQueryDecoderInfo query = {};
    query.horizontal = uint32_t(w);
    query.vertical = uint32_t(h);
    query.numOfRefFrames = uint32_t(refFrames);
    SceAvcdecDecoderInfo decoderInfo = {};
    result = sceAvcdecQueryDecoderMemSize(SCE_VIDEODEC_TYPE_HW_AVCDEC, &query, &decoderInfo);
    if (result < 0)
    {
        pf::logError("video: sceAvcdecQueryDecoderMemSize: 0x%08X", unsigned(result));
        return false;
    }
    {
        // Once: what the frame memory would be with fewer reference frames (the converter's x264 files use 3).
        static bool s_sizesLogged = false;
        if (!s_sizesLogged)
        {
            s_sizesLogged = true;
            unsigned sizes[RefFrames] = {};
            for (int refs = 1; refs <= RefFrames; ++refs)
            {
                SceAvcdecQueryDecoderInfo q = query;
                q.numOfRefFrames = uint32_t(refs);
                SceAvcdecDecoderInfo info = {};
                if (sceAvcdecQueryDecoderMemSize(SCE_VIDEODEC_TYPE_HW_AVCDEC, &q, &info) >= 0)
                    sizes[refs - 1] = unsigned(info.frameMemSize / 1024);
            }
            pf::logInfo("video: frame memory at %dx%d by reference frames 1-4: %u %u %u %u KB", w, h, sizes[0],
                        sizes[1], sizes[2], sizes[3]);
        }
    }
    if (!decoderMemory.alloc("video decoder", decoderInfo.frameMemSize) || !esMemory.alloc("video es", Megabyte)
        || !pictureMemory.alloc("video picture", uint32_t(w * h * 3 / 2)))
        return false;
    const uint64_t tAlloc = sceKernelGetProcessTimeWide();
    ctrl = {};
    ctrl.frameBuf.pBuf = decoderMemory.base;
    ctrl.frameBuf.size = decoderMemory.size;
    result = sceAvcdecCreateDecoder(SCE_VIDEODEC_TYPE_HW_AVCDEC, &ctrl, &query);
    if (result < 0)
    {
        SceKernelFreeMemorySizeInfo m;
        memset(&m, 0, sizeof(m));
        m.size = sizeof(m);
        sceKernelGetFreeMemorySize(&m);
        pf::logError("video: sceAvcdecCreateDecoder: 0x%08X (%dx%d, %d reference frames; frames %p + %u KB, stream %p, "
                     "picture %p; free user %u KB, cdram %u KB, phycont %u KB)", unsigned(result), w, h, refFrames,
                     decoderMemory.base, unsigned(decoderMemory.size / 1024), esMemory.base, pictureMemory.base,
                     unsigned(m.size_user / 1024), unsigned(m.size_cdram / 1024), unsigned(m.size_phycont / 1024));
        return false;
    }
    created = true;
    width = w;
    height = h;
    pf::logInfo("video: decoder %dx%d created in %.1f ms (library %.1f, memory %.1f, decoder %.1f), frame memory %u KB at "
                "%p, %d reference frames",
                w, h, double(sceKernelGetProcessTimeWide() - t0) / 1000.0, double(tLibrary - t0) / 1000.0,
                double(tAlloc - tLibrary) / 1000.0, double(sceKernelGetProcessTimeWide() - tAlloc) / 1000.0,
                unsigned(decoderInfo.frameMemSize / 1024), decoderMemory.base, refFrames);
    return true;
}

void Decoder::destroy()
{
    if (created)
        sceAvcdecDeleteDecoder(&ctrl);
    if (libraryInit)
        sceVideodecTermLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC);
    pictureMemory.release();
    esMemory.release();
    decoderMemory.release();
    *this = Decoder();
}

}

class Stream
{
public:
    Stream() : filled("video filled", 0), freed("video freed", Slots) {}

    FILE* file = nullptr;
    mp4::Track track;
    Info info;
    Decoder dec;
    bool reused = false;
    Thread* thread = nullptr;
    Semaphore filled;
    Semaphore freed;
    // The decoded pictures in one block of main memory (2.3 MB at 1024x512, 4 MB at 1280x720), or on the newlib
    // heap when main memory is short. Vectors on the newlib heap ended run msoak2 after 30 minutes of career: the
    // heap had 3 MB free in pieces, a 768 KB slot threw std::bad_alloc and the game closed at a movie's start.
    uint8_t* slots[Slots] = {};
    uint32_t slotSize = 0;
    SceUID slotBlock = -1;
    void* slotHeap = nullptr;
    std::atomic<int> produced{0};
    std::atomic<bool> done{false};
    std::atomic<bool> stop{false};
    int consumed = 0;
    bool holding = false;
    int decodedFrames = 0;
    uint64_t startUs = 0;
    // Per-frame cost on the decode thread (decoder call, copy out of the uncached picture block, waiting for a free
    // slot) and on the game's thread (waiting in next): why a 1280x720 movie plays slower than 30 fps.
    uint64_t decodeUs = 0, copyUs = 0, slotWaitUs = 0, nextWaitUs = 0;
    int decodeCalls = 0;

    bool start(const char* path);
    void run();
    bool decode(const uint8_t* annexB, uint32_t size);
    void drain();
    bool queuePicture();
    void shutdown();
};

namespace
{

int threadMain(void* argument)
{
    static_cast<Stream*>(argument)->run();
    return 0;
}

}

bool Stream::start(const char* path)
{
    // Setup time per step (movie start hitch: the game waits for the first picture).
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    startUs = t0;
    // Too many open files (the NFSCVitaRus fork hit 0x80010018 opening movies): close an idle game file, retry.
    for (int attempt = 0; attempt < 8; ++attempt)
    {
        file = fopen(path, "rb");
        if (file || errno != EMFILE || !win32::File::parkIdle())
            break;
    }
    if (!file)
    {
        pf::logError("video: cannot open %s (errno %d)", path, errno);
        return false;
    }
    if (!mp4::open(file, &track))
        return false;
    if ((track.width & 15) || (track.height & 15) || track.width > 1280 || track.height > 720)
    {
        pf::logError("video: %s: %dx%d is not a multiple of 16 within 1280x720", path, track.width, track.height);
        return false;
    }
    info.width = track.width;
    info.height = track.height;
    info.frames = int(track.sizes.size());
    const uint64_t tParsed = sceKernelGetProcessTimeWide();

    // Test setting debug_decoder_probe (default off): before the first movie, the 1024x512 decoder is made and freed
    // with main memory filled down to 16, 12, 10, 8, 6 and 4 MB free. A boss movie's decoder failed with 0x80620009
    // with 8 MB of main memory free, all its blocks allocated (user's session, 2027-01-01).
    {
        static bool s_probed = false;
        if (!s_probed && pf::Config::getBool("debug_decoder_probe", false))
        {
            s_probed = true;
            auto freeKb = [](unsigned* user, unsigned* cdram, unsigned* phycont) {
                SceKernelFreeMemorySizeInfo m;
                memset(&m, 0, sizeof(m));
                m.size = sizeof(m);
                sceKernelGetFreeMemorySize(&m);
                *user = unsigned(m.size_user / 1024);
                *cdram = unsigned(m.size_cdram / 1024);
                *phycont = unsigned(m.size_phycont / 1024);
            };
            static const unsigned levels[] = { 16384, 12288, 10240, 8192, 6144, 4096 };
            std::vector<SceUID> squat;
            for (unsigned level : levels)
            {
                unsigned user = 0, cdram = 0, phycont = 0;
                for (freeKb(&user, &cdram, &phycont); user > level; freeKb(&user, &cdram, &phycont))
                {
                    const SceUID id = sceKernelAllocMemBlock("probe squat", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,
                                                             std::min(user - level, 1024u) * 1024u, nullptr);
                    if (id < 0)
                        break;
                    squat.push_back(id);
                }
                Decoder probe;
                const bool ok = probe.create(track.width, track.height);
                unsigned user2 = 0, cdram2 = 0, phycont2 = 0;
                freeKb(&user2, &cdram2, &phycont2);
                pf::logInfo("video: debug_decoder_probe: free user %u KB (cdram %u, phycont %u): decoder %s; with it user %u "
                            "KB, cdram %u, phycont %u", user, cdram, phycont, ok ? "created" : "FAILED", user2, cdram2,
                            phycont2);
                probe.destroy();
            }
            for (SceUID id : squat)
                sceKernelFreeMemBlock(id);
        }
    }
    static const bool s_max = pf::Config::getString("movie_decoder_size", "max") == std::string("max");
    int w = s_max ? 1280 : track.width;
    int h = s_max ? 720 : track.height;
    // After a race video memory is short (run csoak3: 23 MB free at the boss-defeat movie with the race's textures
    // still loaded, and the 1280x720 decoder wants 13 MB of it in one piece): below 32 MB free the decoder is made
    // at the movie's own size (1024x512: about 8 MB).
    {
        SceKernelFreeMemorySizeInfo memory;
        memset(&memory, 0, sizeof(memory));
        memory.size = sizeof(memory);
        if (sceKernelGetFreeMemorySize(&memory) >= 0 && memory.size_cdram < 32 * 1024 * 1024)
        {
            w = track.width;
            h = track.height;
        }
    }
    {
        pf::LockGuard guard(s_cacheLock);
        if (s_cache.created && s_cache.width >= track.width && s_cache.height >= track.height)
        {
            dec = s_cache;
            s_cache = Decoder();
            reused = true;
        }
        else if (s_cache.created || s_cache.libraryInit)
            s_cache.destroy();                 // too small: the library allows one decoder at a time
        s_cached.store(false);
    }
    if (!reused && !dec.create(w, h))
    {
        // Not enough memory for the large one: once more at the movie's own size.
        // Then with 3 reference frames, all our converter's x264 files use: a boss movie 1 MB short of the 4-frame decoder
        // played from the software decoder, 60 ms a picture with lagging sound (user's session, 2026-12-30).
        dec.destroy();
        if ((w == track.width && h == track.height) || !dec.create(track.width, track.height))
        {
            dec.destroy();
            if (!dec.create(track.width, track.height, 3))
                return false;
        }
    }
    const uint64_t tDecoder = sceKernelGetProcessTimeWide();
    slotSize = uint32_t(track.width * track.height * 3 / 2);
    {
        const uint32_t total = roundUp(slotSize * Slots, 4096);
        SceKernelFreeMemorySizeInfo memory;
        memset(&memory, 0, sizeof(memory));
        memory.size = sizeof(memory);
        const uint32_t freeUser = sceKernelGetFreeMemorySize(&memory) >= 0 && memory.size_user > 0
                                ? uint32_t(memory.size_user) : 0u;
        uint8_t* base = nullptr;
        // Main memory first while 6 MB stay free after it (render targets and thread stacks come from there).
        for (int pass = 0; pass < 2 && !base; ++pass)
        {
            if (pass == 1 || freeUser >= total + 6 * Megabyte)
            {
                slotBlock = sceKernelAllocMemBlock("video slots", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, total, nullptr);
                void* address = nullptr;
                if (slotBlock >= 0 && sceKernelGetMemBlockBase(slotBlock, &address) >= 0)
                    base = static_cast<uint8_t*>(address);
                else if (slotBlock >= 0)
                {
                    sceKernelFreeMemBlock(slotBlock);
                    slotBlock = -1;
                }
            }
            if (!base && pass == 0)
                base = static_cast<uint8_t*>(slotHeap = malloc(total));
        }
        if (!base)
        {
            pf::logError("video: no memory for %d pictures of %u bytes (free main memory %u KB)", Slots,
                         unsigned(slotSize), unsigned(freeUser / 1024));
            return false;
        }
        for (int i = 0; i < Slots; ++i)
            slots[i] = base + size_t(i) * slotSize;
    }
    // The game makes two 32-bit pictures for the movie after this. When the decoder took the last memory, the first one
    // failed and the game ended with a call to address 0 (run mv8, 2026-12-28, 40 MB blocked). Without room for both the
    // decoder goes back and libavcodec decodes the movie: slower, but its memory is not graphics memory.
    {
        const uint32_t fit = gxm::Device::get().texturesFit(uint32_t(track.width) * uint32_t(track.height) * 4u);
        if (fit < 2)
        {
            pf::logInfo("video: only %u of the movie's 2 pictures would find memory beside the hardware decoder: given back",
                        unsigned(fit));
            dec.destroy();
            return false;
        }
    }
    thread = new Thread("video decode", threadMain, this, Thread::PriorityNormal, 64 * 1024,
                        cores::mask(cores::Io));
    thread->start();
    pf::logInfo("video: %s %dx%d, %d frames: setup %.1f ms (file+mp4 %.1f, decoder %.1f %s %dx%d)", path, info.width,
                info.height, info.frames, double(sceKernelGetProcessTimeWide() - t0) / 1000.0,
                double(tParsed - t0) / 1000.0, double(tDecoder - tParsed) / 1000.0, reused ? "reused" : "new",
                dec.width, dec.height);
    return true;
}

// One access unit in; a finished picture is queued when the decoder returns one.
bool Stream::decode(const uint8_t* annexB, uint32_t size)
{
    SceAvcdecAu au = {};
    au.pts.upper = au.pts.lower = 0xFFFFFFFF;
    au.dts.upper = au.dts.lower = 0xFFFFFFFF;
    au.es.pBuf = const_cast<uint8_t*>(annexB);
    au.es.size = size;
    SceAvcdecPicture picture = {};
    picture.size = sizeof(picture);
    picture.frame.pixelType = SCE_AVCDEC_PIXELFORMAT_YUV420_RASTER;
    picture.frame.framePitch = uint32_t(track.width);
    picture.frame.frameWidth = uint32_t(track.width);
    picture.frame.frameHeight = uint32_t(track.height);
    picture.frame.pPicture[0] = dec.pictureMemory.base;
    SceAvcdecPicture* pictures[1] = { &picture };
    SceAvcdecArrayPicture array = {};
    array.numOfElm = 1;
    array.pPicture = pictures;
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    const int result = sceAvcdecDecode(&dec.ctrl, &au, &array);
    decodeUs += sceKernelGetProcessTimeWide() - t0;
    ++decodeCalls;
    if (result < 0)
    {
        pf::logError("video: sceAvcdecDecode: 0x%08X", unsigned(result));
        return false;
    }
    return array.numOfOutput == 0 || queuePicture();
}

// The pictures the decoder still holds at the end of the stream, one call each.
void Stream::drain()
{
    if (!dec.created)
        return;     // the decoder could not be made again after an error: nothing holds pictures
    for (int i = 0; i < RefFrames + 2 && !stop.load(); ++i)
    {
        SceAvcdecPicture picture = {};
        picture.size = sizeof(picture);
        picture.frame.pixelType = SCE_AVCDEC_PIXELFORMAT_YUV420_RASTER;
        picture.frame.framePitch = uint32_t(track.width);
        picture.frame.frameWidth = uint32_t(track.width);
        picture.frame.frameHeight = uint32_t(track.height);
        picture.frame.pPicture[0] = dec.pictureMemory.base;
        SceAvcdecPicture* pictures[1] = { &picture };
        SceAvcdecArrayPicture array = {};
        array.numOfElm = 1;
        array.pPicture = pictures;
        const int result = sceAvcdecDecodeStop(&dec.ctrl, &array);
        if (result < 0)
        {
            pf::logError("video: sceAvcdecDecodeStop: 0x%08X", unsigned(result));
            return;
        }
        if (array.numOfOutput == 0 || !queuePicture())
            return;
    }
}

// Copies the decoded picture into the next free slot for the consumer.
bool Stream::queuePicture()
{
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    while (!freed.waitFor(20))
    {
        if (stop.load())
            return false;
    }
    const uint64_t t1 = sceKernelGetProcessTimeWide();
    const int index = produced.load() % Slots;
    // The picture block is uncached (the decoder writes it): a CPU copy took 37-42 ms for a 1280x720 picture (21 ms
    // at 1024x512, run movstart4), slower than the 33 ms a frame plays, so the attract movie stuttered. Setting
    // movie_copy=dmac (default) copies with the DMA engine; cpu = memcpy.
    static const bool s_dmac = pf::Config::getString("movie_copy", "dmac") == std::string("dmac");
    if (!s_dmac || sceDmacMemcpy(slots[index], dec.pictureMemory.base, slotSize) < 0)
        memcpy(slots[index], dec.pictureMemory.base, slotSize);
    slotWaitUs += t1 - t0;
    copyUs += sceKernelGetProcessTimeWide() - t1;
    ++decodedFrames;
    produced.fetch_add(1);
    filled.post();
    return true;
}

void Stream::run()
{
    uint8_t* es = static_cast<uint8_t*>(dec.esMemory.base);
    std::vector<uint8_t> sample;
    for (size_t i = 0; i < track.sizes.size() && !stop.load(); ++i)
    {
        sample.resize(track.sizes[i]);
        if (fseek(file, long(track.offsets[i]), SEEK_SET) != 0 || fread(sample.data(), 1, sample.size(), file) != sample.size())
            break;
        size_t out = 0;
        if (i == 0)
        {
            memcpy(es, track.parameterSets.data(), track.parameterSets.size());
            out = track.parameterSets.size();
        }
        size_t in = 0;
        bool bad = false;
        while (in + size_t(track.nalLength) <= sample.size())
        {
            uint32_t length = 0;
            for (int b = 0; b < track.nalLength; ++b)
                length = length << 8 | sample[in + size_t(b)];
            in += size_t(track.nalLength);
            if (in + length > sample.size() || out + 4 + length > dec.esMemory.size)
            {
                bad = true;
                break;
            }
            es[out++] = 0;
            es[out++] = 0;
            es[out++] = 0;
            es[out++] = 1;
            memcpy(es + out, sample.data() + in, length);
            out += length;
            in += length;
        }
        bool ok = !bad && decode(es, uint32_t(out));
        if (!ok && !bad && i == 0 && reused)
        {
            // The reused decoder refused this stream: make a new one at the movie's own size, once.
            pf::logError("video: the reused %dx%d decoder failed on a %dx%d stream: new decoder", dec.width,
                         dec.height, track.width, track.height);
            std::vector<uint8_t> first(es, es + out);
            reused = false;
            dec.destroy();
            if (dec.create(track.width, track.height))
            {
                es = static_cast<uint8_t*>(dec.esMemory.base);
                memcpy(es, first.data(), first.size());
                ok = decode(es, uint32_t(out));
            }
        }
        if (!ok)
            break;
    }
    drain();
    done.store(true);
    filled.post();
}

void Stream::shutdown()
{
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    stop.store(true);
    if (thread)
    {
        thread->join();
        delete thread;
        thread = nullptr;
    }
    // The thread is joined: flush what the decoder still holds (a movie stopped early skipped drain) and leave it
    // for the next movie, or free it.
    static const bool s_keep = pf::Config::getBool("movie_decoder_keep", true);
    bool kept = false;
    if (dec.created && s_keep)
    {
        const int result = sceAvcdecDecodeFlush(&dec.ctrl);
        if (result < 0)
            pf::logError("video: sceAvcdecDecodeFlush: 0x%08X, decoder freed", unsigned(result));
        else
        {
            pf::LockGuard guard(s_cacheLock);
            if (!s_cache.created && !s_cache.libraryInit)
            {
                s_cache = dec;
                dec = Decoder();
                s_cached.store(true);
                kept = true;
            }
        }
    }
    const bool had = dec.created;
    dec.destroy();
    if (slotBlock >= 0)
        sceKernelFreeMemBlock(slotBlock);
    slotBlock = -1;
    free(slotHeap);
    slotHeap = nullptr;
    for (uint8_t*& slot : slots)
        slot = nullptr;
    if (file)
        fclose(file);
    file = nullptr;
    if (had || kept)
        pf::logInfo("video: shutdown %.1f ms, decoder %s", double(sceKernelGetProcessTimeWide() - t0) / 1000.0,
                    kept ? "kept for the next movie" : "freed");
}

Stream* open(const char* path, Info* info)
{
    Stream* stream = new Stream();
    if (!stream->start(path))
    {
        stream->shutdown();
        delete stream;
        return nullptr;
    }
    *info = stream->info;
    return stream;
}

bool next(Stream* stream, const uint8_t** data)
{
    if (stream->holding)
    {
        stream->holding = false;
        stream->freed.post();
    }
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    for (;;)
    {
        if (stream->consumed < stream->produced.load())
        {
            *data = stream->slots[stream->consumed % Slots];
            if (stream->consumed == 0)
                pf::logInfo("video: first picture %.1f ms after the open began",
                            double(sceKernelGetProcessTimeWide() - stream->startUs) / 1000.0);
            ++stream->consumed;
            stream->nextWaitUs += sceKernelGetProcessTimeWide() - t0;
            stream->holding = true;
            return true;
        }
        if (stream->done.load())
            return false;
        stream->filled.waitFor(50);
    }
}

void releaseCache()
{
    if (!s_cached.load(std::memory_order_relaxed))
        return;
    pf::LockGuard guard(s_cacheLock);
    if (!s_cache.created && !s_cache.libraryInit)
        return;
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    const int w = s_cache.width, h = s_cache.height;
    s_cache.destroy();
    s_cached.store(false);
    pf::logInfo("video: cached %dx%d decoder freed in %.1f ms (left the front end)", w, h,
                double(sceKernelGetProcessTimeWide() - t0) / 1000.0);
}

// Test setting debug_decoder_probe_race: the 1024x512 decoder made and freed during a race (main.cpp, game thread).
void probeDecoder()
{
    pf::LockGuard guard(s_cacheLock);
    if (s_cache.created || s_cache.libraryInit)
        return;
    SceKernelFreeMemorySizeInfo m;
    memset(&m, 0, sizeof(m));
    m.size = sizeof(m);
    sceKernelGetFreeMemorySize(&m);
    Decoder probe;
    bool ok = probe.create(1024, 512);
    int refs = 4;
    if (!ok)
    {
        probe.destroy();
        ok = probe.create(1024, 512, 3);
        refs = 3;
    }
    pf::logInfo("video: debug_decoder_probe_race: decoder %s (%d reference frames tried last); before it free user %u KB, "
                "cdram %u KB, phycont %u KB", ok ? "created" : "FAILED", refs, unsigned(m.size_user / 1024),
                unsigned(m.size_cdram / 1024), unsigned(m.size_phycont / 1024));
    probe.destroy();
}

void close(Stream* stream)
{
    if (!stream)
        return;
    const double n = stream->decodedFrames ? double(stream->decodedFrames) : 1.0;
    pf::logInfo("video: closed after %d decoded frames, %d taken; per frame: decode %.1f ms (%d calls), copy %.1f ms, "
                "slot wait %.1f ms, game waited %.1f ms", stream->decodedFrames, stream->consumed,
                double(stream->decodeUs) / 1000.0 / (stream->decodeCalls ? stream->decodeCalls : 1),
                stream->decodeCalls, double(stream->copyUs) / 1000.0 / n, double(stream->slotWaitUs) / 1000.0 / n,
                double(stream->nextWaitUs) / 1000.0 / (stream->consumed ? stream->consumed : 1));
    stream->shutdown();
    delete stream;
}

}}
