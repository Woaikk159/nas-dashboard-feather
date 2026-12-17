# Build script for Feather Monitor (MinGW-w64 gcc + windres)
$ErrorActionPreference = 'Stop'

$root = $PSScriptRoot
$src = Join-Path $root 'src'
$build = Join-Path $root 'build'
$dist = Join-Path $root 'dist'
$assets = Join-Path $root 'assets'
New-Item -ItemType Directory -Force -Path $build, $dist | Out-Null

# Locate the toolchain (PATH first, then common WinGet / MSYS2 locations)
$gccCmd = Get-Command gcc -ErrorAction SilentlyContinue
if (-not $gccCmd) {
    $candidates = @()
    if ($env:LOCALAPPDATA) {
        $candidates += Get-ChildItem (Join-Path $env:LOCALAPPDATA 'Microsoft\WinGet\Packages') -Recurse -Filter 'gcc.exe' -ErrorAction SilentlyContinue
    }
    if ($candidates.Count -gt 0) {
        $binDir = Split-Path -Parent $candidates[0].FullName
        $env:PATH = "$binDir;$env:PATH"
        $gccCmd = Get-Command gcc -ErrorAction SilentlyContinue
    }
}
if (-not $gccCmd) { throw 'gcc not found. Install MinGW-w64 (WinLibs) and add it to PATH.' }
$binDir = Split-Path -Parent $gccCmd.Source
$windres = Join-Path $binDir 'windres.exe'
$objdump = Join-Path $binDir 'objdump.exe'
if (-not (Test-Path $windres)) { $windres = (Get-Command windres -ErrorAction Stop).Source }

if (-not (Test-Path (Join-Path $assets 'feather.ico'))) {
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $root 'tools\make_icon.ps1')
}

Write-Host '[1/3] Compiling resources...'
& $windres --target=pe-x86-64 -I $src -i (Join-Path $src 'app.rc') -o (Join-Path $build 'app.res.o')
if ($LASTEXITCODE -ne 0) { throw 'windres failed' }

Write-Host '[2/3] Compiling and linking FeatherMonitor.exe...'
$outExe = Join-Path $dist 'FeatherMonitor.exe'
$sources = @('main.c', 'monitor.c', 'render.c', 'layout.c', 'telemetry.c') | ForEach-Object { Join-Path $src $_ }
$gccArgs = @(
    '-O2', '-std=gnu11', '-finput-charset=UTF-8', '-DUNICODE', '-D_UNICODE',
    '-ffunction-sections', '-fdata-sections', '-fno-ident',
    '-municode', '-mwindows', '-Wall', '-Wextra', '-Wno-unused-parameter',
    '-Wl,--gc-sections', '-static', '-s'
) + $sources + @((Join-Path $build 'app.res.o'), '-o', $outExe,
    '-lgdiplus', '-luser32', '-lgdi32', '-lole32', '-luuid', '-lshell32',
    '-ladvapi32', '-lpdh', '-liphlpapi', '-lpsapi', '-lws2_32')
& $gccCmd.Source @gccArgs
if ($LASTEXITCODE -ne 0) { throw 'gcc failed' }

Write-Host '[3/3] Build finished.'
$exe = Get-Item $outExe
Write-Host ("  {0}  ({1:N1} KB)" -f $exe.FullName, ($exe.Length / 1KB))
if (Test-Path $objdump) {
    $deps = & $objdump -p $outExe | Select-String 'DLL Name:' | ForEach-Object { ($_.Line -replace '.*DLL Name:\s*', '').Trim() }
    Write-Host ("  Runtime DLLs: " + ($deps -join ', '))
}
