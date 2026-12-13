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

## Step 2 result (2026-12-13)

`display_thread=on` (src/nfsc/display_thread.cpp, default off): 0x699230 runs on a host thread of its own with its own
thread block and stack, the game thread's guest thread id, TLS slots, last error, registers, x87 state and FPSCR; it
takes the execution lock the game thread gives up meanwhile. The Direct3D queue treats both thread blocks as one owner
(bridge::setDeferAlias). AI Quick Race and canyon challenge: 0 errors, no missing functions, pictures right.

| Run (240 s) | off | on |
|---|---|---|
| AI Quick Race, race windows | 19.8 / 20.6 fps | 17.8 / 16.9 fps |
| Canyon challenge, race windows | 27.9 fps | 26.2 fps |

- **Core 2 is taken**: there the display thread shares the core with the EA audio thread at the same priority; a race
  call took 120-146 ms (21 ms of it running) and the audio thread, preempted inside the sound lock 0x00bc9a50, held it
  5.3 s per 10 s instead of ~0.5 (5 fps). In order it now runs on core 0 (display_core, the game thread's core).
- **The handover gap costs 5-13 ms per frame**: while the display call holds the lock (15-20 ms) the timer service
  (sound callbacks) and the other threads queue for it; when it ends their backlog runs before the game thread gets
  the lock back. Inline, the game thread keeps it. Taking the lock at the above-normal level made it worse (relock
  8-15 ms, ~75 yields a second of other threads).

Consequences for step 4: the overlapped display call must run without the execution lock (the game thread keeps it,
the display thread's shims go through a gate that takes it only for shims that need it), and on a core with time to
spare: core 3 (CapUnlocker; today helpers, io and the Direct3D queue thread) or core 2 with the EA audio thread moved.
Measure the free time of cores 2 and 3 in a race first.

## Free time per core (2026-12-13)

`core_probe=on` (with timing_log=on; src/platform/perf.cpp): a spinning thread at the lowest user priority (191) on
each core; its run time ("cpu idle0..idle3", ms per frame) is the time nothing else on that core wanted. AI Quick
Race, display_thread off, 25 race windows of 10 s (work/vita_probe_qr.log, 17-27 fps, frame 40-63 ms):

| Core | Free ms per frame | Runs there |
|---|---|---|
| 0 | 3-18 (the game thread's own waits: sound lock 0x00bc9a50, handovers) | game thread |
| 1 | 29-51 | render thread (8-13 ms), movie decoder |
| 2 | 1-7 | EA audio thread, job worker |
| 3 | 9-21 | Direct3D queue thread (14-35 ms), helpers, io |

So the overlapped display call (9-11.5 ms on the game thread) goes on **core 1**, at a priority below the render
thread so the GPU submission is never delayed by it. Core 2 has no room (as the step 2 run on core 2 showed), core 3
has room for about one display call but already carries the Direct3D queue the display call feeds.

Check run (work/vita_probe_core1.log, display_thread=on display_core=1, in order, priority 96 below the render
thread's 64): 0 errors; the display thread used 14-19 ms of CPU per race frame on core 1, the same as on core 0
(disp3: 15-18), so another core costs it nothing; render 7-11 ms and core 1 still 28-36 ms free. The call itself is
~15 ms of CPU, more than the profile's 9-11.5 estimate. (Correction, review 2026-12-13: the sound lock 0x00bc9a50 is
held 4-6 s per 10 s in race windows with the display thread off too (work/vita_probe2_qr.log), and the EA audio
thread took the execution lock ~0 times in both runs; the earlier "~0.35 off" compared a menu window. The in-order
slowdown is the handover gap alone.)

Reading the timing line: "busy N ms (P%)" is the GPU time per frame and the share of frames that had a GPU timing,
not the GPU's load. AI races (busy 27-34 ms of ~50 ms frames, frame = game) are CPU-bound with 15-20 ms of GPU
headroom; the canyon challenge (busy 34-40 ms of ~36 ms frames) is GPU-bound.

## The sound lock (2026-12-13)

The EA audio thread (guest 0xa, core 2) uses 40-53 ms of CPU per 50 ms race frame (core_probe with every thread
tracked, work/vita_probe2_qr.log): ~10 ms per 10.67 ms mixing tick at 24 kHz, so core 2 is full and ticks start
late. Its long holds of the sound lock (one per tick, ~6.5 ms, 51-64 % of the time) make the game thread wait ~2.4
times per frame, ~6 ms each: "cs" 6.8 ms per frame on average in race windows. The game's sound calls come from
EAXSound::Update 0x521fe0 (MainLoop at 0x6b7b65, 2.85 ms CPU per frame in work/samples_prof_qr.bin) and from the sim;
which part waits: src/nfsc/sound_update.cpp (overrides 0x521FE0, 0x8CF74B; "sound_lock:" line with timing_log).

Run sndlock_off (AI Quick Race, 13 race windows, work/vita_sndlock_off.log): the game thread takes the lock
~9,300-16,500 times per 10 s from EAXSound::Update (~60 takes per update call) and ~60-230 times from the event
flushes (sim); nothing from the display call or elsewhere. Waits: update 0.4-1.3 s per 10 s (150-235 waits), flushes
0.17-0.8 s (26-97 waits, longer each: up to 33 ms). Each update call takes 4-15 ms of wall time, 1.7-11 ms of it
blocked (mostly the lock). So EAXSound::Update off the game thread hides ~4-10 ms per frame (its own ~3 ms of CPU
plus its waits); the flushes' 1-4 ms of waits stay.

audio_update_lock=on (the update takes the lock once for its whole run) hung the game in the main menu (run
sndlock_on: the update blocks inside on work the audio thread does under the same lock). Holding it across the
update needs it released while the update blocks, as the reference port does; not pursued: moving the update to its
own thread is the larger and cleaner lever. The setting is removed.

## Checks for every step

AI Quick Race, canyon challenge and a 20-minute career soak (docs/MENU-PATHS.md), screenshots compared, 0 errors in
the logs; the user drives one race before a release.
