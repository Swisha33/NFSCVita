# Status and roadmap

Last update: 2026-11-18 (evening).

## Decision: path 1, fork UG1VITA

Of the three paths in the original plan, path 1 (UG1VITA's tooling applied to NFSC.exe) is taken:

- UG1VITA is the only existing **Vita** runtime: GXM renderer, Vita memory arena, audio, input, IME, VPK
  packaging. The other two would need all of that written from scratch.
- It builds on Windows with PowerShell + Python and fetches VitaSDK/LLVM itself, which matches this machine.
- Its runtime is barely coupled to Underground (about 30 references, mostly build config), so the game-specific
  part is `tools/recompiler/generate.py` tables and `src/nfsu/`.
- The Carbon knowledge (entry points, patches, D3DX gaps) from the Mac port is data that can be carried over by hand.
- 32-bit ARM is proven for Carbon: the Android port also ships an ARMv7 build.

## Spike result (2026-11-15, UG1VITA discovery over NFSC.exe, 31 min on an i5-6300U, ~4 GB RAM)

| | NFSC.exe |
|---|---|
| functions found | 42,753 (Mac port via Ghidra: ~50,000) |
| x86 instructions | 1,450,756 (4.49 MB of the 6.03 MB .text = 74.5 %) |
| jump tables | 659 |
| bytes not attributed to code | 1.24 MB in 8,956 ranges (data in .text, padding, and missed functions) |
| MMX/SSE | present (movq, pmaddwd, mulps, ...): VP6 video decoder and math paths; must be gated like UG1VITA's SIMD_GATED |

### First full generation (2026-11-15, `tools/recompiler/generate.py`, 54 min, peaks at ~9 GB incl. swap)
491 bucket files + registration, 239 MB of C++. Problems the report listed, and what was done:

| Problem | Count | Fix |
|---|---|---|
| x87 `fucompp` / `fcompi` / `fucompi` / `fldlg2` not in the code generator | 679 / 17 / 1 / 3 | added (codegen/fpu.py, fpustack.py) |
| `lock cmpxchg` | 1 (0x8dae47) | added (codegen/integer.py) |
| MMX `punpckhdq` / `movntq` / `paddusb` | 24 / 20 / 1 | added with NEON versions (codegen/mmx.py, include/mmx.h) |
| SSE/SSE2 outside gated ranges | 2,450 in 0x886f4e-0x8d81d6 | gated: EA VP6 video + audio middleware, CPUID-dispatched |
| "flag convention" readers | 11 | entries guessed from data (0x6e6f4d = "Mon"): NOT_INDIRECT |

Second generation (same day, 66 min): **0 problems**. Left in the report, all expected: 11 `int3` padding traps, 119
traps after calls that never return, 1 undecodable byte run, and 2,450 SSE/SSE2 sites in the gated ranges.

Note: the writer's handling of mangled C++ imports and data imports (`_iob`, `_adjust_fdiv`) was added during that run,
so `src/nfsc/generated/nfsc.cpp` from it still has the old registration. The next generation fixes it.

### Code size, measured
Every 25th bucket compiled with the clang game-code flags (`tools/measure_codesize.ps1`): 0.45 MB of functions for
8.5 MB of C++, i.e. **about 13 MB of ARM code for the whole game** (x86 code expands about 2.7x). The earlier guess
of 83-166 MB was far off: code size is not a memory problem. The guest heap and Carbon's pools are.

## What Carbon needs beyond Underground

| Area | Underground (UG1VITA has it) | Carbon needs |
|---|---|---|
| C runtime | linked into Speed.exe, translated with it | imported from msvcr71.dll (134 functions) and msvcp71.dll (3): translate the rebased DLLs or write native shims (95 not yet in UG1VITA) |
| D3DX | linked in, native overrides | imported from d3dx9_30.dll (19 functions, all new: effect pool, effect from resource, cube/volume DDS, LoadSurfaceFromSurface, FillVolumeTexture, math) |
| Effects | 20 Cg ports of Underground's effects | 30 fx_2_0 binaries in NFSC.exe resources (IDI_*_FX, 379 KB), precompiled, so no HLSL compiler; each needs a Cg port + GXP |
| Win32 | | +15 kernel32, +6 user32, +7 advapi32, +2 rpcrt4, +14 ws2_32 (stubs for offline play) |
| Memory | guest heap 96-192 MB | track streaming pool alone ~130 MB on PC (006b6e00); must be shrunk |
| Audio banks | x86 routines in .abk translated (bankcode.py) | same mechanism (Android port does it for Carbon) |
| Videos | VP6 | VP6 too; Mac port needed MoviePlaybackFix (00888908 audio wait) |

## Milestones

0. **Setup** (done 2026-11-15): game checked (v1.4 hash OK), references downloaded to `refs/`, UG1VITA imported
   as the base, discovery spike written (`tools/recompiler/spike_nfsc.py`).
1. **Generator for NFSC.exe** (done 2026-11-15): `tools/recompiler/generate.py` now holds NFSC tables; translates
   with 0 problems. Toolchain (VitaSDK, LLVM 22.1.8) in `.deps/`; CMake/build scripts point at `src/nfsc/`.
   **Import layer** (done 2026-11-15, docs/IMPORTS.md): shims for all 348 imports; the runtime and the import
   registration compile. Generator now also handles Carbon's setjmp (SETJMP 0x87ef70) and the x87 stack effect of
   CRT imports (IMPORT_FPU_DELTAS).
   **First VPK** (2026-11-15): `tools/build.ps1` regenerates (0 problems, 47 min) and links
   `build-release-clang/NFSCVita.vpk` (12 MB; ELF .text 19.6 MB incl. runtime). Registry defaults for Carbon's key
   (Language "English US", Install Dir "C:\"). **Next: first run on hardware** (docs/TESTING.md), then fix what the
   log shows on the way to the EA logo.
   **Hardware runs** (2026-11-15, logs pulled with `curl.exe -s -o work\vita_runN.log
   "ftp://<vita-ip>:1337/ux0:/data/NFSCVITA/nfscvita.log"`; VitaShell FTP on the user's Vita):
   1. SSE `movss` at 0x008d7f29 in EA's audio library (used without a CPUID check) -> codegen/sse.py translates SSE
      on cpu.xmm (full regeneration).
   2. RaiseException 0x406d1388 (MSVC thread naming) -> returns, logs the name (kernel32.cpp).
   3. IDirect3DDevice9::CreateQuery -> Query object: event = finished, occlusion = 4096 pixels (d3d9.cpp).
   4. D3DXCreateEffectFromResourceA failed, game called address 0 -> d3dx9_fx.cpp (all 30 effects load; list in
      run 5's log: IDI_WORLD_FX 43 params/4 techniques ... IDI_HDR_FX 15 techniques).
   5. Guest memory exhausted: streaming pool 139,059,376 bytes (006b6e00 -> 007a42e0 at 0xb70650) = 68.4 MB fixed
      (MOV EBX 0x445c000 at 006b6ef2 / 0x441c000 at 006b6ef9) + [0xa62c48] KB (65000; sub-pool 0xb77018 carved by
      007e4910; other mode uses [0xa62c4c] = 1) + extras. Fix: main.cpp writes [0xa62c48] = cfg stream_subpool_kb
      (default 24000) -> pool ~93 MB. Also DXT5 textures (FormatBC3, UBC3) added.
   6. `IDirect3DDevice9::CreateVolumeTexture is not implemented`, after `D3DXCreateVolumeTextureFromFileInMemory`
      and `D3DXCreateCubeTextureFromFileInMemory not supported yet`. Mac port notes (refs/nfs-carbon-mac CLAUDE.md,
      kit changes 7-10): 0073c1a0 creates an N^3 A8R8G8B8 volume (colour-grading LUT) filled by
      D3DXFillVolumeTexture with callback 0073c100; GLOBALB.BUN handlers 0070f6c0 (five 256^2 DXT1 DDS cube maps
      into 0xab09d0[]) and 0070f670 (32^3 A8R8G8B8 DDS volume, 6 mips, into 0xab09e8). Fix (built 2026-11-15, not
      yet run): `src/lib/winapi/d3d9_volume.cpp` (VolumeTexture, KindVolumeTexture, 22-slot vtable; levels packed
      in one guest MemMap, LockBox hands them out; A8R8G8B8/X8R8G8B8/A8/L8; binding accepted, samples nothing
      yet), DDS cube + volume loaders and D3DXFillVolumeTexture (guest callback per texel via crt::callGuest) in
      d3dx9_30.cpp. Also fixed: IDirect3DQuery9 and the volume texture had no D3D9_UNPACKER, so Query methods
      read the guest COM block as the host object (m_type/m_device garbage).
      Expected log lines: "volume DDS loaded: 32x32x32", "D3DXFillVolumeTexture filled NxNxN", "cube DDS loaded".
      Later (rendering): the LUT as a 2D atlas (N x N^2) for IDI_VISUALTREATMENT_FX; the Mac port was black in
      3D without it. Mind the Mac port's kit changes 8/9: shared effect-pool params and pass sampler slots must
      take their own reference to the LUT, or it is freed at race load.
   Free user RAM after the guest arena: 48 MB; at the stop in run 5 only 30 MB was left.
   Runs 7-18 are automated: `tools/vita.ps1 run` (vitacompanion: FTP 1337, commands 1338) uploads the new
   eboot.bin, closes and starts NFSCVITA0 and fetches the log; no VPK install for code-only changes.
   7. Volume DDS, cube DDS and the LUT fill work. StretchRect -> logged no-op (d3d9_device.cpp).
   8. x87 overflow: the analysis inferred a float result at the indirect calls 0067a398/0067a3c5 of memory-mode
      function 0067a340 and RC_FPU_CALL pushed 0.0 each call. Codegen now emits RC_FPU_CALL_LOG (log only) in
      functions whose x87 stack is in cpu.fpu (full regeneration; confirmed in run 9: "kept (stack in cpu.fpu)").
   9-17. Log went silent ~25 s in while the game ran on (the user saw a grey screen with stuttering movie audio).
      The open-per-line log lost every line from then on; the log is now one sceIo descriptor kept open
      (platform/log.cpp). Diagnostics added: Present heartbeat every 10 s (frames, draws), infinite waits logged
      after 10 s with the guest caller (kernel32.cpp), a stall watchdog thread (winapp.cpp: logs the lock holder's
      stack words after 8 s without a frame; "alive" line every 10 s with the open guest files), abort/exit/terminate
      hooks (main.cpp). Movies: ~8 fps (VP6 decoded by guest code), grey (no shader translation yet).
   18. Movies skipped: main.cpp sets the game's skip-movies switch [0xa9e6d8] = 1 (setting skip_movies, default
      on; 005baea0 posts 0xc3960eb9 at once). Front end then runs at ~16 fps, ~570 draws/frame. Open:
      - `sceGxmExecuteCommandList failed: 0x805b001f` (2627 times) once draws reach ~66k per 10 s.
      - Stop: `dynamic_call: no method registered at guest address 0x01afd564` (heap address: very likely the
        x86 routines of an audio bank, SOUND/**/*.abk). Port UG1VITA's bank code (tools/recompiler/bankcode.py,
        src/nfsu/bankcode.cpp) with Carbon's loader / library table / bank list addresses.
      - D3DXLoadSurfaceFromSurface still unimplemented (00732ca0 at boot; vinyls later).
   19. The 0x01afd564 stop did not come back (5+ min in the front end at ~17 fps). A missing method now logs the
      bytes at the target, the nearest "ABKC" header below it and the caller's stack words (winapp.cpp), so the
      next occurrence tells whether it is bank code. Carbon's exe has no "ABKC" compare: its bank list and loader
      are still to be found if the port is needed.
   20-21. The rejected lists were small filter scenes (80x60, 160x120, 128x128; 2 draws each). Scenes under
      JobMinimumDraws (32) now draw on the immediate context; a rejected list is drawn again immediately and
      logged once per shape. Run 21: no rejections. The log is one open descriptor, so FTP saw a stale size:
      logSync() every 10 s from the watchdog.
   22. Stable front end (~17 fps, ~570 draws/frame). The user's photo: title screen, but every textured draw is a
      flat quad (logo = white rectangle, text = solid blocks): effect passes applied nothing to the device.
   23. d3dx9_fx.cpp applyPass (BeginPass, CommitChanges): render / texture stage states of the pass (Wine's state
      table), the textures + sampler states of the pixel shader's samplers (CTAB register set 3 -> sampler param ->
      its Texture state -> texture param), and direct Texture states. Preshader-computed states are skipped. ~15 fps.
      Still blocks on screen (user).
   24-28. debug_frame_dump showed the textures bound and the uploads real (DXT data, upload fingerprints in
      d3d9_resources.cpp, declarations logged), but stage 0 colour/alpha op = DISABLE in the game's shader draws, so
      the fixed-function stand-in drew the vertex colour only. applyPass now sets stage 0 to texture x diffuse.
   29. Title screen with readable "click to continue" (user). The "freezes" of runs 27/29 were crashes whose last
      lines reached the log only later: a call into bank code (ABKC header 0x01afd4c0, target +0xa4).
   30. src/nfsc/bankcode.cpp: UG1VITA's bank code interpreter (finds the bank by scanning down to its ABKC header,
      offsets relative or absolute, adds sub r32,r/m32 and imm32 group 1; survey work/abk_survey.py: 389 routines,
      207 distinct, ~15 instruction forms). Press start: menu for a second, then a call to 0x008a2dda (sound player
      table 0x00a03ec0, never discovered). generate.py EXTRA_ENTRIES += 0x008a2dda and five other data-pointed
      functions after padding (work/missing_entries.py); full regeneration.
   31. Main menu stays up (user: ~9 fps; log 12-15 fps, 400-600 draws/frame). "Start Career" -> call to
      0x00668a10: registered by `push 0x668a10` at 00669d83, rejected by discovery ("code pointer / runs into an
      entry"). The analysis JSON's `rejected` list (1052) holds no other function-like candidate, so this should be
      the last miss that the image itself references. EXTRA_ENTRIES += 0x00668a10; full regeneration (run 32).
      Also: waits on a thread handle now end when the thread returns (kernel32.cpp, Thread::finished); before, they
      failed with "not a waitable handle".
      For the porting guide: after each generation, list `rejected` entries whose first bytes are a prologue after
      padding and add them as trusted entries before the first hardware run.
   32. (2026-11-16 00:17, build with 0x00668a10 as an entry; automated run, nobody at the Vita.) Boot unchanged:
      all 30 effects, volume/cube DDS, LUT fills, ~2 fps during the first 10 s (loading). The log stopped growing
      at 14,880 bytes after the first watchdog line (~20 s in) and a later `vita.ps1 log` gave the same size:
      hang or crash, its last lines may only show after a Vita restart (`vita.ps1 log` then). "Start Career" not
      tested yet. Next: restart the Vita, fetch the log, rerun, press Start Career. Project moved to a stronger PC
      after this run (docs/HANDOFF.md).
      Correction (2026-11-16, log fetched again from the new PC, 17,038 bytes): it was not a hang. The front end ran
      on for ~50 s (12 fps, 400-650 draws/frame; first bank routine interpreted) and stopped with
      `dynamic_call: no method registered at guest address 0x00530030` (bytes 8b 44 24 04 83 e8 00 74 11 48 74 06,
      caller 004a777c). Cause: vtable slot 009cde88 holds 0x00530030 right after 0x00530020, and discovery's text
      filter (discover.py, "UTF-16 characters after UTF-16 characters") took both dwords for a string, so the
      function was never an entry. `work/nfsc_look.py missing` (unregistered code pointers in .rdata/.data that
      start after padding and decode as code) lists six such functions: 0x00530030, 0x00530060 (same vtable),
      0x00670060 (009e1784, after 0x00670050), 0x0050fe30 (vtable 009cb6b4, after a float constant), 0x00500040
      and 0x00736f70 (referenced only from real text; added anyway, cost nothing). All in EXTRA_ENTRIES; full
      regeneration for run 33 (first build on the new PC, .deps fetched again).
      For the porting guide: a function at an address 0x00XX00YY with printable XX/YY looks like UTF-16 in a vtable;
      run the `missing` scan after every generation, it does not rely on the analysis JSON's `rejected` list.
   33. (2026-11-16, first build on the new PC: toolchain fetch + regeneration + compile 48 min, of which
      nfsc.cpp alone ~22 min.) The six entries are registered; the front end runs past run 32's stop. "Start Career"
      (user) loads and stops: `guest memory exhausted (requested 74368560 bytes)`, arena 192 MB, 25 MB free.
   34-35. Who asks: MemMap::addReport hooks now log the lock holder's guest stack, registers and raw stack words
      (winapp.cpp), and heap.cpp logs every large block >= 8 MB. Lesson: direct calls leave no return address on
      the guest stack (only indirect ones do), so the "code addresses on the stack" are mostly SEH handlers; the
      frame was identified from saved registers and arguments instead. Large blocks at boot: 33,554,596 at
      0x01afd000 (holds the sound banks), 9,381,972, 97,075,364 (pool 7 = streaming pool), 14,278,200.
      The request: 00476560 (the game's pool allocator: a pool without room grows by malloc of
      max(size + align + 0x10, [0xa4e29c])) for bMalloc 00476b20(size 0x046ec580 = 74,368,384, flags 0x2000 =
      main pool, align 0x80), called from the track streamer at 0079ebf4: a section whose size ([ebp+0x18])
      exceeds the largest free block of pool 7 (004750f0(7)) is, if it is section 2500 (0x9c4), allocated from the
      main heap instead (other sections are counted as pending). The career intro canyon (STREAML5RB.BUN, 82.8 MB)
      has a 74.4 MB section 2500; pool 7's track part is 0x441c000 + 0x80000 = 71.9 MB (00699a60 / 006b6ef2;
      [0xa9e668] set selects 0x441c000 and takes 0x40000 off the car sub-pool; + 0xc8000 from 00557f70).
      Related: 006bbe70 re-carves the car sub-pool at race load, with [0xa62c4c] = 1 KB when 006999c0() == 1;
      whether that ran before the section load is not known yet.
   36. generate.py PATCHES: track part 0x4800000 / 0x4840000 (+0x80000 = 76.0 MB), so the section fits pool 7
      (+4.1 MB of arena). main.cpp logs pool 7's free list and the mode switches on exhaustion. Full regeneration.
      Result: same stop, same request. The premise was wrong twice: (a) the pool table slot [0xa84c20 + 7*4] is 0
      at that moment (pool 7 is not registered while the track loads), so section 2500 goes to the main heap
      whatever the pool size, on PC as well; (b) the section is not the canyon's: L5RB.BUN's section 2500 is
      0x23520 bytes, the 0x046ec580 one is in L5RA.BUN (the city; entry at file offset 0x3d148: number 0x9c4,
      offset 0x00dbd000 in STREAML5RA.BUN, size twice). Switches at that point: [0xa9e668] 0, [0xb69c10] 0,
      [0xa631b8] 1, [0xa9e620] 0. The 33,554,596-byte block is a bMalloc of exactly 0x2000000 (+0xa4 pool
      overhead); requesters to check: 005ad902 (0059dd90) and 005e693e (005e4590).
      PC budget: 74.4 MB permanent section + 139 MB pool. Vita arena: 192 MB, of which ~72 MB are other things.
   37. The pool pays: PATCHES now replace both `mov r, 0x445c000 / je / mov r, 0x441c000` sequences (006b6ef2,
      00699a68) with a read of the slot 0x00c2b400 (zero padding after .rsrc), filled by main.cpp from the new
      setting stream_track_kb (default 20000; PC 70000); stream_subpool_kb default 24000 -> 16000. Pool ~37 MB,
      which should leave ~86 MB free before the 74.4 MB section. Tuning needs no regeneration from here on.
      Open: whether 20 MB of track sections and a 16 MB car pool are enough to show the intro.
      Result (user pressed Start Career after ~7 min in the menu at 15 fps): the section loads ("heap: large
      block of 74368548 bytes"), loading goes on for ~20 s, then `guest memory exhausted (requested 235872
      bytes)`: 888 KB free of 192 MB. Heap 153 MB (72.6 section + 36.8 pool + 32.8 + ~11), vertex/index buffer
      shadows 20.7 MB in 2004 blocks (10 MB in the menu), thread stacks 10.3 MB, chunks 8 MB. Host side then:
      user 16 MB, cdram 40 MB, phycont 26.6 MB free (phycont unused).
   38. More arena: the vertex/index GpuHeap takes its chunks from phycont memory (main memory as fallback,
      gxm_render.cpp), so s_reserveMemory 64 -> 48 MB and s_maxMemory 192 -> 208 MB (memmap.cpp). Boot log:
      212992 KB for blocks, user 31.7 MB free after it. heap::setLargeHook: every large block >= 8 MB logs its
      requester. The 33,554,596-byte block: 0051f780, size = [0xa631b8] ? 0x2000000 : 0x4000, pointer
      [0xa8c2b8], size [0xa8c2c0]: the audio pool (sound banks, ABKC at +0x4c0). The 0x2000000 "pushes" at
      005ad902 / 005e693e are flags, not sizes. The 14,278,200-byte block: bMalloc(0xd9dd94, 0x2000), freed later.
   39. PATCHES: 0051f780 reads the slot 0x00c2b404 (setting audio_pool_kb, default 32768 = PC). The exhaustion
      report logs the newlib heap use and how many pages of the audio pool were ever written. Full regeneration.
      Run 39 (pool 20 + 16 MB, arena 208 MB): the section loads, ~20 s later no frames, main thread holds the
      execution lock in 0055fbe0 (called from the car loader 007e4bb0). 0055fbe0 places resource files in game
      pools (004750f0(pool) = largest free block) and ends with `mov dword ptr [0], 0` when bytes are left over:
      the PC game's out-of-room assert. Guest address 0 is writable here, so the game runs on broken: a freeze,
      not a stop. To do: make writes to guest address 0 fatal with a log line (they mark asserts all over the exe).
   40. Car sub-pool back to 24000 KB; the watchdog logs the memory report at a stall. Start Career: exhausted
      again at 208 MB (4 MB texture lock buffer, 1.5 MB free): heap 161 MB, buffer shadows 22.8 MB, texlock
      5.6 MB. newlib heap: 19.4 MB in use of the 64 MB reserved. Audio pool: every page written (it is filled
      at creation), so that scan says nothing about its use.
   41. _newlib_heap_size_user 64 -> 36 MB, s_maxMemory 208 -> 236 MB. Start Career: 37 MB free, and a second
      request for 74,368,384 bytes (same streamer site, reached from the front-end state change 0066e300 /
      005b0120) while the first block is live.
   42. Logged: file reads >= 4 MB (kernel32.cpp ReadFile) and releases of large heap blocks. The section is read
      twice into the same buffer (6.9 s each, two file handles), no large block is released, then the third
      allocation fails. Streamer section states ([section+0xc]): 1 buffer allocated (0079ebf4 / 0079eac7),
      2 read issued (007a43f0, callback 007a2a80), 3 loaded, 4 activated (0079e670), 0 unloaded (0079e700:
      bFree of [section+0x4c]). Activation compacts: 006adbc0 allocates the compacted size with flags 0x2087,
      copies, and bFrees the 74 MB buffer. bFree returns it to the game's pool 0, which never gives a grown
      chunk back to malloc; the next load takes the same free block (same address), and after later small
      allocations have carved it up, the load after that grows the pool by another 74 MB.
   43. PATCHES retarget four calls: the oversized-section allocation 0079ebfa -> malloc thunk 006a1560; the
      section buffer frees 0079e75a, 0079a2b5, 006adc6c -> free thunk 006a1590. crt_free forwards pointers that
      are not guest heap blocks to bFree 00476d70 (crt::setForeignFree), because those sites also free pool
      blocks. Expected: "large block ... released" after each activation. Full regeneration.
      For the porting guide: a game allocator that grows by malloc and never shrinks hides freed memory from
      the port; log large blocks and their releases early.
      Run 43 (after two build slips: the compaction call is at 006adc6d, not 6c; setForeignFree lives in
      win32::msvcr71): works, "large block of 74368384 bytes ... released" after each of the first two loads.
      The third load failed with 110 MB free, largest range 65 MB: small blocks had landed in the vacated space.
   44. heap.cpp: large blocks >= 16 MB are placed at the top of the arena (MemMap::High). **The memory wall is
      passed**: three loads and releases of the section, 97 MB free afterwards, the loading screen ends (user:
      audio only, then closed). Log: 2 fps with ~70 draws/frame, then `d3d9: object 0x01801200 was released`
      and `dynamic_call: no method registered at guest address 0x00000000` (a released object's block has
      vtable 0, so a method call through it calls 0). Suspect from the Mac port (kit changes 8/9): the
      colour-grading LUT freed at race load through missing references in effect parameters / sampler slots.
   45. d3d9.cpp names the kind an object block held last and logs the destruction of the rarer kinds.
      Built and uploaded 2026-11-17 (build-release-clang/NFSCVita.self is this build); the run was started and
      sat in the menu, Start Career not pressed yet. **Next:** `tools\vita.ps1 run -Seconds 45 -Out
      work\vita_run45.log`, the user presses Start Career, then `vita.ps1 log`: read the "destroyed" and
      "was released (the block last held a ...)" lines, fix the missing reference, and look at why the world is
      dark and at ~2 fps (~70 draws/frame) after the loading screen.
      Result (log fetched 2026-11-17 as work/vita_run45b.log, Start Career had been pressed): same stop, and the
      new line reads `object 0x01801200 was released (the block last held a texture)`. So it is a plain 2D
      texture, not the volume LUT or a cube map (no "destroyed" line of a rarer kind in the log): the Mac-port
      LUT suspicion is not confirmed. The call through it comes from the main thread (esp 0x00f3e8d0), about
      10 s after the loading screen ends. **Next:** log AddRef/Release with the guest caller for that block
      (or for every texture whose count reaches 0 while it is still bound to a stage or held by an effect
      parameter in d3dx9_fx.cpp: SetTexture on an effect must take its own reference), then rerun.
      The effect side already holds its own references (FxEffect::setTexture, GetTexture AddRefs), as in
      NFSUG2_VITA, so the gap is elsewhere.
   46. Reference history for textures (d3d9.cpp, Object::noteRef): creation and the last 10 AddRef/Release
      (including binding references), each with the guest return address and Direct3D method that was running
      (g_methodCaller / g_methodSlot, set in `drained`). The "was released" line now names the current method and
      caller and prints that history. Note: D3DX imports do not set the caller, so a texture made by D3DX shows
      the last Direct3D method as its creator.
      Result: the dead object is a texture made by CreateTexture; history c(1) +GetSurfaceLevel(2) b(3) -(2)
      u(1) b(2) -(1) u(0), then a third surface Release -> crash. The "caller" words are not return addresses
      (the recompiled call does not store one at [esp]), and the slot is global, so b/u events carry the name of
      whatever drained method ran them. So the game releases once more than it acquired through us; no method
      of ours hands out a pointer without AddRef (checked: GetBackBuffer, Get/SetRenderTarget, depth, GetTexture,
      GetContainer, GetSurfaceLevel, CreateRenderTarget, effect GetTexture/GetPool).
   47. Split binding events (b/u) from AddRef/Release (+/-) in the history; result above.
   48. History also records every Direct3D method called on the texture or one of its surfaces (op m, with
      the object it ran on) and the texture's size/format/render-target flag. Not yet run through Start Career.
      **Direct boot** (from NFSUG2_VITA's boot_race): settings boot_race / boot_track / boot_opponents set the
      game's own SkipFE debug switch [0xa9e620] and its track [0xa6313c] / opponents [0xa63154]. The block of
      debug variables is serialised by 006bf080 (SkipFE 0xa9e620, track 0xa6313c = 5000, -1 -> 2000 at
      006bf060; laps 0xa63150 = 1; opponents 0xa63154 = 2; player car presets 0xa63184.. "M3GTRCAREERSTART";
      skip movies 0xa9e6d8; audio 0xa631b8) and copied into the race parameters 0xa7a1a8.. by 007a9b90.
      Run 48 with boot_race=on: no menu, the 74 MB city section loads and is released, then a steady ~6.5 fps
      at ~620 draws/frame for 70+ s without the texture crash. User: black screen, music, pause menu works, map
      slow; HUD at the start, gone after the pause menu.
   49. Start Career with the method history: the 256x128 A8R8G8B8 render target gets a second GetSurfaceLevel
      that adds no reference (op m without +): it failed with INVALIDCALL because CreateTexture forced render
      targets to 1 level, and the game released the stale pointer from the first call.
   50. **Career crash fixed**: render targets report the level count the game asked for (Texture::levelCount);
      each level below the first is a render target of its own, made on first GetSurfaceLevel and released with
      the texture ("render target 256x128 level 1 is a 128x64 target of its own"). The career ran on past the
      old stop. GetSurfaceLevel refusals are logged.
   51. **Shader method from NFSUG2_VITA**: src/platform/shadercomp.cpp (their compile mode, MIT) runs when
      ux0:data/NFSCVITA/shaders/compile.txt exists, compiles the listed Cg programs with the Vita's
      libshacccg.suprx (SDK 3.0.0) and exits; tools/shadercomp.ps1 uploads shaders/*.cg + the manifest
      (tools/shadercomp_list.cmake over cmake/shaders.cmake), starts the app, waits for compile.log and fetches
      the .gxp into shaders/gxp (-Compare: into work/gxp_compare). Recompiled UG programs differ in bytes from
      the shipped ones (other compiler build); not a problem.
      Carbon's effects carry a "shader" annotation per technique (3/2/1, 0 = fixed function; work/fx_dump.py
      lists all 30, work/sm_dis.py disassembles the blobs it writes to work/fx/). The Vita preset follows the
      game's own "lowlod" technique: IDI_WORLD_FX lowlod = vs_1_1 (pos x WorldViewProj; colour =
      lit-pow(colour, cvVertexPowerBrightness.x) * .y, clamped; uv + cvTextureOffset) + ps_2_0 (tex x colour);
      the same shaders in worldnormalmap / glassreflect lowlod; worldprelit = colour, mul_x2; worldreflect's
      road shader reduced to pow(colour, 1.3) * 2.
   52. cworld_v / cworld_f(_atest) (shaders/, compiled on the Vita): every technique of the world family
      (IDI_WORLD_FX, WORLDNORMALMAP, GLASSREFLECTSHADER, WORLDREFLECT, WORLDPRELIT) draws with them
      (d3dx9_fx.cpp FxFamily, setting carbon_shaders). Plumbing: FxEffect is an EffectPass; its values go into
      an Underground-style value block (d3dx9.cpp carbonBlock*, slots at UG parameter offsets, mirrored by
      CmdValues); kind EffectKindCarbonWorld = 0x40; blend from the device states the pass set
      (EffectBinding::deviceStates); textures from the device stages applyPass set. Run 52 (boot_race): no
      errors, race at ~1.5-3 fps. User photo: HUD (speedometer) and minimap drawn, the minimap as an unmasked
      white square (IDI_FE_MASK_FX), the 3D world black.
   53. debug_frame_dump now dumps 3 frames from frame 450 (debug_frame_dump_from) and, per effect draw, the
      effect, technique, WorldViewProj and the first vertex in clip space; every draw names the Carbon pass it is
      in (g_fxPassName). Finding: the scene is drawn into a **640x480 render texture** (the back buffer is 640x480
      too) and IDI_VISUALTREATMENT_FX puts it on the back buffer with a clip-space quad (vs_1_1 oPos = v0); that
      quad went through the fixed-function stand-in (device transforms) and landed off screen: the black world.
      The race frame: car 76 draws (IDI_CAR_FX technique 2), sky 11, FE 39, FE mask 8, screen effects 5,
      particles 6, world 6; clip coordinates of the world draws are sane.
   54. Screen family: cscreen_v / cscreen_f (clip-space position, texture shown as is) for IDI_VISUALTREATMENT_FX
      (Vita preset: no bloom, LUT or depth of field).
   55. Car family: ccar_v / ccar_f (IDI_CAR_FX technique 3 reduced: clamp(harmonic(n)) x (cvDiffuseMin + s x
      cvDiffuseRange), s from pow(n.v, cvPowers.x) and cvClampAndScales; paint = lit colour, decals where the
      diffuse map (stage 1) has alpha, x cvVinylScales.x; no specular / env map). IDI_SKY_FX joins the world
      family with alpha 0.5 (uPowerBrightness.zw). Race now ~5.6 fps (56 frames / 10 s).
      Result: in the race ~45 s, then a hang (user: "crashed"): no frames for minutes, the execution lock held by
      EA's audio thread (start 008a800c -> loop 008a7de6). Timer mode: every ~10 ms (timeGetTime) 008a7c75
      returns what is due = (timeGetTime - [obj+0x90]) * rate([[obj+4]+0xd4]) * 0.001 - mixed([obj+0x88],
      double), and the loop mixes it in 256-sample chunks without letting go of the lock. After a long stall
      (here the frame-dump frame) seconds were due; recompiled mixing is slower than real time, so it never caught
      up. Runs 53/54 already had 9 s stalls with the same holder. The user's photo of a message screen (T-Mobile
      SMS) shows the FE renders cleanly.
   56. winmm timeGetTime is paced for that thread (winmm::setPacedThreadStart(0x008a800c, 50), registered at
      CreateThread): it advances at most 50 ms per call, so a stall never becomes a mixing backlog (audio falls
      behind real time by the stall instead).
      Run 56: no "paced" line: Carbon's threads start through the EA thread trampoline 008daf40 / 008d6b40
      (entry and argument at +0x10/+0x14 of its block), and src/lib/gamethreads.cpp was still Speed.exe's table.
   57. gamethreads.cpp: Carbon's trampoline (setStartThunk 0x008DAF40, 0x10, 0x14); CreateThread reports the
      resolved entry to winmm. 
   58. FE mask family: cmask_v / cmask_f (IDI_FE_MASK_FX: rgb = tex x saturate(colour x 2), alpha = tex.a x
      mask.a (FEMaskMap, stage 1, second uv set) x colour.a). Run 58: paced clock active ("thread 9 (start
      0x008a800c) gets a paced timeGetTime"), mask active, 120 s in the race without a hang, but ~2 fps
      (~170 draws/frame): performance is the next big topic.
      Movies (NFSUG2_VITA movies.cpp: replaceMethod hooks on the VP6 codec's vtable, frames from an .mp4 beside
      each .vp6 through the Vita's AVC decoder, platform/video.cpp + mp4.cpp): Carbon has no 'MV0K'/'MV0F'
      immediates, so its codec addresses must be found another way; not started.
      User photo: the minimap is round now (mask works); HUD comes back after the pause menu; 3D still black.
   59-60. Screenshots: setting screenshot_every=N writes every Nth frame (up to 6) to ux0:data/NFSCVITA/
      shot_<frame>.bmp (gxm_device.cpp: the display callback copies the pixels, a thread of its own writes the
      file; writing from the callback crashed run 59, small system stack). work/bmp2png.py converts them.
      Setting debug_carbon_colors: world draws solid green, the screen copy a dark red floor, Carbon draws without
      depth test / culling. Run 60/61: red everywhere, no green: nothing in the shown 640x480 texture.
   62. **StretchRect** was a no-op since run 7: Carbon renders the scene into one 640x480 target and StretchRects
      it into the texture visual treatment shows. Now a GPU copy: a scene on the destination's target with one
      quad (cscreen programs) sampling the source level (d3d9_device.cpp). Run 62 (debug colours still on): the
      3D scene appears (green world, car, horizon).
   63. Real colours (work/shots63): the car (blue Viper, "CARBON" plate) behind the camera, a dark road and
      horizon, a tyre-pattern billboard, HUD and round minimap. The world is very dark (night; bloom, LUT,
      headlights and specular not drawn yet). Race ~1.5-2 fps.
      The game shows a career SMS (Free Roam) at the start of the boot race; the user presses Circle.
   64. (Timing run lost: the cfg upload did not take. Upload the cfg, then read it back over FTP before the run;
      `vita.ps1 close` first.)
   65. **Profiling**: src/platform/sampler.cpp (NFSUG2_VITA's sampling profiler, MIT; setting sampler=on, needs
      CapUnlocker; writes ux0:data/NFSCVITA/samples.bin) and tools/samples.py (names the samples with llvm-nm on
      build-release-clang/NFSCVita.elf; `python -I tools/samples.py samples.bin build-release-clang/NFSCVita.elf
      --top 40 --callers`). timing_log=on works (perf: lines every few seconds).
      **Race at 3.9 fps: frame ~260 ms = game thread ~35 ms of work + ~220 ms blocked**: "game blocked 227 ms ...
      preempt 220 | lock held: helper 221". GPU 11 ms (not the problem), 191 draws, 15.8k triangles. The helper
      holding the execution lock is almost certainly EA's audio thread 008a800c (mixes in recompiled x86 under the
      lock, preempts the game ~110x/s) -- what NFSUG2_VITA fixed with audio_mixer.cpp (EA SND mixer loop outside
      the execution lock, native x87-identical kernels, audit that retakes the lock) + audio_defer.cpp.
      Game-thread profile (70% waiting): guest 006a83a0 43% of the running samples (walks a whole chunk buffer:
      id, size, next = +size+8, counts the chunks into a 64-slot ring, then calls 0069a170 / 0046cec0 per chunk),
      FxEffect::shareParam 7% (fixed in 66), sub_69c5d0, sub_4758e0, sub_476560 (pool allocator), sub_87eac0
      (ftol), D3DXMatrixMultiply.
   66. shareParam caches each shared parameter's peers (FxParam::peers, FxEffect::s_generation). Setting
      sampler_thread=audio: the paced audio thread retargets the sampler to itself (winmm.cpp). Run 66 was started
      (boot race, timing_log, sampler, sampler_thread=audio); its results: work/vita_run66.log and
      work/samples66.bin, or fetch again: `tools\vita.ps1 log -Out work\vita_run66.log` and
      `curl.exe -o work\samples66.bin ftp://<vita-ip>:1337/ux0:/data/NFSCVITA/samples.bin`.
      **Next**: read the audio thread's profile; then take NFSUG2_VITA's approach (refs/NFSUG2_VITA/src/ug2/
      audio_mixer.cpp, audio_kernels.h, audio_defer.cpp): run Carbon's mixer outside the execution lock and/or
      native mixing kernels for the hot guest functions; or lower the audio thread's scheduler role so it stops
      preempting the game (src/lib/gamethreads.cpp setThreadRole, Carbon entries; UG's table was removed).
      Then 006a83a0 (who calls it each frame), then UG2's other speed-ups (native hot functions from the profile,
      30 fps lock, PGO profile from Vita runs).
      User's goal (2026-11-17): everything loads and renders properly and runs optimized; take whatever
      NFSUG2_VITA does that we miss. Movies via .mp4 still to do (Carbon's VP6 codec addresses unknown).
      Run 66 result (audio thread, 119 s, 70% running): **bank code interpreter 25.6% + memcmp from it 17.7%**,
      then EA mixer guest code (sub_8ad305 12%, sub_89f363 6%, sub_8ad12e 3%, sub_8d3750 3%, ...). Race 0.7-3.4 fps,
      the audio thread ("other") holding the lock 240-1300 ms per frame.
   67. bankcode.cpp: the per-instruction cache check is a masked 12-byte compare (as in NFSUG2_VITA) instead of a
      memcmp call. Result: memcmp gone, runRoutine itself 25.6 -> 45.2%: no gain, the check was not the cost.
      tools/samples.py --pcs NAME lists hot ELF addresses inside a function: spread over fetch/check/dispatch.
   68. Counters: the perf "bank code" fields are filled (runs, ms, instructions, decodes) and every 50,000 runs the
      log names the five routines with the most interpreted instructions. Race: ~1.7 M interpreted instructions/s
      in ~1,250 runs/s, 8 routines cached, decodes 0 after warm-up. One routine dominates: **0x...e8 (bank +0xe8),
      11,088 bytes, 3,203 instructions per run (straight-line), ~385 runs/s = 70% of all interpreted
      instructions**; then 1,445 / 1,346 / 352 / 335 instructions per run. Likely the engine sound synthesis.
      Fix: build-time translation as NFSUG2_VITA does (tools/recompiler/bankcode.py -> <module>_bank.cpp, run-time
      match by relocated content). Carbon's layout (Android port, refs/nfscarbon-android .../scripts/abk_module.py):
      code range header +0x84..+0x88, call relocations table at +0x30 (count, then offsets of e8 operands), each
      operand an index into the library function table 0xA7D6C0, loader 0x898A82; 285 banks.
      Hot routines by bank file: SKIDS/skid_big_mb.abk / skid_sml_mb.abk (11,088 bytes, 576 library calls),
      ENGINE/car_*_eng_mb_ee.abk (5,008) / car_*_exh_mb_ee.abk (4,424), IG_GLOBAL/roadnoise_00_mb.abk (1,516),
      IG_GLOBAL/wind_00_mb.abk (2,348).
   69. **Bank routines translated at build time** (NFSUG2_VITA's method). tools/recompiler/bankcode.py is now UG2's
      (+ Carbon's sub r32,r/m32 and group-1 /5 sub imm); generate.py BANK_LIBRARY_TABLE 0xA7D6C0, BANK_DIR SOUND,
      writes nfsc_bank.cpp in the full run, and `python tools\recompiler\generate.py --binaries "Need for Speed -
      Carbon" --out src\nfsc\generated --bank-only` rewrites only that file (seconds). Result: 116 distinct routines,
      all 389 bank entries, 102,635 instructions, none left to the interpreter; 16 MB of C++ (old UG1 translator kept
      as work/bankcode_ug1_old.py). Runtime: src/nfsc/banknative.h (UG2's, namespace nfsc); bankcode.cpp finds the
      translation by relocating its bytes for the routine's address/bank and comparing the spans on **every run**
      (no loader hook yet, so no generation counter), runs it call to call through dynamic_call, interprets
      otherwise; setting bank_native (default on); logs "runs translated (<file>:<entry>)" once per routine and
      "has no translation" with an FNV hash. The 50,000-run report now ranks by runs and shows native runs.
      Run 69 (work/vita_run69.log, samples69.bin): skid, engine, exhaust, wind entry 0 run translated; race 12-22 fps
      (run 68: 0.6-5). Still ~3,000 interpreted runs/10 s: roadnoise_00_mb.abk never native, wind native in half its
      runs.
   70. Logged where routines are entered when not at their start: roadnoise +0x1f0, wind +0x70c, swtn_car_01 +0x195,
      each exactly the start of the bank's **entry 1**. Carbon's entry ranges overlap (roadnoise: entry 0 0xe4-0x6d0,
      entry 1 0x1f0-0x86c), and findRoutine took the first range containing the address, so entry 1 calls ran as
      entry 0 entered in the middle (always interpreted).
   71. findRoutine prefers the entry that starts at the address (bankcode.cpp). **All bank code native**: 0
      interpreted instructions, ~6,500 runs per 10 s in ~8-33 ms. Race 14-25 fps, dips to 6-9 fps where "preempted"
      reaches 170-260 ms per frame (the audio thread holding the execution lock: EA mixer guest code).
      For the porting guide: bank entry ranges can overlap; match the entry start before range containment.
      **Next:** profile the audio thread again (samples71.bin; `python -I tools/samples.py work/samples71.bin
      build-release-clang/NFSCVita.elf --top 40 --callers`), then the EA mixer outside the execution lock (UG2
      audio_mixer.cpp / audio_defer.cpp), the next big lever. Later: hook the loader 0x898A82 (and the unload) for a
      generation counter as UG2 does (sub_7212e5/sub_7211ab) instead of comparing spans every run; shadow compare
      (Recording is generated already). Sound by ear with all routines native: not checked yet.
      Audio thread profile (samples71, 50k running samples in 102 s): EA mixer 0x8AD305 15.5 %, 0x89F363 9.2 %,
      bank code ~12 % (skid routine 5.3 %, runRoutine 4.1 %, LazyFlags 2.5 %), memcmp of the span check 3.9 %,
      0x8AD12E 3.8 %, 0x89F4F6 3.8 %, 0x8B70B0 3.5 %, 0x8A25B8 2.9 %.
      Audio thread structure (008a7de6): per iteration EA's SND lock [0xbbf600] (89b05a / 89b060), then per
      256-frame chunk: tick 8993fa (under its own lock 899352/899369: object updates through vtable +4 of the list
      [esi+0x54] with dt [esi+0xd0]; the command buffer [esi+0x18] posted by the game, each `call [ebx]` returning
      its size; event lists 89e6e5), buffer 8a745d, render 8a74dd (43 functions, no imports, no indirect calls), submit
      8a74ab; then Sleep. The hot functions are reached only through function pointers stored into module objects
      (code at 0089ecb6, 008adfee, 008a2131, 00540701) and through the bank library table 0xA7D6C0. Tools:
      work/nfsc_callgraph.py (static call graph below a function, recursive descent with analysis2.json bounds),
      work/nfsc_callers.py (caller chains up to pointer-only entries).
   72. Setting audio_max_rate (dsound GetCaps dwMaxSecondarySampleRate; default 48000): Carbon mixes at the reported
      maximum. 24000: output 24000 Hz, audio thread running samples 50.3k -> 33.9k (mixer functions halve; bank code
      is paced by time, unchanged at ~6,500 runs/10 s), race 23-30 fps, "preempted" 21-40 ms/frame (run 71: 30-85).
      Sound at 24 kHz not judged by ear yet; default stays 48000 until it is. (0x8A69AA's 48000 is a stream-header
      default, not the mix rate.)
   73. NATIVE_OVERRIDES (first ones): EA audio kernels in src/nfsc/audio_kernels.cpp: mix 0x8AD305 (dst += src x g),
      scale 0x8AD12E (dst = src x g), both NEON float (= their SSE path); filter 0x89F363 (y = in - x a - b buf[i+1]
      to out1, (c buf[i] + buf[i+1]) d to/onto out2, last y returned in st0), double like the x87 code. Setting
      audio_kernel_check=N compares the first N calls of each with the translated body and logs differences.
      (Build slip: new src/nfsc/*.cpp files must be listed in cmake/sources.cmake NFSU_GAME_PORT_SOURCES.)
      Run 73 (48 kHz, audio_kernel_check=200): all 200 checks identical; sound fine by ear (user). Audio thread
      samples: mix 7,800 -> 2,259, scale 1,927 -> 817, filter 4,605 -> 3,762 (a serial recurrence: little to gain);
      running 493/s -> 454/s (-8 %). Race 19-25 fps with dips to 8-12 where "preempted" is 100-210 ms/frame.
      The user saw a "crash" while driving: my script closes the app after 120 s, which looks the same (back to
      LiveArea; every close leaves a psp2core ... .tmp in ux0:data). The user's own later session (73b) ended without
      an error or a crash dump; its last ~10 s were never synced to the card.
   74. The watchdog syncs the log every 2 s (was 10), and error/fatal lines are synced at once (log.cpp).
      audio_kernel_check / audio_max_rate added to the known settings. Deployed with cfg boot_race + timing_log.
      Run 74 (user drove freely): C2-12828-1 with a core dump. work/vita_core.py / work/vita_threads.py read
      psp2dmp files (gzip ELF core; THREAD_INFO 0xC8-byte entries, THREAD_REG_INFO r0-r15 + cpsr, MODULE_INFO has the
      eboot segment base: bias = base of module_start - ELF _start, here 0x2c000; disassemble with
      .deps/vitasdk/bin/arm-vita-eabi-objdump). Main thread pc in nfsc::sub_560580 +0x1e6: `ldr [guest base +
      0xb8d52b05 + 0xc]`, i.e. guest 0x560617 `cmp [esi + 0xc], eax` walking the texture-pack pending list.
      Texture packs: container chunk 0xB3300000 (0xB3310000 header, 0xB3320000 data); handlers registered by
      0x4735D0 (load 0x560580, unload 0x560A90). Data chunks (nested: 0x5605BB, top-level: 0x55CAA0) are linked at
      chunk + 0x10 into the circular list 0xA94210 (+0 next, +4 prev, +0xC pack hash) until a header with that hash
      ([header + 0x60]) resolves them (0x560617, one per call; 0x55CA70 finds by hash). The unloader never unlinks
      pending data (0x560AD4 just returns 1 for a top-level data chunk), so unloaded packs leave dangling nodes;
      on PC freed pool memory is not reused at once, so the walk reads intact old nodes; our heap reuses it.
      Before the crash the game had reset its device (all 30 effects destroyed and recreated, threads suspended):
      a load transition.
   75-76. src/nfsc/texturepacks.cpp (replaceMethod on both handlers, which are only reached through the handler
      table): the unloader first unlinks pending nodes inside the chunk being unloaded (containers and top-level
      data); the loader first drops nodes whose chunk id (node - 0x10) is not 0xB3320000 and rebuilds the list from
      both ends (safety net, logged as an error). Run 75 (containers only): 6 safety-net repairs in a few minutes,
      the first node 0x0a5fc510. Run 76 (+ top-level data): "unloading pack data chunk 0x0a5fc500-... unlinked 1"
      (the same node), 6 unlinks in 90 s, no repairs.
      For the porting guide: game code that tolerates use-after-free on PC (pool memory stays intact after a free)
      breaks with a heap that reuses memory; a list walk into garbage is the symptom.
      Run 76 (user drove ~10 min): no crash, no safety-net repairs, 19 unlinks; but 16 freezes of 8-9 s ("no frame,
      execution lock held", the audio thread holding it at the sample), the world filling in afterwards.
   77. Audio duty limit (winmm pacedSleep/pacedWoke, kernel32 SleepEx): the paced audio thread sleeps at least
      audio_duty % (default 100) of the time it worked since its last Sleep; clock step per call 20 ms
      (audio_paced_step). The freezes stayed: not the mixer.
   78. stream_track_kb 20000 -> 50000 (cfg): **no long freezes**, the city streams in (user photo: Fortuna Heights,
      buildings, road). The 8-9 s freezes were the game waiting for track sections the 20 MB pool had not
      prefetched. Default is now 50000 (main.cpp); stream_* / audio_pool_kb registered as known settings.
      User: "audio still messed up a bit": the duty limit stretches ~4 s of sleeps per 10 s in the city, i.e.
      the audio thread wants more than half the lock there and the limit skips audio.
   79-80. audio_max_rate=24000 did not bring it under budget in the city (7-9 fps, game blocked ~60 ms/frame).
      Lock-holder slots now carry the thread id (thread.cpp): the "timer callbacks" bucket is guest thread #1 =
      the game's main thread itself (a host thread raised to time-critical; no timeSetEvent timers exist, now
      logged), ~60-68 ms/frame of its own work; the audio thread #9 holds the lock ~50-53 ms/frame. City frame
      ~128 ms = ~68 ms game + ~58 ms waiting for audio. **Next:** EA mixer outside the execution lock (UG2
      audio_mixer.cpp design; Carbon's render chunk 8a74dd has no imports and no indirect calls, the tick 8993fa
      runs object updates and the game's command queue through function pointers); then the game thread's own
      68 ms (profile with sampler=on).
      User on run 80 (24 kHz + duty limit): sound "way better", stutters only when the game stutters; one short
      freeze (no stall over 8 s in the log; section reads of 8.6 MB took 1.3-2 s, 4-12 MB/s from the card).
   81. audio_duty=0 at 24 kHz: the user judged the sound worse than run 80. Defaults now: audio_max_rate 24000,
      audio_duty 100, stream_track_kb 50000.
   82-83. **EA audio thread without the execution lock** (setting audio_unlocked, default on).
      Why not UG2's design: NFSUG2_VITA (audio_mixer.cpp) runs only UG2's render loop 0x725C8E unlocked, auditing
      every voice's module chain against a table of known render functions and retaking the lock for anything else.
      Carbon's audio profile (run 73, classified by static call graph, work/nfsc_callgraph.py): render 0x8A74DD
      ~15 %, bank code ~16 %, tick sound objects reached through function pointers ~40 %, runtime ~20 %, so a
      render-only unlock would leave most of the cost under the lock.
      Instead the whole thread runs unlocked, as it does on PC in parallel with the game:
      - its synchronisation is EA's: 0x8D8640 (the tick lock 0x899352 and the thread library's mutexes) calls the
        EnterCriticalSection / WaitForSingleObject imports; the game's allocator bMalloc 0x476B20 takes a critical
        section (0x88C858). (0x89B05A / 0x89B060 around each loop iteration only record rdtsc, they are no lock.)
      - the generator drops no lock prefix any more: the 23 lock-prefixed instructions (all in EA's thread library
        0x8DAE30-0x8DBF00: lock xadd / lock cmpxchg) and every xchg with memory run inside x86::AtomicSection, one
        global host spinlock (include/x86.h). Full regeneration.
      - WinApplication::setUnlockedThread / setGuestText: the unlocked thread's dynamic_call to anything outside
        .text 0x401000-0x9C1000 (imports, COM / Direct3D methods, foreign code = bank routines) runs under the
        execution lock (lockedCall); recompiled code calls nothing else of the runtime directly (checked: only
        dynamic_call, allowPreemption and pure rc:: / x86:: helpers).
      - src/nfsc/audio_thread.cpp: replaceMethod on the thread entry 0x008A800C (EA's trampoline 0x8DAF40 calls it
        with `call edi`), which drops the lock, empties the thread's teb::HostLock slot and runs the loop.
      - the duty limit (winmm pacedSleep) does not apply to the unlocked thread.
      Known gaps: bank routines (~16 %) still run under the lock (their caches in bankcode.cpp assume it);
      SuspendThread of the audio thread (the game suspends its threads around a device reset) takes effect only at
      the thread's next runtime call; a method-table grow while the audio thread looks up a method would race
      (only foreign-code registration grows it after start).
      Run 83 (2026-11-18): "audio: the EA audio thread (0x008a800c) runs without the execution lock" logged, no
      crash, sound "the same or a little better" (user). But no faster (city 6-9.5 fps vs run 80's 6.7-12.7): the
      thread now took the lock ~5,000 times a second for its runtime calls, and each grab preempted the game
      (preempt ~4,500/s, relock 36-60 ms per frame).
   84-85. Counted the unlocked thread's locked calls by target (perf line "unlocked thread's locked calls", target
      names logged once: "locked call target 0x... = name"). Run 85: LeaveCriticalSection / EnterCriticalSection
      ~1,300/s each, floor, timeGetTime, QueryPerformanceCounter, GetTickCount, memmove, Interlocked*, Sleep;
      bank code (0x0d......, foreign) ~1,200/s holding it ~20 ms per frame; IDirectSoundBuffer::GetCurrentPosition
      200/s, Lock/Unlock ~100/s.
   86. **Lock-free runtime calls for the unlocked thread** (WinApplication::lockedCall, list lockFreeName in
      src/lib/winapp.cpp; setting audio_lock_free, default on): critical sections (host mutexes; EnterCriticalSection
      and SleepEx release the execution lock only when the caller holds it: WinApplication::holdsContext), the
      Interlocked* imports, clock reads, Sleep, floor/ceil/memmove/memcpy run without taking the lock. The
      Interlocked* imports now run in x86::AtomicSection like the generated lock-prefixed instructions
      (InterlockedCompareExchange / ExchangeAdd were plain read-modify-writes, racy once a thread runs unlocked).
      Run 86: lock grabs ~1,700/s (from ~5,000), relock 21-27 ms per frame (from 36-60), city 10-12.5 fps (run 83:
      7-9). Left under the lock: bank code ~1,200/s (~12-17 ms per frame), GetCurrentPosition, buffer Lock/Unlock.
      **Next:** bank code unlocked (thread-safe caches in bankcode.cpp; it is ~16 % of the audio thread), then
      GetCurrentPosition / Lock / Unlock of IDirectSoundBuffer if their state allows; then the game thread's own
      ~68 ms per frame (sampler=on profile).
   87-92. **Graphics: the grey "tyre tread" block and particles** (2026-11-18; the user: sound good, asked for
      graphics before bank code). Screenshots (screenshot_every, now also screenshot_from / screenshot_count) showed
      a tread-textured block fixed mid-screen and the moon as a 2x2 atlas of phases.
      - New debug setting debug_skip_cycle=a,b,... (+ debug_skip_from): every 150 frames skips the next group of
        draws (an effect name, "fixed" = draws without a family program into a texture target, "fixedbb" = to the
        back buffer), timed so screenshot_every=150 shows each group missing. Config values may now be 255 chars
        (MaxValue was 64: run 89's list was dropped silently).
      - Run 90: skipping IDI_SKY_FX removes the moon; skipping "fixed" removes the block.
      - The block was IDI_CARNORMALMAP_FX (the tyres) through the fixed-function stand-in: model-space positions
        land as clip coordinates. Now in the car family (same inputs as IDI_CAR_FX, normal map unused). The car
        family also read the diffuse map from stage 1 always; IDI_CAR_FX technique 2 (the one used) has
        DIFFUSEMAP_SAMPLER on s0 (stage 1 holds the environment map): the stage now comes from the pass's sampler
        table (FxEffect::m_diffuseStage -> EffectDraw::pass).
      - IDI_PARTICLES_FX gets its own programs (shaders/cparticle_v.cg / cparticle_f.cg, setting carbon_particles):
        vs_1_1 billboards (centre + corner offsets aTex1.xy along cmWorldView's right/up, rotated about the view
        axis by aTex1.z; particles keep the corner within 0.65 NDC of the centre, colour x2, ambient_colour;
        flares: no limit, colour x1). Per-light shading and the flares' soft depth fade are left out;
        streak_flares (previous-frame matrix) still use the stand-in.
      Run 92: block gone, tyres on the car, tyre smoke renders, street lights glow; fps unchanged (11-12 without
      timing_log). The moon looks like one moon in run 92's shot (not checked closely).
      **Next (graphics):** IDI_SKY_FX has its own vs_3_0/ps_3_0 (procedural clouds scrolled by cfTimeTicker,
      MISCMAP1) and still draws with cworld; the user reports the sky moving too fast when driving. Then
      streak_flares, IDI_WATERSHADER_FX, screen effects (IDI_SCREENEFFECT_FX downscale/blur still run through the
      stand-in for nothing: skip them for speed).
   PC reference capture (2026-11-18): apitrace 14.0 win32 (.deps/apitrace, unpacked with py7zr; RenderDoc has no
      D3D9) traced NFSC.exe on this PC through the menus into the career prologue race (night canyon, opponent
      car): work/pctrace/nfsc.trace (moved 2026-12-12 to the NAS backup, PC-Archive-2026-12-12), 6.3 GB, 35,440 frames (race ~34,000-35,300). Tools: `apitrace dump --grep=` /
      `--calls=a-b` (a scan of the whole trace takes ~10 min); work/pctrace/frame34801.txt is one race frame;
      work/pctrace/shadermap.txt maps the trace's shader handles to work/fx/<effect>_t<T>p<P> by bytecode (all 194
      matched). Frame 34801: 484 draws; reflection pass, then the scene with sky t0 (vs_3_0/ps_3_0, the procedural
      one), world t3/t1, worldnormalmap t3, worldreflect t6/t2, car t3/t1, carnormalmap t1, worldprelit t0,
      particles t2/t4/t6, then screeneffect downscale/blur (t1, t2, t5) and visualtreatment t0 to the back buffer.
      Sky PS constants there: c0 fog colour (0.216 0.31 0.341 1), c1 (2 0.6 1 0.4), c2 eye, c3.x time 0.215.
   93. **Sky, technique 0** (the one the PC uses per the capture): shaders/csky_v.cg / csky_f.cg translate
      sky_t0p0 vs_3_0/ps_3_0 instruction by instruction (height gradient, moon from MISCMAP1 on a billboard around
      the fixed point (-50000, 60000, 30000) with glow, clouds from DIFFUSEMAP at uv*2.77 scrolled by
      cfTimeTicker*(-0.14,-0.28), horizon haze, fog to cvFogColour, * cvVertexPowerBrightness.y/2, alpha 1).
      FxEffect::m_skyProcedural -> EffectKindCarbonSky (clouds stage 0 wrap, moon stage 1 clamp); technique 1 stays
      in the world family; setting carbon_sky. Run 93: cloudy night sky in every shot, no stray textures; the moon
      was not in view (not checked yet).
   94-95. **Car paint** (user photo: blue/black swirl over the Viper). The car family read IDI_CAR_FX technique 2's
      DIFFUSEMAP from stage 0 since run 92, but the car's skin was garbage: D3DXLoadSurfaceFromSurface was a stub.
      Carbon paints the vinyl skin on the CPU into a 1024x1024 A8R8G8B8 texture and copies it so into the car's DXT1
      skin (Mac port notes: 007d7580 -> 00732ca0). Now implemented (d3dx9_30.cpp): whole surfaces of texture levels,
      decode (A8R8G8B8, X8R8G8B8, A8, L8, DXT1/3/5) -> nearest scale -> colour key -> encode (A8R8G8B8, X8R8G8B8,
      DXT1 with 3-colour blocks where texels are transparent). Run 95: "1024x1024 0x15 -> 1024x1024 DXT1 (58968
      blocks with transparent texels)", the blue Viper with white stripes as on PC. Also ccar now follows technique
      2's decal colour: texture * lerp(oD1.w, lit colour, cvVinylScales.x) (oD1.w = luminance of the harmonic light
      * (s * cvFlakes.w + cvFlakes.z); slot CarbonTextureOffset holds cvFlakes for the car family).
   96. **Effect emulation cost** (run 94 profile, game thread: applyPass 5.9 %, shareParam 2.5 %, floatsOf 2.1 %,
      memcmp 2.8 %, and ~11 % in a libc stub (named sceNetSocketClose by the symbolizer) called from them).
      Shared parameters now live in one SharedSlot per (pool, name) that every effect of the pool reads and writes
      (FxParam::v() / tex()); shareParam copied each set into ~28 effects. floatsOf caches literal names
      (literalIndex), namedParam and the pass sampler table cache parameter indices.
      Run 96 vs 94 (both timing_log + sampler): **10-16 fps vs 7-9**, frame 63-100 ms vs 111-150; game thread holds
      the lock 45 ms per frame (was 67-75), audio thread 18, relock 21. Remaining top: yieldContext 7.2 % (spins
      while handing the lock over), the libc stub 6 %, applyPass 3.6 %, setMatrices + D3DXMatrixMultiply 4.6 %.
      **Next (performance):** yieldContext spin; CommitChanges re-applying only parameter-dependent states (as
      D3DX does); audio bank code without the lock (18 ms + hand-overs).
   97-100. **Graphics preset** (clue from the Android and NFSUG2_VITA ports, docs/REFERENCE-CLUES.md). Lowering
      the g_* values in registry.txt did nothing: Carbon's detection 0071d0a0 runs at every start (00729d56) and
      applies a Level-of-Detail preset over them, chosen from the adapter's device id (High list 0x9e8078, Medium
      list 0x9e8000, else Low), then writes them back (RegSetValueExA from 00711bd0; now logged, "RegSetValueExA:
      g_... = N"). We reported a Radeon 9700 (Medium list). New setting gfx_detail (d3d9.cpp GetAdapterIdentifier):
      low (default, Radeon 9200 id 0x5961), medium (0x4E44), high (0x7100). Low = road reflections 0, rain 0, world
      LOD 0, car environment map 1, shader detail 1, particles and visual treatment on.
      Run 100 (timing_log + sampler, as 96): **12-19 fps vs 10-16**, triangles 16-26k vs 28-38k, GPU 22-26 ms vs
      28-31; looks fine in the screenshots (car, stripes, lights, smoke).
   101-125 (2026-11-18 night). **Unattended test runs**:
      - auto_input (src/lib/controls.cpp): a timed script of pad inputs added to the real pad, e.g.
        "30-90:circle:tap;95-400:triangle;100-400:sleft:weave" (segments FROM-TO:inputs[:hold|tap|weave]; sticks
        sleft/sright/sup/sdown, rleft/rright/rup/rdown). In Carbon's layout for our pad: **Triangle = throttle**
        (run 125: 38-84 mph), Circle taps close the career SMS, R = pause (run 103), Cross / Square / sticks do not
        drive. work/sheet.py makes a contact sheet of the screenshots (no PIL).
      - **Freeze ~20 s after start in file I/O** (runs 106-123, any cfg, survived a Vita restart): the Vita went into
        its idle/power-save state once nobody pressed buttons (auto_input is inside the app, the system does not see
        it). Fixed: the stall watchdog calls sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT) every 2 s (run 124+).
        Big reads are now named in the log before they start ("file X: reading N bytes at OFFSET").
      - vitacompanion's port 1338 takes "reboot" (FTP back after ~15-20 s); the log's first line now says how long
        the Vita has been up.
      - IDirectSoundBuffer GetCurrentPosition / Lock / Unlock run without the execution lock for the unlocked audio
        thread (AudioBuffer takes the device mutex; the Mac port does the same); not measured yet.
   126-131. **Missing cars**: not memory (new check: the watchdog logs nonzero words in guest page 0, where
      bMalloc's out-of-memory path writes; none in run 126). The direct boot's SkipFE setup 0075e446 sets the
      traffic density (attribute 0xc64bc341, 0..100) from [0xa9e640] * 100 unless [0xa9e644] is set; both are
      zero-initialised, so boot_race had **no traffic**. New setting boot_traffic (0..1, default 0.3) writes
      [0xa9e640]. Run 131 (boot_traffic=1.0): a rival crew car (green) drives up, "RIVAL CREW CHALLENGE!". Ordinary
      traffic not confirmed from the night screenshots yet (the user will see it). The normal start through the
      menus needs Start (title), then Circle = accept; "Start Career" asks for a new alias (default No) - loading the
      existing save "aname" needs a d-pad move to LOAD first (not scripted yet).
   132-133 (2026-11-18 morning). The Vita answered again; the first launch left no log ("game did not start"),
      a "reboot" on port 1338 fixed it. Run 132 = driving baseline of build 129 (work/nfscvita132.cfg: boot_race,
      timing_log, sampler, auto_input driving, default boot_traffic 0.3): 24-29 fps before driving, **7-18 fps
      (mean ~12) while driving**, preempt 1300-2600/s, game thread preempted 25-110 ms per frame; profile:
      libc stub ("sceNetSocketClose") 6.9 %, yieldContext 5.8 %, applyPass 3.9 %, guest 0071b630 3.0 %.
      Run 133: yieldContext's hand-over spin now has its own YieldSpinUs = 100 (was PreemptSpinUs = 500; the
      acquire spin stays 500): **30 fps before driving, 12-25 fps (mean ~17) while driving**, yieldContext 3.9 %,
      audio thread's lock wait 2.9 ms vs 5.7, timer callbacks' lock grabs 1295/s vs 1873/s. Sound not judged yet
      (the user should listen for crackle).
   134-137. **No traffic, again** (user, build 133: only the opponents). New setting debug_watch (winapp.cpp
      watchdog: guest pointer chains like "a98284>bc9c,a61290:b", logged every 10 s when they change). Run 135: the
      race status [0xa98284] exists but its race parameters [+0x6a1c] stay null in a SkipFE boot and the race's
      density [+0xbc9c] stays 0. The spawner's density 00422cc0 has its own SkipFE branch: clamp([0xa9e640] * 0.01,
      0, 1) (0x9c2938 = 0.01; normal races: type 1 -> [+0xbc9c] * 0.01, free roam -> 1.0; * 0.75 when [0xa83e9c]).
      So [0xa9e640] is on a 0..100 scale and runs 126-133 gave density 0.003. main.cpp now writes boot_traffic * 100.
      Run 136 (auto_input): 20-24 fps before driving (was 30) and 6-12 while driving (was 12-25) at the same draw
      counts: more simulation, so traffic most likely spawns; the two screenshots show the car stuck at a wall.
      The boot "race" is free roam (minimap, heat meter), not a race. Run 137: same build without auto_input for
      the user to look. Also: the driving fps comparison of 132/133 had no traffic; with traffic the baseline is lower.
   138-141. User: still no traffic with the *100 fix. Watches: [0xa9e640] = 30.0; the other early-outs of 00422cc0
      are clear ([0xa83a4c] 0, [0xb4d964] 0); [0xa9e874] (object made at 0044ae56, vtable 0x9c3b30) has vfunc +0x18
      = 0042d840, which returns true only with entries in its lists +0x14 / +0xf4 or [+0x64] != 0: all empty. So the
      density getter should give 0.3. Its only caller is the spawner 00445080 (a vtable callback via 00448b20):
      density -> 0042ce70(&x) must succeed -> accumulators [this+0x130/0x134] -> 00444d90 / 0042c950 spawn. Not
      traced further yet. Run 141: normal start through the menus (no boot_race). **User: traffic is there** (a
      little, not always; they had missed it before). So the *100 fix is right and traffic spawns; boot_traffic
      0.3 = 30 % of free roam's density. Traffic costs frame rate (run 136 vs 133: 20-24 vs 30 fps standing,
      6-12 vs 12-25 driving): performance baselines from now on are with traffic. debug_watch stays for such checks.
   142-150. **Speed work with traffic; a repeatable benchmark.**
      - The profile's "sceNetSocketClose" is not ours: samples.py prints addresses minus the load bias, so its
        0xdff9..-0xdffb.. are really 0xe0009800.. = SceLibKernel (new: the sampler logs every module's segments at
        start). About 2/3 of it is the body of sceClibMemcpy (stub -> 0xe00097d1), the rest the kernel mutex calls.
      - Clue from NFSUG2_VITA (include/platform/smallcopy.h, src/platform/memfuncs.cpp): sceClibMemcpy costs ~190 ns
        before copying. Ported: NEON copies/fills up to 1 KB, memcpy/memmove/memset linked with --wrap
        (CMakeLists.txt). The system share fell only 6.1 % -> 5.6 %: the rest is big copies.
      - Copy profile (cmake -DNFSU_COPY_PROFILE=ON + sampler_copies=on; turn it off again, it costs ~8 %): the top
        copier by far is d3d9::Buffer::Unlock's locked-range copy into GPU storage, ~52 KB per call, ~100/s
        (509 MB in 100 s), i.e. the dynamic vertex data the game writes; then floatsOf / applyPass /
        carbonBlockStore (1.4 M, 1 M, 0.6 M small copies, now NEON). UG2 has the same Unlock (plus a frame-memory
        path for small DISCARD locks of busy buffers, which would save our whole-buffer copies: 930 x 22 KB).
      - **ai_drive=on** (clue: the Mac port's auto_drive, Game_ForceAIControl 0065c2c0(1) while [0xa99bbc] == 6):
        the game's AI drives the player's car (run 146: 146 mph in 5th through the city, no input). Called from a
        new per-frame hook (d3d9::bridge::setPresentHook). Benchmark cfg: boot_race=on, ai_drive=on,
        timing_log=on, auto_input=30-90:circle:tap; 170 s run; **tools/perfsum.py LOG** gives the mean fps of
        the drive. Repeatable: runs 148 / 150 = 11.7 / 11.7 fps (mean frame 85.6 ms).
      - YieldSpinUs 30 instead of 100: 11.3 fps (run 149), no gain; stays 100.
   151-156. **Effect path and hot x87 leaves.** (The route still varies a little between runs, e.g. run 152's AI hit
      a wall: compare two runs, or the sampler shares.)
      - Clues: NFSUG2_VITA has no effect framework (fixed-function), but its src/ug2/native.cpp replaces _ftol2 and
        its hot-function conversions keep the guest frame; the Mac/Android ports have nothing on these addresses.
      - D3DXMatrixMultiply: NEON (the scalar VFP code was full of core<->VFP moves), straight from/to guest memory.
        2.6 % -> 0.8 % of the game thread.
      - setMatrices: float4x4 parameters copy 64 bytes instead of 16 putFloat calls. 2.2 % -> 0.7 %.
      - CommitChanges (called per draw) no longer re-applies the pass's constant render/stage/sampler states, as
        D3DX: only the sampler textures and the family constants (setting fx_commit_light=off restores the old
        path). applyPass + applyState 5.0 % -> 2.4 %. applyFamily: the effect-name compares and the carbon_sky
        config read are cached. param(): name handles cached by guest address.
      - Benchmark: runs 154 / 155 = 12.7 / 12.3 fps (was 11.7 / 11.7). Screens look the same (run 152 shot).
      - Native overrides (src/nfsc/native_math.cpp, generate.py NATIVE_OVERRIDES; needs -Regenerate): _ftol2
        0087eac0 (1.4 %), frustum box test 0071b630 (1.9 %), box transform 0070f0b0 (0.7 %), square overlap
        0046fcc0 (0.7 %). Written to be bit-identical to the translated x87 (double, float rounding at each
        fstp dword); setting native_check=N compares the first N calls of each and logs "native ... differs".
      - Career crash (user, 2026-11-18; work/vita_career_crash1.log): after the intro race and the car choice,
        "guest memory exhausted": the city's permanent section (74368384 bytes, streaml5ra.bun) is released and
        requested again, and 79 MB are free but the largest range is 72324 KB (300 KB short) -- the run 43 problem
        again: smaller blocks landed in the vacated range (0x035ae000; the top of the arena holds the stream pool
        and the audio pool). Stopgap: cfg stream_track_kb=46000 -- confirmed by the user (2026-11-18 afternoon):
        the career now loads past the car choice into the next race. Fix for the career work: keep a range for this
        section (park the released block for the next request of that size, or keep small blocks out of it).
   157-165. **Native overrides checked; a stack bug in them; descriptor limit; LiveArea art.** (2026-11-18)
      - Run 157 (build 156, native_check=200): _ftol2 identical, 12.4 fps. The check budget was shared and _ftol2
        used it up: each override now has its own (run 158: overlap / frustum differ only in edx, which every
        caller overwrites or drops: work/edx_after.py over all call sites, REGS=ecx,... for other registers).
      - Runs 158-161 crashed ~70 s into the drive, four times the same dump: stream library 0x8d14a0 (EA, 8 slots,
        called by the game's stream manager 0x773829 with slot 2) passed edi = 0x0eda1d60 (a heap pointer) to
        0x8d250f, which indexed its slot table with it. The guest stack below esp still held the callee's saved
        edi = 2 next to 0x0eda1d60: a callee returned with esp 4 bytes off. Cause: address-taken guest functions
        write cpu.esp on return (callers through dynamic_call take esp from it), the native overrides did not.
        Fix: native_math.cpp popReturn (esp += 4, frustum test 0x71b630 += 16 for ret 0xc) and the same step in
        audio_kernels.cpp; native_check compares esp for _ftol2. native_math=off runs the translated bodies
        (run 162: clean). Runs 163-165: no crash; benchmark 12.8 / 12.9 fps (baseline 12.5).
        For the porting guide: a native override must leave cpu.esp exactly as the guest ret does.
      - Descriptor limit: the game keeps every bundle, bank and traffic car file open (60+ guest files while
        driving); the Vita process has ~64 descriptors and open() failed with errno 24 (runs 157, 160; engine
        .abk/.gin of traffic cars not loaded). src/lib/file.cpp now parks the least recently used idle read-only
        file (closes its descriptor, opens it again at its position on next use); the watchdog line counts parked
        files (run 162: 66 guest files, 6 parked, no failures).
      - LiveArea: tools/vita/livearea_art.py (from NFSUG2_VITA's, Carbon TPK headers: 0x58-byte header + length-
        prefixed name, 24-byte format entries) makes icon0/startup/bg from NFS07_LOGO (GLOBAL/UniqueBootTextures.bin,
        A8R8G8B8) and SPLASH_SCREEN_WS_3 (FRONTEND/DEMOFRONTB1.BUN) into sce_sys/game/ (ignored, EA art); CMake
        uses it with an a1 gate template (template_gate.xml.in); build.ps1 makes it when missing.
      - Profile run 166 (sampler): yieldContext 7 % (lock handovers), applyPass 2.4 %, 71e660 / 727230 / 79fa60
        ~1.3 % each. The unlocked audio thread took the execution lock ~1,800 times/s for bank routines
        (~30 ms/s), and the game thread lost 50-70 ms per frame to preemption.
      - Bank code without the lock (setting bank_unlocked, default on): WinApplication::setLockFreeMethod lets the
        unlocked thread run runRoutine without the lock; bankcode.cpp guards its cache and counters with its own
        mutex (never held while guest code runs), routines are pinned while running, the resolve handoff is
        thread_local, and interpreted runs take the lock (takeContext). Runs 167 / 168: **16.6 / 16.4 fps**
        (was 12.8); game thread preempted 2-11 ms per frame instead of 50-70; audio levels and bank run rate
        unchanged. Sound not yet checked by ear.
      - Startup gate: logo only, transparent (user's request).
      - Controls: NFSUG2_VITA's layout (user's request). src/nfsc/pad.cpp writes it into Carbon's bindings table
        (0xa98700, rows and format from the Mac port's mods/core/nfsc/pad.h) whenever a port's rows 0/1/4/5/6 are
        the game's own defaults (remembered at the first frame with the device; game defaults: gas button 0 =
        Triangle, nitrous button 6 = L), so Controls-screen remaps are kept. R gas, L brake, left stick steer,
        Cross handbrake, Circle nitrous, Triangle / Square and rear upper corners shift, rear lower left / right look
        back / camera, Select reset, Start pause, d-pad down Speedbreaker, d-pad left crew, d-pad up engage event;
        menus d-pad / stick, Cross accept, Circle back. Rear touch is now four quadrants (buttons 4 5 10 11) as UG2.
        Setting ug2_layout (default on). Run 169: applied (3x during boot: the profile load resets the rows).
        User test: fine, but d-pad left/right steered: the d-pad also posted the Left / Right arrow keys (meant
        for text fields), which Carbon's keyboard columns bind to steering; gamepad.cpp now posts them only while
        a text field is active. Rear-touch shifting removed (user: Triangle / Square are enough; a profile saved
        with it loses exactly those two bindings). Run 170: layout applied.
        auto_input scripts written for the old layout (Triangle throttle) no longer drive.
   171-195 (2026-11-18 evening). **Port review, front-end mapping, save loading fixed.**
      - Work plan from comparing the other ports: Claude Docs "NFSCVita work plan" (performance, movies, career,
        graphics, comfort, release). Run 171 = AI-drive benchmark of build 170: **17.3 fps** (was 16.5).
      - Front end, timed with the new screenshot log line ("gxm: screenshot ... at N s"): the title ("CLICK to
        continue") is ready 57-88 s after start (varies a lot: time-based auto_input scripts are fragile). Start ->
        profile auto-load (one profile) or the ALIAS list (several) -> Cross -> main menu with "Cannot connect to EA
        Nation! OK" -> Cross -> Career (START CAREER / LOAD / SAVE). Start Career with a profile asks "You must
        create a new alias" (default No). work/menurun.sh N "AUTO_INPUT" FROM EVERY COUNT SECONDS does one run
        (cfg, run, log, screenshots, contact sheet); work/shots.sh clear|fetch.
      - **The career save never loads.** At Start the game shows "Unable to load aname." The file is there
        (save/nfs carbon/aname/aname, 286,764 bytes) but the load opens `C:\save\NFS Carbon/Aaname/Aaname`.
        Saving is right: Career -> SAVE wrote aname/aname (run 189). New CreateFileA failure line (path, caller)
        and setting debug_find=TEXT (CRT strncpy/strncat/_mbscpy/_mbscat/sprintf family/wcscpy/vswprintf log when
        their output contains TEXT, with the arguments) show: the profile probe reads each save with the right
        path (strncpy from the static 0xbbc3d4, sprintf "%s/%s/%s" at 0x894c26); after the choice, guest code
        builds "A" + name in a fresh heap block (0x03120110; the same object holds the plain name at +0x48), and
        EA's memory-card request constructor 0x89624f (called via 0x896303 / 0x896363 from 0x896f46 / 0x896fa7)
        copies it (strncpy n=0x40) into the request that 0x894bd1 / 0x894c26 turn into the path. Not a CRT shim:
        the "A" is written by translated code. Selecting "aaname" opens "Aaaname" (so: "A" + name, or the first
        letter upper-cased and kept). With a copy at aaname/aaname the profile loads (SAVE appears in Career).
        Also: of several profile folders the second one in readdir order is never listed (aname + zname -> only
        aname; aname + bname + aaname -> aname, aaname). Windows lists "." and ".." first; emulating them (setting
        find_dots, default off) changed neither problem. debug_scan=TEXT (watchdog search of guest memory every
        10 s) works but slows the game. Not found yet: which function writes the "A" (no `mov byte [..], 0x41`
        in the exe, no lone "A" string used there): next, find the constructor of the object at 0x03120110 (it is
        allocated with the game's 0xee fill) or compare with a PC run's file accesses.
        **Cause and fix (runs 194-195, user's hint "A = slot A?").** The game lists profiles with
        "C:\save\NFS Carbon/A*" and names each profile folder and file "A" + alias: "A" is the English string
        0x193548ec (type 0, the save; type 1 is "SHADOW", the backup; memcard class vtable 0x9e8ca8, +0x68 returns
        them). The MemcardEntry builder 0x58e480 strips the prefix only when 0x580940 finds it with a case-sensitive
        compare. Our file layer lower-cased every guest path, so the game's folder "Aname" (alias "name") was stored
        as "aname": on the next start "aname" did not match "A", nothing was stripped, the alias became "aname" and
        the load asked for "Aaname". The skipped profiles are the same thing: "bname" and "zname" do not match "A*".
        Fix: src/lib/file.cpp keeps the game's case for paths under C:\save (the memory card is case-insensitive,
        so lookups still match). Run 195: the save placed at Aname/Aname loads at start ("Load complete."). Saves
        made by older builds sit in lower-case folders: rename "aname" to "Aname" (folder and file) to keep them.
        The user's original save is backed up in work/savebackup/aname (restored on the Vita after run 189's
        test save; the re-saved file is work/savebackup/aname_resaved_run189, put back as Aname/Aname in run 195).
        Front end: Cross on the title works from ~30-35 s after start (user).
   196-215 (2026-11-18 night, user away). **Performance: reflection pass, thread priorities, the SND lock.**
      Benchmark noise on this route is about +-1 fps: compare pairs (work/bench.sh N [cfg lines]).
      - Frame dump of a race frame (run 196): one 256x256 pass (49-87 draws, IDI_WORLD*_FX "lowlod": the car
        environment map), the scene at 640x480 (~500 draws, 200 of them IDI_WORLDNORMALMAP_FX), a 160x120
        downscale (2 draws: skipping screen effects would save nothing) and the HUD (50-100 draws). The game is
        CPU-bound (GPU ~25 ms of a ~57 ms frame), so render-target sizes do not matter; draw counts do.
      - Settings table (00711c60): g_CarEnvironmentMapEnable [0xa65340], g_RoadReflectionEnable a65358,
        g_ParticleSystemEnable a6536c, g_WorldLodLevel a65370, g_CarLodLevel a65378, g_RainEnable a65380,
        g_VisualTreatment a65394, g_ShadowDetail a65398, g_ShaderDetailLevel a63e60. 0072ecc8 checks a65340 every
        frame before the environment map pass. New dev setting debug_poke=ADDR=VAL,... (dwords at every Present).
      - **car_reflections** (default off): writes 0 to a65340 at every Present. 17.1 / 17.2 fps vs 16.3 / 14.4
        (runs 198, 199, 202, 203); the pass is gone in the dump (run 201). Particles off: no clear gain (run 205).
      - Build 197 failed in vita-elf-create (heap corruption 0xc0000374, deterministic, also with -v): the link
        lacked NFSUG2_VITA's -Wl,--defsym=__sce_headroom=0x2000 (8 KB after the code segment for the SCE data;
        our linker script already reads __sce_headroom). Added in cmake/vita-clang.cmake.
      - Lock hand-overs: "preempted" (~9 ms per frame) is yieldContext handing the execution lock to a waiting
        thread of a higher level. New timing_log line "yield: by waiting level": 200-900 yields per 10 s to
        THREAD_PRIORITY_HIGHEST threads, 0.7-2.9 s of every 10 s. debug_no_yield=on (never yield) hangs the boot
        (run 206). SetThreadPriority / CreateThread are now logged: priority 2 = threads at 0094c740 (DirtySock idle),
        009763e0 (network), 0088c86e and two through EA's trampoline 008d6b40; the RWAudioCore Dac thread is 15.
        **thread_normal** (default "94c740,9763e0,88c86e,8d6b40", empty = the game's priorities) keeps those at
        normal priority: 18.0 / 18.1 fps vs 16.8 / 16.9 (runs 211-213), preempted 0; network threads alone: 16.9
        (run 210). Streaming looks normal in run 212's screenshots. Sound not judged by ear yet (user).
        Run 214 (new defaults): **18.3 fps**.
      - Critical sections: new timing_log line "critsec: contended (10 s)" (guest address, waits, total ms, and since
        build 215 the owners: CRITICAL_SECTION RecursionCount / OwningThread are kept as Windows keeps them). One
        section takes it all: 0x00bc9a50, EA's sound (SND) library lock (wrappers 0x8cf74b lock / 0x8cf75d unlock),
        ~400 contended waits per 10 s, 1.2-1.6 s of every 10 s (12-15 % of the game thread), ~3 ms each, while
        the audio thread itself uses ~1 ms of CPU per frame: its holder seems to stall while holding it.
      - User (2026-11-18 night): the texture flicker is gone "since many runs" and the HUD now stays after the pause
        menu: both open items resolved (not tied to one change). New report: the car's lighting from the
        surroundings looks off sometimes; being checked against car_reflections=off.
   216-222 (2026-11-18 late night). **Car lighting, the audio thread, where 30 fps has to come from.**
      - User: car lighting "looks off sometimes", only on tonight's builds; sound good; no texture flicker; HUD
        stays after pause. Runs 216 / 217 (screenshots): with car_reflections off the cars are lit bright and flat
        in dark streets: the environment pass also feeds their light from the surroundings. Since thread_normal it
        costs nothing measurable (on 18.5, off 17.7 fps), so **car_reflections now defaults to on**.
      - Sound lock 0x00bc9a50: owners while the game waits are thread 0x9 "RWAudioCore Dac" (EA's audio thread,
        entry 008a800c, on helper core 3 at Windows priority 15) or already released (0x0). Its profile
        (sampler_thread=audio, run 218): running ~63 % of the time, sleeping 30-35 %; 8ab884 (x87 sample decoder,
        ~630 bytes) 9-10 %, bank routine a7eb6b92 7 %, runRoutine 6.5 %, memcmp 5.9 %, 8ad305 (native) 6 %,
        8abbb2 5 %, 8d3750 4.7 %, filterNative 3 %, LazyFlags::materialize 3 %.
      - The memcmp was bankcode.cpp comparing every native bank routine's bytes on every run (11 KB skid routine,
        ~385 runs/s). Now the first and last 32 bytes of its first / last span per run, the full compare every
        250 ms per routine (and on a quick mismatch). Run 219 had a size check that sent every run to the search
        (2.5 fps, 27,834 log lines): fixed in build 221. Run 221: 18.3 fps; memcmp gone from the audio profile
        (run 222), but the SND lock waits stay ~1.1 s per 10 s: they follow the total mixing time.
      - ffmpeg 9.0.2 essentials (gyan.dev, SHA-256 checked) in .deps/ffmpeg for the H.264 movie path (user OK).
      - Where 30 fps has to come from (18.3 now, about +65 % needed): the game thread holds the lock ~44 ms per
        frame, 65 % of it translated game code with a flat profile (no function above 2 %); generated code is
        already -O2 + ThinLTO. Candidates, biggest first: (1) a small-object scenery cull like NFSUG2_VITA's
        world_min_pixels / world_lod_pixels (their native sub_5d6570); Carbon's per-model render path is 00729320
        (mesh loop, per-mesh frustum test 0071b630 at 00729478, whole-model test 0071ef30 when [0xab0a34], box
        transform 0070f0b0, bounds at model+0x20..0x38): needs the bounds layout, camera position and FOV;
        (2) native versions of the audio DSP loops 8ab884 / 8abbb2 / 8d3750 (shorter SND lock holds, ~5 %);
        (3) PGO; (4) more native hot guest functions (each ~1-2 %).
   223-228 (2026-11-19 night). **Scenery size scale; traffic and audio-rate costs.**
      - Carbon already sizes scenery like NFSUG2_VITA's culling: the scenery renderer 0079fa60 (called from 0079fd96 /
        0079fe32 / 0079fee5) gets an on-screen size from 0079f9c0 (radius / (distance - radius) * info+0x40, the
        view's pixel scale; 0 behind the view) and skips the instance when it is <= 1, draws its low-detail model
        (instance +0x34) below 32. 0079f9c0 is now a native override (generate.py NATIVE_OVERRIDES, regenerated):
        identical to the guest in 300 native_check calls (run 223, 18.6 fps). **scenery_scale** (default 0.5, 1 =
        the game) multiplies the size before the truncation: 0.5 19.9 fps / 603 draws (run 224), 0.35 19.5 (run
        225); no gaps in the screenshots. Run 226 (new default): 19.2.
      - Traffic: boot_traffic=0 22.4 fps vs 19.2 at 0.3 (runs 226 / 227): ~15 % (the game's own Traffic option).
      - audio_max_rate=16000: 21.0 fps but a different stretch of route (523 draws); SND lock waits barely lower
        (run 228). Not taken: the user chose 24 kHz by ear.
      - Not done: PGO (Carbon's main never starts pf::pgo; full instrumentation of the generated code may need tens
        of MB the Vita lacks: try -PgoList with the hot buckets only); the sim runs fixed 1/60 s steps (0x9ebb6c,
        0x9ec0a8, accumulator 0xb4d7ec, up to 8 per frame): shared read-only constants, left alone; movies: Carbon's
        player is a different EA library version from UG2's (header "MVhd" checked at 0x888884, no MV0K/MV0F tags):
        needs its own reverse engineering. The user offers PC runs with logging when that helps.
   229-236 (2026-11-19). **The SND lock: who holds it, and the audio thread's core.** (User chose: audio lock first,
      then native hot functions, then PGO.)
      - timing_log's critsec line now also reports hold times per owner (count, total/max ms, holds >= 2 ms; entry
        time kept in the guest CRITICAL_SECTION's SpinCount +0x14). Section 0x00bc9a50: the EA audio thread (0x9)
        holds it ~3,750 times / 10 s, **3.1-3.5 s of every 10 s**, ~94 holds/s of >= 2 ms (one per 256-frame chunk at
        24 kHz); the game thread ~6,000 holds totalling ~30 ms. The long hold is the per-chunk tick 0x8993fa: its
        lock 0x899352 goes through [obj+0x38] = 0x0089cb10 -> 0x8cf74b (set by 0x89cb1a), around the module updates
        (vtable +4 of the list [esi+0x54]), the event lists and the game's command buffer. The render 0x8a74dd runs
        outside it (0x8a70e2 / 0x8a70ea around the loop are rdtsc counters, not locks). The game's own lock users
        (~20 wrappers 0x8cfa6c..0x8cff07: lock, call an SND API function, unlock) change arbitrary SND state, so
        handing the lock to the game between modules is not provably safe: not done.
      - Guest stack words cannot show where a section was entered (recompiled calls push no return addresses). New
        setting sampler_mark_section=HEX: the sampler mark is the holder's thread id while that section is held;
        tools/samples.py --mark ID counts only those samples. Run 232 (sampler_thread=audio, bc9a50): under the lock
        bank code is about half (bank_a7eb6b92 15 %, runRoutine self 14 % -- mostly the call-out loop: each call of a
        translated bank routine into a game helper 0x8980e0-0x89819f returns to runNative, dynamic_call, re-enter at
        a resume point --, LazyFlags::materialize 6.6 %, other banks ~6 %, resolve 1.7 %, memcmp 1.5 %), the helpers
        0x898xxx ~10 %, 0x537310 4.6 %, 0x8b70b0 4.5 %, 0x8a25b8 3.4 %, 0x536c40 2.3 %.
      - **audio_thread_core** (new, default "audio"): the EA audio thread had the Helper role (core 3, with all other
        guest threads, io, a job phase worker and a GXM command list worker). Moving it to core 2 left its hold times
        unchanged but cut the game thread's relock (re-taking the execution lock after a wait) from ~4 ms to 0.3 ms
        per frame and its SND lock wait from ~5 to ~2.3-3.5 ms: a helper thread holding the execution lock was
        preempted by the priority-15 audio thread on the same core. Pairs (benchmark, core 2 vs core 3): 20.1 / 19.1
        (230 / 229), 21.5 / 19.1 (233 / 234), 19.7 / 18.3 (235 / 236): **about +8 %**. No audio underruns logged;
        sound by ear not yet judged by the user.
      **Next (speed):** (1) bank code call-outs without the round trip: tools/recompiler/bankcode.py could call
      library targets (fixed 0x89xxxx helpers) directly instead of returning to runNative (~10 % of the lock hold);
      (2) native hot guest functions (71e660, 727230, 79fa60, 7e83e0, 5fcdc0, 699420); (3) PGO; (4) check the
      other helper threads for the same inversion (relock is ~0.3 ms now, so little left there).
   237-248 (2026-11-19). **v0.1.0 published; cutscene characters (bodies and faces).**
      - Release v0.1.0 on GitHub (Swisha33/NFSCVita); cpu_clock default 0, stream_track_kb default 46000,
        CI fixes (-Werror warnings in winapp.cpp / msvcr71.cpp). The user's PSVshell holds 500 MHz: every benchmark
        so far ran at 500.
      - New log line: each Carbon effect / technique that draws through the fixed-function stand-in, once
        ("d3dx9: effect X technique N (name) draws through the fixed-function stand-in"). Races: IDI_SCREENEFFECT_FX
        techniques 1/2/5 (blur, downscale), IDI_FE_FX, IDI_WATERSHADER_FX technique 1. Cutscenes added
        IDI_WORLDBONE_FX and IDI_UCAP_FX.
      - The career start (title -> profile -> Career -> START CAREER) is reachable with auto_input
        "40-66:cross:tap": prologue NIS (scene_introcareer07ng), the pursuit, BUSTED, the arrest NIS
        (scene_arrestf06ng). work/menurun.sh 247 "40-66:cross:tap" 4000 90 36 390 captures both.
      - **Bodies** (user: "in cutscenes player models are missing"): IDI_WORLDBONE_FX (vs_1_1/vs_3_0: three blend
        weights, index * 4 into camBlendMatrices c0-c63, dp4 against the blended rows) had no family, so the stand-in
        drew bone-space positions. New family (EffectKindCarbonBone) reuses UG1VITA's worldbone_v / world_f: same
        skinning maths (bone() = the vs's dp4 rows), colour 0.5 so world_f gives the texture (technique 1's ps_1_1 is
        "mov r0, t0"). Run 245: driver's body, jacket, hands and hair right; face missing.
      - **Faces**: IDI_UCAP_FX positions are not in the mesh: x/y/z = sum over 8 float4 sets (texcoord 1-8) of
        dot(cavPcaWeights{X,Y,Z}[k], set k), then skinned like the body (vertex declaration: pos, tex0, weight float3,
        index float3, 8 x float4: exactly MaxVertexElements = 12). New vertex inputs aTex4..aTex8 (UsageTex4..8),
        program cucap_v.cg (compiled on the Vita, tools/shadercomp.ps1 -Only cucap_v), PCA weights stored after the
        bones in the block (BlendMatrices now 352 floats; carbonBlockStore slot sub-offsets). Run 247: shapes and
        animation right, but technique 0's colour is a PCA atlas (five tiles of DIFFUSEMAP, colour weights
        cavPcaWeightsR/G/B in ps_3_0): rainbow faces. Setting ucap_technique (default 2): SetTechnique on the UCAP
        effect selects technique 2 ("main_1_1", ps_1_1: HEIGHTMAP texture rgb), whose pass binds the plain face
        texture. Run 248: faces right (eyes, mouth animation). The protagonist's face stays blurred on purpose (the
        game hides it).
      - Settings: carbon_bones (default on: bodies and faces), ucap_technique.
   253-258 (2026-11-19). **Free-roam crash after the prologue: the city section's range.**
      - Run 253 (user): entering the free roam after the prologue, `guest memory exhausted (requested 74368384
        bytes)`: the city's section 2500 (streaml5ra.bun at 14405632) is requested a second time; 74480 KB free in
        417 ranges, largest 54948 KB. Its first load (career start) read it into one heap block at 0x03996000,
        compacted it and released it; in between, other blocks spread into that range.
      - 0079ebbb: `cmp si, 0x9c4 / mov bl, 1` sends section 2500 to the main heap (bMalloc flags 0x2000) whatever
        pool 7 holds, by design; run 255 with stream_track_kb=74000 confirmed: still a heap block, and the bigger
        pool then left no room for it (fatal at the first load). Other ports: nothing on this (UG2 has no such
        section; the Mac/Android ports have the PC's memory).
      - Run 254: parking the released block in heap.cpp for the next request (released only as a last-resort
        reclaim) failed: the race load needed that memory within seconds (12.5 MB texture cache flushed, then the
        parked block given back). Kept as a patch only.
      - New setting pool_log=N (seconds): free lists of the game's bMalloc pools (table 0xa84c20). Run 256 (boot
        race): audio pool (pool 2, 32 MB) 2.3 MB free -> no savings there; car sub-pool (pool 6, 24 MB) 14-17 MB
        free in a 3-car race (but run 39: 16 MB broke the career car loader).
      - **Fix: soft reservation** (memmap.cpp): the range of the last released block of 48 MB or more stays free
        for a request of at least half its size. Other blocks search outside it first, then after the reclaim (the
        texture cache) outside again, and only then inside it (logged: "soft reservation: first block placed inside
        it", and at the end how much went in). Plus newlib heap 36 -> 30 MB (peak 22976 KB taken): arena 235520 ->
        241664 KB. Run 257 (without the reclaim step): one 1 MB heap chunk went in during the race load, largest
        range 72048 KB (580 KB short). Run 258: nothing inside it in the whole boot race; the texture cache is
        flushed a few times (12.5 MB at the load, then 1-5 MB); frames per 10 s the same as run 257 (236 vs 243).
      - **To check (user)**: the career path prologue -> free roam with this build (cfg: work/nfscvita258play.cfg =
        play cfg + pool_log=30). Expect "soft reservation of 72628 KB ... ends" when the free roam loads.
   259-260 (2026-11-19). **Sliding world textures when the camera view changes: fixed.**
      - User: road and building textures slide when the camera view changes (seen before, gone, back again).
        UG2 Vita lists a similar open item ("wrong texture for a while"), no fix published.
      - New setting debug_texoffset: counts world commits with a nonzero cvTextureOffset. Run 259: 55-75 % of them,
        values like (0.95, -0.027, -0.298, -0.296), changing with the view: IDI_WORLDNORMALMAP_FX, WORLDPRELIT_FX and
        WORLDREFLECT_FX have no cvTextureOffset, FxEffect::floatsOf returned false without writing, and the world
        family's uninitialized offset[4] (stack leftovers of the camera maths) was added to every UV. It came and
        went with the code layout, which is why it looked fixed for a while.
      - Fix: floatsOf zeros its output when the parameter is missing (covers the car family's reused buffer too).
        Run 260: 0 of 2000 commits, apart from a few IDI_WORLD_FX t1 draws whose x offset cycles 0..1 (real
        scrolling textures); camera switched three times, screenshots normal.
      - auto_input knows the rear touch quadrants (rear_ul, rear_ur, rear_ll, rear_lr; rear_lr = camera).
   261-263 (2026-11-19). **Free roam still crashed; guest copies of static buffers become reclaimable.**
      - Run 261 (user, prologue -> free roam with the soft reservation): same fatal error; 80624 KB free (6 MB more
        than run 253), largest range 62080 KB. A 5996 KB block went into the reservation right after the first
        load, and between the loads the texture cache was flushed dozens of times: the arena is full for the whole
        prologue, so placement alone cannot keep 72.6 MB together. pool_log in the career: audio pool 15.4 MB free
        (but 2.3 MB in a city boot race), car sub-pool 6-18 MB free.
      - The game needs ~10 MB more free memory in that stretch. Biggest candidate: the guest copies of vertex /
        index buffers (~25 MB, 2000+ blocks). The GPU draws from its own copy; the guest copy is only what Lock
        hands out. Buffer::evictShadows (d3d9_resources.cpp) frees the guest copy of every static buffer (not
        D3DUSAGE_DYNAMIC) that is unlocked and was last unlocked 2 s or more ago; Lock copies it back from the GPU
        copy. It is the second step of the d3d9 reclaim, after the texture cache. Lock / Unlock / eviction share a
        recursive mutex. Still-locked buffers (Autosculpt, Mac kit change 27) are never touched.
      - Run 262 (boot race): no eviction needed. Run 263 with the test setting debug_evict_buffers=300 (evict every
        300 frames): 3-15 MB freed each time, screenshots normal, frames per 10 s as run 262. Stale pointers kept
        after Unlock would show as broken geometry: none seen.
      - Run 264 (user): **no crash**, prologue -> free roam. 24 MB of buffer copies freed after the first load; the
        reservation held (one 4 MB block inside it) and the section loaded three more times in the same range.
      - Release v0.1.1 (pre-release): this fix, the sliding textures, cutscene characters.
   266-269 (2026-11-19). **ai_drive in the career; GXM out of host memory.**
      - Game_ForceAIControl 0065c2c0: the argument picks the player (0 first, else last of [0xa9ff5c] / count
        [0xa9ff64]); it switches the vehicle's AI control interface on (0060cb50 with 0x4087c0, +0xc(1)) unless +0x8
        says it is on. ai_drive called it once on entering state 6; in the career the state stays 6 through scenes
        and restarts (run 250: one call, during the intro scene, then the BUSTED loop). Now every 30 frames while
        in state 6.
      - Runs 266 / 267 (career start, ai_drive): `sceGxmCreateRenderTarget(256x256) failed: 0x805b0002` (GXM out of
        memory). New log line at that failure: free user -2048 KB, cdram 39936 KB. The gxm_buffers heap had used up
        phycont and put two 8 MB chunks in main memory; GPU heaps never gave chunks back.
      - Fix (gxm_render.cpp): phycont overflow goes to video memory (CDRAM) first, main memory last; the texture
        heap (CDRAM) gets main memory as its last resort; a chunk that becomes empty is freed (not the first).
        Runs 268 / 269: no crash in 7-8 min, 30 fps; the career resumed from the save (scene intro05ng02, the
        prologue was done in run 264), then streaml5ra sections load and unload in turn (the car moves). Not yet
        seen on screen: screenshot_every stopped after two shots in run 269 (a loading screen) and wrote none in
        run 268 -- a screenshot bug to look at.
      - User test with this build (2026-11-19): free roam fine. Their crash before it: the in-game screen resolution set
        to the highest; restarted at default. GitHub issue #1 (v0.1.0, sizzle2100-svg) crashed silently after ~7 min;
        issue #2: no headlights, picture stretched. The stretch is real for everyone: the game makes a 640x480 (4:3)
        device by default ("back buffer 640x480 with depth") and the port stretches it to 960x544. Next: widescreen
        (Mac port core.nfsc stages 1-2 from ThirteenAG: 00712ac0, 0071b780 projection, HUD; UG2 Vita widescreen.cpp),
        then headlights, and what high resolutions do (crash).
   270-272 (2026-11-19). **Widescreen (issue #2): done.** Clue: the macOS port's core.nfsc (ThirteenAG's
      NFSCarbon.WidescreenFix, MIT; same exe, so its addresses apply as they are). The 640x480 back buffer stays
      (no extra pixels); everything is laid out for the 960x544 display and squeezed into it (anamorphic), so the
      Vita's stretch gives the right shape. generate.py WIDESCREEN_PATCHES: projection 0071b780 reads its aspect
      term and three constants from slots 0xc2b440..0xc2b450; the minimap's 120.0 (005d52f9/005d5356) and the menu
      width 640.0 (cursor 00731665, Autosculpt line 007c9214/007c925b) read slots 0xc2b454/0xc2b458; the six HUD
      centre immediates 320.0 and the PiP x / width get the 960x544 values; the game's widescreen HUD layout is
      forced on (SETZ 005dc507/005d52b2, JNZ 005b6bae/005b6b5b). src/nfsc/widescreen.cpp: FE floats 009e8f8c
      (x scale 2/(480*aspect)), 00a604ac / 009c778c (centre 423.5), 009d5f3c, arrest blur 009d0584; native hooks
      on 0071b780 (views 1/4 hor+: aspect 1/1, x 0.7304, half angle 0.4347, y 1.225; mirror view 3 37/40; other
      views the game's values), 005d5280 (left/right HUD groups moved out by 103.5 via FindObject/GetCenter/
      SetCenter) and 00750b30 (mirror/PiP quads narrowed by (4/3)/aspect). Setting widescreen_fov 0/1/2 (the fix's
      view scaling). No off switch: the immediates are compiled in.
      Run 271 (boot race, ai_drive): views 1/3/4 hooked, "widescreen HUD on"; screenshots: car in proportion,
      round minimap and tacho at the screen corners. Run 272 (front end): title, career menu and garage centred
      4:3 with the right shape. Not ported: rain droplets (00722cb0), loading-screen pillarboxes, water reflection
      size, movie placement.
   273-278 (2026-11-19). **Headlights (issue #2): done.** The world family drew every technique with cworld
      (texture * vertex colour). The techniques the game picks at the Vita preset (log: IDI_WORLD_FX and
      IDI_WORLDNORMALMAP_FX t3, the road's IDI_WORLDREFLECT_FX t5; all ps_1_1) add a projected headlight:
      HEADLIGHT_SAMPLER_OLD (stage 1) at the position projected by cmHeadlight1WVP (divided by w) times
      HEADLIGHT_CLIP_SAMPLER (stage 2) at (w * 0.005 + 0.5, 0) times headlight_colour_scale.x (0.5 / 0.4 in run 277).
      New programs cworldhl_v / cworldhl_f (shaders/, compiled on the Vita) for passes with HEADLIGHT_SAMPLER_OLD on
      stage 1; slots CarbonHeadlightWvp (PWorld storage) and CarbonHeadlight (PHeadlightWVP, x = colour scale);
      effectSamplerStage now passes stages 1 and 2 of world draws (run 277 drew the beam black: only stage 0 was
      forwarded). Setting headlights=off draws cworld again; debug_headlight=N logs the values every N commits.
      Tried first (runs 274-276): technique 2's per-pixel light (cavWorldHeadlightPosition/Direction, falloff and
      cone): lit walls, but the road only faintly (grazing N.L) -- not what the preset draws on PC; replaced.
      Run 278: beam on the road ahead of the car, 19-20 fps as before (timing_log on).
      - Seen in runs 254/256/257: at the end of the 1-lap boot race (~130 s) 13-40 s without frames (the
        descriptor limit is reached at the same time). Old? Check before blaming new changes.
   279-287 (2026-11-21). **The long freeze at the end of the boot race: the chunk unloader 006a83a0.**
      PR #3 (texture_zcache_mb, LZ4 store of dropped kept texture levels): 0 hits in every run (one texture
      read-back per race, 19 ms); 18.4 vs 20.5 fps in 280/281. Not merged. The user saw a freeze of 130 s in run
      281 (no zcache) after the bench stopped reading; 282 (off) 28 s, 283 (on) 27-46 s, 284 over 103 s, 285 none:
      both builds, always around frame 2530, main thread holding the execution lock, guest stack only the main
      loop's SEH frame (handler 009a5efd = main loop 006b7930; the "code addresses" are SEH handlers, not returns).
      The stall watchdog now sets sampler mark 1 while stalled (`samples.py --mark 1`): run 286's stalled 23 s are
      93 % in sub_6a83a0's own loop. 006a83a0 (cdecl; start, size) unloads a block's chunks last to first, but
      chunks link only forward: it walks from the start, rings the last 64, unloads them, and walks again up to
      the lowest one: ~n*n/128 header reads, each a cache miss in a section of several MB. Native version
      src/nfsc/chunk_unload.cpp (NATIVE_OVERRIDES): the same calls in the same order; setting
      fast_chunk_unload=off runs the translated body. Run 288 (first version, a std::vector of all chunks):
      std::bad_alloc at the unload (newlib heap 3.4 MB free). Now no heap: checkpoints every stride-th chunk
      (4096 slots, stride doubles when full), then each segment re-read into a fixed buffer and unloaded backwards
      (~2 header reads per chunk). Runs 291-293 (400 s each): no stall, no crash, ~7900 frames (before: ~3500 by
      then); the longest frames are the first load's, as before. Also new: the LiveArea logo layout
      (template_logo.xml.in).
   294-308 (2026-11-21/22). **Quick race with top-tier cars froze at the load (issue #1).** Main thread in the
      race-start callback 006bc100 -> 007e4b30 (car loader 0xb77018), waiting `while [0xb7702c] call 006b68d0`.
      (1) The car pool (stream_subpool_kb, 24000 KB; PC 65000) is too small: run 299 (36 MB) 33.7 MB taken,
      still loading. 46000 KB now; s_reserveMemory 48 -> 38 MB (arena 236 -> 246 MB; user memory free after the
      arena 20 MB at boot, 4 MB at a race load; GPU heaps overflow to CDRAM). A 40 MB pool alone broke the city
      section (run 296: 88.7 MB free, largest 68.5 MB): MemMap::reserveTop keeps the top 72.7 MB free from boot
      (city_reserve=off), ended only by a block that fits it (the 82.8 MB streaming pool ended a plain one: run
      297). Run 305: Lamborghini quick race and free roam load; run 308 (AI race, 400 s): 18.5 fps, no stall.
      (2) Still open: the freeze returns when the teammate's car has finished loading in the quick race menu
      before X (runs 302-307; X earlier: loads). Watches (debug_watch) at the freeze: [0xb7702c] 1 (loader busy)
      since the teammate pick, preview state machine 0xb76860 ([+0x34], 007dba00) back to 0, callback queue
      (0xa99358 count 0xa995dc, deferred 0xa992d8 count 0xa995e4, 16 slots) empty, loader [+0x1c] 6 requested,
      [+0x20] 0 loaded, [+0xc28] -1. Last read: murcielago/geometry.bin 11280 bytes at 1056768. Ruled out: the
      native chunk unloader (fast_chunk_unload=off froze too), pool room (car pool 12 MB free). Leads: the
      resource-file completion 0055fb41 skips the loaded callback when [ebx+3] is set; 007d7440 (preview) queues
      007e6ef0 -> 007e6e00 (waits for 0xb76860 state 0/2, then 007e4bb0 starts the next car load).
      New: file_log=on logs every open and read.
   351-353 (2026-11-23, user away: "frames drop with other cars, crashes and when the city is in sight").
      **Call-tree profile of slow vs fast frames.**
      - Other ports checked (GitHub, 2026-11-23): NFSUG2_VITA 0.8.5 (unload fences, PGO re-recorded; perf ideas:
        d3d fast layer, optimised_particles, audio_mixer_split), UG1VITA 1.0.1 (Underground-only natives: physics,
        GJK, AI, car render; half-precision shaders), Mac port (HD reflections), Android 0.1.13 (core affinity).
      - New: sampler_stack=on (src/platform/sampler.cpp) stores, per sample, the return addresses on the game thread's
        stack (words above sp right after a BL/BLX into this module); sampler_frame_marks=on marks every Present with
        the frame's length. tools/samples_stack.py keeps only verified chains (each return address's BL must call the
        function of the frame below; indirect calls and thunks accepted) and prints inclusive ms per frame for all,
        fast (<= 42 ms) and slow (>= 55 ms) frames.
      - Run 351 baseline 20.7 fps (g_WorldLodLevel 0, g_CarLodLevel 0 already: the Low preset). Run 352 (2 ms
        samples, 3300 frames): mean 47 ms; fast 36 ms, slow 68 ms. Inclusive per frame (fast / slow): frame render
        00699230 18.4 / 28.4 (main view 0072e5b0 13.6 / 22.4, mesh submit 00727230 9.2 / 16.3); simulation (message
        dispatch 005612c0 -> 00760d30 / 00767870) 5.9 / 10.8 (more fixed 1/60 s steps in a long frame, flat inside);
        streaming callbacks (006b68d0 -> track bundle 007a2a80 -> section load 006ad8f0) 0.1 / 8.5: the hitches when
        new city sections arrive. Inside the section load ~half is 0046cec0 (QueryPerformanceCounter -> ticks), called
        per resource.
      - By leaf: translated guest code 61 %, our d3d9/effect layer 23 % (applyPass 3.1, carbonBlockStore 1.9,
        Device::draw 1.7, applyFamily 1.4, lookup 1.4, D3DXMatrixMultiply 1.1, setMatrices 1.0), system libraries
        5.9 % (76 % of it sceClibMemcpy in Buffer::Unlock: vertex-buffer uploads), QueryPerformanceCounter + its
        import thunk 1.6 % (~1000 reads per frame at 678 ns: the wide process clock).
      - debug_buffer_copies=on (run 353): busy dynamic buffers re-created on unlock: all D3DLOCK_DISCARD (0x2000,
        0x2800), 180664 / 192288 / 23056 bytes, locked almost whole, 5-50 MB per 10 s.
      - Fix: pf::ticksUs reads the clock's low word (376 ns) and extends it with the latest high word.
   354-362 (2026-11-23/24). **PGO and the quad-buffer upload: 20.5 -> 23.4 fps.**
      - PGO for the whole program (tools/build.ps1 -PgoGenerate, then -PgoUse; Carbon's main already starts
        pf::pgo). The fully instrumented build (21.8 MB self, ~10 fps) runs out of guest memory at the first race load
        (run 354: 95 MB streaming pool vs 83 MB largest range); profile runs use stream_track_kb=32000. Profiles
        (work/, not in git: derived from the game): 355 free roam AI drive 420 s, 361 boot race with 3 opponents and
        boot_traffic=1.0 450 s, 362 front end (title, garage, memory card list). Instrumented build 57 min, -PgoUse
        build 22 min. Runs 357 / 358 (profile 355 only): 22.5 / 23.0 fps vs 20.2-20.7 (runs 351, 353, 356), min
        15.5 -> 17: about +10 %.
      - Quad buffers: the two 180664-byte dynamic vertex buffers at 0xaaf558 (1024 quads of 4 x 0x2c bytes, made by
        00710ba0, locked DISCARD|NOSYSLOCK each frame by 00710cc0, quads appended at the cursor [0xaaf58c + 4i] by
        00710dd0) were uploaded whole on every unlock. Buffer::setUnlockExtent (d3d9_resources.cpp) lets the game
        side report the bytes written in a DISCARD lock; src/nfsc/main.cpp quadBufferExtent reads the cursor
        (setting quad_upload_extent, default on). A busy buffer re-created for a DISCARD lock now copies only the
        locked range (the rest is undefined in D3D9). Uploads in place 74-98 MB -> 20-23 MB per 10 s (runs 356 / 359);
        the quad buffers now 22-30 KB per unlock. Runs 359 / 360: 23.1 / 23.7 fps (PGO + extent).
      - Note for traffic: boot_traffic 0.3 (benchmark default) is light; career free roam runs at 1.0 (see main.cpp).
      - Merged profile work/pgo_merged1.profdata (355 + 361 + 362): runs 363 23.5, 364 17.0 (one 3.6 s stall, below),
        365 (boot_traffic=1.0, screenshots: flares, tyre smoke, HUD right) 22.7, 366 (traffic 1.0, sampler on the
        audio thread) 23.2 fps. Release builds: -PgoUse work/pgo_merged1.profdata (output build-release-clangpgo;
        tools/vita.ps1 -Self picks a build's .self). Re-record after regenerating the guest code.
      - Open: intermittent stalls from the SND lock 0x00bc9a50 held long by the EA audio thread (thread 9): max hold
        852 ms in run 364, 239-279 ms in runs 334 / 335 / 351 (before today's changes), ~50 ms in most runs. Run 366
        (sampler_thread=audio, sampler_stack, sampler_mark_section=bc9a50): a 131 ms hold = thread 9 in 008cd648 ->
        bank runner 008cd5da, then 10 ms waiting on a mutex (0x109fd, type 0x40) and 111 ms on an LwMutex
        (0x104c1, type 0x100). Bank code ran all native (0 interpreted), so not the interpreter's execution lock.
        Next: name 0x104c1 (log the LwMutex ids at creation) and see who holds it.
   368-374 (2026-11-24). **v0.1.7 published (PGO); a lost play log; the sound-lock holds explained.**
      - The user played two races; the Vita's log was my benchmark run's: tools/vita.ps1 deletes nfscvita.log before
        a test launch (to see that the game started), and run 368 ran after the user's session. vita.ps1 now first
        saves it as work/vita_kept_<time>.log. nfscvita.prev.log does work on normal launches (checked: relaunch
        through port 1338 without the delete); log.cpp copies the file if the rename fails and logs that.
      - sampler_stack now names wait objects every ~30000 waiting samples (LwMutex::nameOf: live LwMutexes by the
        words of their work area). Run 374 (450 s, traffic 1.0, sampler on the audio thread): a 196 ms hold of the SND
        lock = thread 9 in bank code (008cd5da) calling bMalloc 00476b20 -> 00476560 through
        WinApplication::lockedCall (the audio thread runs unlocked, so a call into guest code needs the execution
        lock): 8 ms on mutex 0x109fd, 145 ms on 0x104c1 (type 0x100), then 0x1065b, i.e. waiting for the game thread
        to give up the execution lock, which it does only when it blocks (e.g. on the SND lock itself). Guest
        critical sections are LwMutexes "guest_mutex" (type 0x100000), not this.
        Ideas: let the audio thread's lockedCall get the lock at the game thread's next yield point with priority
        (it is time-critical), or run bMalloc for the audio thread without the execution lock if its pool lock
        makes that safe (check 00476560 for its critical section first).
   375-384 (2026-11-24). **Car environment map over 3 frames, CommitChanges cache, sound-lock waits.**
      - Logging: an unlocked (audio) thread's waits >= 20 ms for the execution lock (lockedCall) or a critical section
        (EnterCriticalSection) are logged; the watchdog line reports the host heap in use (issue #5 died with it
        full). Runs 375/376 (400 s, traffic 1.0): no execution-lock waits, thread 9 waits 20-50 ms for the SND lock
        held by the game thread; no long hold reproduced.
      - GitHub issues #4-#7 (v0.1.4/0.1.5, read only): crashes after "guest memory exhausted" reclaims (a call through
        a null pointer: an allocation failed) and one std::bad_alloc with the host heap full (26 MB). Memory, not speed.
      - fx_commit_cache (default on, d3dx9_fx.cpp): CommitChanges keeps per pass the (stage, texture parameter) list
        and the headlight / car diffuse stage / particle technique flags instead of map and string lookups per draw
        (CommitChanges was 5.9 % of the game thread). Runs 379-384: noise-level (22.3-23.7 with interval 1).
      - envmap_interval (src/nfsc/frame_natives.cpp, native override of 0072e460, regenerated): the car environment
        map's six cube-face views (0xb4ba10 + 0x80 * face, drawn in the loop at 0072ecea with [0xab0b98] = 1) are
        spread over n frames; default 3. Runs 381 (2) 23.6, 382 (3) 24.7, 383 (3) 24.5 vs 384 (1) 23.7 fps;
        screenshots 383/384: the car is lit and reflects as before. 0046cec0 (QueryPerformanceCounter >> [0xa8534c])
        is native too (timer_native).
   385-391 (2026-11-24). **Recompiler passes from NFSUG2_VITA, new PGO profiles: ~26 fps.**
      - generate.py: --float-align all (x87/SSE float loads and stores as plain ARM float accesses; the check build
        reported 0 misaligned sites in races and the front end), --inline-ftol2 (0087eac0 inlined), --pure-natives
        (calls to 0087eac0, 0070f0b0, 0071b630, 0046fcc0, 0079f9c0, 0046cec0 keep guest state in registers),
        --native-writes; now the default codegen in tools/generate.ps1. Run 387: host heap flat at ~23.7 MB over 20 min.
      - Regenerated, profiles re-recorded (work/pgo_falign1.profdata). Runs 388 25.8, 389 26.3 fps vs 382/383 24.6;
        screenshots 391: world, car, HUD as before. x87 depth notes at 004152fe / 00414beb as in older runs.
   392-400 (2026-11-24). **Guard barriers, audio bank calls in place.**
      - Run 392 (stack profile, traffic 1.0): slow frames are streaming (section load 006ad8f0 11 ms of 77; 0055dc20
        walks the model-reference list per solid pack, 3.5 ms); the game thread waits ~3 ms per frame on the SND lock.
      - ~2 % of the game thread sat right after `dmb` barriers: thread-safe guards of function-local
        `static const x = Config::get...()` in per-draw code, and a seq_cst read of s_dumping in Device::draw.
        New pf::LazyBool / pf::LazyInt (config.h, constant-initialized, plain load); s_dumping read relaxed. Runs
        396 / 397 with re-recorded profiles (work/pgo_lazy1.profdata): 26.1 / 25.5 fps (noise-level).
      - Audio bank routines (bankcode.py): calls into the audio library (0x89xxxx) run in place in the Direct
        variant instead of returning to runNative and dynamic_call (the round trip was 18 % of the audio thread's
        time under the SND lock, run 398). Run 399: samples under the lock 39.3 s -> 32.2 s per 170 s run,
        runRoutine 18 % -> 2 %; run 400 (traffic 1.0): the audio thread holds SND ~2.5-2.7 s per 10 s (was
        3.0-3.2), the game's SND wait 2.2 -> 1.5 ms per frame, 25.4 fps; all 116 routines still native, sound
        levels normal. Left under the lock: skid routine bank_a7eb6b92 27 %, mixer 008a25b8 13 %, 005373b0 10 %.
   401-408 (2026-11-24). **GPU heap best fit, what the game thread waits on, faster fragment programs.**
      - Bank routines that only call the library skip their resume switch in the Direct variant (run 401: no
        measurable change). GpuHeap::allocate: best fit through a (size, offset) index instead of a first-fit walk
        over every hole; runs 403 / 404 (traffic 1.0) 25.9 / 26.2 fps, slow frames 159 vs 245 in run 392.
      - The game thread waits ~13 % of the time (run 406, sampler names every 5000 waits; conditions are logged at
        creation): 0x000110a7 (type 0x100, a system object, ~2.7 ms per frame: GXM / display waits), 0x4001016d
        gxm_jobs_done (~1.7 ms), the SND guest_mutex (~1.3 ms). Suspending a waiting thread to read its stack breaks
        its wait (sceKernelWaitCond 0x80028146, run 405): not done.
      - The GPU is busy 24 ms per frame on average (perf lines, run 404), up to 29-30 in the city: near the frame
        time. Fragment programs compiled with fastprecision + fastmath (tools/shadercomp.ps1 -FragmentOptions, new;
        vertex programs and blit_f as shipped): GPU busy 24.1 -> 20.1 ms (run 408), screenshots 407 unchanged.
   409-410 (2026-11-24). **Quad batch uploads.** The quad batch 0074ebc0 (tyre smoke and similar: 96-byte quads,
      cursor at batch +0x10) locks its whole 192000-byte buffer with DISCARD ~15 times a second for a few quads; the
      unlock-extent hook (main.cpp quadBufferExtent, now given the cpu: ebp is the batch at the unlock) uploads only
      the written quads. Run 409 (debug_buffer_copies): busy-buffer copies 28-36 MB -> 2-10 MB per 10 s, in-place
      uploads 20-43 -> 9-15 MB; smoke drawn as before (screenshots). Run 410 (traffic 1.0): 26.2 fps.
      **Next:** water (IDI_WATERSHADER_FX), the screen blur passes; speed (native hot functions, PGO).
   411-414 (2026-11-24). **PGO profile re-recorded** on commit 53a9a4b (work/pgo_final2.profdata, self in
      work/self_final2.self): 27.5 / 24.8 fps default traffic, 25.9 / 26.1 fps traffic 1.0; no errors. Same level as
      runs 404/410 (the profile mostly catches up with the changed functions); use pgo_final2 from now on.
   415-420 (2026-11-24). **Bank library calls not inlined.** Run 415 (stack profile): the 3.8 % "sceNetSocketClose"
      is SceLibKernel (samples.py shows system pcs minus the load bias): sceClibMemcpy/Memset (buffer uploads, guest
      copies) and file syscalls while loading; no single fix. Run 417 (audio thread under SND): the skid routine
      bank_a7eb6b92 was 35 % of the lock time: in Direct runs ThinLTO inlined its ~576 library calls into 300 KB of
      code. bankcode.py now emits them as `NFSC_BANK_CALL` ([[clang::noinline]]): 94 KB, run 418 18.7 % (+ its
      helpers listed apart), audio thread SND hold 2068 -> 1740 ms per 10 s. d3d9_native: the capture checks skip
      their emulated-TLS reads until a capture begins (never in Carbon). Runs 419/420: 26.7 / 26.1 fps (traffic 1.0).
   421-423 (2026-11-24). **Native resampler.** The mixer 0x008a25b8's hot loop was 0x008b70b0 (linear interpolation,
      x87, a voice's +0x24 function pointer, inlined there by PGO's indirect-call promotion). audio_thread.cpp
      replaces its method natively in float (audio_resample_native, default on): mixer 13 % -> 7.9 % + 3.2 % of the
      audio thread's SND-held time; race-time holds ~2650 (417) -> ~2450 (418) -> ~2330 ms per 10 s (421), audio
      levels as before. Runs 422/423: 27.6 / 26.3 fps (traffic 1.0).
   424-428 (2026-11-24). **Streaming placement, input polling, interrupted condition waits.**
      - Run 424 (debug_poke a65358=0, road reflections): same draw count, nothing to gain.
      - -HotCallsite N (build.ps1, PGO's hot call-site inline limit for the generated code): 750 left the big
        functions about as large (727230 44 -> 41 KB): kept as an option, default off.
      - MemMap::place searched with the soft reservation masked (its free bits rewritten and restored per placement:
        ~0.44 ms per streaming frame, run 415); now it searches past the range: 0.02 ms (run 428).
      - gamepad pump(): the pad and rear panel are read at most every 2 ms (the game polls several times per frame):
        sceTouchPeek + sceCtrlPeekBufferPositive 0.53 % -> 0.14 % of the game thread.
      - CondVar waits the sampler interrupts (THREAD_SUSPENDED) could return without the mutex: the next wait failed
        with MUTEX_NOT_OWNED (fatal in sampler runs 405 and 425). The mutex is now taken again when not owned.
      - Runs 426/427: 26.3 (traffic 1.0) / 27.2 fps.
   429-433 (2026-11-24). D3DXVec3Transform / Vec4Transform / Vec3TransformNormal in NEON on guest memory (0.7 % ->
      0.21 % of the game thread); BeginPass walks a per-pass compiled state list (render, stage and sampler states
      with their values; the sampler textures and pixel shader states in their places) instead of the 112-byte
      FxStates. Runs 432/433: 26.9 (traffic 1.0) / 27.5 fps; sampler run 431 without errors.
   434-437 (2026-11-24). sameWords compares 16 words per NEON step; effect float parameters clear only the tail
      they do not copy. PGO re-recorded (work/pgo_final3.profdata). Runs 434/435: 26.7 / 26.5 fps, 436/437 (new
      profile): 26.8 / 25.2 (437: streaming stalls of 1.2 / 2.1 s with "guest memory exhausted", seen in every run
      431-437): within noise, kept.
   438-446 (2026-11-24). **Log lines written by a thread of their own.** Stack sampler on slow frames (run 438):
      the long in-race frames are mostly the game thread waiting, on a kernel condition the kernel does not name
      (0x110a7, type 0x100), while it held the sound lock (the EA audio thread waited up to 640 ms). New tools:
      the sampler names condition and event-flag waits and samples the render thread (sampler_thread=render);
      hitch_probe_ms=N makes the stall watchdog log the main thread's wait object and guest stack once per frame
      longer than N ms. Cause: every log line was an unbuffered sceIoWrite to ux0, which waits behind the card's
      track section reads (6 MB in ~400 ms). src/platform/log.cpp now appends to a 64 KB buffer drained by
      log_writer (priority 180) every 100 ms and by logSync; errors and fatals are still written and synced at
      once. Run 442 (probe): no in-race waits left. PGO build (final3 profile), runs 443-446: 27.6 / 27.3
      (traffic 1.0) / 27.2 / 27.9 fps vs 434-437 26.5-26.8; fewer frames over 250 ms.
      - The remaining unnamed game-thread wait (0x110a7, ~10 % of its samples in run 447) is sceGxmNotificationWait
        in FrameRenderer::beginFrame (3 frame slots), now counted every 10 s ("gxm: frame slot waits"): run 448
        ~0.5 s per 10 s, only in windows near 30 fps (GPU latency 40-60 ms behind a fast game thread): pacing,
        not a bottleneck. In the slow windows (18-24 fps) the GPU is idle 75 %+ of the time and no slot waits:
        game-thread CPU bound. Run 447 leaf profile (PGO): 727230 7.3 %, 71e660 5.2 %, CommitChanges (applyPass +
        applyFamily inlined, flat) 4.4 %, 79fdb0 4.3 %, 79afa0 3.3 %, DrawIndexedPrimitive 2.4 %, MatrixMultiply 1.6 %.
      **GitHub crash issues #4-#9 (2026-11-24, logs + dumps in work/issues/):**
      - #8 (both logs, v0.1.6 and v0.1.7): after the first speed-camera event the NIS bundle
        scene_endingcareer11ng_bundleb.bun (8.6 MB) loads, then "d3d9: out of texture memory for 1024x1024 format
        0x15" and a call through a null object (dynamic_call at 0). GpuHeap grew only in whole 16 MB chunks (8 MB
        buffers): a smaller remainder of video / main memory was never used. Now (as NFSUG2_VITA's heap): the chunk
        halves down to the request on failure, per memory type; before failing, freePending + a wait (max 200 ms)
        for the submitted frames that released textures / buffers wait for (FrameRenderer::allocateFrom); failures
        log heap use, largest hole and free user / cdram / phycont memory. Cube textures, vertex / index buffers
        and depth surfaces that fail are logged too (they failed silently before).
      - #4 (car selector), #6 (before a canyon race), #7 (speed trap, "road and world textures vanished first"):
        the same null-object call with no texture error logged. The stack words are C++ EH handler stubs
        (`mov eax, FuncInfo; jmp 0087eb4e`): the function that pushes one in its prologue owns the frame
        (generated code never writes return addresses). #4/#6 innermost: 0072af50 = Carbon's race loader (Android
        port: it re-locks buffers outside the open range; ours merges nested locks into one shadow range, fine).
        Most likely a silent CreateVertexBuffer / CreateCubeTexture failure (GPU memory), now logged.
      - #5: std::bad_alloc, newlib heap 26 MB full after 30-40 min. Every texture carried a 560-byte reference
        history (RefLog), and a copy per object block stayed in s_deadLogs after the texture died: ~5-6k objects
        -> several MB. Now behind setting ref_log (default off). Watchdog logs "memory: host use:" every 30 s
        (guest heap blocks, d3d9 objects, programs, GPU heap blocks). Run 449 (10 min AI drive): host heap flat at
        ~21.4 MB (runs 443-448 old build: 18.5 -> 23 MB within 3 min, still rising). 25.2 fps (no PGO).
      - #9 (black screen after the Kenji boss race, no crash, FEAnyMovie.fng): main thread holds the lock for
        10+ min, job worker 0 has a job, one issued read (callback 00699710) pending. EH stubs: 00593550 (a
        destructor) -> 0074b480 -> 006b7be0 = close a file handle: `while ([handle + 0x30] == 0) call 006b68d0`.
        Same deadlock as issue #1's race start. load_trace.cpp pumpYield (setting pump_yield, default on): after
        64 pump passes and 100 ms without a Present, each pass while a job worker (008d6b40) has a queued job gives
        up the lock for 200 us. Run 450 (5 min): never triggered in boot, loads or driving; 25.0 fps.
      **Issue #9 again on v0.1.8 (2026-11-30, 2 logs + both saves from SUPERTURBO41, work/issue9b/):** same
        stack (00593550 -> 0074b480 -> 006b7be0), pump_yield fired ONCE, then: one issued read at status 1, both job
        worker queues empty (count 0). The yield let worker 0 take the read job; finishing it needed the lock again,
        and workerBusy() (queued jobs only) was false from then on. Fix (9d885d7): yield on every idle pump pass
        (64 passes + 100 ms without a Present), whatever the queues say. Reproduced with the reporter's ATurbo save
        and the new test bot: runs k5/k6 (fe_bot + ai_drive + bot_power=2 / bot_opponent_power=0.5) won the Kenji
        circuit + both canyon legs; after the flow-8 reload "pump_yield: frames again after 10 yields", then Boss
        Bonus Cards. Mac port had a "story movie hung after Kenji" report too (movie start-up waiting for audio).
      **Test bot (2026-11-30):** settings fe_bot ("SCREEN=STEPS,..." screen = substring of the FE package in control,
        or @N for game flow N; steps = buttons tapped 0.6 s apart, repeated after 2.5 s), fe_bot_step_ms,
        fe_bot_wait_ms, fe_bot_shot_s (timed screenshots); every rule change takes a screenshot (shot_1000NN.bmp,
        request order). bot_power / bot_opponent_power scale the engine power multiplier returned by 006e3df0
        (vtable 009e5a5c, replaceMethod) for the player / other cars. ai_drive drives. Scripts: work/vrun.sh CFG SECONDS
        LOG (cfg upload + readback, deploy, launch, log), work/vshots.sh DIR (screens + contact sheet). Career path
        from the title: DEMO_SPLASH=cross, FeDialog=cross, FeMainMenu=cross, FeMainMenu_Sub=cross, WorldMapMain=cross
        (jumps to the highlighted event; "Do you want to challenge KENJI?" is a FeDialog), FePostRaceResults=cross,
        FeBonusCards=right cross. Key "@roam" = game flow 6, nothing in control, no race parameters
        ([[0xa98284]+0x6a1c] null; logged as "fe_bot: race parameters"): free roam. Step "shot" = a screenshot.
        After Kenji (career 20 -> 21 %) the game did NOT autosave (save file time unchanged; no Autosave_Overlay):
        every relaunch replays the boss, so the bot has to reach the next event in the same session. Free roam ->
        Start opens FePauseMain (carousel: "... PHOTO MODE OPTIONS"); "left cross" came back to free roam.
        Run k10 (mapping the carousel): the Vita stopped answering on FTP 1337 and 1338 mid-run (ping fine).
      **Test bot, career loop (2026-12-01):** fe_bot keys "A/B" (A = package in control, B = among the loaded
        packages, e.g. FeDialog/FeCrewManagement=shot down cross for the crew hire "No" default); a key listed
        several times uses the next rule on each new visit (last one repeats). bot_warp_gps: in free roam with the
        GPS on ([0xa83e3c], state +0x6c, target +0x40) the player is warped to the target with the steps of
        WarpPlayerAndWingmanToMarker (streamer 0079a3e0 / 00764d40, pump 006b7890 while 007a7e80, record 006121e0 or
        interface 0060cb50 on player+4 -> vfunc 0x7c, then 00612fe0); the GPS update 0043dc90 then fires
        EGPSFinished. bot_safehouse_s=N: after N s of free roam with the GPS off, JumpToSafeHouse (0064b800) ->
        FeMainMenu_Sub -> WorldMapMain -> next event. Run long1 (1 h, ATurbo save): 20 races, no crash, autosaves,
        but the bot lost the Morgan Beach "Turbines" speedtrap every time (4th). bot_no_catchup clears race
        attribute 0x10db04e6 (catch-up getter 0063ead0, direct calls only, so the byte is cleared once per race via
        lookup 00463a80) and bot_nitrous keeps the player's tank [engine+0xf0] full (Mac port cheats.h). Neither
        helped: "Turbines" is a DRIFT event (PTS, speed bonus bar); ai_drive drives clean lines and scores 0, the
        opponents' scores are precalculated (script PrecalculateDriftOpponentScores). Tried and dropped: answering
        "not AI" from the AI-control getter 004421b0 (vfunc +8, flag byte +0x10; the AI then stops driving) and
        putting back mode 4 at +0x78 that the setter 004194b0 writes via 007ec0d0 (no change). So the bot skips such
        events: on the world map Start opens FeWorldMapQuickList (Triangle = world view; Left/Right walk the 37
        races), and step "NAMEv" presses NAME once per visit of the key so far, so
        "WorldMapMain=start,FeWorldMapQuickList=shot rightv shot cross" picks the next race each time. Run long10
        (40 min, work/nfscvita_long10.cfg): 9 races, 6 territory acquisitions, career 15 -> 18 %, cash 193,500 ->
        302,300, no crash. Runs long11 + long12 (2 x 2 h, same cfg, continuing the save): 31 + 34 races, no
        crash, career 18 -> 36 -> 37 %, cash 363,100 -> 398,900. Plateau: the quick list (43 races) restarts at
        entry 1 each run and holds won races too, so the bot replays wins; the unwon ones are drift-type events
        (e.g. Lookout Point) it cannot win. No boss event reached. Next: a test-only "count as won" hook or a
        drift-capable bot, and pick only unwon entries.
      **FPS pass (2026-12-01, non-PGO build, boot race + ai_drive, work/nfscvita_fps2.cfg, tools: work/fpsof.sh):**
      - Run fps1 (sampler): mean frame 39.6 ms; game thread running time = guest code 62 %, our d3d9 / effect layer
        21.5 % (~8 ms per frame), system libraries ~3 %. Render thread only ~6 ms per frame (core 1 mostly idle),
        GPU 23 ms: still game-thread bound. Frame render 00699230 18.9 ms, mesh submit 00727230 10.9 ms (inclusive).
        Slow frames (>= 55 ms, 5.6 %): streaming callbacks 006b68d0 -> 0079e670 / 006ad8f0 (+14 ms).
      - EA's SNDlock 0x8cf74b / SNDunlock 0x8cf75d (critical section 0x00bc9a50): the mixer holds it ~2.6 s per
        10 s (max 5.6 ms); the game thread waits ~600 ms per 10 s (~6 %). gxm_core2=off (command lists off the audio
        core): 24.8 vs 24.0 fps, noise. audio_max_rate lower would shrink the holds (user's quality choice: 24 kHz).
      - lookup() inline fast path (include/winapi/d3d9_internal.h, g_objectTable) and a direct-mapped slot cache in
        FxEffect::literalIndex: runs fps4 / fps5 24.7 / 25.2 fps vs fps2 / fps3 24.0 / 24.8 (~+2 %).
      - Next big lever: compute effect constants (applyFamily / setMatrices / carbonBlockStore / floatsOf, ~5-6 %
        of the game thread) on the idle render thread from recorded raw parameters, as NFSUG2_VITA's d3d9_record.
      - Effect constants (d3dx9_fx.cpp, setting fx_store_cache, default on): every parameter write takes a version
        (g_fxVersion; putFloat / putInt / SetValue / putMatrix's float4x4 copy / joinPool), and applyFamily's
        FxEffect::paramStore skips a block slot that already holds that parameter at that version, else stores
        straight from the parameter (no floatsOf temp). First build missed putMatrix's fast path: world and cars
        black (shots_fps7), fixed. Run fps10 profile vs fps6: carbonBlockStore 1.87 -> 1.15 %, floatsOf 0.56 ->
        0.14 %, applyFamily 1.15 -> 0.96 % (~1.1 % of the game thread); fps on / off 25.3 24.5 24.3 vs 23.0 24.6
        23.5 (boot_race picks different routes: +-1 fps noise). The rest of the store is WorldViewProj, new per draw.
      - Conclusion: moving the effect work to the render thread would not pay: CommitChanges already hands the
        render thread deltas; what the game thread pays is copying, which the move keeps. The game thread is ~64 %
        translated guest code (flat: 727230, 71e660, 79fa60, 729320, 5fcdc0 ~1-2 % each).
      - Other ports checked again (GitHub, 2026-12-01; refs/NFSUG2_VITA pulled to v0.9.3 5cf42dc): every UG2
        recompiler pass we can use is already on (--promote-stack-slots --fold-rdata --float-align --inline-ftol2
        --pure-natives --native-writes; --separate-stack broke Carbon). Left in UG2, by size:
        (1) v0.8.5 "~20 %": native draw-queue flush 0x5cf420 whose draw lists run on another core in their own
        x86::CPU context, recorded into a bridge "segment" (src/ug2/native/sub_5cf420.cpp 1,346 lines, flush_context,
        unload fences): for Carbon a rewrite of the main view / mesh submit (0072e5b0 / 00727230, ~16 ms per frame).
        (2) audio_mixer_split (src/ug2/audio_split.cpp): voice render outside the SND mutex, other threads gated in
        the SND functions touching render state; needs UG2's native mixer loop and ~30 EA SND addresses mapped to
        Carbon; our SND wait is ~6 %. (3) d3d_fast_layer (ff17d8e): scene / read-mark / layout caches in
        Device::draw, ~0.3 % for us (draw is 1.4 %), needs a texture-write epoch: not taken. Half-precision shaders
        (UG1 / UG2): GPU-side, we are CPU-bound. UG1VITA 1.0.2, Android 0.1.13 (log spam, core pinning), nfsmw-vita
        1.6.4 (PS2 port, native renderer): nothing directly applicable.
      - Async flush (2026-12-02, UG2 v0.8.5 style; all default off): 00727230 jobs run on the d3d queue thread
        (core 3) in their own CPU context with relocated globals (recompiler RELOC_GROUPS, cpu.reloc, 203
        functions / 29 addresses), up to flush_contexts=4 contexts; flushFence() in 006b68d0 before the render pass
        (never waited). Settings: d3d_defer=thread flush_offload=async present_queued=on flush_contexts=4
        defer_bound_only=on. Drains removed on the way: DISCARD Lock / Unlock of vertex / index buffers go to a
        private copy uploaded by a queued OpBufferData (defer_locks), StretchRect queued (defer_stretch),
        TestCooperativeLevel / SetGammaRamp fixed, bindings queueable while textures die bound
        (defer_bound_only). Fixes: loader threads no longer refresh frameOpen (fatal "queue thread would open a
        frame (Clear)"), a queued Present without a frame is skipped (fatal in a career loading screen).
        Results: boot race 30 fps cap held, ~37 fps uncapped (was ~26). 20-minute career soaks from the same
        save (4 races each, no crash, 50 shots clean): baseline bsoak1 21.7 race fps, async without
        defer_bound_only 19.9 (binding drains), async + defer_bound_only (asoak5) 23.5. One intermittent car glitch
        (wheels off the body + ghost body, work/shots_bis5 frame 2100) before the Lock / fence fixes; flush_check
        (record hashes at submit vs run) found 0 changes, not seen again in 95 shots: cause unproven. Left: ~500
        drains per 10 s (~1.5 s: context waits in submitAsync, BeginScene, oversized Unlock fallback); PGO profile
        must be re-recorded (regeneration).
      - Defaults on (2026-12-02): d3d_defer=thread, flush_offload=async, present_queued=on, flush_contexts=4,
        defer_bound_only=on without cfg keys (boot race check work/vita_def1.log: 30 fps cap held). PGO re-recorded
        with work/pgo_record.sh async1 (3 runs clean) -> work/pgo_async1.profdata, build-release-clangpgo. Career
        soak psoak1 (PGO, same save, 20 min, 4 races, no crash, 61 shots clean); in-world fps (perf windows with
        >= 400 calls): baseline bsoak1 22.6, asoak5 (non-PGO) 23.7, psoak1 (PGO) 26.2; work/fpsof.sh (after frame
        3000): 23.4 / 24.3 / 26.5. Release builds now use -PgoUse work\pgo_async1.profdata.
      - **Car bug (giant car, ghost body, wheels off; 2026-12-03):** async 727230 jobs read the 28 view blocks
        (0xb47a90 + idx*0x1e0: camera +0x40, view +0x100, projection +0x140) through 0073eae0 while the game thread
        rewrites them for the next frame (flush_check diffs). Fix as UG2 Vita: each job context gets a copy of the
        view blocks at submit (flush_view_copies, default on) and native 0073eae0 returns the copy on the queue
        CPU. flush_fence=present (wait for all jobs at Present) also fixes it but costs ~17 %. Boot race at
        107-116 mph clean (work/shots_viewfix1). Light contexts are not copied yet (UG2 copies them too).
      - Brightness: SetGammaRamp turns the game's ramp into an exponent for the GXM present blit (game_gamma);
        g_Brightness 52 -> 0.98. The Video menu values persist in registry.txt (detection 0071d0a0 runs only
        while FirstTime=1). (LUT colour grade and bloom: see Post effects below.)
      - Launcher (0.2.0): eboot.bin = settings screen from NFSUG2_VITA (src/launcher, CPU-drawn), the game is
        app0:game.bin (sceAppMgrLoadExec). LiveArea a1 gate = Start straight into the game; frame3 Settings
        button (psla:-config, read with sceAppUtilAppEventParseLiveArea, as gtasa_vita). PGO re-recorded
        (pgo_async2); boot race uncapped at 444 MHz ~33 fps (work/vita_rel020.log).
      - **Post effects (2026-12-03, after 0.2.0):** the game runs IDI_SCREENEFFECT_FX t5 DownScaleForBloom, t2
        DownScale4x4 and IDI_VISUALTREATMENT_FX t0 every frame (run vtprobe); they drew through the stand-in and
        cscreen (plain copies). Now: SCREENEFFECT t0-t3/t5 -> cpost_f (16 taps of cavSampleOffsets, weights 1/16 or
        cavSampleWeights, t5's bright pass rgb^3 * sat(a)); VT t0 -> cvt_f (scene + bloom * cfBloomScale through the
        LUT, * vignette.z * cvVisualTreatmentParams.x, as visualtreatment_t0p0_ps), t1 the same without its LUT. The
        32^3 LUT volume is sampled as a 1024x32 2D atlas (VolumeTexture::atlas, two slice taps lerped). Setting
        post_effects (Display, default on). No fps cost at the 30 cap (work/vita_bloom1.log). Brightness about the
        same as before (avg rgb ~12/16/18), now teal-graded like the PC; the PC's own night frame (pcref f34801) is
        darker still (4/5/7). Not done: t4 motion-blur downscale, t6/t7, VT t1's depth of field.
        **Correction (same day, runs ab/ab2/ab4/roam2):** in races the chain does NOT run. vtprobe only logged the
        first 40 passes (loading screens). VT draws: ~600 in the first ~200 frames, then none for 2600 race frames;
        race frame dumps (debug_frame_dump) have no SCREENEFFECT/VISUALTREATMENT BeginPass. Cause: the frame-end
        code runs the post chain 00726430 (motionblur, bloom, VT; called at 0072e756) only inside
        `if [0xa65360]` (g_MotionBlurEnable, 0072e705), and 00726430 also needs [0xab0908], the motion-blur
        texture created by 0071ab60 (also only with motion blur) as format 0x71 = A16B16G16R16F, which our
        CheckDeviceFormat does not offer. The Low preset (gfx_detail) sets g_MotionBlurEnable = 0. The other VT
        users: 007268e0 ("uvesovercliff", needs [[0xab0b80]+0x98], set by 0064ca00, a scripted effect) and
        00726a00. So the on/off screenshot pairs (work/release/screens) differ by motion only. Test switches
        added: debug_post_ab (frame 150n+1 drawn without the post effects), debug_post_bloom (that frame shows
        the bloom texture), screenshot_pairs. Effect object table: [0xb42fb8 + 4 * index of 0xa6408c's list]
        (VT = 0xb42fe8, Particles 0xb42ff0, SCREENEFFECT 0xb43010).
        Presets (007115d0, level [0xab0ae8]): Low = VT off/motion blur off, Medium (>= 1) = VT on, High (>= 2) =
        motion blur on. Motion blur is capped by [0xa653c8] (0x723760: VT effect has a valid "motionblur"
        technique) and cleared again by 00712d40 when its two render targets (format [0xa63e5c]) fail. Run
        vita_high (gfx_detail=high, registry g_MotionBlurEnable=1): the game keeps g_MotionBlurEnable = 1 but
        "CreateTexture 640x480 format 0x71 usage 0x1 not supported", then while loading into the world
        "SetRenderTarget returned 0x8876086c", "D3DXSaveSurfaceToFileInMemory not supported yet" and
        "dynamic_call: no method registered at guest address 0x00000000" (crash). Medium changes nothing for
        the post chain (motion blur stays off). Registry, cfg and launcher restored; saves unchanged.
        **Fixed (same day, runs high2-high4, race_high*, race_low/medium, ab_fixed, preset_a-d):**
        (1) A16B16G16R16F (0x71) render targets are offered (CheckDeviceFormat with RENDERTARGET) and kept as
        A8R8G8B8, like the Mac/Android ports offer the format; High's motion-blur targets now exist.
        (2) The real crash and the reason the post chain never ran in races: the queued StretchRect
        (d3d9.cpp deviceStretchRect, d3d_defer) popped 24 bytes instead of 28 (return address + this + 5 args),
        leaving the game's stack 4 bytes off. On High it crashed in 007311b0/00743380 (a "photo" capture state
        compared with a garbage ebp, then a jump through an empty callback); on Low it silently broke the
        frame-end post code. With 28: the visual treatment draws every race frame on all presets (A/B pairs
        work/release/screens/post_fixed_low_*.png show the grading and glow).
        (3) Presets were re-applied on every start: 007346b0 writes "FirstTime" with RegSetValueExA Reserved = 1,
        which Windows refuses; we stored FirstTime = 1, so every start was a first start and Video-menu changes
        were reset. RegSetValueExA now refuses Reserved != 0; main.cpp removes FirstTime once when gfx_detail
        differs from the stored VitaDetail value, so a changed preset applies on the next start.
        Race fps (non-PGO test build, boot_race, ~100 s): Low 29.0 (28.7-29.9 before, so the effects cost ~0),
        Medium 23.9, High 17.2 (13.4 with d3d_defer/flush_offload off). Diagnostics added: callAddressZero logs
        the host caller and registers; debug_queue_watch=<hex address> logs queued records that change a word.
      **Earlier next list (runs 224 / 226 baseline 19.2-19.9 fps):** (1) the rest of applyPass
      (2.4 %) and carbonBlockStore (1 %); (2) more guest hot spots: 71e660, 727230, 79fa60 (bigger, with calls),
      7e83e0 (x87 leaf, 0.8 %); (3) UG2's frame-memory path for DISCARD locks of busy buffers; (4) audio bank
      code without the lock; (5) yieldContext (4-5 %): skip the yield when the waiter holds the lock only briefly.
      Other: the texture flicker; script loading the career save from the menus (d-pad to LOAD).
      Current Vita cfg (2026-11-18 night): work/nfscvita126.cfg-style (boot_race, auto_input driving, screenshots).
      Older note -- Current Vita cfg: boot_race=on, timing_log=on, sampler=on, sampler_thread=audio (set screenshot_every=150
      for screenshots; work/bmp2png.py converts them).
      Open: (minimap mask done), particles, screen effects (downscale/blur passes still run through
      the stand-in for nothing: skip them), IDI_CARNORMALMAP_FX, HUD lost after the pause menu.
      Still open from this stretch: writes to guest address 0 (the game's asserts) should be fatal with a log
      line; the audio pool (32 MB, audio_pool_kb) is untuned; work/*.py older than nfsc_look.py need pefile and
      the old PC's path.

2. **Boot to EA logo** with a stub renderer: registry keys (Install Dir, Language, ...), d3dx9 imports, missing
   kernel32/user32/advapi32 shims, unknown indirect targets -> entry points.
3. **Rendering**: decided 2026-11-15: no hand ports. `src/lib/winapi/d3dx9_fx.cpp` parses Carbon's 30 fx_2_0
   effects (layout from the Mac port, MIT) and implements d3dx9_30's ID3DXEffect (79 slots); the passes' D3D9
   shader bytecode will be translated to Cg at run time and compiled on the device with libshacccg.suprx
   (ur0:data, present on the user's Vita), cached in the data folder. Done: effect object (parameters, techniques,
   passes, annotations, pools). Next: bytecode -> Cg translator, GXM programs per pass, constants from the CTAB.
   Then colour-grading volume LUT (D3DXFillVolumeTexture: black 3D on the Mac without it), cube maps.
4. **Races + performance**: pool sizes, resolution, reflections (car cube 256 -> lower), no post effects, native
   overrides of hot functions (as UG1VITA did: culling, draw queue, mixer, math), PGO.
5. **Comfort**: skip intro movies, rear-touch shifting, Vita button prompts, widescreen (Mac port's slots).

## 0.4.0: movies, races with opponents, headlights on Medium/High (2026-12-03)
- Movies: libavcodec's VP6F decoder replaces the guest VP6 library calls (src/nfsc/movies.cpp; 0x87f970 decode,
  0x87f75d frame info, 0x87f983 free, 0x57dba0 YUV->RGB, all NATIVE_OVERRIDES). Picture and colours right (run
  movies4 screenshots), but ~47 ms per 1024x512 frame on any core, with or without the coefficient thread
  (movie_split) or a raised priority: the intro takes 22.7 s for 11.9 s of video. skip_movies stays on. Full
  speed: UG2's route (H.264 copies + the Vita's decoder). 1280x720 movies needed non-power-of-two textures
  (CreateTexture: one linear level).
- Races (non-PGO, track 5000, boot_opponents 2/5, boot_car CS_SLR): Low 29.6 fps everywhere (cap; 5 opponents +
  SLR min 21.7). High 20-21.7, GPU-bound. One-at-a-time registry ablation on High (work/vita_abl_*.log):
  base 20.2, envmap 0 23.1, road reflections 0 21.1, motion blur 0 26.3 (all scenes 55-69 -> 16-25 a frame,
  72k -> 43k triangles), world LOD 1 23.2, shader detail 1 20.4, visual treatment 0 23.7.
  New setting motion_blur (default off: g_MotionBlurEnable forced 0 at start; game = Video menu): High, 5
  opponents, SLR preset 27.8 fps (was 20.3), grading and glow kept. racing_resolution keeps 640x480 (High picks
  800x600: 21.5 -> 12.8 fps).
- Headlights on Medium/High (user, 2026-12-03: no beam in the High screenshots). Shader detail 2 (Medium/High
  presets) picks IDI_WORLDREFLECT_FX t0/t4 (per-pixel headlight from cavWorldHeadlightPosition/Direction, not
  drawn) and the game then leaves cmHeadlight1WVP at zero, so the projected beam (level 1: t5, cworldhl) is gone.
  Remapping the technique in SetTechnique does not help (zero matrix, run hl_high4); a per-frame poke of
  [0xa63e60] comes too late (hl_high5). Fix: setting shader_detail (default vita: g_ShaderDetailLevel <= 1 in the
  registry; same speed, abl_shader1), and a changed gfx_detail now writes the preset's values itself (table in
  main.cpp from runs preset_low / preset_medium / abl_base) with FirstTime, so the limits hold on the first start
  too (hl_high6: beam, 25.8 fps; first install Medium hl_fresh: beam, 27.8 fps). Also: IDI_SCREENEFFECT_FX t7
  (CombineReflectionColourAndHeadlightAlpha: rgb of s0, alpha = luminance of s1) is now drawn (chlcomb_f, screen
  variant 4) instead of the stand-in.
- Low dips: texture Release drains (61 per 10 s, ~7 ms each). Queuing Release needs refcounts safe across the
  game and queue threads (bindings): not done.
- Movies at full speed, UG2's route: an H.264 .mp4 beside each .vp6 (made on the PC by tools/movies/convert_movies.ps1:
  strips SCEl chunks, which stop ffmpeg's EA demuxer, then libx264 main 3.1, no B-frames, one frame per packet,
  checked frame count and size) is decoded by SceVideodec (src/platform/video.cpp / mp4.cpp from NFSUG2_VITA). The
  game keeps its own demuxer, sound and timing; 0x87f970 takes the next .mp4 picture instead of decoding the VP6
  packet (I420, flipped into the bordered bottom-up YV12 layout) and falls back to libav when the sizes differ or
  no .mp4 exists (run movies8: "has no .mp4 beside it", VP6 path unchanged).
- MP4 path tested (2026-12-04): the converter made all 53 .mp4 (438 MB, ~10 min) after two fixes: PowerShell 5.1
  made ffmpeg's stderr warnings fatal under "Stop" (Run now collects them), and attract_english_ntsc's last
  packet does not decode in ffmpeg (193 of 194; a missing tail is accepted, a gap is not). Vita run movies_mp4:
  hardware decode 11-12 ms per 1024x512 frame (VP6: ~47), but each movie lost its last 4 pictures (decoder keeps
  numOfRefFrames: now drained with sceAvcdecDecodeStop, not in VitaSDK's header) and 1280x720 movies did not open
  (13 MB phycont block: 0x80024302; now falls back to CDRAM). Run movies_mp4b: ea_bumper 91/91, psa_nikki
  356/356, 0 errors; attract 720p plays from its .mp4 at 15.4 ms.
- Release build (2026-12-04): PGO re-recorded (work/pgo_040.profdata, runs pgo_040_a/b/c), PGO build. Test races
  (boot_race, ai_drive, 3 opponents, last 80 s of 150 s, runs rel040_*): Low 29.1 fps (worst 10 s 26.0), Medium
  27.6 (24.5), High 26.6 (23.5); no crashes.
- skip_movies=auto (new default, 2026-12-04): main.cpp counts the .mp4 files in ux0:data/NFSCVITA/MOVIES at start;
  any -> movies play, none -> skipped. on/off (and the old 1/0) force it.
- Movie fixes (user, 2026-12-04: slow, not full screen, sound cut). Full screen: the FE quad renderer 0071c770
  (native, widescreen.cpp) scales a movie's >= 600-unit quad about the HUD centre by centre/320 while a movie plays
  (run movfill2: full screen). Speed: the game thread waited ~25 ms a frame for the execution lock held by the
  decoder thread inside the translated EA memcpy 008d3750 (timing_log, run movtime) -> native memcpy (PURE_NATIVES);
  YUV->RGB 0057dba0 is linear in its tables (largest difference 2), converted 8 pixels a step with NEON.
- shader_detail now also holds after a Video-menu change while playing: Present clamps [0xa63e60] > 1 back to 1
  through the setter 007111c0 (run hlclamp: beam kept; debug_shader_detail_at=N tests it).
- racing_resolution = 640x480 | 960x544 | manual (user: 960x544 does not show, a higher Video-menu resolution
  crashed). The resolution getter 00712ac0 (native) returns the fixed size; manual runs the game's. Fixed modes
  also clamp the Video-menu option [0xa65388] back to 0 at Present. Start-up at 800/1024/1280 does not crash (runs
  res1-3); the crash is the run-time device Reset after a Video-menu change (to test: debug_resolution_at=F:I).
- Console keyboard (text_entry=console, default vita until verified). Keyboard.fng is in FRONTB2.BUN (work/fng_scan.py);
  00849dc0 and 00849e30 have no callers on the PC (not translated); the screen's constructor 0085dd60 (factory
  0xa5e448) and handler 0085de20 are. textEntryPresent: when the PC field opens (manager 0xa604b8 +0x27c / +0x280),
  main.cpp stores 849dc0's arguments (request [0xa97b18] +0x20 max length, +0x24 type, +8 text; 0xbbab48 = -1 so
  Back does not cancel) and pushes the package as FeDialog does (cFEng [[0xa97a78]] 005f71c0(name, 00584160())).
  Accept (PAD_START with text) runs 005a00b0, the same message 0xda5b8712 the PC's Enter sends. Circle queues the
  delete message 0xc1a6f000 (00598540), or on an empty field PAD_BACK with 0xbbab48 = 0 (cancel); the Back binding
  (pad row 38) is lifted while the keyboard is open. No regeneration needed.
  Typing did nothing at first: the PC text field's filter 0059a100 (called directly from 005a19d0) commits the
  field (manager vtable +0x18 = 005a00b0) and sends PAD_DOWN on every PAD_ACCEPT / 0x0c407210 while the manager has
  an edit, so the keyboard's Select never reached Keyboard.fng. Native 0059a100 (fe_prompts.cpp, regeneration):
  while the keyboard is open (byte 0xbbab5c), accepts go on to the keyboard screen (vtable 0x9fb080) and are held
  back from the screens below it. Runs kb6/kb7 (release PGO build, 2026-12-04): Cross types, Square (the screen's
  Backspace) deletes, Start (Done) takes the name and the game asks to enable Autosave; Circle with text does
  nothing yet (on screen it is Cancel). Race run rel040: 640x480 fixed, 28-30 fps, no errors.
- Console button prompts (button_prompts=console|pc, src/nfsc/fe_prompts.cpp, after the Mac port's fe_pad.h stage
  2): natives 00583d70 (load-time hide), 005b0920 (render; JNZ at 005b092d NOP'd in PATCHES), 00600c90 (walk of
  every package's objects before cFEng::Service), 005cdbf0 / 005c3880 (career map quick list focus). PS2 image names
  -> PS4_* in GLOBAL/XtendedInputButtons.tpk (XtendedInput 1.22 Carbon pack, zip SHA-256 86c019cd..., tpk 8a2c6e4e...,
  fetched by tools/prompts/get_button_icons.ps1; never in git or the VPK), loaded at the first Service with
  006b32c0 / 006b5910 / 006b68d0 (path string in the slot 0x00c2b800). One Vita input per prompt (the user): L1/R1
  menu triggers on L/R, SELECT (FE button 0) Select (PS4_SHARE icon), L2/R2 (FE button 1) the rear upper corners,
  L3/R3 (FE button 3, row 44) the rear lower corners. Without the file the PC prompts stay.
- Touch (the user, 2026-12-04): the menu pointer follows the front touch screen (gamepad.cpp; front panel 1920x1088
  = the screen), front halves are joystick buttons 16/17 (look back / camera, rows 25/24; setting front_touch); the
  rear quadrants are FE buttons 1 and 3 (rows 43/44), Select FE button 0 (row 42). Every zone has a driving and a
  menu setting (touch_front_left/right, touch_rear_ul/ur/ll/lr[_menu], touch_front_menu cursor|off; the user):
  pad.cpp applyZones owns the touch buttons (4 5 10 11 16 17) at every Present, taking them out of rows not chosen
  and into the chosen ones (free primary, else secondary), so old saved layouts follow; moveFeButtons moves a saved
  42/43 on R/L to Select / free. The same for every button (btn_<name> / btn_<name>_menu, defaults = the UG2
  layout) unless button_layout=game; row 38 is skipped while the console keyboard has lifted it (g_padBackLifted).
  Stick dead zone / outer zone / curve settings (controls.cpp shapeStick; a given dead zone replaces the larger of
  ours and DIPROP_DEADZONE). Config entries raised to 160. Touch dead areas (front/rear_touch_dead_border, _dead_middle,
  percent; controls.cpp inDeadArea): border along the panel's edges and strips on the zone splits (rear: x 960,
  y 553 in panel units) press no zone; the front cursor ignores them.

## PC coverage check (DynamoRIO drcov, 2026-12-04)
- Question: does the PC game run any NFSC.exe code the recompiler never translated (would be "dynamic_call: no
  method registered" on the Vita)? DynamoRIO 11.3.0 drcov on the PC game, tools/drcov_compare.py against
  work/analysis_cur.json (its code ranges cover 74.6 % of .text, so the check is not vacuous).
- Result: 8 sessions, 123,343 executed blocks in 15,370 functions, 0 outside the translated code. Covered: boot,
  alias create/save, main menu, all Options pages incl. Video Advanced and Credits, Statistics, new career prologue
  (movie + chase), Quick Race setup and car select, a circuit race (NOS, handbrake, camera, pause menu), a drift
  race with manual gearbox and results/stats screens, My Cars (add car, Performance, Autosculpt sliders, body
  kits, paint, vinyls), a Challenge Series canyon event, and AI-driven races on Medium (sprint, to the finish) and
  Maximum (speedtrap, motion blur on, to the finish), each also 0 outside. Not covered: police pursuits, free roam.
  PC AI driver: work/pc_ai_drive.ps1 calls Game_ForceAIControl(1) (0x65c2c0) through CreateRemoteThread from the
  32-bit PowerShell, like the Vita's ai_drive.
- Visuals: this check covers the game's x86 code (effect/texture loading, render setup), not the shaders. Effect
  techniques the Vita still draws with the fixed-function stand-in (log line from run 237 on), in the 0.4.0 runs:
  IDI_FE_FX technique 0 (front end) and IDI_WATERSHADER_FX technique 1 (water).
- How (work/drcov_attach.ps1): launching under drrun works for the front end, but loading a race under DynamoRIO
  hangs or crashes (0x898a75, sound bank relocation; 0x749d3f when attached during a load), natively it loads fine.
  So: start the game natively, `drrun -attach <pid> -t drcov` once the race runs, then `drconfig -nudge_pid <pid> 0 1`
  makes drcov write its log (the game exits). Input from automation needs held keys/buttons (>= 0.3 s).
- PC side note: loading any saved alias crashes this PC install at 0x6aabc0 (a routine the async file-read
  completion 0x6adde0 calls; it walks chunk records and mallocs), natively too, for the Vita saves and a fresh PC
  save alike. The Vita loads the same saves fine. Not investigated further.

## Review of a fork's change list (branch fork-review-fixes, 2026-12-04)
Each claim checked against the bytes and our code, then fixed our own way or skipped. Runs fx_tick, fx_low, fx_high,
fx_career, fx_boss5 (PGO build of the branch).
- EA timer: GetSystemTime returned local time, but SetWaitableTimer compares the deadline with the UTC clock, so the
  first deadline lay an hour ahead and the tick counter [0xbbc0c0] stayed 0 (run tick0: 40 s). GetSystemTime now
  returns UTC (gettimeofday + gmtime_r): ~100 ticks a second from the start (fx_tick).
- Car envmap (sub_72e460): a face is redrawn when it is envmap_interval frames old, at most ceil(6 / interval) faces
  a frame, instead of face % n == frame % n. Same work where the game asks for all 6 faces every frame (Low and
  High: 3600 requests, 1200 drawn per 600 frames, both rules), and no face can starve when the requests come in a
  pattern that matches the phase. Diagnostic line "envmap: 600 frames" for the first 1800 frames.
- AwardPoints / AwardCash (script natives 6565b0 / 65c000): skipped with a log line when the race status [0xa98284]
  is null or 655870 does not find the racer, instead of writing through a bad slot. Never fired in our runs.
- Render targets: the driver's memory for a target comes from main memory (High: free_user_kb 0 in a race, fx_high;
  run 266 died on a 256x256 target with out of memory). A video-memory driver block is refused
  (SCE_GXM_ERROR_DRIVER, probe in fx_tick), so on out of memory the target is retried with 4, 2, 1 scenes per frame.
  appendHostUse logs free user / cdram / phycont memory.
- Boss picture-in-picture (IDI_RVMPIP_FX technique pip): screen variant 5, cpip_f = MISCMAP1 colour with the
  OPACITYMAP alpha, stages read from the pass's pixel shader (both are declared by the effect, checked in the
  resource). Before, the stand-in drew stage 0 only. Seen in the Kenji boss race (fx_boss5, issue #9's save reaches
  it in ~200 s): Kenji's face in the inset with the mask's rounded edges; 3D fps 25.6 in that race.
- Screenshots in races (test tooling): in the boss race the 2 MB shot buffer malloc failed (free user memory 0) and
  fopen failed with all 60 descriptors in use. Two shot buffers are now reserved at the first screenshot() when
  screenshot_every or fe_bot is set and handed back instead of freed, and writeShot parks an idle read-only file
  (File::parkIdle, via gxm::setDescriptorRelief) and retries the fopen.
- File reopen cost: watchdog lines now say "(N parked, M reopened in T ms)". Career race: 13 parked, 0 reopened: a
  descriptor cache would gain nothing.
- Round 2 (runs fx2_*, High boot race track 5000, 3 opponents; weather and the AI's line differ per run, so A/B in
  alternating pairs):
  - GPU heaps (gxm_render.cpp allocateFrom): a hole first, then finished releases freed BEFORE a heap grows, then
    grow, then wait for the GPU; main-memory spill in 2 MB chunks above a 6 MB free floor. Cause: a play log died on
    sceGxmCreateRenderTarget(200x150) after changing Video options in a race (free user -2 MB, texture heap 61/73 MB).
  - Car cube map: race cars draw with ccar_f, which never samples the environment map (only car_f does). d3dx9.cpp
    flags g_carCubeSampled when FpCar binds; frame_natives.cpp skips the six face views while it is false
    (envmap_unused=draw keeps them). 3D fps skipped 27.8 / 26.7 / 27.7, drawn 25.8 / 26.0 / 26.2: +1.4 fps. Cars look
    the same in the shots (fx2_envskip3 / fx2_envdraw3).
  - Online dialogs (fe_prompts.cpp): the three "Cannot connect to EA Nation" strings (8d824d60, efe3756a, 820bc02e)
    read "Online play: coming soon." (fx2_fe). Front-end with skip_movies=on: garage and save list at ~30 fps (fx2_fe2).
  - Effect layer: sampler run fx2_samp: no ID3DXEffect function above 0.1 ms of a game-thread frame (the D3D calls
    run on the defer thread). Nothing more to cache.
  - Linker symbol ordering (tools/symbol_order.py -> build.ps1 -SymbolOrder, 2299 functions from fx2_samp; the hot
    functions end up adjacent): 3D fps ordered 27.4 / 27.3 / 27.2, unordered 27.2 / 27.6 / 27.4. No gain: release
    builds don't use it.
  - Skipped: car_reflect_dist (our car shader has no reflection to cull), world_detail (the game's Video menu sets
    it). car_cache_trim and the deferred-release drains: see round 3.
- Round 3 (fork commit efaa874 memory fixes, runs mem_soak*, rel_soak = v0.4.0 baseline):
  - load_trace.cpp, once per game frame at depth 0: the deferred texture list (0xb1eab0, 00726090 frees 3 a frame)
    and vertex buffer list (0xb1dbf8, 00725b40) are drained fully when more than 3 wait ("vram: released ..." when
    big). car_cache_trim: CarLoader 0xb77018 keeps every car it loaded; 007e46c0(keep) unloads the oldest unused.
    Our rule differs from the fork: only while no car is in use (loading screens) and never in the front end
    (GameFlow 3: trimming there left the car-select preview on LOADING forever); while driving the unused cars are
    traffic models the game reloads at once (a trim then fought it: 10 -> 9 every frame). Keeps 1. A career soak
    unloads 24-25 cars at the race loading screens; GPU heaps 67/82 -> 45/72 MB. 3D fps 26.1 vs 25.4 (v0.4.0).
  - Custom Race car select, browsing cars and classes (up/down) for 2 min (runs cselb_*): v0.4.0 287 frames per 10 s,
    with the drains 279 (dips to 223): emptied GPU heap chunks went back to the system at once and were mapped
    again seconds later (16 MB texture / 8 MB buffer chunks, ~18 times). gxm_render.cpp now keeps an empty chunk 2 s
    before freeing it (trimEmpty, at once when an allocation would fail): 292 frames, 6 heap changes.
  - Track streamer: "track_stream: out of track pool memory" when its dropped-section count (0xb70864) changes.
  - Front touch (controls.cpp): halves debounced (60 ms pressed, 150 ms released) and a 5 % dead border by default.
    Reddit report: the camera kept flipping between first and third person (a palm on the screen's edge).
  - Movies (video.cpp): 3 decoded slots instead of 6 (UG2's count). The 720p attract movie took the newlib heap from
    24 to 27.6 of 29.4 MB on v0.4.0. Slots in a memblock instead starved thread stacks (sceKernelCreateThread
    0x80024302). Test-only screenshot buffers: 1 reserved + 1 pooled (4 MB made a career soak run out of heap).
  - Regeneration (fork-review-fixes): scenery_natives.cpp, native 0079fdb0 / 0079fa60 (scenery tree walk, one
    instance) following the game's code; native_scenery_check=300: 300 of 300 walks identical (run scen_chk2; the
    first try tested boxes against [params] + 0x140 instead of [[params]] + 0x140: 137 differed). High boot race
    28.1 / 28.3 vs 28.0 / 28.2 fps (rgab_*): little gain under the 30 cap. movies.cpp: native 0057dff0 format 1,
    rows on the job workers (movie_rows_native). Quick Race through the menus (qrace_*, Low, 500 MHz): 19.3 fps
    new vs 20.4 previous build, both slow (to profile); sound doubling there on v0.4.0 too (user, by ear).
  - Worktrees need build-ffmpeg-vp6 (a junction to the main checkout's): without it movies fall back to libav at
    ~1 fps and not full screen.
- Skipped: skinned characters dimmed by a guessed 0.58 (ours draws the PC's technique 1, texture as is); world
  cvVertexPowerBrightness changes (all four world effects declare it, d3dx9_fx keeps its fallback); crane / missing
  LOD fallbacks (the PC's own Low/Medium behaviour, costs frames); BVH / transform natives (needs a regeneration and
  new profiles for a small gain); audio mixing / EQ / volume changes (need a listening test); hidden cursor (user's
  decision).

## Brightness against the PC, road lighting (2026-12-08)
- Cause of "darker than my PC": the user's PC runs WidescreenFix/FusionFix with ConsoleLighting and ConsoleGamma.
  The vanilla PC game matches the Vita. ConsoleLighting writes 1.35f to [0xa6c204] (world cvVertexPowerBrightness
  power, vector 0xa6c204 used by the setters 007497b9 / 00748a70 ... while [0xa99bbc] == 6) and uses brightness 2.0
  (1.9 for IDI_WORLDNORMALMAP_FX / IDI_WATERSHADER_FX). ConsoleGamma is an end-of-frame ps_3_0: per channel
  lerp(0.541901 x, x^1.13465 (1 - 2^(-13.5305 x)), saturate(6.56649 x + 0.311465)).
  Ported: console_lighting (main.cpp write + d3dx9_fx consoleLighting) and console_gamma (blit_f.cg), both default
  on. Matched spawn frame (PC SkipFE boot race: [0xa9e620]=1, [0xa6313c]=5000, [0xa63154]=2, [0xa9e640]=30.0f,
  [0xa9e644]=0 written into the suspended process; work/pc_boot/low_spawn1.png) vs run spawn5: luma p25/p50
  8.1/15.3 vs PC 6.9/14.8 (was 19.9/30.0 with console_lighting only, washed out). Highlights still lower on the Vita.
- Car environment map: the Carbon car path never set g_carCubeSampled, so frame_natives skipped the cube faces and
  the reflection sampled a black cube. Now set when the pass has ENVIROMAP_SAMPLER (run spawn6: 1200 faces drawn per
  600 frames; cube 256x256 bound). The effect is subtle at night.
- Road lighting (shader detail 2, Medium/High): cworldrf_v/f port IDI_WORLDREFLECT_FX t4 (normal map, per-pixel
  headlight with HEADLIGHT_SAMPLER, screen-space road reflection MISCMAP1 times wetness, luminance clamp 1.8) for the
  passes with stages MISCMAP1/NORMALMAP/HEADLIGHT_SAMPLER (t0/t2/t3/t4; t1 rain falls back to cworld). TANGENT is
  now a vertex input. shader_detail defaults to game. Free-roam runs: Medium 27.0-27.4 fps (rfmed1/2), High 24.4
  (rfhigh1) vs 25.2 at the vita level (rfhighv). Players with a registry already clamped to level 1 have to pick
  Medium/High again in the Video menu.
- Correction (2026-12-08): the vanilla PC is NOT as dark as v0.6.0 was. Same spawn on Low, PC with LightingFix=0 /
  ConsoleGamma=0 (work/pc_boot/vanilla_spawn1.png): left-half luma PC 33.5, PC + FusionFix 31.8, Vita v0.6.0 21.7, Vita
  with console lighting 27.1; road 37 / 35 / 13 / 25. The mod mostly adds contrast. README, release notes and the
  issue 12 comment that said "as dark as on PC" were corrected on GitHub.
- Random dark car (black reflection): envmap_interval's age rule counted every call of the face views as a draw, but
  the game skips most of them itself (Low: one face a frame). The face the game meant to draw was then skipped for
  good: per run 0, 3 or 6 faces had content (debug_cube_stats, runs cs1-cs3), the car was dark in about two runs of
  three. The age now counts only calls that recorded draws (Device g_drawsIssued): Low all six faces in every run
  (fix1/fix2, ~1 real face a frame), High two faces a frame, all six filled (fixhigh 23.6 fps). Car region luma at the
  spawn 8.3 -> 16.6 (PC 23-24: the rest is mostly the console gamma's dark curve). PC reference: d3dretrace replay of
  work/pctrace/spawn_low.trace (cube faces work/pcretrace/face_*.png; the PC car uses the render-target cube).
- Car techniques: on PC Low most car draws are IDI_CAR_FX t3 (69 draws), t1 for small parts (19). ccar now also does
  t1/t2's doubled reflection and highlights (setting car_specular). t1's pass lists no ENVIROMAP_SAMPLER in our parse
  (environment map stage 255) although its ps_3_0 samples s1: open. Resolved 2026-12-08: that log line was
  IDI_CARNORMALMAP_FX's t1 (the tyres; the log kept one flag per technique number for both car effects). IDI_CAR_FX
  t1 parses DIFFUSEMAP s0 / ENVIROMAP s1 correctly (work/fx car_t1p0_ps CTAB). The tyres' t1 is ps_1_1 without a
  cube and without highlights but got IDI_CAR_FX t1's lowlod highlights: now t1 -> the t3 path, t0 / t2 -> the
  t0 / t2 one; the log names the effect. Not ported: the tyres' t1 lerps to 0.5 * oD0 where the texture alpha is 0. Diagnostics: debug_car_cube (the cube lookup
  alone), debug_cube_stats (mean of each cube face every 300 frames).
- Test pitfall: vita_test.sh without the BUILD argument runs the installed game.bin (here the v0.6.0 release); the
  first preset/envmap comparisons of the day did that and were discarded.

- Race-load crash (menu Quick Race, second race): std::bad_alloc of a 4 MB D3DXLoadSurfaceFromSurface texel buffer
  (1024x1024 RGBA) when the newlib heap had no contiguous 4 MB; v0.6.0 got through by luck (peak 25.6 of ~27 MB).
  Large texel scratch now comes from CDRAM memory blocks (d3dx9_30.cpp ScratchAllocator); 8 Quick Race runs since,
  no crash. A failed operator new logs its size; requests of 1 MB or more log a stack scan (the module loads at an
  offset from the ELF's link address: compare with the logged address of logStackCode).
- PGO re-recorded (work/pgo_1208.profdata: free-roam AI drive, boot race with 3 opponents, menu Quick Race, front
  end; runs pgo2_*). Recording fixes: nfsc.cpp (start-up registration) is not instrumented (the instrumented
  compile ran out of memory), and the profile writer keeps a reserved file handle (with ~68 guest files open the
  .part file could not be created after ~150 s). Same source, Quick Race 420 s, 3 alternating runs each (qab*):
  pgo_040 19.1 / 18.8 / 19.0, pgo_1208 18.6 / 19.6 / 19.4 fps: no measurable difference; pgo_1208 kept (covers the
  new shader paths).
- CS-PGO (tools/build.ps1 -PgoUse X -CsPgoGenerate, build-release-cspgogen; profile work/pgo_1208cs.profdata):
  Quick Race, 3 alternating pairs (qcs*): CS 19.2 / 19.4 / 19.2 vs pgo_1208 19.7 / 19.9 / 20.2 fps: 3 % slower.
  Not used. Hot/cold splitting: lld's script already groups .text.hot / .text.unlikely from the profile;
  -fsplit-machine-functions is not supported for ARMv7 by clang 22.

## Road brightness on Low, vanilla PC match (2026-12-08, after 0.7.0)
- Cause: IDI_WORLDREFLECT_FX (the road on every preset) declares cvVertexPowerBrightness but none of its shaders
  reads it: all techniques use pow(colour, 1.3) * 2. The port took the declared world vector instead: vanilla
  (2.0, 1.0) left the road almost black, console lighting (1.35, 2.0) hid it. Now fixed values (setting
  reflect_fixed_power, default on).
- Evidence: unattended vanilla PC trace (work/pc_vanilla_trace.ps1: SkipFE boot race written into the suspended
  process, apitrace d3d9.dll wrapper in the game folder, FusionFix LightingFix/ConsoleGamma off, Low registry values;
  everything restored) -> work/pctrace/vanilla_low.trace. Step snapshots of the scene pass (d3dretrace -S every 250
  calls) showed the road beside the car drawn by worldreflect t6 (17 draws). On the Vita, debug_tint=NAME:T (new:
  paints one effect / technique green) showed the same road is IDI_WORLDREFLECT_FX.
- Same spawn, luma (road beside the car / road ahead / left half): PC vanilla 34.1 / 61.8 / 27.9 (scene before post)
  and 33.7 / 63.0 / 31.7 (screenshot); Vita without console lighting/gamma before 4.1 / 38.6 / 19.7, now 35.0 / 65.5 /
  33.4 (run fixvan). With the defaults (console lighting + gamma): 20.0 / 49.4 / 26.0 (fixdef; PC FusionFix 26.0 /
  47.4 / 30.1). work/road_fix_compare.png. Free roam 29 fps, no change.
- Also matched to the PC shaders: IDI_WORLDREFLECT_FX's vertex alpha a * a * 3 in cworld_v / cworldhl_v (setting
  reflect_alpha); no visible change at the spawn.
- Unmodded PC frames are brighter than the FusionFix ones (the mod adds contrast): with console_lighting /
  console_gamma off the Vita now looks like the original PC game.
- Brightness slider jump fixed (2026-12-09, user report: "at 50 % it gets lighter, then darker again"): the game's
  ramp at the middle setting is the identity (exponent 1.000), and the present then drew the back buffer straight to
  the display, skipping the blit and with it the console_gamma curve. gxm_device.cpp now takes that shortcut only
  when console_gamma is off too. The ramps themselves are monotonic power curves (exponent 0.50..1.46, logs).

## Quick Race profile, Low (2026-12-08, run qrprof1, release PGO build)
300 s Quick Race with ai_drive, sampler with stacks, first 3200 frames (loading) skipped: 2771 frames, mean 54 ms
(17.8 fps in 3D), fast frames (<= 42 ms) 31 ms, slow (>= 55 ms) 75 ms. The main thread is CPU-bound: waits for
the GPU, the execution lock or sleeps are < 1 ms per frame (wait samples are almost all in loading).
Inclusive ms per frame (mean / fast / slow):
- sim dispatch sub_5612c0 13.7 / 1.3 / 21.7: the fixed 1/60 s steps, ~4 ms each, ~3.3 per drawn frame. Spread over
  many functions (sub_4098a0 3.3, sub_4366c0 3.0, sub_764b10 3.0, sub_42f8e0 2.5, sub_70ad30 2.3 ...): no hotspot.
- view render sub_7311b0 13.1 (frame render sub_699230 12.7; scenery per-view setup sub_7a4ba0 1.0 + section
  lookup sub_7a3290/7a03e0 0.4; render-state setup sub_79afa0 1.6).
- front end / HUD sub_730cb0 -> sub_5f9e40 6.4 (steady): the FEng object tree render sub_5f7000 (recursive)
  5.6, its widget loop sub_571d80 4.3 (obj->vtable[0x34]), text sub_599cc0 1.5 / sub_599370 1.2. 1.8 ms of it is
  in system code (libc). The FE script update sub_5fcdc0 is only 0.8.
- streaming sub_6b68d0 5.0 / 2.5 / 9.2; sub_72eba0 5.4.
- sceKernelUnlockMutex 0.9 under the HUD loop: the execution lock handed to a waiting thread, not overhead.
Levers: (1) a real 30 Hz sim (FusionFix SimRate sites: constructor 764a3f, timescale push 76ad07, fixed frame
time 6b79df plus the step loop copy; sim_hz only covers 3 of them, run 326: 21.0 vs 18.1-19.5 fps) is the only
large one, a gameplay change and a regeneration: user decision; (2) a native FEng tree render (5f7000 / 571d80),
up to ~4 ms, a large exact port; (3) small natives (79afa0, 7a4ba0, 7a03e0), ~0.5-1 ms each.
- 30 Hz sim, completed (2026-12-08, regenerated): the time scale controller (slow-motion jumps) eased with the
  immediate 1/60 at 0076ad07 (run 328's slow jumps): a same-length PATCH now pushes [0x9ebb6c] (1/60 bits unless
  sim_hz is set). With the Sim::Service constants, the step loop's 0x9db360 and 0076ad60 this covers every site
  FusionFix's SimRate changes except the constructor 00764a3f (overwritten each step by 0076ad67) and debug modes.
  No other port changes Carbon's sim rate. Same build, menu Quick Race Low 300 s (ai_drive): sim_hz 60 (qr60) 19.2
  fps in 3D, sim_hz=30 (qr30) 20.8 (+8 %); both races 180-190 s from start to results, no errors. sim_hz stays
  default 60 until the user has driven it (feel, jumps, collisions).
  User test drive (2026-12-09, Quick Race, sim_hz=30): "feels off": throttle response odd, boost too fast (maybe
  the car). Some per-step code still assumes 1/60 (input/throttle smoothing, nitro): not found yet. Stays opt-in,
  default 60; the Vita's cfg is back to 60.
  Checked: the 1/60 constant at 0x9cbc14 (16 uses) converts the real-time tick counters 0xa62f04 / 0xa62ee8
  (advanced by elapsed time * 60, 006a2620 / 006ab7a0), so those stay right at 30 Hz; the 60.0 at 0x9c1a9c in the
  car code (0041xxxx-0044xxxx) is a 60 m distance. The odd throttle/boost is per-step state elsewhere (not found).

## Race profile 2 and small natives (2026-12-09, runs qrprof2, qrcheck, qrnat)
- qrprof2 (current build, sampler): mean frame 58.4 ms; game thread inclusive: sim 14.5, view render 13.9, HUD 6.3,
  streaming 4.7 (section loaders 6b4760/6a9d50 2.9, model fixups 7e6e00 1.3), our runtime < 2 ms in total. The
  unnamed system code ("sceNetCtlInit", 0xdffb....) is 3.6 ms, 1.5 of it under the HUD; it lies in no module the
  sampler lists.
- New natives (regenerated): JDLZ decompressor 0069c5d0 (jdlz_native.cpp, 0.6 ms) and point in polygon 0079b620
  (native_math.cpp, under the track section lookup 007a03e0, 0.5 ms). qrcheck: 40 decompressions and 3000 polygon
  tests identical to the translated bodies (the first check run ran out of native heap copying a 14 MB block:
  checks are now limited to 1 MB). qrnat (same cfg as qr60): 18.6 fps in 3D vs qr60 19.2 and qrcheck 19.2: the gain
  (~1 ms, ~2 %) is below the run-to-run spread of these AI races.
- Left: 79afa0 (render list setup, 1.7 ms, calls five guest functions per entry, no check mode possible), the
  FEng tree (5f7000: a thin walk; the cost is in the per-object vtable calls), 7de460 (2779 instructions).

## AI race GPU/CPU split, draw sorting fixed (2026-12-12, runs gpuskip, skyab, skyab2, spawn_sorted/game)
- GPU per shader group (debug_skip_cycle, one group off per 150 frames, GPU busy per window, AI Quick Race, Low):
  base ~38 ms; without IDI_SKY_FX 24-26 ms (the sky alone ~12-14 ms: four layers of a heavy procedural shader,
  drawn first, two of them blended, so the GPU shaded the whole dome); IDI_WORLD_FX ~-5, VISUALTREATMENT ~-3,
  WORLDNORMALMAP -2..-5, CAR ~-2; FE_MASK (minimap, 161 fans) -3 is within the +-3 ms spread of the windows.
- The draw sort (alpha_draw_order, gxm_render.cpp sortScene) never moved a draw in races: the game draws its world
  with D3DRS_COLORWRITEENABLE 7 and the sort required mask 0xf ("HSR flush transitions 8.9 -> 8.9"). Now: RGB
  written is enough, and draws only move across draws of the same mask. New: sky_draw_order=late (default) holds
  the IDI_SKY_FX draws (LESS/LESSEQUAL depth test) until the first draw that is not opaque and depth-writing, so the
  world drawn after the sky hides those pixels before they are shaded.
- debug_sort_toggle=150 (both sorts on/off every 150 frames, skyab2): race windows 33.9 vs 39.0 ms GPU busy on
  average (-5 ms, -8..-11 in many windows). Spawn screenshots, sorted vs game order: identical except animated
  parts (logo, light trail, wheels).
- CPU: the game thread (~50 ms frames) is the limit now. EA's SND lock 0x00bc9a50 still costs it 4.5-7 ms per frame
  (critsec_trace run qraudio: the audio thread holds it ~1 long hold per 256-sample tick; inside: bank routines,
  skid_big/sml_mb.abk entry 0 at ~760 runs/s = 2 per car per tick, 576 calls into small EA helpers 897ba8, 897bb7,
  8979a4, 89819f, 898014, 89805f, 897fda; inlining them was tried in run 417 and was slower). The race has 7 AI cars.
- The HUD map mesh native (src/nfsc/hud_natives.cpp, 00742df0, check mode native_hud_check): regenerated after
  moving 17.7 GB of old test data to the user's NAS (21 GB free now). hudchk: 300 calls identical to the
  translated body (0 differ). Profiles hudprof_on/off (same build, native_hud on/off, AI Quick Race): 0.84 vs
  1.19 ms per frame (-0.35 ms; the rest is its guest wrapper/draw calls), HUD 3.83 vs 4.04 ms; fps 18.5/18.0 vs
  17.4 (noise). Stays on (default).
- SND lock waits measured again (runs sndwait/sndwait2/polite, timing_log): in race windows the game thread waits
  400-660 times per 10 s, 1.35-2.1 s in total (14-20 % of its time); the audio thread 0xa holds the lock ~3,700
  times per 10 s, 4.7-4.9 s (~48 %), max 10-11 ms. critsec_trace stacks (now 64 words) are mostly stale words; the
  translated callers call the import through a frame-less path, so the waiting game code is not identifiable that
  way.
- Tried and removed: "polite audio" (the audio thread polls until the game thread has stayed out of the lock for
  150 us, at most 1.5 ms late, instead of blocking and getting the mutex handed over between two game calls).
  Toggle A/B every 30 s: slips (game wait < 100 us after its own release) went from ~20 % of the waits to ~0, but
  the waits did not drop (on 420-520 / 1.5-2.1 s vs off 410-660 / 1.35-2.07 s per 10 s), frames per 10 s fell
  (~170 on vs ~195 off) and the audio thread started ticks up to 40-190 ms late (sleepUs wake-ups). Most waits are
  game calls that arrive while a tick runs: only shorter ticks (less work under the lock) help.
- Audio thread profile under the lock (run audprof, sampler_thread=audio, mark 0xa, 67.7 s): engine synthesis
  005373b0 18.9 % self (its inlined 00537310 float->int16 loop ~40 % of that), skid routine bank_a7eb6b92 15.6 %
  (11 KB straight-line, samples spread flat, 576 library calls), mixer 008a25b8 8.6 %, 008adce0 6.4 %, the bank
  helpers 0089819f/00898423/00897fda/... ~15 % together, lockedCall 2.5 % (linear search of the lock-free table).
- **critsec_free_relock** (kernel32.cpp EnterCriticalSection, default on): a waiting guest thread no longer holds
  the section while it re-takes the execution lock (it waits for the owner to leave, takes the execution lock,
  then the section if still free; old order after 4 lost races). Before, the game thread got EA's sound lock and
  then waited for the execution lock held by another guest thread, while the audio thread waited 20-40 ms for the
  sound lock with owner 0x0 (~0.7/s, then a long catch-up tick). Run relock_on: those waits 175-189 -> 6 per run,
  game "cs" blocked 4.3-6.2 -> 3.7 ms per frame, fps 3D 18.7 (race noise). lockedCall: direct-mapped cache of the
  lock-free table (winapp.h m_lockFreeCache).
- **What the game thread waits on in races** (sampler wait naming, run hudprof_on): d3d9_queue_done 65-73 % of its
  waiting samples, the SND lw guest_mutex 20-30 %, ExecutionContext ~7 %. The drains (d3d_defer lines): 1.0-1.95 s
  per 10 s, "native callers". New "d3d_defer: native drains by return address" line (run relock_on): bufferUnlock
  once a frame, 1.1-1.6 s per 10 s (6-9 ms each); beginScene once a frame, ~0.12 ms each. The unlock is an Unlock
  over 128 KB (MaxRecordWords) that cannot be queued: the HUD map mesh locks its whole 160000-byte buffer
  (hud_natives.cpp now locks only the bytes the fill wrote; "Unlock of buffer ... not queued" logs the others).
- With the HUD lock smaller (run hudlock: no unqueued Unlock any more) the same wait moved on: an "ID3DXEffect::
  BeginPass" drain once a frame, 1.0-1.6 s per 10 s. "drains by caller" plus a host-stack dump (runs drainwho,
  drainwho3) showed what it was: drained<Device::DrawPrimitive> under native::sub_742df0, i.e. DrawPrimitive (from
  the bound vertex buffer) was never queued, so the HUD map's ~150 fans waited for the queue to run empty (the
  site name is the stale cpu.ip of the last guest method).
- **DrawPrimitive queued** (d3d9_native.cpp drawPrimitive, OpDrawPrimitive; setting d3d_queue_draw_primitive,
  default on). Run drawprim (AI Quick Race, Low, 240 s): drains waited 28-48 ms per 10 s (was 1.0-1.95 s), 0
  mismatches, 0 errors, fps 3D 21.0 (18.7-19.3 in relock_on/hudlock/drainwho), minimap and HUD correct in the race
  shots. The game thread no longer waits for the queue in races; the queue thread runs 3.3-4.1 s per 10 s. GPU busy
  is now 39-49 ms per frame in many windows (perf lines), close to the frame time. A d3d_frame_ahead option (the
  queue thread opens frames itself) was written and removed untested: the BeginScene drain is ~0.1 ms.

## Other ports again, half-precision shaders, sound lock (2026-12-13)

- Other Vita ports checked (GitHub, newest): NFSUG2_VITA 0.9.7 and UG1VITA 1.0.2 ship half-precision fragment
  programs by default (UG2 0.9.2 "UG1VITA renderer port"); NFSCVITA (NDRWhun) has nothing new since 12-05; the Most
  Wanted Vita ports (germanalvarez15/nfsmw-vita and its performance patch) are PS2 recompilations without source,
  valentinorzusa/NFSCVita-PS2 only boots to the logo. NFSCVITA's audio_parallel (EAXSound::Update on a thread of its
  own, holding the sound lock once per update) is the one idea that bears on the sound lock (default off there).
- **shader_precision=half** (default full): _half variants of cworld_f, cparticle_f, ccar_f, cworldhl_f, cworldrf_f
  (colour maths in half, texture coordinates and positions float; macros inline in each .cg because the Vita
  compiler gets no include files). Runs half_chal_* / half_qr_* (same build, 240 s, work/half_ab.sh): canyon
  challenge 27.8 vs 27.2 fps, GPU busy 36.7 (7 timed windows) vs 33.0 ms (17); AI Quick Race 20.9 vs 19.4 fps, GPU
  31.6 vs 31.0 ms. No measurable gain (the AI race is CPU-bound; the canyon GPU time hardly moves): reverted (patch and binaries
  kept in work/half_shaders.diff, work/half_gxp/). csky_f
  (12-14 ms of GPU in canyon races) cannot go half (positions up to ~6e4).
- The sound lock: see docs/OVERLAP-PLAN.md "The sound lock". src/nfsc/sound_update.cpp (overrides 0x521FE0
  EAXSound::Update, 0x8CF74B SNDlock) measures the game thread's waits by frame part ("sound_lock:" line with
  timing_log); its audio_update_lock experiment (the SND lock held across the update) hung the game and is gone.

## Performance pass (2026-12-14)

- Guest heap block map without host allocations (heap.cpp BlockMap, 684a778): host malloc/free ~2 ms -> ~0.01 ms
  per race frame.
- sim_hz < 60 scales the EngineRacer RPM sync gain 0x00a63884 (684a778); sim_hz=30: AI Quick Race 22.7 vs 19.8 fps.
  Driving feel test by the user pending.
- Native XA ADPCM block decode 0x536c40 and its int16 reader 0x537310 (audio_xa.cpp, audio_xa_native): bit for bit
  the translated bodies (audio_kernel_check: 300 + 50,000 blocks, every sample compared, 0 differences); EA audio
  thread busy 54 -> 51 %, race fps unchanged (21.4-21.5 vs 21.8): the game thread's sound lock waits stay.
- Bank code storeState no longer materializes lazy flags (banknative.h; materialize was 6 % of the audio thread).
- frame_parts=on: per-call timing of MainLoop (docs/OVERLAP-PLAN.md).
- display_thread=overlap: overlap step 4 (docs/OVERLAP-PLAN.md), with Windows mutexes owned by thread block.
- Game thread profile (work/samples_prof2.bin): flat; ~8.7 % in system modules (addresses 0xdff8..., 0xe000...:
  kernel and GXM calls), no single guest function above 1.5 %.

## Opponents, Medium, car highlights (2026-12-15)

- sim_hz default 30 (user's drive test: "feels right").
- Medium car glare (user: yellow on the rear left): Medium/High draw the car body with IDI_CAR_FX technique 2 (three
  highlights). Runs y_low / y_norefl (car_reflections=off) / y_sdvita (shader_detail=vita): only detail 2 shows it,
  not the cube. car_t2p0_ps (work/sm_dis.py) takes direction i = register c0+i (a column of the stored matrix) and
  colour i = (c3.i, c4.i, c5.i) (a row); ccar_v had both the other way round. d3dx9_fx.cpp transposes both 3x3 blocks
  (setting car_light_transpose, default on). Run y_fix: no glare.
- AI Quick Race at Medium (opp_med, sampler): the GPU is busy all frame (gpu 60-67 ms vs 47 ms frames); Low (opp_low)
  23.2 fps, CPU-bound. EAXSound::Update waits 4-17 ms per frame for EA's SND lock with 7 opponents (their skid bank
  routines in the mixer tick). Sim per step ~6.5 ms with opponents (spread over the physics, no hot spot).
- sound_thread A/B (AI Quick Race, Low, 240 s, runs st_* / sp_*): in races the worker runs, but at the game's
  priority on core 1 the render thread starves it (game waits ~20 ms at the next flush). Core 2 (beside the EA
  mixer): 19 fps. Core 1, new setting sound_priority=64: 24.8 25.1 25.6 22.9 24.4 vs off 24.1 23.8 24.2 25.0 24.2:
  noise. Priority 40 is illegal on the Vita (0x80028023 = illegal priority, fatal at the first race; those runs'
  "26 fps" were menu windows). sound_priority is now clamped to 64-191. sound_thread stays off.

## Ideas from NFSUG2_VITA (danos-x5, v0.8.1, released 2026-11-16; MIT; read-only copy in refs/NFSUG2_VITA)
Another UG1VITA fork, for Underground 2, with the full career playable at ~30 fps. Same runtime layout as ours
(src/lib, src/platform), so its pieces port with little change. Worth taking, in order of use to us now:
- **Direct boot** (src/ug2/boot.cpp, `boot_race` / `boot_mode`): skips the front end into a race (AI-driven).
  For us: a cfg switch that starts the career/a race without the user pressing Start Career every run.
- **Shaders**: no run-time bytecode translator. 11 hand-written Cg program pairs (shaders/*.cg: world, car,
  reflect, headlight, sky, filter, screen, ff), compiled *on the Vita* with libshacccg in a shader-compile mode
  and fetched over FTP (tools/shadercomp/vita_compile.py), shipped as shaders/gxp/. tools/fx/fxtable.py reads
  the exe's 23 compiled effects and writes a table mapping their passes to those programs, failing on anything
  it does not model. Cheaper than our planned translator; Carbon has 30 effects, many shared with UG2's
  families. Decide before starting milestone 3's translator.
- **Movies** (src/ug2/movies.cpp, tools/vita/movies_convert.py): replaces the VP6 codec's frame decode with
  frames from an H.264 .mp4 next to each .vp6 (Vita hardware decoder); the game's demuxer, clock and audio stay.
  Carbon uses the same EA VP6 codec: would let skip_movies default to off.
- **Performance**: PGO profile from Vita runs (pgo/README.md, ~3 % plus far fewer long frames), CapUnlocker for
  the 4th core, audio_defer (SND tick hook on a callback thread so the mixer does not wait for the execution
  lock), a 30 fps lock, scenery small-object cull / distant LOD settings (scenery.h), hitch log (hitch.cpp).
- Comfort: widescreen (widescreen.cpp), rear-touch bindings (padbind.cpp), front touch as mouse, Vita IME text
  entry, LiveArea art made from the user's game files (tools/vita/livearea_art.py).
- Their generator runs in ~5 min for SPEED2.EXE (ours ~60 min for a much larger NFSC.exe): worth comparing
  tools/recompiler/generate.py and games/ug2.py (per-game table module) with ours later.

## Before a release
- Remove the clock setting in `src/nfsc/main.cpp` (cpu_clock, default 444 MHz; added for bring-up because PSVshell
  cannot be used before the game starts), so players tune clocks with PSVshell as usual. Check whether the bus/GPU
  clock calls inherited from UG1VITA also need to go.

## Risks (updated with evidence)
- Memory is the biggest one: 12 MB guest image + translated code + Carbon's pools vs ~365 MB user RAM.
- Performance: UG1VITA already dips below 30 fps with Underground; Carbon is heavier.
- Shaders: 30 effects by hand. The GXP compiler (psp2cgc) is not freely distributable; UG1VITA ships compiled GXP.
  Alternative: compile Cg on the device at first start with libshacccg.suprx (what vitaGL ports do).

## Simulation step profile and float x87 test (2026-12-17)
- Quick Race profile (run qrsim, sampler_stack, 1764 race frames, mean 52 ms): the sim flush 0x5612c0 is 14.7 ms per
  frame on the game thread (two flushes, step dispatch 0x767870 10.8 ms, 0x561070 3.5 ms) and runs before the display
  call starts, so it is on the critical path. It is flat: self time 13.6 ms over ~2000 functions, the top 20 3.6 ms,
  the top 50 5.8 ms (largest self: collision 0x7e83e0 0.47, 0x605910 0.28, 0x8088e0 0.26, road nav 0x7f9570 0.25,
  0x813290 0.22). tools/samples_stack.py --self lists self time ("self NAME" rows).
- x87 values as float instead of double (include/fpu.h typedef, CreateDevice without FPU_PRESERVE = 24-bit on PC):
  Quick Races float / double 23.3 / 23.6 / 23.7 / 22.6 fps, no errors: no gain, reverted.
- Fewer steps per frame is the lever that worked: sim_adaptive_ms=50 +0.8 fps (opt-in, needs a drive test).
- Timeline (2026-12-17, tl1, Quick Race, 44 ms frames): critical path = sim 12 + FE 1.4 + display call 20 ms;
  the game thread waits ~16.6 ms for the display call, SND lock waits 5.3 ms (11.9 in slow frames), GPU busy 29 ms.
- Display thread profile (dprof, sampler_thread=display, --under displayEntry): main view 0x72eba0 61 % (0x72e5b0
  52 %), HUD / FEng layer 0x730cb0 34 % (0x5f9e40 -> widget loop 0x571d80 27 %), so ~6.5 ms of the 20 ms call is
  the HUD. Flat self time again (top: lockedCall 1.2 %, 0x729320 1.1 %). Lever: the HUD layer on a third thread
  beside the main view (its own command stream, merged after the 3D), or a native FEng tree render.
- sim_adaptive_ms=50 drive test by the user (2026-12-18): felt possibly worse, and the throttle at the race start
  only went up a little (engine free-rev at the start line with ~44 ms steps); 25.4 vs 27.5 fps 3D on the user's
  normal drive. Stays off (default 0); not mentioned in release notes.
- Movie fps (user 2026-12-18: converted .mp4 movies jump between 10 and 20 fps). The hardware decode is 11 ms and
  unlocked; the movie thread 0055acd0 (decode 0057f380, texture LockRect [+0x4c], YUV->RGB 0057dff0, UnlockRect
  [+0x50]) held the execution lock for the colour conversion (~11 ms a slow frame) and the 2 MB texture upload
  (~12 ms, memcpy into GPU memory). Both now run unlocked: movie_convert_unlocked (movies.cpp) and
  texture_upload_unlocked (level-0 rewrites >= 1 MB, d3d9_resources.cpp), both default on. Intro, frames per 10 s
  during psa_nikki: 193-206 before, 220-229 with the first, 249-255 with both (runs mu_*, tu_*); free roam 29.7, no
  errors. Left: helper threads still hold the lock ~15 ms a movie frame (to find: guest demux/audio on 0055acd0?).
  Timeline: timeline_start=boot records from the start; Sleep spans (KindSleep, requested ms + caller).
- Movie start (user 2026-12-18: the second intro movie is choppy at its start): opening the .mp4 and the hardware
  decoder takes 200-500 ms at the movie's first picture (runs mo_*: about 0.75 s without a new picture). Opening
  it without the execution lock: no change (the front end waits for the picture). Opening it ahead on a helper
  thread when the game opens the .vp6 cut the wait to ~30 ms (runs mp_1, mq_1) but crashed twice right after the
  second intro movie, as the third one's decoder thread started; not kept. To look at: the crash dumps, or open
  ahead without a second thread (e.g. on the movie thread before its buffering).

## HUD ahead: the race HUD beside the 3D view (2026-12-22)
- The game thread draws the race HUD while it would wait for the display call; the display thread splices the records in
  at the HUD's place (setting hud_ahead, on by default; docs/HUD-AHEAD-PLAN.md has the design, reviews and runs).
  Needed with it: display_priority 64 and render_priority 65 on core 1.
- Against v0.8.9 (Quick Race, bot at 2x power, 3 runs each, PGO builds, 30 cap): 26.9 -> 28.0 fps (+4 %); at the 60 cap
  28.2 (one run) against 28.3: no gain. frame_rate stays 30. Free roam at the 60 cap 33.4 fps, pursuit 26.8, career
  28.0 (25 min, 7 races). 0 errors, 0 differing HUDs in all.
- The recompiler changed (relocation group 5): PGO profile work/pgo_1222.profdata, older ones do not fit.
- Battery in the log ("stall: watchdog" line, "power:" lines). 2026-12-22: 85 -> 73 % in 24 min of career with the
  charger reported as connected; a possible reason for the unattended shutdowns, not proven.

## Where the race frame waits now (2026-12-22, v0.9.0 code)
- The SND lock 0x00bc9a50 is not a lever: ~3.6 of the game thread's ~3.9 ms per frame of waits are in EAXSound::Update,
  beside the display call (hidden); 0.24 ms are in the event flushes (runs cmp_new1-3). The waits only reach the
  critical path in slow frames, when the update outlasts the display call.
- Execution lock, a priority inversion: after about every fourth display call the game thread waited 10-27 ms for the
  lock. Helper threads (core 3, priority 96) take it for short calls; the Direct3D queue thread (70) and the command
  list worker (80) on that core preempt them inside, or the kernel hands them the lock while they cannot run.
  Fix tried (lock_boost: the waiting game thread raises the owner, sceKernelGetMutexInfo, to priority 64 until it has the
  lock): waits 1100 -> 100-250 ms per 10 s.
- FPS: no gain. Same PGO build, 3 Quick Races each, 240 s, alternating: on 28.1 28.0 27.8 (mean 28.0), off 28.7 28.0
  27.5 (28.1). The time comes back as waits for the graphics side: relock 3.3 -> 0.8 ms per frame, frame slot waits 3.6
  -> 4.8, drains 2.8 -> 3.6, display call 17.5 -> 19.4. Taken out again, kept as work/lock_boost.patch.
- GPU or CPU: not settled. perf's "gpu busy" is only known for frames the display had to wait for (0 % of them in a light
  scene, ~30 % in race windows at 29+ fps, ~80 % under 28.5 fps, there ~32 ms), so its mean says nothing about the other
  frames. With the 60 cap about half the race windows have the GPU busy ~33 ms, the others wait for the CPU at 25-27 ms.
  New dev setting gpu_time=on (gxm/gpu_time.cpp, with timing_log): vertex and fragment time of every scene of every
  frame from GPU notifications; also per effect group with debug_skip_cycle (work/gt_run.sh).
- tools for this: work/tl_gap.py (what fills the time between two display calls), tl_tail.py, tl_d3d.py, lb_ab.sh.

## Races with cars around, GPU time per scene (2026-12-22 afternoon)
- CORRECTION: the "race" fps before this section with bot_power=2 (v0.8.9 26.9 / v0.9.0 28.0, lock_boost pairs) never
  recorded how close the other cars were, and their windows ran into the results screen. In the one such run looked at
  (gab_new1) the bot and its crew car led, the others 10-15 s behind. Among the other cars (bot_power=1, with the new
  graphics steps below): 25.2, 25.4, 25.7 fps, slowest 10 s 20-22 (runs near_std, trk1, trk2).
- race_pack_log=on (race_cars.cpp): "race_pack:" every 10 s (distances) and "race_order:" every 5 s (rank, percent of the
  race and distance of every racer; checked against the HUD's list). bot_pack=on: engine power between x1 and bot_power
  by the gap (not tested yet). work/valid_race.py LOG gives fps only for a usable race.
- Open: the 8th racer of the Quick Race never has a car (record without a vehicle handle, 0.0 % all race; trk1, trk2).
- gpu_time=on, race gt_race1: fragment 28.7 ms per frame = 3D view 14.7, final step to 960x544 5.0, visual treatment +
  HUD 4.4, car reflection face 2.7; vertex 13.7; GPU busy 85 % of the time. Standing at the start line, effects off in
  turn: sky 3.7 ms, visual treatment 4.4, cars 2.2.
- Final step: its curve from a 256-entry table (blitlut_f, blit_table=on; default OFF): 29 -> 13 instructions, 5.0 -> 2.8 ms, at most 1
  of 255 steps off. Visual treatment: LUT atlas with repeated edges (cvtlut_f, vt_padded_lut=on; default OFF): 39 -> 21 instructions,
  4.5 -> 3.0 ms; colours equal in an offline model (0.003 of 255), NOT yet compared on the device (the first
  comparison had two different player cars). Gain in fps among other cars: runs gfx_*.
- Pairs among the other cars (runs gfx_*, build gt6, bot_power=1, blit_table + vt_padded_lut on / off, alternating,
  every race checked on screen and valid): on 26.9 26.8 26.5, off 26.5 25.0 26.4 fps. Per 10 s window with the cars
  within 100 m as a covariate (work/pair_stats.py): each car costs 0.70 +- 0.15 fps; on against off +0.37 +- 0.47 fps:
  NO measurable gain (the race is the unit: three pairs cannot resolve less than ~1 fps).
- Two windows under 17 fps (gfx_old2, gfx_old3) each held one freeze of 2.6 / 2.8 s at race second ~10, close to a
  timed screenshot (1.5 MB BMP to the card) while a section was loading (one with a 2.5 s load slice and a buffer-heap
  grow). The 4.7 MB streaming read at every race start takes 0.6-1.0 s but is off the game thread (longest frame nearby
  under 0.25 s in the 8 other runs). Screenshot as the cause: likely, not proven; measured races now take two
  screenshots after race second ~40 (work/near.sh). Without those two windows: off 26.4 (26.5 25.7 27.1), on 26.7 fps;
  slowest quarter of the windows 23.9 in both. Published correction (commit 57955ed, v0.9.0 release text): "about 26 fps
  on Low among other cars, about 24 in the slowest stretches".
- Picture check (work/pic.sh, pic_cmp.py: free roam, the game's message over a standing scene): the same settings twice
  (pic_base, pic_base2) give 100 % identical pictures. Each new step alone gives a picture with the car's brake lights
  dark and other small differences against base (max 88 of 255), and those two agree with each other within 2 (92.5 %
  equal, 7.5 % off by 1): the settings move the frame timing by 1-2 frames (frames presented 136 / 138 / 137 at the same
  tick), so the message freezes the scene in another state. With the lights lit in both (after the message), the tail
  light pixel is (130, 44, 50) with the old and the new LUT. So: no fault found, but old against new in one identical
  scene is NOT shown yet; that needs an A/B switch inside one run. (First read as a LUT fault, then as "the reference had
  the lights on by chance": both said before the control was in.)

## Among other cars the slow stretches are CPU-bound: the lock fix pays there (2026-12-22 evening)
- Diagnostic race among the other cars (diag1: gpu_time + timeline, build gt8 = v0.9.0 graphics): 12 race windows, fps
  25 27 30 20 26 24 21 26 26 23 27 26 with the GPU busy 96 87 100 58 100 91 65 69 72 78 91 80 % of the time: the slowest
  windows have the GPU idle a third of the time. Timeline (26.0 fps): cycle 38.5 ms = display call 16.7 + gap 21.8 (sim
  flush 10.1, SND lock wait 2.6, drains 1.8, waits for the execution lock after the call's end 2.7, streaming 1.4, FE
  1.3). The earlier "lock_boost: no gain" (28.0 vs 28.1) came from races the bot led alone, near the cap and GPU-bound.
- lock_boost back in the tree (work/lock_boost.patch; default on). Five pairs among the other cars, same build gt9,
  lock_boost on / off alternating, every race checked on screen and valid (work/pairs.sh, runs lbt_*):
  on 27.1 28.3 27.6 27.3 27.3 (mean 27.5), off 27.1 25.5 26.9 26.6 26.7 (mean 26.6) fps (all race windows); pairs +0.0
  +2.8 +0.8 +0.6 +0.6 = +1.0 +- 0.5 with the race as the unit, +0.5 without pair 2 (its "on" race had the bot far behind,
  2.1 cars near). With cars within 100 m and cars in front as covariates: +1.2 +- 0.2 (10 races), +1.3 +- 0.3 (140
  windows; 0.65 fps per car near, 0.27 per car in front). The "on" races had MORE cars in front (4.1 against 2.9: the bot
  placed worse, 5.6th against 4.0th at 60 s, not significant; its pace from 60 to 120 s was the same, 41.5 against 42.1 %
  of the race). To say: +0.5 to +1 fps, never worse. The game thread's waits for the lock: ~290 against ~1040 ms
  per 10 s. 0 errors, 0 differing HUDs. Audio underruns during the race per run: on 78 14 20 49 17, off 28 44 18 55 7 (no
  clear difference); the sound service's waits of 20 ms+ for the SND lock: on 54-99, off 36-72 per run (more with the
  fix: to listen to). Not soaked yet (career run) and not in a release.
- Timeline with the fix on (diag2, 27.9 fps, 3.1 cars near): cycle 35.9 ms = display call 17.4 + gap 18.5 (sim flush 9.7,
  drain waits 2.6, SND lock 1.3, FE 1.3, streaming 1.3; waits for the lock after the call's end 0.3, was 2.7). Slow
  windows still have the GPU idle (20 fps at 59-61 % busy). Next lever: the drain waits (the game thread's
  CreateIndexBuffer / CreateTexture while streaming: work/window_buffers.patch, needs a hand port), then the SND lock.
- window_buffers (the solid loader's buffer calls without waiting for the display call; work/window_buffers_full_1222.patch
  holds it complete, display part ported by hand; not in the tree). Five pairs among the other cars on build gt10, lock_boost
  on in both (runs lbw_*): on 27.9 28.1 27.4 28.0 28.3 (mean 27.95), off 27.3 28.2 27.9 28.1 27.3 (27.75) fps; pairs +0.6
  -0.1 -0.5 -0.1 +1.0 = +0.2 +- 0.3; with both traffic covariates +0.4 +- 0.3: NOT measurable. It does what it should
  (~7200 buffers per race without waiting, drain waits 560 against 1040 ms per 10 s, 0 errors, 0 differing HUDs), but
  the frame is not shorter: the game thread then waits longer for the display call. Left out.
- Battery 2026-12-22 evening: 47 % "on the charger" at 19:50, 35 % "on battery" at 20:05 with the game closed in between;
  the charger state changed four times today (charging / on the charger / on battery).
- Career run with lock_boost (lsoak, build gt9): 5 different races fine, then "dynamic_call: address 0" and a hang after the
  bot's 5th JumpToSafeHouse (20 min). Core dump (work/dumps/lsoak.psp2dmp, work/dump_host_stack.py names host stacks):
  display thread in 699230 -> 7311b0 -> 72eba0 -> 72e5b0 -> 79d6a0 -> 79d5a0 -> 798db0 -> 722090 calling through
  [0xab0ba4] = 0 at 0x722269; game thread in botFrame -> 64b800 -> 6715d0 -> 66e300 -> 6b7890 -> 7311b0, waiting at its
  first Direct3D call. The loading pump 6b7890 calls FEManager::Update, then renders the frame itself (7311b0); called by
  the bot at depth 0, its FEManager::Update started an overlapped display call of the same frame. The game's own uses
  of the pump are nested in a frame part (depth >= 1: no start), so this is the test bot's fault, not lock_boost and not
  a player-facing path. Fix: display::holdStarts around the bot's guest calls (main.cpp botFrame). 30+ such jumps in
  earlier soaks did not crash: the window is narrow.
- Career run again with the bot fix (lsoak2, build gt13, lock_boost on): 25 min, 7 different races, 7 JumpToSafeHouse, 0
  errors, 28.6 fps, 0 differing HUDs.
- debug_ab=lut|blit|both (development): the other path of a graphics step in every second run of 150 frames (the switch
  75 frames before each screenshot frame), for old against new in ONE run. Standing at the start line with the handbrake
  held (work/ab_pic.sh, ab_cmp.py, ab_noise.py), ~50,000 distinct colours up to 244: colour grading (vt_padded_lut) 99.0 %
  of the standing pixels identical, 0.8 % off by 1, 0.08 % by 3 or more (the scene itself, same state 300 frames apart:
  2.6 %); final step from the table (blit_table) 90.7 % identical, 8.3 % off by 1, 0.8 % by 3 or more (scene itself 1.2 %).
  Both as designed. (A cross-run comparison cannot show this: any setting shifts the frame timing.)
- The two GPU steps again, now with lock_boost on in both arms (runs gfy_*, build gt14, five pairs among the other cars):
  on 28.0 28.6 28.5 27.9 27.8 (mean 28.2), off 27.5 26.7 26.9 27.4 27.2 (27.2) fps; pairs +0.5 +1.9 +1.6 +0.4 +0.6 = +1.0
  +- 0.3; with both traffic covariates +0.85 +- 0.29 (10 races), +0.75 +- 0.27 (140 windows); slowest quarter 25.1 against
  23.7. With the lock waits gone, the GPU side shows: the slowest cycles hold 13-17 ms of frame slot wait. Both steps on
  by default now (build gt15).
- A system dump (psp2core-SceKernelProcess) was written on the Vita at 23:08 between two test runs; for ~4 min the game
  did not launch and one FTP read failed, then it worked again. Cause unknown.
- Career run with everything on (asoak, build gt15: lock_boost, blit_table, vt_padded_lut): 25 min, 7 different races
  loaded, 6 JumpToSafeHouse, 0 crash lines, 0 differing HUDs; the only error lines are the start-screen movie's "frame 192
  did not decode" (also in older logs, to look at). Among other cars against v0.9.0's code: ~26.4 -> ~28.2 fps (series
  gfx_* off arm and gfy_* on arm; not one paired series), slowest quarter of the windows ~23.9 -> ~25.1.
- The 8th racer of the Quick Race (run rec1, "race_record" lines of race_pack_log): 8 records; record 7 is an ordinary
  opponent (kind +0x30 = 0; 1 = the player, 4 = the crew car) with vehicle handle 0 from race second 0, while the handle
  table holds exactly 7 vehicles then. So its car is never created (not removed later). Racers are registered by
  0x624f80 / 0x6250d0 (record +0 = [simable + 8]), called from 0x651040 (<- 0x65dfd1, player / crew path) and 0x6510c0
  (<- 0x668d63, opponents). Each race loads 3-4 opponent car models for 5 opponent cars. No error or memory line at the
  race load.
- The 8th racer, cause (2026-12-23, runs rec2-rec8, builds gt17-gt20): the game's car memory budget. The race set-up
  0x668a10 adds the opponents' records (0x6475f0) and then creates each car in 0x6298c0 (record = this): RideInfo on the
  stack (the "usage 2" set-up of race_lod_trace), then the vehicle factory 0x41f920("PVehicle") -> creator 0x6daa80.
  The creator gives up without a message at several checks; the one that fires is 0x6d86f0: counted car memory (0x6d41d0:
  every vehicle in the list 0xa9e728 counts its car's size [+0x1a8], shared kinds once) plus the new car against the
  capacity 0x7b11e0 = [0xb77084], the car sub-pool (stream_subpool_kb; a real block the car loader 0x7e4910 takes from
  the streaming pool, pool id [0xa7974c]). A car's size is a flat figure per class from the table 0xa77440 (0x7b1240;
  KB at +0x10): Player / Racing / SplitScreen 6397, RacingLite 1600, Cop 1023; traffic = 15 KB + its file size (~720-870
  KB, once per model). 7 racers = 44779 KB fit the Vita's 46000 KB, the 8th (51176) does not: no car, record stays with
  handle 0. Only ~1.2 MB are left for traffic then: one traffic model per race. Not the rigid-body limit (0x761270,
  64 bodies): 7 in use at that moment. Log lines "car_budget:" and "bodies" (race_pack_log / race_lod_trace).
  Control: stream_subpool_kb=65000 (PC's value; stream_track_kb=45000 to keep the total): 8 records with a car in 3 of 3
  runs (rec4, rec6, rec8), 7 in 5 of 5 runs at 46000. PC: 65000 >= 51176 by the code (the PC run through the SkipFE
  start has no racer list, so no measured comparison).
  Really used in the sub-pool (free list of the pool) with the bot's low-tier cars: ~13.5 MB for 7 racers / 4 models
  (rec7), ~15.5 MB for 8 racers / 4 models (rec8): the count is far above the use here. Top-tier cars not measured yet:
  the note in main.cpp (run 299) has ~10 MB per car and a race load that waits forever when the pool is short.
  Tier 3 (profile 2, the finished career: the Quick Race starts on a tier 3 Camaro; QR_PROFILE=2 in work/near.sh,
  bot_qr_filter=0 for a circuit, without it the list opened on a solo checkpoint race: run top1, seen in the picture):
  run top2 (53000 / track 57000 + 6000): 8 racers with a car, counted 51176 KB, really used ~14.4 MB (free 38633 of
  53000; 4 models), 0 errors, valid at 27.2 fps. Control top3 at the old sizes: 7 cars ("without a car: BAKER"),
  ~14.9 MB used. (Measured at the race start with a Camaro field; not the peak during the load, and not the exotics of
  issue #1, whose ~10 MB per car note is therefore not refuted.)
  The line "d3d9: guest memory exhausted, ~2200 kept texture levels (12 MB) dropped" (the kept-texture fallback at the
  race load) is in top2 AND top3, in rec5 (old sizes) and rec9 (new), not in rec2/3/7 (old) or rec4/6/8 (65000 /
  51000): not tied to the eighth car.
  The game's own "lite" racers: 0x668af3 sets a flag when the race has more than 6 opponents; then every opponent's
  record +0x40 is 1 (0x669853), the creator gets flag 0x20, the size is the RacingLite row (1600 KB) and no crew car
  is made (0x668e08). The Quick Race here has 6 opponents plus the crew car: full-size racers.
  Fix (build gt21, not committed yet): defaults stream_subpool_kb 46000 -> 53000 (8 racers 51176 + two traffic
  models), stream_track_kb 64000 -> 57000 (+6000 with DMR = 63000): the pool's total is unchanged. A track part set by
  hand keeps the cars' default within the old total; city_packs=off keeps 46000 / 46000. Settings table and README
  follow. The other way (lower the 6397 in the table 0x00a77440 with a write at boot, no memory moved) was left: the
  count is the only thing that keeps the loader from running out of real room, and that case is a race load that
  never ends. Run rec9 (defaults, profile 1): 8 cars, 0 errors, valid at 27.4 fps, 36.7 of 53 MB of the car part free.
  Career run on the new sizes (psoak, build gt21, 25 min, career3 cfg): 0 errors, 0 crash lines, no "track_stream: out
  of track pool memory" line, 28.4 fps in 3D (asoak 28.x), 7 races loaded. By the race_order lines every one of its six
  8-racer races has eight cars; the run at the old sizes (asoak) has one racer without a car in 4 of 4 such races (its
  12-racer race, the game's lite racers, has all). Kept-texture fallback lines: 25 (asoak 20, lsoak2 18; other races).
  The "race_record" / "car_budget" lines come once per race status address, so mostly for a run's first race only.
  Speed, new sizes (8 cars) against old (7 cars), three pairs among the other cars (runs epr_*, build gt21, all six
  valid): new 27.2 27.9 27.2 (27.46), old 26.1 27.7 28.5 (27.45) fps; pairs +1.1 +0.2 -1.3 = +0.0 +- 0.7: not
  measurable at that width (the covariate figures are left out: "cars near" would absorb the extra car itself);
  slowest quarter 24.9 / 24.3.
  Kept-texture fallback: 2 of 3 races in each arm. 0 errors in all six. Old arm: "without a car" in 3 of 3, new: 0 of 3.
  Closing checks: no "memory: guest exhausted" report, no "track_stream: out of track pool memory" and no "city_packs:
  no room" line in psoak, asoak, lsoak2, the six epr races, rec9 and top2; 7 city section loads and 20 large heap
  blocks in each of the three career runs. psoak's "7 races loaded, 6 different" is the watcher counting race
  parameter addresses: one address came twice (races 3 and 5), the bot won both. Free-roam city run on the new sizes
  (froam8, 240 s, the release test's settings): 29.9 fps in 3D, 0 errors, none of the lines above, pictures normal.
  Open: the peak during a race load with the heaviest cars; a longer free-roam drive across the city at 63 MB.
  A settings file with a hand-set track part of 58000 or more keeps the old 46000 for cars (seven racers), while the
  start-up screen shows the default 53000: the log line has the real value.
- **Track part at 63 MB: what it has to hold (2026-12-23 morning, commit b6beb0a = the new sizes; not finished).**
  Last night's runs at 63 MB never entered the district that ran short at 52 MB: none of psoak, epr_*, rec9, top2,
  froam8 read section B41 (241) or B44 (244). Old logs at 52 MB (12-19 / 12-20, before the city loaded in pieces)
  dropped 17-22 MB of needed sections 181-190 / 244-261 in ONE district (a casino-district circuit: vita_gear1 3rd
  career race, vita_challenge_medium_1219 9th race; B41 alone in free roam, vita_psoak4_1); at 70 MB msoak3 and hsoak1
  read B41 five times each without a drop.
  - The game's own tables (TRACKS/L5RA.BUN; work/sections_static.py): 0x34110 = 962 streamed sections of 0x5c bytes
    (name, number +8, file offset +0x14, size +0x18, perm size +0x20 = what stays after the load, centre +0x28,
    radius +0x30); 0x34153 = 572 drivable sections with their visible lists; 0x34155 = 94 loading sections (0x4c:
    name +8, drivable numbers +0x1a, extra numbers +0x3c); 0x34152 = boundary polygons (number +8, point count +0xa,
    box +0x18, centre +0x28, points +0x30). Every streamed section is in some visible list except X0 / Y0 / Z0
    (2400 / 2500 / 2600: 13.5 MB that stay for the whole track). A logged position (sim x, up, z) is the tables'
    (z, -x): 59 of 59 logged positions fall inside a drivable polygon.
  - Model, NOT proven: resident = 13.5 MB + the perm sizes of everything visible from the drivable section (with its
    loading section). Heaviest section 206: 39.8 MB by perm sizes, 54.6 MB by full sizes; median 26 MB. Two mutually
    visible sections together: at most 51.8 MB by perm sizes (209 + 218), 73.5 MB by full sizes. The ten heaviest
    are all 2xx / 1xx / 3xx: the district of the old drops. What the old drop lines say: each names sections that
    only ONE drivable section sees together (206, 218 or 201, the three heaviest), and the amounts fit two sections'
    sets at full size against the 52000 KB part (206 + 221: 69737 - 52000 + 16 = 17753 KB; the line says 17758 KB;
    209 + 218: 21487 against 22609). But the 32 MB runs (PGO recording) dropped only 1-5 MB where that rule would
    drop far more, so the rule is not "everything wanted at full size" in general: unknown whether loaded sections
    count at their perm size and only waiting ones at full size. Until the device says otherwise, "63 MB is enough
    there" is NOT shown, by model or by run. If the full-size reading holds, 63 MB drops about 7 MB more in that
    district than 70 MB does (which would itself drop a little at 209 + 218).
  - The streamer's own arithmetic (007a7060): unload what is loaded and not wanted (lowest priority +0x38 first),
    then while "still to load (0079ea00) + 0x4000 > free of pool 7 (004750c0(7))": give up one wanted section (007a2b30
    picks, 007a2a90 adds its full size [+0x18] to [+0x210] and the count [+0x214]); at the end [+0x208] = free - still
    to load - given up + what it could still unload. Pool 7 is not in the pool table 0xa84c20 but an override entry
    ([0xa84b24 + 7 * 16]: +8 base, +0xc size, +0x18 the free call). Not read to the end (0079ea00, 007a2700).
  - CORRECTION: run tour1's "streaming pool" figures (33.7 MB lowest free) were the CAR part: pool [0xa7974c] is the
    cars' pool (never above 53000 KB free, the same numbers as last night's car_budget lines). tour1 says nothing
    about the track part. What it does show: Quick Race circuit 1 of profile 2, 8 cars, five races: the cars use at
    most 19.3 of the 53 MB, 0 dropped sections, 0 fallback lines, 27-28 fps.
  - Tools (dev, main.cpp, NOT committed): pool_log=N prints "pool_log: car pool" (read every frame, lowest between
    two lines; with the streamer's [+0x734], [+0x738], not-loaded count and its own room figure [+0x208]) and
    "pool_log: track pool 7" (base, size, free by the game's own call once a frame, lowest between two lines);
    race_pack_log=on prints "bot_pos:" every ~10 s (free roam too). work/tour_eval.py LOG [PNG]: per race the cars,
    both pools' lowest free, dropped sections, the sections driven through. Build work/gt26.self; NONE of the new
    lines after gt22's has run on the device yet: read the first "track pool 7" line at the early screen check.
  - Two runs were useless and stopped by the screen check: tight1 (bot_run.sh loads the USER's finished career: the
    old WorldMapMain path finds no event there; career runs need career_soak.sh with a SOAK_DIR) and tour1's list
    step ("right" pressed while FeWorldMapQuickList was still fading in: the same circuit five times).
  - The Vita stopped answering at 07:53 (ports open, no reply, ping fine) while screenshots were fetched after
    tour1 was stopped with the game still racing. No reboot command sent. It still holds the test build and cfg.
  - NEXT, when the Vita is back: restore it; career run from the state gear1 started with (work/soak_save9 =
    soak_save/hist/ATurbo_power3) and from msoak3's start (work/soak_save10 = soak_save2/hist/ATurbo_msoak2) on gt26
    with work/nfscvita_tight1.cfg (gear1's settings + pool_log=10 + race_pack_log=on): B41 must load, no drop line,
    and the track pool's lowest free figure and the game's own room figure say how much is left. A drop line = same run at stream_track_kb=64000;
    stream_subpool_kb=46000 before anything is blamed on the split.

## Crash at a race load: the city loader's 11.2 MB buffer; freeze of 07:53; sound gaps (2026-12-23, 08:45-11:30)
- Vita back at 08:43 (restarted by the user), restored (release v0.9.0, user cfg, saves = work/soak_backup_1220).
- **Freeze 07:53 (run tour1, gt22, 997 s in):** the log says "stall: no frame for 8 s, execution lock held" by guest
  thread 0x7 (entry 0094c740: `while ([0xbcbfbc]) { 0097ea10(); Sleep(50); }`; 0097ea10 runs a callback list
  under EA's mutex 0094c800 / 0094c8f0). The watchdog kept writing for 49 min while vitacompanion accepted
  connections and never answered. It fell together with my bulk FTP fetch of screenshots during a race. Cause not
  known, no control. Safety added (src/lib/winapp.cpp): lock_boost takes its priority raise back once the game
  thread has waited 200 ms (line "exec_lock: the game thread has waited ..."; ~20 of them in a 20 min career run,
  mostly at loading), and the stall report prints the wait state. Rule: never fetch files in bulk while a race runs.
- **Crash (run tight3, gt27, 20:30, sixth race load):** "[fatal] guest memory exhausted (requested 11492480 bytes)":
  arena 243712 KB, 48532 KB free in 40 ranges, the largest 10400 KB. The block is the piece buffer of city_packs
  (city_packs.cpp, since v0.8.8): taken and released at every load of section 2500, normally at 0x03a9d000. Nothing
  keeps a range for it, so release v0.9.0 can crash the same way. Seen once in about 60 logged race loads. The
  repeat from the same start (tight4, gt28, 7 loads) did not crash: before each load ~42 MB free in 10-12 ranges,
  the largest 18.2 MB, the second 13.4 MB = 7 MB of headroom. What took 7.8 MB of that range in tight3 is NOT
  identified. The reclaim stages (kept texture levels dropped, guest copies of static buffers freed: 45-48 MB once
  per run) also run in older logs: normal.
  - Fix (uncommitted): the piece buffer is taken once and kept (`city_buffer_keep`, default on). No other block
    after boot is 8 MB or more (largest blocks of seven long runs: the two pools, 14.3 and 9.4 MB at boot, this one).
    Proof by construction: one "large block of 11492480" and one "is kept for later loads" line per run. Cost: 11.2
    MB less arena for kept texture levels and static buffer copies: to be read from run tight5 against tight4.
  - Diagnostics (memmap.cpp): the exhaustion report and `MemMap::logMap` print the arena in address order (each
    free range and what lies behind it per kind); a line for every block of 8 MB or more ("block of N KB wanted:
    ... largest ..., second ..."); with pool_log a map at every city load and a one-line summary per tick.
- **Sound (user, 09:13: "The sound is doubling in this run rn"):** matches audio underruns of 3.3-4.5 k frames per
  10 s at 14:00-14:20 of tight3, 20-30 s after the start of an event type 5 race; the same after other race starts
  (pack close, 20-22 fps). work/underruns.py, underrun frames per minute of driving: without lock_boost vsoak 2304,
  hsoak1 1963, gsoak 389; with it lsoak2 1571, asoak 2994, psoak 3201, tight3 2421, tight4 3001. The gaps are in
  0.8.9 too; whether lock_boost adds to them is NOT settled (spread 389-3201): needs an A/B inside one race.
- **Track part at 63 MB, casino district:** career runs tight3 / tight4 (same start as gear1) never went there.
  New dev tool `bot_sweep` (main.cpp sweepPresent; points from work/sweep_points.py): sends the streamer to a point
  inside every drivable section and logs the track part's lowest free and the sections given up. Casino district
  (84 points of sections 1xx-3xx, B41 read 4 times), standing still: at 63 MB (run sweepc3) nothing given up, lowest
  free 17.5 MB (section 218); at 52 MB (sweepc4, `stream_track_kb=46001`: 46000 is read as the new default) also
  nothing given up, lowest free 8.0 MB. So the old drop lines at 52 MB (12-22 MB, from logs before city-in-pieces)
  are NOT reproduced standing in a section, and a standing sweep is no pass for 63 MB. The arithmetic of
  the old lines (two sections' sets at full size: 206+221 = 69737 KB, logged 17758 against 17753 predicted) says
  63 MB gives up ~6.7 MB there and ~10.5 MB at 209+218, the PC's 70 MB 0 and ~3.5 MB. Not shown on the device.
  - Streamer facts: two position slots of 0x90 bytes at [streamer + 0xd0] (active byte +0x48); 0079a0b0 sets a
    position alone, the frame update 0079a170(slot, position, velocity, direction, flag) from 004908db sets all;
    007a4850 picks one section per slot (007a44b0, looks ahead by the velocity; counter for hysteresis), 007a7f10
    builds the wanted list from the two numbers.
  - Way out to weigh: the eighth racer needed only the vehicle creator's COUNT (006d86f0: sum against 007b11e0 =
    [0xb77084], its only caller 006d87c4) to pass; the car part's real use peaks at ~32 MB of 53. Letting the count
    read its own number (a slot in the padding, like [0xc2b400]; generate.py patch = one regeneration) would allow
    car part 46 MB + track part 70 MB with eight racers.
- Mistakes of the morning, for the next runs: tight1 / tight2 used the old world-map path (career runs:
  work/nfscvita_tight3.cfg with career_soak.sh and SOAK_DIR, re-copy the save first); sweepc sat on the free-roam
  message (docs/MENU-PATHS.md "Free roam: the message at every start"); sweepc2 nested 84 sweeps (the loading pump
  presents frames: guard added).

## Eighth racer without taking from the track: the count gets smaller, the pools stay (2026-12-23 noon)
- The vehicle creator's count per racing car is data: table 0x00a77440, five entries of 0x20 bytes (name pointer,
  ..., KB at +0x10): Player 6397, Racing 6397, RacingLite 1600, Cop 1023, SplitScreen 6397; [0xa774ec] = 160 KB for
  traffic. 007b1240 (its only reader, called from 006c0964 and 007d7314) returns the KB << 10 that 006d86f0 sums
  against 007b11e0 = [0xb77084]. main.cpp now writes `min(6397, (car part - 1824) / 8)` into Player and Racing
  (5522 KB at 46000, never less: a smaller car part holds fewer racers as before; setting `car_count_kb` by hand;
  the only references into the table are 007b1297, 007b12b4 and 007b12cb, all in 007b1240), and the defaults are back to the released ones: car part
  46000 KB, track part 64000 + 6000 = 70000 KB. The 53000 / 57000 split of this morning (b6beb0a) is gone again.
- Why: the standing sweep proved nothing for 63 MB, the arithmetic of the old drop lines (two sections' sets at
  full size; a reading, not shown on the device) says 63 MB gives up ~7-10 MB in the casino district, and every
  soak run before today ran at 70 MB. With the count
  changed there is nothing to prove: the track part is what v0.8.8-v0.9.0 shipped.
- Run top5 (gt36, Quick Race circuit, valid race: 8 cars, bot mid-pack): "car_budget: capacity 46000 KB, counted
  44176 KB in 8 vehicles", 8 racer bodies, no racer without a car; car part lowest free 26.2 MB (use <= 19.8 MB);
  track part lowest free 30.1 MB of 70; no drop line, no error; 26.7 fps; battery 83 % on the charger.
  NOT yet run: a career soak and the heaviest car set on this layout (the real use of the car part at 46000 with
  eight top-tier cars; at 53000 the career runs peaked at 32 MB used).
- Crash fix checked (run tight5, gt33, 13 min, 4 city loads; the live watch ended it when the bot lost a canyon
  event twice): one "large block of 11492480", one "is kept for later loads", no city_packs error, the section loads
  in 8.3-8.5 s as before. Arena at each later load: 30.9 MB free in 5-7 ranges, largest 21.6 MB (tight4 without
  the fix: 42.1 MB, largest 18.2). Reclaim lines in the same 13 minutes: 7 (32 MB of kept levels dropped) against
  12 (77 MB) in tight4; the last stage (static buffer copies freed) ran 2 times against 1. The two runs drove
  different races after the first, so these are numbers, not a measured cost.
  The first map also shows what sits above the low block: "texlock" blocks placed from the top (kept texture
  levels), a few KB each, between free ranges of 4 MB and less.
- Sound, lock_boost on against off inside one run (`lock_boost_ab=N` ms, frames counted per phase in audio.cpp):
  - snd1 (career, 20 s windows, by log lines): on 3840, off 2530 frames per minute, but it flips per race (race 1:
    16832 on / 3712 off; race 9: 0 on / 13184 off): the bursts are as long as the windows. Says nothing.
  - top5 (one Quick Race, 2 s windows, 58 each): on 12480 frames, off 14592. No immediate effect of lock_boost
    (a 2 s window cannot show a slow one).
  Together with the 0.8.9 logs (gaps at a similar rate before lock_boost existed) this supports "not the lock
  change"; the user's ear on a lock_boost=off run would confirm it. The cause of the gaps is open:
  bursts 20-40 s after race starts, frame rate 20-22 fps, the mixer thread holding the sound lock 3-5 s of every 10.
- vita_test.sh now refuses a cfg with boot_race=on that closes no FeSmsMessage (user, after run sweepc).

- Tier 3 exotic field on the 46000 / 70000 layout (run top6, gt37 = 5e09c57; Quick Race circuit, profile 2, car
  picked with `FeCarSelect=... right ... right ... cross` = the first tier 3 exotic of the profile's list; run csel3
  paged the list: Camaro, muscle 3, exotic 3, exotic 3, muscle 3, muscle 3, exotic 3; `down` = the next list, tier 1
  and 2 cars): "counted 44862 KB in 9 vehicles: 52 36 7 42 32 7 42 32 at 5522 + traffic 64:686t", every racer with a
  car, car part lowest free 27.9 MB (use <= 18.1 MB of 46), track part lowest free 29.2 MB, valid race at 25.9 fps,
  no error, the same 5 reclaim lines at the load as the Camaro race top5; battery 83 % on the charger.
  The heaviest use seen on this layout stays the career's 12-car race (tight6: 32.5 MB). Run 299's "33.7 MB taken,
  still loading" (2026-11-21, Lamborghini) is not reproduced by today's build with this field; whether the profile's
  other two exotics load more was not run.
- The wingman screen's "garbled" title (shots of top5 and top6: "ACTIVE AD;G3PE***J;", then "ACTIVE DRT!4IR-4:F")
  differs from shot to shot of the same screen, as do "MAIN MENP2", "CAR SELE1B-", "QUICK RA2-" in csel2's shots taken
  at screen entry: the title is caught in the middle of the game's own letter-scramble animation (the screenshot
  comes a few frames after the screen opens). A subagent checks this against older shots.


## Sound doubling = ring laps of EA's mixer; the freeze's likely cause; wingman title (2026-12-23 afternoon)
Three subagents did the desk work (reports with scripts: work/agents/sound, work/agents/freeze, work/agents/wingman;
evidence checked in the main session where noted).
- **Wingman title: not a bug** (checked: shots_top5/shot_100007 "CAR SELEUFQ", shot_100008 half a second later
  "CAR SELECT"). The title is the game's left-to-right scramble reveal (updater 005932e0, routine 00588220); the bot
  shoots 600 ms after a screen appears. The asterisks are in the language file ("*ACTIVE CREW MEMBER*") and in the
  format "*%s*" (0x9fb8b8, pushed at 008699a4). assets/screenshots/main-menu.png is a mid-scramble shot too: replace
  it at the next release.
- **Sound (checked: 0x8a7d91-0x8a7db4, the write counts in the logs).** EA's mixer thread (guest 0xa, entry
  0x008a800c, loop 0x008a7de6) writes 256-frame chunks into a looping DirectSound buffer of 11264 frames (0.511 s at
  22050 Hz). 0x8a7c75 returns 0 frames to mix when the write position is more than half a ring behind its target: the
  mixer then waits for the cursor to come round, and the output replays the ring = half a second heard twice, half a
  second never mixed. 133 such laps in nine logs (8-27 per run; whole rings missing in 46 of 48 races), 0.8.9 and
  0.9.0 alike; 41 of 65 are in seconds 20-40 of a race.
  - **The "underruns N (M frames)" counter under-reports by 3-8x** (it counts one starvation and then nothing while
    old sound plays). The true loss per audio line is `frames - 256 * writes` ("underruns by buffer ... writes").
    Everything judged with the old counter is open again: audio_write_lead (12-15), and the lock_boost A/B figures
    above (the lock_boost verdict stands on the 0.8.9 logs, not on those figures).
  - Trouble follows the mixer's tick under the sound lock 0x00bc9a50: 2.9 ms per chunk with no car within 50 m,
    6.0-6.1 ms with three or more (764 race windows; under 4 ms 1-3 % of windows with gaps, 6.0-6.5 ms 89 %).
  - EA's lead controller (0x8a76e5) trims the write lead to ~20 ms after 20 quiet seconds, so every race starts with
    almost no reserve; cap 200 ms.
  - **Run snd2 (gt37, core_probe=on, Quick Race, valid, 27.6 fps): the mixer thread is CPU-bound by its own work.**
    In the six 5 s windows of the pack: mixer ("ga") 901-923 ms of CPU per second, our output thread 19-20, core 2
    idle 42-63: together 984-991 ms of each second. CPU per chunk 10.4-10.7 ms where it keeps up, 11.83 ms in the
    window that lost a ring (10816 frames); the budget is 11.61 ms. Later in the race 640-860 ms/s; alone after the
    finish 420 ms/s. Cores 1 / 3 / 0 had 230-340 / 180-290 / 370-440 ms per second free in those windows. One race,
    one lap window, with the probe's spinners running. (work/ga_cpu.py LOG; its "lock ms/chunk" column is not usable.)
  - Run snd3 was meant as a 16 kHz control and is NOT one: the game does not take 16000 as a maximum and opened its
    buffer at 48000 Hz (key 0xbb97800, 938 writes per 5 s). At that rate the mixer lost up to 107,000 of 240,000
    frames per 5 s while using 810-940 ms/s. An accidental run at twice the work, nothing more.
  - Side finding, not yet checked: `<kernel32>SleepEx` is missing in lockFreeName (winapp.cpp), so EA's sound
    service thread (guest 0x10) takes the execution lock ~14 times a second just to sleep.
  - Open: which part of the 10.5 ms can be made cheaper (profile of the thread in the pack: run snd5,
    `sampler=on sampler_thread=audio sampler_stack=on`; `sampler_thread=mixer` is NOT this thread, run snd4 was lost
    to that); playing silence instead of a replayed ring (hold the cursor at the end of the written data); a true
    counter in the audio line.
- **Freeze of 07:53 (hypothesis, about 70 % by the subagent's own estimate; one link unproven).** Proven: the lock
  holder, guest thread 0x7, was inside the import call InterlockedExchange(0x00bcbfa0, 1) made at 0x0094c823 (esp,
  eax and the stack words match), i.e. in `x86::AtomicSection` (include/x86.h:20-32): a global spinlock with no bound
  and no yield. Scenario: the first form of lock_boost raised 0x7 to priority 64; if it then preempted a
  lower-priority thread on the same core that held the spinlock, neither could go on, and a thread spinning at 64
  on that core starves everything below it (the "wait:" lines of two helper threads stop for the last 49 minutes;
  vitacompanion's threads would starve the same way). Unproven: that the preempted thread (by elimination EA's sound
  service thread 0x10, core 3, priority 72, unlocked) ever enters an atomic section. The 200 ms limit of 5e09c57
  bounds the lock_boost direction only; the unbounded spin is a real weakness either way (also census.cpp:188).
  Proposed, not built: spin a short while, then sceKernelDelayThread; the stall report prints whether the spinlock is
  taken and sceKernelGetThreadInfo of the execution lock's owner. Changing include/x86.h recompiles all generated
  code (one full PGO build).
- Menu path: with core_probe=on the main menu lost a press ("right right right cross" ended in FeChallengeSeries, run
  snd2's first try). `FeMainMenu.fng=wait wait right wait right wait right wait wait cross` worked three times.

- **Profile of the mixer thread (run snd5, gt37, `sampler=on sampler_thread=audio sampler_stack=on`, valid race;
  work/samples_slice.py cuts the file by sample index, 1 sample = 1 ms).** The thread runs 91-93 % of the time in
  samples 80000-120000 (the pack) and 48-50 % after the finish. Inclusive share of the core, pack against the quiet
  phase: render 0x8afde7 35.0 % against 3.8 % (self 24.5 % against 0.7 %: 15.6 KB of ARM, the per-voice stage
  loop with the native kernels inlined; its hottest loop is a NEON `dst += gain * src`, about 5 % of the core); bank
  routines (runRoutine) 26.7 % against 19.5 %; the tick 0x8993fa 20.5 % against 11.6 %; 0x8a25b8 10.4 % against
  18.4 %; the engine grain source native::sub_537310 10.2 % against 9.3 %. So the growth is the render: more voices,
  each through the stage chain, not one slow routine.
- Run snd6 (`engine_audio_lod=20 engine_audio_log=on`, core_probe) is NOT a comparison: the bot left the pack
  (two or more cars close 34 % of the time). What it gives: five engines of four layers each cost 596 ms of synth
  callback per 5 s (12 % of the core); silencing a layer does not take its voice out of the render.
- Build gt38 (one full rebuild because include/x86.h changed: 43 minutes, 590 objects), then gt39-gt41 (audio.cpp):
  - audio line: per buffer "played N frames, written M, held H" (the true loss of EA's buffer is played - written);
  - `audio_hold=on` (default off): the output plays EA's looping buffer only as far as it is written and is silent
    until the next write, so the cursor never runs into old data and the mixer never skips a ring: short silences
    instead of half seconds heard twice. For the user's ear;
  - `engine_audio_keep=N` (default 0 = off): only the N nearest engines are synthesized (test of the engine share);
  - `<kernel32>SleepEx` in lockFreeName (Sleep's own body; EA's sound service thread took the execution lock ~14
    times a second to sleep);
  - x86::AtomicSection and census.cpp's lock sleep 100 us after 2000 tries instead of spinning without end
    ("atomic section: still taken after ..." in the log, first 10 times);
  - stall report: "stall: atomic section taken|free, N sleeps", and two readings 100 ms apart of the execution lock
    owner's kernel thread info (status, priority, core, wait, run clock).

- Results on the new builds (2026-12-23, 14:55-15:45; battery 86-89 % on the charger; Vita restored after each):
  - snd7 (gt38, plain Quick Race, valid, 27.3 fps, 0 errors): the long waits "to call ... <kernel32>SleepEx" are
    gone (65 lines in top5, 10 in snd5, 0 here; "unlocked thread's locked calls" 18/s with 33.9 ms per call ->
    3/s with 0.24 ms); no "atomic section" line; guest thread #16 no longer among the execution lock's first holders.
  - The counter needed two corrections: EA plays a second looping buffer of the same size and rate that it wrote
    once (snd7: "played" twice the output's frames; snd8: audio_hold held that buffer for the whole race). Counter
    and hold now apply only to a buffer written within the last lap played (m_everWritten, m_staleFrames < ring).
  - snd9 (gt40, `audio_hold=on`, valid race, 4.6 cars within 100 m, 27.0 fps): no ring skipped, 2752 frames
    (0.12 s) of silence in five 5 s lines. One run; Quick Races of the same kind lost 1.2 to 10.6 rings today
    (work/audio_loss.py), so this alone says nothing about size.
  - **hab1 (gt41, career soak, `audio_hold_ab=20`: hold on / off in alternating 20 s windows, 38 of each; 18.6 min
    of driving, 7 races, 28.1 fps mean, 0 errors, no stall): hold off 2.12 s lost = 4.1 rings heard twice (0.37 %);
    hold on no ring, 0.80 s of silence (0.15 %).** (work/audio_hold_ab.py; the 20 s windows cut the off phases
    short, a whole run without hold has 12-27 rings.) What the silences sound like against the repeats is for the
    user's ear: `audio_hold` stays off by default until then.
    Same run as regression for gt41: one 11.2 MB block and one "is kept" line, no drop line, 0 atomic-section
    sleeps, car part lowest free 13.6 MB, "raise taken back" 20 lines = the log's cap of 20, not a count (8-17 in
    tight4-tight6 and snd1).
  - `engine_audio_keep` is built and not measured (it needs an on/off inside one run to mean anything).

- Game thread profile in the pack on today's code (run fps1, gt41, Quick Race, valid, two or more cars close 100 %
  of the time; `sampler=on sampler_stack=on sampler_frame_marks=on`, which itself costs frame rate: 21.4 fps mean):
  `samples_stack.py --skip 1500 --slow 42 --fast 35`: 2405 fast frames of 30.4 ms, 1939 slow ones of 53.7 ms. The
  game thread runs 11.5 ms in a fast frame and 26.9 ms in a slow one (+15.4 of the +23.3 ms). The growth is in the
  simulation: event flush 0x5612c0 2.4 -> 14.9 ms (0x672de0 1.4 -> 10.7 ms), i.e. the fixed 1/60 s steps; the
  loader pump 0x6b68d0 0.6 -> 5.2 ms is the second growth. **This does not show that the simulation is the
  limit**: with fixed steps its time per drawn frame grows with the frame time by construction (a slow frame has
  more steps to run), and the sampler itself held the run at 21 fps. The same-run window comparison of
  work/agents/fps/report.md points the other way at a race start (the game thread does less there and waits for
  the display call).

- hsk1 (gt41, career soak, `audio_hold=on` for the whole run, 19.1 min of driving, 7 races, 28.4 fps, 0 errors):
  net played - written over the run -4480 frames (no ring heard twice), 3.21 s of silence in all. The "lost 1.4
  rings" that work/audio_loss.py printed first was the sum of the 5 s lines in which more was played than written
  while the mixer's lead shrank (largest 2688 frames, under half a ring): no repeat. The tool now prints the net
  figure, which is the one that counts.

## Two desk reports, the blur chain's waits, new diagnostics (2026-12-23 evening)
- Subagent reports (evidence lines checked against the logs): work/agents/fps/report.md (where the frame time goes)
  and work/agents/stability/report.md (every failure in the logs since 12-13, open risks ranked).
- **Frame rate: the 20-25 fps is mostly the first ~10 s of a race** (5 s perf blocks by race second, eleven logs:
  21.7 fps at seconds 0-5 in Quick Races, 26-28 from second 15 on with 3-5 cars within 50 m). There the display call
  is 13.8 ms longer and 10.8 ms of that is waiting. `d3d_defer` names one site: `IDirect3DTexture9::GetSurfaceLevel`
  drains, e.g. work/vita_snd7.log:1048 "GetSurfaceLevel 300/1308.3ms" in one 10 s window.
- **The caller is the game's blur chain** (run fps2, gt43, `debug_surface_level=on`: registers and stack words of
  the first calls of each burst): 0x7298a7 `mov ecx, 0xab2140; call 0x71d440`, which runs two passes of
  0x7486b0(source texture, target texture [0xab2140] = 256x128, level): GetSurfaceLevel(level), SetRenderTarget,
  SetDepthStencilSurface(0), Clear, a full-screen pass, Release. The gate 0x7131e0 lets it run while one of the two
  blur strengths (getters 0x73eca0 / 0x73ecb0, the Mac port's "pause blur" getters) is not 0: race start,
  post-race screen, pause, some free-roam windows. (The report's candidate 0x713280 is not in the generated code.)
  Both calls of the pair wait for the deferred-call queue because they change the texture's reference count, which
  queued calls (bindings) change on the queue thread: plain integers, so the wait cannot simply be dropped.
- Fix under test (`surface_lend`, off by default; `debug_ab=lend` switches it every 64 pairs and logs the time
  between two pairs per mode): the surface of a render target that exists is lent (handle returned, no count
  changed), its Release takes the loan back; loans become counted references before the guest changes the
  texture's count itself (src/lib/winapi/d3d9_resources.cpp "Lent surface references").
- New diagnostics in the 10 s watchdog line: "guest arena N KB free, largest range M KB" (fps2: lowest largest
  range 11.4 MB in a Quick Race); after a 200 ms wait of the game thread for the execution lock, the holder's guest
  stack ("stall: lock holder after 200 ms ...", cap 80 lines). First reading: 0x0088a990 = the movie decoder
  thread's entry, i.e. decoder setup under the lock at a load. A change of include/lib/memmap.h rebuilt everything
  (33 min): avoid touching it for diagnostics.
- From the stability report, still open: the crash at a race load was seen on the unreleased 53 / 63 MB layout
  (tight3); 0 in 227 city loads on the released layout, 45 loads without it since the fix (says little at that
  rate). No run longer than 43 min, none on Medium / High since 12-21, none there on 0.9.0. Runs must be judged by
  their kept copy (work/vita_kept_*.log): five failures between 12-16 and 12-20 lay after the test's own fetch.
  Lock waits up to 1.6 s while driving have no named holder yet (the new stack line is for that).

- **`surface_lend` measured inside one run** (`debug_ab=lend`: 16 pairs lent, 16 with the old wait, each burst
  starting with the other mode; work/lend_ab.py reads the per-burst totals):
  - lend2 (gt45, Quick Race, groups of 64, lent always first): post-race screen 33.0-33.4 ms in both modes (the
    30 fps cap, nothing to gain there); the start reading of that run is biased (the slowest frames fell to "lent").
  - lend3 (gt46, career soak, 7 races, 0 errors apart from the two start-movie lines, 28.2 fps mean): 14 bursts,
    lent 1325 frames of 36.47 ms (27.4 fps), waited 1306 frames of 37.36 ms (26.8 fps): **-0.9 ms, +0.6 fps while
    the blur chain runs**; 10 of 14 bursts faster with it, the single bursts between -3.45 and +1.65 ms. Less than
    the report's +1 to +1.5: at the start the GPU is the limit (fps2, `gpu_time`, second 5: fragment 31.8 ms, GPU
    busy 36.2 ms, 52 of 221 frames over 33 ms), so most of the removed wait comes back as a wait for the frame slot.
    The GetSurfaceLevel / surface Release rows are gone from the `d3d_defer` drains.
  - No "not a Direct3D object", no "was released", no stall in lend1-lend3. On by default from gt47 (soak long1).
- Today's kept copies (work/vita_kept_20261223-14*..17*.log) hold no fatal, terminate, stall or drop line after the
  tests' own fetches (only the reclaim steps "guest memory exhausted, ... freed").
- Battery: 89 % steady on the charger until about 16:30; from 17:10 it falls under load with the charger shown as
  connected (lend2 87 -> 85 % in 4.5 min, lend3 84 -> 72 % in 24 min, 68 % at 17:58).
- In career races the game thread's largest Direct3D wait is `CreateIndexBuffer`: 99-128 calls and 1.0-1.2 s per
  10 s at a race start (long1). `window_buffers` (12-22) removed such waits without a shorter frame; the fps
  report proposes to judge it again inside one run in the windows at race seconds 50-70.

- **long1 (gt47 = the tree with `surface_lend` on by default, career soak with the usual soak settings, 43 min of
  game time, 12 races loaded, 34.6 min of driving)**: 0 errors, no fatal, no stall, no "not a Direct3D object", no
  drop line, every racer with a car, one 11.2 MB block and one "is kept" line, 0 atomic-section sleeps, 28.2 fps mean
  (lowest 10 s window 14.9). Host heap peak 29.4 MB. Sound with `audio_hold` off: net 227,520 frames played and
  never written = 20.2 rings heard twice (0.6 per driving minute; the old counter saw 89,472 frames).
  The new arena figure: free space down to 2972 KB with a largest range of 1040 KB in a race (log line 14038), and
  35 reclaim steps ("guest memory exhausted, guest copies of ~3300 static buffers (27-36 MB) freed", kept texture
  levels dropped) in the run, all served. So "free" in that line is not the margin: the arena fills with caches
  that are given back on demand (free + static buffer copies + kept levels is the real figure; not printed yet).
  Battery 69 -> 47 %, "on the charger" for most of it, "on battery" from minute 29: the charger does not hold the
  level under load since about 17:10 (it did until 16:30: 89 % steady).

- After long1 (2026-12-23, 18:50-19:05):
  - The log fetched again after the test's end (work/vita_long1_after.log, 1853 lines more): no trouble line.
  - "lock holder after 200 ms" in long1: 21 lines, 10 of them while driving: the holder is always one of the
    game's job workers (entry 0x008d6b40), three with a job address on the stack (0x4ae700, 0x4c6080, 0x4e4900 /
    0x6e6962), the rest with the thread entry only (recompiled calls leave no return address). 8 at a race load, 1
    in the movie decoder thread (0x0088a990). Next: print the holder's guest thread and the import it is in.
  - The slowest window (14.8 fps, one frame of 1379 ms, log line 1017) is the first race's start; no screenshot,
    no reclaim step and no lock line in it: cause not named.
  - Waits at race starts (first `d3d_defer` line after flow 5 -> 6, per 10 s): hab1 1140 ms and hsk1 1012 ms
    (GetSurfaceLevel 926 / 780), lend3 989 (A/B, 566), long1 460 ms (GetSurfaceLevel 1; the other sites 452 against
    214-232 before). So about 600 ms of waiting per 10 s is gone and about 230 ms moved to other calls.
  - The lending numbers once more, per burst as the unit: 15 bursts, 10 faster with it, mean about -0.6 +- 0.4 ms
    (the pooled -0.9 ms leans on the first burst): small and probably positive, not more.
  - gt48: the loan table under a lock of its own (LwMutex), 48 slots (long1 used 15 of the 16: 13 render targets at
    start-up, the blur target's two levels at the first race), a surface Release settles through its texture, log
    lines when a loan is counted or a lent target goes. Neither happened in any run so far (targets are never
    destroyed in a session, the guest never released one with a loan out): **that path is untested**. One Quick
    Race on gt48 (skip1): 0 errors, 15 targets registered. Not soaked (battery).
  - skip1 (`debug_skip_cycle=none,IDI_SCREENEFFECT_FX`, `gpu_time=on`): inconclusive for the chain's GPU cost: the
    150-frame windows at the start differ in content (fragment 33.0 skipped / 36.9 with it / 24.7 skipped / 31.2
    with it, frame 35.6 / 38.6 / 39.5 / 48.1 ms). It needs short alternating groups as in `debug_ab=lend`.
  - Not covered: pause (the Mac port calls the two strength getters "pause blur"; the bot never pauses), Medium /
    High presets, frame_rate=60. These block a release, not a commit.
  - Battery 38 % at 19:02, "on the charger" and falling about 0.6 % per minute under load: no more Vita runs
    until the user has checked the charger.

## Driving hitches: the file worker's seek held the execution lock (2026-12-23 night)
- Commit 6571c54 holds everything up to gt48. gt49 adds to the "lock holder after 200 ms" line the holder's guest
  thread and the target of its last call through a pointer (every indirect call leaves it in cpu.ip; with a shallow
  guest stack that is the import the thread sits in).
- hitch1 (gt49, career soak, 7 races, 0 errors, 28.2 fps; the test tool's "did not start" at its end was vita.ps1's
  launch check, "no log 15 s after the launch": the game ran the whole 24 min): **all 12 lines while driving name
  guest thread #6 (the game's file worker, entry 0x008d6b40) in `<kernel32>SetFilePointer`** (4 more outside
  driving, 1 = the movie decoder in `_control87` at a load).
- Cause: SetFilePointer ran File::seek (newlib lseek, and the reopen of a parked file) with the execution lock held;
  ReadFile always gave the lock up. On the Vita's storage one seek can take most of a second.
- Fix (gt50, `seek_unlocked`, default on): the seek without the lock, as the read; seeks of 20 ms and more are
  logged ("file: seek of handle ... took N ms").
- hitch2 (gt50, the same career state and settings as hitch1, 7 races, 0 errors, 28.3 fps, every racer with a car):
  60 seeks of 20 ms or more in the log (its cap), the longest 849, 649, 606, 468 ms.
  `python work/lockwait.py` (driving windows only, 103 of 10 s in both runs):

  | | hitch1 (seek under the lock) | hitch2 (without) |
  |---|---|---|
  | longest wait of the game thread for the lock | 1079 ms | 87 ms |
  | windows with a wait of 200 ms or more | 6 | 0 |
  | "raise taken back" lines (a 200 ms wait) | 12 | 0 |
  | 5 s perf lines with a frame of 200 ms or more, without the test's own screenshots | 9 (223-853 ms) | 7 (203-329 ms) |

  Two runs, not an in-run switch; the earlier soaks of today agree with hitch1 (windows with a wait of 200 ms or
  more: hab1 9 of 105, hsk1 9 of 106, long1 4 of 188, tight6 2 of 74; longest 0.5-1.9 s).
- Open: the 200-330 ms frames that remain (7 windows in 17 min of driving, in three places: log lines 1247-1425,
  5798-5877, 7883; the first count of 5 looked 45 lines back for a screenshot instead of at the window itself) have
  no named cause; the seek itself is
  still slow for the streamer (a seek that is only remembered and done with the read, or a positioned read, would
  shorten the loads); the "did not start" false alarm of the launch check.
- Battery: 53 % at 20:59 (charging), 47 % after two soaks (the level falls about 5 % per 25 min of career under
  load even while charging; the port is loose, user 12-23).

## Pause menu, and timing lines for the remaining long frames (2026-12-23, 22:40)
- Commit 94b299f = gt50 (seek without the lock + the holder line).
- pause1 (gt50, Quick Race, the bot opens the pause menu every ~20 s and leaves it with circle): 8 opens, 0 errors,
  28.1 fps in the 3D windows, the picture behind the menu is blurred as on PC, the title scrambles its letters in
  ("PAU2E2" in the shot, "PAO-DO" in a shot of 12-19: the game's text effect, two different moments). The loan table
  never had to count a loan (no "are counted now" line): that path is still untested.
- SetFilePointer's unlock / lock pair is the same as ReadFile's (both run after the wrapper took the lock).
- gt51 (diagnostics, uncommitted): "file: seeks in 10 s" with the time split into getting the file ready (cache
  lock, reopen of a parked file) and the seek itself; pool growth and the bulk release of queued textures / vertex
  buffers with their ms; "gxm: frame N waited X ms for the GPU" for single waits of 100 ms or more;
  "display_overlap: the game thread waited X ms ... the display call ran Y ms" for waits of 150 ms or more.

## Race-start stalls: the render thread waited for a helper that had no core (2026-12-24 night)
- After the seek fix the long driving frames that remained were mostly one frame of 100-350 ms in the first 30 s of
  a race. Steps (career soaks from the same save, 7 races each, all with 0 errors):
  - hitch3 (gt51, frame_parts): the display call ran 160-250 ms because the frame waited 100-220 ms for the GPU to
    finish the frame three before it ("gxm: frame N waited ..."); the GPU's own work per frame never passes ~46 ms
    (gpu_time, runs fps2 / skip1): the frame reached the GPU late. Pool growth (7-39 ms) and the bulk release of
    queued textures / buffers (2-46 ms) are not it. Seeks: 3100 in 24 min, 12.1 s, of that 11.5 s inside lseek and
    0.6 s getting the file ready: a lazy seek would only move the time (dropped).
  - hitch4 (gt52, hitch_log: the render thread's parts per slow present, platform/perf.h SlowPresent, printed by
    frame_parts.cpp): 51 presents of 100 ms or more while driving; 92 % of the time is the command list recording,
    with 8 % CPU time: the render thread waits there.
  - hitch5 / hitch6 (gt54 / gt55, debug_slot_poll: the wait as a poll that reads every thread's state each 10 ms;
    perf.cpp stateSample, all pf::Thread threads through sync.cpp threadIds; core_probe=on for the idle spinners):
    21 stalls, 2968 ms. **The guest thread of priority 72 on core 2 (guest thread 0xa, the game's sound thread:
    16.6 ms of CPU per frame in the median, up to 91) ran 92 % of all stall time, in 19 of 21 stalls 80 % or more;
    gxm_list_core2 (priority 80) was ready without a core in 84 % of the samples; cores 0, 1 and 3 were idle 91 /
    69 / 74 % of the time.** The render thread waited for the job lock (the kernel hands it to the waiting worker)
    or in waitRecorders for the worker to leave a job already recorded for it.
- Fix (gt56, `list_boost`, default on): while the render or display thread waits for a list worker (job lock after
  a 30 us try, waitRecorders, the steal wait), the workers run at the render thread's priority (counted raise,
  gxm_render.cpp raiseWorkers / lockJobs). Line "gxm: list workers: ... waited for them N times in 10 s".
- hitch7 (gt56, hitch4's settings) against the runs before (python work/stalls.py, driving windows only):

  | | hitch3 | hitch4 | hitch5 | hitch6 | hitch7 (fix) |
  |---|---|---|---|---|---|
  | frames that waited 100 ms or more for the GPU | 16 | 12 | 22 | 21 | 2 |
  | render thread presents of 100 ms or more | - | 51 | 73 | 65 | 2 |
  | 5 s windows with a frame of 200 ms or more, no screenshot | 8 | 5 | 8 | 7 | 1 |
  | mean fps of the driving windows | 28.4 | 28.4 | 28.4 | - | 29.1 |

  (hitch5 / 6 ran with the poll in place of the wait.) With the fix the waits for the workers are 12 per second,
  1.2 ms each, longest 20.9 ms. Sound: +15.7 rings repeated in 18.9 min; the six runs before it had 4.7, 13.4, 14.5,
  18.1, 18.3 and 23.8: no change beyond the spread between equal runs.
- The "no screenshot" rows count a window as a screenshot's when the log line of one is in it or in the window
  before (the frame that writes the file can end in the next window; corrected 12-24 morning: hitch7's 831 ms frame
  was one, 0x5612c0 878 ms). The loading service took 459 ms two frames later.
- The one that remained in hitch7: 357 ms at a race start where the render thread waited 287 ms
  for texture writes: those are posted tasks of the job workers (priority 76, cores 2 and 3; jobs_core2 was ready
  without a core in the sampled stalls too). gt57 raised the job workers the same way while a thread waits in
  waitWrites: **no effect** (hitch8: the same wait, 277.9 ms with the raise), so the write itself is that long or
  waits for something else; the raise is taken back, the line "gxm: a thread waited N ms for the writes of a
  texture" (from 50 ms) stays.
- hitch8 (gt57, the second run with list_boost): 2 frames that waited 100 ms or more for the GPU, 2 presents of
  100 ms or more, 2 windows with a frame of 200 ms or more (260, 343), 29.0 fps, 0 errors, sound +12.4 rings.
  gt58 = gt56 + that log line = the tree to commit.
- All slow reads and seeks (659 of 20 / 100 ms or more in hitch5) run on guest thread 6, the file worker; none on
  the game thread. So the 430-460 ms that 0x6b68d0 takes on the game thread next to 4-5 MB reads is not a file
  call of its own: open.
- Control on the same build (ctl58: gt58, the same settings, list_boost=off) against the two runs with it on:

  | | ctl58 (off) | hitch7 (on) | hitch8 (on) |
  |---|---|---|---|
  | frames that waited 100 ms or more for the GPU | 7 | 2 | 2 |
  | render thread presents of 100 ms or more | 47 | 2 | 2 |
  | 5 s windows with a frame of 200 ms or more, no screenshot | 4 | 1 | 2 |
  | waits for the list workers: all / longest | 49.9 s / 215.7 ms | 19.6 s / 20.9 ms | 19.4 s / 26.3 ms |
  | mean fps of the driving windows | 28.5 | 29.1 | 29.0 |
  | sound, rings repeated | +12.8 | +15.7 | +12.4 |

  The wait is measured directly now: up to 216 ms without the raise, at most 26 ms with it. Sound by race phase
  (rings repeated in the first 30 s of a driving stretch): 6.9, 4.0, 9.0, 2.1, 6.6, 7.8 in the six runs before the
  fix, 8.2 and 8.0 with it: inside the spread, in its upper half.
- qr58 (gt58, Quick Race, valid): 0 stalled frames, 28.7 fps, 0 errors.
- Open: why the sound thread needs 100-240 ms of CPU in one piece at a race start (sampler_thread=mixer); the
  texture-write wait (60-280 ms, once or twice per run); the 0x5612c0 / 0x6b68d0 frames at a race's end
  (load_slice "longest slice 458.8 ms" next to a 6 MB read: one slice overran); the layout without core 3
  (use_core3=off: the raised worker shares core 2 with the sound thread, helpers and I/O) is untested.
- Pause title: "PAU2E2", "PAU92F" (pause1, same delay after opening) and "PAO-DO" (12-19, earlier): the first
  letters are settled and the rest differs every time, as a scramble-in effect would; that it ends as "PAUSED" is
  not checked.

## Long frames after the list_boost fix: texture writes, file opens on the game thread (2026-12-24 morning)
- ca24f42 = the list_boost fix. Career soaks as before (same save, 7 races, hitch4's settings), all 0 errors.
- hitch9 (gt59: the section loader's steps timed, load_slice.cpp `step`; a slice of 100 ms or more prints its
  timed steps and the game thread's CPU time): slices of 116 / 536 / 464 ms had 1-12 ms of CPU time and nothing in
  the loader's steps: the game thread **waits** inside the streaming service. Two of the three follow one of the
  test's screenshots (the card is busy with the BMP).
- The same run: after waits of 200 ms for the execution lock the holder's last call was CloseHandle (file worker,
  guest thread #6), CreateFileA (guest thread #11) or ReadFile (#6: the seek past a read that city_packs skips):
  up to 0.55-0.57 s for the game thread as a race ends and while loading.
- Texture writes: one present per run waited 240-475 ms for them (hitch7-9). They are posted tasks, run by the job
  workers at priority 81, below every other thread of cores 2 and 3. Raising the worker from outside (gt57) had no
  effect because the worker sets its own priority when it starts a task.
- gt61:
  - jobs::raise (platform/jobs.cpp): counted, and the worker's own priority changes respect it. waitWrites and
    waitUpload raise the job workers to the render thread's priority while a thread waits (setting `upload_boost`,
    default on; line "gxm: texture writes: threads waited for them N times").
  - CreateFileA and CloseHandle of a file without the execution lock (setting `open_close_unlocked`, default on);
    the skipped read's seek too (`seek_unlocked`). The name is copied first; file.cpp's current directory got a
    lock. Lines "file: open / close of ... took N ms ... on guest thread N" from 20 ms.
  - "exec_lock: the game thread was without the lock for N ms ...; its last call ..." with its stack, from 100 ms
    (4 per 10 s).
- hitch10 (gt61): 0 frames waited 100 ms for the GPU (2 in hitch7-9 each), 0 presents of 100 ms; longest
  texture-write wait 80 ms (6 of 60-80 ms). The new lines show the next cause: **the game thread itself opens
  files while driving**: CARS\TRAF*\TEXTURES.BIN / GEOMETRY.BIN of traffic cars as they spawn (20-678 ms each, 14
  of 20 ms or more in 19 min), the save file as a race ends (110 ms). On the PC an open costs nothing; on the
  memory card it waits behind the file worker's reads.
- gt62: `lazy_open` (default on, file.cpp): a read-only file that was opened before is known to exist, with its
  size; its next open gets no descriptor (it starts parked) and is opened by the thread that first reads it (the
  file worker). Seeks of a parked file only move its position; size() answers from the known size. Not for the
  save folder; a path that is written, deleted or renamed is forgotten.
- hitch11 (gt62): 4340 opens without a descriptor, 907 opened at their first read; **0 windows with a frame of
  200 ms or more without a screenshot** (1-2 in hitch7-10), 0 GPU waits, 29.1 fps; the game thread's waits of
  100 ms or more while driving: only the save file as a race ends. But sound: +26.5 rings repeated (hitch9 +18.8,
  hitch10 +21.3; the runs of the night 4.7-23.8), 379 underruns while driving (140-200 before). The parked file
  was opened again under the cache lock that every file call takes: 12.3 s under it in the run (0.5 s before).
- gt63: the parked file is opened without the cache lock (FileUse; m_opening + a condition variable for a second
  call on the same handle), no seek when its position is 0.
- hitch12 (gt63): again 0 windows with a frame of 200 ms or more without a screenshot, 0 GPU waits, 29.0 fps,
  0 errors; sound +22.4 rings, 331 underruns while driving.
- qr64 (gt64 = gt63 + "file: ... opened at its first use in N ms, on guest thread N", setting
  file_reopen_log_ms, default 50; Quick Race with 1): all 143 deferred opens ran on guest thread 6, the file
  worker (58 of them sound files); none on the sound thread (0xa) or the game thread.
- Control hitch13 (gt64, lazy_open=off): 2 windows with a frame of 200 ms or more came back (267, 907 ms); sound
  +26.0 rings, 315 underruns: the same as with lazy_open on. So lazy_open removes the long frames and is not what
  moved the sound figures.

  | | hitch9 gt59 | hitch10 gt61 | hitch11 gt62 | hitch12 gt63 | hitch13 gt64, lazy off |
  |---|---|---|---|---|---|
  | frames that waited 100 ms or more for the GPU | 2 | 0 | 0 | 0 | 0 |
  | 5 s windows with a frame of 200 ms or more, no screenshot | 1 | 1 | 0 | 0 | 2 |
  | mean fps of the driving windows | 28.6 | 28.9 | 29.1 | 29.0 | 29.0 |
  | sound, rings repeated while driving | 18.8 | 21.3 | 27.3 | 22.4 | 26.0 |
  | sound ring underruns while driving | 170 | 177 | 379 | 331 | 315 |

- Sound: the three runs of gt62-64 are at the top of or above the night's range (rings 4.7-23.8, underruns
  140-294). Baseline hitch14 = gt58 (the committed build) once more: 15.5 rings, 181 underruns: no drift, the shift
  is in gt62-64, with lazy_open on and off alike. What the three share: an fstat at every real open of a
  read-only file (to know its size). Mechanism not shown (the file and sound-lock totals of the runs are equal;
  opens of 20 ms or more by the game thread: 5.8 s in hitch10, 9.9 s in hitch13).
- gt65: no fstat at the open. The size is read when the game asks for it (size(), as before) and kept then, for
  the handle and for later opens. hitch15: 15.9 rings, 224 underruns (the baseline's range), 29.1 fps, 0 GPU
  waits. One long frame: the game thread's **first** open of CARS\TRAFFIRE\TEXTURES.BIN took 1011 ms (the card
  busy: reads of 0.45-0.7 s, seeks of 0.4-0.5 s next to it).
- gt66: `lazy_open_list` (default on): a thread of its own lists the data folder once after the start
  (sceIoDopen / sceIoDread give every file's size; 20 ms pause per folder; not the save folder, not paths the
  game changed): 1628 files in 171 folders in 5.5 s. After that the first open of any of the game's files needs
  no descriptor either.
- hitch16 (gt66): 0 errors, 28.8 fps, 0 frames that waited 100 ms for the GPU, 0 render presents of 100 ms,
  **0 windows with a frame of 200 ms or more without a screenshot**, game-thread lock waits at most 6 ms; opens of
  20 ms or more in the whole run: 4 (97 in hitch10); 4553 opens without a descriptor, 906 opened at their first
  read by the file worker (11 ms each). Sound 20.6 rings, 213 underruns: the baseline's range.

  | | hitch14 gt58 (ca24f42) | hitch15 gt65 | hitch16 gt66 |
  |---|---|---|---|
  | frames that waited 100 ms or more for the GPU | 3 | 0 | 0 |
  | render thread presents of 100 ms or more | 3 | 0 | 0 |
  | 5 s windows with a frame of 200 ms or more, no screenshot | 1 (531) | 1 (975) | 0 |
  | mean fps of the driving windows | 28.9 | 29.1 | 28.8 |
  | sound, rings repeated while driving | 15.5 | 15.9 | 20.6 |
  | sound ring underruns while driving | 181 | 224 | 213 |

- gt67 = gt66 + jobs::start creates the raise lock before it marks the workers started = the tree to commit.
  qr67 (Quick Race, valid): 0 errors, 28.8 fps, 0 stalled frames, 0 underruns, the listing in 5.2 s.
- Control ctl67 (gt67, upload_boost=off): 15 waits of 50 ms or more for texture writes, up to 310 ms (164, 200,
  281, 310); 4 frames waited 100 ms or more for the GPU, 4 render presents of 100 ms or more. With the raise on,
  six runs (hitch10-13, 15, 16): longest wait 87 ms, 0 frames that waited for the GPU. Sound in ctl67: 29.6 rings,
  324 underruns; the charger's plug slipped at minute 13 of it (battery 89 -> 86 %).
- The direct measure, "exec_lock: the game thread was without the lock for 100 ms or more", while driving:
  hitch10 (opens unlocked, no lazy_open) 9, longest 678 ms; hitch13 (lazy_open off) 11, 823 ms; hitch11 / 12 / 15
  (lazy_open) 3 each, 144 / 286 / 1012 ms (first opens, the save file); hitch16 (with the listing) 1, 108 ms (the
  save file as a race ends).
- The rows "5 s windows with a frame of 200 ms or more, no screenshot" in this file were counted with three
  versions of work/stalls.py (a screenshot in the same window; in it or the one before; in it or the two before).
  With the last one: hitch3 5, hitch4 3, hitch6 5, ctl58 1, hitch7 0, hitch8 2, hitch14 1, hitch9 1, hitch10 1,
  hitch11 0, hitch12 0, hitch13 2, hitch15 1, hitch16 0, ctl67 2. Too few and too dependent on the method to carry
  a result: the GPU waits, the render presents and the game thread's waits above are the measures.
- Sound is not settled: rings repeated per run today 15.5 (gt58), 15.9, 20.6, 22.4, 26.0, 27.3, 29.6; the fstat
  at open is a suspect for the three high runs of gt62-64, not shown (ctl67 without it was the highest). Runs of
  one build differ by as much. Open, with the sound thread's bursts.
- Still there: the save file is opened by the game thread as a race ends (110-140 ms, sub_89777e -> fopen); the
  test's own screenshots (0.1-4.7 s each, 6-11 windows per run); the texture-write wait is 60-86 ms at most now.
- Next idea: the file worker's seek + read as one positioned read (pread is in the SDK's libc): the seeks alone
  cost its thread 5-13 s per run, single ones up to 0.9 s.
- Not done: reads with the position (pread) in place of seek + read for the file worker (the seeks alone are
  5-12 s per run on its thread: slower streaming, not frames); the save file's open as a race ends.

## Sound at race starts: the mixer split is built and measured, and is not the answer by itself (2026-12-24 afternoon)

Nothing here is committed. Builds gt68-gt72, runs mix1-mix5 (Quick Race, bot, all valid by work/valid_race.py, 0
errors; battery 71 % falling at 16:13 (plug slipped), charging again from 16:34, 88 % at 17:17).

- **Where the loss is (logs of the 12-23/24 soaks).** Sound loss follows the pack: 5 s windows with no car within
  50 m lose about 100 frames, windows with seven or more lose 8,400-16,400; it sits 15-45 s after a race's start.
  Neither list_boost nor upload_boost explains the higher loss of the later builds (the core-2 list worker uses
  1.3-2.9 % of core 2 in pack windows; pack windows without texture writes lose as much). Loss per race is not
  reproducible between runs (it depends on how long the bot stays in the pack), so one soak against another proves
  nothing about a setting.
- **pread for the file worker: parked.** Seeks of 100 ms or more are 10-19 per run (3-10 s), reads of 100 ms or
  more 506-510 (177-182 s), and the slow seeks stand next to equally slow reads and opens: they look like waits
  for the card, not something a positioned read removes.
- **Probe (`mixer_probe=on`, src/nfsc/mixer_split.cpp, run mix1).** Per 256-frame chunk (11.61 ms) in the race:
  block service 0x0089f9fd 5.1-6.1 ms, from its end to the graph's copy stage 0x008a4d78 2.1-4.3 ms, the thread's
  CPU time 8.3-11.05 ms. Copy stages = services, none on another thread. So up to 3.3-4.1 ms per chunk could run
  side by side.
- **Layout found on the way (NFSC.exe v1.4).** The System lock is the lock functions at System+0x38/+0x3c when
  set: the game installs 0x0089cb10 / 0x0089cb15 (0x0089cb1a), which lock the older sound system's mutex object
  0x00bc9a50 (0x008cf74b / 0x008cf75d, timeout constant at 0x00a156dc = -1). Both sound systems share that one
  lock. A stage job: +0 its list node, +4 function, +8 argument, +0xc stage (4 = removed, 0x0089e69d); the job
  record of the block service is at instance+0x24; add 0x0089e664 -> 0x0089e4d9 puts new jobs at the head, so the
  service (registered first) is the last job of stage 1. The update runs stages 0 and 1 only. Stage 1 holds 2 jobs
  in menus and 14-53 in a race (0x008a36e2 each, the service last). The copy stage's first argument is the
  service instance (buffers at +0x38..+0x4c, 0x400 bytes each).
- **The split (`mixer_split=on`, default off).** The mixer thread hands the service to a worker thread (own thread
  block and stack, guest thread id 0x7d1, the mixer's registers, x87 state, FPSCR, TLS slots) and renders the
  graph; at the copy stage it takes the System lock (= waits for the worker) and runs a job the worker has not
  started. The worker claims and finishes a job only while it holds the System lock. Inside the service there is
  no GetCurrentThreadId, TlsGetValue or TlsSetValue call (counted).
  - First try (gt70, run mix3) was wrong and looked best on every figure: my "still registered" check walked at
    most 64 list nodes, the list was longer at the race start, and from then on NO block service ran (the older
    sound system silent: 0 frames lost, 29.2 fps). Lesson: the loss counter and the frame rate cannot see missing
    sound. The 5 s line now measures what the service put out at the copy stage (mean square, peak, chunks of
    zeros, values that are not finite), and the check reads the job's own stage field.
  - Shared data: no absolute data address is touched by both sides with a write on one (work/mix_static2.py:
    static reach from the service and the render plus every function the sampler saw on either side in run snd5;
    render side 11 start points, 4,944 instructions, one written global 0x00bbf604). Shared code is memcpy and
    three small helpers. Heap objects are not covered by this: the memory census (census build with a mixer mode)
    is still to do before the split could become a default.
- **Placement inside one race (gt72, run mix5: `mixer_split_modes=off,013,13,3,2/13`, `mixer_split_cycle=10`,
  work/mix_ab.py; pack 98 % of the time; 2-3 clean 5 s windows per mode, so the sizes are rough, the order is not).**

  | mode (worker cores / mixer cores) | fps | game thread holds the lock, ms per frame | its wait for critical sections | chunks per 5 s (432 needed) | played - written per 5 s |
  |---|---|---|---|---|---|
  | off | 28.9 | 20.6 | 2.5 | 424.5 | +2,453 (0.69 rings lost in 30 s) |
  | 013 | 25.8 | 27.0 | 2.6 | 435 | +192 |
  | 13 | 25.0 | 18.8 | 14.5 | 431 | -64 |
  | 3 | 25.4 | 16.2 | 12.1 | 432 | -277 |
  | 2 / 13 | 26.9 | 18.7 | 4.3 | 335 | +17,813 |

  The process main thread (the game loop) runs at priority 160, the worker at the mixer's 72. On cores 0/1/3 the
  kernel puts the worker mostly on core 0 (950 of 1,727 services), where it takes the game thread's time; on
  cores 1 or 3 the render, display and queue threads (64-70) preempt it while it holds the sound lock (services
  9 ms instead of 5.5, longest 44 ms) and the game thread then waits 12-14 ms per frame for that lock; with the
  worker on core 2 and the mixer thread on cores 1/3 the mixer thread starves. Sound is whole in 013, 13 and 3
  (output level as in off, no zero chunks, nothing not finite). **Every placement costs 2-4 fps while it is on.**
- **What the lock lines say (run mix1, no split, per 10 s in the race).** The mixer thread holds 0x00bc9a50
  3.4-5.3 s of every 10 s (about 3,450 holds, 820-870 of them 2 ms or longer, longest 8.6-13.8 ms); the game
  thread takes it 12,000-17,800 times (45-60 per frame, 0.1 s in all) and waits for it 190-330 times, 0.66-1.3 s
  per 10 s: the 2.5-2.8 ms per frame of the "cs" figure. In off mode the mixer thread uses 9.5 ms of CPU per
  chunk yet writes only 424.5 of 432 chunks: it is at the edge of its core, not far over it (deficit 1.7 % in
  this Quick Race; 5-14 % in the 12-car career races).
- **Consequences.**
  1. A full-time split is a bad trade. As a valve (hand over only while the mixer's written lead is short) it
     would cost in proportion to the deficit: about 4 % of the chunks in a Quick Race pack, 20-30 % in the worst
     12-car windows (3-5 ms of game-thread time per frame there).
  2. Doing less sound work helps both the sound and the frame rate, because the game thread's wait for the sound
     lock shrinks with the service: `engine_audio_keep=N` (only the N nearest engines synthesized) is built and
     unmeasured; the mode list can now switch it inside one run. Profile of the pack (snd5): render 0x8afde7 35 %
     of the core (24.5 % its own), bank routines 26.7 % (the routine a7eb6b92a24d217b 13.7 %), the engine grain
     source native 0x537310 10.2 %, 0x8a25b8 10.4 %.
  3. The output thread (0.6 ms per frame, 1.7 % of core 2) could leave the mixer's core.
- **Test script fix.** .claude/scripts/vita_test.sh no longer reports "did not start" when the log merely came
  later than 15 s after the launch (it checks that the fetched log is newer than the launch and has frames).

## Port check of 2026-12-24 (work/agents/ports3/report.md)

Nothing published since 12-20 helps the race-start sound or the frame rate directly. Checked by hand: the items
marked (checked).
- NDRWhun/NFSCVITA unchanged since 12-05; its mixsplit.cpp is the design the split above follows (written here
  from our own disassembly; its AGENTS.md asks that derived work be GPLv3. User, 2026-12-25: the file stays out of this MIT repository (src/nfsc/mixer_split.cpp is
  git-ignored and built only where it exists; without it the settings mixer_split* do nothing).
- MORE770/NFS-Carbon-Buffer-Fix (MIT, 12-13; refs/gh_MORE770_NFS-Carbon-Buffer-Fix): the text formatter 0x571180
  passes (buffer, format, arguments) to 0x475790 and drops its size argument (checked: 0x571180-0x571197; a call
  at 0x4b4428). Reward names overflow a 35-byte stack buffer, crew dialogs a 64-byte one, statistic labels 32-byte
  fields, in German, Dutch, Hungarian, Polish and Spanish; two crashes reproduced on PC by its author. We ship
  these languages and have no handling. A fix needs a regeneration (direct calls).
- UG2 Vita `file_lazy_seek` (refs/ug2_latest/src/lib/file.cpp:712, checked): the seek only stores the position.
- Zefiros94/NFSCVitaRus (checked): tags v0.9.1 and v0.9.1.1 (a PGO build of our v0.9.0 with Russian text), and
  racing resolutions 736x416 / 800x448 added on 12-24 (widescreen.cpp:242). Our next version number is taken there.
- Unverified by me: half-precision fragment shaders in Buyukcaglar/nfspu ("a fifth less GPU time"), the function
  list of elforeign/nfs-carbon-mac (32,348 starts).
- No news: UG2 0.9.10/0.9.11 (online, car packs), UG1VITA, Most Wanted ports, Mac v1.1.0, Android v0.1.17.

## After the split: fewer engines do not help; the mixer loop sleeps while it is behind (2026-12-24, 18:00)

- **`engine_audio_keep` inside one race (gt73, run mix6: modes off, off+k5, off+k3 every 10 s; valid, 0 errors).**
  The game makes five engine objects, so k5 is a second control. In-place service 5.46 / 5.63 / 5.38 ms per chunk,
  mixer CPU 8.59 / 9.05 / 9.47 ms, the game thread's wait for critical sections 3.8 / 2.9 / 3.0 ms per frame: no
  difference beyond the spread of the two controls. All engine synthesis is 650 ms per 5 s (13 % of the core);
  muting two of five could save 5 % at most. Dropped.
- **The loop 0x008a7de6 (read from the disassembly).** Per pass: frames to mix 0x008a7c75 = the distance from the
  mix position to (write cursor + lead [this+0x50] ms), rounded up to 256, from the buffer's cursor (not from the
  clock: the clock path is the one with [this+0x94] set, which renders nothing); more than half a ring counts as
  nothing to mix (the ring skip). Then one update + render per 256 frames, the lead controller 0x008a76e5 (raises
  the lead after a late pass), and the pass ends with Sleep(next pass's time - now), where the next time advances
  by 10 ms per pass, and with **Sleep(1) when that time is already past**. A mixer that is behind therefore still
  sleeps a millisecond or more per pass. The paced clock (audio_paced_step) only feeds this schedule.
- **The late sleep is not a lever (gt74: `audio_late_sleep_us`, mode suffix `+sN`, the mixer thread's sleeps by
  requested time and its waits for critical sections in the "mixer: mode" line; the count of thread-dependent calls
  is gone from kernel32).** Run mix7 (Quick Race, valid, 28.5 fps, 0 errors; modes off / off+s250 every 15 s): 428.3
  against 424.2 chunks per 5 s, 1.06 against 1.49 rings lost. The accounting closes (CPU + sleeps + lock waits =
  11.5 of 11.7 ms per chunk; lock waits under 0.1 ms per chunk, so the mixer does not wait for the game thread).
  With the shorter sleep the passes more than double in the windows that lose sound (about 600 against 250 per 5 s
  for under 400 chunks): most passes find nothing to mix, the Sleep(1) is the loop's poll while it has caught up
  with its target or waits out a skipped ring (half a ring = 255 ms without mixing, which is the idle time of those
  windows). Career soak mixs1 (gt74, mode per race start off / off+s100, 7 races, 19.1 min of driving, 0 errors;
  the bot led, so no fps from it): at equal CPU per chunk the s100 windows make 3-10 chunks more per 5 s where
  50-120 are missing (work/mix_windows.py LOG --bins). Closed; the setting stays at 0.
- **Size of the overload (mixs1, work/mix_windows.py): at career race starts the mixer thread needs up to 14.8 ms of
  CPU per 256-frame chunk against 11.61 ms** (14 of 222 racing windows over the budget, 8 over 13 ms; Quick Race mix7:
  up to 12.04 ms). Those windows write 264-393 of the 431 chunks; the run lost 36.9 rings (1.9 per minute). Of each
  extra millisecond per chunk 0.42 is the block service 0x0089f9fd and 0.58 the rest (render, bank routines).
  The earlier reading "short of wall time, not CPU" (from run mix5's off mode) is withdrawn: the thread is short of
  CPU, as run snd2 had said.
- **The game's mixing rates (0x008a815d, read from the disassembly):** after GetCaps it keeps those of its list
  0x00a04240 (22050, 24000, 32000, 44100, 48000 Hz and two empty entries) that lie between the device's lowest and
  highest rate and open (0x008a7931). That is why `audio_max_rate=16000` mixed at 48000 in run snd3: no entry was
  left. Now a rate under 22050 goes into the first empty entry (src/nfsc/main.cpp, [0x00a04254]).
- **Run mix8 (gt75, `audio_max_rate=16000`, Quick Race, valid: two or more cars close 100 % of the time, 28.8 fps,
  0 errors, battery 89 %): the first race today without a lost ring.** The game opened its buffer at 16000 Hz
  (312.5 chunks per 5 s; every window wrote 309-319), CPU per chunk up to 13.72 ms against a budget of 16 ms, net
  played - written -384 frames, "lost" 1152 frames = 0.1 ring (Quick Races at 22050 today without the split, work/audio_loss.py: 0.7 rings in mix6, 2.3 in mix1, 3.6 in mix7).
  The work is not all per frame: per chunk the block service rose from 6.3 to 7.9 ms (it follows time: 543 -> 494 ms
  per second) while the rest stayed at 5.7 ms (490 -> 362 ms per second); the worst window fell from 1037 to 857 ms
  of CPU per second. For the heaviest career window (14.81 ms at 22050 = 1276 ms per second) that predicts about
  1090 ms per second: still over, by 9 % instead of 28 %. Soak mixs2 at 16000 measures it. What 16 kHz sounds like
  (8 kHz bandwidth against 11 kHz) is for the user's ear; the default stays 22050 until then.
- Correction to the section above: in run mix5 "off" always followed "2/13", which starves the mixer, so the off
  mode's 424.5 chunks and its loss carry that mode's backlog (and a skipped ring is idle time by the mixer's own
  rule). The mechanisms of the placements stand; their fps order rests on 2-3 windows each.

## 16 kHz in the career soak: no repeated sound; a freeze at the safe-house jump (2026-12-24, 19:15-20:20)

- **Soak mixs2 (gt75, `audio_max_rate=16000`, 7 races, 19.4 min of driving, 28.4 fps 3D mean, 0 errors, battery 89 %
  on the charger):** no window over the 16 ms budget (highest 14.21 ms of CPU per chunk, 20 of 227 racing windows
  over 12.3 ms), every window wrote its 312-319 chunks, net played - written +384 frames: **no ring heard twice,
  against 36.8 rings (about 19 s of repeated sound) in soak mixs1 at 22050 an hour before** (work/audio_loss.py,
  work/mix_windows.py LOG --bins). The estimate above ("still over by 9 %") was too pessimistic. The user said
  "I think sound is ok" while this soak was playing; whether that was a verdict on 16 kHz is asked. Default
  unchanged (22050) until answered. The sound work stops here whatever the answer; only the default rate depends on it.
- **Freeze (user: "It hang up"), same run, after its 1500 s of measurements:** in the free roam after race 7 the test
  bot's `bot_safehouse_s=40` called JumpToSafeHouse; "Loading.fng" came up and no frame followed for 150 s until the
  soak script closed the game (script exit 0, Vita restored, user's save put back). Three earlier jumps in this run
  and six in mixs1 went through. From the log (work/vita_mixs2_hang.log):
  - The game thread's exception frames are 006b7930 (main loop) -> 00761150 (sim step) -> 00671660 (the jump
    event's handler: "LoadFrontEndSoundBanks()", then `[0xa97a7c]->vtable[0x11c]`) -> 00579180 (deletes the object at
    [this + 0xb0]); its registers have esi = 0x00b70650 (the track streamer). **Likely** the streamer's wait
    **007a7e30** (not pinned: esi = streamer also fits the loops at 007a7eec and 004590c5, and the 8 on the stack
    may be the jump event's own argument, 006715d0(8, 0)): `while ([s + 0x1f0] || [s + 0x24] + [s + 0x28] < [s + 0x32c])
    { 007a7230(s); 006b68d0(); Sleep(8); }`.
  - It never ends although nothing is in flight: "the loader pump spins without a frame (64 passes, job queued: no,
    issued reads 0)", the execution lock free, no thread waiting for it. Room is not the reason: 10 s earlier the
    track part had 44.4 MB free (largest 36.7 MB), the car part 22.9 MB, "not loaded 0 sections".
  - Not known: the streamer's fields, the state of our sliced loader (load_slice: a pass parked? a section left
    hidden in state 0x103?), of the city pack loader, and whether the file changes of 94b299f / fffd5c5 or the
    16 kHz setting play a part. The sound thread ran normally throughout.
- **gt76:** the stall report now prints that state ("loader: streamer ...", "loader: callback queue ...", the
  sections that are not loaded with their state and first words, "loader: sections by state", load_slice and city
  pack state; src/nfsc/load_trace.cpp loaderStateReport, called from main.cpp's memory report).
- **Next (the Vita is the user's from 20:05, work/.vita_hold):** loop test work/nfscvita_jump1.cfg (career save,
  free roam with the AI driving, JumpToSafeHouse after 20 s, world map `circle` back to free roam; about one jump a
  minute) on gt77 at the default rate; a freeze then gives the state. The loop has no races, no GPS warp and half
  the roam time, so a clean run only says "not reproduced without races", not a rate; then the unchanged hitch4
  soak at the default rate on gt77, which is also the control for the 16 kHz setting.
- **gt77 (20:45):** the "pump spins" line on the game thread itself now names the wait loop: the host address the
  service's caller returns to (with the address of `nfsc::sub_6b68d0_anchor` printed beside it: caller - anchor +
  the anchor's address in work/gt77.elf, then the symbol table), the streamer's condition fields, the loader's
  counters, guest esi / edi / ebx and the load_slice state, at the first yield and again after 1000, 10000 and every
  50000 yields (whether anything moves). The 150 s of this freeze hold no "load_slice: 10 s" line: that line is
  printed only when a pass parked, so either every pass ended without parking (nothing to load) or the service's
  wrapper did not reach the fiber; the new line tells.
- **How rare:** all kept logs counted (work/vita_*.log, lines "bot_safehouse:", a jump followed by "stall: no frame"
  and no frames after it): 915 jump lines in 163 logs since 12-01, live copies counted twice, one freeze (this
  one). A rough count and my criterion can miss a log that ends early, but the freeze is rare, so 25 jumps will
  probably not reproduce it: every further soak runs on the build with the capture instead.
- Streetlights "blinking sometimes" (user, 19:13): not located (see the handoff note); the user has not said yet what
  exactly blinks or whether v0.9.0 does it. Version: the next release is v0.9.1 (user; the Russian fork's updater
  asks its own repository, so the shared number is only a naming matter).

## New career from the first race: mapped and driven (2026-12-25)

User: before v0.9.1 is published, a test of a brand-new career. The route (docs/MENU-PATHS.md "Career: start a NEW
career" and "Safe house: the career menu") was mapped with probes newc1-newc14 and runs newcar1-newcar10 on the test
builds gt78-gt83 (gt83 = gt77's freeze capture + 16 kHz default + the bot settings below).

- **Result so far:** the opening (name, canyon drive, class choice, crew lesson, scripted drive, crew screen, logo)
  ran five times without an error; run newcar7 drove it and the first real race, runs newcar8-10 continued from the
  autosave: newcar10 did 6 races and 5 safe-house jumps in 22 min, 0 errors, 0 missing functions, 29.2 fps mean in
  3D, 0.5 ring of repeated sound in 19.3 min of driving (16 kHz), no freeze, battery 89 %. Every stop on the way was
  the bot's path (a question answered No, a menu entry, the lesson's button), not the game.
- **Bot additions (uncommitted):** `bot_crew_any` (presses the crew button in the crew lesson, switches an active
  member off after 5 s), `bot_warp_event` (GPS warp also inside an event; the first scripted drive has the GPS off,
  so it only logs there), catch-all rule `.fng=...` in the cfg. `bot_nitrous` / `bot_power_gear` break the lesson's
  last step and are needed to win afterwards: stage 1 work/nfscvita_newcareer.cfg (to the autosave after race 1),
  stage 2 work/nfscvita_newcareer_cont2.cfg.
- **Watcher / scripts:** live_watch.py ends a run that stays in the menus (game flow 3) over 8 min and when
  work/.end_run exists; career_soak.sh retries the put-back of the user's save until the hash matches (the upload
  failed twice after 45-minute runs, curl 55, and left ATurbo missing until it was put back by hand).
- **Controls of the day:** soak77 (gt77, 22050 Hz): 7 races, no freeze, 18.2 rings repeated; soak78 (gt78, 16000 Hz
  default): 6 races, 28.2 fps 3D mean, 3.0 rings, no freeze. The freeze capture named the wait loop in three
  harmless short waits (nfsc::sub_7a7e40 twice, sub_55cf50 once); the freeze itself has not come back in about 30
  safe-house jumps today.
- **Before publishing v0.9.1:** the same new-career test (both stages) on the release build; test profile "aaa"
  (folder Aaaa on the Vita) to remove afterwards.

## Crash on leaving the in-race Video options (user, v0.9.0, 2026-12-26): fixed

- Route: race, pause, OPTIONS, Audio (Done), Video (Done without a change) -> "dynamic_call: address 0 called".
  Reproduced at the first try with the bot (runs vidopt1-3, builds gt84-gt86, same registers each time:
  eax 01a233b8 ecx 0 edx f1000014 edi 01d3f420).
- Cause: leaving the Video page sets the byte 0xab0b25 (setters 0x4a51cd, 0x5cb71e). 0x7311b0, the first call of
  the display function 0x699230 (0x69925e), then resets the device through 0x72b370 (every effect released and
  recreated, about 1.2 s) and clears the byte (0x73123b). With hud_ahead (v0.9.0) the game thread drew the menu
  (0x5915d0 -> 0x5f9e40 -> 0x5f7000 -> 0x571d80 -> 0x599370 -> 0x71c770 -> 0x714640 -> 0x7141d0) beside that
  reset: [[0xab0ba4] + 0x44], the wrapper's effect, was 0 and `call [esi + 0xd0]` read its target from guest
  address 0xd0. The Audio page sets no reset, so it did not crash; run regopt4 (v0.8.6, before hud_ahead) passed
  the same reset.
- Fix (display_thread.cpp hudAheadRun): no runner while 0xab0b25 is set (counted as "sat out"). Run vidopt4
  (gt87): reset done (all 30 effects recreated), 1 sat out, 0 errors, the bot went on through the pause menu.
- The report for a call of address 0 (winapp.cpp callAddressZero) read guest memory at edx and died there
  (edx = 0xf1000014), so the user's log ended after the register line. It now prints the guest stack and the host
  stack (code addresses, to resolve with llvm-nm: host address - (logged callAddressZero - its ELF address)) and
  syncs the log first. Recompiled calls push no guest return address: the guest stack list shows only handler
  addresses of live frames, the host stack names the real chain.
- A release has no ELF: work/crash_1226/self2seg.py unpacks game.bin from the VPK, findfn2.py finds
  callAddressZero in it by shape (v0.9.0: 0x81b1e6c6).

## v0.9.1 release build: new career from the first screen (2026-12-26)

Build build-release-clangpgo (PGO, with the Video options fix), test profile deleted first, battery 89 % on the
charger throughout, the user's three saves equal to their copies afterwards.
- relnew1 (work/nfscvita_newcareer.cfg, 23 min): name entry, opening drive, car choice, crew lesson, crew screen,
  world map, 5 race loads (4 different). 0 errors, 0 missing functions, fps 3D mean 29.0 (min 22.2). Ended by the
  watcher: the bot lost the same race twice (no nitrous in this cfg).
- relnew2 (work/nfscvita_newcareer_cont2.cfg, from the autosave, 12 min): 2 races, the safe house, SAL hired.
  0 errors, 0 missing functions, fps 3D mean 28.0 (min 19.1). Ended by hand: with SAL hired the crew screen opens
  on SAL, where `cross` is "View Bio Video" (FEAnyMovie), and the rule pressed it again and again. Route note in
  docs/MENU-PATHS.md.
- These fps figures are career races with the boosted test car, not the test race among other cars: the README's
  26 fps stays as measured on 12-22.

## Slow exit from the in-race Audio page (user, v0.9.0, 2026-12-26): settings file written once

Leaving an options page makes the game write all its options one value at a time (0x711bef: RegCreateKeyA, about
twenty RegSetValueExA, RegCloseKey at 0x711e0f). Each value rewrote registry.txt (temp file, remove, rename): 20
writes, about 2 s on the memory card in the user's log (a 10 s frame report stretched to 12.0 s), 0.7 s in run
vidopt5. Now an unchanged value writes nothing and changed values are written once at RegCloseKey / RegFlushKey
(a key left open: after one second, at the next value). Run vidopt6 (work/gt89.self): Audio page left without a
change = no write; one Video option changed = one write ("registry: changed values written at the close of the
key"); 0 errors, 0 missing functions.

## Race figure on the published v0.9.1 build (2026-12-26)

Runs relrace1 / relrace2 (the v0.9.1 game.bin from the VPK, default settings, Quick Race, bot at power 1, no
diagnostics but race_pack_log): both valid by work/valid_race.py, 28.9 / 29.0 fps mean, median 29.6, slowest 10 s
window 24.6 / 25.0; two or more cars within 100 m 59 % / 62 % of the time; 0 errors; battery 89 % on the charger.
Same level as mix8 of 12-24 (16 kHz, 28.8 fps, cars close 100 % of the time); the 22 kHz runs were 26.5 (mix5).
README figure changed from about 26 / 24 to about 29 / 25. No live picture in these two runs (the cfg had no
periodic screenshot, look.sh only fetches the newest one): keep screenshot_every in race cfgs.

## Stutter at the race launch: the render thread stood behind the display thread (2026-12-26/27)

Quick Race, 8 cars, Low. From the pre-start camera to a few seconds after the launch every third present took
80-95 ms (hitch_log: "resolve" 25-33 ms instead of 5-8, "lists" 31-39 instead of ~10, the render thread's CPU time
only 20-25 ms): 23-38 presents of 70 ms and more per run in nine runs (hit1-hit7, psl*, lend0, mv0).

What it was not:
- Not the particles as such. With g_ParticleSystemEnable off (debug_poke=a6536c=0) the slow presents drop to 3 / 6
  (hit3, hit5), but the particles only add the last few ms: ~200 draw calls at the launch (1715-1771 calls a frame
  against 1539 without). Frame dump pd1: the peak triangle count is the pre-start camera (eight cars close up,
  IDI_WORLDBONE_FX), the particles are one draw of 2288 vertices there.
- Not fill rate: a size limit for the particle quads (65 / 40 / 25 % of the screen, runs psl65/40/25) gave 25 / 23 /
  23 slow presents with the same breakdown; "scenes" stays at 1 ms. The setting was dropped again.

What it is (sampler_thread=render, runs hit6, hit7, corel2, corel3; the sampler now records the status of a thread
that is not running and has no wait type, and takes its stack): the render thread stands by (status 4,
SCE_THREAD_STANDBY: it has work, in the middle of resolveFrame / memcpy / recordLists, and no core) for 12-17 ms at a
time, twice per three frames. In those samples the display thread (priority 64, core 1, the render thread's core)
runs in 93 %, the game thread on core 0 in ~40 %: it waits for the display call, 22-23 ms of a launch frame (10 ms
of a normal race frame), and its core runs nothing. At the launch the display call (27 ms, half of it CPU) and the
render thread (20 ms of CPU) do not fit on one core, the render thread falls a frame behind (three frame slots) and
catches up two frames at once.

Fix: `render_lend` (default on with core 3; platform/corelend.h, gxm_device.cpp, display_thread.cpp). The game
thread moves the render thread to core 0 right before it blocks for the display call at MainLoop's frame end
0x726310; the display thread moves it back to core 1 at the end of its call, before it wakes the game thread.
- A mask of both cores does nothing: the kernel leaves the standing thread on core 1 (lend1 / lend0, gt93: 26
  against 27 slow presents; the thread was on core 0 at 7-32 % of its checks). The mask has to exclude core 1.
- gt97 / gt98, on and off alternating (mv1, mv0, ev1, tra1, trb0, trc1, trd0), 0 errors in all. The runs are not
  one race: the list entry does not fix it (below), and two start grids came up, a long one (cars 3-26 m from the
  bot at 0 s, "L") and a compact one (3-9 m, "C"). Slow presents by grid:
  | | on | off |
  |---|---|---|
  | L | 1, 1 (mv1, ev1) | 19, 23 (trb0, trd0); earlier builds 27, 21, 28 (lend0, corel2, corel3) |
  | C | 2, 1 (tra1, trc1) | 22 (mv0) |
  Longest frame of the launch windows ~80 ms on against ~103 off.
  Race fps by valid_race.py (mean / slowest window): L on 28.9 / 26.7 (mv1), L off 27.3 / 22.8 and 28.1 / 22.7;
  C on 28.0 / 25.0 (trc1; tra1 invalid, five windows), C off 28.0 / 23.8 (mv0). The mean is unchanged within the
  run-to-run spread; the slowest window (the launch) is 2-4 fps better.
- Career soak with it (lendsoak, gt99, 25 min, the soak's own career): 0 crashes, 0 missing functions, the only
  error line the soak cfg's unknown setting bot_trap_log; 28.5 fps mean in 3D (137 windows, min 21.5), battery 88 %
  on the charger throughout. (The soak's "Aname differs from the backup" was the user's own play on 2026-12-26
  between runs hit1 and hit2; the reference copy in work/soak_backup_1220 is updated.)
- The log line "display_overlap: 10 s ..." ends with "core lent to the render thread N times, on it at P per mille of
  its checks".

Test tooling from this: `bot_qr_event=N` (the Quick Race list's entry, 0x00a5ec78; it does not fix the race), sampler: status of typeless
waits (wait id 0xf5000000 | status) with stack, and "sampler: the sampled thread stood by in 2000 samples" with every
thread's state in those samples; work/render_timeline.py prints the sampled thread ms by ms between frame marks.

## After the launch fix: where the race stands, and what did not help (2026-12-27)
All on Quick Race, Low, standard power, builds gt100-gt103 (16e8834 plus diagnostics), 0 errors apart from the
attract movie's two lines, battery 88 % on the charger in every run.
- New in the hitch log (`hitch_log=on`): "hitch: 10 s, N presents came 41.7 ms or more after the one before, M of them
  58 ms or more (longest X)": every late picture, whatever held it up (frame_parts.cpp). A race of 120 s has 200-530
  late presents (6-15 % of the frames), 23-72 of them two refreshes late.
- Lending the core at every barrier site instead of the frame end only (runs rsb1, lf1, lf2, lp1a, lp1b): lends in
  every frame (263-291 per 10 s against 102-136), the render thread's standby 1.30 against 1.53 ms a frame with the
  sampler on, but the races are the same: 28.9 29.1 29.1 28.7 fps (11 windows) against 28.9 29.2 (mv1, ev1), 0-1 slow
  presents in both. Not taken; the tree keeps the frame-end site.
- What a long game-thread frame is made of (hitch_ms=55, runs lf1, lf2: ~105 frames over 55 ms and ~35 over 66 ms in
  130 s of race): the largest part is "outside the calls" in 45 of 104, then the loading service 6b68d0 (18), the
  sound update 521fe0 (15, 30-47 ms: the sound lock), 7dcd20 (12), the streamer 7a7e10 (9, up to 58 ms), the sim
  5612c0 (5; the first frame after GO is 135-140 ms with 90 ms of sim). 7a7e10, 7dcd20 and 6b68d0 hold barrier
  sites (7a7060, 7a2a20, 6ad8f0): their long times, like "outside", are the wait for the display call. A display
  call of 30-48 ms (a temporary line, not in the tree) spent 15-25 ms waiting for a frame slot, i.e. for the GPU or
  for the 30 cap: the long frames are mostly back-pressure from the picture side, one missed refresh each.
- Slow windows are now the ones where the display waits for the GPU: per 10 s window the share of frames that waited
  is 0-24 % at 29.3-30.0 fps, 33-50 % at 28.2-28.6, 55-76 % at 27.2-27.8, ~100 % in the launch window (24-25 fps).
- Window by window at equal traffic (work/pair_stats.py) the race is at the cap now: 29.2-29.9 fps a run, each car
  within 100 m costs 0.04-0.09 fps (0.70 on 12-22).
- Car reflection at half rate (`envmap_interval` above 6, a face every second frame; tried, not in the tree): 300
  faces per 600 frames instead of 600. No gain seen, but NOT settled: three of the four races (em3a, em9b, em3b) were
  invalid (the bot led alone); the one valid race with it, em9a, had 29.0 fps, as the valid ones without (28.7-29.1).
- The launch (three 10 s windows after "race_order: 0 s", work/launchcmp.py; the lowest of the three): 24.3-26.2 fps
  in 13 runs with render_lend on (mean 25.1), 21.7 and 22.2 with it off (lp0a, lp0b, same build gt102): the fix is
  worth about 3 fps there. The GPU is waited for in ~85-100 % of that window's frames, 32-53 thousand triangles a
  frame against 21-32 later.
  `race_car_lod=1` (opponents one model level lower, 1..4 -> 2..4): 24.1 25.6 25.7 (cp1, cl1a, cl1b; mean 25.1): NO
  gain, and in the close-ups before the start the opponents' bodies are visibly angular (shots cp1). Stays off.
- One frame 1.2 s after GO taken apart (debug_frame_dump, run fd1, frame 2551: 2100 draws; 150 and 300 frames later
  1097 and 1038): world with normal map 585 draws (207-248 later), opponents (IDI_CAR_FX lowlod) 317 draws for seven
  cars (81 and 10 later), prelit world 156 (20, 13), plain world 288 (174, 122), the player's car 58, seven skinned
  draws (IDI_WORLDBONE_FX: the flag girl), particles 2. The launch is heavy because the whole grid and a long street
  are in view, not because of smoke.
- gpu_time caveat: the display target's scene ("960x544#0") counts the wait for its display buffer as fragment time
  (fStart = the scene before it ending), so it reads 11 ms in a capped window (pd2, before the start) against 2.6-3.1
  when the GPU is the limit; "GPU busy" of such a window is too high by the same amount.
- Test races: at standard power the bot broke away in 5 of 16 Quick Races of this day (lp0a, lp0b, em9b, em3b: a clean
  start, first at 15 s with 9.5-9.7 % of the race against 5.7-8.3 %; em3a later): invalid for a figure among other
  cars. New `bot_pack_hold` (with `bot_pack=on`; default 1 = off): the bot's engine
  runs down to that factor while it leads the middle car of the others by 10-60 m ("race_pack:" lines end with
  "held at xN"). Runs hb1-hb3 (gt104, bot_pack=on, bot_pack_hold=0.6): all valid, two or more cars within 100 m
  97-100 % of the time; in hb2 and hb3 the bot led by 59-98 m after the start, ran at x0.60-0.75 and was back in
  the pack within 30 s. 28.7 29.2 28.6 fps, slowest window 26.7 27.6 25.5. Test races use these two lines from now on.

## Hidden scenery was shaded: solid draws write alpha 0 (2026-12-27)
Builds gt105-gt109, Quick Race, battery 89 % on the charger in every run, 0 errors apart from the attract movie's lines.
- Tool: `debug_skip_cycle` with `debug_skip_frames=1` leaves out another group every frame and `gpu_time=on` logs
  "gpu_group:" lines per round, so one race gives paired GPU times per group (vertex/fragment). Groups: an effect's
  name, also with +add, +blend or +solid; or a DrawVariant that draws another way: mask_game, sky_blend, sky_old,
  hl_plain. The picture flickers in such a run. The frame dump's draw line has the primitives and the colour mask.
- What the fragment time went to (sg1, sg2, sh1, sh2; of 26-29 ms in the launch / 21-22 ms later): IDI_SKY_FX
  11.4-12.2 / 6.3, IDI_WORLD_FX's additive glows 7.5-9.8 / 2.2-2.3, all of IDI_WORLD_FX 10.4-11.9 / 5.1-5.5.
- **Cause**: all of the game's solid world, car and sky draws have D3DRS_COLORWRITEENABLE 7 (alpha left alone: the
  scene's alpha is the bloom mask, DownScaleForBloom's rgb^3 * a; only the additive glows, flares and a few prelit
  draws write it, mask 0xf). A masked write needs the old pixel, so the GPU handled them as translucent and shaded
  everything hidden behind them. Now `solid_alpha_zero` (default on): solid depth-writing draws write alpha 0, the
  clear's value (render::ColorMaskZeroAlpha, blend factors ZERO/ZERO for alpha). Only a glow's alpha under a car drawn
  over it later is lost.
  mask_zero against the game's mask, fragment ms per frame: countdown 9.6 / 9.6, launch 8.4 / 9.0, rest of the race
  5.9 / 5.8 (mz1, mz2); alpha 1 instead saved the same but would have made the whole scene bloom by the shader's text
  (not visible in the standing pictures of sk3, Low).
- `sky_lean` (default on, csky2_v / csky2_f): the sky's terms in fewer instructions (largest difference 0.002 of a
  colour step in a float64 check, half precision not included): 3.1 / 3.5 ms in the launch, 2.1 / 2.0 later (sk1, sk2).
- `sky_solid` (default on): the sky's second layer, blended by an alpha that is always 1, drawn solid. No gain by itself
  (sk1, sk2: 0.0 +- 0.2, measured while the masked writes still made it translucent); not measured with the fix.
- A headlight program with interpolated instead of dependent texture reads (cworldhl2) was SLOWER by 0.7-1.4 ms (sh1,
  sh2) and is gone. World draws without the headlight term (hl_plain) are the upper bound of leaving it out for
  distant draws: 2.8-3.3 ms, measured before the alpha fix.
- Pictures: standing car on High (sk4), new against the game's masks: as far apart as two pictures of the same kind.
- Races without any switching, all valid, fps of 11 windows:
  Low: new 28.9 28.9 (ha1, ha2), old 28.5 28.6 (hz1, hz2); lowest launch window 25.5 25.6 against 24.2 23.4; late
  presents 352 354 against 453 464.
  High: new 25.0 26.3 (hi1, hi2), old 26.3 25.8 (ho1, ho2): NO gain in the mean; the three launch windows 24.7 24.7
  against 23.5 21.9. GPU busy 31.0 31.5 ms against 35.4 37.4, fragment 24.2 25.4 against 32.3 34.1: the GPU is no longer
  the limit after the launch on High; windows of 21-25 fps with 28-31 ms of GPU remain, so the limit is on the CPU side.

## User test of gt109: a crash, the start girl, blinking lights (2026-12-27)

- **Crash "guest memory exhausted (requested 4194304 bytes)"** (work/user_gt109/nfscvita.log, 23 min of career play,
  third race load): the second of two 4 MB lock buffers (a 1024x1024 car skin composed from another) found 29,620 KB free
  in 76 ranges, the largest 3,164 KB, after every reclaim step; 7 MB of main memory and 18 MB of contiguous memory lay
  unused outside the arena. Not from the drawing change: the arena was down to 840 KB in the first minutes.
  Fix (memmap.cpp placeOutside): a texture lock buffer that fits nowhere gets a memory block of the Vita's own; its guest
  address is its distance from g_guestBase (mod 2^32). d3d9_resources.cpp keep() frees it once its upload is done.
  `debug_texlock_outside=on` sends every lock buffer of 3 MB or more there (runs bg1-bg3: 32+ blocks, no errors, car
  paint right in the pictures).
- **The start girl "messed up for 1-2 frames"** (user; only in the intro of a freshly loaded race, a restart has none).
  A skinned record's pose (+0x3c) is the character's live matrix array; 00714cc0 picks 16 matrices from it when the
  record is drawn, on the queue thread, while the game thread's simulation already writes the next frame's pose.
  `debug_bone_check=on` (d3dx9_fx.cpp) counts matrices that leave their pose for 1-3 frames and come back, and frames
  whose meshes disagree about a shared bone. Fix (flush_offload.cpp copyPoses, setting `flush_pose_copies`): each job
  draws with copies of the poses made when it is queued, like the view blocks. Same test (cfg
  nfscvita_bg2, 600 s, fresh quick races): without the copies (gt112, bg2) 120 glitches in 5,200 skinned frames, meshes up
  to 1.8 apart; with them (gt113, bg3) 1 in 5,119, no torn frame, one pose of 51 matrices per job. The 1 (frame 4328) is
  the detector's: a pause over 6 ms after mesh 0 split one frame in two (mesh 1 counted as mesh 0, the rest shifted by one).
  Torn-frame counts of the two runs do not compare: gt113 ignores differences under 1e-4.
- **Some lights are meant to blink** (the irregular beat was the port's fault, next items). 0073a1f0 flips four switches with timers of 0.5, 0.4, 0.45 and 0.33 s
  (0xb42f08..0xb42f14); the scene's flare pass 007507d0 leaves out flares of types 0x11, 0x12, 0x13 and 0x1d while their
  switch is off (0x1d = the lamps on the bend signs, per the Mac port; 0x11 and 0x1d pick one of the four by position,
  so neighbours blink out of step). That the traffic lights are one of the other types is inferred, not checked.
- **Streetlights going off and on at the launch.** The glow batch 0xb4cf28 holds 128 quads (2 per glow) in the original
  and drops the rest; near the start up to 268 are wanted. Run fl128: up to 76 views full in 10 s. main.cpp
  flareBatchLength raises it to 512 (setting `flare_quads`), only the used part is uploaded: never full (fl512, fl3).
  512 costs no speed: 27.2 and 27.9 fps against 27.0 and 27.6 with 128 (gt121, Medium, runs fq*).
- **Yellow lamps "sometimes they blink, sometimes they stop"** (user, gt115). The display call's clock step [0xa996f8]
  was cleared by the frame end 006a2610 while the overlapped call still ran. Everything the display call animates by itself
  uses it (lamp switches, particles, rain, scrolling textures). Fix: display_thread.cpp worldStepEnd / worldStepDone,
  setting `display_step`. `flare_log=on` logs the step's sum and the switches ("blink:"). Same race, Medium:
  without (gt116, bl1) 4.5-6.0 s of clock per 10 s, a switch stood for up to 5.4 s; with (gt120, bl4) 9.9-10.1 s per
  10 s, all four switches within 0.28-0.58 s. No errors; 26.7 fps without, 27.4 with (no cost seen; single runs).
  No lamp dropped out of the light list in any run (0 gaps). gt117 (bl2) did nothing: s_started ends at 0x699230,
  before the frame end.
- **Low and Medium** (gt113, valid races): Low 28.9 and 29.3 fps, Medium 28.1 and 27.4.
- **The lamp clock equals the game's own clock** ([0xa62f04]), slow motion included: 636.9 s each over 68 windows (cs29).
- **Free roam and career with the new drawing** (gt120, Medium): 7 min free roam 29.8 fps (fr28), 40 min career, 10
  races, 28.5 fps (cs28); no errors but the known last frame of the attract movie.
- **Graphics memory full on Medium** (career runs cs29, cs30). Two faults:
  1. Every glow upload took 88 KB (512 quads) for a few dozen used ones: 900+ failed allocations, rescued. Now an upload cut
     by the UnlockExtent hook takes only its own bytes (d3d9_resources.cpp TrimmedLock).
  2. A race load found no 173 KB for a vertex buffer and the game stopped (call to address 0), with 18 MB free in the
     movie decoder's phycont reserve. The heaps now borrow from it in 1 MB chunks when all else is full (gxm_render.cpp
     addChunk, setting `gpu_reserve_borrow`); a movie that then finds too little should play from the software decoder (not
     tested). Proof with `debug_gpu_squat_kb=26624` (gt124): off (sq0) the same crash in the first race load; on (sq1) 11
     chunks borrowed, race to the end, no errors, 27.0 fps.
  Vertex/index data peaks at 45-52 MB on Medium, 33 MB on Low (lw1).
- **World Detail above 1 crashes at a race load** (run r92, 2026-12-28, first v0.9.2 build): a player's registry with
  g_WorldLodLevel 3 (gfx_detail unchanged, so no preset is written over it): textures 113 MB, everything incl. the movie
  reserve used up, call to address 0. Test cfgs whose gfx_detail differs from the registry's VitaDetail overwrite the
  value, so no earlier run saw it. Fix: main.cpp worldDetailPresent keeps [0xa65370] at `world_detail_max` (default 1).
  Same registry with it (r93): textures 48 MB, no errors, 26.3 fps (the player's other options near maximum).
- **Graphics memory completely used up (after v0.9.2; gt126).** Tests with `debug_gpu_squat_kb` on Medium:
  - mv3 (v0.9.2, 20 MB blocked, 29 min, 8 races): 58 chunks borrowed, 0 errors, 28.7 fps.
  - mv2 (v0.9.2, 26 MB): crash at the second race load, 4 KB index buffer failed with 8 MB of holes in the texture heap.
    Fix: gxm_render.cpp allocateFrom puts a buffer into a texture-heap hole as the last resort. Same save, mv4: 4 races,
    over 256 buffers placed there, no crash (two 4 MB skins missing).
  - mv8 (v0.9.2, 40 MB, new career): a movie with the reserve borrowed plays from libavcodec at 54 ms a picture (slow, no
    crash). The next movie's hardware decoder took the last memory, then the movie's own 2 MB texture failed: call to
    address 0. Fix: video.cpp Stream::start gives the decoder back unless both movie pictures still fit
    (Device::texturesFit). mv9: that movie plays from libavcodec, no crash.
  - Without a block (gt126): mv10 both story movies from the hardware decoder; cs33 (Medium career, 29 min, 8 races) no errors.
  - work/newcareer_movie.sh = two story movies within 3 minutes, no map route needed.

## What could still shorten the display call (2026-12-28, after v0.9.2)

- Profile dp1 (gt126, Medium, Quick Race among the other cars, valid, 25.5 fps, sampler_thread=display): the display
  call takes 18-22 ms, the game thread has 8-9 ms of its own work beside it and waits 10-13 ms. Self time is flat:
  native 0079fdb0 1.9 ms, 0079afa0 1.4, 007de460 1.1, lockedCall 0.9, 00746a00 0.8 per frame.
- **Display call beside the next frame's simulation (overlap B): not worth it.** The simulation flush 005612c0 against
  the census of 2026-12-13 (guest stacks left out; work/sim_order.py): counting every known conflict, 1.6 ms (median 1)
  of it could run before the first conflict; with only the conflicts seen in 20 or more of 541 frames 4.0 ms. That is
  hundreds of shared places to guard for at most 4 ms.
- The game thread's CreateIndexBuffer still ends the window early in 21-31 % of the race frames. window_buffers
  (12-22) removed exactly this wait and gave +0.2 +- 0.3 fps: not tried again.
- Order of the call (work/display_order.py): scenery walk 007a4ba0 first, then the main view 0072e5b0; the game thread
  is idle from about 40 % of the call on. After that point run the cars 007cca20 (~2.8 ms) and the particles 0075aa10
  (~1.3 ms): candidates for the game thread, as the HUD (hud_ahead). The cars write the shared draw list.
- **What a millisecond is worth (delay_probe=3000, gt127, runs pr1 26.3 fps and pr2 27.7 fps, both valid, Medium).** Blocks
  of 24 race frames in turn: nothing, the display call 3 ms longer, nothing, the game thread 3 ms longer before it starts
  the call. 78 rounds, the capped rounds after the finish left out: display +0.78 +- 0.30 ms per frame, game thread
  +1.71 +- 0.39 ms. So 0.26 ms of frame per ms of display call and 0.57 per ms of the game thread's own part. A saving
  should give no more than a delay costs (the frame follows the longest chain): cars and particles on the game thread
  (~4 ms) = about 1 ms, +0.7 fps at best: **not built**. It agrees with hud_ahead (~4 ms moved, +1 fps). The game
  thread's part before the display call (simulation, front end) is worth about twice as much per ms.
- The simulation flush (10-11 ms per frame) is flat as well (samples_fps1, self time under 005612c0): 00817090 0.27 ms,
  008078f0 0.26, 00813290 0.19, the next ones below 0.2. Its five largest collision functions made twice as fast would give
  about 0.5 ms, so about 0.3 ms of frame. No single function left on either thread is worth a native by itself.

## Long frames: the render thread behind the display thread again (2026-12-28 evening)

- Timeline tl1 (gt127, Medium pack race, 45 s; work/late_frames.py, work/late_detail.py): 400 of 1104 pictures one
  refresh late, 62 more than one. 28 render frames took 54 ms instead of 27: the display call ran beside them for 36 ms,
  14.7 of that with the core lent, so ~22 ms standing behind it (~5 in normal frames), with the GPU idle for 20-45 ms.
- `render_late_ms` (work/render_late_1228.patch, not in the tree): a display call that starts while the render thread is
  15 ms into a frame runs below it until that frame is done. On and off in turns of 4 s in one run, driving windows only
  (work/late_ab2.py; rl1, rl2, cs34): one refresh late 14.2 % off, 15.4 % on (+1.1 points, 95 % -1.2 to +3.4); more
  than one 3.5 % off, 2.9 % on (-0.6, -1.3 to +0.1). At 8 ms (rl3) 15.7 % against 17.8 %. **No proven gain, dropped.**
  Trap: with the loading screens counted cs34 showed 270 against 161; the loads had fallen into the off turns.
- One present stood 251 ms in "texture writes" with every other thread waiting for it, and no line named the wait: the
  wait for m_uploadLock itself was neither measured nor raised. Likely (not proven) a worker that lost its core with the
  lock held. waitWrites / waitUpload raise the workers before they take the lock now, and a lock wait of 20 ms or more is
  logged. cs34 (gt130, career, stopped after 11 min because the same race came twice): 0 errors, 28.0 fps, no such wait;
  cs33 without the fix had none either, so this is not a proof. Waits of 70-85 ms for the writes themselves remain.

## Map pieces missing in races: asked for too late; look-ahead loading (2026-12-29)

User report (v0.9.2, Medium): grey, missing map that appears as the car comes near. All races below: same event, Medium,
opponents close (work/valid_race.py), 160 s and 5.5 km counted, logs work/vita_so8.log to so27.log, script
work/so_chain.sh, evaluation work/so_cmp.py. Whole races repeat within about 10 %; on / off turns inside one race do
not work here, because the place on the track decides (so2 to so7).

- `track_late` (stream_log=on) names the pieces: the same ones are late in every race and are first wanted with the car 0
  to 58 m away (J68 56 m, J43 21 m, J66 0-12 m, J49 0 m). The list only changes when the car enters the next road section.
- `stream_refill` (reading and unpacking overlap; so9, so10, so13): the wait before a read is 19 % shorter, the missing time is the
  same. Off.
- `stream_ahead` (src/nfsc/track_order.cpp): the pieces of the road section up to `stream_ahead_s` = 3 s ahead go on the list
  early.

| mean per race | off (7 races) | ahead, everything (so14, 17, 18) | ahead, within 80 m (so24, 25, 27) |
|---|---|---|---|
| missing within 100 m | 18.3 s | 11.2 s | 9.9 s (7.3 to 14.0) |
| missing within 50 m | 11.9 s | 6.6 s | 5.1 s |
| fps | 27.1 | 26.4 | 26.8 |
| frames over 58 ms per 10 s | 13.8 | 19.2 | 16.9 |
| longest frame at the results screen | 0.18 to 0.51 s | 1.47 to 1.67 s | 0.50 to 0.89 s |

- The pause at the results screen: 007a7e80 runs the loader until the whole list is loaded. `dropForWait` takes our entries
  that nobody has begun to read off the list when the loader runs a third time without a picture.
- The own pieces first (gt140, `ownMissing`): asking ahead starts the stages again with the shared textures, so J79 (wanted at 100 m)
  waited 5 to 6 s behind a 6 MB section of the next road section (so28, so30, so31). Nothing is asked ahead now while a piece the game
  itself wants within 120 m of the way is missing. so32, so33, so34 (defaults, buffer_queue on): missing within 100 m **6.4 s** (5.6 to 7.8)
  against 18.3 s without look-ahead, the car inside a missing piece's circle 1.4 s against 4.8 s, 28.3 fps, J79 about 2 s.
- Still open: half of the shared sections (letters U-Z) asked for ahead are not needed by the next plan (needed / asked in the
  `track_ahead` line).

## New static buffers without waiting for the Direct3D queue (2026-12-29)

`buffer_queue` (d3d9.cpp createFresh; idea and evidence in work/agents/fps_next/report.md): the solid loader's first
CreateIndexBuffer of a frame waited about 9 ms for the queue, 2.9 ms per frame in the slow third of the race windows. The object and
its guest copy are now made at once, the GPU copy on the queue thread. Four races with turns of 2.5 s (so20 to so23, build
gt137, `ab` and `ab2`): 36.2 -> 34.7 ms per frame, -1.47 ms (95 %: -2.06 to -0.94), faster in all four; frames late by one refresh
-6 points; 0 errors.

Both on together (gt138): so28 28.2 fps, 14 pictures without wrong scenery; so29 with 26 MB of graphics memory blocked, five chunks
borrowed from the reserve, 27.7 fps; cs35 career, 29 min, 8 races, 28.3 fps over all windows, 0 errors. **Both default on from here
(v0.9.3).** The longest pauses of cs35 (4.4 s after a race, behind the loading screen) are of the kind of cs29 and cs31 (1.8, 3.3 s).
The attract movie's "ended after 191/192 frames" is no error any more: the last one or two pictures are missing, nothing else.

## What the late frames are made of (2026-12-29)

- Timeline tl2 (one race, 28.6 fps): 281 of 1705 display-call starts were late, but only 144 of 1704 pictures (8.5 %) stood 3 or more refreshes.
  They are the whole gap to 30 fps and fall into two heavy stretches; no single cause.
- Tried and dropped: one simulation step per frame inside a dead band (`sim_pace`, not in the tree). so35, so36, so37 with turns inside the
  race: frames without a step 3.0 -> 0.4 %, but the frame 0.57 ms longer (95 %: +0.15 to +0.97) and two-step frames only 8.7 -> 7.7 %.
- Profile of the game thread (sp1, race part only, the sampler itself costs about 5 fps): long frames (>= 52 ms) against short ones (<= 42 ms)
  have 5.9 ms more work, 3.5 of it under 00672de0, spread over many small functions (largest self time 0.4 ms), and 8.5 ms more waiting:
  a guest lock 3.4 -> 7.0 ms (by its size probably the sound lock 0x00bc9a50), the display call 2.0 -> 4.4, the Direct3D queue 0.05 -> 1.7.
  No candidate for a native version. Tools: work/samples_race2.py, sp_tree.py, sp_wait.py.

## std::mutex did nothing: the crashes of the v0.9.3 test version (2026-12-30)

- Three crashes in five career runs with the new features: cs36 after 22:36 (queue thread, 0071ecb0: the effect pointer of a long-lived
  wrapper overwritten by a float), cs38 after 3:50 (game thread, 00725b40: Release of a buffer already deleted), ova1 after 17:40 (queue
  thread, Buffer::Unlock from 0070ec20 without a GPU copy). In ova1 the flush job had just made a vertex buffer of its own, and the lookup
  of its handle gave an index buffer the solid loader was making on the game thread: two objects with one handle.
- Cause: nothing links the pthread library, so libstdc++ takes the program for single-threaded. `std::mutex` compiled to a test of a weak
  symbol that is always 0 (disassembly of `publish`), `std::condition_variable` likewise. Until buffer_queue only one thread at a time made
  objects, so the dead lock of the object table did no harm; vertices written through the wrong handle ran past a smaller buffer.
- All of them are pf::LwMutex now (d3d9.cpp, file.cpp, bankcode.cpp). The file cache and the bank-code cache had been without a lock in
  v0.9.2 too; whether that ever crashed is not known. Do not use std::mutex, std::condition_variable or shared_ptr across threads here.
- New: `release_check` (always on: a deleted buffer on the game's release list 0xb1dbf8 is logged with its past and skipped),
  `flush_wrapper_check` (diagnostics, off), `load_fence` (default off, see below: draw jobs end before a section's chunks load and before a parked
  pass goes on; the fence in load_trace.cpp only looked at the callback queue, 006b4760 loads without it).
- Races on the fixed build gt145 (Medium, valid_race ok, no errors, no dumps): load_fence on 28.1 / 27.9 / 27.9 fps (lf1, lf4, lf5), off 28.5 /
  28.9 / 28.7 (lf2, lf3, lf6): the fence costs 0.7 fps (350 to 650 ms of waiting per 10 s). Career runs without (fxa*) and with it (fxb*) decide.
- Career runs on gt145 (29 min and 8 different races each, bot_power=2, so their fps are no race measurement): fxa1-4 without load_fence and
  fxb1-3 with it, 0 errors, 0 dumps, release_check and wrapper_check silent, saves put back. Before the lock fix 3 of 5 such runs crashed.
  load_fence is therefore off by default (from gt146). What stays open: without it a section can load while a draw job runs; if a crash in a
  flush job during loading ever shows up again, try load_fence=on first. Long runs with normal power: below.
- The night ended at 32 % battery: from about 04:00 the Vita ran on battery although plugged in (loose port).
- Recorded a new profile on the fixed source (work/pgo_1230.profdata, build pgo7). Races, Medium, cars close: gt146 28.4 / 28.7 / 28.2 fps
  (pha1-3), pgo7 28.6 / 28.9 / 28.4 (phb1-3): +0.2, inside the scatter.
- Long runs of quick races, normal power, cars close, no load_fence: ln1 (gt146) 28.3 fps, ln2 (pgo7, on battery) 28.1; 29 min and 9 full
  races each, 0 errors, 0 dumps. All on one route with new opponents: the quick list opens at entry -1 and `down cross` picked the same event.

## Freeze in the road section list: the planner had no lock (2026-12-30)

- Quick race runs now change the route (`FeWorldMapQuickList=rightv cross`; `down` does nothing there): ln3 12 min, 4 routes, clean, 28.1 fps.
  ln4 (pgo7) froze after 15:50 in its fifth race: no new frame, game thread 100 % busy, esp 01180954, stack words = the entry of 007a0590
  (id 0x267), ecx/ebx 00b69cd0. 007a0590 walks the ring at 0xb69ce0 for a road section and moves the hit to the front.
- The ring is changed by the display thread too (007a3290), under the track region lock since 2026-12-17. The streamer's plan 007a4680 has its own
  inline copy of the search and move (007a4798..007a4847), which had no lock. Also in v0.9.2. Inferred from the code; the overlap itself was
  not caught in the act.
- Fix (gt147, uncommitted): 007a4680 and 007a0370 run under that lock, by linker --wrap (CMakeLists.txt, display_thread.cpp), no regeneration.
  Checked in the disassembly of 007a7f10. Setting region_plan_lock (default on).
- Proof with region_stress (test only, gt148: a thread moves entries from the start of every plan until just after it, then checks the ring).
  A first version that moved them at random times met no plan in 400 s (rs0). rs2, region_plan_lock=off: ring broken at plan 23, the game hung
  at once with ln4's signature (esp 01180954, ecx/ebx 00b69cd0, 007a0590). rs3, lock on: 80 plans, ring whole, 3 races, 27.9 fps, clean.

## User session on gt148 (2026-12-30 evening): laggy boss movie, 97 min without a crash

- 97 minutes, Medium, 29.0 fps over all windows, no crash, no freeze. ln5 before it (29 min, 8 races, 6 routes, 28.1 fps) was clean too.
- Movie boss_exotic_wolf in software (60 ms a picture, sound lagging): decoder library 6 MB, then 9 MB of phycont left for a 10 MB block and
  0 KB of video memory. The buffer heap had borrowed 3 MB of the reserve shortly before, with about 6 MB of holes in the texture heap.
- Fix (gt149, uncommitted): buffers take a texture heap hole before they borrow (`GpuHeap::onlyReserveLeft`); a decoder that finds no
  memory is made once more with 3 reference frames (1024x512: 7680 instead of 9472 KB; the converter's x264 files use 3).
- mm1 (41 MB blocked, new test setting debug_phycont_squat_kb): the 1280x720 attract movie played with the 3-frame decoder; the race load
  then ran out of texture memory (dynamic_call address 0). No control run on gt148 with that much blocked. mm3 (26 MB blocked as in
  so29): clean, 27.9 fps. mm2 (nothing blocked): clean, 28.2 fps. The boss movie itself was not replayed.
- Late pictures in that session: 11492 of 141354 display calls late by one refresh, 1789 by more (9.4 %).
- New log line without timing_log: "audio: old sound played again" (the mixer fell behind), at most one per buffer and 10 s.
- Open from the user's report: map pieces still missing in races, once with a long pause (stream_log was off); error pop-ups of the Vita out of nothing, no code, no name, not when taking screenshots (user; also: no
  Carbon screenshot of that evening was saved); doubled sound.

## Port check of 2026-12-30/31 (work/agents/ports4/report.md; the other Carbon Vita port read in the main session)

- **NDRWhun/NFSCVITA v1.0 (1999f91, 2026-12-30, GPL-3: ideas only).** Checked against our code where noted.
  - Function-local statics: libstdc++'s guard is built for no pthread library; a second thread that reaches a static while it is
    initialised ends the process (recursive_init_error). Checked in work/gt150.elf: `__cxa_guard_acquire` at 81e98948 takes the
    single-thread path (weak symbol 0), tests byte 1 and throws at 81e98a2a, not atomic. They define the three guard functions
    themselves (the waiter sleeps). We have none (grep). Same family as the std::mutex finding. Also: shared_ptr counts are not
    atomic without pthread (we use no shared_ptr).
  - EAXSound::Update 0x521fe0 takes the audio System lock 0x00bc9a50 once for the whole update (lock 0x8cf74b / unlock 0x8cf75d),
    gives it up while the update itself waits; the speech stream idle test 0x50e600 (asked in every sim step under that lock)
    answers from its last result while the mixer holds the lock. Default in v1.0; their separate audio update thread
    (audio_parallel) and event_query_lag are gone. Ours: ~65 takes per update (kernel32.cpp note), 200 logged waits on that lock in
    the user's 97 minutes.
  - Back buffer 848x480 for every resolution setting (0x712ac0), last pass (visual treatment + HUD) at 960x544. Ours: 640x480,
    stretched by the present blit (which also carries console_gamma, so the blit cannot simply go).
  - Final pass's first scene copy (StretchRect returning to 0x729827) becomes an exchange of the two textures' images while driving
    without rain drops and motion blur. sceGxmMidSceneFlush while the render thread waits for a command-list range (at most 4 a frame).
  - FEngine::Render beside the game thread under a front end lock (we have hud_ahead instead). `__sce_headroom` 0x4000 (ours 0x2000).
  - README: 29.7 fps, a quarter of the frames late; large pursuits 15-20 fps.
- Other ports (subagent, numbers are theirs): no release since 12-24 that fixes one of our problems. Worth a look:
  elmnt22/vita-nfsu2 rstream.c (unloads freed at ~1 ms a frame; at a standing start the zone 100 m along the heading is wanted too:
  checked, our lookAhead returns below 10 m/s); AngeloGalav/sh3-vita sh3_pace.c (GPL-3: every frame gets its refresh, the flip waits on
  the display side, the game thread may lead); UG2 Vita 0.9.8-0.9.11 (texture bytes per owner, black placeholder for a failed
  texture). Half-precision shaders: no measurement anywhere, one port measured no difference.

## stream_order: nearest pieces first, default on (2026-12-31)

- Build gt150 (gt149 + the sort over the game's own entries only, look-ahead entries stay behind them). Four runs of 8 min on
  Medium, the two ln5 routes with the most missing map, order on / off / off / on (or1..or4, work/or_eval.py: seconds a road or
  building piece was missing within 100 m of the car):
  race 1: on 4.2, 4.4 | off 6.2, 7.1. Race 2: on 1.8, 5.2 | off 26.8, 12.2.
  All four valid and clean, 0 errors; fps on 27.5 / 27.7, off 27.5 / 26.8; late presents on 2274 / 2178, off 2170 / 2539; no
  frame of 58 ms or more in any; pictures normal. Battery 70 -> 82 % on the charger. Two races per arm and two runs: the size of
  the gain is rough, its direction was the same in all four comparisons.
- `stream_order` is on by default from v0.9.3.

## After v0.9.3: guard for function-local statics, start-grid look-ahead tried (2026-12-31)

- src/platform/static_guard.cpp: own `__cxa_guard_acquire/release/abort` (see the port check above for the fault). The guard word
  is taken with a compare-exchange, a second thread sleeps 200 us and looks again, the same thread arriving twice aborts with a
  line. A self test at every start (two threads on one slow static) logs "static guard: self test passed". Build gt151: llvm-nm
  shows our three functions (194, 10 and 10 bytes) instead of libstdc++'s; test races clean, 0 errors.
- Start-grid look-ahead (build gt152, runs st1..st4 on / off / off / on): NOT working, taken out again. The third vector 0079a170
  keeps (+0x40) is (0, 0) on the grid, not a heading, so nothing was asked for and the four runs are the same build in effect.
  They show the noise between equal runs: missing within 100 m per race 1.4-3.8 s (route 1) and 2.4-6.2 s (route 2). With
  stream_order on, the first kilometre holds only 0-2.1 s of it (work/st_eval.py), so little is left to gain here.
- The 10 s watchdog line now ends with the system's free memory (user, cdram, phycont) and the time of day (build gt153), to match
  a player's report of the "an error occurred" message.
- Sound lock held once per update (sound_lock_batch, build gt154, kept as work/sound_lock_batch.patch, not in the tree): the
  update takes the lock before its body in race frames; a hook in lockContext / unlockContext gives it up while the game thread
  is without the execution lock and the EA count is 1. Run sb1: the race ran about two minutes, then no frame (execution lock
  free, game thread not waiting for it: a wait on something else, probably taking the sound lock back while holding another
  lock the mixer wants). Before the hang, per 10 s: waits inside the update 20 -> 4-10 (22.7 ms -> 0.4-1.0 ms), but the event
  flushes' waits for the lock 49 ms -> 147-164 ms, and the update call 6.4-6.9 ms each with 3 ms blocked (its one wait at the
  start). No control run in the same race, so no verdict on speed; as built it is not usable. The first build of it crashed
  at once: a translated function called from native code needs the return address's place on the guest stack (esp - 4), as
  callThis in track_order.cpp does.
- Unload times measured (build gt156, a timer in the native chunk unloader 006a83a0, line "chunk_unload:" every 10 s; two and
  a half Medium races, clean): while driving, 13-54 blocks per 10 s take 50-250 ms together, 1-8 calls per 10 s take 10 ms or
  more, the longest 21-51 ms (one of 112 ms, a 142 KB block). Size does not predict the time (324 KB: 36 ms; 14 MB: 0.9 ms), so
  the cost is in the chunks' unload callbacks, not in the walk. Worth spreading over frames; next: time per chunk id to see
  which loader is slow (textures / GPU buffers are the suspects).

## Unloads are not the stutter (2026-12-31)
Build gt157 (gt156 plus time per chunk id in 006a83a0, not kept), Quick Races on Medium, clean, 0 errors, battery 89 %.
- Of the 100-270 ms per 10 s that unload calls take in a race, 60-210 ms is the wait at their start (0x732840: display
  barrier, sound barrier, flush fence, parked load pass). The unload work is 40-60 ms per 10 s: chunk id 80134000
  ~0.25 ms each (~100 per 10 s, longest 4 ms), everything else under 10 ms per 10 s. After a race (menus) id b3300000
  takes up to 18 ms a chunk.
- The game thread waits 1-2.4 s per 10 s for the display call at the frame end (726310) and 0.4-1.3 s at the Direct3D
  gate anyway, so the unloader's wait is mostly that wait taken earlier. Spreading unloads over frames: not built.
- Late presents on Medium in every run (gt155, gt156, gt157, rel093): 15-135 per 10 s of 41.7 ms or more, 2-51 of
  58 ms or more; their lines show the render thread at 61-75 ms with 17-25 ms of CPU time (resolve 20-33 ms, lists or
  scenes 9-39 ms). The "no frame of 58 ms" in the stream_order section counted game frames over hitch_ms, not presents.

## Scene copies left out: works, worth about 1 % of the GPU time (2026-12-31)
On Medium the final pass copies the finished scene twice (two StretchRects in a row, each a 640x480 scene of one
quad: 0.75 ms vertex and 0.6 ms fragment work each in gpu_time), read only by DownScaleForBloom and visual treatment
right after (frame dump dm1). `copy_alias=on` (gxm_render.cpp aliasCopies, default OFF) leaves such a copy out and lets
its readers read the scene texture, as long as nothing reads the copy after the scene texture is drawn to again (30
clean frames first; a copy that is needed after all is drawn before the frame's first scene).
- Runs gt158, gt159 (Quick Races on Medium, valid, clean, 0 errors, pictures normal, battery 88-89 % on the charger):
  2 copies a frame left out, never one drawn early. `debug_copy_alias_toggle=60` (2 s windows in turn, summed per
  side): GPU busy per frame left out / drawn 29.95 / 29.95, 27.56 / 27.61, 27.63 / 27.75, 32.53 / 33.01, 27.40 / 27.83,
  28.67 / 29.52 ms: 0.0-0.85 ms, about 0.3 ms on average. 27.3 fps in the run, as without (27.5).
- So the small one-quad scenes cost far less GPU time than their gpu_time lines add up to (they overlap with the main
  scene's work): halving the reflection chain's rate (five small scenes) would not pay either. The GPU time is the
  640x480 main scene; the late presents need the pacing work (plan item 8), not fewer small scenes.

## What the screen shows, and every picture two refreshes: flip_hold (2026-12-31)
- The hitch log's "presents came 41.7 ms or more after the one before" is counted on the render thread, two display
  queue places before the screen. New "flip:" line (timing_log, gxm_device.cpp displayCallback, by
  sceDisplayGetVcount): how many refreshes each picture stood. work/flip_eval.py sums the race windows.
- sceDisplayWaitVblankStartMulti(2) counts from the end of the last wait: after a frame that starts more than one
  refresh late the wait ends one refresh after the picture is taken, and the next frame replaces it after 16.7 ms.
  Race on Medium, cars close (gt161): pictures standing 1 / 2 / 3 / 4+ refreshes 6.4 / 73.2 / 16.0 / 4.3 %, 27.2 a second;
  frames start 13-18 ms after the callback before them ended in the dense windows (no lead).
- `flip_hold` (default on from build gt163): after such a late frame the callback waits one refresh more, so every picture
  stands at least two and the frames behind are a refresh ahead. Build gt162, same race, on / off / on (fh1, fh2, fh3,
  all valid, clean, 0 errors, battery 88 % on the charger): 0.0 / 84.1 / 12.9 / 3.1 %, 6.7 / 72.1 / 16.0 / 5.2 %,
  0.0 / 84.1 / 12.6 / 3.3 %. Pictures that do not stand two refreshes: 15.9 % on (both runs) against 27.9 and 26.8 %
  off; 27.2 / 27.1 / 27.1 pictures a second, 27.3 / 27.1 / 27.1 fps: no cost. At 27.1 a second at least ~19 % of the
  refreshes beyond two per picture are needed, so the rest can only go with more speed, not with pacing.

## Loading beside the display call would not pay: the slice budget hardly moves the fps (2026-12-31)
Idea: the game thread's first Direct3D call in a frame with loading (the solid loader's CreateIndexBuffer, 40-130 per
10 s) waits ~10 ms for the display call (gate 000d3d), so the load slice runs after it instead of beside it. Letting it
run beside needs a second producer for the Direct3D queue (risky). Measured first what the slice's time is worth, with
`load_slice_ms` on build gt163 (flip_hold on), Medium, cars close, all valid and clean, 0 errors, battery 87-88 %:
- 1 ms: 27.6 / 27.5 fps (ls1b, ls1c); 4 ms (default): 27.4 / 27.3 / 27.3 / 27.1 (ls4, gt163, fh1, fh3); 8 ms: 26.5 (ls8).
  Pictures not standing two refreshes 13.7 / 14.0 % against 14.2-15.9 %, 19.3 % at 8 ms.
- So the whole slice is worth 0.2-0.3 fps: not built. 1 ms instead of 4 is not taken either without map numbers from
  more races (missing within 100 m per race: see or_eval of ls1b, ls1c, ls4).
- Trap: run ls1 showed 29.3 fps, but it had driven other routes (pieces I99, E97, I76 instead of G70, G83, H69) with
  2.8 instead of 4.5 cars close. Compare the track_late piece names before comparing runs.

## Low against Medium among the cars; the sound lock again (2026-12-31 evening)
- A test cfg with another gfx_detail than the registry's VitaDetail value rewrites the preset; with the SAME value it
  runs with whatever the video menu left there (run low1 "low" drew Medium's 47k triangles). New test setting
  `debug_detail_force=on` (main.cpp) writes the preset on every start; the test restores the registry afterwards.
- Build gt164, quick races, cars close, all valid, clean, 0 errors, battery 89 %: Low 28.7 and 29.0 fps (low2, low60b;
  pictures not standing two refreshes 7.1 / 5.2 %, GPU busy 18.5 / 14.9 ms, 31-32k triangles, 10 / 9 of 76 windows
  under 27 fps), Medium 27.2 fps (med2; 15.8 %, 28.2 ms, 47k, 28 of 77). So Low is ~1.6 fps and half the uneven
  pictures better, and still not a flat 30 with the GPU at half load: the rest is CPU. (low60b's cars were close only
  79 % of the time.)
- frame_rate=60 for fun (run low60, at Medium's values by the mistake above): 28.0 fps among the cars, 27 of 78
  windows over 31 fps, best 45.6.
- Sound lock 0x00bc9a50 (run ct1 and the sound_lock line): the game thread waits 0.5-0.85 s per 10 s inside
  EAXSound::Update (3.7 of its 6.9 ms a call), the mixer holds the lock 5.5 s of 10. The waits are the same in 30 fps
  and 21 fps windows (1.1-1.7 s per 10 s over all locked threads), so they do not make the slow windows. Both known
  ways are tried: the update on a worker (sound_thread, noise) and the lock held once (hang). Left alone. The host
  stacks of critsec_trace are stack words, not return addresses: use the sound_lock line.

## What a millisecond is worth now: queue thread nothing, display call and game thread 0.7 (2026-12-31 night)
- The sampler can follow any named thread: `sampler_thread=<perf::trackThread name>` (d3d9_queue, display, render...).
  Run qp1 (queue thread, Medium quick races, whole run): running 45 % of the time; own time: the mesh submit
  00727230 21 %, ID3DXEffect::CommitChanges 14 %, 0071e660 10 %, 0071e030 5 %, the queue loop 6 %,
  DrawIndexedPrimitive 6 %; translated guest code 41 %.
- Before making any of that native: `delay_probe=3000` now also slows the queue thread (blocks of 24 frames: none,
  display, none, game, none, queue; 375 us in each flush job). Run dq1 (build gt166, valid, clean, 64 rounds):
  +3 ms on the queue thread +-0.16 +- 0.41 ms per frame = worth nothing; on the display call +2.05 +- 0.37, on the
  game thread before the call +2.01 +- 0.38. So no native rewrite of the queue's hot code for speed.
- The display call's ms are worth 0.68 now, not the 0.26 of 12-28 (runs pr1 / pr2, before flip_hold and the later
  work): work inside the display call is a lever again.
- Display thread (run qp2, whole run, sampler_thread=display): the section walk 007a4b30 with the native 0079fdb0
  inside 9.4 %, 0079afa0 6.6 %, 007de460 5.4 %, lockedCall 4.1 %, 00746a00 3.6 %, 0074d330 3.4 %, 0072bc30 2.9 %: flat,
  as on 12-28. Each of these as a native is worth about 1 ms of the call = 0.7 ms of frame = half a frame per second.
- The "sceNetCtlInit" row of tools/samples.py (10 % of the display thread, 8 % of the queue thread) is the system
  library's sceClibMemcpy / sceClibMemset: the tool prints addresses minus the load bias, 0xdffe3792 + 0x2c000 =
  0xe000f792 in SceLibKernel. Only copies over 1024 bytes go there (memfuncs.cpp). Callers by stack (run qp4,
  work/memcpy_callers.py): texture writes (writeTextureAsync from Texture::unlock) 53 %, flush job submits 15 %, the
  game's allocator 004758e0 / 00476560 14 %. That is loading, menus and movies; a race uploads 0.2 MB of textures in
  10 s. Nothing to gain in races. A whole-run profile mixes the phases: read race shares only from race samples.
- The display thread waits a fifth as long as it runs on one system object (wait type 0x100, id 0x11099): by stack
  (sampler_stack now also takes the stack of type 0x100 waits; work/wait_callers.py, run qp5) it is
  sceGxmNotificationWait in FrameRenderer::beginFrame: the frame that used the slot three frames ago is not done on
  the GPU yet ("gxm: frame slot waits" line: 7.5 ms per frame on Medium, 6.9 on Low; 10-15 ms in the slowest
  windows, but 7-18 ms in 30 fps windows too, where it is simply the cap).
- delay_probe with the render thread as a fourth target (build gt170, run dq2, valid, clean, 48 rounds): +3 ms on the
  render thread +0.48 +- 0.47 ms per frame, queue +0.43 +- 0.37, display call +1.92 +- 0.44, game thread +2.54 +- 0.46.
  So the serial chain game thread -> display call sets the frame rate among the cars, not the render or queue
  thread: a game-thread ms is worth 0.85, a display-call ms 0.64, a render-thread ms 0.16.
- Game thread in the race (run gp1, sampler_stack + frame marks, 6488 frames): 19.7 ms of running time per frame
  (18.2 in frames up to 34 ms, 23.5 in frames from 38 ms). The growth is the sim flush 005612c0, 7.6 -> 12.9 ms: frames
  that run two steps. Sound update 3.5 ms, the front end / HUD 0x5fcaa0 6.0 ms, loading 006b68d0 0.75 -> 3.1 ms.
- Tried and not kept (`sim_single_step`, builds gt171 / gt172, not in the tree): never two sim steps in a frame, the
  debt dropped, so the game's clock runs slow under 30 fps. ss1 (all debt dropped) 27.5 fps, 14.7 % uneven pictures,
  4.9 % of frames without a step; ss3 (whole steps dropped, fraction kept) 26.2 fps, 21.2 %; control ss2 27.7 fps,
  13.9 % (11.9 % of its frames ran two steps). No gain: two-step frames are 12 % of the frames, so their 5 ms are
  0.6 ms on average, and the long frame is there before the second step, not because of it.

## Compiler variants for the generated code: the current flags stay (2027-01-01)
- `tools/build.ps1 -Variant NAME -GameFlags "..."` builds into build-release-clangpgo-NAME with extra options for the
  generated code (CMake NFSC_GAME_FLAGS). Each variant against build gt173 (Thumb-2, -O2, profile pgo_1230) in four
  alternating Quick Races on Medium, all 16 valid and clean:
  - ARM mode (`-marm`, text 27.5 -> 35.0 MB, free user memory 11 -> 8 MB): 26.2 / 26.4 fps against 27.4 / 27.3.
    Slower by 1 fps: the larger code costs more than the ARM instructions save.
  - `-Os` (text 27.1 MB): 26.4 / 26.9 against 27.0 / 28.0. Slower.
  - `-HotCallsite 750` (less inlining at hot call sites): 27.1 / 26.8 against 27.9 / 27.2. Slower or equal.
  - `-O3`: 26.9 / 27.7 against 27.3 / 27.3. Equal.
- Controls of this night (gt173 and the same code before it): 27.7, 27.4, 27.3, 27.0, 28.0, 27.9, 27.2, 27.3, 27.3:
  mean 27.5, so a difference under 0.5 fps needs more than two pairs.

## Display call started before the front-end update: no gain, not in the tree (2027-01-01)
- Idea: with hud_ahead the display thread no longer reads the front end before its HUD, so the call can start before
  FEManager::Update 005bb510 (1.5 ms of the game thread's part before the call) instead of after it. Built as
  `overlap_start=view` (builds gt179 / gt180; work/early_start_census3.patch holds the code, with a census mode 3 for
  update against 3D view that was not run): the display thread waits at 005915d0 for the update's end (never needed:
  it is there ~10 ms later), the game thread draws the HUD right after the update (without that the display call
  waited for the HUD records and was 1.6 ms longer, run ev1), package loads / unloads 005fd610 / 006005f0 inside the
  update pass (12 a race); any other barrier inside the update (0055bb60, 006b68d0, a Direct3D call: 6 a race)
  left that frame's HUD out.
- Medium, alternating on gt180: early 26.9 / 26.9 fps, normal 27.4 / 27.3. Low (forced preset): early 28.7 / 28.8,
  normal 29.1 / 28.7. All eight valid, 0 errors. The display call is 19.0 -> 20.1 ms on Medium and the game thread's
  wait for it 10.7 -> 6.7 ms: the 1.5 ms come back as the display thread's wait for a frame slot (the GPU, or the 30
  cap on Low). So a delay on the game thread costs (delay_probe: 0.85 ms per ms) but a saving there does not pay:
  the chain behind it, display call -> render -> GPU, is as long. CPU savings before the display call are worth
  nothing on their own on either preset.
- Display thread by stack (run dp2, sampler_thread=display, work/display_order2.py SAMPLES ELF GO-WAIT-ID): per call
  13 ms running: scenery walk 007a4ba0 2.8 (native), 0072e0f0 1.1, 0072e460 1.1, main view 0072e5b0 6.0 (cars
  007cca20 -> 007de460 1.9, 0079afa0 1.2, particles 0075aa10 1.0, 0072bc30 0.8), HUD splice 0.7.
- Sampler: stacks of waits of type 0x100 are opt-in now (`sampler_wait_stack`): suspending the display thread inside
  sceKernelWaitCond made the wait fail with 0x80028142 (run dp1, fatal after 110 s).

## What Medium costs over Low: only the road reflection (2027-01-01)
Build gt181 (the tree), Quick Races with the cars close, forced Medium preset, one value at a time set to Low's with
`debug_registry`; all twelve races valid, 0 errors.
- Plain Medium: 27.4 27.9 27.7 26.7 fps (mc1-mc4). g_CarEnvironmentMapEnable 1: 27.2. g_WorldLodLevel 0: 27.3.
  g_CarLodLevel 0: 27.9. g_PerformanceLevel 0: 27.9. g_ShaderDetailLevel 1: 27.2. **g_RoadReflectionEnable 0: 29.5
  29.4 28.3** (mrefl, mrefl2, mrefl3; uneven pictures 3.3-10.6 % against 13.2-19.2 %). Low on the same night: 29.1 28.7.
  So Medium without the road reflection runs like Low; car reflection level, model levels, rain and the road's
  normal-map shader are free.
- What the reflection is (0072e0f0, view 0x00b4b110, frame dump dm1): five small scenes before the main one: the
  sky and three more draws into 128x128 with depth, 80x60 and 160x120 blur steps, light flares into 320x240, a
  second 128x128; the road shader reads the result. At level 1 the view draws no scenery (0072e161: only level 2
  calls 0079afa0), but the view is still added to the scenery walk (00710482). On the display thread 0072e0f0 is
  1.1 ms (profile dp2).
- GPU (work/gpu_scene_means.py, windows under the cap): vertex work 17.0-17.7 -> 14.5-15.7 ms a frame without it,
  fragment work equal (26), so the five scenes are about 2 ms of vertex-side time; with the copy_alias result (two
  one-quad scenes: 0.3 ms) the cost is mostly the first scene and the chain's length, not the quads themselves.
- Test setting `road_reflection_interval=N` (display_thread.cpp, default 1; build gt183): in the calls between,
  g_RoadReflectionEnable 0x00a65358 reads 0 (the game checks it at 0072ecaf before 0072e0f0 and at 00710482 for the
  scenery walk) and the road keeps the last picture. A first version cleared the view's "on" byte 0x00b4b11c
  instead: no effect, 0071bca0 sets it again inside every display call (run ri2a = a plain Medium run). The options
  menu reads the same value on the game thread, so a version for players needs its own hook, not this write.
- Every second frame (ri2b): 27.9 fps, 12.0 % uneven pictures, against 27.6 27.7 27.1 (ri2a, ri1a, ri1b; 14.0-15.2 %);
  the five scenes run 0.5 times a frame, vertex work 15.9 ms against 16.7, pictures normal. About a quarter of the
  gain of switching it off, not half: a frame that is 2 ms shorter only every other time rarely saves a refresh.
- Every fourth frame (ri4a) 27.9, every second again (ri2c) 28.0.
- At equal traffic (work/pair_stats.py, each 10 s window with its cars within 100 m; the runs without the reflection
  had 3.9 cars near against 4.4, and a car costs 0.45 fps here), against the seven plain Medium runs (mc1-mc4, ri1a,
  ri1b, ri2a): **reflection off +1.29 fps (+-0.24)**, every 2nd / 4th frame +0.65 (+-0.26), Low +1.57 (+-0.29).
  Single runs (+-0.4): car reflection level 1 +0.0, world models 0 +0.2, car models 0 +0.55 (the main scene's vertex
  work 9 -> 6.8 ms), g_PerformanceLevel 0 +0.5, shader detail 1 -0.2. So about four fifths of Low's lead is the road
  reflection; the raw means above overstate it by 0.3.
- In pictures of the same start grid (shots_mc3 / shots_mrefl2, shot_02400) the reflection is a faint red sheen of
  the tail lights on the road; without it the road looks the same otherwise. Offer to the user: Medium preset with
  g_RoadReflectionEnable 0 (a default players see: their decision).

- Battery in these chains: steady for two races, then falling ~0.5 % a minute while the log says "on the charger"
  (86 -> 72 % in mc3-mc4, 89 -> 82 % in ri2b-ri1b), back at 89 % after 35 idle minutes: the loose plug, or a source
  too weak for a race. Chains now stop under 78 % and wait.

## Memory on Medium: video memory at 0 in most races, no cost in speed (2027-01-01)
From the 10 s watchdog lines (free user / cdram / phycont) and the heap lines of the day's Quick Races:
- Plain Medium (16 runs, also those with one other value lowered): the vertex-buffer heap reaches 44-52 MB (Low and
  car models 0: 40-44), the texture heap stops at 56 MB (Low 64); free video memory reads 0 KB in 13 of 16 runs (in
  about 40 % of the lines) and free main memory 6-7 MB, its floor, in 9: the buffers leave phycont for video memory
  and then take 2 MB chunks of main memory ("video memory used up, +2048 KB chunk in main memory", 10 times in
  mc4). Low: video memory never under 3 MB, main 16 MB free. The comment in GpuHeap::addChunk ("not reached in our
  runs so far") is out of date for Medium.
- Speed: across the 18 Medium runs the slower ones have the larger buffer heap (-0.09 fps per MB beside the
  reflection's +1.0, work/mem_windows.py within runs: windows with a heap change -1.3 fps). NOT a memory effect:
  `phycont_reserve_kb=4096` (14 MB more phycont for the buffers; runs pr1, pr2: main memory 15 MB free, texture
  heap 64 MB, video memory 0 in 12 and 0 of 50 lines) ran 27.1 and 27.3 fps against 27.4 (mc5). The heavy routes
  are slow and large at once; the heap changes sit in the launch windows.
- The user's "an error occurred" message came only in races on Medium: video memory at 0 is the one thing that
  separates those races from Low in the log. Unproven. Test setting `cdram_reserve_kb` (default 0, build gt184,
  gxm_render.cpp videoMemoryLeft): the heaps leave that much video memory free and take main memory instead. NOT
  run yet (the Vita went to "on battery" at 69 % during pr2; the chain stopped itself).
- User (01-01): on Medium the road lit by the headlights is needed. Standing car at the free-roam spawn, Medium,
  same frame (shots_hl_on / hl_off / hl_sd1 / hl_set, shot_02100): the beam on the road is the same with the
  reflection on and off; it is gone only with g_ShaderDetailLevel 1. So the reflection can go, shader detail 2 stays.
- Setting `road_reflection` (default on; main.cpp roadReflectionPresent and the registry block): off keeps
  g_RoadReflectionEnable at 0 at the start and at every Present. Run hl_set (gt185): "1 -> 0" logged, the five
  scenes gone, picture as hl_off.
- Check race ut1 (gt185, Medium, road_reflection=off, cdram_reserve_kb=4096): valid, 27.8 fps on a heavy route
  (buffers 51 MB, 5.3 cars near), 0 errors; free video memory never under 4096 KB, main memory never under 8 MB, 11
  chunks from main memory. User's test version from 01-01: work/gt185.self with these two lines in
  work/nfscvita_user_20270101.cfg (so_keep.sh K = gt185).


## Boss movie in software again: the video memory reserve had switched off the hole fallback (2027-01-01/02)

- User's session on gt185 (9 min, Medium, road_reflection=off, cdram_reserve_kb=4096; work/vita_user_0101_play1.log):
  looks good, no error pop-up; the boss intro movie (boss_muscle_angie) had slow sound. Log: the hardware decoder was not
  made, twice `sceAvcdecCreateDecoder: 0x80620009` (SCE_AVCDEC_ERROR_INVALID_POINTER, new: all three blocks were
  allocated, 4 and 3 reference frames), then libavcodec at 59 ms a picture. Before it: free user 8192 KB, cdram 4096 KB,
  phycont 17408 KB (1 MB of the reserve lent to the buffer heap, with 8 MB of holes in the texture heap).
- Cause of the lent chunk: `GpuHeap::onlyReserveLeft` asked for video memory under 1 MB, which never happens with
  cdram_reserve_kb, so no buffer went into a texture heap hole any more (0 "placed in the texture heap" lines in
  the user's log, ut1, dp4, dp5). Fixed: the test is now "under the reserve + 1 MB" (gt188).
- The 0x80620009 itself was not reproduced. Ruled out at boot and in races (gt186 / gt187, new test settings):
  - phycont partly taken, same block sizes as the user's case (dq9216: 17408 KB before, picture in video memory;
    dq10240): created.
  - little main memory (`debug_decoder_probe`: 16 / 12 / 10 / 8 / 6 / 4 MB free): created every time; the decoder takes
    no main memory.
  - in a Medium race every 20 s on the game thread (`debug_decoder_probe_race=20`): dp4 (user's settings) 9 of 9
    created, one with 3 reference frames while 3 MB were lent; dp5 (20 MB of video memory blocked, main memory at
    1 MB) 8 created, 3 failed for lack of a block (0x80024309, the known case), none with 0x80620009.
  In every log so far the decoder was made whenever the whole reserve was free, so keeping it free is the fix that
  is backed by data. A failed CreateDecoder now logs the block addresses and free memory; a chunk that is not given
  back cleanly (unmap / free result) is logged too.
- After the fix (gt188): dp6 (user's settings) clean, 28.1 fps, nothing lent, 11 of 11 probes created; dp7 (as dp5,
  20 MB blocked) clean, 28.6 fps, 0 chunks lent (dp5: 13), buffers in texture heap holes instead, 11 of 11 created
  (dp5: 8 of 11).
- User's test version is now work/gt188.self (so_keep.sh K), same settings file.

## Fewer pixels hardly help; the slow windows are the start grids and their vertex work (2027-01-02)
Build gt189 (`racing_resolution` takes any WxH up to 960x544, sides divisible by 16: test only, the menus and the HUD
are drawn at that size too). Quick Races on the user's test settings (Medium, road_reflection=off,
cdram_reserve_kb=4096), cars close, all valid and clean, 0 errors, battery 88 -> 82 % on the charger.
- 512x384 (64 % of the pixels): 29.1 29.0 fps (rs512a, rs512b) against 28.5 28.9 at 640x480 (rs640a, rs640b); at
  equal traffic **+0.41 fps (+-0.41)**. Fragment work of the 3D view 7.3 -> 4.9 ms, of the passes after it 4.4 -> 3.1,
  GPU busy 30.8 -> 28.9 ms in the windows under the cap; the display's scene waits 2.5 ms longer instead. So 3.7 ms of
  fragment work are worth about 0.5 ms of frame: a smaller picture is not a way to 30 (and it is visibly softer).
- Where the frames are lost now (every 10 s window of rs640a/b, ut1, dp6): steady driving runs 290-300 frames per
  10 s with 30-45k triangles and the GPU busy 25-28 ms. The windows at 224-260 frames are the two around each start:
  the grid with the flyby and the launch, 65-90k triangles a frame (peaks 100-120k), vertex work 30-39 ms a frame,
  GPU busy 38-41 ms. There the vertex side is the limit, not the pixels.
- Shader length is not that vertex work. Instruction counts from the .gxp header (word at 0x3c): cworld_v 42,
  cworldhl_v 51, car_v 80, worldbone_v 120 (the flag girl), cucap_v 137, **ccar_v 213** (all three highlight kinds
  are computed for every vertex). `car_specular=off` (cs0a, cs0b): 28.7 28.7 fps, +0.04 (+-0.41) at equal traffic,
  start windows as before. One program per highlight kind (ccar0_v 105, ccar1_v 133, ccar2_v 143 instructions, the
  three lights of kind 2 as two matrix products; build gt190, run vk1, picture right): 28.7 fps, +0.08 (+-0.44),
  vertex time per 1000 triangles 0.385 ms against 0.39-0.42, start windows 234 / 241 frames. Not kept
  (work/car_vertex_kinds/: patch and the three .gxp files).
- The parameter buffer is not it either: `gxm_parameter_buffer_mb=32` (pb32a; the 16 MB more come out of phycont,
  the movie decoder's reserve): 28.8 fps, +0.36 (+-0.44), start windows 242 / 247 / 240 frames with the GPU busy
  33-39 ms as before.
- In the launch window the GPU is the limit: busy 38-43 ms, the display call 29.8 ms (19.4 later) because
  beginFrame waits 16.7 ms a frame for the frame slot of three frames ago, the game thread waits 24.5 ms per call
  for it (rs640a, frames 2241-2480). Vertex time follows the triangle count (0.39-0.42 ms per 1000 in every
  window), so fewer triangles at the grid is the only lever found there.
- Battery: 90 % at midnight, 75 % after eight races and the idle time between ("on the charger" the whole
  time, the level holds during a race and does not come back when idle): the charger contact again.
- What the triangles at the grid are (frame dump on Medium, run fdm1: flyby frame 2251, countdown 2401, just after
  GO 2551): 107 / 67 / 77 thousand, of them the seven opponents (IDI_CAR_FX t1) 52.0 / 38.8 / 27.7 in 225-391 draws,
  the player's car with its tyres 21.3 / 15.0 / 16.2, the flag girl 9.0 (8 draws), all of the world 20 / 8 / 20.
  So the cars are 70-80 % of the start's triangles; on Medium the opponents' model levels are 0..4 (Low: 1..4).
- `race_car_lod=1` on Medium (opponents 1..4, what Low draws; clm1, clm2, valid, clean, 0 errors, battery 76-78 %
  charging): the first 10 s after GO 26.5 and 25.8 fps with 43-50 thousand triangles, against 23.3-25.4 (mean 24.2)
  with 65-76 thousand in the eight runs without (work/launchcmp.py); slowest window of the race 24.8 / 25.4 against
  22.9-24.4; whole race +0.09 fps (+-0.31) at equal traffic, i.e. nothing outside the start. At the countdown the
  car beside the player looks the same (work/opp_lod_grid_cmp.png: top without, bottom with); the flyby's close-ups
  were not looked at. A default players may see: the user's decision (setting exists, off by default).
