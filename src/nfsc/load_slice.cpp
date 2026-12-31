// Loading hitches: the streaming service's work spread over several frames (setting load_slice, default on).
//
// Run hitch1 (2026-12-16, free roam with the AI driving): 296 frames over 70 ms in ~200 s, 252 of them inside the
// streaming service 006b68d0. It finishes at most one loaded file per frame (006b4760), but that file's chunks are
// processed in one go: the section loader 006ad8f0 walks every top-level chunk and calls the chunk dispatch 00699320
// (loader by id, 0046d700); the solids list 0x80134000 (loader 0055f490) is most of it. 40-290 ms per frame.
//
// The service call (load_trace.cpp sub_6b68d0_timed -> the translated body) runs as a fiber: the same host thread,
// so the guest thread id, the execution lock and critical-section ownership stay the game thread's, but with a host
// stack, a guest stack and a guest CPU of its own. The native section loader below checks the time between chunks;
// past the frame's budget (setting load_slice_ms, default 4) the fiber parks and the game's frame goes on. The next
// call of the service resumes it instead of starting a new pass. Only one of the two runs at a time. The section
// being loaded is not active until its callback returned, so the frames in between draw what was there before.
// Only while racing (game flow 6); loading screens load at full speed.

#include <lib/guest.h>
#include <lib/teb.h>
#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/time.h>
#include <recomp.h>
#include <x86.h>
#include <cstdlib>
#include <cstring>
#include <psp2/kernel/threadmgr.h>

// Context switch: saves r4-r11, lr, d8-d15 and the FPSCR on the current stack, stores sp in *save, continues on
// the stack `next` (made by an earlier switch or by makeFrame).
extern "C" void nfsc_fiber_switch(void** save, void* next);
extern "C" void nfsc_fiber_start();

__asm__(
    ".text\n"
    ".syntax unified\n"
    ".thumb\n"
    ".balign 4\n"
    ".global nfsc_fiber_switch\n"
    ".type nfsc_fiber_switch, %function\n"
    ".thumb_func\n"
    "nfsc_fiber_switch:\n"
    "    push {r4-r11, lr}\n"
    "    vmrs r2, fpscr\n"
    "    push {r2, r3}\n"
    "    vpush {d8-d15}\n"
    "    mov r2, sp\n"
    "    str r2, [r0]\n"
    "    mov sp, r1\n"
    "    vpop {d8-d15}\n"
    "    pop {r2, r3}\n"
    "    vmsr fpscr, r2\n"
    "    pop {r4-r11, lr}\n"
    "    bx lr\n"
    ".global nfsc_fiber_start\n"
    ".type nfsc_fiber_start, %function\n"
    ".thumb_func\n"
    "nfsc_fiber_start:\n"
    "    mov r0, r5\n"
    "    blx r4\n"
    "1:  b 1b\n");

