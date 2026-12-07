param(
    [string]$BinDir = (Join-Path (Split-Path -Parent $PSScriptRoot) "build\Release"),
    [int]$VideoPort = 48130,
    [int]$InputPort = 48131
)

$ErrorActionPreference = "Stop"

$root = Split-Path -Parent $PSScriptRoot
$cmake = "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
if (-not (Test-Path $cmake)) { $cmake = "cmake.exe" }

Write-Host "[RdpLockTest 1/2] Building & running C++ unit test suite (omni_rd_tests)..." -ForegroundColor Cyan
& $cmake -B (Join-Path $root "build") -S $root | Out-Null
& $cmake --build (Join-Path $root "build") --config Release --target omni_rd_tests omni_vcam
if ($LASTEXITCODE -ne 0) {
    throw "[RdpLockTest] FAIL: omni_rd_tests failed to build (exit=$LASTEXITCODE)"
}

$unitTestExe = Join-Path $BinDir "omni_rd_tests.exe"
if (-not (Test-Path $unitTestExe)) { throw "Missing $unitTestExe" }

& $unitTestExe
if ($LASTEXITCODE -ne 0) {
    throw "[RdpLockTest] FAIL: omni_rd_tests.exe failed (exit=$LASTEXITCODE)"
}

Write-Host "`n[RdpLockTest 2/2] Running live Host UDP SESSION_MODE_RDP_LOGON handshake test..." -ForegroundColor Cyan
$hostExe = Join-Path $BinDir "omni_host.exe"
if (-not (Test-Path $hostExe)) { throw "Missing $hostExe" }

$logDir = Join-Path $env:TEMP ("OmniRD_RdpTestLogs_" + [guid]::NewGuid().ToString("N").Substring(0, 8))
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

$hostProc = Start-Process -FilePath $hostExe -ArgumentList "--client-ip 127.0.0.1 --port $VideoPort --input-port $InputPort --duration 8" -PassThru -WindowStyle Hidden

