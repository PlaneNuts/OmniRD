param(
    [string]$BinDir = (Join-Path $PSScriptRoot "build\Release"),
    [int]$VideoPort = 48110,
    [int]$InputPort = 48111
)

$ErrorActionPreference = "Stop"

$hostExe = Join-Path $BinDir "sonic_host.exe"
$clientExe = Join-Path $BinDir "sonic_client.exe"

if (-not (Test-Path $hostExe)) { throw "Missing $hostExe" }
if (-not (Test-Path $clientExe)) { throw "Missing $clientExe" }

$logDir = Join-Path $env:ProgramData "Sonic_VD\logs"
$testStart = Get-Date

Write-Host "[SmokeTest] Starting Host on 127.0.0.1:$VideoPort/$InputPort (duration 12s)..." -ForegroundColor Cyan
$hostProc = Start-Process -FilePath $hostExe -ArgumentList "--client-ip 127.0.0.1 --port $VideoPort --input-port $InputPort --duration 12" -PassThru -WindowStyle Hidden

$hostReady = $false
$pollDeadline = (Get-Date).AddSeconds(10)
while ((Get-Date) -lt $pollDeadline) {
    if ($hostProc.HasExited) { break }
    $liveHostLog = Get-ChildItem $logDir -Filter "sonic_host_*.log" -ErrorAction SilentlyContinue | Where-Object { $_.LastWriteTime -ge $testStart.AddSeconds(-2) } | Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if ($liveHostLog) {
        $liveContent = Get-Content $liveHostLog.FullName -Raw -ErrorAction SilentlyContinue
        if ($liveContent -and ($liveContent -match "Frame #5 encoded")) {
            $hostReady = $true
            break
        }
    }
    Start-Sleep -Milliseconds 250
}
if (-not $hostReady) {
    Write-Host "[SmokeTest] Warning: Host did not reach Frame #5 within 10s poll; launching client anyway..." -ForegroundColor Yellow
}

Write-Host "[SmokeTest] Starting Client -> 127.0.0.1:$VideoPort/$InputPort (duration 4s)..." -ForegroundColor Cyan
$clientProc = Start-Process -FilePath $clientExe -ArgumentList "--host-ip 127.0.0.1 --port $VideoPort --input-port $InputPort --monitors 1 --duration 4 --no-mic" -PassThru -WindowStyle Hidden

$clientExited = $clientProc.WaitForExit(15000)
if (-not $clientExited) {
    $clientProc | Stop-Process -Force
    $hostProc | Stop-Process -Force -ErrorAction SilentlyContinue
    throw "[SmokeTest] FAIL: Client did not exit within timeout!"
}

$hostExited = $hostProc.WaitForExit(15000)
if (-not $hostExited) {
    $hostProc | Stop-Process -Force
    throw "[SmokeTest] FAIL: Host did not exit within timeout!"
}

if ($clientProc.ExitCode -ne 0) {
    throw "[SmokeTest] FAIL: Client exited with code $($clientProc.ExitCode)"
}
if ($hostProc.ExitCode -ne 0) {
    throw "[SmokeTest] FAIL: Host exited with code $($hostProc.ExitCode)"
}

Start-Sleep -Milliseconds 300

$hostLog = Get-ChildItem $logDir -Filter "sonic_host_*.log" | Where-Object { $_.LastWriteTime -ge $testStart.AddSeconds(-2) } | Sort-Object LastWriteTime -Descending | Select-Object -First 1
$clientLog = Get-ChildItem $logDir -Filter "sonic_client_*.log" | Where-Object { $_.LastWriteTime -ge $testStart.AddSeconds(-2) } | Sort-Object LastWriteTime -Descending | Select-Object -First 1

if (-not $hostLog) { throw "[SmokeTest] FAIL: No host log file generated!" }
if (-not $clientLog) { throw "[SmokeTest] FAIL: No client log file generated!" }

$hostContent = Get-Content $hostLog.FullName -Raw
$clientContent = Get-Content $clientLog.FullName -Raw

$hostEncoded = ($hostContent -match "Frame #5 encoded")
$clientRendered = ($clientContent -match "Frame #5 \| FPS:")
$clientErrors = ([regex]::Matches($clientContent, "\[ERROR\]")).Count
$hostErrors = ([regex]::Matches($hostContent, "\[ERROR\]")).Count

Write-Host "[SmokeTest] Host Log  : $($hostLog.Name)" -ForegroundColor Gray
Write-Host "[SmokeTest] Client Log: $($clientLog.Name)" -ForegroundColor Gray
Write-Host "[SmokeTest] Host Encoded >= 5 frames   : $hostEncoded"
Write-Host "[SmokeTest] Client Rendered >= 5 frames: $clientRendered"
Write-Host "[SmokeTest] Host/Client [ERROR] count  : $hostErrors / $clientErrors"

if (-not $hostEncoded) {
    throw "[SmokeTest] FAIL: Host did not encode >= 5 frames! Check $($hostLog.FullName)"
}
if (-not $clientRendered) {
    throw "[SmokeTest] FAIL: Client did not render >= 5 frames! Check $($clientLog.FullName)"
}
if ($clientErrors -gt 0) {
    throw "[SmokeTest] FAIL: Client logged $clientErrors error(s)! Check $($clientLog.FullName)"
}

Write-Host "[SmokeTest] PASS! End-to-end capture -> encode -> UDP -> decode -> render verified." -ForegroundColor Green
