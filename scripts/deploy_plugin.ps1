<#
.SYNOPSIS
    Builds and deploys dopus_ableton_viewer.dll into Directory Opus 13's Viewers directory.
.DESCRIPTION
    Directory Opus 13 loads native C++ Viewer Plugin DLLs from its installation folder
    (C:\Program Files\GPSoftware\Directory Opus\Viewers\), which requires Administrator
    privileges. This script builds the DLL (unless -SkipBuild is passed), closes Directory
    Opus cleanly via dopusrt.exe, elevates via UAC if needed to copy the DLL, and relaunches
    Directory Opus non-elevated so drag-and-drop to Ableton Live 12 works normally.
#>
[CmdletBinding()]
param(
    [ValidateSet("x64-release", "x64-debug")]
    [string]$Preset = "x64-release",
    [switch]$SkipBuild,
    [switch]$NoRelaunch,
    [string]$DOpusDir = "C:\Program Files\GPSoftware\Directory Opus",
    [string]$LogFile = ""
)

$ErrorActionPreference = "Stop"

$IsElevatedChild = ($LogFile -ne "")
if ($IsElevatedChild) {
    Start-Transcript -Path $LogFile -Force | Out-Null
}

try {
    $RepoRoot = Resolve-Path (Join-Path $PSScriptRoot "..")
    $BuildDir = Join-Path $env:LOCALAPPDATA "dopus-ableton-build\$Preset"
    $DllPath  = Join-Path $BuildDir "dopus_ableton_viewer.dll"
    $CliPath  = Join-Path $BuildDir "ableton_cli.exe"
    $AddInDir = Join-Path $env:APPDATA "GPSoftware\Directory Opus\Script AddIns"
    $CliDest  = Join-Path $AddInDir "bin"
    $JsSrc    = Join-Path $RepoRoot "script_addin\AbletonSuite.js"
    $DestDir  = Join-Path $DOpusDir "Viewers"
    $DestDll  = Join-Path $DestDir "dopus_ableton_viewer.dll"
    $DOpusExe = Join-Path $DOpusDir "dopus.exe"
    $DOpusRt  = Join-Path $DOpusDir "dopusrt.exe"

    if (-not $SkipBuild) {
        Write-Host "==> Configuring CMake preset '$Preset'..." -ForegroundColor Cyan
        cmake --preset $Preset
        if ($LASTEXITCODE -ne 0) { throw "CMake configure failed (exit $LASTEXITCODE)." }
        Write-Host "==> Building dopus_ableton_viewer and ableton_cli..." -ForegroundColor Cyan
        cmake --build --preset $Preset --target dopus_ableton_viewer ableton_cli
        if ($LASTEXITCODE -ne 0) { throw "CMake build failed (exit $LASTEXITCODE)." }
    }

    if (-not (Test-Path $DllPath)) {
        throw "Built DLL not found at '$DllPath'. Ensure 'viewer plugins.h' is in third_party\dopus_sdk\ and build succeeded."
    }

    $srcInfo = Get-Item $DllPath
    Write-Host ("==> Built DLL: {0} ({1:N0} bytes, modified {2})" -f $srcInfo.FullName, $srcInfo.Length, $srcInfo.LastWriteTime) -ForegroundColor Cyan

    if (-not $IsElevatedChild) {
        # Deploy ableton_cli.exe and AbletonSuite.js into the user's Script AddIns directory (no admin required)
        if (-not (Test-Path $AddInDir)) {
            New-Item -ItemType Directory -Path $AddInDir -Force | Out-Null
        }
        if (Test-Path $JsSrc) {
            Copy-Item -Path $JsSrc -Destination (Join-Path $AddInDir "AbletonSuite.js") -Force
            Write-Host "==> Deployed Script Add-in to '$AddInDir\AbletonSuite.js'" -ForegroundColor Green
        }
        if (Test-Path $CliPath) {
            if (-not (Test-Path $CliDest)) {
                New-Item -ItemType Directory -Path $CliDest -Force | Out-Null
            }
            Copy-Item -Path $CliPath -Destination (Join-Path $CliDest "ableton_cli.exe") -Force
            Write-Host "==> Deployed CLI helper to '$CliDest\ableton_cli.exe'" -ForegroundColor Green
        }

        # Clean up any stale copy from %AppData%\GPSoftware\Directory Opus\Viewers\
        $OldAppDataDll = Join-Path $env:APPDATA "GPSoftware\Directory Opus\Viewers\dopus_ableton_viewer.dll"
        if (Test-Path $OldAppDataDll) {
            Remove-Item -Path $OldAppDataDll -Force -ErrorAction SilentlyContinue
        }
    }

    # Check for Administrator privileges needed to write into Program Files\GPSoftware\Directory Opus\Viewers
    $principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
    $isAdmin = $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)

    if (-not $isAdmin) {
        $tempLog = Join-Path $env:TEMP ("dopus_ableton_deploy_{0}.log" -f (Get-Date -Format "yyyyMMdd_HHmmss"))
        Write-Host "==> Requesting Administrator privileges (UAC) to copy DLL into '$DestDir'..." -ForegroundColor Yellow
        $argList = @(
            "-NoProfile",
            "-ExecutionPolicy", "Bypass",
            "-File", "`"$PSCommandPath`"",
            "-Preset", $Preset,
            "-SkipBuild",
            "-DOpusDir", "`"$DOpusDir`"",
            "-LogFile", "`"$tempLog`""
        )
        if ($NoRelaunch) {
            $argList += "-NoRelaunch"
        }
        $proc = Start-Process -FilePath "powershell.exe" -ArgumentList $argList -Verb RunAs -Wait -PassThru
        if (Test-Path $tempLog) {
            Write-Host "--- Elevated deploy output ---" -ForegroundColor DarkGray
            Get-Content $tempLog | Write-Host
            Write-Host "------------------------------" -ForegroundColor DarkGray
            Remove-Item -Path $tempLog -Force -ErrorAction SilentlyContinue
        }
        if ($proc.ExitCode -ne 0) {
            throw "Elevated DLL copy failed with exit code $($proc.ExitCode)."
        }
        if (Test-Path $DestDll) {
            $dstInfo = Get-Item $DestDll
            Write-Host ("==> Verified deployed DLL: {0} ({1:N0} bytes, modified {2})" -f $dstInfo.FullName, $dstInfo.Length, $dstInfo.LastWriteTime) -ForegroundColor Green
        }
        exit 0
    }

    $opusProc = Get-Process -Name "dopus" -ErrorAction SilentlyContinue
    if ($opusProc) {
        Write-Host "==> Closing Directory Opus to release DLL handle..." -ForegroundColor Yellow
        if (Test-Path $DOpusRt) {
            & $DOpusRt /cmd Close Program
        }
        $waited = 0
        while ((Get-Process -Name "dopus" -ErrorAction SilentlyContinue) -and $waited -lt 40) {
            Start-Sleep -Milliseconds 250
            $waited++
        }
        if (Get-Process -Name "dopus" -ErrorAction SilentlyContinue) {
            throw "Directory Opus did not exit cleanly within 10 seconds. Exit Opus manually (File -> Exit Directory Opus) and re-run."
        }
    }

    if (-not (Test-Path $DestDir)) {
        New-Item -ItemType Directory -Path $DestDir -Force | Out-Null
    }

    Copy-Item -Path $DllPath -Destination $DestDll -Force
    $dstInfo = Get-Item $DestDll
    Write-Host ("==> Deployed to '{0}' ({1:N0} bytes, modified {2})" -f $dstInfo.FullName, $dstInfo.Length, $dstInfo.LastWriteTime) -ForegroundColor Green

    if (-not $NoRelaunch) {
        Write-Host "==> Relaunching Directory Opus (non-elevated)..." -ForegroundColor Cyan
        if (Test-Path $DOpusRt) {
            # dopusrt.exe starts Directory Opus non-elevated even when invoked from an elevated shell.
            & $DOpusRt /cmd Go NEW
        } elseif (Test-Path $DOpusExe) {
            Start-Process -FilePath "explorer.exe" -ArgumentList "`"$DOpusExe`""
        }
    }
} finally {
    if ($IsElevatedChild) {
        Stop-Transcript | Out-Null
    }
}
