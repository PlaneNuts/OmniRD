param(
    [switch]$SkipSmokeTest,
    [switch]$NoBump
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$distDir = Join-Path $root "dist"
$completedDir = Join-Path $root "completed_builds"
New-Item -ItemType Directory -Force -Path $distDir | Out-Null
New-Item -ItemType Directory -Force -Path $completedDir | Out-Null

# Read semantic version from src/common/version.h and auto-increment patch if that build already exists
$versionPath = Join-Path $root "src\common\version.h"
$versionHeader = Get-Content $versionPath -Raw
$maj = 2; $min = 0; $pat = 0
if ($versionHeader -match 'OMNI_RD_VERSION_MAJOR\s+(\d+)') { $maj = [int]$Matches[1] }
if ($versionHeader -match 'OMNI_RD_VERSION_MINOR\s+(\d+)') { $min = [int]$Matches[1] }
if ($versionHeader -match 'OMNI_RD_VERSION_PATCH\s+(\d+)') { $pat = [int]$Matches[1] }
$version = "$maj.$min.$pat"

if (-not $NoBump) {
    $bumped = $false
    while (Test-Path (Join-Path $completedDir ("Omni_RD_Setup_v{0}.exe" -f $version))) {
        $pat++
        $version = "$maj.$min.$pat"
        $bumped = $true
    }
    if ($bumped) {
        $newContent = @(
            "#pragma once",
            "",
            ("#define OMNI_RD_VERSION_MAJOR {0}" -f $maj),
            ("#define OMNI_RD_VERSION_MINOR {0}" -f $min),
            ("#define OMNI_RD_VERSION_PATCH {0}" -f $pat),
            ('#define OMNI_RD_VERSION_STR   "{0}"' -f $version),
            '#define OMNI_RD_FULL_TITLE    "Omni RD v" OMNI_RD_VERSION_STR'
        ) -join "`r`n"
        Set-Content -Path $versionPath -Value $newContent -Encoding ASCII
        Write-Host ("[Version] Auto-bumped Omni_RD build version to v{0}" -f $version) -ForegroundColor Yellow
    }
}

$cmake = "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
if (-not (Test-Path $cmake)) { $cmake = "cmake.exe" }

Write-Host ("[1/3] Building Omni RD v{0} Host & Client Release binaries..." -f $version) -ForegroundColor Cyan
& $cmake -B "$root\build" -S $root
if ($LASTEXITCODE -ne 0) { throw "CMake configure failed with exit code $LASTEXITCODE" }
& $cmake --build "$root\build" --config Release --target omni_host omni_client omni_vcam omni_credprov
if ($LASTEXITCODE -ne 0) { throw "omni_host / omni_client / omni_vcam / omni_credprov build failed with exit code $LASTEXITCODE" }

if (-not $SkipSmokeTest) {
    Write-Host "[1.5/3] Running automated 127.0.0.1 loopback smoke test..." -ForegroundColor Cyan
    & (Join-Path $root "tests\test_loopback.ps1") -BinDir (Join-Path $root "build\Release")
    if ($LASTEXITCODE -ne 0) { throw "Loopback smoke test failed with exit code $LASTEXITCODE" }
}

# Touch installer_resources.rc so the newly built Host & Client binaries are always embedded into Omni_RD_Setup.exe
(Get-Item (Join-Path $root "src\installer\installer_resources.rc")).LastWriteTime = Get-Date

Write-Host ("[2/3] Packaging embedded All-In-One Setup Wizard (v{0})..." -f $version) -ForegroundColor Cyan
& $cmake --build "$root\build" --config Release --target Omni_RD_Setup
if ($LASTEXITCODE -ne 0) { throw "Omni_RD_Setup build failed with exit code $LASTEXITCODE" }

$setupExe = Join-Path $root "build\Release\Omni_RD_Setup.exe"
$distExe = Join-Path $distDir "Omni_RD_Setup.exe"
$versionedExe = Join-Path $completedDir ("Omni_RD_Setup_v{0}.exe" -f $version)

Copy-Item $setupExe $distExe -Force
Copy-Item $setupExe $versionedExe -Force

# Auto-sign executables with an Authenticode certificate so Windows Defender ML recognizes genuine builds
try {
    $cert = Get-ChildItem Cert:\CurrentUser\My -CodeSigningCert | Where-Object { $_.Subject -like "*Omni_RD*" } | Select-Object -First 1
    if (-not $cert) {
        $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject "CN=Omni_RD Development, O=Omni Remote Desktop Project" -CertStoreLocation Cert:\CurrentUser\My -NotAfter (Get-Date).AddYears(5)
    }
    if ($cert) {
        Write-Host "Signing binaries with Authenticode certificate..." -ForegroundColor Cyan
        Set-AuthenticodeSignature -FilePath $distExe -Certificate $cert | Out-Null
        Set-AuthenticodeSignature -FilePath $versionedExe -Certificate $cert | Out-Null
        Set-AuthenticodeSignature -FilePath (Join-Path $root "build\Release\omni_host.exe") -Certificate $cert | Out-Null
        Set-AuthenticodeSignature -FilePath (Join-Path $root "build\Release\omni_client.exe") -Certificate $cert | Out-Null
        $vcamDll = Join-Path $root "build\Release\omni_vcam.dll"
        if (Test-Path $vcamDll) {
            Set-AuthenticodeSignature -FilePath $vcamDll -Certificate $cert | Out-Null
        }
        $cpDll = Join-Path $root "build\Release\omni_credprov.dll"
        if (Test-Path $cpDll) {
            Set-AuthenticodeSignature -FilePath $cpDll -Certificate $cert | Out-Null
        }
    }
} catch {
    Write-Warning ("Code signing skipped: " + $_.Exception.Message)
}

$item = Get-Item $distExe
Write-Host ("[3/3] SUCCESS! Standalone All-In-One Installer ready:" -f $version) -ForegroundColor Green
Write-Host ("  -> Latest Dist   : {0} ({1:N2} MB)" -f $item.FullName, ($item.Length / 1MB)) -ForegroundColor Green
Write-Host ("  -> Saved Version : {0}" -f $versionedExe) -ForegroundColor Green
