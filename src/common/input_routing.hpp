#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <dxgiformat.h>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

namespace omni::common {

struct ClientStreamWindowRect {
    int stream_id = 0;
    int left = 0;
    int top = 0;
    int width = 0;
    int height = 0;
};

struct ResolvedClientMouseTarget {
    int stream_id = 0;
    float local_x = 0.0f;
    float local_y = 0.0f;
    int win_w = 1;
    int win_h = 1;
    bool rerouted = false;
};

// Routes window-relative SDL mouse coordinates across multiple Omni RD Client windows.
// During a mouse drag (button held), Windows/SDL captures motion events to the origin window,
// causing local_x/local_y to exceed [0..win_w, 0..win_h] as the cursor enters another monitor window.
// Mapping via global Client desktop coordinates allows dragging windows smoothly across streams.
inline ResolvedClientMouseTarget ResolveClientMouseTarget(
    int source_stream_id,
    float source_local_x,
    float source_local_y,
    bool allow_cross_window,
    const std::vector<ClientStreamWindowRect>& windows) {
    ResolvedClientMouseTarget out{};
    out.stream_id = source_stream_id;
    out.local_x = source_local_x;
    out.local_y = source_local_y;

    const ClientStreamWindowRect* src = nullptr;
    for (const auto& w : windows) {
        if (w.stream_id == source_stream_id) {
            src = &w;
            break;
        }
    }
    if (!src || src->width <= 0 || src->height <= 0) {
        return out;
    }

    out.win_w = src->width;
    out.win_h = src->height;

    const bool inside_source =
        (source_local_x >= 0.0f && source_local_x < static_cast<float>(src->width) &&
         source_local_y >= 0.0f && source_local_y < static_cast<float>(src->height));
    if (!allow_cross_window || inside_source || windows.size() <= 1) {
        return out;
    }

    const float gx = static_cast<float>(src->left) + source_local_x;
    const float gy = static_cast<float>(src->top) + source_local_y;

    // 1. Direct hit test against all open Omni_RD monitor windows in Client desktop coordinates
    for (const auto& w : windows) {
        if (w.width <= 0 || w.height <= 0) continue;
        const float wl = static_cast<float>(w.left);
        const float wt = static_cast<float>(w.top);
        const float wr = wl + static_cast<float>(w.width);
        const float wb = wt + static_cast<float>(w.height);
        if (gx >= wl && gx < wr && gy >= wt && gy < wb) {
            out.stream_id = w.stream_id;
            out.local_x = gx - wl;
            out.local_y = gy - wt;
            out.win_w = w.width;
            out.win_h = w.height;
            out.rerouted = (w.stream_id != source_stream_id);
            return out;
        }
    }

    // 2. While dragging across a gap between windowed Client monitors, snap to the nearest monitor window
    const ClientStreamWindowRect* best = src;
    double best_dist2 = (std::numeric_limits<double>::max)();
    for (const auto& w : windows) {
        if (w.width <= 0 || w.height <= 0) continue;
        const double wl = static_cast<double>(w.left);
        const double wt = static_cast<double>(w.top);
        const double wr = wl + static_cast<double>(w.width - 1);
        const double wb = wt + static_cast<double>(w.height - 1);
        const double cx = std::clamp(static_cast<double>(gx), wl, wr);
        const double cy = std::clamp(static_cast<double>(gy), wt, wb);
        const double dx = static_cast<double>(gx) - cx;
        const double dy = static_cast<double>(gy) - cy;
        const double d2 = dx * dx + dy * dy;
        if (d2 < best_dist2) {
            best_dist2 = d2;
            best = &w;
        }
    }

    if (best && best->stream_id != source_stream_id) {
        out.stream_id = best->stream_id;
        out.local_x = std::clamp(gx - static_cast<float>(best->left), 0.0f, static_cast<float>(best->width - 1));
        out.local_y = std::clamp(gy - static_cast<float>(best->top), 0.0f, static_cast<float>(best->height - 1));
        out.win_w = best->width;
        out.win_h = best->height;
        out.rerouted = true;
    }
    return out;
}

// Minimum interval between sustained dirty frame captures matching the monitor's refresh cadence.
// Prevents >60 Hz bursts on 60 Hz displays from flooding software encode/decode & WARP rendering.
inline int64_t ComputeCaptureMinIntervalUs(uint32_t refresh_hz) {
    uint32_t clamped_hz = std::clamp<uint32_t>(refresh_hz, 60, 240);
    return std::max<int64_t>(3'500, (1'000'000 / static_cast<int64_t>(clamped_hz)) - 800);
}

// Returns post-AcquireNextFrame throttle interval in microseconds ONLY when the physical/virtual
// output refresh exceeds max_capture_fps (e.g. 144/240Hz capped to 120fps). On 60Hz displays where
// output_refresh_hz <= max_capture_fps, returns 0 so DWM VSync natively paces without mid-drag stalls.
inline int64_t ComputeDxgiBurstThrottleIntervalUs(uint32_t output_refresh_hz, uint32_t max_capture_fps) {
    uint32_t eff_out_hz = (output_refresh_hz > 0) ? output_refresh_hz : 60u;
    if (eff_out_hz <= max_capture_fps) {
        return 0;
    }
    return ComputeCaptureMinIntervalUs(max_capture_fps);
}

// Returns microseconds since the most recent pixel change OR remote input event,
// clamping negative clock skew cleanly to 0 so input immediately boosts active capture.
inline int64_t ComputeEffectiveActivityAgeUs(int64_t now_us, int64_t last_dirty_us, int64_t last_input_us) {
    int64_t dirty_age = (now_us >= last_dirty_us) ? (now_us - last_dirty_us) : 0;
    if (last_input_us <= 0) {
        return dirty_age;
    }
    int64_t input_age = (now_us >= last_input_us) ? (now_us - last_input_us) : 0;
    return std::min(dirty_age, input_age);
}

// Distinguishes a real multi-frame animation/video/drag burst (>=2 dirty frames within 300ms ->
// full 1.5s 60 Hz settle tail) from a single isolated background clock/badge blink (250ms crisp tail).
inline int64_t ComputeBurstAwareDirtyAgeUs(int64_t now_us, int64_t last_dirty_us, int64_t last_burst_dirty_us) {
    int64_t single_age = (now_us >= last_dirty_us) ? (now_us - last_dirty_us) : 0;
    if (single_age < 250'000) {
        return single_age;
    }
    if (last_burst_dirty_us > 0 && now_us >= last_burst_dirty_us) {
        int64_t burst_age = now_us - last_burst_dirty_us;
        if (burst_age < 4'000'000) {
            return burst_age;
        }
    }
    return 1'600'000 + single_age;
}

// Combines burst-aware pixel activity with recent remote input so isolated 1 Hz taskbar/caret ticks
// drop cleanly to idle after 250ms instead of locking unused displays at 60 FPS indefinitely.
inline int64_t ComputeBurstAwareActivityAgeUs(int64_t now_us,
                                              int64_t last_dirty_us,
                                              int64_t last_burst_dirty_us,
                                              int64_t last_input_us) {
    int64_t burst_dirty_age = ComputeBurstAwareDirtyAgeUs(now_us, last_dirty_us, last_burst_dirty_us);
    if (last_input_us <= 0) {
        return burst_dirty_age;
    }
    int64_t input_age = (now_us >= last_input_us) ? (now_us - last_input_us) : 0;
    return std::min(burst_dirty_age, input_age);
}

// Mid-pump flush ceiling for SDL mouse motion events: immediate in relative/gaming mode,
// 250 Hz (4ms) for desktop pointer/drag bursts to prevent 800 Hz SendInput + LastMouseUpdateTime storms.
inline int64_t ComputeMouseMotionFlushIntervalUs(bool is_relative) {
    return is_relative ? 0 : 4'000;
}

// Adaptive idle heartbeat interval:
// When pixels are static, do NOT spam duplicate encodes (which steal single-NVENC VBlanks
// on multi-monitor hosts and disguise mid-drag stalls as 60 FPS on the Client Stats HUD).
// Hold off duplicate heartbeats for 250ms immediately after dirty motion, then relax
// genuinely static displays (>=500ms idle) to 1 FPS (1000ms) FLAG_IDLE_HEARTBEAT keepalives
// so static secondary monitors never collide with active video streams on single-NVENC GPUs.
inline int64_t ComputeIdleFloorIntervalUs(int64_t us_since_last_dirty) {
    if (us_since_last_dirty < 500'000) return 250'000;
    return 1'000'000;
}

inline int64_t ComputeRefreshAwareIdleFloorIntervalUs(int64_t /*us_since_last_activity*/,
                                                      int64_t us_since_last_dirty,
                                                      uint32_t /*display_refresh_hz*/) {
    return ComputeIdleFloorIntervalUs(us_since_last_dirty);
}

inline uint32_t ComputeDxgiAcquireTimeoutMs(int64_t us_since_last_activity,
                                            int64_t us_since_last_dirty) {
    // Note: IDXGIOutputDuplication::AcquireNextFrame is kernel-event-driven and wakes in <0.05ms
    // immediately on ANY DWM VBlank regardless of timeout_ms; timeout_ms only governs wakeup rate when static.
    if (us_since_last_dirty < 1'500'000 || us_since_last_activity < 1'500'000) {
        return 2u;
    }
    if (us_since_last_dirty < 4'000'000) {
        return 8u;
    }
    return 16u;
}

// Result of DPB-safe TX video queue eviction when the host network sender temporarily backs up.
struct TxQueuePruneResult {
    size_t dropped_count = 0;
    bool requires_idr = false;
    uint32_t idr_stream_id = 0;
};

// Evicts queued encoded frames without silently corrupting the H.264/HEVC DPB reference chain:
// 1. If the incoming frame is a keyframe (or a newer keyframe for that stream is already queued),
//    only older queued frames strictly preceding that keyframe on the same stream are pruned (zero DPB break).
// 2. Otherwise, purges all queued frames on the backed-up stream and signals requires_idr=true so the encoder
//    immediately issues a clean recovery IDR instead of transmitting orphaned P-frames.
template <typename DequeT>
inline TxQueuePruneResult PruneVideoTxQueueDpbSafe(DequeT& queue,
                                                   uint32_t incoming_stream_id,
                                                   bool incoming_is_keyframe,
                                                   size_t max_queue_depth = 24) {
    TxQueuePruneResult res{};
    if (queue.size() < max_queue_depth) {
        return res;
    }

    auto erase_stream_range_before = [&](uint32_t sid, size_t end_idx) {
        size_t idx = 0;
        for (auto it = queue.begin(); it != queue.end() && idx < end_idx;) {
            if (it->stream_id == sid) {
                it = queue.erase(it);
                ++res.dropped_count;
                --end_idx;
            } else {
                ++it;
                ++idx;
            }
        }
    };

    if (incoming_is_keyframe) {
        erase_stream_range_before(incoming_stream_id, queue.size());
        if (queue.size() < max_queue_depth) {
            return res;
        }
    }

    // Look for any stream that already has a pending keyframe behind stale earlier frames
    for (size_t i = 0; i < queue.size(); ++i) {
        if (queue[i].is_keyframe && i > 0) {
            uint32_t sid = queue[i].stream_id;
            size_t before = res.dropped_count;
            erase_stream_range_before(sid, i);
            if (res.dropped_count > before && queue.size() < max_queue_depth) {
                return res;
            }
            break;
        }
    }

    // Last resort under sustained congestion: pick the stream with most queued frames (preferring front)
    // and purge its queued frames while requiring a fresh IDR so H.264/HEVC references never corrupt.
    uint32_t counts[4] = {};
    for (const auto& item : queue) {
        if (item.stream_id < 4) ++counts[item.stream_id];
    }
    uint32_t victim_sid = queue.front().stream_id;
    uint32_t best_cnt = 0;
    for (uint32_t s = 0; s < 4; ++s) {
        if (counts[s] > best_cnt) {
            best_cnt = counts[s];
            victim_sid = s;
        }
    }
    erase_stream_range_before(victim_sid, queue.size());
    res.requires_idr = true;
    res.idr_stream_id = victim_sid;
    if (queue.size() >= max_queue_depth) {
        queue.pop_front();
        ++res.dropped_count;
    }
    return res;
}

// Mirrors RDP "Apply Windows key combinations" setting:
//   0 = Only when using the full screen
//   1 = On the remote computer
//   2 = On this computer
enum class WinKeyRedirectMode : int {
    FullscreenOnly = 0,
    AlwaysRemote   = 1,
    AlwaysLocal    = 2
};

inline bool IsSystemKeyComboVk(uint32_t vk, bool alt_down, bool ctrl_down) {
    if (vk == VK_LWIN || vk == VK_RWIN || vk == VK_SNAPSHOT) return true;
    if (alt_down && (vk == VK_TAB || vk == VK_ESCAPE || vk == VK_F4 || vk == VK_SPACE)) return true;
    if (ctrl_down && vk == VK_ESCAPE) return true;
    return false;
}

inline bool ShouldForwardSystemKeyCombo(
    int win_key_mode,
    bool has_foreground_stream,
    bool stream_is_fullscreen,
    bool input_locked) {
    if (!has_foreground_stream || input_locked) return false;
    if (win_key_mode == static_cast<int>(WinKeyRedirectMode::AlwaysLocal)) return false;
    if (win_key_mode == static_cast<int>(WinKeyRedirectMode::AlwaysRemote)) return true;
    return stream_is_fullscreen;
}

// When Windows key redirection is active (FullscreenOnly in fullscreen, or AlwaysRemote),
// route ALL keys (including Print Screen, special/media keys, system combos, and function
// keys F1-F24) directly to the remote Host instead of letting the local OS or client
// hotkeys consume them.
inline bool ShouldCaptureAllKeysForRemote(
    int win_key_mode,
    bool has_foreground_stream,
    bool stream_is_fullscreen,
    bool input_locked) {
    return ShouldForwardSystemKeyCombo(win_key_mode, has_foreground_stream, stream_is_fullscreen, input_locked);
}

// Decides whether WH_KEYBOARD_LL should intercept and forward a physical key directly
// to the remote Host. Preserves:
// - F8 as an escape hatch when Relative Mouse Mode is active (so user can always unlock cursor)
// - Hardware volume keys (VK_VOLUME_MUTE/DOWN/UP) on the local PC so local headset/keyboard
//   volume controls always adjust the user's speakers/headset immediately (matching Windows RDP).
inline bool ShouldLowLevelHookInterceptKey(
    uint32_t vk,
    bool capture_all_remote,
    bool alt_down,
    bool ctrl_down,
    bool relative_mouse_mode) {
    (void)alt_down;
    (void)ctrl_down;
    if (vk == 0 || vk >= 256 || vk == VK_PACKET) return false;
    if (!capture_all_remote) return false;
    if (relative_mouse_mode && vk == VK_F8) return false;
    if (vk == VK_VOLUME_MUTE || vk == VK_VOLUME_DOWN || vk == VK_VOLUME_UP) return false;
    return true;
}

// Converts Windows Core Audio IAudioEndpointVolume state (mute, 0..1 slider scalar, and dB level)
// into a linear PCM amplitude multiplier in [0.0, 1.0] for pre-volume WASAPI Loopback capture.
inline float ComputeEndpointVolumeGain(
    bool muted,
    float scalar,
    bool has_db_range,
    float level_db,
    float min_db,
    float max_db) {
    if (muted || scalar <= 0.0001f) return 0.0f;
    if (scalar >= 0.9999f) return 1.0f;
    if (has_db_range && (max_db - min_db) >= 6.0f) {
        float atten_db = std::min(0.0f, level_db - max_db);
        float gain = std::pow(10.0f, atten_db / 20.0f);
        return std::clamp(gain, 0.0f, 1.0f);
    }
    float clamped = std::clamp(scalar, 0.0f, 1.0f);
    return clamped * clamped;
}

// Encodes KBDLLHOOKSTRUCT scanCode + LLKHF_EXTENDED into Omni's wire scan_code format
// (0xE000 prefix for extended keys, 0x0100 prefix for explicitly non-extended keys).
inline uint32_t EncodeLowLevelWireScanCode(uint32_t vk, uint32_t raw_scan_code, bool llkhf_extended) {
    uint32_t low = raw_scan_code & 0xFFu;
    bool is_ext = llkhf_extended;
    // Standard Print Screen uses extended 0xE037; Alt+PrintScreen uses non-extended SysRq 0x54.
    if (vk == VK_SNAPSHOT && (low == 0x37u || low == 0u)) {
        is_ext = true;
    }
    return low | (is_ext ? 0xE000u : 0x0100u);
}

// Selects the UDP destination port the Host should reply to:
// - Symmetric UDP clients (v4.0.53+ sending & receiving on the same UDP socket) ALWAYS get
//   replies back on their observed UDP source port (sender_port), preserving the exact 5-tuple
//   across stateful firewalls, inter-VLAN ACLs, VPN gateways, and port-translating NATs.
// - Legacy asymmetric clients (v4.0.52 and earlier) sent from an unbound ephemeral socket while
//   listening on declared_video_port (e.g. 48010), so keep replying to declared_video_port.
inline uint16_t ResolveHostReplyUdpPort(
    uint16_t sender_port,
    uint16_t declared_video_port,
    uint16_t default_video_port,
    bool client_advertised_symmetric) {
    if (sender_port != 0 && (client_advertised_symmetric || sender_port == declared_video_port)) {
        return sender_port;
    }
    return (declared_video_port != 0) ? declared_video_port : default_video_port;
}

// Resolves the exact D3D11 target texture format for DXGI Desktop Duplication.
// IDXGIOutput5::DuplicateOutput1({B8G8R8A8_UNORM}) and IDXGIOutput1::DuplicateOutput ALWAYS
// deliver B8G8R8A8_UNORM in AcquireNextFrame even when dupl_desc.ModeDesc.Format reports
// R16G16B16A16_FLOAT on an HDR-capable virtual display (e.g. MttVDD 26.12.3). Allocating
// target_texture_ as FP16 when AcquireNextFrame delivers BGRA8 causes D3D11 CopyResource to
// silently no-op (all-black stream).
inline DXGI_FORMAT ResolveDxgiCaptureFormat(bool requested_fp16_dupl1, DXGI_FORMAT dupl_mode_format) {
    if (requested_fp16_dupl1 && dupl_mode_format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    }
    return DXGI_FORMAT_B8G8R8A8_UNORM;
}

inline bool IsStandardExtendedKeyVk(uint32_t vk) {
    return vk == VK_LEFT || vk == VK_RIGHT ||
           vk == VK_UP || vk == VK_DOWN ||
           vk == VK_HOME || vk == VK_END ||
           vk == VK_PRIOR || vk == VK_NEXT ||
           vk == VK_INSERT || vk == VK_DELETE ||
           vk == VK_DIVIDE || vk == VK_RCONTROL ||
           vk == VK_RMENU || vk == VK_LWIN ||
           vk == VK_RWIN || vk == VK_APPS ||
           vk == VK_SNAPSHOT;
}

// Determines whether SendInput should set KEYEVENTF_EXTENDEDKEY.
// Uses explicit 0xE000 prefix from client wire scan_code when present so Numpad keys
// (even NumLock-OFF navigation keys) are cleanly distinguished from dedicated arrow/nav cluster keys.
inline bool ShouldSetExtendedKeyFlag(uint32_t vk, uint32_t wire_scan_code) {
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return false;
    if (vk == VK_DECIMAL || vk == VK_MULTIPLY || vk == VK_SUBTRACT || vk == VK_ADD || vk == VK_CLEAR) {
        return false;
    }
    if ((wire_scan_code & 0xFF00u) == 0xE000u) {
        return true;
    }
    if ((wire_scan_code & 0xFF00u) == 0x0100u) {
        return false; // Explicitly non-extended numpad scan code tagged by client
    }
    return IsStandardExtendedKeyVk(vk);
}

enum class CaptureBackendPreference : int {
    Auto = 0, // Prefer WGC on MttVDD/Parsec virtual displays (avoids multi-monitor DXGI_DD droughts), DXGI on physical displays
    Wgc  = 1, // Force Windows.Graphics.Capture (with DXGI/GDI fallback)
    Dxgi = 2  // Force DXGI Desktop Duplication (with WGC/GDI fallback)
};

enum class EncoderBackendPreference : int {
    Auto     = 0, // NVENC -> MF-HW -> MF-SW
    Hardware = 1, // Same as Auto (explicit hardware preference)
    Software = 2  // Force MF-SW CPU H.264 encoder (for isolating GPU MFT/DWM contention)
};

struct HostStreamTuning {
    CaptureBackendPreference capture = CaptureBackendPreference::Auto;
    EncoderBackendPreference encoder = EncoderBackendPreference::Auto;
};

inline std::string TrimLowerAscii(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    std::string out;
    out.reserve(end - start);
    for (size_t i = start; i < end; ++i) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(s[i]))));
    }
    return out;
}

