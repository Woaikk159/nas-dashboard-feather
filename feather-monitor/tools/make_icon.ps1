# Generates assets/feather.ico (multi-size, PNG-compressed entries) and assets/icon256.png
# Requires Windows PowerShell 5.1+ / .NET Framework (System.Drawing).
Add-Type -AssemblyName System.Drawing

$root = Split-Path -Parent $PSScriptRoot
$assets = Join-Path $root 'assets'
New-Item -ItemType Directory -Force -Path $assets | Out-Null

function New-IconBitmap([int]$s) {
    $bmp = New-Object System.Drawing.Bitmap($s, $s, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
    $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
    $g.CompositingQuality = [System.Drawing.Drawing2D.CompositingQuality]::HighQuality
    $g.Clear([System.Drawing.Color]::Transparent)

    # rounded-square body
    $inset = [float]($s * 0.035)
    $side = [float]($s - 2 * $inset)
    $r = [float]($s * 0.255)
    $path = New-Object System.Drawing.Drawing2D.GraphicsPath
    $d = 2 * $r
    $path.AddArc($inset, $inset, $d, $d, 180, 90)
    $path.AddArc($inset + $side - $d, $inset, $d, $d, 270, 90)
    $path.AddArc($inset + $side - $d, $inset + $side - $d, $d, $d, 0, 90)
    $path.AddArc($inset, $inset + $side - $d, $d, $d, 90, 90)
    $path.CloseFigure()

    $rect = New-Object System.Drawing.RectangleF($inset, $inset, $side, $side)
    $c1 = [System.Drawing.Color]::FromArgb(255, 24, 44, 66)
    $c2 = [System.Drawing.Color]::FromArgb(255, 8, 15, 28)
    $bg = New-Object System.Drawing.Drawing2D.LinearGradientBrush($rect, $c1, $c2, 60)
    $g.FillPath($bg, $path)
    $bg.Dispose()

    # soft cyan-to-violet rim
    $rimBrush = New-Object System.Drawing.Drawing2D.LinearGradientBrush($rect,
        [System.Drawing.Color]::FromArgb(150, 95, 227, 230),
        [System.Drawing.Color]::FromArgb(150, 158, 147, 255), 20)
    $rimPen = New-Object System.Drawing.Pen($rimBrush, [float]([Math]::Max(1.0, $s * 0.035)))
    $rimPen.LineJoin = [System.Drawing.Drawing2D.LineJoin]::Round
    $g.DrawPath($rimPen, $path)
    $rimPen.Dispose()
    $rimBrush.Dispose()

    # heartbeat / pulse
    $nx = @(0.20, 0.34, 0.43, 0.55, 0.64, 0.725, 0.815)
    $ny = @(0.545, 0.545, 0.285, 0.735, 0.425, 0.545, 0.545)
    $pts = New-Object 'System.Drawing.PointF[]' $nx.Count
    for ($i = 0; $i -lt $nx.Count; $i++) {
        $pts[$i] = New-Object System.Drawing.PointF([float]($nx[$i] * $s), [float]($ny[$i] * $s))
    }

    $glowPen = New-Object System.Drawing.Pen([System.Drawing.Color]::FromArgb(42, 95, 227, 230), [float]($s * 0.235))
    $glowPen.StartCap = [System.Drawing.Drawing2D.LineCap]::Round
    $glowPen.EndCap = [System.Drawing.Drawing2D.LineCap]::Round
    $glowPen.LineJoin = [System.Drawing.Drawing2D.LineJoin]::Round
    $g.DrawLines($glowPen, $pts)
    $glowPen.Dispose()

    $pulseBrush = New-Object System.Drawing.Drawing2D.LinearGradientBrush($rect,
        [System.Drawing.Color]::FromArgb(255, 104, 236, 238),
        [System.Drawing.Color]::FromArgb(255, 176, 143, 255), 10)
    $pulsePen = New-Object System.Drawing.Pen($pulseBrush, [float]($s * 0.105))
    $pulsePen.StartCap = [System.Drawing.Drawing2D.LineCap]::Round
    $pulsePen.EndCap = [System.Drawing.Drawing2D.LineCap]::Round
    $pulsePen.LineJoin = [System.Drawing.Drawing2D.LineJoin]::Round
    $g.DrawLines($pulsePen, $pts)
    $pulsePen.Dispose()
    $pulseBrush.Dispose()

    $path.Dispose()
    $g.Dispose()
    return $bmp
}

$sizes = @(16, 20, 24, 32, 40, 48, 64, 128, 256)
$pngData = @()
foreach ($sz in $sizes) {
    $bmp = New-IconBitmap $sz
    $ms = New-Object System.IO.MemoryStream
    $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
    $pngData += ,@($sz, $ms.ToArray())
    if ($sz -eq 256) { $bmp.Save((Join-Path $assets 'icon256.png'), [System.Drawing.Imaging.ImageFormat]::Png) }
    $bmp.Dispose()
    $ms.Dispose()
}

$ico = New-Object System.IO.MemoryStream
$bw = New-Object System.IO.BinaryWriter($ico)
$bw.Write([UInt16]0)             # reserved
$bw.Write([UInt16]1)             # type: icon
$bw.Write([UInt16]$pngData.Count)
$offset = 6 + 16 * $pngData.Count
foreach ($entry in $pngData) {
    $sz = [int]$entry[0]
    $bytes = [byte[]]$entry[1]
    $bw.Write([byte]($(if ($sz -ge 256) { 0 } else { $sz })))
    $bw.Write([byte]($(if ($sz -ge 256) { 0 } else { $sz })))
    $bw.Write([byte]0)
    $bw.Write([byte]0)
    $bw.Write([UInt16]1)
    $bw.Write([UInt16]32)
    $bw.Write([UInt32]$bytes.Length)
    $bw.Write([UInt32]$offset)
    $offset += $bytes.Length
}
foreach ($entry in $pngData) { $bw.Write([byte[]]$entry[1]) }
$bw.Flush()
[System.IO.File]::WriteAllBytes((Join-Path $assets 'feather.ico'), $ico.ToArray())
$bw.Dispose()
$ico.Dispose()
Write-Output ("Generated feather.ico with sizes: " + ($sizes -join ', '))
