// Engine sound LOD: far race cars' engine layers are not synthesized (setting engine_audio_lod, default off).
//
// The EA audio thread runs one stream callback per engine layer per mixing tick, under the SND lock that the game
// thread waits for in races (docs/RACE-CAR-OPTIONS.md, "Correction"). Run eaudlog (Quick Race, 6 opponents): five
// engine objects (the player + 4 opponents), all CARSFX_DualGinsuEng with 4 layers; the callbacks take ~108 ms of
// every second on the audio thread. Layout (NFSC.exe v1.4):
// - Engine sound objects (factory table 0xa5b19c..: CARSFX_AEMSEngine, CARSFX_SingleGinsuEng vtable 0x9ce100 made by
//   0x554e20, CARSFX_DualGinsuEng vtable 0x9ce148 made by 0x554e90; base vtable 0x9ce0b8). Slot 14 = update
//   0x548090 (a virtual call), slot 13 = setup 0x547b80 -> 0x547950. Up to 4 layers at E + 0x58 + i * 0x18: +0 grain
//   table (0xb0 bytes, vtable 0x9cd56c), +4 synth (0x48 bytes, vtable 0x9cd570, constructor 0x5377d0), +0x14 stream
//   handle (0x540690). E + 0x40 = the car's sound state S (vtable 0x9cb7d4; S + 0x34 is a throttle-driven volume,
//   not a distance). [S + 0x14] + 0x34 = the car state C (speed accessor 0x52ad40): rotation rows at C + 0x10 /
//   0x20 / 0x30, position C + 0x40 / 0x44 / 0x48, velocity C + 0x50 (run eaudcar: positions 40-120 m apart in a race).
// - Synth: callback 0x540630 (cdecl: buffer, synth; registered with the EA library at 0x540700, called through
//   dynamic_call) -> 0x5373b0 (thiscall, ret 4): fills [synth + 0x14] int16 samples from the XA grain source
//   [synth + 0x28] (0x537310), crossfading grains (+0x2c position, +0x3c left in grain, +0x18 crossfade), moves the
//   pitch +0x30 towards +0x34 over +0x38 ticks, then submits the buffer (0x89d02c). With +0x28 = 0 it writes no
//   samples and only advances the counters and submits.
//
// Far layers: the buffer is zeroed, the guest body runs with +0x28 = 0 (pitch steps and the submit as usual), then
// +0x28 and the grain position (+0x2c, +0x3c) are restored, so the layer resumes where it stopped. The tick that
// goes far is synthesized and faded out, the tick that comes back is faded in (no clicks).
// The engine update (game thread) measures each car's distance to the player ([[0xa9f1e4]] virtual +0xc, as
// race_cars.cpp; its axes are (-y, z, x) of C's) and marks its layers; the callback (audio thread) only reads the mark.
//
// Settings: engine_audio_lod N (metres, 0 = off): engines of cars farther than N metres from the player are silent
// (back below 0.9 N). engine_audio_keep N (0 = off; test of 2026-12-23): only the N engines nearest to the player are
// synthesized (the player's own is one of them), however near the others are: in a pack of eight every car is within
// 50 m and the mixer thread runs out of time (STATUS, "ring laps"). engine_audio_log=on: every 5 s the callback time and one line per engine (distance, ticks,
// silenced ticks).

#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/time.h>
#include <recomp.h>
#include <x86.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>

