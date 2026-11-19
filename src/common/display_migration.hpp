#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace sonic::common {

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
    bool has_normal_rect) {
    long src_w = std::max<long>(320, src_work.right - src_work.left);
    long src_h = std::max<long>(240, src_work.bottom - src_work.top);
    long dst_w = std::max<long>(320, dst_work.right - dst_work.left);
    long dst_h = std::max<long>(240, dst_work.bottom - dst_work.top);

    bool use_normal = (is_maximized && has_normal_rect &&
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

} // namespace sonic::common
