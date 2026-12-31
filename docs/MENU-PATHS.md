# Menu paths for the test bot

Ready-made `fe_bot` lines for unattended Vita tests (`.claude/scripts/vita_test.sh NAME CFG SECONDS [BUILD]`), so a
test can reach any part of the game without mapping the menus again with screenshots. Each path below was driven on
the Vita; the screen names are the front-end packages (`fe_log=on` logs them as `fe: screens (game flow N): ...`,
the one in control marked with `*`).

## fe_bot syntax (short)

`fe_bot=SCREEN=STEPS,SCREEN=STEPS,...`

- SCREEN: a substring of the package in control (`FeMainMenu` matches `FeMainMenu.fng`, but also `FeMainMenu_Sub`:
  list the longer name first), `A/B` (A in control, B among the loaded packages), or `@N` / `@roam` (game flow N;
  `@roam` = free roam, nothing in control, no race parameters).
- STEPS: buttons tapped 0.6 s apart (`cross circle square triangle up down left right start select l r`),
  `sleft sright sup sdown` = left stick pushed fully, `shot` = screenshot, `wait` = nothing. A button name with a
  trailing `v` (`rightv`) is pressed once per visit of that screen so far (1 the first time, 2 the second...): the
  career's event list walks one event further each time. Repeated after 2.5 s while the screen stays in control.
