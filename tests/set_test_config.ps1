param([int]$Width = 1280, [int]$Height = 720)
# Test settings: windowed (a fullscreen D3D9 device is lost on alt-tab and the game crashes)
# and a size that fits two copies on one screen. Original saved once as fw.config.xml.coop_backup.
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$cfg = Join-Path $root 'fw.config.xml'
$bak = "$cfg.coop_backup"
if (-not (Test-Path $bak)) { Copy-Item $cfg $bak }
[xml]$x = Get-Content $cfg
$x.ConfigContainer.mWindowed = 'true'
$x.ConfigContainer.mGfxWidth = "$Width"
$x.ConfigContainer.mGfxHeight = "$Height"
$x.Save($cfg)
Write-Host "fw.config.xml: windowed $Width x $Height (backup: $bak)"