namespace nfsc
{

namespace
{

using x86::reg32;

const reg32 EngineUpdate = 0x00548090;
const reg32 SynthCallback = 0x00540630;
const reg32 SynthVtable = 0x009cd570;

win32::MethodPtr s_update = nullptr;
win32::MethodPtr s_callback = nullptr;
float s_farSq = 0.0f, s_nearSq = 0.0f;
std::atomic<int> s_keep{0};              // engine_audio_keep (setEngineAudioKeep changes it while running)
bool s_log = false;

// synth -> engine object and its mark. Written by the game thread (engine update), read by the audio thread; a stale
// pair fails the check in the callback.
const int Slots = 48;
std::atomic<reg32> s_synth[Slots];
std::atomic<reg32> s_engine[Slots];
std::atomic<uint8_t> s_far[Slots];       // game thread: the car is far
uint8_t s_silent[Slots];                 // audio thread: the layer was silent last tick
std::atomic<int32_t> s_distance[Slots];  // metres, -1 unknown (log)

// Log counters.
std::atomic<uint32_t> s_ticks[Slots];
std::atomic<uint32_t> s_silenced[Slots];
std::atomic<uint32_t> s_us{0}, s_calls{0};
float s_lastPlayer[3], s_lastCar[3];
reg32 s_lastPlayerPtr = 0, s_lastPlayerVehicle = 0;

bool isEngine(reg32 e)
{
    if (e < 0x10000)
        return false;
    const reg32 vt = rc::ld32(e);
    return vt == 0x009ce0b8 || vt == 0x009ce100 || vt == 0x009ce148;
}

bool holds(reg32 engine, reg32 synth)
{
    for (int i = 0; i < 4; ++i)
        if (rc::ld32(engine + 0x5c + i * 0x18) == synth)
            return true;
    return false;
}

int remember(reg32 synth, reg32 engine)
{
    int free = -1;
    for (int i = 0; i < Slots; ++i)
    {
        const reg32 s = s_synth[i].load(std::memory_order_relaxed);
        if (s == synth)
        {
            if (s_engine[i].load(std::memory_order_relaxed) != engine)
                s_engine[i].store(engine, std::memory_order_relaxed);
            return i;
        }
        if (free < 0 && (s == 0 || !isEngine(s_engine[i].load(std::memory_order_relaxed)) ||
                         !holds(s_engine[i].load(std::memory_order_relaxed), s)))
            free = i;
    }
    if (free < 0)
        return -1;
    s_synth[free].store(0, std::memory_order_relaxed);
    s_engine[free].store(engine, std::memory_order_relaxed);
    s_far[free].store(0, std::memory_order_relaxed);
    s_distance[free].store(-1, std::memory_order_relaxed);
    s_ticks[free].store(0, std::memory_order_relaxed);
    s_silenced[free].store(0, std::memory_order_relaxed);
    s_synth[free].store(synth, std::memory_order_release);
    return free;
}

int slotOf(reg32 synth)
{
    for (int i = 0; i < Slots; ++i)
        if (s_synth[i].load(std::memory_order_acquire) == synth)
            return i;
    return -1;
}

// Calls a guest function below the current stack (thiscall), keeping the registers of the native's caller.
reg32 guestCall(win32::WinApplication* app, x86::CPU& cpu, reg32 fn, reg32 ecx)
{
    const reg32 eax = cpu.eax, ebx = cpu.ebx, ecx0 = cpu.ecx, edx = cpu.edx, esi = cpu.esi, edi = cpu.edi,
                ebp = cpu.ebp, esp = cpu.esp;
    cpu.esp = (cpu.esp - 0x100) & ~0xfu;
    cpu.esp -= 4;
    rc::st32(cpu.esp, fn);
    cpu.ecx = ecx;
    app->dynamic_call(fn, cpu);
    const reg32 result = cpu.eax;
    cpu.eax = eax, cpu.ebx = ebx, cpu.ecx = ecx0, cpu.edx = edx, cpu.esi = esi, cpu.edi = edi, cpu.ebp = ebp;
    cpu.esp = esp;
    return result;
}

// The player's position (3 floats at the returned address), or 0.
reg32 playerPosition(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!rc::ld32(0x00a9f1ec))
        return 0;
    const reg32 player = rc::ld32(rc::ld32(0x00a9f1e4));
    if (!player)
        return 0;
    const reg32 p = guestCall(app, cpu, rc::ld32(rc::ld32(player) + 0xc), player);
    return cpu.terminate ? 0 : p;
}

// The engine's car position (C + 0x40), or 0.
reg32 carPosition(reg32 engine)
{
    const reg32 state = rc::ld32(engine + 0x40);
    const reg32 s14 = state ? rc::ld32(state + 0x14) : 0u;
    const reg32 car = s14 ? rc::ld32(s14 + 0x34) : 0u;
    return car ? car + 0x40 : 0u;
}

void logLine()
{
    static uint32_t s_since = 0;
    const uint32_t now = pf::ticksMs();
    if (!s_since)
        s_since = now;
    if (now - s_since < 5000)
        return;
    s_since = now;
    const uint32_t calls = s_calls.exchange(0), us = s_us.exchange(0);
    pf::logInfo("engine_audio: 5 s, %u layer ticks, %u us in the synth callback (lod %.0f m); player %08x pos %08x "
                "%.1f %.1f %.1f, last car %.1f %.1f %.1f", unsigned(calls), unsigned(us), double(std::sqrt(s_farSq)),
                unsigned(s_lastPlayerVehicle), unsigned(s_lastPlayerPtr), double(s_lastPlayer[0]),
                double(s_lastPlayer[1]), double(s_lastPlayer[2]), double(s_lastCar[0]), double(s_lastCar[1]),
                double(s_lastCar[2]));
    reg32 logged[Slots] = {};
    int nLogged = 0;
    for (int i = 0; i < Slots; ++i)
    {
        const reg32 synth = s_synth[i].load();
        const reg32 engine = s_engine[i].load();
        if (!synth || !isEngine(engine) || !holds(engine, synth))
            continue;
        bool seen = false;
        for (int k = 0; k < nLogged; ++k)
            seen = seen || logged[k] == engine;
        if (seen)
            continue;
        logged[nLogged++] = engine;
        uint32_t ticks = 0, silenced = 0;
        int layers = 0;
        for (int k = i; k < Slots; ++k)
            if (s_engine[k].load() == engine && s_synth[k].load())
            {
                ++layers;
                ticks += s_ticks[k].exchange(0);
                silenced += s_silenced[k].exchange(0);
            }
        pf::logInfo("engine_audio:   engine %08x vt %08x: %d layers, %d m, %u ticks, %u silenced", unsigned(engine),
                    unsigned(rc::ld32(engine)), layers, int(s_distance[i].load()), unsigned(ticks),
                    unsigned(silenced));
    }
}

void engineUpdate(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 engine = cpu.ecx;
    s_update(app, cpu);
    if (!isEngine(engine) || cpu.terminate)
        return;
    float dSq = -1.0f;
    const reg32 car = carPosition(engine);
    if (car && (s_farSq > 0.0f || s_keep > 0 || s_log))
    {
        const reg32 p = playerPosition(app, cpu);
        if (p)
        {
            // The physics vector is (-y, z, x) of the sound state's (run eaudpos: player -749.9 47.2 4783.1 = car
            // 4783.1 749.9 47.2).
            const float dx = rc::ldf32(car) - rc::ldf32(p + 8), dy = rc::ldf32(car + 4) + rc::ldf32(p),
                        dz = rc::ldf32(car + 8) - rc::ldf32(p + 4);
            dSq = dx * dx + dy * dy + dz * dz;
            s_lastPlayerPtr = p;
            s_lastPlayerVehicle = rc::ld32(rc::ld32(0x00a9f1e4));
            for (int k = 0; k < 3; ++k)
                s_lastPlayer[k] = rc::ldf32(p + 4 * k), s_lastCar[k] = rc::ldf32(car + 4 * k);
            if (!std::isfinite(dSq))
                dSq = -1.0f;
        }
    }
    // engine_audio_keep: this engine's rank by distance among the live engines (their last measured distances). An
    // engine that is silent comes back only when it is 2 m nearer than the one it displaces (no flutter).
    int nearer = 0, nearerBy2 = 0;
    if (s_keep > 0 && dSq >= 0.0f)
    {
        const int32_t own = int32_t(std::sqrt(dSq));
        reg32 counted[Slots];
        int nCounted = 0;
        for (int i = 0; i < Slots; ++i)
        {
            const reg32 other = s_engine[i].load(std::memory_order_relaxed);
            const reg32 synth = s_synth[i].load(std::memory_order_relaxed);
            const int32_t d = s_distance[i].load(std::memory_order_relaxed);
            if (!synth || other == engine || d < 0 || !isEngine(other) || !holds(other, synth))
                continue;
            bool seen = false;
            for (int k = 0; k < nCounted; ++k)
                seen = seen || counted[k] == other;
            if (seen)
                continue;
            counted[nCounted++] = other;
            nearer += d < own;
            nearerBy2 += d + 2 < own;
        }
    }
    for (int i = 0; i < 4; ++i)
    {
        const reg32 synth = rc::ld32(engine + 0x5c + i * 0x18);
        if (!synth || rc::ld32(synth) != SynthVtable)
            continue;
        const int slot = remember(synth, engine);
        if (slot < 0)
            continue;
        const bool wasFar = s_far[slot].load(std::memory_order_relaxed) != 0;
        const bool farByDistance = s_farSq > 0.0f && dSq >= 0.0f && (wasFar ? dSq > s_nearSq : dSq > s_farSq);
        const bool farByRank = s_keep > 0 && dSq >= 0.0f && (wasFar ? nearer >= s_keep : nearerBy2 >= s_keep);
        const bool far = farByDistance || farByRank;
        if (far != wasFar)
            s_far[slot].store(far ? 1 : 0, std::memory_order_relaxed);
        s_distance[slot].store(dSq >= 0.0f ? int32_t(std::sqrt(dSq)) : -1, std::memory_order_relaxed);
    }
    if (s_log)
        logLine();
}

// Scales `count` int16 samples by a linear ramp from `from` to `to`.
void ramp(int16_t* samples, int32_t count, float from, float to)
{
    const float step = (to - from) / float(count);
    float g = from;
    for (int32_t i = 0; i < count; ++i, g += step)
        samples[i] = int16_t(float(samples[i]) * g);
}

void synthCallback(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 buffer = rc::ld32(cpu.esp + 4);
    const reg32 synth = rc::ld32(cpu.esp + 8);
    const uint32_t t0 = s_log ? pf::ticksUsLow() : 0;
    const int slot = s_farSq > 0.0f || s_keep > 0 || s_log ? slotOf(synth) : -1;
    bool far = false;
    if (slot >= 0 && (s_farSq > 0.0f || s_keep > 0) && s_far[slot].load(std::memory_order_relaxed))
    {
        const reg32 engine = s_engine[slot].load(std::memory_order_relaxed);
        far = isEngine(engine) && holds(engine, synth);
    }
    const reg32 source = rc::ld32(synth + 0x28);
    const int32_t count = int32_t(rc::ld32(synth + 0x14));
    const bool usable = source && buffer && count > 0 && count <= 0x10000;
    int16_t* samples = usable ? &app->getMemory<int16_t>(buffer) : nullptr;
    const bool wasSilent = slot >= 0 && s_silent[slot];
    if (far && usable && wasSilent)
    {
        const reg32 position = rc::ld32(synth + 0x2c), left = rc::ld32(synth + 0x3c);
        std::memset(samples, 0, size_t(count) * 2);
        rc::st32(synth + 0x28, 0);
        s_callback(app, cpu);
        if (rc::ld32(synth + 0x28) == 0)      // not replaced meanwhile
        {
            rc::st32(synth + 0x28, source);
            rc::st32(synth + 0x2c, position);
            rc::st32(synth + 0x3c, left);
        }
        s_silenced[slot].fetch_add(1, std::memory_order_relaxed);
    }
    else if (usable && far != wasSilent)
    {
        // Fade: the submit (0x89d02c) only queues the buffer's pointer (descriptor ring at handle + 0x78, no copy);
        // the mixer reads the samples after this callback returns, so scaling them here still counts.
        s_callback(app, cpu);
        ramp(samples, count, far ? 1.0f : 0.0f, far ? 0.0f : 1.0f);
    }
    else
        s_callback(app, cpu);
    if (slot >= 0)
    {
        s_silent[slot] = far && usable ? 1 : 0;
        s_ticks[slot].fetch_add(1, std::memory_order_relaxed);
    }
    if (s_log)
    {
        s_us.fetch_add(pf::ticksUsLow() - t0, std::memory_order_relaxed);
        s_calls.fetch_add(1, std::memory_order_relaxed);
    }
}

}

