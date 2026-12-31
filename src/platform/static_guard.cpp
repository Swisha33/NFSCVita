// Guards of function-local statics. The program is linked without a thread library, so the C++ runtime's own guard
// functions take their single-thread path: a second thread that reaches a static while the first still initialises it
// is taken for a recursive initialisation and the runtime throws (nothing catches it: the game closes). These three
// replace them. The guard is one 32-bit word (ARM EABI): bit 0 set = initialised, which is all the compiled code tests
// before it calls here. While a thread initialises, bits 8..31 hold a mark of that thread; others sleep and look again.

#include <platform/log.h>
#include <platform/sync.h>

#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>

namespace
{

const uint32_t Done = 1;
const uint32_t WaitUs = 200;

// Never 0 and never with bit 0 set.
uint32_t mark()
{
    return (uint32_t(sceKernelGetThreadId()) << 8) | 0x100;
}

std::atomic<uint32_t> s_waits{0};

}

extern "C"
{

// 1: the caller initialises the object and then calls release (or abort). 0: it is initialised.
int __cxa_guard_acquire(uint32_t* guard)
{
    const uint32_t mine = mark();
    bool counted = false;
    while (true)
    {
        uint32_t seen = 0;
        if (__atomic_compare_exchange_n(guard, &seen, mine, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return 1;
        if (seen & Done)
            return 0;
        if (seen == mine)
        {
            // The initialiser needs its own object: a bug that waiting cannot solve.
            sceClibPrintf("static guard %p: initialised recursively by thread 0x%08x\n", guard, sceKernelGetThreadId());
            abort();
        }
        if (!counted)
        {
            counted = true;
            s_waits.fetch_add(1, std::memory_order_relaxed);
        }
        sceKernelDelayThread(WaitUs);
    }
}

void __cxa_guard_release(uint32_t* guard)
{
    __atomic_store_n(guard, Done, __ATOMIC_RELEASE);
}

// The initialiser threw: the next thread tries again.
void __cxa_guard_abort(uint32_t* guard)
{
    __atomic_store_n(guard, 0, __ATOMIC_RELEASE);
}

}

namespace pf
{

namespace
{

std::atomic<int> s_testRuns{0};

int slowValue()
{
    s_testRuns.fetch_add(1);
    sceKernelDelayThread(20000);
    return 7;
}

int testEntry(void*)
{
    static const int s_value = slowValue();
    return s_value;
}

}

// At start: two threads reach one slow static at the same time; it must be initialised once and both must see it.
void staticGuardSelfTest()
{
    Thread a("guard_test_a", &testEntry, nullptr), b("guard_test_b", &testEntry, nullptr);
    a.start();
    b.start();
    const int ra = a.join(), rb = b.join();
    const int runs = s_testRuns.load();
    const uint32_t waits = s_waits.load();
    if (runs == 1 && ra == 7 && rb == 7 && waits >= 1)
        logInfo("static guard: self test passed (initialised once, the second thread waited)");
    else
        logError("static guard: self test FAILED: %d initialisations, results %d %d, %u waits", runs, ra, rb,
                 unsigned(waits));
}

// Threads that had to wait for another thread's initialisation so far.
uint32_t staticGuardWaits()
{
    return s_waits.load(std::memory_order_relaxed);
}

}
