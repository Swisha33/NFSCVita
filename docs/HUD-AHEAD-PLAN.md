# HUD ahead: the race HUD drawn by the game thread beside the 3D view (2026-12-21)

Goal: shorten the display call (the critical path of race frames, ~20 ms of a ~43 ms frame at ~23 fps) by the HUD
layer's time. The game thread waits ~13-16 ms per frame for the display call at its barrier; it runs the HUD there
instead, while the display thread still draws the 3D view.

## Measurements (runs hp_1..hp_3, census_hud, census_hud2; normal build, AI Quick Race)

- HUD body 0x5915d0 on the display thread: 4.4-4.9 ms per race frame (setting hud_probe=1).
- Projected saving if the game thread runs it at the first barrier where it would wait, only when its wait exceeds
  the HUD: min(HUD, wait - HUD) = 3.4-4.3 ms per frame, mean ~3.7 (~+2 fps). At 0x726310 only: ~1.7 ms. Always at the
  display call's start: ~3 ms (loses where the game thread has no idle).
- GPU busy 30-36 ms per frame with the HUD on or off (the HUD's GPU cost is small; the GPU caps races near 28-30 fps).
- Per HUD run ~2200 Direct3D/D3DX calls. Not queued: D3DXMatrixMultiply ~500 and D3DXVec3Transform ~530 (pure math)
  and one IDirect3DVertexBuffer9::Lock (the minimap 0x742df0: its own dynamic buffer [0xb43044], D3DLOCK_DISCARD,
  handled without a drain). Drains on the display thread inside the HUD: 0.
- Census mode 1 (D = HUD, R = the display call before it, 860 race frames): shared with the 3D view / post code:
  renderer block 0xab0a80-0xab0bff (0xab0ba4 current effect wrapper; texture cache 0xab0bc8 / 0xab0b8c / 0xab0bcc-bd8
  in 0x714640; alpha cache 0xab0be0 in 0x7141d0; 0xab0bb4; reads 0xab0aac / 0xab0ab0 (set by the wrapper start
  0x721f40) / 0xab0aec (set by 3D code at 0x729c1f) / 0xab0abc device); texture lookup 0x55cfd0 / 0x55cbf0 (caches
  0xa8f2bc.., 0xa90084, 0xdbb6xx; 0x55cfd0 has a lock in flush_offload.cpp and calls 0x55cbf0 itself); HUD wrapper
  object fields 0xe06ce4 / 0xe08760-74 (0x730cb0's prelude against 0x721f40 / 0x71e4e0 / 0x713920); benign: counters
  0xb1df68 / 70, mouse 0xb1f620-3c, blink 0xa6c23c.
- Census mode 2 (D = HUD, R = everything after it until the next HUD): the next frame's flush1 (event flush) and
  FEManager::Update 0x5bb510 write the HUD's front-end objects in nearly every frame; the display call's tail after
  0x730cb0 (0x7311b0: wrapper / cache state, texture lookups, mouse) also shares. So a HUD job on the Direct3D queue
  thread (like flush_offload's jobs) would have to end before the next frame's game code: rejected. The game thread
  running the HUD keeps the front-end order (its own thread).

## Facts for the design (2026-12-21, evening)

- hp_4: the HUD makes no runtime calls but Direct3D / D3DX (no C runtime, no locked call). hp_5, per run: D3DX math
  ~1070 (D3DXVec3Transform, D3DXMatrixMultiply: no queue words), SetRenderState 235, DrawPrimitive 153 (minimap
  fans), effect SetInt / CommitChanges / DrawPrimitiveUP ~140 each, effect SetTexture 56, SetFloat 47, SetMatrix 40,
  SetVector 40, effect Begin / BeginPass / EndPass / End 16 each, SetVertexDeclaration 16, minimap VB Lock + Unlock
  1 (private lock, ~7500 words of OpBufferData), SetStreamSource 1. Queue words per run ~19k, max 25.6k. Effect
  calls are OpGuestCall records (d3dx9_fx.cpp deferCall); Begin stores the pass count at queue time from
  fx->m_queuedTechnique (the HUD never calls SetTechnique).
- Every non-queued Direct3D path drains first (drained<M>, effect call<I>, Lock's non-private path); only D3D_FIXED
  methods (creation data) and D3DX math run at once without. So a drain on the runner is the one place to stop it.
- 0x730cb0's HUD part (0x7310e7..0x731164): [0xab0ba4] = W = [0xb42fd4]; W->vtbl+0x10 (start); SetVertexDeclaration
  ([W+0x48]); effect [W+0x44] Begin(&passes, 0) -> [W+0x14]; BeginPass(0); ecx = [0xa97a7c]; call 0x5915d0 (plain
  ret); EndPass; W->vtbl+0x14; End; [0xab0ba4] = 0. Before it: 0x7300d0 (an obfuscated check, 0x188 in normal play)
  decides whether the HUD part runs at all.
- 0x5915d0: if [0xa5e20c]: 0x5f9e40 with ecx = [[0xa97a78]], then 0x585290([0xb1f638], [0xb1f63c]) (cursor).
- Exact renderer-block accesses of the HUD's helpers (static, direct-call closure of 5915d0, 713920, 7141d0, 7145f0,
  714640, 71c770, 71e4e0, 721f40, 722090, 742df0): reads 0xab08f4 (view), 0xab0aac, 0xab0aec, 0xab0abc (device);
  reads and writes 0xab0ab0 (721f40), 0xab0ba4 (current wrapper), texture cache 0xab0b8c / 0xab0bc8, writes
  0xab0bcc-bd8, alpha cache 0xab0be0 (7141d0), writes 0xab0bb4; counters 0xb1df68 / 70 (lost counts only). The census
  pairs on 0xab0be8-bf0 (draw list counts) are granule false sharing with 0xab0be0. 721f40 / 722090 switch wrappers
  (end the current one, start 0xb42fd8 / 0xb42fec, which the post code also uses): the wrapper objects' fields
  (census: 0xe06ce4, 0xe08760-74) get the same values from both (Begin's pass count of the same technique).

## Design (Fable review 2026-12-21: go with changes)

1. Claim. Per display call an atomic state: 0 free, 1 the game thread runs the HUD, 2 its stream is ready, 3 the
   display thread runs it. The game thread, at the first barrier where it would wait (d.done not ready), race frame,
   HUD flag set: CAS 0 -> 1, runs the HUD, stores 2 and posts. The display thread at 0x5915d0: CAS 0 -> 3 (run it as
   now) or wait for 2, splice, skip the body.
2. Guest state. The HUD runner's CPU gets relocation offsets (generate.py RELOC_GROUPS, a new group for the renderer
   block in the HUD's functions; flush_offload's groups stay as they are): a private copy of the block made at the
   claim, caches invalidated, [0xab0ba4] = [0xb42fd4] (the HUD wrapper), [0xab0ab0] / [0xab0aec] as the prelude and
   the view leave them. After the splice the display thread copies the HUD-written fields back (the texture and alpha
   caches, 0xab0ba4, 0xab0bb4). Texture lookups: one recursive lock for 0x55cfd0 and 0x55cbf0. Wrapper object fields:
   check that the HUD body leaves the HUD wrapper as the prelude does (it restarts it after the minimap).
3. Direct3D. The runner's calls go to a side stream: its own buffer, its own producer state (head, room, last
   record, fpscr (OpFpscr at the start; the main producer re-sends after the splice), frame open, stream / indices /
   declaration bound (declaration bound: the prelude sets it), stride, FVF, effect types cache). The producer fields
   move from Deferral into a Producer struct so every use is found by the compiler. While the runner runs, Direct3D
   calls of both threads take one producer lock (a flag plus an in-call handshake keeps the lock off the display
   thread's calls outside the window); the lock selects the thread's producer. Not queueable in the side stream
   (drain, boundOnly binding, by-name effect call): stop the runner there (wait for the splice, then the game thread
   continues as the main producer while the display thread waits). d3dGate runs the runner's calls without the
   barrier. Splice: the display thread copies the side records into the main ring record by record, adopts the
   bindings the side changed and forgets its last record.
4. Fallbacks: no claim when the game thread reaches no barrier with a wait, in non-race flows, with the pause menu
   or other screens not verified by a census, or after any stop of the runner (setting hud_ahead, default off until
   soaked).

### Refinements (2026-12-21 evening)

- Producer selection: during the side window (a global flag), prod() compares the host thread id with the runner's;
  otherwise the main producer. The side producer: own linear buffer (64k words), head / roomEnd (overflow goes to
  putSlow -> stop), last record, bindings (start: declaration bound as the prelude leaves it, stream unbound), frame
  open, effect types cache, FPSCR (an OpFpscr first; the main re-sends after the splice), record counts into a
  dummy array (the splice's puts count them). drain(): also enters drainSlow while the side window is open; drainSlow
  on the runner = stop.
- Stop (handoff): the runner marks the state, waits until the display thread reaches 0x5915d0 and splices what was
  recorded; then the runner goes on as the main producer while the display thread waits for it.
- Splice (display thread, native 0x5915d0): wait for the runner's result, copy each side record with put(op, words)
  (wraps and room as usual), adopt the bindings the side changed, publish; skip the body (ret).
- Guest state: new relocation group 5 = 0xab0aa8-0xab0af0 (0xab0aac, 0xab0ab0, 0xab0abc, 0xab0aec), group 2 as is
  (0xab08f4, 0xab09ac, 0xab0b88-0xab0c00); roots += the HUD helpers above (and 0x5915d0). Runner CPU: reloc[2] and
  reloc[5] point at its copy; flush jobs keep reloc[5] = 0 (live). Copy at the claim: live values, then [0xab0ba4] =
  W, caches (0xab0b8c, 0xab0bc8-bd8, 0xab0be0) forgotten, 0xab0ab0 / 0xab0aac / 0xab0aec / 0xab08f4 as the display
  thread had them at the last HUD start (snapshot in the 5915d0 native). At the splice: words the runner changed go
  to the live block; words the runner read that differ live (at the HUD point) from its start values are counted and
  logged (the reordering check).
- Texture lookups: the recursive lookup lock around 0x55cfd0 always exists when hud_ahead is on.
- A runner result the display thread never splices (0x7300d0 not 0x188, flow change): discarded and counted.

### Fable review of the refinements (2026-12-21 evening): go with changes

Blockers before phase 3 (the runner beside the display thread):
1. publish / publishDraw / makeRoom / waitRead / drained / statsHead are the main producer's only (done in phase 1:
   publish returns on the side thread, publishDraw skips it, putSlow stops the side first).
2. Natives in the HUD's tree read the live block with rc::ld32: hud_natives.cpp sub_742df0 (0xab0abc device,
   0xab0ba4 current wrapper), widescreen.cpp sub_71c770, frame_natives.cpp: they must add cpu.reloc[g] (one helper).
   The relocation closure follows only direct calls: add a static scan for functions outside it that reference the
   relocated ranges, besides the census check.
3. barrier() / siteBarrier() / display::call() reached inside the HUD on the runner would wait for the display call
   while it waits for the runner: a runner flag makes them return at once (as siteBarrier does on the display thread).
4. Stop handoff: wait for (HUD point OR display call end); when the HUD point never comes, the rest of the HUD's
   calls go to a discard sink (never into the ring after Present). The runner releases the execution lock while it
   waits (as barrier does) and must not stop while holding the texture lookup lock.
5. g_deferPending is shared: the side window keeps drain() going to drainSlow (g_sideWindow, done in phase 1).
Also: defer drainSlow's deletes while the side window is open (the runner's lookups beside the display thread's
deletes; the table itself is reserved for 65536 handles, so creation does not move it); at the splice recompute
each side Begin record's pass count and count mismatches (m_queuedTechnique read at record time); copy-back of the
caches: copy every cache word whose runner value differs from a sentinel no real value has; a verify mismatch turns
hud_ahead off for the session; flush jobs exclude group 5 explicitly (flush_offload.cpp copies every group).

## Phases

0. Probe the HUD's other runtime calls (C runtime, locked calls): the runner holds the execution lock, so a locked
   call is fine, but each must be safe beside the display thread.
1. Direct3D side stream (d3d9_native.cpp), testable alone: the display thread itself records the HUD into the side
   stream and splices it at once (same order, same thread) - output must equal today's.
2. Recompiler relocation group for the HUD's functions; one regeneration (then re-record PGO before a release).
3. Runner, claim, splice, private block, locks; census build check: the runner touches no live block address.
4. A/B Quick Races (hud_ahead on/off), career soak, pursuit, drift, pause menu, replays.

## Implementation (2026-12-21 night): phases 2 and 3

- Phase 1 run hs_1 (hud_side=1, the display thread records the HUD into the side stream and splices at once):
  Quick Race, 212-246 splices per 10 s of 18.8-20.4k words, 0 stops, 0 binding differences, 23.3 fps; menus as
  without it.
- Phase 2 (generate.py): RELOC_GROUPS group 5 = (0xab0aac, 0xab0ab4), (0xab0aec, 0xab0af0); RELOC_ROOTS += 0x5915d0
  and the HUD helpers (713920, 7141d0, 714640, 71c770, 71e4e0, 721f40, 722090, 742df0, 714140). The closure grows
  from 204 to 231 functions; of the 27 added only 0x742df0 is referenced from data (the minimap's own front-end
  vtable 0x9eaeb8), so flush jobs run none of them. flush_offload.cpp: groups from 5 on are not copied for jobs
  (offset 0, live). Static scan: 36 functions outside the closure reference groups 2/5 (the 3D view's renderer,
  0x730cb0, 0x7311b0, ...); none is in the HUD's census accessor list.
- Phase 3 (display_thread.cpp "HUD ahead", setting hud_ahead, on by default since 2026-12-22; hud_ahead_strict=1):
  - Claim state per display call: free, running, ready, display, stopping, handed off, orphan, done. The game
    thread claims at the first barrier where it would wait (lock released, not inside a texture lookup, HUD flag
    set, a snapshot from an earlier HUD start exists); the display thread at 0x5915d0 claims "display" or waits for
    "ready" / "stopping", splices, skips the body.
  - Runner CPU: the game thread's, x87 reset with the control word the display thread had at the last HUD start,
    reloc[2] / reloc[5] at its copies, ecx = [0xa97a7c], stack 2 KB below the barrier's esp, SEH list restored.
  - Copies: live values, then [0xab0ba4] = [0xb42fd4], caches 0xab0b8c / 0xab0bc8 / 0xab0be0 = 0xdeadbee0 (the first
    set runs), write-only words 0xab0bb4 / 0xab0bcc-bd8 = 0xdeadbee1 (any write is copied back), 0xab0aac /
    0xab0ab0 / 0xab0aec / 0xab08f4 from the snapshot. At the splice: those four, the current wrapper, ecx and the
    control word are checked against the live HUD start (a difference turns hud_ahead off with strict), then every
    relocated word the runner changed is written back.
  - Stop: hudAheadStop waits for the splice (handoff: the runner goes on as the main producer, the display thread
    waits for "done"); if the display call ends first (orphan), bridge::sideSink drops the rest and the runner's
    drains drain the ring as its producer (the display thread is idle then).
  - Effects: the side keeps SetTechnique / Begin techniques apart (d3dx9_fx.cpp); Begins that read the effect's
    technique note it, the splice counts those the ring has changed since and hands the side's techniques over.
  - Deletes wait while the side window is open; the texture lookup lock always exists with hud_ahead and notes its
    owner thread; barrier / siteBarrier return at once on the runner, d3dGate runs its calls at once.
  - hud_natives.cpp drawFans reads the current wrapper through the CPU's relocation.

### Fable review of the phase 3 code (2026-12-21 night): go with changes, all applied

1. A spliced HUD stayed "ready" (every frame counted as an orphan): the display thread stores "done" after the
   splice.
2. / 3. hudAheadDisplayEnd: "ready" (the runner finished, the display call never reached the HUD) is discarded there
   (the side window would otherwise keep deletes off through menus); "free" is closed ("display") so a barrier
   before the done post cannot start a runner for nothing.
4. The display thread's waits for the runner log every 2 s; an unexpected state at 0x5915d0 draws there.
5. The snapshot is dropped when a frame's display call is not started (menus, loading, a new race) and when the
   HUD runs off the display thread, so strict mode does not trip on old values.
7. Diagnostic: relocated words outside the lists whose value at the HUD start differs from the runner's start
   ("other words differing", first 2000 splices, each address logged once).
8. The game thread's block still names the execution lock after barrier's release (unlockContext keeps the
   pointer): the runner clears it while it runs, so lockedCall takes the lock for a runtime call.
10. Orphans that drop the rest of the HUD are counted. 11. The producer check reads TPIDRURO instead of calling
    sceKernelGetThreadId per Direct3D call.
After the regeneration: check that 0x714513, 0x714644 and 0x721f40 add cpu.reloc[2] / [5].

## Results (2026-12-21 night)

- ha_1 / ha_0 (same build, Quick Race, 150 s): hud_ahead works: ~180 HUDs per 10 s run by the game thread and
  spliced, 0 handoffs, 0 orphans, 0 differing words (strict stayed on), 0 errors, the race HUD on the screenshots is
  complete (minimap, lap timer, standings, speedometer, nitro / speedbreaker). Other relocated words that differ:
  only 3D-view words the HUD never touches (0xab0b98 env-map loop flag, 0xab0be8-bf0 draw list counts).
  Race-frame fps: 221.7 vs 220.7 frames per 10 s: no gain.
- Timelines tl_ha1 / tl_ha0 (new spans: queue runs, flush jobs, drain waits, HUD runner; tools/timeline.py
  "Display calls" section): the runner starts 6.3 ms into the display call and runs 4.55 ms, the display thread
  never waits for it; the call body loses ~2.5 ms (calls with the runner 18.92 ms of which BeginScene's drain 2.43,
  without it 19.09 / 0.13), but the call stays as long because:
  - BeginScene's drain (0x731331, the queue thread finishing the previous frame) grows 0.7 -> 2.1-2.4 ms, and the
    queue thread runs only ~0.45 ms of it: the display thread waits to be scheduled after the drain;
  - the GXM render thread (core 1 like the display thread, priority 64 against the display thread's 96) overlaps the
    display call 2.9 ms instead of 0.3 and preempts it outright.
  The game thread itself: sim flush 11.5-12.4 ms, SND lock waits 7-9 ms (the EA audio thread holds 0x00bc9a50 ~22.5
  ms per frame), streaming 4-6 ms, EAXSound::Update 3.6 ms, display barrier waits ~10-14 ms.
- display_priority=62 failed at boot (sceKernelCreateThread 0x80028023: applications get 64..191). New setting
  render_priority (gxm_device.cpp); both clamped to 64..191.
- display_priority=64 + render_priority=72 (timelines tl_r72h1/h0): display call 16.9 ms with the runner (18.9 at the
  old priorities), BeginScene's drain 0.83 ms; without the runner 19.3 ms (the render thread now waits, the call does
  not).
- CORRECTION (2026-12-22): the race figures first noted here came from a filter "more than 150 k draws per 10 s",
  which let menu windows in and dropped slow race windows. Recomputed with work/race_fps.py (windows whose display
  calls were all overlapped race frames), mean fps per run:
  | setup | old (hud_ahead=0, 96/64) | new (hud_ahead=1, 64/72 or 64/65) | gain |
  | Quick Race | 21.3, 20.6, 22.2 (ha_0) | 24.4, 23.3 | +12 % |
  | bot at 2x power, in the pack | 22.3, 22.7 | 23.9, 24.9 | +8 % |
  | use_core3=off, 2x power | 15.5 | 19.4 | +25 % (one run each) |
  Priorities alone: 22.6, 20.9. hud_ahead alone at the old priorities: 22.1 against 22.2 (no gain).
- The display thread still waits for the runner in about half of the splices (1.2-1.6 ms each).
- hsoak1 (render at 72, before the review fixes): 44 min career, 0 errors, 31976 HUD runs, all spliced.

## Fable done check (2026-12-21 night): "ship with changes"

- Done: a finished runner's assumptions are compared BEFORE its records are spliced; a mismatch drops them and the
  display thread draws that HUD (hud_ahead stays on; strict only turns it off after a handoff). Three unused HUDs in a
  row: the runner sits out 120 frames. render_priority 72 -> 65 (above the Direct3D queue thread, 70, and guest
  TIME_CRITICAL threads, 72). Removed: game_relock, debug_hud_off, the lockedCall probe. New test setting
  debug_side_words (a small side buffer forces a handoff).
- Not needed, with evidence: a stop inside a texture lookup cannot happen (0x55cfd0 calls only 0x558360, 0x55cbf0 and
  0x732860: no Direct3D call). Letting the runner "sink" there would have been a bug: sideSink publishes the main ring,
  which is only safe while the display thread is idle.
- Static check: the 30 functions that use the relocated words directly are not reachable from 0x5915d0; their
  pointer-called callers go through whole-frame renders (0x6b7890 -> 0x7311b0) or the 3D view (0x729320).
- Device tests, all 0 errors / 0 rejected / 0 orphans: rv_pause (pause, photo mode, resume, results), rv_side (2575
  forced handoffs, HUD complete, 24.8 fps), rv_drift (30.0 fps), rv_pursuit (was NOT a pursuit: a checkpoint challenge
  and a canyon drift), map_restart (pause -> restart -> results).
- After photo mode the minimap has no roads for a few seconds: also with hud_ahead=0 (map_off).

## Against v0.8.9, with a new PGO profile (2026-12-22 night)

- Profile work/pgo_1222.profdata (generated code of 12-21 18:35, five runs), PGO build = work/pgo5.self. Same Quick Race,
  bot at 2x power, 240 s each, runs alternating, work/race_fps.py, 0 errors in all:
  | frame cap | v0.8.9 | new PGO build |
  | 30 (default) | 26.3, 27.0, 27.5 (mean 26.9) | 28.1, 27.8, 28.2 (mean 28.0, +4 %) |
  | 60 | 28.2 | 28.0, 28.6 |
  | 60, sim_hz=60 | - | 27.0 |
  So the +8..12 % of the plain test builds shrink to +4 % at the default cap, and to nothing at the 60 cap (one v0.8.9
  run). frame_rate=60 stays off by default: with sim_hz=30 the frames above 30 have no new simulation step.
- Plain test build, 30 / 60 / 60 + sim 60: 25.7 / 26.3 / 21.9; drift at the 60 cap 31.5.
- Free roam (boot_race, 0 opponents, traffic 1.0) at the 60 cap, PGO build: 33.4 fps, 29.1 to 38.1 per 10 s.
- Pursuit (Challenge Series row 6, Pursuit Evasion, up to 14 police cars; ended while still chased): 26.8 fps, 4595 HUD
  runs all spliced, 0 differing, HUD complete with the pursuit board.
- Career, 25 min, 7 different races (vsoak, circuit / sprint / speed trap / canyon drift): 28.0 fps, 0 errors, 30890 HUD
  runs, 0 differing. gsoak before it raced one circuit four times (16 min, 28.6 fps, 0 errors); hsoak1 had done the same.
