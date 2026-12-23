#ifndef X86_H_
#define X86_H_

#include    <atomic>
#include    <cstdint>
#include    <cstdlib>

namespace x86
{

// Logs the failed expression, then traps (or continues with NFSU_ASSERT_SOFT).
__attribute__((cold)) void assertFail(const char* expression, const char* file, int line);
// Guest code reached an instruction the port cannot run (int, int3, undecodable or unsupported): logs and traps.
[[noreturn]] void guestTrap(uint32_t address, const char* reason);

// The generated code of a lock-prefixed instruction or an xchg with memory runs inside one: a global spinlock makes
// it atomic against the other locked instructions and fences it, as on x86. Needed once a guest thread runs without
// the execution lock (Carbon's EA audio thread; EA's thread library uses lock xadd / xchg in its own mutexes).
//
// The holder leaves after a few instructions, so the wait is a spin. But a holder can lose its core to a thread of a
// higher priority, and when that thread then spins here on the same core, the holder never runs again: the spin must
// give the core away after a while (atomicSectionWait sleeps). Suspected in the freeze of 2026-12-23 07:53: the lock
// holder of the stall report stood in InterlockedExchange while its priority was raised.
extern std::atomic_flag g_atomicSection;
// The spin has gone on for AtomicSpins tries: counts the event and sleeps a moment (src/lib/cpu.cpp).
void atomicSectionWait();
// Times a thread had to sleep for the atomic section so far (stall report).
uint32_t atomicSectionWaits();
struct AtomicSection
{
    static const unsigned AtomicSpins = 2000;
    AtomicSection()
    {
        unsigned spins = 0;
        while (g_atomicSection.test_and_set(std::memory_order_acquire))
        {
            if (++spins >= AtomicSpins)
            {
                atomicSectionWait();
                spins = 0;
            }
        }
    }
    ~AtomicSection()
    {
        g_atomicSection.clear(std::memory_order_release);
    }
};

}

#define RC_ASSERT(x)                                              \
    do { if (__builtin_expect(!(x), 0)) ::x86::assertFail(#x, __FILE__, __LINE__); } while (0)
#define RC_USE(x)             \
    (void)x


namespace x86
{

typedef uint8_t reg8;
typedef uint16_t reg16;
typedef uint32_t reg32;
typedef uint64_t reg64;

typedef int8_t sreg8;
typedef int16_t sreg16;
typedef int32_t sreg32;
typedef int64_t sreg64;

struct CPU;
struct FPU;

// Odd parity of a byte (PF is its inverse). __builtin_parity is a libgcc call on ARM.
inline bool parity8(reg8 value)
{
    return (0x6996u >> ((value ^ (value >> 4)) & 15)) & 1;
}

// The x87 depth after the indirect call at site is not the one the recompiled code expects (the callee returned a
// float or not, against the analysis): logs the site once and sets the expected depth.
__attribute__((cold)) void fpuCallMismatch(CPU& cpu, reg32 expected, uint32_t site);

}

namespace x86
{
// As fpuCallMismatch, but only logs: the caller keeps its x87 stack in cpu.fpu and follows the callee's depth.
__attribute__((cold)) void fpuCallLog(CPU& cpu, reg32 expected, uint32_t site);
}

#define RC_FPU_CALL_LOG(cpu, expected, site)                                                  \
    do { if (__builtin_expect((cpu).fpu.count != (expected), 0)) ::x86::fpuCallLog((cpu), (expected), (site)); } \
    while (0)

#define RC_FPU_CALL(cpu, expected, site)                                                      \
    do { if (__builtin_expect((cpu).fpu.count != (expected), 0)) ::x86::fpuCallMismatch((cpu), (expected), (site)); } \
    while (0)

namespace x86
{

// Logs the site once: it reads flags of cpu.flagsUnknown.
__attribute__((cold)) void flagAuditFail(CPU& cpu, reg32 flags, uint32_t site);

}

// Flag audit builds (generate.py --flag-audit): checks that cpu holds the flags read at site.
#define RC_FLAG_AUDIT(cpu, flags, site)                                                                  \
    do { if (__builtin_expect(((cpu).flagsUnknown & (flags)) != 0, 0)) ::x86::flagAuditFail((cpu), (flags), (site)); } \
    while (0)

#endif /* !X86_H_ */
