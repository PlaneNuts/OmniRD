#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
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
// - Holds rock-solid 60+ FPS (16ms floor) for 10.0s after any pixel change or remote input
//   (covers window dragging, hover transitions, gaming HUDs, and video frame pacing gaps without micro-freezes)
// - Maintains ~55 FPS (18ms floor, strictly well below 25ms Jank25ms threshold even with 2-4ms OS jitter)
//   on quiet/idle monitors so secondary displays never report jank spikes and HW VEnc clocks stay warm.
inline int64_t ComputeIdleFloorIntervalUs(int64_t us_since_last_activity) {
    if (us_since_last_activity < 10'000'000) return 16'000;
    return 18'000;
}

// Refresh-aware keepalive floor: on 60 Hz panels (~16,667 us VBlank), firing an idle keepalive at
// 16,000 us right after a real Dirty frame creates a "71-74 FPS" duplicate-frame phase beat.
// Holding back ONLY within 19,000 us of the last Dirty flip suppresses duplicate pre-VBlank
// keepalives during 60 FPS animations, while keeping true idle / <60 FPS regions on the 16,000 us (60 FPS)
// cadence (preventing the 20,000 us / 50 Hz drop and 25ms jank).
inline int64_t ComputeRefreshAwareIdleFloorIntervalUs(int64_t us_since_last_activity,
                                                      int64_t us_since_last_dirty,
                                                      uint32_t display_refresh_hz) {
    // Keep full 60 Hz headroom while a monitor is animating/settling (<1.5s since last pixel change)
    // or right after user input (<1.0s), suppressing 60 Hz pre-VBlank duplicate idle ticks (<19ms).
    if (us_since_last_dirty < 1'500'000 || us_since_last_activity < 1'000'000) {
        int64_t floor_us = ComputeIdleFloorIntervalUs(us_since_last_activity);
        if (display_refresh_hz > 0 && display_refresh_hz <= 65 && us_since_last_dirty < 19'000) {
            floor_us = std::max<int64_t>(floor_us, 19'000);
        }
        return floor_us;
    }
    // After 1.5s with zero dirty pixels and no input, relax to 15 FPS then 5 FPS keepalive
    // so untouched displays stop saturating NVENC, D3D11VA, and LAN bandwidth.
    if (us_since_last_dirty < 4'000'000) {
        return 66'667;
    }
    return 200'000;
}

inline uint32_t ComputeDxgiAcquireTimeoutMs(int64_t us_since_last_activity,
                                            int64_t us_since_last_dirty) {
    if (us_since_last_dirty < 1'500'000 || us_since_last_activity < 1'500'000) {
        return 1u;
    }
    if (us_since_last_dirty < 4'000'000) {
        return 4u;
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
    if (vk == VK_LWIN || vk == VK_RWIN) return true;
    if (alt_down && (vk == VK_TAB || vk == VK_ESCAPE)) return true;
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

} // namespace omni::common
