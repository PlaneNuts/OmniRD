# Omni Remote Desktop (Omni RD) — User Guide

> **Version:** Omni RD v4.0.52 (Windows 10 / 11)  
> **Intended Audience:** Employees, designers, engineers, and remote team members using Omni RD to work remotely or share a Windows PC safely.

---

## 1. What Is Omni RD?

**Omni RD** lets you view and control another Windows computer from your desk or laptop as cleanly as if you were sitting directly in front of it—complete with multiple monitors, smooth 60 FPS video, audio, microphone, webcam (compatible with Microsoft Teams and Windows Camera), silent PDF printing, clipboard sync, and game controllers.

Even if your office workstation has no physical monitors plugged in—or sits locked at the Windows sign-in screen—Omni RD keeps it accessible securely over your company network or VPN.

---

## 2. Key Features at a Glance

| Feature | What It Means for You | How It Works Under the Hood |
| :--- | :--- | :--- |
| **Smooth, Low-Latency Streaming** | Typing, dragging windows, watching full-screen video, and working in creative or 3D apps feels responsive and crisp. | Your Host PC's graphics hardware encodes frames directly from display memory and sends them over low-latency **UDP** (`48010`/`48011`) with built-in packet recovery (**XOR FEC**). |
| **Virtual Multi-Monitor Support** | Open **1 to 4** remote monitors even on a headless office PC, with each monitor streaming independently. | Omni RD manages dedicated virtual displays via the bundled **Virtual Display Driver (MttVDD)** and automatically restores your office PC's physical screen layout and window positions when you disconnect. |
| **Private Windows / AD Sign-In** | People walking past your office monitor cannot see your work. | **Windows / AD User Logon** signs directly into your Windows or Active Directory account, isolates your session on virtual displays, and keeps your office PC locked when you disconnect. |
| **Plug-and-Play Peripheral Passthrough** | Hear remote audio, speak through your local headset mic, share your local webcam into Microsoft Teams/Zoom, copy/paste text/images/files, and print locally as PDFs. | Audio, mic, webcam (**Omni RD Virtual Webcam**), clipboard, silent PDF printing, and up to 4 controllers stream alongside video—and your office PC's original microphone is automatically restored on disconnect. |
| **Encrypted Connection Strings (`OMNI3-`)** | Nobody can connect to your PC just by knowing its IP address. | Every new client must present a Host-generated **Connection String** (optionally encrypted with AES-256-GCM via a **Passcode**) and can be restricted to **One-Time Use**, a **Time Limit**, or **Perpetual** pairing. |
| **Built-In Diagnostics & Log Export** | Quickly review who connected to your PC and share troubleshooting logs in one click. | The **Logs** tab splits your incoming **Connection Log** and **Live Diagnostic Logs**, and **`Collect Logs...`** zips all logs into a single archive (starting in your Downloads folder). |

---

## 3. Step 1 (First-Time Setup): Generate a Connection String on the Host PC

Before connecting from your laptop/client PC for the first time, generate a **Connection String** (`OMNI3-...`) on the **Host PC** (the workstation you want to connect **to**):

![Quick Start: Generate a Connection String on the Host Tab](images/00_generate_connection_string_quick.png)

1. **Open the `Host` tab** in the left sidebar on the Host PC and confirm the status says **`ACTIVE (Hosting)`** `(1)`. *(If it says `STOPPED`, click **`Start Host Server`**.)*
2. **Choose how the key can be used `(2)`**:
   - **Connecting permanently from your own laptop?** Uncheck **One-Time Use** and **Time Limit** so your laptop saves a **Perpetual** paired key (`[PAIRED | Perpetual]`).
   - **One-off or temporary access?** Leave **One-Time Use** and/or **Time Limit** checked, and optionally check **Passcode** for extra encryption. *(See **Section 6** for the complete options matrix and revocation guide.)*
3. **Click `Generate String` → `Copy String` `(3)`** and send the `OMNI3-...` text to your client PC (via Teams, Slack, email, etc.). If you set a **Passcode**, share the passcode as well.

---

## 4. Step 2: Establish Your First Connection on the Client PC

### Step 2A: Create a Profile From Your Connection String

![Add a New Profile Using a Connection String](images/01_connect_new_profile.png)

1. Open **Omni RD Client** on your laptop/client PC (it opens on the **Connect** tab).
   - If you already have saved computers, click **`+ New`** `(1)` under **SAVED HOST PROFILES** to switch to the clean **NEW PROFILE - CONNECTION STRING** view. *(If this is your very first time opening Omni RD with no saved profiles, this view is shown automatically.)*
2. Paste the `OMNI3-...` string from Step 1 into **`Conn. String:`** and click **`Process Key`** `(2)` *(or press **Enter**)*.
   - If the key is passcode-protected, enter the passcode when prompted.
   - Omni RD automatically **creates and saves a new entry** in **SAVED HOST PROFILES**, selects it, hides the Connection String input, and populates **TARGET IDENTITY** with the Host's name, IP address, and key policy.

