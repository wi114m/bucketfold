# Bucketfold uninstaller (also run by Settings > Apps > Bucketfold > Uninstall).
#   powershell -ExecutionPolicy Bypass -File uninstall.ps1 [-Purge]
# Removes the program, its folder registrations (so no dead entries stay in Explorer's
# navigation pane), the shortcut, autostart and the Apps entry. With -Purge it also deletes the
# stored access keys, settings, sync state and logs. Nothing in your buckets is deleted, and your
# local Bucketfold folders are left in place (files in them that were never downloaded cannot be
# opened without Bucketfold).
param([switch]$Purge)
$ErrorActionPreference = 'Continue'
$target = Join-Path $env:LOCALAPPDATA 'Programs\Bucketfold'
$cli = Join-Path $target 'bucketfold.exe'

if (-not $Purge -and [Environment]::UserInteractive -and $Host.Name -eq 'ConsoleHost') {
    $answer = Read-Host 'Also delete stored keys, settings and sync state? [y/N]'
    $Purge = $answer -match '^(y|yes|т|так)$'
}

if (Get-Process BucketfoldTray -ErrorAction SilentlyContinue) {
    taskkill /IM BucketfoldTray.exe | Out-Null  # WM_CLOSE: disconnects cleanly
    for ($i = 0; $i -lt 20 -and (Get-Process BucketfoldTray -ErrorAction SilentlyContinue); $i++) { Start-Sleep -Milliseconds 500 }
    Get-Process BucketfoldTray -ErrorAction SilentlyContinue | Stop-Process -Force
}
Get-Process bucketfold -ErrorAction SilentlyContinue | Stop-Process -Force

if (Test-Path $cli) {
    if ($Purge) { & $cli uninstall --purge } else { & $cli uninstall }
}

Remove-Item (Join-Path ([Environment]::GetFolderPath('Programs')) 'Bucketfold.lnk') -ErrorAction SilentlyContinue
Remove-ItemProperty -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' -Name 'Bucketfold' -ErrorAction SilentlyContinue
Remove-Item 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\Bucketfold' -Recurse -ErrorAction SilentlyContinue
$userPath = [Environment]::GetEnvironmentVariable('Path', 'User')
if ($userPath) {
    $cleaned = ($userPath -split ';' | Where-Object { $_ -and $_ -ne $target }) -join ';'
    if ($cleaned -ne $userPath) { [Environment]::SetEnvironmentVariable('Path', $cleaned, 'User') }
}

# This script lives in $target: delete the folder from a separate process once we have exited.
Start-Process cmd.exe -ArgumentList "/c timeout /t 2 /nobreak >nul & rmdir /s /q `"$target`"" -WindowStyle Hidden
Write-Host 'Bucketfold was uninstalled.'
