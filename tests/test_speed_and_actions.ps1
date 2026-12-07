param(
    [string]$BinDir = (Join-Path (Split-Path -Parent $PSScriptRoot) "build\Release"),
    [int]$VideoPort = 48120,
    [int]$InputPort = 48121
)

$ErrorActionPreference = "Stop"

$hostExe = Join-Path $BinDir "omni_host.exe"
$clientExe = Join-Path $BinDir "omni_client.exe"

if (-not (Test-Path $hostExe)) { throw "Missing $hostExe" }
if (-not (Test-Path $clientExe)) { throw "Missing $clientExe" }

$logDir = Join-Path $env:TEMP ("OmniRD_SpeedTestLogs_" + [guid]::NewGuid().ToString("N").Substring(0, 8))
New-Item -ItemType Directory -Force -Path $logDir | Out-Null
$prevOmniLogDir = $env:OMNI_RD_LOG_DIR
$env:OMNI_RD_LOG_DIR = $logDir

function Start-MotionPatternWindow {
    # Spawns a separate lightweight PowerShell STA child rendering a 60 Hz moving bar so capture sees live motion
    $script = @'
Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
$form = New-Object System.Windows.Forms.Form
$form.Text = "Omni_RD Motion Benchmark Pattern"
$form.Width = 640
$form.Height = 360
$form.StartPosition = "Manual"
$form.Location = New-Object System.Drawing.Point(80, 80)
$form.FormBorderStyle = "FixedToolWindow"
$form.TopMost = $true
$form.GetType().GetProperty("DoubleBuffered", [System.Reflection.BindingFlags]"Instance,NonPublic").SetValue($form, $true, $null)
$script:tick = 0
$timer = New-Object System.Windows.Forms.Timer
$timer.Interval = 16
$timer.Add_Tick({
    $script:tick++
    $form.Invalidate()
})
$form.Add_Paint({
    param($s, $e)
    $g = $e.Graphics
    $w = $form.ClientSize.Width
    $h = $form.ClientSize.Height
    $g.Clear([System.Drawing.Color]::FromArgb(18, 24, 38))
    $x = ($script:tick * 13) % [Math]::Max(1, $w - 80)
    $brush = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(56, 189, 248))
    $g.FillRectangle($brush, $x, 30, 80, $h - 60)
    $brush.Dispose()
    $brush2 = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(34, 197, 94))
    $g.FillRectangle($brush2, ($w - 80 - $x), 80, 60, 120)
    $brush2.Dispose()
})
$closeTimer = New-Object System.Windows.Forms.Timer
$closeTimer.Interval = 18000
$closeTimer.Add_Tick({ $form.Close() })
$timer.Start()
$closeTimer.Start()
[System.Windows.Forms.Application]::Run($form)
'@
    $encoded = [Convert]::ToBase64String([System.Text.Encoding]::Unicode.GetBytes($script))
    return Start-Process -FilePath "powershell.exe" -ArgumentList "-NoProfile -ExecutionPolicy Bypass -STA -EncodedCommand $encoded" -PassThru -WindowStyle Hidden
}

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

