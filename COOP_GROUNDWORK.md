# Fire Warrior co-op: groundwork (2026-11-26)

Goal: 2-4 player campaign co-op for Warhammer 40,000: Fire Warrior (PC, GOG build).

This is an analysis only. No game file has been changed. Everything below comes from
static analysis of `FireWarrior.exe` (REA + Ghidra 12.1.4) and the `Data\levels\*.des`
files. Nothing has been run in-game yet, so every claim about runtime behaviour is a
hypothesis until a Phase 0 test confirms it.

## 1. Target

| Item | Value |
|---|---|
| Exe | `FireWarrior.exe`, 4,710,400 bytes, SHA-256 `31ab1bad...c3b2`, PE timestamp 2013-11-06 (GOG rebuild) |
| Arch | x86, image base 0x400000, no ASLR relocation needed (fixed base) |
| DRM | none active. `.iexvkk` (0x7E3000, 624 KB, RWX) and `.zgnf` (0x87F000, 836 KB, RW) are zero-filled leftovers of removed DRM. **`.iexvkk` is a ready-made RWX code cave.** |
| Debug info | no PDB (path string `e:\dev\inferno\Release\Inferno.pdb`, engine codename "Inferno"); **341 RTTI class names** survive |
| Imports | d3d9, dinput8, fmod, binkw32, **wsock32 (by ordinal: socket/bind/connect/sendto/recvfrom/select...)**, winmm, version |
| Launcher | `FWPCConfig.exe` is .NET 1.1 (writes `fw.config.xml`: resolution, MP name/character). The game itself is native C++. |

Proxy DLL options (same pattern as BoS/Boiling Point): `dinput8.dll` (one export,
`DirectInput8Create`) or `version.dll` (3 exports). Both load from the game folder.
`dinput8.dll` is the simplest.

## 2. The big findings

### 2.1 The engine has three mission controllers

RTTI + source paths in the exe:

| Class | vtable | Source file |
|---|---|---|
| `cMissionController` (single player) | 0x67B734 | `Code\Game\Mission\cMissionController.cpp` |
| `cMissionControllerNetworked` | 0x67BBC4 | `...\cMissionControllerNetworked.cpp` |
| `cMissionControllerSplitScreen` | 0x67BC44 | `...\cMissionControllerSplitScreen.cpp` |

All three derive from the same base and share **one level loader, `FUN_0044a930`**, which
loads `data\levels\<name>\<name>.des` for any name it is given. Nothing in the loader
ties a controller to MP maps or campaign maps. That makes "campaign level inside the
networked controller" the natural co-op route (same idea as BoS's COOP_* wrappers,
but here the engine already has the networked controller).

Controller choice comes from a small "element" descriptor (`DAT_007be80c`):
`{int type; char level[16]; ...; +0x18 int players; ...}`. Factory `FUN_0040e2f0`:

| type | element class | creates |
|---|---|---|
| 0 | `cElementMission` (0x67A294) | `cMissionController` via `FUN_0040d690` |
| 1 | `cElementMissionSplitScreen` (0x67A2D4) | `cMissionControllerSplitScreen` via `FUN_0040da70`, sets game type 3 |
| 2 | `cElementMissionNetworked` (0x67A2B4) | `cMissionControllerNetworked` via `FUN_0040d9c0`, sets game type 4 |
| 3 | GUI element (0x67A23C) | frontend screens |
| 4 | video (0x67A314) | |

Global **game type `DAT_007be7f8`**: 1/2 = single player, 3 = split-screen, 4 = networked.
**140 functions branch on it.** This is Fire Warrior's equivalent of BoS's `IsSolo`
checks and the main RE work list (section 5).

### 2.2 Hidden developer command line (parser `FUN_0042ca80`, dispatch `FUN_0042d890`)

Boot mode global `DAT_007be8d0`:

| Switch | Effect |
|---|---|
| `-level <name>` | boot mode 1, load level directly |
| `-playlevel <name>` / `-walklevel <name>` | boot modes 3 / 2 (level viewer / walk) |
| **`-splitscreen <level> <players>`** | builds a type-1 element with that level and player count, boot mode 7 |
| **`-host`** | boot mode 0xB: MP game settings set up, frontend opens on a type-3 GUI element (no GameSpy) |
| **`-client <ip>`** | boot mode 10: `FUN_00501040(netgame, ip, port)` = direct connect by `inet_addr` |
| `-port <n>` | `DAT_0069fc74`, **default 6500** |
| `-room <name>` | host server name (max 15 chars) |
| `-name`, `-team`, `-model` | MP player setup |
| `-pad <1..4>` | controller index for player 1 (`DAT_007be82c`) |
| `-pos x y z` | start position (level / walk modes) |
| `-cheat_invunerable`, `-cheat_infiniteammo`, `-cheat_oneshotkill`, `-cheat_flipy` | bits in `*DAT_007be814` |
| `-fov`, `-30hz`, `-fsaa`, `-fsaa2c`, `-sdebug`, `-throttle8`, `-screenshot`, `-video`, `-cutscene`, `-tool`, `-shape*`, `-diorama`, `-launcher`, `-game` | misc / tools |

`-host` + `-client <ip>` means **we do not need the dead GameSpy master server** to get
two copies into one session. That is exactly the "-connect test" step that decided the
Boiling Point route.

### 2.3 Network layer already has the gameplay packets co-op needs

Packet classes (all 4-slot vtables, ctor/dtor/serialize/deserialize pattern):
actor spawn request/notify, actor move, actor state, actor damage, actor death,
fire weapon, reload, change weapon, throw grenade, **open door, close door,
switch on button, switch off button**, pickup spawn/state/collide/action/drop,
start mission time, launch, player details, chat, taunt, game stats, request state.

Doors and buttons being networked matters: campaign scripts drive doors, lifts and
buttons, and stock MP already syncs them. Not present: anything for **mission script
state, objectives, AI state, triggers or cut-scenes**. Those are the gaps a co-op mod
fills (see BoS, where host-only AI/script state was the hardest part).

Other relevant classes: `cMotionModelLocalPlayer` / `cMotionModelRemotePlayer`,
`cAIMultiPlayer` (72-slot vtable, MP bot AI?), `cMPSpawnPoint`, `cSaveManager`,
`cCheckpointElement`, `cPCNetGameGameSpyInterface` (41-slot vtable, base `cPCNetGameInterface`).

### 2.4 Player actors are the main data blocker

Player setup is controller vtable slot 1:
- SP `FUN_0044b2c0`: first player-controlled actor gets the HUD and camera.
- Networked `FUN_00450420`: actor whose index == local net slot (`FUN_004227f0()+0x200`).
- Split-screen `FUN_00450ed0`: every player-controlled actor gets its own viewport (`DAT_007049e4[n]`).

Descriptor counts (from `tools\desdump.py`):
- Campaign levels: **one** player instance (`Player`, from base actor `PlayerActorBase`).
- MP maps: `MP_PlayerActorBase` plus `Player`/`Player000..008` instances (8 slots) and MP spawn points.

So for co-op, each campaign `.des` needs extra player instances, either by **editing the
`.des`** (clone the type-7 `Player` record) or by **cloning the player actor at runtime**
from the proxy.

### 2.5 `.des` format (enough to edit)

```
header  u32 version=1, u32 strtab_off=0x10, u32 records_off, u32 record_count
strtab  NUL-separated names; records refer to names by offset into this table
record  u32 type, u16 size (whole record), payload...
```
- Type 7 = actor instance, 112 bytes: +8 name, +0x10 position xyz (floats), +0x50 base actor ref, other string refs.
- Type 1 = level header (found first by the loader). Type 0x11E is also looked up at load.
- L01_a has 97 type-7 actors (player, NPCs, encounter groups) out of 4050 records; the file parses end-to-end with no gaps.
- `<level>_bits.des` holds doors (`DR_*`) and room names.

Adding a player = append name to strtab, copy the `Player` record with new name and
offset position, bump `record_count`, and shift `records_off` (all refs are strtab
offsets, so appending at the end of strtab keeps old refs valid). A `desedit.py` is the
next tool to write.

## 3. Route options

| # | Route | Effort | Online? | Notes |
|---|---|---|---|---|
| A | **Split-screen campaign** (`-splitscreen L01_a 2`) + Parsec / Steam Remote Play Together | lowest | via streaming only | Engine already renders N viewports and routes N pads. Needs extra player actors in the level. Best first test. |
| B | **Networked campaign**: `-host` / `-client` on a campaign level in `cMissionControllerNetworked` | medium-high | real netcode | Doors/buttons/combat already networked. Must add mission script, AI and objective sync (host-authoritative) and fix the 140 game-type gates. |
| C | Own netcode on top of SP controller | highest | yes | Only if B's netcode turns out unusable (like BoS's rollback problem). |

Recommendation: do A's test first (zero code, minutes), then B's Phase 0. A also gives
a debugging tool: split-screen runs both players in one process, so script/AI issues
can be separated from network issues.

## 4. Phase 0 tests (launch only, you do the clicks)

