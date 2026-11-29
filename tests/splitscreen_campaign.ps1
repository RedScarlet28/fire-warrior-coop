param([string]$Level = "L01_a", [int]$Players = 2, [string]$Exe = "FireWarrior_coop.exe")
# Phase 0 test (launch only - no clicks or keys are sent to the game).
# -Exe FireWarrior.exe runs the unpatched original for comparison.
$game = Join-Path (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)) $Exe
if (-not (Test-Path $game)) { throw "$game not found - run CoopMod\tools\make_patched_exe.py first" }
Start-Process -FilePath $game -WorkingDirectory (Split-Path $game) -ArgumentList "-splitscreen",$Level,"$Players"
Write-Host "Started: $Exe -splitscreen $Level $Players"
