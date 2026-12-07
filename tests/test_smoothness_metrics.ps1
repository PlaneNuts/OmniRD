param(
    [string]$BinDir = (Join-Path (Split-Path -Parent $PSScriptRoot) "build\Release"),
    [int]$DurationSeconds = 10,
    [int]$VideoPort = 48140,
    [int]$InputPort = 48141
)

$ErrorActionPreference = "Stop"

$hostExe = Join-Path $BinDir "omni_host.exe"
$clientExe = Join-Path $BinDir "omni_client.exe"

if (-not (Test-Path $hostExe)) { throw "Missing $hostExe" }
if (-not (Test-Path $clientExe)) { throw "Missing $clientExe" }

$logDir = Join-Path $env:TEMP ("OmniRD_SmoothLogs_" + [guid]::NewGuid().ToString("N").Substring(0, 8))
New-Item -ItemType Directory -Force -Path $logDir | Out-Null
$prevOmniLogDir = $env:OMNI_RD_LOG_DIR
$env:OMNI_RD_LOG_DIR = $logDir

function Start-SmoothnessStressPattern {
    # Renders a high-frequency moving gradient + scrolling text grid (~60 Hz) to force every frame dirty
    $script = @'
Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
$form = New-Object System.Windows.Forms.Form
$form.Text = "Omni_RD Quantitative Smoothness & Drop Pattern (60 Hz)"
$form.Width = 960
$form.Height = 540
$form.StartPosition = "Manual"
$form.Location = New-Object System.Drawing.Point(60, 60)
$form.FormBorderStyle = "FixedToolWindow"
$form.TopMost = $true
$form.GetType().GetProperty("DoubleBuffered", [System.Reflection.BindingFlags]"Instance,NonPublic").SetValue($form, $true, $null)
$script:tick = 0
$timer = New-Object System.Windows.Forms.Timer
$timer.Interval = 15
$timer.Add_Tick({
    $script:tick++
    $form.Invalidate()
})
$font = New-Object System.Drawing.Font("Consolas", 14, [System.Drawing.FontStyle]::Bold)
$form.Add_Paint({
    param($s, $e)
    $g = $e.Graphics
    $w = $form.ClientSize.Width
    $h = $form.ClientSize.Height
    $g.Clear([System.Drawing.Color]::FromArgb(10, 14, 22))
    $x1 = ($script:tick * 17) % [Math]::Max(1, $w - 90)
    $x2 = ($script:tick * 23) % [Math]::Max(1, $w - 60)
    $b1 = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(0, 255, 110))
    $b2 = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(56, 189, 248))
    $b3 = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(245, 158, 11))
    $g.FillRectangle($b1, $x1, 40, 90, 160)
    $g.FillRectangle($b2, ($w - 60 - $x2), 230, 60, 140)
    $g.FillRectangle($b3, $x2, 390, 80, 90)
    $g.DrawString("FRAME COUNTER #" + $script:tick + "  |  SMOOTHNESS TEST @ 60Hz", $font, $b1, 24, 12)
    $b1.Dispose(); $b2.Dispose(); $b3.Dispose()
})
$closeTimer = New-Object System.Windows.Forms.Timer
$closeTimer.Interval = 25000
$closeTimer.Add_Tick({ $form.Close() })
$timer.Start()
$closeTimer.Start()
[System.Windows.Forms.Application]::Run($form)
'@
    $encoded = [Convert]::ToBase64String([System.Text.Encoding]::Unicode.GetBytes($script))
    return Start-Process -FilePath "powershell.exe" -ArgumentList "-NoProfile -ExecutionPolicy Bypass -STA -EncodedCommand $encoded" -PassThru -WindowStyle Hidden
}

Write-Host "====================================================================" -ForegroundColor Green
Write-Host " Omni_RD Quantitative Frame-Drop & Smoothness Benchmark" -ForegroundColor Green
Write-Host " Duration: $DurationSeconds s | Ports: :$VideoPort / :$InputPort" -ForegroundColor Green
Write-Host "====================================================================" -ForegroundColor Green

$patternProc = Start-SmoothnessStressPattern
Start-Sleep -Milliseconds 450

$unifiedHostLog = Join-Path $logDir "omni_host.log"
$hostLogOffset = if (Test-Path $unifiedHostLog) { (Get-Item $unifiedHostLog).Length } else { 0L }

