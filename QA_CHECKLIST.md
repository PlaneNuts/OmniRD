# Sonic_VD v2.0.0 — Feature & QA Verification Checklist

Use this checklist to verify every Sonic_VD feature end-to-end across Host, Client, and Installer builds.

---

## 0. Theme, Chrome & Visual System (`v2.0.0`, [`theme_manager.hpp`](src/common/theme_manager.hpp), [`themed_ui.hpp`](src/common/themed_ui.hpp))

- [ ] **Windows OS Theme Match + Dark/Light Override**: Verify default `Match Windows OS` follows Windows Light/Dark mode (`AppsUseLightTheme`), and cycling the top bar **`THEME`** pill (`AUTO` / `DARK` / `LIGHT`) or changing the Client **Settings** theme radio updates the neon-green geometric theme consistently across Client, Host Dashboard, and Installer without any alien face/creature artwork.
- [ ] **Rounded Modern Windows & Custom Top Menu Bar**: Verify Client Launcher, Host Dashboard, Installer, and Client stream windows feature Windows 11 rounded corners and the themed top menu bar (minimize, close, and `THEME` toggle pill, plus draggable move on custom title bars).

---

## 1. Installer, Drivers & Uninstaller ([`main_installer.cpp`](src/installer/main_installer.cpp))

- [ ] **Role & Path Selection**: Run `Sonic_VD_Setup_v2.0.0.exe` and verify **Full Suite (Host & Client)**, **Host Only**, **Client Only**, custom install directory (`C:\Program Files\Sonic_VD`), and **Desktop Shortcuts** options work.
- [ ] **Driver Provisioning**:
  - [ ] Virtual Display Driver (**Parsec VDD**) installs cleanly on Host.
  - [ ] **ViGEmBus** (virtual Xbox 360 controller bus) installs without errors when selected.
  - [ ] **VB-CABLE** (virtual audio microphone cable) installs without errors when selected.
- [ ] **Windows Firewall Rules**: Verify inbound UDP rules are created for **48011** (Host), **48010** (Client), and **48012** (LAN Auto-Discovery).
- [ ] **Startup Service**: Selecting **Run Host at Windows Startup (Boot before login)** registers `SonicVDHostService` so Host runs before interactive login.
- [ ] **Upgrade & Uninstall**: Installing over an existing installation stops active processes/services cleanly; clicking **Uninstall** removes the service, firewall rules, shortcuts, and install folder.

---

## 2. Host Dashboard, Startup Service & System Tray ([`main_host.cpp`](src/host/main_host.cpp), [`startup_manager.hpp`](src/host/startup_manager.hpp))

- [ ] **Dashboard Info**: Verify **Host Computer Name**, **Host LAN IP Address** (`Port 48011`), **Display & Encoder**, and persistent **Session Access PIN** display accurately.
- [ ] **Live Telemetry**: During a connected session, verify `Status:` and `Frames Encoded | Network Sent | Peripherals Active` counters update live.
- [ ] **Startup Toggle**: Toggling **Run Host at Windows Startup (Boot before login)** persists across Windows reboots and starts Host at boot.
- [ ] **Minimize to Tray & Context Menu**:
  - [ ] Minimizing moves the Host window cleanly into the system tray.
  - [ ] Left-click / double-click on the tray icon restores the Host Dashboard.
  - [ ] Tray menu **Open Host Server Dashboard**, **Open Logs Folder**, **Clear Logs**, **Disconnect Remote Client** (keeps local Host user unlocked), and **Stop Host Server** all work as expected.
- [ ] **Log Management**: **Open Logs Folder** opens the Host log directory; **Clear Logs** clears `sonic_host.log`.

---

## 3. Client Navigation, Multi-Host Profiles & Connecting Stage ([`connection_dialog.hpp`](src/client/connection_dialog.hpp), [`client_profiles.hpp`](src/common/client_profiles.hpp))