namespace nfsc
{

void sub_6ad870(win32::WinApplication* app, x86::CPU& cpu);
void sub_699320(win32::WinApplication* app, x86::CPU& cpu);
void sub_46cec0(win32::WinApplication* app, x86::CPU& cpu);
void sub_557f30(win32::WinApplication* app, x86::CPU& cpu);
void sub_699420(win32::WinApplication* app, x86::CPU& cpu);
void sub_6adbc0_guest(win32::WinApplication* app, x86::CPU& cpu);
namespace native
{
void sub_6ad8f0(win32::WinApplication* app, x86::CPU& cpu);
void sub_477230(win32::WinApplication* app, x86::CPU& cpu);
void sub_476d70(win32::WinApplication* app, x86::CPU& cpu);
}

namespace citypacks
{
bool handOver(x86::reg32 owner, x86::reg32 block, x86::reg32& copy, x86::reg32& size);     // city_packs.cpp
}

namespace sound
{
bool handOver(win32::WinApplication* app, x86::CPU& cpu, win32::MethodPtr function);
void barrier(win32::WinApplication* app, x86::CPU& cpu, uint32_t site);
}
namespace display
{
void siteBarrier(win32::WinApplication* app, x86::CPU& cpu, uint32_t site);
}
namespace trackorder
{
uint32_t nearBudgetUs();    // track_order.cpp
}
void loadFence();           // flush_offload.cpp
void wrapperPulse(const char* where, x86::reg32 value);

namespace
{

using x86::reg32;
using Function = void (*)(win32::WinApplication*, x86::CPU&);

const reg32 GameFlowState = 0x00a99bbc;     // 6 while racing
const reg32 SkipTimerFlag = 0x00a995f8;
const reg32 GuestStackSize = 512 * 1024;

struct Fiber
{
    void* mainSp = nullptr;
    void* fiberSp = nullptr;
    uint8_t* hostStack = nullptr;
    size_t hostSize = 0;
    win32::MemMap* guestStack = nullptr;
    reg32 guestTop = 0;
    x86::CPU cpu;               // the fiber's registers while the game's side runs
    x86::CPU mainSaved;         // the game's registers while the fiber runs
    x86::CPU* host = nullptr;   // the game thread's CPU: both sides run on it (code that knows the game thread by
                                // its CPU object, the execution lock's holder, sees the same thread)
    win32::WinApplication* app = nullptr;
    Function function = nullptr;
    bool inside = false;        // running on the fiber now
    bool parked = false;        // started, not finished
    bool unlimited = false;     // finishing without a budget (finish())
    bool resultPending = false; // finished by finish(): the next service call returns its eax
    reg32 result = 0;
    uint32_t deadlineUs = 0;
    reg32 fiberExceptionList = 0, mainExceptionList = 0;
    // Statistics for the log line.
    uint32_t finishes = 0, maxFinishUs = 0;
    uint32_t passes = 0, parks = 0, maxSliceUs = 0, sinceUs = 0, longestPassFrames = 0, passFrames = 0;
};
Fiber s_fiber;

bool enabled()
{
    static pf::LazyBool setting;
    return setting.get("load_slice", true);
}

uint32_t budgetUs()
{
    static pf::LazyInt setting;
    const uint32_t us = uint32_t(setting.get("load_slice_ms", 4)) * 1000u;
    const uint32_t near = trackorder::nearBudgetUs();
    return near > us ? near : us;
}

// The solids pack list (00a9017c: +0 next, +4 prev): a ring back to the head. Returns its length, or -1 when the
// walk does not get back to the head within 100000 steps or a link does not match.
int solidsRing()
{
    const reg32 Head = 0x00a9017c;
    reg32 node = rc::ld32(Head);
    reg32 prev = Head;
    for (int n = 0; n < 100000; ++n)
    {
        if (node == Head)
            return rc::ld32(Head + 4) == prev ? n : -2;
        if (node < 0x10000 || rc::ld32(node + 4) != prev)
            return -3;
        prev = node;
        node = rc::ld32(node);
    }
    return -1;
}

void checkRing(const char* where)
{
    static pf::LazyBool setting;
    if (!setting.get("load_slice_check", false))
        return;
    static int s_last = 0;
    const int n = solidsRing();
    if (n < 0 || s_last < 0)
        pf::logError("load_slice: solids list at %s: %d (before: %d)", where, n, s_last);
    s_last = n;
}

void entry()
{
    Fiber& f = s_fiber;
    f.function(f.app, *f.host);
    f.parked = false;
    f.inside = false;
    nfsc_fiber_switch(&f.fiberSp, f.mainSp);
}

// The fiber's first frame as nfsc_fiber_switch pops it: d8-d15, fpscr + pad, r4-r11, lr.
void* makeFrame(uint8_t* top)
{
    uint32_t* sp = reinterpret_cast<uint32_t*>(top) - 27;
    memset(sp, 0, 27 * 4);
    uint32_t fpscr;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(fpscr));
    sp[16] = fpscr;                                                     // after d8-d15 (16 words)
    sp[18] = uint32_t(reinterpret_cast<uintptr_t>(&entry));             // r4: entry
    sp[19] = 0;                                                         // r5: argument (unused)
    sp[26] = uint32_t(reinterpret_cast<uintptr_t>(&nfsc_fiber_start));  // lr
    return sp;
}

// The track streamer (00b70650): sections at +0x330 (count +0x32c), state at section +0xc (1 wanted, 3 data read,
// 4 loaded). A section is loaded by 0079e670, from the service's callback (on the fiber) or from the streamer's own
// frame work 007a5590, which loads every section in state 3. While a pass is parked inside 0079e670 its section is
// still in state 3: the streamer loaded it a second time and its solids were linked twice (run slice14: the pack
// list became a ring without its head, 0055c830 looped forever). Parked, the sections in state 3 are hidden (state
// 0x103) and get state 3 back before the pass goes on.
const reg32 Streamer = 0x00b70650;
const reg32 HiddenReady = 0x103;

void hideReady(bool hide)
{
    const reg32 count = rc::ld32(Streamer + 0x32c);
    for (reg32 i = 0; i < count && i < 4096; ++i)
    {
        const reg32 section = rc::ld32(Streamer + 0x330 + 4 * i);
        if (section < 0x10000)
            continue;
        const reg32 state = rc::ld32(section + 0xc);
        if (hide && state == 3)
            rc::st32(section + 0xc, HiddenReady);
        else if (!hide && state == HiddenReady)
            rc::st32(section + 0xc, 3);
    }
}

void switchIn(win32::WinApplication* app, x86::CPU& cpu)
{
    Fiber& f = s_fiber;
    // The guest exception chain lives in the thread block both share: each side keeps its own.
    const reg32 fs = cpu.efs;
    f.mainExceptionList = rc::ld32(fs + win32::teb::ExceptionList);
    rc::st32(fs + win32::teb::ExceptionList, f.fiberExceptionList);
    checkRing("resume");
    f.inside = true;
    f.deadlineUs = pf::ticksUsLow() + budgetUs();
    hideReady(false);
    f.mainSaved = cpu;
    cpu = f.cpu;
    nfsc_fiber_switch(&f.mainSp, f.fiberSp);
    f.cpu = cpu;
    cpu = f.mainSaved;
    if (f.cpu.terminate)
        cpu.terminate = true;
    if (f.parked)
        hideReady(true);
    checkRing(f.parked ? "park" : "end");
    // Back on the game's side (parked or finished).
    f.fiberExceptionList = rc::ld32(fs + win32::teb::ExceptionList);
    rc::st32(fs + win32::teb::ExceptionList, f.mainExceptionList);
    (void)app;
}

}

