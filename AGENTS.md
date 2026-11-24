# Omni RD Workspace Rules

## Process, Log & Git Safety
- **Never terminate the user's running `omni_client.exe` or `omni_host.exe` processes.** For isolated testing or screenshot capture, launch with `--allow-multiple` and terminate only the newly spawned PID.
- **Never touch, stage, commit, or delete `sonic_*.log` files.**
- When committing a release, stage only explicitly modified source/test/doc files and `dist/Omni_RD_Setup.exe` (never `completed_builds/` or stray logs).

## Win32 UI & Modal Loop Invariants
- **Never call `PostQuitMessage(0)` inside secondary Win32 modal dialogs** (such as access request, warning, wait, or passcode modals). An unconsumed `WM_QUIT` message poisons subsequent modal loops and freezes dialogs. Exit modals using a local `running` flag + `DestroyWindow(hwnd)` and drain stray `WM_QUIT` messages before/after loops.
- Keep the Connect tab layout free of the removed LAN Auto-Discovery section (`SAVED HOST PROFILES` spans full width), keep **`Process Key`** preserving the Connection String text in the input box after decoding, and keep **`Windows / AD User Logon`** on the left as the default GUI login mode.

## Session Mode & Access Request Contracts
- **`SESSION_MODE_MIRROR` (Mirror Active Console Session):**
  - Only allowed if an active, unlocked session exists on the Host (physical Console, Windows RDP `mstsc`, or active Omni RD). Otherwise reject with `AUTH_STATUS_NO_ACTIVE_SESSION` (`"No active session to mirror"`).
  - Prompt the active Host session immediately for **60 seconds with NO auto-approve** (`AUTH_STATUS_REQUEST_TIMEOUT` on expiry).
  - **Never call `HandoverRdpSessionToConsole` (`tscon.exe`) in Mirror mode**—mirror active `mstsc` sessions in place without disconnecting them.
  - Automated CLI `--duration` loopback smoke tests (`is_loopback_test_pkt`) must remain in Mirror mode and bypass interactive prompts so `build_installer.ps1` passes headlessly.
- **`SESSION_MODE_RDP_LOGON` (Windows / AD User Logon):**
  - Warn and prompt with **30-second auto-approve** when another user or an active Windows RDP (`mstsc`) session (even same user) is active.
  - Capture pre-handover taskbar/window state (`CapturePreHandoverSnapshot`) before `tscon.exe` handover.

## Connection String & Trust Token Contracts
- **`One-Time Use`** (`max_uses = 1`) must allow only a single session: do **not** issue a persistent reusable trust token (`trust_issued = 0`, clear `token_hash`), and clear any UDP retry cache (`last_paired_*`) immediately on client disconnect or inactivity timeout.
- **`Time Limit`** (`expires_epoch`) must govern **both** the Connection String and any paired client trust token generated from it.
- **`Passcode`** is strictly for AES-256-GCM encryption/decryption of the Connection String (`Process Key`) and must not impose additional Host-side session limits.
