# GTA IV Story Co-op: development notes

How the mod works inside, step by step, plus the test tools. For players, see the [README](../README.md).

Story mode co-op for GTA IV with N players, all playing Niko.

## Design
- **The host decides:** story mission scripts run only on the host. Clients turn them off and show copies of the host's mission characters, cars and objects.
- **Smooth sync:** your own player responds instantly; other players are shown about 100 ms in the past and blended between updates; the driver controls car physics; whoever is closest controls ragdolls and loose objects, and control passes between players.
- **Objective areas:** the host hooks the game's "is the player in this area?" checks so they pass only when all players are inside. Radius multiplier is a setting.
- **Cutscenes:** the host broadcasts the cutscene start; skipping is a vote and needs all players.
- **Phone:** Multiplayer → Host Co-op shows a room code; others dial the code to join. A small lobby/relay server turns the code into the host's address.

## Milestones
0. Install, back up the clean game, downgrade if needed, mod loader + a test plugin that loads
1. 2 players roaming freely (on foot and in cars), moving smoothly
2. Traffic, pedestrians, police and wanted level in sync
3. Host runs a mission, the other player joins in
4. Objective areas that wait for all players (bigger radius)
5. Cutscenes in sync + vote-to-skip
6. N players, phone host/join, joining mid-game, saving

## Step 1: free-roam sync (how it works)
- `plugin/source/protocol.h`: packets (HELLO / WELCOME / STATE / BYE). The state is position, velocity, heading, a jump counter, and car model, rotation, velocity and colours when driving. Each player sends 30 per second.
- `plugin/source/net.cpp`: UDP. The host relays every client's state to the others and sends its own state as id 0. Players time out after 5 s. **Echo** mode is a fake network (delay, jitter, loss) for solo testing.
- `plugin/source/interp.h`: other players are shown `interp_delay_ms` in the past, with a curve fitted through both position and velocity between updates. If updates stop, they keep moving along the last velocity for up to 250 ms. Clock differences are handled automatically.
- `plugin/source/dllmain.cpp`:
  - **On foot:** the remote Niko is told to walk, run or sprint toward a point just ahead on the smoothed path, so the animations play. The animation speed is scaled ±25–40% to catch up or slow down, and the ped only snaps if more than 5 m off.
  - **Driving:** the remote car is placed on the smoothed path every frame, with its rotation and wheel speed set to match. Doors are locked and the car can't be damaged until step 2.
  - Remote players get a blip on the map.
