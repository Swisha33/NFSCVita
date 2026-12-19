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
  `bot_no_catchup`, `bot_nitrous`, `bot_warp_gps`, `bot_safehouse_s=N` (career free roam; docs/STATUS.md "Test bot").

## Start of every path

| Screen | Steps | What it is |
|---|---|---|
| `DEMO_SPLASH` | `cross` | "Press any button" title |
| `MC_List` | `cross` = first profile, `down cross` = second | Profile (save) list. The user's Vita has Aname, Aabi, ATurbo. |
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
11 Drift (run driftwin2). Other numbers are not checked yet; in R1 order Sprint, Circuit, Checkpoint and Speedtrap
come before Drift, Canyon, Pursuit Tag and Pursuit Knockout after it (R1/L1 skip empty types).

Drift race with the test-only win (bot_drift_win, see below):

```
fe_bot=DEMO_SPLASH=cross,MC_List=down cross,FeDialog=cross,FeMainMenu.fng=right right right cross,FeWorldMapQuickList=shot cross,FeQuickRaceOptions=shot cross,FeCarSelect=cross,FeQuickRaceWingman=cross,FePostRaceResults=shot shot cross
ai_drive=on
bot_qr_filter=11
bot_drift_win=9999999
```

(work/nfscvita_driftwin3.cfg; a drift race takes ~4 min with ai_drive.)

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

### Career: resume and race the highlighted event

```
fe_bot=DEMO_SPLASH=cross,MC_List=cross,FeDialog=cross,FeMainMenu_Sub=cross,FeMainMenu=cross,WorldMapMain=cross,FePostRaceResults=cross,Acquisitions=cross,DefenceRace=circle,FeBonusCards=right cross,FeSmsMessage=cross
```

Screens: FeMainMenu -> FeMainMenu_Sub -> Loading -> WorldMapMain (`cross` = jump to the highlighted event; "Do you
want to challenge ...?" is a FeDialog) -> race -> FePostRaceResults -> Acquisitions / FeBonusCards / FeSmsMessage.
`DefenceRace=circle` declines territory defence races.

### Career loop (long soak: races, free roam, crew screens)

work/nfscvita_dmrsoak.cfg (from asoak5): `MC_List=down cross`, `WorldMapMain=start` +
`FeWorldMapQuickList=shot rightv shot cross` (event list), `FeDialog/FeCrewManagement=shot down cross` (crew hire
"No"), `FeCrewManagement`, `FeGarageMain=shot`, `FePostStages=shot cross shot`, `@roam=wait`, with `bot_warp_gps=on`,
`bot_safehouse_s=40`, `bot_no_catchup=on`, `bot_nitrous=on`. 600 s = about 2 races and 2 free roams. ai_drive scores 0
in drift events (the game has no drifting AI; opponent scores are precalculated): `bot_drift_win=9999999` raises the
player's drift score to that value when the race finalizes it (test only).

### Free roam

- Fastest: `boot_race=on` skips the front end into free roam (the "free-roam run" of the build test).
- From the career: `...,FeMainMenu_Sub=cross,FeMainMenu=cross,WorldMapMain=circle,@roam=wait` (`circle` leaves the
  map into free roam).
- Race restart (quick race): `start`, then `FePauseMain=cross down cross`, then `FeDialog/FePauseMain=down cross` (OK; Cancel is the default) (user 12-13; listed before `@6`, which also matches the pause menu). work/restart_loop.sh.
- Pause menu in free roam: `start` opens FePauseMain (carousel); `left cross` returns to free roam.
- In-race options (quick race, 2026-12-19 runs regopt1-4): the pause carousel starts on RESTART and does not move
  left (`left cross` = Restart, then `FeDialog=cross` picks Cancel: a loop). Order to the right: EXIT, PHOTO (opens
  FePhotoMode, leave with `circle`), then OPTIONS: `FePauseMain=right right right cross` -> FePauseOptionsMain;
  `cross` there = Audio (FeOptionsScreen, `circle` = Done).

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
