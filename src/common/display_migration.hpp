#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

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

} // namespace omni::common
