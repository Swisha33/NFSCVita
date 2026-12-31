<a id="readme-top"></a>

<div align="center">

<img src="assets/logo.png" alt="NFSCVita" width="128" height="128">

<h3 align="center">NFSCVita</h3>

<p align="center">
  <b>Need for Speed Carbon, on the PS Vita</b>
  <br />
  <br />
  A fan port of the PC version of Need for Speed Carbon (2006, version 1.4)
  <br />
  <br />
  <a href="#install">Install</a>
  &nbsp;·&nbsp;
  <a href="#controls">Controls</a>
  &nbsp;·&nbsp;
  <a href="#settings">Settings</a>
  &nbsp;·&nbsp;
  <a href="#known-issues">Known issues</a>
  &nbsp;·&nbsp;
  <a href="../../issues">Report a bug</a>
</p>

</div>

> **Version 0.9.3, pre-release: the map loads ahead of the car and nearest pieces first (less grey, missing map on Medium), a rare freeze in the middle of a race and several rare crashes are fixed (locks that did nothing), a career movie no longer plays at a crawl, three crashes when memory runs out are fixed, the yellow lamps and streetlights no longer cut out, the race-start girl is no longer distorted, race starts stutter less, sound is mixed at 16 kHz and no longer repeats itself in busy races, the eighth racer has a car again, crashes at a race load and on leaving the in-race Video options are fixed, there are fewer short stalls while driving, the race display is drawn beside the 3D view, a stuck main menu after the online login is fixed, the mouse arrow in the menus and the keyboard's wrong "crew name" line are gone, career movies play smoothly again (the video decoder always has its memory), the track streaming pool is as large as on PC (70 MB, the city's 72 MB texture section loads in pieces), buttons work again after cancelling the login keyboard, crash fixes for long career sessions (leaving a race, the end of a race, the start of a movie), movies start without a stutter and the start-screen movie plays smoothly, settings changed in a race are saved, the on-screen keyboard closes after Done (online sign-in), races with many AI cars no longer freeze, and the
> game can update itself.** Quick Races among the AI cars run at about 29 fps on Low, about 25 in the slowest
> stretches (measured 2026-12-26 on v0.9.1 in our test race, with the test car driving among the other cars; the higher figures
> this README gave before, up to 28, came from tests that did not check that). Medium runs at about 27 to 28 fps in the same
> race. High is slower and has not been measured this way yet.
> **DMR is required** (see Requirements). Online play works on the
> [Warehouse](https://warehouse.games) community server (see [Online play](#online-play-optional)). The career (players
> have beaten the first boss and gone on), races, free roam and police chases work. In free roam the game holds its
> 30 fps cap most of the time (about 29 fps on Low and Medium, 28 on High at 500 MHz). There are known issues. Expect
> bugs; save often. Next up: more speed in races with AI cars.

