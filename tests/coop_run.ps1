param(
    [ValidateSet('host', 'client')][string]$Role = 'host',
    [string]$HostIp = '127.0.0.1',
    [string]$Exe = 'FireWarrior_coop.exe',
    [switch]$NoDebugger
)
# Co-op level test (launch only - no clicks or keys are sent to the game).
#   host:   coop_run.ps1 host     -> create the server, pick any Deathmatch map, start the match
#   client: coop_run.ps1 client   -> joins 127.0.0.1:3658 (GameSpy Transport port)
# The proxy (dinput8.dll) replaces the map with coop.ini [coop] level= and serves
# CoopMod\levels\<level>.des. Each copy runs under cdb; on a crash cdb writes registers, stack
# and a minidump to coop_logs\ and closes the game.
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$game = Join-Path $root $Exe
if (-not (Test-Path $game)) { throw "$game not found - run: python -I CoopMod\tools\make_patched_exe.py <game folder>" }
if (-not (Test-Path "$root\dinput8.dll")) { throw "proxy not installed - run CoopMod\install.ps1" }
$logs = Join-Path $root 'coop_logs'
New-Item -ItemType Directory -Force $logs | Out-Null
$args_ = if ($Role -eq 'host') { @('-host', '-room', 'COOPTEST', '-port', '6500') } else { @('-client', $HostIp, '-port', '3658') }

$cdb = "${env:ProgramFiles(x86)}\Windows Kits\10\Debuggers\x86\cdb.exe"
if ($NoDebugger -or -not (Test-Path $cdb)) {
    Start-Process -FilePath $game -WorkingDirectory $root -ArgumentList $args_
    Write-Host "Started $Role without debugger: $Exe $($args_ -join ' ')"
    return
}
$stamp = Get-Date -Format 'HHmmss'
$dump = Join-Path $logs "$Role-$stamp.dmp"
$script = Join-Path $logs "$Role.cdb"
@"
sxd -c "" ld
sxd -c "" eh
sxd -c "" sse
sxi out
sxe -c ".echo COOP_CRASH_$Role; r; kv 30; ub eip L8; u eip L4; .dump /ma /o \"$dump\"; gn" -c2 ".echo COOP_CRASH_UNHANDLED_$Role; r; kv 30; q" av
bp 0x4ff540 ".echo TRACE_GT2_CLOSED; .echo time; .time; dd esp L5; dps esp L30; gc"
bp 0x513b20 ".echo TRACE_GT2_REJECT; dps esp L20; gc"
bp 0x513ad0 ".echo TRACE_GT2_ACCEPT; gc"
bp 0x4fff00 ".echo TRACE_NETGAME_SHUTDOWN; dps esp L30; gc"
bp 0x514a60 ".echo TRACE_GT2_CLOSESOCKET; dps esp L30; gc"
bp 0x4de050 ".echo TRACE_LAUNCH_PACKET; gc"
bp 0x4ff1d0 ".echo TRACE_GT2_CONNECTED; dd esp L5; gc"
g
"@ | Set-Content $script -Encoding ascii
$log = Join-Path $logs "$Role-$stamp-cdb.log"
Start-Process -FilePath $cdb -WorkingDirectory $root -WindowStyle Minimized `
    -ArgumentList (@('-G', '-cf', "`"$script`"", '-logo', "`"$log`"", "`"$game`"") + $args_)
Write-Host "Started $Role under cdb: $Exe $($args_ -join ' ')"
Write-Host "debugger log: $log"
