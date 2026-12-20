#pragma once

#include "display_migration.hpp"
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace omni::common {

// Prevents AB-BA self-deadlocks during EnumWindows scans: calling GetWindowTextA /
// GetWindowTextLengthA on a window owned by the current process sends a synchronous
// WM_GETTEXT/WM_GETTEXTLENGTH message to that window's UI thread. Always skip own-process
// and internal Omni RD host windows before querying window text or attributes.
inline bool ShouldSkipWindowForDiagAndMigration(
    uint32_t window_pid,
    uint32_t current_pid,
    const char* class_name) {
    if (current_pid != 0 && window_pid == current_pid) {
        return true;
    }
    if (class_name && class_name[0] != '\0') {
        auto ieq = [](const char* a, const char* b) -> bool {
            while (*a && *b) {
                if (std::tolower(static_cast<unsigned char>(*a)) !=
                    std::tolower(static_cast<unsigned char>(*b))) {
                    return false;
                }
                ++a;
                ++b;
            }
            return *a == '\0' && *b == '\0';
        };
        if (ieq(class_name, "OmniRDLocalPrivacyCurtainWnd") ||
            ieq(class_name, "OmniRDHostDashboard") ||
            ieq(class_name, "OmniRDHostDashboardV2") ||
            ieq(class_name, "OmniRDHostPowerMonitor") ||
            ieq(class_name, "OmniRDHostTrayWnd")) {
            return true;
        }
    }
    return false;
}

struct WindowDiagEntry {
    uint64_t hwnd = 0;
    uint32_t pid = 0;
    std::string app_key;
    std::string title;
    bool visible = false;
    bool iconic = false;
    bool zoomed = false;
    bool cloaked = false;
    bool excluded = false;
    std::string exclude_reason;
    DisplayWorkRect rect{};
    DisplayWorkRect normal_rect{};
    uint32_t show_cmd = 0;
    int live_mon = -1;
    bool offscreen = false;
    int ledger_hwnd_mon = -1;
    int ledger_app_mon = -1;
};

inline std::string SanitizeDiagTitle(const std::string& raw, size_t max_len = 48) {
    std::string out;
    out.reserve(std::min(raw.size(), max_len));
    bool prev_space = false;
    for (unsigned char ch : raw) {
        if (ch == '\r' || ch == '\n' || ch == '\t') {
            if (!prev_space && !out.empty()) {
                out.push_back(' ');
                prev_space = true;
            }
            continue;
        }
        if (ch < 32 || ch > 126) {
            continue;
        }
        if (ch == '"') ch = '\'';
        if (ch == ' ') {
            if (prev_space || out.empty()) continue;
            prev_space = true;
        } else {
            prev_space = false;
        }
        out.push_back(static_cast<char>(ch));
        if (out.size() >= max_len) break;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

inline bool IsWindowOffscreenFromMonitors(
    const DisplayWorkRect& win_rect,
    bool visible,
    bool iconic,
    bool cloaked,
    const DisplayWorkRect* monitor_rects,
    size_t monitor_count) {
    if (!visible || iconic || cloaked || !monitor_rects || monitor_count == 0) {
        return false;
    }
    if (win_rect.right <= win_rect.left || win_rect.bottom <= win_rect.top) {
        return true;
    }
    for (size_t i = 0; i < monitor_count; ++i) {
        long ix0 = std::max(win_rect.left, monitor_rects[i].left);
        long iy0 = std::max(win_rect.top, monitor_rects[i].top);
        long ix1 = std::min(win_rect.right, monitor_rects[i].right);
        long iy1 = std::min(win_rect.bottom, monitor_rects[i].bottom);
        if ((ix1 - ix0) >= 16 && (iy1 - iy0) >= 16) {
            return false;
        }
    }
    return true;
}

inline const char* WindowDiagStateLabel(bool iconic, bool zoomed) {
    if (iconic) return "MIN";
    if (zoomed) return "MAX";
    return "NORM";
}

// Quantized placement fingerprint used by the ongoing continuous window tracker to detect
// meaningful changes (monitor switch, min/max/cloaked/offscreen transitions, or >16px moves)
// without emitting log noise when windows are stationary.
inline std::string ComputeWindowDiagFingerprint(const WindowDiagEntry& e) {
    auto q16 = [](long v) -> long {
        return (v >= 0) ? (v / 16) : ((v - 15) / 16);
    };
    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "m=%d|v=%d|i=%d|z=%d|c=%d|o=%d|x=%d|r=%ld,%ld,%ld,%ld|n=%ld,%ld,%ld,%ld",
                  e.live_mon,
                  e.visible ? 1 : 0,
                  e.iconic ? 1 : 0,
                  e.zoomed ? 1 : 0,
                  e.cloaked ? 1 : 0,
                  e.offscreen ? 1 : 0,
                  e.excluded ? 1 : 0,
                  q16(e.rect.left), q16(e.rect.top), q16(e.rect.right), q16(e.rect.bottom),
                  q16(e.normal_rect.left), q16(e.normal_rect.top), q16(e.normal_rect.right), q16(e.normal_rect.bottom));
    return std::string(buf);
}

inline std::string FormatMonitorInventoryLine(
    const char* tag,
    size_t ordinal,
    const std::string& device_name,
    bool is_primary,
    bool is_virtual,
    const DisplayWorkRect& rc_mon,
    const DisplayWorkRect& rc_work,
    uint32_t tb_edge,
    long tb_thickness,
    uint32_t dpi) {
    char buf[384];
    std::snprintf(buf, sizeof(buf),
                  "[%s] mon=%zu dev=%s pri=%d virt=%d rc=(%ld,%ld..%ld,%ld %ldx%ld) work=(%ld,%ld..%ld,%ld) tb=(edge:%u,thick:%ld) dpi=%u",
                  tag ? tag : "WIN-SNAP",
                  ordinal,
                  device_name.empty() ? "?" : device_name.c_str(),
                  is_primary ? 1 : 0,
                  is_virtual ? 1 : 0,
                  rc_mon.left, rc_mon.top, rc_mon.right, rc_mon.bottom,
                  rc_mon.right - rc_mon.left, rc_mon.bottom - rc_mon.top,
                  rc_work.left, rc_work.top, rc_work.right, rc_work.bottom,
                  static_cast<unsigned>(tb_edge), tb_thickness,
                  static_cast<unsigned>(dpi));
    return std::string(buf);
}

inline std::string FormatWindowDiagLine(const char* tag, const WindowDiagEntry& e) {
    char buf[640];
    std::string clean_title = SanitizeDiagTitle(e.title);
    if (e.excluded) {
        std::snprintf(buf, sizeof(buf),
                      "[%s] EXCLUDED(%s) hwnd=0x%llX pid=%u app=%s mon=%d state=%s vis=%d clk=%d off=%d rc=(%ld,%ld..%ld,%ld) norm=(%ld,%ld..%ld,%ld) ledger=(h:%d,a:%d) title=\"%s\"",
                      tag ? tag : "WIN-SNAP",
                      e.exclude_reason.empty() ? "unknown" : e.exclude_reason.c_str(),
                      static_cast<unsigned long long>(e.hwnd),
                      static_cast<unsigned>(e.pid),
                      e.app_key.empty() ? "?" : e.app_key.c_str(),
                      e.live_mon,
                      WindowDiagStateLabel(e.iconic, e.zoomed),
                      e.visible ? 1 : 0,
                      e.cloaked ? 1 : 0,
                      e.offscreen ? 1 : 0,
                      e.rect.left, e.rect.top, e.rect.right, e.rect.bottom,
                      e.normal_rect.left, e.normal_rect.top, e.normal_rect.right, e.normal_rect.bottom,
                      e.ledger_hwnd_mon, e.ledger_app_mon,
                      clean_title.c_str());
    } else {
        std::snprintf(buf, sizeof(buf),
                      "[%s] hwnd=0x%llX pid=%u app=%s mon=%d state=%s(cmd=%u) vis=%d clk=%d off=%d rc=(%ld,%ld..%ld,%ld) norm=(%ld,%ld..%ld,%ld) ledger=(h:%d,a:%d) title=\"%s\"",
                      tag ? tag : "WIN-SNAP",
                      static_cast<unsigned long long>(e.hwnd),
                      static_cast<unsigned>(e.pid),
                      e.app_key.empty() ? "?" : e.app_key.c_str(),
                      e.live_mon,
                      WindowDiagStateLabel(e.iconic, e.zoomed),
                      static_cast<unsigned>(e.show_cmd),
                      e.visible ? 1 : 0,
                      e.cloaked ? 1 : 0,
                      e.offscreen ? 1 : 0,
                      e.rect.left, e.rect.top, e.rect.right, e.rect.bottom,
                      e.normal_rect.left, e.normal_rect.top, e.normal_rect.right, e.normal_rect.bottom,
                      e.ledger_hwnd_mon, e.ledger_app_mon,
                      clean_title.c_str());
    }
    return std::string(buf);
}

inline std::string FormatWindowMigrationLine(
    const char* phase,
    uint64_t hwnd,
    const std::string& app_key,
    const std::string& title,
    size_t snap_src_mon,
    int live_before_mon,
    int ledger_hwnd_mon,
    int ledger_app_mon,
    size_t dst_mon,
    const char* state_str,
    const char* action_str,
    const MigratedWindowRect& target_rc,
    int post_mon,
    const DisplayWorkRect& post_rc,
    const DisplayWorkRect& post_norm,
    bool post_visible,
    bool post_cloaked,
    bool post_offscreen,
    bool ok) {
    char buf[768];
    std::string clean_title = SanitizeDiagTitle(title);
    std::snprintf(buf, sizeof(buf),
                  "[WIN-MIG:%s] hwnd=0x%llX app=%s snap_mon=%zu live_before=%d ledger=(h:%d,a:%d) -> dst_mon=%zu state=%s act=%s target=(%ld,%ld %ldx%ld) post_mon=%d post_rc=(%ld,%ld..%ld,%ld) post_norm=(%ld,%ld..%ld,%ld) vis=%d clk=%d off=%d ok=%d title=\"%s\"",
                  phase ? phase : "mig",
                  static_cast<unsigned long long>(hwnd),
                  app_key.empty() ? "?" : app_key.c_str(),
                  snap_src_mon,
                  live_before_mon,
                  ledger_hwnd_mon,
                  ledger_app_mon,
                  dst_mon,
                  state_str ? state_str : "?",
                  action_str ? action_str : "?",
                  target_rc.x, target_rc.y, target_rc.w, target_rc.h,
                  post_mon,
                  post_rc.left, post_rc.top, post_rc.right, post_rc.bottom,
                  post_norm.left, post_norm.top, post_norm.right, post_norm.bottom,
                  post_visible ? 1 : 0,
                  post_cloaked ? 1 : 0,
                  post_offscreen ? 1 : 0,
                  ok ? 1 : 0,
                  clean_title.c_str());
    return std::string(buf);
}

} // namespace omni::common
