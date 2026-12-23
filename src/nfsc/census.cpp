// Frame part markers and the memory census (include/census.h).
//
// Main_DisplayFrame (0x699230) and the event flush (0x5612c0, run twice by MainLoop 0x6b7930: at 006b7a9f with the
// frame's sim steps, at 006b7b4c after the front end) are native overrides so that the frame's parts can be told
// apart: a display call running on another core beside the game thread (the overlap plan in docs/OVERLAP-PLAN.md)
// starts and ends there.
//
// Census builds (NFSC_CENSUS) with the setting census=1 record, in race frames (game flow state 6 at 0x00a99bbc),
// which guest memory the display call ("D") reads and writes and which the rest of the frame ("R": the game thread
// outside the display call, and every other guest thread) reads and writes. Two maps of two bits per granule
// (census_granule: log2 bytes, default 5 = 32): the D map holds the current display call's accesses, the R map the
// accesses since the last display call ended. A display access checks the R map (the rest of the frame before it),
// a rest access checks the D map (the last display call): a write against any access of the other side, a read
// against a write of the other side, is a conflict. Each map has a direct-mapped cache of the last site per granule
// (census_cache_bits) for the other side's site. Conflicts are counted by (site, other site, kind, part) and written
// to ux0:data/NFSCVITA/census.txt every census_report_s seconds; tools/census.py names the sites from the ELF.
//
// The parts of a rest access: the frame's first event flush (sim steps), its second event flush, the rest of the game
// thread, other guest threads. Stack accesses of the game thread (its thread block's stack range) are left out: a
// display thread would have a stack and thread block of its own.
//
// census_hud=1 (with census=1): D is the HUD's front-end layer (0x5915d0, called by 0x730cb0 inside the HUD effect
// pass) and R the display call before it (3D view, post-processing; part "game"); nothing else is recorded. The R
// map starts empty at each display call, the D map at each HUD call, so a HUD access finds this frame's view accesses
// and a view access the last HUD's: the memory a HUD running beside the view would share with it, both orders.

#include <census.h>
#include <lib/memmap.h>
#include <lib/teb.h>
#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/time.h>
#include <recomp.h>
#include <x86.h>

#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>

#include <atomic>
#include <cstdio>
#include <cstring>

namespace nfsc { namespace frameparts {
uint32_t begin(const x86::CPU& cpu);
void end(const x86::CPU& cpu, uint32_t address, uint32_t t0);
void noteGame(const x86::CPU& cpu);
}}


namespace nfsc
{

void sub_699230_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_5612c0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_5915d0_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace display
{
bool call(win32::WinApplication* app, x86::CPU& cpu);
bool hudProbeBegin(const x86::CPU& cpu, uint32_t& t0);
void hudProbeEnd(uint32_t t0);
bool hudBody(win32::WinApplication* app, x86::CPU& cpu);
}
// sound_update.cpp: the frame part the game thread is in (1 flush, 2 display) for its SND lock statistics.
namespace sound
{
void enterPart(int part, int& previous);
void leavePart(int previous);
// sound_thread.cpp: the stage barriers and MainLoop's update call (after the second flush).
void flushReturned(const x86::CPU& cpu);
void beforeFlush(win32::WinApplication* app, x86::CPU& cpu);
void beforeDisplay(win32::WinApplication* app, x86::CPU& cpu);
void afterDisplay(win32::WinApplication* app, x86::CPU& cpu);
}

}

#ifdef NFSC_CENSUS

