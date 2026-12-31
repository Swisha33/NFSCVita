# Release notes

## v0.9.3 — Road Ahead (pre-release)

**The map loads ahead of the car, a rare freeze and several rare crashes are fixed, and races run a little faster.** Update
from the launcher, or install the new `NFSCVita.vpk` over the old one with VitaShell; your game files, saves and settings
stay. Required plugins as before: CapUnlocker, PSVshell (CPU at 500 MHz) and DMR.

### Fixed
- **A rare freeze in the middle of a race** (the picture stops, the game does not close). Two parts of the game changed
  the list of road sections at the same time. v0.9.2 and earlier versions have it too. In a test that provokes the
  collision on purpose the game hung within a minute without the fix and ran through with it.
- **Rare crashes with no pattern.** Several locks in the port did nothing, because of the way the program is built, so two
  processor cores could change the same data at once (file cache, sound bank cache, graphics objects). They are real locks now.
- **Grey, missing map that appears as you approach it** (reported on Medium). The game asked for the next road section's
  pieces only when the car entered it, and then loaded them in a fixed order. Now the pieces along the way are asked for
  about three seconds ahead, and the nearest ones load first. In test races a nearby piece was missing for 2 to 4 seconds
  of a race instead of 6 to 27. It can still happen, most of all right after the start of a race.
- **A career movie playing at a crawl with lagging sound after a race.** The fast movie player was 1 MB short of memory.
  It now gets by with less, and the race's scenery no longer takes memory kept for it while other memory is free.
- **The game closing itself when a movie started or a race loaded with graphics memory completely full** (two cases found
  with memory taken away on purpose).

### Improved
- **Races run about 1.5 ms per frame faster** (roughly 1 fps where the game is below the 30 fps cap): new scenery buffers
  no longer wait for the drawing queue.
- **The log now records when old sound is played again** ("doubled" sound), so reports can be matched to it.

### Tested
- 29 minutes of Quick Races on Medium (8 races on 6 routes, 28.1 fps among the other cars) and four more runs of 8 minutes
  without an error, a 97-minute play session by the author without a crash or freeze, and races with 26 MB of graphics
  memory taken away on purpose.

### Known issues
- Doubled or repeating sound for a moment when many cars are close.
- On Medium and High the game uses nearly all graphics memory. A system message "an error occurred" without a code has
  been seen in races on Medium; the game keeps running. If you see it, please send `ux0:data/NFSCVITA/nfscvita.log`.
- World Detail above the step Medium uses is set back on purpose (it needs more graphics memory than the Vita has).
- About one picture in ten arrives a screen refresh late in races, which shows as slight unevenness.

## v0.9.2 — Steady Lights (pre-release)

**Three crashes when memory runs out are fixed, and the lights and the start girl behave as they should.** Update from the
launcher, or install the new `NFSCVita.vpk` over the old one with VitaShell; your game files, saves and settings stay.
Required plugins as before: CapUnlocker, PSVshell (CPU at 500 MHz) and DMR.

### Fixed
- **The game closing itself at a race load after longer play ("guest memory exhausted").** A large car texture found
  no free range of its size. It now gets memory of its own.
- **The game closing itself at a race load on Medium details when graphics memory was full.** The game can now borrow
  the memory kept back for the movie player. If a movie starts while that memory is borrowed, it may play more slowly.
- **The game closing itself at a race load with World Detail turned up in the Video options.** The two highest steps need
  more graphics memory than the Vita has. World Detail now stays at the step Medium and High use; a higher choice is
  set back (`world_detail_max` in `nfscvita.cfg`).
- **The yellow lamps on the bend signs blinked unevenly and sometimes stopped.** The clock behind them got only about half
  its time. They now blink at their proper rate. Smoke, rain and moving textures use the same clock and also run at full
  speed again.
- **Streetlights going off and on at the start of a race.** The original game draws at most 64 light glows at a time and
  leaves out the rest; there is now room for 256.
- **The start girl was distorted for a frame or two** in the scene before a race.

### Improved
- **Less stutter at the race start.** The part that draws the picture now uses a processor core the game leaves idle while
  it waits.
- **Less work for the graphics chip:** scenery that is completely transparent is no longer shaded, and the sky is
  cheaper to draw.
- **Changing settings in the in-race options pages writes the settings file once** instead of once for every value.