### Step 2B: Sign In, Choose Monitors & Connect

![Omni RD Connect Tab Guide](images/01_connect_guide.png)

1. **Enter Your Windows / AD Credentials `(2)`**
   - **`Windows / AD User Logon (Virtual Displays & Lock)`** is selected automatically, and your decoded **Custom Name**, **Host IP**, and key policy status (for example `Paired (Perpetual)`, `Ready (One-Time Key)`, or `Paired (Exp YYYY-MM-DD HH:MM)`) are already filled in.
   - Enter your **User / Domain** (for example `alex.morgan@company.com` or `DOMAIN\username`) and **Password** `(2)`.
   - *(Tip: Passwords saved on your profile are protected with Windows DPAPI encryption. Pressing **Enter** inside the Password field connects immediately, or click **`Save Host`** to store changes to the profile first.)*

2. **Configure Monitors `(3)` and Passthrough `(4)` *(Optional)***
   - Choose how many remote monitors to open and which local devices (audio, mic, webcam, clipboard, printers, gamepads) carry over—see Sections **4a** and **4b** below.

3. **Click `CONNECT TO HOST` `(5)`**
   - If another user—or an active Windows Remote Desktop session—is already signed in on the Host, Omni RD warns you and gives the Host 30 seconds to approve or deny (auto-approving after 30 seconds if unattended).

4. **Reconnecting Later Using Saved Host Key Badges `(1)`**
   - Every saved workstation in **SAVED HOST PROFILES** `(1)` shows its monitor count and key/pairing policy at a glance (and hides the Connection String row when selected so your view stays clutter-free):
     - **`[PAIRED | Perpetual]`** — Permanently paired; simply select it and click **`CONNECT TO HOST`**.
     - **`[PAIRED | Exp YYYY-MM-DD HH:MM]`** — Paired with a Host-set expiration date/time.
     - **`[ONE-TIME]`** — Connected using a single-use key; click **`+ New`** with a fresh Connection String from the Host to connect again.
     - **`[EXPIRED]`** / **`[PAIR]`** — Needs a new Connection String from the Host via **`+ New`**.

---

### 4a. Managing How Many Monitors to Display `(3)`

Before connecting (or anytime you update a saved host profile), configure your multi-monitor setup in **PER-HOST DISPLAY & PERIPHERAL DEFAULTS** `(3)`:

- **`Monitors to Open`**: Choose **`1 Monitor`**, **`2 Monitors`**, **`3 Monitors`**, or **`4 Monitors`**.
  - Omni RD opens one independent remote desktop window per monitor so you can drag each window onto a different physical screen at your desk.
  - Even if the office workstation only has 1 physical display (or none), Omni RD creates the exact number of virtual monitors you selected.
- **`Display Mode`**:
  - **`Match Host Native (1:1)`**: Matches each remote monitor's native resolution without scaling.
  - **`Full Screen Borderless`**: Automatically fills your local monitor edge-to-edge and dynamically matches the remote virtual display to your local monitor's resolution.
  - **Fixed Window Presets** (`1280 x 720`, `1366 x 768`, `1600 x 900`, `1920 x 1080`): Opens smart-sized resizable windows.
- **`Borderless Windows`** `(4)`: Removes standard Windows titlebars for a cleaner look (drag windows anytime with `Alt + Drag` or the top-center toolbar grip).
- Click **`Save Host`** to remember your monitor count and display mode for that computer.

---

### 4b. Configuring Passthrough Options `(4)`

Click **`Passthrough Settings...`** `(4)` to choose which local devices and resources carry over into your remote session:

![Omni RD Passthrough Settings Modal](images/omni_rd_passthrough_modal.png)

| Passthrough Option | What It Does |
| :--- | :--- |
| **Play Host computer audio on this computer** | Streams remote system audio (meetings, notifications, media) to your local speakers or headset. |
| **Record from this computer's microphone (Mic Passthrough)** | Redirects your local headset/mic to the remote PC so you can speak in remote Teams/Zoom calls; automatically restores the Host's original mic on disconnect. |
| **Keyboard — Apply Windows key combinations** | Choose whether Windows key shortcuts (`Win+E`, `Alt+Tab`, `Win+Shift+S`, `Alt+F4`) apply **Only when using the full screen**, **On the remote computer**, or **On this computer**. Whenever remote key capture is active (such as in full screen), **all keys**—including **Print Screen**, special/media keys, and **function keys (`F1`–`F24`)**—are routed directly to the remote computer instead of triggering local shortcuts. |
| **Clipboard (Text, Images & Files)** | Enables two-way copy/paste between your local PC and the remote workstation. **Built-in transfer limits** (to keep sessions responsive and prevent unintended bulk transfers): **16 MB** total per copy for files/folders (uncompressed) or images (PNG), and **4 MB** for plain text. Selections larger than 16 MB are skipped automatically. |
| **Printers (Silent PDF Redirection)** | Lets you print from apps on the remote workstation directly to your local printer or PDF viewer. |
| **Webcam** | Shares your selected local camera (or **Auto** for the first physical camera) as **`Omni RD Virtual Webcam`** on the Host—compatible with **Microsoft Teams**, **Zoom**, and **Windows Camera**. The camera stays off on your local PC until a remote app opens it. |
| **Gamepads & Controllers (ViGEmBus)** | Passes up to 4 connected Xbox / PlayStation controllers through to the remote PC. |