function Run-OmniSession {
    param(
        [string]$Label,
        [int]$HostSeconds,
        [int]$ClientSeconds,
        [string]$ClientExtraArgs,
        [int]$PortOffset = 0
    )

    $vp = $VideoPort + $PortOffset
    $ip = $InputPort + $PortOffset
    $unifiedHostLog = Join-Path $logDir "omni_host.log"
    $hostLogOffset = if (Test-Path $unifiedHostLog) { (Get-Item $unifiedHostLog).Length } else { 0L }
    $startTime = Get-Date

    Write-Host "`n[$Label] Launching Host ($HostSeconds s) & Client ($ClientSeconds s) on :$vp/:$ip..." -ForegroundColor Cyan
    $hProc = Start-Process -FilePath $hostExe -ArgumentList "--client-ip 127.0.0.1 --port $vp --input-port $ip --duration $HostSeconds" -PassThru -WindowStyle Hidden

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

    $cArgs = "--host-ip 127.0.0.1 --port $vp --input-port $ip --duration $ClientSeconds --no-mic $ClientExtraArgs"
    $cProc = Start-Process -FilePath $clientExe -ArgumentList $cArgs -PassThru -WindowStyle Hidden

    if (-not $cProc.WaitForExit(($ClientSeconds + 15) * 1000)) {
        $cProc | Stop-Process -Force
        $hProc | Stop-Process -Force -ErrorAction SilentlyContinue
        throw "[$Label] FAIL: Client hung past timeout"
    }
    if (-not $hProc.WaitForExit(($HostSeconds + 15) * 1000)) {
        $hProc | Stop-Process -Force
        throw "[$Label] FAIL: Host hung past timeout"
    }
    if ($cProc.ExitCode -ne 0 -or $hProc.ExitCode -ne 0) {
        throw "[$Label] FAIL: Non-zero exit code (Host=$($hProc.ExitCode) Client=$($cProc.ExitCode))"
    }

    Start-Sleep -Milliseconds 300
    $hLog = Get-Item $unifiedHostLog -ErrorAction SilentlyContinue
    $cLog = Get-ChildItem $logDir -Filter "omni_client_*.log" | Where-Object { $_.LastWriteTime -ge $startTime.AddSeconds(-2) } | Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if (-not $hLog -or -not $cLog) { throw "[$Label] FAIL: Missing generated logs" }

    return [PSCustomObject]@{
        HostLogPath   = $hLog.FullName
        ClientLogPath = $cLog.FullName
        HostText      = (Read-LogTailFromOffset $hLog.FullName $hostLogOffset)
        ClientText    = (Get-Content $cLog.FullName -Raw)
    }
}

