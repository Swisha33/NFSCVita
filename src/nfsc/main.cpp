// NFSCVita entry point: loads the user's NFSC.exe (Need for Speed Carbon PC v1.4), maps its sections into the guest
// arena and runs the recompiled code (src/nfsc/generated, tools/generate.ps1).
// Derived from UG1VITA's src/nfsu/main.cpp (MIT). Bring-up stage: no game-specific hooks yet.

#include <lib/controls.h>
#include <lib/file.h>
#include <lib/gamepad.h>
#include <lib/memmap.h>
#include <lib/registry.h>
#include <lib/scheduler.h>
#include <platform/video.h>
#include <platform/timeline.h>
#include <platform/config.h>
#include <platform/cores.h>
#include <platform/gxm.h>
#include <platform/time.h>
#include <platform/log.h>
#include <platform/sync.h>
#include <platform/perf.h>
#include <platform/pgo.h>
#include <platform/sha256.h>
#include <platform/sampler.h>
#include <platform/shadercomp.h>
#include <fpu.h>
#include <recomp.h>
#include <mmx.h>
#include <nfsc.h>
#include "bankcode.h"
#include "racing_resolution.h"
#include <nfsc_layout.h>
#include <winapi/d3d9_internal.h>
#include <winapi/d3d9_native.h>
#include <winapi/kernel32.h>
#include <winapi/msvcr71.h>
#include <winapi/winmm.h>
#include <cmath>
#include <cstdlib>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>
#include <psp2/ctrl.h>
#include <psp2/io/dirent.h>
#include <strings.h>

namespace nfsc { extern uint32_t g_presentedFrames; }   // frame_natives.cpp
#include <psp2/power.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <sys/stat.h>
#include <malloc.h>
#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <vector>

namespace pf { void staticGuardSelfTest(); }

// Process parameters picked up by the VitaSDK runtime.
extern "C" {
// Run 40: 19.4 MB in use at the career load; runs 253/254: 22976 KB taken at most. 36 -> 30 MB gives the guest
// arena 6 MB more (it takes the free user memory at startup less a reserve) for the city section's reload.
// 30 -> 34 MB (2026-12-20): 24-28 MB are in use in a career session, and after 30 minutes the free rest was in
// pieces (run msoak2: 3 MB free, a 768 KB request failed). The arena is 16 MB smaller since the city's texture
// section loads pack by pack, so main memory has the room.
int          _newlib_heap_size_user      = 34 * 1024 * 1024;
// 4 MB for the game plus 1 MB carved out in main() for the streaming fiber (load_slice.cpp).
unsigned int sceUserMainThreadStackSize  = 5 * 1024 * 1024;
}

// The data folder is the game folder and the guest's C:\ drive: NFSC.exe and the game's data folders lie in it beside
// nfscvita.cfg, nfscvita.log and registry.txt.
static std::string s_dataDirectory = "ux0:data/NFSCVITA";
static const char* const s_exeName = "NFSC.exe";

static std::string dataPath(const char* name)
{
    return s_dataDirectory + "/" + name;
}

// Guest view of the executable and its folder.
static const char* s_guestGameFolder = "C:\\";
static const char* s_guestExePath = "C:\\NFSC.exe";
static const char* s_commandLine = "\"C:\\NFSC.exe\"";

static bool loadExecutable(std::vector<uint8_t>& image)
{
    const std::string exePath = dataPath(s_exeName);
    FILE* file = fopen(exePath.c_str(), "rb");
    if (!file)
    {
        pf::logError("%s not found: copy the game folder's contents to %s/", exePath.c_str(), s_dataDirectory.c_str());
        return false;
    }
    fseek(file, 0, SEEK_END);
    const long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    image.resize(size > 0 ? size_t(size) : 0);
    const size_t read = image.empty() ? 0 : fread(image.data(), 1, image.size(), file);
    fclose(file);
    if (read != image.size() || image.empty())
    {
        pf::logError("%s: reading %u bytes failed", exePath.c_str(), unsigned(image.size()));
        return false;
    }
    const std::string hash = pf::sha256Hex(image.data(), image.size());
    if (hash != nfsc::layout::exeSha256)
    {
        pf::logError("%s: SHA-256 %s, expected %s (Carbon PC v1.4, unwrapped NFSC.exe)", exePath.c_str(), hash.c_str(),
                     nfsc::layout::exeSha256);
        return false;
    }
    return true;
}

static uint32_t imageWord(const std::vector<uint8_t>& image, size_t offset, size_t bytes)
{
    uint32_t value = 0;
    for (size_t i = 0; i < bytes && offset + i < image.size(); ++i)
        value |= uint32_t(image[offset + i]) << (8 * i);
    return value;
}

// The headers and the raw data of the sections at their guest addresses, each followed by an entry without data that
// covers its whole virtual size (the arena is zeroed, so .data's uninitialised part reads as zero).
static bool imageSections(const std::vector<uint8_t>& image, std::vector<win32::Section>& sections)
{
    const size_t pe = imageWord(image, 0x3c, 4);
    const size_t count = imageWord(image, pe + 6, 2);
    const size_t table = pe + 24 + imageWord(image, pe + 20, 2);
    sections.push_back(win32::Section{ image.data(), nfsc::layout::imageBase,
                                       x86::reg32(std::min<size_t>(nfsc::layout::headerSize, image.size())) });
    for (const nfsc::layout::ImageSection& s : nfsc::layout::sections)
    {
        size_t entry = table;
        while (entry < table + count * 40 && imageWord(image, entry + 12, 4) != s.address - nfsc::layout::imageBase)
            entry += 40;
        if (entry >= table + count * 40)
        {
            pf::logError("%s has no section at 0x%08x (%s)", s_exeName, s.address, s.name);
            return false;
        }
        const size_t rawOffset = imageWord(image, entry + 20, 4);
        const size_t rawSize = imageWord(image, entry + 16, 4);
        const x86::reg32 size = std::max(s.virtualSize, s.rawSize);
        if (rawOffset < image.size() && rawSize)
        {
            const size_t bytes = std::min<size_t>({ rawSize, size, image.size() - rawOffset });
            sections.push_back(win32::Section{ image.data() + rawOffset, s.address, x86::reg32(bytes) });
        }
        sections.push_back(win32::Section{ nullptr, s.address, size });
    }
    return true;
}

// A silent end (no crash dump, no log line) is abort() or exit(): an uncaught exception such as std::bad_alloc when
// the newlib heap is full ends in abort. These log it, with the heap use.
namespace nfsc
{
void installTexturePackFix(win32::WinApplication& app);
void loaderStateReport();                      // load_trace.cpp
namespace citypacks
{
void install(win32::WinApplication& app);      // city_packs.cpp
bool active();
bool enabled();
}
void installMovies(win32::WinApplication& app);
void installUnlockedAudio(win32::WinApplication& app);
void installFlushOffload(win32::WinApplication& app);
void installEngineAudioLod(win32::WinApplication& app);
// An experiment that is not part of this repository (the mixer on its own thread): linked only when its file is
// there (cmake/sources.cmake).
__attribute__((weak)) void installMixerSplit(win32::WinApplication& app);
namespace display { void configure(); bool presentOnDisplayThread(const x86::CPU& cpu); void holdStarts(int delta); }
void botAfterDisplay(win32::WinApplication* app, x86::CPU& cpu);
float botPackShare();       // race_cars.cpp
float botPackHold();        // race_cars.cpp
namespace sound { void configure(); }
void flushOffloadPresent(win32::WinApplication* app);
void installWidescreen(win32::WinApplication& app);
void installPad();
extern bool g_padBackLifted;
void padPresent(win32::WinApplication* app, x86::CPU& cpu);
void onlinePresent(win32::WinApplication* app);
}

static void logHeap(const char* why)
{
    const struct mallinfo info = mallinfo();
    pf::logError("%s (newlib heap: %u KB in use, %u KB free in the arena of %u KB)", why, unsigned(info.uordblks / 1024),
                  unsigned(info.fordblks / 1024), unsigned(info.arena / 1024));
}

// A failed operator new logs the size and the caller (an address in NFSCVita.elf) before the terminate above.
// Code addresses on the stack (a rough backtrace for large or failed requests).
static void logStackCode(const char* what, std::size_t size)
{
    const volatile uint32_t* sp;
    asm volatile("mov %0, sp" : "=r"(sp));
    char line[256];
    int n = snprintf(line, sizeof(line), "%s %u bytes (logStackCode at %p), stack code:", what, unsigned(size),
                     (void*)&logStackCode);
    int found = 0;
    for (int i = 0; i < 256 && found < 10 && n < int(sizeof(line)) - 12; ++i)
        if (sp[i] >= 0x80000000u && sp[i] < 0xa0000000u && (sp[i] & 1))
        {
            n += snprintf(line + n, sizeof(line) - size_t(n), " %08x", unsigned(sp[i]));
            ++found;
        }
    pf::logInfo("%s", line);
}

void* operator new(std::size_t size)
{
    if (size >= 1024 * 1024)
        logStackCode("operator new: large request", size);
    if (void* p = malloc(size ? size : 1))
        return p;
    pf::logError("operator new: %u bytes failed, called from %p", unsigned(size), __builtin_return_address(0));
    logHeap("operator new failed");
    std::terminate();
}

void* operator new[](std::size_t size)
{
    return operator new(size);
}

void operator delete(void* p) noexcept
{
    free(p);
}

void operator delete[](void* p) noexcept
{
    free(p);
}

void operator delete(void* p, std::size_t) noexcept
{
    free(p);
}

void operator delete[](void* p, std::size_t) noexcept
{
    free(p);
}

static void onTerminate()
{
    logHeap("std::terminate (an uncaught exception from the C++ library, std::bad_alloc when out of heap)");
    sceKernelExitProcess(1);
    for (;;) {}
}

static void onAbort(int)
{
    logHeap("abort()");
    sceKernelExitProcess(1);
}

static void onExit()
{
    logHeap("exit() called");
}