$udp = $null
try {
    $deadline = (Get-Date).AddSeconds(6)
    $hostReady = $false
    while ((Get-Date) -lt $deadline) {
        if ($hostProc.HasExited) { break }
        $liveContent = Read-LogTailFromOffset $unifiedHostLog $hostLogOffset
        if ($liveContent -and ($liveContent -match "EnumerateActiveOutputs|Started ===")) {
            $hostReady = $true
            break
        }
        Start-Sleep -Milliseconds 150
    }
    if (-not $hostReady) {
        Write-Host "[RdpLockTest] Warning: Host readiness poll elapsed; attempting UDP handshake anyway..." -ForegroundColor Yellow
    }
    Start-Sleep -Milliseconds 250

    $udp = New-Object System.Net.Sockets.UdpClient($VideoPort)
    $udp.Client.ReceiveTimeout = 500

    # Build 212-byte SessionAuthRequestPacket (INPUT_MSG_AUTH_LOGON = 11, SESSION_MODE_RDP_LOGON = 1)
    $req = New-Object byte[] 212
    $req[0] = 11
    $req[1] = 1
    $portBytes = [BitConverter]::GetBytes([uint16]$VideoPort)
    [Array]::Copy($portBytes, 0, $req, 2, 2)

    $enc = [System.Text.Encoding]::ASCII
    $userBytes = $enc.GetBytes("__omni_rd_nonexistent_9999__")
    $domBytes  = $enc.GetBytes(".")
    $pwBytes   = $enc.GetBytes("invalid_pw_123!")
    [Array]::Copy($userBytes, 0, $req, 4, [Math]::Min($userBytes.Length, 63))
    [Array]::Copy($domBytes, 0, $req, 68, [Math]::Min($domBytes.Length, 63))
    [Array]::Copy($pwBytes, 0, $req, 132, [Math]::Min($pwBytes.Length, 63))
    $req[211] = 2 # requested_monitors = 2

    $remoteEp = New-Object System.Net.IPEndPoint([System.Net.IPAddress]::Loopback, 0)
    $authResp = $null
    $rxDeadline = (Get-Date).AddSeconds(4)

    $sentAt = [DateTime]::MinValue
    while ((Get-Date) -lt $rxDeadline) {
        if (((Get-Date) - $sentAt).TotalMilliseconds -ge 500) {
            [void]$udp.Send($req, $req.Length, "127.0.0.1", $InputPort)
            $sentAt = Get-Date
        }
        try {
            $pkt = $udp.Receive([ref]$remoteEp)
            if ($pkt.Length -ge (16 + 164) -and $pkt[0] -eq 252) {
                $status      = $pkt[16]
                $sessionMode = $pkt[17]
                $activeMons  = $pkt[18]
                $msgBytes    = New-Object byte[] 160
                [Array]::Copy($pkt, 20, $msgBytes, 0, 160)
                $nullIdx     = [Array]::IndexOf($msgBytes, [byte]0)
                $msgLen      = if ($nullIdx -ge 0) { $nullIdx } else { 160 }
                $msgText     = $enc.GetString($msgBytes, 0, $msgLen)
                $authResp = [PSCustomObject]@{
                    Status         = $status
                    SessionMode    = $sessionMode
                    ActiveMonitors = $activeMons
                    Message        = $msgText
                }
                break
            }
        } catch [System.Net.Sockets.SocketException] {
            # Timeout waiting on next UDP packet; retry until rxDeadline
        }
    }

    if (-not $authResp) {
        throw "[RdpLockTest] FAIL: Timed out waiting for STREAM_ID_AUTH_RESULT (252) on UDP :$VideoPort"
    }

    Write-Host ("[RdpLockTest] Wire AuthResponse -> Status={0} SessionMode={1} ActiveMonitors={2} Msg='{3}'" -f `
        $authResp.Status, $authResp.SessionMode, $authResp.ActiveMonitors, $authResp.Message) -ForegroundColor Gray

    if ($authResp.Status -ne 1) {
        throw "[RdpLockTest] FAIL: Expected AUTH_STATUS_INVALID_CREDENTIALS (1), got $($authResp.Status)"
    }
    if ($authResp.SessionMode -ne 1) {
        throw "[RdpLockTest] FAIL: Expected SESSION_MODE_RDP_LOGON (1), got $($authResp.SessionMode)"
    }
    if ([string]::IsNullOrWhiteSpace($authResp.Message)) {
        throw "[RdpLockTest] FAIL: AuthResponse contained an empty error message"
    }
} finally {
    $env:OMNI_RD_LOG_DIR = $prevOmniLogDir
    if ($udp) { $udp.Close() }
    if ($hostProc -and -not $hostProc.HasExited) {
        [void]$hostProc.WaitForExit(15000)
        if (-not $hostProc.HasExited) {
            $hostProc | Stop-Process -Force -ErrorAction SilentlyContinue
        }
    }
}

if ($hostProc.ExitCode -ne 0) {
    throw "[RdpLockTest] FAIL: Host exited with non-zero code $($hostProc.ExitCode)"
}

Start-Sleep -Milliseconds 250
$hostLog = Get-Item $unifiedHostLog -ErrorAction SilentlyContinue

if (-not $hostLog) { throw "[RdpLockTest] FAIL: No host log file generated!" }
$hostContent = Read-LogTailFromOffset $hostLog.FullName $hostLogOffset
$hostErrors = ([regex]::Matches($hostContent, "\[ERROR\]")).Count
if ($hostErrors -gt 0) {
    throw "[RdpLockTest] FAIL: Host recorded $hostErrors [ERROR] entries in $($hostLog.FullName)"
}

Write-Host "[RdpLockTest] PASSED: Unit tests + live SESSION_MODE_RDP_LOGON wire handshake succeeded (0 errors)." -ForegroundColor Green
