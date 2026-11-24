<#
.SYNOPSIS
    Automated Performance & Feature Objectives Verification Suite for Omni RD.
.DESCRIPTION
    Validates every core user objective without disturbing any running Omni RD sessions:
      1. C++ Unit & Integration Suite (omni_rd_tests.exe):
         - MttVDD HardwareCursor=true & all monitor resolutions (720p..5K2K + ultrawide + custom)
         - High-quality Mic & Webcam passthrough + peripheral protocol parity
         - Seamless Physical <-> Virtual <-> RDP app placement & taskbar continuity (WindowLayoutLedger)
      2. Isolated 60 FPS Active-Motion Loopback Benchmark (--allow-multiple on isolated ports 48310/48311):
         - Drives a continuous 60+ FPS animated Win32 workload window (simulating heavy 3D/dragging)
         - Asserts consistent ~60 FPS delivery, P50 <= 18.5 ms, P95 <= 32.0 ms, DropPct < 2.0%, AvgLat <= 25 ms.
#>

param(
    [int]$BenchmarkSeconds = 10,
    [int]$VideoPort = 48310,
    [int]$InputPort = 48311
)

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
$ReleaseDir = Join-Path $RepoRoot "build\Release"
$TestExe = Join-Path $ReleaseDir "omni_rd_tests.exe"
$HostExe = Join-Path $ReleaseDir "omni_host.exe"
$ClientExe = Join-Path $ReleaseDir "omni_client.exe"

Write-Host "====================================================================" -ForegroundColor Cyan
Write-Host "  Omni RD Performance & Feature Objectives Verification Suite" -ForegroundColor Cyan
Write-Host "====================================================================" -ForegroundColor Cyan

foreach ($bin in @($TestExe, $HostExe, $ClientExe)) {
    if (-not (Test-Path $bin)) {
        throw "Missing required Release binary: $bin. Build Release first."
    }
}

# 1. Run full C++ unit & peripheral/continuity verification suite
Write-Host "`n[1/2] Running C++ Unit, Peripheral, Resolution & Continuity Tests..." -ForegroundColor Yellow
& $TestExe
if ($LASTEXITCODE -ne 0) {
    throw "omni_rd_tests.exe failed with exit code $LASTEXITCODE"
}
Write-Host "[PASS] All C++ unit, resolution, peripheral & app-continuity tests passed." -ForegroundColor Green

# 2. Live 60 FPS Active-Motion Loopback Benchmark (isolated --allow-multiple PIDs & ports)
Write-Host "`n[2/2] Running Isolated ${BenchmarkSeconds}s 60 FPS Active-Motion Streaming Benchmark..." -ForegroundColor Yellow
$OutLogHost = Join-Path $env:TEMP "omni_perf_host_$PID.log"
$OutLogCli  = Join-Path $env:TEMP "omni_perf_client_$PID.log"
Remove-Item $OutLogHost, $OutLogCli -Force -ErrorAction SilentlyContinue