- [ ] **Left Navigation Rail**: Switch cleanly between **`[01] Hosts`**, **`[02] Settings`**, and **`[03] Logs`** in the themed left vertical menu bar.
- [ ] **Multi-Host Saved Connections**: Create, rename (`Custom Name`), edit, set default (`★ Set Default`), and delete multiple saved Hosts; confirm profiles persist in `%LocalAppData%\Sonic_VD\client_profiles.ini` across restarts (with Windows logon passwords never saved to disk).
- [ ] **Per-Host Display & Peripheral Defaults**: Customize Monitors (`1`–`4`), Resolution preset, Borderless/Fullscreen, Microphone passthrough, Webcam/Gamepad passthrough, and Auth Mode independently per saved Host and confirm switching Hosts loads that Host's saved defaults.
- [ ] **LAN Discovery (`UDP 48012`)**: Verify running LAN Hosts populate automatically in Discovered LAN Hosts with hostname, IP, display count, PIN, and GPU name (clicking **Scan LAN** refreshes cleanly without duplicate entries, and **Save Host** bookmarks discovered Hosts).
- [ ] **PIN Validation & Animated Laser Connecting Screen**: Wrong PIN is rejected cleanly; on connect, confirm the themed Client stream window displays the animated neon-green **Client → Host laser beam & staggered fast signal pulses** while establishing the stream before the first video frame arrives.
- [ ] **Settings & In-App Logs Tabs**: Confirm **Settings** persists Light/Dark/OS theme and default options for new Hosts, and **`[03] Logs`** displays live log tail + **Refresh**, **Open Logs Folder**, and **Clear Logs**.

---

## 4. Mirror Active Console Session (`SESSION_MODE_MIRROR`)

- [ ] **Unlocked Desktop Mirror**: Connecting while Host is unlocked mirrors the live desktop with immediate video and responsive mouse/keyboard input.
- [ ] **Locked Host → Native Winlogon Unlock**:
  - [ ] Lock Host (`Win+L`), then connect in Mirror mode → Client displays the native Windows Lock/Sign-in screen (`Winlogon`), not a black screen or synthetic overlay.
  - [ ] Unlock Windows remotely from the Client using the native Lock Screen.
  - [ ] **Post-Unlock Control**: Immediately after unlocking, confirm clicking desktop icons, opening Start/Explorer, dragging windows, and typing into apps all work reliably.
- [ ] **UAC Secure Desktop**: Trigger a UAC prompt on the Host while streaming → confirm Client sees the UAC prompt, can approve/deny it with mouse/keyboard, and seamlessly returns to the desktop afterward.

---

## 5. Windows / AD User Logon (`SESSION_MODE_RDP_LOGON`, [`session_auth.hpp`](src/host/session_auth.hpp))

- [ ] **Supported Credential Formats**: Test valid logins with local `username`, `DOMAIN\user`, or `user@domain.com` (member of Administrators, Domain Admins, or Remote Desktop Users); confirm invalid credentials or unauthorized groups are rejected cleanly.
- [ ] **Host Locking & Isolation on Connect**: Connect in **Windows / AD User Logon** mode while Host is unlocked:
  - [ ] When Host runs under `SonicVDHostService` (`LocalSystem` / `Winlogon` desktop access), confirm the Host locks immediately to the native Windows Lock/Sign-in screen (`Winlogon`) before starting the Virtual-Only multi-monitor stream (`HostSessionLockOnRdpLogon` logged).
  - [ ] When Host runs interactively as a standard non-SYSTEM user without `Winlogon` access, confirm any remaining non-overlapping physical displays are hidden behind the capture-excluded privacy curtain (`LocalPrivacyCurtain`) while Client receives clean Parsec Virtual Display stream(s).
- [ ] **Pure Virtual Displays**: Confirm Client receives Parsec Virtual Display stream(s) (`1`–`4` monitors) cleanly without local-only overlays appearing in the stream.
- [ ] **Open Window Migration & Primary Assignment**:
  - [ ] **Single Host Monitor → Windows Logon**: Confirm open Host windows move onto **Virtual Monitor 0** and **Virtual Monitor 0** is set as the **Windows Primary Display**.
  - [ ] **Multi-Monitor Host → Windows Logon**: Confirm open windows from Host Monitor `0, 1, ...` move onto corresponding Virtual Monitors `0, 1, ...` (or clamp onto the last requested virtual monitor when fewer virtual displays are requested).
  - [ ] Confirm windows migrate cleanly back to restored physical display(s) on disconnect / Mirror switch.
