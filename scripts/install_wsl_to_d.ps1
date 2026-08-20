# Installs Ubuntu under WSL2 onto D:, never touching C:.
#
# Why: C: has ~19 GB free. Ubuntu plus the toolchain is ~8 GB, and one real
# NASDAQ TotalView-ITCH sample day is 5-12 GB uncompressed. The default
# install location would run the system drive out of space partway through
# the project.
#
# Requires: Windows features already enabled AND a completed reboot.
# WSL 2.4.4+ supports --location, so no export/import round trip is needed.

$ErrorActionPreference = 'Stop'
$Root = 'D:\WSL'
$Distro = 'Ubuntu-24.04'

foreach ($s in @('LxssManager', 'vmcompute')) {
    if (-not (Get-Service $s -ErrorAction SilentlyContinue)) {
        throw "$s service missing. The optional features are not active yet -- reboot first."
    }
}

New-Item -ItemType Directory -Force -Path $Root | Out-Null

Write-Host '==> Updating the WSL runtime'
wsl --update

Write-Host "==> Installing $Distro into $Root"
wsl --install --distribution $Distro --location "$Root\$Distro" --no-launch

Write-Host @"

Done. Now launch it once to create your Linux user account:

    wsl -d $Distro

Then, inside the distro, verify it really landed on D: -- the VHDX should be
under $Root, not under %LOCALAPPDATA%\Packages.
"@