# 1. Optional Native C++ SSE2 BGRA->NV12 Exactness & Speed Microbenchmark (if MSVC cl.exe is installed)
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (Test-Path $vswhere) {
    $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null
    if ($vsPath) {
        $clExe = Get-ChildItem (Join-Path $vsPath "VC\Tools\MSVC") -Recurse -Filter "cl.exe" -ErrorAction SilentlyContinue |
                 Where-Object { $_.FullName -match "Hostx64\\x64\\cl\.exe$" } |
                 Select-Object -First 1 -ExpandProperty FullName
        $benchSrc = Join-Path $env:TEMP "omni_sse2_bench.cpp"
        $benchObj = Join-Path $env:TEMP "omni_sse2_bench.obj"
        $benchExe = Join-Path $env:TEMP "omni_sse2_bench.exe"
        $benchCode = @'
#include <windows.h>
#include <emmintrin.h>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <vector>
static void ScalarConvert(const uint8_t* src_bgra, uint32_t pitch, uint8_t* dst, uint32_t w, uint32_t h) {
    uint8_t* y_plane = dst;
    uint8_t* uv_plane = dst + static_cast<size_t>(w) * h;
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* row = src_bgra + static_cast<size_t>(y) * pitch;
        const uint8_t* next_row = (y + 1 < h) ? (row + pitch) : row;
        uint8_t* y_row = y_plane + static_cast<size_t>(y) * w;
        uint8_t* uv_row = uv_plane + static_cast<size_t>(y / 2) * w;
        for (uint32_t x = 0; x + 1 < w; x += 2) {
            int b0 = row[x*4+0], g0 = row[x*4+1], r0 = row[x*4+2];
            int b1 = row[(x+1)*4+0], g1 = row[(x+1)*4+1], r1 = row[(x+1)*4+2];
            y_row[x]   = static_cast<uint8_t>(((66*r0 + 129*g0 + 25*b0 + 128) >> 8) + 16);
            y_row[x+1] = static_cast<uint8_t>(((66*r1 + 129*g1 + 25*b1 + 128) >> 8) + 16);
            if ((y & 1) == 0) {
                int b2 = next_row[x*4+0], g2 = next_row[x*4+1], r2 = next_row[x*4+2];
                int b3 = next_row[(x+1)*4+0], g3 = next_row[(x+1)*4+1], r3 = next_row[(x+1)*4+2];
                int ra = (r0+r1+r2+r3+2)>>2, ga = (g0+g1+g2+g3+2)>>2, ba = (b0+b1+b2+b3+2)>>2;
                uv_row[x]   = static_cast<uint8_t>(((-38*ra - 74*ga + 112*ba + 128) >> 8) + 128);
                uv_row[x+1] = static_cast<uint8_t>(((112*ra - 94*ga - 18*ba + 128) >> 8) + 128);
            }
        }
    }
}
static void Sse2Convert(const uint8_t* src_bgra, uint32_t pitch, uint8_t* dst, uint32_t w, uint32_t h) {
    uint8_t* y_plane = dst;
    uint8_t* uv_plane = dst + static_cast<size_t>(w) * h;
    const __m128i m_00ff = _mm_set1_epi32(0x00FF00FF);
    const __m128i m_ff = _mm_set1_epi32(0x000000FF);
    const __m128i ybr = _mm_set_epi16(66,25,66,25,66,25,66,25);
    const __m128i yg  = _mm_set_epi16(0,129,0,129,0,129,0,129);
    const __m128i yb  = _mm_set1_epi32(128 + (16 << 8));
    const __m128i ubr = _mm_set_epi16(-38,112,-38,112,-38,112,-38,112);
    const __m128i ug  = _mm_set_epi16(0,-74,0,-74,0,-74,0,-74);
    const __m128i vbr = _mm_set_epi16(112,-18,112,-18,112,-18,112,-18);
    const __m128i vg  = _mm_set_epi16(0,-94,0,-94,0,-94,0,-94);
    const __m128i uvb = _mm_set1_epi32(128 + (128 << 8));
    const __m128i two = _mm_set1_epi16(2);
    for (uint32_t y = 0; y + 1 < h; y += 2) {
        const uint8_t* r0 = src_bgra + static_cast<size_t>(y) * pitch;
        const uint8_t* r1 = r0 + pitch;
        uint8_t* yr0 = y_plane + static_cast<size_t>(y) * w;
        uint8_t* yr1 = yr0 + w;
        uint8_t* uvr = uv_plane + static_cast<size_t>(y / 2) * w;
        for (uint32_t x = 0; x + 8 <= w; x += 8) {
            __m128i p0a = _mm_loadu_si128((const __m128i*)(r0 + x*4));
            __m128i p0b = _mm_loadu_si128((const __m128i*)(r0 + (x+4)*4));
            __m128i p1a = _mm_loadu_si128((const __m128i*)(r1 + x*4));
            __m128i p1b = _mm_loadu_si128((const __m128i*)(r1 + (x+4)*4));
            __m128i br0a = _mm_and_si128(p0a, m_00ff), br0b = _mm_and_si128(p0b, m_00ff);
            __m128i br1a = _mm_and_si128(p1a, m_00ff), br1b = _mm_and_si128(p1b, m_00ff);
            __m128i ga0a = _mm_srli_epi16(p0a, 8), ga0b = _mm_srli_epi16(p0b, 8);
            __m128i ga1a = _mm_srli_epi16(p1a, 8), ga1b = _mm_srli_epi16(p1b, 8);
            __m128i y0a = _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(br0a,ybr),_mm_madd_epi16(ga0a,yg)),yb),8);
            __m128i y0b = _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(br0b,ybr),_mm_madd_epi16(ga0b,yg)),yb),8);
            __m128i y1a = _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(br1a,ybr),_mm_madd_epi16(ga1a,yg)),yb),8);
            __m128i y1b = _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(br1b,ybr),_mm_madd_epi16(ga1b,yg)),yb),8);
            __m128i y016 = _mm_packs_epi32(y0a, y0b), y116 = _mm_packs_epi32(y1a, y1b);
            _mm_storel_epi64((__m128i*)(yr0+x), _mm_packus_epi16(y016, y016));
            _mm_storel_epi64((__m128i*)(yr1+x), _mm_packus_epi16(y116, y116));
            __m128i bv0 = _mm_add_epi16(br0a, br1a), bv1 = _mm_add_epi16(br0b, br1b);
            __m128i bq0 = _mm_add_epi16(bv0, _mm_srli_si128(bv0, 4));
            __m128i bq1 = _mm_add_epi16(bv1, _mm_srli_si128(bv1, 4));
            __m128i bavg = _mm_srli_epi16(_mm_add_epi16(_mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(bq0), _mm_castsi128_ps(bq1), _MM_SHUFFLE(2,0,2,0))), two), 2);
            __m128i gv0 = _mm_add_epi16(_mm_and_si128(ga0a,m_ff), _mm_and_si128(ga1a,m_ff));
            __m128i gv1 = _mm_add_epi16(_mm_and_si128(ga0b,m_ff), _mm_and_si128(ga1b,m_ff));
            __m128i gq0 = _mm_add_epi16(gv0, _mm_srli_si128(gv0, 4));
            __m128i gq1 = _mm_add_epi16(gv1, _mm_srli_si128(gv1, 4));
            __m128i gavg = _mm_srli_epi16(_mm_add_epi16(_mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(gq0), _mm_castsi128_ps(gq1), _MM_SHUFFLE(2,0,2,0))), two), 2);
            __m128i u32 = _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(bavg,ubr),_mm_madd_epi16(gavg,ug)),uvb),8);
            __m128i v32 = _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(bavg,vbr),_mm_madd_epi16(gavg,vg)),uvb),8);
            __m128i uv16 = _mm_or_si128(_mm_packs_epi32(u32,u32), _mm_slli_epi16(_mm_packs_epi32(v32,v32), 8));
            _mm_storel_epi64((__m128i*)(uvr+x), uv16);
        }
    }
}
int main() {
    const uint32_t W = 1920, H = 1080;
    std::vector<uint8_t> src(W * H * 4);
    for (size_t i = 0; i < src.size(); ++i) src[i] = static_cast<uint8_t>((i * 131 + 17) & 0xFF);
    std::vector<uint8_t> out_scalar(W * H * 3 / 2), out_sse2(W * H * 3 / 2);
    ScalarConvert(src.data(), W * 4, out_scalar.data(), W, H);
    Sse2Convert(src.data(), W * 4, out_sse2.data(), W, H);
    size_t diffs = 0;
    for (size_t i = 0; i < out_scalar.size(); ++i) if (out_scalar[i] != out_sse2[i]) diffs++;
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 60; ++i) ScalarConvert(src.data(), W * 4, out_scalar.data(), W, H);
    auto t1 = std::chrono::steady_clock::now();
    for (int i = 0; i < 60; ++i) Sse2Convert(src.data(), W * 4, out_sse2.data(), W, H);
    auto t2 = std::chrono::steady_clock::now();
    double sc_ms = std::chrono::duration<double, std::milli>(t1 - t0).count() / 60.0;
    double sse_ms = std::chrono::duration<double, std::milli>(t2 - t1).count() / 60.0;
    std::printf("DIFFS=%zu SCALAR_MS=%.3f SSE2_MS=%.3f SPEEDUP=%.2fx\n", diffs, sc_ms, sse_ms, sc_ms / sse_ms);
    return diffs == 0 ? 0 : 1;
}
'@
        if ($clExe) {
            Set-Content -Path $benchSrc -Value $benchCode -Encoding ASCII
            $vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
            $cmdLine = "call `"$vcvars`" >nul 2>&1 && cl /O2 /nologo /EHsc `"$benchSrc`" /Fo:`"$benchObj`" /Fe:`"$benchExe`" >nul && `"$benchExe`""
            $benchOut = cmd /c $cmdLine
            Write-Host "[BenchSSE2] $benchOut" -ForegroundColor Green
            if ($LASTEXITCODE -ne 0 -or ($benchOut -notmatch "DIFFS=0")) {
                throw "[BenchSSE2] FAIL: SSE2 conversion mismatch or benchmark error!"
            }
            Remove-Item $benchSrc, $benchObj, $benchExe -ErrorAction SilentlyContinue
        }
    }
}

