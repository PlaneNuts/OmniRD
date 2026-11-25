#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <unordered_map>

namespace omni::common {

struct DisplayWorkRect {
    long left = 0;
    long top = 0;
    long right = 0;
    long bottom = 0;
};

struct MigratedWindowRect {
    long x = 0;
    long y = 0;
    long w = 640;
    long h = 480;
};

inline size_t SelectTargetMonitorOrdinal(size_t src_ordinal, size_t dst_monitor_count) {
    if (dst_monitor_count <= 1) return 0;
    return std::min<size_t>(src_ordinal, dst_monitor_count - 1);
}

inline MigratedWindowRect ComputeMigratedWindowPlacement(
    const DisplayWorkRect& src_work,
    const DisplayWorkRect& dst_work,
    const DisplayWorkRect& win_rect,
    const DisplayWorkRect& normal_rect,
    bool is_maximized,
    bool has_normal_rect,
    bool is_minimized = false) {
    long src_w = std::max<long>(320, src_work.right - src_work.left);
    long src_h = std::max<long>(240, src_work.bottom - src_work.top);
    long dst_w = std::max<long>(320, dst_work.right - dst_work.left);
    long dst_h = std::max<long>(240, dst_work.bottom - dst_work.top);

    bool use_normal = ((is_maximized || is_minimized) && has_normal_rect &&
                       (normal_rect.right - normal_rect.left) >= 200 &&
                       (normal_rect.bottom - normal_rect.top) >= 150);
    const DisplayWorkRect& basis = use_normal ? normal_rect : win_rect;

    long basis_w = basis.right - basis.left;
    long basis_h = basis.bottom - basis.top;
    long w = (basis_w >= 200) ? std::clamp<long>(basis_w, 200, dst_w)
                              : std::max<long>(400, (dst_w * 3) / 4);
    long h = (basis_h >= 150) ? std::clamp<long>(basis_h, 150, dst_h)
                              : std::max<long>(300, (dst_h * 3) / 4);

    long raw_off_x = basis.left - src_work.left;
    long raw_off_y = basis.top - src_work.top;

    // Preserve exact 1:1 coordinates when resolutions match, otherwise scale proportionally.
    long off_x = (src_w == dst_w)
        ? raw_off_x
        : static_cast<long>((static_cast<int64_t>(raw_off_x) * dst_w) / src_w);
    long off_y = (src_h == dst_h)
        ? raw_off_y
        : static_cast<long>((static_cast<int64_t>(raw_off_y) * dst_h) / src_h);

    // If normal_rect in workspace coordinates fell completely outside src_work, center safely on dst_work.
    if (use_normal && (raw_off_x < -64 || raw_off_x >= src_w || raw_off_y < -64 || raw_off_y >= src_h)) {
        off_x = (dst_w - w) / 2;
        off_y = (dst_h - h) / 2;
    }

    long max_x = std::max<long>(dst_work.left, dst_work.right - w);
    long max_y = std::max<long>(dst_work.top, dst_work.bottom - h);
    long nx = std::clamp<long>(dst_work.left + off_x, dst_work.left, max_x);
    long ny = std::clamp<long>(dst_work.top + off_y, dst_work.top, max_y);

    return MigratedWindowRect{ nx, ny, w, h };
}

// Returns true when a visible window has meaningful presence (center point inside OR >= 64px visible overlap)
// inside at least one streamed monitor rectangle. Used to catch windows restored by taskbar clicks onto
// un-detached physical monitors or stale off-screen coordinates.
inline bool IsWindowVisibleOnAnyStreamedMonitor(
    const DisplayWorkRect& win_rect,
    const DisplayWorkRect* streamed_rects,
    size_t streamed_count) {
    if (!streamed_rects || streamed_count == 0) return true;
    long cx = (win_rect.left + win_rect.right) / 2;
    long cy = (win_rect.top + win_rect.bottom) / 2;
    for (size_t i = 0; i < streamed_count; ++i) {
        const auto& sr = streamed_rects[i];
        if (cx >= sr.left && cx < sr.right && cy >= sr.top && cy < sr.bottom) {
            return true;
        }
        long ix_l = std::max(win_rect.left, sr.left);
        long ix_t = std::max(win_rect.top, sr.top);
        long ix_r = std::min(win_rect.right, sr.right);
        long ix_b = std::min(win_rect.bottom, sr.bottom);
        if ((ix_r - ix_l) >= 64 && (ix_b - ix_t) >= 48) {
            return true;
        }
    }
    return false;
}

// Clamps an off-screen or unstreamed-monitor window cleanly into the destination streamed work area.
inline MigratedWindowRect SnapOffstreamWindowToWorkRect(
    const DisplayWorkRect& win_rect,
    const DisplayWorkRect& dst_work) {
    long dst_w = std::max<long>(320, dst_work.right - dst_work.left);
    long dst_h = std::max<long>(240, dst_work.bottom - dst_work.top);
    long raw_w = win_rect.right - win_rect.left;
    long raw_h = win_rect.bottom - win_rect.top;
    long w = (raw_w >= 200) ? std::clamp<long>(raw_w, 200, dst_w)
                            : std::max<long>(480, (dst_w * 3) / 4);
    long h = (raw_h >= 150) ? std::clamp<long>(raw_h, 150, dst_h)
                            : std::max<long>(320, (dst_h * 3) / 4);
    long nx = dst_work.left + std::max<long>(0, (dst_w - w) / 2);
    long ny = dst_work.top + std::max<long>(0, (dst_h - h) / 2);
    return MigratedWindowRect{ nx, ny, w, h };
}

// Selects the best streamed monitor for an off-stream window instead of blindly forcing Monitor 1:
// 1. If the window is the active foreground window and the user's cursor is currently inside a
//    streamed monitor (e.g. clicking a minimized taskbar button on Monitor 2), keep it on that monitor.
// 2. Otherwise, pick the streamed monitor closest to the window's center point so apps remembering
//    Monitor 2's former physical coordinates land on Virtual Monitor 2 instead of Monitor 1.
inline size_t SelectBestStreamedMonitorIndexForOffstreamWindow(
    const DisplayWorkRect& win_rect,
    const DisplayWorkRect* streamed_rects,
    size_t streamed_count,
    bool has_cursor_on_stream,
    size_t cursor_stream_idx,
    bool window_is_foreground) {
    if (!streamed_rects || streamed_count <= 1) return 0;
    if (window_is_foreground && has_cursor_on_stream && cursor_stream_idx < streamed_count) {
        return cursor_stream_idx;
    }

    int64_t wx = (static_cast<int64_t>(win_rect.left) + static_cast<int64_t>(win_rect.right)) / 2;
    int64_t wy = (static_cast<int64_t>(win_rect.top) + static_cast<int64_t>(win_rect.bottom)) / 2;

    size_t best_idx = 0;
    int64_t best_dist2 = (1LL << 62);
    for (size_t i = 0; i < streamed_count; ++i) {
        const auto& sr = streamed_rects[i];
        int64_t cx = std::clamp<int64_t>(wx, sr.left, std::max<long>(sr.left, sr.right - 1));
        int64_t cy = std::clamp<int64_t>(wy, sr.top, std::max<long>(sr.top, sr.bottom - 1));
        int64_t dx = wx - cx;
        int64_t dy = wy - cy;
        int64_t d2 = dx * dx + dy * dy;
        if (d2 < best_dist2) {
            best_dist2 = d2;
            best_idx = i;
        }
    }
    return best_idx;
}

// Converts screen coordinates into Win32 WINDOWPLACEMENT workspace coordinates
// (which are relative to the primary monitor's work-area origin).
inline DisplayWorkRect ConvertScreenRectToWorkspaceRect(
    const DisplayWorkRect& screen_rect,
    const DisplayWorkRect& primary_work_rect) {
    return DisplayWorkRect{
        screen_rect.left - primary_work_rect.left,
        screen_rect.top - primary_work_rect.top,
        screen_rect.right - primary_work_rect.left,
        screen_rect.bottom - primary_work_rect.top
    };
}

// Converts Win32 WINDOWPLACEMENT workspace coordinates back into screen coordinates.
inline DisplayWorkRect ConvertWorkspaceRectToScreenRect(
    const DisplayWorkRect& workspace_rect,
    const DisplayWorkRect& primary_work_rect) {
    return DisplayWorkRect{
        workspace_rect.left + primary_work_rect.left,
        workspace_rect.top + primary_work_rect.top,
        workspace_rect.right + primary_work_rect.left,
        workspace_rect.bottom + primary_work_rect.top
    };
}

// Returns true when a reconcile pass (only_drifted=true) should skip moving a window.
// Only skips if the window is ALREADY on its exact intended target monitor (never skips
// a Monitor 2 window that drifted onto Monitor 1).
inline bool ShouldSkipDriftedMigration(bool only_drifted, bool already_on_target_monitor) {
    return only_drifted && already_on_target_monitor;
}

// Converts effective Windows monitor DPI (96=100%, 120=125%, 144=150%, etc.) to 25% step units
inline int32_t DpiToQuarterStepIndex(uint32_t dpi) {
    if (dpi < 96) dpi = 96;
    double pct = (static_cast<double>(dpi) * 100.0) / 96.0;
    return static_cast<int32_t>((pct + 12.5) / 25.0); // 100%->4, 125%->5, 150%->6, 200%->8
}

// Computes the Windows DisplayConfig relative DPI step (type -4) to match target_dpi on a virtual display
inline int32_t ComputeTargetDpiScaleRel(
    uint32_t target_dpi,
    uint32_t cur_dpi,
    int32_t cur_scale_rel,
    int32_t min_rel,
    int32_t max_rel) {
    int32_t delta = DpiToQuarterStepIndex(target_dpi) - DpiToQuarterStepIndex(cur_dpi);
    int32_t next_rel = cur_scale_rel + delta;
    if (min_rel <= max_rel) {
        next_rel = std::clamp(next_rel, min_rel, max_rel);
    }
    return next_rel;
}

enum TaskbarEdge : uint32_t {
    kTaskbarEdgeLeft   = 0,
    kTaskbarEdgeTop    = 1,
    kTaskbarEdgeRight  = 2,
    kTaskbarEdgeBottom = 3,
};

inline void DetectTaskbarEdgeAndThickness(
    const DisplayWorkRect& mon_rect,
    const DisplayWorkRect& work_rect,
    const DisplayWorkRect* raw_tray_rect,
    uint32_t& out_edge,
    long& out_thickness) {
    long mon_w = std::max<long>(1, mon_rect.right - mon_rect.left);
    long mon_h = std::max<long>(1, mon_rect.bottom - mon_rect.top);

    if (raw_tray_rect &&
        (raw_tray_rect->right > raw_tray_rect->left) &&
        (raw_tray_rect->bottom > raw_tray_rect->top)) {
        long tw = raw_tray_rect->right - raw_tray_rect->left;
        long th = raw_tray_rect->bottom - raw_tray_rect->top;
        // Bottom/top taskbars span most of monitor width while left/right span most of height.
        if (tw >= th) {
            long dist_top = std::abs(raw_tray_rect->top - mon_rect.top);
            long dist_bot = std::abs(mon_rect.bottom - raw_tray_rect->bottom);
            out_edge = (dist_top < dist_bot) ? kTaskbarEdgeTop : kTaskbarEdgeBottom;
            out_thickness = std::clamp<long>(th, 24, mon_h / 2);
            return;
        }
        long dist_left  = std::abs(raw_tray_rect->left - mon_rect.left);
        long dist_right = std::abs(mon_rect.right - raw_tray_rect->right);
        out_edge = (dist_left < dist_right) ? kTaskbarEdgeLeft : kTaskbarEdgeRight;
        out_thickness = std::clamp<long>(tw, 24, mon_w / 2);
        return;
    }

    long d_left   = std::max<long>(0, work_rect.left - mon_rect.left);
    long d_top    = std::max<long>(0, work_rect.top - mon_rect.top);
    long d_right  = std::max<long>(0, mon_rect.right - work_rect.right);
    long d_bottom = std::max<long>(0, mon_rect.bottom - work_rect.bottom);

    out_edge = kTaskbarEdgeBottom;
    out_thickness = d_bottom;
    if (d_top > out_thickness) { out_edge = kTaskbarEdgeTop; out_thickness = d_top; }
    if (d_left > out_thickness) { out_edge = kTaskbarEdgeLeft; out_thickness = d_left; }
    if (d_right > out_thickness) { out_edge = kTaskbarEdgeRight; out_thickness = d_right; }
}

inline DisplayWorkRect ComputeTargetTaskbarRect(
    const DisplayWorkRect& dst_mon_rect,
    uint32_t edge,
    long src_thickness,
    long src_mon_w,
    long src_mon_h) {
    long dst_w = std::max<long>(320, dst_mon_rect.right - dst_mon_rect.left);
    long dst_h = std::max<long>(240, dst_mon_rect.bottom - dst_mon_rect.top);
    if (src_thickness <= 0) {
        return DisplayWorkRect{ 0, 0, 0, 0 };
    }
    bool vertical_bar = (edge == kTaskbarEdgeLeft || edge == kTaskbarEdgeRight);
    long src_axis = vertical_bar ? std::max<long>(320, src_mon_w) : std::max<long>(240, src_mon_h);
    long dst_axis = vertical_bar ? dst_w : dst_h;
    long thick = (src_axis == dst_axis)
        ? src_thickness
        : static_cast<long>((static_cast<int64_t>(src_thickness) * dst_axis) / src_axis);
    thick = std::clamp<long>(thick, 24, dst_axis / 2);

    switch (edge) {
        case kTaskbarEdgeLeft:
            return DisplayWorkRect{ dst_mon_rect.left, dst_mon_rect.top, dst_mon_rect.left + thick, dst_mon_rect.bottom };
        case kTaskbarEdgeRight:
            return DisplayWorkRect{ dst_mon_rect.right - thick, dst_mon_rect.top, dst_mon_rect.right, dst_mon_rect.bottom };
        case kTaskbarEdgeTop:
            return DisplayWorkRect{ dst_mon_rect.left, dst_mon_rect.top, dst_mon_rect.right, dst_mon_rect.top + thick };
        case kTaskbarEdgeBottom:
        default:
            return DisplayWorkRect{ dst_mon_rect.left, dst_mon_rect.bottom - thick, dst_mon_rect.right, dst_mon_rect.bottom };
    }
}

// Matches a taskbar window rectangle to its owning monitor ordinal even if HMONITOR handles refreshed after DPI change.
inline size_t FindBestMonitorIndexForTrayRect(
    const DisplayWorkRect& tray_rect,
    const DisplayWorkRect* mon_rects,
    size_t mon_count) {
    if (!mon_rects || mon_count == 0) return SIZE_MAX;
    long cx = (tray_rect.left + tray_rect.right) / 2;
    long cy = (tray_rect.top + tray_rect.bottom) / 2;
    for (size_t i = 0; i < mon_count; ++i) {
        const auto& m = mon_rects[i];
        if (cx >= m.left && cx < m.right && cy >= m.top && cy < m.bottom) {
            return i;
        }
    }
    size_t best_idx = SIZE_MAX;
    int64_t best_area = 0;
    for (size_t i = 0; i < mon_count; ++i) {
        const auto& m = mon_rects[i];
        long ix = std::max(tray_rect.left, m.left);
        long iy = std::max(tray_rect.top, m.top);
        long rx = std::min(tray_rect.right, m.right);
        long ry = std::min(tray_rect.bottom, m.bottom);
        if (rx > ix && ry > iy) {
            int64_t area = static_cast<int64_t>(rx - ix) * static_cast<int64_t>(ry - iy);
            if (area > best_area) {
                best_area = area;
                best_idx = i;
            }
        }
    }
    return best_idx;
}

// Per-window backoff tracker preventing repeated off-stream relocation loops on stubborn/hidden app windows.
class OffstreamWindowRetryTracker {
public:
    static constexpr int64_t kCooldownMs = 2500;
    static constexpr int64_t kBurstWindowMs = 30000;
    static constexpr int kMaxBurstAttempts = 3;
    static constexpr int64_t kSuppressMs = 60000;

