<#
.SYNOPSIS
    Build and install CFabric (cfabric.exe + libcfabric) natively on Windows using MSVC + Meson.

.PARAMETER Prefix
    Installation prefix directory. Defaults to "$env:LOCALAPPDATA\cfabric" (no admin required).

.PARAMETER BuildDir
    Meson build directory. Defaults to "build-win" inside the repository root.

.PARAMETER SkipTests
    Skip running `meson test` before installation.

.PARAMETER NoPath
    Do not modify the user's PATH environment variable.

.EXAMPLE
    .\tools\install_windows.ps1
    .\tools\install_windows.ps1 -Prefix "C:\Tools\cfabric"
#>
[CmdletBinding()]
param(
    [string]$Prefix = (Join-Path $env:LOCALAPPDATA "cfabric"),
    [string]$BuildDir = "",
    [switch]$SkipTests,
    [switch]$NoPath
)

$ErrorActionPreference = "Stop"

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
if (-not $BuildDir) {
    $BuildDir = Join-Path $RepoRoot "build-win"
}

function Find-Meson {
    $cmd = Get-Command meson -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    $candidates = @(
        "C:\Program Files\Meson\meson.exe",
        (Join-Path $env:LOCALAPPDATA "Programs\Meson\meson.exe")
    )
    foreach ($c in $candidates) {
        if (Test-Path $c) { return $c }
    }
    throw "Meson not found. Install it with: winget install --id mesonbuild.meson --exact"
}

$meson = Find-Meson
Write-Host "Using Meson: $meson (Meson auto-activates Visual Studio MSVC)" -ForegroundColor Cyan

Push-Location $RepoRoot
try {
    if (Test-Path (Join-Path $BuildDir "build.ninja")) {
        Write-Host "Reconfiguring Meson build in $BuildDir..." -ForegroundColor Cyan
        & $meson setup $BuildDir --reconfigure "--prefix=$Prefix" -Dcli=true
    } else {
        Write-Host "Configuring Meson build in $BuildDir..." -ForegroundColor Cyan
        & $meson setup $BuildDir "--prefix=$Prefix" -Dcli=true
    }
    if ($LASTEXITCODE -ne 0) { throw "meson setup failed with exit code $LASTEXITCODE" }

    Write-Host "Building CFabric..." -ForegroundColor Cyan
    & $meson compile -C $BuildDir
    if ($LASTEXITCODE -ne 0) { throw "meson compile failed with exit code $LASTEXITCODE" }

    if (-not $SkipTests) {
        Write-Host "Running Meson tests..." -ForegroundColor Cyan
        & $meson test -C $BuildDir --print-errorlogs
        if ($LASTEXITCODE -ne 0) { throw "meson test failed with exit code $LASTEXITCODE" }
    }

    Write-Host "Installing CFabric to $Prefix..." -ForegroundColor Cyan
    & $meson install -C $BuildDir
    if ($LASTEXITCODE -ne 0) { throw "meson install failed with exit code $LASTEXITCODE" }
} finally {
    Pop-Location
}

$binDir = Join-Path $Prefix "bin"
if (-not $NoPath) {
    $userPath = [Environment]::GetEnvironmentVariable("Path", "User")
    $entries = @()
    if ($userPath) { $entries = $userPath -split ';' | Where-Object { $_ } }
    if ($entries -notcontains $binDir) {
        $newPath = if ($userPath) { "$userPath;$binDir" } else { $binDir }
        [Environment]::SetEnvironmentVariable("Path", $newPath, "User")
        Write-Host "Added '$binDir' to your user PATH (open a new terminal to use 'cfabric' directly)." -ForegroundColor Green
    } else {
        Write-Host "'$binDir' is already in your user PATH." -ForegroundColor Green
    }
}

$exe = Join-Path $binDir "cfabric.exe"
if (Test-Path $exe) {
    Write-Host "`nInstalled successfully: $exe" -ForegroundColor Green
    & $exe --version
}