Scripts in `CoopMod\tests\`. Each one only starts the game with arguments.

1. `splitscreen_mp.ps1` - control: `-splitscreen M_DM1 2`. Confirms the switch works on a map that has player slots.
2. `splitscreen_campaign.ps1` - `-splitscreen L01_a 2`. Expected: one viewport or a crash, because L01_a has one player. Tells us how the controller copes.
3. `host.ps1` / `client.ps1 <ip>` - `-host -room COOPTEST` on one PC, `-client <ip>` on the other (port 6500 UDP/TCP open, Radmin VPN fine). Confirms direct connect without GameSpy. Two copies on one PC are untested: both may want port 6500.

Report back: did it start, what was on screen, any crash dialog. Crash dumps and the
Windows event log (Application, ID 1000) give fault offsets I can map to functions.

### Phase 0 results (2026-11-26, user test)

| Test | Result | Cause (from `%LOCALAPPDATA%\CrashDumps` + cdb) |
|---|---|---|
| `-splitscreen M_DM1 2` | crash, AV at 0x5DEB4B | Level loaded and frames ran. Split-screen HUD `FUN_0041efe0` (called from the split-screen controller's per-frame HUD, `FUN_004137f0`) looks up texture **`ss_hud`**, which no PC data file contains. The lookup returns NULL and `FUN_005deb40` dereferences it. The 3 pointers at 0x6A4E44/60/7C all name `ss_hud`; the normal HUD uses `h_hud2`/`h_hud3`. |
| `-splitscreen L01_a 2` | crash, AV at 0x5D5652 | Crashed earlier, while loading gun arms. `FUN_00499100` in game type 3 takes the profile's MP character index (yours is 3) and loads `MP_<char>_<gun>` arms from `shapes\MPGUNARMS`. Those exist only for the 8 MP weapons, so campaign weapons get a NULL shape. |
| `-host` | works: opens MP server creation, no GameSpy | |
| `-client` | not run (the `<host IP>` placeholder was typed literally) | |

Fix 1 (`tools\make_patched_exe.py`, writes `FireWarrior_coop.exe`; the original is untouched):
- the `ss_hud` name pointers now point at the existing `h_hud3` texture. No crash expected; the split-screen HUD will probably draw the wrong part of the texture.
- `0x49936E` `jne` -> `jmp`: split-screen keeps the campaign gun arms.
The split-screen scripts now launch `FireWarrior_coop.exe` (`-Exe FireWarrior.exe` for the original).

### MP route: host + client on one PC (2026-11-26) - CONNECTED

Split-screen is parked (user decision). Patches in `tools\make_patched_exe.py` (default set):

| # | Problem | Fix |
|---|---|---|
| 1 | Removed-DRM stub: 91 API calls go through `0x400140` (in the PE header) / `0x401000`, table at `0x40093C` (`[ret]` at A, import slot at A-4). Exe is NX_COMPAT, so the header copy crashes under DEP (seen in the "connecting" window proc `0x42DCE0`). | Each call site -> `jmp [import]` thunk in `.iexvkk` (0x7E3000). 47 thunks, all 91 sites verified. |
| 2 | Single instance: `FUN_00401800` does `FindWindowExA("Heracles","Fire Warrior")` and `_exit(0)`s silently. | `ret` at 0x401800. |
| 3 | Game socket binds `":%d"` of netgame+0x14 (`0x4FEB7F`); `-port` only sets the connect target (`0x42D964`). | In boot mode 10 the client binds `:0`. |
| 4 | `-client` still runs GameSpy NAT negotiation (`natneg1/2.gamespy.com`, offline): times out, then calls a NULL callback (eip=0). | Cave at 0x7E3240 replaces `NNBeginNegotiation` (call at 0x50170C) in boot mode 10: reports success with `{AF_INET, htons(-port), inet_addr(-client)}` via `FUN_005015f0` -> `0x4FE2B0` -> `FUN_00500680` (gt2Connect). |

Fullscreen crash: a lost D3D9 device (alt-tab) makes `FUN_005e0e70` tear down the renderer and crash in `FUN_005e1350`. Workaround: windowed (`tests\set_test_config.ps1`, 1280x720; `restore_config.ps1` undoes it). The game reads `fw.config.xml` itself (`FUN_00401560`).

Ports: host UDP **3658** = GameSpy Transport game socket, UDP **6500** = GameSpy query (qr2). **Clients must use `-port 3658`** (now the `client.ps1` default).

Confirmed under cdb: client gt2Connect to 127.0.0.1:3658 -> host connect-attempt callback `FUN_004ff980` -> join handler `FUN_00501bc0` (message type 6, protocol 1 == 1) -> `gt2Accept` -> client connected callback `FUN_004ff1d0` result 0.

Join path facts: host message handler table set by `FUN_00502b30` (0x7BA4F0, type n at +4n; type 6 = join). Host accept conditions in `FUN_00501bc0`: free slot, netgame+0x26B0 == +0x26B4, password string match (netgame+0x1140). Client state machine `FUN_004233c0`; failure event `FUN_004fe470`.

### Co-op level step 1: proxy + campaign level in a network match (2026-11-26, built, awaiting test)

**No Lua.** Mission logic is data-driven `.des` elements (`cScriptElement`, `cVariableLogicElement`, triggers). The admin menu therefore lives in the proxy (console + hotkeys), as in BoS/BP.

**How the MP level reaches everyone:**
- The MP settings block lives at `DAT_007be838`, getter `FUN_0041f430`, 0x394 bytes. Its first 0x90 bytes are the shared part, and the level name is at **+0x58** (16 chars).
- On the host, the `cLaunchNetworkPacket` constructor `FUN_004de050` (vtable 0x6823C0, packet id 0x29) copies those 0x90 bytes into the packet at `0x4DE097`.
- On each client, `FUN_004de0f0` copies them into its own settings (via `FUN_0041f600`).
- The console command "networked" (parser `FUN_004e5420`) then writes element type 2 with `level = settings+0x58` into `DAT_007be80c`.
- Other commands in the same parser:

  | Command | Sets |
  |---|---|
  | `newgame` / `training` / `resumegame` | SP element, game type 1 |
  | `playlevel <L>` | SP element, game type 2 |
  | `splitscreen` | element type 1 |
  | `level <L>` | boot mode 1 |
  | `shape` | viewer |

- The level loader `FUN_0044a930` opens `data\levels\<L>\` + `<L>.des`.

**MP maps vs campaign `.des` files:**
- MP maps have 8 type-7 `Player`/`Player001..007` actor templates (base `MP_PlayerActorBase`, controller `MP_Player`) and 12 type-189 **`MP Spawn N`** records (`cMPSpawnPoint`, 48 bytes).
- Spawn record layout: +8 name, +0xC -1, +0x10 xyz, +0x1C 1.0, +0x24 yaw in degrees, +0x2C 1.0.
- Campaign L01_a has one `Player` (base `PlayerActorBase`, controller `TestAIPlayer`, `Tau_Pulse_Rifle`) at (135.1, -0.2, 196.1), yaw 185, and no spawn points.

**Built:**
- **`proxy\fw_proxy.c` → `bin\dinput8.dll`.** Build with `build.ps1`, install with `install.ps1`; the install also creates `<game>\coop.ini`.
  - Forwards `DirectInput8Create` to the System32 copy.
  - Logs to `coop_logs\proxy_<pid>.log`.
  - **Level override:** the call at `0x4DE097` is redirected so that, when `coop.ini [coop] level=` is set, `settings+0x58` is rewritten just before the block is copied into the launch packet. The host is authoritative: clients get the level from the packet. The settings block is hexdumped to the log.
  - **Co-op level files:** the exe's `CreateFileA` import slot is hooked. In network sessions (game type 4 or boot mode 10/11), `...levels\<L>\<L>.des` is served from `CoopMod\levels\<L>.des` when that file exists. Every `.des` open is logged. Originals are untouched.
  - **Admin console window:** `help`, `status`, `level <L>|off` (saved to the ini), `levels`, `god`, `ammo`, `oneshot`, `flags <hex>`.
  - **Hotkeys:** Ctrl+F9 god, Ctrl+F10 ammo, Ctrl+F11 one-shot kill, Ctrl+F12 status. They work only while that copy's game window has focus.
  - **Cheat bits** in `*DAT_007be814`, set by `FUN_0042ca80`:
    - 4 = invulnerable
    - 2 = infinite ammo. The ammo readers (`0x49a530`, `0x49a690`, `0x4ac000`) also require game type != 4, so in a network match the bit has no effect until those gates are patched.
    - 8 = one-shot kill
    - 0x20 = flip Y
  - Chat `/` commands still need the chat packet traced; they are not built yet.
- **`tools\desedit.py <game> <level> [players] [spacing]`** writes `CoopMod\levels\<level>.des`.
  - It adds `Player001..` clones of `Player` and `MP Spawn 1..n`, placed in a row across the start position.
  - Records are appended, so existing indices are stable. New strings go at the end of the string table, and only the records offset moves.
  - It checks itself by re-parsing the output and comparing every original record.
  - `CoopMod\levels\L01_a.des` has been generated with 4 players.
- **`tests\coop_run.ps1 host|client`** launches under cdb. On an access violation it logs registers, the stack and disassembly, and writes a minidump to `coop_logs\<role>-<time>.dmp`.

**Test 1 (2026-11-27):**
- **Client crashed in the lobby** at `0x5DEB4B`. The direct `-client` has an all-zero settings block until the launch packet arrives. The Ready Room (`0x4EC600`) looks up a map preview texture named after `settings+0x58` (TDM→CTF swap), gets NULL, and binds it.
  - Fix in the proxy: a null-texture guard at the `FUN_005deb40` entry skips the bind.
- **Launch override worked.** The host's `M_DM1` became `L01_a`, and the co-op `.des` was served.
- **Host then crashed** in `FUN_004e3ae0`: a record name read as `0xBABABABA`. The dump shows the file buffer ended exactly at the original size, 0x57C90, because the file layer sizes its buffer from a path query, not from the opened handle.
  - Fix: the proxy also redirects `GetFileAttributesExA` and `FindFirstFileA`.
- **The client's "connection failed" was a knock-on** of the host crash.
- **GameSpy lookups:** the game resolves the PC's own hostname every frame. That is the source of the nlansp debug spam; the proxy now caches it. Lookups for `*.gamespy.com` (master, motd, natneg, peerchat) now fail at once; `[coop] gamespy_dns=1` restores real lookups.

**Test 2 (2026-11-27): client kicked from the lobby after readying up**
- **Who closed it:** the host's gt2 closed callback (`0x4FF540`, reason 0) fired from the received-close path (`0x5155A0`, message type 6). So the client closed the connection; the host did not kick it.
- **Client timeline:**
  - `fwarriorpc.ms3.gamespy.com` lookup 20 s after joining (server browser).
  - `fwarriorpc.master.gamespy.com` lookup at +36 s.
  - Disconnect 4 s later.
- **Cause:** the "GameSpy resync", which goes through `cPCNetGameGameSpyInterface` (vtable 0x6873FC):

  | Slot | Address | Does |
  |---|---|---|
  | 22 | `0x4FFA60` | host setup: `FUN_004feb00` socket + qr2 |
  | 23 | `0x4FFB80` | start browsing: `FUN_004feb00` + `FUN_0051e530` server browser |
  | 33 | `0x500B30` | refresh: slot 1 reset, then browser |

  Recreating the GT2 socket drops the live connection.
- **Fix:** the proxy guards those three vtable slots. In boot mode 10 they return 0 without running and log their caller (`[coop] block_resync=1`). A lone client calls none of them at startup.

**Test 3 (2026-11-27): the client stayed connected**
- The host sent L01_a, and the co-op `.des` loaded with the right size.
- **Host crash at `0x5D5652`:** the gun-arm loader `FUN_00499100` in game type 4 builds `data\shapes\mpgunarms\MP_<skin>_<weapon>` from the MP skin (`0x499302`–`0x499365`). Campaign weapons have no MP arm model, so the shape is NULL.
  - Fix: while a co-op `.des` is served, the proxy turns `0x49930C` `jne` into `jmp` so the campaign gun arms are used. It restores the original for other levels.
- **Client:** it received the launch, then waited in the lobby while the host was dead. No client `.des` load happened yet.
- **Resync guard:** no blocked slot calls were logged in this run.

**Test 4 (2026-11-27): kick still happens, host crash at `0x470051`**
- **No guarded slot was called.** The client again closed the connection: the host's gt2 closed callback fired from the received-close path at 01:00:44, which is 4 s after the client's `fwarriorpc.master.gamespy.com` lookup.
- **Real cause of the kick:** `FUN_004fea00`, the qr2 error callback registered in `FUN_004feb00` (via `FUN_0051cf60`) next to the key callbacks `0x4FE590` and `0x4FE850`. It runs the game's failure sequence (`FUN_004fcdc0`, `FUN_004fbff0`, event 0x14) for any error, and the master server is unreachable.
  - Fix: the proxy makes it return at once in boot mode 10/11 and logs the code.
- **Host crash:** the host launched alone after the client dropped. It crashed in `cAISentryGun` slot 1 (`0x46FFD0`) at `0x470051`, because `[[actor]+174h]` is NULL in a network game.
  - Fix: the proxy skips that one `or` when the pointer is NULL.
  - Expect more campaign-AI NULLs like this in network mode.

### Test 5 (2026-11-27 01:04) - client dropped again, then crashed as solo host
- Host log: GT2 accept, then GT2 closed at 01:05:48 with reason 0 (GT2LocalClose, connection
  already in state 6 = Closing). The host process exited normally (no AV) at 01:05:50.
- Client log: master lookup (`%s.master.gamespy.com`) at 01:05:42, GT2 closed at 01:05:50, also
  reason 0. Both sides were closing the connection themselves.
- The client then became room host (Start needs player flag 2, lobby handler 0x4F7AD5) and
  launched L01_a alone. Crash at 0x408EB0: `FUN_0044C670` (game object vtable slot 5) passes
  `[obj+0x51C]` = NULL. +0x51C/+0x520 are the local player's view objects, set by
  FUN_0044B2C0 / FUN_00450420 (network version: only for local slot `FUN_004227f0()+0x200`).
  Guarded at 0x44C670.
- Netgame object 0x6A1A48: +0x269C present mask, +0x26B0 my mask, +0x26B4 host mask,
  +0x26B8 wait state (1 joining, 2 leaving) with deadline +0x26BC, slots 0x84 at +0x16A0
  (+0x54 mask, +0x58 flags, +0x60 GT2 connection). Message dispatch 0x502A9E:
  `call [type*4+0x7BA4F0]`, type = word pkt+2 & 0xFFF. Type 10 (0x501F20) and 13 (0x502400)
  call drop-player FUN_004FFE40: own mask -> leave room + close all (FUN_004FFD70); host mask ->
  close + host migration FUN_004FFCF0 (new host restarts qr2 = the master lookup).
  FUN_004FD550 (think) sends a type-10 leave when wait state 2 expires.
- GT2 close entry points: game FUN_004FF0B0 (one player) and FUN_004FFD70 (all); GT2 lib
  0x513DB0 / 0x514CB0 / 0x514D20 have no direct callers.
- Added proxy trace (timestamps in proxy log): drop player, close one/all, connection-failed
  event 0x4FE470, host migration, every net message type (rate limited), ExitProcess caller.

### Test 6 (2026-11-27 06:20) - cause of the lobby kick found (same-PC only)
- Log-only run (patches=0) still kicked, so the proxy patches were not the cause.
- Trace: host generated net msg 13 "player 0x2 left" itself at 06:21:22 and closed the client;
  the client did the same for the host at 06:21:30, then a backlog of host packets arrived.
- Cause: window proc 0x5E0DB0 clears the active flag 0x69D71C on WM_ACTIVATE inactive /
  WM_ACTIVATEAPP(0); main loop FUN_00401160 skips all game/network updates while it is 0
  (unless 0x7BE788). The unfocused copy freezes and the other one times it out. Two PCs are
  unaffected, which is why normal LAN deathmatch worked.
- Fix: proxy NOPs the store at 0x5E0DEA (`[coop] background=1`, default).

### Test 7 (2026-11-27 07:01) - lobby stays up; both crash entering L01_a
- Host and client both crashed at 0x4CEEA2 in FUN_004cee10 (type-0x39 object constructor):
  it appends itself to array 0x71F478 (count 0x7BEA44), which FUN_0044a930 (0x44B1DF) and
  FUN_004f2ce0 allocate only for game types 1/2. L01_a has 30 type-0x39 records.
- Fix: NOP the game-type jumps at 0x44B1E2, 0x44B229 and 0x4F2CED.

### Test 8 (2026-11-27 07:11) - host crashed loading L01_a; client "kick" was the host dying
- Host AV at 0x419CE0 from FUN_00401e30 (0x401F25): `[game+0x520]` NULL (level-start HUD
  message). Client GT2 close came 3 s later (reason 1, host gone); the client then loaded alone
  with no local player and exited normally.
- Cause 1: network games give net slot N the N-th type-7 actor (FUN_00450420); MP maps list only
  player actors, but in L01_a the players were actors 96..99, so nobody got a player. desedit.py
  now swaps Player / Player001..003 into actor positions 0..3 (records #170..173).
- Cause 2: FUN_00450420 clears game+0x520 at the end (0x4506CA) even after building it; campaign
  code needs it. Proxy clears it at entry instead and keeps it; 0x401F1F guard skips the message
  when it is still NULL.

### Test 9 (2026-11-27 07:19) - both got a player; host crashed seconds in
- Host AV at 0x4CE2CD: script event (record type 180) sent to actor "01a_ENC_01_Tau_Commrade_DS",
  whose actor object was NULL. Dump: actor list (DAT_007be7e0 +0x64 count, +0x9c array) held
  97 actors, not 100.
- Cause: the loader walks each record type as one contiguous block (first record of the type,
  then while the type repeats). Records appended after the end were never created: the earlier
  Player001.. clones, and the encounters swapped to the end in test 8.
- Fix: desedit.py now rebuilds the type-7 block as [Player, Player001..Player007, campaign
  actors in order] (8 player actors like MP maps) and puts the type-189 spawns in a new block
  at the end. Records after the type-7 block shift by 7; references appear to be by name.

### Test 10 (2026-11-27 07:23) - host crashed a few seconds in, new place
- Host AV at 0x4112F4 in FUN_004112b0 (start animation ebx on anim set [esp+4]): anim 0xB1's
  slot (`[[set+4]+0xC][map[ebx]*8]`) is NULL in the network game. Called from a script action via
  FUN_004ce680 -> 0x482F3A/0x482F4E -> FUN_0045dd20.
- Fix: guard at 0x4112E4 returns (`ret 8`) when the slot is NULL and logs anim/set. Which actor
  and why the anim is not loaded in network mode is still open.

### Test 11 (2026-11-27 07:27) - root cause of the animation crashes
- Host AV at 0x411862 on the same anim set as the skipped anim 177 (FUN_004112b0 guard only
  moved the crash). Dump: the campaign Tau's anim set has 0x34 = 52 anims, bank "T_trooper".
- Cause: anim sets are cached by bare name (FUN_0040f980, cache 0x7C2458, key compare
  FUN_0040f8c0, file `<key>.bca` in the given dir via FUN_00410ce0). The MP player skins
  (FUN_0045f250 -> 0x45F577, table 0x69FD98/0x69FDC8: DATA\animations\MPcharacters\...) load
  MP T_trooper.BCA (52 anims) under the same key as the campaign
  data\animations\characters\T_trooper\T_trooper.BCA; campaign actors then got the MP set.
  Same for I_trooper, I_marine, C_marine, I_storm.
- Fix: hook 0x40F980 renames keys loaded from an MPcharacters dir to `<name>_mp`; the file
  hooks map `<name>_mp.bca` back to `<name>.bca`.

### Test 12 (2026-11-27 07:33) - the campaign Tau really used the MP skin
- The `_mp` rename worked (log), but the crashing anim set was named "T_trooper_mp": the
  campaign Tau were given the MP skin on purpose. FUN_00458130 (character skin setup) at
  0x458181: game type 3/4 -> FUN_0045f250(actor, skin of player slot actor+0x120) for every
  character; MP maps contain only players.
- Fix: hook 0x458181. On a co-op level only characters whose base (`[[actor+0x134]+0x6C]`) is
  "PlayerActorBase" take the MP path; the others use the single-player path.

### Test 13 (2026-11-27 07:38) - campaign skins OK; animation cache overflow
- Campaign characters took the single-player skin path (log). Host then crashed at 0x6010D9
  (stricmp NULL) in FUN_0040f8c0 for key "I_marine_mp".
- Anim cache 0x7C2458 (FUN_0040f690): +0 clip cap, +4 count, +8 array; +0x10 set cap, +0x14
  count, +0x18 array; +0x1C third cap. Level load 0x44C815 sizes it 0x190 / 0x40 / 0x30 and
  FUN_0040f980 appends without bounds checks. 437 clips overflowed into the set array.
- Fix: patch 0x44C815 to 0x800 clips, 0x7F sets, 0x7F.

### Test 14 (2026-11-27 08:57) - host survived loading; client crashed
- Client AV at 0x4DE69F in FUN_004de680 (handler for cActorStateNetworkPacket, caller
  FUN_004dfb70): actor = `[[mission+0xC4] + pkt[0x24]*4]` (index 0), its controller +0x16C NULL.
  Mission controller DAT_007be7e0 lists: counts +0x58.., arrays +0x94.. (+0x64/+0x9c = type-7
  actors, 104). +0x8C/+0xC4 = 84 cActor objects (vtable 0x681464, no .des record at +0x134);
  what fills it is still unknown.
- Fix (stopgap): guard at 0x4DE699 ignores the packet when the actor or its controller is NULL.
  If players do not see each other move, this list is the next thing to trace.

### Test 15 (2026-11-27 11:18) - client crash on a subtitle; voices silent
- Client AV at 0x419CE0 via 0x4CEB18: script dialogue command (0x4CE9xx-0x4CEB1E) shows the text
  on `[[actor+0x16C]+0x94]+0x104`, the HUD of the target player (FUN_0044eb20). On the client the
  target "Player" is the host's remote actor, with no HUD. Client's own view +0x520 was valid.
- Fix: hook 0x4CEB0A falls back to mission+0x520 (local player's view), skips if none.
- Voices: subtitles show, speech is silent. Speech files are data\sounds\speech\<lang>\*.ogg,
  played via FUN_004d9a80(sound sys 0x7BE7E8, name [rec+0x38], ...). Not found yet; trace hook
  at 0x4D9A80 logs requests.
- The actor-state guard (0x4DE699) fired once on the client (network actor 0x0447A670).

### Diagnostics added before Test 16 (2026-11-27 12:05)
Logging added ahead of time, so the next runs show more than the crash address. All of it is behind
`trace=1` (default) / `snapshot_secs=5` in coop.ini.
- **Crash report** (vectored handler): code, EIP with module+offset, AV address, every register
  described (RTTI class name via vtable[-1] locator, string, or pointed-to value), code bytes,
  return addresses on the stack, first 12 stack dwords. First chance, max 6 per run. cdb
  (`coop_run.ps1`) now dumps on first chance, then `gn` so the proxy can write the report, and
  quits on second chance (`COOP_CRASH_UNHANDLED_<role>`). Trace code reads memory only after a
  VirtualQuery check, so it never raises an AV of its own.
- **Mission scripts**: script runner FUN_004cff10 (`esi` script: `[esi]` record, `+4` current
  element, `+8` next element name; elements built by factory FUN_004cf290 from the record type)
  calls the element update at 0x4CFF82 (vtable slot 1, returns 1 = still running, 2 = jump).
  Hook logs each new element per script: `script [<first element>] step <class> (record type)`
  plus the strings in the record (objective, actor, trigger, sound, variable names) and, for
  objective/variable/checkpoint/countdown/wait elements, the first 10 record dwords. Triggers are
  only consulted through elements (cWaitForTriggerElement calls trigger slot 1), so a trigger firing
  shows as the script moving past its Wait step.
- **State line** every 5 s: game type, net masks, view objects +51C/+520, camera position
  (`[[0x7049E4]+0xC]+0x30`), script step count, mission list counts +0x58..+0x90, received net
  message counts by type.
- **Speech**: each request logs sound-system queue (+0x504), mixer flag (+0x508), muted (+0x524).
  Found while looking: FUN_004db2c0 (streamed music/ambience) is skipped for game types 3/4.
- **Files**: failed read opens (300 max) and audio file opens (300 max).
- `tools\coop_logdiff.py` (no args = two newest proxy logs): crash reports, drops, guards, speech,
  failed opens per copy, then the script step sequences compared host vs client.
- Checked: `-playlevel L01_a` starts the SP level from the command line (state lines OK); it stops
  before gameplay without input, so the script trace is not exercised yet. `-splitscreen L01_a 1`
  crashes at 0x5D5652 (missing `mpgunarms\mp_tau3_i_laspistol`, gun-arm switch only covers type 4).

### Test 16 (2026-11-27 12:06) - stuck on "Press Fire", host crash ~30 s, no dialogue
- Both copies sat on the MP respawn screen ("Press Fire", Frags); the host crashed ~30 s in at
  0x4DD6EA (FUN_004dd6c0, spawn request) / 0x4DD865 (FUN_004dd840, spawn notify), also with no
  client connected: list13[player slot] was a cButton with no controller.
- **Network object list** = mission list 13 (count +0x8C, array +0xC4). Mission lists: count at
  +0x58+4k, array at +0x90+4k (k = 0..14; type-7 actors k=3 +0x64/+0x9C, spawn points k=14).
  Packets name objects by index; each object caches it (vtable slot 15 getter
  `66 8B 81 off; C3`: cActor +0x124, cDoorSimple +0x1C4, cButton +0x182, cMPSpawnPoint +0xA4).
  M_DM1 (split-screen): list 13 = [players, spawn points], cached == position. L01_a (SP): the list
  holds buttons first but the cached ids are actors 0-1, doors 2-28, buttons 29-68 - i.e. the
  table is "sorted by cached id"; sorting it gives cached == position with nothing renumbered.
- Fix: at FUN_00450420 entry (network local-player setup) sort list 13 by cached id with the 8
  player actors (first 8 of list 3) forced to the front, then set cached id = position (logged as
  `network list before/after/fixed`). Spawn request/notify handlers now log every spawn and skip
  (instead of crashing) when the player entry has no controller or the spawn point no position.
- **Scripts stalled after 2 steps**: the checkpoint element (0x4CC350) finishes at once; the runner
  skips a script whose owner actor (`script+0x18`) has `+0x11C > 0`, which is the actor's death
  state (set to 1 on death; 0 <= x < 1 alive; mission update skips the same). MP players start dead
  until they spawn, so scripts owned by the player wait for the spawn. Expected to resume after it.
- Diagnostics: mission list dump with a network-list check at level start; `netlist_test=1` runs the
  sort once in any game type (test only).

### Test 17 (2026-11-27 12:24) - no crash, still stuck on "Press Fire"
- The sort at FUN_00450420 never ran (list 13 still empty then). The host's auto-respawn every 30 s
  was skipped by the guard: `spawn notify: player slot 0 -> cButton`. No spawn request ever came
  from pressing Fire.
- Respawn logic: player controller FUN_0046bc40 adds frame time to `+0x114`; spawns (FUN_0045e630:
  host builds notify FUN_004dd7c0 + applies FUN_004dd840, client sends request FUN_004dd630) when
  timer > 2.0 (0x68869C) and (timer > 30.0 (0x688744) or input `[[ctrl+8]+0x54]+0x1B` Fire).
- Fixes: the sort now runs (`ensure_netlist`) before every spawn handler, net message and script
  step whenever the mission or list count changed; on a co-op level 0x46BCE9 `je` -> `jmp`, so the
  player spawns 2 s after death without Fire (toggled with the co-op gun-arm switch).

### Test 18 (2026-11-27 12:29) - first spawn, then crash
- Network list sorted (8 players first, spawn points 9-16, doors, buttons; nothing renumbered).
  Spawn notify went through (`player slot 0 -> cActor (controller cAIMultiPlayer)`).
- Host crash 2 s later at 0x4587DD in FUN_004586f0 (spawn loadout): weapon instance lookup
  (type 0x96 records, FUN_00405720) by MP name ("Autogun Instance", ...) returned NULL; L01_a only
  has campaign instances (`Tau_Pulse_Rifle`, `Tau_Pulse_Carbine`, `Imperial_*`, ...).
- Fix: hook 0x4587AF retries with "Tau_Pulse_Rifle" (logged `spawn weapon ... -> Tau_Pulse_Rifle`).

### Test 19 (2026-11-27 12:33) - both spawn, black world, scripts frozen
- Host slot 0 and client slot 1 spawned at MP spawn points with the Pulse Rifle fallback. HUD only,
  world black, no dialogue; still 2 script steps on both copies.
- Script manager `[0x7BE7D4]` (+8 count, +0xC array; driven by FUN_0040a3a0 from the mission
  update 0x44E4C5). SP L01_a before start: 20 scripts, all owners cActor with +0x11C = 1. The runner
  skips them (0x4CFF67). Black screen = the intro fade-in script step never runs.
- Fix: 0x4CFF67 hook - in network co-op, scripts owned by one of the 8 player actors run whatever
  that actor's +0x11C (logged once per player). Snapshot now dumps the scripts (owner class, record
  name, +0x11C, current element) when their count changes and every 30 s.

### Test 20 (2026-11-27 18:57) - client crash at load, scripts still stuck, black world
- Client AV 0x6010D9 (clip name compare, clip array 0x7C2460 entry NULL): just before it
  `open FAILED (error 32)` on `I_trooper_strafe_right_pistol.ban` - sharing violation, host and
  client loaded the same file at the same moment. Fix: read-only CreateFileA adds FILE_SHARE_READ
  and retries ERROR_SHARING_VIOLATION (40 x 25 ms).
- The 20 "frozen" scripts are encounter scripts owned by NPCs not yet spawned (+0x11C = 1) - normal.
  The 0x4CFF67 player-owner bypass never triggers and is harmless.
- The mission script (`se#0000!e794`, no owner) sits on its 2nd step, cPlaySoundElement
  (vtable 0x682040, update 0x4CE920): record +0x30 set = wait for the end callback 0x4CEB80
  (sets elem+0xC). In network mode the callback never came.
