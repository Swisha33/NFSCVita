#include <platform/timeline.h>
#include <platform/config.h>
#include <platform/log.h>

#include <psp2/io/fcntl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include <atomic>
#include <cstdlib>
#include <cstring>

namespace pf { namespace timeline {

volatile bool g_recording = false;

namespace
{

struct Record
{
    uint32_t start;
    uint32_t length;
    uint32_t arg;
    uint16_t kind;
    uint16_t thread;    // index into s_threads
};

struct ThreadEntry
{
    std::atomic<int> id{0};
    char name[32];
};

const int MaxThreads = 64;
const char* const Path = "ux0:data/NFSCVITA/timeline.bin";

bool s_enabled = false;
Record* s_records = nullptr;
uint32_t s_capacity = 0;
std::atomic<uint32_t> s_next{0};
ThreadEntry s_threads[MaxThreads];
uint32_t s_startedUs = 0, s_seconds = 30;
bool s_started = false, s_written = false;

uint16_t threadIndex()
{
    const int id = sceKernelGetThreadId();
    for (int i = 0; i < MaxThreads; ++i)
    {
        const int seen = s_threads[i].id.load(std::memory_order_acquire);
        if (seen == id)
            return uint16_t(i);
        if (seen == 0)
        {
            int expected = 0;
            if (s_threads[i].id.compare_exchange_strong(expected, id))
            {
                SceKernelThreadInfo info;
                memset(&info, 0, sizeof(info));
                info.size = sizeof(info);
                if (sceKernelGetThreadInfo(id, &info) >= 0)
                    strncpy(s_threads[i].name, info.name, sizeof(s_threads[i].name) - 1);
                return uint16_t(i);
            }
            if (expected == id)
                return uint16_t(i);
        }
    }
    return MaxThreads - 1;
}

// Opened at boot: in a race the game keeps so many files open that a late open can fail (0x80010018).
SceUID s_fd = -1;

void write()
{
    s_written = true;
    const uint32_t count = s_next.load() < s_capacity ? s_next.load() : s_capacity;
    const SceUID fd = s_fd >= 0 ? s_fd : sceIoOpen(Path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    s_fd = -1;
    if (fd < 0)
    {
        logInfo("timeline: cannot write %s (0x%08x)", Path, unsigned(fd));
        return;
    }
    const char magic[8] = { 'N', 'F', 'S', 'C', 'T', 'L', '0', '1' };
    sceIoWrite(fd, magic, sizeof(magic));
    const uint32_t header[3] = { count, uint32_t(MaxThreads), uint32_t(sizeof(Record)) };
    sceIoWrite(fd, header, sizeof(header));
    for (int i = 0; i < MaxThreads; ++i)
    {
        const int32_t id = s_threads[i].id.load();
        sceIoWrite(fd, &id, sizeof(id));
        sceIoWrite(fd, s_threads[i].name, sizeof(s_threads[i].name));
    }
    sceIoWrite(fd, s_records, count * sizeof(Record));
    sceIoClose(fd);
    logInfo("timeline: %u spans written to %s (%.1f s recorded)", unsigned(count), Path,
            double(sceKernelGetProcessTimeLow() - s_startedUs) / 1.0e6);
    free(s_records);
    s_records = nullptr;
    s_capacity = 0;
}

}

void configure()
{
    s_enabled = Config::getBool("timeline", false);
    if (!s_enabled)
        return;
    int events = Config::getInt("timeline_events", 150000);
    if (events < 1000)
        events = 1000;
    if (events > 1000000)
        events = 1000000;
    s_seconds = uint32_t(Config::getInt("timeline_seconds", 30));
    s_records = static_cast<Record*>(malloc(size_t(events) * sizeof(Record)));
    if (!s_records)
    {
        logInfo("timeline: no memory for %d spans", events);
        s_enabled = false;
        return;
    }
    s_capacity = uint32_t(events);
    s_fd = sceIoOpen(Path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    logInfo("timeline: on, %d spans (%u KB), %u s once started", events,
            unsigned(size_t(events) * sizeof(Record) / 1024), unsigned(s_seconds));
}

bool enabled()
{
    return s_enabled;
}

void start()
{
    if (!s_enabled || s_started)
        return;
    s_started = true;
    s_startedUs = sceKernelGetProcessTimeLow();
    std::atomic_thread_fence(std::memory_order_seq_cst);
    g_recording = true;
    logInfo("timeline: recording");
}

void span(Kind kind, uint32_t startUs, uint32_t endUs, uint32_t arg)
{
    if (!g_recording)
        return;
    const uint32_t i = s_next.fetch_add(1, std::memory_order_relaxed);
    if (i >= s_capacity)
    {
        g_recording = false;
        return;
    }
    Record& r = s_records[i];
    r.start = startUs;
    r.length = endUs - startUs;
    r.arg = arg;
    r.kind = uint16_t(kind);
    r.thread = threadIndex();
}

void poll()
{
    if (!s_enabled || !s_started || s_written)
        return;
    if (g_recording && sceKernelGetProcessTimeLow() - s_startedUs < s_seconds * 1000000u &&
        s_next.load(std::memory_order_relaxed) < s_capacity)
        return;
    g_recording = false;
    // Let spans being written finish.
    sceKernelDelayThread(20000);
    write();
}

}}
