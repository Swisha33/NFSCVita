#ifndef PLATFORM_PERTHREAD_H_
#define PLATFORM_PERTHREAD_H_

// Per-thread values without C++ thread_local: on the threads pf::Thread creates (sceKernelCreateThread) VitaSDK's
// emulated TLS gives every thread the same variable (tlsSelfTest in src/nfsc/main.cpp logs "tls: thread_local is
// SHARED between threads"). A PerThread keeps one value per kernel thread id in a fixed table, claimed on a thread's
// first get() and never released (the threads that use one are few and long-lived). Past Slots threads, the extra
// ones share an overflow value (logged once).

#include <platform/log.h>

#include <psp2/kernel/threadmgr.h>

#include <atomic>

namespace pf
{

template< typename T, int Slots = 32 >
class PerThread
{
public:
    T& get()
    {
        const SceUID self = sceKernelGetThreadId();
        for (Slot& slot : m_slots)
        {
            const SceUID owner = slot.owner.load(std::memory_order_acquire);
            if (owner == self)
                return slot.value;
            if (owner == 0)
                break;
        }
        for (Slot& slot : m_slots)
        {
            SceUID expected = 0;
            if (slot.owner.compare_exchange_strong(expected, self, std::memory_order_acq_rel))
                return slot.value;
            if (expected == self)
                return slot.value;
        }
        if (!m_overflowLogged.exchange(true))
            logError("PerThread: more than %d threads, the others share one value", Slots);
        return m_overflow;
    }

private:
    struct Slot
    {
        std::atomic<SceUID> owner{0};
        T value{};
    };
    Slot m_slots[Slots];
    T m_overflow{};
    std::atomic<bool> m_overflowLogged{false};
};

}

#endif
