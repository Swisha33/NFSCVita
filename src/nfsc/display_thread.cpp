// Main_DisplayFrame (0x699230) on a guest thread of its own (overlap plan step 2, docs/OVERLAP-PLAN.md).
//
// Setting display_thread=on (default off): the game thread hands each display call to a host thread on core
// display_core (default 0, the game thread's: it waits meanwhile) and waits for it, so the frame still runs in order. The display thread has a guest thread
// block and stack of its own and takes the execution lock as the game thread would (the game thread gives it up while
// it waits); its thread block carries the game thread's guest thread id, TLS slots and last error, which go back with
// the call, its CPU a copy of the game thread's registers and x87 state, and the host thread the game thread's FPSCR.
// The Direct3D queue (d3d9_native.cpp deferral) treats the two thread blocks as one owner (bridge::setDeferAlias).
// On core 2 (run disp_qr_on, 2026-12-13) the display thread shared the core with the EA audio thread at the same
// priority: a race call took 120-146 ms (21 ms of it running) instead of ~10, and the audio thread, preempted while
// holding the sound lock 0x00bc9a50, held it 5.3 s per 10 s instead of ~0.5. An overlapping display call needs a core
// with time to spare.
// On core 0 (runs disp_*_on) the handover cost 5-13 ms per call: the game thread gave the execution lock up before
// the call and took it back after it, both at the normal level, and a helper thread (core 3) waiting for it took it
// in each gap for its whole stretch (helper holds ~1 -> ~5 ms per frame, the game thread's relock 0.1-1.4 -> 3-5 ms).
// Taking the lock at the above-normal level (display thread, and the game thread taking it back through the display
// thread's control; runs disp2_qr_*) made it worse: 16.9 fps against 20.6 off, the game thread's relock 8-15 ms per
// call, other threads yielding ~75 times a second to the above-normal waiters. While the display call holds the lock
// for 15-20 ms, the timer service (sound callbacks) and the other threads queue for it; the handover gap runs their
// backlog on the game thread's critical path, where inline the game thread keeps the lock. So the in-order mode stays
// a test of the mechanism (shims, Direct3D queue, thread block state from another thread: 0 errors, pictures right)
// and stays off; the overlap (step 4) runs the display call without the execution lock while the game thread keeps
// it, so it has no such gap.
// Nothing runs beside the game thread yet: this tests the handover, the shims on another thread and the Direct3D
// queue from there. Step 4 starts the call early and lets the game thread go on.
//
// Design reference (ideas only, GPL-3, no code taken): refs/NFSCVITA_ndr/src/nfsc/display.cpp.

#include <lib/memmap.h>
#include <lib/scheduler.h>
#include <lib/teb.h>
#include <lib/thread.h>
#include <lib/winapp.h>
#include <winapi/d3d9_native.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/perf.h>
#include <platform/sampler.h>
#include <platform/sync.h>
#include <platform/time.h>
#include <recomp.h>
#include <x86.h>

#include <psp2/kernel/threadmgr.h>

#include <atomic>
#include <cstring>
#include <string>

