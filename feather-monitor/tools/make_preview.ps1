# Composes the README banner from the real 2x snapshots produced by FeatherMonitor.exe
Add-Type -AssemblyName System.Drawing

$root = Split-Path -Parent $PSScriptRoot
$assets = Join-Path $root 'assets'

$W = 1320; $H = 920
$bmp = New-Object System.Drawing.Bitmap($W, $H, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
$g.TextRenderingHint = [System.Drawing.Text.TextRenderingHint]::AntiAliasGridFit
$g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
$g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
$g.CompositingQuality = [System.Drawing.Drawing2D.CompositingQuality]::HighQuality

function New-Color([int]$r, [int]$gr, [int]$b, [int]$a = 255) { return [System.Drawing.Color]::FromArgb($a, $r, $gr, $b) }
function New-RoundPath([single]$x, [single]$y, [single]$w, [single]$h, [single]$r) {
    $p = New-Object System.Drawing.Drawing2D.GraphicsPath
    $d = 2 * $r
    $p.AddArc($x, $y, $d, $d, 180, 90)
    $p.AddArc($x + $w - $d, $y, $d, $d, 270, 90)
    $p.AddArc($x + $w - $d, $y + $h - $d, $d, $d, 0, 90)
    $p.AddArc($x, $y + $h - $d, $d, $d, 90, 90)
    $p.CloseFigure()
    return $p
}
function Add-Glow([single]$x, [single]$y, [single]$w, [single]$h, [int]$r, [int]$gr, [int]$b, [int]$alpha) {
    $path = New-Object System.Drawing.Drawing2D.GraphicsPath
    $path.AddEllipse($x, $y, $w, $h)
    $pgb = New-Object System.Drawing.Drawing2D.PathGradientBrush($path)
    $pgb.CenterColor = New-Color $r $gr $b $alpha
    $pgb.SurroundColors = @((New-Color $r $gr $b 0))
    $g.FillPath($pgb, $path)
    $pgb.Dispose(); $path.Dispose()
}
function Draw-TextF([string]$text, [System.Drawing.Font]$font, [System.Drawing.Color]$color, [single]$x, [single]$y) {
    $brush = New-Object System.Drawing.SolidBrush($color)
    $g.DrawString($text, $font, $brush, [System.Drawing.PointF]::new($x, $y))
    $brush.Dispose()
}
function New-FontP([string]$family, [single]$size, [System.Drawing.FontStyle]$style) {
    return New-Object System.Drawing.Font($family, $size, $style, [System.Drawing.GraphicsUnit]::Pixel)
}

# ---------------------------------------------------------------------------
# background
# ---------------------------------------------------------------------------
$rect = New-Object System.Drawing.RectangleF(0, 0, $W, $H)
$bg = New-Object System.Drawing.Drawing2D.LinearGradientBrush($rect, (New-Color 12 21 38), (New-Color 5 9 18), 90)
$g.FillRectangle($bg, $rect)
$bg.Dispose()

Add-Glow -140 -180 680 560 66 205 222 58
Add-Glow 420 -150 560 500 128 110 255 42
Add-Glow 900 420 600 620 80 140 255 34
Add-Glow -160 660 620 420 60 190 170 26

# dot grid
$dotBrush = New-Object System.Drawing.SolidBrush((New-Color 255 255 255 14))
for ($y = 18; $y -lt $H; $y += 28) {
    for ($x = 18; $x -lt $W; $x += 28) {
        $g.FillEllipse($dotBrush, $x, $y, 1.6, 1.6)
    }
}
$dotBrush.Dispose()

# ---------------------------------------------------------------------------
# left column
# ---------------------------------------------------------------------------
$LX = 68
$icon = [System.Drawing.Image]::FromFile((Join-Path $assets 'icon256.png'))
$g.DrawImage($icon, (New-Object System.Drawing.RectangleF($LX, 46, 64, 64)))
$icon.Dispose()

$fBrand = New-FontP 'Bahnschrift' 54 ([System.Drawing.FontStyle]::Bold)
$fTag = New-FontP 'Microsoft YaHei UI' 21 ([System.Drawing.FontStyle]::Bold)
$fHead = New-FontP 'Microsoft YaHei UI' 32 ([System.Drawing.FontStyle]::Bold)
$fSub = New-FontP 'Microsoft YaHei UI' 15.5 ([System.Drawing.FontStyle]::Regular)
$fNum = New-FontP 'Bahnschrift' 30 ([System.Drawing.FontStyle]::Bold)
$fStat = New-FontP 'Microsoft YaHei UI' 12.5 ([System.Drawing.FontStyle]::Regular)
$fBullet = New-FontP 'Microsoft YaHei UI' 15 ([System.Drawing.FontStyle]::Regular)
$fSmall = New-FontP 'Microsoft YaHei UI' 12.5 ([System.Drawing.FontStyle]::Regular)
$fCap = New-FontP 'Microsoft YaHei UI' 12.5 ([System.Drawing.FontStyle]::Regular)
$fChip = New-FontP 'Bahnschrift' 12.5 ([System.Drawing.FontStyle]::Regular)

Draw-TextF 'Feather' $fBrand (New-Color 242 247 255) 144 36
Draw-TextF '极轻系统监控' $fTag (New-Color 123 144 173) 148 103

$lineBrush = New-Object System.Drawing.Pen((New-Color 255 255 255 22), 1)
$g.DrawLine($lineBrush, $LX, 156, 720, 156)
$lineBrush.Dispose()

Draw-TextF '硬件状态，一眼看清。' $fHead (New-Color 242 247 255) $LX 184
Draw-TextF '一枚安静悬浮在桌面的原生小部件，把处理器、显卡、内存、网络与磁盘收进同一块面板。' $fSub (New-Color 180 196 218) $LX 238

# three stat cards
$stats = @(
    @{ v = '1–5 MB'; l = '常驻物理内存（实测）'; c = @(95, 227, 230) },
    @{ v = '≈ 4 ms'; l = '每次采样 + 重绘耗时'; c = @(158, 147, 255) },
    @{ v = '149 KB'; l = '单文件 · 零运行时依赖'; c = @(255, 194, 102) }
)
$sw = 200; $sh = 96; $sg = 16
for ($i = 0; $i -lt 3; $i++) {
    $sx = $LX + $i * ($sw + $sg); $sy = 294
    $p = New-RoundPath $sx $sy $sw $sh 18
    $r = New-Object System.Drawing.RectangleF($sx, $sy, $sw, $sh)
    $gb = New-Object System.Drawing.Drawing2D.LinearGradientBrush($r, (New-Color 19 30 50), (New-Color 12 21 37), 90)
    $g.FillPath($gb, $p); $gb.Dispose()
    $pen = New-Object System.Drawing.Pen((New-Color 34 51 78), 1)
    $g.DrawPath($pen, $p); $pen.Dispose(); $p.Dispose()
    $c = $stats[$i].c
    Draw-TextF $stats[$i].v $fNum (New-Color $c[0] $c[1] $c[2]) ($sx + 18) ($sy + 14)
    Draw-TextF $stats[$i].l $fStat (New-Color 123 144 173) ($sx + 18) ($sy + 60)
}

# compact strip preview
Draw-TextF '双击顶部，或轻点 — 收起为精简横条' $fCap (New-Color 123 144 173) ($LX + 2) 418
$compact = [System.Drawing.Image]::FromFile((Join-Path $assets 'snapshot-compact.png'))
$cw = 632.0; $ch = $cw * $compact.Height / $compact.Width
$compactRect = New-Object System.Drawing.RectangleF($LX, 444, $cw, $ch)
$g.DrawImage($compact, $compactRect)
$compact.Dispose()

# bullets
$bullets = @(
    @{ t = 'CPU 总负载、每线程负载条、实时频率与 90 秒历史曲线'; c = @(95, 227, 230) },
    @{ t = 'GPU 利用率与专用显存，直接读取 Windows PDH 计数器'; c = @(158, 147, 255) },
    @{ t = '内存、网络上下行、磁盘读写与固定分区容量'; c = @(255, 194, 102) },
    @{ t = '托盘常驻 · 开机自启 · 0.5–5 秒刷新 · 记住位置与模式'; c = @(110, 231, 183) }
)
$by = 606
foreach ($b in $bullets) {
    $c = $b.c
    $db = New-Object System.Drawing.SolidBrush((New-Color $c[0] $c[1] $c[2]))
    $g.FillEllipse($db, $LX + 3, $by + 9, 7, 7); $db.Dispose()
    Draw-TextF $b.t $fBullet (New-Color 180 196 218) ($LX + 22) $by
    $by += 36
}

# footer
$fl = New-Object System.Drawing.Pen((New-Color 255 255 255 20), 1)
$g.DrawLine($fl, $LX, 786, 720, 786); $fl.Dispose()
Draw-TextF 'Windows 10 / 11 64-bit · 原生 Win32 + GDI+ · 不使用 Electron、浏览器或内核驱动' $fSmall (New-Color 111 131 159) $LX 802

# small chips
$chipY = 838
$chips = @('C11 · Win32', 'GDI+', 'PDH', 'Single EXE')
$cx = $LX
foreach ($ct in $chips) {
    $tw = $g.MeasureString($ct, $fChip).Width
    $w = [single]($tw + 20)
    $p = New-RoundPath $cx $chipY $w 26 13
    $g.FillPath((New-Object System.Drawing.SolidBrush((New-Color 18 29 48))), $p)
    $pen = New-Object System.Drawing.Pen((New-Color 38 56 86), 1)
    $g.DrawPath($pen, $p); $pen.Dispose(); $p.Dispose()
    Draw-TextF $ct $fChip (New-Color 123 144 173) ($cx + 10) ($chipY + 4)
    $cx += $w + 8
}

# ---------------------------------------------------------------------------
# right panel: full snapshot (2x)
# ---------------------------------------------------------------------------
$panel = [System.Drawing.Image]::FromFile((Join-Path $assets 'snapshot-full.png'))
$ph = 884.0
$pw = $ph * $panel.Width / $panel.Height
$px = 1320 - $pw - 38
$py = 18
$g.DrawImage($panel, (New-Object System.Drawing.RectangleF($px, $py, $pw, $ph)))
$panel.Dispose()

# save
$out = Join-Path $root 'preview.png'
$bmp.Save($out, [System.Drawing.Imaging.ImageFormat]::Png)
$g.Dispose(); $bmp.Dispose()
Write-Output ("Saved " + $out)