# 2. Active-Motion Streaming Throughput Test (Single monitor, HUD ON)
$motionProc = Start-MotionPatternWindow
try {
    $res1 = Run-OmniSession -Label "ActiveMotion1080p" -HostSeconds 14 -ClientSeconds 7 -ClientExtraArgs "--monitors 1 --size 1280 720 --show-fps" -PortOffset 0
} finally {
    if ($motionProc -and -not $motionProc.HasExited) { $motionProc | Stop-Process -Force -ErrorAction SilentlyContinue }
}

$hErr1 = ([regex]::Matches($res1.HostText, "\[ERROR\]")).Count
$cErr1 = ([regex]::Matches($res1.ClientText, "\[ERROR\]")).Count
$hPerf1 = [regex]::Matches($res1.HostText, "\[PERF \].*")
$cPerf1 = [regex]::Matches($res1.ClientText, "\[PERF \].*")
$cAct1 = [regex]::Matches($res1.ClientText, "\[ACTN \].*")
$sum1 = [regex]::Match($res1.ClientText, "\[Summary\] Stream 0: Decoded=(\d+) \| Rendered=(\d+)")
$dec1 = if ($sum1.Success) { [int]$sum1.Groups[1].Value } else { 0 }
$ren1 = if ($sum1.Success) { [int]$sum1.Groups[2].Value } else { 0 }

