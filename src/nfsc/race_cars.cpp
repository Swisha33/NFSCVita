// Optional race settings for fewer / cheaper cars (docs/RACE-CAR-OPTIONS.md). Natives in generate.py
// NATIVE_OVERRIDES.
//
// 00422cc0 (thiscall, float in st0): the traffic spawner's density 0..1. In a race (race status [0xa98284] with
// mode +0x6a14 == 1) it is the race's own traffic percent [status + 0xbc9c] * 0.01. Setting race_traffic (percent,
// default 100) scales only that case; free roam, the SkipFE boot race and the front end keep the game's value.
//
// 007da590 (thiscall RideInfo setup: car type, usage, 3 more args): sets the car's LOD range (+0x08 min = [0xa653e0]
// - g_CarLodLevel, +0x0c max = 4; a higher index is less detail). Setting race_lod_trace=on logs every call with
// its args, the caller and the resulting range. Run qrpos (2026-12-16): usage 2 = race opponents (six RideInfos set
// up while the race loads), 0 = the player's car, 4 = traffic. Setting race_car_lod N (0-2, default 0) raises the
// opponents' minimum LOD (+0x08, which CarRenderInfo copies to +0x30c8) by N, never above the maximum (+0x0c).
//
// 004366c0 (thiscall, ret 4: float dT): AIVehicleRacecar::Update, the race opponents' AI (vtable 0x9c4f58 at +0;
// AIVehicleHuman, vtable 0x9c5260, calls it directly for the player's car, so the vtable tells them apart).
// Setting race_ai_skip N (default 1 = every frame) runs an opponent's AI only every Nth frame during a race,
// staggered by car, with the skipped time added to dT so timers keep their pace. Physics still runs every frame.
// Cars closer to the player than race_ai_near metres (default 50) always run every frame. Positions: the AI's
// owner [this + 0x40] is a vehicle (vtable 0x9e4a78) like the player [[0xa9f1e4]] (count [0xa9f1ec]); virtual
// +0xc of both (006d8230 -> 006d7ea0) returns the rigid body's position (+0x4c, virtual +0x20), else a zero vector.

#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <recomp.h>
#include <x86.h>
#include <cmath>
#include <initializer_list>

