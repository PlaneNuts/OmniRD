param(
    [string]$BinDir = (Join-Path (Split-Path -Parent $PSScriptRoot) "build\Release"),
    [int]$VideoPort = 48110,
    [int]$InputPort = 48111
)

$ErrorActionPreference = "Stop"

$hostExe = Join-Path $BinDir "omni_host.exe"
$clientExe = Join-Path $BinDir "omni_client.exe"

if (-not (Test-Path $hostExe)) { throw "Missing $hostExe" }
if (-not (Test-Path $clientExe)) { throw "Missing $clientExe" }

$logDir = Join-Path $env:TEMP ("OmniRD_LoopbackLogs_" + [guid]::NewGuid().ToString("N").Substring(0, 8))
New-Item -ItemType Directory -Force -Path $logDir | Out-Null
$prevOmniLogDir = $env:OMNI_RD_LOG_DIR
$env:OMNI_RD_LOG_DIR = $logDir
$unifiedHostLog = Join-Path $logDir "omni_host.log"
$hostLogOffset = if (Test-Path $unifiedHostLog) { (Get-Item $unifiedHostLog).Length } else { 0L }
$testStart = Get-Date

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

Write-Host "[SmokeTest] Starting Host on 127.0.0.1:$VideoPort/$InputPort (duration 14s)..." -ForegroundColor Cyan
$hostProc = Start-Process -FilePath $hostExe -ArgumentList "--client-ip 127.0.0.1 --port $VideoPort --input-port $InputPort --duration 14" -PassThru -WindowStyle Hidden

$hostReady = $false
$pollDeadline = (Get-Date).AddSeconds(6)
while ((Get-Date) -lt $pollDeadline) {
    if ($hostProc.HasExited) { break }
    $liveContent = Read-LogTailFromOffset $unifiedHostLog $hostLogOffset
    if ($liveContent -and ($liveContent -match "EnumerateActiveOutputs|Started ===")) {
        $hostReady = $true
        break
    }
    Start-Sleep -Milliseconds 150
}
Start-Sleep -Milliseconds 300
if (-not $hostReady) {
    Write-Host "[SmokeTest] Warning: Host did not log startup within 6s poll; launching client anyway..." -ForegroundColor Yellow
}

Write-Host "[SmokeTest] Starting Client -> 127.0.0.1:$VideoPort/$InputPort (duration 6s)..." -ForegroundColor Cyan
$clientProc = Start-Process -FilePath $clientExe -ArgumentList "--host-ip 127.0.0.1 --port $VideoPort --input-port $InputPort --monitors 1 --duration 6 --no-mic" -PassThru -WindowStyle Hidden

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

$hostLog = Get-Item $unifiedHostLog -ErrorAction SilentlyContinue
$clientLog = Get-ChildItem $logDir -Filter "omni_client_*.log" | Where-Object { $_.LastWriteTime -ge $testStart.AddSeconds(-2) } | Sort-Object LastWriteTime -Descending | Select-Object -First 1

if (-not $hostLog) { throw "[SmokeTest] FAIL: No host log file generated!" }
if (-not $clientLog) { throw "[SmokeTest] FAIL: No client log file generated!" }

$hostContent = Read-LogTailFromOffset $hostLog.FullName $hostLogOffset
$clientContent = Get-Content $clientLog.FullName -Raw

$hostEncoded = ($hostContent -match "Frame #5 encoded")
$clientRendered = ($clientContent -match "Frame #5 \| FPS:")
$sumMatch = [regex]::Match($clientContent, "\[Summary\] Stream 0: Decoded=(\d+) \| Rendered=(\d+)")
$decCount = if ($sumMatch.Success) { [int]$sumMatch.Groups[1].Value } else { 0 }
$renCount = if ($sumMatch.Success) { [int]$sumMatch.Groups[2].Value } else { 0 }
$hostPerfCount = ([regex]::Matches($hostContent, "\[PERF \]")).Count
$clientPerfCount = ([regex]::Matches($clientContent, "\[PERF \]")).Count
$clientActCount = ([regex]::Matches($clientContent, "\[ACTN \]")).Count
$clientErrors = ([regex]::Matches($clientContent, "\[ERROR\]")).Count
$hostErrors = ([regex]::Matches($hostContent, "\[ERROR\]")).Count

Write-Host "[SmokeTest] Host Log  : $($hostLog.Name)" -ForegroundColor Gray
Write-Host "[SmokeTest] Client Log: $($clientLog.Name)" -ForegroundColor Gray
Write-Host "[SmokeTest] Host Encoded >= 5 frames   : $hostEncoded"
Write-Host "[SmokeTest] Client Rendered >= 5 frames: $clientRendered (Decoded=$decCount Rendered=$renCount)"
Write-Host "[SmokeTest] Telemetry (Host/Client)    : [PERF] $hostPerfCount/$clientPerfCount | [ACTN] Client=$clientActCount"
Write-Host "[SmokeTest] Host/Client [ERROR] count  : $hostErrors / $clientErrors"

if (-not $hostEncoded) {
    throw "[SmokeTest] FAIL: Host did not encode >= 5 frames! Check $($hostLog.FullName)"
}
if (-not $clientRendered -or $renCount -lt 30) {
    throw "[SmokeTest] FAIL: Client did not decode & render >= 30 frames ($renCount < 30)! Check $($clientLog.FullName)"
}
if ($hostPerfCount -eq 0 -or $clientPerfCount -eq 0 -or $clientActCount -lt 2) {
    throw "[SmokeTest] FAIL: Expected [PERF ] and [ACTN ] telemetry missing (HostPerf=$hostPerfCount ClientPerf=$clientPerfCount ClientAct=$clientActCount)"
}
if ($hostErrors -gt 0 -or $clientErrors -gt 0) {
    throw "[SmokeTest] FAIL: Errors detected (Host=$hostErrors, Client=$clientErrors)! Check $($hostLog.FullName) / $($clientLog.FullName)"
}

Write-Host "[SmokeTest] PASS! End-to-end capture -> encode -> UDP (Striped FEC) -> decode -> render + [PERF]/[ACTN] verified." -ForegroundColor Green