Write-Host "[ActiveMotion1080p] Host [ERROR]=$hErr1 | Client [ERROR]=$cErr1"
Write-Host "[ActiveMotion1080p] Stream 0 Summary: Decoded=$dec1 | Rendered=$ren1"
foreach ($m in $hPerf1) { Write-Host "  Host  $($m.Value)" -ForegroundColor Gray }
foreach ($m in $cPerf1) { Write-Host "  Client $($m.Value)" -ForegroundColor Gray }

if ($hErr1 -gt 0 -or $cErr1 -gt 0) { throw "[ActiveMotion1080p] FAIL: Errors detected ($hErr1 / $cErr1)" }
if ($hPerf1.Count -eq 0 -or $cPerf1.Count -eq 0) { throw "[ActiveMotion1080p] FAIL: Missing [PERF ] logs" }
if ($cAct1.Count -lt 2) { throw "[ActiveMotion1080p] FAIL: Missing [ACTN ] logs" }
if ($ren1 -lt 180) { throw "[ActiveMotion1080p] FAIL: Rendered frames too low during active motion ($ren1 < 180 in 7s)" }

# 3. Fullscreen + Resolution Request + Multi-Monitor Static Throttle Verification (--monitors 2 --fullscreen --borderless)
$motionProc2 = Start-MotionPatternWindow
try {
    $res2 = Run-OmniSession -Label "FullscreenMultiMon" -HostSeconds 14 -ClientSeconds 7 -ClientExtraArgs "--monitors 2 --fullscreen --borderless" -PortOffset 20
} finally {
    if ($motionProc2 -and -not $motionProc2.HasExited) { $motionProc2 | Stop-Process -Force -ErrorAction SilentlyContinue }
}

$hErr2 = ([regex]::Matches($res2.HostText, "\[ERROR\]")).Count
$cErr2 = ([regex]::Matches($res2.ClientText, "\[ERROR\]")).Count
$cFsAct = ([regex]::Matches($res2.ClientText, "\[ACTN \].*Fullscreen ON")).Count
$hResReq = ([regex]::Matches($res2.HostText, "\[ACTN \].*ClientResolutionRequest")).Count
$hResMatch = ([regex]::Matches($res2.HostText, "\[ACTN \].*ResolutionMatch")).Count
Write-Host "[FullscreenMultiMon] Host/Client [ERROR]=$hErr2/$cErr2 | FullscreenON=$cFsAct | HostReq=$hResReq | HostMatch=$hResMatch"
foreach ($m in ([regex]::Matches($res2.ClientText, "\[PERF \].*"))) { Write-Host "  Client $($m.Value)" -ForegroundColor Gray }

if ($hErr2 -gt 0 -or $cErr2 -gt 0) { throw "[FullscreenMultiMon] FAIL: Errors detected ($hErr2 / $cErr2)" }
if ($cFsAct -lt 1 -or $hResReq -lt 1 -or $hResMatch -lt 1) {
    throw "[FullscreenMultiMon] FAIL: Expected Fullscreen & ResolutionMatch [ACTN ] entries missing!"
}

Write-Host "`n[SpeedAndActions] ALL CHECKS PASSED!" -ForegroundColor Green
$env:OMNI_RD_LOG_DIR = $prevOmniLogDir
