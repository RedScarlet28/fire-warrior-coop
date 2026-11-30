# package.ps1 - builds the release: CoopMod\dist\FW_Coop_<version>\ and a .zip of it.
#   powershell -NoProfile -ExecutionPolicy Bypass -File CoopMod\package.ps1 [-Version 0.5]
# Contains only the mod's own files (proxy, launcher, release coop.ini, README) - no game files.
param([string]$Version = '0.6')
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
& "$here\build.ps1"
$name = "FW_Coop_$Version"
$out = Join-Path $here "dist\$name"
if (Test-Path $out) { Remove-Item -Recurse -Force $out }
New-Item -ItemType Directory -Force $out | Out-Null
Copy-Item "$here\bin\dinput8.dll", "$here\bin\FW_Coop_Launcher.exe" $out
@"
[coop]
; co-op = campaign levels in the Game Setup menu and the level flow; versus = stock multiplayer
mode=coop
; first level offered in Game Setup (the host picks the level there)
level=L01_a
; easy / normal / hard / veryhard / insane: NPC damage on players and NPC health (the host's setting counts)
difficulty=normal
; 1 = logs in coop_logs\, admin console window, state lines (for bug reports)
debug=0
console=0
trace=0
snapshot_secs=0
; Ctrl+F8 next level (host), Ctrl+F9 god, Ctrl+F10 infinite ammo, Ctrl+F11 one-shot kill
hotkeys=1
patches=1
; keep running when the window is not focused (two copies on one PC)
background=1
"@ | Set-Content "$out\coop.ini" -Encoding ascii
@"
Fire Warrior co-op $Version
===========================

Campaign co-op for Warhammer 40,000: Fire Warrior (GOG version), over the game's own LAN /
direct-IP multiplayer.

Install
  Copy dinput8.dll, FW_Coop_Launcher.exe and coop.ini into the game folder (next to
  FireWarrior.exe). Everyone playing needs the mod. To uninstall, delete those three files
  and the CoopMod folder the mod makes there.

Play
  1. Start FW_Coop_Launcher.exe. Set your player name.
  2. Host: choose "Host a game", then "Host game". In the Ready Room open Game Setup, pick the
     game type row (Part 1 / 2 / 3 of the campaign) and the level, Accept, then Launch.
  3. Others: "Join a game", type the host's IP address, "Join game".
  When a level is finished, everyone moves on to the next one. If you die you come back next
  to a living team mate, or at the last checkpoint.

  Host only, during a match: Ctrl+F8 skips to the next level.

Network
  The host needs UDP ports 3658, 6500 and 6510 open / forwarded. On a LAN nothing is needed.

Problems
  Tick "Debug logging" in the launcher, play until it goes wrong, and send the newest
  coop_logs\proxy_*.log files from the game folder.

Files the mod makes in the game folder: CoopMod\levels\<level>.des (co-op copies of the levels,
made from your own game data the first time a level is played), CoopMod\gen\main.gui
(the co-op menus), coop_logs\ (a short log per game; detailed with debug logging).
"@ | Set-Content "$out\README.txt" -Encoding ascii
$zip = Join-Path $here "dist\$name.zip"
if (Test-Path $zip) { Remove-Item -Force $zip }
Compress-Archive -Path "$out\*" -DestinationPath $zip
Write-Host "Package: $out"
Write-Host "Zip:     $zip"