### Tested
- 40 minutes of career on Medium (10 races, about 28.5 fps) and 7 minutes of free roam (about 30 fps) without a crash,
  and a race with 26 MB of graphics memory taken away on purpose. These runs used the test builds of the last two days.

### Known issues
- Medium and High details use much more graphics memory than Low. If the game closes itself, please send
  `ux0:data/NFSCVITA/nfscvita.log` and try Low.
- On Medium details, parts of the map can appear late while driving.
- Neighbouring yellow lamps blink out of step with each other; the original game does that too.
- Very rarely the game can stay on a loading screen when returning to the safe house. The log records what the loader was
  waiting for; if it happens to you, please send the log.
- The first movie (the EA logo) still starts with a short pause (about 0.3 s): it sets up the decoder.
- `frame_rate=60` makes races no faster; it only helps where the game already runs above 30 fps (free roam).

## v0.9.1 — Clear Signal (pre-release)

**Sound no longer repeats itself in busy races, the eighth racer has a car again, and two crashes are fixed.** Update
from the launcher, or install the new `NFSCVita.vpk` over the old one with VitaShell; your game files, saves and
settings stay. Required plugins as before: CapUnlocker, PSVshell (CPU at 500 MHz) and DMR.

### Improved
- **Sound is now mixed at 16 kHz instead of 22 kHz.** In busy races the Vita could not mix the sound in time, and
  short pieces of it were then played twice. In our 19-minute career tests that added up to 9 to 19 seconds of repeated
  sound at 22 kHz and to 2 seconds or less at 16 kHz. The sound is a little duller for it;
  `audio_max_rate=22050` in `nfscvita.cfg` (or the Audio page of the settings menu) brings the old rate back.
- **Fewer short stalls while driving and at race starts.** Opening and seeking in the game's files no longer holds
  up the rest of the game, and the workers that prepare a frame are no longer pushed aside at a race start.