inline CaptureBackendPreference ParseCaptureBackendPreference(const std::string& val) {
    std::string v = TrimLowerAscii(val);
    if (v == "wgc" || v == "wgc_d3d11") return CaptureBackendPreference::Wgc;
    if (v == "dxgi" || v == "dxgi_dd" || v == "dd") return CaptureBackendPreference::Dxgi;
    return CaptureBackendPreference::Auto;
}

inline EncoderBackendPreference ParseEncoderBackendPreference(const std::string& val) {
    std::string v = TrimLowerAscii(val);
    if (v == "sw" || v == "software" || v == "cpu" || v == "mf_sw") return EncoderBackendPreference::Software;
    if (v == "hw" || v == "hardware" || v == "gpu" || v == "nvenc" || v == "mf_hw") return EncoderBackendPreference::Hardware;
    return EncoderBackendPreference::Auto;
}

inline const char* CaptureBackendPreferenceName(CaptureBackendPreference p) {
    switch (p) {
        case CaptureBackendPreference::Wgc:  return "wgc";
        case CaptureBackendPreference::Dxgi: return "dxgi";
        default:                             return "auto";
    }
}

inline const char* EncoderBackendPreferenceName(EncoderBackendPreference p) {
    switch (p) {
        case EncoderBackendPreference::Hardware: return "hw";
        case EncoderBackendPreference::Software: return "sw";
        default:                                 return "auto";
    }
}

