// The order in which the track streamer loads the map's pieces while driving, and how late they come.
//
// A player's race on Medium (2026-12-29): parts of the map missing (grey) until the car was close, without a hitch.
// The streamer (00b70650) plans at every change of the road section (007a7f10): it lists the wanted sections at
// +0x330 in the order of the map's tables and gives each a priority [+0x48] (0079eee0: how soon the car gets there,
// times 100000, plus the place in the file). 0079ea00 then reserves memory for the first TWO sections without data in
// LIST order, both are read, and only then the next two are reserved: the priority decides between two sections that
// were picked without it. It is no distance either for most of the map: 0079ece0 returns 0 for a section without an
// outline [+0x58], and none of the 560 road and building sections numbered 40 to 79 has one (work/sections_static.py).
// A change of the road section at speed can want 24 sections and 16 MB, 3 s of reading: the road ahead may come last.
//
// stream_order=on: before the streamer's frame work (the main loop calls 007a7230 after 006b68d0) the listed road and
// building sections without data are put in the order in which the car gets near them. Only their own places in the
// list are exchanged; the shared texture and model sections (letters U-Z) stay where they are, and so do the stages
// (textures, models, the rest). Not while memory is short: 007a2b30 gives up the first of equally important sections
// in the list, which would then be the nearest.
//
// load_slice_near_ms (0 = off): while a missing section is within 100 m of where the car is or will be in a second,
// load_slice.cpp gives the loading service this much time a frame instead of load_slice_ms. While one section is
// unpacked in slices the next finished read waits for the service, and with it the next two reads.
//
// stream_refill=on: reads and unpacking overlap. The game reserves the next two sections only when both reads of the
// last two are acknowledged, and it acknowledges and unpacks in the same service (006b68d0) that starts queued reads
// (006b5d30): nothing is read while the second one is unpacked. Here, as soon as one of the two is acknowledged, one
// more section is reserved as 0079ea00 does it (00477230 with flags 0x2087, state 1); 007a5590 queues its read in the
// same frame and the service starts it when it has unpacked the first. At most two reads at a time, as in the game,
// only sections that belong to the running stage, and only with room for everything wanted.
//
// stream_ahead (default on): the next road section's pieces are asked for before the car is there. Six races (2026-12-29) had the
// same pieces late every time, first wanted with the car 0 to 58 m away: the list changes only when the car enters the
// next road section (007a4850 -> 007a7f10; 007a44b0 looks ahead only inside the zones of 00b70ea0). Here the road
// section 1/3, 2/3 and 3/3 of stream_ahead_s seconds ahead is looked up (007a3290) and what it needs is appended to the
// list as 007a4680 would do it (007a2fc0 / the section's own list, then 0079e8f0), and the stages start again as after
// a plan. What the car really needs comes first in the list. When the game plans anew, sections that were not
// needed are unloaded by its own rules (007a7f10). Never more than fits the pool with AheadRoom to spare. Only pieces
// within stream_ahead_m metres of the way there (all of them: 3 races, 18 to 11 s missing within 100 m, but 0.8 fps less
// and half of the sections for nothing). While the game waits for the whole list, ours leave it (dropForWait).
//
// stream_log=on: every 10 s how long sections took from wanted to loaded, and for how long the nearest missing one was
// how near, and which sections were missing within 100 m of the car longest (how much of it before the read was
// reserved, and how far away the car was when the section was first wanted). stream_ab=on: all of the above off and on in turns of 20 s of driving, counted
// apart; the first turn with them on starts after stream_ab_first seconds (another 20 = the turns swapped).

#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/time.h>
#include <recomp.h>
#include <x86.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>

namespace win32
{
uint64_t lastFrameUs();     // src/lib/winapp.cpp
}

namespace nfsc
{
void sub_4750f0(win32::WinApplication* app, x86::CPU& cpu);     // largest free block of a pool
void sub_477230(win32::WinApplication* app, x86::CPU& cpu);     // allocate (size, flags with the pool)
void sub_7a3290(win32::WinApplication* app, x86::CPU& cpu);     // road section of a place (x, y)
void sub_7a2fc0(win32::WinApplication* app, x86::CPU& cpu);     // section numbers of a loading section
void sub_79e8f0(win32::WinApplication* app, x86::CPU& cpu);     // put section numbers on the list
void sub_79a290(win32::WinApplication* app, x86::CPU& cpu);     // give back reserved memory
void sub_79e810(win32::WinApplication* app, x86::CPU& cpu);     // set the stage
void sub_79eee0(win32::WinApplication* app, x86::CPU& cpu);     // priorities
void sub_79a3f0(win32::WinApplication* app, x86::CPU& cpu);     // loading time left
namespace sound
{
void barrier(win32::WinApplication* app, x86::CPU& cpu, uint32_t site);
}
namespace display
{
void siteBarrier(win32::WinApplication* app, x86::CPU& cpu, uint32_t site);
}
}

