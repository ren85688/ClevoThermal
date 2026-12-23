# Assembles the portable release folder and zip under <repo>\dist.
#
# The staging folder is built under %TEMP% and only the zip is written to dist:
# a copy of cfc.exe that has been executed from dist cannot always be deleted
# again on Windows (the image section stays referenced for a while), which made
# rebuilding the release folder in place fail.
param(
    [string]$Version = "1.0"
)

$ErrorActionPreference = 'Stop'
$win = $PSScriptRoot
$root = Split-Path -Parent $win
$build = Join-Path $win 'build'
$exe = Join-Path $build 'cfc.exe'
if (-not (Test-Path $exe)) { throw "run build.ps1 first" }

$name = "ClevoFanControl-Windows-v$Version-x64"
$dist = Join-Path $root 'dist'
New-Item -ItemType Directory -Force $dist | Out-Null

$stage = Join-Path $env:TEMP ("cfc-package-" + [guid]::NewGuid().ToString('N'))
$stageRoot = Join-Path $stage $name
New-Item -ItemType Directory -Force $stageRoot | Out-Null

try {
    Copy-Item $exe $stageRoot
    Copy-Item (Join-Path $root '..\..\pawnio\release_0_2_11\LpcACPIEC.bin') $stageRoot
    Copy-Item (Join-Path $root '..\..\pawnio\release_0_2_11\IntelMSR.bin') $stageRoot
    Copy-Item (Join-Path $root '..\..\pawnio\release_0_2_11\IntelPCHThermal.bin') $stageRoot
    Copy-Item (Join-Path $win 'config.toml') $stageRoot
    Copy-Item (Join-Path $win 'README-Windows.md') $stageRoot
    Copy-Item (Join-Path $win 'CHANGELOG-Windows.md') $stageRoot
    Copy-Item (Join-Path $root 'LICENSE') $stageRoot

    $zip = Join-Path $dist "$name.zip"
    if (Test-Path $zip) { Remove-Item $zip -Force }
    Compress-Archive -Path $stageRoot -DestinationPath $zip -CompressionLevel Optimal

    Write-Host "package: $zip" -ForegroundColor Green
    Get-ChildItem $stageRoot | Select-Object Name, Length | Format-Table -AutoSize
    Get-Item $zip | Select-Object FullName, Length | Format-List
} finally {
    Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
}