- Fixes: on co-op levels FUN_004db2c0 (music/ambience stream, skipped for types 3/4) runs in type 4
  (0x4DB2CA 04 -> 7F); script watchdog marks a cPlaySoundElement done after 20 s without its end
  callback and logs the sound name.

### Test 21 (2026-11-28 00:13) - host crash right after load
- Host AV 0x40F9C2 in FUN_0040f980 (animation set lookup, set data NULL) for "i_trooper_mp": the
  `*_mp.bca` -> `.bca` redirect (and the .des redirect) called CreateFileA directly, skipping the
  share/retry added in test 20, while the client read the same file.
- Fix: `open_shared()` (FILE_SHARE_READ on read-only opens, 80 x 25 ms retry on error 32, logged
  `busy`) is now used by every path of the CreateFileA hook.

### Expected next problems (co-op on the MP route)
Each copy runs the whole level itself; the stock MP net code only carries players, doors, lifts,
buttons and combat. So, in order of likelihood:
1. **Script/objective divergence**: box triggers and "player" conditions are evaluated per copy
   against that copy's idea of "Player" (on the client that is the host's remote actor). Scripts can
   advance on one side only. Watch: `coop_logdiff.py` divergence, objectives text differing.
2. **AI not synced**: each copy simulates its own enemies; kills on one side are not kills on the
   other, and `cWaitForActorDeaths` waits forever on the side where they live. Needs host-authoritative
   AI (client hides/freezes AI and takes positions/deaths from the host) - new packets.
