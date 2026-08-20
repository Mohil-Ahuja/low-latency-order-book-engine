<#
.SYNOPSIS
    Installs Ubuntu under WSL2 onto the D: drive instead of the default C: location.

.DESCRIPTION
    C: on this machine has very little free space, while the project and its
    market data live on D:. A WSL distro's VHDX grows to many gigabytes once a
    toolchain and a real ITCH capture are in it, so it must not go to C:.

    Two paths are attempted, in order:
      1. Native --location install (WSL 2.4.4+). Clean, no intermediate tarball.
      2. Install-then-relocate via export/unregister/import, for older WSL.

    Run from an elevated PowerShell after the machine has actually rebooted
    following the Windows optional-feature enable.
#>
[CmdletBinding()]
param(
    [string]$Distro   = 'Ubuntu-24.04',
    [string]$Target   = 'D:\WSL\Ubuntu',
    [string]$TempDir  = 'D:\WSL\_staging'
)

$ErrorActionPreference = 'Stop'

function Assert-Prerequisites {
    foreach ($svc in @('LxssManager', 'vmcompute')) {
        if (-not (Get-Service $svc -ErrorAction SilentlyContinue)) {
            throw "Service '$svc' does not exist. The Windows optional features are staged but the machine has not been rebooted. Restart Windows and re-run this script."
        }
    }
    Write-Host "[ok] WSL platform services are present." -ForegroundColor Green
}

function Get-WslVersionString {
    # wsl.exe emits UTF-16; decode explicitly or the string comparisons fail.
    $raw = & wsl.exe --version 2>&1 | Out-String
    return ($raw -replace "`0", '')
}

Assert-Prerequisites

New-Item -ItemType Directory -Force -Path $Target  | Out-Null
New-Item -ItemType Directory -Force -Path $TempDir | Out-Null

Write-Host "[..] Updating WSL to the latest version"
& wsl.exe --update
& wsl.exe --set-default-version 2

$existing = (& wsl.exe --list --quiet) -replace "`0", ''
if ($existing -match [regex]::Escape($Distro)) {
    throw "A distro named '$Distro' is already registered. Relocating an existing distro destroys its contents on unregister; handle that deliberately rather than through this script."
}

# --- Path 1: native --location -------------------------------------------
$supportsLocation = (Get-WslVersionString) -and
                    ((& wsl.exe --help 2>&1 | Out-String) -replace "`0", '') -match '--location'

if ($supportsLocation) {
    Write-Host "[..] Installing $Distro directly to $Target (--location supported)"
    & wsl.exe --install -d $Distro --location $Target --no-launch
    if ($LASTEXITCODE -eq 0) {
        Write-Host "[ok] Installed to $Target" -ForegroundColor Green
        Write-Host "Next: run 'wsl -d $Distro' once to create your Linux user account."
        return
    }
    Write-Warning "--location install failed (exit $LASTEXITCODE); falling back to export/import."
}

# --- Path 2: install, then relocate --------------------------------------
Write-Host "[..] Installing $Distro to the default location, then relocating"
& wsl.exe --install -d $Distro --no-launch
if ($LASTEXITCODE -ne 0) { throw "wsl --install failed with exit code $LASTEXITCODE" }

$tarball = Join-Path $TempDir "$Distro.tar"
Write-Host "[..] Exporting to $tarball"
& wsl.exe --export $Distro $tarball
if ($LASTEXITCODE -ne 0) { throw "wsl --export failed with exit code $LASTEXITCODE" }
if (-not (Test-Path $tarball) -or (Get-Item $tarball).Length -lt 1MB) {
    throw "Export produced no usable tarball. Refusing to unregister the distro, since that would destroy it with no backup."
}

# Only now is it safe to remove the C: copy: a verified tarball exists on D:.
Write-Host "[..] Unregistering the C: copy (verified backup exists at $tarball)"
& wsl.exe --unregister $Distro

Write-Host "[..] Importing into $Target"
& wsl.exe --import $Distro $Target $tarball --version 2
if ($LASTEXITCODE -ne 0) { throw "wsl --import failed with exit code $LASTEXITCODE. The tarball is still at $tarball." }

Write-Host "[ok] Relocated to $Target" -ForegroundColor Green
Write-Host "Tarball retained at $tarball - delete it once you have confirmed the distro boots."
Write-Host ""
Write-Host "NOTE: an imported distro boots as root and has no default user." -ForegroundColor Yellow
Write-Host "Create one, then set it as default in /etc/wsl.conf:"
Write-Host "    wsl -d $Distro -- bash -c 'adduser mohil && usermod -aG sudo mohil'"
Write-Host "    wsl -d $Distro -- bash -c 'printf \"[user]\ndefault=mohil\n\" >> /etc/wsl.conf'"
Write-Host "    wsl --terminate $Distro"
