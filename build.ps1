# build.ps1 - builds the co-op proxy (CoopMod\bin\dinput8.dll).
#   powershell -NoProfile -ExecutionPolicy Bypass -File CoopMod\build.ps1
# vcvarsall.bat is broken on this machine, so the x86 toolchain paths are set directly.
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot

$msvc = Get-ChildItem "${env:ProgramFiles(x86)}\Microsoft Visual Studio\*\*\VC\Tools\MSVC\*" -Directory |
        Where-Object { Test-Path "$($_.FullName)\bin\Hostx86\x86\cl.exe" } |
        Sort-Object Name | Select-Object -Last 1
if (-not $msvc) { throw "MSVC x86 toolchain (cl.exe) not found" }
$kits = "${env:ProgramFiles(x86)}\Windows Kits\10"
$sdk = Get-ChildItem "$kits\Lib" -Directory | Where-Object { Test-Path "$($_.FullName)\um\x86\kernel32.lib" } |
       Sort-Object Name | Select-Object -Last 1
if (-not $sdk) { throw "Windows SDK with x86 libraries not found" }
$m = $msvc.FullName; $v = $sdk.Name
$env:PATH    = "$m\bin\Hostx86\x86;$env:PATH"
$env:INCLUDE = "$m\include;$kits\Include\$v\ucrt;$kits\Include\$v\um;$kits\Include\$v\shared"
$env:LIB     = "$m\lib\x86;$kits\Lib\$v\ucrt\x86;$kits\Lib\$v\um\x86"

$src = "$here\proxy"; $bin = "$here\bin"; $obj = "$here\obj"
New-Item -ItemType Directory -Force $bin, $obj | Out-Null
$cflags = @('/nologo', '/W3', '/O2', '/MT', '/GS', '/D_CRT_SECURE_NO_WARNINGS', '/DWIN32_LEAN_AND_MEAN')
& cl.exe @cflags /LD "$src\fw_proxy.c" "/Fo$obj\\" "/Fe$bin\dinput8.dll" /link "/DEF:$src\fw_proxy.def" `
    "/IMPLIB:$obj\dinput8.lib" "/MAP:$obj\dinput8.map" user32.lib kernel32.lib
if ($LASTEXITCODE) { throw "compiling the proxy failed" }
& cl.exe @cflags "$here\launcher\launcher.c" "/Fo$obj\\" "/Fe$bin\FW_Coop_Launcher.exe" /link /SUBSYSTEM:WINDOWS `
    user32.lib kernel32.lib gdi32.lib
if ($LASTEXITCODE) { throw "compiling the launcher failed" }
Write-Host "Build OK: $bin\dinput8.dll, $bin\FW_Coop_Launcher.exe  (install with CoopMod\install.ps1)"
