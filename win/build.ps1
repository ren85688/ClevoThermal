# Builds cfc.exe (x64) with the MinGW-w64 toolchain downloaded into
# ..\toolchain\mingw64. Run from any directory:
#     powershell -ExecutionPolicy Bypass -File win\build.ps1
param(
    [string]$Mingw = "",
    [switch]$Clean
)

$ErrorActionPreference = 'Stop'
$win = $PSScriptRoot
$root = Split-Path -Parent $win

if (-not $Mingw) { $Mingw = Join-Path $root 'toolchain\mingw64' }
$gpp = Join-Path $Mingw 'bin\g++.exe'
$windres = Join-Path $Mingw 'bin\windres.exe'
if (-not (Test-Path $gpp)) { throw "g++ not found at $gpp (pass -Mingw <dir>)" }

$build = Join-Path $win 'build'
if ($Clean -and (Test-Path $build)) { Remove-Item $build -Recurse -Force }
New-Item -ItemType Directory -Force $build | Out-Null

# ---- default configuration embedded into the exe -------------------------
$configBytes = [System.IO.File]::ReadAllBytes((Join-Path $win 'config.toml'))
$sb = New-Object System.Text.StringBuilder
for ($i = 0; $i -lt $configBytes.Length; $i++) {
    if (($i % 16) -eq 0) { [void]$sb.Append('    ') }
    [void]$sb.Append(('0x{0:X2}' -f $configBytes[$i]))
    if ($i -lt $configBytes.Length - 1) { [void]$sb.Append(',') }
    if (($i % 16) -eq 15 -or $i -eq $configBytes.Length - 1) { [void]$sb.Append("`n") }
}
Set-Content -Path (Join-Path $build 'default_config.inc') -Value $sb.ToString() -Encoding ascii

# ---- resources: icon, manifest, version info -----------------------------
Push-Location (Join-Path $win 'res')
try {
    & $windres --codepage=65001 --input cfc.rc --output (Join-Path $build 'cfc.res.o') --output-format=coff
    if ($LASTEXITCODE -ne 0) { throw "windres failed" }
} finally {
    Pop-Location
}

# ---- compile + link -------------------------------------------------------
$sources = @(
    'platform.cpp', 'log.cpp', 'wmi_acpi.cpp', 'ec_wmi.cpp', 'ec_win.cpp', 'ec_timeout.cpp', 'timed_executor.cpp',
    'sensors_timeout.cpp', 'msr_pawnio.cpp',
    'sensors_win.cpp', 'config.cpp', 'curve.cpp', 'control.cpp', 'engine.cpp', 'ui.cpp',
    'curve_ui.cpp', 'screenshot.cpp', 'pch.cpp', 'power.cpp', 'disk.cpp',
    'fan_policy.cpp', 'display_sensors.cpp'
) | ForEach-Object { Join-Path $win "src\$_" }

$flags = @(
    '-std=c++23', '-O2', '-DNDEBUG',
    '-Wall', '-Wextra', '-Wno-deprecated-literal-operator', '-Werror=misleading-indentation',
    '-municode', '-mwindows',
    '-static', '-static-libgcc', '-static-libstdc++', '-s',
    '-DUNICODE', '-D_UNICODE', '-DWIN32_LEAN_AND_MEAN', '-DNOMINMAX', '-D_WIN32_WINNT=0x0A00',
    '-finput-charset=UTF-8',
    '-I', (Join-Path $win 'src'),
    '-I', $build,
    '-I', (Join-Path $root 'third_party\tomlplusplus')
)

$out = Join-Path $build 'cfc.exe'

# GCC for MinGW-w64 links its own default-manifest.o into every executable; the
# manifest compiled from res\cfc.rc would be a second resource with the same ID.
# Hiding the toolchain's copy for the duration of the link leaves exactly one
# manifest (the project's) in the image.
$dm = Join-Path $Mingw 'x86_64-w64-mingw32\lib\default-manifest.o'
$dmHidden = $dm + '.cfc-hidden'
if (Test-Path $dm) { Move-Item $dm $dmHidden -Force }
try {
    & $gpp @flags $sources (Join-Path $build 'cfc.res.o') -o $out `
        -lole32 -lshell32 -lcomctl32 -ladvapi32 -luser32 -lgdi32 -lshlwapi -luuid -lsecur32 -luxtheme -lsetupapi -lpowrprof
    if ($LASTEXITCODE -ne 0) { throw "build failed" }
} finally {
    if (Test-Path $dmHidden) { Move-Item $dmHidden $dm -Force }
}

Write-Host "built: $out" -ForegroundColor Green
Get-Item $out | Select-Object FullName, Length, LastWriteTime | Format-List
