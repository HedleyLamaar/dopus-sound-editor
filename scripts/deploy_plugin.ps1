<#
.SYNOPSIS
    Builds and deploys dopus_ableton_viewer.dll into Directory Opus 13's user Viewers directory.
.DESCRIPTION
    Gracefully closes Directory Opus via dopusrt.exe so dopus.exe releases the loaded DLL lock,
    copies the freshly built DLL to %AppData%\GPSoftware\Directory Opus\Viewers\, and relaunches Opus.
#>
[CmdletBinding()]
param(
    [ValidateSet("x64-release", "x64-debug")]
    [string]$Preset = "x64-release",
    [switch]$SkipBuild,
    [switch]$NoRelaunch
)

$ErrorActionPreference = "Stop"

$RepoRoot = Resolve-Path (Join-Path $PSScriptRoot "..")
$BuildDir = Join-Path $RepoRoot "out\build\$Preset"
$DllPath  = Join-Path $BuildDir "dopus_ableton_viewer.dll"
$DestDir  = Join-Path $env:APPDATA "GPSoftware\Directory Opus\Viewers"
$DOpusExe = "C:\Program Files\GPSoftware\Directory Opus\dopus.exe"
$DOpusRt  = "C:\Program Files\GPSoftware\Directory Opus\dopusrt.exe"

if (-not $SkipBuild) {
    Write-Host "==> Configuring CMake preset '$Preset'..." -ForegroundColor Cyan
    cmake --preset $Preset
    Write-Host "==> Building dopus_ableton_viewer..." -ForegroundColor Cyan
    cmake --build --preset $Preset --target dopus_ableton_viewer
}

if (-not (Test-Path $DllPath)) {
    throw "Built DLL not found at '$DllPath'. Ensure 'viewer plugins.h' is in third_party\dopus_sdk\ and build succeeded."
}

$opusProc = Get-Process -Name "dopus" -ErrorAction SilentlyContinue
if ($opusProc) {
    Write-Host "==> Closing Directory Opus to release DLL handle..." -ForegroundColor Yellow
    if (Test-Path $DOpusRt) {
        & $DOpusRt /cmd Close Program
    }
    $waited = 0
    while ((Get-Process -Name "dopus" -ErrorAction SilentlyContinue) -and $waited -lt 20) {
        Start-Sleep -Milliseconds 250
        $waited++
    }
    if (Get-Process -Name "dopus" -ErrorAction SilentlyContinue) {
        throw "Directory Opus did not exit cleanly within 5 seconds. Exit Opus manually (File -> Exit Directory Opus) and re-run."
    }
}

if (-not (Test-Path $DestDir)) {
    New-Item -ItemType Directory -Path $DestDir -Force | Out-Null
}

Copy-Item -Path $DllPath -Destination (Join-Path $DestDir "dopus_ableton_viewer.dll") -Force
Write-Host "==> Deployed to '$DestDir\dopus_ableton_viewer.dll'" -ForegroundColor Green

if (-not $NoRelaunch -and (Test-Path $DOpusExe)) {
    Write-Host "==> Relaunching Directory Opus..." -ForegroundColor Cyan
    Start-Process -FilePath $DOpusExe
}
