#!/usr/bin/env pwsh
# Attaches the ESP-IDF serial monitor to the c_project firmware running on an
# ESP32-S3 over USB, without building or flashing anything. Exit with Ctrl+].
#
# By default it attaches WITHOUT resetting the board (--no-reset): opening
# the port normally toggles DTR/RTS, which reboots the ESP32. Pass -Reset to
# reboot on attach and watch it boot from the start -- or press Ctrl+T then
# Ctrl+R at any point while monitoring.
#
# To flash and then monitor in one go, use .\flash_c.ps1 -Monitor instead.
#
# Usage:
#   .\monitor_c.ps1               # COM3, no reset
#   .\monitor_c.ps1 COM5          # another port
#   .\monitor_c.ps1 -Reset        # reboot on attach
$ErrorActionPreference = 'Stop'

$cProjectDir = Join-Path $PSScriptRoot 'c_project'
if (-not (Test-Path $cProjectDir)) {
    Write-Error "c_project directory not found at $cProjectDir"
    exit 1
}

$port = $null
$reset = $false
foreach ($a in $args) {
    if ($a -eq '-Reset') { $reset = $true }
    elseif (-not $port) { $port = $a }
}
if (-not $port) { $port = 'COM3' }

# Locate and dot-source the ESP-IDF PowerShell environment (adds idf.py etc.
# to PATH for this process only). As with flash_c.ps1, don't run this from
# git-bash -- see the note there.
$idfProfileCandidates = @(
    'C:\Espressif\tools\Microsoft.v6.0.2.PowerShell_profile.ps1'
)
$idfProfile = $idfProfileCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $idfProfile) {
    Write-Error "Could not find the ESP-IDF PowerShell profile script. Expected one of: $($idfProfileCandidates -join ', ')"
    exit 1
}
. $idfProfile

# The monitor decodes crash backtraces using the ELF in c_project/build, so
# it needs to run from the project directory (and a build to have happened).
Push-Location $cProjectDir
try {
    $monitorArgs = @('-p', $port, 'monitor')
    if (-not $reset) { $monitorArgs += '--no-reset' }
    $mode = if ($reset) { 'resetting the board' } else { 'without resetting' }
    Write-Output "Monitoring ${port}, $mode (Ctrl+] to exit, Ctrl+T Ctrl+R to reset the board)..."
    idf.py @monitorArgs
}
finally {
    Pop-Location
}
