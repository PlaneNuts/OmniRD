# Omni Remote Desktop (Omni RD) — Non-Technical User Guide

> **Version:** Omni RD v3.0.11 (Windows 10 / 11)  
> **Intended Audience:** All employees, designers, engineers, and remote team members using Omni RD to work remotely or share a computer safely.

---

## 1. What Is Omni RD?

**Omni RD** lets you view and control another Windows computer from your desk or laptop as cleanly as if you were sitting directly in front of it—complete with multiple monitors, smooth motion, sound, microphone, webcam, printers, and game controllers.

Even if your office workstation has no physical monitors plugged into it, or sits locked at the Windows sign-in screen, Omni RD keeps it accessible securely over your company network or VPN.

---

## 2. Key Features & How the Technology Works (Plain English)

| Feature | What It Means for You | How It Works Under the Hood (Simplified) |
| :--- | :--- | :--- |
| **Smooth, Lag-Free Screen Streaming** | Typing, scrolling windows, watching video, and working in 3D/creative apps feels crisp and immediate rather than sluggish. | Instead of taking slow CPU screenshots, your Host PC's graphics card (**NVENC**) compresses video directly from display memory and sends it over fast **UDP** packets (`48010`/`48011`) with built-in packet recovery (**XOR FEC**). |
| **Virtual Multi-Monitor Support** | Open **1 to 4** remote monitors even on a headless office computer with no screens plugged in. | Omni RD creates virtual displays via the **Parsec Virtual Display Driver**, and remembers/restores your office PC's physical screen layout when you disconnect. |
| **Privacy Curtain & AD Sign-In** | People walking past your office monitor cannot watch what you are working on. | In **Windows / AD User Logon** mode (default), Omni RD locks the physical PC and covers local displays with a privacy curtain while signing into your Windows / Active Directory account. |
| **Safe Screen Sharing (Mirror)** | Let a coworker or IT helper watch and assist on an already-logged-in computer without kicking off their session. | **Mirror Active Console Session** only connects when someone is already signed in (physically, via Windows RDP, or Omni RD) and asks them to click **Approve** within 60 seconds. |
| **Plug-and-Play Audio, Mic, Webcam & Printers** | Hear remote computer audio, speak through your own headset mic on remote calls, share your camera, copy/paste text/images/files, and print locally as PDFs. | Audio, mic, webcam, clipboard, silent PDF printing, and up to 4 gamepads stream securely alongside video—and your office PC's original microphone is automatically restored on disconnect. |
| **Encrypted Connection Strings (`OMNI3-`)** | Nobody can connect to your PC just by knowing its IP address. | Every new client must first present a Host-generated **Connection String** (optionally encrypted with AES-256-GCM using a **Passcode**) before it can connect. |

---

## 3. Two Connection Modes: Which Should I Choose?

| Mode | Best Used When... | What Happens on the Remote PC |
| :--- | :--- | :--- |
| **Windows / AD User Logon** *(Default)* | You are connecting to **your own office workstation** or signing into a shared workstation with your own Windows / Active Directory account. | **Private session:** Displays virtual monitors for you and hides/locks the office screen with a privacy curtain. If someone else is signed in, warns you first and gives them 30 seconds to Approve/Deny (auto-approves after 30s if unattended). When you disconnect, the office PC stays safely locked. |
| **Mirror Active Console Session** | You want **IT support or screen sharing** on a desktop where someone is already logged in—without disconnecting them. | **Shared view:** Connects only if an active, unlocked session is running (otherwise shows *"No active session to mirror"*). Immediately prompts the person at the Host to click **Approve** or **Deny**; waits **1 minute (60 seconds)** and automatically cancels if nobody responds. Does **not** disconnect active Windows Remote Desktop (`mstsc`) sessions. |

---

## 4. Quick-Start Guide: How to Connect

![Omni RD Connect Tab Guide](images/01_connect_guide.png)

### Step-by-Step Instructions

1. **Get a Connection String from the Host PC (First Time Only)**
   - On the computer you want to connect **to**, open Omni RD, go to the **Host** tab, and click **`Generate String`** -> **`Copy String`** (see Section 5 below for sharing options).
   - Send that `OMNI3-...` text string to your laptop/client PC (via Teams, Slack, email, etc.). If a **Passcode** was set, also note the passcode.

2. **Open Omni RD Client & Paste the Key `(2)`**
   - Launch **Omni RD Client** (it opens on the **Connect** tab).
   - Paste the `OMNI3-...` string into the **`Conn. String:`** box and click **`Process Key`** `(2)`.
   - If the key is Passcode-protected, enter the passcode when prompted.
   - Omni RD automatically fills in the **Custom Name**, **Host IP**, and pairing status, while keeping the Connection String visible in the box.

3. **Choose Connection Mode `(3)` & Enter Credentials `(4)`**
   - **`Windows / AD User Logon`** `(3)` is selected by default.
   - Type your **User / Domain** (for example `alex.morgan@company.com` or `DOMAIN\username`) and **Password** `(4)`.
   - *(Tip: Pressing **Enter** inside the Password field saves your profile and connects immediately! Or click **`Save Host`** to store it first.)*