namespace
{

// Calls a guest function from a per-frame hook on a scratch stack below the current one (thiscall: ecx, cdecl or
// stdcall: args), restoring the callee-saved registers.
struct GuestCall
{
    win32::WinApplication* app;
    x86::CPU& cpu;
    x86::reg32 at;     // pushed arguments go below here
    x86::reg32 call(x86::reg32 fn, x86::reg32 ecx, std::initializer_list<x86::reg32> args)
    {
        const x86::reg32 esp = cpu.esp, ebx = cpu.ebx, esi = cpu.esi, edi = cpu.edi, ebp = cpu.ebp;
        cpu.esp = at;
        for (auto it = args.end(); it != args.begin();)
        {
            cpu.esp -= 4;
            app->getMemory<x86::reg32>(cpu.esp) = *--it;
        }
        cpu.esp -= 4;
        app->getMemory<x86::reg32>(cpu.esp) = fn;
        cpu.ecx = ecx;
        app->dynamic_call(fn, cpu);
        const x86::reg32 result = cpu.eax;
        cpu.esp = esp;
        cpu.ebx = ebx;
        cpu.esi = esi;
        cpu.edi = edi;
        cpu.ebp = ebp;
        return result;
    }
};

// Setting ai_drive (from the Mac port's auto_drive, mods/core/nfsc/extras.h): the game's AI drives the player's car,
// so test runs follow the same route and frame rates can be compared. Game_ForceAIControl 0065c2c0 (cdecl): its
// argument picks the player (0 the first of the list [0xa9ff5c] / count [0xa9ff64], else the last), it finds the
// vehicle's AI control interface (0060cb50 with 0x4087c0) and switches AI on (+0xc(1)) unless +0x8 says it is on.
// Called every 30 frames while the game state [0xa99bbc] is 6 (driving): in the career the state stays 6 through the
// prologue's scenes and restarts, and the player's car is replaced or handed back to the pad there, so the single
// call at the start (run 250: once, during the intro scene) left the car standing (BUSTED loop).
bool s_aiDrive = false;
bool s_screenInControl = false;    // feLogPresent: a front-end package has control (pause menu, SMS...)

void aiDrivePresent(win32::WinApplication* app, x86::CPU& cpu)
{
    static uint32_t s_frames = 0, s_calls = 0;
    if (app->getMemory<x86::reg32>(0x00a99bbc) != 6 || s_screenInControl)
    {
        s_frames = 0;
        return;
    }
    if (s_frames++ % 30 != 0)
        return;
    // cdecl call with one argument: a return-address slot, then the argument; the callee pops the slot.
    const x86::reg32 eax = cpu.eax, ecx = cpu.ecx, edx = cpu.edx;
    cpu.esp -= 8;
    app->getMemory<x86::reg32>(cpu.esp + 0) = 0x0065c2c0;
    app->getMemory<x86::reg32>(cpu.esp + 4) = 1;
    app->dynamic_call(0x0065c2c0, cpu);
    cpu.esp += 4;
    cpu.eax = eax;
    cpu.ecx = ecx;
    cpu.edx = edx;
    if (s_calls++ == 0)
        pf::logInfo("ai_drive: Game_ForceAIControl(1) called (again every 30 frames while driving)");
}

// Setting bot_crew (development, for the test bot; default on whenever ai_drive is on): the bot uses the crew member
// (blocker, drafter, scout) the way the crew button does. The human driver's input step 004286f0 (vtable 009c4ff0
// slot 3) handles GAMEACTION_CREWDEFENSIVE (0x19, action table 0xa61a10) at 00428917: the wingman is
// [driver + 0x44]->vfunc 0xc8 (0040b860: [+0x240]), its interface 0x406240 (0060cb50 on [wingman + 4]; the object of
// vtable 009c3950, made by 00437980) ->vfunc 0x38 = 0041ac30, the toggle: state [+0x6c] 1 (ready) -> 2 (active)
// while [+0x74] says activation is allowed (its update 0041af60 sets the flags; otherwise the toggle only posts a
// "not now" notice), and back to 1 when it is active. With the AI in control that input step throws the actions
// away ([driver + 0x2f2] at 0042870c), so the bot makes the same calls: the driver from its AI-control interface
// 0x4087c0 (driver + 0x28c, vtable 009c5004; only the human driver's constructor registers it, 00442015), twice a
// second while driving, and the toggle only for a member that is ready and allowed.
bool s_botCrew = false;
// The crew car's object ([wingman + 4], what 0060cb50 queries), 0 without one: its engine runs at the bot's power
// factor, not at bot_opponent_power (run regen1: at x0.5 the blocker was 271-653 m behind the bot for a whole
// race, and the game only allows the activation within 80 m).
x86::reg32 s_botCrewObject = 0;

void botCrewPresent(win32::WinApplication* app, x86::CPU& cpu)
{
    static uint32_t s_frames = 0, s_activations = 0;
    static x86::reg32 s_member = 0;
    if (app->getMemory<x86::reg32>(0x00a99bbc) != 6 || s_screenInControl)
    {
        s_frames = 0;
        s_botCrewObject = 0;
        return;
    }
    if (s_frames++ % 30 != 15)
        return;
    const x86::reg32 player = rc::ld32(0x00a9ff64) && rc::ld32(0x00a9ff5c) ? rc::ld32(rc::ld32(0x00a9ff5c)) : 0;
    if (!player)
        return;
    const x86::reg32 eax = cpu.eax, ecx = cpu.ecx, edx = cpu.edx;
    GuestCall g{app, cpu, (cpu.esp - 0x200) & ~0xfu};
    const x86::reg32 simable = g.call(rc::ld32(rc::ld32(player) + 4), player, {});
    const x86::reg32 control = simable ? g.call(0x0060cb50, rc::ld32(simable + 4), {0x004087c0}) : 0;
    const x86::reg32 driver = control ? control - 0x248 : 0;      // the driver's interface at +0x44
    const x86::reg32 wingman = driver ? g.call(rc::ld32(rc::ld32(driver) + 0xc8), driver, {}) : 0;
    const x86::reg32 member = wingman ? g.call(0x0060cb50, rc::ld32(wingman + 4), {0x00406240}) : 0;
    s_botCrewObject = member ? rc::ld32(wingman + 4) : 0;
    if (member != s_member)
    {
        s_member = member;
        if (member)
            pf::logInfo("bot_crew: crew member %08x: role %u, state %u, allowed %u (flags %u %u, %.1f %.1f)",
                        unsigned(member), unsigned(rc::ld32(member + 0x70)), unsigned(rc::ld32(member + 0x6c)),
                        unsigned(rc::ld8(member + 0x74)), unsigned(rc::ld8(member + 0x75)),
                        unsigned(rc::ld8(member + 0x76)), double(rc::ldf32(member + 0x18)),
                        double(rc::ldf32(member + 0x1c)));
    }
    // The game's own rule (0041aff0): allowed [+0x74] needs the start cooldown over (race time past [+0x18], 30 s),
    // a target for a blocker ([+0x75]) and the member within 80 m of the player ([+0x76] = [+0x38] <= 80.0).
    // One line per 10 s while a member is there and not allowed.
    static uint32_t s_ticks = 0;
    if (member && !rc::ld8(member + 0x74) && ++s_ticks % 20 == 0)
        pf::logInfo("bot_crew: not allowed: state %u, target ok %u, in range %u (distance %.0f, limit 80), cooldown "
                    "until %.0f s, blocked %u", unsigned(rc::ld32(member + 0x6c)), unsigned(rc::ld8(member + 0x75)),
                    unsigned(rc::ld8(member + 0x76)), double(rc::ldf32(member + 0x38)),
                    double(rc::ldf32(member + 0x18)), unsigned(rc::ld8(member + 0x77)));
    // bot_crew_any (off): also a member of role 0, the crew lesson in the new career's first race ("Activate now:
    // press the crew member button" stays on screen until the button is pressed; probe newc5, 2026-12-25).
    static pf::LazyBool anyRole;
    // There the button is pressed every 2 s whatever the state: the lesson also asks to switch the member off
    // ("Deactivate now", probe newc6).
    // Later steps of the lesson have a real role and ask for the same once the member is active (state 2, probe
    // newc8): with the setting an active member is switched off after 5 s. A crew member's own run is shorter in
    // later races with it, so the setting is for the new-career path only.
    static uint32_t s_lessonTicks = 0, s_activeTicks = 0;      // this point is reached twice a second
    s_activeTicks = member && rc::ld32(member + 0x6c) == 2 ? s_activeTicks + 1 : 0;
    const bool any = member && anyRole.get("bot_crew_any", false);
    const bool lesson = any && (!rc::ld32(member + 0x70) || s_activeTicks >= 10);
    if (lesson ? ++s_lessonTicks % 4 == 0
               : member && rc::ld32(member + 0x70) && rc::ld32(member + 0x6c) == 1 && rc::ld8(member + 0x74))
    {
        g.call(rc::ld32(rc::ld32(member) + 0x38), member, {});
        ++s_activations;
        if (s_activations <= 20 || s_activations % 20 == 0)
            pf::logInfo("bot_crew: activation %u (role %u, state now %u)", s_activations,
                        unsigned(rc::ld32(member + 0x70)), unsigned(rc::ld32(member + 0x6c)));
    }
    cpu.eax = eax;
    cpu.ecx = ecx;
    cpu.edx = edx;
}

// Setting bot_warp_gps (development, for the test bot; default off): in free roam with the GPS on, the player's car
// is warped to the GPS target, as the game's own WarpPlayerAndWingmanToMarker (0065b610 -> 006557a0) moves it to a
// marker. GPS object [0xa83e3c] (constructor 0041e3e0): state [+0x6c] (0 off), target position [+0x40] (its update
// 0043dc90 fires EGPSFinished when the player is near it). Steps, all the game's: preload the world there
// (0079a3e0 on the streamer 0xb70650, 00764d40(&pos, 0), then pump 006b7890 while 007a7e80 says it loads), then for
// player 0: record 006121e0, its vehicle handle -> 0060cba0 in the handle table [0xaa26b4] ([0xaa26bc] entries) ->
// object +4 -> interface 0x403d30 (0060cb50) -> virtual +0x7c(&pos, &dir); then 00612fe0(&pos, &dir) on the record.
bool s_roam = false;   // feLogPresent: "@roam" (free roam, no screen in control, no race)
bool s_world = false;  // feLogPresent: driving with no screen in control, race or not

// Setting bot_safehouse_s=N (development, for the test bot; default 0 = off): after N seconds of free roam without
// the GPS, the game's own JumpToSafeHouse (0064b800, cdecl, no arguments: queues the jump event 006715d0(8, 0)), so
// the bot gets back to the safehouse menu and the world map.
void safehousePresent(GuestCall& g, x86::reg32 gps)
{
    static const uint64_t afterUs = uint64_t(std::max(0, pf::Config::getInt("bot_safehouse_s", 0))) * 1000000;
    static uint64_t s_since = 0, s_lastJump = 0;
    if (!afterUs)
        return;
    const uint64_t now = pf::ticksUs();
    if (!s_roam || (gps && rc::ld32(gps + 0x6c)))
    {
        s_since = 0;
        return;
    }
    if (!s_since)
        s_since = now;
    if (now - s_since < afterUs || now - s_lastJump < 60000000)
        return;
    s_lastJump = now;
    s_since = 0;
    pf::logInfo("bot_safehouse: %u s of free roam without the GPS: JumpToSafeHouse", unsigned(afterUs / 1000000));
    g.call(0x0064b800, 0, {});
}

// Setting bot_no_catchup (development, for the test bot; default off): GRaceParameters' catch-up getter 0063ead0
// (called directly from 0040a838 and 006431a2) returns the byte of race attribute 0x10db04e6 that the lookup
// 00463a80 (thiscall on [params + 8], args hash and 0) points to; a race without it reads the zero BSS default
// 0x00a989d8. So once per race the byte is found the same way and cleared: no rubberbanding (Mac port cheats.h
// no_catchup), which let the opponents beat the bot even at bot_opponent_power 0.5.
void catchUpPresent(GuestCall& g)
{
    static pf::LazyBool on_setting;
    if (!on_setting.get("bot_no_catchup", false))
        return;
    static x86::reg32 s_done = 0;
    const x86::reg32 status = rc::ld32(0x00a98284);
    const x86::reg32 race = status ? rc::ld32(status + 0x6a1c) : 0;
    if (!race || race == s_done)
        return;
    s_done = race;
    const x86::reg32 collection = rc::ld32(race + 8);
    const x86::reg32 value = collection ? g.call(0x00463a80, collection, {0x10db04e6, 0}) : 0;
    const unsigned before = value ? unsigned(uint8_t(g.app->getMemory<uint8_t>(value))) : 0u;
    if (value && value != 0x00a989d8)
        g.app->getMemory<uint8_t>(value) = 0;
    pf::logInfo("bot_no_catchup: race %08x catch-up byte at %08x was %u", unsigned(race), unsigned(value), before);
}

void gpsWarpPresent(win32::WinApplication* app, x86::CPU& cpu)
{
    const x86::reg32 gps = rc::ld32(0x00a83e3c);
    {
        const x86::reg32 eax = cpu.eax, ecx = cpu.ecx, edx = cpu.edx;
        GuestCall g{app, cpu, (cpu.esp - 0x200) & ~0xfu};
        safehousePresent(g, gps);
        catchUpPresent(g);
        cpu.eax = eax;
        cpu.ecx = ecx;
        cpu.edx = edx;
    }
    static pf::LazyBool on_setting;
    if (!on_setting.get("bot_warp_gps", false))
        return;
    static uint64_t s_last = 0;
    static unsigned s_warps = 0;
    // bot_warp_event (off): also while the game reports a race. The new career's first drive after the crew lesson
    // is such an event (race parameters set, a star on the map; run newcar2 stayed in it for 15 min, 2026-12-25).
    // With it the GPS state is logged every 10 s there.
    static pf::LazyBool eventSetting;
    const bool inEvent = s_world && !s_roam && eventSetting.get("bot_warp_event", false);
    if (inEvent)
    {
        static uint64_t s_note = 0;
        if (pf::ticksUs() - s_note >= 10000000)
        {
            s_note = pf::ticksUs();
            pf::logInfo("gps_warp: in an event: GPS object %08x, state %u, target (%.1f %.1f %.1f)", unsigned(gps),
                        unsigned(gps ? rc::ld32(gps + 0x6c) : 0), gps ? double(rc::ldf32(gps + 0x40)) : 0.0,
                        gps ? double(rc::ldf32(gps + 0x44)) : 0.0, gps ? double(rc::ldf32(gps + 0x48)) : 0.0);
        }
    }
    if ((!s_roam && !inEvent) || !gps || !rc::ld32(gps + 0x6c) || s_warps >= 50 || pf::ticksUs() - s_last < 8000000)
        return;
    s_last = pf::ticksUs();
    const float tx = rc::ldf32(gps + 0x40), ty = rc::ldf32(gps + 0x44), tz = rc::ldf32(gps + 0x48);
    const x86::reg32 eax = cpu.eax, ecx = cpu.ecx, edx = cpu.edx;
    GuestCall g{app, cpu, (cpu.esp - 0x200) & ~0xfu};
    const x86::reg32 pos = g.at, dir = g.at + 0x10;
    g.at -= 0x20;
    // Where the player is now (the GPS update's player: [[0xa9f1e4]], virtual +0xc returns a position pointer).
    float px = 0, py = 0, pz = 0;
    const x86::reg32 player = rc::ld32(0x00a9f1ec) ? rc::ld32(rc::ld32(0x00a9f1e4)) : 0;
    if (player)
    {
        const x86::reg32 p = g.call(rc::ld32(rc::ld32(player) + 0xc), player, {});
        if (p)
            px = rc::ldf32(p), py = rc::ldf32(p + 4), pz = rc::ldf32(p + 8);
    }
    const float dx = tx - px, dy = ty - py, dz = tz - pz;
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    pf::logInfo("gps_warp: GPS state %u target (%.1f %.1f %.1f) player (%.1f %.1f %.1f) distance %.0f",
                unsigned(rc::ld32(gps + 0x6c)), tx, ty, tz, px, py, pz, dist);
    if (dist > 60.0f)
    {
        app->getMemory<float>(pos) = tx;
        app->getMemory<float>(pos + 4) = ty;
        app->getMemory<float>(pos + 8) = tz;
        // Facing: along the trip, flat (simulation space is y-up).
        const float flat = std::sqrt(dx * dx + dz * dz);
        app->getMemory<float>(dir) = flat > 0 ? dx / flat : 1.0f;
        app->getMemory<float>(dir + 4) = 0.0f;
        app->getMemory<float>(dir + 8) = flat > 0 ? dz / flat : 0.0f;
        g.call(0x0079a3e0, 0x00b70650, {});
        g.call(0x00764d40, 0, {pos, 0});
        unsigned pumps = 0;
        while ((g.call(0x007a7e80, 0x00b70650, {}) & 0xff) && pumps < 20000)
        {
            g.call(0x006b7890, 0, {});
            ++pumps;
        }
        const x86::reg32 record = g.call(0x006121e0, rc::ld32(0x00a98284), {0});
        const x86::reg32 handle = record ? rc::ld32(record) : 0;
        x86::reg32 iface = 0;
        if (handle)
        {
            const x86::reg32 base = rc::ld32(0x00aa26b4), count = rc::ld32(0x00aa26bc);
            const x86::reg32 entry = g.call(0x0060cba0, 0, {base, base + count * 8, handle});
            const x86::reg32 object = entry ? rc::ld32(entry + 4) : 0;
            iface = object ? g.call(0x0060cb50, rc::ld32(object + 4), {0x00403d30}) : 0;
        }
        // Free roam (run k18): the record's handle is 0; the GPS's player object has the same interface list at +4.
        if (!iface && player && rc::ld32(player + 4))
            iface = g.call(0x0060cb50, rc::ld32(player + 4), {0x00403d30});
        if (iface)
            g.call(rc::ld32(rc::ld32(iface) + 0x7c), iface, {pos, dir});
        if (record)
            g.call(0x00612fe0, record, {pos, dir});
        ++s_warps;
        pf::logInfo("gps_warp: warp %u: %u streaming pumps, record %08x handle %08x interface %08x", s_warps, pumps,
                    unsigned(record), unsigned(handle), unsigned(iface));
    }
    cpu.eax = eax;
    cpu.ecx = ecx;
    cpu.edx = edx;
}

// Settings bot_power / bot_opponent_power (development, for the test bot; default 1): the engine's per-step update
// 006e3df0 (thiscall, RET 0xc, called only through the vtable at 009e5a5c) returns the power multiplier in ST0, which
// the drivetrain 006ffe60 stores at [engine + 0xf4] and the torque curve multiplies by (Mac port cheats.h). The
// player's result is scaled by bot_power, every other car's by bot_opponent_power. Player test as the game's own
// infinite-nitrous branch: [[engine + 0x2c]]->vfunc 0x20 returns nonzero for a player.
// Setting bot_boost (development, for the test bot; default on whenever ai_drive is on): the AI driver never fires
// the nitrous. The step's third argument (byte at [esp + 0xc] on entry, read at 006e3ec6) is the nitrous button: the
// game itself clears it below second gear, without throttle ([engine + 0x84]) and while [engine + 0x70]'s check
// says no, and fires only while the tank [engine + 0xf0] is not empty. For the player's engine it is set, so the
// bot boosts whenever the game allows it (with bot_nitrous the tank never empties), but only at 90 % throttle or more
// ([engine + 0x84], stored by the drivetrain at 006ffeb3 just before this call): the AI lifts before corners. The
// drivetrain reads the flag from its input interface ([drivetrain + 0x108]->vfunc 0x18, 006ffec4).
// Not in drift events (user 2026-12-20): s_botDriftRace, kept by botRaceTypePresent below.
win32::MethodPtr s_engineUpdate = nullptr;
float s_botPower = 1.0f, s_botOpponentPower = 1.0f, s_botPowerGear = 0.0f, s_botPowerGearMul = 1.0f;
bool s_botNitrous = false, s_botBoost = false;
bool s_botDriftRace = false;

void engineUpdate(win32::WinApplication* app, x86::CPU& cpu)
{
    const x86::reg32 engine = cpu.ecx;
    bool player = false;
    const x86::reg32 owner = app->getMemory<x86::reg32>(engine + 0x2c);
    const x86::reg32 fn = owner ? x86::reg32(app->getMemory<x86::reg32>(x86::reg32(app->getMemory<x86::reg32>(owner)) + 0x20)) : 0;
    if (fn)
    {
        const x86::reg32 eax = cpu.eax, ecx = cpu.ecx, edx = cpu.edx, esp = cpu.esp;
        cpu.esp -= 4;
        app->getMemory<x86::reg32>(cpu.esp) = 0x006e3df0;
        cpu.ecx = owner;
        app->dynamic_call(fn, cpu);
        player = (cpu.eax & 0xff) != 0;
        cpu.esp = esp;
        cpu.eax = eax;
        cpu.ecx = ecx;
        cpu.edx = edx;
    }
    static bool s_logged = false;
    if (player && !s_logged)
    {
        s_logged = true;
        pf::logInfo("bot: engine power x%.2f for the player, x%.2f for other cars", double(s_botPower),
                    double(s_botOpponentPower));
    }
    const float share = nfsc::botPackShare();     // bot_pack: 0 level with the others or ahead .. 1 far behind
    if (player && s_botBoost && !s_botDriftRace && share != 0.0f && app->getMemory<float>(engine + 0x84) >= 0.9f)
    {
        static uint32_t s_boosts = 0;
        if (app->getMemory<uint8_t>(cpu.esp + 0xc) == 0 && s_boosts++ == 0)
            pf::logInfo("bot_boost: first step with the nitrous held for the bot (tank %.2f)",
                        double(app->getMemory<float>(engine + 0xf0)));
        app->getMemory<uint8_t>(cpu.esp + 0xc) = 1;
    }
    s_engineUpdate(app, cpu);
    if (player && s_botNitrous)   // bot_nitrous: full tank [engine + 0xf0] (Mac port cheats.h infinite_nitrous)
        app->getMemory<float>(engine + 0xf0) = 1.0f;
    const bool crew = !player && s_botCrewObject && owner && rc::ld32(owner + 4) == s_botCrewObject;
    if (crew)
    {
        static uint32_t s_crewLogged = 0;
        if (s_crewLogged++ == 0)
            pf::logInfo("bot_crew: the crew car's engine (owner %08x) runs at the bot's power x%.2f", unsigned(owner),
                        double(s_botPower));
    }
    float k = player || crew ? s_botPower : s_botOpponentPower;
    if ((player || crew) && share >= 0.0f)
        k = (1.0f + (s_botPower - 1.0f) * share) * nfsc::botPackHold();
    if ((player || crew) && (s_botPowerGear != 0.0f || s_botPowerGearMul != 1.0f))
    {
        // bot_power_gear: the factor grows with each gear above first ([engine + 0x7c]: 0 reverse, 1 neutral,
        // 2 first; the game's own nitrous test at 006e3e9c reads it). bot_power_gear_mul multiplies it per gear
        // instead (1.5: x1, x1.5, x2.25, x3.38, x5.06, x7.59 in sixth).
        const int gear = int(app->getMemory<x86::reg32>(engine + 0x7c));
        if (gear > 2 && gear < 16)
            k = (k + s_botPowerGear * float(gear - 2)) * powf(s_botPowerGearMul, float(gear - 2));
        static uint32_t s_gearsLogged = 0;
        if (player && gear >= 0 && gear < 16 && !(s_gearsLogged & (1u << gear)))
        {
            s_gearsLogged |= 1u << gear;
            pf::logInfo("bot_power_gear: gear value %d, engine power x%.2f", gear, double(k));
        }
    }
    if (k != 1.0f && cpu.fpu.count > 0)
        cpu.fpu.st(0) = x86::Float(double(cpu.fpu.st(0)) * double(k));
}

void installBotPower(win32::WinApplication& app)
{
    s_botPower = float(atof(pf::Config::getString("bot_power", "1")));
    s_botOpponentPower = float(atof(pf::Config::getString("bot_opponent_power", "1")));
    s_botPowerGear = float(atof(pf::Config::getString("bot_power_gear", "0")));
    s_botPowerGearMul = float(atof(pf::Config::getString("bot_power_gear_mul", "1")));
    if (!(s_botPowerGearMul > 0.0f))
        s_botPowerGearMul = 1.0f;
    s_botNitrous = pf::Config::getString("bot_nitrous", "off") == std::string("on");
    s_botBoost = pf::Config::getBool("bot_boost", pf::Config::getBool("ai_drive", false));
    if (s_botPower == 1.0f && s_botOpponentPower == 1.0f && s_botPowerGear == 0.0f && s_botPowerGearMul == 1.0f &&
        !s_botNitrous && !s_botBoost)
        return;
    if (s_botPowerGear != 0.0f)
        pf::logInfo("bot_power_gear: the bot's engine power grows by %.2f with each gear above first (x%.2f in first)",
                    double(s_botPowerGear), double(s_botPower));
    if (s_botPowerGearMul != 1.0f)
        pf::logInfo("bot_power_gear: the bot's engine power is multiplied by %.2f for each gear above first (x%.2f in "
                    "first)", double(s_botPowerGearMul), double(s_botPower));
    if (s_botBoost)
        pf::logInfo("bot_boost: the player's nitrous button is held while the bot drives (not in drift events)");
    s_engineUpdate = app.replaceMethod(0x006e3df0, &engineUpdate);
    if (!s_engineUpdate)
        pf::logError("bot: engine update 0x006e3df0 not registered");
}

// The running event's type for bot_boost, once per 30 frames in the game (game thread, botFrame): GRaceStatus
// [0xa98284] -> its race parameters +0x6a1c -> GetRaceType 006136a0 (thiscall, no arguments; the game's own tests
// read it this way, e.g. 00404310). The numbers are those of the name table 00a61180: 0xb driftrace, 0xc canyondrift.
// No event (free roam): no parameters.
void botRaceTypePresent(win32::WinApplication* app, x86::CPU& cpu)
{
    static uint32_t s_frames = 0;
    static int s_type = -2;
    if (app->getMemory<x86::reg32>(0x00a99bbc) != 6)
    {
        s_frames = 0;
        s_type = -2;
        s_botDriftRace = false;
        return;
    }
    if (s_frames++ % 30 != 0)
        return;
    const x86::reg32 status = rc::ld32(0x00a98284);
    const x86::reg32 parameters = status ? rc::ld32(status + 0x6a1c) : 0;
    int type = -1;
    if (parameters)
    {
        const x86::reg32 eax = cpu.eax, ecx = cpu.ecx, edx = cpu.edx;
        GuestCall g{app, cpu, (cpu.esp - 0x200) & ~0xfu};
        type = int(g.call(0x006136a0, parameters, {}));
        cpu.eax = eax;
        cpu.ecx = ecx;
        cpu.edx = edx;
    }
    s_botDriftRace = type == 0xb || type == 0xc;
    if (type != s_type)
    {
        s_type = type;
        pf::logInfo("bot_boost: event type %d%s", type, s_botDriftRace ? ": a drift event, the bot does not boost" : "");
    }
}

// Setting bot_drift_win (development, for the test bot; default 9999999 whenever ai_drive is on, else off; 0 turns
// it off): the AI driver (ai_drive) drives racing lines and
// scores 0 in drift events, and the game has no drifting AI (the opponents' scores are precalculated by the script
// function PrecalculateDriftOpponentScores 0064c0c0 -> 006bac30), so the career loop could never pass one. The script
// function DriftFinalizeScore (0064c060, registered at 0066a763) takes the drift scoring object
// S = [[0xa9828c] + 0x44] (006133c0) and finalizes it (006be1f0; its commit 006bdda0 adds the combo to [[S + 0x70] +
// 0xc]). [[S + 0x70] + 0xc] is the pending combo, not the total: the commit runs only while the byte [S + 3] is 0, scales
// the combo and adds it to the player's entry (+0xc) in the results map S + 0xd0 (006bdf32), so the race end has
// usually banked it already (run driftwin2: "0 -> 9999999" logged, results 0 pts). Before DriftFinalizeScore runs, the
// combo is raised to bot_drift_win's score and [S + 3] cleared, so the finalize banks it again.
static win32::MethodPtr s_driftFinalize = nullptr;
static int s_driftWinScore = 0;
static void driftFinalize(win32::WinApplication* app, x86::CPU& cpu)
{
    const x86::reg32 owner = app->getMemory<x86::reg32>(0x00a9828c);
    const x86::reg32 scoring = owner ? x86::reg32(app->getMemory<x86::reg32>(owner + 0x44)) : 0u;
    const x86::reg32 points = scoring ? x86::reg32(app->getMemory<x86::reg32>(scoring + 0x70)) : 0u;
    if (points)
    {
        const int32_t before = int32_t(app->getMemory<x86::reg32>(points + 0xc));
        const unsigned banked = app->getMemory<uint8_t>(scoring + 3);
        if (before < s_driftWinScore)
            app->getMemory<x86::reg32>(points + 0xc) = x86::reg32(s_driftWinScore);
        app->getMemory<uint8_t>(scoring + 3) = 0;
        pf::logInfo("bot_drift_win: drift combo %d -> %d, banked flag %u -> 0 (scoring %08x, points %08x)", before,
                    std::max(before, s_driftWinScore), banked, unsigned(scoring), unsigned(points));
    }
    else
        pf::logInfo("bot_drift_win: no drift scoring object ([0xa9828c] %08x, +0x44 %08x)", unsigned(owner),
                    unsigned(scoring));
    s_driftFinalize(app, cpu);
}

// Setting bot_max_upgrades (development, for the test bot; default on whenever ai_drive is on; user 2026-12-20):
// every performance part of the bot's car at its highest level. The vehicle setup 006daa80 (called only through the
// pointer registered at 009b6d5d; its second argument is the vehicle parameters: pvehicle key at +0x14, the car's
// customization record at +0x2c) lets the record write its upgrade package into the physics (007b2fd0 ->
// Physics::Upgrades 006cd770(pvehicle, record + 0xf8)): seven pairs {level, second word} in the order of the table
// 00a63270 (tires, brakes, chassis, transmission, engine, induction, nos). 006cd770 refuses a level above the
// car's own maximum (006c8320(pvehicle, type)), so each level is set to exactly that. The record belongs to the
// loaded career, so the next save keeps the levels.
static win32::MethodPtr s_vehicleSetup = nullptr;
static void vehicleSetupMaxUpgrades(win32::WinApplication* app, x86::CPU& cpu)
{
    const x86::reg32 parameters = rc::ld32(cpu.esp + 8);
    const x86::reg32 record = parameters ? rc::ld32(parameters + 0x2c) : 0;
    // Only the human driver's car ([parameters + 0x10] == 0, tested at 006dac79): career opponents and crew cars
    // have records too (run regen1: three records per race start, two of them at level 0 raised by mistake).
    if (record && rc::ld32(parameters + 0x10) == 0)
    {
        static win32::MemMap* s_scratch = new win32::MemMap(4096, win32::MemMap::High, pf::perf::AllocOther);
        const x86::reg32 attrib = s_scratch->getBlockStart();
        memset(win32::g_guestBase + attrib, 0, 64);
        const x86::reg32 eax = cpu.eax, ecx = cpu.ecx, edx = cpu.edx;
        GuestCall g{app, cpu, (cpu.esp - 0x200) & ~0xfu};
        g.call(0x00404660, attrib, {parameters + 0x14});           // the pvehicle attributes of the car
        int before[7] = {}, after[7] = {};
        bool changed = false;
        if (rc::ld32(attrib))
            for (int type = 0; type < 7; ++type)
            {
                const int top = int(g.call(0x006c8320, 0, {attrib, x86::reg32(type)}));
                before[type] = int(rc::ld32(record + 0xf8 + 8 * type));
                after[type] = top >= 0 && top <= 16 ? std::max(before[type], top) : before[type];
                if (after[type] != before[type])
                {
                    rc::st32(record + 0xf8 + 8 * type, x86::reg32(after[type]));
                    changed = true;
                }
            }
        g.call(0x00469870, attrib, {});
        cpu.eax = eax;
        cpu.ecx = ecx;
        cpu.edx = edx;
        static uint32_t s_logged = 0;
        if (rc::ld32(attrib) == 0 && s_logged++ < 5)
            pf::logInfo("bot_max_upgrades: record %08x: no pvehicle attributes, left alone", unsigned(record));
        else if (changed || s_logged++ < 5)
            pf::logInfo("bot_max_upgrades: record %08x, levels tires %d>%d brakes %d>%d chassis %d>%d transmission "
                        "%d>%d engine %d>%d induction %d>%d nos %d>%d", unsigned(record), before[0], after[0],
                        before[1], after[1], before[2], after[2], before[3], after[3], before[4], after[4], before[5],
                        after[5], before[6], after[6]);
    }
    s_vehicleSetup(app, cpu);
}

void installBotMaxUpgrades(win32::WinApplication& app)
{
    if (!pf::Config::getBool("bot_max_upgrades", pf::Config::getBool("ai_drive", false)))
        return;
    s_vehicleSetup = app.replaceMethod(0x006daa80, &vehicleSetupMaxUpgrades);
    if (!s_vehicleSetup)
        pf::logError("bot_max_upgrades: vehicle setup 0x006daa80 not registered");
    else
        pf::logInfo("bot_max_upgrades: every performance part of the bot's car is set to its highest level");
}

void installBotDriftWin(win32::WinApplication& app)
{
    // On by default while the bot drives (user 2026-12-20: the career soak lost every drift event).
    const bool aiDrive = pf::Config::getBool("ai_drive", false);
    s_driftWinScore = pf::Config::getInt("bot_drift_win", aiDrive ? 9999999 : 0);
    if (s_driftWinScore <= 0)
        return;
    pf::logInfo("bot_drift_win: drift events are won with %d points%s", s_driftWinScore,
                aiDrive ? " (ai_drive is on)" : "");
    s_driftFinalize = app.replaceMethod(0x0064c060, &driftFinalize);
    if (!s_driftFinalize)
        pf::logError("bot_drift_win: DriftFinalizeScore 0x0064c060 not registered");
}

// Script functions AwardPoints / AwardCash (both registered by 00669fd8.. to 006565b0; 0065c000 is a jump to it;
// cdecl: racer object, amount). The body looks the racer up in GRaceStatus [0xa98284] (00655870: 1-based slot or -1),
// adds the amount to slot - 1 (006121e0 / 00612e70) and calls the racer's vtable +0x20. Without a race status
// (a script outside a race) it reads [0 + 0x6a08], a racer that is not in the race makes it add to slot -2
// (GRaceStatus - 0x6f0), and a null racer calls through address 0. The guard returns early in those cases.
static win32::MethodPtr s_awardPoints = nullptr;
static void awardPointsGuarded(win32::WinApplication* app, x86::CPU& cpu)
{
    const x86::reg32 racer = rc::ld32(cpu.esp + 4);
    const x86::reg32 status = rc::ld32(0x00a98284);
    const char* reason = nullptr;
    if (!status)
        reason = "no race status";
    else if (!racer || !win32::MemMap::isGuestRange(racer, 4) || !win32::MemMap::isGuestRange(rc::ld32(racer), 0x24))
        reason = "no racer object";
    else
    {
        GuestCall g{app, cpu, (cpu.esp - 0x100) & ~0xfu};
        const x86::reg32 eax = cpu.eax, ecx = cpu.ecx, edx = cpu.edx;
        const x86::sreg32 slot = x86::sreg32(g.call(0x00655870, cpu.ecx, {racer}));
        cpu.eax = eax;
        cpu.ecx = ecx;
        cpu.edx = edx;
        if (slot <= 0)
            reason = "racer not in the race";
    }
    if (reason)
    {
        static unsigned s_logged = 0;
        if (s_logged < 8)
        {
            ++s_logged;
            pf::logInfo("script: AwardPoints/AwardCash skipped (%s; racer %08x, status %08x)", reason, unsigned(racer),
                        unsigned(status));
        }
        cpu.esp += 4;   // cdecl: pop the return address only
        return;
    }
    s_awardPoints(app, cpu);
}

static void installAwardPointsGuard(win32::WinApplication& app)
{
    s_awardPoints = app.replaceMethod(0x006565b0, &awardPointsGuarded);
    if (!s_awardPoints || !app.replaceMethod(0x0065c000, &awardPointsGuarded))
        pf::logError("script: AwardPoints 0x006565b0 / 0x0065c000 not registered");
}

// Setting debug_poke (development): guest dwords written at every Present, "ADDR=VALUE,..." in hex, e.g. the
// graphics settings the detection 0071d0a0 fills (g_CarEnvironmentMapEnable a65340, g_ParticleSystemEnable a6536c,
// g_VisualTreatment a65394, g_ShadowDetail a65398, g_WorldLodLevel a65370; table at 00711c60) to measure them.
void pokePresent(win32::WinApplication* app)
{
    static std::vector<std::pair<x86::reg32, x86::reg32>> s_pokes;
    static bool s_parsed = false;
    if (!s_parsed)
    {
        s_parsed = true;
        const std::string spec = pf::Config::getString("debug_poke", "");
        size_t at = 0;
        while (at < spec.size())
        {
            size_t end = spec.find(',', at);
            if (end == std::string::npos)
                end = spec.size();
            const std::string item = spec.substr(at, end - at);
            const size_t eq = item.find('=');
            if (eq != std::string::npos)
            {
                s_pokes.emplace_back(x86::reg32(strtoul(item.substr(0, eq).c_str(), nullptr, 16)),
                                     x86::reg32(strtoul(item.substr(eq + 1).c_str(), nullptr, 16)));
                pf::logInfo("debug_poke: [0x%08x] = 0x%x every frame", unsigned(s_pokes.back().first),
                            unsigned(s_pokes.back().second));
            }
            at = end + 1;
        }
    }
    for (const auto& poke : s_pokes)
        app->getMemory<x86::reg32>(poke.first) = poke.second;
}

// Setting car_reflections (default on): off writes 0 to g_CarEnvironmentMapEnable [0xa65340] at every Present;
// 0072ecc8 checks it every frame before drawing the car environment map (one 256x256 pass of 50-90 world draws in
// lowlod, ~10% of a race frame's draws). Off was +11 % before thread_normal (17.1 / 17.2 vs 16.3 / 14.4 fps, runs
// 198-203) but nothing measurable after it (off 17.7, on 18.5, runs 216 / 217), and the pass also feeds the car's
// light from the surroundings: off, cars were lit bright and flat in dark streets (user report, run 217 shots).
void carReflectionPresent(win32::WinApplication* app)
{
    static pf::LazyBool s_off_setting;
    const bool s_off = !s_off_setting.get("car_reflections", true);
    if (s_off)
        app->getMemory<x86::reg32>(0x00a65340) = 0;
}

// Setting road_reflection (default on): off keeps g_RoadReflectionEnable [0xa65358] at 0, at the start (registry,
// below) and at every Present (the Video menu's Medium / High set it to 1 at once). 0072ecaf checks it every frame
// before the reflection view 0072e0f0 and its blur chain (five small scenes), 00710482 before adding the view to
// the scenery walk. Off is +1.3 fps in Medium races at equal traffic (runs mrefl, mrefl2, mrefl3 against seven
// plain ones, 2027-01-01); the road keeps its normal map and the headlight beam (shader detail 2; shots hl_on /
// hl_off), only the faint mirror picture of lights on the road is gone.
void roadReflectionPresent(win32::WinApplication* app)
{
    static pf::LazyBool s_game;
    static bool s_logged = false;
    if (s_game.get("road_reflection", true))
        return;
    const x86::reg32 level = app->getMemory<x86::reg32>(0x00a65358);
    if (level == 0)
        return;
    if (!s_logged)
        pf::logInfo("road_reflection: g_RoadReflectionEnable %u -> 0 (setting road_reflection)", unsigned(level));
    s_logged = true;
    app->getMemory<x86::reg32>(0x00a65358) = 0;
}

// Setting racing_resolution, live: a fixed size (640x480, 960x544) keeps the Video menu's option at 0, so a change
// there does nothing. debug_resolution_at=FRAME:INDEX (test) sets the option and the video-change request at that
// Present, as the Video menu's Accept does (004bd11f, 004bd100); the main loop then resets the device (00731211).
void racingResolutionPresent(win32::WinApplication* app)
{
    static uint32_t s_testFrame = 0, s_testIndex = 0;
    static bool s_parsed = false;
    if (!s_parsed)
    {
        s_parsed = true;
        const std::string spec = pf::Config::getString("debug_resolution_at", "");
        const size_t colon = spec.find(':');
        if (colon != std::string::npos)
        {
            s_testFrame = uint32_t(strtoul(spec.substr(0, colon).c_str(), nullptr, 10));
            s_testIndex = uint32_t(strtoul(spec.substr(colon + 1).c_str(), nullptr, 10));
        }
    }
    const x86::reg32 option = app->getMemory<x86::reg32>(nfsc::RacingResolutionOption);
    if (s_testFrame && nfsc::g_presentedFrames == s_testFrame)
    {
        app->getMemory<x86::reg32>(nfsc::RacingResolutionOption) = s_testIndex;
        app->getMemory<uint8_t>(nfsc::VideoChangeRequest) = 1;
        pf::logInfo("racing_resolution: test, option %u and the video-change request set at frame %u",
                    unsigned(s_testIndex), unsigned(s_testFrame));
        return;
    }
    if (nfsc::racingResolutionMode() != nfsc::RacingManual && option != 0)
    {
        pf::logInfo("racing_resolution: the Video menu chose option %u: kept at the fixed size (setting)",
                    unsigned(option));
        app->getMemory<x86::reg32>(nfsc::RacingResolutionOption) = 0;
    }
}

// Setting shader_detail=vita (default game since the port draws level 2: cworldrf), live: the start-up clamp of g_ShaderDetailLevel (registry, below) did not
// cover the Video menu: choosing Medium/High there set level 2 at once and the headlight beam was gone until the next
// start (user report, 0.4.0 test). The level lives at [0xa63e60]; its setter 007111c0 (cdecl, level) stores it and
// re-selects the techniques (0073e7e0), so a level above 1 is set back to 1 through it.
void shaderDetailPresent(win32::WinApplication* app, x86::CPU& cpu)
{
    static const bool s_vita = std::string(pf::Config::getString("shader_detail", "game")) != "game";
    // debug_shader_detail_at=N (test): at Present N the game's setter picks level 2, as the Video menu's Medium/High.
    static const uint32_t s_testAt = uint32_t(std::max(0, pf::Config::getInt("debug_shader_detail_at", 0)));
    const auto setLevel = [&](x86::reg32 value) {
        const x86::reg32 eax = cpu.eax, ecx = cpu.ecx, edx = cpu.edx;
        cpu.esp -= 8;
        app->getMemory<x86::reg32>(cpu.esp + 0) = 0x007111c0;
        app->getMemory<x86::reg32>(cpu.esp + 4) = value;
        app->dynamic_call(0x007111c0, cpu);
        cpu.esp += 4;
        cpu.eax = eax;
        cpu.ecx = ecx;
        cpu.edx = edx;
    };
    if (s_testAt && nfsc::g_presentedFrames == s_testAt)
    {
        setLevel(2);
        pf::logInfo("shader_detail: test, level 2 set at frame %u", unsigned(s_testAt));
        return;
    }
    const x86::reg32 level = app->getMemory<x86::reg32>(0x00a63e60);
    if (!s_vita || level <= 1)
        return;
    setLevel(1);
    pf::logInfo("shader_detail: the game set shader detail %u (Video menu): back to 1, which keeps the headlights",
                unsigned(level));
}

// Setting pool_log (diagnostic, seconds, default 0 = off): every N s, the free lists of the game's bMalloc pools
// (table 0xa84c20, 00470d80; free list at pool + 4: [node] next, [node + 8] size, as 00476560 walks it). The audio
// pool is pool [0xa59958] (0051f7c1), [0xa8c2c0] bytes: how much of its 32 MB the sound banks really take, to size
// audio_pool_kb (guest memory for the city section's 74 MB load buffer, run 253).
// pool_log, the track part: the track streamer plans against pool 7 (007a7147: 004750c0(7), bytes free), which is not
// in the table 0xa84c20 but an entry of the override table ([0xa84b24 + 7 * 16]: +8 base, +0xc size, +0x18 the free
// call). Asked through the game's own call once a frame on the bot's path; pool [0xa7974c] is the CAR part.
x86::reg32 s_trackFree = 0, s_trackLow = 0xffffffffu, s_trackOther = 0, s_trackOtherLow = 0xffffffffu, s_trackReads = 0;
void trackPoolSample(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyInt setting;
    if (setting.get("pool_log", 0) <= 0 || !rc::ld32(0x00a84b24 + 7 * 16))
        return;
    const x86::reg32 eax = cpu.eax, ecx = cpu.ecx, edx = cpu.edx;
    GuestCall g{app, cpu, (cpu.esp - 0x200) & ~0xfu};
    s_trackFree = g.call(0x004750c0, 0, {7});
    s_trackOther = g.call(0x004750f0, 0, {7});
    s_trackLow = std::min(s_trackLow, s_trackFree);
    s_trackOtherLow = std::min(s_trackOtherLow, s_trackOther);
    ++s_trackReads;
    cpu.eax = eax;
    cpu.ecx = ecx;
    cpu.edx = edx;
}

void poolLogPresent(win32::WinApplication* app)
{
    static pf::LazyInt s_every_setting;
    const uint64_t s_every = uint64_t(std::max(0, s_every_setting.get("pool_log", 0))) * 1000000u;
    static uint64_t s_next = 0;
    if (!s_every)
        return;
    const auto word = [](x86::reg32 address) {
        x86::reg32 value = 0;
        if (win32::MemMap::isGuestRange(address, 4))
            memcpy(&value, win32::g_guestBase + address, 4);
        return value;
    };
    // The car part (pool id [0xa7974c], stream_subpool_kb) is read every frame: its lowest free figure between two
    // lines. The track part is pool 7 (trackPoolSample above).
    static x86::reg32 s_low = 0xffffffffu, s_lowLargest = 0, s_lowest = 0xffffffffu;
    static uint32_t s_reads = 0;
    const x86::reg32 streamId = word(0x00a7974c), streamPool = streamId < 64 ? word(0x00a84c20 + streamId * 4) : 0;
    x86::reg32 streamFree = 0, streamLargest = 0, streamBlocks = 0;
    if (streamPool)
    {
        for (x86::reg32 node = word(streamPool + 4); node && node != streamPool + 4 && streamBlocks < 4000; node = word(node))
        {
            const x86::reg32 size = word(node + 8);
            streamLargest = std::max(streamLargest, size);
            streamFree += size;
            ++streamBlocks;
        }
        if (streamFree < s_low)
            s_low = streamFree, s_lowLargest = streamLargest;
        s_lowest = std::min(s_lowest, streamFree);
        ++s_reads;
    }
    // The track streamer's own sums (0xb70650; 007a43a0 returns [+0x734] - [+0x738], recomputed by 007a2700 when its
    // section table changed): what it holds against what it wants, as it stood at each frame.
    static x86::reg32 s_wantHigh = 0;
    s_wantHigh = std::max(s_wantHigh, word(0x00b70650 + 0x738));
    // [+0x208]: the room 007a7060 found left after everything it wants (free of pool 7 - still to load - given up +
    // what it could still unload), written at 007a7218 each time it plans.
    static int32_t s_roomLow = 0x7fffffff;
    s_roomLow = std::min(s_roomLow, int32_t(word(0x00b70650 + 0x208)));
    const uint64_t now = sceKernelGetProcessTimeWide();
    if (now < s_next)
        return;
    s_next = now + s_every;
    const x86::reg32 audioPool = word(0x00a59958);
    char line[512];
    int length = 0;
    for (x86::reg32 n = 0; n < 16; ++n)
    {
        const x86::reg32 pool = word(0x00a84c20 + n * 4);
        if (!pool)
            continue;
        x86::reg32 largest = 0, total = 0, count = 0;
        for (x86::reg32 node = word(pool + 4); node && node != pool + 4 && count < 100000; node = word(node))
        {
            const x86::reg32 size = word(node + 8);
            largest = std::max(largest, size);
            total += size;
            ++count;
        }
        // +0x40: 004758e0 fills each freed block (0xeeeeeeee or a pattern) when this byte is set.
        length += snprintf(line + length, sizeof(line) - size_t(length), " %u%s: %u KB free (%u, largest %u KB, fill %u);",
                           unsigned(n), n == audioPool ? " audio" : "", unsigned(total / 1024), unsigned(count),
                           unsigned(largest / 1024), unsigned(word(pool + 0x40) & 0xff));
        if (length >= int(sizeof(line)) - 64)
            break;
    }
    pf::logInfo("pool_log: audio pool %u KB; [a85384] %u [a4e298] %u; pools%s", unsigned(word(0x00a8c2c0) / 1024),
                unsigned(word(0x00a85384)), unsigned(word(0x00a4e298)), line);
    if (streamPool)
        pf::logInfo("pool_log: car pool %u: %u KB free in %u blocks, largest %u KB; lowest since the last line %u KB "
                    "(largest then %u KB, %u reads); lowest so far %u KB; game flow %u; streamer +0x734 %u KB, +0x738 %u "
                    "KB (highest %u KB), not loaded %u sections / %u KB; streamer's room +0x208 %d KB (lowest %d KB)",
                    unsigned(streamId),
                    unsigned(streamFree / 1024), unsigned(streamBlocks), unsigned(streamLargest / 1024),
                    unsigned(s_low / 1024), unsigned(s_lowLargest / 1024), unsigned(s_reads), unsigned(s_lowest / 1024),
                    unsigned(word(0x00a99bbc)), unsigned(word(0x00b70650 + 0x734) / 1024),
                    unsigned(word(0x00b70650 + 0x738) / 1024), unsigned(s_wantHigh / 1024),
                    unsigned(word(0x00b70650 + 0x214)), unsigned(word(0x00b70650 + 0x210) / 1024),
                    int(int32_t(word(0x00b70650 + 0x208)) / 1024), int(s_roomLow / 1024));
    s_wantHigh = 0;
    s_roomLow = 0x7fffffff;
    if (const x86::reg32 info = word(0x00a84b24 + 7 * 16))
    {
        pf::logInfo("pool_log: track pool 7: base %08x, %u KB; free %u KB (lowest since the last line %u KB), 004750f0(7) "
                    "%u KB (lowest %u KB), %u reads", unsigned(word(info + 8)), unsigned(word(info + 0xc) / 1024),
                    unsigned(s_trackFree / 1024), unsigned(s_trackLow / 1024), unsigned(s_trackOther / 1024),
                    unsigned(s_trackOtherLow / 1024), unsigned(s_trackReads));
        s_trackLow = s_trackOtherLow = 0xffffffffu;
        s_trackReads = 0;
        win32::MemMap::logMap("pool_log", false);
    }
    s_low = 0xffffffffu;
    s_lowLargest = 0;
    s_reads = 0;
}

// Setting pool_fill (default on = the game): the game's free 004758e0 fills every freed block with 0xeeeeeeee (rep stosd at
// 004759d6) when the pool's byte +0x40 is set; run 318: set in 8 of the 9 pools (pool_log "fill 1"). The fill is
// a debug aid nothing reads back; 004758e0 was the hottest game function (3 % of samples, run 315), but off measured no
// gain (runs 319 / 320 vs 316-318), so the game's behaviour stays the default. Off clears the
// byte in every pool at each Present (pools made later get it cleared at the next one).
void poolFillPresent(win32::WinApplication* app)
{
    static pf::LazyBool s_fill_setting;
    const bool s_fill = s_fill_setting.get("pool_fill", true);
    if (s_fill)
        return;
    for (x86::reg32 n = 0; n < 16; ++n)
    {
        const x86::reg32 pool = app->getMemory<x86::reg32>(0x00a84c20 + n * 4);
        if (pool && win32::MemMap::isGuestRange(pool + 0x40, 1))
            app->getMemory<uint8_t>(pool + 0x40) = 0;
    }
}

// Setting timeline (tools/timeline.py): recording starts timeline_delay seconds (default 20) into the first race
// (game flow state 6) and is written once when full or after timeline_seconds. Needs timing_log=on for the GPU,
// render thread and critical section hold spans.
void timelinePresent(win32::WinApplication* app)
{
    if (!pf::timeline::enabled())
        return;
    static uint32_t s_racingSince = 0;
    if (!pf::timeline::recording())
    {
        static const bool s_atBoot = pf::Config::getString("timeline_start", "race") == std::string("boot");
        if (s_atBoot || app->getMemory<uint32_t>(0x00a99bbc) == 6)
        {
            const uint32_t now = pf::ticksUsLow();
            if (!s_racingSince)
                s_racingSince = now | 1u;
            static const uint32_t s_delayUs = uint32_t(pf::Config::getInt("timeline_delay", 20)) * 1000000u;
            if (now - s_racingSince >= s_delayUs)
                pf::timeline::start();
        }
        else
            s_racingSince = 0;
    }
    pf::timeline::span(pf::timeline::KindPresent, pf::ticksUsLow(), pf::ticksUsLow(), nfsc::g_presentedFrames);
    pf::timeline::poll();
}

// The Video menu's World Detail [0xa65370] (0-3; 007110c0 treats 2 and 3 alike) above 1 makes a race's textures need over
// 110 MB of graphics memory (level 1: 49 MB): the race load ended in "out of texture memory" and a call to address 0 (run
// r92 with a player's settings, 2026-12-28; hi_env2, 2026-12-15). Setting world_detail_max (default 1; 3 = the game's).
void worldDetailPresent()
{
    static pf::LazyInt s_max_setting;
    const int s_max = s_max_setting.get("world_detail_max", 1);
    const x86::reg32 level = rc::ld32(0x00a65370);
    if (s_max < 0 || level > 3 || level <= x86::reg32(s_max))
        return;
    rc::st32(0x00a65370, x86::reg32(s_max));
    static uint32_t s_logged = 0;
    if (s_logged++ < 10)
        pf::logInfo("video options: World Detail %u -> %d (setting world_detail_max)", unsigned(level), s_max);
}

// Setting sim_hz (default 30 since 2026-12-15, user drive test; 60 = the game): the rate of the fixed simulation steps. The sim service 00761150 runs
// floor(acc * [0x9ec0a8]) steps of [0x9ebb6c] seconds (max 8), and 0076ad60 makes each step's time from
// [0x9ebb6c]; nothing else reads either constant. At ~19 fps a 60 Hz sim runs ~3 steps per drawn frame (~3.6 ms
// each). Run 326 (30 Hz via debug_poke): 21.0 fps vs 18.1-19.5, normal game speed (user).
void simRatePresent(win32::WinApplication* app)
{
    static pf::LazyInt s_hz_setting;
    const int s_hz = s_hz_setting.get("sim_hz", 30);
    static bool s_done = false;
    if (s_done)
        return;
    s_done = true;
    if (s_hz == 60 || s_hz < 20 || s_hz > 120)
        return;
    app->getMemory<float>(0x009ec0a8) = float(s_hz);
    app->getMemory<float>(0x009ebb6c) = 1.0f / float(s_hz);
    // The step loop (00672f02) adds a step to the simulation clock from its own 1/60 copy (its only reader); left
    // at 1/60, that clock ran at half speed at 30 Hz (run 327, user: strange, slower after jumps).
    app->getMemory<float>(0x009db360) = 1.0f / float(s_hz);
    // The time scale's easing (slow-motion jumps) took the immediate 1/60 at 0076ad07: now [0x9ebb6c] (generate.py
    // PATCHES), the site run 328's slow jumps came from. The remaining 1/60 immediates FusionFix's SimRate also
    // changes are not needed: 00764a3f (constructor; 0076ad67 stores the step time every step) and the debug modes
    // 006b79df / fast forward ([0xa995d6]).
    // The engine's clutch / engaged RPM sync (EngineRacer, gain [0x00a63884] = 20.0, read only at 00700367 and
    // 00700594) pulls the RPM towards the wheels' by gain * step / engine inertia each step: at 30 Hz that factor
    // passes 1 on light-flywheel cars and the RPM overshoots every step (the user's odd throttle at 30 Hz, run of
    // 2026-12-09; site found in a fork's change list, own implementation). The gain is set so that one long step
    // pulls as far as the 60 Hz steps it replaces would (1 - (1 - f)^n) for an engine of inertia sim_sync_inertia_pct / 100.
    if (s_hz < 60)
    {
        const double inertia = pf::Config::getInt("sim_sync_inertia_pct", 50) / 100.0;
        const double f60 = 20.0 / 60.0 / inertia;
        const double steps = 60.0 / s_hz;
        double gain = 20.0;
        if (f60 < 1.0)
            gain = (1.0 - std::pow(1.0 - f60, steps)) * inertia * s_hz;
        app->getMemory<float>(0x00a63884) = float(gain);
        pf::logInfo("sim_hz: simulation steps at %d Hz (game: 60), engine RPM sync gain %.2f (game: 20.00)", s_hz,
                    gain);
        return;
    }
    pf::logInfo("sim_hz: simulation steps at %d Hz (game: 60)", s_hz);
}

// The open front-end screens (FEng packages), walked as cFEng::IsPackageInControl 00572350 does: cFEng * at
// [0xa97a78], engine = [cFEng], first package [engine + 0xd8 + 0xc], next +8, name (char *) +0xc, in control when
// +0x20 is set. The screen in control decides where the pad's mouse pointer works: in the front end (game flow
// [0xa99bbc] = 3) and, while playing, when a map or menu is in control; never while driving with only the HUD.
// Setting fe_log (default on): logs the screens whenever they change.
void textEntryPresent(win32::WinApplication* app, const std::string& screen, const std::string& loaded);

bool menuScreen(const std::string& name)
{
    static const char* const Menus[] = { "WorldMap", "Pause", "Dialog", "Options", "Sms", "Jukebox", "Controller",
                                         "Keyboard", "MC_", "PostRace", "PostPursuit", "PostStages", "Busted",
                                         "GameOver", "GameWon", "RewardCard", "BonusCards", "BossDefeated" };
    for (const char* m : Menus)
        if (name.find(m) != std::string::npos)
            return true;
    return false;
}

// Setting fe_bot (development, test runs without anyone at the Vita): rules "SCREEN=STEPS" separated by ',', where
// SCREEN is a substring of the front-end package in control (the one fe_log marks with '*') or "@N" for game flow N
// with any screen, and STEPS button names (as auto_input: cross circle square triangle l r select start up down left
// right) separated by ' ', each tapped for 0.15 s, one every fe_bot_step_ms (default 600). After the last step the
// rule waits fe_bot_wait_ms (default 2500) and starts again while the same screen stays in control. The first
// matching rule wins. Example: "FeDialog=cross,SMS=circle,FePostRace=cross".
struct BotRule
{
    std::string screen;
    std::vector<uint32_t> steps;
};

std::vector<BotRule> loadBotRules()
{
    std::vector<BotRule> rules;
    const std::string text = pf::Config::getString("fe_bot", "");
    size_t at = 0;
    while (at < text.size())
    {
        size_t end = text.find(',', at);
        if (end == std::string::npos)
            end = text.size();
        const std::string one = text.substr(at, end - at);
        at = end + 1;
        const size_t eq = one.find('=');
        if (eq == std::string::npos)
            continue;
        BotRule rule;
        rule.screen = one.substr(0, eq);
        const std::string steps = one.substr(eq + 1) + " ";
        size_t p = 0;
        while (p < steps.size())
        {
            const size_t q = steps.find(' ', p);
            const std::string n = steps.substr(p, q - p);
            p = q + 1;
            if (n.empty())
                continue;
            static const struct { const char* name; win32::controls::Input input; } names[] = {
                { "cross", win32::controls::Cross }, { "circle", win32::controls::Circle },
                { "square", win32::controls::Square }, { "triangle", win32::controls::Triangle },
                { "l", win32::controls::L }, { "r", win32::controls::R }, { "select", win32::controls::Select },
                { "start", win32::controls::Start }, { "up", win32::controls::DpadUp },
                { "down", win32::controls::DpadDown }, { "left", win32::controls::DpadLeft },
                { "right", win32::controls::DpadRight } };
            uint32_t mask = 0;
            // "NAMEv": the button pressed once per visit of this key so far (1 on the first visit, 2 on the
            // second...): the world map's quick list walks one race further each time ("FeWorldMapQuickList=rightv
            // cross").
            const bool perVisit = n.size() > 1 && n.back() == 'v' && n != "v";
            const std::string base = perVisit ? n.substr(0, n.size() - 1) : n;
            for (const auto& e : names)
                if (base == e.name)
                    mask = win32::controls::bit(e.input) | (perVisit ? 0x40000000u : 0u);
            if (n == "shot")
                mask = 0x80000000u;     // a screenshot instead of a button
            // Left stick pushed fully: bits 24-27 = 1 + (stick index * 2 + negative).
            if (n == "sleft") mask = 1u << 24;
            if (n == "sright") mask = 2u << 24;
            if (n == "sup") mask = 3u << 24;
            if (n == "sdown") mask = 4u << 24;
            if (n == "wait" || mask)
                rule.steps.push_back(mask);
            else
                pf::logError("fe_bot: unknown button '%s' in rule '%s'", n.c_str(), one.c_str());
        }
        if (!rule.screen.empty() && !rule.steps.empty())
            rules.push_back(rule);
    }
    if (!rules.empty())
        pf::logInfo("fe_bot: %u rules", unsigned(rules.size()));
    return rules;
}

// Rule keys: a substring of the package in control, "@N" (game flow N), "@roam", or "A/B": A in control while a
// package containing B is also loaded (the hire question on the crew page: FeDialog/FeCrewManagement). The first
// matching rule in fe_bot order wins.
void feBotPresent(const std::string& control, const std::string& loaded, unsigned flow, bool roam)
{
    static const std::vector<BotRule> rules = loadBotRules();
    if (rules.empty())
        return;
    // bot_qr_filter=N (test only): the Quick Race list's race-type filter. The list (FeWorldMapQuickList, screen object
    // [0xa977f4]) copies it from 0x00a5ec74 when it opens (005ce2d3 -> [list + 0xd8]) and writes it back when it closes
    // (005ce47f); -1 = All Available Races, 0..16 race types, R1/L1 step through the non-empty ones (005c9af0 /
    // 005c9b50). It is kept between runs in some way, so counting R1 presses is unreliable: while the list is not
    // loaded the setting is written to 0x00a5ec74.
    static const int qrFilter = pf::Config::getInt("bot_qr_filter", -2);
    if (qrFilter >= -1 && qrFilter <= 16)
    {
        static bool s_listLoaded = false;
        const bool listLoaded = loaded.find("FeWorldMapQuickList") != std::string::npos;
        // bot_qr_event=N (test only): the list's selected entry (an index), kept beside the filter in 0x00a5ec78 (copied to
        // [list + 0xe0] at 005ce2da, written back from 005c9bb0's result at 005caea6; -1 = none). Without it the list
        // opens on a different event from run to run, so two runs are not the same race.
        static const int qrEvent = pf::Config::getInt("bot_qr_event", -2);
        static int32_t s_eventBefore = -2;
        if (!listLoaded)
        {
            rc::st32(0x00a5ec74, x86::reg32(qrFilter));
            s_eventBefore = int32_t(rc::ld32(0x00a5ec78));
            if (qrEvent >= -1)
                rc::st32(0x00a5ec78, x86::reg32(qrEvent));
        }
        else if (!s_listLoaded)
            pf::logInfo("bot_qr_filter: list opened with filter %d, entry %d (the game's own: %d)",
                        int32_t(rc::ld32(0x00a5ec74)), int32_t(rc::ld32(0x00a5ec78)), int(s_eventBefore));
        else if (rc::ld32(0x00a977f4))
        {
            // The event under the cursor while the list is open (logged when it changes).
            static uint32_t s_last = 0xfffffffe;
            const uint32_t now = rc::ld32(rc::ld32(0x00a977f4) + 0xe0);
            if (now != s_last)
                pf::logInfo("bot_qr_filter: list cursor on entry %d", int32_t(now));
            s_last = now;
        }
        s_listLoaded = listLoaded;
    }
    // fe_bot_shot_s=N: also a screenshot every N seconds (0 = off).
    static const uint64_t shotUs = uint64_t(std::max(0, pf::Config::getInt("fe_bot_shot_s", 0))) * 1000000;
    static uint64_t s_nextShot = 0;
    if (shotUs && sceKernelGetProcessTimeWide() >= s_nextShot)
    {
        s_nextShot = sceKernelGetProcessTimeWide() + shotUs;
        pf::gxm::requestScreenshot();
        pf::logInfo("fe_bot: timed screenshot (game flow %u, screen '%s')", flow, control.c_str());
    }
    static const uint64_t stepUs = uint64_t(std::max(100, pf::Config::getInt("fe_bot_step_ms", 600))) * 1000;
    static const uint64_t waitUs = uint64_t(std::max(0, pf::Config::getInt("fe_bot_wait_ms", 2500))) * 1000;
    static int s_rule = -1;
    static size_t s_step = 0;
    static uint64_t s_next = 0, s_release = 0;
    static std::string s_screen;
    static bool s_shot = false;
    const uint64_t now = sceKernelGetProcessTimeWide();
    int match = -1;
    const std::string flowKey = "@" + std::to_string(flow);
    for (size_t i = 0; i < rules.size() && match < 0; ++i)
    {
        const std::string& key = rules[i].screen;
        const size_t slash = key.find('/');
        const std::string inControl = slash == std::string::npos ? key : key.substr(0, slash);
        if (key == "@roam" ? roam : key[0] == '@' ? key == flowKey
                : (!control.empty() && control.find(inControl) != std::string::npos
                   && (slash == std::string::npos || loaded.find(key.substr(slash + 1)) != std::string::npos)))
            match = int(i);
    }
    const std::string screen = match < 0 ? std::string() : (rules[match].screen[0] == '@' ? rules[match].screen : control);
    // A key given more than once: its rules are used in turn on each new visit, the last one from then on (the crew
    // page: "FeCrewManagement=cross" hires, then "FeCrewManagement=circle" leaves).
    static int s_variant = -1;
    static std::vector<unsigned> s_visits(rules.size(), 0);
    static std::vector<uint32_t> s_steps;   // the variant's steps, "NAMEv" expanded
    if (match != s_rule || screen != s_screen)
    {
        s_rule = match;
        s_screen = screen;
        s_variant = match;
        if (match >= 0)
        {
            std::vector<int> same;
            for (size_t i = 0; i < rules.size(); ++i)
                if (rules[i].screen == rules[match].screen)
                    same.push_back(int(i));
            s_variant = same[std::min<size_t>(s_visits[match]++, same.size() - 1)];
        }
        s_steps.clear();
        if (s_variant >= 0)
            for (const uint32_t st : rules[s_variant].steps)
                for (unsigned k = 0; k < ((st & 0x40000000u) ? s_visits[match] : 1u); ++k)
                    s_steps.push_back(st & ~0x40000000u);
        s_step = 0;
        s_next = now + stepUs;      // let the screen settle first
        s_release = 0;
        win32::controls::setBotInputs(0);
        win32::controls::setBotStick(-1, 0.0f);
        if (match >= 0)
            pf::logInfo("fe_bot: screen '%s' (game flow %u): rule '%s'", control.c_str(), flow,
                        rules[match].screen.c_str());
        s_shot = match >= 0;
        return;
    }
    if (s_release && now >= s_release)
    {
        win32::controls::setBotInputs(0);
        win32::controls::setBotStick(-1, 0.0f);
        s_release = 0;
    }
    if (match < 0 || now < s_next)
        return;
    if (s_shot)
    {
        s_shot = false;
        pf::gxm::requestScreenshot();     // what the bot is about to answer (frame number in the log)
        pf::logInfo("fe_bot: screenshot of '%s' at frame %u", control.c_str(), unsigned(nfsc::g_presentedFrames));
    }
    const std::vector<uint32_t>& steps = s_steps;
    if (steps.empty())
        return;
    if (steps[s_step] & 0x80000000u)
    {
        pf::gxm::requestScreenshot();
        pf::logInfo("fe_bot: screenshot step in '%s'", control.c_str());
    }
    const uint32_t stick = (steps[s_step] >> 24) & 0xf;
    if (stick)
        win32::controls::setBotStick(int((stick - 1) / 2), (stick - 1) % 2 ? 1.0f : -1.0f);
    win32::controls::setBotInputs(steps[s_step] & 0x00ffffffu);
    static const uint64_t holdUs = uint64_t(std::max(30, pf::Config::getInt("fe_bot_hold_ms", 150))) * 1000;
    s_release = now + holdUs;
    if (++s_step >= steps.size())
    {
        s_step = 0;
        s_next = now + stepUs + waitUs;
    }
    else
        s_next = now + stepUs;
}

void feLogPresent(win32::WinApplication* app)
{
    static pf::LazyBool s_on_setting;
    const bool s_on = s_on_setting.get("fe_log", true);
    static std::string s_last;
    const auto word = [app](x86::reg32 address) -> x86::reg32
    { return win32::MemMap::isGuestRange(address, 4) ? x86::reg32(app->getMemory<x86::reg32>(address)) : 0u; };
    const x86::reg32 feng = word(0x00a97a78);
    std::string names;
    bool menu = word(0x00a99bbc) == 3;
    bool map = false;
    std::string control;
    const x86::reg32 engine = feng ? word(feng) : 0;
    bool controlFound = false;
    for (x86::reg32 pkg = engine ? word(engine + 0xd8 + 0xc) : 0, n = 0; pkg && n < 32; pkg = word(pkg + 8), ++n)
    {
        const x86::reg32 name = word(pkg + 0xc);
        std::string one;
        for (x86::reg32 i = 0; name && i < 48 && win32::MemMap::isGuestRange(name + i, 1); ++i)
        {
            const char c = char(x86::reg8(app->getMemory<x86::reg8>(name + i)));
            if (!c)
                break;
            one += c;
        }
        const bool inControl = !controlFound && word(pkg + 0x20) != 0;
        controlFound = controlFound || inControl;
        if (inControl)
            control = one;
        menu = menu || (inControl && menuScreen(one));
        map = map || (inControl && one.find("WorldMap") != std::string::npos);
        if (!names.empty())
            names += ' ';
        names += inControl ? "*" + one : one;
    }
    textEntryPresent(app, control, names);
    s_screenInControl = !control.empty();
    {
        // "@roam" rules: game flow 6, no screen in control and no race parameters in the race status
        // ([[0xa98284] + 0x6a1c], null outside races: STATUS run 135).
        const x86::reg32 status = word(0x00a98284);
        const x86::reg32 race = status ? word(status + 0x6a1c) : 0;
        static x86::reg32 s_race = 1;
        if (word(0x00a99bbc) == 6 && race != s_race)
        {
            s_race = race;
            pf::logInfo("fe_bot: race parameters %08x", unsigned(race));
        }
        s_roam = word(0x00a99bbc) == 6 && control.empty() && !race;
        s_world = word(0x00a99bbc) == 6 && control.empty();
        feBotPresent(control, names, unsigned(word(0x00a99bbc)), s_roam);
    }
    win32::Gamepad::setPointerEnabled(menu || map);
    win32::Gamepad::setMapScreen(map);
    // Once: the front-end manager 0xa604b8 (00570230), whose virtual +4 takes WM_CHAR (00712219): where typed text
    // goes, to find the name-entry dialog.
    static bool s_vtableLogged = false;
    if (!s_vtableLogged && word(0x00a604b8))
    {
        s_vtableLogged = true;
        const x86::reg32 vt = word(0x00a604b8);
        pf::logInfo("fe: manager 0xa604b8 vtable %08x, OnChar %08x", unsigned(vt), unsigned(word(vt + 4)));
    }
    if (s_on && names != s_last)
    {
        s_last = names;
        pf::logInfo("fe: screens (game flow %u): %s", unsigned(word(0x00a99bbc)), names.empty() ? "(none)" : names.c_str());
    }
}

// Setting text_entry (default console since 2026-12-14; vita: the Vita keyboard): console opens the console builds' on-screen keyboard (Keyboard.fng, in
// FRONTB2.BUN; dead code on the PC) where the Vita keyboard opened. 00849dc0 (never called on the PC: not translated,
// so its stores are done here) keeps its arguments in 0xbbab44..58 and sets 0xbbab5c; the screen's constructor
// 0085dd60 (factory 0xa5e448 "Keyboard.fng") makes a new edit object in the manager 0xa604b8 through 005c51b0 with
// them: max length 0xbbab50, type 0xbbab4c, text 0xbbab54 (the PC dialog 005c5330 passes the same from its request
// [0xa97b18] +0x20, +0x24, +8). Its handler 0085de20: PAD_START with text accepts (005a00b0: message 0xda5b8712 to
// every package, as the PC's Enter), PAD_BACK cancels (005a0030) unless 0xbbab48 is -1, 0xc1a6f000 deletes a
// character (no package or code sends it on the PC), a button's 0x0c407210 types its character. The screen is pushed
// as the FeDialog code (005c58b0) pushes its package: cFEng [[0xa97a78]] 005f71c0(name, 00584160()).
// Pad: d-pad / stick and Cross as in every menu, Start accepts. Circle deletes the last character, or cancels when
// the text is empty (queued with 00598540: 0xc1a6f000, or PAD_BACK with 0xbbab48 = 0). Its own binding (Back, row
// 38 of the pad table) is lifted while the keyboard is open, so the game's PAD_BACK never races these.
// Nothing in Keyboard.fng pops it: after Done on the profile dialog FeDialog's answer to 0xda5b8712 happens to,
// but on FEPCOnlineLogin ("Choose your crew name") the keyboard stayed on top with the field gone and every input
// dead (run kb8, 2026-12-19). When the field closes and Keyboard.fng is still the screen in control
// KeyboardPopFrames Presents later, it is popped as the game pops packages (cFEng 005f71e0, called in a loop at
// 00584113: package command 1 = pop the top one).
const int KeyboardPopFrames = 10;
bool s_consoleKeyboardOpen = false;   // textEntryPresent: push the keyboard at the next Present
bool s_consoleKeyboard = false;       // the keyboard was pushed for the current field
int  s_keyboardPopWait = 0;           // Presents left before a left-over Keyboard.fng is popped
bool s_keyboardPop = false;           // consoleKeyboardPresent: pop the top package (Keyboard.fng)
// Keyboard.fng's subtitle (text object 0x59c69891 in FRONTB2.BUN) carries the language string 0x9bab6a1f, "*CHOOSE
// YOUR CREW NAME*": right for the console builds' use of the screen, wrong for the profile name and the online login
// here. The setup 00849e70 replaces it only when the opener passes a text in [0xbbab58] (0084a03d: 005a0910 with
// "%s", then the script SHOW on 0xeb8b1e5a); the port passed none. Emptying the text once the screen was up did not
// hold (run kbfix1: the scrambling reveal went on towards the old text), so the port passes an empty text, as a
// console caller would pass its own. Setting keyboard_subtitle=game keeps the game's line.
// (0x42adb44c, set to 0xfd5dc341 there, is the title "*KEYBOARD*".)
bool consoleKeyboardSubtitle()
{
    static const bool s_empty = std::string(pf::Config::getString("keyboard_subtitle", "off")) != "game";
    return s_empty;
}

bool consoleTextEntry()
{
    static const bool s_console = std::string(pf::Config::getString("text_entry", "console")) == "console";
    return s_console;
}

void consoleKeyboardPresent(win32::WinApplication* app, x86::CPU& cpu)
{
    const x86::reg32 KeyboardName = 0x009cfcf4, Manager = 0x00a604b8, MsgDelete = 0xc1a6f000, PadBack = 0x911ab364;
    const x86::reg32 BackRow = 0x00a98704 + 38 * 8;   // pad table row 38 (Back): triples, port 0 primary at +24
    static uint32_t s_previous = 0;
    static x86::reg32 s_backBinding[3] = {};
    static bool s_backLifted = false;
    const auto backTriple = [] { const x86::reg32 rows = rc::ld32(BackRow); return rows ? rows + 2 * 12 : 0; };
    if (s_keyboardPop)
    {
        s_keyboardPop = false;
        const x86::reg32 fe = rc::ld32(0x00a97a78);
        if (fe && !s_consoleKeyboardOpen && !s_consoleKeyboard && !rc::ld8(0x00bbab5c))
        {
            const x86::reg32 eax = cpu.eax, ecx = cpu.ecx, edx = cpu.edx;
            GuestCall g{app, cpu, (cpu.esp - 0x200) & ~0xfu};
            g.call(0x005f71e0, rc::ld32(fe), {});
            cpu.eax = eax;
            cpu.ecx = ecx;
            cpu.edx = edx;
            pf::logInfo("fe: console keyboard left on screen after its field closed: popped");
        }
    }
    if (!s_consoleKeyboardOpen && !s_consoleKeyboard)
    {
        if (s_backLifted)
        {
            if (const x86::reg32 at = backTriple())
                for (int k = 0; k < 3; ++k)
                    app->getMemory<x86::reg32>(at + 4 * k) = s_backBinding[k];
            s_backLifted = false;
            nfsc::g_padBackLifted = false;
        }
        return;
    }
    const uint32_t inputs = win32::controls::readPad().inputs;
    const uint32_t pressed = inputs & ~s_previous;
    s_previous = inputs;
    const x86::reg32 eax = cpu.eax, ecx = cpu.ecx, edx = cpu.edx;
    GuestCall g{app, cpu, (cpu.esp - 0x200) & ~0xfu};
    const x86::reg32 fe = rc::ld32(0x00a97a78);
    if (s_consoleKeyboardOpen && fe)
    {
        s_consoleKeyboardOpen = false;
        s_consoleKeyboard = true;
        const x86::reg32 request = rc::ld32(0x00a97b18), edit = rc::ld32(Manager + 0x27c);
        x86::reg32 maxLength = request ? rc::ld32(request + 0x20) : rc::ld32(edit + 0x10);
        const x86::reg32 type = request ? rc::ld32(request + 0x24) : 0;
        const x86::reg32 text = request ? rc::ld32(request + 8) : 0;
        app->getMemory<x86::reg32>(0x00bbab44) = 0;
        app->getMemory<x86::reg32>(0x00bbab48) = 0xffffffffu;   // no Back: Circle deletes
        app->getMemory<x86::reg32>(0x00bbab50) = maxLength;
        app->getMemory<x86::reg32>(0x00bbab4c) = type;
        app->getMemory<x86::reg32>(0x00bbab54) = text;
        // The subtitle text the screen's setup puts in place of "*CHOOSE YOUR CREW NAME*" (see consoleKeyboardSubtitle):
        // an empty one (the end of "%s" at 0x9c6b80).
        app->getMemory<x86::reg32>(0x00bbab58) = consoleKeyboardSubtitle() ? 0x009c6b82u : 0u;
        app->getMemory<uint8_t>(0x00bbab5c) = 1;
        const x86::reg32 mask = g.call(0x00584160, fe, {});
        g.call(0x005f71c0, rc::ld32(fe), {KeyboardName, mask});
        pf::logInfo("fe: console keyboard pushed (request %08x: at most %u characters, type %u, controller mask %u)",
                    unsigned(request), unsigned(maxLength), unsigned(type), unsigned(mask));
        s_previous = inputs;   // the press that opened the field does not type
        if (const x86::reg32 at = backTriple())
        {
            for (int k = 0; k < 3; ++k)
            {
                s_backBinding[k] = rc::ld32(at + 4 * k);
                app->getMemory<x86::reg32>(at + 4 * k) = 0;
            }
            s_backLifted = true;
            nfsc::g_padBackLifted = true;
        }
    }
    else if (s_consoleKeyboard && fe && rc::ld8(0x00bbab5c))
    {
        using namespace win32::controls;
        if (pressed & bit(Circle))
        {
            const x86::reg32 edit = rc::ld32(Manager + 0x27c), text = edit ? rc::ld32(edit + 8) : 0;
            const bool empty = !text || !win32::MemMap::isGuestRange(text, 2) || x86::reg16(app->getMemory<x86::reg16>(text)) == 0;
            if (!empty)
                g.call(0x00598540, fe, {MsgDelete, KeyboardName, 0});
            else
            {
                app->getMemory<x86::reg32>(0x00bbab48) = 0;
                g.call(0x00598540, fe, {PadBack, KeyboardName, 0});
                pf::logInfo("fe: console keyboard cancelled (Circle on an empty field)");
            }
        }
    }
    cpu.eax = eax;
    cpu.ecx = ecx;
    cpu.edx = edx;
}

// Text entry: the front-end manager 0xa604b8 (00570230) sends WM_CHAR (00712219, OnChar 005c5260) to its edit
// object [+0x27c] while that is set and [+0x280] >= 0x1e; the edit object (append 005836c0) has the text as 16-bit
// characters at [+8], the longest text at [+0x10]. While a field is active, the Vita keyboard opens for it
// (Gamepad::editText) and types the result back as WM_CHAR, then Enter as a key press.
void textEntryPresent(win32::WinApplication* app, const std::string& screen, const std::string& loaded)
{
    static bool s_editing = false;
    const auto word = [app](x86::reg32 address) -> x86::reg32
    { return win32::MemMap::isGuestRange(address, 4) ? x86::reg32(app->getMemory<x86::reg32>(address)) : 0u; };
    x86::reg32 edit = word(0x00a604b8 + 0x27c);
    {
        // An edit whose screen has closed. A field's edit starts 30 frames before it takes the keys ([+0x280]); a
        // Cross on a field of the online login just as the screen is left (runs kbaccept, 2026-12-21: the user's
        // presses beside the bot's) leaves the edit in the manager with its screen gone. The keyboard then opened
        // over the main menu, wrote through the dead field (null writes at +0x1c / +0x64 / +0x68) and after its pop
        // the main menu was gone from the screen: no button did anything. Such an edit is dropped here, by clearing
        // the manager's two words: the game's own cancel 005a0030 runs a script on the edit's field object [+0x18],
        // which belongs to the closed screen. (The 0x28-byte edit object stays allocated.)
        static x86::reg32 s_bornEdit = 0;
        static std::string s_bornScreen;
        if (edit != s_bornEdit)
        {
            s_bornEdit = edit;
            s_bornScreen = screen;
        }
        else if (edit && s_bornScreen.empty())
            s_bornScreen = screen;
        // "Closed": another screen is in control and the edit's own is not among the loaded packages any more.
        if (edit && !s_consoleKeyboard && !s_consoleKeyboardOpen && !screen.empty() && !s_bornScreen.empty()
            && screen != s_bornScreen && screen != "Keyboard.fng" && loaded.find(s_bornScreen) == std::string::npos
            && win32::MemMap::isGuestRange(0x00a604b8 + 0x27c, 8))
        {
            pf::logInfo("fe: text edit %08x began on %s, which closed (now %s): dropped", unsigned(edit),
                        s_bornScreen.c_str(), screen.c_str());
            app->getMemory<x86::reg32>(0x00a604b8 + 0x27c) = 0;
            app->getMemory<x86::reg32>(0x00a604b8 + 0x280) = 0;
            edit = 0;
            s_bornEdit = 0;
            s_bornScreen.clear();
        }
    }
    const bool active = edit && x86::sreg32(word(0x00a604b8 + 0x280)) >= 0x1e;
    {
        // The states that decide who gets the buttons, logged when one changes (stuck menus after a text field).
        static x86::reg32 s_seenEdit = 0;
        static unsigned s_seenFlag = 0, s_seenLift = 0;
        static std::string s_seenScreen;
        const unsigned flag = win32::MemMap::isGuestRange(0x00bbab5c, 1) ? uint8_t(app->getMemory<uint8_t>(0x00bbab5c)) : 0u;
        const unsigned lift = nfsc::g_padBackLifted ? 1u : 0u;
        if (edit != s_seenEdit || flag != s_seenFlag || lift != s_seenLift || (edit && screen != s_seenScreen))
        {
            pf::logInfo("fe: text edit state: edit %08x (counter %d, owner %08x), keyboard flag %u, Back lifted %u, "
                        "screen %s", unsigned(edit), int(word(0x00a604b8 + 0x280)), unsigned(edit ? word(edit + 0x18) : 0),
                        flag, lift, screen.c_str());
            s_seenEdit = edit;
            s_seenFlag = flag;
            s_seenLift = lift;
            s_seenScreen = screen;
        }
    }
    if (s_keyboardPopWait > 0)
    {
        if (active || screen != "Keyboard.fng")
            s_keyboardPopWait = 0;      // the game closed it (or a new field opened)
        else if (--s_keyboardPopWait == 0)
            s_keyboardPop = true;
    }
    if (!active)
    {
        if (s_editing && !s_consoleKeyboard)
            win32::Gamepad::endTextEdit();
        if (s_editing && s_consoleKeyboard)
        {
            pf::logInfo("fe: console keyboard closed");
            s_keyboardPopWait = KeyboardPopFrames;
            // The keyboard's handler clears its open flag when it ends the field itself (0085dee3, 0085e083). On
            // FEPCOnlineLogin a cancelled field ended with the flag still set (user's log 2026-12-20: Circle on the
            // empty second field, login closed, back in the main menu every Cross was "held back" by the accept
            // filter 0059a100, fe_prompts.cpp: no button but left / right did anything). The field is gone here, so
            // the flag goes with it, as in the game's own two ends.
            if (win32::MemMap::isGuestRange(0x00bbab5c, 8) && uint8_t(app->getMemory<uint8_t>(0x00bbab5c)) != 0)
            {
                app->getMemory<uint8_t>(0x00bbab5c) = 0;
                app->getMemory<x86::reg32>(0x00bbab60) = 0;
                pf::logInfo("fe: console keyboard: its open flag outlived the field (top screen %s): cleared",
                            screen.c_str());
            }
        }
        s_editing = false;
        s_consoleKeyboard = false;
        s_consoleKeyboardOpen = false;
        return;
    }
    if (s_editing)
        return;
    s_editing = true;
    if (consoleTextEntry())
    {
        s_consoleKeyboardOpen = true;
        pf::logInfo("fe: text entry on %s: the console keyboard (Keyboard.fng)", screen.c_str());
        return;
    }
    const x86::reg32 buffer = word(edit + 8);
    x86::reg32 maxLength = word(edit + 0x10);
    if (maxLength == 0 || maxLength > 63)
        maxLength = 63;
    char text[64] = {};
    for (x86::reg32 i = 0; buffer && i < maxLength && win32::MemMap::isGuestRange(buffer + 2 * i, 2); ++i)
    {
        const x86::reg16 c = app->getMemory<x86::reg16>(buffer + 2 * i);
        if (!c)
            break;
        text[i] = c < 0x80 ? char(c) : '?';
    }
    const char* title = screen.find("SaveGhost") != std::string::npos ? "Ghost name"
                      : screen.find("PCOnline") != std::string::npos ? "Online account"
                      : "Profile name";
    win32::Gamepad::setTextCommitKeys(true);
    win32::Gamepad::editText(title, text, maxLength, " .-_", true);
    pf::logInfo("fe: text entry on %s, at most %u characters, text \"%s\"", screen.c_str(), unsigned(maxLength), text);
}

// Carbon's quad buffers (particles, light flares, HUD-style quads): the object at 0xaaf558 holds two dynamic vertex
// buffers of 1024 quads (180664 bytes: (1024 * 4 + 10) vertices of 0x2c bytes, made by 00710ba0), locked every frame
// with D3DLOCK_DISCARD | NOSYSLOCK (00710cc0: data pointer at +0x34 + 4i, the write cursor). 00710dd0 appends a quad
// at the cursor; the unlocks (00710d10, 00710d40, 007262c0) run before the cursor is cleared. Unlock uploads only
// the bytes below the cursor instead of all 180 KB (debug_buffer_copies, run 353: the largest buffer upload).
// Setting quad_upload_extent (default on).
//
// The same for the quad batch 0074ebc0 (thiscall; [this] = batch: +0 the vertex buffer, +0xc capacity in quads,
// +0x10 quads written, +0x1c the locked data): it locks the whole buffer (192000 bytes, D3DLOCK_DISCARD), writes 96
// bytes per quad at the cursor and unlocks with ebp = batch (0074edf7 .. 0074ee11). ~15 locks a second copied
// 28 MB per 10 s (debug_buffer_copies, run 393) for a few quads each.
//
// The light glows (flares) of a view go into one more such batch, 0xb4cf28 (made by 00743ba0; 0xb0 bytes a quad): fixed
// city lights first (0074e150), then car lights (007cca10), then the lights attached to objects (007507d0). The game
// makes it for 128 quads, two per glow, and 00749d00 drops every quad past that. Setting flare_quads: its capacity.
// Setting flare_log=on (diagnostics): every 10 s how full it got.
const x86::reg32 FlareBatch = 0x00b4cf28;
const uint32_t FlareQuadBytes = 0xb0, FlareQuadsGame = 128;

win32::UINT flareBatchLength(const x86::CPU& cpu, win32::UINT length)
{
    static const uint32_t s_quads = uint32_t(std::min(std::max(pf::Config::getInt("flare_quads", 512), 128), 2048));
    // 00743be1: esi = the batch (+8 its vertices, +0xc its quads, set just before), edi = the caller's quad count, read
    // again for the index buffer.
    if (cpu.esi != FlareBatch || length != (FlareQuadsGame + 3) * FlareQuadBytes
        || !win32::MemMap::isGuestRange(cpu.edi, 4) || rc::ld32(cpu.edi) != FlareQuadsGame
        || rc::ld32(FlareBatch + 0xc) != FlareQuadsGame)
        return length;
    rc::st32(cpu.edi, s_quads);
    rc::st32(FlareBatch + 8, s_quads * 4);
    rc::st32(FlareBatch + 0xc, s_quads);
    pf::logInfo("flares: room for %u glow quads a view (the game's %u, setting flare_quads)", unsigned(s_quads),
                unsigned(FlareQuadsGame));
    return (s_quads + 3) * FlareQuadBytes;
}

// flare_log=on, main view (0xb4af90) of each frame: the blinking object lights (types 0x11, 0x12, 0x13, 0x1d; 007507d0)
// within 80 m. Per light: where it is, which of the four switches it follows, and frames it was missing from the list
// between two it was in. Per switch (0xb42f08 + 4i): how long it stays on or off in real time.
void blinkLog(const x86::CPU& cpu)
{
    bool mainView = false;
    for (uint32_t i = 0; i < 8; ++i)
        mainView |= rc::ld32(cpu.esp + 4 * i) == 0x00b4af90;
    const x86::reg32 camera = rc::ld32(0x00b4afd0);
    if (!mainView || !win32::MemMap::isGuestRange(camera, 0x4c))
        return;
    struct Light { x86::reg32 x, y, z; uint32_t last, seen, gaps; };
    static std::vector<Light> s_lights;
    static uint32_t s_frame = 0, s_logged = 0, s_since = 0, s_gaps = 0, s_seen = 0, s_changed[4] = {}, s_count[4] = {},
                    s_shortest[4] = {}, s_longest[4] = {};
    static x86::reg32 s_state[4] = {};
    static float s_step = 0.0f;
    const uint32_t now = pf::ticksUsLow();
    ++s_frame;
    s_step += rc::ldf32(0x00a996f8);
    for (uint32_t i = 0; i < 4; ++i)
    {
        const x86::reg32 state = rc::ld32(0x00b42f08 + 4 * i);
        if (state == s_state[i])
            continue;
        s_state[i] = state;
        const uint32_t length = now - s_changed[i];
        s_changed[i] = now;
        s_shortest[i] = s_count[i] ? std::min(s_shortest[i], length) : length;
        s_longest[i] = s_count[i] ? std::max(s_longest[i], length) : length;
        ++s_count[i];
    }
    const float cx = rc::ldf32(camera + 0x40), cy = rc::ldf32(camera + 0x44), cz = rc::ldf32(camera + 0x48);
    const uint32_t count = std::min<uint32_t>(rc::ld32(0x00b42efc), 300);
    for (uint32_t i = 0; i < count; ++i)
    {
        const x86::reg32 at = 0x00b43830 + 0x30 * i;
        const uint32_t type = rc::ld32(at + 0x2c) & 0xff;
        if ((type != 0x11 && type != 0x12 && type != 0x13 && type != 0x1d) || !(rc::ld32(0x00b42988 + 4 * i) & 2))
            continue;
        const float x = rc::ldf32(at + 0x10), y = rc::ldf32(at + 0x14), z = rc::ldf32(at + 0x18);
        const float away = std::sqrt((x - cx) * (x - cx) + (y - cy) * (y - cy) + (z - cz) * (z - cz));
        if (!(away < 80.0f))
            continue;
        ++s_seen;
        const x86::reg32 kx = rc::ld32(at + 0x10), ky = rc::ld32(at + 0x14), kz = rc::ld32(at + 0x18);
        size_t k = 0;
        while (k < s_lights.size() && (s_lights[k].x != kx || s_lights[k].y != ky || s_lights[k].z != kz))
            ++k;
        if (k == s_lights.size())
        {
            if (k >= 400)
                continue;
            s_lights.push_back(Light{ kx, ky, kz, s_frame, 0, 0 });
            const int by = type == 0x12 ? 0 : type == 0x13 ? 2 : std::abs(int(x) % 4);
            if (s_logged++ < 400)
                pf::logInfo("blink: frame %u light %u type 0x%x at %.2f %.2f %.2f, %.0f m away, switch %d",
                            unsigned(s_frame), unsigned(k), unsigned(type), double(x), double(y), double(z),
                            double(away), by);
        }
        Light& light = s_lights[k];
        const uint32_t missed = s_frame - light.last;
        if (missed > 1 && missed < 12)
        {
            ++light.gaps;
            ++s_gaps;
            if (s_logged++ < 400)
                pf::logInfo("blink: frame %u light %u was missing for %u frames", unsigned(s_frame), unsigned(k),
                            unsigned(missed - 1));
        }
        light.last = s_frame;
        ++light.seen;
    }
    if (now - s_since < 10000000u)
        return;
    // [0xa62f04]: the game clock in ticks, which 006a2610 advances by every step, slow motion included.
    static x86::reg32 s_ticks = 0;
    const x86::reg32 ticks = rc::ld32(0x00a62f04);
    pf::logInfo("blink: the game's own clock ran %.2f s", double(x86::reg32(ticks - s_ticks)) * rc::ldf32(0x009cbc14));
    s_ticks = ticks;
    pf::logInfo("blink: %.2f s of game time in %.2f s; %u lights known, seen %u times, %u gaps; switches (changes, "
                "shortest-longest ms): %u %u-%u, %u %u-%u, %u %u-%u, %u %u-%u", double(s_step),
                double(now - s_since) / 1.0e6, unsigned(s_lights.size()), unsigned(s_seen), unsigned(s_gaps),
                unsigned(s_count[0]), unsigned(s_shortest[0] / 1000), unsigned(s_longest[0] / 1000),
                unsigned(s_count[1]), unsigned(s_shortest[1] / 1000), unsigned(s_longest[1] / 1000),
                unsigned(s_count[2]), unsigned(s_shortest[2] / 1000), unsigned(s_longest[2] / 1000),
                unsigned(s_count[3]), unsigned(s_shortest[3] / 1000), unsigned(s_longest[3] / 1000));
    s_since = now;
    s_step = 0.0f;
    s_gaps = s_seen = 0;
    for (uint32_t& n : s_count)
        n = 0;
}

void flareLog(const x86::CPU& cpu)
{
    static pf::LazyBool s_on;
    if (!s_on.get("flare_log", false))
        return;
    blinkLog(cpu);
    static uint32_t s_since = 0, s_views = 0, s_most = 0, s_past = 0, s_full = 0, s_objects = 0, s_left = 0;
    const uint32_t now = pf::ticksUsLow();
    const uint32_t quads = rc::ld32(FlareBatch + 0x10), room = rc::ld32(FlareBatch + 0xc);
    ++s_views;
    s_most = std::max(s_most, quads);
    s_past += quads > FlareQuadsGame;
    s_full += quads >= room;
    s_objects = std::max(s_objects, rc::ld32(0x00b42efc));
    s_left = std::max(s_left, rc::ld32(0x00b42ef8));
    if (now - s_since < 10000000u)
        return;
    pf::logInfo("flares: %u views in 10 s, at most %u quads of %u; %u views past the game's %u, %u views full; object "
                "lights at most %u of 300, %u left out", unsigned(s_views), unsigned(s_most), unsigned(room),
                unsigned(s_past), unsigned(FlareQuadsGame), unsigned(s_full), unsigned(s_objects), unsigned(s_left));
    s_since = now;
    s_views = s_most = s_past = s_full = s_objects = s_left = 0;
}

uint32_t quadBufferExtent(const x86::CPU& cpu, x86::reg32 buffer, x86::reg32 data, win32::UINT size)
{
    if (buffer == rc::ld32(FlareBatch))
    {
        flareLog(cpu);
        const x86::reg32 quads = rc::ld32(FlareBatch + 0x10), room = rc::ld32(FlareBatch + 0xc);
        return rc::ld32(FlareBatch + 0x1c) == data && quads <= room && room * FlareQuadBytes == size
            ? quads * FlareQuadBytes : 0xffffffffu;
    }
    const x86::reg32 batch = cpu.ebp;
    if (win32::MemMap::isGuestRange(batch, 0x20) && rc::ld32(batch) == buffer && rc::ld32(batch + 0x1c) == data
        && rc::ld32(batch + 0xc) * 96 == size)
    {
        const x86::reg32 quads = rc::ld32(batch + 0x10);
        return quads <= rc::ld32(batch + 0xc) ? quads * 96 : 0xffffffffu;
    }
    const x86::reg32 Quads = 0x00aaf558, Cursors = 0x00aaf58c;
    for (x86::reg32 i = 0; i < 2; ++i)
    {
        if (rc::ld32(Quads + 4 * i) != buffer)
            continue;
        const x86::reg32 cursor = rc::ld32(Cursors + 4 * i);
        if (cursor < data || cursor - data > size)
            return 0xffffffffu;
        return (cursor - data + 3) & ~3u;
    }
    return 0xffffffffu;
}

// Setting sampler_frame_marks (with sampler=on): a sampler mark per Present, 0x80000000 | (frame & 0x7fff) << 8 | the
// frame's length in ms (at most 255), so tools/samples_stack.py can split the profile into slow and fast frames.
void frameMarkPresent()
{
    static pf::LazyBool s_on_setting;
    const bool s_on = s_on_setting.get("sampler_frame_marks", false);
    static uint64_t s_last = 0;
    static uint32_t s_frame = 0;
    if (!s_on)
        return;
    const uint64_t now = sceKernelGetProcessTimeWide();
    const uint32_t ms = s_last ? uint32_t(std::min<uint64_t>((now - s_last) / 1000, 255)) : 255;
    s_last = now;
    pf::sampler::mark(0x80000000u | ((++s_frame & 0x7fff) << 8) | ms);
}

// Per Present: the pad layout (pad.cpp), car_reflections, pool_fill, sim_hz, debug_poke, pool_log, then ai_drive.
// The test bot's guest calls (ai_drive, bot_safehouse_s, bot_no_catchup, bot_warp_gps) run on the game thread. With
// the display overlap Present runs on the display thread: JumpToSafeHouse there pumped the streaming service, which
// resumed the game thread's parked loading fiber on the display thread, and both threads waited for each other's
// display_done (run csoak1, 2026-12-20: a hang in free roam after a race, no fault in the core dump). There they wait
// for the frame end's display barrier (display_thread.cpp botAfterDisplay).
bool s_botPending = false;

// Setting bot_shortcuts (development, for the test bot; default 5 whenever ai_drive is on, 0 turns it off): the
// scout's ability for the bot's own car (user 2026-12-20). A crew scout drives ahead through the shortcuts because
// its goal AIGoalPathfinder (ctor 00438370) sets its road navigation to type 5 (0x7ec0d0: [nav + 0x78]); a racer's
// (AIGoalRacer, 0041953f) is type 4, for which the shortcut test 007ed4c0 only allows the shortcut the car is
// already in (007ed360), so the AI driving the player's car never enters one. Twice a second the navigation of the
// player's car (interface 0x4036a0 -> vfunc 0x4c, as the goal's constructor gets it) is switched from 4 to the
// setting's type. Type 2 is the other one with shortcuts (by the race status flags, 007ed50c).
int s_botShortcuts = 0;
void botShortcutsPresent(win32::WinApplication* app, x86::CPU& cpu)
{
    static uint32_t s_frames = 0, s_switched = 0;
    if (app->getMemory<x86::reg32>(0x00a99bbc) != 6 || s_screenInControl)
    {
        s_frames = 0;
        return;
    }
    if (s_frames++ % 30 != 7)
        return;
    const x86::reg32 player = rc::ld32(0x00a9ff64) && rc::ld32(0x00a9ff5c) ? rc::ld32(rc::ld32(0x00a9ff5c)) : 0;
    if (!player)
        return;
    const x86::reg32 eax = cpu.eax, ecx = cpu.ecx, edx = cpu.edx;
    GuestCall g{app, cpu, (cpu.esp - 0x200) & ~0xfu};
    const x86::reg32 simable = g.call(rc::ld32(rc::ld32(player) + 4), player, {});
    const x86::reg32 vehicle = simable ? g.call(0x0060cb50, rc::ld32(simable + 4), {0x004036a0}) : 0;
    const x86::reg32 nav = vehicle ? g.call(rc::ld32(rc::ld32(vehicle) + 0x4c), vehicle, {}) : 0;
    // race_pack_log: where the bot's car is, every 10 s (free roam has no racer list to take it from). The position as
    // race_cars.cpp racerOrder reads it: simable virtual +0x54 (rigid body), its virtual +0x20.
    static pf::LazyBool s_positionSetting;
    static uint32_t s_positionCalls = 0;
    if (simable && s_positionSetting.get("race_pack_log", false) && s_positionCalls++ % 10 == 0)
    {
        const x86::reg32 body = g.call(rc::ld32(rc::ld32(simable) + 0x54), simable, {});
        const x86::reg32 at = body ? g.call(rc::ld32(rc::ld32(body) + 0x20), body, {}) : 0;
        if (at)
        {
            static float s_x = 0, s_y = 0, s_z = 0;
            static double s_total = 0;
            static bool s_known = false;
            const float x = rc::ldf32(at), y = rc::ldf32(at + 4), z = rc::ldf32(at + 8);
            const double step = s_known ? std::sqrt(double(x - s_x) * (x - s_x) + double(y - s_y) * (y - s_y) +
                                                    double(z - s_z) * (z - s_z)) : 0.0;
            if (step < 2000.0)      // a warp or a new race is not driven distance
                s_total += step;
            s_x = x, s_y = y, s_z = z;
            s_known = true;
            pf::logInfo("bot_pos: %.0f %.0f %.0f, %.0f m in the last 10 calls, %.0f m driven in all", double(x), double(y),
                        double(z), step, s_total);
        }
    }
    static uint32_t s_seen = 0;
    if (s_seen++ < 6 || s_seen % 120 == 0)
        pf::logInfo("bot_shortcuts: simable %08x vehicle %08x navigation %08x type %d", unsigned(simable),
                    unsigned(vehicle), unsigned(nav), nav ? int(rc::ld32(nav + 0x78)) : -1);
    if (nav && rc::ld32(nav + 0x78) == 4)
    {
        rc::st32(nav + 0x78, x86::reg32(s_botShortcuts));
        if (s_switched++ < 5 || s_switched % 50 == 0)
            pf::logInfo("bot_shortcuts: the bot's navigation %08x switched from racer (4) to type %d (%u times)",
                        unsigned(nav), s_botShortcuts, unsigned(s_switched));
    }
    cpu.eax = eax;
    cpu.ecx = ecx;
    cpu.edx = edx;
}

// Setting bot_sweep (development; default off): in free roam the track streamer is sent to one point after another
// of ux0:data/NFSCVITA/sweep.txt (lines "label x y" in the coordinates of the section tables; made by
// work/sweep_points.py from the game's own tables, never part of the repository), the way the GPS warp preloads the
// world at its target: 0079a3e0, 00764d40(&position, 0) (which turns a simulation position (x, up, z) into the
// tables' (z, -x)), then the loading pump 006b7890 while 007a7e80 says the streamer loads. One log line per point:
// what the track part (pool 7, 004750c0(7)) had free at its lowest, and the sections the streamer gave up for lack
// of room ([+0x214] count, [+0x210] bytes, [+0x218..] sections, as load_trace.cpp logs them), taken at their highest
// during the loading. Checks a size of the track part against every place of the city in one run. The whole list
// is worked off inside one frame (the game's own frame would send the streamer back to the camera after every
// point, and each point would load from nothing): the picture stands until the list is done, and the stall
// watchdog is told a frame passed at every point. LIMIT: this sets position slot 0 without a velocity; the game's
// frame update 0079a170 also passes velocity and direction, and 007a44b0 looks ahead with them. Whether the sweep
// sees what driving sees is decided by a control at a track part that is known to give up sections (52 MB).
void sweepPresent(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyBool on_setting;
    if (!on_setting.get("bot_sweep", false))
        return;
    struct Point { char label[16]; float x, y; };
    static std::vector<Point> s_points;
    static size_t s_next = 0;
    static unsigned s_frames = 0, s_dropPoints = 0;
    static bool s_read = false, s_done = false, s_inside = false;
    // The loading pump presents frames, and each of them comes back here (run sweepc2: 84 nested sweeps).
    if (s_inside)
        return;
    if (!s_read)
    {
        s_read = true;
        if (FILE* file = fopen("ux0:data/NFSCVITA/sweep.txt", "r"))
        {
            Point point;
            while (fscanf(file, "%15s %f %f", point.label, &point.x, &point.y) == 3)
                s_points.push_back(point);
            fclose(file);
        }
        pf::logInfo("bot_sweep: %u points read from sweep.txt", unsigned(s_points.size()));
    }
    if (s_done || s_points.empty() || app->getMemory<x86::reg32>(0x00a99bbc) != 6 || s_screenInControl)
    {
        s_frames = 0;
        return;
    }
    if (++s_frames < 300)
        return;
    const x86::reg32 eax = cpu.eax, ecx = cpu.ecx, edx = cpu.edx;
    GuestCall g{app, cpu, (cpu.esp - 0x200) & ~0xfu};
    const x86::reg32 pos = g.at;
    g.at -= 0x20;
    const x86::reg32 streamer = 0x00b70650;
    pf::logInfo("bot_sweep: starting, the game's own frame does not run until the list is done");
    s_inside = true;
    while (s_next < s_points.size())
    {
        app->noteFrame();
        const Point& point = s_points[s_next++];
        const uint64_t start = pf::ticksUs();
        app->getMemory<float>(pos) = -point.y;
        app->getMemory<float>(pos + 4) = 0.0f;
        app->getMemory<float>(pos + 8) = point.x;
        g.call(0x0079a3e0, streamer, {});
        g.call(0x00764d40, 0, {pos, 0});
        unsigned pumps = 0;
        x86::reg32 lowest = 0xffffffffu, dropBytes = 0, dropCount = 0, dropped[8] = {};
        bool more = true;
        while (more && pumps < 20000)
        {
            more = (g.call(0x007a7e80, streamer, {}) & 0xff) != 0;
            if (more)
            {
                g.call(0x006b7890, 0, {});
                ++pumps;
            }
            lowest = std::min<x86::reg32>(lowest, g.call(0x004750c0, 0, {7}));
            const x86::reg32 count = rc::ld32(streamer + 0x214), bytes = rc::ld32(streamer + 0x210);
            if (count && bytes >= dropBytes)
            {
                dropBytes = bytes;
                dropCount = count;
                for (x86::reg32 i = 0; i < 8; ++i)
                    dropped[i] = i < count ? rc::ld32(streamer + 0x218 + i * 4) : 0;
            }
        }
        char ids[96];
        int at = 0;
        ids[0] = 0;
        for (x86::reg32 i = 0; i < 8 && at < int(sizeof(ids)) - 12; ++i)
        {
            if (dropped[i])
                at += snprintf(ids + at, sizeof(ids) - size_t(at), " %d", int(int16_t(rc::ld16(dropped[i] + 8))));
        }
        if (dropCount)
            ++s_dropPoints;
        pf::logInfo("bot_sweep: %u/%u %s (%.0f %.0f): %u pumps, %u ms, track part lowest free %u KB, now %u KB; "
                    "%u wanted, %u loaded; given up %u section(s) %u KB:%s", unsigned(s_next),
                    unsigned(s_points.size()), point.label, point.x, point.y, pumps,
                    unsigned((pf::ticksUs() - start) / 1000), unsigned(lowest / 1024),
                    unsigned(g.call(0x004750c0, 0, {7}) / 1024), unsigned(rc::ld32(streamer + 0x32c)),
                    unsigned(rc::ld32(streamer + 0x24) + rc::ld32(streamer + 0x28)), unsigned(dropCount),
                    unsigned(dropBytes / 1024), dropCount ? ids : " none");
    }
    s_inside = false;
    if (s_next >= s_points.size())
    {
        s_done = true;
        pf::logInfo("bot_sweep: done, %u points, %u with sections given up", unsigned(s_points.size()), s_dropPoints);
    }
    cpu.eax = eax;
    cpu.ecx = ecx;
    cpu.edx = edx;
}

void botFrame(win32::WinApplication* app, x86::CPU& cpu)
{
    // No overlapped display call starts from inside the bot's guest calls (display_thread.cpp holdStarts).
    struct Hold
    {
        Hold() { nfsc::display::holdStarts(1); }
        ~Hold() { nfsc::display::holdStarts(-1); }
    } hold;
    if (s_aiDrive)
        aiDrivePresent(app, cpu);
    if (s_botCrew)
        botCrewPresent(app, cpu);
    if (s_botBoost)
        botRaceTypePresent(app, cpu);
    if (s_botShortcuts > 0)
        botShortcutsPresent(app, cpu);
    gpsWarpPresent(app, cpu);
    trackPoolSample(app, cpu);
    sweepPresent(app, cpu);
}

void framePresent(win32::WinApplication* app, x86::CPU& cpu)
{
    nfsc::flushOffloadPresent(app);
    if (nfsc::g_presentedFrames == 2000)
    {
        // Where Present sits in the main loop (code addresses on the guest stack).
        char line[512];
        int at = snprintf(line, sizeof(line), "present: code addresses on the stack:");
        for (x86::reg32 p = cpu.esp; p < cpu.esp + 0x400 && at < int(sizeof(line)) - 12; p += 4)
        {
            const x86::reg32 v = rc::ld32(p);
            if (v >= 0x00401000u && v < 0x009c1000u)
                at += snprintf(line + at, sizeof(line) - at, " %06x", unsigned(v));
        }
        pf::logInfo("%s", line);
    }
    ++nfsc::g_presentedFrames;
    frameMarkPresent();
    nfsc::padPresent(app, cpu);
    nfsc::onlinePresent(app);
    carReflectionPresent(app);
    roadReflectionPresent(app);
    shaderDetailPresent(app, cpu);
    racingResolutionPresent(app);
    poolFillPresent(app);
    simRatePresent(app);
    worldDetailPresent();
    timelinePresent(app);
    if (app->getMemory<uint32_t>(0x00a99bbc) != 3)
        pf::video::releaseCache();             // a movie's decoder stays only while in the front end
    {
        // Test setting debug_decoder_probe_race=N: in a race, every N seconds the movie decoder is made and freed
        // (a ~300 ms pause each time), to see in which memory states it fails.
        static const int s_probeSeconds = pf::Config::getInt("debug_decoder_probe_race", 0);
        static uint64_t s_probeNext = 0;
        if (s_probeSeconds > 0 && app->getMemory<uint32_t>(0x00a99bbc) == 6)
        {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (s_probeNext == 0)
                s_probeNext = now + 15000000ull;
            else if (now >= s_probeNext)
            {
                s_probeNext = now + uint64_t(s_probeSeconds) * 1000000ull;
                pf::video::probeDecoder();
            }
        }
    }
    feLogPresent(app);
    consoleKeyboardPresent(app, cpu);
    pokePresent(app);
    poolLogPresent(app);
    if (nfsc::display::presentOnDisplayThread(cpu))
        s_botPending = true;
    else
        botFrame(app, cpu);
}

}