- [ ] **Different-User Takeover Guard**: While connected via Windows User Logon, sign in locally on the Host under a **different** Windows user account → confirm the remote Client disconnects with a notice indicating another user logged in.
- [ ] **Lock on Disconnect**: Disconnect cleanly from the Client → confirm the Host stays locked at the native Windows Lock/Sign-in screen and restores physical displays when returning to local Host use.

---

## 6. Multi-Monitor, Scaling & Video Pipeline ([`vdd_manager.hpp`](src/host/vdd_manager.hpp), [`dxgi_capturer.hpp`](src/host/dxgi_capturer.hpp), [`nvenc_encoder.hpp`](src/host/nvenc_encoder.hpp))

- [ ] **Multi-Monitor Spawn (`1` to `4` Displays)**:
  - [ ] Connect with **1**, **2**, **3**, and **4** monitors selected → confirm all requested Client windows receive active video streams simultaneously (no monitor stuck waiting).
  - [ ] Confirm Host virtual display arrangement aligns cleanly so dragging windows and moving the cursor across monitors matches window order.
  - [ ] **Cross-Monitor Window Drag**: Grab an open application window titlebar on Client Monitor 0 and drag it across onto Client Monitor 1 (`CrossWindowDragReroute` logged) → confirm the cursor and dragged window cross smoothly onto Monitor 1 without sticking at Monitor 0's edge.
- [ ] **Display & Resolution Modes**:
  - [ ] **Match Host Native (1:1)** renders Host resolution directly.
  - [ ] Windowed presets (`1366 x 768`, `1280 x 720`, `1600 x 900`, `1920 x 1080`) smart-size cleanly inside Client windows.
  - [ ] **Full Screen Borderless** (at launch or via **`F6`**) covers the Client taskbar and sends `INPUT_MSG_SET_RESOLUTION` to match Client native display resolution (`1:1 Native Crisp`), restoring cleanly when toggled off.
- [ ] **FEC & Keyframe Recovery**: Trigger **`Shift+F9`** to send a manual Force-IDR keyframe request and confirm quick recovery with no lingering artifacts.

---

## 7. Input, Cursors & Client Controls ([`main_client.cpp`](src/client/main_client.cpp), [`input_mapper.hpp`](src/client/input_mapper.hpp), [`udp_streamer.hpp`](src/host/udp_streamer.hpp))

- [ ] **Absolute Mouse & Cursor Sync**:
  - [ ] Cursor coordinates map 1:1 across single and multi-monitor windows (no left-shift or offset drift).
  - [ ] Remote cursor shapes update locally (`Arrow`, `I-Beam`, `Hand`, directional `Resize` cursors, and hidden cursor).
  - [ ] Vertical and horizontal scroll wheels behave smoothly.
