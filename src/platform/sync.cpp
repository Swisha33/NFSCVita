#include <platform/sync.h>
#include <platform/log.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/error.h>
#include <algorithm>
#include <atomic>
#include <cstring>

namespace pf
{

namespace
{

// Longest kernel wait timeout used, in microseconds.
const uint32_t MaxTimeoutUs = 0x7fffffff;

SceUInt timeoutUs(uint32_t milliseconds)
{
    const uint64_t us = uint64_t(milliseconds) * 1000u;
    return us == 0 ? 1 : us > MaxTimeoutUs ? MaxTimeoutUs : SceUInt(us);
}

// True when a wait got the object, false on timeout; fatal on any other error.
bool waitResult(int result, const char* function)
{
    // THREAD_SUSPENDED: the sampler interrupted the wait; a timed wait reports it as a timeout.
    if (result == int(SCE_KERNEL_ERROR_WAIT_TIMEOUT) || result == int(SCE_KERNEL_ERROR_THREAD_SUSPENDED))
        return false;
    if (result < 0)
        fatal("%s failed: 0x%08x", function, result);
    return true;
}

}

Mutex::Mutex(const char* name, bool recursive, bool priorityOrder)
    :   m_id(sceKernelCreateMutex(name, (recursive ? SCE_KERNEL_MUTEX_ATTR_RECURSIVE : 0)
                                        | (priorityOrder ? SCE_KERNEL_ATTR_THREAD_PRIO : 0), 0, nullptr))
{
    strncpy(m_name, name, sizeof(m_name) - 1);
    m_name[sizeof(m_name) - 1] = 0;
    if (m_id < 0)
        fatal("sceKernelCreateMutex(%s) failed: 0x%08x", name, m_id);
}

Mutex::~Mutex()
{
    sceKernelDeleteMutex(m_id);
    m_id = -1;
}

void Mutex::lock()
{
    // A wait the sampler interrupts (sceKernelSuspendThread) returns THREAD_SUSPENDED without the lock: wait again.
    int result;
    do
        result = sceKernelLockMutex(m_id, 1, nullptr);
    while (result == int(SCE_KERNEL_ERROR_THREAD_SUSPENDED));
    if (result < 0)
        logError("sceKernelLockMutex(%s) failed: 0x%08x", m_name, result);
}

void Mutex::unlock()
{
    int result = sceKernelUnlockMutex(m_id, 1);
    if (result < 0)
        logError("sceKernelUnlockMutex(%s) failed: 0x%08x", m_name, result);
}

bool Mutex::tryLock()
{
    return sceKernelTryLockMutex(m_id, 1) == 0;
}

int Mutex::owner() const
{
    SceKernelMutexInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    return sceKernelGetMutexInfo(m_id, &info) < 0 ? 0 : info.currentOwnerId;
}

bool Mutex::lockForUs(uint32_t microseconds)
{
    SceUInt timeout = microseconds;
    return waitResult(sceKernelLockMutex(m_id, 1, &timeout), "sceKernelLockMutex");
}

static SceKernelLwMutexWork* lwWork(int64_t* work)
{
    static_assert(sizeof(SceKernelLwMutexWork) == 4 * sizeof(int64_t), "LwMutex work area size");
    return reinterpret_cast<SceKernelLwMutexWork*>(work);
}

// Live LwMutexes, so a sampler wait id can be named (LwMutex::nameOf). Diagnostic only: racy reads are fine.
static LwMutex* s_lwMutexes[1024];

const char* LwMutex::nameOf(uint32_t id)
{
    for (LwMutex* m : s_lwMutexes)
    {
        if (!m)
            continue;
        const uint32_t* w = reinterpret_cast<const uint32_t*>(m->m_work);
        for (int i = 0; i < 8; ++i)
            if (w[i] == id)
                return m->m_name;
    }
    return nullptr;
}

LwMutex::LwMutex(const char* name, bool recursive)
{
    for (LwMutex*& slot : s_lwMutexes)
        if (!slot)
        {
            slot = this;
            break;
        }
    strncpy(m_name, name, sizeof(m_name) - 1);
    m_name[sizeof(m_name) - 1] = 0;
    const int result = sceKernelCreateLwMutex(lwWork(m_work), m_name, recursive ? SCE_KERNEL_MUTEX_ATTR_RECURSIVE : 0, 0,
                                              nullptr);
    if (result < 0)
        fatal("sceKernelCreateLwMutex(%s) failed: 0x%08x", name, result);
}

LwMutex::~LwMutex()
{
    for (LwMutex*& slot : s_lwMutexes)
        if (slot == this)
            slot = nullptr;
    sceKernelDeleteLwMutex(lwWork(m_work));
}

void LwMutex::lock()
{
    // Run 321: the sampler's suspension made this fail (0x8002802d THREAD_SUSPENDED) inside EA's sound lock; the
    // caller went on without it, the unlock failed (NOT_OWNED) and the game froze. Wait again instead.
    int result;
    do
        result = sceKernelLockLwMutex(lwWork(m_work), 1, nullptr);
    while (result == int(SCE_KERNEL_ERROR_THREAD_SUSPENDED));
    if (result < 0)
        logError("sceKernelLockLwMutex(%s) failed: 0x%08x", m_name, result);
}

void LwMutex::unlock()
{
    const int result = sceKernelUnlockLwMutex(lwWork(m_work), 1);
    if (result < 0)
        logError("sceKernelUnlockLwMutex(%s) failed: 0x%08x", m_name, result);
}

bool LwMutex::tryLock()
{
    return sceKernelTryLockLwMutex(lwWork(m_work), 1) == 0;
}

CondVar::CondVar(const char* name, Mutex& mutex)
    :   m_id(sceKernelCreateCond(name, 0, mutex.handle(), nullptr))
    ,   m_mutex(mutex.handle())
{
    if (m_id < 0)
        fatal("sceKernelCreateCond(%s) failed: 0x%08x", name, m_id);
    // The sampler names waits by id; conditions cannot be looked up by id with this SDK.
    static unsigned s_logged = 0;
    if (s_logged < 64)
    {
        ++s_logged;
        logInfo("sync: condition %s is 0x%08x", name, unsigned(m_id));
    }
}

CondVar::~CondVar()
{
    sceKernelDeleteCond(m_id);
}

// A wait the sampler interrupted (THREAD_SUSPENDED) can return without the mutex: the caller then went on as after a
// spurious wakeup and its next wait failed with MUTEX_NOT_OWNED (runs 405 and 425, sampler runs only). The mutex is
// taken again unless this thread already owns it.
void CondVar::relockAfterInterrupt()
{
    SceKernelMutexInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if (sceKernelGetMutexInfo(m_mutex, &info) >= 0 && info.currentOwnerId == sceKernelGetThreadId()
        && info.currentCount > 0)
        return;
    const int result = sceKernelLockMutex(m_mutex, 1, nullptr);
    if (result < 0)
        logError("sceKernelLockMutex after an interrupted condition wait failed: 0x%08x", result);
}

void CondVar::wait()
{
    const int result = sceKernelWaitCond(m_id, nullptr);
    if (result == int(SCE_KERNEL_ERROR_THREAD_SUSPENDED))
        relockAfterInterrupt();
    waitResult(result, "sceKernelWaitCond");
}

bool CondVar::waitFor(uint32_t milliseconds)
{
    SceUInt timeout = timeoutUs(milliseconds);
    const int result = sceKernelWaitCond(m_id, &timeout);
    if (result == int(SCE_KERNEL_ERROR_THREAD_SUSPENDED))
        relockAfterInterrupt();
    return waitResult(result, "sceKernelWaitCond");
}

void CondVar::signal()
{
    sceKernelSignalCond(m_id);
}

void CondVar::broadcast()
{
    sceKernelSignalCondAll(m_id);
}

Semaphore::Semaphore(const char* name, int initialCount, int maxCount)
    :   m_id(sceKernelCreateSema(name, 0, initialCount, maxCount, nullptr))
{
    if (m_id < 0)
        fatal("sceKernelCreateSema(%s) failed: 0x%08x", name, m_id);
}

Semaphore::~Semaphore()
{
    sceKernelDeleteSema(m_id);
}

void Semaphore::wait()
{
    while (!waitResult(sceKernelWaitSema(m_id, 1, nullptr), "sceKernelWaitSema"))
    {
    }
}

bool Semaphore::waitFor(uint32_t milliseconds)
{
    SceUInt timeout = timeoutUs(milliseconds);
    return waitResult(sceKernelWaitSema(m_id, 1, &timeout), "sceKernelWaitSema");
}

bool Semaphore::waitForUs(uint32_t microseconds)
{
    if (microseconds == 0)
        return tryWait();
    SceUInt timeout = microseconds > MaxTimeoutUs ? MaxTimeoutUs : microseconds;
    return waitResult(sceKernelWaitSema(m_id, 1, &timeout), "sceKernelWaitSema");
}

bool Semaphore::tryWait()
{
    return sceKernelPollSema(m_id, 1) == 0;
}

void Semaphore::post(int count)
{
    int result = sceKernelSignalSema(m_id, count);
    if (result < 0)
        logError("sceKernelSignalSema failed: 0x%08x", result);
}

// Every thread made here, for diagnostics that read all threads' states (perf.cpp stateSample; declared there, not
// in sync.h). Ids of ended threads stay: reading their info fails and they are skipped.
namespace
{
const int ThreadIdSlots = 128;
int s_threadIds[ThreadIdSlots];
std::atomic<int> s_threadIdCount{0};
}

int threadIds(int* out, int max)
{
    const int count = std::min(s_threadIdCount.load(std::memory_order_acquire), std::min(ThreadIdSlots, max));
    for (int i = 0; i < count; ++i)
        out[i] = s_threadIds[i];
    return count;
}

Thread::Thread(const char* name, Entry entry, void* argument, int priority, uint32_t stackSize, int cpuMask)
    :   m_id(sceKernelCreateThread(name, &trampoline, priority, stackSize, 0, cpuMask, nullptr))
    ,   m_entry(entry)
    ,   m_argument(argument)
    ,   m_started(false)
{
    if (m_id < 0)
        fatal("sceKernelCreateThread(%s) failed: 0x%08x", name, m_id);
    static std::atomic<int> s_next{0};
    const int slot = s_next.fetch_add(1, std::memory_order_relaxed);
    if (slot < ThreadIdSlots)
    {
        s_threadIds[slot] = m_id;
        // Slots fill in order only with one creator at a time; a gap would show a zero id, which reads as no thread.
        int seen = s_threadIdCount.load(std::memory_order_relaxed);
        while (seen < slot + 1 && !s_threadIdCount.compare_exchange_weak(seen, slot + 1, std::memory_order_release))
        {
        }
    }
}

Thread::~Thread()
{
    if (m_started)
        join();
    sceKernelDeleteThread(m_id);
}

void Thread::start()
{
    Thread* self = this;
    m_started = true;
    int result = sceKernelStartThread(m_id, sizeof(self), &self);
    if (result < 0)
        fatal("sceKernelStartThread failed: 0x%08x", result);
}

int Thread::join()
{
    int status = 0;
    if (m_started)
    {
        sceKernelWaitThreadEnd(m_id, &status, nullptr);
        m_started = false;
    }
    return status;
}

static bool changePriority(SceUID id, int priority)
{
    const int result = sceKernelChangeThreadPriority(id, priority);
    if (result < 0)
        logError("sceKernelChangeThreadPriority(%d) failed: 0x%08x", priority, result);
    return result >= 0;
}

static bool changeCpuMask(SceUID id, int cpuMask)
{
    const int result = sceKernelChangeThreadCpuAffinityMask(id, cpuMask);
    if (result < 0)
        logError("sceKernelChangeThreadCpuAffinityMask(0x%x) failed: 0x%08x", cpuMask, result);
    return result >= 0;
}

bool Thread::setPriority(int priority)
{
    return changePriority(m_id, priority);
}

bool Thread::setCpuMask(int cpuMask)
{
    return changeCpuMask(m_id, cpuMask);
}

int Thread::currentId()
{
    return sceKernelGetThreadId();
}

int Thread::priorityOf(int hostId)
{
    SceKernelThreadInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    return sceKernelGetThreadInfo(hostId, &info) < 0 ? -1 : info.currentPriority;
}

bool Thread::tryPriority(int hostId, int priority)
{
    return sceKernelChangeThreadPriority(hostId, priority) >= 0;
}

bool Thread::setCurrentPriority(int priority)
{
    return changePriority(sceKernelGetThreadId(), priority);
}

bool Thread::setCurrentCpuMask(int cpuMask)
{
    return changeCpuMask(sceKernelGetThreadId(), cpuMask);
}

int Thread::trampoline(SceSize argumentSize, void* argument)
{
    (void)argumentSize;
    Thread* self = *static_cast<Thread**>(argument);
    return self->m_entry(self->m_argument);
}

}
