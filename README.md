# Fire Warrior Co-op

![Fire Warrior co-op gameplay](media/coop-showcase.gif)

Campaign co-op for **Warhammer 40,000: Fire Warrior** (PC, GOG version), played over the game's
own LAN / direct-IP multiplayer.

The mod is a proxy `dinput8.dll` that the game loads from its own folder. It patches the game in
memory while it runs: the game's files are never modified, and the mod ships none of them. It
plays the single-player campaign levels inside the game's networked mission controller and syncs
the campaign's NPCs, weapons, checkpoints and level flow between the players.

> Fan project, not affiliated with or endorsed by Games Workshop, THQ / Kuju or GOG.
> You need your own copy of the game. No game files, game data or decompiled game code are in
> this repository.

## Status

Work in progress (release 0.6). Every claim here was tested with two copies of the game on one
PC (host + client). Testing between different machines is still to be done.

Working:
- All 21 campaign levels load in co-op. The host picks the level in the multiplayer Game Setup
  menu (Part 1 / 2 / 3 of the campaign).
- Level end moves everyone to the next level; the host can skip ahead with Ctrl+F8.
- Death and respawn: you come back next to a living team mate, or at the last checkpoint.
- The host simulates the NPCs; clients receive their position, animation, deaths and hits.
  NPC walking, shots and damage are synced.
- Each player has their own weapons, including pickups (no shared weapon objects).
- Remote players move and face the right way, gun included.
- Mission scripts run once per player; no frame-rate loss from duplicated scripts.
- A launcher handles host / join, player name, windowed mode, level, difficulty and debug options.

Known issues / to do:
- Running speed in co-op differs from stock deathmatch. Co-op move packets carry no turn or
  move-direction input.
- Only tested on one PC (loopback). Play over the internet needs UDP ports forwarded (see below).
- Debug builds log a lot to `coop_logs\`.

## Requirements

- Warhammer 40,000: Fire Warrior, GOG version. Every patch checks the original bytes of this `FireWarrior.exe`:
  4,710,400 bytes, SHA-256 `31ab1bad278cf953e5eedce18b25a4a12683ce23c540e37873e5c2968f9dc3b2`.
- Run the game's `FWPCConfig.exe` once, so `fw.config.xml` exists.
- Every player needs the mod installed.

## Install (release zip)

1. Copy `dinput8.dll`, `FW_Coop_Launcher.exe` and `coop.ini` into the game folder, next to
   `FireWarrior.exe`.
2. To uninstall, delete those three files and the `CoopMod` and `coop_logs` folders the mod
   creates there.

## Play

1. Start `FW_Coop_Launcher.exe` and set your player name.
2. **Host:** choose *Host a game*, then *Host game*. In the Ready Room open *Game Setup*, pick the
   campaign part and the level, *Accept*, then *Launch*.
3. **Others:** choose *Join a game*, type the host's IP address, then *Join game*.

"Test on this PC" in the launcher starts a host and a client on the same machine.

Network: the host needs UDP ports **3658, 6500 and 6510** open / forwarded. On a LAN nothing is
needed.

Hotkeys (when `hotkeys=1`): F5 teleport to the other player, F6 lift 2 m, Ctrl+F5 collect all keys,
Ctrl+F6 noclip,
Ctrl+F7 unlock all doors, Ctrl+F8 next level (host), Ctrl+F9 god mode,
Ctrl+F10 infinite ammo, Ctrl+F11 one-shot kills, Ctrl+F12 status line in the log.

Coloured keys can be picked up in co-op: the first player to touch one gets it (with its message
and mission script), and the other players hold it too. If you are stuck at a locked door anyway,
Ctrl+F5 (console: `keys`) collects every key in the level at once, and Ctrl+F7 (console: `doors`)
is a toggle that lets every locked door open as if you had the key. Both work per copy, so press
them on each player's game. Turn Ctrl+F7 off again if a door that should stay shut opens too early.

Ctrl+F6 (console: `noclip`) toggles noclip for your own player: you fly through walls with
W/A/S/D, Space (up), C (down) and Shift (fast). God mode is on while you fly and for 3 s after.

### coop.ini

| Key | Meaning |
|---|---|
| `mode` | `coop` = campaign levels and level flow; `versus` = stock multiplayer, no level override |
| `level` | First level offered in Game Setup (e.g. `L01_a`) |
| `difficulty` | `easy` / `normal` / `hard` / `veryhard` / `insane`: NPC damage on players (x1.5 / 2.5 / 3.5 / 5 / 7) and NPC health (x0.75 / 1 / 1.5 / 2 / 3). The host's setting counts. `npc_damage` / `npc_health` override the preset |
| `debug` | 1 = detailed logs in `coop_logs\`, bone / packet diagnostics |
| `console` | 1 = admin console window (`help` lists commands: next, warp, restart, ...) |
| `trace` | 1 = trace mission scripts, crash reports with object names, failed file opens |
| `snapshot_secs` | Seconds between state lines in the log (0 = off) |
| `hotkeys` | 1 = enable the hotkeys above |
| `patches` | 0 = log only (the proxy changes nothing), 1 = all co-op patches |
| `background` | 1 = keep running when the window is not focused (needed for two copies on one PC) |
| `player_flip` | 1 = turn remote players half a turn (fixes their reversed facing in campaign levels) |
| `npc_sync`, `sync_host`, `sync_port` | NPC sync channel settings (defaults are fine) |

## Building

Requirements: Windows, Visual Studio (any edition) with the **x86** MSVC toolchain, and the
Windows 10/11 SDK with x86 libraries. `build.ps1` finds both by itself, without needing
`vcvarsall.bat`.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File build.ps1     # bin\dinput8.dll + bin\FW_Coop_Launcher.exe
powershell -NoProfile -ExecutionPolicy Bypass -File install.ps1   # copy into the game folder (parent of this folder)
powershell -NoProfile -ExecutionPolicy Bypass -File package.ps1   # dist\FW_Coop_<version>\ and a zip
```

