#pragma once

#include <cstdint>

namespace sonic {

// Default network ports
constexpr uint16_t DEFAULT_VIDEO_UDP_PORT     = 48010;
constexpr uint16_t DEFAULT_INPUT_UDP_PORT     = 48011;
constexpr uint16_t DEFAULT_DISCOVERY_UDP_PORT = 48012; // LAN Host Broadcast & Auto-Discovery Port

// Maximum payload per UDP datagram (stays safely below 1500 Ethernet MTU & VPNs)
constexpr size_t MAX_UDP_PAYLOAD_SIZE = 1360;

// Special stream IDs (Multiplexed over Video & Peripheral channels)
constexpr uint8_t STREAM_ID_WEBCAM      = 200; // Client -> Host Webcam Video Feed
constexpr uint8_t STREAM_ID_MIC_AUDIO   = 201; // Client -> Host Microphone PCM Audio
constexpr uint8_t STREAM_ID_HOST_AUDIO  = 202; // Host -> Client System Audio (Loopback)
constexpr uint8_t STREAM_ID_RUMBLE      = 253; // Host -> Client Gamepad Force-Feedback Rumble
constexpr uint8_t STREAM_ID_CONTROL     = 254;
constexpr uint8_t STREAM_ID_TOPOLOGY    = 255;

#pragma pack(push, 1)

enum PacketFlags : uint8_t {
    FLAG_NONE          = 0,
    FLAG_KEYFRAME      = 1 << 0, // IDR / Intra-refresh start
    FLAG_END_OF_FRAME  = 1 << 1, // Last fragment of current frame
    FLAG_FEC_PARITY    = 1 << 2, // XOR FEC parity packet for the frame group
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
    uint8_t           magic[4]; // "SNVD"
    uint8_t           num_monitors;
    MonitorDescriptor monitors[4];
};

// LAN Host Discovery Beacon Packet (Broadcast on UDP 48012 every 1s & in reply to Client Discovery Probes)
struct HostDiscoveryBeacon {
    uint8_t  magic[4];              // "SNDC" (Sonic Discovery)
    uint8_t  is_probe;              // 1 = Client searching for Hosts, 0 = Host announcing itself
    uint8_t  active_monitors;       // Current physical/virtual monitors on Host
    uint16_t host_input_port;       // Default 48011
    uint16_t default_video_port;    // Default 48010
    char     hostname[64];          // Computer Name (e.g. "GAMING-RIG" or "WIN11-VM")
    char     host_ip[32];           // Primary LAN IPv4 address
    char     access_code[16];       // 6-Digit Session PIN / Connection Code
    char     gpu_name[64];          // Adapter description (e.g. "NVIDIA GeForce RTX 4070" or "VM Virtual Display")
};

enum InputMessageType : uint8_t {
    INPUT_MSG_MOUSE_MOVE      = 1,
    INPUT_MSG_MOUSE_BUTTON    = 2,
    INPUT_MSG_MOUSE_WHEEL     = 3,
    INPUT_MSG_KEY             = 4,
    INPUT_MSG_REQUEST_IDR     = 5,
    INPUT_MSG_CLIENT_HELLO    = 6,
    INPUT_MSG_GAMEPAD_XUSB    = 7,  // Xbox 360 / XInput Controller State -> ViGEmBus
    INPUT_MSG_MIC_PCM         = 8,  // Low-latency 10ms 16-bit PCM Microphone Frame
    INPUT_MSG_WEBCAM_FRAGMENT = 9,  // Fragmented Webcam Frame (Client -> Host)
    INPUT_MSG_USBIP_ATTACH    = 10, // Generic USB/IP Device Passthrough Control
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
    uint8_t  pixel_format;    // 0 = RGB24/RGBA32, 1 = NV12/YUY2
    uint16_t width;           // e.g. 640
    uint16_t height;          // e.g. 360 or 480
    uint16_t frame_id;        // Rolling webcam frame counter
    uint16_t fragment_idx;    // 0 .. total_fragments - 1
    uint16_t total_fragments; // Total fragments in this webcam frame
    uint64_t client_time_us;
};

// 4. Generic USB/IP Device Passthrough Control Packet (Smartcards, YubiKey, 3DConnexion, HOTAS)
struct UsbIpControlPacket {
    uint8_t  msg_type;        // INPUT_MSG_USBIP_ATTACH
    uint8_t  action;          // 1 = Attach Remote BusID, 0 = Detach
    uint16_t tcp_port;        // Default 3240 (usbipd-win standard port)
    char     bus_id[32];      // e.g. "1-4" or "2-1" exported by Client usbipd
};

#pragma pack(pop)

} // namespace sonic