namespace nfsc
{

void sub_422cc0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7da590_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_4366c0_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

using x86::reg32;

const reg32 RaceStatus = 0x00a98284;
const reg32 GameFlow = 0x00a99bbc;

int raceTraffic()
{
    static pf::LazyInt setting;
    const int v = setting.get("race_traffic", 100);
    return v < 0 ? 0 : v > 100 ? 100 : v;
}

int carLod()
{
    static pf::LazyInt setting;
    const int v = setting.get("race_car_lod", 0);
    return v < 0 ? 0 : v > 2 ? 2 : v;
}

bool lodTrace()
{
    static pf::LazyBool setting;
    return setting.get("race_lod_trace", false);
}

const reg32 RacecarVtable = 0x009c4f58;

int aiSkip()
{
    static pf::LazyInt setting;
    const int v = setting.get("race_ai_skip", 1);
    return v < 1 ? 1 : v > 4 ? 4 : v;
}

struct AiSlot
{
    reg32 self;
    unsigned phase;
    float pending;
};
AiSlot s_ai[32];

AiSlot* aiSlot(reg32 self)
{
    static reg32 s_race;
    const reg32 race = rc::ld32(RaceStatus);
    if (race != s_race)   // a new race: forget the cars of the last one
    {
        s_race = race;
        for (AiSlot& a : s_ai)
            a = AiSlot{0, 0, 0.0f};
        pf::logInfo("race_ai_skip: opponents' AI every %d frames", aiSkip());
    }
    for (AiSlot& a : s_ai)
        if (a.self == self)
            return &a;
    for (unsigned i = 0; i < 32; ++i)
        if (!s_ai[i].self)
        {
            s_ai[i] = AiSlot{self, i, 0.0f};
            return &s_ai[i];
        }
    return nullptr;
}

// Calls a guest function below the current stack (thiscall), keeping the registers of the native's caller.
reg32 guestCall(win32::WinApplication* app, x86::CPU& cpu, reg32 fn, reg32 ecx, std::initializer_list<reg32> args)
{
    const reg32 eax = cpu.eax, ebx = cpu.ebx, ecx0 = cpu.ecx, edx = cpu.edx, esi = cpu.esi, edi = cpu.edi,
                ebp = cpu.ebp, esp = cpu.esp;
    cpu.esp = (cpu.esp - 0x100) & ~0xfu;
    for (auto it = args.end(); it != args.begin();)
    {
        cpu.esp -= 4;
        rc::st32(cpu.esp, *--it);
    }
    cpu.esp -= 4;
    rc::st32(cpu.esp, fn);
    cpu.ecx = ecx;
    app->dynamic_call(fn, cpu);
    const reg32 result = cpu.eax;
    cpu.eax = eax, cpu.ebx = ebx, cpu.ecx = ecx0, cpu.edx = edx, cpu.esi = esi, cpu.edi = edi, cpu.ebp = ebp;
    cpu.esp = esp;
    return result;
}

int nearMetres()
{
    static pf::LazyInt setting;
    return setting.get("race_ai_near", 50);
}

// Squared distance of an opponent's AI (this) to the player, or -1 when a position is missing.
float distanceSq(win32::WinApplication* app, x86::CPU& cpu, reg32 self)
{
    const reg32 owner = rc::ld32(self + 0x40);
    if (!owner || !rc::ld32(0x00a9f1ec))
        return -1.0f;
    const reg32 player = rc::ld32(rc::ld32(0x00a9f1e4));
    if (!player)
        return -1.0f;
    const reg32 p = guestCall(app, cpu, rc::ld32(rc::ld32(player) + 0xc), player, {});
    const reg32 o = guestCall(app, cpu, rc::ld32(rc::ld32(owner) + 0xc), owner, {});
    if (!p || !o || cpu.terminate)
        return -1.0f;
    static unsigned s_dumped;
    if (s_dumped < 4)
    {
        ++s_dumped;
        auto vec = [](reg32 v) { return v ? v : 0; };
        pf::logInfo("race_ai_pos: AI %08x vt %08x owner %08x vt %08x (+0xc %08x -> %08x: %.1f %.1f %.1f) player %08x "
                    "vt %08x (+0xc %08x -> %08x: %.1f %.1f %.1f) ai+0x34 %08x +0x38 %08x +0x3c %08x +0x48 %08x",
                    unsigned(self), unsigned(rc::ld32(self)), unsigned(owner), unsigned(rc::ld32(owner)),
                    unsigned(rc::ld32(rc::ld32(owner) + 0xc)), unsigned(o), double(rc::ldf32(vec(o))),
                    double(rc::ldf32(o + 4)), double(rc::ldf32(o + 8)), unsigned(player), unsigned(rc::ld32(player)),
                    unsigned(rc::ld32(rc::ld32(player) + 0xc)), unsigned(p), double(rc::ldf32(p)),
                    double(rc::ldf32(p + 4)), double(rc::ldf32(p + 8)), unsigned(rc::ld32(self + 0x34)),
                    unsigned(rc::ld32(self + 0x38)), unsigned(rc::ld32(self + 0x3c)), unsigned(rc::ld32(self + 0x48)));
    }
    const float dx = rc::ldf32(o) - rc::ldf32(p), dy = rc::ldf32(o + 4) - rc::ldf32(p + 4),
                dz = rc::ldf32(o + 8) - rc::ldf32(p + 8);
    return dx * dx + dy * dy + dz * dz;
}

bool inRace()
{
    const reg32 status = rc::ld32(RaceStatus);
    return status && rc::ld32(status + 0x6a14) == 1;
}

}