Click **`Apply & Save`** to store these defaults on the selected host profile.

---

## 5. Step 3: In-Session Controls & the Top Dropdown Pill

While connected, a subtle **green pill** sits at the **top-center edge** of every remote monitor window. Move your mouse cursor onto that green pill `(1)` to slide open the floating session toolbar—and hover or click **`OPTIONS v`** `(5)` to open the live passthrough dropdown menu:

![Omni RD In-Session Dropdown Pill and Options Menu](images/04_session_dropdown_pill.png)

### Toolbar & Dropdown Pill Controls Explained

| Callout | Control | What It Does |
| :---: | :--- | :--- |
| `(1)` | **Top-Center Green Pill** | Keeps the toolbar completely out of your way while working. Move your pointer directly onto the green pill to expand the control bar. |
| `(2)` | **`:: DRAG WINDOW ::`** | Click and drag this grip to reposition a borderless remote monitor window onto any of your local screens. |
| `(3)` | **`FULLSCREEN`** / **`BORDER (F11)`** / **`ROTATE`** | Toggle full-screen borderless mode (`F6`)—matching your local screen 1:1—toggle between windowed titlebar and borderless mode (`F11`), or rotate that individual display between **Landscape** and **Portrait** mode (ideal for mixed horizontal + vertical multi-monitor desks). |
| `(4)` | **`STATS (F7)`** | Show or hide the draggable live performance HUD (FPS, video/audio latency, frame pacing, smoothness score, and bitrate). |
| `(5)` | **`OPTIONS v` Dropdown Menu** | Live on/off toggles during an active session (changes take effect immediately without reconnecting):<br>• **`Gamepad`** — Enable/disable controller passthrough<br>• **`Webcam`** — Enable/disable virtual camera redirection (`F10`)<br>• **`Clipboard`** — Pause or resume two-way clipboard sync<br>• **`Printers`** — Toggle silent PDF printer redirection<br>• **`Mic Passthrough`** — Mute/unmute local microphone passthrough<br>• **`Remote Audio`** — Mute/unmute remote desktop audio |
| `(6)` | **`INPUT: ACTIVE` / `INPUT: LOCKED`** | Quickly toggle whether mouse and keyboard input is sent to this remote monitor window (`F8`). |
| `(7)` | **`DISCONNECT`** | Cleanly closes the remote session, restores the Host's original mic/display layout, keeps the Host safely locked, and returns you to the launcher. |

### Useful Keyboard Shortcuts

> **Note:** When **Apply Windows key combinations** is active (default: while in **Full Screen**), **all keys**—including **Print Screen**, special/media keys, and **`F1`–`F24`**—are forwarded directly to the remote PC so remote apps receive them normally. Use the **top-center green dropdown pill** `(1)` to toggle Fullscreen, Stats, Options, or Disconnect while in Full Screen, or use the function-key shortcuts below in windowed mode (or when Windows key combinations are set to **On this computer**).

| Shortcut | Action |
| :--- | :--- |
| **`F6`** | Toggle Full-Screen Borderless (matches your local monitor resolution 1:1) |
| **`F11`** | Switch between Borderless and standard Windowed titlebar mode |
| **`Alt + Drag`** | Drag a borderless window anywhere across your local monitors |
| **`F8`** | Lock/unlock mouse input capture inside the window (helpful for 3D tools or games) |
| **`F9`** | Force an immediate screen refresh |
| **`F10`** | Toggle local Webcam passthrough on or off |
| **`F7` / `F12`** | Toggle Performance Overlay HUD (`F7`) or Diagnostic Console (`F12`) |

---

## 6. Host Tab Deep Dive: Connection String Options & Trusted Clients

Open the **Host** tab whenever you want detailed control over hosting options, key expiration rules, or paired client access:

![Omni RD Host Tab and Connection String Guide](images/02_host_and_strings_guide.png)

### Connection String Options Explained `(2)` & `(3)`

Before clicking **`Generate String`** `(3)`, use the checkboxes in `(2)` to control how the generated `OMNI3-...` string—and any client trust token created from it—can be used:

