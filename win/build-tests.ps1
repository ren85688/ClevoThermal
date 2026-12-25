param([string]$Mingw = "")

$ErrorActionPreference = 'Stop'
$win = $PSScriptRoot
$root = Split-Path -Parent $win
if (-not $Mingw) { $Mingw = Join-Path $root 'toolchain\mingw64' }
$gpp = Join-Path $Mingw 'bin\g++.exe'

$build = Join-Path $win 'build'
New-Item -ItemType Directory -Force $build | Out-Null
if (-not (Test-Path (Join-Path $build 'default_config.inc'))) {
    # Same generation as build.ps1 so the tests can be built without a prior
    # full build (e.g. on a fresh CI checkout).
    $configBytes = [System.IO.File]::ReadAllBytes((Join-Path $win 'config.toml'))
    $sb = New-Object System.Text.StringBuilder
    for ($i = 0; $i -lt $configBytes.Length; $i++) {
        if (($i % 16) -eq 0) { [void]$sb.Append('    ') }
        [void]$sb.Append(('0x{0:X2}' -f $configBytes[$i]))
        if ($i -lt $configBytes.Length - 1) { [void]$sb.Append(',') }
        if (($i % 16) -eq 15 -or $i -eq $configBytes.Length - 1) { [void]$sb.Append("`n") }
    }
    Set-Content -Path (Join-Path $build 'default_config.inc') -Value $sb.ToString() -Encoding ascii
}

$src = @(
    (Join-Path $win 'tests\cfc_tests.cpp'),
    (Join-Path $win 'src\config.cpp'),
    (Join-Path $win 'src\curve.cpp'),
    (Join-Path $win 'src\fan_policy.cpp'),
    (Join-Path $win 'src\log.cpp'),
    (Join-Path $win 'src\platform.cpp')
)

& $gpp -std=c++23 -O1 -g -Wall -Wextra -Wno-deprecated-literal-operator -Wno-mismatched-new-delete -Werror=misleading-indentation -mconsole `
    -DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00 `
    -I (Join-Path $win 'src') -I $build -I (Join-Path $root 'third_party\tomlplusplus') `
    $src -o (Join-Path $build 'cfc_tests.exe') -static -static-libgcc -static-libstdc++ -luuid -lole32 -lshell32
if ($LASTEXITCODE -ne 0) { throw "test build failed" }

$controlSrc = @(
    (Join-Path $win 'tests\control_tests.cpp'),
    (Join-Path $win 'src\control.cpp'),
    (Join-Path $win 'src\curve.cpp'),
    (Join-Path $win 'src\display_sensors.cpp'),
    (Join-Path $win 'src\ec_timeout.cpp'),
    (Join-Path $win 'src\timed_executor.cpp'),
    (Join-Path $win 'src\sensors_timeout.cpp'),
    (Join-Path $win 'src\screenshot.cpp'),
    (Join-Path $win 'src\fan_policy.cpp'),
    (Join-Path $win 'src\log.cpp'),
    (Join-Path $win 'src\platform.cpp'),
    # Engine + its real backend factories (engine tests inject fakes through
    # set_backend_factories, so no hardware is touched at run time).
    (Join-Path $win 'src\engine.cpp'),
    (Join-Path $win 'src\config.cpp'),
    (Join-Path $win 'src\ec_win.cpp'),
    (Join-Path $win 'src\ec_wmi.cpp'),
    (Join-Path $win 'src\wmi_acpi.cpp'),
    (Join-Path $win 'src\sensors_win.cpp'),
    (Join-Path $win 'src\msr_pawnio.cpp')
)

& $gpp -std=c++23 -O1 -g -Wall -Wextra -Wno-deprecated-literal-operator -Werror=misleading-indentation -mconsole `
    -DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00 `
    -I (Join-Path $win 'src') -I $build -I (Join-Path $root 'third_party\tomlplusplus') `
    $controlSrc -o (Join-Path $build 'control_tests.exe') -static -static-libgcc -static-libstdc++ `
    -luuid -lole32 -lshell32 -ladvapi32 -lsetupapi -lpowrprof -luser32 -lgdi32
if ($LASTEXITCODE -ne 0) { throw "control test build failed" }

& (Join-Path $build 'cfc_tests.exe')
$unitExit = $LASTEXITCODE
& (Join-Path $build 'control_tests.exe')
$controlExit = $LASTEXITCODE
if ($unitExit -ne 0 -or $controlExit -ne 0) { exit 1 }
exit 0