- **Two graphics steps are cheaper** (the last brightness step of a frame and the colour table of the game's visual treatment).

### Fixed
- **A crash when leaving the Video options during a race** (new in v0.9.0). The game rebuilds its graphics at
  that moment, and the race display drawn on the second processor core used a piece that had just been released.
  It now waits for the rebuild.
- **The eighth racer of a race stood in the results without a car.** The game silently left out a car that did not
  fit into its car memory; eight cars fit now.
- **A crash while loading a race ("guest memory exhausted") in long career sessions.** A large loading buffer was
  taken and released at every load and at some point found no free range of its size; it is now taken once and kept.

### Tested
- A brand-new career from the first screen: name, the opening drive, car choice, the crew lesson, the first races and
  safe-house visits ran without an error.

### Known issues
- Very rarely the game can stay on a loading screen when returning to the safe house (seen once in several hundred
  returns). The log now records what the loader was waiting for; if it happens to you, please send
  `ux0:data/NFSCVITA/nfscvita.log`.
- The first movie (the EA logo) still starts with a short pause (about 0.3 s): it sets up the decoder.
- `frame_rate=60` makes races no faster; it only helps where the game already runs above 30 fps (free roam).

## v0.9.0 — Side by Side (pre-release)

**The race display is now drawn beside the 3D view, which made our test race a little faster.** Update from the
launcher, or install the new `NFSCVita.vpk` over the old one with VitaShell; your game files, saves and settings stay.
Required plugins as before: CapUnlocker, PSVshell (CPU at 500 MHz) and DMR.

**Correction (2026-12-22).** These notes first said races run at "about 28 fps instead of 27". Both figures came from a
test race with the test car at double engine power, and that test did not record how close the other cars were.
Measured with the test car among the other cars (standard engine power, two or more cars within 100 m for most of the
race), v0.9.0 runs at about 26 fps on Low in our test race, about 24 in the slowest stretches. Whether v0.9.0 is faster
than v0.8.9 among other cars has not been measured.

### Improved
- **The race display (minimap, position, speedometer) is now prepared while the 3D view is being drawn**, on another
  processor core, instead of after it. In the first test (Quick Race on Low, test car at double engine power, three
  races with each version) the average rose from 26.9 to 28.0 fps; see the correction above. If you ever see something
  wrong with the display, `hud_ahead=off` in `nfscvita.cfg` brings the old way back; please report it.
- **The log shows the battery level and whether the charger is connected.** If your Vita turns off while playing, the
  end of the log now tells whether the battery was empty.

### Fixed
- **The High preset with `racing_resolution=manual` at 1024x768** used to run out of memory. The same test now keeps
  running, thanks to the memory changes of v0.8.8.

### Known issues
- The first movie (the EA logo) still starts with a short pause (about 0.3 s): it sets up the decoder.
- `frame_rate=60` makes races no faster; it only helps where the game already runs above 30 fps (free roam).

## v0.8.9 — Loose Ends (pre-release)

**A stuck main menu after the online login is fixed, and two long-standing cosmetic issues are gone.** Update from
the launcher, or install the new `NFSCVita.vpk` over the old one with VitaShell; your game files, saves and settings
stay. Required plugins as before: CapUnlocker, PSVshell (CPU at 500 MHz) and DMR.

### Fixed
- **The main menu could disappear, with no button working, after leaving the online login.** A Cross on a login
  field just as the screen was left started a text entry that outlived its screen; the keyboard then opened on top of
  the main menu and took the menu with it when it closed. Such a text entry is now dropped.
- **A small mouse arrow sat in the middle of every menu.** It now shows only while you use the touch screen or the
  right stick, and hides again after 3 seconds (`pointer_hide_s`; the world map is unchanged).
- **The on-screen keyboard always said "Choose your crew name"**, also for the profile name and the online login.
  The line is gone (`keyboard_subtitle=game` brings it back).
- **The updater wrote an unused 16 MB copy of the download to the memory card** and needed that space free. It now
  unpacks straight from memory.

### Known issues
- The first movie (the EA logo) still starts with a short pause (about 0.3 s): it sets up the decoder.

## v0.8.8 — Room to Breathe (pre-release)

**Career movies play smoothly again, and the city has as much streaming memory as on PC.** Update from the launcher,
or install the new `NFSCVita.vpk` over the old one with VitaShell; your game files, saves and settings stay. Required
plugins as before: CapUnlocker, PSVshell (CPU at 500 MHz) and DMR.

### Fixed
- **Movies in the career played choppy, with the sound out of step** (crew, tutorial and boss introductions, seen
  once the cars carry large skins): the Vita's video decoder found no memory and the game fell back to a slow
  software decoder. The decoder's memory is now always kept free.
- **After cancelling the keyboard on the online login screen, no button worked in the main menu** (only left and
  right): the game still believed the keyboard was open.
- **A crash at the start of a movie after a long session**: the movie's picture buffers came from a small heap that
  had run short. They now have memory of their own, and that heap is larger.
- **The settings file could end up empty** when a save was interrupted (power off, crash). It is now written to a
  new file first and then swapped in.

### Improved
- **The track streaming pool is as large as on PC: 70 MB instead of 52** (64 MB without DMR). The city's 72 MB
  texture section used to need that much memory kept empty; it now loads in eight pieces. Less of the world loads
  late, and in a 30-minute career test no section was dropped or loaded the slow way.
- **Much more free memory while racing**: 15 MB of main memory at the lowest point of that test, before 3-4 MB.
- An old settings file with `stream_track_kb=46000` (the former default) gets the new size by itself.

### Known issues
- The first movie (the EA logo) still starts with a short pause (about 0.3 s): it sets up the decoder.
- The keyboard's subtitle always reads "Choose your crew name", also when it asks for something else.

## v0.8.7 — Clean Finish (pre-release)

**Crash fixes for long career sessions.** Update from the launcher, or install the new `NFSCVita.vpk` over the old
one with VitaShell; your game files, saves and settings stay. Required plugins as before: CapUnlocker, PSVshell
(CPU at 500 MHz) and DMR.

### Fixed
- **A crash when leaving a race** with large car skins (seen in the career after the first boss): a 4 MB working
  buffer could not be allocated. It now falls back to other memory.
- **A rare crash at the end of a race**: a menu screen was unloaded while it was still being drawn.
- **Parts of the city sometimes never loaded** when track memory was tight: the game made a compact copy of each
  section and never checked that the copy fit. Such a section is now loaded where it is.
- **Movies after a boss race played at half speed with the sound out of step**: the Vita's video decoder found no
  memory after a race. Memory is now kept free for it.
- **A possible freeze in races**: two threads could wait for each other forever.
- **Opponents misjudged the speed of the car they were following**: it always read as zero.

### Known issues
- The first movie (the EA logo) still starts with a short pause (about 0.3 s): it sets up the decoder.
- The keyboard's subtitle always reads "Choose your crew name", also when it asks for something else.

## v0.8.6 — Opening Act (pre-release)

**Movies start without a stutter, and the start-screen movie plays smoothly.** Update from the launcher, or install
the new `NFSCVita.vpk` over the old one with VitaShell; your game files, saves and settings stay. Required plugins
as before: CapUnlocker, PSVshell (CPU at 500 MHz) and DMR.

### Fixed
- **Each movie started with about half a second of choppy picture.** The Vita's video decoder was set up from
  scratch for every movie (280-375 ms before the first picture). It now stays ready between movies and is freed
  when a race loads, so races keep all their memory: after the first movie, the wait is under 0.1 s.
- **The looping movie behind the start screen was choppy.** Copying each 1280x720 picture out of the decoder took
  longer than the picture is shown (37-42 ms). The Vita's DMA engine now does the copy in about 18 ms: the movie
  plays at full speed. The intro movies show 30 fps, the start-screen movie a steady 20 fps.
- **Settings changed in the pause menu during a race were not saved** (seen in the Options from the pause menu).
  Saving now also works while the race has many files open. Thanks to the NFSCVitaRus fork by Zefiros94, whose
  fix for movies that would not open with many files open pointed us at the same cause; we wrote our own fix.

### Known issues
- The first movie (the EA logo) still starts with a short pause (about 0.3 s): it sets up the decoder.
- The keyboard's subtitle always reads "Choose your crew name", also when it asks for something else.

## v0.8.5 — Done Deal (pre-release)

**The on-screen keyboard closes again after Done.** Update from the launcher, or install the new `NFSCVita.vpk`
over the old one with VitaShell; your game files, saves and settings stay. Required plugins as before:
CapUnlocker, PSVshell (CPU at 500 MHz) and DMR.

### Fixed
- **The keyboard stayed on screen after Done** on the online sign-in ("Choose your crew name"): the name was
  taken, but the keyboard stayed on top and no button did anything, so new players could not get online. It now
  closes and the sign-in screen goes on. Creating a profile name already worked and is unchanged.

### Known issues
- The keyboard's subtitle always reads "Choose your crew name", also when it asks for something else.

## v0.8.4 — Full Reel (pre-release)

**Converted movies play smoothly.** Update from the launcher, or install the new `NFSCVita.vpk` over the old one
with VitaShell; your game files, saves and settings stay. Required plugins as before: CapUnlocker, PSVshell (CPU at
500 MHz) and DMR.

### Fixed
- **Movies jumped between about 10 and 20 fps** even with the `.mp4` copies from the movie converter. Each movie
  picture was turned into colours and copied to the graphics memory while the rest of the game had to wait. Both
  steps now run beside it: the intro movies show about 26-28 fps (about every frame the movie has; before: about
  20, with many frames skipped). Still left: each movie starts with about half a second of choppy picture, and
  the looping movie behind the start screen is choppy the first time it plays.

## v0.8.3 — Clean Sweep (pre-release)

**Two more causes of freezes in races with many AI cars are fixed.** Update from the launcher, or install the new
`NFSCVita.vpk` over the old one with VitaShell; your game files, saves and settings stay. Required plugins as
before: CapUnlocker, PSVshell (CPU at 500 MHz) and DMR.

### Fixed
- **Freezes in races with many AI cars (two more places).** After the fix in v0.8.2, a check of everything the
  drawing thread and the game thread share found two more spots where both could change the same data at once: a
  second list of nearby track areas, and the list of car models that the drawing thread walks when a car appears.
  Both are now used by one thread at a time. 6 races with 7 AI cars: none froze; no fps cost.
- **Launcher:** when an update stops (download, check or install), `launcher.log` now says why.

### For testers
- `timeline=on` (with `timing_log=on`) records what every thread does during 30 s of a race into
  `ux0:data/NFSCVITA/timeline.bin`; `tools/timeline.py` in the repository turns it into a trace.

## v0.8.2 — Steady Grid (pre-release)

**Races no longer freeze, loading while driving stutters less, and the launcher can update the game.** Install the
new `NFSCVita.vpk` over the old one with VitaShell; your game files, saves and settings stay. Required plugins as
before: CapUnlocker, PSVshell (CPU at 500 MHz) and DMR.

> **Tested on a Vita (2026-12-17):** this release build ran a 150 s free roam at 29.8 fps with no errors. The freeze
> fix was tested in 12 races with 7 AI cars in development builds, none froze. Please report any problems
> in an issue, with `ux0:data/NFSCVITA/nfscvita.log`.

### Fixed
- **Freeze in races with many AI cars.** The drawing thread and the game thread both reordered the game's list of
  nearby track areas at the same time; the list broke and the game hung (3 of 6 test races with 7 opponents). The
  list is now used by one thread at a time: 0 of 6, and Quick Races run about 1.4 fps faster than with the drawing
  thread turned off.
- **Plugin check** recognises the PSVshell builds AutoPlugin 2 installs (`psvshell_mod.skprx`,
  `psvshellplus_kernel.skprx`) (issue #14).

### Smoother
- **Fewer hitches while driving through the city:** streamed track sections load in small slices spread over several
  frames (`load_slice`, on), and the game's lookup of loaded models runs as native code (`native_solids`).

### New
- **Update check.** At start the launcher looks for a newer release on GitHub (Wi-Fi only) and offers to download and
  install it; the download is checked against GitHub's SHA-256 and installed by a small updater app (NFSC Updater).
  `update_check=off` turns it off.
- **Race options** (Settings, Performance; all off by default): `race_traffic` (traffic in races, in percent),
  `race_ai_skip` (far opponents think only every Nth frame), `race_car_lod` (simpler opponent car models), and
  `engine_audio_lod` in `nfscvita.cfg` (engine sound of opponents farther than N metres is skipped).

## v0.8.1 — Plugin Check (pre-release)

**A language setting and a check for the required plugins.** Install the new `NFSCVita.vpk` over the old one with
VitaShell; your game files, saves and settings stay. The game itself runs as in v0.8.0.

### New
- **`language` setting** (LiveArea Settings screen or `nfscvita.cfg`). `auto` (default) uses English text when
  `LANGUAGES/English_*.bin` is in your game folder, otherwise the language your copy has; `german`, `french`,
  `spanish` and the others pick a language whose files are in `LANGUAGES`. A copy installed in another language
  plays in that language. The **voices** are part of `SOUND/SPEECH` and stay those of your copy: for English voices,
  copy `SOUND/SPEECH` and `LANGUAGES` from an English install (README, "Languages").
- **Plugin check.** Before the game starts, a message names any required plugin (CapUnlocker, PSVshell, DMR) that is
  missing from the `*KERNEL` section of your tai `config.txt`, with a pointer to the README. Cross starts the game
  anyway, Circle closes. `plugin_check=off` turns it off.

## v0.8.0 — Full Grid (pre-release)

**Races with AI cars are faster and the sound no longer crackles.** Install the new `NFSCVita.vpk` over the old
one with VitaShell; your game files, saves and settings stay.

**Required plugins:** [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) and
[PSVshell](https://github.com/Electry/PSVshell) with the CPU at 500 MHz, as before, and **new:
[DMR](https://github.com/GrapheneCt/DMR)** (firmware 3.65), which gives the game 16 MB more memory. Without DMR the
game still starts, but with less memory for the city.

### Faster
- **Quick Races with a full field of AI cars: about 27 fps on Low** (v0.7.1: about 19-20). The drawing now runs on
  its own CPU core alongside the next game frame, and many of the game's busiest routines run as native code.
- High in races with AI cars: about 24 fps.

### Fixed
- **Sound crackle with many cars.** The sound mixer ran out of time in busy races; the mixer's routines are native
  code now, the sound runs at 22050 Hz and its thread gets the priority it needs.
- **High no longer crashes in races with AI cars.** The world detail ran the graphics memory out; High now uses the
  world detail of Medium (the other High settings stay).
- **Crash after restarting a race** many times.
- **Car highlights on Medium/High** were in the wrong place.
- The game's own on-screen keyboard is used for names and text.

**Updated 2026-12-16: new LiveArea art.** A new Need for Speed Carbon logo on the Start button and a red
Carbon-style Settings button, made by **u/Either-Version-9577**, who also made the icon and LiveArea artwork
since v0.1.2. Thank you! The VPK on this page was swapped for one with the new art; the game itself is unchanged.
Already on v0.8.0? Install the new VPK over it to get the new LiveArea.

Icon and LiveArea artwork by u/Either-Version-9577.

## v0.7.1 — Clear Road (pre-release)

A small fix-up for v0.7.0. Install the new `NFSCVita.vpk` over the old one with VitaShell; your game files, saves
and settings stay. Required plugins as before: [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) and
[PSVshell](https://github.com/Electry/PSVshell) with the CPU at 500 MHz.

### Fixed
- **The road on Low is no longer too dark.** The road shader got the wrong brightness values from the port, which
  left it almost black without console lighting. It now uses the same fixed values as the PC shaders: compared at
  the same spot, the road is as bright as in the original PC game.
- **Tyres on Low** used the car body's highlight formula; they now get the tyres' own, as on PC.
- **Brightness slider:** the picture no longer jumps brighter at exactly 50 % and darker again on either side.
- **LiveArea:** the Start button shows the Need for Speed Carbon logo from v0.1.2-v0.1.9 again instead of the
  black box, with the Settings button below it.

### Coming next
- Performance in races with AI cars is being worked on, but I'm busy right now, so the next bigger update will take
  a while.

Icon and LiveArea artwork by u/Either-Version-9577.

## v0.7.0 — Lights On (pre-release)

**The game is no longer too dark.** I compared the Vita side by side with the original PC game (same spot, same
car, Low preset): the Vita really was darker, the road and the cars most of all. That was a set of rendering bugs
in the port, not how Carbon looks. This release fixes the causes. Install the new `NFSCVita.vpk` over the old one
with VitaShell; your game files, saves and settings stay.

**Required plugins:** [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) (the fourth CPU core) and
[PSVshell](https://github.com/Electry/PSVshell) with the CPU at 500 MHz, as before.

### Fixed
- **Cars reflect their surroundings.** The car's environment map (the reflection of the street, lamps and sky)
  was missing, and after it was added, a bug in the port's speed-up left part or all of the reflection black at
  random: the car often looked almost black. Cars now have the same reflections as on PC.
- **Distance fog.** The world, headlight and car shaders skipped the game's fog, so distant buildings turned black
  instead of fading into the blue night haze.
- **Menus at full brightness.** Menus, dialogs, the title screen and in-game messages were drawn at half
  brightness.
- **Crash when loading a race** (a second Quick Race from the menu could stop with an out-of-memory error).

### New
- **Console lighting and gamma** (settings `console_lighting` and `console_gamma`, both on by default): the
  Xbox 360 lighting and contrast curve that PC players add with the FusionFix / WidescreenFix mod. Off gives the
  plain PC look.
- **Road lighting on Medium and High:** per-pixel headlight beams on the road with wet reflections, as the PC
  draws them at its higher shader detail (about 1 fps slower on High). If you had picked Medium or High before,
  pick it again in the Video options once.
- **New switches in the LiveArea Settings screen** (Display): console lighting, console gamma, road lighting and
  distance fog.

### Coming next
- A fix for the road on Low, which is still a bit darker than on PC (v0.7.1).
- Performance, above all in races with AI cars.

### Known issues
- The road on Low is still somewhat darker than on PC, mostly in front of the car.
- Real races with AI cars run slower than free roam (about 19-20 fps on Low in a Quick Race).
- The sound can double (repeat a short piece) in busy races.
- Depth of field is not drawn.
- A small mouse arrow (the PC's cursor) stays in the middle of the menus.

Icon and LiveArea artwork by u/Either-Version-9577.

Unofficial, non-commercial fan port, not affiliated with or endorsed by Electronic Arts.

## v0.6.0 — Online (pre-release)

**Online play is back.** EA shut Carbon's servers down long ago; the port now connects to
[Warehouse](https://warehouse.games), a community server that stands in for EA's. Log in, create or join a game,
chat in the lobby and race other players, PC players included. Install the new `NFSCVita.vpk` over the old one with
VitaShell; your game files, saves and settings stay.

**Required plugins:** [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) (the fourth CPU core) and
[PSVshell](https://github.com/Electry/PSVshell) with the CPU at 500 MHz, as before.

### How to play online
1. Make an account on [warehouse.games](https://warehouse.games) (Profile page). The in-game name and password you
   set there are what the game asks for; they are separate from the website login.
2. Connect the Vita to Wi-Fi, start the game and choose **Quick Match** or **Custom Match** in the main menu.
3. The first time, the game asks for your CD key: type the key of your own Carbon PC copy.
4. Log in with your Warehouse in-game name and password. The game's own "auto login" option remembers them.

`online=off` in `nfscvita.cfg` keeps the port offline (the online dialogs then say "Online play: coming soon.").
Warehouse is run by its community, not by EA or by this project: their rules apply, and the server can be down.

### New
- **Real networking.** The port's Winsock was a set of stubs; it now runs on the Vita's own network stack (TCP,
  UDP, name lookups, overlapped receives and event waits as the game's network code expects them).
- **Warehouse server.** The game is pointed at Warehouse the same way its PC client plugin does it, and the game's
  own SSL code talks to the server unchanged.

### Fixed
- **The lobby chat box is shown.** It is a PC-only object in the game's menus (the consoles had no text chat), so
  the console button prompts hid it along with the PC's key hints.
- **About 48,000 error lines per online session are gone.** EA's online code leaves a lock it never entered
  (harmless on Windows); the Vita reported each one in `nfscvita.log`.

### Coming next
I'm working on more performance and graphics improvements after this release: faster real races (they still run
slower than free roam), the doubled sound, and the missing graphics effects such as depth of field.

### Known issues
- Real races with AI cars run slower than free roam (about 19-20 fps on Low in a Quick Race).
- The sound can double (repeat a short piece) in busy races.
- High preset with `racing_resolution=manual` at 1024x768 runs out of memory (the default 640x480 is fine).
- Depth of field is not drawn.
- A small mouse arrow (the PC's cursor) stays in the middle of the menus.
- Online: tested on one Vita on Warehouse (login, lobby, joining and playing a game). Please report problems with
  `nfscvita.log` attached.

Icon and LiveArea artwork by u/Either-Version-9577.

Unofficial, non-commercial fan port, not affiliated with or endorsed by Electronic Arts. Not affiliated with
Warehouse either.

## v0.5.0 — Tune-Up (pre-release)

Memory fixes, smoother movies, a steadier touch screen, and several fixes found by reviewing another fork's
change list. Install the new `NFSCVita.vpk` over the old one with VitaShell; your game files, saves and settings
stay.

**An early release.** My Vita is on its last legs (failing charging port and cable), so I am putting out what is
finished and tested now instead of waiting. Some things still need more work: real races run slower than free
roam, the sound can still double, and the items under Known issues below are still open.

**PlayStation buttons in the menus:** the port cannot ship the button icons, so you fetch them yourself once. Download
`NFSCVita-button-icons.zip` below, double-click `Get button icons.bat` on your PC and copy the
`XtendedInputButtons.tpk` it fetches to `ux0:data/NFSCVITA/GLOBAL/`. Without that file the menus show the PC's
keys. Already did this for v0.4.0? The file stays, nothing to do.

**Required plugins:** [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) (the fourth CPU core) and
[PSVshell](https://github.com/Electry/PSVshell) with the CPU at 500 MHz. The port still leaves the CPU clock to
PSVshell (`cpu_clock=0`).

### Fixed
- **Memory is given back.** Textures and vertex buffers the game had queued for release are now freed at once
  instead of three per frame, and the cars the game keeps loaded "just in case" are unloaded at loading screens
  (24-26 cars before a career race; video memory in use dropped from 67 to 45 MB in our test). Not in the menus
  and not while driving, where the game needs them (car-select preview, traffic).
- **Car select browses at full speed again** with the above: video memory blocks are kept for 2 seconds before
  they go back to the system, so browsing cars no longer frees and re-maps 16 MB blocks every few seconds.
- **Camera switching between first and third person by itself** (reported on Reddit): a palm or finger resting
  on the touch screen's edge could tap the camera zone. The front touch halves now need 60 ms of contact to
  press and 150 ms without contact to let go, and the front panel has a 5 % dead border by default
  (`front_touch_dead_border`).
- **The EA timer** never ticked: GetSystemTime returned local time where the game expects UTC.
- **Boss races:** the picture-in-picture inset showed only its mask; it now shows the boss's face.
- **Car reflections:** a reflection face can no longer stay stale; faces are redrawn by age.
- **Video memory:** finished releases are freed before the GPU memory grows, and render targets are retried with
  fewer scenes when memory runs out instead of the game closing.
- Award points / cash are skipped safely when the racer is not found.
- The movies use less memory (3 decoded frames instead of 6): the 720p attract movie no longer brings the heap
  close to its end.

### Faster
- **High preset: about +1.8 fps in free roam.** The six car reflection faces are no longer drawn while no car
  shader reads them (race cars use a shader without the environment map).
- **Movies:** the colour conversion of each movie frame runs on two spare CPU cores instead of the game thread.
  The 720p attract movie (6.4 s of video) now plays in about 8.7 s instead of about 11.5 s; the other movies
  play 5-8 % faster.
- **Scenery:** the game's scenery tree walk runs as native code (checked against the game's own walk: 300 of 300
  identical). Free roam is often at the 30 fps cap already, so the frame rate barely changes on its own, but the
  game thread has more room.

**v0.4.0 vs v0.5.0, frame rate per detail preset** (the same 150 s free-roam drive for both versions, back to back
on one Vita, 500 MHz, 30 fps lock, 640x480; average of the 10-second windows while driving, worst window in
brackets):

| Preset | v0.4.0 | v0.5.0 |
|---|---|---|
| Low | 29.4 fps (27.1) | 29.3 fps (26.7) |
| Medium | 28.4 fps (25.7) | 29.1 fps (27.0) |
| High | 26.4 fps (21.0) | 28.2 fps (25.1) |

Low already sits at the 30 fps lock, so it cannot gain. One run each: differences of a few tenths are noise.
Real races with AI cars run slower than free roam (about 19-20 fps on Low in a Quick Race);
speeding up races is next.

### Changed
- The online dialogs say "Online play: coming soon." instead of "Cannot connect to EA Nation".

### Thanks: valentinorzusa's fork
[valentinorzusa's fork](https://github.com/valentinorzusa/NFSCVita) (based on our v0.1.8) lists many changes. We
checked each one against the game's code and our port, and wrote our own fixes; no code was copied.

Helped us (their finding, our own fix):
- the EA timer (UTC), the boss picture-in-picture inset, car reflection faces by age, safe award points / cash,
  render target retries, video memory freed before it grows;
- skipping the car reflection faces nobody reads (+1.8 fps on High in free roam);
- releasing queued textures / vertex buffers at once and trimming the car cache (our rule: only at loading
  screens; trimming in the menus left the car-select preview loading forever, and while driving the game reloads
  its traffic cars at once);
- the scenery tree walk as native code (ours follows the game's code exactly and leaves out their extra culling);
- the "coming soon" text for the online dialogs.

Not useful for our port:
- dimmer characters and world brightness changes (correction: these notes said ours already matched the PC; a later side-by-side test showed the Vita was darker than the PC, which is being fixed in the renderer);
- a file-handle cache (files are never reopened in our port);
- NEON swizzle / audio mixing, RPM sync, digital gas (well under 1 % of a frame, or not needed);
- linker symbol ordering (tested: 27.4 vs 27.3 fps, no gain);
- car_reflect_dist (our car shader has no reflection to cull) and world_detail (the game's Video menu sets it);
- an offline online server: we want real online servers later instead.

Already in our port before we knew of the fork:
- movies with native VP6 decoding and the Vita's hardware decoder (v0.4.0);
- console button prompts (v0.4.0);
- the mesh flush running off the game thread (v0.2.0);
- effect constant caching (skipping unchanged shader constants, v0.2.0).

Not tried yet: their track-pool overflow (we have not seen a track section dropped yet), faster loading, the
missing-LOD switch, a native SetTransforms, and their audio changes.

### Tips
- Choppy frame rate? Keep `frame_rate=30` (the default). `60` turns the 30 fps lock off and the frame rate then
  swings between about 15 and 60.
- Buildings or signs appearing late? `scenery_scale=1` draws small scenery as far as the PC does (default 0.5,
  about 1.3 fps faster).

### Known issues
- The sound can double (repeat a short piece) in busy races, as in v0.4.0.
- High preset with `racing_resolution=manual` at 1024x768 runs out of memory (the default 640x480 is fine).
- Depth of field is not drawn.
- A small mouse arrow (the PC's cursor) stays in the middle of the menus.
- The career is tested up to just after the first boss; please report anything that stops you later on, with
  `nfscvita.log` and `nfscvita.prev.log` attached.

Icon and LiveArea artwork by u/Either-Version-9577.

Unofficial, non-commercial fan port, not affiliated with or endorsed by Electronic Arts.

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
- ~~Night scenes are as dark as on PC~~ Correction: night scenes are darker than on PC (a later side-by-side test showed this); raise Brightness in the game's Video options if you need to.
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
