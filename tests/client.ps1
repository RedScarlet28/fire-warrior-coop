param([string]$HostIp = "127.0.0.1", [int]$Port = 3658, [string]$Exe = "FireWarrior_coop.exe")
# Game traffic is GameSpy Transport on the host's UDP 3658; 6500 is only the GameSpy query port.
# Phase 0 test (launch only - no clicks or keys are sent to the game).
# -Exe FireWarrior.exe runs the unpatched original for comparison.
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$game = Join-Path $root $Exe
if (-not (Test-Path $game)) { throw "$game not found - run: python -I CoopMod\tools\make_patched_exe.py <game folder>" }
Start-Process -FilePath $game -WorkingDirectory $root -ArgumentList "-client",$HostIp,"-port","$Port"
Write-Host "Started: $Exe -client $HostIp -port $Port"