4. **Display & Peripheral Settings *(Optional)* `(5)`**
   - Pick **Monitors to Open** (`1` to `4` monitors) and **Display Mode** (such as `Match Host Native (1:1)` or `Full Screen Borderless`).
   - Click **`Passthrough Settings...`** `(5)` to choose which local devices carry over to the remote PC:

![Omni RD Passthrough Settings Modal](images/omni_rd_passthrough_modal.png)

5. **Click `CONNECT TO HOST` `(6)`**
   - Once paired with a reusable/permanent key, your host appears in **Saved Host Profiles** `(1)` marked `[PAIRED]`. Next time you need to connect, simply select it from the list, enter your AD password if needed, and click **`CONNECT TO HOST`** `(6)`.

### Useful In-Session Controls

While connected, move your mouse to the **top-center edge** of any remote monitor window to reveal the floating toolbar (`[:: DRAG WINDOW ::]`, `[ FULLSCREEN ]`, `[ BORDER ]`, `[ STATS ]`, `[ CMD ]`, and `[ DISCONNECT ]`):

| Shortcut | Action |
| :--- | :--- |
| **`F6`** | Toggle Full-Screen Borderless (matches your local monitor resolution 1:1) |
| **`F11`** | Switch between Borderless and standard Windowed titlebar mode |
| **`Alt + Drag`** | Drag a borderless window anywhere across your local monitors |
| **`F8`** | Lock/unlock mouse cursor inside the window (helpful for 3D design tools or games) |
| **`F9`** | Refresh screen immediately if an image ever looks frozen |
| **`F10`** | Turn local Webcam passthrough on or off |
| **`F7` / `F12`** | Toggle Performance Overlay HUD (`F7`) or Diagnostic Console (`F12`) |

---

## 5. Sharing Your PC & Understanding Connection String Options

Open the **Host** tab in Omni RD whenever you want someone (or your own laptop) to connect **to** the computer you are sitting at:

![Omni RD Host Tab and Connection String Guide](images/02_host_and_strings_guide.png)

### Connection String Options Explained `(2)` & `(3)`

Before clicking **`Generate String`** `(3)`, use the checkboxes in `(2)` to control how the generated `OMNI3-...` string—and any paired client trust token created from it—can be used:

| Option | What It Does | When to Use It |
| :--- | :--- | :--- |
| **One-Time Use** | Allows **only one connection**. Once the client disconnects, neither that Connection String **nor** any saved client token can be used to connect again—a brand-new string must be generated. | One-off IT help, vendor demos, or temporary access. |
| **Time Limit** (`5 min`, `15 min`, `1 hour`, `24 hours`) | Sets a strict expiration deadline on **both** the Connection String and the generated client trust token. Once the timer expires, any attempt to connect or reconnect using that key/token is rejected. | Time-boxed access windows (such as a 1-hour troubleshooting session or 24-hour remote workday). |
| **Passcode** | Encrypts the Connection String text using AES-256-GCM encryption. The person connecting must enter this passcode when they click **`Process Key`**. **Note:** Passcode is *only* used to unlock/decode the Connection String—it does not change use limits or Windows passwords. | Extra protection when pasting a Connection String into chat or email. |

#### Quick Combination Matrix

| One-Time Use | Time Limit | How Clients Can Connect |
| :---: | :---: | :--- |
| **Checked** | **Unchecked** | Valid for **1 single connection** anytime until used. |
| **Checked** | **Checked** | Valid for **1 single connection** AND expires if unused when the Time Limit runs out. |
| **Unchecked** | **Checked** | Client can connect and reconnect freely **until the Time Limit expires**; after expiration both the string and token stop working. |
| **Unchecked** | **Unchecked** | **Permanent pairing:** saves as `[PAIRED]` so the client can reconnect anytime until you remove them in `(5)`. |

### Managing Connected & Previously Paired Computers `(5)`

- **`Close Open Session`**: Immediately disconnects whoever is currently connected to your computer.
- **`Reject / Remove Client`**: Permanently revokes a previously paired computer's access. They will not be able to reconnect—even with an older saved Connection String—unless you generate a brand-new string for them.

---

## 6. How to Disable Hosting

If you no longer want other computers to connect to your PC—temporarily or permanently—use the **Host** tab shown in the screenshot above:

### Option A: Turn Off Hosting Immediately (Right Now)
1. Click **`Host`** in the left navigation sidebar.
2. Click the red **`Stop Host Server`** button `(1)`.
3. The Host server stops listening right away, and no remote clients can connect. *(You can still use the **Connect** tab normally to connect out to other computers. Click **`Start Host Server`** anytime if you want to host again.)*

### Option B: Stop Hosting From Turning On Automatically When Windows Starts
1. On the **Host** tab under **HOST SERVER OPTIONS**, **uncheck** **`Run Host at Windows Startup (Pre-logon & Lock Screen)`** `(4)`.
2. Click **`Stop Host Server`** `(1)` if the server is currently running.
3. Omni RD Host will remain off across reboots until you manually start it again.