- [ ] **Relative Mouse Lock (`F8`)**: Press **`F8`** in a game or 3D viewport to capture mouse deltas across monitors; press **`F8`** again to release.
- [ ] **Full Keyboard Mapping**: Verify letters, modifiers (`Ctrl`, `Shift`, `Alt`, `Win`), OEM punctuation (`;` `=` `,` `-` `.` `/` `` ` `` `[` `\` `]` `'`), function keys, and numpad keys type accurately on Host.
- [ ] **Borderless Window Mode**: Enable **Borderless Windows** (or press **`F11`**) → verify 8-direction edge/corner resizing and **`Alt + Left-Drag`** / **`:: DRAG WINDOW ::`** window movement across monitors.
- [ ] **Top-Center Floating Control Bar** (hover top-center of any Client monitor window):
  - [ ] **`:: DRAG WINDOW ::`** moves the window
  - [ ] **`FULLSCREEN` / `EXIT FULL`** (`F6`) toggles fullscreen borderless
  - [ ] **`BORDER (F11)`** toggles borderless vs. titlebar window
  - [ ] **`STATS (F7)`** toggles the FPS/Latency HUD
  - [ ] **`INPUT: ACTIVE` / `INPUT: LOCKED`** toggles locking/enabling input transmission for that monitor window
  - [ ] **`CMD (F12)`** toggles the Debug Console window
  - [ ] **`LOGS (F9)`** opens the Logs folder
  - [ ] **`DISCONNECT`** cleanly closes the session and returns to the launcher

---

## 8. Audio, Microphone & Peripheral Passthrough ([`host_audio_capturer.hpp`](src/host/host_audio_capturer.hpp), [`peripheral_passthrough.hpp`](src/client/peripheral_passthrough.hpp), [`peripheral_receiver.hpp`](src/host/peripheral_receiver.hpp))

- [ ] **Host → Client System Audio (`STREAM_ID_HOST_AUDIO`)**: Play audio/video on Host (system sounds, browser video, games) and verify low-latency stereo playback on Client speakers/headphones without dropouts.
- [ ] **Client → Host Microphone (`STREAM_ID_MIC_AUDIO`)**: Enable **Pass Through Microphone (Auto-Redirect)** and verify Host apps receive microphone input automatically via VB-CABLE (`CABLE Input`) and restore the Host's original mic upon disconnect.
- [ ] **Gamepad & Rumble Passthrough**: Enable **Pass Through Local Webcam + Gamepads** with a controller connected on Client → verify Host sees an Xbox 360 virtual gamepad (`ViGEmBus`) and Client controller vibrates on Host rumble (`STREAM_ID_RUMBLE`).
- [ ] **Webcam Toggle (`F10`)**: With **Pass Through Local Webcam + Gamepads** enabled, press **`F10`** to toggle Client → Host webcam streaming and confirm Host sees frames via `Local\SonicVD_VirtualWebcam`.
- [ ] **USB/IP Passthrough (CLI)**: Run Client with `--usbip-bus <BusID>` (with `usbipd-win` / `usbip.exe` configured) and confirm attach on connect + detach on disconnect.

---

## 9. Diagnostics, HUD & Logging ([`logger.hpp`](src/common/logger.hpp))

- [ ] **Developer FPS & Latency HUD (`F7`)**: Confirm **`FPS`**, **`Frame Latency (ms)`**, **`Bitrate (Mbps)`**, **`Host -> Display`**, **`Frames Rendered`**, and **`FEC Recovered`** update in real time, and confirm the HUD overlay can be dragged and resized with the mouse.
- [ ] **Debug Console (`F12`)**: Toggle Client (`F12` / launcher checkbox) and Host (dashboard checkbox) debug console windows without extra taskbar icons.
- [ ] **Enhanced Diagnostic Logging**: Enable verbose logging on Host & Client, run a brief session, and confirm `sonic_host.log` and `sonic_client.log` log clean diagnostics with `0` unexpected `[ERROR]` entries.
- [ ] **System & App Resource Telemetry (`[SYS  ] [Resource]`)**: Run an active streaming session for at least 5 seconds and confirm periodic `[SYS  ] [Resource]` entries appear in both `sonic_host*.log` and `sonic_client*.log` showing **CPU** (system + process), **RAM** (system + process), **GPU / VRAM**, **NIC** (`Rx`/`Tx` Mbps), and **`SonicTx`/`SonicRx`** throughput & packet rate (`pps`, `FEC`).
- [ ] **Runtime Action & Resolution Logging (`[ACTN ]`)**: Toggle Fullscreen (`F6` / toolbar), Borderless (`F11`), Stats HUD (`F7`), Mouse Lock (`F8`), Input Lock, Debug Console (`F12`), or resize Client monitor windows / use Host dashboard & tray actions, and confirm clear `[ACTN ]` entries record every setting change, mode (`HW_D3D11VA` / `SW_MFT`), and old -> new resolution.
- [ ] **Pipeline Performance Breakdown (`[PERF ]`)**: During streaming, confirm `[PERF ]` entries appear in Host (`CapFps`, `CapAvgMs`, `Dirty`/`Idle`, `EncFps`, `EncAvgMs`, `AvgKB`, backend) and Client (`RenFps`, `RenAvgMs`, `DecFps`, `DecAvgMs`, `DecQ`, `DecDrop`, `Mode`) logs, and confirm smooth `60 FPS` playback during YouTube / full-motion video.
