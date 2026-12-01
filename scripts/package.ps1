# Builds the release zip from an existing Release build:
#   msbuild Bucketfold.sln /m /p:Configuration=Release /p:Platform=x64
#   powershell -ExecutionPolicy Bypass -File scripts\package.ps1
# Output: dist\Bucketfold-<version>-win-x64.zip (+ .sha256)
$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot -Parent
$bin = Join-Path $repo 'build\x64\Release'
$versionHeader = Get-Content (Join-Path $repo 'src\common\version.h') -Raw
if ($versionHeader -notmatch 'kVersion = "([^"]+)"') { throw 'version not found in src\common\version.h' }
$version = $Matches[1]

$name = "Bucketfold-$version-win-x64"
$stage = Join-Path $repo "dist\$name"
Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $stage | Out-Null
foreach ($f in 'bucketfold.exe', 'BucketfoldTray.exe') { Copy-Item (Join-Path $bin $f) $stage }
Copy-Item (Join-Path $repo 'README.md'), (Join-Path $repo 'LICENSE') $stage
Copy-Item (Join-Path $PSScriptRoot 'install.ps1'), (Join-Path $PSScriptRoot 'uninstall.ps1') $stage
Set-Content -Path (Join-Path $stage 'VERSION') -Value $version -NoNewline -Encoding ascii

$zip = Join-Path $repo "dist\$name.zip"
Remove-Item $zip -ErrorAction SilentlyContinue
Compress-Archive -Path "$stage\*" -DestinationPath $zip
$hash = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()
Set-Content -Path "$zip.sha256" -Value "$hash  $name.zip" -Encoding ascii
Write-Host "Wrote $zip"
Write-Host "SHA-256 $hash"
