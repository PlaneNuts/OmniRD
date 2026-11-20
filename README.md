# Omni Remote Desktop (Omni RD): Ultra-Low-Latency Multi-Monitor & Peripheral Remote Desktop

**Omni_RD** is a high-performance, zero-copy multi-monitor remote desktop streaming and peripheral passthrough system written in C++20 for Windows.

> 📋 **[Feature & QA Verification Checklist](./QA_CHECKLIST.md)** — Full interactive checkbox list covering Installer, Host Service/Tray, LAN Discovery, Mirror & Windows/AD Logon, Multi-Monitor, Input, Audio, and Peripherals.

## Architecture & Completed Phases

1. **Phase 1 — Multi-Monitor Zero-Copy Capture (`src/host/dxgi_capturer.hpp`, `src/host/vdd_manager.hpp`)**:
   - Captures multiple monitors concurrently on isolated high-priority threads directly into GPU-resident `ID3D11Texture2D` (`D3D11_USAGE_DEFAULT`) surfaces via `IDXGIOutputDuplication` (`DuplicateOutput1` / `DuplicateOutput`) with automatic fallback to zero-copy `Windows.Graphics.Capture` (`Direct3D11CaptureFramePool`).
   - Integrates **Parsec Virtual Display Driver (`parsec-vdd.h`)** with a `<100ms` background heartbeat thread to automatically hot-plug secondary virtual monitors (`1920x1080@60Hz`) when fewer than 2 physical monitors are attached.
2. **Phase 2 — Zero-Latency Hardware NVENC Encoding (`src/host/nvenc_encoder.hpp`)**:
   - Dynamically loads `nvEncodeAPI64.dll` and registers each monitor's `ID3D11Texture2D` directly (`nvEncRegisterResource` with `NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX`).
   - Configured with `NV_ENC_PRESET_P1_GUID`, `NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY`, `NV_ENC_PARAMS_RC_CBR`, `frameIntervalP = 1` (0 B-frames), 1-frame VBV buffer, and periodic Intra-Refresh (`enableIntraRefresh = 1`) to eliminate I-frame network spikes.
3. **Phase 3 — Multiplexed UDP Transport & XOR FEC (`src/common/protocol.h`, `src/host/udp_streamer.hpp`, `src/client/udp_receiver.hpp`)**:
   - Multiplexes all monitor video feeds, display topology headers, and peripheral streams over UDP with a compact 16-byte `VideoPacketHeader` and automatic single-packet XOR Forward Error Correction (FEC) recovery.
4. **Phase 4 — SDL3 Multi-Window Client & Hardware Decode (`src/client/main_client.cpp`, `src/client/hw_decoder.hpp`)**:
   - Spawns independent borderless/resizable `SDL_Window` + `direct3d11` `SDL_Renderer` instances per monitor with VSync disabled.
   - Decodes H.264 NALUs via Hardware Media Foundation Transform (`CODECAPI_AVLowLatencyMode = TRUE`) directly into `SDL_PIXELFORMAT_NV12` textures (`4–8 ms` glass-to-glass latency).
5. **Phase 5 — Cross-Monitor Input Synchronization (`src/client/input_mapper.hpp`)**:
   - Maps both absolute window-normalized coordinates and locked relative mouse deltas (`F8`) seamlessly across the Host's multi-monitor virtual desktop geometry (`MOUSEEVENTF_VIRTUALDESK`).
6. **Phase 6 — Full Peripheral Passthrough (`src/client/peripheral_passthrough.hpp`, `src/host/peripheral_receiver.hpp`)**:
   - **Gamepads**: Captures up to 4 controllers on the Client via `SDL_Gamepad` and injects virtual Xbox 360 controllers on the Host via **ViGEmBus**, including bidirectional **Dual-Motor Rumble / Force-Feedback** back to the Client.
   - **Microphone Audio**: Captures 48 kHz 16-bit Mono PCM audio on the Client in 10 ms low-latency frames via `SDL_AudioStream` and routes directly into the Host's **VB-Audio Virtual Cable (`CABLE Input`)** or default communications WASAPI endpoint.
   - **Webcam Video**: Captures local Client webcam frames via `SDL_Camera` (`F10` or `--webcam`) and streams them into the Host's Named Shared Memory sink (`Local\OmniRD_VirtualWebcam`).
   - **Generic USB Devices (Smartcards, YubiKey, HOTAS, 3D Mice)**: Orchestrates raw USB/IP kernel bus attachment (`--usbip-bus <BusID>`) via `usbipd-win` / `usbip.exe`.

---

## Building From Source

### Prerequisites
- **Windows 10 / 11 (x64)**
- **Visual Studio 2022 / 2026 Build Tools** (Desktop development with C++ workload & Windows 10/11 SDK)
- **NVIDIA GPU** (Kepler or newer with `nvEncodeAPI64.dll` installed by standard NVIDIA drivers)
- *(Included in `third_party/`)*: `nvEncodeAPI.h`, `ViGEm/Client.h`, `SDL3-3.4.20-VC`, and `parsec-vdd.h`.

### Build Commands (PowerShell)
```powershell
$cmake = "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
# (Or simply `cmake` if CMake is in your system PATH)

& $cmake -B build -S .
& $cmake --build build --config Release
```

This produces:
- `build\Release\omni_host.exe`
- `build\Release\omni_client.exe` (alongside `SDL3.dll`)

---

## One-Click All-In-One Installer (`dist\Omni_RD_Setup.exe`)

