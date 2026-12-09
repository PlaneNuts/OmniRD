#pragma once

#include <cstdint>

namespace omni {

// Default network ports
constexpr uint16_t DEFAULT_VIDEO_UDP_PORT     = 48010;
constexpr uint16_t DEFAULT_INPUT_UDP_PORT     = 48011;
constexpr uint16_t DEFAULT_DISCOVERY_UDP_PORT = 48012; // LAN Host Broadcast & Auto-Discovery Port
constexpr uint16_t DEFAULT_TCP_RESOURCE_PORT  = 48013; // Reliable TCP RDP Resource Channel (Drives, Printers, COM, Location)

// Maximum payload per UDP datagram (stays safely below 1500 Ethernet MTU & VPNs)
constexpr size_t MAX_UDP_PAYLOAD_SIZE = 1360;

// Special stream IDs (Multiplexed over Video & Peripheral channels)
constexpr uint8_t STREAM_ID_WEBCAM      = 200; // Client -> Host Webcam Video Feed
constexpr uint8_t STREAM_ID_MIC_AUDIO      = 201; // Client -> Host Microphone PCM Audio
constexpr uint8_t STREAM_ID_HOST_AUDIO     = 202; // Host -> Client System Audio (Loopback)
constexpr uint8_t STREAM_ID_CLIPBOARD      = 203; // Host -> Client Clipboard Text Sync
constexpr uint8_t STREAM_ID_WEBCAM_CTRL  = 204; // Host -> Client On-Demand Webcam Stream Control
constexpr uint8_t STREAM_ID_SESSION_NOTICE = 249; // Host -> Client Session Disconnect / Security Notice
constexpr uint8_t STREAM_ID_CURSOR         = 250; // Host -> Client Mouse Cursor Shape Update
constexpr uint8_t STREAM_ID_PONG        = 251; // Host -> Client High-Precision Clock Calibration Pong
constexpr uint8_t STREAM_ID_AUTH_RESULT = 252; // Host -> Client Windows Logon / RDP Auth Result
constexpr uint8_t STREAM_ID_RUMBLE      = 253; // Host -> Client Gamepad Force-Feedback Rumble
constexpr uint8_t STREAM_ID_CONTROL     = 254;
constexpr uint8_t STREAM_ID_TOPOLOGY    = 255;

#pragma pack(push, 1)

enum PacketFlags : uint8_t {
    FLAG_NONE           = 0,
    FLAG_KEYFRAME       = 1 << 0, // IDR / Intra-refresh start
    FLAG_END_OF_FRAME   = 1 << 1, // Last fragment of current frame
    FLAG_FEC_PARITY     = 1 << 2, // XOR FEC parity packet for the frame group
    FLAG_CODEC_HEVC     = 1 << 3, // Bitstream is HEVC/H.265 (0 = H.264 AVC)
    FLAG_HDR10_PQ          = 1 << 4, // Color space is HDR10 BT.2020 SMPTE 2084 PQ 10-bit (0 = SDR 8-bit)
    FLAG_IDLE_HEARTBEAT    = 1 << 5, // Unchanged static monitor keepalive frame (client keeps DPB synced without idle re-upload)
    FLAG_COLOR_FULL_709    = 1 << 6, // SDR NV12 is Full-Range (0-255) BT.709
    FLAG_COLOR_LIMITED_709 = 1 << 7, // SDR NV12 is Studio/Limited-Range (16-235) BT.709
};

// 16-Byte Multiplexed Wire Header for UDP Video, Webcam, & Audio Transport
struct VideoPacketHeader {
    uint8_t  stream_id;       // 0..3 = Monitors, 200 = Webcam, 201 = Mic, 253 = Rumble, 255 = Topology
    uint8_t  flags;           // Bitmask of PacketFlags
    uint16_t frame_id;        // Rolling frame counter per stream
    uint16_t fragment_idx;    // 0 .. data_fragments - 1 (or data_fragments for FEC parity)
    uint16_t total_fragments; // Number of data fragments in this frame
    uint64_t capture_qpc_us;  // Sender QueryPerformanceCounter in microseconds
};

// Display geometry broadcast from Host -> Client so Client can spawn matching windows
// and map relative/absolute mouse coordinates across virtual monitor boundaries
struct MonitorDescriptor {
    uint8_t  stream_id;
    int32_t  desktop_left;
    int32_t  desktop_top;
    int32_t  width;
    int32_t  height;
};

struct TopologyPacket {
    uint8_t           magic[4]; // "OMRD"
    uint8_t           num_monitors;
    MonitorDescriptor monitors[4];
};

// LAN Host Discovery Beacon Packet (Broadcast on UDP 48012 every 1s & in reply to Client Discovery Probes)
struct HostDiscoveryBeacon {
    uint8_t  magic[4];              // "OMDC" (Omni Discovery)
    uint8_t  is_probe;              // 1 = Client searching for Hosts, 0 = Host announcing itself
    uint8_t  active_monitors;       // Current physical/virtual monitors on Host
    uint16_t host_input_port;       // Default 48011
    uint16_t default_video_port;    // Default 48010
    char     hostname[64];          // Computer Name (e.g. "GAMING-RIG" or "WIN11-VM")
    char     host_ip[32];           // Primary LAN IPv4 address
    char     access_code[16];       // Reserved / empty in v3.0.0 (no secrets broadcast on LAN)
    char     gpu_name[64];          // Adapter description (e.g. "NVIDIA GeForce RTX 4070" or "VM Virtual Display")
};

enum InputMessageType : uint8_t {
    INPUT_MSG_MOUSE_MOVE        = 1,
    INPUT_MSG_MOUSE_BUTTON      = 2,
    INPUT_MSG_MOUSE_WHEEL       = 3,
    INPUT_MSG_KEY               = 4,
    INPUT_MSG_REQUEST_IDR       = 5,
    INPUT_MSG_CLIENT_HELLO      = 6,
    INPUT_MSG_GAMEPAD_XUSB      = 7,  // Xbox 360 / XInput Controller State -> ViGEmBus
    INPUT_MSG_MIC_PCM           = 8,  // Low-latency 10ms 16-bit PCM Microphone Frame
    INPUT_MSG_WEBCAM_FRAGMENT   = 9,  // Fragmented Webcam Frame (Client -> Host)
    INPUT_MSG_USBIP_ATTACH      = 10, // Generic USB/IP Device Passthrough Control
    INPUT_MSG_AUTH_LOGON        = 11, // Windows User Logon / Session Mode Request (RDP-style or Mirror)
    INPUT_MSG_SET_RESOLUTION    = 12, // Dynamic Host Display Resolution Request (Fullscreen Native Match)
    INPUT_MSG_CLIENT_DISCONNECT = 13, // Clean Client Session Disconnect Notification
    INPUT_MSG_PING              = 14, // Client -> Host high-precision latency clock synchronization ping
    INPUT_MSG_PONG              = 15, // Host -> Client ping reply with host timestamp
    INPUT_MSG_CLIPBOARD         = 16, // Client -> Host clipboard text/file/image fragment
    INPUT_MSG_WEBCAM_ENABLE     = 17, // Client -> Host toggle Virtual Webcam visibility in Device Manager & apps
    INPUT_MSG_MIC_ENABLE        = 18, // Client -> Host toggle Microphone passthrough mute/restore
    INPUT_MSG_HDR_CAPS          = 19, // Client -> Host advertise HEVC Main10 decode & HDR10 display capability
};

enum SessionMode : uint8_t {
    SESSION_MODE_MIRROR    = 0, // Mirror active console session directly
    SESSION_MODE_RDP_LOGON = 1, // Authenticate Windows user, use pure virtual displays & lock Host to native Winlogon on disconnect
};

enum AuthStatus : uint8_t {
    AUTH_STATUS_OK                  = 0,
    AUTH_STATUS_INVALID_CREDENTIALS = 1,
    AUTH_STATUS_ACCESS_DENIED_GROUP = 2,
    AUTH_STATUS_OTHER_USER_ACTIVE   = 3, // Another user is actively signed in (Local or Windows RDP); client may request access
    AUTH_STATUS_ACCESS_PENDING      = 4, // Host access request prompt is awaiting Approve/Deny or timeout
    AUTH_STATUS_REQUEST_DENIED      = 5, // Signed-in user on Host denied the connection request
    AUTH_STATUS_NO_ACTIVE_SESSION   = 6, // Mirror requested with no active logged-in session on Host
    AUTH_STATUS_REQUEST_TIMEOUT     = 7, // Mirror approval timed out (60s) without acceptance on Host
};

struct SessionAuthRequestPacket {
    uint8_t  msg_type;          // INPUT_MSG_AUTH_LOGON
    uint8_t  session_mode;      // SessionMode (0 = Mirror, 1 = Windows User Logon)
    uint16_t client_video_port; // Client UDP video port
    char     username[64];      // Windows Username (or DOMAIN\User)
    char     domain[64];        // Windows Domain (or "." for local machine)
    char     password[64];      // Windows Password
    char     access_pin[15];    // Host 6-digit Session PIN (for Mirror mode)
    uint8_t  requested_monitors;// Client requested monitor count (1..4)
};

constexpr uint8_t AUTH_TRANSPORT_SYMMETRIC_UDP = 0x01; // Client sends & receives on the same UDP socket (stateful firewall / NAT safe)

// Optional extended authentication payload identifying the connecting Client PC & v3.0.0 Trust/Invite credentials
struct SessionAuthExtendedPacket {
    SessionAuthRequestPacket base;
    char     client_hostname[64]; // Local computer name of connecting Client
    char     client_user[64];     // Local Windows username on connecting Client
    char     client_version[16];  // Client Omni RD version string
    char     client_id[40];       // Persistent unique Client ID
    char     auth_token[80];      // Persistent per-client trust token (64 hex chars when paired)
    char     invite_id[20];       // Connection String invite ID (16 hex chars when pairing)
    char     invite_secret[48];   // Connection String invite secret (32 hex chars when pairing)
    uint8_t  request_access;      // 1 = client explicitly requested access over active signed-in user conflict
    uint8_t  reserved_v4[3];      // reserved_v4[0]: transport flags (AUTH_TRANSPORT_SYMMETRIC_UDP)
};

struct SessionAuthResponsePacket {
    uint8_t  status;            // AuthStatus
    uint8_t  session_mode;      // SessionMode active
    uint8_t  active_monitors;   // Number of monitors active on Host
    uint8_t  conflict_flags;    // bit 0: active session is Windows RDP
    char     message[160];      // Human-readable status or error message
};

struct SessionAuthResponseExtendedPacket {
    SessionAuthResponsePacket base; // Preserves exact 164-byte base header
    uint8_t trust_issued;           // 1 = Host issued a new persistent trust token
    uint8_t client_rejected;        // 1 = Host rejected/removed client; clear cached trust token
    uint8_t conflict_flags;         // bit 0: active session is Windows RDP
    uint8_t retry_after_sec;        // Remaining seconds until 30s auto-approve when status == AUTH_STATUS_ACCESS_PENDING
    char    issued_client_id[40];
    char    issued_trust_token[80]; // Persistent trust token for future reconnects
};

enum SessionNoticeType : uint8_t {
    SESSION_NOTICE_DISCONNECTED_OTHER_USER = 1,
    SESSION_NOTICE_INFO                    = 2,
    SESSION_NOTICE_DISCONNECTED_BY_HOST    = 3,
    SESSION_NOTICE_CLIENT_REJECTED         = 4,
    SESSION_NOTICE_LAYOUT_SETTLING         = 5,
    SESSION_NOTICE_LAYOUT_READY            = 6,
};

struct SessionNoticePacket {
    uint8_t notice_type; // SessionNoticeType
    uint8_t reserved[3];
    char    message[192];
};

enum RemoteCursorType : uint8_t {
    CURSOR_TYPE_ARROW       = 0,  // Standard arrow (IDC_ARROW)
    CURSOR_TYPE_IBEAM       = 1,  // Text editing I-beam (IDC_IBEAM)
    CURSOR_TYPE_WAIT        = 2,  // Busy / Wait (IDC_WAIT)
    CURSOR_TYPE_CROSS       = 3,  // Precision crosshair (IDC_CROSS)
    CURSOR_TYPE_SIZENWSE    = 4,  // Diagonal resize \ (IDC_SIZENWSE - top-left / bottom-right)
    CURSOR_TYPE_SIZENESW    = 5,  // Diagonal resize / (IDC_SIZENESW - top-right / bottom-left)
    CURSOR_TYPE_SIZEWE      = 6,  // Horizontal resize <-> (IDC_SIZEWE - left / right borders)
    CURSOR_TYPE_SIZENS      = 7,  // Vertical resize ^v (IDC_SIZENS - top / bottom borders)
    CURSOR_TYPE_SIZEALL     = 8,  // 4-way move (IDC_SIZEALL)
    CURSOR_TYPE_NO          = 9,  // Slashed circle / not allowed (IDC_NO)
    CURSOR_TYPE_HAND        = 10, // Pointing hand (IDC_HAND - browser links & clickable UI)
    CURSOR_TYPE_APPSTARTING = 11, // Arrow with hourglass (IDC_APPSTARTING)
    CURSOR_TYPE_HIDDEN      = 12, // Cursor invisible / hidden
};

struct CursorShapePacket {
    uint8_t cursor_type; // RemoteCursorType
    uint8_t is_visible;  // 1 = visible, 0 = hidden
    int16_t hotspot_x;
    int16_t hotspot_y;
};

struct ResolutionChangePacket {
    uint8_t  msg_type;          // INPUT_MSG_SET_RESOLUTION
    uint8_t  stream_id;         // Target monitor index (0..3)
    uint16_t reserved;
    uint32_t width;             // Requested native width (e.g. 1920)
    uint32_t height;            // Requested native height (e.g. 1080)
};

// Client -> Host HDR & HEVC Main10 capability advertisement
struct HdrCapsPacket {
    uint8_t  msg_type;              // INPUT_MSG_HDR_CAPS
    uint8_t  hevc_decode_supported; // 1 = Client has HEVC Main10 (P010) hardware/MFT decoder
    uint8_t  hdr10_display_enabled; // 1 = Client local monitor currently has Windows HDR enabled
    uint8_t  hdr_requested;         // 1 = Client wants Host to enable HDR on virtual displays if supported
    uint16_t max_luminance_nits;    // e.g. 1000
    uint16_t sdr_white_nits;        // e.g. 240
};

// High-precision clock calibration packet for microsecond-exact glass-to-glass latency
struct PingPacket {
    uint8_t  msg_type;          // INPUT_MSG_PING or INPUT_MSG_PONG
    uint8_t  reserved[7];
    uint64_t client_time_us;    // Client QPC timestamp when ping sent
    uint64_t host_time_us;      // Host QPC timestamp when ping received
};

// Cross-Monitor Synchronized Input & Control Packet (Client -> Host)
struct ClientInputPacket {
    uint8_t  msg_type;        // InputMessageType
    uint8_t  stream_id;       // Active client window stream index (or requested_monitors on CLIENT_HELLO)
    uint8_t  button_or_state; // Mouse button index or key state (1 = down, 0 = up)
    uint8_t  is_relative;     // 1 = relative delta mode, 0 = absolute virtual desktop mode
    int16_t  rel_dx;          // Relative motion X delta
    int16_t  rel_dy;          // Relative motion Y delta
    int32_t  virtual_x;       // Mapped Windows virtual desktop X coordinate (or client video port on CLIENT_HELLO)
    int32_t  virtual_y;       // Mapped Windows virtual desktop Y coordinate (or access_code PIN on CLIENT_HELLO)
    int16_t  wheel_delta;     // Vertical scroll delta
    uint32_t vk_code;         // Win32 Virtual-Key code (for keyboard events)
    uint32_t scan_code;       // Hardware scan code
    uint64_t client_time_us;  // Client timestamp
};

// ============================================================================
// Phase 6: Peripheral Passthrough Wire Structs (Gamepad, Microphone, Webcam, USB)
// ============================================================================

// 1. Gamepad State Packet (Client SDL_Gamepad -> Host ViGEmBus Virtual X360 Controller)
struct GamepadStatePacket {
    uint8_t  msg_type;        // INPUT_MSG_GAMEPAD_XUSB
    uint8_t  controller_idx;  // 0..3 player slot
    uint16_t buttons;         // XUSB_BUTTON bitmask (DPAD, A/B/X/Y, Bumpers, Thumb clicks, Start/Back/Guide)
    uint8_t  left_trigger;    // 0..255
    uint8_t  right_trigger;   // 0..255
    int16_t  thumb_lx;        // -32768..32767
    int16_t  thumb_ly;        // -32768..32767
    int16_t  thumb_rx;        // -32768..32767
    int16_t  thumb_ry;        // -32768..32767
    uint64_t client_time_us;
};

// Host -> Client Gamepad Force-Feedback / Rumble Packet (sent with VideoPacketHeader stream_id = STREAM_ID_RUMBLE)
struct GamepadRumblePacket {
    uint8_t  controller_idx;
    uint8_t  large_motor;     // 0..255 low-frequency rumble motor
    uint8_t  small_motor;     // 0..255 high-frequency rumble motor
    uint8_t  led_number;      // Player LED index
};

// 2. Microphone Audio Packet (Client SDL_AudioStream -> Host Virtual Audio Render Endpoint)
// 10ms frame @ 48,000 Hz Mono 16-bit PCM = 480 samples (960 bytes, fits in 1 single UDP datagram!)
constexpr uint32_t MIC_SAMPLE_RATE = 48000;
constexpr uint32_t MIC_CHANNELS    = 1;
constexpr uint32_t MIC_SAMPLES_PER_PACKET = 480; // 10ms chunk

struct MicrophoneAudioPacket {
    uint8_t  msg_type;        // INPUT_MSG_MIC_PCM
    uint8_t  channels;        // 1 = Mono
    uint16_t sequence;        // Rolling audio packet counter
    uint32_t sample_rate;     // 48000 Hz
    uint16_t sample_count;    // 480 samples
    uint64_t client_time_us;
    int16_t  pcm_samples[MIC_SAMPLES_PER_PACKET];
};

// 3. Webcam Frame Header (Client SDL_Camera -> Host Virtual Camera / Shared Memory Sink)
struct WebcamFragmentHeader {
    uint8_t  msg_type;        // INPUT_MSG_WEBCAM_FRAGMENT
    uint8_t  pixel_format;    // 0 = BGRA32, 2 = JPEG, 255 = stream stopped
    uint16_t width;           // e.g. 640
    uint16_t height;          // e.g. 360 or 480
    uint16_t frame_id;        // Rolling webcam frame counter
    uint16_t fragment_idx;    // 0 .. total_fragments - 1
    uint16_t total_fragments; // Total fragments in this webcam frame
    uint64_t client_time_us;
};

// Host -> Client On-Demand Webcam Stream Demand Control (sent with VideoPacketHeader stream_id = STREAM_ID_WEBCAM_CTRL)
struct WebcamControlPacket {
    uint8_t want_stream; // 1 = Host app actively requesting camera frames, 0 = Idle (keep local camera closed)
    uint8_t reserved[7];
};

// Client -> Host Toggle Virtual Camera Presence (matches Connection Bar CAM: ON / CAM: OFF)
struct WebcamEnablePacket {
    uint8_t msg_type;    // INPUT_MSG_WEBCAM_ENABLE
    uint8_t enabled;     // 1 = Attach/Start Virtual Webcam on Host, 0 = Stop & Remove Virtual Webcam from Host
    uint8_t reserved[2];
};

// Client -> Host Toggle Microphone Redirection
struct MicEnablePacket {
    uint8_t msg_type;    // INPUT_MSG_MIC_ENABLE
    uint8_t enabled;
    uint8_t reserved[2];
};

// 4. Generic USB/IP Device Passthrough Control Packet (Smartcards, YubiKey, 3DConnexion, HOTAS)
struct UsbIpControlPacket {
    uint8_t  msg_type;        // INPUT_MSG_USBIP_ATTACH
    uint8_t  action;          // 1 = Attach Remote BusID, 0 = Detach
    uint16_t tcp_port;        // Default 3240 (usbipd-win standard port)
    char     bus_id[32];      // e.g. "1-4" or "2-1" exported by Client usbipd
};

// 5. Host -> Client System Audio Loopback Packet (sent with VideoPacketHeader stream_id = STREAM_ID_HOST_AUDIO)
// 5ms frame @ 48,000 Hz Stereo 16-bit PCM = 240 stereo frames (960 bytes PCM, fits in 1 single UDP datagram!)
constexpr uint32_t HOST_AUDIO_SAMPLE_RATE       = 48000;
constexpr uint32_t HOST_AUDIO_CHANNELS          = 2;
constexpr uint32_t HOST_AUDIO_FRAMES_PER_PACKET = 240; // 5ms stereo chunk

struct HostAudioPacket {
    uint16_t sequence;        // Rolling audio packet counter
    uint16_t sample_count;    // Stereo frames per packet (240 = 5ms @ 48kHz)
    uint32_t sample_rate;     // 48000 Hz
    uint8_t  channels;        // 2 = Stereo
    uint8_t  reserved[3];
    int16_t  pcm_samples[HOST_AUDIO_FRAMES_PER_PACKET * HOST_AUDIO_CHANNELS]; // Interleaved L, R int16
};

// 6. Bidirectional Clipboard Text, File Drop & Image Sync (Client <-> Host)
constexpr uint8_t CLIPBOARD_FORMAT_TEXT  = 0;
constexpr uint8_t CLIPBOARD_FORMAT_FILES = 1;
constexpr uint8_t CLIPBOARD_FORMAT_IMAGE = 2; // PNG-compressed CF_DIB image
constexpr size_t CLIPBOARD_MAX_BYTES     = 16 * 1024 * 1024;
constexpr size_t CLIPBOARD_CHUNK_BYTES   = 1200;

struct ClipboardFragmentPacket {
    uint8_t  msg_type;        // INPUT_MSG_CLIPBOARD (Client->Host) or 0 (Host->Client under VideoPacketHeader)
    uint8_t  format;          // CLIPBOARD_FORMAT_TEXT (0) or CLIPBOARD_FORMAT_FILES (1)
    uint16_t fragment_idx;    // 0 .. total_fragments - 1
    uint16_t total_fragments; // >= 1
    uint16_t chunk_len;       // Actual valid bytes in data[]
    uint32_t transfer_id;     // Monotonic per-sender transfer identifier
    uint32_t total_bytes;     // Total payload size across all fragments (<= CLIPBOARD_MAX_BYTES)
    uint64_t content_hash;    // FNV-1a 64-bit hash of complete payload (for integrity + echo suppression)
    char     data[CLIPBOARD_CHUNK_BYTES];
};
constexpr size_t CLIPBOARD_FRAGMENT_HEADER_SIZE = sizeof(ClipboardFragmentPacket) - CLIPBOARD_CHUNK_BYTES;

#pragma pack(pop)

// dwExtraInfo marker attached to Omni_RD's remote-injected SendInput() events so
// local-privacy WH_MOUSE_LL / WH_KEYBOARD_LL hooks distinguish remote vs physical Host hardware input.
constexpr uintptr_t OMNI_INJECTED_INPUT_TAG = 0x4F4D5244u; // 'OMRD'

} // namespace omni
