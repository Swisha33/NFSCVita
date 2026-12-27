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
#include <platform/time.h>
#include <recomp.h>
#include <x86.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <string>

namespace nfsc
{

void sub_422cc0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7da590_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_4366c0_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

using x86::reg32;

// The game's rigid bodies: count [0xaaa248] and table 0xaaa148 (64 slots, filled at 007071a9, cleared at 00709561).
// The vehicle creator 006daa80 gives up (00761270: count < 0x40 fails) when all 64 are taken. The text lists the
// count and how many bodies each kind of owner ([body + 0x2c], by its vtable) has.
std::string bodyText()
{
    reg32 kinds[8] = {};
    unsigned each[8] = {}, used = 0, other = 0;
    for (reg32 slot = 0; slot < 64; ++slot)
    {
        const reg32 body = rc::ld32(0x00aaa148 + slot * 4);
        if (!body || !win32::MemMap::isGuestRange(body, 0x100))
            continue;
        ++used;
        const reg32 owner = rc::ld32(body + 0x2c);
        const reg32 kind = owner && win32::MemMap::isGuestRange(owner, 4) ? rc::ld32(owner) : 0;
        unsigned k = 0;
        while (k < 8 && each[k] && kinds[k] != kind)
            ++k;
        if (k == 8)
        {
            ++other;
            continue;
        }
        kinds[k] = kind;
        ++each[k];
    }
    char text[256];
    int n = snprintf(text, sizeof(text), "bodies %u (table %u):", unsigned(rc::ld32(0x00aaa248)), used);
    for (unsigned k = 0; k < 8 && each[k]; ++k)
        n += snprintf(text + n, sizeof(text) - n, " %08x x%u", unsigned(kinds[k]), each[k]);
    if (other)
        snprintf(text + n, sizeof(text) - n, " other x%u", other);
    return text;
}

// The car memory budget of the vehicle creator (006d86f0): every vehicle in the list at 0xa9e728 (link at +0xd0)
// counts its car's size [+0x1a8] (type [+0x1a4]); a type whose kind [[0xb74ccc] + type * 0xd0 + 0x94] is 1 or 2
// counts once however many cars use it (006d41d0). A new car that would push the sum over the capacity [0xb77084]
// (the car sub-pool, stream_subpool_kb) is not created when no unused car can go: the racer then has no car.
// Also the car sub-pool's own free list (game pool [0xa7974c]): what is really free.
std::string carBudgetText()
{
    reg32 seen[40];
    unsigned seenCount = 0, cars = 0;
    uint64_t sum = 0;
    char list[400];
    int n = 0;
    list[0] = 0;
    const reg32 types = rc::ld32(0x00b74ccc);
    for (reg32 node = rc::ld32(0x00a9e728); node && node != 0x00a9e728 && cars < 40; ++cars)
    {
        if (!win32::MemMap::isGuestRange(node - 0xd0, 0x1b0))
            break;
        const reg32 vehicle = node - 0xd0, type = rc::ld32(vehicle + 0x1a4), size = rc::ld32(vehicle + 0x1a8);
        const reg32 kind = types && type < 0x5f ? rc::ld32(types + type * 0xd0 + 0x94) : 0xff;
        bool known = false;
        for (unsigned k = 0; k < seenCount; ++k)
            known = known || seen[k] == type;
        const bool shared = known && (kind == 1 || kind == 2);
        if (!shared)
            sum += size;
        if (!known && seenCount < 40)
            seen[seenCount++] = type;
        if (n < int(sizeof(list)) - 24)
            n += snprintf(list + n, sizeof(list) - n, " %u:%u%s", unsigned(type), unsigned(size >> 10),
                          shared ? "s" : kind == 1 || kind == 2 ? "t" : "");
        node = rc::ld32(vehicle + 0xd0);
    }
    const reg32 poolId = rc::ld32(0x00a7974c);   // the pool 007e4910 makes of the car loader's block
    const reg32 pool = poolId < 16 ? rc::ld32(0x00a84c20 + poolId * 4) : 0;
    reg32 largest = 0, total = 0, blocks = 0;
    if (pool && win32::MemMap::isGuestRange(pool, 16))
        for (reg32 at = rc::ld32(pool + 4); at && at != pool + 4 && blocks < 100000; at = rc::ld32(at), ++blocks)
        {
            if (!win32::MemMap::isGuestRange(at, 12))
                break;
            const reg32 size = rc::ld32(at + 8);
            largest = std::max(largest, size);
            total += size;
        }
    char text[640];
    snprintf(text, sizeof(text), "car_budget: capacity %u KB, counted %u KB in %u vehicles (type:KB, t shared kind, s "
             "not counted):%s | sub-pool free %u KB in %u blocks, largest %u KB", unsigned(rc::ld32(0x00b77084) >> 10),
             unsigned(sum >> 10), cars, list, unsigned(total >> 10), unsigned(blocks), unsigned(largest >> 10));
    return text;
}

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

// Setting race_pack_log (development, on with bot_pack): how close the player's car is to the other racers (crew car
// included), sampled at every AI step, one line per 10 s of race. Setting bot_pack (development, for the test bot;
// runs hb1-hb3 of 2026-12-27): keeps it among them: its engine runs between x1 and x bot_power, by how far the
// middle car of the others is ahead, and it uses the nitrous only while behind (main.cpp engineUpdate); with
// bot_pack_hold below 1 it also runs below x1 while it leads.
struct Pack
{
    struct Car { reg32 self; float along, distance; bool fresh; };
    Car      cars[16] = {};
    unsigned count = 0;
    float    x = 0, y = 0, z = 0, dx = 0, dy = 0, dz = 0;   // player: position, unit direction of travel
    bool     known = false, moving = false;
    float    power = 1.0f, ahead = 0.0f, hold = 1.0f;
    reg32    race = 0;
    // 10 s sums
    uint32_t since = 0, samples = 0, inPack = 0;
    double   nearest = 0, second = 0, in50 = 0, in100 = 0, middle = 0, powers = 0, leading = 0, holds = 0;
};
Pack s_pack;

bool packDrive()
{
    static pf::LazyBool setting;
    return setting.get("bot_pack", false);
}

// Setting bot_pack_hold (development, with bot_pack; default 1 = off): the bot's engine power while it leads. At
// standard power the bot broke away in 5 of 16 Quick Races (the others 100-500 m behind, runs lp0a, lp0b, em3a,
// em9b, em3b of 2026-12-27), which makes the race useless for a figure among other cars.
float packHold()
{
    static float s_hold = -1.0f;
    if (s_hold < 0.0f)
    {
        s_hold = std::min(std::max(float(atof(pf::Config::getString("bot_pack_hold", "1"))), 0.2f), 1.0f);
        if (s_hold < 1.0f)
            pf::logInfo("bot_pack_hold: the bot's engine runs down to x%.2f while it leads the middle car of the "
                        "others by 10-60 m", double(s_hold));
    }
    return s_hold;
}

bool packLog()
{
    static pf::LazyBool setting;
    return setting.get("race_pack_log", false) || packDrive();
}

// race_pack_log: the order of the race every 5 s with every car's distance to the bot. GRaceStatus [0xa98284]: racer
// records of 0x384 bytes from +0x18 (006121e0), their count +0x6a08 (00612230). Record: +0 vehicle handle (0060cba0
// in the table [0xaa26b4], [0xaa26bc] entries -> object, +4 its simable), +8 name, +0x34 rank from 1 (006129c0 and
// 00612200 take the record with 1 as the leader's), +0x3c percent of the race, +0x48 percent of the lap, +0x4c laps done,
// +0x50 checkpoints (run trk1, 2026-12-22: dumps every 10 s; ranks and names equal to the HUD's list). Position: simable
// virtual +0x54 (rigid body, 0062c3aa), its virtual +0x20 (pointer to it, 006d7ea0). The player's simable: [[0xa9ff5c]]
// virtual +4.
void racerOrder(win32::WinApplication* app, x86::CPU& cpu)
{
    static uint32_t s_last = 0, s_start = 0;
    static reg32 s_race = 0;
    const uint32_t now = pf::ticksUsLow();
    const reg32 status = rc::ld32(RaceStatus);
    if (status != s_race || now - s_last > 30000000u)
    {
        s_race = status;
        s_start = s_last = now;
    }
    else if (now - s_last < 5000000u)
        return;
    s_last = now;
    const reg32 count = std::min<reg32>(rc::ld32(status + 0x6a08), 16);
    const reg32 list = rc::ld32(0x00a9ff64) ? rc::ld32(rc::ld32(0x00a9ff5c)) : 0;
    const reg32 mine = list ? guestCall(app, cpu, rc::ld32(rc::ld32(list) + 4), list, {}) : 0;
    struct Racer { reg32 rank, handle, simable; float percent, x, y, z; bool at; char name[17]; } r[16] = {};
    int me = -1;
    for (reg32 i = 0; i < count && !cpu.terminate; ++i)
    {
        const reg32 record = status + 0x18 + i * 0x384, handle = rc::ld32(record);
        r[i].rank = rc::ld32(record + 0x34);
        r[i].percent = rc::ldf32(record + 0x3c);
        r[i].handle = handle;
        for (unsigned c = 0; c < 16; ++c)
        {
            const char ch = char(rc::ld8(record + 8 + c));
            if (ch < 33 || ch > 126)
                break;
            r[i].name[c] = ch;
        }
        if (!handle)
            continue;
        // cdecl, three arguments: first and last entry of the handle table, the handle.
        const reg32 table = rc::ld32(0x00aa26b4);
        const reg32 object = guestCall(app, cpu, 0x0060cba0, 0, { table, table + rc::ld32(0x00aa26bc) * 8, handle });
        r[i].simable = object ? rc::ld32(object + 4) : 0;
        if (!r[i].simable)
            continue;
        if (r[i].simable == mine)
            me = int(i);
        const reg32 body = guestCall(app, cpu, rc::ld32(rc::ld32(r[i].simable) + 0x54), r[i].simable, {});
        if (!body)
            continue;
        const reg32 at = guestCall(app, cpu, rc::ld32(rc::ld32(body) + 0x20), body, {});
        if (!at)
            continue;
        r[i].x = rc::ldf32(at), r[i].y = rc::ldf32(at + 4), r[i].z = rc::ldf32(at + 8);
        r[i].at = true;
    }
    if (cpu.terminate)
        return;
    // Once per race and again 20 s in: every record's own words (which racer has no car, and what kind it is).
    static reg32 s_listed = 0;
    static unsigned s_lists = 0;
    if (s_listed != status)
    {
        s_listed = status;
        s_lists = 0;
    }
    if (s_lists < 2 && (s_lists == 0 || now - s_start >= 20000000u))
    {
        ++s_lists;
        for (reg32 i = 0; i < count; ++i)
        {
            const reg32 record = status + 0x18 + i * 0x384;
            pf::logInfo("race_record %u %-10s handle %08x simable %08x index %d +2c %d kind %d rank %d +38 %d percent %.1f "
                        "+41 %02x +1c8 %08x +1d0 %08x", unsigned(i), r[i].name, unsigned(r[i].handle),
                        unsigned(r[i].simable), int(rc::ld32(record + 0x28)), int(rc::ld32(record + 0x2c)),
                        int(rc::ld32(record + 0x30)), int(rc::ld32(record + 0x34)), int(rc::ld32(record + 0x38)),
                        double(r[i].percent), unsigned(rc::ld8(record + 0x41)), unsigned(rc::ld32(record + 0x1c8)),
                        unsigned(rc::ld32(record + 0x1d0)));
        }
        pf::logInfo("race_record: %u records, %u players [0xa9f1ec], handle table %u entries, opponents wanted "
                    "[status+0x6a0c] %d, +0x6a14 %d, +0x6a18 %d | %s", unsigned(rc::ld32(status + 0x6a08)),
                    unsigned(rc::ld32(0x00a9f1ec)), unsigned(rc::ld32(0x00aa26bc)), int(rc::ld32(status + 0x6a0c)),
                    int(rc::ld32(status + 0x6a14)), int(rc::ld32(status + 0x6a18)), bodyText().c_str());
        pf::logInfo("%s", carBudgetText().c_str());
    }
    char text[640];
    int n = snprintf(text, sizeof(text), "race_order: %u s, bot %d of %u:", unsigned((now - s_start) / 1000000u),
                     me >= 0 ? int(r[me].rank) : -1, unsigned(count));
    for (reg32 rank = 1; rank <= count; ++rank)
        for (reg32 i = 0; i < count && n < int(sizeof(text)) - 48; ++i)
        {
            if (r[i].rank != rank)
                continue;
            if (int(i) == me)
                n += snprintf(text + n, sizeof(text) - n, " %u=BOT %.1f%%", unsigned(rank), double(r[i].percent));
            else if (me >= 0 && r[i].at && r[me].at)
            {
                const float dx = r[i].x - r[me].x, dy = r[i].y - r[me].y, dz = r[i].z - r[me].z;
                n += snprintf(text + n, sizeof(text) - n, " %u=%s %.1f%% %.0fm", unsigned(rank), r[i].name,
                              double(r[i].percent), std::sqrt(double(dx * dx + dy * dy + dz * dz)));
            }
            else
                n += snprintf(text + n, sizeof(text) - n, " %u=%s %.1f%% %s", unsigned(rank), r[i].name,
                              double(r[i].percent), !r[i].handle ? "no-handle" : !r[i].simable ? "no-car" : "no-body");
        }
    pf::logInfo("%s", text);
}

// All cars seen once since the last call: the figures of this step.
void packStep()
{
    Pack& p = s_pack;
    float along[16], distance[16];
    unsigned n = 0;
    for (unsigned i = 0; i < p.count; ++i)
        if (p.cars[i].fresh)
        {
            along[n] = p.cars[i].along;
            distance[n++] = p.cars[i].distance;
            p.cars[i].fresh = false;
        }
    if (!n || !p.moving)
        return;
    std::sort(along, along + n);
    std::sort(distance, distance + n);
    p.ahead = along[n / 2];
    unsigned in50 = 0, in100 = 0, front = 0;
    for (unsigned i = 0; i < n; ++i)
    {
        in50 += distance[i] <= 50.0f;
        in100 += distance[i] <= 100.0f;
        front += along[i] > 0.0f;
    }
    // From x1 level with the middle car to the full power 80 m behind it.
    p.power = p.ahead <= 0.0f ? 0.0f : p.ahead >= 80.0f ? 1.0f : p.ahead / 80.0f;
    // bot_pack_hold: from x1 with the middle car 10 m behind down to the setting's factor 60 m behind.
    const float lead = -p.ahead - 10.0f;
    p.hold = lead <= 0.0f ? 1.0f : 1.0f - (1.0f - packHold()) * std::min(lead / 50.0f, 1.0f);
    p.holds += p.hold;
    ++p.samples;
    p.nearest += distance[0];
    p.second += distance[n > 1 ? 1 : 0];
    p.in50 += in50;
    p.in100 += in100;
    p.inPack += in100 >= 2;
    p.middle += p.ahead;
    p.powers += p.power;
    p.leading += front;
    const uint32_t now = pf::ticksUsLow();
    if (!p.since)
        p.since = now;
    if (now - p.since < 10000000u)
        return;
    const double s = p.samples;
    pf::logInfo("race_pack: 10 s, %u other cars: nearest %.0f m, second %.0f m; within 50 m %.1f, within 100 m %.1f cars; "
                "two or more within 100 m %.0f %% of the time; %.1f cars in front; the middle car %.0f m ahead; extra "
                "power %.0f %%, held at x%.2f", n, p.nearest / s, p.second / s, p.in50 / s, p.in100 / s,
                p.inPack * 100.0 / s, p.leading / s, p.middle / s, p.powers * 100.0 / s, p.holds / s);
    p.samples = p.inPack = 0;
    p.nearest = p.second = p.in50 = p.in100 = p.middle = p.powers = p.leading = p.holds = 0;
    p.since = now;
}

// One opponent's AI step.
void packSample(win32::WinApplication* app, x86::CPU& cpu, reg32 self)
{
    Pack& p = s_pack;
    const reg32 race = rc::ld32(RaceStatus);
    if (race != p.race)
    {
        p = Pack();
        p.race = race;
    }
    const reg32 owner = rc::ld32(self + 0x40);
    const reg32 player = rc::ld32(0x00a9f1ec) ? rc::ld32(rc::ld32(0x00a9f1e4)) : 0;
    if (!owner || !player)
        return;
    unsigned i = 0;
    while (i < p.count && p.cars[i].self != self)
        ++i;
    if (i == p.count)
    {
        if (p.count == 16)
            return;
        p.cars[p.count++].self = self;
    }
    if (p.cars[i].fresh)    // this car again: a step is complete
    {
        packStep();
        racerOrder(app, cpu);
        if (cpu.terminate)
            return;
        const reg32 at = guestCall(app, cpu, rc::ld32(rc::ld32(player) + 0xc), player, {});
        if (!at || cpu.terminate)
            return;
        const float x = rc::ldf32(at), y = rc::ldf32(at + 4), z = rc::ldf32(at + 8);
        const float dx = x - p.x, dy = y - p.y, dz = z - p.z, d = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (!p.known || d > 1.0f)
        {
            if (p.known && d < 50.0f)
            {
                p.dx = dx / d, p.dy = dy / d, p.dz = dz / d;
                p.moving = true;
            }
            p.x = x, p.y = y, p.z = z;
            p.known = true;
        }
    }
    const reg32 o = guestCall(app, cpu, rc::ld32(rc::ld32(owner) + 0xc), owner, {});
    if (!o || cpu.terminate)
        return;
    const float dx = rc::ldf32(o) - p.x, dy = rc::ldf32(o + 4) - p.y, dz = rc::ldf32(o + 8) - p.z;
    p.cars[i].along = dx * p.dx + dy * p.dy + dz * p.dz;
    p.cars[i].distance = std::sqrt(dx * dx + dy * dy + dz * dz);
    p.cars[i].fresh = true;
}

}

// main.cpp engineUpdate: bot_pack's share (0..1) of the extra power, -1 without bot_pack.
float botPackShare()
{
    return packDrive() ? s_pack.power : -1.0f;
}

// main.cpp engineUpdate: bot_pack_hold's factor for the bot's engine (1 without bot_pack or while not leading).
float botPackHold()
{
    return packDrive() ? s_pack.hold : 1.0f;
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
    if (__builtin_expect(packLog(), 0) && rc::ld32(cpu.ecx) == RacecarVtable && inRace())
        packSample(app, cpu, cpu.ecx);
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
                "lod %d..%d fe %d..%d | %s",
                unsigned(self), unsigned(caller), int(a1), int(a2), unsigned(a3), unsigned(a4), unsigned(a5),
                unsigned(rc::ld32(GameFlow)), inRace() ? 1 : 0, int(rc::ld32(self + 8)), int(rc::ld32(self + 0xc)),
                int(rc::ld32(self + 0x10)), int(rc::ld32(self + 0x14)), bodyText().c_str());
}

}
}