- `GTAIVCoop.ini` in the game folder (created on first run): `mode=off|echo|host|client`, `host`, `port` (UDP 27960), `name`, `interp_delay_ms`, `echo_*`.
- In game: **F9** toggles the debug overlay, **F10** reloads the ini and restarts networking.
- 2026-12-02: echo test (120 ms lag, ±40 ms jitter, 5% loss) looks smooth on foot and driving (user confirmed).
- **Remote model:** `PLAYER` (Niko) as a normal NPC crashes the game (null read at 0x010810A7 in the frame after spawn), so the default is `M_Y_MULTIPLAYER`. Real Niko players need real player characters (CPlayerPed / CPlayerInfo, like the original multiplayer); see `CPedFactoryNY` in iv-sdk.
- Not yet tested: real host/client between two PCs (GTA IV can't run twice on one PC).
- Known gaps (step 2): passengers, shared vehicles, damage and health, weapons and aiming, NPC and traffic sync, name tags.

## Testing on one PC
`tools\run-two.ps1 [-Build]` starts two game copies: copy 1 with `GTAIVCoop.ini` (host), copy 2 with `GTAIVCoop_2.ini` (client). The setting that allows a second copy is the environment variable `GTAIVCOOP_INSTANCE=2`: `instance.cpp` then renames the game's single-instance mutex `GTANY-088FA840-…` (and its other named mutexes) for that copy. Logs: `GTAIVCoop.log` and `GTAIVCoop_2.log`; the previous run's log is kept as `GTAIVCoop.prev.log` (`_2.prev.log`). `log=0` in the ini (the launcher's "Write a log file" box) writes no log and no mutex log, but keeps the last 80 log lines in memory: an exception or a 3 s freeze writes them to `GTAIVCoop_crash.log` (once per run, later lines follow), so a crash with the log off still leaves a report (test: `raise` command); logging is about one line a second, so it's for players who want no files, not a speed setting.

Performance: every 10 s a `perf:` line (fps, frame-time percentiles, our own code per frame, `hooks` = time inside our native hooks per frame including the native they pass on to, CPU, pool use, copies) and a `spike:` line for each frame over 100 ms. Measured on 2026-12-04 at a busy Broker street, one copy at a time: host mode 58–79 fps, mod off 30–62 fps, our code ~0.15 ms + hooks ~0.01 ms per frame. The fps follows the number of cars around, not the mod. Two copies on one PC share the CPU/GPU, so judge host fps from a real session.

## Step 2 (world sync + combat), 2026-12-02, user confirmed it works
- **2a, world sync** (`world.inl`): when another player with a lower id is within 100 m, this game stops spawning traffic and pedestrians (density 0), deletes its own once, and shows copies of the other game's instead. Past 140 m it spawns its own again. Each game sends the cars and pedestrians it spawned that are within 160 m of another player, 10 times a second, batched (`PKT_WORLD`), and announces ones that are gone (`PKT_WORLD_REMOVE`). Mission-spawned entities (created-by 2) are left out until step 3.
- **Car physics:** copied cars and other players' cars get their physics velocity and rotation velocity set every frame (smoothed velocity plus a pull toward the right spot), and copy steering, gas, brake and handbrake. They only teleport when more than 4 m or 60° off. Wheels roll and suspension works.
- **Combat** (`combat.inl`): all copies are in relationship group 25, and the local player, our own NPCs and the copies themselves can't be damaged by that group. When a copy loses health because of our player or our NPC, a `PKT_HIT` goes to the owner, who applies it with `DAMAGE_CHAR`. About half of the NPCs fight back and the rest flee. Players send their weapon, aim point, a shot counter and their melee target; NPCs send which player they're fighting.
- Still to do: stealing or entering copied cars (hand control of the car to that player), passengers, car damage, then 2c (police and a shared wanted level).

## Layout
- `plugin/`  C++ plugin loaded into the game (the client and host code)
- `server/`  lobby/relay server
- `backup/`  notes on where the clean game backup is

## Status log
- 2026-12-02: project started; GTA IV (Steam app 12210) installing (21 GB).
  Downloaded tools/downgrader-v2.2 (ClonkAndre IVDowngrader v2.2, sha256 98d2f0f1…abafb) and vendor/iv-sdk (zolika1351, dddbd3f).
  Test plugin builds: `plugin\build.ps1` → plugin\bin\GTAIVCoop.asi (VS2022 BuildTools v143, Win32; compat\d3dx9.h stub replaces the DirectX SDK).
  Clean 1.2.0.59 backup kept on another drive (5,702 files, 22.3 GB).
  Downgrade: ClonkAndre v2.2 did the radio downgrade + ZolikaPatch, but its 1080.zip Dropbox link is dead (issue #28), so the exe stayed 1.2.0.59.
  Gillian's GTAIVDowngradeUtilityWPF v3.2.1 (needs .NET 6 desktop runtime) did the exe → 1.0.8.0 (files from GitHub gillian-guide/GTAIVFullDowngradeAssets).
  Game folder: steamapps\common\Grand Theft Auto IV\GTAIV, ASI loader = xlive.dll (UAL 10.1), ZolikaPatch 7.6.5, commandline.txt has -windowed.
  **Step 0 done:** `build.ps1 -Deploy <game dir>` → GTAIVCoop.asi loads in game and logs Niko's position every second (GTAIVCoop.log in the game dir).

## Step 2b: shared cars (code in plugin/source/vehicles.inl)
- **Taking a copied car:** getting into a car someone else's game owns asks that owner for it (TAKE_REQ). If no player is inside, the owner says OK, the asker's copy becomes a real car (with its NPC occupants), and everyone re-keys it to the new owner (TAKEN). Nothing respawns. If the owner refuses, the entry is cancelled.
- **Passengers:** press **G** next to another player's car to ride as a passenger. Other games warp your Niko into the same seat.
- **Car damage:** shooting or blowing up a copied car sends a hit to its owner, which applies it (big hits explode the car). Rams are left to physics.
- **Fixes after the first 2b test:**
  - Copied cars no longer do burnouts. The pedals are written again right after the game's own car update (`processAutomobileEvent`), because an idle NPC driver holds the handbrake.
  - A player's car is now the same world car everyone already has, not a separate copy. Entering, jacking and getting out play the real animations (`SF_ENTERING` / `SF_EXITING`). The copy no longer pops onto the roof when getting out.
  - PC free-aim and single punches are now sent (aim button held with a gun; a melee press counter).

## Step 3: shared missions (plugin/source/missions.inl)
- **Only the host's game runs story missions.** While a client is connected, its game keeps the "on a mission" flag set, and also holds script global **10978** at 1. That global is the `main` script's own "a mission is running" flag: the mission flag alone didn't stop `main` from starting a mission (fade, title, cutscene) when the client walked into a marker. The client's own value comes back when it leaves. Safety net: on a client, `main` calling START_NEW_SCRIPT for a mission-named script (Roman2, Jacob1...) is skipped with a hardware breakpoint (too late on its own: `main` has already faded the screen by then). `tools/client-marker-test.sh [global value ...]` restarts both copies and walks the client into Roman's marker.
- **While a mission runs on the host, the host also sends the mission's cars and characters,** which are normally left out of world sync. Everyone sees, fights and drives the same ones.
- **The host's mission map markers are copied to the clients** (PKT_BLIPS, every 0.5 s). A marker that follows a car or character is attached to the client's copy of it; others are placed at the same spot.
- **The host's state carries "on a mission" and "in a cutscene".** Clients see "Host is watching a cutscene" / "Host is on a mission".
- **Trains (game-created "permanent" vehicles) are no longer copied or deleted.** Every game runs its own.
- **A client hides its own game's mission cars and characters while the host is on a mission.** Mission trigger scripts place the contact (e.g. Roman in his car) on every game before the mission starts, so the client would otherwise see two. They are hidden, not deleted (their script still owns them), and come back when the mission ends.
- **Fix: car and character handles are counted separately.** They come from separate pools, so the same number can be both a car and a character. The "not ours" and "taken over" lists now have one set for cars and one for characters; before, a client's own car could be skipped because a copied character had the same number.
- **Self-tested 2026-12-02 (Roman's first mission):** the client sees one mission car and one Roman, the mission marker follows the car, the host drives the mission car, and the client rides along in the back seat. Both games show the same thing.
- Still to do: cutscenes for everyone with a skip vote (step 5), objective gates (step 4), and mission objective text.

## Step 4: objectives wait for everyone (plugin/source/objectives.inl)
- **How it works:** mission scripts decide "the player reached the objective" with the LOCATE_* natives (go to the marker, get near Roman, drive the car to the spot). At startup the host finds those 26 natives in the game's native table (looked up by hash, then the {hash, handler} slot in memory) and points them at a wrapper. The wrapper runs the real check; when it says "yes" for the host's player (or the host's car), it only passes it on if every other player is within `objective_radius` of the objective. Otherwise the script gets "not yet" and keeps waiting. No mission script is changed.
- **Leashes are left alone:** checks over an area bigger than `objective_max_size` are "don't leave X behind" checks. Saying "no" there would fail the mission, so they pass through untouched.
- **Messages:** the host sees "Objective: waiting for Niko2 (522 m)". The missing player sees "the host is waiting for you - get to the yellow marker" and gets a yellow map marker at the objective (PKT_GATE, protocol v7).
- **Settings (GTAIVCoop.ini, [coop]):** `objective_gate=1`, `objective_radius=30` (metres), `objective_max_size=12`.
- **Self-tested 2026-12-02 (Roman's first mission):** the host drove Roman to the destination while the client was 522 m away. The mission held at the marker (LOCATE_CHAR_IN_CAR_3D, size 2.5) with both messages showing. When the client arrived, it went on (Roman gets out, scripted camera).
- **Known:** finding the natives freezes the host for about 2 s once, at game start. Scripted camera scenes (not real cutscenes) don't show up as "cutscene" yet.

## Step 5: cutscenes for everyone + skip vote (plugin/source/cutscenes.inl)
- **Same cutscene on every game:** the host wraps the cutscene natives (same native-table patch as step 4). INIT_CUTSCENE / START_CUTSCENE_NOW tell everyone the cutscene's name (PKT_CUTSCENE, protocol v8), and the clients play it too. When a script loads first (INIT + HAS_CUTSCENE_LOADED), the host holds "loaded" until every client has loaded it (`cutscene_wait_ms`, default 10000), so all start together. Roman's cutscene uses START_CUTSCENE_NOW, so the client starts about 1 s later.
- **Nobody skips alone:** the game's skip (mouse click, Space, Enter) reads DirectInput directly, not the pad values. So during a co-op cutscene the DirectInput keyboard and mouse reads (GetDeviceState / GetDeviceData, wrapped in the device vtables) return "nothing pressed" to the game. The plugin reads click / Space / Enter itself (only while the game window is in front) as a **skip vote**. The screen shows "Click / SPACE to vote skip (1/2)".
- **When everyone has voted,** the host gives its game one press only the game sees (repeated every 0.6 s until it takes; it also works with the window in the background). The cutscene ends the normal way, so the script sees a real skip. Clients skip theirs the same way when the host's ends, then get the screen and controls back.
- **Never call STOP_CUTSCENE / CLEAR_CUTSCENE from the plugin.** With no cutscene they hang the game. On a client they hung it right after stopping, and on the host STOP only froze the picture.
- **Self-tested 2026-12-02 (Roman's first mission):** same cutscene on both games; a real click on one game only votes (1/2); with both votes, both cutscenes end and the mission goes on (host has control, mission car marker up), and the client is back in the game.
- **Not covered yet:** controller (XInput) skip buttons. Scripted camera scenes: see step 5b.

## Step 5b: story scenes, dialogue and items (plugin/source/story.inl, protocol v9)
- **What the client gets from the host's mission script (PKT_STORY):** on-screen mission text and help, text banks (REQUEST_ADDITIONAL_TEXT) and animation sets, character animations (also inside task sequences), weapons/armour/money given to the host's Niko (given to each client's own Niko), the phone HUD item, and scripted-camera scenes.
- **Dialogue:** mission conversations (e.g. Niko and Roman in the car) are built by the `speechcontrol` script, which started before the plugin hooks the native table, so it calls the natives directly. The host catches NEW_SCRIPTED_CONVERSATION / ADD_NEW_CONVERSATION_SPEAKER / ADD_LINE_TO_CONVERSATION / START_SCRIPT_CONVERSATION with CPU hardware breakpoints (debug registers on the game's main thread) and sends each conversation; the client plays the same lines with its own copies of the speakers.
- **Realtime scenes** (like Roman handing Niko the phone): while the host's script has a scripted camera on, the host sends its screen camera (the root cam: position, rotation, field of view) about 30 times a second. The client shows the same shot with widescreen bars, its own Niko hidden and its controls off, and gets everything back when the host's scene ends.
- **Story flags:** script globals listed in `sync_globals=` (host ini, comma-separated) are copied to clients when they change, and again every 5 s. `sync_globals=101` is Niko's phone (0 = only the multiplayer phone, 1 = full phone with phonebook, given after the phone handover).
- **Self-tested 2026-12-02 (Roman's 2nd mission):** text banks and prints arrive, 11 conversation lines play on the client, the phone handover plays with the same camera on both games, and the client's phone becomes the full story phone.
- **Research tools (off by default):** `trace_natives=<script name>` in the ini logs which natives a script calls (`GTAIVCoop_trace.log`); commands `tracecount`, `gsnap` / `gdiff` (diff of script globals), `gget` / `gset`, `camlog`, `hwbp`, `story`. Wrapping all 2839 natives crashes ZolikaPatch, so the tracer only wraps natives whose names match a keyword list. A script thread's name is at thread+0x70.

## Step 6: phone host/join, N players, joining mid-game, saving (plugin/source/phone.inl, server/lobby.js, protocol v10)
- **On the phone** (keyboard, phone out): dial **2667** (C-O-O-P) to host. The screen shows a 6-digit **room code**; friends dial that code to join. Dial **53283** (L-E-A-V-E) to leave or stop hosting. Other numbers are left to the game. The phone's own script started before the plugin's hooks, so the plugin reads the number keys itself (only while its window is in front): digits, Backspace, Enter.
- **Lobby** (`bun server/lobby.js`, UDP 27950): only turns room codes into addresses; game traffic never goes through it. The host registers every 4 s (a token keeps the same code if it re-registers within 10 minutes). A joiner gets the host's public and LAN address and says hello to both; the lobby also tells the host the joiner's address so the host sends a few packets toward it first (UDP hole punching through home routers). Rooms vanish 30 s after the host stops registering. Ini: `lobby=host[:port]`. If it can't be reached, hosting still works by IP (`mode=client`, `host=`).
- **Modes:** the ini's `mode=off` is now the default (solo until you dial). `mode=host` / `mode=client` still work for testing; F10 reloads the ini.
- **N players:** up to 16 (the host relays everything). `tools/run-n.ps1 -Count 3` starts 3 copies on one PC (copy k uses `GTAIVCoop_k.ini`).
- **Joining mid-game:** a joiner appears next to the host (`join_teleport=1`), gets the story flags right away, and its mission markers are switched off (step 3). When it leaves, its own story flags come back.
- **Saving:** only the host's story moves on, and the host saves as normal. Clients can't save while connected (the "on a mission" state blocks the save), so their own save never gets the host's progress mixed in. While a game is paused (pause or save menu), a helper thread keeps sending "still here" pings so nobody times out.
- **Testing:** `tools/phone-test.sh` starts the lobby and 3 solo copies: copy 1 dials 2667, copy 2 types the code on its phone, copy 3 uses the `dial <number>` test command; then copy 1 pauses for 15 s and copy 3 dials 53283. `click.ps1 <host|client|N> -Key <digits|up|enter|esc|...>` checks the window really came to the front.

## Co-op menu on the phone (plugin/source/phonemenu.inl)
- **What the player sees:** the phone's **Multiplayer** entry reads **Co-op**. It opens a menu in the phone's own style: *Host a game* / *Join a game* (type the 6-digit room code, then *Call*) when solo; *Room code*, *Players*, *Stop hosting* when hosting; *Players*, *Leave the game* when joined. Back returns to the phone's menu list. `phone_menu=0` in the ini keeps the game's own Multiplayer entry.
- **How:** the phone's menu scripts (`SPcellphoneMain`, `SPcellphoneNetwork`) load when the phone comes out, after the native table patch, so their calls go through our hooks. Every game now installs a small set of hooks a few seconds after start (WAIT, START_NEW_SCRIPT, IS_BUTTON_PRESSED, IS_CONTROL_PRESSED, the keyboard nav natives); the host adds its own when hosting (a second pass searches the table region found the first time, so it takes 0 ms).
  - The label: a detour of the game's text lookup (`CText::Get`, 1.0.8 offset 0x4A4000) returns "Co-op" for `CP_OPT_NETWORK`, so the row keeps the game's own colours and layout.
  - Picking it: `SPcellphoneMain` starts `SPcellphoneNetwork`. The phone manager (`spcellphone`) closes the phone when its current menu script stops (global 555 = which one runs, 0 main / 2 network; global 557 + that = its thread id), so that script is kept alive but parked in a very long WAIT. The plugin draws the menu on the phone's render target (`GET_MOBILE_PHONE_RENDER_ID`, id 1) with the sizes and colours of the game's menus.
  - Back or putting the phone away: start `SPcellphoneMain` again (globals 555/557 updated), destroy the parked script, then press Menu (or put-away) for the player.
- **Reading the game's scripts:** `tools/sco-tool.py` unpacks `script.img` and lists a script's natives and strings, or the bytecode around a call (`summary`, `around`). That's how the phone's layout and globals were found.
- **Vehicle and ped pools:** 140 vehicles and 120 peds. CREATE_CAR / CREATE_CHAR crash the game when the pool is full (GTAIV.exe+80BAFE), so copies stop being made 12 short of full (`PoolHasRoom`; the periodic `world:` log line shows the pools). Car copies go through `SafeCreateCar`, which catches a crash inside CREATE_CAR (seen once on a client at GTAIV.exe+10644A while copying the host's traffic; every model, trains included, and far-off or NaN positions create fine in tests) and logs the model and position.
- **Crash guards (2026-12-05 audit):** cars are emptied (`EmptyCarForDelete`: driver and passengers put on the street) before any copy car is deleted, and characters are taken out of any car before they are deleted (passenger copies have no `r.car`). A copy car we sit in doesn't time out while its owner is quiet; a dead / busted player sends a ping once a second (`NetKeepAlive`) so the others don't drop them after 5 s. A debug-register hit with no table entry (catch points changed while switching host / client / solo) is stepped over instead of closing the game. Models from the network must exist in this game (`ModelExists` / `CanCopyPedModel` / `CanCopyObjectModel`; an unknown player model shows as `remote_model`). Other players' copies need 2 free ped slots. The native-table scan reads and writes through SEH and skips a region that goes away mid-scan.
- **Test commands:** `phonekey up|down|left|right|accept|back|putaway [frames]` (pressed for the phone scripts too), `phonetype <digits>`, `phonescale <w> <h>`.
- **Self-tested 2026-12-04:** on the client, Leave → Join → typed code → Call rejoined the host; Players lists both names; Back lands on the menu list; put-away closes the phone; the host's menu shows its room code.

## Testing without hands (tools/)
- `run-two.ps1` starts both copies. `-Build` also rebuilds and deploys, and closes running copies.
- **tools/click.ps1 host|client [-Key space|enter|up|down|back]:** a real mouse click or key press on one game's window (keys carry their DirectInput scan codes; Up opens the phone) (finds the right copy by the pid in its log).
- **Test commands:** write lines into `GTAIVCoop_cmd.txt` (host) or `GTAIVCoop_cmd_2.txt` (client) in the game folder. The plugin runs them and logs results with a `cmd:` prefix. Commands: `dump`, `cars`, `blips`, `tp x y z`, `tpnear <id> [dist]`, `enter`, `ride`, `exit`, `punch`, `weapon <id>`, `heal`, `script <name>`, `missionflag 0|1`, `fadein`, `shot`, `near` (every car/character within 20 m: copy or ours, hidden, who holds it), `locates` (hook counters, step 4), `cut` (cutscene state), `skipvote`, `playcut <name>` / `stopcut`, `padpress` / `padrange` (press pad inputs), `mark <text>`, `time h m`, `weather n`, `gxt <labels>`, `pools` (vehicle and ped pool use), `fillcars <n>` (creates cars until 2 short of a full pool), `raise` (a caught access violation: tests the error log / crash report), `trycar <model> [x y z]` (send twice: loads, then creates and deletes one). Movement tests: `fakeclimb 0|1` (send "climbing" without a ladder), `missionlock 0|1` (client: don't lock missions), `climb` (climbing / mission-lock state), `drivecar` (send twice), `warpout` (out of the car in one frame, like a mission), `carspeed <m/s> [heading]` (our car drives forward, for ram tests), `bumpdebug 0|1` (log what our car touches). The list is in `commands.inl`.
- `shot.ps1` makes both games save a screenshot of what they're drawing, as `tools/shots/host.png` and `client.png`. Covered windows work; minimized ones don't draw and stop the game's scripts.
- **Watchdog:** if a frame doesn't finish within 3 s, the log says where it's stuck (`WHERE(...)` breadcrumbs). That's how the `IS_VEH_WINDOW_INTACT` freeze was found. That native hangs the game, so don't use it.
- `roman2-test.sh cut|drive|scene` runs Roman's 2nd mission on both copies up to that stage (cutscene skip, drive, phone handover) and takes screenshots.
- Roman's mission marker on a fresh save is at (816.2, -253.3, 14.5).
