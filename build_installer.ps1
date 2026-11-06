$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$distDir = Join-Path $root "dist"
New-Item -ItemType Directory -Force -Path $distDir | Out-Null

$cmake = "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
if (-not (Test-Path $cmake)) { $cmake = "cmake.exe" }

Write-Host "[1/2] Building Release binaries & embedded Setup Wizard..." -ForegroundColor Cyan
& $cmake -B "$root\build" -S $root
& $cmake --build "$root\build" --config Release

$setupExe = Join-Path $root "build\Release\Sonic_VD_Setup.exe"
$distExe = Join-Path $distDir "Sonic_VD_Setup.exe"

Copy-Item $setupExe $distExe -Force
$item = Get-Item $distExe
Write-Host ("[2/2] SUCCESS! Standalone All-In-One Installer ready: {0} ({1:N2} MB)" -f $item.FullName, ($item.Length / 1MB)) -ForegroundColor Green
