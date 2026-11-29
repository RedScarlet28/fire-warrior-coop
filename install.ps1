# install.ps1 - copies the co-op proxy into the game folder and creates coop.ini if missing.
# Uninstall: delete <game>\dinput8.dll (the game then uses the system dinput8 again).
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$game = Split-Path $here -Parent
Copy-Item "$here\bin\dinput8.dll" "$game\dinput8.dll" -Force
if (-not (Test-Path "$game\coop.ini")) {
    @"
[coop]
; host: level loaded instead of the MP map picked in the menu (empty = no override)
level=L01_a
; admin console window (type help)
console=1
; Ctrl+F9 god, Ctrl+F10 infinite ammo, Ctrl+F11 one-shot kill, Ctrl+F12 status
hotkeys=1
"@ | Set-Content "$game\coop.ini" -Encoding ascii
}
Write-Host "installed $game\dinput8.dll; settings in $game\coop.ini; logs in $game\coop_logs"
