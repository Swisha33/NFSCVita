#include <psp2/kernel/sysmem.h>
#include <psp2/rtc.h>
#include <lib/winapp.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/power.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/threadmgr/eventflag.h>
#include <algorithm>
#include <string>
#include <lib/file.h>
#include <lib/foreigncode.h>
#include <lib/mutex.h>
#include <lib/event.h>
#include <lib/heap.h>
#include <lib/library.h>
#include <lib/memmap.h>
#include <lib/scheduler.h>
#include <lib/teb.h>
#include <lib/thread.h>
#include <lib/timer.h>
#include <winapi/types.h>
#include <x86.h>

#include <winapi/com.h>
#include <winapi/ddraw.h>
#include <winapi/kernel32.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/perf.h>
#include <platform/timeline.h>
#include <platform/sampler.h>
#include <platform/sync.h>
#include <platform/time.h>
#include <malloc.h>
#include <atomic>
#include <cstring>
#include <vector>

namespace win32
{

static x86::reg32 s_resourceIndex;
static std::atomic<int> s_resourceCount{0};

// Words of the guest thread block (fs) used by the host; guest code only uses fs:[0].
static const x86::reg32 ThreadLockOffset     = teb::HostLock;
static_assert(WinApplication::UnlockedFlagOffset == teb::Unlocked, "unlocked flag offset");
static const x86::reg32 ThreadControlOffset  = teb::HostControl;

// How long a thread of a raised level waits awake for the execution lock before it blocks, and how long a thread
// that yielded it waits for such a thread to take it before queueing again.
static const uint32_t PreemptSpinUs = 500;
// How long a thread that yielded the lock waits for the higher-level waiter to take it. The waiter spins on
// s_lockHeld and takes it within a few microseconds; 500 us here cost 7 % of the game thread (runs 96, 132).
static const uint32_t YieldSpinUs = 100;

// Threads waiting for the execution lock per preemption level above normal (m_preemptWaiters is their sum).
static std::atomic<int> s_levelWaiters[scheduler::LevelCount];

// True while a thread holds the execution lock: spinning waiters read it instead of calling the kernel.
static std::atomic<bool> s_lockHeld{false};
// Spin iterations between two clock reads of the spin loops.
static const uint32_t SpinClockMask = 15;

// Stall watchdog: the CPU of the thread that took the execution lock last, and the time of the last Present. When no
// frame comes for StallUs, a host thread logs the guest return addresses on the holder's stack (a likely call chain).
static std::atomic<const x86::CPU*> s_holderCpu{nullptr};
static std::atomic<uint64_t> s_lastFrameUs{0};
static pf::Thread* s_watchdog = nullptr;
// The game thread's wait for the execution lock (lockAsGame), for the stall report: since when (pf::ticksUs, 0 = not
// waiting), the host thread it raised and that thread's own priority, and how often a raise was taken back.
static std::atomic<uint64_t> s_gameLockWaitSince{0};
static std::atomic<int> s_raisedHost{0}, s_raisedBase{0};
static std::atomic<uint32_t> s_raiseGiveUps{0};
static void logGameLockWait()
{
    const uint64_t since = s_gameLockWaitSince.load(std::memory_order_relaxed);
    if (!since)
        pf::logInfo("stall: the game thread is not waiting for the execution lock (%u raises taken back so far)",
                    unsigned(s_raiseGiveUps.load(std::memory_order_relaxed)));
    else
        pf::logInfo("stall: the game thread has waited %llu ms for the execution lock; raised host thread 0x%x (own "
                    "priority %d), %u raises taken back so far", (unsigned long long)((pf::ticksUs() - since) / 1000),
                    unsigned(s_raisedHost.load(std::memory_order_relaxed)), s_raisedBase.load(std::memory_order_relaxed),
                    unsigned(s_raiseGiveUps.load(std::memory_order_relaxed)));
}

// The execution lock, for the stall report (set once by the application's constructor).
static std::atomic<Mutex*> s_executionMutex{nullptr};
// The application, for the names of called addresses in reports.
static std::atomic<const WinApplication*> s_reportApp{nullptr};

// What a thread that keeps the execution lock is in: every call through a pointer (imports, Direct3D methods,
// callbacks, jobs) leaves its target in cpu.ip, so the last target names the import a thread sits in when its guest
// stack is shallow (recompiled direct calls leave nothing). Read while the thread runs: a hint, not a proof.
static void logHolderCall(const char* who, int host, const x86::CPU* cpu)
{
    if (!cpu)
        return;
    const x86::reg32 target = cpu->ip;
    const WinApplication* app = s_reportApp.load(std::memory_order_relaxed);
    const char* name = app ? app->getMethodName(target) : nullptr;
    pf::logInfo("stall: %s is guest thread #%u (host 0x%x); its last call through a pointer went to 0x%08x %s; eax "
                "%08x ecx %08x edx %08x ebx %08x ebp %08x esi %08x edi %08x", who,
                unsigned(scheduler::guestOfHost(host)), unsigned(host), unsigned(target), name ? name : "(no name)",
                unsigned(cpu->eax), unsigned(cpu->ecx), unsigned(cpu->edx), unsigned(cpu->ebx), unsigned(cpu->ebp),
                unsigned(cpu->esi), unsigned(cpu->edi));
}

// Stall report: what the kernel says about the host thread that holds the execution lock, and the atomic section.
// A holder that is running (not waiting) for the whole stall is spinning or looping; one that waits names what for.
static void logLockOwner()
{
    Mutex* mutex = s_executionMutex.load(std::memory_order_relaxed);
    const int owner = mutex ? mutex->owner() : 0;
    // An atomic_flag cannot be read: it is taken for a moment when it turns out to be free.
    const bool taken = x86::g_atomicSection.test_and_set(std::memory_order_acquire);
    if (!taken)
        x86::g_atomicSection.clear(std::memory_order_release);
    pf::logInfo("stall: atomic section %s, %u sleeps for it so far", taken ? "taken" : "free",
                unsigned(x86::atomicSectionWaits()));
    if (!owner)
    {
        pf::logInfo("stall: the execution lock has no owner thread");
        return;
    }
    for (int pass = 0; pass < 2; ++pass)
    {
        SceKernelThreadInfo info;
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        const int result = sceKernelGetThreadInfo(owner, &info);
        if (result < 0)
        {
            pf::logInfo("stall: execution lock owner host thread 0x%x: no thread info (0x%08x)", unsigned(owner),
                        unsigned(result));
            return;
        }
        info.name[sizeof(info.name) - 1] = 0;
        pf::logInfo("stall: execution lock owner host thread 0x%x '%s': status 0x%x, priority %d (initial %d), core "
                    "mask 0x%x, on core %d (last %d), wait type 0x%x id 0x%x, run clock %llu us", unsigned(owner),
                    info.name, unsigned(info.status), int(info.currentPriority), int(info.initPriority),
                    unsigned(info.currentCpuAffinityMask), int(info.currentCpuId), int(info.lastExecutedCpuId),
                    unsigned(info.waitType), unsigned(info.waitId), (unsigned long long)info.runClocks);
        // A second reading 100 ms later: a run clock that grows by ~100 ms is a thread that never stops.
        if (pass == 0)
            pf::sleepUs(100000);
    }
}

static const uint64_t StallUs = 8000000;

// Setting debug_watch: guest values the watchdog logs every 10 s when they change, e.g.
// "a98284>bc9c,a61290:b". Each entry is hex addresses joined by '>' (read a pointer at the address, add the next
// offset); ":b" reads a byte, else a word. Unreadable chains log as such.
// Setting debug_scan: a text the watchdog looks for in guest memory every 10 s (from the image base up), logging
// each address where it starts, with the 16 bytes before it, while the set of addresses changes.
static void logFinds()
{
    static const std::string s_text = pf::Config::getString("debug_scan", "");
    static std::string s_last;
    if (s_text.empty())
        return;
    std::string found;
    unsigned hits = 0;
    const size_t n = s_text.size();
    x86::reg32 end = 0x400000;
    while (MemMap::isGuestRange(end + 0x100000, 1))
        end += 0x100000;
    for (x86::reg32 a = 0x400000; hits < 12 && a + n < end; ++a)
    {
        const void* p = memchr(g_guestBase + a, s_text[0], end - n - a);
        if (!p)
            break;
        a = x86::reg32(static_cast<const uint8_t*>(p) - g_guestBase);
        if (memcmp(g_guestBase + a, s_text.data(), n) != 0)
            continue;
        char line[128];
        int at = snprintf(line, sizeof(line), " %08x[", unsigned(a));
        for (int k = 16; k > 0; --k)
            at += snprintf(line + at, sizeof(line) - at, "%02x", unsigned(g_guestBase[a - k]));
        snprintf(line + at, sizeof(line) - at, "]");
        found += line;
        ++hits;
    }
    static bool s_sized = false;
    if (!s_sized)
        pf::logInfo("debug_scan: scanning %u MB", unsigned((end - 0x400000) >> 20));
    s_sized = true;
    if (found != s_last)
        pf::logInfo("debug_scan \"%s\":%s", s_text.c_str(), found.empty() ? " none" : found.c_str());
    s_last = found;
}

static void logWatches()
{
    static std::string s_spec = pf::Config::getString("debug_watch", "");
    static uint32_t s_last[16];
    static bool s_known[16];
    if (s_spec.empty())
        return;
    unsigned index = 0;
    size_t begin = 0;
    while (begin < s_spec.size() && index < 16)
    {
        size_t end = s_spec.find(',', begin);
        if (end == std::string::npos)
            end = s_spec.size();
        const std::string entry = s_spec.substr(begin, end - begin);
        begin = end + 1;
        const bool byteRead = entry.size() > 2 && entry.compare(entry.size() - 2, 2, ":b") == 0;
        const std::string chain = byteRead ? entry.substr(0, entry.size() - 2) : entry;
        uint32_t address = 0;
        bool readable = true;
        size_t at = 0;
        for (bool first = true; at <= chain.size(); first = false)
        {
            size_t next = chain.find('>', at);
            if (next == std::string::npos)
                next = chain.size();
            const uint32_t offset = uint32_t(strtoul(chain.substr(at, next - at).c_str(), nullptr, 16));
            if (!first)
            {
                if (!MemMap::isGuestRange(address, 4))
                {
                    readable = false;
                    break;
                }
                memcpy(&address, g_guestBase + address, 4);
            }
            address += offset;
            at = next + 1;
        }
        uint32_t value = 0;
        if (readable && MemMap::isGuestRange(address, byteRead ? 1 : 4))
            memcpy(&value, g_guestBase + address, byteRead ? 1 : 4);
        else
            readable = false;
        if (!readable)
            value = 0xdeadbeef;
        if (!s_known[index] || s_last[index] != value)
        {
            s_known[index] = true;
            s_last[index] = value;
            if (readable)
                pf::logInfo("watch: %s = 0x%08x (%d)", entry.c_str(), unsigned(value), int(value));
            else
                pf::logInfo("watch: %s not readable", entry.c_str());
        }
        ++index;
    }
}

static std::vector<HostReport> s_hostReports;

void addHostReport(HostReport report)
{
    s_hostReports.push_back(report);
}

static void logHostReports()
{
    std::string line = "memory: host use:";
    for (HostReport report : s_hostReports)
        report(line);
    pf::logInfo("%s", line.c_str());
}

static void logGuestStack(const char* who, const x86::CPU* cpu)
{
    if (!cpu)
        return;
    const x86::reg32 esp = cpu->esp;
    // The thread may have ended meanwhile: only a stack pointer inside the guest arena is followed.
    if (esp < 0x1000 || esp >= MemMap::arenaSize() || MemMap::arenaSize() - esp < 0x2004)
    {
        pf::logInfo("stall: %s esp 0x%08x is outside the guest arena", who, unsigned(esp));
        return;
    }
    char line[512];
    int length = snprintf(line, sizeof(line), "stall: %s esp 0x%08x, code addresses on the stack:", who, unsigned(esp));
    unsigned found = 0;
    for (x86::reg32 slot = esp & ~3u; slot < esp + 0x2000 && found < 24 && length < int(sizeof(line)) - 12; slot += 4)
    {
        x86::reg32 word;
        memcpy(&word, g_guestBase + slot, 4);
        if (word >= 0x00401000 && word < 0x009c1000)
        {
            length += snprintf(line + length, sizeof(line) - length, " %08x", unsigned(word));
            ++found;
        }
    }
    pf::logInfo("%s", line);
}

static std::atomic<int> s_mainThread{0};

// Setting hitch_probe_ms=N (default 0: off): when a frame takes longer than N ms, logs once per such frame what the
// main thread waits on (kernel wait type and object, named where the kernel knows it), whether the execution lock is
// held, and the guest return addresses on the main thread's stack. Checked every 50 ms.
static void probeHitch(const x86::CPU* mainCpu, uint64_t idle, uint32_t thresholdMs, bool& reported)
{
    if (idle < uint64_t(thresholdMs) * 1000)
    {
        reported = false;
        return;
    }
    if (reported)
        return;
    reported = true;
    SceKernelThreadInfo info;
    info.size = sizeof(info);
    const int thread = s_mainThread.load(std::memory_order_relaxed);
    if (!thread || sceKernelGetThreadInfo(thread, &info) < 0)
        return;
    char name[32] = "?";
    SceKernelMutexInfo mutex;
    mutex.size = sizeof(mutex);
    SceKernelSemaInfo sema;
    sema.size = sizeof(sema);
    SceKernelEventFlagInfo flag;
    flag.size = sizeof(flag);
    const char* lw = pf::LwMutex::nameOf(uint32_t(info.waitId));
    if (lw)
        snprintf(name, sizeof(name), "lw %s", lw);
    else if (sceKernelGetMutexInfo(info.waitId, &mutex) >= 0)
        memcpy(name, mutex.name, sizeof(name));
    else if (sceKernelGetSemaInfo(info.waitId, &sema) >= 0)
        memcpy(name, sema.name, sizeof(name));
    else if (sceKernelGetEventFlagInfo(info.waitId, &flag) >= 0)
        memcpy(name, flag.name, sizeof(name));
    name[31] = 0;
    const x86::CPU* holder = s_holderCpu.load(std::memory_order_relaxed);
    pf::logInfo("hitch: frame over %u ms: main thread status 0x%x wait type 0x%x on 0x%08x %s, execution lock %s",
                unsigned(idle / 1000), unsigned(info.status), unsigned(info.waitType), unsigned(info.waitId), name,
                !s_lockHeld.load(std::memory_order_relaxed) ? "free" : holder == mainCpu ? "held by main" : "held");
    logGuestStack("hitch main thread", mainCpu);
    if (holder && holder != mainCpu)
        logGuestStack("hitch lock holder", holder);
}

static int watchdogRun(void* argument)
{
    const x86::CPU* mainCpu = static_cast<const x86::CPU*>(argument);
    bool stalled = false, hitchReported = false;
    const uint32_t hitchMs = uint32_t(std::max(0, pf::Config::getInt("hitch_probe_ms", 0)));
    pf::logInfo("stall: watchdog started%s", hitchMs ? " (hitch probe on)" : "");
    for (unsigned tick = 1;; ++tick)
    {
        if (hitchMs)
        {
            for (int k = 0; k < 40; ++k)
            {
                pf::sleepMs(50);
                probeHitch(mainCpu, pf::ticksUs() - s_lastFrameUs.load(std::memory_order_relaxed), hitchMs,
                           hitchReported);
            }
        }
        else
            pf::sleepMs(2000);
        // Keeps the Vita from dimming, turning the screen off or suspending while nobody presses a button (a game
        // driven by auto_input, a long loading screen). Without it, runs 106-123 froze in file I/O ~20 s after the
        // start once the user had been away for a while.
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
        // Guest page 0 should stay zero: Carbon's allocator bMalloc 00476b20 writes there when a pool is out of
        // memory (the Mac port's notes), which no port notices. Logged once per new nonzero word.
        {
            static uint32_t s_seen[16];
            static unsigned s_seenCount = 0;
            for (uint32_t offset = 0; offset < 0x1000 && s_seenCount < 16; offset += 4)
            {
                uint32_t word;
                memcpy(&word, g_guestBase + offset, 4);
                if (!word)
                    continue;
                bool known = false;
                for (unsigned k = 0; k < s_seenCount; ++k)
                    known = known || s_seen[k] == (offset << 20 ^ word);
                if (known)
                    continue;
                s_seen[s_seenCount++] = offset << 20 ^ word;
                pf::logError("memory: guest address 0x%03x holds 0x%08x (a write through a null pointer: the "
                             "allocator's out-of-memory path?)", unsigned(offset), unsigned(word));
            }
        }
        if (tick % 5 == 0)
            logWatches();
        logFinds();
        const uint64_t idle = pf::ticksUs() - s_lastFrameUs.load(std::memory_order_relaxed);
        if (tick % 5 == 0)
        {
            // The host (newlib) heap too: issue #5 died with it full (26 MB in use) after 30-40 minutes.
            const struct mallinfo host = mallinfo();
            unsigned reopens = 0;
            unsigned long long reopenUs = 0;
            File::reopenStats(reopens, reopenUs);
            // Battery too: unattended tests run for hours, and twice the Vita went off with an empty battery. A change
            // of the charger state and the low marks get a line of their own ("power:").
            const int battery = scePowerGetBatteryLifePercent(), temp = scePowerGetBatteryTemp();
            const int power = scePowerIsBatteryCharging() ? 2 : scePowerIsPowerOnline() ? 1 : 0;
            static const char* const powerNames[] = { "on battery", "on the charger", "charging" };
            static int s_lastPower = -1, s_lowMark = 100;
            if (power != s_lastPower)
            {
                if (s_lastPower >= 0)
                    pf::logInfo("power: %s -> %s at battery %d %%", powerNames[s_lastPower], powerNames[power], battery);
                s_lastPower = power;
            }
            for (const int mark : { 15, 10, 5 })
                if (battery >= 0 && battery <= mark && s_lowMark > mark)
                {
                    s_lowMark = mark;
                    pf::logInfo("power: battery low, %d %% (%s)", battery, powerNames[power]);
                }
            if (battery > 20)
                s_lowMark = 100;
            x86::reg32 arenaFreeKb = 0, arenaLargestKb = 0;
            MemMap::freeSummary(arenaFreeKb, arenaLargestKb);
            // The system's free memory and the time of day: a player's "at 21:40 a message appeared" can be matched.
            SceKernelFreeMemorySizeInfo freeInfo;
            memset(&freeInfo, 0, sizeof(freeInfo));
            freeInfo.size = sizeof(freeInfo);
            sceKernelGetFreeMemorySize(&freeInfo);
            SceDateTime clock;
            memset(&clock, 0, sizeof(clock));
            sceRtcGetCurrentClockLocalTime(&clock);
            pf::logInfo("stall: watchdog alive, last frame %u ms ago, %d guest files open (%d parked, %u reopened in "
                        "%llu ms, %u opened without a descriptor), host heap %u KB in use, battery %d %% (%s, %d.%d C), "
                        "guest arena %u KB free, largest range %u KB; free user %d KB, cdram %d KB, phycont %d KB; "
                        "clock %02d:%02d:%02d", unsigned(idle / 1000),
                        File::openCount(), File::parkedCount(), reopens, reopenUs / 1000, File::lazyOpens(),
                        unsigned(host.uordblks / 1024), battery, powerNames[power],
                        temp / 100, (temp >= 0 ? temp : -temp) / 10 % 10, unsigned(arenaFreeKb),
                        unsigned(arenaLargestKb), freeInfo.size_user / 1024, freeInfo.size_cdram / 1024,
                        freeInfo.size_phycont / 1024, int(clock.hour), int(clock.minute), int(clock.second));
        }
        if (tick % 15 == 0 && !s_hostReports.empty())
            logHostReports();
        // Every 2 s: a process that dies keeps only synced lines (run 73b lost its last ~10 s).
        pf::logSync();
        if (idle < StallUs)
        {
            if (stalled)
            {
                pf::logInfo("stall: frames again");
                pf::sampler::mark(0);
            }
            stalled = false;
            continue;
        }
        if (stalled)
            continue;
        stalled = true;
        pf::sampler::mark(1);   // sampler=on: `samples.py --mark 1` counts only the stalled time
        const x86::CPU* holder = s_holderCpu.load(std::memory_order_relaxed);
        pf::logInfo("stall: no frame for %u s, execution lock %s", unsigned(idle / 1000000),
                    s_lockHeld.load(std::memory_order_relaxed) ? "held" : "free");
        logGameLockWait();
        logLockOwner();
        logGuestStack(holder == mainCpu ? "lock holder (main thread)" : "lock holder", holder);
        // The memory picture at the stall (run 39: a loader that found no room in a game pool froze instead of
        // stopping: its assert is a write to address 0, which is plain guest memory here).
        pf::logSync();
        MemMap::report(0);
        pf::logSync();
        if (holder != mainCpu)
            logGuestStack("main thread", mainCpu);
    }
    return 0;
}

// Time of the newest Present (pf::ticksUs), 0 before the first; declared where used (src/nfsc/load_trace.cpp).
uint64_t lastFrameUs()
{
    return s_lastFrameUs.load(std::memory_order_relaxed);
}

void WinApplication::noteFrame()
{
    s_lastFrameUs.store(pf::ticksUs(), std::memory_order_relaxed);
    if (!s_watchdog)
    {
        s_mainThread.store(sceKernelGetThreadId(), std::memory_order_relaxed);
        // Guest memory exhausted: the allocating thread holds the execution lock, its stack names the caller.
        // Direct calls leave no return address there (run 34 showed only SEH handlers), so the registers and the raw
        // words go into the log too: arguments and saved registers identify the frame.
        static const auto logRequester = [] {
            const x86::CPU* cpu = s_holderCpu.load(std::memory_order_relaxed);
            if (!cpu)
                return;
            logGuestStack("guest memory requested by", cpu);
            pf::logInfo("memory: requester eax %08x ecx %08x edx %08x ebx %08x ebp %08x esi %08x edi %08x",
                        unsigned(cpu->eax), unsigned(cpu->ecx), unsigned(cpu->edx), unsigned(cpu->ebx),
                        unsigned(cpu->ebp), unsigned(cpu->esi), unsigned(cpu->edi));
            char line[512];
            int length = 0;
            for (x86::reg32 slot = cpu->esp & ~3u; slot < (cpu->esp & ~3u) + 4 * 40; slot += 4)
            {
                x86::reg32 word;
                memcpy(&word, g_guestBase + slot, 4);
                length += snprintf(line + length, sizeof(line) - length, " %08x", unsigned(word));
            }
            pf::logInfo("memory: requester stack words:%s", line);
        };
        MemMap::addReport(logRequester);
        heap::setLargeHook(logRequester);
        // High priority: it sleeps almost always, and threads spinning at normal priority must not starve it.
        s_watchdog = new pf::Thread("stall_watchdog", &watchdogRun, &m_cpu, pf::Thread::PriorityHigh, 16 * 1024,
                                    pf::Thread::CpuAll);
        s_watchdog->start();
    }
}

// Thread blocks and guest stacks of returned runThread calls, reused: timer callbacks run about 125 times a second,
// and finding 1 MB in the guest memory map takes a long first-fit search.
struct ThreadMemory
{
    MemMap* block;
    MemMap* stack;
};
static std::vector<ThreadMemory> s_threadMemory;
static pf::LwMutex s_threadMemoryLock("thread_memory");

// Holds one thread block and stack for the duration of a runThread call.
class ThreadMemoryLease
{
public:
    ThreadMemoryLease()
    {
        pf::LwLockGuard guard(s_threadMemoryLock);
        if (s_threadMemory.empty())
        {
            m_memory = ThreadMemory{ new MemMap(teb::Size, MemMap::Low, pf::perf::AllocThread),
                                     new MemMap(1024 * 1024, MemMap::Low, pf::perf::AllocThread) };
        }
        else
        {
            m_memory = s_threadMemory.back();
            s_threadMemory.pop_back();
        }
    }

