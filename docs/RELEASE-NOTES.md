# Release notes

## v0.4.0 (pre-release)

Headlights on every preset, a faster High preset, and movies. Install the new `NFSCVita.vpk` over the old one with
VitaShell; your game files, saves and settings stay.

**Required plugins:** [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) (the fourth CPU core) and
[PSVshell](https://github.com/Electry/PSVshell) with the CPU at 500 MHz. The port still leaves the CPU clock to
PSVshell (`cpu_clock=0`).

### New
- **Movies at full speed.** Unpack `NFSCVita-movie-converter.zip` (a download of this release) on your PC,
  double-click `Convert movies.bat`, choose your Carbon folder (about 10 minutes), and copy the `MOVIES` folder
  with the new `.mp4` files to `ux0:data/NFSCVITA/MOVIES`. The movies then play by themselves: the Vita's video
  decoder plays the pictures (the approach of [NFSUG2_VITA](https://github.com/danos-x5/NFSUG2_VITA)). The
  converter downloads ffmpeg once, names every file correctly and checks each result. Without the `.mp4` copies
  the movies stay skipped (`skip_movies=auto`, new default); `skip_movies=off` plays them from the game's own
  `.vp6` files at about half speed.
- **PlayStation button prompts in the menus.** Double-click `Get button icons.bat` (in
  `NFSCVita-button-icons.zip`, a download of this release) and copy the `XtendedInputButtons.tpk` it fetches to
  `ux0:data/NFSCVITA/GLOBAL/`: the menus then show the console versions' prompts with PlayStation buttons
  (`button_prompts`). The icons come from [XtendedInput](https://github.com/xan1242/NFS-XtendedInput) (art by
  Aero_), which the port cannot ship; without the file the PC's keys stay.
- **Touch moved to the front screen.** The menu and map cursor now follows your finger on the touch screen (tap to
  click), and while driving the touch screen's left half looks back, the right half changes the camera. The rear
  panel now holds the menus' extra buttons: upper corners for the L2 / R2 prompts, lower corners for L3 / R3, and
  Select for the SELECT prompt (L / R were doing double duty before). Every touch zone (the screen's two halves,
  the four rear corners) can be given another action, for driving and for menus separately, in the Settings
  screen (`touch_*` settings), and each panel can have dead areas along its edges and between the zones
  (`front_touch_dead_border` and others) so resting fingers press nothing.
- **Every button can be changed** in the Settings screen, for driving and for menus separately (`btn_*`), and
  the stick dead zones, outer zones and response curve (`left_stick_deadzone` and others).
- **The console on-screen keyboard** for the profile name and other text fields (`text_entry=console`; the Vita's
  keyboard stays the default): Cross types the letter, Square deletes, Start finishes.
- New settings: `motion_blur`, `shader_detail`, `racing_resolution` (now `640x480`, `960x544` or `manual`),
  `button_prompts`, `text_entry`, `front_touch`, the `touch_*` zones, `button_layout`, `btn_*` and the stick settings (all in the Settings screen, see the README).

### Faster
- **High preset: about 26 fps in races instead of 20.** Motion blur alone added about 40 render passes a frame; it
  is now off by default (`motion_blur=game` brings it back). Medium runs at about 28 fps, Low at the 30 fps cap
  most of the time. The speed profile (PGO) was re-recorded for this build.

### Fixed
- **Headlight beam on Medium and High.** Those presets picked a shader level whose headlight the port does not
  draw, so the beam on the road was missing. The port now keeps the level it draws fully (`shader_detail=vita`,
  same speed).
- Movies fill the screen and keep their speed (the picture conversion and the copies of the decoder's rows are
  native now).
- The headlight beam also stays when the shader detail is raised in the game's Video options while playing.
- The racing resolution is fixed unless `racing_resolution=manual`: a higher choice in the Video options no longer
  takes effect by surprise.
- The detail preset is now written by the port itself when `gfx_detail` changes, so the limits above also hold on
  the very first start.

### Known issues
- Depth of field is not drawn.
- Movies without the `.mp4` copies play at about half speed.
- A small mouse arrow (the PC's cursor) stays in the middle of the menus.
- The career is tested up to just after the first boss; please report anything that stops you later on, with
  `nfscvita.log` and `nfscvita.prev.log` attached.

Icon and LiveArea artwork by u/Either-Version-9577.

Unofficial, non-commercial fan port, not affiliated with or endorsed by Electronic Arts.

## v0.3.0 (pre-release)

The PC's colour grading and glow, working graphics presets, and your video settings are kept. Install the new
`NFSCVita.vpk` over the old one with VitaShell; your game files, saves and settings stay.

### New
- **Colour grading and glow.** Carbon's own look is now drawn in races, free roam and menus: the colour grading
  (the cool blue tint instead of the plain yellow-brown picture), the glow around lights and the vignette. It costs
  almost no speed (Low: 29.0 fps with it, 28.7-29.9 without, in the same race). It can be turned off with
  `post_effects` in the Settings screen.
- **Medium and High presets work.** `gfx_detail` = `medium` adds road reflections and more world detail; `high`
  also turns on motion blur. High used to crash when a race loaded; that is fixed. Race speed on this build: about
  29 fps (Low), 24 (Medium), 22 (High).

### Fixed
- **Your video settings are kept.** The detail preset was applied again at every start, so changes in the game's
  Video options were lost. Now the preset is applied once, and again only when you change `gfx_detail` in the
  Settings screen.
- The cause of both the missing effects and the High crash was one bug in the port's Direct3D layer (a screen copy
  left the game's stack 4 bytes off).

### Known issues
- Depth of field is not drawn, and motion blur (High) uses a simple stand-in.
- Night scenes are as dark as on PC: raise Brightness in the game's Video options if you need to.
- The career is tested up to just after the first boss; please report anything that stops you later on, with
  `nfscvita.log` and `nfscvita.prev.log` attached.

Icon and LiveArea artwork by u/Either-Version-9577.

Unofficial, non-commercial fan port, not affiliated with or endorsed by Electronic Arts.

## v0.2.0 (pre-release)

Faster, a settings screen on the Vita, and a working Brightness slider. Install the new `NFSCVita.vpk` over the old
one with VitaShell; your game files, saves and settings stay.

### New
- **Settings button on the LiveArea.** The game's LiveArea page now has a *Settings* button at the bottom (like the
  GTA: San Andreas port). It opens a settings screen where you can change the port's options (frame rate, detail,
  widescreen, audio rate, rear touch, ...) with the D-pad or touch, then save and start the game. *Start* still
  boots the game directly. You no longer need to edit `nfscvita.cfg` by hand. The screen comes from
  [NFSUG2_VITA](https://github.com/danos-x5/NFSUG2_VITA) by danos-x5.
- **Brightness works.** The Brightness slider in the game's Video options now changes the picture.

### Faster
- The game's draw-list work now runs on a second CPU core while the game prepares the next frame (the approach
  NFSUG2_VITA uses). In a career test the in-world frame rate went from about 22.6 to 26.2 fps; a race with full
  traffic runs at about 33 fps with the 30 fps cap off (444 MHz, CapUnlocker). The speed profile (PGO) was
  re-recorded for this build.
- Test builds with this change showed a glitched player car now and then (giant car, ghost body, wheels off the
  car). That is fixed in this release: each draw job now keeps its own copy of the camera data.

### Known issues
- The picture is darker than on PC: the game's colour grading and glow are not drawn yet.
- The career is tested up to just after the first boss; please report anything that stops you later on, with
  `nfscvita.log` and `nfscvita.prev.log` attached.

Icon and LiveArea artwork by u/Either-Version-9577.

Unofficial, non-commercial fan port, not affiliated with or endorsed by Electronic Arts.

## v0.1.9 (pre-release)

A fix for the black screen after the first boss race. Install the new `NFSCVita.vpk` over the old one; your game
files and saves stay.

### Fixed
- **Black screen after beating Kenji, again** (#9, still happening in v0.1.8): after the race the game waits for a
  file read that runs on one of its helper threads. v0.1.8 let that thread run only while it still had a job
  waiting; once it took the read, it needed one more turn to finish it and never got it. The waiting loop now lets
  it run on every pass. Tested with the reporter's save, also with this release build: the game now reaches the bonus cards
  and free roam after the race every time.

### Known issues
- The career is tested up to just after the first boss; please report anything that stops you later on, with
  `nfscvita.log` and `nfscvita.prev.log` attached.

## v0.1.8 (pre-release)

Crash fixes from your reports, and faster again. Install the new `NFSCVita.vpk` over the old one; your game files
and saves stay.

### Fixed
- **Crash on the loading screen after a career event** (issue #8: the first speed-camera event in career
  territory). The cutscene after the event needs a large texture, and the port's graphics memory could only grow
  in whole 16 MB blocks, so a smaller amount of free memory went unused and the texture could not be created. The
  graphics memory now also grows in smaller steps, and first frees textures the game has already let go. The same
  cause most likely explains the crashes in the Quick Race car selector (#4), before a canyon race (#6) and in a
  speed trap after the textures vanished (#7); any such failure is now written to the log.
- **Crash after 30-40 minutes of play** (#5): a debugging aid kept a history for every texture the game ever
  made, and the port's own memory slowly filled up. It is off now; memory use stays flat in long sessions.
- **Black screen after beating Kenji** (#9): while closing a file, the game waited for a read that needed one of
  its helper threads, and that thread could not run until the wait ended. The waiting loop now lets the helper
  thread run.

### Faster
- **About 18 % faster than v0.1.7** (free roam at 500 MHz: about 27.8 fps instead of about 23.4).
  - Log lines are written by a thread of their own: writing them to the memory card used to wait behind the
    game's own reads and caused many of the short in-race freezes.
  - New profile-guided optimization profile, native audio resampling, smaller sound-routine code, faster vector
    math (NEON), and cheaper effect state changes.

### Known issues
- Issues #4-#9 could not all be reproduced here; if one of them still happens, please attach `nfscvita.log` (it
  now says which memory ran out).
- Spoken audio follows your game files: a copy installed in another language speaks that language.

## v0.1.7 (pre-release)

Faster again, especially where the frame rate used to drop. Install the new `NFSCVita.vpk` over the old one; your
game files and saves stay.

### New
- **About 14 % faster.** Free roam at 500 MHz: about 23.4 fps instead of about 20.5; the slowest stretches about
  17.5 instead of 15.5 fps.
  - **Profile-guided optimization (PGO):** the build is optimized with profiles recorded on a real Vita (free roam,
    a race with full traffic, the menus), as [NFSUG2_VITA](https://github.com/danos-x5/NFSUG2_VITA) does. About
    +10 %.
  - **Smaller vertex uploads:** the game's per-frame buffers for particles, light glows and similar quads were copied
    to the GPU whole (180 KB) on every frame; now only the part the game wrote (usually ~25 KB). About +3 %.
  - **Cheaper clock reads:** the game reads the clock about 1000 times a frame, most of them while new city
    sections load.

### Known issues
- Rare short freezes (up to about a second) when the game's sound thread holds its lock for a long time; being
  investigated.
- Spoken audio follows your game files: a copy installed in another language speaks that language.

## v0.1.6 (pre-release)

Faster, a working world map, and the keyboard opens by itself. Install the new `NFSCVita.vpk` over the old one; your
game files and saves stay.

### New
- **About 6 % faster.** The recompiler now keeps the game's local variables in CPU registers instead of memory where
  no other code can see them (the stack-slot optimization from [NFSUG2_VITA](https://github.com/danos-x5/NFSUG2_VITA)).
  Free roam at 500 MHz: about 20 fps instead of about 18.8.
- **World map and mouse menus work.** Carbon's PC map uses a mouse cursor, which the Vita did not have. The rear
  touch is now the cursor: the whole rear panel stands for the screen, the cursor goes where your finger is, and a
  short tap clicks (selects a race). The right stick moves it too. With the finger at the panel's edge (or the right
  stick pushing against it) the map scrolls that way. Only in menus and maps; while driving the rear touch keeps its
  look-back and camera functions.
- **The keyboard opens by itself** on text fields such as the profile name, and its title says what you are
  editing. Select + Triangle still opens it by hand.

### Fixed
- The game's log of the previous run is kept as `ux0:data/NFSCVITA/nfscvita.prev.log`, so a crash log survives a
  restart (please attach it to bug reports after a crash).

### Known issues
- Spoken audio follows your game files: a copy installed in another language speaks that language.

## v0.1.5 (pre-release)

The quick race freeze with a teammate is fixed. Install the new `NFSCVita.vpk` over the old one; your game files and
saves stay.

### Fixed
- **A quick race froze while loading when the teammate's car had finished loading in the menu**
  ([#1](https://github.com/Swisha33/NFSCVita/issues/1)). At the race start the game waits in a loop for the cars to
  load, while one of EA's worker threads does the reads. On the Vita only one thread runs game code at a time, and
  that loop never let the worker in: a deadlock. The loop now gives way for 1 ms per pass (`race_start_yield=off`
  restores the old behaviour). Loading that race can still take a while.

## v0.1.4 (pre-release)

Quick races with top-tier cars load again. Install the new `NFSCVita.vpk` over the old one; your game files and saves
stay.

### Fixed
- **Quick race (and other races) with top-tier cars such as the Lamborghinis froze while loading**
  ([#1](https://github.com/Swisha33/NFSCVita/issues/1)). The game's car memory was cut to 24 MB to make room for the
  city; a race full of exotic cars needs over 33 MB. It is now 46 MB (10 MB more memory for the game overall), and
  the city's 74 MB track section has its memory range kept free from the start, so both fit.

### Known issue
- A quick race can still freeze while loading if you pick a **teammate** and wait until **his car has finished
  loading** in the menu before starting. Start the race (X) before his car appears to avoid it. Being worked on.

## v0.1.3 (pre-release)

No more long freeze at the end of a race, and new artwork. Install the new `NFSCVita.vpk` over the old one; your game
files and saves stay.

### Fixed
- **The game froze for 20 seconds to over 2 minutes** (sound kept playing) when a race ended or a big track section
  was dropped. The game's chunk unloader searched the whole section again for every 64 pieces it removed; that took
  no time on a PC but minutes on the Vita. A native version does it in one pass. `fast_chunk_unload=off` runs the
  game's own code (for comparison).

### New
- **Icon and LiveArea artwork** by Reddit user u/Either-Version-9577 (also in the updated v0.1.2 VPK).

## v0.1.2 (pre-release)

Widescreen and headlights. Install the new `NFSCVita.vpk` over the old one; your game files and saves stay.

### New
- **Widescreen** ([#2](https://github.com/Swisha33/NFSCVita/issues/2)): the picture is drawn for the Vita's 960x544
  screen instead of a stretched 4:3 one. Cars and the world keep their shape, the race view shows more to the
  sides, and the HUD sits at the screen edges; menus are centred. It costs no speed (the game still draws 640x480).
  Values from ThirteenAG's NFSCarbon.WidescreenFix, as the macOS port uses them. Setting `widescreen_fov=0/1/2`
  picks the field-of-view variant (default 1).
- **Headlights** ([#2](https://github.com/Swisha33/NFSCVita/issues/2)): the headlight beam lights the road and walls
  at night again. `headlights=off` turns it off.

### Fixed
- A crash at the career start when video memory ran out (render target creation); the GPU heaps now use spare
  video and main memory and give empty chunks back.

## v0.1.1 (pre-release)

Bug-fix update for v0.1.0. Install the new `NFSCVita.vpk` over the old one; your game files and saves stay.

### Fixed
- **Crash when the free roam starts after the career prologue** ("guest memory exhausted"). The city's 74 MB
  section is loaded again at that point and no longer finds its memory taken: the freed range is kept for it, and
  under memory pressure the port now frees its own copies of static vertex/index buffers (they come back when the
  game needs them).
- **Road and building textures sliding when the camera view changes.** Some world shaders were given a random
  texture offset; it is now zero as on PC.
- **Missing characters in cutscenes**: bodies and faces are drawn (skinned meshes and the facial animation).

### Changes
- About 6 MB more memory for the game (smaller host heap).
- New diagnostic settings for bug reports: `pool_log=N` (the game's memory pools every N seconds),
  `debug_texoffset=on`.

## v0.1.0 (pre-release)

First public build of the Need for Speed Carbon (PC v1.4) port to the PS Vita. **Early and rough**: it boots,
races, free roam and the career start work, but it runs at about 20 fps and has known issues. Please report bugs
with `ux0:data/NFSCVITA/nfscvita.log` attached.

This port is vibe-coded: written almost entirely by an AI coding assistant (Claude Code), directed and play-tested
on a real Vita by the maintainer.

**You need your own copy of the PC game, version 1.4** (the `NFSC.exe` with SHA-256
`baaaaec33873d4ba7e4dbae6a5212049ffdcf9679a35d865d7625b4189952fd3`). No game data is included: copy your game folder
to `ux0:data/NFSCVITA/`. See the [README](../README.md#install).

### What works
- Boot, front end, profiles and saves (`ux0:data/NFSCVITA/save/`)
- Races and free roam with sound, HUD, minimap, traffic, car reflections
- Career start (intro race and the first city section)
- Vita control layout (NFSUG2_VITA's), changeable on the Controls screen; rear touch for look back / camera

### Performance
- About 20 fps in the city (CPU-bound; measured at 500 MHz with CapUnlocker). Recommended:
  [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) (fourth core) and [PSVshell](https://github.com/Electry/PSVshell)
  at 500 MHz. The port no longer sets the
  CPU clock itself (setting `cpu_clock`, default `0`).
- Recent gains: the EA audio thread runs on its own core next to the Vita's audio mixer (+8 %), small scenery is
  culled earlier (`scenery_scale`, +7 %), five helper threads the game raises to high priority (network, file and EA thread library) stay at normal
  priority (+7 %).

### Known issues
- Movies are skipped (`skip_movies`): the VP6 video decoder is too slow on the Vita in this version.
- Memory is tight; the track streaming pool is smaller than on PC (`stream_track_kb=46000`), so the world can fill in
  late after a fast move into a new area. Later parts of the career are untested.
- No online play.

### Install
1. Install `NFSCVita.vpk` with VitaShell.
2. Copy everything in your game folder (with `NFSC.exe`) to `ux0:data/NFSCVITA/` (the `MOVIES` folder can be left
   out).
3. Start the game.

The VPK's icon and LiveArea show the game's own logo and art. A VPK you build yourself gets them from your copy
(`tools/vita/livearea_art.py`); without that step it has plain images with the game's name as text.

Unofficial, non-commercial fan port, not affiliated with or endorsed by Electronic Arts.