function Read-LogTailFromOffset([string]$Path, [long]$Offset) {
    if (-not (Test-Path $Path)) { return "" }
    $fs = [System.IO.File]::Open($Path, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
    try {
        if ($fs.Length -lt $Offset) { $Offset = 0L }
        $fs.Seek($Offset, [System.IO.SeekOrigin]::Begin) | Out-Null
        $sr = New-Object System.IO.StreamReader($fs, [System.Text.Encoding]::UTF8, $true)
        return $sr.ReadToEnd()
    } finally {
        $fs.Dispose()
    }
}

$startTime = Get-Date
$hostDur = $DurationSeconds + 2
$hProc = $null
$cProc = $null

try {
    $hProc = Start-Process -FilePath $hostExe -ArgumentList "--client-ip 127.0.0.1 --port $VideoPort --input-port $InputPort --duration $hostDur" -PassThru -WindowStyle Hidden

    $deadline = (Get-Date).AddSeconds(6)
    while ((Get-Date) -lt $deadline) {
        if ($hProc.HasExited) { break }
        $liveHost = Read-LogTailFromOffset $unifiedHostLog $hostLogOffset
        if ($liveHost -and ($liveHost -match "EnumerateActiveOutputs|Started ===")) {
            break
        }
        Start-Sleep -Milliseconds 150
    }
    Start-Sleep -Milliseconds 300

    $cArgs = "--host-ip 127.0.0.1 --port $VideoPort --input-port $InputPort --duration $DurationSeconds --no-mic --show-fps --size 1280 720"
    $cProc = Start-Process -FilePath $clientExe -ArgumentList $cArgs -PassThru -WindowStyle Hidden

    if (-not $cProc.WaitForExit(($DurationSeconds + 20) * 1000)) {
        throw "Client exceeded timeout waiting to exit cleanly"
    }
    if (-not $hProc.WaitForExit(($hostDur + 15) * 1000)) {
        throw "Host exceeded timeout waiting to exit cleanly"
    }
}
finally {
    $env:OMNI_RD_LOG_DIR = $prevOmniLogDir
    if ($patternProc -and -not $patternProc.HasExited) { $patternProc | Stop-Process -Force -ErrorAction SilentlyContinue }
    if ($cProc -and -not $cProc.HasExited) { $cProc | Stop-Process -Force -ErrorAction SilentlyContinue }
    if ($hProc -and -not $hProc.HasExited) { $hProc | Stop-Process -Force -ErrorAction SilentlyContinue }
}

$hLog = Get-Item $unifiedHostLog -ErrorAction SilentlyContinue
$cLog = Get-ChildItem $logDir -Filter "omni_client_*.log" | Where-Object { $_.LastWriteTime -ge $startTime.AddSeconds(-2) } | Sort-Object LastWriteTime -Descending | Select-Object -First 1

if (-not $hLog -or -not $cLog) {
    throw "Missing host or client log files after benchmark run"
}

$hText = Read-LogTailFromOffset $hLog.FullName $hostLogOffset
$cText = Get-Content $cLog.FullName -Raw

$hostPerfMatches = [regex]::Matches($hText, '\[Stream 0[^\]]+\] CapFps=([0-9.]+) CapAvgMs=([0-9.]+)[^\r\n]*EncFps=([0-9.]+) EncAvgMs=([0-9.]+)[^\r\n]*\(([^)]+)\)')
$clientPerfMatches = [regex]::Matches($cText, '\[Stream 0[^\]]+\] RenFps=([0-9.]+)[^\r\n]*DecFps=([0-9.]+)[^\r\n]*Drop=(\d+) DropPct=([0-9.]+)% P50=([0-9.]+)ms P95=([0-9.]+)ms P99=([0-9.]+)ms Jitter=([0-9.]+)ms Jank25ms=(\d+) Freeze50ms=(\d+) Smoothness=([0-9.]+)% VideoLat=([0-9.]+)ms AudioLat=([-0-9.]+)ms \| Mode=(\S+)')
$summaryMatch = [regex]::Match($cText, '\[Summary\] Stream 0: Decoded=(\d+) \| Rendered=(\d+) \| Dropped=(\d+) \| DropPct=([0-9.]+)% \| P50=([0-9.]+)ms \| P95=([0-9.]+)ms \| P99=([0-9.]+)ms \| Jitter=([0-9.]+)ms \| Jank25ms=(\d+) \| Freeze50ms=(\d+) \| Smoothness=([0-9.]+)% \| AvgLatency=([0-9.]+)ms \| AudioLatency=([-0-9.]+)ms \| Mode=(\S+)')

if (-not $summaryMatch.Success) {
    throw "Client summary line missing from $($cLog.FullName)"
}

$decoded     = [int]$summaryMatch.Groups[1].Value
$rendered    = [int]$summaryMatch.Groups[2].Value
$dropped     = [int]$summaryMatch.Groups[3].Value
$dropPct     = [double]$summaryMatch.Groups[4].Value
$p50         = [double]$summaryMatch.Groups[5].Value
$p95         = [double]$summaryMatch.Groups[6].Value
$p99         = [double]$summaryMatch.Groups[7].Value
$jitter      = [double]$summaryMatch.Groups[8].Value
$jank25      = [int]$summaryMatch.Groups[9].Value
$freeze50    = [int]$summaryMatch.Groups[10].Value
$smoothness  = [double]$summaryMatch.Groups[11].Value
$avgVidLat   = [double]$summaryMatch.Groups[12].Value
$audioLat    = [double]$summaryMatch.Groups[13].Value
$decMode     = $summaryMatch.Groups[14].Value

$capFpsPeak = 0.0
$encFpsPeak = 0.0
$encMode = "unknown"
foreach ($m in $hostPerfMatches) {
    $cf = [double]$m.Groups[1].Value
    $ef = [double]$m.Groups[3].Value
    if ($cf -gt $capFpsPeak) { $capFpsPeak = $cf }
    if ($ef -gt $encFpsPeak) { $encFpsPeak = $ef }
    $encMode = $m.Groups[5].Value
}

$renFpsAvg = 0.0
if ($clientPerfMatches.Count -gt 0) {
    $sumFps = 0.0
    foreach ($m in $clientPerfMatches) { $sumFps += [double]$m.Groups[1].Value }
    $renFpsAvg = [Math]::Round($sumFps / $clientPerfMatches.Count, 1)
}

Write-Host ""
Write-Host "---------------- Quantitative Scorecard ----------------" -ForegroundColor Cyan
Write-Host ("  Host Capture Peak FPS : {0:N1} fps | Encoder Peak FPS: {1:N1} fps ({2})" -f $capFpsPeak, $encFpsPeak, $encMode)
Write-Host ("  Client Avg Render FPS : {0:N1} fps | Decoder Mode: {1}" -f $renFpsAvg, $decMode)
Write-Host ("  Frames Decoded/Render : {0} decoded / {1} rendered" -f $decoded, $rendered)
Write-Host ("  Dropped Frames        : {0} ({1:N2}%)" -f $dropped, $dropPct)
Write-Host ("  Frametime P50/P95/P99 : {0:N2} ms / {1:N2} ms / {2:N2} ms" -f $p50, $p95, $p99)
Write-Host ("  Pacing Jitter (StdDev): {0:N2} ms | Jank(>25ms)={1} | Freeze(>50ms)={2}" -f $jitter, $jank25, $freeze50)
Write-Host ("  Smoothness Score      : {0:N1}%" -f $smoothness)
Write-Host ("  Avg Video / Audio Lat : {0:N2} ms / {1:N1} ms" -f $avgVidLat, $audioLat)
Write-Host ("  Host Log              : {0}" -f $hLog.FullName)
Write-Host ("  Client Log            : {0}" -f $cLog.FullName)
Write-Host "------------------------------------------------------" -ForegroundColor Cyan

# Thresholds appropriate even inside nested/Basic-Render VMs (and far stricter on physical GPU)
if ($rendered -lt 30) { throw "FAIL: Too few rendered frames ($rendered)" }
if ($dropPct -gt 10.0) { throw "FAIL: Drop percentage $dropPct% exceeds 10% threshold" }
if ($smoothness -lt 70.0) { throw "FAIL: Smoothness score $smoothness% below 70% threshold" }

Write-Host "[RESULT] test_smoothness_metrics.ps1 PASSED! (Drop=$dropPct%, Smoothness=$smoothness%)" -ForegroundColor Green