namespace loadslice
{

uint32_t s_otherLoads = 0;

// Where a long slice went (runs hitch3 / hitch7: one slice of 430-460 ms next to a 4-6 MB read, once or twice per
// 25 min): the section loader times its steps; the longest one of the slice and their sum are printed with a slice
// of 100 ms or more, next to the game thread's CPU time (a wait shows as wall time without CPU time).
struct StepNote
{
    uint32_t us = 0;
    reg32 a = 0, b = 0;
    const char* what = "";
};
uint32_t s_stepSumUs = 0;
StepNote s_stepWorst;

void step(const char* what, reg32 a, reg32 b, uint32_t t0)
{
    if (!s_fiber.inside)
        return;
    const uint32_t us = pf::ticksUsLow() - t0;
    s_stepSumUs += us;
    if (us > s_stepWorst.us)
    {
        s_stepWorst.us = us;
        s_stepWorst.a = a;
        s_stepWorst.b = b;
        s_stepWorst.what = what;
    }
}

static uint64_t threadCpuUs()
{
    SceKernelThreadInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    return sceKernelGetThreadInfo(sceKernelGetThreadId(), &info) < 0 ? 0 : uint64_t(info.runClocks);
}

// Runs function (a translated body called as from the guest: cpu.esp at its return address) on the fiber, or resumes
// the parked one. True when it handled the call: cpu then looks as after it (eax, the return address popped); false
// when slicing is off (not racing): the caller runs the body itself.
bool run(win32::WinApplication* app, x86::CPU& cpu, Function function)
{
    Fiber& f = s_fiber;
    if (f.resultPending)
    {
        f.resultPending = false;
        cpu.eax = f.result;
        cpu.esp += 4;
        return true;
    }
    // A parked pass goes on only through the CPU that started it: the fiber's code holds a reference to that one
    // (run csoak1: the test bot's guest call on the display thread resumed the pass with its own and hung). The
    // caller logs it and runs the body itself.
    if (f.parked && &cpu != f.host)
        return false;
    if (!f.parked)
    {
        if (!enabled() || !f.hostStack || (f.host && f.host != &cpu) || rc::ld32(GameFlowState) != 6)
            return false;
        if (!f.guestStack)
        {
            f.guestStack = new win32::MemMap(GuestStackSize, win32::MemMap::Low);
            f.guestTop = f.guestStack->getBlockStart() + f.guestStack->getBlockSize();
            pf::logInfo("load_slice: streaming service as a fiber, %u ms per frame (setting load_slice_ms), guest "
                        "stack %08x-%08x", unsigned(budgetUs() / 1000), unsigned(f.guestStack->getBlockStart()),
                        unsigned(f.guestTop));
        }
        f.app = app;
        f.host = &cpu;
        f.function = function;
        f.cpu = cpu;
        f.cpu.esp = f.guestTop - 64;
        rc::st32(f.cpu.esp, rc::ld32(cpu.esp));   // the caller's return address, popped by the body
        f.fiberExceptionList = rc::ld32(cpu.efs + win32::teb::ExceptionList);
        f.fiberSp = makeFrame(f.hostStack + f.hostSize);
        f.parked = true;
        ++f.passes;
        f.passFrames = 0;
    }
    const uint32_t t0 = pf::ticksUsLow();
    static pf::LazyBool traceSetting;
    const bool trace = traceSetting.get("load_slice_trace", false);
    if (trace && f.passFrames)
        pf::logInfo("load_slice: resume from %08x, frame %u of the pass", unsigned(rc::ld32(cpu.esp)),
                    unsigned(f.passFrames));
    s_stepSumUs = 0;
    s_stepWorst = StepNote();
    if (f.passFrames)
        loadFence();            // a pass parked in an earlier frame: this frame's draw jobs end first
    const uint64_t cpu0 = threadCpuUs();
    switchIn(app, cpu);
    const uint32_t slice = pf::ticksUsLow() - t0;
    if (slice > f.maxSliceUs)
        f.maxSliceUs = slice;
    if (slice >= 100000)
    {
        static uint32_t s_long = 0;
        if (s_long++ < 80)
            pf::logInfo("load_slice: slice of %.1f ms (frame %u of its pass, %s), the game thread's CPU time %.1f ms; "
                        "timed steps %.1f ms, the longest: %s %08x %08x, %.1f ms", double(slice) / 1000.0,
                        unsigned(f.passFrames + 1), f.parked ? "parked again" : "pass finished",
                        double(threadCpuUs() - cpu0) / 1000.0, double(s_stepSumUs) / 1000.0, s_stepWorst.what,
                        unsigned(s_stepWorst.a), unsigned(s_stepWorst.b), double(s_stepWorst.us) / 1000.0);
    }
    ++f.passFrames;
    if (f.cpu.terminate)
        cpu.terminate = true;
    const bool done = !f.parked;
    if (done)
    {
        if (f.passFrames > f.longestPassFrames)
            f.longestPassFrames = f.passFrames;
        cpu.eax = f.cpu.eax;
        cpu.esp += 4;
    }
    else
    {
        // Parked: the service returns to the frame as if it had nothing more to do (it returns 0 when idle).
        ++f.parks;
        if (trace)
            pf::logInfo("load_slice: parked after %.1f ms (caller %08x, guest esp %08x)", double(slice) / 1000.0,
                        unsigned(rc::ld32(cpu.esp)), unsigned(f.cpu.esp));
        cpu.eax = 0;
        cpu.esp += 4;
    }
    if (!f.sinceUs)
        f.sinceUs = t0;
    if (t0 - f.sinceUs >= 10000000u)
    {
        if (f.parks)
            pf::logInfo("load_slice: 10 s: %u passes, %u parks, longest slice %.1f ms, longest pass %u frames; "
                        "%u finished early for an unload or another load (%u loads; longest %.1f ms)",
                        unsigned(f.passes), unsigned(f.parks), double(f.maxSliceUs) / 1000.0,
                        unsigned(f.longestPassFrames), unsigned(f.finishes), unsigned(s_otherLoads), double(f.maxFinishUs) / 1000.0);
        s_otherLoads = 0;
        f.passes = f.parks = f.maxSliceUs = f.longestPassFrames = f.finishes = f.maxFinishUs = 0;
        f.sinceUs = t0;
    }
    return true;
}

// Between two chunks: parks the fiber when the frame's budget is used up.
void yieldPoint(reg32 next, reg32 end)
{
    Fiber& f = s_fiber;
    if (!f.inside || f.unlimited || int32_t(pf::ticksUsLow() - f.deadlineUs) < 0)
        return;
    // The rest of the block, to see whether it changes while parked (freed and reused).
    uint32_t sum = 0;
    for (reg32 a = next; a + 4 <= end && a < next + 65536; a += 64)
        sum = sum * 31 + rc::ld32(a);
    uint32_t stackSum = 0;
    for (reg32 a = f.host->esp & ~3u; a < f.guestTop; a += 4)
        stackSum = stackSum * 31 + rc::ld32(a);
    f.inside = false;
    nfsc_fiber_switch(&f.fiberSp, f.mainSp);
    f.inside = true;
    uint32_t stackNow = 0;
    for (reg32 a = f.host->esp & ~3u; a < f.guestTop; a += 4)
        stackNow = stackNow * 31 + rc::ld32(a);
    if (stackNow != stackSum)
    {
        static int s_stack = 0;
        if (s_stack++ < 10)
            pf::logError("load_slice: the fiber's guest stack %08x-%08x changed while parked", unsigned(f.host->esp),
                         unsigned(f.guestTop));
    }
    uint32_t now = 0;
    for (reg32 a = next; a + 4 <= end && a < next + 65536; a += 64)
        now = now * 31 + rc::ld32(a);
    if (now != sum)
    {
        static int s_count = 0;
        if (s_count++ < 10)
            pf::logError("load_slice: block %08x-%08x changed while parked (next chunk id now %08x size %08x)",
                         unsigned(next), unsigned(end), unsigned(rc::ld32(next)), unsigned(rc::ld32(next + 4)));
    }
}

void setHostStack(uint8_t* base, size_t size)
{
    s_fiber.hostStack = base;
    s_fiber.hostSize = size & ~size_t(15);
}

// Before the game frees or changes loaded data (00732840: chunk unloads, freed sections, car skins): a parked pass
// runs to its end first, so it never reads memory the game has given away (run slice3: the solids loader looped
// forever in a section unloaded while its load was parked).
void finish(win32::WinApplication* app, x86::CPU& cpu)
{
    Fiber& f = s_fiber;
    if (!f.parked || f.inside || &cpu != f.host)
        return;
    const uint32_t t0 = pf::ticksUsLow();
    f.unlimited = true;
    switchIn(app, cpu);
    f.unlimited = false;
    if (f.cpu.terminate)
        cpu.terminate = true;
    f.result = f.cpu.eax;
    f.resultPending = true;
    ++f.finishes;
    const uint32_t us = pf::ticksUsLow() - t0;
    if (us > f.maxFinishUs)
        f.maxFinishUs = us;
}

bool resumedPass()
{
    static pf::LazyBool setting;
    return setting.get("load_slice_trace", false);
}

void checkChunk(reg32 chunk)
{
    static pf::LazyBool setting;
    if (!setting.get("load_slice_check", false))
        return;
    const int n = solidsRing();
    if (n < 0)
    {
        static int s_count = 0;
        if (s_count++ < 10)
            pf::logError("load_slice: solids list broken (%d) after chunk %08x id %08x on the fiber", n,
                         unsigned(chunk), unsigned(rc::ld32(chunk)));
    }
}

bool insideFiber()
{
    return s_fiber.inside;
}

bool parked()
{
    return s_fiber.parked;
}

// For the freeze report (load_trace.cpp loaderStateReport); any thread.
void stateText(char* text, size_t size)
{
    const Fiber& f = s_fiber;
    snprintf(text, size, "%s (frame %u of it)%s%s%s, %s, %u passes and %u parks since its last line",
             f.parked ? "a pass is parked" : "no pass parked", unsigned(f.passFrames),
             f.inside ? ", the fiber is running" : "", f.unlimited ? ", finishing without a budget" : "",
             f.resultPending ? ", a result is pending" : "", f.host ? "its CPU is set" : "no CPU yet",
             unsigned(f.passes), unsigned(f.parks));
}

}