namespace census
{

volatile bool g_recording = false;

namespace
{

enum Part : uint8_t { PartDisplay, PartFlush1, PartFlush2, PartGame, PartThread, PartTail, PartCount };
const char* const PartNames[PartCount] = { "display", "flush1", "flush2", "game", "thread", "tail" };

// Map bits per granule.
const uint8_t BitRead = 1, BitWrite = 2;

// Conflict kinds: which side came first and what each did.
enum Kind : uint8_t
{
    RestThenDisplayWrite,   // D writes a granule R read or wrote earlier in the frame
    RestWriteThenDisplayRead, // D reads a granule R wrote earlier in the frame
    DisplayThenRestWrite,   // R writes a granule the last D read or wrote
    DisplayWriteThenRestRead, // R reads a granule the last D wrote
    KindCount
};
const char* const KindNames[KindCount] = { "R-then-Dw", "Rw-then-Dr", "D-then-Rw", "Dw-then-Rr" };

struct Slot
{
    x86::reg32 granule;
    x86::reg32 site;
    uint8_t part;
};

// One entry per (site, kind, part): the other side's sites (up to four, with their parts; 0: unknown).
struct Conflict
{
    x86::reg32 site;            // the access that found the conflict
    uint8_t kind, part;
    uint8_t otherPart[4];
    x86::reg32 other[4];
    uint32_t count;
    uint32_t frames;
    uint32_t lastFrame;
    x86::reg32 address[2];
};

bool s_enabled = false;
int s_shift = 5;
x86::reg32 s_granules = 0;
uint8_t* s_display = nullptr;   // 2 bits per granule, 4 granules per byte
uint8_t* s_rest = nullptr;
x86::reg32 s_cacheMask = 0;
Slot* s_displayCache = nullptr;
Slot* s_restCache = nullptr;
const x86::reg32 ConflictSlots = 1u << 16;
const x86::reg32 ConflictProbes = 64;
uint32_t s_conflictsLost = 0;
Conflict* s_conflicts = nullptr;
uint32_t s_conflictsUsed = 0;
std::atomic_flag s_conflictLock = ATOMIC_FLAG_INIT;

// Game thread state (written by the game thread only). The game thread is told apart by its kernel thread id:
// thread_local flags here showed every thread as the game thread (run census_qr v4: the EA audio thread's mixer
// counted as display and flush code).
SceUID s_gameThread = -1;
int t_displayDepth = 0;
uint8_t s_gamePart = PartGame;      // the game thread's part outside the display call
int s_flushInFrame = 0;             // event flushes since the last display call ended
x86::reg32 s_stackLow = 0, s_stackHigh = 0, s_threadBlock = 0;
uint32_t s_frame = 0, s_recordedFrames = 0;
uint64_t s_accesses = 0;
uint64_t s_lastReportUs = 0;
int s_reportSeconds = 20;
// census_hud=1: the game thread's depth in the HUD layer, and whether this display call's HUD has returned.
// census_hud=2 (a HUD job on the Direct3D queue thread): D the HUD, R the game thread's code after it until the next
// HUD (part "tail": the display call's rest; flush1 / flush2 / game: the next frame) without the next display call's
// code before its HUD; the R map starts empty at each HUD's end, the D map at each HUD's start.
int s_hudMode = 0;
int t_hudDepth = 0;
bool s_afterHud = false;

inline x86::reg32 bitsAt(const uint8_t* map, x86::reg32 g)
{
    return (map[g >> 2] >> ((g & 3) * 2)) & 3;
}

inline void setBits(uint8_t* map, x86::reg32 g, x86::reg32 bits)
{
    map[g >> 2] |= uint8_t(bits << ((g & 3) * 2));
}

void* allocBlock(const char* name, size_t bytes)
{
    bytes = (bytes + 0xfff) & ~size_t(0xfff);
    const SceUID uid = sceKernelAllocMemBlock(name, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, bytes, nullptr);
    if (uid < 0)
    {
        pf::logError("census: %s: %u bytes not allocated (0x%08x)", name, unsigned(bytes), unsigned(uid));
        return nullptr;
    }
    void* base = nullptr;
    sceKernelGetMemBlockBase(uid, &base);
    memset(base, 0, bytes);
    return base;
}

void lockConflicts()
{
    // Gives the core away after a while: a holder that lost it to this thread would never leave (x86.h).
    for (unsigned spins = 0; s_conflictLock.test_and_set(std::memory_order_acquire);)
        if (++spins >= 2000)
        {
            pf::sleepUs(100);
            spins = 0;
        }
}

void recordConflict(Kind kind, x86::reg32 site, uint8_t part, const Slot* other, x86::reg32 g, x86::reg32 address)
{
    const x86::reg32 otherSite = other && other->granule == g ? other->site & ~127u : 0;
    const uint8_t otherPart = other && other->granule == g ? other->part : PartCount;
    lockConflicts();
    // Sites in 128-byte buckets (one translated function has thousands of access sites; the report names functions).
    site &= ~127u;
    x86::reg32 h = ((site >> 7) ^ (x86::reg32(kind) << 26) ^ (x86::reg32(part) << 29)) * 0x9e3779b1u;
    h ^= h >> 15;
    x86::reg32 probe = 0;
    for (; probe < ConflictProbes; ++probe)
    {
        Conflict& c = s_conflicts[(h + probe) & (ConflictSlots - 1)];
        if (c.count == 0)
        {
            ++s_conflictsUsed;
            c.site = site;
            c.kind = kind;
            c.part = part;
            for (int i = 0; i < 4; ++i)
                c.otherPart[i] = 0xff;
            c.address[0] = address;
            c.address[1] = address;
        }
        else if (c.site != site || c.kind != kind || c.part != part)
            continue;
        for (int i = 0; i < 4; ++i)
        {
            if (c.other[i] == otherSite && c.otherPart[i] == otherPart)
                break;
            if (c.otherPart[i] == 0xff)
            {
                c.other[i] = otherSite;
                c.otherPart[i] = otherPart;
                break;
            }
        }
        ++c.count;
        if (c.lastFrame != s_frame)
        {
            c.lastFrame = s_frame;
            ++c.frames;
        }
        if (c.address[1] == c.address[0] && address != c.address[0])
            c.address[1] = address;
        break;
    }
    if (probe == ConflictProbes)
        ++s_conflictsLost;
    s_conflictLock.clear(std::memory_order_release);
}

void report(bool final)
{
    FILE* f = fopen("ux0:data/NFSCVITA/census.txt", "w");
    if (!f)
        return;
    fprintf(f, "census: %u race frames recorded, %llu accesses, granule %u bytes, %u conflict entries, %u lost%s\n",
            unsigned(s_recordedFrames), static_cast<unsigned long long>(s_accesses), 1u << s_shift,
            unsigned(s_conflictsUsed), unsigned(s_conflictsLost), final ? " (final)" : "");
    // The host address of census::access: tools/census.py takes the load offset from it.
    fprintf(f, "anchor %08x\n", unsigned(reinterpret_cast<uintptr_t>(&access)));
    fprintf(f, "# kind part site count frames address1 address2 then up to four other-part other-site\n");
    lockConflicts();
    for (x86::reg32 i = 0; i < ConflictSlots; ++i)
    {
        const Conflict& c = s_conflicts[i];
        if (!c.count)
            continue;
        fprintf(f, "%s %s %08x %u %u %08x %08x", KindNames[c.kind], PartNames[c.part], unsigned(c.site),
                unsigned(c.count), unsigned(c.frames), unsigned(c.address[0]), unsigned(c.address[1]));
        for (int k = 0; k < 4 && c.otherPart[k] != 0xff; ++k)
            fprintf(f, " %s %08x", c.otherPart[k] < PartCount ? PartNames[c.otherPart[k]] : "?", unsigned(c.other[k]));
        fprintf(f, "\n");
    }
    s_conflictLock.clear(std::memory_order_release);
    fclose(f);
    pf::logInfo("census: report written (%u race frames, %u conflict entries)", unsigned(s_recordedFrames),
                unsigned(s_conflictsUsed));
}

void init()
{
    static bool s_done = false;
    if (s_done)
        return;
    s_done = true;
    if (!pf::Config::getBool("census", false))
        return;
    s_shift = pf::Config::getInt("census_granule", 5);
    if (s_shift < 2 || s_shift > 12)
        s_shift = 5;
    int cacheBits = pf::Config::getInt("census_cache_bits", 17);
    if (cacheBits < 10 || cacheBits > 20)
        cacheBits = 17;
    s_reportSeconds = pf::Config::getInt("census_report_s", 20);
    s_hudMode = pf::Config::getInt("census_hud", 0);
    s_granules = (win32::MemMap::arenaSize() + (1u << s_shift) - 1) >> s_shift;
    s_cacheMask = (1u << cacheBits) - 1;
    s_display = static_cast<uint8_t*>(allocBlock("census_d", s_granules / 4 + 1));
    s_rest = static_cast<uint8_t*>(allocBlock("census_r", s_granules / 4 + 1));
    s_displayCache = static_cast<Slot*>(allocBlock("census_dc", sizeof(Slot) << cacheBits));
    s_restCache = static_cast<Slot*>(allocBlock("census_rc", sizeof(Slot) << cacheBits));
    s_conflicts = static_cast<Conflict*>(allocBlock("census_c", sizeof(Conflict) * ConflictSlots));
    s_enabled = s_display && s_rest && s_displayCache && s_restCache && s_conflicts;
    pf::logInfo("census: %s; granule %u bytes, %u granules, maps 2 x %u KB, site caches 2 x %u KB",
                s_enabled ? "on" : "OFF (memory)", 1u << s_shift, unsigned(s_granules), unsigned(s_granules / 4 / 1024),
                unsigned((sizeof(Slot) << cacheBits) / 1024));
}

}

[[gnu::noinline]] void access(x86::reg32 address, x86::reg32 size, bool write)
{
    const x86::reg32 site = x86::reg32(reinterpret_cast<uintptr_t>(__builtin_return_address(0)));
    if (size == 0)
        return;
    const x86::reg32 first = address >> s_shift;
    const x86::reg32 last = (address + size - 1) >> s_shift;
    if (last >= s_granules)
        return;
    const bool game = sceKernelGetThreadId() == s_gameThread;
    if (game && ((address >= s_stackLow && address < s_stackHigh) || address - s_threadBlock < win32::teb::Size))
        return;
    bool display;
    uint8_t part;
    if (s_hudMode)
    {
        if (s_hudMode == 2)
        {
            // The HUD against the code after it: the display call's rest and the frame outside it.
            if (!game || (t_displayDepth > 0 && t_hudDepth == 0 && !s_afterHud))
                return;
            display = t_hudDepth > 0;
            part = display ? uint8_t(PartDisplay) : t_displayDepth > 0 ? uint8_t(PartTail) : s_gamePart;
        }
        else
        {
            // Only the display call up to its HUD's end: D the HUD, R the rest of it.
            if (!game || t_displayDepth == 0 || s_afterHud)
                return;
            display = t_hudDepth > 0;
            part = display ? uint8_t(PartDisplay) : uint8_t(PartGame);
        }
    }
    else
    {
        display = game && t_displayDepth > 0;
        part = display ? uint8_t(PartDisplay) : game ? s_gamePart : uint8_t(PartThread);
    }
    ++s_accesses;
    const x86::reg32 mine = write ? BitWrite : BitRead;
    for (x86::reg32 g = first; g <= last; ++g)
    {
        Slot& slot = (display ? s_displayCache : s_restCache)[g & s_cacheMask];
        if (display)
        {
            const x86::reg32 rest = bitsAt(s_rest, g);
            if (rest & (write ? (BitRead | BitWrite) : BitWrite))
                recordConflict(write ? RestThenDisplayWrite : RestWriteThenDisplayRead, site, part,
                               &s_restCache[g & s_cacheMask], g, address);
            setBits(s_display, g, mine);
        }
        else
        {
            const x86::reg32 shown = bitsAt(s_display, g);
            if (shown & (write ? (BitRead | BitWrite) : BitWrite))
                recordConflict(write ? DisplayThenRestWrite : DisplayWriteThenRestRead, site, part,
                               &s_displayCache[g & s_cacheMask], g, address);
            setBits(s_rest, g, mine);
        }
        slot.granule = g;
        slot.site = site;
        slot.part = part;
    }
}

// Game thread, display call start: a race frame records; the D map starts empty.
void displayStart(x86::CPU& cpu)
{
    init();
    if (!s_enabled)
        return;
    s_gameThread = sceKernelGetThreadId();
    ++s_frame;
    s_stackLow = rc::ld32(cpu.efs + win32::teb::StackLimit);
    s_stackHigh = rc::ld32(cpu.efs + win32::teb::StackBase);
    s_threadBlock = cpu.efs;
    const bool race = rc::ld32(0x00a99bbc) == 6;
    if (race && !g_recording)
    {
        // The R map has not seen this frame's rest: start with the next display call.
        memset(s_rest, 0, s_granules / 4 + 1);
        memset(s_display, 0, s_granules / 4 + 1);
        g_recording = true;
        s_gamePart = PartGame;
        return;
    }
    if (!race)
    {
        g_recording = false;
        return;
    }
    if (s_recordedFrames == 0)
        pf::logInfo("census: game thread block 0x%08x, stack 0x%08x..0x%08x (esp 0x%08x) left out%s", unsigned(cpu.efs),
                    unsigned(s_stackLow), unsigned(s_stackHigh), unsigned(cpu.esp),
                    s_hudMode == 2 ? "; HUD mode 2: D = the HUD layer 0x5915d0, R = the code after it until the next HUD"
                    : s_hudMode ? "; HUD mode: D = the HUD layer 0x5915d0, R = the display call before it" : "");
    if (s_hudMode == 2)
    {
        // The maps run from HUD to HUD (hudStart, hudEnd).
        s_afterHud = false;
    }
    else if (s_hudMode)
    {
        // The view starts this frame's R map; the D map keeps the last HUD's accesses until this frame's HUD.
        memset(s_rest, 0, s_granules / 4 + 1);
        s_afterHud = false;
    }
    else
        memset(s_display, 0, s_granules / 4 + 1);
    ++s_recordedFrames;
}

// Game thread, the HUD layer's start and end (census_hud).
void hudStart()
{
    if (!s_enabled || !s_hudMode || sceKernelGetThreadId() != s_gameThread || t_displayDepth == 0 || t_hudDepth > 0)
        return;
    if (g_recording)
        memset(s_display, 0, s_granules / 4 + 1);
}

void hudEnd()
{
    if (!s_enabled || !s_hudMode || sceKernelGetThreadId() != s_gameThread || t_displayDepth == 0 || t_hudDepth > 0)
        return;
    s_afterHud = true;
    if (s_hudMode == 2 && g_recording)
        memset(s_rest, 0, s_granules / 4 + 1);
}

// Game thread, display call end: the R map starts empty, the D map stays for the rest of the next frame.
void displayEnd()
{
    if (!s_enabled)
        return;
    s_flushInFrame = 0;
    s_gamePart = PartGame;
    if (g_recording && !s_hudMode)
        memset(s_rest, 0, s_granules / 4 + 1);
    const uint64_t now = pf::ticksUs();
    if (s_reportSeconds > 0 && s_recordedFrames && now - s_lastReportUs > uint64_t(s_reportSeconds) * 1000000)
    {
        s_lastReportUs = now;
        report(false);
    }
}

void flushStart()
{
    if (!s_enabled || sceKernelGetThreadId() != s_gameThread || t_displayDepth)
        return;
    ++s_flushInFrame;
    s_gamePart = s_flushInFrame == 1 ? PartFlush1 : PartFlush2;
}

void flushEnd()
{
    if (!s_enabled || sceKernelGetThreadId() != s_gameThread || t_displayDepth)
        return;
    s_gamePart = PartGame;
}

}