namespace nfsc { namespace trackorder
{

namespace
{

using x86::reg32;

const reg32 Streamer = 0x00b70650, GameFlow = 0x00a99bbc;
const reg32 Count = Streamer + 0x32c, List = Streamer + 0x330;
const reg32 Position = Streamer + 0xd0;     // the first player's (0079a170): +0x30 place, +0x38 velocity in m/s (x, y)
const reg32 FarJump = Streamer + 0x1fb;     // set while the place jumped (a new race, a teleport)
const reg32 GivenUp = Streamer + 0x214;
const reg32 PoolBytes = Streamer + 0x734, CarPoolKb = 0x00a62c48;    // the cars' block lies in the same pool
const reg32 MaxSections = 512;
const reg32 Stage = Streamer + 0x1f0, MoreWanted = Streamer + 0x1f8, Unloaded = Streamer + 0x328;
const reg32 InFlight = Streamer + 0x20;
const uint32_t RefillRoom = 12 * 1024 * 1024;   // left free after a refill: a section with textures is copied (006adbc0)
const uint32_t RoomKept = 6 * 1024 * 1024;
const uint32_t AheadRoom = 14 * 1024 * 1024;
const reg32 ListMax = 240;                      // the list has 256 places (+0x330 to +0x730)
const float NearMetres = 100.0f;

struct Car
{
    float x, y, vx, vy;
};

bool finite(float v)
{
    return v > -1e6f && v < 1e6f;       // false for a NaN too
}

bool readCar(Car& car)
{
    car.x = rc::ldf32(Position + 0x30);
    car.y = rc::ldf32(Position + 0x34);
    car.vx = rc::ldf32(Position + 0x38);
    car.vy = rc::ldf32(Position + 0x3c);
    if (!finite(car.x) || !finite(car.y) || !finite(car.vx) || !finite(car.vy))
        return false;
    const float speed = std::sqrt(car.vx * car.vx + car.vy * car.vy);
    if (speed > 150.0f)
    {
        car.vx *= 150.0f / speed;
        car.vy *= 150.0f / speed;
    }
    return true;
}

// Letters A-T: roads and buildings. The rest is shared by many sections or belongs to the whole map.
bool placed(reg32 section)
{
    const int letter = int(int16_t(rc::ld16(section + 8))) / 100;
    return letter >= 1 && letter <= 20;
}

// Metres from (x, y) to the section's circle, 0 inside.
float distance(reg32 section, float x, float y)
{
    const float dx = rc::ldf32(section + 0x28) - x, dy = rc::ldf32(section + 0x2c) - y;
    const float d = std::sqrt(dx * dx + dy * dy) - rc::ldf32(section + 0x30);
    return d > 0.0f ? d : 0.0f;
}

// Smaller = earlier: the distance now, or in one or two seconds with 20 m added for each. Inside several circles (the
// large ones overlap) the one whose centre is nearer for its size comes first.
float rank(reg32 section, const Car& car)
{
    float best = 1e9f;
    for (int s = 0; s <= 2; ++s)
        best = std::min(best, distance(section, car.x + car.vx * s, car.y + car.vy * s) + 20.0f * s);
    const float dx = rc::ldf32(section + 0x28) - (car.x + car.vx), dy = rc::ldf32(section + 0x2c) - (car.y + car.vy);
    const float radius = std::max(rc::ldf32(section + 0x30), 1.0f);
    const float r = best + 10.0f * std::min(std::sqrt(dx * dx + dy * dy) / radius, 10.0f);
    return r < 1e9f ? r : 1e9f;         // a NaN sorts last
}

// Bytes the list wants in the pool, loaded or not.
uint64_t listedBytes(reg32 count)
{
    uint64_t bytes = 0;
    for (reg32 i = 0; i < count; ++i)
    {
        const reg32 section = rc::ld32(List + 4 * i);
        if (section < 0x10000)
            continue;
        const bool loaded = rc::ld32(section + 0xc) == 4;
        if (loaded || int16_t(rc::ld16(section + 8)) != 2500)
            bytes += rc::ld32(section + (loaded ? 0x54 : 0x18));
    }
    return bytes;
}

// True when everything the list wants fits the pool with room to spare, so that nothing has to be given up. The
// city's texture section (2500, 72 MB) is not read into the pool (city_packs.cpp).
bool fits(reg32 count)
{
    return listedBytes(count) + RoomKept + uint64_t(rc::ld32(CarPoolKb)) * 1024 <= rc::ld32(PoolBytes);
}

// Is a road or building section missing near the car, now or in a second?
bool missingNear(const Car& car, reg32 count)
{
    for (reg32 i = 0; i < count; ++i)
    {
        const reg32 section = rc::ld32(List + 4 * i);
        if (section < 0x10000 || rc::ld32(section + 0xc) == 4 || !placed(section))
            continue;
        if (distance(section, car.x, car.y) < NearMetres ||
            distance(section, car.x + car.vx, car.y + car.vy) < NearMetres)
            return true;
    }
    return false;
}

struct Entry
{
    float rank;
    reg32 section;
};

// Returns how many sections changed places.
unsigned sortList(const Car& car, reg32 count)
{
    static Entry s_entries[MaxSections];
    static uint16_t s_places[MaxSections];
    unsigned n = 0;
    for (reg32 i = 0; i < count; ++i)
    {
        const reg32 section = rc::ld32(List + 4 * i);
        if (section < 0x10000 || rc::ld32(section + 0xc) != 0 || !placed(section))
            continue;
        s_places[n] = uint16_t(i);
        s_entries[n++] = Entry{rank(section, car), section};
    }
    if (n < 2)
        return 0;
    std::stable_sort(s_entries, s_entries + n, [](const Entry& a, const Entry& b) { return a.rank < b.rank; });
    unsigned moved = 0;
    for (unsigned k = 0; k < n; ++k)
    {
        const reg32 slot = List + 4 * reg32(s_places[k]);
        if (rc::ld32(slot) != s_entries[k].section)
        {
            rc::st32(slot, s_entries[k].section);
            ++moved;
        }
    }
    return moved;
}

// A guest function below the game's stack frame (ecx: this); every register comes back. Returns its eax.
reg32 callThis(win32::WinApplication* app, x86::CPU& cpu, void (*fn)(win32::WinApplication*, x86::CPU&), reg32 self,
               std::initializer_list<reg32> args)
{
    const reg32 eax = cpu.eax, ebx = cpu.ebx, ecx = cpu.ecx, edx = cpu.edx, esi = cpu.esi, edi = cpu.edi,
                ebp = cpu.ebp, esp = cpu.esp;
    const x86::CPU::Flags flags = cpu.flags;
    cpu.esp = (cpu.esp - 0x100) & ~0xfu;
    for (auto it = args.end(); it != args.begin();)
        rc::st32(cpu.esp -= 4, *--it);
    rc::st32(cpu.esp -= 4, 0);      // the return address's place
    cpu.ecx = self;
    fn(app, cpu);
    const reg32 result = cpu.eax;
    cpu.eax = eax, cpu.ebx = ebx, cpu.ecx = ecx, cpu.edx = edx, cpu.esi = esi, cpu.edi = edi, cpu.ebp = ebp;
    cpu.esp = esp;
    cpu.flags = flags;
    return result;
}

// The sections 0079ea00 takes in the stage whose reads run (2: letters W and Y, 4: U and X, 6: all). Its five
// special ones (2100, 2300, 2400, 2500, 2600) stay with the game.
bool inStage(int number, reg32 stage)
{
    if (number == 2100 || number == 2300 || number == 2400 || number == 2500 || number == 2600)
        return false;
    const int letter = number / 100;
    return stage == 6 || (stage == 2 && (letter == 23 || letter == 25)) || (stage == 4 && (letter == 21 || letter == 24));
}

// Reserves one more section while one of two reads is under way. Returns true when it did.
bool refill(win32::WinApplication* app, x86::CPU& cpu, reg32 count)
{
    const reg32 stage = rc::ld32(Stage);
    if ((stage != 2 && stage != 4 && stage != 6) || rc::ld32(InFlight) != 1 || !rc::ld8(MoreWanted) || rc::ld8(Unloaded))
        return false;
    reg32 next = 0;
    for (reg32 i = 0; i < count; ++i)
    {
        const reg32 section = rc::ld32(List + 4 * i);
        if (section < 0x10000)
            return false;
        const reg32 state = rc::ld32(section + 0xc);
        if (state == 1)
            return false;           // one is reserved already
        if (!next && state == 0 && rc::ld8(section + 0xb) && !rc::ld32(section + 0x50) && !rc::ld32(section + 0x4c) &&
            inStage(int(int16_t(rc::ld16(section + 8))), stage))
            next = section;
    }
    const reg32 size = next ? rc::ld32(next + 0x18) : 0;
    if (!size || size > 0x4000000 || !fits(count))
        return false;
    sound::barrier(app, cpu, 0x7a7060);         // as before the game's own reserve step
    display::siteBarrier(app, cpu, 0x7a7060);
    if (uint64_t(size) + RefillRoom > callThis(app, cpu, &sub_4750f0, 0, {7}))
        return false;
    const reg32 block = callThis(app, cpu, &sub_477230, 0, {size, 0x2087});
    if (!block)
        return false;
    rc::st32(next + 0x4c, block);
    rc::st32(next + 0xc, 1);
    return true;
}

// What stream_ahead appended to the list since the game's last plan.
struct Ahead
{
    reg32 base = 0, added = 0;      // the game's own entries, ours behind them
    reg32 first = 0;                // our first entry
    int road = -1;                  // the car's road section at that plan
    int done[16] = {};              // road sections looked at since then, and when
    uint32_t doneUs[16] = {};
    unsigned doneCount = 0;
    unsigned plans = 0, sections = 0, used = 0, noRoom = 0;      // for the log
    unsigned waits = 0, dropped = 0, held = 0;
    uint8_t rank[256] = {};         // per entry of ours: AheadBuckets
    unsigned asked[5] = {}, needed[5] = {};
    uint64_t bytes = 0;
};
Ahead s_ahead;

// For the log: shared, within 40 m of the way there, 80 m, 120 m, farther.
unsigned bucketOf(float rank)
{
    return rank < 0.0f ? 0 : rank < 40.0f ? 1 : rank < 80.0f ? 2 : rank < 120.0f ? 3 : 4;
}

// The game planned anew (its list starts from nothing): counts which of ours it wants too.
void checkPlan(reg32 count)
{
    static reg32 s_ours[256];
    Ahead& a = s_ahead;
    const int road = int16_t(rc::ld16(Position + 0x4a));
    const bool same = road == a.road && (!a.added || (count >= a.base + a.added && rc::ld32(List + 4 * a.base) == a.first));
    if (same)
    {
        for (reg32 i = 0; i < a.added && i < 256; ++i)
            s_ours[i] = rc::ld32(List + 4 * (a.base + i));
        return;
    }
    for (reg32 i = 0; i < a.added && i < 256; ++i)
        if (s_ours[i] >= 0x10000)
        {
            ++a.asked[a.rank[i]];
            if (rc::ld8(s_ours[i] + 0xb))
            {
                ++a.used;
                ++a.needed[a.rank[i]];
            }
        }
    a.road = road;
    a.added = a.doneCount = 0;
    a.base = count;
}

struct Want
{
    float rank;
    reg32 section;
    int number;
};

// Appends what the road section at (x, y) needs. False when there was nothing to do.
bool askFor(win32::WinApplication* app, x86::CPU& cpu, const Car& car, float x, float y, float seconds, float metres,
            uint32_t now)
{
    static Want s_wants[384];
    const reg32 Lists = 0x00b69cd0, LoadingSections = 0x00b69cf0;
    const reg32 NumbersMax = 0x180;
    const reg32 scratch = cpu.esp, numbers = scratch + 16;      // lookAhead() made the room
    Ahead& a = s_ahead;
    uint32_t bits;
    memcpy(&bits, &x, 4);
    rc::st32(scratch, bits);
    memcpy(&bits, &y, 4);
    rc::st32(scratch + 4, bits);
    const reg32 record = callThis(app, cpu, &sub_7a3290, Lists, {scratch});
    if (record < 0x10000)
        return false;
    const int road = int16_t(rc::ld16(record + 0xc));
    if (road <= 0 || road == a.road)
        return false;
    unsigned slot = 0;
    while (slot < a.doneCount && a.done[slot] != road)
        ++slot;
    if (slot >= 16 || (slot < a.doneCount && now - a.doneUs[slot] < 700000))
        return false;       // looked at again as the car comes nearer: more of its pieces are close then
    a.doneCount = std::max(a.doneCount, slot + 1);
    a.done[slot] = road;
    a.doneUs[slot] = now;

    // As 007a4680: the loading section that holds this road section, else the road section's own list.
    reg32 n = 0, from = numbers, group = 0;
    unsigned guard = 0;
    for (reg32 node = rc::ld32(LoadingSections); node != LoadingSections && node >= 0x10000 && ++guard < 4096 && !group;
         node = rc::ld32(node))
    {
        const int members = int16_t(rc::ld16(node + 0x18));
        for (int i = 0; i < members && i < 16; ++i)
            if (int16_t(rc::ld16(node + 0x1a + 2 * reg32(i))) == road)
                group = node;
    }
    if (group)
        n = callThis(app, cpu, &sub_7a2fc0, Lists, {group, numbers, NumbersMax});
    else
    {
        n = reg32(std::max(0, int(int16_t(rc::ld16(record + 0x10)))));
        from = record + 0x12;
    }
    n = std::min(n, NumbersMax);

    const reg32 table = rc::ld32(Streamer), sections = rc::ld32(Streamer + 4);
    unsigned wants = 0;
    for (reg32 i = 0; i < n; ++i)
    {
        const int number = int16_t(rc::ld16(from + 2 * i));
        for (reg32 k = 0; k < sections; ++k)
        {
            const reg32 section = table + 0x5c * k;
            if (int16_t(rc::ld16(section + 8)) != number)
                continue;
            if (!rc::ld8(section + 0xb))        // not on the list yet
            {
                // Shared textures and models first, then the pieces by their distance to the way there.
                float rank = -1.0f;
                if (placed(section))
                {
                    rank = 1e9f;
                    for (int s = 0; s <= 4; ++s)
                        rank = std::min(rank, distance(section, car.x + car.vx * seconds * 0.25f * s,
                                                       car.y + car.vy * seconds * 0.25f * s));
                }
                if (rank <= metres)
                    s_wants[wants++] = Want{rank, section, number};
            }
            break;
        }
    }
    if (!wants)
        return false;
    std::stable_sort(s_wants, s_wants + wants, [](const Want& l, const Want& r) { return l.rank < r.rank; });
    const reg32 count = rc::ld32(Count);
    const uint64_t pool = rc::ld32(PoolBytes);
    uint64_t bytes = listedBytes(count) + AheadRoom + uint64_t(rc::ld32(CarPoolKb)) * 1024, fresh = 0;
    reg32 chosen = 0;
    for (unsigned i = 0; i < wants && count + chosen < ListMax; ++i)
    {
        const bool loaded = rc::ld32(s_wants[i].section + 0xc) == 4;
        const reg32 size = rc::ld32(s_wants[i].section + (loaded ? 0x54 : 0x18));
        if (bytes + size > pool)
        {
            ++a.noRoom;
            break;
        }
        bytes += size;
        fresh += loaded ? 0 : size;
        rc::st16(numbers + 2 * chosen++, uint16_t(s_wants[i].number));
    }
    if (!chosen)
        return false;
    sound::barrier(app, cpu, 0x7a7060);
    display::siteBarrier(app, cpu, 0x7a7060);
    if (!a.added)
        a.base = count;
    callThis(app, cpu, &sub_79e8f0, Streamer, {numbers, chosen, 0});
    const reg32 after = rc::ld32(Count);
    for (reg32 i = count, k = 0; i < after && i - a.base < 256; ++i, ++k)
        a.rank[i - a.base] = uint8_t(bucketOf(s_wants[std::min(k, chosen - 1)].rank));
    if (after > a.base)
    {
        a.first = rc::ld32(List + 4 * a.base);
        a.added = after - a.base;
    }
    // Start the stages again, as 007a7f10 does after a plan.
    callThis(app, cpu, &sub_79a290, Streamer, {});
    callThis(app, cpu, &sub_79e810, Streamer, {1});
    rc::st8(MoreWanted, 0);
    rc::st8(MoreWanted + 1, 0);
    callThis(app, cpu, &sub_79eee0, Streamer, {});
    callThis(app, cpu, &sub_79a3f0, Streamer, {});
    ++a.plans;
    a.sections += after - count;
    a.bytes += fresh;
    return true;
}

// The game waits in 007a7e80 until everything on the list is loaded (the end of a race, a jump): the loader runs again
// and again without a picture. Our entries that nobody has begun to read leave the list, or the wait gets longer by
// them (so14, so17, so18: 1.5 s at the results screen instead of 0.2 to 0.5 s). True while it waits.
bool dropForWait(win32::WinApplication* app, x86::CPU& cpu)
{
    static uint64_t s_frame = 0;
    static unsigned s_calls = 0;
    Ahead& a = s_ahead;
    const uint64_t frame = win32::lastFrameUs();
    if (frame != s_frame)
    {
        s_frame = frame;
        s_calls = 0;
        return false;
    }
    if (++s_calls < 3)
        return false;
    const reg32 count = rc::ld32(Count);
    if (!a.added || count < a.base + a.added)
        return true;
    bool open = false;
    for (reg32 i = a.base; i < count && !open; ++i)
        open = rc::ld32(rc::ld32(List + 4 * i) + 0xc) <= 1;
    if (!open)
        return true;
    sound::barrier(app, cpu, 0x7a7060);
    display::siteBarrier(app, cpu, 0x7a7060);
    callThis(app, cpu, &sub_79a290, Streamer, {});      // reserved ones give their memory back: state 0
    reg32 kept = a.base;
    for (reg32 i = a.base; i < count; ++i)
    {
        const reg32 section = rc::ld32(List + 4 * i);
        if (rc::ld32(section + 0xc) != 0)
        {
            rc::st32(List + 4 * kept++, section);
            continue;
        }
        // Back to what it was before 0079e8f0: not on the list, not in the first player's counts (+0x60, +0x68).
        rc::st8(section + 0xb, 0);
        rc::st32(Position + 0x60, rc::ld32(Position + 0x60) - 1);
        rc::st32(Position + 0x68, rc::ld32(Position + 0x68) - rc::ld32(section + 0x18));
        ++a.dropped;
    }
    rc::st32(Count, kept);
    a.added = kept - a.base;
    a.first = a.added ? rc::ld32(List + 4 * a.base) : 0;
    memset(a.rank, 4, sizeof(a.rank));
    ++a.waits;
    callThis(app, cpu, &sub_79e810, Streamer, {1});
    rc::st8(MoreWanted, 0);
    rc::st8(MoreWanted + 1, 0);
    callThis(app, cpu, &sub_79eee0, Streamer, {});
    callThis(app, cpu, &sub_79a3f0, Streamer, {});
    return true;
}

// True while a piece the game itself wants is missing within 120 m of the way of the next `seconds`. Asking ahead starts the
// stages again with the shared textures, ours too: J79 (wanted at 100 m) then waited 5 to 6 s behind a 6 MB texture section
// of the next road section instead of 0.7 s (so28, so30, so31).
bool ownMissing(const Car& car, float seconds)
{
    const Ahead& a = s_ahead;
    const reg32 count = rc::ld32(Count), own = a.added ? std::min(a.base, count) : count;
    for (reg32 i = 0; i < own; ++i)
    {
        const reg32 section = rc::ld32(List + 4 * i);
        if (section < 0x10000 || (rc::ld32(section + 0xc) & 0xff) >= 3 || !placed(section))
            continue;
        for (int s = 0; s <= 4; ++s)
            if (distance(section, car.x + car.vx * seconds * 0.25f * s, car.y + car.vy * seconds * 0.25f * s) < 120.0f)
                return true;
    }
    return false;
}

void lookAhead(win32::WinApplication* app, x86::CPU& cpu, const Car& car, uint32_t now)
{
    static pf::LazyInt s_secondsSetting, s_metresSetting;
    static uint32_t s_last = 0;
    if (now - s_last < 100000 || car.vx * car.vx + car.vy * car.vy < 100.0f)
        return;
    s_last = now;
    const float seconds = float(std::max(1, std::min(6, s_secondsSetting.get("stream_ahead_s", 3))));
    const float metres = float(std::max(10, s_metresSetting.get("stream_ahead_m", 80)));
    if (ownMissing(car, seconds))
    {
        ++s_ahead.held;
        return;
    }
    const reg32 esp = cpu.esp;
    cpu.esp = (cpu.esp - 0x500) & ~0xfu;
    for (int k = 1; k <= 3; ++k)
    {
        const float t = seconds * float(k) / 3.0f;
        if (askFor(app, cpu, car, car.x + car.vx * t, car.y + car.vy * t, seconds, metres, now))
            break;              // one plan a time
    }
    cpu.esp = esp;
}

// Sections on their way: since when each is wanted, reserved and read.
struct Note
{
    reg32 section = 0;
    uint32_t wantedUs = 0, reservedUs = 0, readUs = 0;
    float wantedAt = 0.0f;          // metres to the car when first wanted
    bool seen = false, counted = false;
};
const unsigned MaxNotes = 128;
Note s_notes[MaxNotes];

struct Totals
{
    uint32_t loaded = 0, nearLoaded = 0;            // near: within 100 m of the car when it came
    uint64_t waitUs = 0, readUs = 0, unpackUs = 0;  // until reserved, until read, until loaded
    uint32_t longestUs = 0;
    uint64_t timeUs = 0;                            // driving time counted
    uint64_t missingUs[4] = {};                     // nearest missing one: car inside, < 50 m, < 100 m, < 200 m
    uint64_t metres = 0;
    unsigned moved = 0, givenUp = 0, urgent = 0, noRoom = 0, refills = 0;
};
Totals s_totals[2];

// Per section number (A-T: 100 to 2099): missing within 100 m of the car.
struct Late
{
    uint32_t us = 0, waitUs = 0;    // all of it, the part before memory was reserved
    uint16_t times = 0;             // requests during which it was missing near the car
    uint16_t sizeKb = 0;
    float wantedAt = 0.0f;          // the nearest it was to the car when first wanted
};
Late s_late[2100];

void reportLate()
{
    char text[640];
    int at = 0;
    text[0] = 0;
    int printed[12];
    for (int k = 0; k < 12; ++k)
    {
        int best = -1;
        for (int n = 100; n < 2100; ++n)
        {
            if (!s_late[n].us || (best >= 0 && s_late[n].us <= s_late[best].us))
                continue;
            bool done = false;
            for (int j = 0; j < k; ++j)
                done = done || printed[j] == n;
            if (!done)
                best = n;
        }
        if (best < 0)
            break;
        printed[k] = best;
        const Late& l = s_late[best];
        at += snprintf(text + at, sizeof(text) - size_t(at), " %c%02d %u/%u ms x%u %u KB %d m;", '@' + best / 100,
                       best % 100, unsigned(l.us / 1000), unsigned(l.waitUs / 1000), unsigned(l.times),
                       unsigned(l.sizeKb), int(l.wantedAt));
        if (at >= int(sizeof(text)) - 64)
            break;
    }
    if (at)
        pf::logInfo("track_late: missing within 100 m (ms / of it waiting, requests, size, distance when wanted):%s",
                    text);
}

void forget()
{
    for (Note& note : s_notes)
        note = Note();
}

void measure(const Car& car, reg32 count, int mode, uint32_t now, uint32_t dt)
{
    Totals& t = s_totals[mode];
    float nearest = 1e9f;
    for (Note& note : s_notes)
        note.seen = false;
    for (reg32 i = 0; i < count; ++i)
    {
        const reg32 section = rc::ld32(List + 4 * i);
        if (section < 0x10000 || !placed(section))
            continue;
        const reg32 state = rc::ld32(section + 0xc) & 0xff;     // 0x103: read, hidden while a load is parked
        Note* note = nullptr;
        Note* empty = nullptr;
        for (Note& n : s_notes)
        {
            if (n.section == section)
            {
                note = &n;
                break;
            }
            if (!n.section && !empty)
                empty = &n;
        }
        if (state == 4)
        {
            if (!note)
                continue;
            const uint32_t reserved = note->reservedUs ? note->reservedUs : now;
            const uint32_t read = note->readUs ? note->readUs : now;
            ++t.loaded;
            t.waitUs += reserved - note->wantedUs;
            t.readUs += read - reserved;
            t.unpackUs += now - read;
            t.longestUs = std::max(t.longestUs, now - note->wantedUs);
            if (distance(section, car.x, car.y) < 100.0f)
                ++t.nearLoaded;
            *note = Note();
            continue;
        }
        nearest = std::min(nearest, distance(section, car.x, car.y));
        if (!note)
        {
            if (!empty)
                continue;
            note = empty;
            note->section = section;
            note->wantedUs = now;
            note->wantedAt = distance(section, car.x, car.y);
            note->counted = false;
        }
        note->seen = true;
        if (distance(section, car.x, car.y) < 100.0f)
        {
            Late& l = s_late[int(int16_t(rc::ld16(section + 8)))];
            l.us += dt;
            if (state == 0)
                l.waitUs += dt;
            if (!note->counted)
            {
                note->counted = true;
                if (!l.times || note->wantedAt < l.wantedAt)
                    l.wantedAt = note->wantedAt;
                ++l.times;
                l.sizeKb = uint16_t(std::min<reg32>(rc::ld32(section + 0x18) / 1024, 65535));
            }
        }
        if (state >= 1 && !note->reservedUs)
            note->reservedUs = now;
        if (state >= 3 && !note->readUs)
            note->readUs = now;
    }
    for (Note& note : s_notes)
        if (note.section && !note.seen)
            note = Note();              // no longer wanted
    t.timeUs += dt;
    t.metres += uint64_t(std::sqrt(car.vx * car.vx + car.vy * car.vy) * float(dt) / 1000.0f);   // in mm
    const float limits[4] = { 0.001f, 50.0f, 100.0f, 200.0f };
    for (int k = 0; k < 4; ++k)
        if (nearest < limits[k])
            t.missingUs[k] += dt;
}

void report()
{
    for (int mode = 0; mode < 2; ++mode)
    {
        const Totals& t = s_totals[mode];
        if (!t.timeUs)
            continue;
        const double n = t.loaded ? double(t.loaded) : 1.0;
        pf::logInfo("track_order: %s since the start: %.0f s, %.1f km; %u sections, %u near when they came; ms each: "
                    "waited %.0f, read %.0f, unpacked %.0f, longest %u; missing for ms: car inside %u, < 50 m %u, "
                    "< 100 m %u, < 200 m %u; %u moved, %u given up, %u frames with more loading time, "
                    "%u without room to sort, %u refills", mode ? "on" : "off", double(t.timeUs) / 1e6,
                    double(t.metres) / 1e6, unsigned(t.loaded), unsigned(t.nearLoaded), double(t.waitUs) / n / 1000.0,
                    double(t.readUs) / n / 1000.0, double(t.unpackUs) / n / 1000.0, unsigned(t.longestUs / 1000),
                    unsigned(t.missingUs[0] / 1000), unsigned(t.missingUs[1] / 1000), unsigned(t.missingUs[2] / 1000),
                    unsigned(t.missingUs[3] / 1000), t.moved, t.givenUp, t.urgent, t.noRoom, t.refills);
    }
}

}

// The loading service's time in this frame in us when a near section is missing, else 0 (load_slice.cpp).
uint32_t s_nearBudgetUs = 0;

uint32_t nearBudgetUs()
{
    return s_nearBudgetUs;
}

// Once a frame on the game thread, after the loading service and before the streamer's own work.
void frame(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyBool s_orderSetting, s_logSetting, s_abSetting, s_refillSetting, s_aheadSetting;
    static pf::LazyInt s_nearSetting, s_firstSetting;
    const bool order = s_orderSetting.get("stream_order", true), log = s_logSetting.get("stream_log", false);
    const int nearMs = s_nearSetting.get("load_slice_near_ms", 0);
    const bool refills = s_refillSetting.get("stream_refill", false);
    const bool ahead = s_aheadSetting.get("stream_ahead", true);
    if (!order && !log && !refills && !ahead && nearMs <= 0)
        return;
    static uint32_t s_last = 0, s_reported = 0;
    static reg32 s_givenUp = 0;
    const uint32_t now = pf::ticksUsLow() | 1u;
    const uint32_t dt = now - s_last;
    s_last = now;
    s_nearBudgetUs = 0;
    const reg32 count = rc::ld32(Count);
    Car car;
    if (rc::ld32(GameFlow) != 6 || rc::ld8(FarJump) || !count || count > MaxSections || dt > 1000000 || !readCar(car))
    {
        forget();
        return;
    }
    static uint64_t s_drivenUs = 0;
    s_drivenUs += dt;
    int mode = 1;
    if (!order && !refills && !ahead && nearMs <= 0)
        mode = 0;
    else if (s_abSetting.get("stream_ab", false))
        mode = (int(s_drivenUs / 1000000u) + 40 - s_firstSetting.get("stream_ab_first", 20) % 40) % 40 < 20 ? 1 : 0;
    Totals& t = s_totals[mode];
    const reg32 givenUp = rc::ld32(GivenUp);
    if (givenUp > s_givenUp)
        t.givenUp += unsigned(givenUp - s_givenUp);
    s_givenUp = givenUp;
    if (ahead)
        checkPlan(count);
    if (mode && order)
    {
        // Only the game's own entries: ours stay behind them, where checkPlan and dropForWait look for them.
        const reg32 own = ahead && s_ahead.added ? std::min(s_ahead.base, count) : count;
        if (!givenUp && fits(count))
            t.moved += sortList(car, own);
        else
            ++t.noRoom;
    }
    if (ahead && !dropForWait(app, cpu) && mode && !givenUp)
        lookAhead(app, cpu, car, now);
    if (mode && refills && !givenUp && refill(app, cpu, count))
        ++t.refills;
    if (mode && nearMs > 0 && missingNear(car, count))
    {
        s_nearBudgetUs = uint32_t(nearMs) * 1000u;
        ++t.urgent;
    }
    if (!log)
        return;
    // A piece asked for ahead counts as missing only from the plan on in which the game wants it.
    measure(car, ahead && s_ahead.added ? s_ahead.base : count, mode, now, dt);
    if (now - s_reported >= 10000000u)
    {
        s_reported = now;
        report();
        reportLate();
        const Ahead& a = s_ahead;
        if (a.plans || a.noRoom)
            pf::logInfo("track_ahead: %u times ahead: %u sections (%u KB to read), %u of them wanted by the next plan; "
                        "%u times cut short for room; needed / asked: shared %u/%u, 40 m %u/%u, 80 m %u/%u, 120 m %u/%u, "
                        "farther or kept %u/%u; %u waits of the game, %u dropped for them; held back %u times for the game's own pieces", a.plans, a.sections,
                        unsigned(a.bytes / 1024), a.used, a.noRoom, a.needed[0], a.asked[0], a.needed[1], a.asked[1],
                        a.needed[2], a.asked[2], a.needed[3], a.asked[3], a.needed[4], a.asked[4], a.waits, a.dropped, a.held);
    }
}

}}
