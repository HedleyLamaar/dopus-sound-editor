<#
.SYNOPSIS
    Builds the distributable Windows 10/11 x64 Inno Setup installer for DOpus Sound Editor for Ableton.
.DESCRIPTION
    Reads the current version from version.json, optionally configures and builds
    dopus_ableton_viewer.dll and ableton_cli.exe, locates Inno Setup 6 (installing via
    winget if missing unless -NoAutoInstallInno is specified), compiles
    installer\DOpusAbletonSuite.iss, and prints the resulting installer SHA-256 hash.
#>
[CmdletBinding()]
param(
    [ValidateSet("x64-release", "x64-debug")]
    [string]$Preset = "x64-release",
    [switch]$SkipBuild,
    [switch]$NoAutoInstallInno
)

$ErrorActionPreference = "Stop"

$RepoRoot = Resolve-Path (Join-Path $PSScriptRoot "..")
$VersionFile = Join-Path $RepoRoot "version.json"
$IssPath = Join-Path $RepoRoot "installer\DOpusAbletonSuite.iss"
$BuildDir = Join-Path $env:LOCALAPPDATA "dopus-ableton-build\$Preset"
$DllPath = Join-Path $BuildDir "dopus_ableton_viewer.dll"
$CliPath = Join-Path $BuildDir "ableton_cli.exe"
$JsPath = Join-Path $RepoRoot "script_addin\AbletonSuite.js"
$LicensePath = Join-Path $RepoRoot "LICENSE.md"
$NoticesPath = Join-Path $RepoRoot "THIRD_PARTY_NOTICES.md"

if (-not (Test-Path $VersionFile)) {
    throw "version.json not found at '$VersionFile'."
}

$VersionJson = Get-Content -Path $VersionFile -Raw | ConvertFrom-Json
$AppVersion = [string]$VersionJson.version
if ([string]::IsNullOrWhiteSpace($AppVersion)) {
    throw "Missing 'version' field in '$VersionFile'."
}

Write-Host "==> Packaging DOpus Sound Editor for Ableton v$AppVersion (Windows x64)" -ForegroundColor Cyan

if (-not $SkipBuild) {
    Push-Location $RepoRoot
    try {
        Write-Host "==> Configuring CMake preset '$Preset'..." -ForegroundColor Cyan
        cmake --preset $Preset
        if ($LASTEXITCODE -ne 0) { throw "CMake configure failed (exit $LASTEXITCODE)." }
        Write-Host "==> Building dopus_ableton_viewer and ableton_cli..." -ForegroundColor Cyan
        cmake --build --preset $Preset --target dopus_ableton_viewer ableton_cli
        if ($LASTEXITCODE -ne 0) { throw "CMake build failed (exit $LASTEXITCODE)." }
    } finally {
        Pop-Location
    }
}

$RequiredFiles = @($IssPath, $DllPath, $CliPath, $JsPath, $LicensePath, $NoticesPath)
foreach ($req in $RequiredFiles) {
    if (-not (Test-Path $req)) {
        throw "Required file missing: '$req'."
    }
}

function Find-Iscc {
    $cmd = Get-Command "ISCC.exe" -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }

    $candidates = @(
        (Join-Path ${env:ProgramFiles(x86)} "Inno Setup 6\ISCC.exe"),
        (Join-Path $env:ProgramFiles "Inno Setup 6\ISCC.exe"),
        (Join-Path $env:LOCALAPPDATA "Programs\Inno Setup 6\ISCC.exe")
    )
    foreach ($c in $candidates) {
        if ($c -and (Test-Path $c)) {
            return $c
        }
    }
    return $null
}

$IsccPath = Find-Iscc
if (-not $IsccPath) {
    if ($NoAutoInstallInno) {
        throw "Inno Setup 6 (ISCC.exe) not found. Install it from https://jrsoftware.org/isdl.php or re-run without -NoAutoInstallInno."
    }
    $winget = Get-Command "winget.exe" -ErrorAction SilentlyContinue
    if (-not $winget) {
        throw "Inno Setup 6 (ISCC.exe) not found and winget is unavailable. Install Inno Setup 6 from https://jrsoftware.org/isdl.php."
    }
    Write-Host "==> Inno Setup 6 not found. Installing JRSoftware.InnoSetup via winget..." -ForegroundColor Yellow
    & $winget.Source install --id JRSoftware.InnoSetup -e --accept-package-agreements --accept-source-agreements
    if ($LASTEXITCODE -ne 0) {
        throw "winget failed to install Inno Setup 6 (exit $LASTEXITCODE)."
    }
    $IsccPath = Find-Iscc
    if (-not $IsccPath) {
        throw "Inno Setup 6 installed, but ISCC.exe could not be located. Restart your terminal and re-run."
    }
}

Write-Host "==> Using Inno Setup compiler: $IsccPath" -ForegroundColor Cyan

$DistDir = Join-Path $RepoRoot "dist"
if (-not (Test-Path $DistDir)) {
    New-Item -ItemType Directory -Path $DistDir -Force | Out-Null
}

& $IsccPath "/DMyAppVersion=$AppVersion" "/DBuildDir=$BuildDir" $IssPath
if ($LASTEXITCODE -ne 0) {
    throw "ISCC.exe failed (exit $LASTEXITCODE)."
}

$InstallerPath = Join-Path $DistDir "DOpusSoundEditorForAbleton-Setup-x64-v$AppVersion.exe"
if (-not (Test-Path $InstallerPath)) {
    throw "Expected installer not found at '$InstallerPath'."
}

$Item = Get-Item $InstallerPath
$Hash = (Get-FileHash -Path $InstallerPath -Algorithm SHA256).Hash

Write-Host ""
Write-Host "==> Installer built successfully!" -ForegroundColor Green
Write-Host ("    Path:   {0}" -f $Item.FullName)
Write-Host ("    Size:   {0:N2} MB ({1:N0} bytes)" -f ($Item.Length / 1MB), $Item.Length)
Write-Host ("    SHA256: {0}" -f $Hash)
Write-Host ""
Write-Host "Next steps to publish a GitHub Release:" -ForegroundColor Yellow
Write-Host "  1. Open https://github.com/HedleyLamaar/dopus-ableton-suite/releases/new"
Write-Host "  2. Create tag: v$AppVersion (target: main)"
Write-Host "  3. Attach: $($Item.FullName)"
Write-Host "  4. Include the SHA-256 above in release notes and publish."
Write-Host "  (Installed plugins will automatically display the yellow 'Update Available' banner.)"
