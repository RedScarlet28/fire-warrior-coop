# Puts back the fw.config.xml saved by set_test_config.ps1.
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$cfg = Join-Path $root 'fw.config.xml'
Copy-Item "$cfg.coop_backup" $cfg -Force
Write-Host "fw.config.xml restored from backup"
