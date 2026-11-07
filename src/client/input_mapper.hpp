#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <mutex>

#include "protocol.h"

namespace sonic::client {

// ============================================================================
// Phase 5: Multi-Monitor Input & Virtual Desktop Coordinate Mapper
// Synchronizes client window mouse positions and relative deltas across the
// Host's virtual display topology boundaries.
// ============================================================================
class CrossMonitorInputMapper {
public:
    CrossMonitorInputMapper() {
        // Default fallback topology (two 1920x1080 monitors side-by-side)
        std::memcpy(topo_.magic, "SNVD", 4);
        topo_.num_monitors = 2;
        topo_.monitors[0] = { 0, 0, 0, 1920, 1080 };
        topo_.monitors[1] = { 1, 1920, 0, 1920, 1080 };
        virtual_x_ = 960;
        virtual_y_ = 540;
    }

    void UpdateTopology(const TopologyPacket& new_topo) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (std::memcmp(new_topo.magic, "SNVD", 4) == 0 && new_topo.num_monitors > 0) {
            topo_ = new_topo;
        }
    }

    TopologyPacket GetTopology() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return topo_;
    }

    // Maps normalized client window coordinates (0..win_w, 0..win_h) on `stream_id`
    // directly into the Host's exact Windows Virtual Desktop pixel coordinate space.
    // When dragging outside window bounds, allows smooth cross-monitor overflow into adjacent displays.
    void MapWindowPosToHostVirtual(uint8_t stream_id, float win_x, float win_y,
                                   int win_w, int win_h,
                                   int32_t& out_virtual_x, int32_t& out_virtual_y,
                                   bool allow_cross_window_drag = true) {
        std::lock_guard<std::mutex> lock(mutex_);
        const MonitorDescriptor* mon = FindMonitor(stream_id);
        if (!mon || win_w <= 0 || win_h <= 0) {
            out_virtual_x = virtual_x_;
            out_virtual_y = virtual_y_;
            return;
        }

        double norm_x = static_cast<double>(win_x) / static_cast<double>(win_w);
        double norm_y = static_cast<double>(win_y) / static_cast<double>(win_h);

        if (!allow_cross_window_drag) {
            norm_x = std::clamp(norm_x, 0.0, 1.0);
            norm_y = std::clamp(norm_y, 0.0, 1.0);
        }

        virtual_x_ = mon->desktop_left + static_cast<int32_t>(norm_x * mon->width);
        virtual_y_ = mon->desktop_top  + static_cast<int32_t>(norm_y * mon->height);

        // Clamp to total host virtual desktop bounds across all active monitors
        int32_t min_x = 0, min_y = 0, max_x = 1920, max_y = 1080;
        if (topo_.num_monitors > 0) {
            min_x = topo_.monitors[0].desktop_left;
            min_y = topo_.monitors[0].desktop_top;
            max_x = min_x + topo_.monitors[0].width;
            max_y = min_y + topo_.monitors[0].height;
            for (uint8_t i = 1; i < topo_.num_monitors; ++i) {
                min_x = std::min(min_x, topo_.monitors[i].desktop_left);
                min_y = std::min(min_y, topo_.monitors[i].desktop_top);
                max_x = std::max(max_x, topo_.monitors[i].desktop_left + topo_.monitors[i].width);
                max_y = std::max(max_y, topo_.monitors[i].desktop_top + topo_.monitors[i].height);
            }
        }
        virtual_x_ = std::clamp(virtual_x_, min_x, max_x - 1);
        virtual_y_ = std::clamp(virtual_y_, min_y, max_y - 1);

        out_virtual_x = virtual_x_;
        out_virtual_y = virtual_y_;
    }

    // Accumulates relative mouse deltas (when SDL Relative Mouse Mode is locked)
    // and clamps seamlessly across the combined virtual desktop bounding box.
    void AccumulateRelativeDelta(float dx, float dy,
                                 int16_t& out_dx, int16_t& out_dy,
                                 int32_t& out_virtual_x, int32_t& out_virtual_y,
                                 uint8_t& out_active_stream) {
        std::lock_guard<std::mutex> lock(mutex_);
        out_dx = static_cast<int16_t>(std::clamp(dx, -32767.0f, 32767.0f));
        out_dy = static_cast<int16_t>(std::clamp(dy, -32767.0f, 32767.0f));

        int32_t min_x = 0, min_y = 0, max_x = 1920, max_y = 1080;
        if (topo_.num_monitors > 0) {
            min_x = topo_.monitors[0].desktop_left;
            min_y = topo_.monitors[0].desktop_top;
            max_x = min_x + topo_.monitors[0].width;
            max_y = min_y + topo_.monitors[0].height;
            for (uint8_t i = 1; i < topo_.num_monitors; ++i) {
                min_x = std::min(min_x, topo_.monitors[i].desktop_left);
                min_y = std::min(min_y, topo_.monitors[i].desktop_top);
                max_x = std::max(max_x, topo_.monitors[i].desktop_left + topo_.monitors[i].width);
                max_y = std::max(max_y, topo_.monitors[i].desktop_top + topo_.monitors[i].height);
            }
        }

        virtual_x_ = std::clamp(virtual_x_ + static_cast<int32_t>(out_dx), min_x, max_x - 1);
        virtual_y_ = std::clamp(virtual_y_ + static_cast<int32_t>(out_dy), min_y, max_y - 1);

        out_virtual_x = virtual_x_;
        out_virtual_y = virtual_y_;
        out_active_stream = FindStreamAtPoint(virtual_x_, virtual_y_);
    }

private:
    const MonitorDescriptor* FindMonitor(uint8_t stream_id) const {
        for (uint8_t i = 0; i < topo_.num_monitors; ++i) {
            if (topo_.monitors[i].stream_id == stream_id) {
                return &topo_.monitors[i];
            }
        }
        return (topo_.num_monitors > 0) ? &topo_.monitors[0] : nullptr;
    }

    uint8_t FindStreamAtPoint(int32_t vx, int32_t vy) const {
        for (uint8_t i = 0; i < topo_.num_monitors; ++i) {
            const auto& m = topo_.monitors[i];
            if (vx >= m.desktop_left && vx < m.desktop_left + m.width &&
                vy >= m.desktop_top  && vy < m.desktop_top + m.height) {
                return m.stream_id;
            }
        }
        return 0;
    }

    mutable std::mutex mutex_;
    TopologyPacket topo_{};
    int32_t virtual_x_ = 0;
    int32_t virtual_y_ = 0;
};

} // namespace sonic::client

