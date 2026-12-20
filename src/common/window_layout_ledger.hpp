#pragma once

#include "display_migration.hpp"
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace omni::common {

struct WindowPlacementRecord {
    size_t monitor_ordinal = 0;
    double rel_x = 0.05; // Normalized [0, 1] relative to monitor work area
    double rel_y = 0.05;
    double rel_w = 0.65;
    double rel_h = 0.70;
    bool is_maximized = false;
    bool is_minimized = false;
    int64_t updated_ms = 0;
};

struct PersistedTaskbarSpec {
    size_t monitor_ordinal = 0;
    uint32_t edge = kTaskbarEdgeBottom;
    long thickness = 40;
    long ref_mon_w = 1920;
    long ref_mon_h = 1080;
};

// Continuous, persistent window & taskbar placement ledger that preserves monitor assignments
// across Physical <-> MttVDD Virtual <-> Windows RDP transitions (even when EDIDs differ
// and Windows collapses windows onto Monitor 1 during a display topology switch).
class WindowLayoutLedger {
public:
    static std::string BuildAppKey(const std::string& exe_name, const std::string& class_name) {
        auto sanitize = [](const std::string& in) -> std::string {
            std::string out;
            out.reserve(in.size());
            for (unsigned char ch : in) {
                if (ch == '|' || ch == '=' || ch == '\r' || ch == '\n') continue;
                out.push_back(static_cast<char>(std::tolower(ch)));
            }
            return out;
        };
        std::string e = sanitize(exe_name);
        std::string c = sanitize(class_name);
        if (e.empty() && c.empty()) return {};
        return e + "|" + c;
    }

    static WindowPlacementRecord MakeRecordFromRects(
        size_t monitor_ordinal,
        const DisplayWorkRect& mon_work,
        const DisplayWorkRect& win_rect,
        bool is_maximized,
        bool is_minimized,
        int64_t now_ms) {
        WindowPlacementRecord rec;
        rec.monitor_ordinal = monitor_ordinal;
        rec.is_maximized = is_maximized;
        rec.is_minimized = is_minimized;
        rec.updated_ms = now_ms;

        double mw = static_cast<double>(std::max<long>(320, mon_work.right - mon_work.left));
        double mh = static_cast<double>(std::max<long>(240, mon_work.bottom - mon_work.top));
        double ww = static_cast<double>(std::max<long>(200, win_rect.right - win_rect.left));
        double wh = static_cast<double>(std::max<long>(150, win_rect.bottom - win_rect.top));

        rec.rel_x = std::clamp(static_cast<double>(win_rect.left - mon_work.left) / mw, 0.0, 0.90);
        rec.rel_y = std::clamp(static_cast<double>(win_rect.top - mon_work.top) / mh, 0.0, 0.90);
        rec.rel_w = std::clamp(ww / mw, 0.15, 1.0);
        rec.rel_h = std::clamp(wh / mh, 0.15, 1.0);
        return rec;
    }

    static MigratedWindowRect ResolveRectForTargetMonitor(
        const WindowPlacementRecord& rec,
        const DisplayWorkRect& dst_work) {
        long dw = std::max<long>(320, dst_work.right - dst_work.left);
        long dh = std::max<long>(240, dst_work.bottom - dst_work.top);
        long w = std::clamp<long>(static_cast<long>(rec.rel_w * static_cast<double>(dw) + 0.5), 200, dw);
        long h = std::clamp<long>(static_cast<long>(rec.rel_h * static_cast<double>(dh) + 0.5), 150, dh);
        long off_x = static_cast<long>(rec.rel_x * static_cast<double>(dw) + 0.5);
        long off_y = static_cast<long>(rec.rel_y * static_cast<double>(dh) + 0.5);
        long max_x = std::max<long>(dst_work.left, dst_work.right - w);
        long max_y = std::max<long>(dst_work.top, dst_work.bottom - h);
        return MigratedWindowRect{
            std::clamp<long>(dst_work.left + off_x, dst_work.left, max_x),
            std::clamp<long>(dst_work.top + off_y, dst_work.top, max_y),
            w,
            h
        };
    }

    void RecordWindow(uint64_t hwnd_id, const std::string& app_key, const WindowPlacementRecord& rec) {
        std::lock_guard<std::mutex> lk(mu_);
        if (hwnd_id != 0) {
            by_hwnd_[hwnd_id] = rec;
            if (by_hwnd_.size() > 512) {
                PruneOldestHwndsLocked();
            }
        }
        if (!app_key.empty()) {
            by_app_key_[app_key] = rec;
            if (by_app_key_.size() > 512) {
                PruneOldestAppsLocked();
            }
        }
        dirty_ = true;
    }

    bool LookupByHwnd(uint64_t hwnd_id, WindowPlacementRecord& out) const {
        if (hwnd_id == 0) return false;
        std::lock_guard<std::mutex> lk(mu_);
        auto it = by_hwnd_.find(hwnd_id);
        if (it == by_hwnd_.end()) return false;
        out = it->second;
        return true;
    }

    bool LookupByAppKey(const std::string& app_key, WindowPlacementRecord& out) const {
        if (app_key.empty()) return false;
        std::lock_guard<std::mutex> lk(mu_);
        auto it = by_app_key_.find(app_key);
        if (it == by_app_key_.end()) return false;
        out = it->second;
        return true;
    }

    // Resolves the best remembered record for a window (preferring live HWND, falling back to exe|class).
    bool LookupBest(uint64_t hwnd_id, const std::string& app_key, WindowPlacementRecord& out) const {
        std::lock_guard<std::mutex> lk(mu_);
        if (hwnd_id != 0) {
            auto it = by_hwnd_.find(hwnd_id);
            if (it != by_hwnd_.end()) {
                out = it->second;
                return true;
            }
        }
        if (!app_key.empty()) {
            auto it = by_app_key_.find(app_key);
            if (it != by_app_key_.end()) {
                out = it->second;
                return true;
            }
        }
        return false;
    }

    // Resolves which monitor ordinal a window should occupy when transitioning topologies or
    // restoring from minimized state. Preserves Monitor 2+ assignments even if Windows collapsed
    // all windows onto Monitor 0 right before our transition snapshot ran.
    size_t ResolveTargetMonitorOrdinal(
        uint64_t hwnd_id,
        const std::string& app_key,
        size_t live_detected_ordinal,
        size_t dst_monitor_count,
        bool prefer_ledger_over_collapse,
        bool has_cursor_monitor = false,
        size_t cursor_monitor_ordinal = 0,
        bool is_restoring_from_taskbar = false,
        bool cursor_in_taskbar = true) const {
        if (dst_monitor_count <= 1) return 0;

        WindowPlacementRecord rec;
        bool has_rec = LookupBest(hwnd_id, app_key, rec);

        // If the ledger ALREADY knows this window belongs on `rec.monitor_ordinal`, honor it cleanly
        // (never let a stray cursor position on another monitor yank a Monitor 0 window onto Monitor 1!).
        if (has_rec) {
            if (prefer_ledger_over_collapse && live_detected_ordinal == 0 && rec.monitor_ordinal > 0) {
                return SelectTargetMonitorOrdinal(rec.monitor_ordinal, dst_monitor_count);
            }
            if (live_detected_ordinal >= dst_monitor_count) {
                return SelectTargetMonitorOrdinal(rec.monitor_ordinal, dst_monitor_count);
            }
            return SelectTargetMonitorOrdinal(live_detected_ordinal, dst_monitor_count);
        }

        // Only for unknown windows (!has_rec): if the user clicked a taskbar button on Monitor 2+,
        // keep the restored window on that taskbar's monitor.
        if (is_restoring_from_taskbar && has_cursor_monitor && cursor_in_taskbar &&
            cursor_monitor_ordinal > 0 && cursor_monitor_ordinal < dst_monitor_count) {
            return cursor_monitor_ordinal;
        }
        return SelectTargetMonitorOrdinal(live_detected_ordinal, dst_monitor_count);
    }

    // Merges taskbar specs by monitor_ordinal so a temporary 1-monitor collapse (e.g. after RDP disconnect)
    // NEVER erases remembered multi-row taskbar heights for Monitor 1/2.
    void RecordTaskbarSpecs(const std::vector<PersistedTaskbarSpec>& specs) {
        if (specs.empty()) return;
        std::lock_guard<std::mutex> lk(mu_);
        bool changed = false;
        for (const auto& sp : specs) {
            if (sp.thickness <= 0 || sp.ref_mon_w < 320 || sp.ref_mon_h < 240) continue;
            bool found = false;
            for (auto& existing : taskbars_) {
                if (existing.monitor_ordinal == sp.monitor_ordinal) {
                    if (existing.edge != sp.edge ||
                        existing.thickness != sp.thickness ||
                        existing.ref_mon_w != sp.ref_mon_w ||
                        existing.ref_mon_h != sp.ref_mon_h) {
                        existing = sp;
                        changed = true;
                    }
                    found = true;
                    break;
                }
            }
            if (!found) {
                taskbars_.push_back(sp);
                changed = true;
            }
        }
        if (changed) {
            std::sort(taskbars_.begin(), taskbars_.end(), [](const PersistedTaskbarSpec& a, const PersistedTaskbarSpec& b) {
                return a.monitor_ordinal < b.monitor_ordinal;
            });
            dirty_ = true;
        }
    }

    std::vector<PersistedTaskbarSpec> GetTaskbarSpecs() const {
        std::lock_guard<std::mutex> lk(mu_);
        return taskbars_;
    }

    bool GetTaskbarSpecForOrdinal(size_t monitor_ordinal, PersistedTaskbarSpec& out) const {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& tb : taskbars_) {
            if (tb.monitor_ordinal == monitor_ordinal && tb.thickness > 0) {
                out = tb;
                return true;
            }
        }
        return false;
    }

    // Resolves the authoritative taskbar spec for monitor `monitor_ordinal` when targeting `dst_monitor_count`
    // displays: when live capture has >= 2 monitors, prefer live captured spec for that ordinal; when live
    // capture only saw 1 monitor (collapsed physical/Winlogon fallback), prefer the persisted multi-monitor
    // ledger spec first so a temporarily shrunk 1-monitor taskbar never overrides the user's real height.
    bool ResolveMergedTaskbarSpec(
        size_t monitor_ordinal,
        const PersistedTaskbarSpec* live_specs,
        size_t live_count,
        PersistedTaskbarSpec& out) const {
        if (live_count >= 2 && live_specs && monitor_ordinal < live_count &&
            live_specs[monitor_ordinal].thickness > 0) {
            out = live_specs[monitor_ordinal];
            return true;
        }
        if (GetTaskbarSpecForOrdinal(monitor_ordinal, out)) {
            return true;
        }
        if (live_specs && monitor_ordinal < live_count && live_specs[monitor_ordinal].thickness > 0) {
            out = live_specs[monitor_ordinal];
            return true;
        }
        return false;
    }

    // Returns true when persisted multi-monitor taskbar specs differ materially from live specs
    // (e.g. Windows RDP / Explorer collapsed a 3-row 92px taskbar down to 61px or 40px).
    // In strict_unexpected_collapse_only=true mode (steady background ticks), only triggers when
    // a multi-row taskbar (>=54px) unexpectedly snaps back to a 1-row default (<=48px).
    bool ShouldRestorePersistedTaskbars(
        const PersistedTaskbarSpec* live_specs,
        size_t live_count,
        bool strict_unexpected_collapse_only) const {
        if (!live_specs || live_count < 2) return false;
        std::lock_guard<std::mutex> lk(mu_);
        if (taskbars_.empty()) return false;
        for (const auto& tb : taskbars_) {
            if (tb.thickness < 24 || tb.monitor_ordinal >= live_count) continue;
            const auto& live = live_specs[tb.monitor_ordinal];
            if (live.thickness < 24) continue;
            if (strict_unexpected_collapse_only) {
                if (tb.thickness >= 54 && live.thickness <= 48) {
                    return true;
                }
            } else {
                if (live.edge != tb.edge || (live.thickness + 4 < tb.thickness)) {
                    return true;
                }
            }
        }
        return false;
    }

    bool IsDirty() const {
        std::lock_guard<std::mutex> lk(mu_);
        return dirty_;
    }

    bool SaveToFile(const std::string& path) const {
        std::unordered_map<uint64_t, WindowPlacementRecord> hwnds_copy;
        std::unordered_map<std::string, WindowPlacementRecord> apps_copy;
        std::vector<PersistedTaskbarSpec> tb_copy;
        {
            std::lock_guard<std::mutex> lk(mu_);
            hwnds_copy = by_hwnd_;
            apps_copy = by_app_key_;
            tb_copy = taskbars_;
            dirty_ = false;
        }

        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        if (!f.is_open()) return false;

        f << "[Taskbars]\n";
        for (const auto& tb : tb_copy) {
            f << "tb_" << tb.monitor_ordinal << "="
              << tb.edge << "," << tb.thickness << "," << tb.ref_mon_w << "," << tb.ref_mon_h << "\n";
        }
        f << "[Hwnds]\n";
        for (const auto& kv : hwnds_copy) {
            const auto& r = kv.second;
            f << kv.first << "="
              << r.monitor_ordinal << ","
              << r.rel_x << "," << r.rel_y << ","
              << r.rel_w << "," << r.rel_h << ","
              << (r.is_maximized ? 1 : 0) << ","
              << (r.is_minimized ? 1 : 0) << ","
              << r.updated_ms << "\n";
        }
        f << "[Windows]\n";
        for (const auto& kv : apps_copy) {
            const auto& r = kv.second;
            f << kv.first << "="
              << r.monitor_ordinal << ","
              << r.rel_x << "," << r.rel_y << ","
              << r.rel_w << "," << r.rel_h << ","
              << (r.is_maximized ? 1 : 0) << ","
              << (r.is_minimized ? 1 : 0) << ","
              << r.updated_ms << "\n";
        }
        return f.good();
    }

    bool LoadFromFile(const std::string& path) {
        std::ifstream f(path, std::ios::binary);
        if (!f.is_open()) return false;

        std::unordered_map<uint64_t, WindowPlacementRecord> loaded_hwnds;
        std::unordered_map<std::string, WindowPlacementRecord> loaded_apps;
        std::vector<PersistedTaskbarSpec> loaded_tb;
        std::string section;
        std::string line;
        while (std::getline(f, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
            if (line.empty() || line[0] == '#' || line[0] == ';') continue;
            if (line.front() == '[' && line.back() == ']') {
                section = line.substr(1, line.size() - 2);
                continue;
            }
            size_t eq = line.find('=');
            if (eq == std::string::npos || eq == 0) continue;
            std::string key = line.substr(0, eq);
            std::string val = line.substr(eq + 1);

            if (section == "Taskbars" && key.rfind("tb_", 0) == 0) {
                PersistedTaskbarSpec tb{};
                try {
                    tb.monitor_ordinal = static_cast<size_t>(std::stoull(key.substr(3)));
                } catch (...) { continue; }
                std::stringstream ss(val);
                std::string tok;
                std::vector<std::string> parts;
                while (std::getline(ss, tok, ',')) parts.push_back(tok);
                if (parts.size() >= 4) {
                    try {
                        tb.edge = static_cast<uint32_t>(std::stoul(parts[0]));
                        tb.thickness = std::stol(parts[1]);
                        tb.ref_mon_w = std::stol(parts[2]);
                        tb.ref_mon_h = std::stol(parts[3]);
                        if (tb.thickness > 0 && tb.ref_mon_w >= 320 && tb.ref_mon_h >= 240) {
                            loaded_tb.push_back(tb);
                        }
                    } catch (...) {}
                }
            } else if (section == "Hwnds" || section == "Windows") {
                std::stringstream ss(val);
                std::string tok;
                std::vector<std::string> parts;
                while (std::getline(ss, tok, ',')) parts.push_back(tok);
                if (parts.size() >= 8) {
                    try {
                        WindowPlacementRecord r{};
                        r.monitor_ordinal = static_cast<size_t>(std::stoull(parts[0]));
                        r.rel_x = std::clamp(std::stod(parts[1]), 0.0, 0.90);
                        r.rel_y = std::clamp(std::stod(parts[2]), 0.0, 0.90);
                        r.rel_w = std::clamp(std::stod(parts[3]), 0.15, 1.0);
                        r.rel_h = std::clamp(std::stod(parts[4]), 0.15, 1.0);
                        r.is_maximized = (std::stoi(parts[5]) != 0);
                        r.is_minimized = (std::stoi(parts[6]) != 0);
                        r.updated_ms = std::stoll(parts[7]);
                        if (section == "Hwnds") {
                            uint64_t hid = std::stoull(key);
                            if (hid != 0) loaded_hwnds[hid] = r;
                        } else {
                            loaded_apps[key] = r;
                        }
                    } catch (...) {}
                }
            }
        }

        std::sort(loaded_tb.begin(), loaded_tb.end(), [](const PersistedTaskbarSpec& a, const PersistedTaskbarSpec& b) {
            return a.monitor_ordinal < b.monitor_ordinal;
        });

        std::lock_guard<std::mutex> lk(mu_);
        by_hwnd_ = std::move(loaded_hwnds);
        by_app_key_ = std::move(loaded_apps);
        if (!loaded_tb.empty()) {
            taskbars_ = std::move(loaded_tb);
        }
        dirty_ = false;
        return true;
    }

    void GetCounts(size_t& out_hwnds, size_t& out_apps, size_t& out_taskbars) const {
        std::lock_guard<std::mutex> lk(mu_);
        out_hwnds = by_hwnd_.size();
        out_apps = by_app_key_.size();
        out_taskbars = taskbars_.size();
    }

    void Clear() {
        std::lock_guard<std::mutex> lk(mu_);
        by_hwnd_.clear();
        by_app_key_.clear();
        taskbars_.clear();
        dirty_ = false;
    }

private:
    void PruneOldestHwndsLocked() {
        uint64_t oldest_k = 0;
        int64_t oldest_ts = INT64_MAX;
        for (const auto& kv : by_hwnd_) {
            if (kv.second.updated_ms < oldest_ts) {
                oldest_ts = kv.second.updated_ms;
                oldest_k = kv.first;
            }
        }
        if (oldest_k != 0) by_hwnd_.erase(oldest_k);
    }

    void PruneOldestAppsLocked() {
        std::string oldest_k;
        int64_t oldest_ts = INT64_MAX;
        for (const auto& kv : by_app_key_) {
            if (kv.second.updated_ms < oldest_ts) {
                oldest_ts = kv.second.updated_ms;
                oldest_k = kv.first;
            }
        }
        if (!oldest_k.empty()) by_app_key_.erase(oldest_k);
    }

    mutable std::mutex mu_;
    std::unordered_map<uint64_t, WindowPlacementRecord> by_hwnd_;
    std::unordered_map<std::string, WindowPlacementRecord> by_app_key_;
    std::vector<PersistedTaskbarSpec> taskbars_;
    mutable bool dirty_ = false;
};

// Maps a taskbar window (Shell_TrayWnd or Shell_SecondaryTrayWnd) to the owning index in `dst_monitors`.
// Prevents yanking Shell_TrayWnd from an un-detached physical primary onto a non-primary virtual monitor
// (which previously collided with Monitor 1's Shell_SecondaryTrayWnd and left Monitor 1 with NO taskbar).
inline size_t SelectTrayTargetMonitorIndex(
    bool is_primary_tray,
    size_t matched_mon_idx,
    const bool* dst_is_primary,
    size_t dst_count) {
    if (dst_count == 0) return SIZE_MAX;
    if (matched_mon_idx < dst_count) {
        return matched_mon_idx;
    }
    if (is_primary_tray && dst_is_primary) {
        for (size_t i = 0; i < dst_count; ++i) {
            if (dst_is_primary[i]) {
                return i;
            }
        }
    }
    return SIZE_MAX;
}

// Guards against poisoning WindowLayoutLedger when Windows collapses some or all open
// Monitor 1+ windows onto Monitor 0 during an RDP<->Omni RD, Winlogon->Default, or PnP
// display-switch transition.
// Genuine user drags update each HWND immediately via EVENT_SYSTEM_MOVESIZEEND (so
// dropped_from_secondary stays 0). Minimized windows keep their old rcNormalPosition
// during a display collapse, so `live_non_min_on_secondary` excludes minimized windows.
// Trigger when EITHER:
//   1. No non-minimized windows remain on Monitor 1+ while >=1 remembered Monitor 1+ HWND
//      now sits on Monitor 0 (full collapse, even if minimized apps like WinSCP still report
//      Monitor 1), OR
//   2. >=2 remembered Monitor 1+ HWNDs simultaneously dropped to Monitor 0 without a
//      MoveEnd event (partial collapse, e.g. 6/8 Monitor 2 windows collapsed on RDP reconnect).
inline bool ShouldBlockCollapsedLedgerOverwrite(
    size_t live_non_min_on_secondary,
    size_t remembered_hwnd_on_secondary,
    size_t total_eligible,
    size_t dropped_from_secondary = SIZE_MAX) {
    if (total_eligible == 0 || remembered_hwnd_on_secondary == 0) {
        return false;
    }
    if (dropped_from_secondary == SIZE_MAX) {
        return (live_non_min_on_secondary == 0);
    }
    if (dropped_from_secondary == 0) {
        return false;
    }
    if (live_non_min_on_secondary == 0) {
        return true;
    }
    return dropped_from_secondary >= 2;
}

} // namespace omni::common