> **Vibe-coded.** This port was written almost entirely by an AI coding assistant
> ([Claude Code](https://claude.com/claude-code)), directed and play-tested on a real Vita by the maintainer. Changes
> are tested on hardware and logged in [docs/STATUS.md](docs/STATUS.md), but expect rough edges in the code.

This is not a decompilation or a rewrite of the game. The code of your own `NFSC.exe` is translated to C++ ahead of
time (static recompilation) and runs on the Vita with replacements for what the Vita lacks: Windows, Direct3D 9
(drawn with sceGxm), DirectSound, DirectInput and the Visual C++ 7.1 runtime. The gameplay itself (physics, AI,
career, saves) is the game's own.

**No game files are included.** You need your own copy of the PC game. The VPK contains the port's runtime and the
code recompiled from the game's executable, but none of its data: the game reads that from your copy on the memory
card.

## Screenshots

Taken on a PS Vita (960x544).

| | |
|---|---|
| ![Quick Race start with AI opponents (Medium preset)](assets/screenshots/race-chinatown.png) | ![High preset: Chinatown at night](assets/screenshots/high-preset-neon.png) |
| ![High preset: cornering under streetlights](assets/screenshots/high-preset-turn.png) | ![High preset: headlights and car reflections](assets/screenshots/headlights-front.png) |
| ![Main menu with PlayStation button prompts](assets/screenshots/main-menu.png) | ![Console on-screen keyboard (text_entry=console)](assets/screenshots/console-keyboard.png) |
| ![Online lobby on the Warehouse server, chat box at the bottom](assets/screenshots/online-lobby.png) | ![An online race on the Warehouse server](assets/screenshots/online-race.png) |
| ![Racing online from the Vita](assets/screenshots/online-race-2.png) | ![Online race results](assets/screenshots/online-standings.png) |

Screenshots show Need for Speed Carbon, (c) Electronic Arts; they are here only to show the port running.

## Requirements

- Need for Speed Carbon for PC, **version 1.4**, installed (your own copy). The port is built against one exact
  `NFSC.exe` (unwrapped, 7,217,152 bytes, SHA-256
  `baaaaec33873d4ba7e4dbae6a5212049ffdcf9679a35d865d7625b4189952fd3`), the same one the
  [Mac](https://github.com/vasist15-source/nfs-carbon-mac) and
  [Android](https://github.com/codepdbh/nfscarbonpc-androidevolved) ports require. The game checks it at start and
  closes with a message in the log if it differs.
- PS Vita with HENkaku / Ensō and [VitaShell](https://github.com/TheOfficialFloW/VitaShell)
- About 5.5 GB free on the memory card (about 4.5 GB without the `MOVIES` folder; movies are skipped by default)
- [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) (required): it lets the port use the Vita's fourth CPU
  core.
- [PSVshell](https://github.com/Electry/PSVshell) (required): set the CPU to 500 MHz (the speeds below were measured
  at 500). The port sets the bus and GPU clocks itself but leaves the CPU clock to you (see `cpu_clock` under
  [Settings](#settings)).
- [DMR](https://github.com/GrapheneCt/DMR) (required, firmware 3.65): it raises the memory a game may use from 365 to
  381 MiB. The port keeps it free for the graphics heaps and the video decoder, and makes the track streaming pool
  as large as on PC (70 MB).

## Install

1. Download `NFSCVita.vpk` from the [Releases](../../releases) page (or [build it yourself](#build)) and install it
   with VitaShell.
2. On your PC, open the game folder (the one with `NFSC.exe`) and copy **everything inside it** to
   `ux0:data/NFSCVITA/` (VitaShell's FTP or USB mode works). `NFSC.exe` must end up at `ux0:data/NFSCVITA/NFSC.exe`.
   The `MOVIES` folder can be left out.
3. **Required:** install [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker),
   [PSVshell](https://github.com/Electry/PSVshell) and [DMR](https://github.com/GrapheneCt/DMR) (follow their
   instructions; all three go under `*KERNEL` in `ur0:tai/config.txt`, then reboot). CapUnlocker lets the port use the
   Vita's fourth CPU core; in PSVshell set the CPU to 500 MHz; DMR gives the game 16 MB more memory. The speeds in this
   README were measured with all three. Without DMR the game still starts, but with less memory (the log says
   "budget not grown"). The game warns at start when one of the three is missing from the tai `config.txt`.
   [AutoPlugin 2](https://github.com/ONElua/AutoPlugin2) can install CapUnlocker and PSVshell (its PSVshell mod and
   PSVshellPlus variants are accepted too), but **not DMR**: copy `dmr.skprx` to `ur0:tai/` yourself and add the line
   `ur0:tai/dmr.skprx` under `*KERNEL` in `ur0:tai/config.txt`, then reboot.
4. Start the game from the home screen.

If the game closes right away, `ux0:data/NFSCVITA/nfscvita.log` says why (most often: a missing file or a different
`NFSC.exe`).

The first start takes a while (shaders and the profile are set up). Saves go to `ux0:data/NFSCVITA/save/`.

### Movies (optional)

The Vita's processor decodes the game's own `.vp6` movies at only about half speed, so they play only once you
have made H.264 copies on your PC (until then they are skipped): unpack `NFSCVita-movie-converter.zip` from the
[release](https://github.com/Swisha33/NFSCVita/releases) (or use `tools\movies` from this repository), double-click
`Convert movies.bat` and choose your Carbon folder. It downloads ffmpeg once (checked against its SHA-256), writes an
`.mp4` beside each `.vp6` with the right name, and checks each result (all 53 movies: about 10 minutes on a
laptop, about 440 MB). Then copy the whole `MOVIES` folder (both
file types) to `ux0:data/NFSCVITA/MOVIES`: the movies now play by themselves (`skip_movies=auto`). The Vita's video
decoder plays the `.mp4` pictures; the sound and timing still come from the `.vp6`. `skip_movies=on` skips them
anyway, `off` plays them even without the `.mp4` copies (half speed).

### PlayStation button icons in the menus (optional)

The menus show the PC's keys unless you add the controller icons of
[XtendedInput](https://github.com/xan1242/NFS-XtendedInput) (xan1242; icon art by Aero_). The port cannot ship them
(the art has no stated licence), so fetch them yourself: double-click `Get button icons.bat` (in
`NFSCVita-button-icons.zip` from the [release](https://github.com/Swisha33/NFSCVita/releases), or `tools\prompts` in
this repository). It downloads XtendedInput 1.22's Carbon pack, checks its SHA-256 and takes out its one icon file,
`XtendedInputButtons.tpk`; copy that to `ux0:data/NFSCVITA/GLOBAL/` (or give the script `-VitaIp <the Vita's IP>`
with VitaShell's FTP server running). From the next start the menus show the console versions' prompts with
PlayStation buttons (`button_prompts=console`).

### Online play (optional)

EA's servers for Carbon are long gone; the port connects to [Warehouse](https://warehouse.games), a community server
that stands in for them (not run by EA or by this project). You need Wi-Fi and the CD key of your own Carbon PC copy.

1. Make an account on [warehouse.games](https://warehouse.games) (Profile page). The in-game name and password set
   there are what the game asks for; they are separate from the website login.
2. Start the game and choose **Quick Match** or **Custom Match** in the main menu.
3. The first time, type your CD key when the game asks for it.
4. Log in with your Warehouse in-game name and password; the game's "auto login" option remembers them.

Login, the lobby with its chat, creating and joining games work. `online=off` keeps the port offline.

### Updates

The game looks for a newer release on GitHub when it starts (only with Wi-Fi on; without a
connection it starts as usual). If there is one, it asks: Cross downloads it (about 16 MB) and Circle plays the
current version. The download is checked against the SHA-256 GitHub lists for it. Because an app cannot replace its
own files, a small second app, **NFSC Updater**, does the install: the game installs it the first time it is needed
(it appears on the home screen), it installs the update like VitaShell would, deletes the download and starts the game
again. Saves and settings stay. `update_check=off` turns the check off; installing a VPK by hand still works too.

### Languages

The game runs in the language of your PC copy. A copy installed in another language (French, German, Spanish, ...)
has that language in-game: menus, subtitles and the voices. `language=auto` (the default) uses English text when
`LANGUAGES/English_*.bin` is there and otherwise the language your copy has; `language=german` etc. picks another
language whose files are in `LANGUAGES`. The voices are part of `SOUND/SPEECH` and always stay those of your copy:
for English voices, copy `SOUND/SPEECH` and `LANGUAGES` from an English install.

## Controls

The default layout follows [NFSUG2_VITA](https://github.com/danos-x5/NFSUG2_VITA). Every button and touch zone can be
given another action, for driving and for menus separately, in the Settings screen (`btn_*` and `touch_*`, below);
the stick dead zones are there too. With `button_layout=game` the buttons are set on the game's Controls screen
instead, as before.

### Driving

| Button | Action |
|--------|--------|
| R | Gas |
| L | Brake / reverse |
| Left stick | Steer |
| Cross | Handbrake |
| Circle | Nitrous |
| Triangle / Square | Shift up / down |
| D-pad down | Speedbreaker |
| D-pad left | Crew |
| D-pad up | Engage event |
| Touch screen, left half | Look back |
| Touch screen, right half | Change camera |
| Rear touch corners | Nothing (each touch zone can be set in the Settings screen) |
| Select | Reset car |
| Start | Pause |

### Menus

| Button | Action |
|--------|--------|
| D-pad / left stick | Move |
| Cross | Select |
| Circle | Back |
| L / R, Square / Triangle | The menu's extra functions |
| Select | The menu's extra function shown as SELECT (SHARE icon) |
| Rear touch, upper left or right corner | The menu's extra function shown as L2 / R2 |
| Rear touch, lower left or right corner | The menu's extra function shown as L3 / R3 |
| Start | Start |

### Maps, mouse menus and text entry

In the front end and in menus or maps opened while playing (never while driving):

| Input | Action |
|-------|--------|
| Touch screen | The cursor goes where your finger is |
| Touch screen, short tap | Click (select a race on the map) |
| Right stick | Move the cursor |
| Finger at the screen's edge (or right stick against it) | Scroll the world map that way |
| L / R | Zoom the world map |

Text fields (profile name and others) open the game's own on-screen keyboard from the console versions: D-pad or
left stick to move, Cross types, Circle deletes (on an empty field it cancels), Start accepts. With
`text_entry=vita` they open the Vita's keyboard instead; the typed text goes into the game. Select + Triangle opens
the keyboard by hand.

## Settings

The **Settings** button at the bottom of the game's LiveArea page opens the settings screen: pick a value with the
D-pad (or touch), then save and start the game. **Start** boots the game directly. To see the settings screen at
every start instead, turn on *Show the start-up screen* in it.

The screen edits `ux0:data/NFSCVITA/nfscvita.cfg`, which can also be edited by hand: one `name=value` per line,
lines starting with `#` are comments. The game's own options (Video: detail levels, brightness; Audio; Controls) are
in its Options menu and are kept between starts.

| Setting | Values | Effect |
|---------|--------|--------|
| `cpu_clock` | `0` (default), `333`, `444`, `500` | `0` leaves the CPU clock to PSVshell; the others set it at start |
| `gfx_detail` | `low` (default), `medium`, `high` | The game's detail preset, applied on the next start after a change; changes made in the game's Video options are kept after that. Free-roam speed: about 29 / 29 / 28 fps; Quick Race among AI cars about 29 fps on Low; High is slower, not measured among other cars yet (High uses Medium's world detail, which keeps it within memory) |
| `world_detail_max` | `1` (default), `0` to `3` | Highest World Detail the game's Video options may use. `2` and `3` need more graphics memory than the Vita has and crash at the loading of a race with AI cars |
| `stream_ahead`, `stream_order` | `on` (default), `off` | Map loading: `stream_ahead` asks for the pieces along the way about three seconds early, `stream_order` loads the nearest missing pieces first. |
| `motion_blur` | `off` (default), `game` | Motion blur (High preset) costs about a quarter of the speed in races; `game` keeps the Video options' choice |
| `shader_detail` | `game` (default), `vita` | `game` keeps the Video options' choice (Medium and High draw per-pixel road lighting); `vita` keeps the Low preset's level |
| `racing_resolution` | `640x480` (default), `960x544`, `manual` | Resolution races are drawn in. `640x480` and `960x544` (the Vita's screen) are fixed, the Video options cannot change them; `manual` takes the Video options' choice. `960x544` is sharper but runs at about 25 fps in free roam where `640x480` holds 30; High picks 800x600, which nearly halves the speed |
| `scenery_scale` | `0.5` (default) to `1` | Small or distant scenery is skipped earlier below `1` (the game's own value); faster |
| `post_effects` | `on` (default), `off` | The PC's colour grading, glow (bloom) and vignette |
| `console_lighting` | `on` (default), `off` | The Xbox 360 lighting of the PC's FusionFix / WidescreenFix mod; off is the plain PC lighting |
| `console_gamma` | `on` (default), `off` | The console contrast curve of the same mod |
| `road_lighting` | `on` (default), `off` | Per-pixel road lighting with headlight beams on Medium/High |
| `fog` | `on` (default), `off` | The game's distance fog |
| `widescreen_fov` | `0`, `1` (default), `2` | Field of view in 16:9: the PC's, wider, widest |
| `headlights` | `on` (default), `off` | The player's headlight on the road |
| `carbon_particles` / `carbon_sky` | `on` (default), `off` | Smoke and flares / the moving cloud sky |
| `car_reflections` | `on` (default), `off` | The car environment pass; off is faster but cars look flat in dark streets |
| `frame_rate` | `30` (default), `60` | Frame cap |
| `update_check` | `on` (default), `off` | At start (Wi-Fi only), look for a newer release on GitHub and offer to install it, see [Updates](#updates) |
| `plugin_check` | `on` (default), `off` | Before the game starts, a message names any required plugin (CapUnlocker, PSVshell, DMR) missing from `*KERNEL` in the tai `config.txt` |
| `language` | `auto` (default), `english`, `english_uk`, `french`, `german`, `italian`, `spanish`, `mexican`, `dutch`, `swedish`, `danish`, `finnish`, `polish`, `hungarian`, `czech` | Text language, see [Languages](#languages) |
| `skip_movies` | `auto` (default), `on`, `off` | `auto` plays the movies once the `.mp4` copies are there, else skips them; see [Movies](#movies-optional) |
| `audio_max_rate` | `16000` (default), `22050`, `24000`, `32000`, `44100`, `48000` | Mixing rate; higher sounds better and costs speed. Above `16000` short pieces of sound can repeat in busy races |
| `button_prompts` | `console` (default), `pc` | The console prompts with PlayStation buttons in the menus once the icon file is there (see [button icons](#playstation-button-icons-in-the-menus-optional)); `pc` keeps the PC's keys |
| `text_entry` | `console` (default), `vita` | Text fields open the game's own on-screen keyboard from the console versions, or the Vita's keyboard |
| `keyboard_subtitle` | `off` (default), `game` | `game` shows the console keyboard's own subtitle ("Choose your crew name") |
| `button_layout` | `settings` (default), `game` | Buttons from the `btn_*` settings, or from the game's Controls screen |
| `btn_cross`, `btn_circle`, `btn_square`, `btn_triangle`, `btn_l`, `btn_r`, `btn_select`, `btn_start`, `btn_up`, `btn_down`, `btn_left`, `btn_right` | `none`, `gas`, `brake`, `steer_left`, `steer_right`, `handbrake`, `speedbreaker`, `nitrous`, `shift_down`, `shift_up`, `reset_car`, `crew`, `engage_event`, `camera`, `look_back`, `pause` (defaults: the Driving table above) | What each button does while driving (Select only taps) |
| `btn_..._menu` (same buttons) | `none`, `move_left`, `move_right`, `move_up`, `move_down`, `accept`, `back`, `start`, `menu_l`, `menu_r`, `select`, `l2_r2`, `l3_r3`, `square`, `triangle` (defaults: the Menus table above) | What each button does in menus |
| `left_stick_deadzone`, `right_stick_deadzone` | `8` (default), `0` to `50` | Stick dead zone in percent; raise it if the car or the cursor drifts |
| `left_stick_outer`, `right_stick_outer` | `94` (default), `51` to `100` | From this deflection in percent on the stick counts as full |
| `stick_curve` | `60` (default), `0` to `100` | `100` is a linear response, lower is finer near the centre |
| `front_touch`, `rear_touch` | `on` (default), `off` | Touch screen / rear touch inputs at all |
| `front_touch_dead_border`, `rear_touch_dead_border` | `0` to `40` (defaults: front `5`, rear `0`) | A border this wide (percent) along the panel's edges presses no touch zone (fingers resting there); the menu cursor still reaches the edges |
| `front_touch_dead_middle`, `rear_touch_dead_middle` | `0` (default) to `40` | A strip this wide (percent) between the zones presses none |
| `touch_front_menu` | `cursor` (default), `off` | The touch screen as the menu and map cursor |
| `pointer_hide_s` | `3` (default), `0` to `30` | Seconds without touch or right stick after which the mouse arrow in the menus hides; `0` shows it always |
| `touch_front_left`, `touch_front_right` | `look_back` / `camera` (defaults), or any driving action of `btn_*` | What each half of the touch screen does while driving |
| `touch_rear_ul`, `_ur`, `_ll`, `_lr` | `none` (default), or any driving action | What each rear corner (upper / lower, left / right) does while driving |
| `touch_rear_ul_menu`, `_ur_menu`, `_ll_menu`, `_lr_menu` | `l2_r2` (upper corners), `l3_r3` (lower corners), or any menu action of `btn_..._menu` | What each rear corner does in menus (the names of the console prompts' buttons) |
| `ug2_layout` | `on` (default), `off` | With `button_layout=game`: the Vita button layout above for a new profile, or the game's generic controller layout |
| `use_core3` | `on` (default), `off` | Use the fourth core when CapUnlocker opens it |
| `stream_track_kb` | `64000` (default) | Size of the track streaming pool in KB (6000 more with the DMR plugin, which makes the PC's 70000) |
| `stream_subpool_kb` | `46000` (default) | Car part of the streaming pool in KB; smaller can stop a race with top-tier cars from loading |
| `load_slice` | `on` (default), `off` | Loads streamed track sections over several frames while driving, so the game hitches less |
| `race_traffic` | `0`-`100` (default `100`) | Traffic in races, in percent of the race's own traffic setting; free roam is not changed |
| `race_ai_skip` | `1`-`4` (default `1`) | Far race opponents think only every Nth frame; their physics still runs every frame |
| `race_car_lod` | `0`-`2` (default `0`) | Race opponents use car models this many detail levels lower |
| `engine_audio_lod` | metres (default `0`, off) | The engine sound of opponents farther away than this is skipped |
| `online` | `on` (default), `off` | Online play on the Warehouse server (see [Online play](#online-play-optional)); `off` keeps the port offline |
| `console_log` | `off` (default), `on` | Also print the log to a debug console |

## Known issues

- Below 30 fps in races with AI cars (about 29 on Low among other cars, about 25 in the slowest stretches) and some short
  stutters while new city sections load (processor and graphics chip are both close to their limit; see
  [docs/STATUS.md](docs/STATUS.md) for the work on it).
- Depth of field is not drawn, and motion blur (`motion_blur=game`) uses a simple stand-in. The colour grading and glow are drawn on every preset. Up to v0.6.0 night scenes were darker than on PC (an earlier version of this README said they were as dark as on PC; a side-by-side test showed that was wrong); v0.7.0 and later fix the causes.
- Movies play at about half speed without the `.mp4` copies from the converter (see [Movies](#movies-optional)). With
  them they play at full speed (intro movies 30 fps, the start-screen movie 20 fps); only the first movie (the EA
  logo) starts with a short pause of about 0.3 s.
- Memory is tight, most of all on Medium and High details (if the game closes itself, please send the log and try
  Low). The track streaming pool has the PC's size (70 MB with DMR); the car pool is smaller (46 MB, PC
  65), which is enough for all eight racers of a race, and the world can fill in late after a fast move into a new area. Small scenery is drawn to half the PC's distance
  by default for speed: `scenery_scale=1` draws it as far as the PC does. Report crashes with the log, please.
- Parts of the map can still appear late, most of all right after the start of a race on Medium. Sound can double or
  repeat for a moment when many cars are close. About one picture in ten arrives a screen refresh late in races.
- On Medium a system message "an error occurred" without a code has been seen in races; the game keeps running. Please
  send `ux0:data/NFSCVITA/nfscvita.log` if you see it.
- Very rarely the game can stay on a loading screen when returning to the safe house (seen once in several hundred
  returns). The log records what the loader waited for: please send `ux0:data/NFSCVITA/nfscvita.log` if it happens.
- `frame_rate=60` turns the 30 fps lock off and makes the frame rate swing (about 29 to 38 fps in free roam, no gain in
  races); keep the default `30` for smooth play.
- The career: players have gone past the first boss (Kenji). An automated test played it to the end credits, with
  a boosted test car and without the free-roam parts, so later events can still hold bugs.
- Online play has been tested on one Vita so far (login, lobby, joining and playing a game on Warehouse).
- Only the one version 1.4 `NFSC.exe` above is supported.

When reporting a bug, attach `ux0:data/NFSCVITA/nfscvita.log` and `nfscvita.prev.log` (the previous session's log,
kept when the game is restarted after a crash), and any `ux0:data/psp2core-*.psp2dmp` crash dump.

## Build

Requirements: Windows 10 or later, [Python 3](https://www.python.org/downloads/), PowerShell (part of Windows), about
10 GB of free RAM (swap counts) and about 15 GB of disk space. Everything else is downloaded on the first build:
[VitaSDK](https://vitasdk.org) and [LLVM](https://llvm.org) into `.deps/`, CMake, Ninja and Capstone with pip.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File tools\build.ps1 -Game "<folder with NFSC.exe>"
```

The result is `build-release-clang/NFSCVita.vpk`. The first build translates `NFSC.exe` and the audio banks
(`SOUND/**/*.abk`) into C++ (`src/nfsc/generated/`, about an hour) and compiles it; later builds only rebuild what
changed. The build options are described at the top of `tools/build.ps1`.

- The recompiled code is generated from your own `NFSC.exe`; no game code or data is in this repository.
- The VPK on the Releases page has the game's logo and art on its icon and LiveArea. The images in this repository
  are plain ones (the game's name as text); to make the logo ones from your game files, run
  `python -I tools/vita/livearea_art.py "<game folder>"` before building (into `sce_sys/game/`, which the build
  prefers and git ignores), or add `--vpk NFSCVita.vpk` to put them into a built VPK.
- Shaders ship prebuilt in `shaders/gxp/` (compiled on a Vita with `tools/shadercomp.ps1`).
- Testing over Wi-Fi: `tools/vita.ps1` uploads a build to a Vita running
  [vitacompanion](https://github.com/devnoname120/vitacompanion) and fetches the log (set `$env:VITA_IP`, for example
  in `tools/env.local.ps1`).

| Path | Contents |
|------|----------|
| `include/` | virtual x86 CPU, runtime, Win32 and platform headers |
| `src/lib/` | runtime: guest memory, threads, Win32, C runtime, Direct3D 9 and D3DX, DirectSound |
| `src/platform/` | Vita backend: GXM renderer, audio, input, sync, logging, profiler |
| `src/nfsc/` | Carbon: entry point, controls, audio thread, audio bank code, native replacements of game functions |
| `src/nfsu/` | UG1VITA's Underground code, kept for reference; not built |
| `shaders/` | Cg shaders and compiled binaries |
| `tools/recompiler/` | the static recompiler (x86 to C++) and the audio bank translator |
| `tools/` | build, test and profiling scripts |
| `docs/` | development log ([STATUS.md](docs/STATUS.md)), notes on imports, testing and the other ports |

## Credits

- [NDRWhun](https://github.com/NDRWhun): [UG1VITA](https://github.com/NDRWhun/UG1VITA), the Need for Speed
  Underground Vita port this one is built on (runtime, recompiler, renderer)
- [danos-x5](https://github.com/danos-x5): [NFSUG2_VITA](https://github.com/danos-x5/NFSUG2_VITA) (control layout,
  on-Vita shader compiler, sampling profiler, LiveArea art script, the settings screen, the recompiler's stack-slot optimization, many
  ideas)
- [vasist15-source](https://github.com/vasist15-source): [nfs-carbon-mac](https://github.com/vasist15-source/nfs-carbon-mac)
  (Carbon addresses and data layouts: effects, controls, movies, widescreen)
- [ThirteenAG](https://github.com/ThirteenAG): [WidescreenFixesPack](https://github.com/ThirteenAG/WidescreenFixesPack)
  (NFSCarbon.WidescreenFix, MIT: the widescreen values)
- [codepdbh](https://github.com/codepdbh): [nfscarbonpc-androidevolved](https://github.com/codepdbh/nfscarbonpc-androidevolved)
  (Carbon notes)
- [Grarak](https://github.com/Grarak): [psp2-tooling](https://github.com/Grarak/psp2-tooling) and
  [mh3-wii](https://github.com/Grarak/mh3-wii)
- [GrapheneCt](https://github.com/GrapheneCt): CapUnlocker, [DMR](https://github.com/GrapheneCt/DMR)
- [TheOfficialFloW](https://github.com/TheOfficialFloW): [gtasa_vita](https://github.com/TheOfficialFloW/gtasa_vita)
  (the LiveArea Settings button)
- [valentinorzusa](https://github.com/valentinorzusa): [their fork](https://github.com/valentinorzusa/NFSCVita)'s
  change list pointed us at several bugs and speed-ups; we checked each and wrote our own fixes (what helped, what
  did not, and what we already had: [release notes, v0.5.0](docs/RELEASE-NOTES.md))
- [Zefiros94](https://github.com/Zefiros94): [NFSCVitaRus](https://github.com/Zefiros94/NFSCVitaRus), the port for
  the Russian NFSC.exe; its fix for movies that would not open with many files open pointed us at why settings were
  not saved in races (our own fix, v0.8.6)
- u/Either-Version-9577: the icon and LiveArea artwork in the release VPK (since v0.1.2), and the new Start-button
  logo and red Settings button in v0.8.0. Thank you!
- [Warehouse](https://warehouse.games): the community server that keeps Carbon's online play alive (the port talks
  to it the way its PC client plugin sets the game up)
- EA Black Box: *Need for Speed Carbon*

## License

MIT for the port's own code ([LICENSE](LICENSE)); third-party parts: [THIRD_PARTY.md](THIRD_PARTY.md).

Unofficial, non-commercial fan port, not affiliated with or endorsed by Electronic Arts. *Need for Speed* and
*Carbon* are trademarks of Electronic Arts Inc. You must own the game.
