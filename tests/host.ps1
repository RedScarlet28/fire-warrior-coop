param([int]$Port = 6500, [string]$Exe = "FireWarrior_coop.exe")
# Phase 0 test (launch only - no clicks or keys are sent to the game).
# -Exe FireWarrior.exe runs the unpatched original for comparison.
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$game = Join-Path $root $Exe
if (-not (Test-Path $game)) { throw "$game not found - run: python -I CoopMod\tools\make_patched_exe.py <game folder>" }
Start-Process -FilePath $game -WorkingDirectory $root -ArgumentList "-host","-room","COOPTEST","-port","$Port"
Write-Host "Started: $Exe -host -room COOPTEST -port $Port"