namespace
{

reg32 callDirect(win32::WinApplication* app, x86::CPU& cpu, Function function, const reg32* args, int count)
{
    const reg32 esp = cpu.esp;
    for (int i = count - 1; i >= 0; --i)
        rc::st32(cpu.esp -= 4, args[i]);
    cpu.esp -= 4;
    function(app, cpu);
    cpu.esp = esp;
    return cpu.eax;
}

}

namespace loadslice
{
extern uint32_t s_otherLoads;
void checkChunk(x86::reg32 chunk);
void step(const char* what, x86::reg32 a, x86::reg32 b, uint32_t t0);
bool resumedPass();
bool insideFiber();
bool parked();
void finish(win32::WinApplication* app, x86::CPU& cpu);
}

namespace native
{

// 006ad8f0 (cdecl: block, size, flag): 006ad870 first, then each top-level chunk through 00699320 (0046cec0 before
// each), then 0046cec0 and a tail call of 00557f30 unless byte 00a995f8 is set. As the game's loop, with a yield
// point between chunks. A chunk the dispatch refuses (0) is the game's assert (a write to address 0): logged here.
void sub_6ad8f0(win32::WinApplication* app, x86::CPU& cpu)
{
    if (sound::handOver(app, cpu, &native::sub_6ad8f0))
        return;
    uint32_t stepStart = pf::ticksUsLow();
    display::siteBarrier(app, cpu, 0x6ad8f0);
    sound::barrier(app, cpu, 0x6ad8f0);
    loadFence();
    wrapperPulse("before the load of block", rc::ld32(cpu.esp + 4));
    loadslice::step("the display and sound barriers of block", rc::ld32(cpu.esp + 4), rc::ld32(cpu.esp + 8), stepStart);
    // Another section load outside the fiber (the game's wait loops complete requests themselves: 006b5f00,
    // 006b7be0): the parked one ends first, so section loads stay one after the other (run slice4: the solids pack
    // list 00a9017c became a ring with no head and its lookup 0055c830 looped forever).
    if (!loadslice::insideFiber() && loadslice::parked())
    {
        ++loadslice::s_otherLoads;
        loadslice::finish(app, cpu);
    }
    const reg32 entryEsp = cpu.esp;
    const reg32 args[3] = { rc::ld32(entryEsp + 4), rc::ld32(entryEsp + 8), rc::ld32(entryEsp + 12) };
    const reg32 esi = cpu.esi, edi = cpu.edi;
    // A block inside the program image is not a section (runs regen1/regen2: block 00400000, the PE header, three
    // chunks refused, once per run after the 10.8 MB section of streaml5ra.bun at 465039360; cause open): who called.
    if (args[0] < 0x00c2c000)
        pf::logError("load_slice: section loader called with block %08x size %08x flag %08x from %08x (stack %08x "
                     "%08x %08x %08x), %s the fiber, %s", unsigned(args[0]), unsigned(args[1]), unsigned(args[2]),
                     unsigned(rc::ld32(entryEsp)), unsigned(rc::ld32(entryEsp + 16)),
                     unsigned(rc::ld32(entryEsp + 20)), unsigned(rc::ld32(entryEsp + 24)),
                     unsigned(rc::ld32(entryEsp + 28)), loadslice::insideFiber() ? "inside" : "outside",
                     loadslice::parked() ? "a load parked" : "no load parked");
    // No block at all: nothing to walk (the game would read address 0; here that is mapped, zero up to the image).
    if (!args[0])
    {
        cpu.esp = entryEsp + 4;
        return;
    }
    cpu.esp = entryEsp - 8;     // the game's frame: esi, edi pushed
    stepStart = pf::ticksUsLow();
    callDirect(app, cpu, sub_6ad870, args, 3);
    loadslice::step("006ad870 before the chunks of block", args[0], args[1], stepStart);
    const reg32 end = args[0] + args[1];
    for (reg32 chunk = args[0]; chunk < end && !cpu.terminate;)
    {
        callDirect(app, cpu, sub_46cec0, nullptr, 0);
        if (loadslice::insideFiber() && loadslice::resumedPass())
        {
            pf::logInfo("load_slice: chunk %08x id %08x size %08x (block %08x-%08x)", unsigned(chunk),
                        unsigned(rc::ld32(chunk)), unsigned(rc::ld32(chunk + 4)), unsigned(args[0]), unsigned(end));
            pf::logSync();
        }
        const reg32 chunkId = rc::ld32(chunk), chunkSize = rc::ld32(chunk + 4);
        stepStart = pf::ticksUsLow();
        if (!callDirect(app, cpu, sub_699320, &chunk, 1))
            pf::logError("load_slice: chunk %08x id %08x refused by its loader (the game asserts here)",
                         unsigned(chunk), unsigned(rc::ld32(chunk)));
        loadslice::step("chunk id / size", chunkId, chunkSize, stepStart);
        wrapperPulse("after chunk", chunkId);
        chunk += rc::ld32(chunk + 4) + 8;
        if (loadslice::insideFiber())
            loadslice::checkChunk(chunk);
        if (chunk < end)
            loadslice::yieldPoint(chunk, end);
    }
    cpu.esi = esi;
    cpu.edi = edi;
    cpu.esp = entryEsp;
    if (cpu.terminate)
        return;
    if (rc::ld8(SkipTimerFlag) != 0)
    {
        cpu.esp += 4;
        return;
    }
    // A tail call: 00557f30 sees the same arguments and pops our return address.
    const reg32 at = cpu.esp;
    callDirect(app, cpu, sub_46cec0, nullptr, 0);
    cpu.esp = at;
    stepStart = pf::ticksUsLow();
    sub_557f30(app, cpu);
    loadslice::step("00557f30 after the chunks of block", args[0], args[1], stepStart);
}

// 006adbc0 (cdecl: block*, size*, allocator flags, owner): loads a section and, when it holds texture data chunks
// (0xb3320000, with byte 00a62b74 set), keeps only a copy without them: 00699420 counts both parts, 00477230
// allocates the copy, 00699570 clears the copied chunks in the original, both blocks are loaded, the original is
// unloaded and freed. The game does not check the allocation. On PC the track pool is 70 MB; here, when the pool has
// no room for the copy, the walk ran from address 0 into the program image and the section's geometry was never
// loaded (runs regen1-gear1: block 0, size 0x726094 for the 10.8 MB section of streaml5ra.bun at 465039360, with
// "chunk 00400000 id 00905a4d refused"). When the copy cannot be allocated the section is loaded where it is, as
// the game itself does for a section without texture data (and for all of them when 00a62b74 is 0).
void sub_6adbc0(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 entryEsp = cpu.esp;
    const reg32 blockSlot = rc::ld32(entryEsp + 4), sizeSlot = rc::ld32(entryEsp + 8);
    const reg32 block = blockSlot ? rc::ld32(blockSlot) : 0, size = sizeSlot ? rc::ld32(sizeSlot) : 0;
    if (block && size)
    {
        const reg32 flags = rc::ld32(entryEsp + 12), owner = rc::ld32(entryEsp + 16);
        // The city's texture section loaded pack by pack (city_packs.cpp): its copy is made and loaded already.
        reg32 copy = 0, copySize = 0;
        if (citypacks::handOver(owner, block, copy, copySize))
        {
            rc::st32(sizeSlot, copySize);
            rc::st32(blockSlot, copy);
            cpu.eax = (cpu.eax & ~0xffu) | 1;
            cpu.esp = entryEsp + 4;
            return;
        }
        const reg32 textures[6] = { 1, block, size, 0, 0, 0 };
        const uint32_t countStart = pf::ticksUsLow();
        const reg32 textureBytes = callDirect(app, cpu, sub_699420, textures, 6);
        loadslice::step("00699420 counting the texture data of block", block, size, countStart);
        if (textureBytes)
        {
            const reg32 rest[6] = { 0, block, size, 0, 0, 0 };
            const reg32 request[2] = { callDirect(app, cpu, sub_699420, rest, 6), flags };
            const reg32 probe = callDirect(app, cpu, sub_477230, request, 2);
            if (probe)
                callDirect(app, cpu, sub_476d70, &probe, 1);
            else
            {
                static uint32_t s_count = 0;
                if (s_count++ < 40)
                    pf::logInfo("load_slice: no room for the %u KB copy of the %u KB section at %08x (allocator flags "
                                "%x, owner %08x): loaded in place, its %u KB of texture data stay (%u so far)",
                                unsigned(request[0] / 1024), unsigned(size / 1024), unsigned(block), unsigned(flags),
                                unsigned(owner), unsigned((size - request[0]) / 1024), unsigned(s_count));
                const reg32 args[3] = { block, size, owner };
                callDirect(app, cpu, sub_6ad870, args, 3);
                callDirect(app, cpu, sub_6ad8f0, args, 3);
                cpu.eax &= ~0xffu;
                cpu.esp = entryEsp + 4;
                return;
            }
        }
        cpu.esp = entryEsp;
    }
    sub_6adbc0_guest(app, cpu);
}

}

}
