#requires -Version 5.1
# Generates Ora release artwork with native .NET (System.Drawing) only.
# Mark: thick white circular speech-bubble O with a short bottom-left tail and a
# large negative-space opening. Transparent at 25 px; white on a blue badge at
# 128/80/144 px. Run: powershell.exe -NoProfile -File tools/gen-icon.ps1
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing

$repoRoot = Split-Path -Parent $PSScriptRoot
$appDir = Join-Path $repoRoot 'app'
$storeDir = Join-Path $repoRoot 'dist\store'

# Design units: outer radius 9.6, inner opening radius 4.7, tail inside the
# lower-left quadrant of the outer circle. Total mark box is 19.2 units.
$script:MarkOuterRadius = 9.6
$script:MarkInnerRadius = 4.7
$script:MarkBox = 19.2
$script:TailStartAngle = 147.5
$script:TailSweep = 335.0
$script:TailTipX = -8.94
$script:TailTipY = 8.94

function New-MarkPath {
    param([single]$centerX, [single]$centerY, [single]$scale)
    $rOuter = [single]($script:MarkOuterRadius * $scale)
    $rInner = [single]($script:MarkInnerRadius * $scale)

    $path = [System.Drawing.Drawing2D.GraphicsPath]::new()
    $path.FillMode = [System.Drawing.Drawing2D.FillMode]::Alternate

    $outerRect = [System.Drawing.RectangleF]::new(
        [single]($centerX - $rOuter),
        [single]($centerY - $rOuter),
        [single](2.0 * $rOuter),
        [single](2.0 * $rOuter))
    $innerRect = [System.Drawing.RectangleF]::new(
        [single]($centerX - $rInner),
        [single]($centerY - $rInner),
        [single](2.0 * $rInner),
        [single](2.0 * $rInner))

    $startRad = $script:TailStartAngle * [Math]::PI / 180.0
    $endRad = ($script:TailStartAngle + $script:TailSweep) * [Math]::PI / 180.0
    $p1 = [System.Drawing.PointF]::new(
        [single]($centerX + $rOuter * [Math]::Cos($startRad)),
        [single]($centerY + $rOuter * [Math]::Sin($startRad)))
    $p2 = [System.Drawing.PointF]::new(
        [single]($centerX + $rOuter * [Math]::Cos($endRad)),
        [single]($centerY + $rOuter * [Math]::Sin($endRad)))
    $tip = [System.Drawing.PointF]::new(
        [single]($centerX + $script:TailTipX * $scale),
        [single]($centerY + $script:TailTipY * $scale))

    # Arc runs from the tail's upper-left lip around the long way to its lower
    # lip; the two lines close the short bottom-left tail.
    $path.AddArc($outerRect, [single]$script:TailStartAngle, [single]$script:TailSweep)
    $path.AddLine($p2, $tip)
    $path.AddLine($tip, $p1)
    $path.CloseFigure()
    $path.AddEllipse($innerRect)
    return $path
}

function New-RoundedRectPath {
    param([single]$x, [single]$y, [single]$width, [single]$height, [single]$radius)
    $d = [single](2.0 * $radius)
    $path = [System.Drawing.Drawing2D.GraphicsPath]::new()
    $path.AddArc($x, $y, $d, $d, 180.0, 90.0)
    $path.AddArc([single]($x + $width - $d), $y, $d, $d, 270.0, 90.0)
    $path.AddArc([single]($x + $width - $d), [single]($y + $height - $d), $d, $d, 0.0, 90.0)
    $path.AddArc($x, [single]($y + $height - $d), $d, $d, 90.0, 90.0)
    $path.CloseFigure()
    return $path
}

