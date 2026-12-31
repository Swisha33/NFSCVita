// Movies: EA's movie player with the On2 VP6 library (0x87f000-0x883000), decoded natively with libavcodec.
//
// Each movie gets a decoder thread 0x0088a990 (parameter = the player): per frame a buffer from the pool
// [player + 0x54], the reader [player + 0x10] fills it, and the decoder object [player + 4] (vtable 0x009d1e14,
// "VP6 Lib allocator") decodes it with +0x14 = 0x0057e670 (frame, buffer). That method pops the packet from
// [this + 0xc] (payload after the 8-byte chunk header) and calls the VP6 library:
//   0x0087f970 (ctx, data, size, width, height): decodes a frame, 0 on success;
//   0x0087f75d (ctx, out): out[0..9] = width, height, Y pitch, width / 2, height / 2, chroma pitch, the visible Y,
//              U and V pointers, and the bordered frame base: Y plane (width + 96) x (height + 96), then the two
//              chroma planes of half that, 48 (24) pixel borders, rows bottom-up;
//   0x0087f983 (&ctx): frees the library instance (the decoder's destructor 0x0057e630).
// Then it copies the planes into the buffer, which the main thread turns into RGB (0x0057dba0, MMX tables) for
// the movie texture. In recompiled x86 the VP6 decode ran at about 1 frame per second.
//
// Setting movies=native (default when this build has libavcodec): the three library calls are native
// (generate.py NATIVE_OVERRIDES): libavcodec's VP6F decoder (bottom-up rows like the library) decodes into a guest
// frame in the library's layout, without the execution lock. movies=game keeps the game's decoder.
// 0x0057dba0 is native too: the same table lookups and saturation per pixel pair, bit for bit.
// Setting debug_movies logs the decoder thread's objects.

#include "vp6native.h"
#include <atomic>

#include <lib/file.h>
#include <lib/memmap.h>
#include <lib/scheduler.h>
#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/cores.h>
#include <platform/jobs.h>
#include <platform/log.h>
#include <platform/timeline.h>
#include <platform/perf.h>
#include <platform/sync.h>
#include <platform/time.h>
#include <platform/video.h>
#include <recomp.h>
#include <x86.h>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <sys/stat.h>
#include <winapi/kernel32.h>