| Option | What It Does | When to Use It |
| :--- | :--- | :--- |
| **One-Time Use** | Allows **only one connection**. Once the client disconnects, neither the Connection String **nor** any saved token can reconnect—a brand-new string must be generated. | One-off IT assistance, vendor demos, or temporary access. |
| **Time Limit** (`5 min`, `15 min`, `30 min`, `1 hour`, `2 hours`, `4 hours`, `8 hours`, `12 hours`, `24 hours`, `3 days`, `7 days`, `30 days`) | Sets a strict expiration deadline on **both** the Connection String and the paired client trust token. Once expired, any reconnect attempt is rejected. | Time-boxed access windows (from a quick 5-minute check or 8-hour workday up to 30-day project access). |
| **Passcode** | Encrypts the Connection String using AES-256-GCM. The client must enter this passcode when clicking **`Process Key`**. *(Passcode only unlocks the key text—it does not change use limits or Windows passwords.)* | Extra protection when sharing a key over chat or email. |

#### Quick Combination Matrix

| One-Time Use | Time Limit | How Clients Can Connect |
| :---: | :---: | :--- |
| **Checked** | **Unchecked** | Valid for **1 single connection** anytime until used (`[ONE-TIME]`). |
| **Checked** | **Checked** | Valid for **1 single connection** AND expires if unused when the Time Limit runs out (`[ONE-TIME | Exp ...]`). |
| **Unchecked** | **Checked** | Client can connect and reconnect freely **until the Time Limit expires** (`[PAIRED | Exp ...]`). |
| **Unchecked** | **Unchecked** | **Perpetual pairing:** saves as `[PAIRED | Perpetual]` so the client can reconnect anytime until you remove them in `(5)`. |

### Managing Trusted Clients & Active Sessions `(5)`

The **TRUSTED CLIENTS & ACTIVE SESSIONS** table `(5)` shows all currently **connected (`ONLINE (Active)`)** sessions and **trusted paired clients**:

- **`Close Open Session`**: Immediately disconnects the selected active session without revoking its trust key.
- **`Reject / Remove Client`**: Permanently revokes the selected client's trust key, immediately closes any active session, removes the client from the table, and displays confirmation right beside the button. They will need a brand-new Connection String to reconnect.

*(Historical connection records—including completed One-Time Use sessions—are kept separately in **Logs → Connection Log** so your Host tab stays clean and focused on active/trusted access.)*

---

## 7. Connection Log, Live Diagnostic Logs & Collecting Logs

Select the **Logs** tab in the left sidebar to inspect incoming Host connections and live diagnostic logs in a split view:

![Omni RD Split Logs Tab Guide](images/03_logs_and_connection_history.png)

- **Top Pane — `CONNECTION LOG` `(1)`**: Shows a persistent history of computers that have connected to your Host PC (Client Name, Client IP, User & Monitor info, Connection Type, and Last Connected timestamp with session count). Click **`Clear History`** if you want to clear past connection records.
- **Bottom Pane — `LIVE DIAGNOSTIC LOGS` `(2)`**: Shows the active log file path and live tail of recent events. Click **`Refresh Preview`** to reload, **`Open Logs Folder`** to view raw files, or **`Clear Logs`** to reset diagnostic log files.
- **One-Click Log Export — `Collect Logs...` `(3)`** *(also available on the **Host** tab `(4)`)*: Prompts you to pick a destination folder (starting in your **Downloads** folder) and bundles all Omni RD Host, Client, and Virtual Webcam logs into a single timestamped `.zip` file ready to share with IT support.

---

## 8. How to Disable Hosting

### Option A: Stop Hosting Right Now
1. Open the **Host** tab in the left sidebar.
2. Click the red **`Stop Host Server`** button `(1)`.
3. Hosting stops immediately and no remote clients can connect. *(You can still use the **Connect** tab normally to connect out to other computers.)*

### Option B: Prevent Hosting From Starting Automatically at Boot
1. On the **Host** tab under **HOST SERVER OPTIONS** `(4)`, uncheck **`Run Host at Windows Startup (Pre-logon & Lock Screen)`**.
2. Click **`Stop Host Server`** `(1)` if the server is currently running.

---

## 9. Administrator Note: Console Mirror Mode (`-admin`)

For standard day-to-day remote work, Omni RD defaults exclusively to **`Windows / AD User Logon`** to protect user privacy and keep local workstation displays locked.

IT administrators who need to assist a user by viewing an already-unlocked desktop session without disconnecting them can launch the client with the **`-admin`** flag:

```powershell
omni_client.exe -admin
```

Launching with **`-admin`** reveals the **`Mirror Active Console Session`** radio option on the **Connect** tab. Mirror mode only connects when an active, unlocked session exists on the Host and prompts the logged-in user to click **Approve** within **60 seconds** (with no auto-approve).