// Game thread, the overlap frame's end after its display barrier (display_thread.cpp): the test bot's deferred calls.
void nfsc::botAfterDisplay(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!s_botPending)
        return;
    s_botPending = false;
    botFrame(app, cpu);
}

// Whether C++ thread_local is per thread on the threads pf::Thread creates (sceKernelCreateThread): VitaSDK's
// clang uses emulated TLS (__emutls_get_address on pthread keys). The memory census (census.cpp) saw a thread_local
// flag set by the game thread read back as set on the EA audio thread. Logged once at startup.
namespace
{
thread_local int t_tlsProbe = 0;

int tlsProbeWrite(void* seen)
{
    *static_cast<int*>(seen) = t_tlsProbe;
    t_tlsProbe = 3;
    return 0;
}

void tlsSelfTest()
{
    t_tlsProbe = 1;
    int first = -1, second = -1;
    {
        pf::Thread a("tls_probe_a", &tlsProbeWrite, &first, pf::Thread::PriorityNormal, 16 * 1024);
        a.start();
        a.join();
    }
    {
        pf::Thread b("tls_probe_b", &tlsProbeWrite, &second, pf::Thread::PriorityNormal, 16 * 1024);
        b.start();
        b.join();
    }
    const bool perThread = t_tlsProbe == 1 && first == 0 && second == 0;
    pf::logInfo("tls: thread_local %s (main 1 -> %d after two threads wrote 3; new threads read %d and %d, want 0)",
                perThread ? "is per thread" : "is SHARED between threads", t_tlsProbe, first, second);
    t_tlsProbe = 0;
}
}