namespace nfsc
{

void sub_87f970_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_87f75d_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_87f983_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_57dba0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_57dff0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_57dee0(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

using x86::reg32;
using win32::MemMap;

const reg32 DecoderThread = 0x0088a990;
const int Border = 48;
// The YUV to RGB tables of 0x0057dba0: 256 entries of four int16 (B, G, R, A) each.
const reg32 TableY = 0x00a5ec80;
const reg32 TableU = 0x00a5f480;
const reg32 TableV = 0x00a5fc80;

enum Mode { ModeUnset, ModeGame, ModeNative };
Mode s_mode = ModeUnset;
bool s_debug = false;
win32::MethodPtr s_thread = nullptr;

struct Movie
{
    vp6::Decoder decoder;
    bool decoderOpen = false;
    pf::video::Stream* video = nullptr;        // <movie>.mp4 on the hardware decoder (movies_convert.py)
    pf::video::Info videoInfo;
    std::string name;                          // the .vp6 the game opened last before this movie's first frame
    bool videoEnded = false;
    MemMap* frame = nullptr;
    int width = 0, height = 0;
    bool ready = false;                        // a decoded frame is in the guest copy
    bool failed = false;                       // libavcodec did not open: the game decodes this movie
    int frames = 0;
    int errors = 0;
    uint64_t decodeUs = 0;
    uint64_t maxUs = 0;
    uint64_t startMs = 0;

    ~Movie()
    {
        if (video)
            pf::video::close(video);
        delete frame;
    }
};

pf::Mutex s_lock("movies", false);
std::map<reg32, Movie*> s_movies;              // by VP6 library instance
std::atomic<int> s_movieCount{0};              // s_movies.size(), read without s_lock (moviePlaying)
std::string s_lastVp6;                         // host path of the .vp6 the game opened last (s_lock)

// CreateFileA hook: the movie files (MOVIES/<name>.vp6) as the game opens them.
void fileOpened(const char* path)
{
    const size_t n = strlen(path);
    if (n < 4 || strcasecmp(path + n - 4, ".vp6") != 0)
        return;
    const std::string host = win32::File::hostPath(path);
    pf::LockGuard guard(s_lock);
    s_lastVp6 = host;
}

// Setting movies_mp4 (default on): a movie plays from <name>.mp4 beside <name>.vp6 when there is one (H.264 made
// by tools/movies_convert, decoded by the Vita's hardware decoder); the game keeps reading the .vp6 for its sound
// and timing. Off: libavcodec decodes the VP6 (about half speed, run movies4-7).
void openVideo(Movie* m)
{
    static const bool s_mp4 = pf::Config::getBool("movies_mp4", true);
    if (!s_mp4 || m->name.size() < 4)
        return;
    const std::string mp4 = m->name.substr(0, m->name.size() - 4) + ".mp4";
    struct stat st;
    if (stat(mp4.c_str(), &st) != 0)
    {
        pf::logInfo("movies: %s has no .mp4 beside it: libavcodec decodes the VP6 (slower than real time)",
                    m->name.c_str());
        return;
    }
    m->video = pf::video::open(mp4.c_str(), &m->videoInfo);
    if (m->video)
        pf::logInfo("movies: %s plays from its .mp4 (%dx%d, %d frames, hardware decoder)", m->name.c_str(),
                    m->videoInfo.width, m->videoInfo.height, m->videoInfo.frames);
    else
        pf::logError("movies: %s did not open: libavcodec decodes the VP6", mp4.c_str());
}

bool openDecoder(Movie* m)
{
    if (m->decoderOpen)
        return true;
    if (!m->decoder.open(true))
    {
        m->failed = true;
        pf::logError("movies: libavcodec's VP6F decoder did not open; the game decodes this movie");
        return false;
    }
    m->decoderOpen = true;
    // Setting movie_split (default off): the coefficients of each frame parsed on a second thread, on core 2
    // ("audio") or core 0 ("game"). Movie runs 6-7: no faster (~47 ms per 1024x512 frame either way).
    const std::string split = pf::Config::getString("movie_split", "off");
    if (split != "off")
        m->decoder.split(pf::Thread::PriorityHigh,
                         pf::cores::mask(split == "game" ? pf::cores::Game : pf::cores::Audio));
    return true;
}

Mode mode()
{
    if (s_mode == ModeUnset)
    {
        static const char* const modes[] = { "game", "native" };
        vp6::Decoder probe;
        const bool have = probe.open(true);
        const int chosen = pf::Config::getChoice("movies", modes, 2, have ? 1 : 0);
        s_mode = chosen == 1 && have ? ModeNative : ModeGame;
        pf::logInfo("movies: %s", s_mode == ModeNative ? "native VP6 (libavcodec)"
                                  : have ? "the game decodes its VP6 movies (movies=game)"
                                  : "the game decodes its VP6 movies (this build has no libavcodec)");
    }
    return s_mode;
}

Movie* find(reg32 ctx)
{
    pf::LockGuard guard(s_lock);
    const auto it = s_movies.find(ctx);
    return it == s_movies.end() ? nullptr : it->second;
}

Movie* findOrCreate(reg32 ctx)
{
    pf::LockGuard guard(s_lock);
    Movie*& m = s_movies[ctx];
    if (!m)
    {
        m = new Movie;
        s_movieCount.store(int(s_movies.size()), std::memory_order_release);
        m->startMs = pf::ticksMs();
        m->name = s_lastVp6;
        s_lastVp6.clear();
        openVideo(m);
        if (!m->video)
            openDecoder(m);
    }
    return m;
}

void logEnd(reg32 ctx, const Movie& m)
{
    const int n = m.frames ? m.frames : 1;
    // Timeline: the movie from its first frame to its end, arg = frames decoded.
    const uint32_t nowUs = pf::ticksUsLow();
    pf::timeline::span(pf::timeline::KindMovie, nowUs - uint32_t(pf::ticksMs() - m.startMs) * 1000u, nowUs,
                       uint32_t(m.frames));
    pf::logInfo("movies: instance 0x%08X ended (%s): %dx%d, %d frames decoded, %d errors, decode %.2f ms average, "
                "%.2f ms worst, %u ms", unsigned(ctx), m.video ? "mp4" : "vp6", m.width, m.height, m.frames, m.errors,
                double(m.decodeUs) / n / 1000.0, double(m.maxUs) / 1000.0, unsigned(pf::ticksMs() - m.startMs));
}

// Copies a plane into the bordered layout and repeats its edge pixels into the border.
void copyBordered(uint8_t* dst, int dstPitch, const uint8_t* src, int srcPitch, int w, int h, int border)
{
    uint8_t* first = dst + border * dstPitch + border;
    for (int y = 0; y < h; ++y)
    {
        uint8_t* row = first + y * dstPitch;
        memcpy(row, src + y * srcPitch, size_t(w));
        memset(row - border, row[0], size_t(border));
        memset(row + w, row[w - 1], size_t(border));
    }
    for (int y = 0; y < border; ++y)
    {
        memcpy(dst + y * dstPitch, first - border, size_t(dstPitch));
        memcpy(first + (h + y) * dstPitch - border, first + (h - 1) * dstPitch - border, size_t(dstPitch));
    }
}

struct Layout
{
    int yPitch, cPitch, yRows, cRows;
    reg32 uOffset, vOffset, bytes;

    Layout(int w, int h)
        : yPitch(w + 2 * Border), cPitch(yPitch / 2), yRows(h + 2 * Border), cRows(yRows / 2),
          uOffset(reg32(yPitch * yRows)), vOffset(uOffset + reg32(cPitch * cRows)), bytes(vOffset + reg32(cPitch * cRows))
    {
    }
};

// The YUV to RGB tables as a linear formula: channel c = sat((ay*y + au*u + av*v + bias) >> Shift), fitted by least
// squares and accepted only when it matches the tables' result within 2 for every tested colour.
struct Linear
{
    static const int Shift = 8;
    bool ok = false;
    int16_t ay[4] = {}, au[4] = {}, av[4] = {};
    int32_t bias[4] = {};
};

const Linear& linearTables(const int16_t* ty, const int16_t* tu, const int16_t* tv)
{
    static Linear s_linear;
    static bool s_tried = false;
    if (s_tried)
        return s_linear;
    s_tried = true;
    Linear l;
    const int16_t* tables[3] = { ty, tu, tv };
    for (int c = 0; c < 4; ++c)
    {
        double bias = 0.0;
        for (int t = 0; t < 3; ++t)
        {
            double sx = 0, sy = 0, sxx = 0, sxy = 0;
            for (int i = 0; i < 256; ++i)
            {
                const double value = tables[t][4 * i + c];
                sx += i;
                sy += value;
                sxx += double(i) * i;
                sxy += i * value;
            }
            const double slope = (256.0 * sxy - sx * sy) / (256.0 * sxx - sx * sx);
            const double intercept = (sy - slope * sx) / 256.0;
            const int16_t q = int16_t(lround(slope * (1 << Linear::Shift)));
            (t == 0 ? l.ay : t == 1 ? l.au : l.av)[c] = q;
            bias += intercept;
        }
        l.bias[c] = int32_t(lround(bias * (1 << Linear::Shift)));
    }
    // Compare with the tables (16-bit wrapping sum, saturated) over a grid of colours.
    int worst = 0;
    for (int y = 0; y < 256; y += 3)
        for (int u = 0; u < 256; u += 5)
            for (int v = 0; v < 256; v += 5)
                for (int c = 0; c < 4; ++c)
                {
                    const int16_t sum = int16_t(uint16_t(ty[4 * y + c]) + uint16_t(tu[4 * u + c]) + uint16_t(tv[4 * v + c]));
                    const int want = sum < 0 ? 0 : sum > 255 ? 255 : sum;
                    const int32_t acc = l.ay[c] * y + l.au[c] * u + l.av[c] * v + l.bias[c];
                    int got = (acc + (1 << (Linear::Shift - 1))) >> Linear::Shift;
                    got = got < 0 ? 0 : got > 255 ? 255 : got;
                    worst = std::max(worst, std::abs(got - want));
                }
    // Run movfill: the game's tables are rounded per entry, so the fit is off by up to 2 of 255 (not visible).
    l.ok = worst <= 2;
    pf::logInfo("movies: YUV to RGB tables %s linear (largest difference %d): %s", l.ok ? "are" : "are not", worst,
                l.ok ? "8 pixels per step" : "table lookups");
    s_linear = l;
    return s_linear;
}

// One row of 0x0057dba0: steps pixel pairs, B G R A bytes each: saturate(TY[y] + TU[u] + TV[v]) per channel in
// 16-bit wrapping arithmetic (paddw, packuswb). Reads only the tables and the planes; linearTables must have run
// once on the game thread before rows run on the job workers.
void convertRow(const uint8_t* y, const uint8_t* u, const uint8_t* v, uint8_t* dst, uint32_t steps)
{
    const uint8_t* g = win32::g_guestBase;
    const int16_t* ty = reinterpret_cast<const int16_t*>(g + TableY);
    const int16_t* tu = reinterpret_cast<const int16_t*>(g + TableU);
    const int16_t* tv = reinterpret_cast<const int16_t*>(g + TableV);
#if defined(__ARM_NEON)
    // Runs movie_prof/movie_prof2 (sampler): the scalar loop took ~30 ms per 1024x512 frame on the game thread (58 %
    // of it), table lookups in NEON still ~17 ms, so the movies ran at 10-25 fps. When the game's tables are linear
    // (checked once), 8 pixels at a time with the fitted coefficients; the rest with the tables.
    uint32_t s = 0;
    const Linear& lin = linearTables(ty, tu, tv);
    if (lin.ok)
    {
        for (; s + 4 <= steps; s += 4)
        {
            uint32_t uw, vw;
            memcpy(&uw, u + s, 4);
            memcpy(&vw, v + s, 4);
            const uint8x8_t ud = vreinterpret_u8_u32(vdup_n_u32(uw));
            const uint8x8_t vd = vreinterpret_u8_u32(vdup_n_u32(vw));
            const int16x8_t Y = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(y + 2 * s)));
            const int16x8_t U = vreinterpretq_s16_u16(vmovl_u8(vzip_u8(ud, ud).val[0]));
            const int16x8_t V = vreinterpretq_s16_u16(vmovl_u8(vzip_u8(vd, vd).val[0]));
            uint8x8x4_t out;
            for (int c = 0; c < 4; ++c)
            {
                int32x4_t lo = vdupq_n_s32(lin.bias[c]);
                int32x4_t hi = lo;
                lo = vmlal_n_s16(lo, vget_low_s16(Y), lin.ay[c]);
                hi = vmlal_n_s16(hi, vget_high_s16(Y), lin.ay[c]);
                lo = vmlal_n_s16(lo, vget_low_s16(U), lin.au[c]);
                hi = vmlal_n_s16(hi, vget_high_s16(U), lin.au[c]);
                lo = vmlal_n_s16(lo, vget_low_s16(V), lin.av[c]);
                hi = vmlal_n_s16(hi, vget_high_s16(V), lin.av[c]);
                out.val[c] = vqmovun_s16(vcombine_s16(vqrshrn_n_s32(lo, Linear::Shift), vqrshrn_n_s32(hi, Linear::Shift)));
            }
            vst4_u8(dst + 8 * s, out);
        }
    }
    // vadd_s16 wraps like paddw, vqmovun_s16 saturates like packuswb.
    for (; s < steps; ++s)
    {
        const int16x4_t chroma = vadd_s16(vld1_s16(tu + 4 * u[s]), vld1_s16(tv + 4 * v[s]));
        const int16x8_t luma = vcombine_s16(vld1_s16(ty + 4 * y[2 * s]), vld1_s16(ty + 4 * y[2 * s + 1]));
        vst1_u8(dst + 8 * s, vqmovun_s16(vaddq_s16(luma, vcombine_s16(chroma, chroma))));
    }
#else
    for (uint32_t s = 0; s < steps; ++s)
    {
        const int16_t* pu = tu + 4 * u[s];
        const int16_t* pv = tv + 4 * v[s];
        const int16_t* p0 = ty + 4 * y[2 * s];
        const int16_t* p1 = ty + 4 * y[2 * s + 1];
        for (int c = 0; c < 4; ++c)
        {
            const int16_t chroma = int16_t(uint16_t(pu[c]) + uint16_t(pv[c]));
            const int16_t a = int16_t(uint16_t(p0[c]) + uint16_t(chroma));
            const int16_t b = int16_t(uint16_t(p1[c]) + uint16_t(chroma));
            dst[8 * s + c] = uint8_t(a < 0 ? 0 : a > 255 ? 255 : a);
            dst[8 * s + 4 + c] = uint8_t(b < 0 ? 0 : b > 255 ? 255 : b);
        }
    }
#endif
}