    ~ThreadMemoryLease()
    {
        pf::LwLockGuard guard(s_threadMemoryLock);
        s_threadMemory.push_back(m_memory);
    }

    const MemMap& block() const { return *m_memory.block; }
    const MemMap& stack() const { return *m_memory.stack; }

private:
    ThreadMemoryLease(const ThreadMemoryLease&) = delete;
    ThreadMemoryLease& operator=(const ThreadMemoryLease&) = delete;
    ThreadMemory m_memory;
};

static void freeThreadMemory()
{
    pf::LwLockGuard guard(s_threadMemoryLock);
    for (const ThreadMemory& memory : s_threadMemory)
    {
        delete memory.stack;
        delete memory.block;
    }
    s_threadMemory.clear();
}

// The method table doubles while methods register beyond half of it; reserveMethods presizes it.
static const x86::reg32 s_initialMethodSlotBits = 10;

static ForeignCodeResolver s_foreignCodeResolver = nullptr;

void setForeignCodeResolver(ForeignCodeResolver resolver)
{
    s_foreignCodeResolver = resolver;
}

[[noreturn]] static void missingMethod(x86::reg32 address, const x86::CPU* caller = nullptr)
{
    pf::logError("dynamic_call: no method registered at guest address 0x%08x", address);
    // Evidence for code the game made at run time: the bytes there, the nearest audio bank header ("ABKC") below it
    // and the call chain on the calling thread's stack (the lock holder).
    if (address >= 0x1000 && address < 0xfff00000)
    {
        const x86::reg8* p = g_guestBase + address;
        pf::logError("dynamic_call: bytes %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x", p[0], p[1], p[2],
                     p[3], p[4], p[5], p[6], p[7], p[8], p[9], p[10], p[11]);
        for (x86::reg32 at = address & ~3u, limit = 0; at >= 0x1000 && limit < 0x400000; at -= 4, limit += 4)
        {
            x86::reg32 word;
            memcpy(&word, g_guestBase + at, 4);
            if (word == 0x434b4241)
            {
                pf::logError("dynamic_call: ABKC header at 0x%08x (target at +0x%x)", unsigned(at),
                             unsigned(address - at));
                break;
            }
        }
    }
    // The calling thread's stack (the d3d queue thread has its own CPU, not the lock holder's).
    const x86::CPU* holder = s_holderCpu.load(std::memory_order_relaxed);
    logGuestStack("caller", caller ? caller : holder);
    if (caller && holder && holder != caller)
        logGuestStack("lock holder", holder);
    pf::logSync();
    __builtin_trap();
}

// Empty slots hold address 0, so only a call to guest address 0 reaches this.
__attribute__((noinline)) static void callAddressZero(WinApplication* application, x86::CPU& cpu)
{
    RC_USE(application);
    // The native caller (look the offsets up in the ELF: callAddressZero's own address minus the offset).
    const uintptr_t self = uintptr_t(&callAddressZero);
    pf::logError("dynamic_call: address 0 called from host 0x%08x (callAddressZero 0x%08x)",
                 unsigned(uintptr_t(__builtin_return_address(0))), unsigned(self));
    pf::logError("dynamic_call: eax %08x ecx %08x edx %08x ebx %08x esi %08x edi %08x ebp %08x", unsigned(cpu.eax),
                 unsigned(cpu.ecx), unsigned(cpu.edx), unsigned(cpu.ebx), unsigned(cpu.esi), unsigned(cpu.edi),
                 unsigned(cpu.ebp));
    // The stack first, and on disk: the words at edx below can be outside guest memory (a crash of 2026-12-26
    // had edx = 0xf1000014 and the report ended here).
    logGuestStack("caller", &cpu);
    {
        // The native call chain: words on the host stack that point into this program's code (odd: Thumb).
        // Resolve them in the ELF like the address above. Recompiled calls push no guest return address.
        const uintptr_t* sp = static_cast<const uintptr_t*>(__builtin_frame_address(0));
        char line[400];
        int length = snprintf(line, sizeof(line), "dynamic_call: host stack:");
        for (unsigned i = 0, found = 0; i < 400 && found < 28 && length < int(sizeof(line)) - 12; ++i)
            if ((sp[i] & 1) && sp[i] > self - 0x01c00000 && sp[i] < self + 0x01c00000)
            {
                length += snprintf(line + length, sizeof(line) - length, " %08x", unsigned(sp[i]));
                ++found;
            }
        pf::logError("%s", line);
    }
    pf::logSync();
    if (cpu.edx >= 0x1000 && cpu.edx < 0xfff00000)
    {
        const x86::reg32* v = reinterpret_cast<const x86::reg32*>(g_guestBase + (cpu.edx & ~3u));
        pf::logError("dynamic_call: words at edx: %08x %08x %08x %08x ... +0xa0: %08x %08x %08x %08x", v[0], v[1], v[2],
                     v[3], v[40], v[41], v[42], v[43]);
    }
    missingMethod(0, &cpu);
}

GenericResource::GenericResource()
    :   m_resourceIndex(0)
{
    s_resourceCount.fetch_add(1);
}

GenericResource::~GenericResource()
{
    RC_ASSERT(m_resourceIndex == 0);
    s_resourceCount.fetch_sub(1);
}

void GenericResource::setResourceIndex(x86::reg32 resourceIndex)
{
    RC_ASSERT(!resourceIndex || !m_resourceIndex);
    m_resourceIndex = resourceIndex;
}

x86::reg32 GenericResource::getResourceIndex() const
{
    return m_resourceIndex;
}


WinApplication::WinApplication(const char* appName, x86::reg32 baseAddress, const std::vector<Section>& sections)
    :   m_appName(nullptr)
    ,   m_appNameW(nullptr)
    ,   m_env(nullptr)
    ,   m_executionContext(new Mutex("ExecutionContext", Mutex::KernelPriority))
    ,   m_preemptWaiters(0)
    ,   m_contextDepth(0)
    ,   m_resourceContext(new Mutex("Resource"))
    ,   m_methodSlots((x86::reg32(1) << s_initialMethodSlotBits) + 1, MethodSlot{0, &callAddressZero})
    ,   m_methodShift(32 - s_initialMethodSlotBits)
    ,   m_cpu{}
{
    s_executionMutex.store(m_executionContext, std::memory_order_relaxed);
    s_reportApp.store(this, std::memory_order_relaxed);
    MemMap::init(baseAddress, sections);
    m_appName = new MemMap(4096);
    m_appNameW = new MemMap(4096);
    m_env = new MemMap(4096);
    ddraw::s_dDrawRegistry->registerSymbols(this);
    kernel32::registerModules(this);
    scheduler::configureGameThreads();
    Event::init();
    Timer::init();
    com::InitialiseComMemory(this);
    strcpy(&getMemory<char>(m_appName->getBlockStart()), appName);
    getMemory<char>(m_env->getBlockStart()) = 0;
    WCHAR* wchar = &getMemory<WCHAR>(m_appNameW->getBlockStart());
    for (const char* appNameW = appName; *appNameW; ++wchar, ++appNameW)
    {
        *wchar = WCHAR(*appNameW);
    }
    *wchar = 0;
}

WinApplication::~WinApplication()
{
    // Timer callbacks and guest threads stop first so no guest code runs while resources are freed.
    Timer::fini();
    Thread::terminateAll();
    freeThreadMemory();
    delete m_appNameW;
    delete m_appName;
    // Highest handles first: later objects depend on earlier ones (sound buffers on their device).
    m_resourceContext->lock();
    while (!m_resources.empty())
    {
        std::map<x86::reg32, GenericResource*>::iterator it = --m_resources.end();
        GenericResource* resource = it->second;
        m_resources.erase(it);
        resource->setResourceIndex(0);
        delete resource;
    }
    m_resourceContext->unlock();
    Event::fini();
    MemMap::fini();
    delete m_resourceContext;
    delete m_executionContext;
    RC_ASSERT(s_resourceCount.load() == 0);
}

void WinApplication::setEnvironment(std::initializer_list<const char*> variables)
{
    char* block = &getMemory<char>(m_env->getBlockStart());
    const char* const end = block + m_env->getBlockSize() - 1;
    for (const char* variable : variables)
    {
        const size_t length = strlen(variable) + 1;
        if (block + length >= end)
            break;
        memcpy(block, variable, length);
        block += length;
    }
    *block = 0;
}

x86::reg32 WinApplication::allocateResourceFixed(GenericResource *resource, x86::reg32 fixedHandle)
{
    RC_ASSERT((fixedHandle < 0x20000) || (fixedHandle > 0x20000 + 0x30000));
    m_resourceContext->lock();
    resource->setResourceIndex(fixedHandle);
    bool inserted = m_resources.insert(std::make_pair(fixedHandle, resource)).second;
    RC_ASSERT(inserted);
    m_resourceContext->unlock();
    return fixedHandle;
}

x86::reg32 WinApplication::allocateResource(GenericResource *resource)
{
    m_resourceContext->lock();
    x86::reg32 resourceIndex = ++s_resourceIndex + 0x20000;
    resource->setResourceIndex(resourceIndex);
    bool inserted = m_resources.insert(std::make_pair(resourceIndex, resource)).second;
    RC_ASSERT(inserted);
    m_resourceContext->unlock();
    return resourceIndex;
}

GenericResource* WinApplication::getResource(x86::reg32 resource)
{
    GenericResource* result = nullptr;
    m_resourceContext->lock();
    std::map<x86::reg32, GenericResource*>::iterator it = m_resources.find(resource);
    if (it != m_resources.end())
    {
        result = it->second;
    }
    else
    {
        result = nullptr;
    }
    m_resourceContext->unlock();
    return result;
}

// Deleted outside the resource lock: a destructor may wait for a thread that needs it.
bool WinApplication::freeResource(x86::reg32 resource)
{
    m_resourceContext->lock();
    std::map<x86::reg32, GenericResource*>::iterator it = m_resources.find(resource);
    if (it == m_resources.end())
    {
        m_resourceContext->unlock();
        return false;
    }
    GenericResource* object = it->second;
    m_resources.erase(it);
    m_resourceContext->unlock();
    object->setResourceIndex(0);
    delete object;
    return true;
}

void WinApplication::reserveMethods(x86::reg32 count)
{
    while (count * 4 > methodSlotCount())
        growMethodTable();
}

void WinApplication::registerMethod(x86::reg32 pointer, Method method)
{
    RC_ASSERT(pointer != 0);
    RC_ASSERT(m_methodNames.find(pointer) == m_methodNames.end());
    m_methodNames[pointer] = std::move(method.name);
    if (m_methodNames.size() * 2 > methodSlotCount())
        growMethodTable();
    insertMethod(pointer, method.method);
}

MethodPtr WinApplication::replaceMethod(x86::reg32 pointer, MethodPtr method)
{
    const MethodPtr previous = findMethod(pointer);
    insertMethod(pointer, method);
    return previous;
}

const char* WinApplication::getMethodName(x86::reg32 address) const
{
    std::unordered_map<x86::reg32, std::string>::const_iterator it = m_methodNames.find(address);
    return it != m_methodNames.end() ? it->second.c_str() : nullptr;
}

MethodPtr WinApplication::findMethod(x86::reg32 address) const
{
    const x86::reg32 mask = methodSlotCount() - 1;
    for (x86::reg32 i = methodSlot(address); ; i = (i + 1) & mask)
    {
        const MethodSlot& slot = m_methodSlots[i];
        if (slot.address == address)
            return slot.method;
        if (slot.address == 0)
        {
            // Not cached: foreign code comes and goes with the data that holds it.
            if (const MethodPtr foreign = s_foreignCodeResolver ? s_foreignCodeResolver(address) : nullptr)
                return foreign;
            missingMethod(address);
        }
    }
}

// Stores at the first slot holding the address or empty.
void WinApplication::insertMethod(x86::reg32 address, MethodPtr method)
{
    const x86::reg32 mask = methodSlotCount() - 1;
    x86::reg32 i = methodSlot(address);
    while (m_methodSlots[i].address != 0 && m_methodSlots[i].address != address)
        i = (i + 1) & mask;
    m_methodSlots[i] = MethodSlot{address, method};
}

void WinApplication::growMethodTable()
{
    std::vector<MethodSlot> slots(methodSlotCount() * 2 + 1, MethodSlot{0, &callAddressZero});
    slots.swap(m_methodSlots);
    --m_methodShift;
    for (std::vector<MethodSlot>::const_iterator it = slots.begin(); it != slots.end(); ++it)
    {
        if (it->address)
            insertMethod(it->address, it->method);
    }
}

int WinApplication::runThread(x86::CPU& cpu, x86::reg32 entryPoint, std::initializer_list<x86::reg32> arguments,
                              bool threadLock, bool preempts)
{
    if (!m_cpu.terminate)
    {
        const ThreadMemoryLease memory;
        // A new thread block is zeroed, as on Windows.
        const x86::reg32 block = memory.block().getBlockStart();
        const x86::reg32 stackTop = memory.stack().getBlockStart() + memory.stack().getBlockSize();
        memset(&getMemory<x86::reg8>(block), 0, teb::Size);
        cpu.init(block, entryPoint);
        getMemory<x86::reg32>(block + teb::ExceptionList) = 0xffffffff;
        getMemory<x86::reg32>(block + teb::StackBase) = stackTop;
        getMemory<x86::reg32>(block + teb::StackLimit) = memory.stack().getBlockStart();
        getMemory<x86::reg32>(block + teb::Self) = block;
        getMemory<x86::reg32>(block + teb::ProcessId) = teb::GuestProcessId;
        getMemory<x86::reg32>(block + teb::ThreadId) = Thread::currentThreadId();
        getMemory<Mutex*>(block + ThreadLockOffset) = threadLock ? m_executionContext : nullptr;
        if (preempts)
            scheduler::raiseCurrentLevel(scheduler::LevelAboveNormal);
        getMemory<ThreadControl*>(block + ThreadControlOffset) = scheduler::currentControl();
        LockContext ctx(*this, cpu);
        // A return address slot with the arguments above it, below 4 spare bytes.
        cpu.esp = stackTop - 8 - 4 * x86::reg32(arguments.size());
        x86::reg32 slot = cpu.esp + 4;
        for (x86::reg32 argument : arguments)
        {
            getMemory<x86::reg32>(slot) = argument;
            slot += 4;
        }
        getMemory<x86::reg32>(cpu.esp) = 0;
        dynamic_call(entryPoint, cpu);
        return int(cpu.eax);
    }
    else
    {
        return 0;
    }
}

// Setting lock_boost (default on): the holder of the execution lock runs at the highest priority while the game thread
// waits for it. Guest helper threads (core 3, priority 96) take the lock for short calls ~200 times a second; the Direct3D
// queue thread (70) and the command list worker (80) on the same core preempted them inside, and the game thread waited
// 10-27 ms for the lock after about every fourth display call (timelines tl_r72h1/h0, 2026-12-22: ~4 ms per frame on
// average). The waiter puts the old priority back once it has the lock.
static const uint32_t BoostAfterUs = 100;   // most waits end by themselves sooner
static const uint32_t BoostCheckUs = 1000;  // then the lock may have a new holder
// No raise lasts longer than this: measured waits end within 10-27 ms. A holder that never lets go (a hang) must not
// keep the highest priority, which would take its core from everything else on the Vita.
static const uint32_t BoostMaxUs = 200000;
static const int BoostPriority = pf::Thread::PriorityHigh;
static std::atomic<bool> s_boostBusy{false};    // one waiter at a time changes priorities

struct GameLockWaits
{
    static const int Holders = 8;
    uint32_t count = 0, us = 0, maxUs = 0, boosted = 0;
    uint32_t holder[Holders] = {}, holderCount[Holders] = {}, holderUs[Holders] = {};
    uint32_t since = 0;
};
static GameLockWaits s_lockWaits;   // game thread only, waits from HoldMinUs on (timing_log, timeline)

static void noteGameLockWait(uint32_t start, uint32_t end, uint32_t holder, bool boosted)
{
    GameLockWaits& w = s_lockWaits;
    const uint32_t us = end - start;
    if (us >= pf::timeline::HoldMinUs)
    {
        pf::timeline::span(pf::timeline::KindRelock, start, end, (holder & 0xffff) | (boosted ? 0x10000u : 0));
        ++w.count;
        w.us += us;
        w.maxUs = std::max(w.maxUs, us);
        w.boosted += boosted;
        for (int i = 0; i < GameLockWaits::Holders; ++i)
            if (!w.holderCount[i] || w.holder[i] == holder)
            {
                w.holder[i] = holder;
                ++w.holderCount[i];
                w.holderUs[i] += us;
                break;
            }
    }
    if (!w.since)
        w.since = end;
    if (end - w.since < 10000000u)
        return;
    char text[256];
    int n = 0;
    text[0] = 0;
    for (int i = 0; i < GameLockWaits::Holders && w.holderCount[i] && n < int(sizeof(text)); ++i)
        n += snprintf(text + n, sizeof(text) - n, " #%u %u/%.1f", unsigned(w.holder[i]), unsigned(w.holderCount[i]),
                      double(w.holderUs[i]) / 1000.0);
    pf::logInfo("exec_lock: 10 s, the game thread waited %u times, %.1f ms (max %.1f), holder raised %u times; by first "
                "holder (guest thread count/ms):%s", unsigned(w.count), double(w.us) / 1000.0, double(w.maxUs) / 1000.0,
                unsigned(w.boosted), text);
    w = GameLockWaits();
    w.since = end;
}

extern std::atomic<x86::reg32> g_underrunFramesTotal;     // audio.cpp

static void lockAsGame(Mutex* executionContext)
{
    if (executionContext->tryLock())
        return;
    static pf::LazyBool s_setting;
    bool boost = s_setting.get("lock_boost", true);
    // Setting lock_boost_ab=N (test, default 0 = off): lock_boost only in every second window of N milliseconds.
    // The audio underrun frames of each window (audio.cpp g_underrunFramesTotal) are added up per phase and logged
    // every 30 s: with and without it inside one run, finer than the 20-30 s bursts the underruns come in.
    static pf::LazyInt s_ab;
    const int ab = s_ab.get("lock_boost_ab", 0);
    if (ab > 0 && boost)
    {
        static int s_phase = -1;
        static uint32_t s_seen = 0, s_frames[2] = {}, s_windows[2] = {};
        static uint64_t s_logged = 0;
        const uint64_t now = pf::ticksUs();
        const int phase = int((now / 1000 / uint64_t(ab)) & 1);
        if (phase != s_phase)
        {
            const uint32_t total = g_underrunFramesTotal.load(std::memory_order_relaxed);
            if (s_phase >= 0)
            {
                s_frames[s_phase] += total - s_seen;
                ++s_windows[s_phase];
            }
            s_seen = total;
            s_phase = phase;
            if (now - s_logged >= 30000000)
            {
                s_logged = now;
                pf::logInfo("lock_boost_ab: underrun frames so far with lock_boost on %u in %u windows, off %u in %u "
                            "windows (%d ms each)", unsigned(s_frames[0]), unsigned(s_windows[0]),
                            unsigned(s_frames[1]), unsigned(s_windows[1]), ab);
            }
        }
        boost = !phase;
    }
    const bool timed = pf::perf::timed();
    const uint32_t start = timed ? pf::perf::now() : 0;
    int first = 0;              // the owner when the wait turned out to be a long one
    bool raised = false;
    s_gameLockWaitSince.store(pf::ticksUs(), std::memory_order_relaxed);
    if (!boost || s_boostBusy.exchange(true, std::memory_order_acquire))
    {
        if (!timed || !executionContext->lockForUs(BoostAfterUs))
        {
            first = timed ? executionContext->owner() : 0;
            executionContext->lock();
        }
        s_gameLockWaitSince.store(0, std::memory_order_relaxed);
    }
    else
    {
        int host = 0, base = 0;     // the raised thread and its own priority
        const auto restore = [&]
        {
            // A thread that changed its priority meanwhile keeps it.
            if (host && pf::Thread::priorityOf(host) == BoostPriority)
                pf::Thread::tryPriority(host, base);
            host = 0;
        };
        uint32_t waited = 0;
        bool gaveUp = false;
        for (uint32_t wait = BoostAfterUs; !executionContext->lockForUs(wait); wait = BoostCheckUs)
        {
            waited += wait;
            const int holder = executionContext->owner();
            if (!first)
                first = holder;
            if (gaveUp)
                continue;
            if (waited >= BoostMaxUs)
            {
                gaveUp = true;
                const int was = host, own = base;
                restore();
                if (s_raiseGiveUps.fetch_add(1, std::memory_order_relaxed) < 80)
                    pf::logInfo("exec_lock: the game thread has waited %u ms for the execution lock (holder 0x%x): the "
                                "raise of host thread 0x%x is taken back (own priority %d)", unsigned(waited / 1000),
                                unsigned(holder), unsigned(was), own);
                // Who holds it and where (the thread that took the lock last; read while it runs, like the stall
                // report's): which call keeps the lock for 200 ms.
                if (s_raiseGiveUps.load(std::memory_order_relaxed) <= 80)
                    if (const x86::CPU* holderCpu = s_holderCpu.load(std::memory_order_relaxed))
                    {
                        logGuestStack("lock holder after 200 ms", holderCpu);
                        logHolderCall("lock holder after 200 ms", holder, holderCpu);
                    }
                continue;
            }
            if (!holder || holder == host)
                continue;
            restore();
            base = pf::Thread::priorityOf(holder);
            if (base > BoostPriority && pf::Thread::tryPriority(holder, BoostPriority))
            {
                host = holder;
                raised = true;
                s_raisedHost.store(host, std::memory_order_relaxed);
                s_raisedBase.store(base, std::memory_order_relaxed);
            }
        }
        restore();
        s_raisedHost.store(0, std::memory_order_relaxed);
        s_gameLockWaitSince.store(0, std::memory_order_relaxed);
        s_boostBusy.store(false, std::memory_order_release);
    }
    if (timed)
    {
        const uint32_t end = pf::perf::now();
        noteGameLockWait(start, end, end - start >= pf::timeline::HoldMinUs ? scheduler::guestOfHost(first) : 0, raised);
    }
}

// Takes the lock, counting a waiter above the normal level so the owner yields to it (allowPreemption).
static void acquire(Mutex* executionContext, scheduler::Level level, std::atomic<int>& preemptWaiters, bool game)
{
    if (level == scheduler::LevelNormal)
    {
        if (game)
            lockAsGame(executionContext);
        else
            executionContext->lock();
        return;
    }
    const bool timed = pf::perf::timed();
    const uint32_t start = timed ? pf::perf::now() : 0;
    s_levelWaiters[level].fetch_add(1, std::memory_order_relaxed);
    preemptWaiters.fetch_add(1, std::memory_order_relaxed);
    // The owner gives the lock up at its next preemption point, usually within microseconds: a waiter that stays
    // awake takes it without a wake-up.
    const uint32_t spinStart = pf::ticksUsLow();
    bool owned = executionContext->tryLock();
    for (uint32_t spin = 1; !owned; ++spin)
    {
        if (!s_lockHeld.load(std::memory_order_relaxed))
            owned = executionContext->tryLock();
        if (!owned && (spin & SpinClockMask) == 0 && pf::ticksUsLow() - spinStart >= PreemptSpinUs)
            break;
    }
    if (!owned)
        executionContext->lock();
    preemptWaiters.fetch_sub(1, std::memory_order_relaxed);
    s_levelWaiters[level].fetch_sub(1, std::memory_order_relaxed);
    if (timed)
        pf::perf::preemptWait(pf::perf::now() - start);
}

// Timing and hitch log accounting of the execution lock. The holder fields change only with the lock held, the game fields only
// on the game thread.
static uint32_t s_heldSince = 0;
static bool     s_gameReleased = false;
static uint32_t s_gameReleasedAt = 0;
static int      s_gameBlock = pf::perf::BlockOther;

// A thread suspended by SuspendThread stops here, without the lock, each time it would take it.
void WinApplication::lockContext(const x86::CPU& cpu)
{
    Mutex* executionContext = getMemory<Mutex*>(cpu.efs + ThreadLockOffset);
    RC_ASSERT(executionContext);
    if (!executionContext)
        return;
    ThreadControl* control = getMemory<ThreadControl*>(cpu.efs + ThreadControlOffset);
    const scheduler::Level level = scheduler::level(control);
    const bool timed = pf::perf::timed();
    const uint32_t start = timed ? pf::perf::now() : 0;
    // The main thread runs the game loop (host threads such as the display thread report its guest id too).
    const bool game = cpu.efs == m_cpu.efs;
    acquire(executionContext, level, m_preemptWaiters, game);
    ++m_contextDepth;
    s_lockHeld.store(true, std::memory_order_relaxed);
    s_holderCpu.store(&cpu, std::memory_order_relaxed);
    while (scheduler::anySuspended() && m_contextDepth == 1 && scheduler::mustPark(control) && !cpu.terminate)
    {
        --m_contextDepth;
        s_lockHeld.store(false, std::memory_order_relaxed);
        executionContext->unlock();
        scheduler::park(control, cpu);
        acquire(executionContext, level, m_preemptWaiters, game);
        ++m_contextDepth;
        s_lockHeld.store(true, std::memory_order_relaxed);
    }
    if (timed && m_contextDepth == 1)
    {
        const uint32_t acquired = pf::perf::now();
        s_heldSince = acquired;
        if (s_gameReleased && pf::perf::gameHolder(scheduler::holder(control)))
        {
            s_gameReleased = false;
            // A long time without the lock is a long frame: what the game thread had called (run hitch9: 0.46 s
            // inside the streaming service with 4 ms of CPU time, and no wait for the lock itself).
            // At most 4 lines per 10 s (loading screens have many), 600 per run.
            static uint32_t s_longAway = 0, s_awayWindow = 0, s_awayInWindow = 0;
            if (acquired - s_gameReleasedAt >= 100000 && acquired - s_awayWindow >= 10000000u)
            {
                s_awayWindow = acquired;
                s_awayInWindow = 0;
            }
            if (acquired - s_gameReleasedAt >= 100000 && s_longAway < 600 && s_awayInWindow < 4)
            {
                ++s_longAway;
                ++s_awayInWindow;
                const char* name = getMethodName(cpu.ip);
                pf::logInfo("exec_lock: the game thread was without the lock for %.1f ms (%.1f ms of it waiting to take "
                            "it back), reason %d; its last call through a pointer went to 0x%08x %s",
                            double(acquired - s_gameReleasedAt) / 1000.0, double(acquired - start) / 1000.0,
                            s_gameBlock, unsigned(cpu.ip), name ? name : "(no name)");
                logGuestStack("game thread after its wait", &cpu);
            }
            pf::perf::gameBlocked(pf::perf::Block(s_gameBlock), acquired - s_gameReleasedAt, acquired - start);
            pf::timeline::span(pf::timeline::KindLockWait, s_gameReleasedAt, acquired, uint32_t(s_gameBlock));
        }
    }
}

void WinApplication::unlockContext(const x86::CPU& cpu)
{
    Mutex* executionContext = getMemory<Mutex*>(cpu.efs + ThreadLockOffset);
    RC_ASSERT(executionContext);
    if (executionContext)
    {
        if (pf::perf::timed() && m_contextDepth == 1)
        {
            const uint32_t released = pf::perf::now();
            ThreadControl* control = getMemory<ThreadControl*>(cpu.efs + ThreadControlOffset);
            const pf::perf::Holder holder = scheduler::holder(control);
            pf::perf::held(holder, scheduler::holderSlot(control), released - s_heldSince);
            if (__builtin_expect(pf::timeline::recording(), 0) && cpu.efs != m_cpu.efs
                && released - s_heldSince >= pf::timeline::HoldMinUs)
                pf::timeline::span(pf::timeline::KindExecHold, s_heldSince, released, cpu.ip);
            if (pf::perf::gameHolder(holder))
            {
                s_gameReleased = true;
                s_gameReleasedAt = released;
                s_gameBlock = pf::perf::g_nextBlock;
            }
        }
        pf::perf::g_nextBlock = pf::perf::BlockOther;
        if (--m_contextDepth == 0)
        {
            s_lockHeld.store(false, std::memory_order_relaxed);
            pf::perf::count(pf::perf::CountRelease);
        }
        executionContext->unlock();
    }
}

// Releases the execution lock and queues for it again when a thread of a higher level waits. The lock orders its
// waiters by host priority, which follows the level, so the waiting thread of the highest priority runs next, until
// it blocks or yields itself. Threads without the lock and a lock held more than once do not yield.
void WinApplication::yieldContext(const x86::CPU& cpu)
{
    if (getMemory<Mutex*>(cpu.efs + ThreadLockOffset) != m_executionContext || m_contextDepth != 1)
        return;
    const int level = scheduler::level(getMemory<ThreadControl*>(cpu.efs + ThreadControlOffset));
    auto higherWaits = [level]()
    {
        for (int waiting = level + 1; waiting < scheduler::LevelCount; ++waiting)
        {
            if (s_levelWaiters[waiting].load(std::memory_order_relaxed) != 0)
                return true;
        }
        return false;
    };
    if (!higherWaits())
        return;
    // Setting debug_no_yield (development): never yield; waiters get the lock when the holder blocks or presents.
    // Run 206: the game hangs at boot without it (guest code spin-waits on a higher-level thread).
    static pf::LazyBool s_noYield_setting;
    const bool s_noYield = s_noYield_setting.get("debug_no_yield", false);
    if (s_noYield)
        return;
    int top = level + 1;
    for (int waiting = scheduler::LevelCount - 1; waiting > level; --waiting)
    {
        if (s_levelWaiters[waiting].load(std::memory_order_relaxed) != 0)
        {
            top = waiting;
            break;
        }
    }
    const uint32_t yieldStart = pf::perf::now();
    const bool timed = pf::perf::timed();
    const uint32_t start = timed ? pf::perf::now() : 0;
    pf::perf::count(pf::perf::CountYield);
    pf::perf::blocking(pf::perf::BlockPreempt);
    unlockContext(cpu);
    // A waiter that spins for the lock takes it now; this thread must not take it back first.
    const uint32_t spinStart = pf::ticksUsLow();
    for (uint32_t spin = 1; higherWaits(); ++spin)
    {
        if ((spin & SpinClockMask) == 0 && pf::ticksUsLow() - spinStart >= YieldSpinUs)
            break;
    }
    lockContext(cpu);
    if (timed)
        pf::perf::add(pf::perf::Preempted, pf::perf::now() - start);
    // timing_log: yields per waiting level (count, total and longest hand-back), every 10 s.
    if (timed)
    {
        static uint32_t s_count[scheduler::LevelCount], s_us[scheduler::LevelCount], s_max[scheduler::LevelCount];
        static uint32_t s_since = 0;
        const uint32_t now = pf::perf::now(), took = now - yieldStart;
        ++s_count[top];
        s_us[top] += took;
        s_max[top] = std::max(s_max[top], took);
        if (now - s_since >= 10000000)
        {
            pf::logInfo("yield: by waiting level (count, total ms, max ms) above-normal %u %.1f %.1f, highest %u %.1f %.1f, "
                        "time-critical %u %.1f %.1f",
                        s_count[1], s_us[1] / 1000.0, s_max[1] / 1000.0, s_count[2], s_us[2] / 1000.0,
                        s_max[2] / 1000.0, s_count[3], s_us[3] / 1000.0, s_max[3] / 1000.0);
            for (int i = 0; i < scheduler::LevelCount; ++i)
                s_count[i] = s_us[i] = s_max[i] = 0;
            s_since = now;
        }
    }
}

bool WinApplication::holdsContext(const x86::CPU& cpu)
{
    return getMemory<Mutex*>(cpu.efs + ThreadLockOffset) != nullptr;
}

// Runtime functions the unlocked thread calls without the execution lock: they keep no guest-visible state of
// their own beyond host-synchronised objects (critical sections are host mutexes; the interlocked functions use
// x86::AtomicSection like the generated lock-prefixed instructions), or they are pure. Enter/TryEnter
// CriticalSection and Sleep release the lock only when the caller holds it (holdsContext). Found in run 85: these
// were ~3,500 of the audio thread's ~5,300 lock grabs per second.
static bool lockFreeName(const char* name)
{
    static const char* const Names[] =
    {
        "<kernel32>EnterCriticalSection", "<kernel32>LeaveCriticalSection", "<kernel32>TryEnterCriticalSection",
        "<kernel32>InterlockedIncrement", "<kernel32>InterlockedDecrement", "<kernel32>InterlockedExchange",
        "<kernel32>InterlockedExchangeAdd", "<kernel32>InterlockedCompareExchange",
        "<kernel32>QueryPerformanceCounter", "<kernel32>GetTickCount", "<kernel32>Sleep",
        // Sleep's own body (kernel32.cpp): it too gives the lock back only when the caller holds it. EA's sound
        // service thread (guest 0x10, unlocked) sleeps through it ~14 times a second and took the execution lock each
        // time just to go to sleep, 20-34 ms of waiting per call in a race (run top5).
        "<kernel32>SleepEx",
        "<winmm>timeGetTime",
        "<msvcr71>floor", "<msvcr71>ceil", "<msvcr71>memmove", "<msvcr71>memcpy",
        // Pure runtime functions (guest memory and host libm only), for the sound update thread (sound_thread.cpp).
        "<msvcr71>memset", "<msvcr71>memcmp", "<msvcr71>sqrt", "<msvcr71>cos", "<msvcr71>abs", "<msvcr71>_CIacos",
        "<msvcr71>_CIasin", "<msvcr71>_CIcosh", "<msvcr71>_CIfmod", "<msvcr71>_CIpow", "<msvcr71>_CIsinh",
        "<msvcr71>_CItanh", "<msvcr71>_isnan", "<msvcr71>strlen", "<msvcr71>strcmp", "<msvcr71>strncmp",
        "<msvcr71>strchr", "<msvcr71>strrchr", "<msvcr71>strstr", "<msvcr71>strncpy", "<msvcr71>strncat",
        "<msvcr71>strcspn", "<msvcr71>_strcmpi", "<msvcr71>_strnicmp", "<msvcr71>tolower", "<msvcr71>toupper",
        "<msvcr71>isdigit", "<msvcr71>isspace", "<msvcr71>isprint", "<msvcr71>atoi", "<msvcr71>wcslen",
        // The host heap has its own lock (heap.cpp).
        "<msvcr71>malloc", "<msvcr71>calloc", "<msvcr71>free", "<msvcr71>realloc", "<kernel32>IsBadReadPtr",
        // For the overlapped display call (display_thread.cpp; static crawl of 0x699230's imports, work/
        // display_imports.py): formatting into guest buffers (host snprintf is per thread: the log uses it from every
        // thread), pure string functions, window rectangles (resource lookups under the resource lock).
        "<msvcr71>sprintf", "<msvcr71>_snprintf", "<msvcr71>vsprintf", "<msvcr71>_vsnprintf", "<msvcr71>strcoll",
        "<msvcr71>strncpy", "<msvcr71>strncat", "<msvcr71>strcspn", "<msvcr71>_CIpow", "<msvcr71>_CIacos",
        "<kernel32>QueryPerformanceFrequency", "<kernel32>GetCurrentThreadId", "<user32>GetClientRect",
        "<user32>GetWindowRect", "<user32>ClientToScreen",
        // The pad's pointer (gamepad lock) in the focus window (resource lock); the display call reads it per frame.
        "<user32>GetCursorPos",
        // AudioBuffer takes the audio device mutex; the COM object is in guest memory (no shared lookup). The Mac
        // port's free-running mixer calls the same three ~200/s (docs/REFERENCE-CLUES.md).
        "IDirectSoundBuffer::GetCurrentPosition", "IDirectSoundBuffer::Lock", "IDirectSoundBuffer::Unlock",
        // Event::releaseSemaphore / setHandle take the event table's own host lock. Run hitch (2026-12-15): the EA
        // audio thread waited 20.9 ms for the execution lock to call ReleaseSemaphore while mixing.
        "<kernel32>ReleaseSemaphore", "<kernel32>SetEvent",
    };
    if (!name)
        return false;
    for (const char* lockFree : Names)
    {
        if (strcmp(name, lockFree) == 0)
            return true;
    }
    return false;
}

bool WinApplication::takeContext(x86::CPU& cpu)
{
    if (holdsContext(cpu))
        return false;
    getMemory<Mutex*>(cpu.efs + ThreadLockOffset) = m_executionContext;
    lockContext(cpu);
    return true;
}

void WinApplication::releaseContext(x86::CPU& cpu)
{
    unlockContext(cpu);
    getMemory<Mutex*>(cpu.efs + ThreadLockOffset) = nullptr;
}

// The unlocked threads' shared tables in lockedCall (learnt targets, named targets).
static pf::LwMutex s_unlockedTables("unlocked_tables");

static bool d3dName(const char* name)
{
    return name && (strncmp(name, "IDirect3D", 9) == 0 || strncmp(name, "ID3DX", 5) == 0
                    || strncmp(name, "<d3d9>", 6) == 0 || strncmp(name, "<d3dx9", 6) == 0);
}

// The unlocked threads' runtime targets: whether they run without the execution lock and whether they are Direct3D.
WinApplication::LockFreeEntry WinApplication::classifyTarget(x86::reg32 address)
{
    // audprof: the linear search was 2.5 % of the audio thread's time under EA's sound lock (every import
    // call of its mixing tick): a direct-mapped cache of the entry index first.
    // Several unlocked threads: entries are appended under s_lockFreeTable and published by the count (release);
    // readers take the count with acquire and see complete entries below it. The cache is a hint (checked).
    const unsigned slot = (address ^ (address >> 6)) & 255;
    unsigned count = __atomic_load_n(&m_lockFreeCount, __ATOMIC_ACQUIRE);
    unsigned i = m_lockFreeCache[slot];
    if (i >= count || m_lockFree[i].address != address)
    {
        i = 0;
        while (i < count && m_lockFree[i].address != address)
            ++i;
        if (i < count)
            m_lockFreeCache[slot] = uint16_t(i);
    }
    if (i < count)
        return m_lockFree[i];
    const char* name = getMethodName(address);
    LockFreeEntry entry = {address, pf::Config::getBool("audio_lock_free", true) && lockFreeName(name),
                           d3dName(name), nullptr};
    if (entry.lockFree || entry.d3d)
        entry.method = findMethod(address);
    pf::LwLockGuard guard(s_unlockedTables);
    count = __atomic_load_n(&m_lockFreeCount, __ATOMIC_ACQUIRE);
    i = 0;
    while (i < count && m_lockFree[i].address != address)
        ++i;
    const bool added = i == count && count < sizeof(m_lockFree) / sizeof(m_lockFree[0]);
    if (added)
    {
        m_lockFree[count] = entry;
        __atomic_store_n(&m_lockFreeCount, count + 1, __ATOMIC_RELEASE);
    }
    if (entry.lockFree && added)
        pf::logInfo("perf: the unlocked thread calls 0x%08x %s without the lock", unsigned(address), name);
    return entry;
}

void WinApplication::lockedCall(x86::reg32 address, x86::CPU& cpu)
{
    const bool holds = holdsContext(cpu);
    // Profile dprof2 (2026-12-21): ~1.3 ms of each 20 ms display call was this function's own time (~10k Direct3D
    // and import calls): the method is now looked up once (lock-free and Direct3D targets keep it in their entry).
    MethodPtr method = nullptr;
    if (!holds && m_lockFreeMethod)
    {
        const MethodSlot* entry = &m_methodSlots[methodSlot(address)];
        method = entry[0].address == address ? entry[0].method
               : entry[1].address == address ? entry[1].method : findMethod(address);
        if (method == m_lockFreeMethod)
        {
            method(this, cpu);
            return;
        }
    }
    const LockFreeEntry target = classifyTarget(address);
    if (target.method && ((target.d3d && m_d3dGate) || (!holds && target.lockFree)))
    {
        if (target.d3d && m_d3dGate && m_d3dGate(this, cpu, target.method, address))
            return;
        if (!holds && target.lockFree)
        {
            target.method(this, cpu);
            return;
        }
        method = target.method;
    }
    const bool take = static_cast<Mutex*>(getMemory<Mutex*>(cpu.efs + ThreadLockOffset)) == nullptr;
    const bool timed = take && pf::perf::timed();
    const uint32_t start = timed ? pf::perf::now() : 0;
    uint32_t locked = start;
    if (take)
    {
        getMemory<Mutex*>(cpu.efs + ThreadLockOffset) = m_executionContext;
        const uint32_t waitStart = pf::ticksUsLow();
        lockContext(cpu);
        if (timed)
            locked = pf::perf::now();
        // Long waits of the unlocked (audio) thread for the execution lock: it may hold EA's sound lock meanwhile.
        const uint32_t waited = pf::ticksUsLow() - waitStart;
        static uint32_t s_longWaits = 0;
        if (waited >= 20000 && s_longWaits < 200)
        {
            ++s_longWaits;
            pf::logInfo("perf: unlocked thread waited %.1f ms for the execution lock to call 0x%08x %s",
                        waited / 1000.0, unsigned(address), getMethodName(address) ? getMethodName(address) : "");
        }
    }
    allowPreemption(cpu);
    if (!method)
    {
        const MethodSlot* entry = &m_methodSlots[methodSlot(address)];
        method = entry[0].address == address ? entry[0].method
               : entry[1].address == address ? entry[1].method : findMethod(address);
    }
    method(this, cpu);
    if (take)
    {
        unlockContext(cpu);
        getMemory<Mutex*>(cpu.efs + ThreadLockOffset) = nullptr;
        if (timed)
        {
            pf::perf::lockedTarget(address, locked - start, pf::perf::now() - locked);
            // Names each runtime target once.
            pf::LwLockGuard guard(s_unlockedTables);
            static x86::reg32 s_named[256];
            static unsigned s_namedCount = 0;
            if (s_namedCount < 256 && std::find(s_named, s_named + s_namedCount, address) == s_named + s_namedCount)
            {
                s_named[s_namedCount++] = address;
                if (const char* name = getMethodName(address))
                    pf::logInfo("perf: unlocked thread's locked call target 0x%08x = %s (thread block 0x%08x)",
                                unsigned(address), name, unsigned(cpu.efs));
            }
        }
    }
}

void WinApplication::terminate()
{
    m_cpu.terminate = true;
}

}