void installEngineAudioLod(win32::WinApplication& app)
{
    const int metres = pf::Config::getInt("engine_audio_lod", 0);
    s_farSq = metres > 0 ? float(metres) * float(metres) : 0.0f;
    s_nearSq = s_farSq * 0.81f;
    s_log = pf::Config::getBool("engine_audio_log", false);
    s_keep = std::max(0, pf::Config::getInt("engine_audio_keep", 0));
    if (s_farSq <= 0.0f && s_keep <= 0 && !s_log)
        return;
    s_update = app.replaceMethod(EngineUpdate, &engineUpdate);
    s_callback = app.replaceMethod(SynthCallback, &synthCallback);
    if (!s_update || !s_callback)
    {
        pf::logError("engine_audio: 0x548090 or 0x540630 not registered");
        if (s_update)
            app.replaceMethod(EngineUpdate, s_update);
        if (s_callback)
            app.replaceMethod(SynthCallback, s_callback);
        return;
    }
    pf::logInfo("engine_audio: lod %d m, keep %d nearest, log %s", metres, s_keep.load(), s_log ? "on" : "off");
}

// For comparisons inside one run (mixer_split_modes "+kN"): takes effect at the engines' next update. Needs the hooks,
// which are only installed with one of the engine_audio settings (engine_audio_log=on is enough).
void setEngineAudioKeep(int engines)
{
    s_keep = std::max(0, engines);
}

int engineAudioKeep()
{
    return s_keep;
}

}
