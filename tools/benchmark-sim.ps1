# Measures the software-only /sim mode of one or more cfc.exe builds.
#
# Each build runs sequentially from its own temporary folder so the single
# instance mutex cannot collide and no log/config is written next to the input.
# CPU is reported as a percentage of one logical core over the sampling window
# (for example 0.5 means 0.5% of one core, not 0.5% of the whole machine).
#
# Example:
#   powershell -ExecutionPolicy Bypass -File tools\benchmark-sim.ps1 `
#     -Exe "old\cfc.exe,win\build\cfc.exe" -Seconds 15 -Rounds 3
param(
    [Parameter(Mandatory = $true)][string[]]$Exe,
    [int]$Seconds = 15,
    [int]$Rounds = 3,
    [int]$SettleSeconds = 3
)

$ErrorActionPreference = 'Stop'
Add-Type @'
using System;
using System.Runtime.InteropServices;
public static class CfcGuiResources {
    [DllImport("user32.dll")]
    public static extern uint GetGuiResources(IntPtr process, uint flags);
}
'@

$inputs = @()
$paths = @($Exe | ForEach-Object { $_ -split '[,;]' } | ForEach-Object { $_.Trim() } |
    Where-Object { $_ })
foreach ($path in $paths) {
    $full = (Resolve-Path -LiteralPath $path).Path
    if (-not (Test-Path -LiteralPath $full -PathType Leaf)) {
        throw "executable not found: $path"
    }
    $inputs += [pscustomobject]@{
        Label = "$(Split-Path -Leaf (Split-Path -Parent $full)) / $([Diagnostics.FileVersionInfo]::GetVersionInfo($full).ProductVersion)"
        Path = $full
    }
}

$stage = Join-Path $env:TEMP ("cfc-sim-benchmark-" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force $stage | Out-Null

try {
    $staged = @()
    $i = 0
    foreach ($input in $inputs) {
        $dir = Join-Path $stage "candidate$i"
        New-Item -ItemType Directory -Force $dir | Out-Null
        $copy = Join-Path $dir 'cfc.exe'
        Copy-Item -LiteralPath $input.Path -Destination $copy
        Get-ChildItem -LiteralPath (Split-Path -Parent $input.Path) -Filter '*.toml' -ErrorAction SilentlyContinue |
            Copy-Item -Destination $dir
        $staged += [pscustomobject]@{ Label = $input.Label; Path = $copy; Dir = $dir }
        $i++
    }

    for ($round = 1; $round -le $Rounds; $round++) {
        # Alternate order on each round to reduce warm-up/order bias.
        $order = if ($round % 2 -eq 1) { $staged } else { @($staged[($staged.Count - 1)..0]) }
        foreach ($candidate in $order) {
            $p = Start-Process -FilePath $candidate.Path -ArgumentList '/sim' `
                -WorkingDirectory $candidate.Dir -PassThru
            try {
                Start-Sleep -Seconds $SettleSeconds
                if ($p.HasExited) {
                    throw "$($candidate.Label) exited during startup (code $($p.ExitCode))"
                }
                $p.Refresh()
                $cpu0 = $p.TotalProcessorTime.TotalMilliseconds
                $sw = [Diagnostics.Stopwatch]::StartNew()
                Start-Sleep -Seconds $Seconds
                $sw.Stop()
                $p.Refresh()
                $elapsedMs = $sw.Elapsed.TotalMilliseconds
                $cpuMs = $p.TotalProcessorTime.TotalMilliseconds - $cpu0
                [pscustomobject]@{
                    Round = $round
                    Build = $candidate.Label
                    CpuMs = [math]::Round($cpuMs, 1)
                    CpuPctOfOneCore = [math]::Round(100.0 * $cpuMs / $elapsedMs, 3)
                    PrivateMB = [math]::Round($p.PrivateMemorySize64 / 1MB, 2)
                    WorkingSetMB = [math]::Round($p.WorkingSet64 / 1MB, 2)
                    Threads = $p.Threads.Count
                    Handles = $p.HandleCount
                    GDI = [CfcGuiResources]::GetGuiResources($p.Handle, 0)
                    USER = [CfcGuiResources]::GetGuiResources($p.Handle, 1)
                    ElapsedMs = [math]::Round($elapsedMs, 1)
                }
            } finally {
                if (-not $p.HasExited) {
                    Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue
                    Wait-Process -Id $p.Id -Timeout 5 -ErrorAction SilentlyContinue
                }
            }
        }
    }
} finally {
    Start-Sleep -Milliseconds 300
    Remove-Item -LiteralPath $stage -Recurse -Force -ErrorAction SilentlyContinue
}