    bool TryAcquire(uint64_t window_id, int64_t now_ms) {
        if (entries_.size() > 256) {
            PruneStale(now_ms);
        }
        auto& st = entries_[window_id];
        if (now_ms < st.suppressed_until_ms) {
            return false;
        }
        if (st.last_attempt_ms > 0 && (now_ms - st.last_attempt_ms) < kCooldownMs) {
            return false;
        }
        if (st.burst_start_ms == 0 || (now_ms - st.burst_start_ms) > kBurstWindowMs) {
            st.burst_start_ms = now_ms;
            st.burst_attempts = 1;
        } else {
            st.burst_attempts++;
        }
        st.last_attempt_ms = now_ms;
        if (st.burst_attempts >= kMaxBurstAttempts) {
            st.suppressed_until_ms = now_ms + kSuppressMs;
        }
        return true;
    }

    void Clear() { entries_.clear(); }

private:
    struct Entry {
        int64_t burst_start_ms = 0;
        int64_t last_attempt_ms = 0;
        int64_t suppressed_until_ms = 0;
        int burst_attempts = 0;
    };

    void PruneStale(int64_t now_ms) {
        for (auto it = entries_.begin(); it != entries_.end(); ) {
            if (now_ms - it->second.last_attempt_ms > (kSuppressMs * 2)) {
                it = entries_.erase(it);
            } else {
                ++it;
            }
        }
    }

    std::unordered_map<uint64_t, Entry> entries_;
};

} // namespace omni::common
