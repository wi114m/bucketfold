# Generates Bucketfold\bucketfold.ico (16-256 px, PNG-compressed frames) with System.Drawing.
# Usage: powershell -ExecutionPolicy Bypass -File tools\make-icon.ps1
param([string]$Out = (Join-Path $PSScriptRoot '..\Bucketfold\bucketfold.ico'))

Add-Type -AssemblyName System.Drawing

function New-Frame([int]$size) {
    $bmp = New-Object System.Drawing.Bitmap $size, $size, ([System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
    $g.Clear([System.Drawing.Color]::Transparent)
    $s = $size / 256.0

    # Folder body with tab (blue gradient)
    $tab = New-Object System.Drawing.Drawing2D.GraphicsPath
    $tab.AddLines([System.Drawing.PointF[]]@(
        (New-Object System.Drawing.PointF (16*$s), (52*$s)),
        (New-Object System.Drawing.PointF (100*$s), (52*$s)),
        (New-Object System.Drawing.PointF (124*$s), (76*$s)),
        (New-Object System.Drawing.PointF (240*$s), (76*$s)),
        (New-Object System.Drawing.PointF (240*$s), (220*$s)),
        (New-Object System.Drawing.PointF (16*$s), (220*$s))))
    $tab.CloseFigure()
    $rect = New-Object System.Drawing.RectangleF (16*$s), (52*$s), (224*$s), (168*$s)
    $brush = New-Object System.Drawing.Drawing2D.LinearGradientBrush $rect,
        ([System.Drawing.Color]::FromArgb(255, 59, 130, 246)), ([System.Drawing.Color]::FromArgb(255, 29, 78, 216)), 90.0
    $g.FillPath($brush, $tab)

    # Bucket (white trapezoid with a rim and a handle)
    $white = New-Object System.Drawing.SolidBrush ([System.Drawing.Color]::White)
    $bucket = New-Object System.Drawing.Drawing2D.GraphicsPath
    $bucket.AddLines([System.Drawing.PointF[]]@(
        (New-Object System.Drawing.PointF (78*$s), (112*$s)),
        (New-Object System.Drawing.PointF (178*$s), (112*$s)),
        (New-Object System.Drawing.PointF (164*$s), (196*$s)),
        (New-Object System.Drawing.PointF (92*$s), (196*$s))))
    $bucket.CloseFigure()
    $g.FillPath($white, $bucket)
    $g.FillRectangle($white, (70*$s), (100*$s), (116*$s), (16*$s))
    if ($size -ge 32) {
        $pen = New-Object System.Drawing.Pen ([System.Drawing.Color]::White), ([Math]::Max(1.5, 10*$s))
        $g.DrawArc($pen, (88*$s), (84*$s), (80*$s), (40*$s), 180, 180)
    }
    $g.Dispose()

    $ms = New-Object System.IO.MemoryStream
    $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
    return ,$ms.ToArray()
}

$sizes = 16, 24, 32, 48, 64, 256
$frames = @($sizes | ForEach-Object { ,(New-Frame $_) })

$fs = [System.IO.File]::Create((Resolve-Path -LiteralPath (Split-Path $Out)).Path + '\' + (Split-Path $Out -Leaf))
$w = New-Object System.IO.BinaryWriter $fs
$w.Write([UInt16]0); $w.Write([UInt16]1); $w.Write([UInt16]$sizes.Count)   # ICONDIR
$offset = 6 + 16 * $sizes.Count
for ($i = 0; $i -lt $sizes.Count; $i++) {                                    # ICONDIRENTRY
    $dim = if ($sizes[$i] -ge 256) { 0 } else { $sizes[$i] }
    $w.Write([byte]$dim); $w.Write([byte]$dim); $w.Write([byte]0); $w.Write([byte]0)
    $w.Write([UInt16]1); $w.Write([UInt16]32)
    $w.Write([UInt32]$frames[$i].Length); $w.Write([UInt32]$offset)
    $offset += $frames[$i].Length
}
foreach ($f in $frames) { $w.Write($f) }
$w.Close()
Write-Host "Wrote $Out"
