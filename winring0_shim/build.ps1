# Builds the PawnIO-backed PawnIO64.dll replacement with the same MinGW
# toolchain the main project uses.
param(
    [string]$Mingw = "",
    [switch]$Clean
)

$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$root = Split-Path -Parent $here
if (-not $Mingw) { $Mingw = Join-Path $root 'toolchain\mingw64' }
$gpp = Join-Path $Mingw 'bin\g++.exe'
if (-not (Test-Path $gpp)) { throw "g++ not found at $gpp" }

if ($Clean) {
    Remove-Item (Join-Path $here 'PawnIO64.dll') -Force -ErrorAction SilentlyContinue
}

& $gpp -std=c++17 -O2 -DNDEBUG -Wall -Wextra `
    -shared -static -static-libgcc -static-libstdc++ -s `
    -DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00 `
    (Join-Path $here 'WinRing0x64.cpp') `
    -o (Join-Path $here 'PawnIO64.dll') `
    -lole32
if ($LASTEXITCODE -ne 0) { throw "build failed" }

Write-Host "built: $(Join-Path $here 'PawnIO64.dll')" -ForegroundColor Green
Get-Item (Join-Path $here 'PawnIO64.dll') | Select-Object Length, LastWriteTime | Format-List