inline bool ShouldPreferWgcCapture(CaptureBackendPreference pref,
                                   bool is_virtual_display,
                                   bool is_remote_session) {
    if (is_remote_session) return false;
    if (pref == CaptureBackendPreference::Wgc) return true;
    if (pref == CaptureBackendPreference::Dxgi) return false;
    return is_virtual_display;
}

inline HostStreamTuning ParseHostStreamTuningIni(const std::string& text) {
    HostStreamTuning tuning{};
    std::istringstream iss(text);
    std::string line;
    while (std::getline(iss, line)) {
        size_t comment = line.find_first_of("#;");
        if (comment != std::string::npos) line.resize(comment);
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = TrimLowerAscii(line.substr(0, eq));
        std::string val = TrimLowerAscii(line.substr(eq + 1));
        if (key == "capture" || key == "capture_backend") {
            tuning.capture = ParseCaptureBackendPreference(val);
        } else if (key == "encoder" || key == "encoder_backend") {
            tuning.encoder = ParseEncoderBackendPreference(val);
        }
    }
    return tuning;
}

inline HostStreamTuning LoadHostStreamTuning(
    const std::string& ini_path = "C:\\ProgramData\\Omni_RD\\stream_tuning.ini") {
    HostStreamTuning tuning{};
    std::ifstream f(ini_path, std::ios::binary);
    if (f.is_open()) {
        std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        tuning = ParseHostStreamTuningIni(content);
    }
    char env_buf[64] = {};
    size_t env_len = 0;
    if (getenv_s(&env_len, env_buf, sizeof(env_buf), "OMNI_CAPTURE_BACKEND") == 0 && env_len > 1) {
        tuning.capture = ParseCaptureBackendPreference(env_buf);
    }
    env_len = 0;
    if (getenv_s(&env_len, env_buf, sizeof(env_buf), "OMNI_ENCODER_BACKEND") == 0 && env_len > 1) {
        tuning.encoder = ParseEncoderBackendPreference(env_buf);
    }
    return tuning;
}