function New-TransparentBitmap {
    param([int]$width, [int]$height)
    $bitmap = [System.Drawing.Bitmap]::new(
        $width, $height, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $graphics = [System.Drawing.Graphics]::FromImage($bitmap)
    $graphics.Clear([System.Drawing.Color]::Transparent)
    $graphics.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
    $graphics.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
    $graphics.CompositingQuality = [System.Drawing.Drawing2D.CompositingQuality]::HighQuality
    return @{ Bitmap = $bitmap; Graphics = $graphics }
}

function Add-Mark {
    param([System.Drawing.Graphics]$graphics, [single]$size, [System.Drawing.Color]$color)
    $scale = [single]($size * 0.76 / $script:MarkBox)
    $path = New-MarkPath ([single]($size / 2.0)) ([single]($size / 2.0)) $scale
    $brush = [System.Drawing.SolidBrush]::new($color)
    try {
        $graphics.FillPath($brush, $path)
    } finally {
        $brush.Dispose()
        $path.Dispose()
    }
}

function Save-WatchIcon25 {
    param([string]$path)
    $surface = New-TransparentBitmap 25 25
    $bitmap = $surface.Bitmap
    $graphics = $surface.Graphics
    try {
        Add-Mark $graphics ([single]25) ([System.Drawing.Color]::White)
        $graphics.Dispose()
        $graphics = $null
        $bitmap.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
    } finally {
        if ($graphics) { $graphics.Dispose() }
        $bitmap.Dispose()
    }
}

function Save-BadgeIcon {
    param([string]$path, [int]$size)
    $surface = New-TransparentBitmap $size $size
    $bitmap = $surface.Bitmap
    $graphics = $surface.Graphics
    try {
        $badge = New-RoundedRectPath 0 0 ([single]$size) ([single]$size) ([single]($size * 0.22))
        $blue = [System.Drawing.SolidBrush]::new([System.Drawing.Color]::FromArgb(11, 79, 209))
        try {
            $graphics.FillPath($blue, $badge)
            $badge.Dispose()
            $badge = $null
            Add-Mark $graphics ([single]$size) ([System.Drawing.Color]::White)
        } finally {
            if ($badge) { $badge.Dispose() }
            $blue.Dispose()
        }
        $graphics.Dispose()
        $graphics = $null
        $bitmap.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
    } finally {
        if ($graphics) { $graphics.Dispose() }
        $bitmap.Dispose()
    }
}

function Add-Text {
    param(
        [System.Drawing.Graphics]$graphics,
        [string]$text,
        [string]$familyName,
        [single]$sizePx,
        [System.Drawing.FontStyle]$style,
        [single]$x,
        [single]$y,
        [System.Drawing.Color]$color)
    $family = [System.Drawing.FontFamily]::new($familyName)
    $path = [System.Drawing.Drawing2D.GraphicsPath]::new()
    $brush = [System.Drawing.SolidBrush]::new($color)
    try {
        $path.AddString(
            $text, $family, [int]$style, $sizePx,
            [System.Drawing.PointF]::new(0, 0),
            [System.Drawing.StringFormat]::GenericTypographic)
        $bounds = $path.GetBounds()
        $offsetX = [single]($x - $bounds.X)
        $offsetY = [single]($y - $bounds.Y)
        if (($offsetX -ne 0) -or ($offsetY -ne 0)) {
            $matrix = [System.Drawing.Drawing2D.Matrix]::new()
            try {
                $matrix.Translate($offsetX, $offsetY)
                $path.Transform($matrix)
            } finally {
                $matrix.Dispose()
            }
        }
        $graphics.FillPath($brush, $path)
    } finally {
        $brush.Dispose()
        $path.Dispose()
        $family.Dispose()
    }
}

function Get-InkSize {
    param([string]$text, [string]$familyName, [single]$sizePx, [System.Drawing.FontStyle]$style)
    $family = [System.Drawing.FontFamily]::new($familyName)
    $path = [System.Drawing.Drawing2D.GraphicsPath]::new()
    try {
        $path.AddString(
            $text, $family, [int]$style, $sizePx,
            [System.Drawing.PointF]::new(0, 0),
            [System.Drawing.StringFormat]::GenericTypographic)
        return $path.GetBounds()
    } finally {
        $path.Dispose()
        $family.Dispose()
    }
}

function Save-Banner {
    param([string]$path)
    $width = 720
    $height = 320
    $surface = New-TransparentBitmap $width $height
    $bitmap = $surface.Bitmap
    $graphics = $surface.Graphics
    try {
        $background = [System.Drawing.SolidBrush]::new([System.Drawing.Color]::FromArgb(7, 47, 122))
        try {
            $graphics.FillRectangle($background, 0, 0, $width, $height)
        } finally {
            $background.Dispose()
        }

        $markSize = 228
        $markScale = [single]($markSize * 0.76 / $script:MarkBox)
        $markPath = New-MarkPath ([single]118) ([single]160) $markScale
        $white = [System.Drawing.SolidBrush]::new([System.Drawing.Color]::White)
        try {
            $graphics.FillPath($white, $markPath)
        } finally {
            $markPath.Dispose()
        }

        $title = 'Ora'
        $tagline = 'Ask aloud. Read the reply.'
        $small = 'Gemini on Pebble Round 2'
        $titleSize = 128.0
        $taglineSize = 36.0
        $smallSize = 23.0
        $titleBounds = Get-InkSize $title 'Segoe UI' $titleSize ([System.Drawing.FontStyle]::Bold)
        $taglineBounds = Get-InkSize $tagline 'Segoe UI' $taglineSize ([System.Drawing.FontStyle]::Regular)
        $smallBounds = Get-InkSize $small 'Segoe UI' $smallSize ([System.Drawing.FontStyle]::Regular)

        $gap1 = 18.0
        $gap2 = 22.0
        $totalHeight = $titleBounds.Height + $gap1 + $taglineBounds.Height + $gap2 + $smallBounds.Height
        $top = [single](($height - $totalHeight) / 2.0)
        $textX = [single]260.0
        $titleY = [single]$top
        $taglineY = [single]($titleY + $titleBounds.Height + $gap1)
        $smallY = [single]($taglineY + $taglineBounds.Height + $gap2)

        try {
            Add-Text $graphics $title 'Segoe UI' $titleSize ([System.Drawing.FontStyle]::Bold) $textX $titleY ([System.Drawing.Color]::White)
            Add-Text $graphics $tagline 'Segoe UI' $taglineSize ([System.Drawing.FontStyle]::Regular) $textX $taglineY ([System.Drawing.Color]::White)
            Add-Text $graphics $small 'Segoe UI' $smallSize ([System.Drawing.FontStyle]::Regular) $textX $smallY ([System.Drawing.Color]::FromArgb(214, 228, 255))
        } finally {
            $white.Dispose()
        }

        $graphics.Dispose()
        $graphics = $null
        $bitmap.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
    } finally {
        if ($graphics) { $graphics.Dispose() }
        $bitmap.Dispose()
    }
}

[System.IO.Directory]::CreateDirectory($storeDir) | Out-Null

Save-WatchIcon25 (Join-Path $appDir 'icon.png')
Save-BadgeIcon (Join-Path $appDir 'icon_hd.png') 128
Save-BadgeIcon (Join-Path $storeDir 'icon_80.png') 80
Save-BadgeIcon (Join-Path $storeDir 'icon_144.png') 144
Save-Banner (Join-Path $storeDir 'banner_gabbro.png')

Write-Output 'wrote app/icon.png (25x25)'
Write-Output 'wrote app/icon_hd.png (128x128)'
Write-Output 'wrote dist/store/icon_80.png (80x80)'
Write-Output 'wrote dist/store/icon_144.png (144x144)'
Write-Output 'wrote dist/store/banner_gabbro.png (720x320)'
