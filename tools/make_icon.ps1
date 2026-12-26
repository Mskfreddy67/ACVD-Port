# Builds local\acvd.ico (the game's own icon) from the disc's PS3_GAME\ICON0.PNG, for the build to
# put in acvd.exe and its window (CMakeLists: game_icon.rc). The picture is the game's: it stays in
# local\ (not in git), made from the user's own disc.
#   .\tools\make_icon.ps1 [-Disc D:\ACVD_disc]
param([string]$Disc = "D:\ACVD_disc")
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing
$root = Split-Path -Parent $PSScriptRoot
$src = Join-Path $Disc "PS3_GAME\ICON0.PNG"
if (-not (Test-Path $src)) { throw "no $src (give the game folder with -Disc)" }
$out = Join-Path $root "local\acvd.ico"
$img = [System.Drawing.Image]::FromFile($src)  # 320x176: the logo, a red V behind the title

# 32 px and up show the whole logo on black; 16 and 24 px (too small for the title) only the V.
function Get-Entry([int]$size) {
  $bmp = New-Object System.Drawing.Bitmap $size, $size
  $g = [System.Drawing.Graphics]::FromImage($bmp)
  $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
  $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
  $g.Clear([System.Drawing.Color]::Black)
  if ($size -ge 32) {
    $h = [int]($size * $img.Height / $img.Width)
    $g.DrawImage($img, (New-Object System.Drawing.Rectangle 0, ([int](($size - $h) / 2)), $size, $h))
  } else {
    $side = $img.Height
    $crop = New-Object System.Drawing.Rectangle ([int](($img.Width - $side) / 2)), 0, $side, $side
    $g.DrawImage($img, (New-Object System.Drawing.Rectangle 0, 0, $size, $size), $crop, [System.Drawing.GraphicsUnit]::Pixel)
  }
  $g.Dispose()
  $ms = New-Object System.IO.MemoryStream
  if ($size -ge 256) {  # 256 px as PNG, smaller ones as 32-bit DIBs (what every reader of icons takes)
    $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
  } else {
    $bw = New-Object System.IO.BinaryWriter $ms
    $mask = [int]([math]::Ceiling($size / 32) * 4) * $size
    $bw.Write([uint32]40); $bw.Write([int32]$size); $bw.Write([int32]($size * 2)); $bw.Write([uint16]1); $bw.Write([uint16]32)
    $bw.Write([uint32]0); $bw.Write([uint32]($size * $size * 4 + $mask)); $bw.Write([int32]0); $bw.Write([int32]0)
    $bw.Write([uint32]0); $bw.Write([uint32]0)
    for ($y = $size - 1; $y -ge 0; $y--) {  # bottom-up BGRA
      for ($x = 0; $x -lt $size; $x++) {
        $c = $bmp.GetPixel($x, $y); $bw.Write([byte]$c.B); $bw.Write([byte]$c.G); $bw.Write([byte]$c.R); $bw.Write([byte]255)
      }
    }
    $bw.Write((New-Object byte[] $mask))  # AND mask: all opaque
    $bw.Flush()
  }
  $bmp.Dispose()
  return ,$ms.ToArray()
}

$sizes = 16, 24, 32, 48, 64, 128, 256
$pngs = @($sizes | ForEach-Object { ,(Get-Entry $_) })
$img.Dispose()
# ICO: header, one 16-byte directory entry per size, then each PNG.
$f = New-Object System.IO.MemoryStream
$w = New-Object System.IO.BinaryWriter $f
$w.Write([uint16]0); $w.Write([uint16]1); $w.Write([uint16]$sizes.Count)
$offset = 6 + 16 * $sizes.Count
for ($i = 0; $i -lt $sizes.Count; $i++) {
  $s = $sizes[$i]; $b = if ($s -ge 256) { 0 } else { $s }
  $w.Write([byte]$b); $w.Write([byte]$b); $w.Write([byte]0); $w.Write([byte]0)
  $w.Write([uint16]1); $w.Write([uint16]32); $w.Write([uint32]$pngs[$i].Length); $w.Write([uint32]$offset)
  $offset += $pngs[$i].Length
}
foreach ($p in $pngs) { $w.Write($p) }
$w.Flush()
New-Item -ItemType Directory -Force (Split-Path $out) | Out-Null
[System.IO.File]::WriteAllBytes($out, $f.ToArray())
"$out ($($sizes -join ', ') px)"