// A whole frame for 0x0057dff0 format 1, rows split over the job workers (the game thread waits in jobs::run, so
// nothing else touches the locked movie texture meanwhile).
struct FrameJob
{
    reg32 y, u, v, dst;
    reg32 yPitch, uvPitch, dstPitch;
    uint32_t steps;
};

void frameRows(void* context, int begin, int end, int)
{
    const FrameJob& f = *static_cast<const FrameJob*>(context);
    const uint8_t* g = win32::g_guestBase;
    for (int row = begin; row < end; ++row)
    {
        // The guest advances the chroma rows after each odd row: row r uses chroma row r / 2.
        const reg32 uvRow = reg32(row / 2) * f.uvPitch;
        convertRow(g + f.y + reg32(row) * f.yPitch, g + f.u + uvRow, g + f.v + uvRow,
                   win32::g_guestBase + f.dst + reg32(row) * f.dstPitch, f.steps);
    }
}

void decoderThread(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 player = rc::ld32(cpu.esp + 4);
    const reg32 decoder = rc::ld32(player + 4);
    pf::logInfo("movies: decoder thread, player 0x%08X, frames %u..%u, decoder 0x%08X vtable 0x%08X", unsigned(player),
                unsigned(rc::ld32(player + 0x6c)), unsigned(rc::ld32(player + 0x70)), unsigned(decoder),
                unsigned(decoder ? rc::ld32(decoder) : 0));
    s_thread(app, cpu);
}

}

