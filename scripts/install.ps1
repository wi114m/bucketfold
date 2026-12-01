# Bucketfold per-user installer (no administrator rights needed).
#   powershell -ExecutionPolicy Bypass -File install.ps1 [-Autostart] [-AddToPath]
# Run it from the unpacked release folder. It copies the program to
# %LOCALAPPDATA%\Programs\Bucketfold, adds a Start menu shortcut and an entry in
# Settings > Apps (for uninstalling), and starts the tray app.
param([switch]$Autostart, [switch]$AddToPath)
$ErrorActionPreference = 'Stop'
$source = $PSScriptRoot
$target = Join-Path $env:LOCALAPPDATA 'Programs\Bucketfold'
# (Windows PowerShell 5.1 has no ?? operator; this script must run there.)
$version = Get-Content (Join-Path $source 'VERSION') -ErrorAction SilentlyContinue
if (-not $version) { $version = 'unknown' }

foreach ($f in 'bucketfold.exe', 'BucketfoldTray.exe') {
    if (-not (Test-Path (Join-Path $source $f))) { throw "$f not found next to install.ps1" }
}

# A running tray app holds its exe open: ask it to close (it disconnects cleanly on WM_CLOSE).
if (Get-Process BucketfoldTray -ErrorAction SilentlyContinue) {
    Write-Host 'Closing the running Bucketfold...'
    taskkill /IM BucketfoldTray.exe | Out-Null
    for ($i = 0; $i -lt 20 -and (Get-Process BucketfoldTray -ErrorAction SilentlyContinue); $i++) { Start-Sleep -Milliseconds 500 }
    Get-Process BucketfoldTray -ErrorAction SilentlyContinue | Stop-Process -Force
}

New-Item -ItemType Directory -Force $target | Out-Null
foreach ($f in 'bucketfold.exe', 'BucketfoldTray.exe', 'README.md', 'LICENSE', 'VERSION', 'uninstall.ps1') {
    $path = Join-Path $source $f
    if (Test-Path $path) { Copy-Item $path $target -Force }
}
$tray = Join-Path $target 'BucketfoldTray.exe'

# Start menu shortcut
$programs = [Environment]::GetFolderPath('Programs')
$shell = New-Object -ComObject WScript.Shell
$link = $shell.CreateShortcut((Join-Path $programs 'Bucketfold.lnk'))
$link.TargetPath = $tray
$link.WorkingDirectory = $target
$link.Description = 'S3-compatible buckets as folders in Explorer'
$link.Save()

# Settings > Apps entry
$uninstallKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\Bucketfold'
New-Item -Path $uninstallKey -Force | Out-Null
$props = @{
    DisplayName     = 'Bucketfold'
    DisplayVersion  = $version
    Publisher       = 'Bucketfold contributors'
    InstallLocation = $target
    DisplayIcon     = "$tray,0"
    UninstallString = "powershell.exe -NoProfile -ExecutionPolicy Bypass -File `"$target\uninstall.ps1`""
}
foreach ($k in $props.Keys) { Set-ItemProperty -Path $uninstallKey -Name $k -Value $props[$k] }
Set-ItemProperty -Path $uninstallKey -Name NoModify -Value 1 -Type DWord
Set-ItemProperty -Path $uninstallKey -Name NoRepair -Value 1 -Type DWord

if ($Autostart) {
    Set-ItemProperty -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' -Name 'Bucketfold' -Value "`"$tray`""
}
if ($AddToPath) {
    $userPath = [Environment]::GetEnvironmentVariable('Path', 'User')
    if (($userPath -split ';') -notcontains $target) {
        [Environment]::SetEnvironmentVariable('Path', ($userPath.TrimEnd(';') + ';' + $target).TrimStart(';'), 'User')
        Write-Host "Added $target to your PATH (open a new terminal to use 'bucketfold')."
    }
}

Start-Process $tray
Write-Host "Bucketfold $version installed to $target and started (look for the icon next to the clock)."
