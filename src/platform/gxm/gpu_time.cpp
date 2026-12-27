#include "gpu_time.h"

#include <platform/config.h>
#include <platform/log.h>
#include <platform/perf.h>
#include <platform/sync.h>
#include <platform/time.h>
#include <platform/timeline.h>
#include <psp2/kernel/threadmgr.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <string>
#include <vector>

namespace pf { namespace gxm { namespace gputime {

namespace
{

// Words 0..63 of the notification region belong to the present path and the frame slots.
const uint32_t FirstWord = 64;
const uint32_t Ring = 128;              // scenes in flight; words: Ring for vertex, Ring for fragment
const uint32_t PollUs = 50;
const uint32_t FrameUs = 33333;

struct Entry
{
    SceGxmNotification  vertex, fragment;
    bool                foreign;        // fragment is the caller's notification
    bool                depth, last;
    uint16_t            width, height;
    uint32_t            draws;
    uint32_t            frame;
    uint32_t            submitted;
    uint32_t            vertexEnd;
};

struct Group                            // scenes of one size, by their order in the frame
{
    uint16_t width = 0, height = 0, order = 0;
    bool     depth = false;
    uint32_t scenes = 0;
    uint64_t draws = 0, vertexUs = 0, fragmentUs = 0;
};

struct Span { uint32_t start, end; };

bool                    s_on = false;
volatile unsigned int*  s_words = nullptr;
Entry                   s_ring[Ring];
std::atomic<uint32_t>   s_submitted{0}, s_vertexDone{0}, s_consumed{0}, s_lost{0};
uint32_t                s_value = 0;            // render thread
Semaphore*              s_vertexWork = nullptr;
Semaphore*              s_fragmentWork = nullptr;

// debug_skip_cycle with debug_skip_frames below 150 (winapi/d3d9_device.cpp skipDraw, the same rule): every frame's GPU
// time goes to the group its number belongs to; one "gpu_group:" line per round of all groups, so that rounds can be
// compared in pairs. The last scene (the display's) is left out: its time holds the wait for the display buffer.
struct SkipGroups
{
    std::vector<std::string> names;
    std::vector<uint64_t>    vertexUs, fragmentUs;
    std::vector<uint32_t>    frames;
    uint32_t from = 0, length = 150, round = 0, first = 0;
};
SkipGroups              s_groups;
uint32_t                s_frame = 0;            // render thread

void groupLine(uint32_t lastFrame)
{
    SkipGroups& g = s_groups;
    char text[900];
    int c = snprintf(text, sizeof(text), "gpu_group: frames %u-%u (without: vertex/fragment ms, frames):",
                     unsigned(g.first), unsigned(lastFrame));
    for (size_t i = 0; i < g.names.size() && c > 0 && c < int(sizeof(text)) - 80; ++i)
    {
        const double n = std::max<uint32_t>(g.frames[i], 1) * 1000.0;
        c += snprintf(text + c, sizeof(text) - c, " | %s %.2f/%.2f %u", g.names[i].c_str(), g.vertexUs[i] / n,
                      g.fragmentUs[i] / n, unsigned(g.frames[i]));
        g.vertexUs[i] = g.fragmentUs[i] = 0;
        g.frames[i] = 0;
    }
    logInfo("%s", text);
}

void groupFrame(uint32_t frame, uint32_t vertexUs, uint32_t fragmentUs)
{
    static uint32_t s_last = 0;
    SkipGroups& g = s_groups;
    if (g.names.empty() || frame < g.from)
        return;
    const uint32_t at = (frame - g.from) / g.length, round = at / uint32_t(g.names.size());
    if (s_last && round != g.round)
        groupLine(s_last);
    if (!s_last || round != g.round)
        g.first = frame;
    g.round = round;
    s_last = frame;
    const size_t i = at % g.names.size();
    g.vertexUs[i] += vertexUs;
    g.fragmentUs[i] += fragmentUs;
    ++g.frames[i];
}

// debug_skip_cycle's window (perf::takeGpuSceneWindow).
LwMutex*                s_windowLock = nullptr;
uint64_t                s_windowVertex = 0, s_windowFragment = 0;
uint32_t                s_windowFrames = 0;

void waitFor(const SceGxmNotification& n, bool foreign)
{
    // Another user of the notification may have raised the value past this scene's: compare, do not wait for equality.
    while (int32_t(*n.address - n.value) < 0)
    {
        if (foreign || sceGxmNotificationWait(&n) < 0)
            sceKernelDelayThread(PollUs);
    }
}

int vertexEntry(void*)
{
    for (uint32_t i = 0;; ++i)
    {
        s_vertexWork->wait();
        Entry& e = s_ring[i % Ring];
        waitFor(e.vertex, false);
        e.vertexEnd = ticksUsLow();
        s_vertexDone.store(i + 1, std::memory_order_release);
    }
    return 0;
}

// Time covered by both lists (each ordered, without overlaps of its own).
uint64_t common(const std::vector<Span>& a, const std::vector<Span>& b)
{
    uint64_t sum = 0;
    for (size_t i = 0, j = 0; i < a.size() && j < b.size();)
    {
        const uint32_t from = int32_t(a[i].start - b[j].start) > 0 ? a[i].start : b[j].start;
        const uint32_t to = int32_t(a[i].end - b[j].end) < 0 ? a[i].end : b[j].end;
        if (int32_t(to - from) > 0)
            sum += to - from;
        if (int32_t(a[i].end - b[j].end) < 0)
            ++i;
        else
            ++j;
    }
    return sum;
}

int fragmentEntry(void*)
{
    std::vector<Group> groups;
    std::vector<Span> vertex, fragment;
    vertex.reserve(8192);
    fragment.reserve(8192);
    uint32_t lastVertex = 0, lastFragment = 0, since = 0;
    uint32_t frames = 0, over = 0, frameVertex = 0, frameFragment = 0, maxFragment = 0;
    uint16_t seen[32][3] = {};      // this frame: sizes and how many scenes had them
    uint32_t seenCount = 0;
    for (uint32_t i = 0;; ++i)
    {
        s_fragmentWork->wait();
        Entry& e = s_ring[i % Ring];
        waitFor(e.fragment, e.foreign);
        const uint32_t end = ticksUsLow();
        while (int32_t(s_vertexDone.load(std::memory_order_acquire) - i) <= 0)
            sceKernelDelayThread(PollUs);
        const uint32_t vertexEnd = e.vertexEnd;
        if (!i)
        {
            lastVertex = lastFragment = e.submitted;
            since = end;
        }
        const uint32_t vStart = int32_t(e.submitted - lastVertex) > 0 ? e.submitted : lastVertex;
        const uint32_t fStart = int32_t(vertexEnd - lastFragment) > 0 ? vertexEnd : lastFragment;
        const uint32_t vUs = int32_t(vertexEnd - vStart) > 0 ? vertexEnd - vStart : 0;
        const uint32_t fUs = int32_t(end - fStart) > 0 ? end - fStart : 0;
        lastVertex = vertexEnd;
        lastFragment = end;
        if (vUs)
            vertex.push_back(Span{ vStart, vertexEnd });
        if (fUs)
            fragment.push_back(Span{ fStart, end });
        if (timeline::recording())
        {
            const uint32_t size = uint32_t(e.width) << 16 | e.height;
            timeline::span(timeline::KindGpuVertex, vStart, vertexEnd, size);
            timeline::span(timeline::KindGpuFragment, fStart, end, size);
        }
        uint16_t order = 0;
        uint32_t k = 0;
        for (; k < seenCount; ++k)
            if (seen[k][0] == e.width && seen[k][1] == e.height)
            {
                order = ++seen[k][2];
                break;
            }
        if (k == seenCount && seenCount < 32)
        {
            seen[seenCount][0] = e.width;
            seen[seenCount][1] = e.height;
            seen[seenCount++][2] = 0;
        }
        Group* g = nullptr;
        for (Group& x : groups)
            if (x.width == e.width && x.height == e.height && x.order == order && x.depth == e.depth)
                g = &x;
        if (!g)
        {
            groups.push_back(Group());
            g = &groups.back();
            g->width = e.width;
            g->height = e.height;
            g->order = order;
            g->depth = e.depth;
        }
        ++g->scenes;
        g->draws += e.draws;
        g->vertexUs += vUs;
        g->fragmentUs += fUs;
        frameVertex += vUs;
        frameFragment += fUs;
        const bool last = e.last;
        if (last)
            groupFrame(e.frame, frameVertex - vUs, frameFragment - fUs);
        s_consumed.store(i + 1, std::memory_order_release);
        if (!last)
            continue;
        seenCount = 0;
        ++frames;
        over += frameFragment > FrameUs;
        maxFragment = std::max(maxFragment, frameFragment);
        {
            LwLockGuard guard(*s_windowLock);
            s_windowVertex += frameVertex;
            s_windowFragment += frameFragment;
            ++s_windowFrames;
        }
        frameVertex = frameFragment = 0;
        if (end - since < 10000000u)
            continue;
        uint64_t v = 0, f = 0;
        for (const Span& x : vertex)
            v += x.end - x.start;
        for (const Span& x : fragment)
            f += x.end - x.start;
        const uint64_t busy = v + f - common(vertex, fragment);
        const double n = frames * 1000.0;
        logInfo("gpu_time: 10 s, %u frames: vertex %.1f ms, fragment %.1f ms per frame, GPU busy %.1f ms (%.0f %% of the "
                "time), fragment work over 33.3 ms in %u frames (max %.1f), %u scenes lost", unsigned(frames), v / n, f / n,
                busy / n, busy * 100.0 / double(end - since), unsigned(over), maxFragment / 1000.0,
                unsigned(s_lost.exchange(0)));
        std::sort(groups.begin(), groups.end(), [](const Group& a, const Group& b)
                  { return a.vertexUs + a.fragmentUs > b.vertexUs + b.fragmentUs; });
        char text[900];
        int c = snprintf(text, sizeof(text), "gpu_time: scenes (size#order, per frame: scenes, vertex/fragment ms, draws):");
        for (size_t x = 0; x < groups.size() && x < 16 && c > 0 && c < int(sizeof(text)) - 64; ++x)
        {
            const Group& y = groups[x];
            c += snprintf(text + c, sizeof(text) - c, " | %ux%u#%u%s %.2f %.2f/%.2f %.0f", unsigned(y.width),
                          unsigned(y.height), unsigned(y.order), y.depth ? "d" : "", double(y.scenes) / frames,
                          y.vertexUs / n, y.fragmentUs / n, double(y.draws) / frames);
        }
        logInfo("%s", text);
        groups.clear();
        vertex.clear();
        fragment.clear();
        frames = over = maxFragment = 0;
        since = end;
    }
    return 0;
}

}

void init(volatile unsigned int* notifications)
{
    s_on = Config::getBool("gpu_time", false) && perf::enabled();
    if (!s_on)
        return;
    s_words = notifications + FirstWord;
    for (uint32_t i = 0; i < Ring * 2; ++i)
        s_words[i] = 0;
    s_vertexWork = new Semaphore("gpu_time_vertex", 0);
    s_fragmentWork = new Semaphore("gpu_time_fragment", 0);
    s_windowLock = new LwMutex("gpu_time_window");
    const std::string list = Config::getString("debug_skip_cycle", "");
    s_groups.length = uint32_t(std::min(std::max(Config::getInt("debug_skip_frames", 150), 1), 150));
    s_groups.from = uint32_t(std::max(Config::getInt("debug_skip_from", 450), 1));
    for (size_t at = 0; s_groups.length < 150 && at < list.size();)
    {
        const size_t end = std::min(list.find(',', at), list.size());
        if (end > at)
            s_groups.names.push_back(list.substr(at, end - at));
        at = end + 1;
    }
    s_groups.vertexUs.resize(s_groups.names.size());
    s_groups.fragmentUs.resize(s_groups.names.size());
    s_groups.frames.resize(s_groups.names.size());
    (new Thread("gpu_vertex", &vertexEntry, nullptr, Thread::PriorityHigh, 16 * 1024, Thread::Cpu2))->start();
    (new Thread("gpu_fragment", &fragmentEntry, nullptr, Thread::PriorityHigh, 32 * 1024, Thread::Cpu2))->start();
    logInfo("gpu_time: every scene's vertex and fragment time is recorded");
}

void beginFrame(uint32_t index)
{
    s_frame = index;
}

void endScene(SceGxmContext* context, const SceGxmNotification* fragmentDone, uint32_t width, uint32_t height,
              uint32_t draws, bool depth, bool last)
{
    if (__builtin_expect(!s_on, 1))
    {
        sceGxmEndScene(context, nullptr, fragmentDone);
        return;
    }
    const uint32_t i = s_submitted.load(std::memory_order_relaxed);
    if (i - s_consumed.load(std::memory_order_acquire) >= Ring - 1)
    {
        s_lost.fetch_add(1, std::memory_order_relaxed);
        sceGxmEndScene(context, nullptr, fragmentDone);
        return;
    }
    Entry& e = s_ring[i % Ring];
    ++s_value;
    e.vertex.address = s_words + i % Ring;
    e.vertex.value = s_value;
    e.foreign = fragmentDone != nullptr;
    if (fragmentDone)
        e.fragment = *fragmentDone;
    else
    {
        e.fragment.address = s_words + Ring + i % Ring;
        e.fragment.value = s_value;
    }
    e.width = uint16_t(width);
    e.height = uint16_t(height);
    e.draws = draws;
    e.frame = s_frame;
    e.depth = depth;
    e.last = last;
    // The caller's own notification must be written through its own object (it may live on).
    sceGxmEndScene(context, &e.vertex, fragmentDone ? fragmentDone : &e.fragment);
    e.submitted = ticksUsLow();
    s_submitted.store(i + 1, std::memory_order_release);
    s_vertexWork->post();
    s_fragmentWork->post();
}

}}

namespace perf
{

bool takeGpuSceneWindow(float& vertexMs, float& fragmentMs, uint32_t& frames)
{
    using namespace gxm::gputime;
    if (!s_on)
        return false;
    LwLockGuard guard(*s_windowLock);
    frames = s_windowFrames;
    vertexMs = frames ? float(s_windowVertex) / 1000.0f / float(frames) : 0.0f;
    fragmentMs = frames ? float(s_windowFragment) / 1000.0f / float(frames) : 0.0f;
    s_windowVertex = s_windowFragment = 0;
    s_windowFrames = 0;
    return true;
}

}

}
