# Generates the Bucketfold icons (PNG-compressed ICO frames) with System.Drawing.
#   powershell -ExecutionPolicy Bypass -File tools\make-icon.ps1
# Writes the app icon Bucketfold\bucketfold.ico and the tray state icons Tray\tray-*.ico.
param([string]$Root = (Join-Path $PSScriptRoot '..'))

Add-Type -AssemblyName System.Drawing

function New-Frame([int]$size, [string]$variant) {
    $bmp = New-Object System.Drawing.Bitmap $size, $size, ([System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
    $g.Clear([System.Drawing.Color]::Transparent)
    $s = $size / 256.0

    # Folder body with tab (blue, or grey when paused)
    if ($variant -eq 'paused') { $c1 = [System.Drawing.Color]::FromArgb(255, 156, 163, 175); $c2 = [System.Drawing.Color]::FromArgb(255, 107, 114, 128) }
    else { $c1 = [System.Drawing.Color]::FromArgb(255, 59, 130, 246); $c2 = [System.Drawing.Color]::FromArgb(255, 29, 78, 216) }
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
    $brush = New-Object System.Drawing.Drawing2D.LinearGradientBrush $rect, $c1, $c2, 90.0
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

    # State badge, bottom right
    if ($variant -ne 'normal') {
        $r = 62 * $s; $cx = 190 * $s; $cy = 190 * $s
        $badge = switch ($variant) {
            'sync'   { [System.Drawing.Color]::FromArgb(255, 22, 163, 74) }
            'paused' { [System.Drawing.Color]::FromArgb(255, 75, 85, 99) }
            'error'  { [System.Drawing.Color]::FromArgb(255, 220, 38, 38) }
        }
        $g.FillEllipse((New-Object System.Drawing.SolidBrush $badge), ($cx - $r), ($cy - $r), (2 * $r), (2 * $r))
        $g.DrawEllipse((New-Object System.Drawing.Pen ([System.Drawing.Color]::White), ([Math]::Max(1, 8*$s))), ($cx - $r), ($cy - $r), (2 * $r), (2 * $r))
        $w = [Math]::Max(1.5, 14 * $s)
        $pen = New-Object System.Drawing.Pen ([System.Drawing.Color]::White), $w
        switch ($variant) {
            'sync' {
                # circular arrow
                $a = 30 * $s
                $g.DrawArc($pen, ($cx - $a), ($cy - $a), (2 * $a), (2 * $a), 200, 270)
                $tip = New-Object System.Drawing.Drawing2D.GraphicsPath
                $tip.AddLines([System.Drawing.PointF[]]@(
                    (New-Object System.Drawing.PointF ($cx - $a - 14*$s), ($cy - 6*$s)),
                    (New-Object System.Drawing.PointF ($cx - $a + 14*$s), ($cy - 6*$s)),
                    (New-Object System.Drawing.PointF ($cx - $a), ($cy + 14*$s))))
                $tip.CloseFigure(); $g.FillPath($white, $tip)
            }
            'paused' {
                $g.FillRectangle($white, ($cx - 22*$s), ($cy - 28*$s), (14*$s), (56*$s))
                $g.FillRectangle($white, ($cx + 8*$s), ($cy - 28*$s), (14*$s), (56*$s))
            }
            'error' {
                $g.FillRectangle($white, ($cx - 8*$s), ($cy - 34*$s), (16*$s), (42*$s))
                $g.FillEllipse($white, ($cx - 9*$s), ($cy + 16*$s), (18*$s), (18*$s))
            }
        }
    }
    $g.Dispose()

    $ms = New-Object System.IO.MemoryStream
    $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
    return ,$ms.ToArray()
}

function Write-Icon([string]$path, [int[]]$sizes, [string]$variant) {
    $frames = @($sizes | ForEach-Object { ,(New-Frame $_ $variant) })
    $fs = [System.IO.File]::Create($path)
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
    Write-Host "Wrote $path"
}

$root = (Resolve-Path $Root).Path
Write-Icon (Join-Path $root 'Bucketfold\bucketfold.ico') @(16, 24, 32, 48, 64, 256) 'normal'
New-Item -ItemType Directory -Force (Join-Path $root 'Tray') | Out-Null
foreach ($v in 'normal', 'sync', 'paused', 'error') {
    Write-Icon (Join-Path $root "Tray\tray-$v.ico") @(16, 20, 24, 32, 40, 48, 64, 256) $v
}