#endif

namespace nfsc { namespace native
{

// Main_DisplayFrame.
void sub_699230(win32::WinApplication* app, x86::CPU& cpu);

static void sub_699230_timed(win32::WinApplication* app, x86::CPU& cpu)
{
#ifdef NFSC_CENSUS
    census::displayStart(cpu);
    ++census::t_displayDepth;
    sub_699230_guest(app, cpu);
    --census::t_displayDepth;
    census::displayEnd();
#else
    // display_thread=on: on the display thread (display_thread.cpp), the game thread waits.
    sound::beforeDisplay(app, cpu);
    int previous;
    sound::enterPart(2, previous);
    if (!display::call(app, cpu))
        sub_699230_guest(app, cpu);
    sound::leavePart(previous);
    sound::afterDisplay(app, cpu);
#endif
}

// frame_parts=on (frame_parts.cpp): the call's wall time on the game thread.
void sub_699230(win32::WinApplication* app, x86::CPU& cpu)
{
    const uint32_t t0 = frameparts::begin(cpu);
    sub_699230_timed(app, cpu);
    frameparts::end(cpu, 0x699230, t0);
}

// The HUD's front-end layer (thiscall, no arguments; 0x730cb0 calls it inside the HUD effect pass): census_hud's D
// side.
void sub_5915d0(win32::WinApplication* app, x86::CPU& cpu)
{
#ifdef NFSC_CENSUS
    census::hudStart();
    ++census::t_hudDepth;
    sub_5915d0_guest(app, cpu);
    --census::t_hudDepth;
    census::hudEnd();
#else
    uint32_t t0 = 0;
    const bool probe = display::hudProbeBegin(cpu, t0);
    if (!display::hudBody(app, cpu))
        sub_5915d0_guest(app, cpu);
    if (probe)
        display::hudProbeEnd(t0);
#endif
}

// The event flush (cdecl: one argument): the frame's sim steps, then the events they posted.
void sub_5612c0(win32::WinApplication* app, x86::CPU& cpu);

static void sub_5612c0_timed(win32::WinApplication* app, x86::CPU& cpu)
{
#ifdef NFSC_CENSUS
    census::flushStart();
    sub_5612c0_guest(app, cpu);
    census::flushEnd();
#else
    sound::beforeFlush(app, cpu);
    int previous;
    sound::enterPart(1, previous);
    sub_5612c0_guest(app, cpu);
    sound::leavePart(previous);
    sound::flushReturned(cpu);
#endif
}

// frame_parts=on (frame_parts.cpp): the call's wall time on the game thread.
void sub_5612c0(win32::WinApplication* app, x86::CPU& cpu)
{
    frameparts::noteGame(cpu);
    const uint32_t t0 = frameparts::begin(cpu);
    sub_5612c0_timed(app, cpu);
    frameparts::end(cpu, 0x5612c0, t0);
}

}}