3. **Cut-scenes / camera scripts / teleports** applied to the "Player" only (host's actor).
4. **Checkpoints and death**: campaign death = reload checkpoint; in MP the respawn rules apply.
   cCheckpointElement (type 0x118) is logged; saves should be host-only.
5. **Music/ambience off** in game types 3/4 (FUN_004db2c0); speech under investigation.
6. **Level end**: end-of-level element and the MP round end/score screen may conflict.
7. **Late join / reconnect**: a client joining mid-level would get no script state at all.

## 5. RE work list (next sessions)

1. Run the L01_a network test (host + client, any DM map in the menu) and fix crashes from the cdb log and the dump.
2. Patch the infinite-ammo gates for type 4, and trace the chat packet for `/` admin commands.
3. Classify the 140 `DAT_007be7f8` gate functions: which ones skip campaign logic (scripts, objectives, checkpoints, AI, cut-scenes, saves) when type is 3 or 4. Start with `FUN_0044a930`, `FUN_0044c790`, `FUN_0044dfd0`, `FUN_0045d420`, `FUN_00458860`, `FUN_00413c00`.
4. Map the netgame object (`PTR_PTR_006a1a48`, transport at `+0xEC`, `FUN_0052b700` send) and the packet dispatch, to add our own packet types for script/AI/objective state.
5. Proxy skeleton `dinput8.dll` in C (reuse BoS/BP patterns: IAT/inline hooks, ini switches, `coop_logs\`), with a log of game type, boot mode, player actor count and controller vtable.
6. Checkpoints/saves: `cSaveManager` (vtable 0x67A3B4), `cCheckpointElement`; decide host-only saves.

## 6. Files

| Path | What |
|---|---|
| `CoopMod\decomp\functions\0x<VA>.c` | full Ghidra decompile, 6,743 functions (grep it) |
| `CoopMod\decomp\decompile-index.json` | index |
| `CoopMod\rtti_vtables.tsv` | 344 RTTI classes -> vtable VA and method list |
| `CoopMod\FireWarrior.rea-snapshot` | REA analysis snapshot (reopen with `open_binary` + `snapshot_path`) |
| `CoopMod\tools\rtti.py` | regenerates `rtti_vtables.tsv` |
| `CoopMod\tools\desdump.py` | dumps `.des` records (`python -I desdump.py <file> [type]`) |
| `CoopMod\tests\*.ps1` | Phase 0 launch scripts |

## 7. Lessons carried over from earlier co-op projects

- BoS: host campaign content inside the engine's MP session, fix solo assumptions in a proxy; keep every feature behind an ini switch (no git there, "revert" = default change). Host-only AI/script state and physics props caused the desync; MP modes that are predict/rollback can't carry campaign AI.
- Boiling Point: the `-connect`/`-dedicated` test decided the route in one step. Entity id clashes between host and client worlds (both load the same map) and map streaming per player were the big issues. Expect the same id question here: both sides load the same campaign `.des`.
- Always verify earlier claims against the binary. You do the in-game clicks; I build, launch and read logs.

### Test 22 (2026-11-28)
- Result: more dialogue triggered; the client crashed at 0x419CE0 (HUD message queue, esi=0x104)
  called from cRadioMessageElement 0x4CEDE4. Radio text goes to [[target+0x16C]+0x94]+0x104;
  the target is the host's player, which is remote on the client and has no view (+0x94 = 0).
- 15 call sites use [ctrl+0x94]+0x104 into FUN_00419CE0 (ret 18h). Fix: guard at 0x419CE0 -
  esi < 0x10000 -> callers in 0x4C0000..0x4D2000 (script elements) use mission+0x520 (own
  view), others return. Logged once per caller: "HUD message with no player view".

### Test 23 (2026-11-28)
- Result: client crash at 0x4DF44B (cActorMoveNetworkPacket, FUN_004DF420): list13[slot] was a
  cButton, controller +0x16C NULL. The client log had no "network list" lines: ensure_netlist
  cached (mission, count) on its first try, which came before the players were in list3, so
  the list was never sorted.
- Fix: reorder_netlist returns whether it found players; ensure_netlist only remembers the
  state after a successful sort and retries (every 100 ms at most) until then. Guard at
  0x4DF43F skips a move packet whose entry has no controller ("move packet ... skipped").

### Test 24 (2026-11-28)
- Result: mission progressed (dropship landing heard), subtitles but no voices; host crash at
  0x4DDA1F in cActorDamageNetworkPacket handler FUN_004DD9E0, reached locally from the damage
  code FUN_0045D880 (called from a script kill, 0x4CD615). Game types 3/4 route all damage
  through that packet, whose victim index is 4 bits: an NPC (index 0x5F) became slot 15 = a
  cMPSpawnPoint with no controller.
- Fix: hook 0x45D832 - in game type 4 a victim that is not list3[0..7] takes the single-player
  path (health +0x1A8 -= damage, FUN_0045DBC0 death). Logs "damage to non-player".
- Voices: FUN_004D9370 plays dialogue. ss+0x524 is "sound off" (returns at once if set), not
  muted-by-mode. A non-local emitter (arg3 != mission+0x4F8) with a 3D sound is deferred to
  the queue at ss+0x500. Trace hook at 0x4D9370 logs each request and its result ("play sound").
  FMOD opens the .ogg files itself, so the CreateFileA hook never sees speech files.

### Test 25 (2026-11-28)
- Result: host crash at 0x4DDA1F again, now through the second damage path FUN_0045D2xx
  (0x45D3B4 -> FUN_0045D880, splash/AI damage). Commander still silent.
- Voice trace: every dialogue line reaches FUN_004D9370 and starts a stream (ss+0x4DC changes,
  ss+0x4F4 = 1), "muted" (ss+0x524) 0. The stream is 3D at [emitter+0x44]; the commander is
  a different actor, so not heard -> hypothesis: emitter far from listener in co-op.
- Fixes: hook 0x45D3AC (non-player splash damage -> single-player branch 0x45D3C2); catch-all
  guard 0x4DDA16 drops a damage packet whose victim has no controller; script dialogue
  (callers 0x4CE000..0x4CF000) gets this copy's player (mission+0x4F8) as the emitter.
  The trace now logs emitter and player positions ([actor+0x44] vec3).

### Test 26 (2026-11-28)
- Result: no crash. World still black under the HUD; commander silent.
- Positions: speakers are 2-7 units from the player, so distance is not why voices are silent.
- Voice cause (static): the FMOD wrapper update FUN_005F3AA0 keeps the game type at 0x711E74
  (written by FUN_004D8B90 at 0x4D8CD8) and for types 3/4 skips starting the queued dialogue
  stream (0x5F4273 je -> FUN_005F6320 never called; after a timeout 0x711E70 stops it), and
  skips stopping finished streams (0x5F3D31) and music ducking (0x5F3C44). All three NOPed.
- Black world candidate: camera fade struct at camera+0xBC (camera = player controller vtable
  +0x2C). Filled by cSetScreenFxElement (FUN_004D0B00) and pause FUN_0044DCC0/FUN_0044DD50,
  cleared by the camera reset FUN_00454C90. check_screen_fx (called from net message
  dispatch, once a second) logs it and clears a fade active for 8 s in game type 4.
  If the log shows the fade inactive while the world is black, the cause is elsewhere
  (render / sector visibility).

### Test 27 (2026-11-28)
- Result: host sees the world and moves (after the 8 s fade clear - at spawn the host had the
  pause dim 80000000 mode 2 lock 1 from FUN_0044DCC0), but spawned on the dropship roof.
  Client still black; its fade struct was inactive, and it never animated.
- Cause (client): mission+0x4F8 ("my player", used for the camera, screen fx, script
  targets) stays = type-7 list[0] (the host's player). FUN_00450420 gives net slot N the N-th
  type-7 actor's controller/view but does not move +0x4F8. On the client "UI_Shield_Low"
  came from another actor than +0x4F8. Fix: fix_local_player() keeps +0x4F8 = list3[slot],
  slot = [[0x7BE840]+0x200]; logs "local player: mission+0x4F8 ...".
- Spawn: desedit.py spacing 1.5 put the outer spawn points outside the dropship hull;
  regenerated L01_a.des with spacing 0.4 (133.7..136.5, y -0.2, z ~196).

### Test 28 (2026-11-28)
- Result: both copies see and move. Moving into the trenches, host and client crashed at the
  same moment at 0x477BF5: AI aim FUN_00477BB0 (cStatePathFollow) reads the current weapon
  [actor+0x174+cur*4] (+0x178) = NULL, then its muzzle offset +0xCC. Living NPCs invisible,
  only corpses visible.
- Notes: actor +0x174..+0x180 = weapon slots, +0x188 current slot (not a model). NPC weapons
  are created in FUN_00458860 from record +0x50.. names (FUN_00405720 -> FUN_0049B830);
  respawn FUN_0045E7C0 -> FUN_00458BD0 resets them. State +0x11C starts from record +0x40.
- Fix: guard 0x477BD2 gives a zeroed stand-in weapon (offset 0 -> plain aim FUN_004779A0),
  logs the actor once ("AI aim with no weapon").
- Diagnostics: dump of all type-7 characters 20 s and 90 s after the first spawn (state,
  health, weapons, record weapon names, base, position, bytes +0x200/+0x1B0/+0x126); every
  opened data file logged ("open ..."), to see whether campaign character shapes load in
  MP mode (hypothesis for the invisible NPCs, like the missing campaign animation sets).

### Test 29 (2026-11-28)
- Result: same trench point; the aim stand-in fired for "02a_ENC_01_First Imperial Guard
  Encountered", then both copies crashed at 0x4603C4 (FUN_00460390, current weapon NULL).
- Character dump: every NPC has weapons 0/0/0/0 although its record names one
  (Imperial_Las_Gun, Tau_Pulse_Rifle...), +0x200 = 0, +0x126 = 1. Players: weapon set,
  Player001 +0x200 = 1 after spawn.
- Root cause: character setup 0x4591EA - game types 3/4 take the MP branch (+0x126 = 1,
  FUN_0045F610) and skip FUN_00458860 (weapons from record names) and +0x200 = 1; on MP maps
  that happens at spawn, campaign NPCs never spawn that way -> no weapons, invisible.
- Fix: hook 0x4591EA uses coop_skin_mode (campaign characters -> 1) so non-PlayerActorBase
  characters take the single-player branch.

## Test 30 - invisible NPCs, trench crash
- Cause: character setup 0x4591EA takes the MP branch for game type 3/4, which skips weapon creation
  from the record's weapon names (FUN_00458860) and the +0x200 "spawned/visible" flag. Campaign NPCs
  stayed invisible and unarmed (aim code then read a NULL weapon).
- Fix: `char_setup_hook` - campaign characters (base not PlayerActorBase) take the single-player branch;
  `aim_weapon_guard` 0x477BD2 substitutes a zeroed weapon if one is still NULL.

## Test 31 - crash while loading the match (both copies, 0x5D85C4)
- With NPCs armed, every las-gun builds beam visuals in FUN_004B5CA0. FUN_005D8E50 hands out render
  primitives from a fixed table of 300 and returns NULL when full; 0x4B5D8A/0x4B5DBB stored it and the
  next call dereferenced it.
- Fix: hooks after both allocations reuse the last good primitive when NULL (logged "render primitive
  table full"). The particle-system list [0x705BBC] (FUN_005D7BE0 appends unchecked) is allocated with
  room for 1024 instead of 128 (0x44C9EF size, 0x44CA02 clear count).

## Test 32 - load crash again at 0x5D85C4, now from 0x49E49A (grenade contrail)
- The 300-node render primitive table also runs out for other callers. Removal (0x5D8E00) unlinks
  nodes by pointer, so nodes need not be in the table: the end of the free-slot scan in FUN_005D8D20
  (0x5D8D6E) now takes a node from an 8192-node pool in the proxy, the 300 check in FUN_005D8E50
  (0x5D8E61) is gone, and the room query 0x5D8D10 always says yes. Logged as "render primitive table
  past 300". Open question: why MP exceeds 300 when SP does not (double setup, or no frees?).

## Test 33 - match start crash at 0x49F100 (both copies)
- Primary-table overflow is fixed (log shows "extra node #1" and no crash there).
- New: FUN_0044E5B0 (network games) calls FUN_0049F0F0 with ebx = actor+0x18C for every type-7
  actor (0x44E62F, 0x44E66F). Campaign characters set up the single-player way have none (NULL).
  Guard at 0x49F0F0 returns when ebx is NULL. (0x45AF97 already checks.)

## Test 34 - bodies invisible (guns visible), crash when the dropship door opens
- Crash at 0x5E9C3C: FUN_005E9C10 copies a vertex into a vertex-buffer stream whose Lock failed
  (locked pointer +0x14 NULL) during the scripted explosions. Guard at 0x5E9C10 skips the write and
  logs stride / lock range ("vertex buffer not locked"). Root cause of the failed Lock still open.
- Invisible bodies: campaign meshes DO load (data\animations\characters\i_trooper\i_trooper.geodx etc.);
  weapons render, so the actor's own render instance (+0xBC, shape +0x114) is not drawn. Not found
  statically; dump_npcs (20 s after spawn) now also hex-dumps actor +0..+0x400 and the shape for
  players #0/#1 and NPCs #8/#9/#12 for comparison.

## Test 35 - door section crash (host, 0x4E0A3A), bodies still invisible
- Vertex guard worked (lock start 262144 / count 1024, stride 32 -> the particle quad buffer start
  index is far past the buffer; cause still open).
- New crash: cFireWeaponNetworkPacket apply FUN_004E0A10 takes the shooter from list13[pkt+0x15 &
  0x7F] unchecked; entry was 0xBABABABA. Guard at 0x4E0A35 skips the packet ("fire packet for
  network slot N skipped").
- Dump diff players (#0/#1) vs campaign NPCs (#8/#9/#12): +0xB8 1.0f vs 0.0f, byte +0xA2 bit 0 set vs
  clear, +0x140 skin 3 vs -1, +0x8C/+0x90 0x100E vs 0x17. Timed experiment: 10 s after spawn
  +0xB8 = 1.0 on campaign characters, 20 s after spawn +0xA2 |= 1 (log "VISIBILITY EXPERIMENT").

## Test 36 - experiment negative; door crash 0x5EAEFD; body draw cause found
- Visibility experiment (+0xB8, +0xA2) changed nothing - removed.
- Bodies: actor draw FUN_0045AAC0 (cActor vtable 5). In game types 3/4 the body is drawn only if
  controller byte +0x14D == 0 (0x45ABE8) - a cAIMultiPlayer field (vtable 0x67D174). Campaign
  characters have cAITrooper etc., where +0x14D is unrelated and nonzero. Hook: test only for
  cAIMultiPlayer controllers.
- Door crash: quad-buffer pools (level load 0x44C83D / 0x44C886, 256 buffers x 256 quads, VB of
  4 verts x 32 B per quad); FUN_005EAB40 hands out slices without a bound check, and with >256 live
  primitives slices run past the VB (lock start 262144 = exactly the end) -> index write crash at
  0x5EAEFD. Pools now 512 buffers (0x44C835 / 0x44C881 push 100h -> 200h, arg 1 = buffer count) and
  0x5EABE2 wraps the slice index at capacity ("quad buffer pool ... full").
- Open: why co-op has >256 live primitives (8 player actors' MP effects + armed NPCs?).

## Test 37 - NPCs visible, hits work; crash after a few minutes; host stuck behind a guardrail
- Crash 0x5EA321 (host): FUN_005EA2D0 releases every vertex-buffer group (around D3D device Reset,
  0x5E0F2E = IDirect3DDevice8::Reset); one stream buffer was already freed (0xFEEEFEEE). Guards at
  0x5EA31A / 0x5EA32E skip objects whose vtable does not point into a loaded module.
- Spawns regenerated with 0.15 spacing (x 134.58..135.62 around the campaign start 135.10).
- Hotkeys (proxy, only when that game window has focus): F5 = teleport next to the other player,
  F6 = lift 2 m. Position written through [actor+0x44]. No Lua in the game (scripts are compiled .des
  records), so a real menu would have to be drawn by the proxy.

## Test 38 - NPCs aim but never shoot; F5/F6 dead; client crash in the trenches (0x408F56)
- No shots: all 15 weapon fire routines (e.g. 0x4A4E6A) branch on game type: 3 build+apply a
  cFireWeaponNetworkPacket, 4 build+send (applied on arrival by shooter network slot), else fire
  directly. Campaign characters have no slot (packets carried 0x7F, skipped by the 0x4E0A35 guard),
  so they never fired. The `mov eax,[7BE7F8h]` at each site is now a call returning 1 (direct fire)
  when the weapon owner (weapon+0x124) is not one of the 8 player actors. Each copy fires its own
  NPCs (AI is not synced between copies).
- Crash: cSetHUDWaypointMarker -> FUN_00408F50(list) with list = controller vtable +0xA0 = NULL for
  cAIMultiPlayer. Guard at 0x408F52 returns 0.
- Hotkeys: none had ever reached the log. F5/F6 are now read from the game's own DirectInput keyboard
  (proxy wraps IDirectInput8::CreateDevice, then device GetDeviceState/GetDeviceData) plus the poll
  thread. Teleports run on the game thread. Console commands: tp | up [m] | goto x y z | pos.

## Test 39 - NPCs shoot; F5 "no other player"; host crash near the dropships (0x4E1043)
- Crash: cReloadWeaponNetworkPacket from an NPC las-gun (slot 0x7F). Reload (0x49AEDD, weapon in ecx)
  and weapon switch (0x45B64C, actor in ecx) now take the direct path for non-player actors.
  Grenade throw (0x49F438) uses the per-player object (+0x18C) that NPCs never have - left alone.
- F5: the remote player's +0x200 is 0 on the client; the other player is now taken from the network
  presence mask (netgame+0x269C).
- Host-authoritative NPC sync added (proxy\npc_sync.inc, design + protocol in NPC_SYNC.md): own UDP
  socket (host binds sync_port 6510; client sends HELLO to the -client IP), 20 Hz snapshots of every
  type-7 actor >= 8 (transform, health, dead, visible, state, anim layers + speeds, weapon, shot
  counter). Client skips AI think (0x459F54) for synced characters, writes the interpolated state
  after movement (0x459F71), replays host deaths with FUN_0045DBC0, forwards its own player's hits
  (HIT x3, de-duplicated) and drops all other damage to characters and all damage done by
  characters. Transport verified (host/client started outside a match: connected); in-match untested.

## Test 40 - half the level; crash at the boss fight; NPC hits do no damage; F5/F6 dead
- Crash (client, 0x4D06A7): cSetHUDWaypointMarker FUN_004D0660 writes marker+0x64 after the
  0x408F50 guard returned NULL. Hook 0x4D0680 finishes the step (return 0) when there is no marker.
- No damage: FUN_0045D880 (game type 4) delivers a hit only if the attacker's controller is local
  (vtable +0x24) -> FUN_0041FEE0(victim+0x120) sends it to the victim's machine, where
  FUN_004DD9E0 applies it (victim controller local). Campaign characters fail the test. Hook
  0x45D921: NPC attacker -> packet "no attacker" (+0x16 |= 0x40, +0x15 high nibble cleared),
  damage (+0x18) x npc_damage (coop.ini, default 2.5, console npcdmg <x>), then apply locally or
  send to the victim's machine.
- Sync identity: 28708 name mismatches - list positions differ between copies. Records now carry
  name hash + ordinal (flags bits 8..15); the client maps its index -> host index by name+ordinal
  every 500 ms; think is skipped only for matched characters; HITs carry the host index.
- F5/F6: one press logged, nothing happened. Now: WH_KEYBOARD_LL hook thread (plus the DirectInput
  and poll sources, debounced 300 ms), teleport runs on the game thread every frame (0x459F71 tick),
  uses mission+0x4F8, writes current (+0x34) and previous (+0x78) position and checks 0.5 s later
  whether the game moved the player back ("teleport check"). Console replies in its window.

## Test 41 - NPC damage works; client NPC animation glitches, then client crash
- Crash (client, 0x45EAB5) when the client's player died: voice line choice FUN_0045EA80 reads
  [actor+0x278+event*0xC]+0x38; the MP player body has no line for event 7 (NULL). Hook 0x45EAAF:
  no line -> return 0 (do not speak).
- Glitches: host type-7 list shifts when characters die/are removed (name mismatches 8 -> 80,
  unmatched up to 6). A sync slot then carried another character: the client interpolated between
  two characters' positions and replayed the other's shot counter. Now: a slot whose name/ordinal
  changes is reset (no blending, no carried shots/death) and the map is rebuilt at once; the map
  takes the freshest matching record (< 1 s old); think falls back to own AI while the map is out
  of date; host shot counters follow their character when the list shifts. Status line adds
  "slot resets". Client "hits tx" stayed 0 in this test - check next time.

## Test 42 - teleport still undone; client sync broke for ~50 s
- Client: network list rebuilt in place at the same size, entry 0 a cButton; ensure_netlist only
  re-sorted on a size change, so host player moves were skipped until 04:37:13. Now it also
  re-sorts when entry 0 is not type-7 entry 0, checked every 250 ms from the game-thread tick.
- Teleport: 7 copies (actor+0xAC, [actor+0x44], [actor+0x170]+0x118..0x1D8) moved, all put back.
  netgame+0x269C is not the presence mask (read 0x6172636D = text). Now: F5 target = the peer's own
  player position sent over the sync channel (NS_PPOS, every 200 ms); teleport scans all private RW
  memory for exact x/z copies and moves them; a DR0 write watchpoint on actor+0x34 logs for 1 s
  which code writes x back ("teleport watch"). cdb: sxd sse so the watchpoint reaches the proxy.

## Test 43 - teleport works (memory scan of all exact copies); client NPC sync degrades
- Teleport: 12-33 copies per teleport; most stick (one early try still undone). The watchpoint saw
  no writer (the restore came from a copy, now moved). Scan costs ~1.2-1.8 s (a hitch).
- Client: host and client compared at 90 s: 02a_ENC_02/03 differ in health and position on the
  same index - these characters were not driven by the host. Suspect: the client applies only inside
  the character's own update (0x459F71), which the game skips for some characters (far away /
  inactive state). Now one pass per frame applies every mapped character.
- Client hits on characters: "hits tx 0" in every session. Logging why ("damage ... not sent").
- Unmatched characters are logged by name with whether the host has that name.

## Test 44 - client hits now reach the host (42 sent, 40 applied); stuck NPC animations; rifle vanishes
- Rifle: both players held the same weapon object (client from the start, host after a respawn).
  FUN_004586F0 takes weapons from pool [0x713D64 + i*4] (8 entries, reset in FUN_0044C790),
  i = index in the local player list mission+0x4F8; remote players are not in it -> pool 0 = the
  local player's. Hook 0x458701: remote player in type-7 slot k -> pool 7-k.
- Animations: the per-frame pass wrote anim layers +0x148/+0x14C every frame (also before each
  character's own update), which restarts them. Now written only when the host's value changes,
  and the per-frame pass covers only characters whose own update has not run for 150 ms.

## Test 45 - rifle still shared; NPC animations still stuck
- Weapons: the 0x458701 hook fixed only the spawn loadout. Every player-weapon path picks the pool
  [0x713D64+i*4] by the LOCAL player list index (mission+0x4F8/+0x518): FUN_00457E00 (2 loops),
  0x458A64, FUN_00458BD0 (respawn reset: reset every weapon in the pool - the remote player's
  respawn reset the local player's rifle), FUN_0045E210, FUN_0045F610, FUN_0045F6B0, and pickups
  through FUN_0044F7F0 (0x45B958, 0x45BA7A, 0x45BDC9). All go through pool_index now: local
  player -> its local index; co-op remote player in type-7 slot k -> pool 7-k.
- Animations: actor+0x148/+0x14C are indices; the animation set (+0x144, per layer at
  set+8+layer*0xE8: +0x70 pending, +0x74 time, +0x88 data) holds what plays. Writing the index left
  the set playing the old animation. The client now changes a layer through FUN_0045DD20(anim, 0,
  layer) (edi = actor; the AI's own request), with actor+0x126 = 1 during the call: forced start,
  no stand/crouch hand-off to the (non-thinking) controller. Status line: "animation changes".

## Test 46 - rifle still shared; client NPC animations still wrong; client lasgun shots stay in the barrel
- Rifle: shared weapon objects appear without any pool lookup - they come from network packets
  that name weapons by network id (weapon+0x19C, table = mission vtable +0x3C): cActorStatePacket
  FUN_004DE680 (actor byte +0x24, ids +0x1C/+0x1E, both slots, periodic), cChangeWeapon 4E0EE0
  (+0x1C), cReloadWeapon 4E1020 (+0x1C), cFireWeapon 4E0A10/4E0C80 (+0x34). The sender's id is
  its own player's weapon = our player's weapon here. The handlers are wrapped (trampolines): for
  a player actor the id's table entry temporarily points to the same weapon class in that
  player's pool (pool_index), restored after. Log: "weapon packet ...".
- Barrel: weapon+0x14C is the "fired this frame" flag (muzzle flash), not a trigger; the shot is
  weapon vtable +0x34 Fire(matrix, 0) (e.g. 0x4A4F50 -> 0x4A4F80 spawn). The host captures the
  aim matrix at the 15 fire sites (stack offset per site, 0x4AB86F: weapon+0x9C) and sends
  NS_SHOT {id, host idx, name, matrix}; the client calls the character's weapon Fire with it.
- Animation: trace every 10 s of 4 characters: layers, pending, animation set layer state.

## Test 47 - weapons, shots and animations mostly fine; walking NPCs jump around on the client
- Shots: client fired 286 of 286 NS_SHOT events; weapon packets remapped ("weapon packet state:
  player slot 0 ... -> pool 7"). Standing NPCs fine, walking ones jump.
- Interpolation now uses the host's send time (header ms) with an 8-sample history per character,
  rendered 100 ms behind the host (two snapshots), clock offset = smallest (local recv - host ms).
- Diagnostics: "moved by something else" (actor position changed between our writes by > 0.25 m)
  arms a 1 s DR0 write watch on that character's +0x34 ("npc position watch", writer module
  listed); "target jumped" (our own target moved > 1.5 m between applies). Totals on the status line.

## Campaign flow, menu, launcher (2026-11-29, built, launch-tested only)
New proxy parts: `proxy\coop_levels.inc` (level list, file generators) and `proxy\coop_campaign.inc` (menu hooks, level end, respawn, in-memory exe patches). coop.ini `mode=coop|versus` (default coop when `level=` is set), `debug=0` turns off console, trace, snapshots and write watches.
- **Original exe works now.** The FireWarrior_coop.exe changes (DEP stub thunks, client bind :0, single-instance skip, natneg bypass) are applied in memory from DllMain (`exe_patches`). Skipped when 0x401800 is already `C3`. Launch test: 91 stub calls -> 47 thunks, host + client both run, client reaches npc sync.
- **Server menu level choice.** `CoopMod\gen\main.gui` is generated from Data\gui\main.gui at startup and served for `\gui\main.gui`. Game Setup becomes 7 cols x 3 rows = 21 campaign levels (labels "LName i", pictures levelsel*), selector rows relabelled by a hook on the text lookup 0x5C8FE0. That function is thiscall-like: **ecx = string table [0x7C202C]** (a C stdcall hook crashed both copies at 0x5C8EF7). M_PS_01's +0x138 "14 13" holds element indices (VK, NAME_EDIT), renumbered +9. Texture lookup 0x5D2010 falls back to levelsel<i>a for a level name (Ready Room thumbnail). GameSetup/ReadyRoom vtable slot 0 (0x685944, 0x685AEC) call `coop_settings_prepare` on the host. The launch hook writes game type 0, no score/time limit, and saves the level to coop.ini.
- **Level end.** 0x44F950 (mission complete for networked games; stock sets state 2 = leave for boot 10/11) is hooked: the host writes the next level into the running element's descriptor ([0x7BE808]+4, level at +4) and sets mission+0x524 = 7 (main loop restarts the element). NS_LEVEL (npc sync type 6, resent 10x every 250 ms) tells the client to do the same; a client's own completion waits for the host. Admin `next` / `warp <L>` / `restart`, host Ctrl+F8 = next. **Untested in game**: whether the client stays connected through the host's element restart.
- **Respawn.** 0x4DD880 (spawn notify, spawn record in [ebp+0xA0]) gets a substitute record: a living team mate's position minus 0.8 m along their facing, else the checkpoint block 0x7DFBF4..0x7DFC13 if 0x7DFC14 is set, else the stock spawn point.
- **All levels.** `CoopMod\levels\<L>.des` is generated on first use (C port of desedit.py, player found by base "PlayerActorBase", 7 clones + 8 spawn points). Offline harness ran it on all 21 levels: all OK. The spawn weapon fallback now uses the level's own player weapon (e.g. L02 default_tau_rifle, L14 RailGun).
- **Launcher / package.** `launcher\launcher.c` -> `bin\FW_Coop_Launcher.exe` (host/join, IP, server name, player name and windowed in fw.config.xml, start level, mode, debug, "Test on this PC"). `package.ps1` -> `dist\FW_Coop_<ver>\` + zip (dinput8.dll, launcher, release coop.ini, README). No cdb.

## Test 48 - other levels load (L01_b); ~10 fps on both copies; NPCs still jump
- Lag cause: each of the 7 player clones in the co-op .des carries its own copy of every script the level gives the player (log: script se#6998 owned by Player001..Player007). L01_b's player owns a smoke-stack particle loop, so 8 loops ran. Host snapshot rate (one per frame, max 20/s) was ~12/s = host fps.
- Fix: 0x4CFF67 owner check now returns 1 (the level's player: run in any state), 2 (a clone "PlayerNNN": never run), 0 (stock); cached per actor, no VirtualQuery per script per frame.
- Respawn "team mate" must be a player that spawned this level (the clones stand alive at their .des spots; the first spawn picked one).
- NPC sync: render delay = 2.5 x measured snapshot interval + 20 ms (100..400), so a slow host no longer runs the history dry. Status line adds back-steps (a step against the previous one > 0.15 m), "past newest" count, delay, snapshot interval and fps (keyboard GetDeviceState calls). Jump log threshold 0.75 m.

## Test 49 - fps fixed (~95 both); client NPCs still pop back and slide (client only)
- Client position writes are clean: 0 back-steps, 0 jumps > 0.75 m, past newest 1786 of 347526, delay 175 ms.
- Actor update = cActor vtable 3 (0x4597C0). 0x459A1A: state [actor+0x11C] != 0 jumps to 0x45A0AC and skips the animation clock (0x411660 at 0x459E6E), think, the 0x459F71 apply and the body transform (FUN_005D5880 at 0x459FE4). Campaign movement is root motion: AI movement FUN_0048EB70 takes the layer delta from FUN_004118C0 (layer = set+8+i*0xE8; root cur +0x40, prev +0x50, track +0x60) - poses play in place.
- Suspected: client-side code puts synced NPCs into a non-zero state between applies; then only the 150 ms fallback pass moves them (position only) -> body pops, legs stop. Hook 0x459A1A: for a synced character the host has alive in state 0, the client uses (and writes) 0. Status line: "applies outside the update", "states forced to 0"; first 20 forced states logged with the client's value.

## Test 50 - still popping, worse for human enemies than Tau; players see each other with one fixed facing
- Client: 720242 of 755915 applies came from the 150 ms fallback pass; only 21 states forced to 0. So most NPCs never get their actor update on the client at all (not the 0x459A1A state gate). The update's first exit (mission+0xE0 and controller vtable+0x24) is not it: cAITrooper/cAISergeant +0x24 = 0x46A610 "xor al,al; ret".
- Theory: dormant squads (human encounters, scripts frozen with owner state 1) are left out of the update; the host's triggers wake them, the client's never do. Tau allies are active from the start.
- Fix: the pass now calls the actor's own update (cActor vtable 3, 0x4597C0, only for actors whose slot 3 is exactly that) for synced NPCs the host has alive + visible in state 0 that the game did not update for 50 ms; recursion guarded, SEH disables driving per actor on a fault. Status line: "updates driven (no apply, faults)".
- Remote players are moved by cActorMoveNetworkPacket (handler 0x4DF420): inputs (yaw/pitch shorts at +0x1C/+0x1E) into [actor+0x170]+0x40C, applied by the controller. Facing not yet explained; status block now logs per player: state, spawned, actor updates in 10 s, matrix facing, input yaw/pitch.

## Test 51 - same NPC popping; players still see one fixed facing
- Client: updates driven only 11 - the driver required NSF_VISIBLE, but campaign NPCs have +0x200 = 0. Requirement removed (host alive, state 0 is enough).
- Player facing: the actor matrix facing IS synced (host player 0 -155 deg = client's player 0 -155 deg; values follow each other on both logs) and both copies update every player ~96/s. So the matrix is right and the drawn body is not.
- Network draw path (0x45ADC7, game type 4) draws the skinned body from the model root ([[actor+0x144]+4]+0x24, FUN_005D1620), which only FUN_005D5880 sets (actor update 0x459FE4, from the actor matrix, pi-flipped if [[actor+0x138]+0x84]).
- Fix: hook the actor draw entry 0x45AAC0 (sub esp,44h; push ebx; push ebp): for remote players (both copies) and synced NPCs (client), set the model root from the actor matrix with FUN_005D5880 right before the draw. Status line: "bodies refreshed (stale npc / player, max m)"; first 15 stale bodies logged with distance and angle.

## Test 52 - NPCs still pop; own lasgun invisible after a pickup again; remote players face one world direction (legs walk)
- Draw-time body refresh: 26403 refreshes, 0 stale (npc and player) - the model root always equalled the actor matrix. Not the cause.
- NPC pop: FUN_004118C0 (from the AI movement FUN_0048EB70) ends by zeroing the root bone's x/z translation in the pose ([shape+0x1C] + (**(set+0x1E8))*0x40 + 0x30/+0x38): that is how root motion is kept out of the drawn body. The client skips the AI for synced NPCs, so the walk drift stayed in the body (walks ahead, snaps back each cycle; patrolling humans worse than standing Tau). Client now zeroes it in ns_client_apply (between 0x459E6E and 0x459FE4). Status: "root motion stripped".
- Lasgun: since Test 48 only "Player"'s scripts ran; on the client the own player is a clone (Player001), so its per-player scripts stopped. Rule now: each copy runs the scripts of its own local player (mission+0x4F8) and freezes the other player actors' copies.
- Facing: player 0..7 status now logs the remote player's actor rows, layers, +0x126, anim set name, root bone local/world rotation, and arms a 1 s write watch on the root bone's local rotation (writers listed by address).

## Test 53 - NPC walking fixed (root motion strip); stock DM facing works; co-op facing still fixed; shared gun after same-weapon pickups
- Stock DM (mode=versus, no level override now): remote player's mover is cMotionModelRemotePlayer; move packet s24/s26 = absolute yaw/pitch (s24 21361 = 117 deg while the host faced 121).
- Motion model factory 0x48E0C0 (ecx type: 0 AI biped, 1 player, 2 flyer): type 1 in game type 4 -> cMotionModelLocalPlayer if the creation index (mission+0x64) == local net slot ([FUN_004227F0()+0x200]), else cMotionModelRemotePlayer; other game types cMotionModelPlayer.
- Sender: cMotionModelLocalPlayer 0x490E10 builds the packet (0x4DF250) from mm+0x428 (yaw, pitch); flags/inputs from mm+0x40C.
- Co-op client log (Test 52): host's player facing stayed 90 deg while it moved 100 m -> yaw never applied on the client.
- New diagnostics: move-packet trace at 0x4DF420 (any mode, 1/s per slot: raw fields, receiver facing, controller/mover class), per-player motion model class + mm+0x428 in the 10 s status, and SHARED WEAPON lines when players 0 and 1 hold the same weapon object.

## Test 54 - lasgun shared again; remote players still drawn with one facing
- Facing data (both copies): the remote actor's yaw, the model root and the root bone (Bone_cntr_node, bone 1) all follow the sender's facing (e.g. host 100 deg -> client sees 100). So the actor, the body transform and the pelvis turn; whatever stays fixed is above the pelvis (spine / UB layer) or elsewhere in the pose.
- FUN_0045F8A0 (root override) only fires for set names "t_trooper" / "c_marine"; co-op uses "T_trooper_mp" -> not it. FUN_00460730 (torso yaw on [ctrl+0x2F0]) is cAIDreadnought only. FUN_00411C10 (spine pitch bend) is only called by the anim viewer FUN_0042A350.
- Bone list [set+0x1E8] = indices of the names at 0x69F948: Bone_cntr_node, Bone_center, Bone_spine01, Bone_spine02, Bone_neck, Bone_L_clav, ... Skeleton names: [[shape+4]+0x28][i]+4, count [shape+4]+0x14.
- DM vs co-op move packets: DM fills s22 (turn, 18000 -> mm+0x41C 9.0) and c16/c17 (move direction, +0x420/+0x424); co-op local players always send 0 there (only s24 absolute yaw turns). Suspect: the remote MP body (UB/LB anim layers) is oriented from those inputs.
- Lasgun / shared gun: the pickup handler has 8 pool lookups (mov esi,edi; call 0x44F7F0; mov ebx,eax; call 0x457B50); only 0x45B958 / 0x45BA7A / 0x45BDC9 were redirected. 0x45BB26, 0x45BB9E, 0x45BBE1, 0x45BC58, 0x45BCB2 gave a remote player pool 0 = the local player's weapon object. All 8 now use pool_index (logged as "weapon pickup at ...").
- New diagnostics: per-bone heading relative to the actor ("bones of player N", at the 10 s status and whenever the remote player turns > 50 deg), motion model input block +0x40C and sim state +0x59C.

## Test 55 - lasguns fine (all 8 pickup sites per player); remote players turn but are drawn 180 deg reversed
- Bone dump: the remote player's root bone keeps a constant heading relative to the actor (~90 on the x axis) on both copies while it turns -> the body follows; only a half-turn offset is wrong. (The local player's own bones are not rebuilt in first person, so its dump stays at the spawn pose.)
- Fix: ns_before_draw turns the drawn body of player actors by pi (FUN_00426940) on top of the record flip, after the stale check. coop.ini `player_flip=0` turns it off.
- Pickup log: host's remote player takes from pool 1 / 7, own player from pool 0 - no shared objects.

## Test 56 - remote body faces right; its gun still points backwards
- The carried weapons are placed from the bones right after the update's bone build (0x459FE9 loop over +0x174), so a draw-time flip moved only the body. The half turn now also happens at the update's bone build: call at 0x459FE4 -> ns_bone_build (pi on the matrix for remote player actors), and the draw-time rebuild applies it before the stale check.

## Test 57 (remote player's log) - crash near the end of L09b; some kills T-pose
- Crash: C0000005 at 0x470D44 reading 0xBEBEBF3E on the client. FUN_00470D10 (cAISergeant) sends message 0x25 to every squad member controller in [ctrl+0x13C..] (count +0x134); one member had been freed (BEBEBEBE fill). The list is filled once (0x470B87) and never pruned. Fix: hook at 0x470D10 drops entries whose vtable is not in .rdata before the loop.
- T-pose kills: dormant NPCs on the client are not updated by the game; the driver skipped dead ones, so the replayed death never animated. The driver now keeps running a corpse's update for 8 s after the death is seen (logged: "driving #N's death animation (state, layers)").
- Difficulty: coop.ini `difficulty` easy/normal/hard/veryhard/insane -> NPC damage on players x1.5/2.5/3.5/5/7 and NPC health x0.75/1/1.5/2/3 (host scales each NPC's +0x1A8 once, in the snapshot loop). `npc_damage` / `npc_health` override. Launcher has a Difficulty (host) dropdown and clears the old overrides.


## Test 58 (2026-11-29): coloured keys can't be picked up -> door unlock toggle

Report: in Part 2 the coloured keys show but neither host nor client can pick them up, so locked
doors block progress. Findings: cKeyPickup (vt 0x681BBC) is received by cAIMultiPlayer vt+0x40
(0x46E770: ctrl[0x34+color*4] = pickup, pickup->vt[0xB4], HUD "picked up key"); root cause of the
missing pickup not found yet. Door lock check FUN_004C3E80 (eax = door, single caller door-open
0x4C49F0 at 0x4C4A18): locked if door+0x1AC, or if the descriptor (+0x120) lock condition name at
+0x94 resolves false (table 0x7BE7D8, FUN_0040BE80, obj->vt[1]). Locked doors play +0x90 sound.
Fix: hook 0x4C3E80 (8A 88 AC 01 00 00); with g_unlock_doors set it returns "not locked".
Ctrl+F7 / console `doors` toggles it per copy. Installed and the patch logs as installed; not
play-tested.


## Test 59 (2026-11-30): noclip
No noclip / fly cheat in the exe (only cMotionModelFlyer / cMotionModelLevelViewer classes).
Added: Ctrl+F6 / console `noclip` (`fly`). In ns_after_move (0x459F71, after the actor's own move)
for the local player: the game's move is discarded; every exact x/z copy of the position (y within
2.5 m) in actor+0..0x800 and [actor+0x170]+0..0x800 is shifted to our fly position, +0x34 and
+0x78 (previous frame) set. Movement from W/A/S/D/Space/C/Shift (GetAsyncKeyState, window
focused), forward = actor matrix row 2 (x, z), sign learned from the game's own walk while only W
is held. CHEAT_INVULNERABLE set while flying, cleared 3 s after unless it was on before.
Plain F5/F6 now ignore presses with Ctrl held. Smoke-tested at the menu only.


## Test 60 (2026-11-30): keys could not be picked up - root cause and fix
Test 58/59 (L01_b): noclip works; the blue key still lies there; Ctrl+F7 did not open every door.
Root cause: the single-player pickup handler (cAIPlayer slot 69, 0x46FB00) switches on the pickup
type +0x11C (table 0x46FCB4: 1 -> ctrl->vt[0x40] key, 3 health, 4 weapon, 5 grenade, 6 ...); the
network one (cAIMultiPlayer slot 69, 0x46BF60, table 0x46BFDC) only handles types 3..7, so a key
(cKeyPickup sets +0x11C = 1 in 0x4C9180) is never picked up in a network game. Pickups in range:
FUN_004CA490(0x7D3010 list, actor) with FUN_004C7440 (timer +0x130 == 0, distance).
Fix: hook 0x46BF80 (8B 83 1C 01 00 00, ebx pickup, esi controller): type 1 -> key_touch. First
toucher runs ctrl->vt[0x40] (0x46E770: slot ctrl+0x34+colour*4, key script desc+0x30 through
pickup->vt[0xB4], HUD message); every other player controller gets the slot; the pickup's timer
+0x130 is set to 1e9 so it is not touched again. Ctrl+F5 / console `keys` walks the pickup list
([0x7D3010+8] head, node [0] next, [8] object) and gives every key to the local player.
Not play-tested yet: whether the pickup model disappears after the pickup, and whether a key
picked up on one copy opens the door on the other.

## Test 61 (2026-11-30): keys work; client NPCs still slide a little
Keys confirmed working in co-op. Client status: delay 178 ms, snapshot every 63 ms, past newest
7777 of 2.33M applies, 1595 animation changes. Cause of the remaining slide: the position is shown
g_ns_delay behind the host, but the animation layers, animation speeds, state and +0x154 were
taken from the newest record - the legs stopped (idle) while the body still glided toward the
stop point, and walked before the body moved. Fix: history samples carry anim0/anim1, aspd0/1,
state and flags; the client applies them from the sample nearest the shown moment (A if t < 0.5,
else B). Render delay now 2.0 x snapshot interval + 25 ms (min 90, was 2.5x + 20, min 100).
Status line: "animation from history N". Not play-tested yet.