- A screen listed twice uses the next rule on each new visit (the last one repeats).
- Helpers: `fe_bot_shot_s=N` (timed screenshot every N s), `fe_bot_step_ms`, `fe_bot_wait_ms`, `fe_log=on`.
- Driving: `ai_drive=on` (the AI drives the player's car), `bot_power` / `bot_opponent_power` (engine power factors),
  `bot_no_catchup`, `bot_nitrous`, `bot_boost`, `bot_crew`, `bot_shortcuts`, `bot_drift_win` (the last four default on with
  `ai_drive`), `bot_warp_gps`, `bot_safehouse_s=N` (career free roam; docs/STATUS.md "Test bot").

## Start of every path

| Screen | Steps | What it is |
|---|---|---|
| `DEMO_SPLASH` | `cross` | "Press any button" title |
| `MC_List` | `cross` = first profile, `down cross` = second | Profile (save) list. On the user's Vita the list shows name, Turbo, abi (not the folder order Aname, Aabi, ATurbo), so `down cross` loads **ATurbo** and autosaves go there (found 2026-12-20: three soak runs had advanced it; it was put back from the backup). |
| `FeDialog` | `cross` | Profile loaded / autosave notice; also the confirm dialogs later on |

Back up the saves before any path that loads a career or can autosave (ux0:data/NFSCVITA/save/nfs carbon/*/*,
put back byte for byte afterwards).

## Main menu (`FeMainMenu`)

A carousel; CAREER is highlighted when it opens. Order to the right:

| Steps | Item | Next screen |
|---|---|---|
| `cross` | CAREER | `FeMainMenu_Sub` (resume/new career) |
| `right cross` | MY CARS | `FeMyCarsManager` |
| `right right cross` | CHALLENGE SERIES | `FeChallengeSeries` |
| `right right right cross` | QUICK RACE | `FeWorldMapQuickList` |
| `right right right right cross` | ONLINE | `FeOnlineGameType` |

## Paths

### Quick Race with AI opponents (the AI-race benchmark)

```
fe_bot=DEMO_SPLASH=cross,MC_List=cross,FeDialog=cross,FeMainMenu.fng=right right right cross,FeWorldMapQuickList=cross,FeQuickRaceOptions=cross,FeCarSelect=cross,FeQuickRaceWingman=cross,FePostRaceResults=cross
ai_drive=on
```

The event list (FeWorldMapQuickList) holds 87 races; `right` / `left` walk through them, L1/R1 filter by type
("All Available Races"), R2 = random race. With profile 2 (`MC_List=down cross`) the list opened at entry 12/87
(it may open elsewhere after other races: check with `shot`). Entries from there (probe qrlist, 2026-12-12):

| Steps from 12 | Entry | Type |
|---|---|---|
| (none) | 12/87 | Speedtrap, Foundry Road 4.4 km |
| `right` | 13 | Sprint |
| `right right` | 14 | Circuit |
| `right right right` | 15 | Drift (this time; see below) |
| `right` x4 | 16 | Circuit |
| `right` x5 | 17 | Checkpoint |
| `right` x6 | 18 | Sprint |
| `right` x7 | 19 | Speedtrap |
| `right` x8 | 20 | Sprint |
| `right` x10 / x11 | 22 / 23 | Checkpoint |

The list's position and its type filter are not fixed between runs (probe qrfilter, 2026-12-12: the list opened
on the "Pursuit Knockout" filter), so index paths and R1 counts are unreliable. Pick the type with
`bot_qr_filter=N` (test only) instead: the bot sets the filter before the list opens. N = -1 All Available Races,
11 Drift (run driftwin2). The other numbers follow the game's race type table 0x00a61180: 0 circuit, 1 p2p (sprint),
2 drag, 3 knockout, 4 tollbooth, 5 speedtrap, 6 checkpoint, 7 cashgrab, 8 challenge, 12 canyon drift, 13 canyon,
14 pursuit tag, 15 pursuit knockout. In R1 order Sprint, Circuit, Checkpoint and Speedtrap
come before Drift, Canyon, Pursuit Tag and Pursuit Knockout after it (R1/L1 skip empty types).

`bot_qr_event=N` (test only, 2026-12-27): the list's entry, which the game keeps beside the filter (0x00a5ec78,
-1 = none; log: "bot_qr_filter: list opened with filter 0, entry 3"). It does NOT make two runs the same race: with
`bot_qr_filter=0` and `bot_qr_event=3` four runs in a row (tra1-trd0) still came up with two different start grids
(cars 3-9 m or 3-26 m from the bot in the first "race_order: 0 s" line), as the runs without it did. Open: what else
picks the race. Until then compare runs of the same grid only (the 0 s line tells them apart).

A long run with a different race each time (2026-12-30): `FeWorldMapQuickList=rightv cross` presses `right` once more
on each visit. `down` does nothing in this list: the runs ln1 / ln2 with `down cross` raced one route 9 times. Checked in run ln3 (filter 0: 4 races, 4 routes, finishes in different places). The logged "list cursor" stays at -1 all the same.

Drift race with the test-only win (bot_drift_win, see below):

```
fe_bot=DEMO_SPLASH=cross,MC_List=down cross,FeDialog=cross,FeMainMenu.fng=right right right cross,FeWorldMapQuickList=shot cross,FeQuickRaceOptions=shot cross,FeCarSelect=cross,FeQuickRaceWingman=cross,FePostRaceResults=shot shot cross
ai_drive=on
bot_qr_filter=11
bot_drift_win=9999999
```

(work/nfscvita_driftwin3.cfg; a drift race takes ~4 min with ai_drive.)

Slower main menu (2026-12-23): with `core_probe=on` the plain `right right right cross` lost a press and ended in
FeChallengeSeries. `FeMainMenu.fng=wait wait right wait right wait right wait wait cross` is the safe form.
Car choice in FeCarSelect (profile 2): left / right = cars of the list (Camaro, muscle 3, exotic 3, exotic 3, muscle 3,
muscle 3, exotic 3), up / down = the list. `FeCarSelect=wait wait wait right wait wait wait right wait wait wait wait wait shot cross`
= the first tier 3 exotic (work/nfscvita_top6.cfg). A step list that ends without leaving the screen starts again.

Screens: FeMainMenu -> FeWorldMapQuickList (event list, `cross` = highlighted event) -> FeQuickRaceOptions -> FeCarSelect
-> FeQuickRaceWingman -> Loading_Tips -> race (HUD_SingleRace) -> FePostRaceResults. `FeCarSelect=right right up ...`
picks another car (work/nfscvita_mem_*.cfg). Benchmark cfg: work/nfscvita_relock_on.cfg (240 s).

### Challenge Series event

```
fe_bot=DEMO_SPLASH=cross,MC_List=cross,FeDialog/FeChallengeSeries=down cross,FeDialog/FeChallengeSeries=cross,FeDialog=cross,FeMainMenu=right right cross,FeChallengeSeries=down cross,FePostRaceResults=cross
ai_drive=on
```

Co-op events (row 2, Canyon Race) first ask "Select Co-op Challenge Mode": **Online** (highlighted) / Single
Player. A plain `FeDialog=cross` picks Online, connects to the server and drops back to the grid, where the
rule's `down cross` then starts the next row (the city pursuit; run gab_base, 2026-12-12). Hence the two
`FeDialog/FeChallengeSeries` rules: `down cross` (Single Player) on the first visit, `cross` after that.
The grid opens on row 1, bronze (probe chgrid).

Screens: FeChallengeSeries (grid: rows = events, columns = bronze/silver/gold; `down` moves one row) -> FeDialog
(confirm, handled by `FeDialog=cross`) -> Loading_Tips -> race (HUD_SingleRace) -> FePostRaceResults -> Loading ->
back to FeChallengeSeries. Rows (bronze column; silver/gold unlock with the bronze win):

| Steps on FeChallengeSeries | Event |
|---|---|
| `cross` | Canyon Duel, Journeyman's Bane 7.3 km, Lexus IS300, solo vs one easy opponent |
| `down cross` | Canyon Race, Gold Valley 5.5 km, Mazda RX-8, co-op (with a wingman) vs easy opponents |
| `down down cross` | Challenge (pursuit), Pursuit Pinball, Shelby GT500, solo |
| `down down down cross` | Race Wars, Highway 142 33.4 km, Nissan 240 SX, solo |

More `down` presses did not move past row 4 (probe chrows, 2026-12-12, profile 2).

With the first profile the grid has 15 rows (2026-12-22): 1 Canyon Duel, 2 Canyon Race, 3 Checkpoint, 4 Canyon
Checkpoint, 5 Canyon Drift, 6 Pursuit Evasion (a real pursuit, used by pur6), 7 Trade Paint (disable 5 police cars),
8 Circuit, 9 Sprint, 10 Drift, 11 Speedtrap, 12 Race Wars, 13 Checkpoint (Highway 142), 14 Challenge (Pursuit Pinball),
15 Race Wars (Highway 142).

### Career: resume and race the highlighted event

```
fe_bot=DEMO_SPLASH=cross,MC_List=cross,FeDialog=cross,FeMainMenu_Sub=cross,FeMainMenu=cross,WorldMapMain=cross,FePostRaceResults=cross,Acquisitions=cross,DefenceRace=circle,FeBonusCards=right cross,FeSmsMessage=cross
```

Screens: FeMainMenu -> FeMainMenu_Sub -> Loading -> WorldMapMain (`cross` = jump to the highlighted event; "Do you
want to challenge ...?" is a FeDialog) -> race -> FePostRaceResults -> Acquisitions / FeBonusCards / FeSmsMessage.
`DefenceRace=circle` declines territory defence races.

### Career: start a NEW career (from the very first race)

Mapped 2026-12-25 with probes newc1-newc9 (work/nfscvita_newcN.cfg, shots in work/shots_newcN). Screens in order:

| Screen (package in control) | Steps | What it is |
|---|---|---|
| `FeMainMenu` | `cross` | CAREER is highlighted |
| `FeMainMenu_Sub` | `right cross` | A horizontal list: RESUME CAREER, START NEW CAREER, LOAD, SAVE. `down` does nothing; a plain `cross` resumes. Each extra `right` moves on (LOAD opens `MC_List`), so press it once |
| `FeDialog` (with `FeMainMenu_Sub` loaded) | `down cross` | "Start a new career?": No is highlighted, Yes is below. `cross` alone answers No and returns to the list |
| `FeDialog` (with `Autosave_Overlay`) | `cross` | Autosave notice, one button OK |
| `Keyboard` | `cross cross cross start` | Name of the new profile: `cross` types the highlighted letter (a), `start` (the Vita's Options) = Done, `square` = Backspace, `circle` = Cancel. The name becomes a new save folder next to the others (remove it after a test) |
| `Loading_Tips`, then game flow 6 with `FEAnyMovie` / `FESubtitler` | none | The opening drive in the canyon (scripted, about 2 min with `skip_movies=on`); `ai_drive=on` drives it |
| `FeCarClassSelect` | `start` | "Choose your class": MUSCLE / EXOTIC / TUNER with `left` / `right` (it opens on EXOTIC, the Alfa Brera). `start` (Options) = Select Car for Career, `cross` = Test Drive, `square` = Class Info, `circle` = Back |
| `FeDialog` (with `FeCarClassSelect`) | `cross` | Confirms the car |
| game flow 6, `HUD_SingleRace` | none (bot setting) | The first race is the crew lesson: "Activate now: press the crew member button", later "Deactivate now", for several crew types. The race does not go on until the button is pressed; with `ai_drive` the game drops the button, so the bot needs `bot_crew_any=on` (presses for the lesson's member and switches an active member off after 5 s). About 7 min |
| `FESubtitler`, `Loading`, `Autosave_Overlay` | none | Scenes after the lesson, then the career's free roam |
| `FeSmsMessage` (game flow 6) | `cross` | Messages at the first free roam (two in a row) |
| game flow 6, no screen (race parameters still set) | none | A scripted drive to a star on the map; `ai_drive` reaches it within a few minutes (the GPS is off there, so `bot_warp_gps` does nothing) |
| `FeCrewManagement`, first with `FeDialog` | `wait wait`, dialog `cross`, then `cross ... circle` | Garage: "Neville has joined your Crew!" (OK), then MY CREW. The member must be selected (`cross` on "Set as Active") before `circle`; backing out without it brings the same scene and screen again on every resume. A press sent while the notice is still opening is lost: wait on the first visit |
| `FeCrewLogo` | `cross` | CREW LOGO: `left` / `right` pick, `cross` = Select, `square` = Set Colors, `circle` = Back |
| `FeDialog` (with `FeCrewLogo`) | `down cross` | Confirms the logo: as with the new-career question the plain `cross` answers No and the screen comes back |
| `FeDialog`, `WorldMapMain`, `FeWorldMapQuickList` | as in the career loop | The game opens the world map itself with notices; `start` = Quick List, `cross` starts the first real race |
| `FePostRaceResults`, scenes, `FeSmsMessage` | `cross` | After race 1: results, scenes, free roam with a message |

#Crew screen after a second member is hired (run relnew2, 2026-12-26): FeCrewManagement then opens on the new
member, where `cross` is "View Bio Video" (opens FEAnyMovie and returns to the same screen): a rule that presses
`cross` there loops. Leave with `circle` on that visit (rule list: first visit `cross` Set as Active + `circle`,
later visits `circle` only).

## Safe house: the career menu (`FeMainMenu_Sub` with `FeGarageMain`)

The same package as the main menu's career list, with other entries, left to right: WORLD MAP, FREE ROAM,
CUSTOMIZATION, CAR SELECT, CREW, ... `left` does not wrap (it stops on WORLD MAP). Loaded from the main menu it
opens on WORLD MAP; after JumpToSafeHouse from free roam it opens on FREE ROAM, so a plain `cross` drives straight
out again (run newcar7 alternated free roam and safe house that way). `left left cross` opens the world map in
both cases, and on the main menu's list (RESUME CAREER leftmost) it resumes.

Rule order matters: `FeDialog/FeMainMenu_Sub=down cross` must stand before the plain `FeDialog=cross`, or the bot
answers No and loops between the list and the question.

```
fe_bot=DEMO_SPLASH=cross,MC_List=down cross,FeDialog/FeMainMenu_Sub=down cross,FeDialog/FeCrewLogo=wait down cross,FeDialog/FeCrewManagement=down cross,FeDialog=cross,FeMainMenu_Sub=right cross,FeMainMenu_Sub=wait wait wait wait,FeMainMenu_Sub=left left cross,Keyboard=cross cross cross start,FeCarClassSelect=start,FeCrewLogo=cross,FeMainMenu=cross,WorldMapMain=wait wait wait start wait wait,FeWorldMapQuickList=rightv cross,FePostRaceResults=cross,FeSmsMessage=cross,FeCrewManagement=wait wait,FeCrewManagement=cross wait wait circle,@roam=wait,.fng=wait wait shot cross
ai_drive=on
bot_crew_any=on
skip_movies=on
```

After the third race the crew screen offers a second member: "Are you sure you want to hire SAL?" with No
highlighted; `cross` answers No and the question returns at once (run newcar9 looped there), so the crew dialog rule
is `down cross` (on the one-button notices `down` does nothing).

The last rule, `.fng=wait wait shot cross`, matches every package: a screen without a rule gets a screenshot and a
confirm press instead of standing there (the rules before it win). The bot's race extras `bot_nitrous` and
`bot_power_gear` must be off: with them the crew lesson's last step never completes (run newcar1). Do not load this
path with the new profile still on the Vita: the profile list is then name, aaa, Turbo, abi and `down cross` loads
aaa. The game autosaves at fixed points only (end of the lesson, after race 1), so a later probe continues from
there: work/nfscvita_newcareer_cont.cfg (`MC_List=down cross` with the profile present, `FeMainMenu_Sub=left left
cross`). Full settings: work/nfscvita_newcareer.cfg. Timing: lesson done at about 13 min, first real race at 17 min.

Saves: run it through work/career_soak.sh with its own SOAK_DIR (the user's three saves are put back and compared
afterwards); the new profile is an extra folder on the Vita.

### Career loop (long soak: races, free roam, crew screens)

work/nfscvita_dmrsoak.cfg (from asoak5): `MC_List=down cross`, `WorldMapMain=start` +
`FeWorldMapQuickList=shot rightv shot cross` (event list), `FeDialog/FeCrewManagement=shot down cross` (crew hire
"No"), `FeCrewManagement`, `FeGarageMain=shot`, `FePostStages=shot cross shot`, `@roam=wait`, with `bot_warp_gps=on`,
`bot_safehouse_s=40`, `bot_no_catchup=on`, `bot_nitrous=on`. 600 s = about 2 races and 2 free roams. ai_drive scores 0
in drift events (the game has no drifting AI; opponent scores are precalculated): `bot_drift_win=9999999` raises the
player's drift score to that value when the race finalizes it (test only). Since 2026-12-20 this is the default
whenever `ai_drive=on` (`bot_drift_win=0` turns it off), so the bot wins drift events without the line.

Also on by default with `ai_drive=on` since 2026-12-20 (each `=off` turns it off):
- `bot_boost`: the AI driver never fires the nitrous, so the bot holds the nitrous button for the player's engine at
  90 % throttle or more (the game still refuses below second gear and with an empty tank; with `bot_nitrous=on` the
  tank never empties). Log: "bot_boost: first step with the nitrous held". Never in drift events (user's decision
  2026-12-20: race types 11 `driftrace` and 12 `canyondrift` of the name table 00a61180, read through GRaceStatus
  [0xa98284] -> +0x6a1c -> GetRaceType 006136a0); log: "bot_boost: event type N: a drift event, the bot does not
  boost".
- `bot_crew`: the AI-driven player throws button actions away, so the bot calls the crew button's own toggle for the
  crew member (blocker, drafter, scout) twice a second, whenever the member is ready and the game allows it. Log:
  "bot_crew: crew member ...: role N" once per race, "bot_crew: activation N".
- `bot_shortcuts` (default 5 with `ai_drive=on`, 0 = off): the scout's ability on the bot's own car. A racer's road
  navigation is type 4 ([nav + 0x78]) and never enters a shortcut (007ed4c0 / 007ed360); the scout's goal
  AIGoalPathfinder sets type 5. The bot switches the player's navigation (interface 0x4036a0 -> vfunc 0x4c) from 4
  to the setting's type twice a second (2 = shortcuts by the race status flags). Log: "bot_shortcuts: ... switched".
  Crew roles in the game (role setup around 00432730): 2 blocker (AIGoalBlocker), 3 scout (AIGoalPathfinder),
  4 drafter (AIGoalWingmanRacer + draft effect 00708e50, settings `cardraft` at member + 0x2d8). Drafter, mapped
  2026-12-20: the chassis step (00703d08..) takes the car's draft state (vehicle vfunc 0xf4: level at +0x10) and
  the car it drafts (interface 0x406530 vfunc 0x10); only when that car's crew helper (interface 0x406240, vfunc
  0xc) has role 4 it adds a forward force of speed^3 x draft level x constants. So the drafter's gift to the
  player is extra forward force while right behind the drafter: without a crew drafter in front there is nothing
  to switch on, and `bot_power` is the same kind of help. Blocker: only the crew car's own driving (AIGoalBlocker,
  it goes for an opponent; speech BLOCKER_ACTIVATE / BLOCKER_HIT_BOSS); nothing is applied to the player's car, the
  nearest bot settings are `bot_opponent_power` and `bot_no_catchup`.
- `bot_power_gear` (default 0): added to the bot's engine power factor for each gear above first, so
  `bot_power=1 bot_power_gear=0.5` gives x1 in first, x1.5 in second, x2 in third and so on (gear at [engine + 0x7c],
  2 = first). The crew car follows the same rule. Log: "bot_power_gear: gear value N, engine power xF".
- `bot_power_gear_mul` (default 1): the bot's engine power factor is multiplied by it for each gear above first,
  so `bot_power=1 bot_power_gear_mul=1.5` gives x1, x1.5, x2.25, x3.38, x5.06 and x7.59 in sixth. Both gear
  settings can be combined (the addition first).
- `bot_max_upgrades` (default on with `ai_drive=on`): every performance part of the bot's car at its highest level.
  The car record keeps the upgrade package at +0xf8 (seven pairs {level, second word}: tires, brakes, chassis,
  transmission, engine, induction, nos; table 00a63270); the vehicle setup 006daa80 (parameters: record at +0x2c)
  is hooked and raises each level to the car's own maximum (006c8320) before the game applies it (007b2fd0 ->
  006cd770). The loaded career keeps the levels at its next save. Log: "bot_max_upgrades: record ..., levels ...".
- Crew hiring: `FeDialog/FeCrewManagement=shot cross` answers the crew page's question with the first button
  (work/nfscvita_csoak4.cfg); `shot down cross` was "No".

### Career event list (FeWorldMapQuickList) and world map

- `r` / `l` filter the list by race type (All Available Races 43 -> Sprint 14, Circuit 9, Checkpoint 6 ... on
  profile 2 at 42 %), `triangle` switches the area ("All Areas"). There is no "not yet won" filter.
- A race already won is still listed and pays 500 on a repeat; an unfinished one shows its real prize (5,000 at
  the start of a career). On profile 2 (42 %, run csoak2 2026-12-20) all 43 list entries paid 500: the bot won
  every race and the career stayed at 42 %. The career goes on with the map's stars (boss and territory events).
- WorldMapMain: `cross` = the highlighted event (how the Kenji boss race was reached), `square` = legend,
  `triangle` = territory control, `start` = quick list, `l` / `r` = zoom.
- The map cursor (user's finds, 2026-12-22): the first map after loading a career opens with it in the middle, on no
  event, so `cross` does nothing and the bot stands there (fsoak 1730 s); after a race it is still on that race, also
  when it was won, so `cross` repeats the same race (gsoak: one circuit race 4 times). Career runs therefore use the
  list, one race further each time: `WorldMapMain=wait wait wait start wait wait,FeWorldMapQuickList=shot rightv shot
  cross` (work/nfscvita_career2.cfg).
- Steering the map cursor (2026-12-28, runs mc1 / mc2 / mv6): `sleft` / `sright` / `sup` / `sdown` move it about 60 pixels a
  step and it snaps to a nearby event, but the way depends on the frame times: the same steps reached the boss Wolf's race
  in mc2 and a normal sprint in mv6. Not usable to pick a certain event. For story movies start a new career instead
  (work/newcareer_movie.sh: seq01 after 1 min, seq02 after 2.5 min).
- PC (same menus, for mapping them live): Enter accept, Esc back, Space quick list, 1 territory control, 2 legend (a held 2 minimized the window once).
  Synthetic key presses must be held ~0.25 s, a plain tap does not register on the title screen.

### Free roam

- Fastest: `boot_race=on` skips the front end into free roam (the "free-roam run" of the build test).
- From the career: `...,FeMainMenu_Sub=cross,FeMainMenu=cross,WorldMapMain=circle,@roam=wait` (`circle` leaves the
  map into free roam).
- Race restart (quick race): `start`, then `FePauseMain=cross down cross`, then `FeDialog/FePauseMain=down cross` (OK; Cancel is the default) (user 12-13; listed before `@6`, which also matches the pause menu). work/restart_loop.sh.
- Race exit and the same race loaded afresh (quick race, 2026-12-27, run bg2; plays the start cinematic each time, a restart
  does not): `FePauseMain=wait wait right wait cross`, `FeDialog/FePauseMain=down cross`; the game returns to the main menu and
  the Quick Race steps run again (work/nfscvita_bg2.cfg, about 70 s a round).
- Pause menu in free roam: `start` opens FePauseMain (carousel); `left cross` returns to free roam.
- In-race options (quick race, 2026-12-19 runs regopt1-4): the pause carousel starts on RESTART and does not move
  left (`left cross` = Restart, then `FeDialog=cross` picks Cancel: a loop). Order to the right: EXIT, PHOTO (opens
  FePhotoMode, leave with `circle`), then OPTIONS: `FePauseMain=right right right cross` -> FePauseOptionsMain;
  `cross` there = Audio (FeOptionsScreen, `circle` = Done).
  Video is the next entry: `FePauseOptionsMain=right cross` (FeOptionsScreen again; `circle` = Done resets the
  device even without a change, about 1.2 s). Audio then Video in one run (work/nfscvita_vidopt1.cfg, 2026-12-26):
  `FePauseOptionsMain=wait shot cross,FePauseOptionsMain=wait right wait shot cross,FePauseOptionsMain=circle,FeOptionsScreen=shot wait wait circle`.

### My Cars

```
fe_bot=DEMO_SPLASH=cross,MC_List=cross,FeDialog=cross,FeMainMenu.fng=right cross,FeMyCarsManager=cross,FeCarSelect=right right right right
```

Screens: FeMyCarsManager -> FeCarSelect (browses cars: loads and unloads car models, used for memory tests).

### Online

```
fe_bot=DEMO_SPLASH=cross,MC_List=cross,FeDialog=cross,FeMainMenu.fng=right right right right cross,FeOnlineGameType.fng=cross
```

Screens: FeMainMenu -> FeOnlineGameType (Quick Match / Custom Match) -> login and lobby (needs the Warehouse server,
docs/STATUS.md "Online").

### Free roam: the message at every start

Every free-roam start (a `boot_race=on` run, the drive after a race, leaving the safehouse) opens `FeSmsMessage.fng`
(a text message such as the discount offer). It holds control until a button closes it: the bot does not drive, and
bot tools that wait for free roam (`bot_sweep`, `bot_warp_gps`, `bot_safehouse_s`) wait with it. Every free-roam
cfg needs `fe_log=on` and `fe_bot=FeSmsMessage=cross,FeDialog=cross,@roam=wait` (or `auto_input=30-90:cross:tap`).
Lost a run to it on 2026-12-23 (sweepc).