namespace native
{

void sub_422cc0(win32::WinApplication* app, x86::CPU& cpu)
{
    sub_422cc0_guest(app, cpu);
    const int percent = raceTraffic();
    if (percent == 100 || !inRace())
        return;
    const double density = cpu.fpu.pop();
    const double scaled = density * (percent / 100.0);
    cpu.fpu.push(scaled);
    static reg32 s_status, s_percent = ~0u;
    const reg32 status = rc::ld32(RaceStatus);
    const reg32 racePercent = rc::ld32(status + 0xbc9c);
    if (status != s_status || racePercent != s_percent)
    {
        s_status = status;
        s_percent = racePercent;
        pf::logInfo("race_traffic: race density %.3f (race traffic %d %%) -> %.3f (setting race_traffic %d)",
                    density, int(racePercent), scaled, percent);
    }
}

void sub_4366c0(win32::WinApplication* app, x86::CPU& cpu)
{
    const int skip = aiSkip();
    if (skip == 1 || rc::ld32(cpu.ecx) != RacecarVtable || !inRace())
    {
        sub_4366c0_guest(app, cpu);
        return;
    }
    AiSlot* a = aiSlot(cpu.ecx);
    if (!a)
    {
        sub_4366c0_guest(app, cpu);
        return;
    }
    const float dt = rc::ldf32(cpu.esp + 4);
    bool isFar = false;
    if (++a->phase % unsigned(skip) != 0 && a->pending < 0.25f)
    {
        const float d2 = distanceSq(app, cpu, cpu.ecx);
        if (cpu.terminate)
            return;
        const float nearM = float(nearMetres());
        isFar = d2 >= nearM * nearM;
        static unsigned s_logged;
        if (s_logged < 16)
        {
            ++s_logged;
            pf::logInfo("race_ai_skip: AI %08x %.0f m from the player%s", unsigned(cpu.ecx),
                        d2 >= 0 ? std::sqrt(double(d2)) : -1.0, isFar ? ", skipped" : "");
        }
    }
    if (isFar)
    {
        a->pending += dt;
        cpu.esp += 8;   // return address and dT (ret 4)
        return;
    }
    rc::stf32(cpu.esp + 4, dt + a->pending);
    a->pending = 0.0f;
    sub_4366c0_guest(app, cpu);
}

void sub_7da590(win32::WinApplication* app, x86::CPU& cpu)
{
    const int lower = carLod();
    if (lower && rc::ld32(cpu.esp + 8) == 2)   // usage 2: a race opponent
    {
        const reg32 self = cpu.ecx;
        sub_7da590_guest(app, cpu);
        const int32_t lo = int32_t(rc::ld32(self + 8)), hi = int32_t(rc::ld32(self + 0xc));
        const int32_t to = lo + lower > hi ? hi : lo + lower;
        rc::st32(self + 8, reg32(to));
        static unsigned s_logged;
        if (s_logged++ < 8)
            pf::logInfo("race_car_lod: opponent RideInfo %08x type %d: LOD %d..%d -> %d..%d", unsigned(self),
                        int(rc::ld32(self)), int(lo), int(hi), int(to), int(hi));
        return;
    }
    if (!lodTrace())
    {
        sub_7da590_guest(app, cpu);
        return;
    }
    const reg32 self = cpu.ecx, caller = rc::ld32(cpu.esp);
    const reg32 a1 = rc::ld32(cpu.esp + 4), a2 = rc::ld32(cpu.esp + 8), a3 = rc::ld32(cpu.esp + 12),
                a4 = rc::ld32(cpu.esp + 16), a5 = rc::ld32(cpu.esp + 20);
    sub_7da590_guest(app, cpu);
    static unsigned s_count;
    if (rc::ld32(GameFlow) <= 3 || ++s_count > 400)   // front end (flow <= 3): menu cars, not logged
        return;
    pf::logInfo("race_lod: RideInfo %08x setup from %08x: type %d usage %d args %08x %08x %08x, flow %u race %d -> "
                "lod %d..%d fe %d..%d",
                unsigned(self), unsigned(caller), int(a1), int(a2), unsigned(a3), unsigned(a4), unsigned(a5),
                unsigned(rc::ld32(GameFlow)), inRace() ? 1 : 0, int(rc::ld32(self + 8)), int(rc::ld32(self + 0xc)),
                int(rc::ld32(self + 0x10)), int(rc::ld32(self + 0x14)));
}

}
}
