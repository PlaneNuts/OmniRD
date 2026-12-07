---
name: omni-rd-release
description: >-
  Use this skill when building, testing, packaging, scanning, or releasing a new
  version of Omni RD (omni_host, omni_client, and dist/Omni_RD_Setup.exe).
---

# Omni RD Build, Verification & Release Runbook

Follow these steps in order after making code changes to Omni RD:

1. **Bump Semantic Version**
   - Increment `OMNI_RD_VERSION_PATCH` and `OMNI_RD_VERSION_STR` in `src/common/version.h`.

2. **Run C++ Unit Tests & Live Handshake Check**
   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File .\tests\test_rdp_lock_and_privacy.ps1
   ```
   - Confirm exit code `0`, `ALL C++ RDP-Lock, Theme, Multi-Host & Routing unit tests PASSED!`, and live `SESSION_MODE_RDP_LOGON` wire handshake success.

3. **Build Release Binaries, Run Loopback Smoke Test & Package Signed Installer**
   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File .\build_installer.ps1
   ```
   - Confirm exit code `0`, `[SmokeTest] PASS!` with `Host/Client [ERROR] count : 0 / 0`, and signed `dist\Omni_RD_Setup.exe` + `completed_builds\Omni_RD_Setup_v<version>.exe`.

4. **Run Windows Defender Scan**
   ```powershell
   & "C:\Program Files\Windows Defender\MpCmdRun.exe" -Scan -ScanType 3 -File "C:\Users\Terrell\Projects\Sonic_VD\dist\Omni_RD_Setup.exe"
   & "C:\Program Files\Windows Defender\MpCmdRun.exe" -Scan -ScanType 3 -File "C:\Users\Terrell\Projects\Sonic_VD\build\Release"
   ```
   - Confirm exit code `0` and `found no threats.` on both targets.

5. **Commit & Push**
   - Run `git status --short` and stage **only** the explicitly modified files plus `dist/Omni_RD_Setup.exe` (never `sonic_*.log`).
   - Commit with `v<version>: <concise summary>` and push to `origin/main`.