namespace native
{

// 0x0087f970 (ctx, data, size, width, height): decode one frame. cdecl.
void sub_87f970(win32::WinApplication* app, x86::CPU& cpu)
{
    if (mode() != ModeNative)
        return sub_87f970_guest(app, cpu);
    const reg32 ctx = rc::ld32(cpu.esp + 4);
    Movie* m = findOrCreate(ctx);
    if (m->failed)
        return sub_87f970_guest(app, cpu);
    const reg32 data = rc::ld32(cpu.esp + 8);
    const int size = int(rc::ld32(cpu.esp + 12));
    const int packetWidth = int(rc::ld32(cpu.esp + 16)), packetHeight = int(rc::ld32(cpu.esp + 20));
    bool ok = false;
    // The packet stays this thread's until it releases it after the call: decode without the execution lock.
    app->unlockContext(cpu);
    const uint64_t start = pf::ticksUs();
    // The .mp4's frame k for the movie's k-th packet. Its size must be the movie's; otherwise (or when it ends
    // early) libavcodec takes over at the next frame, which only works from a key frame: until then the last
    // picture stays.
    if (m->video && m->frames == 0 && packetWidth > 0
        && (m->videoInfo.width != packetWidth || m->videoInfo.height != packetHeight))
    {
        pf::logError("movies: %s: the .mp4 is %dx%d, the movie %dx%d: libavcodec decodes the VP6", m->name.c_str(),
                     m->videoInfo.width, m->videoInfo.height, packetWidth, packetHeight);
        pf::video::close(m->video);
        m->video = nullptr;
        openDecoder(m);
    }
    const uint8_t* yuv = nullptr;
    if (m->video && !m->videoEnded && !pf::video::next(m->video, &yuv))
    {
        m->videoEnded = true;
        // One or two pictures short (the attract movie's 193: the hardware decoder keeps the last ones): the last
        // picture stays, nothing to repair.
        if (m->frames + 3 >= m->videoInfo.frames && m->videoInfo.frames > 0)
            pf::logInfo("movies: %s: the .mp4 ended after %d of %d frames, the last picture stays", m->name.c_str(),
                        m->frames, m->videoInfo.frames);
        else
            pf::logError("movies: %s: the .mp4 ended after %d frames, before the movie", m->name.c_str(), m->frames);
    }
    if (m->video && yuv)
    {
        const int w = m->videoInfo.width, h = m->videoInfo.height;
        const Layout l(w, h);
        if (!m->frame)
        {
            m->frame = MemMap::tryCreate(l.bytes, MemMap::High, pf::perf::AllocOther);
            m->width = w;
            m->height = h;
        }
        if (m->frame)
        {
            // I420 rows top-down; the library's frame is bottom-up: the last row first.
            uint8_t* base = win32::g_guestBase + m->frame->getBlockStart();
            const uint8_t* y = yuv;
            const uint8_t* u = y + size_t(w) * h;
            const uint8_t* v = u + size_t(w / 2) * (h / 2);
            copyBordered(base, l.yPitch, y + size_t(w) * (h - 1), -w, w, h, Border);
            copyBordered(base + l.uOffset, l.cPitch, u + size_t(w / 2) * (h / 2 - 1), -(w / 2), w / 2, h / 2,
                         Border / 2);
            copyBordered(base + l.vOffset, l.cPitch, v + size_t(w / 2) * (h / 2 - 1), -(w / 2), w / 2, h / 2,
                         Border / 2);
            m->ready = true;
            ok = true;
        }
    }
    else if (!m->video && m->decoderOpen && size > 0 && m->decoder.decode(win32::g_guestBase + data, size))
    {
        vp6::Planes planes;
        const int w = m->decoder.width(), h = m->decoder.height();
        if (m->decoder.planes(&planes) && w > 0 && h > 0)
        {
            const Layout l(w, h);
            if (!m->frame || m->width != w || m->height != h)
            {
                delete m->frame;
                m->frame = MemMap::tryCreate(l.bytes, MemMap::High, pf::perf::AllocOther);
                m->width = w;
                m->height = h;
                if (m->frame)
                    pf::logInfo("movies: instance 0x%08X plays natively, %dx%d", unsigned(ctx), w, h);
            }
            if (m->frame)
            {
                uint8_t* base = win32::g_guestBase + m->frame->getBlockStart();
                copyBordered(base, l.yPitch, planes.data[0], planes.pitch[0], w, h, Border);
                copyBordered(base + l.uOffset, l.cPitch, planes.data[1], planes.pitch[1], w / 2, h / 2, Border / 2);
                copyBordered(base + l.vOffset, l.cPitch, planes.data[2], planes.pitch[2], w / 2, h / 2, Border / 2);
                m->ready = true;
                ok = true;
            }
        }
    }
    const uint64_t took = pf::ticksUs() - start;
    app->lockContext(cpu);
    m->decodeUs += took;
    m->maxUs = std::max(m->maxUs, took);
    if (ok)
        ++m->frames;
    else
        ++m->errors;
    if (m->errors == 1 && !ok && !(m->videoEnded && m->frames + 3 >= m->videoInfo.frames && m->videoInfo.frames > 0))
        pf::logError("movies: instance 0x%08X: frame %d did not decode (%d bytes)", unsigned(ctx), m->frames, size);
    if (s_debug && m->frames % 100 == 1 && ok)
        pf::logInfo("movies: instance 0x%08X: %d frames, decode %.2f ms average", unsigned(ctx), m->frames,
                    double(m->decodeUs) / m->frames / 1000.0);
    // The library returns 0 for a decoded frame; on an error the decoder method skips the frame.
    cpu.eax = ok || m->ready ? 0 : reg32(-1);
    cpu.esp += 4;
}

// 0x0087f75d (ctx, out): the decoded frame's sizes and plane pointers. cdecl.
void sub_87f75d(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 ctx = rc::ld32(cpu.esp + 4);
    Movie* m = mode() == ModeNative ? find(ctx) : nullptr;
    if (!m || m->failed || !m->frame)
        return sub_87f75d_guest(app, cpu);
    const reg32 out = rc::ld32(cpu.esp + 8);
    const Layout l(m->width, m->height);
    const reg32 base = m->frame->getBlockStart();
    rc::st32(out + 0x00, reg32(m->width));
    rc::st32(out + 0x04, reg32(m->height));
    rc::st32(out + 0x08, reg32(l.yPitch));
    rc::st32(out + 0x0c, reg32(m->width / 2));
    rc::st32(out + 0x10, reg32(m->height / 2));
    rc::st32(out + 0x14, reg32(l.cPitch));
    rc::st32(out + 0x18, base + reg32(Border * (l.yPitch + 1)));
    rc::st32(out + 0x1c, base + l.uOffset + reg32(Border / 2 * (l.cPitch + 1)));
    rc::st32(out + 0x20, base + l.vOffset + reg32(Border / 2 * (l.cPitch + 1)));
    rc::st32(out + 0x24, base);
    cpu.eax = 0;
    cpu.esp += 4;
}

// 0x0087f983 (&ctx): frees the library instance. cdecl.
void sub_87f983(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 holder = rc::ld32(cpu.esp + 4);
    const reg32 ctx = holder ? rc::ld32(holder) : 0;
    Movie* m = nullptr;
    {
        pf::LockGuard guard(s_lock);
        const auto it = s_movies.find(ctx);
        if (it != s_movies.end())
        {
            m = it->second;
            s_movies.erase(it);
            s_movieCount.store(int(s_movies.size()), std::memory_order_release);
        }
    }
    if (m)
    {
        if (!m->failed)
            logEnd(ctx, *m);
        delete m;
    }
    sub_87f983_guest(app, cpu);
}

// 0x008d3750 (dst, src, n): EA's memcpy, a forward copy (8-byte and 32-byte steps, the tail bytewise). cdecl. The
// movie decoder thread copies every plane row with it (0057e670) while holding the execution lock: run movtime, the
// game thread waited ~25 ms a frame to get the lock back from it. Leaves eax/edx past the copied bytes, ecx 0, as the
// original's loops do.
void sub_8d3750(win32::WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    const reg32 dst = rc::ld32(cpu.esp + 4), src = rc::ld32(cpu.esp + 8), n = rc::ld32(cpu.esp + 12);
    uint8_t* d = win32::g_guestBase + dst;
    const uint8_t* s = win32::g_guestBase + src;
    if (dst > src && dst - src < n)
    {
        for (reg32 i = 0; i < n; ++i)    // overlapping forward copy: repeats the source pattern like the original
            d[i] = s[i];
    }
    else if (n)
    {
        memmove(d, s, n);
    }
    cpu.eax = dst + n;
    cpu.edx = src + n;
    cpu.ecx = 0;
    cpu.esp += 4;
}

// 0x0057dba0 (y, u, v, dst, end): one row (convertRow) until dst reaches end exactly (8 bytes per step, as the
// original's "cmp ebp, esi; jne"). cdecl, no result.
void sub_57dba0(win32::WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    const uint8_t* g = win32::g_guestBase;
    const reg32 dstAddress = rc::ld32(cpu.esp + 16);
    const uint32_t steps = (rc::ld32(cpu.esp + 20) - dstAddress) / 8;
    linearTables(reinterpret_cast<const int16_t*>(g + TableY), reinterpret_cast<const int16_t*>(g + TableU),
                 reinterpret_cast<const int16_t*>(g + TableV));
    convertRow(g + rc::ld32(cpu.esp + 4), g + rc::ld32(cpu.esp + 8), g + rc::ld32(cpu.esp + 12),
               win32::g_guestBase + dstAddress, steps);
    // Scratch registers as the original leaves them (ebx, esi, edi, ebp it restores): ecx and edx advanced past
    // the last Y and U bytes, eax cleared by the last "xor eax, eax". The callers reload them before use.
    cpu.ecx = rc::ld32(cpu.esp + 4) + 2 * steps;
    cpu.edx = rc::ld32(cpu.esp + 8) + steps;
    cpu.eax = 0;
    cpu.esp += 4;
}

// 0x0057dff0 (y, u, v, yPitch, width, rows, dst, dstPitch, format; cdecl, 0 or an error code): the movie frame to
// the locked texture. Format 1 (the only one Carbon uses, from 0055ad76) is native when the destination is 8-byte
// aligned: the rows of 0x0057dba0 run on the job workers. Its loop: Y by yPitch per row, chroma by yPitch / 2 after
// each odd row, dst by dstPitch, (width & ~1) * 4 bytes per row; 0057dee0 (edx = 0) first puts the tables in B G R
// order. Run movie_prof2: ~10 ms per 1024x512 frame on the game thread (the movies showed 13-15 fps). Setting
// movie_rows_native=off keeps the translated loop. Anything else (other formats, odd sizes) runs translated.
void sub_57dff0(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyBool s_native;
    const reg32 esp = cpu.esp;
    auto arg = [&](int k) { return rc::ld32(esp + 4 * reg32(k)); };
    const reg32 format = arg(9), yPitch = arg(4), width = arg(5), rows = arg(6), dst = arg(7), dstPitch = arg(8);
    if (!s_native.get("movie_rows_native", true) || format != 1 || (yPitch & 1) || (dstPitch & 7) || (dst & 7)
        || int32_t(width & ~1u) < 2 || int32_t(rows) < 1)
        return sub_57dff0_guest(app, cpu);
    if (rc::ld32(0x00a97bb0) != 0)
    {
        const reg32 ebx = cpu.ebx, esi = cpu.esi, edi = cpu.edi, ebp = cpu.ebp;
        cpu.edx = 0;
        cpu.esp = esp - 4;
        sub_57dee0(app, cpu);
        cpu.ebx = ebx; cpu.esi = esi; cpu.edi = edi; cpu.ebp = ebp;
        cpu.esp = esp;
    }
    const uint8_t* g = win32::g_guestBase;
    linearTables(reinterpret_cast<const int16_t*>(g + TableY), reinterpret_cast<const int16_t*>(g + TableU),
                 reinterpret_cast<const int16_t*>(g + TableV));
    FrameJob f;
    f.y = arg(1);
    f.u = arg(2);
    f.v = arg(3);
    f.dst = dst;
    f.yPitch = yPitch;
    f.uvPitch = yPitch >> 1;
    f.dstPitch = dstPitch;
    f.steps = (width & ~1u) * 4 / 8;
    // The movie thread converts its own picture into its own texture: without the execution lock the game thread
    // runs the front end meanwhile (run movsmp: ~11 ms a slow frame with every guest thread stopped, movies at
    // 10-20 fps). movie_convert_unlocked=off keeps the lock.
    static pf::LazyBool s_unlocked;
    const bool unlocked = s_unlocked.get("movie_convert_unlocked", true) && app->holdsContext(cpu);
    if (unlocked)
        app->unlockContext(cpu);
    pf::jobs::run(int(rows), 16, &frameRows, &f);
    if (unlocked)
        app->lockContext(cpu);
    cpu.mmx.init();     // emms
    cpu.eax = 0;
    cpu.esp = esp + 4;
}

}

