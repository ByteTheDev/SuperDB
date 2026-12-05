# uninstall.ps1 - remove SuperDB installed by install.ps1.
#   powershell -ExecutionPolicy Bypass -File uninstall.ps1 [-KeepData]
# Removes the service (if present), the PATH entry, the .sdb association and the
# install folder. Your .sdb data files are kept unless you delete them yourself.
[CmdletBinding()]
param([switch]$KeepData)

$ErrorActionPreference = 'Continue'
$dest = Split-Path -Parent $MyInvocation.MyCommand.Path
$binDir = Join-Path $dest 'bin'

Write-Host '==> stopping and removing service'
& sc.exe stop SuperDB 2>$null | Out-Null
& sc.exe delete SuperDB 2>$null | Out-Null

Write-Host '==> removing from user PATH'
$userPath = [Environment]::GetEnvironmentVariable('Path', 'User')
if ($userPath) {
    $kept = $userPath.Split(';') | Where-Object { $_ -ne '' -and $_ -ne $binDir }
    [Environment]::SetEnvironmentVariable('Path', ($kept -join ';'), 'User')
}

if (Test-Path (Join-Path $binDir 'superdb.exe')) {
    Write-Host '==> removing .sdb association'
    & (Join-Path $binDir 'superdb.exe') assoc --uninstall 2>$null
}

Write-Host '==> deleting files'
# Can't delete the script we are running from inside the folder; do it after exit.
$cleanup = "Start-Sleep -Seconds 2; Remove-Item -Recurse -Force '$dest'"
if ($KeepData) { $cleanup = "Start-Sleep -Seconds 2; Remove-Item -Recurse -Force '$binDir'" }
Start-Process powershell -WindowStyle Hidden -ArgumentList '-NoProfile', '-Command', $cleanup
Write-Host 'SuperDB removed.'