namespace nfsc { namespace loadslice { void setHostStack(uint8_t* base, size_t size); } }

int main(int, char**)
{
    // The streaming fiber's host stack must lie inside this thread's stack: the kernel kills a thread that makes a
    // system call with sp outside it (run slice1: heap stack, crash in the first syscall on the fiber).
    alignas(16) uint8_t fiberStack[1024 * 1024];
    nfsc::loadslice::setHostStack(fiberStack, sizeof(fiberStack));
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);

    mkdir("ux0:data", 0777);
    mkdir(s_dataDirectory.c_str(), 0777);
    // Shader compile mode (tools/shadercomp.ps1): compiles the Cg programs listed in shaders/compile.txt with the
    // Vita's own compiler and exits, the game does not start.
    if (shadercomp::runIfRequested(dataPath("shaders").c_str()))
    {
        sceKernelExitProcess(0);
        return 0;
    }
    pf::logInit(dataPath("nfscvita.log").c_str());
    pf::logInfo("NFSCVita %s starting (Vita up for %u s)", NFSU_VERSION, unsigned(sceKernelGetSystemTimeWide() / 1000000));
    std::set_terminate(&onTerminate);
    signal(SIGABRT, &onAbort);
    atexit(&onExit);
    pf::logInfo("clocks: arm %d MHz, bus %d MHz, gpu %d MHz, xbar %d MHz", scePowerGetArmClockFrequency(),
                scePowerGetBusClockFrequency(), scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency());
    pf::staticGuardSelfTest();
    x86::mmxSelfTest();
    x86::fpuSelfTest();
    tlsSelfTest();
    pf::Config::load(dataPath("nfscvita.cfg").c_str());
    pf::logSetConsole(pf::Config::getBool("console_log", false));
    // Setting cpu_clock: 0 (default) leaves the ARM clock to the player (PSVshell); 333, 444 or 500 set it here, so a
    // test build needs no overclocking tool before the start. (Bus 222 / GPU 222 / xbar 166 MHz are set above.)
    // Settings promote_lo / promote_hi (hex guest addresses; builds generated with --promote-bisect): only functions
    // in [lo, hi) keep their stack slots in locals, to find a function frames.py gets wrong without regenerating.
    {
        const std::string lo = pf::Config::getString("promote_lo", ""), hi = pf::Config::getString("promote_hi", "");
        if (!lo.empty() || !hi.empty())
        {
            rc::g_promoteLo = lo.empty() ? 0u : x86::reg32(strtoul(lo.c_str(), nullptr, 16));
            const x86::reg32 end = hi.empty() ? 0xffffffffu : x86::reg32(strtoul(hi.c_str(), nullptr, 16));
            rc::g_promoteSpan = end - rc::g_promoteLo;
            pf::logInfo("promote: stack slots in locals only in 0x%08x..0x%08x", unsigned(rc::g_promoteLo), unsigned(end));
        }
    }
    const int cpuClock = pf::Config::getInt("cpu_clock", 0);
    if (cpuClock == 333 || cpuClock == 444 || cpuClock == 500)
        scePowerSetArmClockFrequency(cpuClock);
    pf::logInfo("clocks now: arm %d MHz, bus %d MHz, gpu %d MHz", scePowerGetArmClockFrequency(),
                scePowerGetBusClockFrequency(), scePowerGetGpuClockFrequency());
    pf::cores::init();
    pf::perf::init(pf::Config::getBool("timing_log", false), pf::Config::getBool("hitch_log", false));
    pf::timeline::configure();
    // Setting sampler=on: the game thread's pc about every sampler_interval_us into samples.bin (NFSUG2_VITA's
    // profiler; needs CapUnlocker), read with tools/samples.py.
    pf::sampler::start(dataPath("samples.bin").c_str());
    win32::d3d9::Buffer::setCreateLength(&flareBatchLength);
    if (pf::Config::getBool("quad_upload_extent", true))
        win32::d3d9::Buffer::setUnlockExtent(&quadBufferExtent);
