# install.ps1 - install SuperDB on this machine (Windows).
#
#   powershell -ExecutionPolicy Bypass -File tools\install.ps1 [-Build] [-Service] [-NoAssoc] [-Dest DIR]
#
#   -Build     run build.bat first (needs MSYS2 ucrt64 gcc on PATH)
#   -Service   also register + start the "SuperDB" Windows service (needs Administrator)
#   -NoAssoc   skip the .sdb file association
#   -Dest      install folder (default: %LOCALAPPDATA%\Programs\SuperDB), per-user, no admin needed
#
# Result: superdb.exe, superdb-server.exe, superdb-cli.exe copied to DIR\bin,
# DIR\bin added to your user PATH, uninstall.ps1 written to DIR.
[CmdletBinding()]
param(
    [switch]$Build,
    [switch]$Service,
    [switch]$NoAssoc,
    [string]$Dest = (Join-Path $env:LOCALAPPDATA 'Programs\SuperDB')
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

if ($Build) {
    Write-Host '==> building'
    & cmd /c build.bat
    if ($LASTEXITCODE -ne 0) { throw 'build failed' }
}

$bins = @('superdb.exe', 'superdb-server.exe', 'superdb-cli.exe')
foreach ($b in $bins) {
    if (-not (Test-Path (Join-Path 'bin' $b))) { throw "missing bin\$b - run with -Build or run build.bat first" }
}

$binDir = Join-Path $Dest 'bin'
Write-Host "==> installing to $Dest"
New-Item -ItemType Directory -Force -Path $binDir | Out-Null
foreach ($b in $bins) { Copy-Item -Force (Join-Path 'bin' $b) $binDir }

# Copy the uninstaller next to the binaries so it works without the repo.
Copy-Item -Force (Join-Path $PSScriptRoot 'uninstall.ps1') $Dest

Write-Host '==> adding to user PATH'
$userPath = [Environment]::GetEnvironmentVariable('Path', 'User')
$parts = @()
if ($userPath) { $parts = $userPath.Split(';') | Where-Object { $_ -ne '' } }
if ($parts -notcontains $binDir) {
    $newPath = (@($parts) + $binDir) -join ';'
    [Environment]::SetEnvironmentVariable('Path', $newPath, 'User')
    Write-Host '    added (open a new terminal to pick it up)'
} else {
    Write-Host '    already present'
}
$env:Path = "$env:Path;$binDir"

if (-not $NoAssoc) {
    Write-Host '==> associating .sdb'
    & (Join-Path $binDir 'superdb.exe') assoc
}

if ($Service) {
    Write-Host '==> registering service'
    $svcDb = Join-Path $Dest 'data\superdb.sdb'
    New-Item -ItemType Directory -Force -Path (Split-Path $svcDb) | Out-Null
    Push-Location $Dest
    try {
        & (Join-Path $binDir 'superdb.exe') --db $svcDb service install
        if ($LASTEXITCODE -ne 0) { throw 'service install failed (run as Administrator)' }
        & (Join-Path $binDir 'superdb.exe') service start
    } finally { Pop-Location }
}

Write-Host ''
Write-Host 'SuperDB installed. Try:  superdb doctor'
Write-Host "Uninstall later:       powershell -File `"$Dest\uninstall.ps1`""
