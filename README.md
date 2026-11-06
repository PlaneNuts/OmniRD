# Sonic_VD: Ultra-Low-Latency Multi-Monitor & Peripheral Remote Desktop

**Sonic_VD** is a high-performance, zero-copy multi-monitor remote desktop streaming and peripheral passthrough system written in C++20 for Windows.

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
   - **Webcam Video**: Captures local Client webcam frames via `SDL_Camera` (`F10` or `--webcam`) and streams them into the Host's Named Shared Memory sink (`Local\SonicVD_VirtualWebcam`).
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
- `build\Release\sonic_host.exe`
- `build\Release\sonic_client.exe` (alongside `SDL3.dll`)

---

## End-User Deployment Guide

### 1. Host PC Setup (The Remote Machine Being Streamed)
1. **Virtual Display Driver (Optional — Needed only if Host has < 2 physical monitors)**:
   - Install [Parsec Virtual Display Driver v0.45](https://builds.parsec.app/vdd/parsec-vdd-0.45.0.0.exe) (`parsec-vdd-0.45.0.0.exe /S`).
   - When `sonic_host.exe` starts, if fewer than 2 physical monitors are plugged in, it automatically hot-plugs a virtual 1080p@60Hz monitor and keeps its heartbeat alive.
2. **Virtual Gamepad Driver (For Controller Passthrough)**:
   - Install [ViGEmBus Driver v1.22.0](https://github.com/nefarius/ViGEmBus/releases) on the Host PC and place `ViGEmClient.dll` next to `sonic_host.exe` (or in `C:\Windows\System32`).
3. **Virtual Microphone Driver (For Microphone Passthrough)**:
   - Install [VB-Audio Virtual Cable](https://vb-audio.com/Cable/) on the Host PC.
   - `sonic_host.exe` automatically detects `CABLE Input (VB-Audio Virtual Cable)` and routes your Client microphone into it. Set **CABLE Output** as your default Microphone in Windows Sound Settings / Discord / Zoom / games on the Host.
4. **Firewall Rules (Run once as Administrator on Host)**:
   ```powershell
   New-NetFirewallRule -DisplayName "Sonic_VD Host Input UDP" -Direction Inbound -Protocol UDP -LocalPort 48011 -Action Allow
   ```
5. **Run the Host**:
   ```powershell
   .\build\Release\sonic_host.exe --client-ip <CLIENT_IP_ADDRESS> --port 48010 --input-port 48011 --bitrate 20
   ```
   *(Note: Even if `--client-ip` is omitted, as soon as `sonic_client.exe` connects and sends its `CLIENT_HELLO` handshake to UDP port `48011`, the Host automatically locks onto the Client's IP address and pushes an immediate IDR keyframe + monitor topology).*

---

### 2. Client PC Setup (The Local Machine You Sit At)
1. **Copy Files**:
   - Copy `sonic_client.exe` and `SDL3.dll` from `build\Release\` to any folder on the Client PC.
2. **Firewall Rules (Run once as Administrator on Client)**:
   ```powershell
   New-NetFirewallRule -DisplayName "Sonic_VD Client Video UDP" -Direction Inbound -Protocol UDP -LocalPort 48010 -Action Allow
   ```
3. **Run the Client**:
   ```powershell
   # Connect to Host (spawns 2 synchronized windows, streams Gamepad + Microphone automatically)
   .\sonic_client.exe --host-ip <HOST_IP_ADDRESS> --monitors 2 --size 1280 720 --windowed

   # Enable Webcam Passthrough and attach a raw USB device (e.g. BusID 1-4)
   .\sonic_client.exe --host-ip <HOST_IP_ADDRESS> --webcam --usbip-bus 1-4
   ```

### 3. Client Runtime Hotkeys
| Hotkey | Action |
| :--- | :--- |
| **`F8`** | Toggle **Relative Mouse Lock Mode** (locks cursor for FPS games / 3D apps and maps deltas across monitors) |
| **`F9`** | Request immediate **IDR Keyframe** & Topology refresh from Host |
| **`F10`** | Toggle **Live Webcam Passthrough** on/off |
| **`ESC`** | Cleanly disconnect and close all Client monitor windows |