namespace nfsc
{

void sub_699230_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace display
{

namespace
{

using x86::reg32;

const uint32_t GuestStackBytes = 1024 * 1024;
const uint32_t HostStackBytes = 1024 * 1024;

inline uint32_t readFpscr()
{
    uint32_t v;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(v));
    return v;
}

inline void writeFpscr(uint32_t v)
{
    __asm__ volatile("vmsr fpscr, %0" : : "r"(v) : "memory");
}

int currentHostPriority()
{
    SceKernelThreadInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if (sceKernelGetThreadInfo(sceKernelGetThreadId(), &info) < 0)
        return pf::Thread::PriorityHigh;
    return info.currentPriority;
}

struct DisplayThread
{
    win32::WinApplication* app = nullptr;
    win32::MemMap* block = nullptr;
    win32::MemMap* stack = nullptr;
    pf::Thread* thread = nullptr;
    pf::Semaphore* go = nullptr;
    pf::Semaphore* done = nullptr;
    x86::CPU cpu;
    uint32_t fpscr = 0;                 // in: the game thread's; out: the display thread's at the call's end
    int hostThread = 0;
    uint32_t postUs = 0;                        // game thread: when it posted go
    std::atomic<uint32_t> runUs{0}, wakeUs{0}, lockUs{0};
    // Statistics for the 10 s line (game thread).
    uint32_t calls = 0, waitUs = 0, sinceUs = 0, inline_ = 0, relockUs = 0;

    reg32 blockAt() const { return block->getBlockStart(); }
    reg32 stackTop() const { return stack->getBlockStart() + stack->getBlockSize(); }
};

DisplayThread* s_display = nullptr;
bool s_on = false;
int s_core = 0;

int displayEntry(void* argument)
{
    DisplayThread& d = *static_cast<DisplayThread*>(argument);
    win32::WinApplication& app = *d.app;
    d.hostThread = pf::Thread::currentId();
    // The scheduler's control of this host thread: lockContext reads its level and parks it while suspended.
    app.getMemory<win32::ThreadControl*>(d.blockAt() + win32::teb::HostControl) = win32::scheduler::currentControl();
    if (pf::perf::enabled())
        pf::perf::trackThread("display");
    // sampler=on, sampler_thread=display: profile this thread instead of the game thread.
    if (pf::Config::getBool("sampler", false) && std::string(pf::Config::getString("sampler_thread", "game")) == "display")
        pf::sampler::retarget(sceKernelGetThreadId());
    d.done->post();     // ready
    for (;;)
    {
        d.go->wait();
        std::atomic_thread_fence(std::memory_order_seq_cst);
        writeFpscr(d.fpscr);
        const uint32_t t0 = pf::ticksUsLow();
        d.wakeUs.fetch_add(t0 - d.postUs, std::memory_order_relaxed);
        app.lockContext(d.cpu);
        d.lockUs.fetch_add(pf::ticksUsLow() - t0, std::memory_order_relaxed);
        sub_699230_guest(&app, d.cpu);
        app.unlockContext(d.cpu);
        d.runUs.fetch_add(pf::ticksUsLow() - t0, std::memory_order_relaxed);
        d.fpscr = readFpscr();
        std::atomic_thread_fence(std::memory_order_seq_cst);
        d.done->post();
    }
    return 0;
}

// Game thread, first call: the thread block (the game thread's process and thread ids, the execution lock), the guest
// stack and the host thread.
DisplayThread* create(win32::WinApplication* app, const x86::CPU& caller)
{
    namespace teb = win32::teb;
    DisplayThread* d = new DisplayThread();
    d->app = app;
    d->block = new win32::MemMap(teb::Size, win32::MemMap::Low);
    d->stack = new win32::MemMap(GuestStackBytes, win32::MemMap::Low);
    const reg32 fs = d->blockAt();
    memset(&app->getMemory<x86::reg8>(fs), 0, teb::Size);
    app->getMemory<reg32>(fs + teb::ExceptionList) = 0xffffffff;
    app->getMemory<reg32>(fs + teb::StackBase) = d->stackTop();
    app->getMemory<reg32>(fs + teb::StackLimit) = d->stack->getBlockStart();
    app->getMemory<reg32>(fs + teb::Self) = fs;
    app->getMemory<reg32>(fs + teb::ProcessId) = app->getMemory<reg32>(caller.efs + teb::ProcessId);
    // The game thread's guest id: code that checks for the main thread (and critical section owners) sees it.
    app->getMemory<reg32>(fs + teb::ThreadId) = app->getMemory<reg32>(caller.efs + teb::ThreadId);
    app->getMemory<win32::Mutex*>(fs + teb::HostLock) = app->getMemory<win32::Mutex*>(caller.efs + teb::HostLock);
    d->go = new pf::Semaphore("display_go", 0);
    d->done = new pf::Semaphore("display_done", 0);
    const int mask = s_core == 0 ? pf::Thread::Cpu0 : s_core == 1 ? pf::Thread::Cpu1
                   : s_core == 3 ? pf::Thread::Cpu3 : pf::Thread::Cpu2;
    const int priority = currentHostPriority();
    d->thread = new pf::Thread("display", &displayEntry, d, priority, HostStackBytes, mask);
    d->thread->start();
    d->done->wait();
    win32::d3d9::bridge::setDeferAlias(caller.efs, pf::Thread::currentId(), fs, d->hostThread);
    pf::logInfo("display_thread: Main_DisplayFrame 0x699230 runs on its own thread (core %d, priority %d, thread block "
                "0x%08x, stack top 0x%08x); the game thread waits for it", s_core, priority, unsigned(fs),
                unsigned(d->stackTop()));
    return d;
}

void statsLine(DisplayThread& d, uint32_t now)
{
    if (!d.sinceUs)
        d.sinceUs = now;
    if (now - d.sinceUs < 10000000u)
        return;
    const uint32_t run = d.runUs.exchange(0, std::memory_order_relaxed);
    const uint32_t wake = d.wakeUs.exchange(0, std::memory_order_relaxed);
    const uint32_t lock = d.lockUs.exchange(0, std::memory_order_relaxed);
    const double n = d.calls ? double(d.calls) : 1.0;
    pf::logInfo("display_thread: %u calls in 10 s (%u inline), %.2f ms per call on the display thread (lock %.3f), "
                "%.3f ms handover per call (wake %.3f, game relock %.3f)", unsigned(d.calls), unsigned(d.inline_),
                double(run) / 1000.0 / n, double(lock) / 1000.0 / n, (double(d.waitUs) - double(run)) / 1000.0 / n,
                double(wake) / 1000.0 / n, double(d.relockUs) / 1000.0 / n);
    d.calls = d.waitUs = d.inline_ = d.relockUs = 0;
    d.sinceUs = now;
}

}

void configure()
{
    s_on = std::string(pf::Config::getString("display_thread", "off")) == "on";
    s_core = pf::Config::getInt("display_core", 0);
    if (s_core < 0 || s_core > 3)
        s_core = 0;
}

// Game thread: runs the display call on the display thread and waits for it; false when it has to run here (setting
// off, the execution lock not held exactly once).
bool call(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!s_on)
        return false;
    namespace teb = win32::teb;
    if (!app->holdsContext(cpu) || app->contextDepth() != 1)
    {
        if (s_display)
            ++s_display->inline_;
        return false;
    }
    if (!s_display)
        s_display = create(app, cpu);
    DisplayThread& d = *s_display;
    const reg32 fs = d.blockAt();
    const uint32_t t0 = pf::ticksUsLow();
    // The caller's state: TLS slots, last error, registers (its return address above an empty stack, as after its
    // call instruction), x87 state and FPSCR.
    memcpy(&app->getMemory<x86::reg8>(fs + teb::TlsSlots), &app->getMemory<x86::reg8>(cpu.efs + teb::TlsSlots),
           4 * teb::TlsSlotCount);
    app->getMemory<reg32>(fs + teb::LastError) = app->getMemory<reg32>(cpu.efs + teb::LastError);
    app->getMemory<reg32>(fs + teb::ExceptionList) = 0xffffffff;
    d.cpu = cpu;
    d.cpu.efs = fs;
    d.cpu.terminate = false;
    d.cpu.esp = d.stackTop() - 16;
    app->getMemory<reg32>(d.cpu.esp) = app->getMemory<reg32>(cpu.esp);
    d.fpscr = readFpscr();
    std::atomic_thread_fence(std::memory_order_seq_cst);
    pf::perf::blocking(pf::perf::BlockOther);
    app->unlockContext(cpu);
    d.postUs = pf::ticksUsLow();
    d.go->post();
    d.done->wait();
    const uint32_t r0 = pf::ticksUsLow();
    app->lockContext(cpu);
    d.relockUs += pf::ticksUsLow() - r0;
    std::atomic_thread_fence(std::memory_order_seq_cst);
    memcpy(&app->getMemory<x86::reg8>(cpu.efs + teb::TlsSlots), &app->getMemory<x86::reg8>(fs + teb::TlsSlots),
           4 * teb::TlsSlotCount);
    app->getMemory<reg32>(cpu.efs + teb::LastError) = app->getMemory<reg32>(fs + teb::LastError);
    const reg32 esp = cpu.esp, efs = cpu.efs;
    const bool terminate = cpu.terminate || d.cpu.terminate;
    cpu = d.cpu;
    cpu.esp = esp + 4;      // the callee's ret popped the return address
    cpu.efs = efs;
    cpu.terminate = terminate;
    writeFpscr(d.fpscr);
    const uint32_t t1 = pf::ticksUsLow();
    ++d.calls;
    d.waitUs += t1 - t0;
    statsLine(d, t1);
    return true;
}

}}
