# Optional race settings: fewer/cheaper cars (research 2026-12-16, PC only, not verified on the Vita)

Three settings, all off by default. Option 4 (traffic) is the simplest; option 2 waits for the per-car profile.

## Per-car profile (step before options 2 and 3)
`sh .claude/scripts/percar_profile.sh [BUILD] [SECONDS] [OPPONENTS]`: two boot races (boot_opponents=0 and 7,
traffic off, AI driving, sampler with stack and frame marks), fetches each samples.bin and runs
tools/samples_stack.py (first 1500 frames skipped) and tools/samples_diff.py: the cost per added car for every
function, plus the mean-frame difference per car. Results go to work/percar_diff.txt.

## Option 4: less traffic in races (`race_traffic`, percent of the race's own density)
- Spawner density: 00422cc0 (thiscall, returns float st0). In order:
  - Flags [0xa83a4c], [0xb4d964] or the virtual call on [0xa9e874] (+0x18) mean 0.
  - SkipFE ([0xa9e620] != 0 and not [0xa9e644]) gives clamp([0xa9e640] * 0.01, 0, 1).
  - Race status [0xa98284]: mode +0x6a14 == 1 (race) gives clamp(int [status+0xbc9c] * 0.01, 0, 1) and clears
    [this+0x130]. Mode 0 (free roam) gives 1.0.
  - Afterwards * 0.75 if [0xa83e9c] != 0.
- The race traffic percent [status+0xbc9c] is written at race setup (006560c4 / 006560d2, also 00649824,
  0064a674). The Quick Race menu pushes 3 / 10 / 50 at 007a9e47 / 43 / 3f; career races carry their own value.
- Plan: native 422cc0 = guest body, then multiply st0 by race_traffic/100 only when [0xa98284] != 0 and
  +0x6a14 == 1. Free roam is never touched. Needs a regeneration (NATIVE_OVERRIDES).
- Test: a boot race takes the SkipFE branch, not the race branch, so a real menu race (fe_bot, docs/MENU-PATHS.md)
  is needed; log the density once per race.

## Option 3: low-detail opponent cars (`race_car_lod`)
- RideInfo setup 007da590 (thiscall; args car type, usage, ?, flag dl, ?). It sets the LOD range: min
  +0x08 = [0xa653e0] - g_CarLodLevel ([0xa65378]), max +0x0c = 4. The same range is copied to +0x10/+0x14
  (front end) and +0x40/+0x44. Usage 3 gives max 3; usage 6 gives 0/0. A higher index means less detail.
- CarRenderInfo 007e55e0 copies the pair to +0x30c8 / +0x30cc (front-end pair in game flow 3). The draw-time
  loops (007ada60 and others) walk min..max. LoadedRideInfo 007d0060 presumably loads solids only for that range,
  so a higher min should also save memory (to be checked).
- Callers of 007da590: 004123d4, 0042ccad, 004abeef, 004ba5c5, 007dadd4, 007e661a (in-world car setup 007e6580,
  called from 007e6a1a / 007e6c80), and the front-end ones.
- Open question: which cars are opponents. Plan: a trace native on 007da590 (log type, usage, the other args, the
  caller) in the same regeneration, read in a full-grid race, then raise min LOD for non-player race cars.

## Option 2: opponents' AI at a lower rate (`race_ai_skip`, 1-4, default 1 = off)
- AI vehicle classes (vtables without RTTI names, Update(dT) at slot 10, ret 4): 0x9c2b34 (base, 405530 empty),
  0x9c3d80 / 0x9c3f70 (4305f0), 0x9c4170 (432080), 0x9c4360 (4321e0), 0x9c45e0 (43ed10), 0x9c47d0 (43ee30),
  0x9c4a40 (43c120), 0x9c4cd0 (430920 = AIVehicle::Update, the common base step), 0x9c4f58 (4366c0, race
  opponents), 0x9c5260 (43c670 AIVehicleHuman::Update, named by the NDR port; it calls 4366c0 for the player).
- 004366c0: AIVehicleRacecar::Update. It calls 430920 and 409dc0 / 418240 / 432b30 and adds dT to the timer
  +0xd0. The NDR port's hot natives sit below the AI: road nav 008088e0, best-line curvature 007fb180, avoidance
  008078f0, the road spline passes. Physics (wheel forces 006fca30, wheel position 006c73a0) is separate.
- Native (race_cars.cpp): only for vtable 0x9c4f58 in a race. Each car runs every Nth frame, staggered; skipped
  dT is added to the next call (capped at 0.25 s). Physics still runs every frame. Slots reset on a new race.
- Distance (race_ai_near, default 50 m): the AI's owner [this + 0x40] (IVehicleAI at +0x44, its getter 00406700
  returns [ecx - 4]), owner virtual +0x20 = position vector (as the AI reads it at 0042fab8); the player
  [[0xa9f1e4]] (count [0xa9f1ec]) virtual +0xc = position. Closer cars run every frame. The first 16 checks are
  logged ("race_ai_skip: AI ... m from the player") to confirm the positions on the device.
- The lookup natives (solids_lookup.cpp) were compared with 00558360 / 0055c830 instruction by instruction
  (bounds, signed loop / unsigned keys, walk back over equal keys, MRU relink order): equivalent.

## Results (2026-12-16, Quick Race, 6 opponents, 200 s each)
- Opponent position: owner virtual +0xc (not +0x20); grid distances 4-8 m. Opponents = usage 2 in 007da590.
- 3D fps: base 22.7, race_ai_skip=2 22.0, race_car_lod=1 21.6: no gain (noise). Races are GPU-bound (~24 s of
  GPU waits per 200 s in all three); AI + physics total 2-3 ms per frame. Both settings stay off (experimental).

## Correction: races are not GPU-bound (2026-12-16, run qrA perf lines)
- Race windows: frame 40-50 ms = all game thread; GPU busy 27-35 ms per frame (below the frame). The gxm "frame
  slot waits" are the display side, not the game thread.
- The game thread waits on the sound lock in race windows ~1.75-2.1 s per 10 s (~8 ms a frame; EAXSound update
  12 ms per call, ~8 ms of it blocked), free roam with no opponents ~0.25 s per 10 s. The per-car cost is on the
  audio side: the audio thread holds the lock ~48 % (engine synthesis 005373b0, skid bank routine 2 per car per
  tick; STATUS 12-12).

## Repeat, alternating (2026-12-17, Quick Race, runs rc_on1/off1/on2/off2)
- race_ai_skip=3 + race_car_lod=1 vs both off: 22.3 / 22.9 / 23.1 / 22.6 fps 3D (on/off/on/off), no errors. The sim
  flush 0x5612c0 is ~0.8 ms shorter with them (12.8 vs 13.6 ms per frame), but fps does not move: the frame is not
  bound by the sim alone (display call, sound lock and present waits absorb it). Both stay off.