Instead of manually copying files, installing virtual drivers, or opening firewall ports, **Omni_RD** compiles a single-file, self-contained Windows Setup Wizard: **`dist\Omni_RD_Setup.exe`**.

### What `Omni_RD_Setup.exe` Does Automatically:
1. **Role Selection & Custom Installation Directory**: Choose **Full Suite (Host & Client)**, **Host PC Only**, or **Client PC Only**, and choose any custom installation folder via the editable path box or **Browse...** folder picker (or run unattended via `--silent-all [--install-dir "D:\Omni_RD"]`).
2. **Embedded Binary Extraction**: Extracts `omni_host.exe` (with `ViGEmClient` and MSVC runtime statically linked inside), `omni_client.exe`, `SDL3.dll`, and `omni_rd.ico` directly into your chosen installation directory.
3. **Automated Driver Provisioning (Host)**: Downloads and silently installs **Parsec Virtual Display Driver v0.45**, **ViGEmBus v1.22.0**, and **VB-Audio Virtual Cable** in the background.
4. **Automatic Firewall Configuration**: Adds inbound UDP rules for ports `48010`, `48011`, and `48012` (LAN Auto-Discovery).
5. **Desktop Shortcuts**: Creates one-click **Omni RD Host Server** and **Omni RD Client** shortcuts with the custom high-speed Omni icon on the Desktop.
6. **Toggleable Debug Console (No CMD Taskbar Icon)**: Both Host and Client run as pure Windows GUI applications with the CMD debug output hidden by default and no extra taskbar icon. Check **Show Debug Console Window (CMD Output)** in the Host Dashboard or Client Connection Dialog (or press `F12` in session) anytime you want to inspect live capture/encode/network logs.
7. **RDP-Style Zero-Config Microphone Redirection**:
   - **You never have to touch Windows Sound Settings on either PC.**
   - On the **Client PC**, keep your normal headset/microphone selected as usual.
   - On the **Host PC**, the moment the Client connects and streams mic audio, `omni_host.exe` uses the Windows `IPolicyConfig` CoreAudio COM interface to **automatically switch the Host's active Default Recording Microphone** (`eConsole`, `eMultimedia`, and `eCommunications`) to the virtual microphone.
   - The moment you disconnect, `omni_host.exe` **automatically restores the Host PC's original physical microphone**.

### Rebuilding the All-In-One Installer & Local Version Archive (`completed_builds/`)
Run [`build_installer.ps1`](file:///c:/Users/Terrell/Projects/Omni_RD/build_installer.ps1) in PowerShell:
```powershell
powershell -ExecutionPolicy Bypass -File .\build_installer.ps1
```
This reads the current semantic version from [`src/common/version.h`](file:///c:/Users/Terrell/Projects/Omni_RD/src/common/version.h), compiles all targets, outputs **`dist\Omni_RD_Setup.exe`**, and saves a versioned copy into **`completed_builds\Omni_RD_Setup_v<version>.exe`** (which is excluded from GitHub via `.gitignore` so you can keep local historical builds).

### 3. Client Top Control Bar, Full-Screen Borderless, RDP/AD Logon & Developer HUD
Hovering near the top-center of any Client monitor window expands the **Floating Session Control Bar**:
- **`[:: DRAG WINDOW ::]`**: Drag this handle (or hold **`Alt + Left-Drag`** anywhere in the window) to move the window across monitors—even when borderless.
- **`[ FULLSCREEN ]` (`F6`)**: Toggles Full-Screen Borderless mode overlapping the local Windows taskbar across the entire physical monitor and automatically requests the Host to match your native monitor resolution 1:1.
- **`[ BORDER (F11) ]`**: Toggle between Borderless and Windowed titlebar mode on the fly.
- **`[ STATS (F7) ]`**: Toggle the **Developer Real-Time FPS, Frame Latency, Resolution & Bitrate HUD** overlay.
- **`[ CMD (F12) ]`**: Show or hide the live Client Debug Console window (with no taskbar icon).
- **`[ DISCONNECT ]`**: Cleanly disconnect from the Host (unlocking the Host's local lock screen if in RDP Logon mode) and return to the Client Connection Dialog.
- **Session Modes (Mirror vs. Windows / Active Directory Logon)**:
  - **Mirror Active Console Session**: Directly shares the active Host desktop.
  - **Windows / AD User Logon (RDP-Style)**: Prompts for a local Windows account or Active Directory domain account (`DOMAIN\user`, `user@domain.com`, or `username`), authenticates via `LogonUserA`, verifies membership in **Administrators**, **Domain Admins**, or **Remote Desktop Users**, and displays a **Windows Lock Screen curtain** (`WDA_EXCLUDEFROMCAPTURE`) on the physical Host/VM screen while streaming the live desktop to the Client.

| Hotkey | Action |
| :--- | :--- |
| **`F6`** | Toggle **Full-Screen Borderless** (overlaps taskbar + matches native monitor resolution) |
| **`F7`** | Toggle **Developer FPS, Latency & Bitrate HUD Overlay** |
| **`F8`** | Toggle **Relative Mouse Lock Mode** (locks cursor for FPS games / 3D apps and maps deltas across monitors) |
| **`F9`** | Request immediate **IDR Keyframe** & Topology refresh from Host |
| **`F10`** | Toggle **Live Webcam Passthrough** on/off |
| **`F11`** | Toggle **Borderless / Windowed Mode** across all monitor windows |
| **`F12`** | Toggle **Client Debug Console (CMD)** window on/off |
| **`Alt + Drag`** | Move window from anywhere (works in both Borderless and Windowed modes) |