#ifdef NFSU_PGO_GENERATE
    // Instrumented build (tools/build.ps1 -PgoGenerate): the profile counters go to nfsu.profraw every 30 s.
    pf::pgo::start(dataPath(pf::pgo::FileName).c_str());
#endif
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);

    std::vector<uint8_t> image;
    std::vector<win32::Section> sections;
    if (!loadExecutable(image) || !imageSections(image, sections))
        pf::fatal("NFSC.exe is missing or not version 1.4 (see the log)");
    if (!pf::gxm::Device::get().init())
        pf::fatal("graphics initialisation failed");

    win32::File::setDataDirectory((s_dataDirectory + "/").c_str());
    win32::File::setCdDirectory((s_dataDirectory + "/").c_str());
    win32::File::startListing();
    // Carbon reads HKLM\SOFTWARE\Electronic Arts\EA GAMES\Need for Speed Carbon (Install Dir, Language, ...) in
    // 007346b0; registry.txt in the data folder supplies them.
    win32::registry::load(dataPath("registry.txt").c_str());
    {
        // Text language: registry REG_SZ "Language" (names table 0x00a65588, read by 007346b0) picks
        // LANGUAGES/<PREFIX>_*.bin (prefix table 0x00a5eac4). Voices come from the SOUND/SPEECH files themselves, so
        // a localized copy speaks its own language whatever this says. Setting language: auto (default) takes
        // English when its files are there, else the one language the folder holds; a name forces that language
        // if its files exist.
        struct Lang { const char* setting; const char* prefix; const char* registry; };
        static const Lang Langs[] = {
            { "english", "ENGLISH", "English US" }, { "english_uk", "ENGLISH", "English UK" },
            { "french", "FRENCH", "French" }, { "german", "GERMAN", "German" }, { "italian", "ITALIAN", "Italian" },
            { "spanish", "SPANISH", "Spanish" }, { "mexican", "MEXICAN", "Spanish (Mexican)" },
            { "dutch", "DUTCH", "Dutch" }, { "swedish", "SWEDISH", "Swedish" }, { "danish", "DANISH", "Danish" },
            { "finnish", "FINNISH", "Finnish" }, { "polish", "POLISH", "Polish" },
            { "hungarian", "HUNGARIAN", "Hungarian" }, { "czech", "CZECH", "Czech" } };
        const size_t count = sizeof(Langs) / sizeof(Langs[0]);
        bool present[sizeof(Langs) / sizeof(Langs[0])] = {};
        std::string found;
        const SceUID dir = sceIoDopen((s_dataDirectory + "/LANGUAGES").c_str());
        if (dir >= 0)
        {
            SceIoDirent entry;
            while (sceIoDread(dir, &entry) > 0)
                for (size_t i = 0; i < count; ++i)
                {
                    const std::string want = std::string(Langs[i].prefix) + "_FRONTEND.BIN";
                    if (strcasecmp(entry.d_name, want.c_str()) == 0)
                        present[i] = true;
                }
            sceIoDclose(dir);
        }
        for (size_t i = 0; i < count; ++i)
            if (present[i] && (i == 0 || Langs[i].prefix != Langs[i - 1].prefix))
                found += std::string(found.empty() ? "" : " ") + Langs[i].prefix;
        const std::string mode = pf::Config::getString("language", "auto");
        int pick = -1;
        for (size_t i = 0; i < count; ++i)
            if (strcasecmp(mode.c_str(), Langs[i].setting) == 0)
            {
                if (present[i])
                    pick = int(i);
                else
                    pf::logError("language: %s set, but LANGUAGES/%s_Frontend.bin is missing: auto instead",
                                 mode.c_str(), Langs[i].prefix);
            }
        if (pick < 0)
        {
            if (present[0])
                pick = 0;
            else
                for (size_t i = 0; i < count && pick < 0; ++i)
                    if (present[i])
                        pick = int(i);
        }
        if (pick >= 0)
        {
            using namespace win32::registry;
            Key* key = find(root(win32::HKEY_LOCAL_MACHINE),
                            "Software\\Electronic Arts\\Electronic Arts\\Need for Speed Carbon", true);
            const char* name = Langs[pick].registry;
            setValue(key, "Language", REG_SZ, name, x86::reg32(strlen(name) + 1));
        }
        pf::logInfo("language: %s (setting %s; LANGUAGES holds: %s)", pick >= 0 ? Langs[pick].registry : "game default",
                    mode.c_str(), found.empty() ? "nothing" : found.c_str());
    }
    {
        // The game applies its detail preset (from the adapter id, setting gfx_detail) only on a first start: no
        // "FirstTime" value in HKLM\Software\Electronic Arts\Need for Speed Carbon (007346b0); later starts keep the
        // player's video settings. A changed gfx_detail writes that preset's values once (below).
        using namespace win32::registry;
        Key* key = find(root(win32::HKEY_LOCAL_MACHINE), "Software\\Electronic Arts\\Need for Speed Carbon", true);
        const std::string detail = pf::Config::getString("gfx_detail", "low");
        char applied[16] = {};
        x86::reg32 type = 0, size = sizeof(applied) - 1;
        // debug_detail_force (tests): the preset is written on every start, whatever the registry holds (a test with
        // another level than the player's menu choice would otherwise run with the menu's values).
        if (query(key, "VitaDetail", &type, applied, &size) != 0 || detail != applied
            || pf::Config::getBool("debug_detail_force", false))
        {
            // The values the game's own preset (007115d0) writes for each level (registries of runs preset_low,
            // preset_medium and abl_base; High's g_RacingResolution 1 = 800x600). Written here, with FirstTime, the
            // preset is the player's settings from the first start on, so the limits below (racing_resolution,
            // shader_detail, motion_blur) hold on that start too: with the game applying it, that start had motion
            // blur and no headlight beam (run hl_high5). Brightness and audio stay the player's.
            static const char* const Names[] = { "g_CarEnvironmentMapEnable", "g_RoadReflectionEnable",
                "g_MotionBlurEnable", "g_ParticleSystemEnable", "g_WorldLodLevel", "g_CarLodLevel", "g_FSAALevel",
                "g_RainEnable", "g_TextureFiltering", "g_RacingResolution", "g_PerformanceLevel", "g_VSyncOn",
                "g_ShadowDetail", "g_VisualTreatment", "g_ShaderDetailLevel" };
            static const x86::reg32 Values[3][15] = {
                { 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1 },     // low
                { 2, 1, 0, 1, 1, 1, 0, 1, 0, 0, 1, 0, 0, 1, 2 },     // medium
                { 3, 1, 1, 1, 1, 1, 0, 1, 1, 1, 2, 0, 0, 1, 2 } };   // high: g_WorldLodLevel 1, not the PC's 2
            // (world LOD 2 in AI races: CDRAM textures 73.7 MB, vertex buffer out of memory, then a call to 0;
            // with 1: 46 MB, 0 errors, 21.8 fps, runs hi_lod1 / hi_env2 2026-12-15)
            const int level = detail == "low" ? 0 : detail == "medium" ? 1 : detail == "high" ? 2 : -1;
            if (level >= 0)
            {
                for (int i = 0; i < 15; ++i)
                    setValue(key, Names[i], REG_DWORD, &Values[level][i], 4);
                // A first install has no player values yet: the game's first-start ones.
                const x86::reg32 brightness = 0x34, audio = 1;
                x86::reg32 have = 0, haveSize = 4;
                if (query(key, "g_Brightness", &type, &have, &haveSize) != 0)
                    setValue(key, "g_Brightness", REG_DWORD, &brightness, 4);
                haveSize = 4;
                if (query(key, "g_AudioMode", &type, &have, &haveSize) != 0)
                    setValue(key, "g_AudioMode", REG_DWORD, &audio, 4);
                const x86::reg32 zero = 0;
                setValue(key, "FirstTime", REG_DWORD, &zero, 4);
                pf::logInfo("registry: detail preset %s written (setting gfx_detail)", detail.c_str());
            }
            else
            {
                removeValue(key, "FirstTime");
                pf::logInfo("registry: detail preset %s applies on this start", detail.c_str());
            }
            setValue(key, "VitaDetail", REG_SZ, detail.c_str(), x86::reg32(detail.size() + 1));
        }
        // Setting debug_registry=Name:value,Name:value (diagnostics): DWORD values written on every start, after the
        // preset (which video setting costs what).
        {
            const std::string list = pf::Config::getString("debug_registry", "");
            size_t at = 0;
            while (at < list.size())
            {
                size_t end = list.find(',', at);
                if (end == std::string::npos)
                    end = list.size();
                const std::string item = list.substr(at, end - at);
                const size_t colon = item.find(':');
                if (colon != std::string::npos)
                {
                    const x86::reg32 value = x86::reg32(strtoul(item.c_str() + colon + 1, nullptr, 0));
                    setValue(key, item.substr(0, colon).c_str(), REG_DWORD, &value, 4);
                    pf::logInfo("registry: %s = %u (debug_registry)", item.substr(0, colon).c_str(), unsigned(value));
                }
                at = end + 1;
            }
        }
        // g_RacingResolution (0xa65388, 0 = 640x480, 1 = 800x600, ...): the High preset picks 800x600, which took a
        // High race from 21.5 to 12.8 fps (GPU 43 -> 79 ms per frame) on the Vita's 960x544 screen. Setting
        // racing_resolution=640x480 (default) or 960x544 keeps it at 0 (widescreen.cpp sub_712ac0 gives the size);
        // manual leaves the Video menu's choice.
        if (nfsc::racingResolutionMode() != nfsc::RacingManual)
        {
            x86::reg32 resolution = 0, resolutionSize = 4;
            type = 0;
            if (query(key, "g_RacingResolution", &type, &resolution, &resolutionSize) == 0 && resolution != 0)
            {
                const x86::reg32 zero = 0;
                setValue(key, "g_RacingResolution", REG_DWORD, &zero, 4);
                pf::logInfo("registry: g_RacingResolution %u -> 0 (640x480, setting racing_resolution)",
                            unsigned(resolution));
            }
        }
        // g_ShaderDetailLevel above 1 (Medium/High presets: 2) picks the road techniques with per-pixel headlights
        // (IDI_WORLDREFLECT_FX t0/t4, ps_2_0/3_0), which the port does not draw, and the game then leaves
        // cmHeadlight1WVP at zero, so the projected beam (level 1: t5, cworldhl) is gone too: no headlights on
        // Medium/High (runs hl_high, hl_medium1, hl_high4). Level 1 is as fast (abl_shader1 20.4 vs 20.2 fps).
        // Setting shader_detail=vita keeps it at most 1 (gfx_detail writes the preset's values first); "game"
        // (default: level 2 draws with cworldrf, d3dx9_fx.cpp) leaves the Video menu's choice.
        if (std::string(pf::Config::getString("shader_detail", "game")) != "game")
        {
            x86::reg32 level = 0, levelSize = 4;
            type = 0;
            if (query(key, "g_ShaderDetailLevel", &type, &level, &levelSize) == 0 && level > 1)
            {
                const x86::reg32 one = 1;
                setValue(key, "g_ShaderDetailLevel", REG_DWORD, &one, 4);
                pf::logInfo("registry: g_ShaderDetailLevel %u -> 1 (setting shader_detail)", unsigned(level));
            }
        }
        // g_MotionBlurEnable (High preset): about 40 more render passes and 28k more triangles a race frame; High
        // race 20.2 -> 26.3 fps without it (runs abl_base / abl_mblur0), colour grading and glow unchanged.
        // Setting motion_blur=off (default) keeps it 0 for this start; "game" leaves the Video menu's choice.
        if (std::string(pf::Config::getString("motion_blur", "off")) != "game")
        {
            x86::reg32 blur = 0, blurSize = 4;
            type = 0;
            if (query(key, "g_MotionBlurEnable", &type, &blur, &blurSize) == 0 && blur != 0)
            {
                const x86::reg32 zero = 0;
                setValue(key, "g_MotionBlurEnable", REG_DWORD, &zero, 4);
                pf::logInfo("registry: g_MotionBlurEnable %u -> 0 (setting motion_blur)", unsigned(blur));
            }
        }
        // Setting road_reflection=off: g_RoadReflectionEnable 0 for this start (see roadReflectionPresent).
        if (!pf::Config::getBool("road_reflection", true))
        {
            x86::reg32 level = 0, levelSize = 4;
            type = 0;
            if (query(key, "g_RoadReflectionEnable", &type, &level, &levelSize) == 0 && level != 0)
            {
                const x86::reg32 zero = 0;
                setValue(key, "g_RoadReflectionEnable", REG_DWORD, &zero, 4);
                pf::logInfo("registry: g_RoadReflectionEnable %u -> 0 (setting road_reflection)", unsigned(level));
            }
        }
    }
    win32::kernel32::setModulePath(s_guestExePath);
    win32::kernel32::setResourceSection(nfsc::layout::imageBase, nfsc::layout::resourceSection);
    {
        nfsc::Application app(s_commandLine, sections);
        // Carbon's main streaming pool (006b6e00 -> 007a42e0) is 68.4 MB + [0xa62c48] KB + extras, 139 MB on PC,
        // more than the 126 MB the guest arena has left at that point. [0xa62c48] (65000 KB on PC) sizes the
        // sub-pool 007e4910 carves out of it for 0xb77018; the game's other mode runs it with [0xa62c4c] = 1 KB.
        // On guest memory exhaustion: the state of the game's pool 7 (free list at pool + 4: [node] next,
        // [node + 8] size, 00476560) and the switches that size it, to tell why a section did not fit (run 35).
        win32::MemMap::addReport([] {
            const auto word = [](x86::reg32 address) {
                x86::reg32 value = 0;
                if (win32::MemMap::isGuestRange(address, 4))
                    memcpy(&value, win32::g_guestBase + address, 4);
                return value;
            };
            nfsc::loaderStateReport();
            const struct mallinfo host = mallinfo();
            pf::logInfo("memory: newlib heap %u KB in use, %u KB free of %u KB taken from its %d KB",
                        unsigned(host.uordblks / 1024), unsigned(host.fordblks / 1024), unsigned(host.arena / 1024),
                        _newlib_heap_size_user / 1024);
            // Audio pool use: the arena starts zeroed and this block is taken at boot, so pages that are still
            // all zero were never written.
            const x86::reg32 audio = word(0x00a8c2b8), audioSize = word(0x00a8c2c0);
            if (audio && audioSize && win32::MemMap::isGuestRange(audio, audioSize))
            {
                x86::reg32 touched = 0, last = 0;
                for (x86::reg32 page = 0; page + 4096 <= audioSize; page += 4096)
                {
                    const x86::reg8* p = win32::g_guestBase + audio + page;
                    bool used = false;
                    for (int i = 0; i < 4096 && !used; i += 4)
                        used = p[i] | p[i + 1] | p[i + 2] | p[i + 3];
                    if (used)
                    {
                        ++touched;
                        last = page + 4096;
                    }
                }
                pf::logInfo("memory: audio pool at 0x%08x, %u KB: %u KB in written pages, highest written offset %u KB",
                            unsigned(audio), unsigned(audioSize / 1024), unsigned(touched * 4), unsigned(last / 1024));
            }
            const x86::reg32 pool = word(0x00a84c20 + 7 * 4);
            x86::reg32 largest = 0, total = 0, count = 0;
            if (pool)
                for (x86::reg32 node = word(pool + 4); node && node != pool + 4 && count < 100000; node = word(node))
                {
                    const x86::reg32 size = word(node + 8);
                    largest = std::max(largest, size);
                    total += size;
                    ++count;
                }
            pf::logInfo("memory: game pool 7 at 0x%08x: %u free blocks, %u bytes free, largest %u; car sub-pool "
                        "[0xb77084] %u, [0xa9e620] %u, [0xa9e62c] %u, [0xa9e668] %u, [0xb69c10] %u, [0xa631b8] %u",
                        unsigned(pool), unsigned(count), unsigned(total), unsigned(largest),
                        unsigned(word(0x00b77084)), unsigned(word(0x00a9e620)), unsigned(word(0x00a9e62c) & 0xff),
                        unsigned(word(0x00a9e668)), unsigned(word(0x00b69c10)), unsigned(word(0x00a631b8)));
            // The resource-file load slots of 0055f990: 64 of 16 bytes at 0xa8fb20, +2 in use, +3 keeps the slot
            // after the load (0055fb4b), +0xc the requester. With all 64 in use a new load is dropped without a
            // callback and its requester waits forever (quick race freeze, STATUS runs 302-307).
            unsigned used = 0, kept = 0;
            char slots[64 * 20 + 1];
            int length = 0;
            slots[0] = 0;
            for (x86::reg32 slot = 0x00a8fb20; slot < 0x00a8ff20; slot += 16)
            {
                const x86::reg32 flags = word(slot);
                if (!(flags & 0x00ff0000))
                    continue;
                ++used;
                kept += (flags & 0xff000000) ? 1 : 0;
                if (length < int(sizeof(slots)) - 24)
                    length += snprintf(slots + length, sizeof(slots) - length, " %02x:%08x:%08x",
                                       unsigned((slot - 0x00a8fb20) / 16), unsigned(flags), unsigned(word(slot + 0xc)));
            }
            pf::logInfo("memory: resource load slots %u of 64 in use (%u kept after loading); slot:flags:requester%s",
                        used, kept, slots);
            for (x86::reg32 slot = 0x00a8fb20; slot < 0x00a8ff20; slot += 16)
                if (word(slot) & 0x00ff0000)
                    pf::logInfo("memory: load slot %02x: %08x callback %08x(%08x) requester %08x",
                                unsigned((slot - 0x00a8fb20) / 16), unsigned(word(slot)), unsigned(word(slot + 4)),
                                unsigned(word(slot + 8)), unsigned(word(slot + 0xc)));
            // The read queue 006b5d30 issues nothing while [a99690] - [a99694] + [a99698] >= 3 (reads in flight).
            unsigned queued = 0;
            char reads[8 * 40 + 1];
            int readsLength = 0;
            reads[0] = 0;
            for (x86::reg32 node = word(0x00a99c40); node && node != 0x00a99c40 && queued < 100000; node = word(node))
            {
                if (queued++ < 8 && readsLength < int(sizeof(reads)) - 40)
                    readsLength += snprintf(reads + readsLength, sizeof(reads) - readsLength, " %08x:%08x:%08x:%08x",
                                            unsigned(node), unsigned(word(node + 0xc)), unsigned(word(node + 0x1c)),
                                            unsigned(word(node + 0x10)));
            }
            pf::logInfo("memory: read queue [a99690] %u [a99694] %u [a99698] %u [a62ed4] %u [a9968c] %08x; %u queued "
                        "(node:+c:+1c:+10)%s", unsigned(word(0x00a99690)), unsigned(word(0x00a99694)),
                        unsigned(word(0x00a99698)), unsigned(word(0x00a62ed4)), unsigned(word(0x00a9968c)), queued, reads);
            // The issued reads ([a99698] of them): list 0xa99a94, appended at 006b5e93; 006b4760 completes only the
            // first, when its status +0x40 is 2 (done) or 3 (error). Run 312: 3 issued, 1 file read logged.
            unsigned issued = 0;
            for (x86::reg32 node = word(0x00a99a94); node && node != 0x00a99a94 && issued < 16; node = word(node))
            {
                ++issued;
                pf::logInfo("memory: issued read %08x: status +40 %u, +8 %08x +c %08x +10 %08x +14 %08x +18 %08x "
                            "+1c %08x +20 %08x +24 %08x +28 %08x +2c %08x +30 %08x +34 %08x +38 %08x +3c %08x",
                            unsigned(node), unsigned(word(node + 0x40)), unsigned(word(node + 8)),
                            unsigned(word(node + 0xc)), unsigned(word(node + 0x10)), unsigned(word(node + 0x14)),
                            unsigned(word(node + 0x18)), unsigned(word(node + 0x1c)), unsigned(word(node + 0x20)),
                            unsigned(word(node + 0x24)), unsigned(word(node + 0x28)), unsigned(word(node + 0x2c)),
                            unsigned(word(node + 0x30)), unsigned(word(node + 0x34)), unsigned(word(node + 0x38)),
                            unsigned(word(node + 0x3c)));
            }
            pf::logInfo("memory: %u issued reads in list 0xa99a94; [a99660] %08x [a99664] %08x [a99668] %08x",
                        issued, unsigned(word(0x00a99660)), unsigned(word(0x00a99664)), unsigned(word(0x00a99668)));
            // Job worker threads (entry 008d6b40, threads 6 and 10): the parameter object has +4 running, +8 queue
            // head, +0xc tail, +0x10 count; each job runs through [job + 0x44] (008d6b9a).
            for (unsigned index = 0; index < 4; ++index)
            {
                const x86::reg32 worker = win32::kernel32::threadParameter(0x008d6b40, index);
                if (!worker)
                    break;
                char jobs[8 * 48 + 1];
                int jobsLength = 0;
                jobs[0] = 0;
                unsigned count = 0;
                for (x86::reg32 job = word(worker + 8); job && count < 8; job = word(job), ++count)
                    jobsLength += snprintf(jobs + jobsLength, sizeof(jobs) - jobsLength, " %08x:%08x:%08x:%08x",
                                           unsigned(job), unsigned(word(job + 4)), unsigned(word(job + 8)),
                                           unsigned(word(job + 0xc)));
                pf::logInfo("memory: job worker %u at %08x: running %u head %08x tail %08x count %u; words +0 %08x "
                            "+14 %08x +18 %08x +1c %08x +20 %08x; jobs (job:+4:+8:+c)%s",
                            index, unsigned(worker), unsigned(word(worker + 4) & 0xff), unsigned(word(worker + 8)),
                            unsigned(word(worker + 0xc)), unsigned(word(worker + 0x10)), unsigned(word(worker)),
                            unsigned(word(worker + 0x14)), unsigned(word(worker + 0x18)), unsigned(word(worker + 0x1c)),
                            unsigned(word(worker + 0x20)), jobs);
            }
        });
        // The city (L5RA.BUN) also has a permanent section, number 2500, of 74.4 MB that 0079ebf4 takes from the
        // main heap, so on the Vita the pool has to shrink by about that much: 139 MB (PC) -> ~37 MB.
        // 24000 KB until v0.1.3: a quick race with top-tier cars (Lamborghini) loads ~10 MB per car and needed
        // more than 36 MB (run 299: 33.7 MB taken, still loading); with too little the car loader 0xb77018 waits
        // for room forever and the race never starts (runs 294-299, issue #1). The extra 22 MB: 10 MB more arena
        // (memmap.cpp), the rest from the reclaimable buffer and texture copies.
        // Track part of that pool: 0x445c000 / 0x441c000 in the PC code (006b6ef2, 00699a68), patched by
        // generate.py PATCHES to read the slot 0x00c2b400.
        // Run 78: 20 MB left the free roam waiting 8-9 s for track sections at every new area (frozen picture,
        // the world filling in afterwards); 50 MB streams ahead without long stops (arena: ~108 MB were free).
        // 46 MB since 2026-11-18: with 50 MB the career load after the intro race lacked ~300 KB of main heap
        // (stopgap until the 74 MB city section is handled; confirmed by the user).
        // With the DMR plugin the arena is 8 MB larger and 6 MB of that go to the track pool, on top of the setting.
        // 64 MB from v0.8.8 on, since the city's 74 MB texture section loads pack by pack (city_packs.cpp): 72.6 MB
        // of the arena no longer stay empty for it. A settings file that still holds the old default 46000 gets
        // the new one.
        // The eighth racer: the vehicle creator counts a flat 6397 KB per racing car (table 0x00a77440, 007b1240)
        // against the car part and creates no car that would not fit (006d86f0, without a message): 7 racers =
        // 44779 KB fitted 46000 KB, the eighth (51176 KB) did not and stood in the results without a car. What the
        // cars really take is far less (14-15 MB for 8 tier 3 racers of 4 models; the car part's use peaked at
        // 32 MB in career runs). First fix (2026-12-23 morning): car part 53000 KB, taken from the track part (63
        // instead of 70 MB). But the old 52 MB track part gave up 12-22 MB of sections while driving from one
        // section of the casino district into the next, and those amounts fit two sections' sets at full size
        // (206 + 221 = 69.7 MB): 63 MB would give up ~7 MB there. So the pools stay as released (cars 46000, track
        // 64000 + 6000) and the COUNT gets smaller instead: see racerKb below.
        const int dmrBonusKb = win32::MemMap::dmrTrackBonusKb();
        // With city_packs=off the 72.6 MB reservation is back, and the old pools with it (46 MB each).
        const bool pieces = nfsc::citypacks::enabled();
        const int trackDefault = pieces ? 64000 : 46000;
        int trackSetting = trackDefault;
        const bool trackSet = pf::Config::tryGetInt("stream_track_kb", &trackSetting);
        if (trackSet && trackSetting == 46000 && pieces)
        {
            trackSetting = trackDefault;
            pf::logInfo("memory: stream_track_kb=46000 (the default until v0.8.7) read as the new default %d",
                        trackDefault);
        }
        const int subPoolKb = pf::Config::getInt("stream_subpool_kb", 46000);
        app.getMemory<x86::reg32>(0x00a62c48) = x86::reg32(subPoolKb);
        pf::logInfo("memory: streaming sub-pool [0xa62c48] %d KB (PC: 65000)", subPoolKb);
        // The count per racing car: the table's entries "Player" (0x00a77440) and "Racing" (0x00a77460) hold 6397
        // KB at +0x10, which 007b1240 returns for a car of that use (its only reader). Eight racers are counted so
        // that they fit the car part with 1824 KB left for traffic models (what 53000 KB left after 8 x 6397), but
        // never as less than the 5522 KB of the default 46000 KB: a smaller car part holds fewer racers, as before,
        // and does not count cars into room they do not have (their real use peaked at 32 MB in career runs).
        // Setting car_count_kb sets the number by hand (0 = this rule; 6397 = the game's own).
        int racerKb = pf::Config::getInt("car_count_kb", 0);
        if (racerKb <= 0)
            racerKb = std::max(5522, std::min(6397, (subPoolKb - 1824) / 8));
        if (app.getMemory<x86::reg32>(0x00a77450) == 6397 && app.getMemory<x86::reg32>(0x00a77470) == 6397)
        {
            app.getMemory<x86::reg32>(0x00a77450) = x86::reg32(racerKb);
            app.getMemory<x86::reg32>(0x00a77470) = x86::reg32(racerKb);
            pf::logInfo("memory: a racing car counts %d KB against the car part (the game's table: 6397): eight are "
                        "%d of %d KB", racerKb, racerKb * 8, subPoolKb);
        }
        else
        {
            pf::logError("memory: the car size table does not hold 6397 KB (%u, %u): left alone",
                         unsigned(app.getMemory<x86::reg32>(0x00a77450)),
                         unsigned(app.getMemory<x86::reg32>(0x00a77470)));
        }
        const int trackKb = trackSetting + dmrBonusKb;
        app.getMemory<x86::reg32>(0x00c2b400) = x86::reg32(trackKb) * 1024u;
        pf::logInfo("memory: streaming track part [0xc2b400] %d KB (PC: 70000; +%d KB with DMR)", trackKb, dmrBonusKb);
        // Track section buffers: generate.py PATCHES turn the streamer's oversized-section allocation into malloc
        // and its frees into free; free passes the game allocator's own blocks on to bFree (00476d70).
        win32::msvcr71::setForeignFree(0x00476d70);
        // The city section (74,368,384 bytes) needs one free range of that size. Before its first load the arena
        // fills from both ends and splits up: run 296 (car pool 40 MB, quick race from the menu) had 88.7 MB free
        // but no range over 68.5 MB. Reserve the top of the arena for it from the start (memmap.cpp soft
        // reservation; other blocks go there only when nothing else fits). Setting city_reserve=off turns it off.
        // With city_packs (default) that section is never in memory in one piece: nothing to reserve.
        nfsc::citypacks::install(app);
        if (!nfsc::citypacks::active() && pf::Config::getBool("city_reserve", true))
            win32::MemMap::reserveTop(74368384);
        // Texture-pack chunk handlers: unlink pending pack data on unload (run 74 crash, texturepacks.cpp).
        nfsc::installTexturePackFix(app);
        nfsc::installMovies(app);
        // The EA audio thread runs in parallel with the game, as on PC (audio_thread.cpp).
        nfsc::installUnlockedAudio(app);
        // Far cars' engine layers silenced on the audio thread (engine_audio_lod.cpp, setting engine_audio_lod).
        nfsc::installEngineAudioLod(app);
        if (&nfsc::installMixerSplit)
            nfsc::installMixerSplit(app);
        // The draw-list flush on a worker core (flush_offload.cpp, setting flush_offload).
        nfsc::installFlushOffload(app);
        // Main_DisplayFrame on a thread of its own (display_thread.cpp, setting display_thread).
        nfsc::display::configure();
        // EAXSound::Update on a thread of its own (sound_thread.cpp, setting sound_thread); before guest code runs, so
        // every allocator call sees the same lock setting.
        nfsc::sound::configure();
        installBotPower(app);
        installBotDriftWin(app);
        installBotMaxUpgrades(app);
        installAwardPointsGuard(app);
        pf::gxm::setDescriptorRelief(&win32::File::parkIdle);
        // Setting audio_thread_core: the core of the EA audio thread (0x008a800c). "audio" (default, core 2: SceAudioOut
        // mixer and timer service), "helper" (core 3 with CapUnlocker, shared with the other guest threads, io, a job
        // phase worker and a GXM command list worker) or "render" (core 1). Runs 229-236: on core 3 the game spent
        // ~4 ms per frame re-taking the execution lock after its waits (a helper thread holding the lock preempted by
        // this priority-15 thread on the same core); on core 2 0.3 ms, and the SND lock waits halve: +8 % fps.
        {
            const std::string core = pf::Config::getString("audio_thread_core", "audio");
            if (core == "audio")
                win32::scheduler::setThreadRole(0x008a800c, pf::cores::Audio, "EA audio");
            else if (core == "render")
                win32::scheduler::setThreadRole(0x008a800c, pf::cores::Render, "EA audio");
            pf::logInfo("audio: EA audio thread core role %s (audio_thread_core)", core.c_str());
        }
        // Audio pool (0051f780, patched to read the slot 0x00c2b404): 32 MB on PC.
        const int audioKb = pf::Config::getInt("audio_pool_kb", 32768);
        app.getMemory<x86::reg32>(0x00c2b404) = x86::reg32(audioKb) * 1024u;
        pf::logInfo("memory: audio pool [0xc2b404] %d KB (PC: 32768)", audioKb);
        // Widescreen: HUD/menu layout and projection slots for the 960x544 display (widescreen.cpp).
        nfsc::installWidescreen(app);
        // [0xa9e6d8] is the game's skip-movies switch (Extra Options): a front-end movie object (005baea0, type 7)
        // that finds it set posts "movie done" (0xc3960eb9) at once. Movies play (libavcodec's VP6, movies.cpp) but
        // below real time (~47 ms per 1024x512 frame on the Vita); with the PC converter's .mp4 copies the hardware
        // decoder plays them at full speed. skip_movies: auto (default) plays them when the movies folder holds .mp4
        // files, on skips them, off plays them (also from the .vp6 alone). Old values 1/0 mean on/off.
        {
            const std::string mode = pf::Config::getString("skip_movies", "auto");
            bool skip;
            if (mode == "on" || mode == "1" || mode == "true")
                skip = true;
            else if (mode == "off" || mode == "0" || mode == "false")
                skip = false;
            else
            {
                int mp4 = 0;
                const SceUID dir = sceIoDopen((s_dataDirectory + "/MOVIES").c_str());
                if (dir >= 0)
                {
                    SceIoDirent entry;
                    while (sceIoDread(dir, &entry) > 0)
                    {
                        const size_t n = strlen(entry.d_name);
                        if (n > 4 && strcasecmp(entry.d_name + n - 4, ".mp4") == 0)
                            ++mp4;
                    }
                    sceIoDclose(dir);
                }
                skip = mp4 == 0;
                pf::logInfo("movies: skip_movies=auto, %d .mp4 copies in MOVIES: %s", mp4,
                            skip ? "skipped" : "played");
            }
            if (skip)
            {
                app.getMemory<x86::reg32>(0x00a9e6d8) = 1;
                pf::logInfo("movies: skipped ([0xa9e6d8] = 1, setting skip_movies)");
            }
        }
        // EA's audio thread (start 008a800c, loop 008a7de6) mixes what is due since its start time (008a7c75:
        // elapsed ms * rate - mixed) in 256-sample chunks under the execution lock; after a stall it mixed slower
        // than real time and never let the game run again (run 55). Its clock is paced instead.
        // Run 76: after loads it still fell behind and mixed back to back for 8-20 s (frozen picture, sound fine):
        // the step per call is 20 ms (setting audio_paced_step) and its sleeps last at least audio_duty % of the
        // time it worked (default 100: at most about half of the lock).
        win32::winmm::setPacedThreadStart(0x008a800c,
                                          uint32_t(std::max(5, pf::Config::getInt("audio_paced_step", 20))));
        win32::winmm::setPacedDuty(uint32_t(std::max(0, pf::Config::getInt("audio_duty", 100))));
        // The loop ends each pass with Sleep(next pass's time - now), and with Sleep(1) when that time is already
        // past (0x008a7fa3..0x008a7fef): a mixer that is behind still sleeps a millisecond per pass. Setting
        // audio_late_sleep_us: that Sleep(1) lasts this many microseconds instead (0: as asked).
        win32::winmm::setPacedLateSleepUs(uint32_t(std::max(0, pf::Config::getInt("audio_late_sleep_us", 0))));
        // The mixing rate comes from the game's own list (0x00a04240: 22050, 24000, 32000, 44100, 48000 Hz and two
        // empty entries; 0x008a827a keeps those between the device's lowest and highest rate that open), so a
        // highest rate under 22050 left it none and it mixed at 48000 (run snd3). Setting audio_max_rate under
        // 22050: that rate goes into the first empty entry. The mixer's work is per 256 frames, so a chunk then
        // has 256 / rate seconds instead of 11.6 ms (14.2 ms at 18000, 16 ms at 16000).
        {
            const int rate = std::min(std::max(pf::Config::getInt("audio_max_rate", 16000), 8000), 48000);
            if (rate < 22050)
            {
                app.getMemory<float>(0x00a04254) = float(rate);
                pf::logInfo("audio: %d Hz added to the game's list of mixing rates ([0x00a04254] = %.0f, setting "
                            "audio_max_rate)", rate, double(app.getMemory<float>(0x00a04254)));
            }
        }
        // Direct boot (as NFSUG2_VITA's boot_race): the game's own SkipFE debug switch [0xa9e620] skips the front
        // end into a quick race. Its settings live in the debug-variable block serialised by 006bf080 and are
        // copied into the race parameters (0xa7a1a8...) by 007a9b90: track number [0xa6313c] (PC default 5000,
        // -1 -> 2000 at 006bf060), opponents [0xa63154] (2), laps [0xa63150] (1), player car preset [0xa63184]
        // ("M3GTRCAREERSTART"). For test runs without pressing through the menus.
        s_aiDrive = pf::Config::getBool("ai_drive", false);
        s_botCrew = pf::Config::getBool("bot_crew", s_aiDrive);
        s_botShortcuts = pf::Config::getInt("bot_shortcuts", s_aiDrive ? 5 : 0);
        if (s_botShortcuts > 0)
            pf::logInfo("bot_shortcuts: the bot's road navigation runs as type %d (the scout's is 5)", s_botShortcuts);
        if (s_botCrew)
            pf::logInfo("bot_crew: the bot activates the crew member whenever the game allows it");
        nfsc::installPad();
        win32::d3d9::bridge::setPresentHook(framePresent);
        // Setting console_lighting (default on): the Xbox 360 lighting of the PC's WidescreenFix / FusionFix
        // (GRAPHICS.ConsoleLighting): power 1.35 in the in-game cvVertexPowerBrightness vector (PC data 2.0); the
        // brightness half is in d3dx9_fx.cpp consoleLighting.
        if (pf::Config::getBool("console_lighting", true))
        {
            const float power = 1.35f;
            memcpy(win32::g_guestBase + 0x00a6c204, &power, 4);
        }
        if (pf::Config::getBool("boot_race", false))
        {
            app.getMemory<x86::reg32>(0x00a9e620) = 1;
            const int track = pf::Config::getInt("boot_track", 5000);
            const int opponents = pf::Config::getInt("boot_opponents", 2);
            app.getMemory<x86::reg32>(0x00a6313c) = x86::reg32(track);
            app.getMemory<x86::reg32>(0x00a63154) = x86::reg32(opponents);
            // Traffic: in a SkipFE race the race status has no race parameters ([[0xa98284]+0x6a1c] stays null, run
            // 135), so the spawner's density 00422cc0 takes the SkipFE branch: clamp([0xa9e640] * 0.01, 0, 1)
            // unless [0xa9e644] is set. [0xa9e640] is therefore on a 0..100 scale (the setup 0075e446 also feeds
            // it * 100 into attribute 0xc64bc341, clamped to 100, which nothing reads without race parameters).
            // Runs 126-133 wrote the 0..1 fraction itself: density 0.003, no traffic. For scale: free roam = 1.0,
            // Quick Race traffic Low/Medium/High = 0.03/0.10/0.50. Setting boot_traffic: 0..1 (default 0.3).
            const float traffic = std::max(0.0f, std::min(1.0f, float(atof(pf::Config::getString("boot_traffic", "0.3")))));
            const float trafficPercent = traffic * 100.0f;
            memcpy(win32::g_guestBase + 0x00a9e640, &trafficPercent, 4);
            app.getMemory<x86::reg8>(0x00a9e644) = 0;
            pf::logInfo("boot: SkipFE race ([0xa9e620] = 1), track %d, %d opponents, traffic %.2f", track, opponents,
                        double(traffic));
            // Setting boot_car: the player's car preset (pointer [0xa63184], PC "M3GTRCAREERSTART"); the Quick Race
            // presets in GLOBAL/gameplay.bin are CS_<car>, e.g. CS_RX7 (tier 1), CS_DB9, CS_GALLARDO, CS_SLR.
            const std::string car = pf::Config::getString("boot_car", "");
            if (!car.empty() && car.size() < 64)
            {
                static win32::MemMap* s_carName = new win32::MemMap(4096, win32::MemMap::High, pf::perf::AllocOther);
                const x86::reg32 name = s_carName->getBlockStart();
                memcpy(win32::g_guestBase + name, car.c_str(), car.size() + 1);
                app.getMemory<x86::reg32>(0x00a63184) = name;
                pf::logInfo("boot: player car preset %s", car.c_str());
            }
        }
        std::vector<win32::Section>().swap(sections);
        std::vector<uint8_t>().swap(image);
        nfsc::bankcode::install(app);
        if (!win32::File::setCurrentDirectory(s_guestGameFolder))
            pf::fatal("%s (the game folder) is missing", s_guestGameFolder);
        app.execute();
        win32::d3d9::bridge::drain();
    }
    pf::logInfo("NFSCVita exiting");
    pf::gxm::Device::get().shutdown();
    pf::logShutdown();
    sceKernelExitProcess(0);
    return 0;
}