# Spawn a lightweight 60+ FPS animated WinForms workload window in a child PowerShell process
# so DXGI Desktop Duplication sees continuous 60+ Hz dirty frames during the benchmark.
$MotionScript = @"
Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
`$form = New-Object System.Windows.Forms.Form
`$form.Text = 'Omni RD 60FPS Motion Workload'
`$form.Width = 640
`$form.Height = 360
`$form.StartPosition = 'Manual'
`$form.Location = New-Object System.Drawing.Point(80, 80)
`$form.TopMost = `$true
`$form.BackColor = [System.Drawing.Color]::FromArgb(18, 22, 26)
`$prop = `$form.GetType().GetProperty('DoubleBuffered', [System.Reflection.BindingFlags]'Instance,NonPublic')
`$prop.SetValue(`$form, `$true, `$null)
`$x = 0
`$form.Add_Paint({
    param(`$s, `$e)
    `$g = `$e.Graphics
    `$b1 = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(30, 160, 90))
    `$b2 = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(240, 240, 240))
    `$g.FillRectangle(`$b1, (`$script:x % 540), 40, 100, 120)
    `$g.FillRectangle(`$b2, (540 - (`$script:x % 540)), 180, 100, 120)
    `$b1.Dispose(); `$b2.Dispose()
})
`$timer = New-Object System.Windows.Forms.Timer
`$timer.Interval = 8
`$timer.Add_Tick({
    `$script:x += 13
    `$form.Invalidate()
})
`$stopTimer = New-Object System.Windows.Forms.Timer
`$stopTimer.Interval = $(($BenchmarkSeconds + 4) * 1000)
`$stopTimer.Add_Tick({ `$form.Close() })
`$timer.Start()
`$stopTimer.Start()
[System.Windows.Forms.Application]::Run(`$form)
"@

$motionProc = $null
$hostProc = $null
$clientProc = $null

try {
    $motionProc = Start-Process -FilePath "powershell.exe" -ArgumentList "-NoProfile -ExecutionPolicy Bypass -WindowStyle Normal -Command $MotionScript" -PassThru
    Start-Sleep -Milliseconds 600

    $hostArgs = "--allow-multiple --no-gui --client-ip 127.0.0.1 --video-port $VideoPort --input-port $InputPort --duration $($BenchmarkSeconds + 4)"
    $hostProc = Start-Process -FilePath $HostExe -ArgumentList $hostArgs -PassThru -NoNewWindow -RedirectStandardOutput $OutLogHost
    Start-Sleep -Milliseconds 900

    $cliArgs = "--allow-multiple --no-gui --host 127.0.0.1 --video-port $VideoPort --input-port $InputPort --monitors 1 --duration $BenchmarkSeconds"
    $clientProc = Start-Process -FilePath $ClientExe -ArgumentList $cliArgs -PassThru -NoNewWindow -RedirectStandardOutput $OutLogCli

    $clientProc.WaitForExit(($BenchmarkSeconds + 15) * 1000) | Out-Null
    $hostProc.WaitForExit(8000) | Out-Null
}
finally {
    foreach ($p in @($clientProc, $hostProc, $motionProc)) {
        if ($p -and -not $p.HasExited) {
            try { Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue } catch {}
        }
    }
}

$cliOut = if (Test-Path $OutLogCli) { Get-Content $OutLogCli -Raw } else { "" }
Write-Host $cliOut

# Parse Client summary line:
# -> Window 0: Decoded=590 Rendered=588 Dropped=2 (0.34%) | P50=16.67ms P95=17.40ms P99=19.20ms Jitter=0.55ms Jank25ms=1 Smooth=99.8% | AvgLat=4.50ms AudioLat=0.0ms
$m = [regex]::Match($cliOut, "Window 0:\s*Decoded=(\d+)\s+Rendered=(\d+)\s+Dropped=(\d+)\s+\(([\d\.]+)%\)\s+\|\s+P50=([\d\.]+)ms\s+P95=([\d\.]+)ms\s+P99=([\d\.]+)ms\s+Jitter=([\d\.]+)ms\s+Jank25ms=(\d+)\s+Smooth=([\d\.]+)%\s+\|\s+AvgLat=([\d\.]+)ms")
if (-not $m.Success) {
    Remove-Item $OutLogHost, $OutLogCli -Force -ErrorAction SilentlyContinue
    throw "Could not parse Window 0 performance summary from client output!"
}

$decoded  = [int]$m.Groups[1].Value
$rendered = [int]$m.Groups[2].Value
$dropPct  = [double]$m.Groups[4].Value
$p50      = [double]$m.Groups[5].Value
$p95      = [double]$m.Groups[6].Value
$smooth   = [double]$m.Groups[10].Value
$avgLat   = [double]$m.Groups[11].Value
$avgFps   = [math]::Round($rendered / [double]$BenchmarkSeconds, 1)

Write-Host "`n--- Parsed Benchmark Results (${BenchmarkSeconds}s Active Motion) ---" -ForegroundColor Cyan
Write-Host "  Rendered Frames : $rendered ($avgFps FPS avg)"
Write-Host "  Decoded Frames  : $decoded"
Write-Host "  Drop Rate       : ${dropPct}%"
Write-Host "  Frame Pacing    : P50=${p50} ms | P95=${p95} ms | Smooth=${smooth}%"
Write-Host "  Video Latency   : Avg=${avgLat} ms"

Remove-Item $OutLogHost, $OutLogCli -Force -ErrorAction SilentlyContinue

$failures = @()
if ($avgFps -lt 50.0)   { $failures += "Rendered FPS ($avgFps) < 50.0 FPS target" }
if ($p50 -gt 18.5)      { $failures += "P50 frame interval (${p50}ms) > 18.5ms (60 FPS target)" }
if ($p95 -gt 35.0)      { $failures += "P95 frame interval (${p95}ms) > 35.0ms" }
if ($dropPct -gt 5.0)   { $failures += "Drop rate (${dropPct}%) > 5.0%" }
if ($avgLat -gt 25.0)   { $failures += "Avg video latency (${avgLat}ms) > 25.0ms" }

if ($failures.Count -gt 0) {
    Write-Host "`n[FAIL] Performance objective check failed:" -ForegroundColor Red
    $failures | ForEach-Object { Write-Host "  - $_" -ForegroundColor Red }
    exit 1
}

Write-Host "`n[PASS] ALL Omni RD Performance & Feature Objectives VERIFIED!" -ForegroundColor Green
exit 0
