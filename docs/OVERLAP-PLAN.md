# Display call beside the game thread (plan, 2026-12-13)

Goal: take the game's display call (Main_DisplayFrame 0x699230, the CPU side of rendering) off the game thread's
critical path by running it on core 2 while the game thread goes on.

## Why

AI Quick Race profile (work/samples_prof_qr.bin, 20 fps, mean frame 49.7 ms on the game thread):

| Part of the frame (MainLoop 0x6b7930) | ms per frame (slow frames) |
|---|---|
| Event flushes 0x5612c0 (sim steps at 006b7a9f, second flush at 006b7b4c) | 13.6 (21) |
| Display call 0x699230 (at 006b7ba9) | 9.0 (11.5) |
| Loading service 0x6b68d0 + 0x521fe0 | ~6 |
| Rest (front end, sound, frame end) | ~10 |

The display call grows with the cars in view (draw calls 800 -> 1270: 24 -> 18 fps, GPU time unchanged), and every
millisecond it adds also adds sim catch-up steps in the next frame.

## Design reference

refs/NFSCVITA_ndr (a GPL-3 Carbon Vita port on the same UG1VITA base; design and addresses only, no code taken) runs
the display call on its own guest thread on core 2. In race frames it starts after the sim's event flush and runs
beside the second event flush, sound, loading service and frame end, up to a barrier before the next frame's sim.
Its README reports ~29 fps race averages.

## Steps

1. **Census** (this commit): a build that records which guest memory the display call reads and writes and which
   the rest of the frame does, per part (sim flush, second flush, rest of the game thread, other threads), with
   the code on both sides of each conflict (include/census.h, src/nfsc/census.cpp, tools/census.py,
   `tools/build.ps1 -Census`). The conflict list is the work list for step 3; nothing is guessed.
2. **Display thread, in order**: 0x699230 runs on a guest thread of its own on core 2 (copy of registers, x87 state,
   FPU mode, thread block fields), the game thread waits for it. Behaviour is unchanged; this tests the handover,
   the shims on another thread and the Direct3D queue from there.
3. **Shared state**: for each census conflict one of: a lock (reference counts, string pool, icons), a copy taken at
   the start (random seed, section lists), work moved to the barrier (heap frees, file-load callbacks), or a wait
   (the front end update).
4. **Overlap A** (the reference port's window): race frames only, behind a setting; the display call starts after the
   sim flush and ends at a barrier before the next one. Expected: 5-8 ms of the 9-11.5 hidden.
5. **Overlap B** (beyond the reference port): the display call also runs beside the next frame's sim. Carbon's sim
   hands render state over through its "connections" (RenderConn::UpdateServices 0x671b20: CarRender_Service,
   VehicleRenderConn::FetchData...) once per sim step: a snapshot design from the console versions. If the census
   shows the display call reading only those render-side copies (and the shared state of step 3), the per-step
   render updates are queued while the display call runs and run once at the barrier after it (the reference port
   already runs them once per frame, at its end). Then the whole display call is off the critical path: 9-11.5 ms,
   frame ~50 -> ~39 ms in AI races. The census answers this before any code: its flush1 part is the sim.
6. **Sim natives**: with the display call hidden, the sim (13.6 ms, 21 in slow frames) is the critical path. Native
   ports of its hottest functions (car suspension and tire step, road navigation, collision) with a compare mode,
   as the reference port did; then a census of one car's update against the others' for running cars in parallel.

## First census (2026-12-13, AI Quick Race, 541 race frames)

`tools/census.py census.txt build-release-clang-census/NFSCVita.elf --skip 0105f000-01160000` (the game thread's
thread block and stack). Run settings: work/census_run.sh (natives on the display path off, smaller streaming and
audio pools: the census build is 14 MB larger and its maps take ~5.5 MB).

| Rest part | Functions sharing memory with the display call | Main groups |
|---|---|---|
| flush2 (second event flush) | 0 | none |
| game (rest of the game thread) | 123 | front end updates (FEPackage::UpdateObject 0x5fcdc0, UpdateObjectTracks 0x5fa2d0, UpdateGroup 0x5eca20, 0x5ea0d0) against the display's FEngine render (0x5f7000, 0x5b0920, 0x5851d0, 0x599370); MainLoop 0x6b7930 resetting the draw list (0xab0be8 records, 0xab0bf0 count) that eDataRender::Init 0x727930 appends to; view globals 0xb1d520-0xb1d570 and 0xb1df20-0xb1df70 (0x7145b0, 0x72af50, 0x52aec0, 0x50d630); the frame counter 0xab0a78 |
| flush1 (sim steps) | 220 | collision (0x7e83e0, 0x7fc550, 0x80e8e0, 0x812360: the colliders' face caches the display's car shadows walk), car render objects (0x73a6b0, 0x747af0, 0x74e430, 0x74abc0), the view globals again (0x44b400, 0x7c1090, 0x46e6e0, 0x7c1b10) |
| thread (other guest threads) | 24 | the draw-list flush on core 3 (0x727230 and its setters): already concurrent today, synchronised by the async flush's fences |

So overlap A (the second flush, sound, loading, frame end) needs the front end wait, the draw list handed over at the
display call's start, the view globals and the frame counter. Overlap B (beside the sim) adds collision and the car
render objects: a larger but still bounded list.

The census also showed that `thread_local` variables in census.cpp were shared by all threads (the EA audio thread's
mixer counted as game-thread code); it now compares kernel thread ids. bankcode.cpp and d3d9_native.cpp also use
thread_local: to be checked.

## Checks for every step

AI Quick Race, canyon challenge and a 20-minute career soak (docs/MENU-PATHS.md), screenshots compared, 0 errors in
the logs; the user drives one race before a release.