// Plans upright desktop capture dimensions and GPU un-rotation for DXGI Desktop Duplication.
// On Windows 10/11, AcquireNextFrame for ROTATE90/ROTATE270 outputs delivers a landscape scanout
// surface (e.g. 1920x1080) with rotated pixels while DesktopCoordinates is portrait (1080x1920).
// If a driver already returns an upright surface matching DesktopCoordinates, skips GPU rotation.
struct DxgiRotationPlan {
    uint32_t upright_w = 0;
    uint32_t upright_h = 0;
    uint32_t rotation = 1; // DXGI_MODE_ROTATION (1=IDENTITY, 2=ROTATE90, 3=ROTATE180, 4=ROTATE270)
    bool needs_gpu_unrotate = false;
};

inline DxgiRotationPlan ComputeDxgiRotationPlan(
    uint32_t surface_w,
    uint32_t surface_h,
    uint32_t desktop_w,
    uint32_t desktop_h,
    uint32_t dxgi_rotation) {
    DxgiRotationPlan p{};
    p.rotation = dxgi_rotation;
    const bool has_desktop = (desktop_w >= 480 && desktop_h >= 480);
    const bool is_90_or_270 = (dxgi_rotation == 2u /* ROTATE90 */ || dxgi_rotation == 4u /* ROTATE270 */);
    const bool is_180 = (dxgi_rotation == 3u /* ROTATE180 */);

    if (is_90_or_270) {
        if (has_desktop && surface_w == desktop_h && surface_h == desktop_w) {
            p.upright_w = desktop_w;
            p.upright_h = desktop_h;
            p.needs_gpu_unrotate = true;
            return p;
        }
        if (has_desktop && surface_w == desktop_w && surface_h == desktop_h) {
            p.upright_w = surface_w;
            p.upright_h = surface_h;
            p.needs_gpu_unrotate = false;
            return p;
        }
        p.upright_w = surface_h;
        p.upright_h = surface_w;
        p.needs_gpu_unrotate = true;
        return p;
    }
    if (is_180) {
        p.upright_w = surface_w;
        p.upright_h = surface_h;
        p.needs_gpu_unrotate = true;
        return p;
    }
    p.upright_w = surface_w;
    p.upright_h = surface_h;
    p.needs_gpu_unrotate = false;
    return p;
}

} // namespace omni::common