Clone this repository as a `CoopMod` folder inside the game folder: `install.ps1` and `package.ps1`
expect the game one level up.

## How it works

| Area | Where | What |
|---|---|---|
| Proxy entry | `proxy/fw_proxy.c` | Forwards `DirectInput8Create` to the system dinput8. Installs the patches (byte-checked against the original exe), logging, admin console, hotkeys, weapon pools per player, script ownership, file redirects |
| Campaign flow | `proxy/coop_campaign.inc` | Game Setup / Ready Room hooks, level choice, level-end transition, respawn at team mate or checkpoint, in-memory exe patches |
| Levels and menus | `proxy/coop_levels.inc` | Campaign level list. Generates co-op `.des` copies of the levels and the co-op `main.gui` from the player's own game data on first use |
| NPC sync | `proxy/npc_sync.inc` | Host→client NPC snapshots over a side UDP channel: interpolation, animation, deaths, hits, root-motion handling, driving dormant NPC updates, remote player body fixes |
| Launcher | `launcher/launcher.c` | Win32 launcher: writes `coop.ini` and the player name / windowed setting in `fw.config.xml`, starts host / client |
| Tools | `tools/` | Python helpers for reverse engineering and testing: `.des` dump / edit, RTTI extraction, address-to-function lookup, log diff |
| Tests | `tests/` | PowerShell scripts that start a host and a client on one PC |

Design notes, reverse-engineering findings (addresses refer to the GOG `FireWarrior.exe`) and
the test history are in [COOP_GROUNDWORK.md](COOP_GROUNDWORK.md) and [NPC_SYNC.md](NPC_SYNC.md).

## Reporting bugs

Set `debug=1` (or tick *Debug logging* in the launcher), play until the problem happens, then
attach the newest `coop_logs\proxy_*.log` files from both host and client to an issue.

## License

[MIT](LICENSE). This covers the mod's own source code and documentation only. Warhammer 40,000,
Fire Warrior and the game's assets belong to their respective owners.