// A movie is open (between its first frame and the library's free): widescreen.cpp scales its picture.
// Asked for every FE quad (widescreen.cpp sub_71c770): a kernel mutex here cost ~1 ms per race frame (qrprof4,
// sceKernelLockMutex inlined into the HUD's quad loops), so the count is read without s_lock.
bool moviePlaying()
{
    return s_movieCount.load(std::memory_order_acquire) != 0;
}

void installMovies(win32::WinApplication& app)
{
    s_debug = pf::Config::getBool("debug_movies", false);
    mode();
    win32::kernel32::g_fileOpened = &fileOpened;
    // Run 4 of the movie tests: on core 3 (with the helper threads, io and the D3D queue) a 1024x512 frame took
    // ~50 ms to decode, under the 29.97 fps the movies need. Setting movie_thread_core: render (core 1, idle while a
    // movie plays), audio (core 2) or helper (core 3).
    const std::string core = pf::Config::getString("movie_thread_core", "render");
    if (core == "render")
        win32::scheduler::setThreadRole(DecoderThread, pf::cores::Render, "movie decoder");
    else if (core == "audio")
        win32::scheduler::setThreadRole(DecoderThread, pf::cores::Audio, "movie decoder");
    if (!s_debug)
        return;
    s_thread = app.replaceMethod(DecoderThread, &decoderThread);
    if (!s_thread)
        pf::logError("movies: decoder thread 0x%08X not registered", unsigned(DecoderThread));
}

}
