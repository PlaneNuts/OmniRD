#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Include Parsec Virtual Display Driver core API from workspace
#include "parsec-vdd.h"
#include "startup_manager.hpp"
#include "../common/display_migration.hpp"
#include "../common/logger.hpp"
#include "../common/protocol.h"

namespace omni::host {

using namespace std::chrono_literals;

inline bool ContainsCaseInsensitive(const char* haystack, const char* needle) {
    if (!haystack || !needle || !*needle) return false;
    size_t nlen = std::strlen(needle);
    for (const char* p = haystack; *p; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               std::tolower(static_cast<unsigned char>(p[i])) == std::tolower(static_cast<unsigned char>(needle[i]))) {
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

inline const char* VddDeviceStatusToString(parsec_vdd::DeviceStatus st) {
    switch (st) {
        case parsec_vdd::DEVICE_OK:               return "DEVICE_OK";
        case parsec_vdd::DEVICE_INACCESSIBLE:     return "DEVICE_INACCESSIBLE";
        case parsec_vdd::DEVICE_UNKNOW:           return "DEVICE_UNKNOWN";
        case parsec_vdd::DEVICE_UNKNOW_PROBLEM:   return "DEVICE_UNKNOWN_PROBLEM";
        case parsec_vdd::DEVICE_DISABLED:         return "DEVICE_DISABLED";
        case parsec_vdd::DEVICE_DRIVER_ERROR:     return "DEVICE_DRIVER_ERROR";
        case parsec_vdd::DEVICE_RESTART_REQUIRED: return "DEVICE_RESTART_REQUIRED";
        case parsec_vdd::DEVICE_DISABLED_SERVICE: return "DEVICE_DISABLED_SERVICE";
        case parsec_vdd::DEVICE_NOT_INSTALLED:    return "DEVICE_NOT_INSTALLED";
        default:                                  return "UNKNOWN";
    }
}

// ============================================================================
// RAII Parsec Virtual Display Manager
// Hot-plugs virtual displays, enforces Extended Desktop topology (never Clone),
// and maintains the mandatory <100ms driver heartbeat.
// ============================================================================
class ParsecVddManager {
public:
    static ParsecVddManager& Instance() {
        static ParsecVddManager s_instance;
        return s_instance;
    }

    ParsecVddManager() = default;
    ~ParsecVddManager() { Shutdown(); }

    ParsecVddManager(const ParsecVddManager&) = delete;
    ParsecVddManager& operator=(const ParsecVddManager&) = delete;

    static bool IsRemoteRdpSessionActive() {
        if (GetSystemMetrics(SM_REMOTESESSION) != 0) {
            return true;
        }
        DISPLAY_DEVICEA dd = {};
        dd.cb = sizeof(dd);
        for (DWORD i = 0; EnumDisplayDevicesA(nullptr, i, &dd, 0); ++i) {
            if ((dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) &&
                ContainsCaseInsensitive(dd.DeviceString, "Remote Display Adapter")) {
                return true;
            }
            ZeroMemory(&dd, sizeof(dd));
            dd.cb = sizeof(dd);
        }
        return false;
    }

    void LogDiagnostics(const char* context, omni::common::LogLevel level = omni::common::LogLevel::Info) {
        auto dev_status = parsec_vdd::QueryDeviceStatus(&parsec_vdd::VDD_CLASS_GUID, parsec_vdd::VDD_HARDWARE_ID);
        bool handle_ok = (vdd_handle_ && vdd_handle_ != INVALID_HANDLE_VALUE);
        int vdd_ver = handle_ok ? parsec_vdd::VddVersion(vdd_handle_) : -1;
        OMNI_LOG_VDD(level, "[%s] VDD status=%s, handle=%s, ver=0.%d, tracked_displays=%zu",
                      context ? context : "Diag",
                      VddDeviceStatusToString(dev_status),
                      handle_ok ? "OPEN" : "INVALID",
                      vdd_ver,
                      added_displays_.size());

        DISPLAY_DEVICEA dd = {};
        dd.cb = sizeof(dd);
        for (DWORD i = 0; EnumDisplayDevicesA(nullptr, i, &dd, 0); ++i) {
            bool attached = (dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
            bool primary  = (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0;
            bool mirror   = (dd.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER) != 0;
            DEVMODEA cur = {};
            cur.dmSize = sizeof(cur);
            bool has_cur = EnumDisplaySettingsA(dd.DeviceName, ENUM_CURRENT_SETTINGS, &cur) != FALSE;
            OMNI_LOG_VDD(level, "  Adapter[%lu] dev='%s' str='%s' flags=0x%08lX (att=%d pri=%d mir=%d) cur=%lux%lu@%lu pos=(%ld,%ld)",
                          i, dd.DeviceName, dd.DeviceString, dd.StateFlags,
                          attached ? 1 : 0, primary ? 1 : 0, mirror ? 1 : 0,
                          has_cur ? cur.dmPelsWidth : 0, has_cur ? cur.dmPelsHeight : 0,
                          has_cur ? cur.dmDisplayFrequency : 0,
                          has_cur ? cur.dmPosition.x : 0, has_cur ? cur.dmPosition.y : 0);

            for (DWORD j = 0; j < 4; ++j) {
                DISPLAY_DEVICEA mon = {};
                mon.cb = sizeof(mon);
                if (!EnumDisplayDevicesA(dd.DeviceName, j, &mon, 0)) break;
                OMNI_LOG_VDD(level, "    Monitor[%lu] name='%s' str='%s' id='%s' flags=0x%08lX",
                              j, mon.DeviceName, mon.DeviceString, mon.DeviceID, mon.StateFlags);
            }
            ZeroMemory(&dd, sizeof(dd));
            dd.cb = sizeof(dd);
        }
    }

    struct NativeDisplayRect {
        std::string device_name;
        RECT rect{};
        DWORD hz = 60;
        bool is_primary = false;
        uint32_t dpi = 96;
        uint32_t taskbar_edge = omni::common::kTaskbarEdgeBottom;
        long taskbar_thickness = 0;
    };

    struct RdpLockPolicyDecision {
        bool should_lock_workstation = false;
        bool wait_for_winlogon_desktop = false;
        bool allow_virtual_only_now = false;
        bool enable_privacy_curtain = false;
    };

    // Pure geometry check: true if two display rectangles have non-zero overlapping area.
    static bool DoRectsIntersect(const RECT& a, const RECT& b) {
        LONG left = std::max(a.left, b.left);
        LONG top = std::max(a.top, b.top);
        LONG right = std::min(a.right, b.right);
        LONG bottom = std::min(a.bottom, b.bottom);
        return (right > left) && (bottom > top);
    }

    // Removes any native display rect that intersects an active Parsec Virtual Display rect
    // so LocalPrivacyCurtain never renders on top of a streamed Virtual Display.
    static std::vector<NativeDisplayRect> FilterNonOverlappingNativeRects(
        const std::vector<NativeDisplayRect>& native_rects,
        const std::vector<RECT>& virtual_rects) {
        std::vector<NativeDisplayRect> filtered;
        filtered.reserve(native_rects.size());
        for (const auto& nr : native_rects) {
            bool overlaps_virtual = false;
            for (const auto& vr : virtual_rects) {
                if (DoRectsIntersect(nr.rect, vr)) {
                    overlaps_virtual = true;
                    break;
                }
            }
            if (!overlaps_virtual) {
                filtered.push_back(nr);
            }
        }
        return filtered;
    }

    // Determines Host locking & virtual-only behavior when authenticating a Windows Logon session.
    // Virtual-only display isolation is ALWAYS engaged immediately (even before/at Winlogon) so
    // unlocking Windows remotely never exposes the unlocked desktop on local physical outputs.
    static RdpLockPolicyDecision ComputeRdpConnectPolicy(bool can_access_winlogon,
                                                         bool is_desktop_default) {
        RdpLockPolicyDecision decision;
        // Never lock the workstation or flash LocalPrivacyCurtain on initial connect:
        // attach virtual displays and detach local physical monitors directly so the host
        // screen is disconnected during the session. Workstation lock runs on disconnect
        // right before restoring the physical monitors.
        decision.should_lock_workstation = false;
        decision.wait_for_winlogon_desktop = false;
        decision.enable_privacy_curtain = false;
        if (!can_access_winlogon && !is_desktop_default) {
            decision.allow_virtual_only_now = false;
        } else {
            decision.allow_virtual_only_now = true;
        }
        return decision;
    }

    // Determines whether a low-level WH_MOUSE_LL / WH_KEYBOARD_LL event should be suppressed
    // while Privacy Mode / virtual-only isolation is active on WinSta0\Default.
    // Passes Omni_RD remote-injected SendInput() events (expected_omni_tag / is_injected_flag)
    // and suppresses raw local physical hardware / VM-console input.
    static bool ShouldBlockLocalHardwareInput(bool privacy_input_lock_enabled,
                                              bool is_injected_flag,
                                              ULONG_PTR extra_info,
                                              ULONG_PTR expected_omni_tag) {
        if (!privacy_input_lock_enabled) return false;
        if (extra_info == expected_omni_tag || is_injected_flag) return false;
        return true;
    }

    void SetPrivacyInputBlocked(bool blocked) {
        std::lock_guard<std::mutex> lock(vdd_mutex_);
        local_curtain_.SetLocalInputBlocked(blocked);
    }

    static std::vector<RECT> GetAttachedVirtualDisplayRects() {
        std::vector<RECT> rects;
        for (const auto& pdev : FindAllParsecDisplayNames(true)) {
            DEVMODEA dm = {};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsA(pdev.c_str(), ENUM_CURRENT_SETTINGS, &dm) &&
                dm.dmPelsWidth >= 640 && dm.dmPelsHeight >= 480) {
                RECT r = {
                    dm.dmPosition.x,
                    dm.dmPosition.y,
                    dm.dmPosition.x + static_cast<LONG>(dm.dmPelsWidth),
                    dm.dmPosition.y + static_cast<LONG>(dm.dmPelsHeight)
                };
                rects.push_back(r);
            }
        }
        return rects;
    }

    void ApplyPrivacyCurtainForNativeRectsLocked(const std::vector<NativeDisplayRect>& native_rects) {
        auto vrects = GetAttachedVirtualDisplayRects();
        auto safe_rects = FilterNonOverlappingNativeRects(native_rects, vrects);
        if (safe_rects.size() < native_rects.size()) {
            OMNI_LOG_VDD(LOG_LEVEL_WARN,
                          "Skipped %zu native rect(s) overlapping Parsec Virtual Displays from LocalPrivacyCurtain.",
                          native_rects.size() - safe_rects.size());
        }
        if (safe_rects.empty()) {
            local_curtain_.Clear();
        } else {
            // When Parsec virtual displays are attached, safe_rects are strictly disjoint from captured
            // monitors so an opaque privacy lock never leaks into the remote stream even if WDA fails.
            bool require_wda = vrects.empty();
            local_curtain_.Show(safe_rects, require_wda);
        }
    }

    // Pre-arms a local privacy shield on WinSta0\Default immediately on RDP_LOGON connect/unlock
    // transitions so physical outputs never flash a single unlocked desktop frame locally.
    void ArmPreUnlockPrivacyCurtain() {
        std::lock_guard<std::mutex> lock(vdd_mutex_);
        auto native_rects = FindNativeAttachedDisplayRects();
        if (native_rects.empty()) {
            local_curtain_.Clear();
            return;
        }
        auto vrects = GetAttachedVirtualDisplayRects();
        auto safe_rects = FilterNonOverlappingNativeRects(native_rects, vrects);
        if (!safe_rects.empty()) {
            local_curtain_.Show(safe_rects, vrects.empty());
        }
    }

    static std::vector<NativeDisplayRect> FindNativeAttachedDisplayRects() {
        std::vector<NativeDisplayRect> res;
        DISPLAY_DEVICEA dd = {};
        dd.cb = sizeof(dd);
        for (DWORD i = 0; EnumDisplayDevicesA(nullptr, i, &dd, 0); ++i) {
            bool attached = (dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
            bool mirror = (dd.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER) != 0;
            if (attached && !mirror && !IsParsecDisplayDevice(dd)) {
                DEVMODEA cur = {};
                cur.dmSize = sizeof(cur);
                if (EnumDisplaySettingsA(dd.DeviceName, ENUM_CURRENT_SETTINGS, &cur) &&
                    cur.dmPelsWidth >= 640 && cur.dmPelsHeight >= 480) {
                    NativeDisplayRect nd;
                    nd.device_name = dd.DeviceName;
                    nd.rect.left = cur.dmPosition.x;
                    nd.rect.top = cur.dmPosition.y;
                    nd.rect.right = cur.dmPosition.x + static_cast<LONG>(cur.dmPelsWidth);
                    nd.rect.bottom = cur.dmPosition.y + static_cast<LONG>(cur.dmPelsHeight);
                    nd.hz = cur.dmDisplayFrequency > 0 ? cur.dmDisplayFrequency : 60;
                    nd.is_primary = (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0 ||
                                    (cur.dmPosition.x == 0 && cur.dmPosition.y == 0);
                    res.push_back(nd);
                }
            }
            ZeroMemory(&dd, sizeof(dd));
            dd.cb = sizeof(dd);
        }
        return res;
    }

    static bool HasDetachedPhysicalDisplaysInRegistry() {
        HKEY hKey = HostStartupManager::OpenOrCreateSharedRegistryKey(KEY_READ);
        if (!hKey) return false;
        DWORD detached_dw = 0;
        DWORD sz = sizeof(DWORD);
        bool res = (RegQueryValueExA(hKey, "PhysicalDisplaysDetached", nullptr, nullptr,
                                     reinterpret_cast<LPBYTE>(&detached_dw), &sz) == ERROR_SUCCESS &&
                    detached_dw != 0);
        RegCloseKey(hKey);
        return res;
    }

    void RestorePhysicalDisplaysIfOrphaned(bool active_rdp_virtual_only) {
        if (!active_rdp_virtual_only && HasDetachedPhysicalDisplaysInRegistry()) {
            OMNI_LOG_VDD(LOG_LEVEL_WARN, "Detected orphaned detached physical displays from previous session; restoring now...");
            RestorePhysicalDisplays(false);
        }
    }

    bool IsVirtualOnlyActive() const {
        return physical_displays_detached_.load(std::memory_order_acquire);
    }

    // Snapshots active monitors, taskbar heights/edges, DPI, and open window placements
    // right BEFORE tscon/session handover so collapsing RDP displays does not erase Monitor 1+ state.
    void CapturePreHandoverSnapshot() {
        std::lock_guard<std::mutex> lock(vdd_mutex_);
        auto active_mons = GetAttachedMonitorAreas(false, false);
        if (active_mons.empty()) return;
        std::vector<NativeDisplayRect> specs;
        CaptureMonitorTaskbarGeometry(active_mons, specs);
        auto snaps = CaptureOpenWindowsOnMonitors(active_mons);
        if (!specs.empty()) {
            pre_handover_specs_ = std::move(specs);
            if (pre_handover_specs_[0].dpi >= 96) {
                saved_primary_dpi_ = pre_handover_specs_[0].dpi;
            }
        }
        if (!snaps.empty()) {
            pre_handover_snaps_ = std::move(snaps);
        }
        pre_handover_tp_ = std::chrono::steady_clock::now();
        OMNI_LOG_VDD(LOG_LEVEL_INFO,
                      "Captured pre-handover desktop state: %zu monitor(s), %zu window(s).",
                      pre_handover_specs_.size(), pre_handover_snaps_.size());
    }

    void RefreshPrivacyCurtain() {
        std::lock_guard<std::mutex> lock(vdd_mutex_);
        if (!physical_displays_detached_.load(std::memory_order_acquire)) return;
        auto remaining_native = FindNativeAttachedDisplayRects();
        ApplyPrivacyCurtainForNativeRectsLocked(remaining_native);
    }

    bool RestorePhysicalDisplays(bool remove_virtual_after = true) {
        std::lock_guard<std::mutex> lock(vdd_mutex_);
        local_curtain_.SetLocalInputBlocked(false);
        local_curtain_.Clear();
        LoadPhysicalSnapshotFromRegistryLocked();

        if (!physical_displays_detached_.load() && saved_physical_displays_.empty() &&
            !HasDetachedPhysicalDisplaysInRegistry()) {
            return true;
        }

        // Snapshot open windows on virtual displays before restoring physical monitors
        auto pre_restore_virtual = GetAttachedMonitorAreas(true, false);
        auto virtual_win_snaps = !pre_restore_virtual.empty()
            ? CaptureOpenWindowsOnMonitors(pre_restore_virtual)
            : std::vector<OpenWindowSnapshot>{};

        auto existing_native = FindNativeAttachedDisplayRects();
        bool needs_restore_layout = existing_native.empty();
        if (!needs_restore_layout && !saved_physical_displays_.empty()) {
            for (const auto& spd : saved_physical_displays_) {
                bool matched = false;
                for (const auto& cur : existing_native) {
                    if (_stricmp(cur.device_name.c_str(), spd.device_name.c_str()) == 0) {
                        matched = (cur.rect.left == spd.rect.left &&
                                   cur.rect.top == spd.rect.top &&
                                   cur.is_primary == spd.is_primary);
                        break;
                    }
                }
                if (!matched) {
                    needs_restore_layout = true;
                    break;
                }
            }
        }

        if (needs_restore_layout) {
            if (!saved_physical_displays_.empty()) {
                for (const auto& spd : saved_physical_displays_) {
                    DEVMODEA dm = {};
                    int w = std::max<int>(640, static_cast<int>(spd.rect.right - spd.rect.left));
                    int h = std::max<int>(480, static_cast<int>(spd.rect.bottom - spd.rect.top));
                    BuildTargetDevMode(spd.device_name.c_str(), w, h, static_cast<int>(spd.hz),
                                       spd.rect.left, spd.rect.top, dm);
                    DWORD flags = CDS_UPDATEREGISTRY | CDS_NORESET | (spd.is_primary ? CDS_SET_PRIMARY : 0);
                    LONG rc = ChangeDisplaySettingsExA(spd.device_name.c_str(), &dm, nullptr, flags, nullptr);
                    OMNI_LOG_VDD(LOG_LEVEL_INFO, "Restore physical '%s' (%dx%d@%lu pos=%ld,%ld pri=%d) rc=%ld",
                                  spd.device_name.c_str(), w, h, spd.hz, spd.rect.left, spd.rect.top,
                                  spd.is_primary ? 1 : 0, rc);
                }
                // Always park any still-attached Parsec displays off to the right in the same batch so (0,0) vacates cleanly
                // for the restored physical Primary monitor (even when remove_virtual_after == true).
                {
                    LONG park_x = 0;
                    for (const auto& spd : saved_physical_displays_) park_x = std::max(park_x, spd.rect.right);
                    for (const auto& pd : FindAllParsecDisplayNames(true)) {
                        DEVMODEA dm = {};
                        BuildTargetDevMode(pd.c_str(), 1920, 1080, 60, park_x, 0, dm);
                        ChangeDisplaySettingsExA(pd.c_str(), &dm, nullptr, CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
                        park_x += 1920;
                    }
                }
                LONG commit_rc = ChangeDisplaySettingsExA(nullptr, nullptr, nullptr, 0, nullptr);
                OMNI_LOG_VDD(LOG_LEVEL_INFO, "Commit RestorePhysicalDisplays ChangeDisplaySettingsExA(NULL) rc=%ld", commit_rc);
                std::this_thread::sleep_for(250ms);
            }

            if (FindNativeAttachedDisplayRects().empty()) {
                if (saved_physical_displays_.size() != 1) {
                    LONG sdc_ext = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY);
                    OMNI_LOG_VDD(LOG_LEVEL_INFO, "Fallback SetDisplayConfig(SDC_TOPOLOGY_EXTEND | SDC_APPLY) rc=%ld", sdc_ext);
                    std::this_thread::sleep_for(250ms);
                }
                if (FindNativeAttachedDisplayRects().empty()) {
                    LONG sdc_int = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_INTERNAL | SDC_APPLY);
                    OMNI_LOG_VDD(LOG_LEVEL_INFO, "Fallback SetDisplayConfig(SDC_TOPOLOGY_INTERNAL | SDC_APPLY) rc=%ld", sdc_int);
                    std::this_thread::sleep_for(250ms);
                }
            }
        }

        // Wait briefly until all expected physical monitors report as attached before restoring taskbars & migrating windows
        const size_t expected_native = std::max<size_t>(1, saved_physical_displays_.size());
        auto restored_native_monitors = GetAttachedMonitorAreas(false, true);
        for (int wait_attempt = 0; wait_attempt < 6 && restored_native_monitors.size() < expected_native; ++wait_attempt) {
            std::this_thread::sleep_for(150ms);
            restored_native_monitors = GetAttachedMonitorAreas(false, true);
        }

        if (!restored_native_monitors.empty() && !saved_physical_displays_.empty()) {
            ApplyMonitorTaskbarDimensions(restored_native_monitors, saved_physical_displays_);
            restored_native_monitors = GetAttachedMonitorAreas(false, true);
        }

        // Synchronously move open windows back onto the restored physical monitor(s) BEFORE unplugging virtual displays
        if (!virtual_win_snaps.empty() && !restored_native_monitors.empty()) {
            MigrateSnapshotsToMonitors(virtual_win_snaps, restored_native_monitors, false);
            std::this_thread::sleep_for(120ms);
        }

        // Only remove virtual displays once Windows confirms at least one physical display is attached again!
        if (remove_virtual_after && !FindNativeAttachedDisplayRects().empty()) {
            while (!added_displays_.empty()) {
                int idx = added_displays_.back();
                added_displays_.pop_back();
                parsec_vdd::VddRemoveDisplay(vdd_handle_, idx);
                OMNI_LOG_VDD(LOG_LEVEL_INFO, "Removed temporary RDP virtual display index %d after physical restore", idx);
            }
            if (!virtual_win_snaps.empty()) {
                std::this_thread::sleep_for(150ms);
                auto final_native_monitors = GetAttachedMonitorAreas(false, true);
                if (!final_native_monitors.empty()) {
                    MigrateSnapshotsToMonitors(virtual_win_snaps, final_native_monitors, true);
                }
            }
        }

        ++settle_generation_;
        physical_displays_detached_.store(false, std::memory_order_release);
        saved_physical_displays_.clear();
        saved_virtual_specs_.clear();
        saved_pre_detach_snaps_.clear();
        pre_handover_specs_.clear();
        pre_handover_snaps_.clear();
        ClearPhysicalSnapshotRegistryLocked();
        return !FindNativeAttachedDisplayRects().empty();
    }

    void RemoveAllVirtualDisplays() {
        std::lock_guard<std::mutex> lock(vdd_mutex_);
        if (FindNativeAttachedDisplayRects().empty()) {
            // Headless host: never remove the last display
            while (added_displays_.size() > 1) {
                int idx = added_displays_.back();
                added_displays_.pop_back();
                parsec_vdd::VddRemoveDisplay(vdd_handle_, idx);
            }
            return;
        }
        while (!added_displays_.empty()) {
            int idx = added_displays_.back();
            added_displays_.pop_back();
            parsec_vdd::VddRemoveDisplay(vdd_handle_, idx);
        }
    }

    bool EnsureDisplays(int target_total, int width = 1920, int height = 1080, int hz = 60, bool virtual_only = false) {
        std::lock_guard<std::mutex> lock(vdd_mutex_);
        int needed_total = std::clamp(target_total, 1, 3);
        if (!virtual_only && (physical_displays_detached_.load() || HasDetachedPhysicalDisplaysInRegistry())) {
            local_curtain_.SetLocalInputBlocked(false);
            local_curtain_.Clear();
            // Restore native physical displays before configuring Mirror topology
            LoadPhysicalSnapshotFromRegistryLocked();
            auto cur_nat = FindNativeAttachedDisplayRects();
            if (cur_nat.empty() && !saved_physical_displays_.empty()) {
                for (const auto& spd : saved_physical_displays_) {
                    DEVMODEA dm = {};
                    int w = std::max<int>(640, static_cast<int>(spd.rect.right - spd.rect.left));
                    int h = std::max<int>(480, static_cast<int>(spd.rect.bottom - spd.rect.top));
                    BuildTargetDevMode(spd.device_name.c_str(), w, h, static_cast<int>(spd.hz),
                                       spd.rect.left, spd.rect.top, dm);
                    DWORD flags = CDS_UPDATEREGISTRY | CDS_NORESET | (spd.is_primary ? CDS_SET_PRIMARY : 0);
                    ChangeDisplaySettingsExA(spd.device_name.c_str(), &dm, nullptr, flags, nullptr);
                }
                ChangeDisplaySettingsExA(nullptr, nullptr, nullptr, 0, nullptr);
                std::this_thread::sleep_for(250ms);
            }
            physical_displays_detached_.store(false, std::memory_order_release);
            saved_physical_displays_.clear();
            ClearPhysicalSnapshotRegistryLocked();
        }

        auto native_rects = FindNativeAttachedDisplayRects();
        int native_count = static_cast<int>(native_rects.size());
        int needed_parsec = virtual_only ? needed_total : std::max(0, needed_total - native_count);

        if (needed_parsec == 0) {
            bool removed_any = false;
            while (!added_displays_.empty()) {
                int idx = added_displays_.back();
                added_displays_.pop_back();
                parsec_vdd::VddRemoveDisplay(vdd_handle_, idx);
                OMNI_LOG_VDD(LOG_LEVEL_INFO, "Removed unneeded virtual display index %d (native_count=%d, target_total=%d)",
                              idx, native_count, needed_total);
                removed_any = true;
            }
            if (native_count > 1) {
                EnsureExtendedDesktopLayout(width, height, hz, 0, false);
            }
            return removed_any;
        }

        if (IsRemoteRdpSessionActive() && FindAllParsecDisplayNames(false).empty()) {
            static std::atomic<bool> logged_rdp_warn{false};
            if (!logged_rdp_warn.exchange(true)) {
                OMNI_LOG_VDD(LOG_LEVEL_WARN,
                              "Host session is running under Microsoft Remote Display Adapter (RDP / Hyper-V Enhanced Session), "
                              "which prevents Windows from exposing Parsec Virtual Displays. Switch Host VM to Basic Session / Local Console "
                              "to enable multi-monitor virtual displays.");
            }
            return false;
        }

        if (!running_.load()) {
            if (!Initialize()) {
                OMNI_LOG_VDD(LOG_LEVEL_WARN, "Parsec VDD unavailable for target_total=%d (needed_parsec=%d); keeping native layout.",
                              needed_total, needed_parsec);
                if (!virtual_only) {
                    EnsureExtendedDesktopLayout(width, height, hz, needed_parsec, false);
                }
                return false;
            }
        }
        bool changed = false;

        while (static_cast<int>(added_displays_.size()) < needed_parsec) {
            int idx = AddVirtualDisplay();
            if (idx < 0) break;
            changed = true;
        }
        while (static_cast<int>(added_displays_.size()) > needed_parsec) {
            int idx = added_displays_.back();
            added_displays_.pop_back();
            parsec_vdd::VddRemoveDisplay(vdd_handle_, idx);
            OMNI_LOG_VDD(LOG_LEVEL_INFO, "Removed virtual display index %d (needed_parsec=%d)", idx, needed_parsec);
            changed = true;
        }

        // Wait up to 2.5s for Windows PnP to expose real hot-plugged Parsec monitors (ignore dormant 48 slots!)
        int ready_count = CountReadyParsecDisplays();
        auto deadline = std::chrono::steady_clock::now() + 2500ms;
        while (ready_count < needed_parsec && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(100ms);
            ready_count = CountReadyParsecDisplays();
        }
        int exposed_count = ready_count;

        int attached_before = static_cast<int>(FindAllParsecDisplayNames(true).size());
        OMNI_LOG_VDD(LOG_LEVEL_INFO, "EnsureDisplays(target=%d, virtual_only=%d, native=%d, needed_parsec=%d): tracked=%zu, ready_parsec=%d, attached_parsec=%d, changed=%d",
                      needed_total, virtual_only ? 1 : 0, native_count, needed_parsec, added_displays_.size(),
                      exposed_count, attached_before, changed ? 1 : 0);

        bool already_detached = physical_displays_detached_.load(std::memory_order_acquire);
        bool need_detach = (virtual_only && native_count > 0 && (exposed_count > 0 || attached_before > 0) &&
                            (!already_detached || attached_before < needed_parsec));
        if (changed || attached_before < needed_parsec || need_detach) {
            if (need_detach) {
                DetachPhysicalDisplaysLocked(width, height, hz, needed_parsec);
            } else {
                ConsumeFreshPreHandoverIfNeededLocked();
                const auto& tb_specs = !saved_virtual_specs_.empty() ? saved_virtual_specs_ : saved_physical_displays_;
                const auto* spec_ptr = (virtual_only && !tb_specs.empty()) ? &tb_specs : nullptr;
                EnsureExtendedDesktopLayout(width, height, hz, needed_parsec, virtual_only, saved_primary_dpi_, spec_ptr);
                if (virtual_only && already_detached) {
                    auto cur_nat = FindNativeAttachedDisplayRects();
                    ApplyPrivacyCurtainForNativeRectsLocked(cur_nat);
                }
                if (virtual_only && (!tb_specs.empty() || !saved_pre_detach_snaps_.empty())) {
                    auto dst_virtual = GetAttachedMonitorAreas(true, false);
                    if (!dst_virtual.empty()) {
                        if (!tb_specs.empty()) {
                            ApplyMonitorTaskbarDimensions(dst_virtual, tb_specs);
                            dst_virtual = GetAttachedMonitorAreas(true, false);
                        }
                        if (!saved_pre_detach_snaps_.empty()) {
                            MigrateSnapshotsToMonitors(saved_pre_detach_snaps_, dst_virtual, true);
                        }
                        ScheduleDelayedVirtualSettleLocked(tb_specs, saved_pre_detach_snaps_);
                    }
                }
            }
            // Poll briefly for DWM/CCD mode switch to finish attaching displays
            auto attach_deadline = std::chrono::steady_clock::now() + 1800ms;
            int attached_after = static_cast<int>(FindAllParsecDisplayNames(true).size());
            while (attached_after < needed_parsec && std::chrono::steady_clock::now() < attach_deadline) {
                std::this_thread::sleep_for(150ms);
                attached_after = static_cast<int>(FindAllParsecDisplayNames(true).size());
            }
            if (attached_after < needed_parsec) {
                LogDiagnostics("EnsureDisplays Incomplete", LOG_LEVEL_INFO);
            } else {
                LogDiagnostics("EnsureDisplays Attached", LOG_LEVEL_DEBUG);
            }
            changed = changed || (attached_after != attached_before) || need_detach;
        } else if (virtual_only && already_detached) {
            ApplyPrivacyCurtainForNativeRectsLocked(native_rects);
        }
        return changed;
    }

    bool Initialize() {
        auto dev_status = parsec_vdd::QueryDeviceStatus(&parsec_vdd::VDD_CLASS_GUID, parsec_vdd::VDD_HARDWARE_ID);
        OMNI_LOG_VDD(LOG_LEVEL_INFO, "Initializing Parsec VDD (pre-open QueryDeviceStatus=%s)",
                      VddDeviceStatusToString(dev_status));

        // 1. Try opening device handle directly first
        SetLastError(0);
        vdd_handle_ = parsec_vdd::OpenDeviceHandle(&parsec_vdd::VDD_ADAPTER_GUID);
        if (vdd_handle_ && vdd_handle_ != INVALID_HANDLE_VALUE) {
            int version = parsec_vdd::VddVersion(vdd_handle_);
            std::printf("[VDD] Connected to Parsec VDD (v0.%d)\n", version);
            OMNI_LOG_VDD(LOG_LEVEL_INFO, "Connected to Parsec VDD directly (v0.%d)", version);
            StartHeartbeat();
            return true;
        }
        DWORD first_err = GetLastError();
        OMNI_LOG_VDD(LOG_LEVEL_WARN, "Initial OpenDeviceHandle failed (err=%lu, status=%s). Trying auto-provisioning...",
                      first_err, VddDeviceStatusToString(dev_status));

        // 2. If handle could not be opened, check if parsec-vdd-setup.exe / nefconw / mm.inf can install it
        char exe_path[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, exe_path, MAX_PATH);
        char* last_slash = std::strrchr(exe_path, '\\');
        if (last_slash) *last_slash = '\0';
        std::string dir(exe_path);

        std::string setup_exe = dir + "\\parsec-vdd-setup.exe";
        bool has_setup_exe = (GetFileAttributesA(setup_exe.c_str()) != INVALID_FILE_ATTRIBUTES);
        if (has_setup_exe) {
            std::printf("[VDD] Auto-installing Parsec VDD via parsec-vdd-setup.exe /S...\n");
            DWORD rc = 0;
            bool ok = RunSilentCommand("\"" + setup_exe + "\" /S _?=\"" + dir + "\"", dir.c_str(), &rc);
            OMNI_LOG_VDD(LOG_LEVEL_INFO, "Ran parsec-vdd-setup.exe /S (ok=%d, exit=%lu)", ok ? 1 : 0, rc);
            std::this_thread::sleep_for(1500ms);
        }

        std::string vdd_work_dir = dir + "\\vdd";
        std::string nefcon = vdd_work_dir + "\\nefconw.exe";
        std::string inf = vdd_work_dir + "\\driver\\mm.inf";
        std::string vddinstall_bat = vdd_work_dir + "\\vddinstall.bat";

        bool has_inf = (GetFileAttributesA(inf.c_str()) != INVALID_FILE_ATTRIBUTES);
        if (has_inf) {
            std::printf("[VDD] Auto-provisioning Parsec VDD driver into DriverStore...\n");
            DWORD rc_pnp = 0;
            bool ok_pnp = RunSilentCommand("pnputil.exe /add-driver \"" + inf + "\" /install", vdd_work_dir.c_str(), &rc_pnp);
            OMNI_LOG_VDD(LOG_LEVEL_INFO, "pnputil /add-driver '%s' (ok=%d, exit=%lu)", inf.c_str(), ok_pnp ? 1 : 0, rc_pnp);

            if (GetFileAttributesA(vddinstall_bat.c_str()) != INVALID_FILE_ATTRIBUTES) {
                DWORD rc_bat = 0;
                bool ok_bat = RunSilentCommand("cmd.exe /c \"" + vddinstall_bat + "\"", vdd_work_dir.c_str(), &rc_bat);
                OMNI_LOG_VDD(LOG_LEVEL_INFO, "vddinstall.bat (ok=%d, exit=%lu)", ok_bat ? 1 : 0, rc_bat);
            } else if (GetFileAttributesA(nefcon.c_str()) != INVALID_FILE_ATTRIBUTES) {
                DWORD rc1 = 0, rc2 = 0, rc3 = 0;
                RunSilentCommand("\"" + nefcon + "\" --remove-device-node --hardware-id Root\\Parsec\\VDA --class-guid \"4D36E968-E325-11CE-BFC1-08002BE10318\"", vdd_work_dir.c_str(), &rc1);
                RunSilentCommand("\"" + nefcon + "\" --create-device-node --class-name Display --class-guid \"4D36E968-E325-11CE-BFC1-08002BE10318\" --hardware-id Root\\Parsec\\VDA", vdd_work_dir.c_str(), &rc2);
                RunSilentCommand("\"" + nefcon + "\" --install-driver --inf-path \"" + inf + "\"", vdd_work_dir.c_str(), &rc3);
                OMNI_LOG_VDD(LOG_LEVEL_INFO, "nefconw remove=%lu, create=%lu, install=%lu", rc1, rc2, rc3);
            }
            if (GetFileAttributesA(nefcon.c_str()) != INVALID_FILE_ATTRIBUTES) {
                DWORD rc_en = 0;
                RunSilentCommand("\"" + nefcon + "\" --enable-device-node --hardware-id Root\\Parsec\\VDA", vdd_work_dir.c_str(), &rc_en);
                OMNI_LOG_VDD(LOG_LEVEL_INFO, "nefconw --enable-device-node exit=%lu", rc_en);
            }
            std::this_thread::sleep_for(1500ms);
        } else {
            OMNI_LOG_VDD(LOG_LEVEL_WARN, "Driver INF not found at '%s' (dir='%s')", inf.c_str(), dir.c_str());
        }

        SetLastError(0);
        vdd_handle_ = parsec_vdd::OpenDeviceHandle(&parsec_vdd::VDD_ADAPTER_GUID);
        dev_status = parsec_vdd::QueryDeviceStatus(&parsec_vdd::VDD_CLASS_GUID, parsec_vdd::VDD_HARDWARE_ID);
        if (!vdd_handle_ || vdd_handle_ == INVALID_HANDLE_VALUE) {
            DWORD final_err = GetLastError();
            std::printf("[VDD] Parsec VDD handle unavailable (error %lu). Continuing with physical displays only.\n", final_err);
            if (has_setup_exe || has_inf) {
                OMNI_LOG_VDD(LOG_LEVEL_ERROR, "Parsec VDD handle unavailable after setup (err=%lu, status=%s). Multi-monitor virtual displays cannot be created!",
                              final_err, VddDeviceStatusToString(dev_status));
            } else {
                OMNI_LOG_VDD(LOG_LEVEL_WARN, "Parsec VDD not installed (status=%s) and no driver payload in '%s'; continuing with physical displays.",
                              VddDeviceStatusToString(dev_status), dir.c_str());
            }
            LogDiagnostics("VDD Init Fallback", LOG_LEVEL_INFO);
            return false;
        }

        int version = parsec_vdd::VddVersion(vdd_handle_);
        std::printf("[VDD] Connected to Parsec VDD (v0.%d)\n", version);
        OMNI_LOG_VDD(LOG_LEVEL_INFO, "Connected to Parsec VDD after provisioning (v0.%d, status=%s)",
                      version, VddDeviceStatusToString(dev_status));
        StartHeartbeat();
        return true;
    }

    void StartHeartbeat() {
        if (running_.exchange(true)) return;
        heartbeat_thread_ = std::thread([this]() {
            while (running_.load(std::memory_order_relaxed)) {
                if (vdd_handle_ && vdd_handle_ != INVALID_HANDLE_VALUE) {
                    parsec_vdd::VddUpdate(vdd_handle_);
                }
                std::this_thread::sleep_for(80ms);
            }
        });
    }

    int AddVirtualDisplay(int /*width*/ = 1920, int /*height*/ = 1080, int /*hz*/ = 60) {
        if (!vdd_handle_ || vdd_handle_ == INVALID_HANDLE_VALUE) return -1;

        SetLastError(0);
        int idx = parsec_vdd::VddAddDisplay(vdd_handle_);
        if (idx >= 0) {
            added_displays_.push_back(idx);
            std::printf("[VDD] Hot-plugged virtual display index %d.\n", idx);
            OMNI_LOG_VDD(LOG_LEVEL_INFO, "Hot-plugged virtual display index %d (total tracked=%zu)",
                          idx, added_displays_.size());
            std::this_thread::sleep_for(200ms);
        } else {
            OMNI_LOG_VDD(LOG_LEVEL_ERROR, "VddAddDisplay failed (rc=%d, err=%lu, total tracked=%zu)",
                          idx, GetLastError(), added_displays_.size());
        }
        return idx;
    }

    static bool IsParsecDisplayDevice(const DISPLAY_DEVICEA& dd) {
        if (dd.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER) return false;
        if (ContainsCaseInsensitive(dd.DeviceString, "Parsec") ||
            ContainsCaseInsensitive(dd.DeviceID, "Parsec") ||
            ContainsCaseInsensitive(dd.DeviceID, "PSCCDD0")) {
            return true;
        }
        const DWORD probe_flags[] = { 0, EDD_GET_DEVICE_INTERFACE_NAME };
        for (DWORD flags : probe_flags) {
            for (DWORD j = 0; j < 8; ++j) {
                DISPLAY_DEVICEA dd_mon = {};
                dd_mon.cb = sizeof(dd_mon);
                if (!EnumDisplayDevicesA(dd.DeviceName, j, &dd_mon, flags)) break;
                if (ContainsCaseInsensitive(dd_mon.DeviceString, "Parsec") ||
                    ContainsCaseInsensitive(dd_mon.DeviceID, "PSCCDD0") ||
                    ContainsCaseInsensitive(dd_mon.DeviceID, "Parsec")) {
                    return true;
                }
            }
        }
        return false;
    }

    struct ParsecAdapterCandidate {
        std::string device_name;
        int tier = 0; // 3=attached to desktop, 2=active child monitor / CCD available, 1=child monitor present, 0=dormant
        DWORD enum_idx = 0;
    };

    static std::vector<std::string> QueryCcdAvailableParsecGdiNames() {
        std::vector<std::string> names;
        UINT32 num_paths = 0, num_modes = 0;
        if (GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &num_paths, &num_modes) != ERROR_SUCCESS || num_paths == 0) {
            return names;
        }
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(num_paths);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(num_modes);
        if (QueryDisplayConfig(QDC_ALL_PATHS, &num_paths, paths.data(), &num_modes, modes.data(), nullptr) != ERROR_SUCCESS) {
            return names;
        }
        paths.resize(num_paths);
        for (const auto& p : paths) {
            if (!p.targetInfo.targetAvailable) continue;
            DISPLAYCONFIG_SOURCE_DEVICE_NAME src_name = {};
            src_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            src_name.header.size = sizeof(src_name);
            src_name.header.adapterId = p.sourceInfo.adapterId;
            src_name.header.id = p.sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&src_name.header) == ERROR_SUCCESS && src_name.viewGdiDeviceName[0]) {
                char narrow[64] = {};
                WideCharToMultiByte(CP_ACP, 0, src_name.viewGdiDeviceName, -1, narrow, sizeof(narrow), nullptr, nullptr);
                if (narrow[0]) names.emplace_back(narrow);
            }
        }
        return names;
    }

    static std::vector<ParsecAdapterCandidate> EnumerateParsecCandidates() {
        auto ccd_avail = QueryCcdAvailableParsecGdiNames();
        std::vector<ParsecAdapterCandidate> out;
        DISPLAY_DEVICEA dd = {};
        dd.cb = sizeof(dd);
        for (DWORD i = 0; EnumDisplayDevicesA(nullptr, i, &dd, 0); ++i) {
            if (IsParsecDisplayDevice(dd)) {
                bool attached = (dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
                bool has_child = false;
                bool active_child = false;
                for (DWORD j = 0; j < 4; ++j) {
                    DISPLAY_DEVICEA mon = {};
                    mon.cb = sizeof(mon);
                    if (!EnumDisplayDevicesA(dd.DeviceName, j, &mon, 0)) break;
                    has_child = true;
                    if (mon.StateFlags & (DISPLAY_DEVICE_ATTACHED | DISPLAY_DEVICE_ACTIVE)) {
                        active_child = true;
                        break;
                    }
                }
                if (!active_child) {
                    for (const auto& cn : ccd_avail) {
                        if (_stricmp(cn.c_str(), dd.DeviceName) == 0) {
                            active_child = true;
                            break;
                        }
                    }
                }
                int tier = attached ? 3 : (active_child ? 2 : (has_child ? 1 : 0));
                out.push_back({ dd.DeviceName, tier, i });
            }
            ZeroMemory(&dd, sizeof(dd));
            dd.cb = sizeof(dd);
        }
        std::stable_sort(out.begin(), out.end(), [](const ParsecAdapterCandidate& a, const ParsecAdapterCandidate& b) {
            return a.tier > b.tier;
        });
        return out;
    }

    static int CountReadyParsecDisplays() {
        int count = 0;
        for (const auto& c : EnumerateParsecCandidates()) {
            if (c.tier >= 1) ++count;
        }
        return count;
    }

    static std::vector<std::string> FindAllParsecDisplayNames(bool attached_only, bool ready_only = false) {
        std::vector<std::string> parsec_devs;
        auto cands = EnumerateParsecCandidates();
        for (const auto& c : cands) {
            if (attached_only && c.tier < 3) continue;
            if (ready_only && c.tier < 1) continue;
            parsec_devs.push_back(c.device_name);
        }
        return parsec_devs;
    }

    // Builds a valid DEVMODEA for a display adapter (even when currently detached from desktop).
    static bool BuildTargetDevMode(const char* dev_name, int width, int height, int hz, LONG pos_x, LONG pos_y, DEVMODEA& out_dm) {
        ZeroMemory(&out_dm, sizeof(out_dm));
        out_dm.dmSize = sizeof(out_dm);

        DEVMODEA exact_mode = {};
        DEVMODEA same_res_60 = {};
        DEVMODEA first_valid = {};
        bool has_exact = false;
        bool has_res60 = false;
        bool has_first = false;

        DEVMODEA cand = {};
        cand.dmSize = sizeof(cand);
        for (DWORD m = 0; EnumDisplaySettingsA(dev_name, m, &cand); ++m) {
            if (!has_first && cand.dmPelsWidth >= 640 && cand.dmPelsHeight >= 480) {
                first_valid = cand;
                has_first = true;
            }
            if (static_cast<int>(cand.dmPelsWidth) == width && static_cast<int>(cand.dmPelsHeight) == height) {
                if (static_cast<int>(cand.dmDisplayFrequency) == hz) {
                    exact_mode = cand;
                    has_exact = true;
                    break;
                }
                if (cand.dmDisplayFrequency == 60 && !has_res60) {
                    same_res_60 = cand;
                    has_res60 = true;
                }
            }
            ZeroMemory(&cand, sizeof(cand));
            cand.dmSize = sizeof(cand);
        }

        if (has_exact) {
            out_dm = exact_mode;
        } else if (has_res60) {
            out_dm = same_res_60;
        } else if (EnumDisplaySettingsA(dev_name, ENUM_CURRENT_SETTINGS, &out_dm) && out_dm.dmPelsWidth >= 640) {
            out_dm.dmPelsWidth = static_cast<DWORD>(width);
            out_dm.dmPelsHeight = static_cast<DWORD>(height);
            out_dm.dmDisplayFrequency = static_cast<DWORD>(hz);
        } else if (EnumDisplaySettingsA(dev_name, ENUM_REGISTRY_SETTINGS, &out_dm) && out_dm.dmPelsWidth >= 640) {
            out_dm.dmPelsWidth = static_cast<DWORD>(width);
            out_dm.dmPelsHeight = static_cast<DWORD>(height);
            out_dm.dmDisplayFrequency = static_cast<DWORD>(hz);
        } else if (has_first) {
            out_dm = first_valid;
        }

        out_dm.dmSize = sizeof(out_dm);
        out_dm.dmPosition.x = pos_x;
        out_dm.dmPosition.y = pos_y;
        out_dm.dmBitsPerPel = 32;
        if (out_dm.dmPelsWidth < 640 || out_dm.dmPelsHeight < 480) {
            out_dm.dmPelsWidth = static_cast<DWORD>(width);
            out_dm.dmPelsHeight = static_cast<DWORD>(height);
        }
        if (out_dm.dmDisplayFrequency == 0) {
            out_dm.dmDisplayFrequency = static_cast<DWORD>(hz > 0 ? hz : 60);
        }
        out_dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | DM_DISPLAYFREQUENCY;
        return true;
    }

    // Ensures Parsec Virtual Displays are attached & arranged alongside any native host display(s),
    // preserving the Host's native Primary Monitor as Monitor 0 and extending Parsec displays as Monitor 1/2
    // (or using Parsec Monitor 0 as Primary when the Host is headless or virtual_only == true).
    static void EnsureExtendedDesktopLayout(int width = 1920, int height = 1080, int hz = 60,
                                            int target_parsec_count = 3, bool virtual_only = false,
                                            uint32_t target_virtual_dpi = 0,
                                            const std::vector<NativeDisplayRect>* target_specs = nullptr) {
        auto native_rects = FindNativeAttachedDisplayRects();
        std::vector<std::string> parsec_devs = FindAllParsecDisplayNames(false, true);
        if (parsec_devs.empty()) {
            parsec_devs = FindAllParsecDisplayNames(false, false);
        }
        if (target_parsec_count >= 0 && static_cast<int>(parsec_devs.size()) > target_parsec_count) {
            parsec_devs.resize(static_cast<size_t>(target_parsec_count));
        }

        auto resolve_spec_mode = [&](size_t idx, int& out_w, int& out_h, int& out_hz) {
            out_w = width;
            out_h = height;
            out_hz = hz;
            if (target_specs && idx < target_specs->size()) {
                const auto& sp = (*target_specs)[idx];
                long sw = sp.rect.right - sp.rect.left;
                long sh = sp.rect.bottom - sp.rect.top;
                if (sw >= 640 && sh >= 480) {
                    out_w = static_cast<int>(sw);
                    out_h = static_cast<int>(sh);
                }
                if (sp.hz >= 30) {
                    out_hz = static_cast<int>(sp.hz);
                }
            }
        };

        std::vector<std::string> attached_devs = FindAllParsecDisplayNames(true);
        OMNI_LOG_VDD(LOG_LEVEL_INFO, "EnsureExtendedDesktopLayout: native=%zu, parsec=%zu (%zu attached, first='%s'), target_parsec=%d, virtual_only=%d",
                      native_rects.size(), parsec_devs.size(), attached_devs.size(),
                      parsec_devs.empty() ? "none" : parsec_devs[0].c_str(),
                      target_parsec_count, virtual_only ? 1 : 0);

        // Detach any extra attached Parsec displays beyond target_parsec_count so Windows never keeps unstreamed displays active
        if (target_parsec_count >= 0 && attached_devs.size() > parsec_devs.size()) {
            for (const auto& adev : attached_devs) {
                bool keep = false;
                for (const auto& pdev : parsec_devs) {
                    if (_stricmp(adev.c_str(), pdev.c_str()) == 0) {
                        keep = true;
                        break;
                    }
                }
                if (!keep) {
                    DEVMODEA off_dm = {};
                    off_dm.dmSize = sizeof(off_dm);
                    off_dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT;
                    LONG drc = ChangeDisplaySettingsExA(adev.c_str(), &off_dm, nullptr,
                                                        CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
                    OMNI_LOG_VDD(LOG_LEVEL_INFO, "Detached extra Parsec display '%s' beyond target=%d rc=%ld",
                                  adev.c_str(), target_parsec_count, drc);
                }
            }
        }

        if (!parsec_devs.empty()) {
            // Wake any newly hot-plugged virtual outputs first if Windows left them unattached
            if (attached_devs.size() < parsec_devs.size()) {
                LONG sdc_rc = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY);
                OMNI_LOG_VDD(LOG_LEVEL_INFO, "Pre-layout SetDisplayConfig(SDC_TOPOLOGY_EXTEND | SDC_APPLY) rc=%ld", sdc_rc);
                std::this_thread::sleep_for(300ms);
            }

            std::printf("[VDD] Configuring %zu Parsec Virtual Display(s) (%dx%d @ %dHz) (%zu native display(s) %s)...\n",
                        parsec_devs.size(), width, height, hz, native_rects.size(),
                        virtual_only ? "to detach" : "preserved");

            auto apply_mode_size = [&](const char* dev_name, LONG req_w, LONG req_h, int req_hz, LONG pos_x, LONG pos_y, bool is_primary) -> LONG {
                DEVMODEA dm = {};
                BuildTargetDevMode(dev_name, static_cast<int>(req_w), static_cast<int>(req_h), req_hz, pos_x, pos_y, dm);
                DWORD flags = CDS_UPDATEREGISTRY | CDS_NORESET | (is_primary ? CDS_SET_PRIMARY : 0);
                LONG rc = ChangeDisplaySettingsExA(dev_name, &dm, nullptr, flags, nullptr);
                OMNI_LOG_VDD(LOG_LEVEL_INFO, "ChangeDisplaySettingsExA('%s', %lux%lu@%lu, pos=(%ld,%ld), pri=%d) rc=%ld",
                              dev_name, dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency, pos_x, pos_y,
                              is_primary ? 1 : 0, rc);
                if (rc != DISP_CHANGE_SUCCESSFUL) {
                    // Fallback: seed purely from enumerated mode 0 + position so driver-preferred timing attaches cleanly
                    DEVMODEA fb = {};
                    fb.dmSize = sizeof(fb);
                    if (EnumDisplaySettingsA(dev_name, 0, &fb)) {
                        fb.dmPosition.x = pos_x;
                        fb.dmPosition.y = pos_y;
                        fb.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT;
                        LONG rc2 = ChangeDisplaySettingsExA(dev_name, &fb, nullptr, flags, nullptr);
                        OMNI_LOG_VDD(LOG_LEVEL_WARN, "Fallback ChangeDisplaySettingsExA('%s', %lux%lu) rc=%ld",
                                      dev_name, fb.dmPelsWidth, fb.dmPelsHeight, rc2);
                        return rc2;
                    }
                }
                return rc;
            };
            auto apply_mode_for_index = [&](size_t idx, const char* dev_name, LONG pos_x, LONG pos_y, bool is_primary, LONG& out_applied_w) -> LONG {
                int pw = width, ph = height, phz = hz;
                resolve_spec_mode(idx, pw, ph, phz);
                out_applied_w = static_cast<LONG>(pw);
                return apply_mode_size(dev_name, pw, ph, phz, pos_x, pos_y, is_primary);
            };

            if (native_rects.empty() || virtual_only) {
                // Headless or RDP Virtual-Only mode: Parsec Display 0 becomes Primary at (0,0), extras extend right
                // matching each physical monitor's resolution & vertical alignment when available;
                // park any attached native displays cleanly to the right in the same batch so (0,0) vacates atomically.
                LONG p0_w = static_cast<LONG>(width);
                apply_mode_for_index(0, parsec_devs[0].c_str(), 0, 0, true, p0_w);
                LONG pri_top = (target_specs && !target_specs->empty()) ? (*target_specs)[0].rect.top : 0;
                LONG next_x = p0_w;
                for (size_t p = 1; p < parsec_devs.size(); ++p) {
                    LONG py = (target_specs && p < target_specs->size())
                        ? ((*target_specs)[p].rect.top - pri_top) : 0;
                    LONG pw_applied = static_cast<LONG>(width);
                    apply_mode_for_index(p, parsec_devs[p].c_str(), next_x, py, false, pw_applied);
                    next_x += pw_applied;
                }
                for (const auto& nr : native_rects) {
                    LONG nw = std::max<LONG>(640, nr.rect.right - nr.rect.left);
                    LONG nh = std::max<LONG>(480, nr.rect.bottom - nr.rect.top);
                    int nhz = static_cast<int>(nr.hz > 0 ? nr.hz : hz);
                    apply_mode_size(nr.device_name.c_str(), nw, nh, nhz, next_x, 0, false);
                    next_x += nw;
                }
            } else {
                // Mirror Mode: preserve native Host desktop/Primary display untouched! Extend Parsec displays to its right.
                LONG next_x = 0;
                LONG base_y = 0;
                for (const auto& nr : native_rects) {
                    next_x = std::max(next_x, nr.rect.right);
                    if (nr.is_primary) base_y = nr.rect.top;
                }
                for (size_t p = 0; p < parsec_devs.size(); ++p) {
                    LONG pw_applied = static_cast<LONG>(width);
                    apply_mode_for_index(p, parsec_devs[p].c_str(), next_x, base_y, false, pw_applied);
                    next_x += pw_applied;
                }
            }

            // Commit desktop layout cleanly
            LONG commit_rc = ChangeDisplaySettingsExA(nullptr, nullptr, nullptr, 0, nullptr);
            OMNI_LOG_VDD(LOG_LEVEL_INFO, "Commit ChangeDisplaySettingsExA(NULL) rc=%ld", commit_rc);

            // If an adapter refused Primary migration and stayed anchored at (0,0) colliding with Parsec Display 0,
            // fall back cleanly to extending Parsec displays to the right of the remaining native display(s).
            if (virtual_only && !native_rects.empty()) {
                auto post_nat = FindNativeAttachedDisplayRects();
                DEVMODEA p0_dm = {};
                p0_dm.dmSize = sizeof(p0_dm);
                bool p0_ok = EnumDisplaySettingsA(parsec_devs[0].c_str(), ENUM_CURRENT_SETTINGS, &p0_dm);
                bool overlaps_native = false;
                if (p0_ok) {
                    for (const auto& nr : post_nat) {
                        if (nr.rect.left == p0_dm.dmPosition.x && nr.rect.top == p0_dm.dmPosition.y) {
                            overlaps_native = true;
                            break;
                        }
                    }
                }
                if (overlaps_native) {
                    LONG fallback_x = 0;
                    for (const auto& nr : post_nat) {
                        fallback_x = std::max(fallback_x, nr.rect.right);
                    }
                    OMNI_LOG_VDD(LOG_LEVEL_WARN, "Adapter kept native display at (%ld,%ld); parking %zu Parsec display(s) non-overlapping at x=%ld...",
                                  p0_dm.dmPosition.x, p0_dm.dmPosition.y, parsec_devs.size(), fallback_x);
                    for (size_t p = 0; p < parsec_devs.size(); ++p) {
                        LONG pw_applied = static_cast<LONG>(width);
                        apply_mode_for_index(p, parsec_devs[p].c_str(), fallback_x, 0, false, pw_applied);
                        fallback_x += pw_applied;
                    }
                    ChangeDisplaySettingsExA(nullptr, nullptr, nullptr, 0, nullptr);
                }
            }

            auto post_attached = FindAllParsecDisplayNames(true);
            if (post_attached.size() < parsec_devs.size()) {
                OMNI_LOG_VDD(LOG_LEVEL_WARN, "Only %zu/%zu Parsec displays attached after commit; retrying SetDisplayConfig(EXTEND)...",
                              post_attached.size(), parsec_devs.size());
                LONG retry_sdc = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY);
                std::this_thread::sleep_for(300ms);
                post_attached = FindAllParsecDisplayNames(true);
                OMNI_LOG_VDD(LOG_LEVEL_INFO, "Retry SetDisplayConfig rc=%ld -> %zu/%zu attached",
                              retry_sdc, post_attached.size(), parsec_devs.size());
            } else {
                OMNI_LOG_VDD(LOG_LEVEL_INFO, "Extended desktop topology applied cleanly with %zu attached Parsec Virtual Display(s)",
                              post_attached.size());
            }
            if (target_specs && !target_specs->empty()) {
                SyncVirtualDisplaysDpiScalesLocked(*target_specs, target_virtual_dpi);
            } else if (target_virtual_dpi >= 96) {
                SyncVirtualDisplaysDpiScaleLocked(target_virtual_dpi);
            }
            return;
        }

        // Fallback: If Parsec VDD is unavailable, arrange whatever native displays exist
        LONG native_rc = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY);
        OMNI_LOG_VDD(LOG_LEVEL_INFO, "Extended desktop topology applied to native displays (rc=%ld)", native_rc);
    }

    void Shutdown(bool preserve_detached_for_handoff = false) {
        local_curtain_.Shutdown();
        if (!running_.exchange(false)) return;

        if (!preserve_detached_for_handoff) {
            RestorePhysicalDisplays(false);
        }

        {
            std::lock_guard<std::mutex> lock(vdd_mutex_);
            for (int idx : added_displays_) {
                std::printf("[VDD] Removing virtual display index %d...\n", idx);
                parsec_vdd::VddRemoveDisplay(vdd_handle_, idx);
            }
            added_displays_.clear();
        }

        if (heartbeat_thread_.joinable()) {
            heartbeat_thread_.join();
        }
        if (vdd_handle_ && vdd_handle_ != INVALID_HANDLE_VALUE) {
            parsec_vdd::CloseDeviceHandle(vdd_handle_);
            vdd_handle_ = INVALID_HANDLE_VALUE;
        }
    }

private:
    void SavePhysicalSnapshotToRegistryLocked() const {
        HKEY hKey = HostStartupManager::OpenOrCreateSharedRegistryKey(KEY_READ | KEY_WRITE);
        if (!hKey) return;
        std::string serialized;
        for (const auto& nd : saved_physical_displays_) {
            char rec[256];
            std::snprintf(rec, sizeof(rec), "%s,%ld,%ld,%lu,%ld,%ld,%d,%lu,%lu,%ld;",
                          nd.device_name.c_str(),
                          nd.rect.right - nd.rect.left,
                          nd.rect.bottom - nd.rect.top,
                          static_cast<unsigned long>(nd.hz),
                          nd.rect.left,
                          nd.rect.top,
                          nd.is_primary ? 1 : 0,
                          static_cast<unsigned long>(nd.dpi),
                          static_cast<unsigned long>(nd.taskbar_edge),
                          nd.taskbar_thickness);
            serialized += rec;
        }
        DWORD det_dw = 1;
        RegSetValueExA(hKey, "PhysicalDisplaysDetached", 0, REG_DWORD,
                       reinterpret_cast<const BYTE*>(&det_dw), sizeof(DWORD));
        RegSetValueExA(hKey, "SavedPhysicalDisplays", 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(serialized.c_str()),
                       static_cast<DWORD>(serialized.size() + 1));
        RegCloseKey(hKey);
    }

    void ClearPhysicalSnapshotRegistryLocked() const {
        HKEY hKey = HostStartupManager::OpenOrCreateSharedRegistryKey(KEY_READ | KEY_WRITE);
        if (!hKey) return;
        RegDeleteValueA(hKey, "PhysicalDisplaysDetached");
        RegDeleteValueA(hKey, "SavedPhysicalDisplays");
        RegCloseKey(hKey);
    }

    void LoadPhysicalSnapshotFromRegistryLocked() {
        if (!saved_physical_displays_.empty()) return;
        HKEY hKey = HostStartupManager::OpenOrCreateSharedRegistryKey(KEY_READ);
        if (!hKey) return;
        char buf[1024] = {};
        DWORD sz = sizeof(buf);
        DWORD type = 0;
        if (RegQueryValueExA(hKey, "SavedPhysicalDisplays", nullptr, &type,
                             reinterpret_cast<LPBYTE>(buf), &sz) == ERROR_SUCCESS &&
            type == REG_SZ && buf[0] != '\0') {
            std::string all = buf;
            size_t start = 0;
            while (start < all.size()) {
                size_t semi = all.find(';', start);
                std::string token = (semi == std::string::npos) ? all.substr(start) : all.substr(start, semi - start);
                start = (semi == std::string::npos) ? all.size() : semi + 1;
                if (token.empty()) continue;

                char dev[64] = {};
                long w = 0, h = 0, x = 0, y = 0, tb_thick = 0;
                unsigned long hz = 60, dpi = 96, tb_edge = omni::common::kTaskbarEdgeBottom;
                int pri = 0;
                int parsed = std::sscanf(token.c_str(), "%63[^,],%ld,%ld,%lu,%ld,%ld,%d,%lu,%lu,%ld",
                                         dev, &w, &h, &hz, &x, &y, &pri, &dpi, &tb_edge, &tb_thick);
                if (parsed >= 7 && w >= 640 && h >= 480) {
                    NativeDisplayRect nd;
                    nd.device_name = dev;
                    nd.rect.left = x;
                    nd.rect.top = y;
                    nd.rect.right = x + w;
                    nd.rect.bottom = y + h;
                    nd.hz = static_cast<DWORD>(hz > 0 ? hz : 60);
                    nd.is_primary = (pri != 0);
                    nd.dpi = (parsed >= 8 && dpi >= 96) ? static_cast<uint32_t>(dpi) : 96;
                    nd.taskbar_edge = (parsed >= 9) ? static_cast<uint32_t>(tb_edge) : omni::common::kTaskbarEdgeBottom;
                    nd.taskbar_thickness = (parsed >= 10) ? tb_thick : 0;
                    saved_physical_displays_.push_back(nd);
                }
            }
        }
        RegCloseKey(hKey);
    }

    // Non-interactive, capture-excluded privacy curtain shown strictly over native Host displays
    // that refuse OS-level CCD/GDI detach (e.g., Hyper-V Video / certain OEM basic adapters)
    // during Windows Account Logon virtual-only sessions.
    class LocalPrivacyCurtain {
    public:
        ~LocalPrivacyCurtain() { Shutdown(); }

        void SetLocalInputBlocked(bool blocked) {
            s_block_local_input_.store(blocked, std::memory_order_release);
            if (!blocked && !started_.load(std::memory_order_acquire)) {
                return;
            }
            EnsureThreadStarted();
            if (tid_.load(std::memory_order_acquire) != 0) {
                if (!PostThreadMessageA(tid_.load(std::memory_order_acquire), kMsgSyncCurtain, 0, 0)) {
                    OMNI_LOG_VDD(LOG_LEVEL_WARN, "PostThreadMessageA(kMsgSyncCurtain hook) failed err=%lu", GetLastError());
                }
            }
        }

        void Show(const std::vector<NativeDisplayRect>& rects, bool require_capture_exclusion = true) {
            if (rects.empty()) {
                Clear();
                return;
            }
            EnsureThreadStarted();
            {
                std::lock_guard<std::mutex> lk(mu_);
                desired_rects_ = rects;
                require_capture_exclusion_ = require_capture_exclusion;
            }
            if (tid_.load(std::memory_order_acquire) != 0) {
                if (!PostThreadMessageA(tid_.load(std::memory_order_acquire), kMsgSyncCurtain, 0, 0)) {
                    OMNI_LOG_VDD(LOG_LEVEL_WARN, "PostThreadMessageA(kMsgSyncCurtain) failed err=%lu", GetLastError());
                }
            }
        }

        void Clear() {
            if (!started_.load(std::memory_order_acquire)) return;
            {
                std::lock_guard<std::mutex> lk(mu_);
                desired_rects_.clear();
            }
            if (tid_.load(std::memory_order_acquire) != 0) {
                if (!PostThreadMessageA(tid_.load(std::memory_order_acquire), kMsgSyncCurtain, 0, 0)) {
                    OMNI_LOG_VDD(LOG_LEVEL_WARN, "PostThreadMessageA(kMsgSyncCurtain) failed err=%lu", GetLastError());
                }
            }
        }

        void Shutdown() {
            s_block_local_input_.store(false, std::memory_order_release);
            if (!started_.exchange(false)) return;
            DWORD t = tid_.load(std::memory_order_acquire);
            if (t != 0) {
                PostThreadMessageA(t, WM_QUIT, 0, 0);
            }
            if (worker_.joinable()) {
                worker_.join();
            }
            tid_.store(0, std::memory_order_release);
        }

    private:
        static constexpr UINT kMsgSyncCurtain = WM_APP + 17;
#ifndef WDA_EXCLUDEFROMCAPTURE
        static constexpr DWORD kWdaExcludeFromCapture = 0x00000011;
#else
        static constexpr DWORD kWdaExcludeFromCapture = WDA_EXCLUDEFROMCAPTURE;
#endif
        static inline std::atomic<bool> s_block_local_input_{false};

        static LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wparam, LPARAM lparam) {
            if (nCode == HC_ACTION && s_block_local_input_.load(std::memory_order_acquire)) {
                const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lparam);
                if (ms && ParsecVddManager::ShouldBlockLocalHardwareInput(
                              true,
                              (ms->flags & LLMHF_INJECTED) != 0,
                              ms->dwExtraInfo,
                              OMNI_INJECTED_INPUT_TAG)) {
                    return 1;
                }
            }
            return CallNextHookEx(nullptr, nCode, wparam, lparam);
        }

        static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wparam, LPARAM lparam) {
            if (nCode == HC_ACTION && s_block_local_input_.load(std::memory_order_acquire)) {
                const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lparam);
                bool ctrl_alt = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0 &&
                                (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
                bool is_ctrl_alt_del = (kb && kb->vkCode == VK_DELETE && ctrl_alt);
                bool is_ctrl_alt_end = (kb && kb->vkCode == VK_END && ctrl_alt);
                bool win_held = (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0 ||
                                (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;
                bool is_win_lock = (kb && kb->vkCode == 'L' && win_held);
                if (kb && !is_ctrl_alt_del && !is_ctrl_alt_end && !is_win_lock &&
                    ParsecVddManager::ShouldBlockLocalHardwareInput(
                        true,
                        (kb->flags & LLKHF_INJECTED) != 0,
                        kb->dwExtraInfo,
                        OMNI_INJECTED_INPUT_TAG)) {
                    return 1;
                }
            }
            return CallNextHookEx(nullptr, nCode, wparam, lparam);
        }

        static LRESULT CALLBACK CurtainWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
            switch (msg) {
                case WM_NCHITTEST:
                    return HTCLIENT;
                case WM_SETCURSOR:
                    SetCursor(nullptr);
                    return TRUE;
                case WM_MOUSEACTIVATE:
                    return MA_NOACTIVATE;
                case WM_ERASEBKGND:
                    return 1;
                case WM_PAINT: {
                    PAINTSTRUCT ps;
                    HDC hdc = BeginPaint(hwnd, &ps);
                    RECT rc = {};
                    GetClientRect(hwnd, &rc);

                    HBRUSH bg = CreateSolidBrush(RGB(8, 12, 10));
                    FillRect(hdc, &rc, bg);
                    DeleteObject(bg);

                    int w = rc.right - rc.left;
                    int h = rc.bottom - rc.top;
                    int card_w = std::min(w - 40, 580);
                    int card_h = 156;
                    RECT card = { (w - card_w) / 2, (h - card_h) / 2, (w + card_w) / 2, (h + card_h) / 2 };
                    HBRUSH card_bg = CreateSolidBrush(RGB(13, 21, 17));
                    FillRect(hdc, &card, card_bg);
                    DeleteObject(card_bg);

                    RECT accent = { card.left, card.top, card.right, card.top + 4 };
                    HBRUSH ac_br = CreateSolidBrush(RGB(0, 230, 118));
                    FillRect(hdc, &accent, ac_br);
                    DeleteObject(ac_br);

                    SetBkMode(hdc, TRANSPARENT);
                    HFONT hTitleFont = CreateFontA(24, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                                   OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                                   DEFAULT_PITCH, "Segoe UI");
                    HFONT hBodyFont = CreateFontA(16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                                  OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                                  DEFAULT_PITCH, "Segoe UI");

                    HGDIOBJ old_f = SelectObject(hdc, hTitleFont);
                    SetTextColor(hdc, RGB(236, 253, 245));
                    RECT r1 = { card.left + 20, card.top + 26, card.right - 20, card.top + 62 };
                    DrawTextA(hdc, "Host Display Locked - Remote Session Active", -1, &r1, DT_CENTER | DT_SINGLELINE);

                    SelectObject(hdc, hBodyFont);
                    SetTextColor(hdc, RGB(156, 175, 165));
                    RECT r2 = { card.left + 20, card.top + 72, card.right - 20, card.top + 100 };
                    DrawTextA(hdc, "Local display & input are locked for privacy during a remote session.", -1, &r2, DT_CENTER | DT_SINGLELINE);

                    SetTextColor(hdc, RGB(74, 222, 128));
                    RECT r3 = { card.left + 20, card.top + 106, card.right - 20, card.top + 134 };
                    DrawTextA(hdc, "Press Ctrl+Alt+Del (or Ctrl+Alt+End) to Sign In Locally.", -1, &r3, DT_CENTER | DT_SINGLELINE);

                    SelectObject(hdc, old_f);
                    DeleteObject(hTitleFont);
                    DeleteObject(hBodyFont);
                    EndPaint(hwnd, &ps);
                    return 0;
                }
                default:
                    return DefWindowProcA(hwnd, msg, wparam, lparam);
            }
        }

        void EnsureThreadStarted() {
            if (started_.exchange(true)) return;
            ready_ = false;
            worker_ = std::thread([this]() { ThreadMain(); });
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [this]() { return ready_; });
        }

        void ThreadMain() {
            SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            HDESK hDesk = OpenDesktopA("Default", 0, FALSE,
                                       DESKTOP_HOOKCONTROL | DESKTOP_CREATEWINDOW |
                                       DESKTOP_WRITEOBJECTS | DESKTOP_READOBJECTS);
            if (!hDesk) {
                hDesk = OpenInputDesktop(0, FALSE, MAXIMUM_ALLOWED);
            }
            if (hDesk) {
                if (!SetThreadDesktop(hDesk)) {
                    OMNI_LOG_VDD(LOG_LEVEL_WARN, "Curtain SetThreadDesktop failed err=%lu", GetLastError());
                }
            }

            MSG msg = {};
            PeekMessageA(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

            WNDCLASSEXA wc = { sizeof(wc) };
            wc.lpfnWndProc = CurtainWndProc;
            wc.hInstance = GetModuleHandleA(nullptr);
            wc.lpszClassName = "OmniRDLocalPrivacyCurtainWnd";
            if (!RegisterClassExA(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
                OMNI_LOG_VDD(LOG_LEVEL_WARN, "Curtain RegisterClassExA failed err=%lu", GetLastError());
            }

            tid_.store(GetCurrentThreadId(), std::memory_order_release);
            {
                std::lock_guard<std::mutex> lk(mu_);
                ready_ = true;
            }
            cv_.notify_all();

            std::vector<HWND> hwnds;
            std::vector<RECT> active_rects;
            HHOOK mouse_hook = nullptr;
            HHOOK kbd_hook = nullptr;
            using PfnSetDisplayAffinity = BOOL(WINAPI*)(HWND, DWORD);
            auto pSetDisplayAffinity = reinterpret_cast<PfnSetDisplayAffinity>(
                GetProcAddress(GetModuleHandleA("user32.dll"), "SetWindowDisplayAffinity"));

            auto sync_hooks = [&]() {
                bool want = s_block_local_input_.load(std::memory_order_acquire);
                if (want) {
                    HMODULE hmod = GetModuleHandleA(nullptr);
                    if (!mouse_hook) {
                        mouse_hook = SetWindowsHookExA(WH_MOUSE_LL, LowLevelMouseProc, hmod, 0);
                        if (!mouse_hook) {
                            OMNI_LOG_VDD(LOG_LEVEL_WARN, "SetWindowsHookExA(WH_MOUSE_LL) failed err=%lu", GetLastError());
                        }
                    }
                    if (!kbd_hook) {
                        kbd_hook = SetWindowsHookExA(WH_KEYBOARD_LL, LowLevelKeyboardProc, hmod, 0);
                        if (!kbd_hook) {
                            OMNI_LOG_VDD(LOG_LEVEL_WARN, "SetWindowsHookExA(WH_KEYBOARD_LL) failed err=%lu", GetLastError());
                        }
                    }
                    if (mouse_hook || kbd_hook) {
                        OMNI_LOG_VDD(LOG_LEVEL_INFO, "Privacy local hardware input lock ARMED (mouse=%d kbd=%d).",
                                      mouse_hook ? 1 : 0, kbd_hook ? 1 : 0);
                    }
                } else {
                    bool had_any = (mouse_hook != nullptr || kbd_hook != nullptr);
                    if (mouse_hook) {
                        UnhookWindowsHookEx(mouse_hook);
                        mouse_hook = nullptr;
                    }
                    if (kbd_hook) {
                        UnhookWindowsHookEx(kbd_hook);
                        kbd_hook = nullptr;
                    }
                    if (had_any) {
                        OMNI_LOG_VDD(LOG_LEVEL_INFO, "Privacy local hardware input lock RELEASED.");
                    }
                }
            };

            auto destroy_list = [](std::vector<HWND>& list) {
                for (HWND h : list) {
                    if (h && IsWindow(h)) DestroyWindow(h);
                }
                list.clear();
            };

            auto sync_windows = [&]() {
                sync_hooks();
                std::vector<NativeDisplayRect> rects;
                bool req_wda = true;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    rects = desired_rects_;
                    req_wda = require_capture_exclusion_;
                }
                if (rects.empty()) {
                    destroy_list(hwnds);
                    active_rects.clear();
                    return;
                }

                // Skip destroy/recreate if exact same rectangles are already active (eliminates blink)
                if (rects.size() == hwnds.size() && rects.size() == active_rects.size()) {
                    bool same = true;
                    for (size_t i = 0; i < rects.size(); ++i) {
                        if (!hwnds[i] || !IsWindow(hwnds[i]) ||
                            rects[i].rect.left   != active_rects[i].left ||
                            rects[i].rect.top    != active_rects[i].top  ||
                            rects[i].rect.right  != active_rects[i].right ||
                            rects[i].rect.bottom != active_rects[i].bottom) {
                            same = false;
                            break;
                        }
                    }
                    if (same) {
                        for (size_t i = 0; i < hwnds.size(); ++i) {
                            int w = std::max<int>(100, active_rects[i].right - active_rects[i].left);
                            int h = std::max<int>(100, active_rects[i].bottom - active_rects[i].top);
                            SetWindowPos(hwnds[i], HWND_TOPMOST,
                                         active_rects[i].left, active_rects[i].top, w, h,
                                         SWP_NOACTIVATE | SWP_SHOWWINDOW);
                        }
                        return;
                    }
                }

                std::vector<HWND> new_hwnds;
                std::vector<RECT> new_rects;
                for (const auto& nd : rects) {
                    int w = std::max<int>(100, nd.rect.right - nd.rect.left);
                    int h = std::max<int>(100, nd.rect.bottom - nd.rect.top);
                    HWND hwnd = CreateWindowExA(
                        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
                        "OmniRDLocalPrivacyCurtainWnd",
                        "Omni_RD Privacy Lock",
                        WS_POPUP,
                        nd.rect.left, nd.rect.top, w, h,
                        nullptr, nullptr, GetModuleHandleA(nullptr), nullptr);
                    if (!hwnd) {
                        OMNI_LOG_VDD(LOG_LEVEL_WARN, "Curtain CreateWindowExA failed err=%lu", GetLastError());
                        continue;
                    }

                    SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
                    SetWindowPos(hwnd, HWND_TOPMOST, nd.rect.left, nd.rect.top, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
                    bool excluded = (pSetDisplayAffinity && pSetDisplayAffinity(hwnd, kWdaExcludeFromCapture) != FALSE);
                    if (!excluded) {
                        if (req_wda) {
                            OMNI_LOG_VDD(LOG_LEVEL_WARN, "SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE) unavailable (err=%lu); skipping overlapping privacy overlay.", GetLastError());
                            DestroyWindow(hwnd);
                            continue;
                        }
                        OMNI_LOG_VDD(LOG_LEVEL_INFO, "WDA_EXCLUDEFROMCAPTURE unavailable (err=%lu), keeping opaque curtain on non-captured physical display.", GetLastError());
                    }
                    InvalidateRect(hwnd, nullptr, TRUE);
                    new_hwnds.push_back(hwnd);
                    new_rects.push_back(nd.rect);
                }

                destroy_list(hwnds);
                hwnds.swap(new_hwnds);
                active_rects.swap(new_rects);
                OMNI_LOG_VDD(LOG_LEVEL_INFO, "LocalPrivacyCurtain synced: %zu window(s) active (tid=%lu)", hwnds.size(), GetCurrentThreadId());
            };

            sync_hooks();
            while (GetMessageA(&msg, nullptr, 0, 0) > 0) {
                if (msg.hwnd == nullptr && msg.message == kMsgSyncCurtain) {
                    sync_windows();
                    continue;
                }
                TranslateMessage(&msg);
                DispatchMessageA(&msg);
            }

            if (mouse_hook) {
                UnhookWindowsHookEx(mouse_hook);
                mouse_hook = nullptr;
            }
            if (kbd_hook) {
                UnhookWindowsHookEx(kbd_hook);
                kbd_hook = nullptr;
            }
            destroy_list(hwnds);
            active_rects.clear();
            if (hDesk) {
                CloseDesktop(hDesk);
                hDesk = nullptr;
            }
        }

        std::mutex mu_;
        std::condition_variable cv_;
        bool ready_ = false;
        std::atomic<bool> started_{false};
        std::atomic<DWORD> tid_{0};
        std::vector<NativeDisplayRect> desired_rects_;
        bool require_capture_exclusion_ = true;
        std::thread worker_;
    };

    struct AttachedMonitorArea {
        std::string device_name;
        HMONITOR hmon = nullptr;
        RECT rc_monitor{};
        RECT rc_work{};
        bool is_primary = false;
        bool is_parsec = false;
    };

    struct OpenWindowSnapshot {
        HWND hwnd = nullptr;
        size_t src_ordinal = 0;
        RECT src_work{};
        RECT win_rect{};
        bool is_maximized = false;
        bool is_minimized = false;
        WINDOWPLACEMENT wp{};
    };

    static std::vector<AttachedMonitorArea> GetAttachedMonitorAreas(bool parsec_only, bool native_only) {
        struct EnumCtx {
            std::vector<AttachedMonitorArea> out;
            bool parsec_only;
            bool native_only;
        } ctx{ {}, parsec_only, native_only };

        auto cb = [](HMONITOR hmon, HDC, LPRECT, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<EnumCtx*>(lp);
            MONITORINFOEXA mi = {};
            mi.cbSize = sizeof(mi);
            if (!GetMonitorInfoA(hmon, &mi)) return TRUE;

            bool is_parsec = false;
            DISPLAY_DEVICEA dd = {};
            dd.cb = sizeof(dd);
            for (DWORD idx = 0; EnumDisplayDevicesA(nullptr, idx, &dd, 0); ++idx) {
                if (_stricmp(dd.DeviceName, mi.szDevice) == 0) {
                    is_parsec = IsParsecDisplayDevice(dd);
                    break;
                }
            }

            if (c->parsec_only && !is_parsec) return TRUE;
            if (c->native_only && is_parsec) return TRUE;

            AttachedMonitorArea area;
            area.device_name = mi.szDevice;
            area.hmon = hmon;
            area.rc_monitor = mi.rcMonitor;
            area.rc_work = mi.rcWork;
            area.is_primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
            area.is_parsec = is_parsec;
            c->out.push_back(std::move(area));
            return TRUE;
        };
        EnumDisplayMonitors(nullptr, nullptr, cb, reinterpret_cast<LPARAM>(&ctx));

        std::sort(ctx.out.begin(), ctx.out.end(), [](const AttachedMonitorArea& a, const AttachedMonitorArea& b) {
            if (a.is_primary != b.is_primary) return a.is_primary > b.is_primary;
            if (a.rc_monitor.left != b.rc_monitor.left) return a.rc_monitor.left < b.rc_monitor.left;
            return a.rc_monitor.top < b.rc_monitor.top;
        });
        return ctx.out;
    }

    static bool ShouldMigrateWindow(HWND hwnd) {
        if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd)) return false;
        if (IsHungAppWindow(hwnd)) return false;
        if (GetWindow(hwnd, GW_OWNER) != nullptr) return false;
        LONG_PTR style = GetWindowLongPtrA(hwnd, GWL_STYLE);
        LONG_PTR ex_style = GetWindowLongPtrA(hwnd, GWL_EXSTYLE);
        if ((style & WS_CHILD) != 0) return false;
        if ((ex_style & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT)) != 0) return false;
        if ((ex_style & WS_EX_LAYERED) != 0) {
            BYTE alpha = 255;
            DWORD lwa_flags = 0;
            if (GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &lwa_flags) &&
                (lwa_flags & LWA_ALPHA) != 0 && alpha < 8) {
                return false;
            }
        }

        char cls[128] = {};
        if (GetClassNameA(hwnd, cls, sizeof(cls)) > 0) {
            static const char* const kSkipClasses[] = {
                "Progman", "WorkerW", "Shell_TrayWnd", "Shell_SecondaryTrayWnd",
                "OmniRDLocalPrivacyCurtainWnd", "OmniRDHostDashboard",
                "Windows.UI.Core.CoreWindow", "IME", "MSCTFIME UI",
                "EdgeUiInputTopWndClass", "EdgeUiInputWndClass", "NotifyIconOverflowWindow",
                "TopLevelWindowForOverflowXamlIsland", "Shell_InputSwitchTopLevelWindow",
                "Xaml_WindowedPopupClass", "ForegroundStaging",
                "ApplicationManager_DesktopShellWindow", "SearchHost",
                "DummyDWMListenerWindow", "StartMenuExperienceHost", "ShellExperienceHost"
            };
            for (const char* skip : kSkipClasses) {
                if (_stricmp(cls, skip) == 0) return false;
            }
        }

        if (!IsIconic(hwnd) &&
            (style & WS_POPUP) != 0 &&
            (style & (WS_CAPTION | WS_THICKFRAME)) == 0 &&
            GetWindowTextLengthA(hwnd) == 0) {
            return false;
        }

        // Skip cloaked UWP/virtual-desktop hidden windows cleanly via dynamic dwmapi load
        using PfnDwmGetWindowAttribute = HRESULT(WINAPI*)(HWND, DWORD, PVOID, DWORD);
        static PfnDwmGetWindowAttribute pfn_dwm = []() -> PfnDwmGetWindowAttribute {
            HMODULE mod = GetModuleHandleA("dwmapi.dll");
            if (!mod) mod = LoadLibraryA("dwmapi.dll");
            return mod ? reinterpret_cast<PfnDwmGetWindowAttribute>(GetProcAddress(mod, "DwmGetWindowAttribute")) : nullptr;
        }();
        if (pfn_dwm) {
            BOOL cloaked = FALSE;
            if (SUCCEEDED(pfn_dwm(hwnd, 14 /* DWMWA_CLOAKED */, &cloaked, sizeof(cloaked))) && cloaked) {
                return false;
            }
        }

        if (!IsIconic(hwnd)) {
            RECT r = {};
            if (!GetWindowRect(hwnd, &r) || (r.right - r.left) < 60 || (r.bottom - r.top) < 40) {
                return false;
            }
        }
        return true;
    }

    static std::vector<OpenWindowSnapshot> CaptureOpenWindowsOnMonitors(const std::vector<AttachedMonitorArea>& src_monitors) {
        std::vector<OpenWindowSnapshot> snaps;
        if (src_monitors.empty()) return snaps;

        std::thread worker([&]() {
            SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            HDESK hDesk = OpenDesktopA("Default", 0, FALSE,
                                       DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_ENUMERATE);
            if (hDesk) {
                SetThreadDesktop(hDesk);
            }

            struct EnumCtx {
                const std::vector<AttachedMonitorArea>* mons;
                std::vector<OpenWindowSnapshot>* snaps;
            } ctx{ &src_monitors, &snaps };

            auto cb = [](HWND hwnd, LPARAM lp) -> BOOL {
                auto* c = reinterpret_cast<EnumCtx*>(lp);
                if (!ShouldMigrateWindow(hwnd)) return TRUE;

                OpenWindowSnapshot s;
                s.hwnd = hwnd;
                s.is_minimized = IsIconic(hwnd) != FALSE;
                s.is_maximized = IsZoomed(hwnd) != FALSE;
                s.wp.length = sizeof(WINDOWPLACEMENT);
                if (!GetWindowPlacement(hwnd, &s.wp)) {
                    s.wp.length = 0;
                }
                if (!GetWindowRect(hwnd, &s.win_rect) && s.wp.length != 0) {
                    s.win_rect = s.wp.rcNormalPosition;
                }

                // For minimized windows, GetWindowRect is (-32000,-32000); inspect rcNormalPosition instead
                RECT ref_rect = s.win_rect;
                if (s.is_minimized && s.wp.length == sizeof(WINDOWPLACEMENT) &&
                    (s.wp.rcNormalPosition.right - s.wp.rcNormalPosition.left) >= 100 &&
                    (s.wp.rcNormalPosition.bottom - s.wp.rcNormalPosition.top) >= 80) {
                    ref_rect = s.wp.rcNormalPosition;
                }

                HMONITOR hm = MonitorFromRect(&ref_rect, MONITOR_DEFAULTTONEAREST);
                size_t ord = SIZE_MAX;
                for (size_t i = 0; i < c->mons->size(); ++i) {
                    if ((*c->mons)[i].hmon == hm) {
                        ord = i;
                        break;
                    }
                }
                if (ord == SIZE_MAX) {
                    LONG cx = (ref_rect.left + ref_rect.right) / 2;
                    LONG cy = (ref_rect.top + ref_rect.bottom) / 2;
                    for (size_t i = 0; i < c->mons->size(); ++i) {
                        const RECT& mr = (*c->mons)[i].rc_monitor;
                        if (cx >= mr.left && cx < mr.right && cy >= mr.top && cy < mr.bottom) {
                            ord = i;
                            break;
                        }
                    }
                }
                if (ord == SIZE_MAX) return TRUE;

                s.src_ordinal = ord;
                s.src_work = (*c->mons)[ord].rc_work;
                c->snaps->push_back(s);
                return TRUE;
            };
            EnumWindows(cb, reinterpret_cast<LPARAM>(&ctx));
            if (hDesk) CloseDesktop(hDesk);
        });
        if (worker.joinable()) worker.join();
        return snaps;
    }

    static void MigrateSnapshotsToMonitors(const std::vector<OpenWindowSnapshot>& snaps,
                                           const std::vector<AttachedMonitorArea>& dst_monitors,
                                           bool only_drifted = false) {
        if (snaps.empty() || dst_monitors.empty()) return;

        std::thread worker([&]() {
            SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            HDESK hDesk = OpenDesktopA("Default", 0, FALSE,
                                       DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_ENUMERATE);
            if (hDesk) {
                SetThreadDesktop(hDesk);
            }

            size_t moved_count = 0;
            for (const auto& s : snaps) {
                if (!IsWindow(s.hwnd) || IsHungAppWindow(s.hwnd)) continue;
                DWORD_PTR ping_res = 0;
                if (!SendMessageTimeoutA(s.hwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 400, &ping_res)) {
                    continue;
                }

                size_t dst_idx = omni::common::SelectTargetMonitorOrdinal(s.src_ordinal, dst_monitors.size());
                const AttachedMonitorArea& dst_mon = dst_monitors[dst_idx];
                if (only_drifted) {
                    HMONITOR cur_hm = MonitorFromWindow(s.hwnd, MONITOR_DEFAULTTONEAREST);
                    if (cur_hm == dst_mon.hmon) {
                        continue;
                    }
                }

                omni::common::DisplayWorkRect sw{ s.src_work.left, s.src_work.top, s.src_work.right, s.src_work.bottom };
                omni::common::DisplayWorkRect dw{ dst_mon.rc_work.left, dst_mon.rc_work.top, dst_mon.rc_work.right, dst_mon.rc_work.bottom };
                omni::common::DisplayWorkRect wr{ s.win_rect.left, s.win_rect.top, s.win_rect.right, s.win_rect.bottom };
                omni::common::DisplayWorkRect nr{};
                bool has_nr = (s.wp.length == sizeof(WINDOWPLACEMENT));
                if (has_nr) {
                    nr = { s.wp.rcNormalPosition.left, s.wp.rcNormalPosition.top,
                           s.wp.rcNormalPosition.right, s.wp.rcNormalPosition.bottom };
                }

                auto m = omni::common::ComputeMigratedWindowPlacement(
                    sw, dw, wr, nr, s.is_maximized, has_nr, s.is_minimized);

                if (s.is_minimized && has_nr) {
                    WINDOWPLACEMENT wp = s.wp;
                    wp.flags &= ~WPF_SETMINPOSITION;
                    wp.ptMaxPosition = { -1, -1 };
                    wp.rcNormalPosition = { m.x, m.y, m.x + m.w, m.y + m.h };
                    SetWindowPlacement(s.hwnd, &wp);
                    ++moved_count;
                    continue;
                }

                if (s.is_maximized) {
                    // Synchronously restore -> position on target monitor -> verify monitor -> re-maximize.
                    ShowWindow(s.hwnd, SW_SHOWNORMAL);
                    SetWindowPos(s.hwnd, nullptr, static_cast<int>(m.x), static_cast<int>(m.y),
                                 static_cast<int>(m.w), static_cast<int>(m.h),
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                    if (dst_mon.hmon && MonitorFromWindow(s.hwnd, MONITOR_DEFAULTTONEAREST) != dst_mon.hmon) {
                        Sleep(20);
                        SetWindowPos(s.hwnd, nullptr, static_cast<int>(m.x), static_cast<int>(m.y),
                                     static_cast<int>(m.w), static_cast<int>(m.h),
                                     SWP_NOZORDER | SWP_NOACTIVATE);
                    }
                    ShowWindow(s.hwnd, SW_SHOWMAXIMIZED);
                } else {
                    SetWindowPos(s.hwnd, nullptr, static_cast<int>(m.x), static_cast<int>(m.y),
                                 static_cast<int>(m.w), static_cast<int>(m.h),
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                }
                ++moved_count;
            }
            OMNI_LOG_VDD(LOG_LEVEL_INFO, "Migrated(%s) %zu/%zu open window(s) onto %zu target monitor(s).",
                          only_drifted ? "reconcile" : "primary", moved_count, snaps.size(), dst_monitors.size());
            if (hDesk) CloseDesktop(hDesk);
        });
        if (worker.joinable()) worker.join();
    }

public:
    // Relocates any visible non-minimized window that lands outside all currently streamed displays
    // (e.g., when clicking a taskbar item restores a window onto an un-detached physical monitor or
    // off-screen multi-monitor coordinate) onto the primary streamed monitor's work area.
    static void EnforceWindowsInsideStreamedMonitors(const std::vector<RECT>& streamed_rects) {
        if (streamed_rects.empty()) return;
        // Skip while primary mouse button is held down so interactive cross-edge dragging is never interrupted.
        if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) return;

        std::vector<omni::common::DisplayWorkRect> allowed;
        std::vector<HMONITOR> allowed_hmons;
        allowed.reserve(streamed_rects.size());
        allowed_hmons.reserve(streamed_rects.size());
        for (const auto& r : streamed_rects) {
            allowed.push_back({ r.left, r.top, r.right, r.bottom });
            if (HMONITOR hm = MonitorFromRect(&r, MONITOR_DEFAULTTONULL)) {
                allowed_hmons.push_back(hm);
            }
        }

        // Resolve work area of Stream 0 cleanly
        POINT dst_pt = {
            (streamed_rects[0].left + streamed_rects[0].right) / 2,
            (streamed_rects[0].top + streamed_rects[0].bottom) / 2
        };
        HMONITOR dst_hm = MonitorFromPoint(dst_pt, MONITOR_DEFAULTTONEAREST);
        RECT dst_work_rc = streamed_rects[0];
        if (dst_hm) {
            MONITORINFO mi = { sizeof(mi) };
            if (GetMonitorInfoA(dst_hm, &mi)) {
                dst_work_rc = mi.rcWork;
            }
        }
        omni::common::DisplayWorkRect dst_work{
            dst_work_rc.left, dst_work_rc.top, dst_work_rc.right, dst_work_rc.bottom
        };

        static std::mutex s_guard_mtx;
        static omni::common::OffstreamWindowRetryTracker s_retry_tracker;
        const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();

        std::thread worker([&]() {
            SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            HDESK hDesk = OpenDesktopA("Default", 0, FALSE,
                                       DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_ENUMERATE);
            if (hDesk) {
                SetThreadDesktop(hDesk);
            }

            struct Ctx {
                const std::vector<omni::common::DisplayWorkRect>* allowed;
                const std::vector<HMONITOR>* allowed_hmons;
                omni::common::DisplayWorkRect dst_work;
                HMONITOR dst_hm;
                int64_t now_ms;
                size_t moved = 0;
            } ctx{ &allowed, &allowed_hmons, dst_work, dst_hm, now_ms, 0 };

            auto cb = [](HWND hwnd, LPARAM lp) -> BOOL {
                auto* c = reinterpret_cast<Ctx*>(lp);
                if (!ShouldMigrateWindow(hwnd)) return TRUE;
                if (IsIconic(hwnd)) return TRUE;

                if (!c->allowed_hmons->empty()) {
                    HMONITOR win_hm = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL);
                    if (win_hm) {
                        for (HMONITOR shm : *c->allowed_hmons) {
                            if (shm == win_hm) return TRUE;
                        }
                    }
                }

                RECT wr = {};
                if (!GetWindowRect(hwnd, &wr)) return TRUE;
                omni::common::DisplayWorkRect dwr{ wr.left, wr.top, wr.right, wr.bottom };
                if (omni::common::IsWindowVisibleOnAnyStreamedMonitor(dwr, c->allowed->data(), c->allowed->size())) {
                    return TRUE;
                }

                {
                    std::lock_guard<std::mutex> glk(s_guard_mtx);
                    if (!s_retry_tracker.TryAcquire(reinterpret_cast<uintptr_t>(hwnd), c->now_ms)) {
                        return TRUE;
                    }
                }

                DWORD_PTR ping = 0;
                if (!SendMessageTimeoutA(hwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 80, &ping)) {
                    return TRUE;
                }

                bool was_max = IsZoomed(hwnd) != FALSE;
                auto target = omni::common::SnapOffstreamWindowToWorkRect(dwr, c->dst_work);
                if (was_max) {
                    ShowWindow(hwnd, SW_SHOWNORMAL);
                    SetWindowPos(hwnd, nullptr, static_cast<int>(target.x), static_cast<int>(target.y),
                                 static_cast<int>(target.w), static_cast<int>(target.h),
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                    if (c->dst_hm && MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) != c->dst_hm) {
                        Sleep(15);
                        SetWindowPos(hwnd, nullptr, static_cast<int>(target.x), static_cast<int>(target.y),
                                     static_cast<int>(target.w), static_cast<int>(target.h),
                                     SWP_NOZORDER | SWP_NOACTIVATE);
                    }
                    ShowWindow(hwnd, SW_SHOWMAXIMIZED);
                } else {
                    SetWindowPos(hwnd, nullptr, static_cast<int>(target.x), static_cast<int>(target.y),
                                 static_cast<int>(target.w), static_cast<int>(target.h),
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                }
                c->moved++;
                return TRUE;
            };

            EnumWindows(cb, reinterpret_cast<LPARAM>(&ctx));
            if (ctx.moved > 0) {
                OMNI_LOG_VDD(LOG_LEVEL_INFO, "Relocated %zu off-stream window(s) onto active streamed display (%ld,%ld-%ld,%ld).",
                              ctx.moved, dst_work.left, dst_work.top, dst_work.right, dst_work.bottom);
            }
            if (hDesk) CloseDesktop(hDesk);
        });
        if (worker.joinable()) worker.join();
    }

private:
    void ConsumeFreshPreHandoverIfNeededLocked() {
        auto age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - pre_handover_tp_).count();
        if (age_ms < 0 || age_ms > 30000) {
            pre_handover_specs_.clear();
            pre_handover_snaps_.clear();
            return;
        }
        if (!pre_handover_specs_.empty()) {
            saved_virtual_specs_ = pre_handover_specs_;
            if (saved_virtual_specs_[0].dpi >= 96) {
                saved_primary_dpi_ = saved_virtual_specs_[0].dpi;
            }
            pre_handover_specs_.clear();
        }
        if (!pre_handover_snaps_.empty()) {
            saved_pre_detach_snaps_ = pre_handover_snaps_;
            pre_handover_snaps_.clear();
        }
    }

    void ScheduleDelayedVirtualSettleLocked(const std::vector<NativeDisplayRect>& specs,
                                            const std::vector<OpenWindowSnapshot>& snaps) {
        if (specs.empty() && snaps.empty()) return;
        uint64_t gen = ++settle_generation_;
        auto specs_copy = specs;
        auto snaps_copy = snaps;
        std::thread([this, gen, specs_copy, snaps_copy]() {
            for (int i = 0; i < 12; ++i) {
                if (settle_generation_.load(std::memory_order_acquire) != gen ||
                    !physical_displays_detached_.load(std::memory_order_acquire)) {
                    return;
                }
                std::this_thread::sleep_for(150ms);
            }
            if (settle_generation_.load(std::memory_order_acquire) != gen ||
                !physical_displays_detached_.load(std::memory_order_acquire)) {
                return;
            }
            auto cur_virtual = GetAttachedMonitorAreas(true, false);
            if (cur_virtual.empty()) {
                cur_virtual = GetAttachedMonitorAreas(false, false);
            }
            if (cur_virtual.empty()) return;
            if (!specs_copy.empty()) {
                ApplyMonitorTaskbarDimensions(cur_virtual, specs_copy);
                cur_virtual = GetAttachedMonitorAreas(true, false);
                if (cur_virtual.empty()) cur_virtual = GetAttachedMonitorAreas(false, false);
            }
            if (!snaps_copy.empty() && !cur_virtual.empty()) {
                MigrateSnapshotsToMonitors(snaps_copy, cur_virtual, true);
            }
        }).detach();
    }

    bool DetachPhysicalDisplaysLocked(int width, int height, int hz, int target_parsec_count) {
        std::vector<std::string> parsec_devs = FindAllParsecDisplayNames(false, true);
        if (parsec_devs.empty()) {
            parsec_devs = FindAllParsecDisplayNames(false, false);
        }
        if (target_parsec_count >= 0 && static_cast<int>(parsec_devs.size()) > target_parsec_count) {
            parsec_devs.resize(static_cast<size_t>(target_parsec_count));
        }
        if (parsec_devs.empty()) {
            return false;
        }

        // Consume any fresh pre-handover RDP/session snapshot captured before tscon tore down RDP monitors
        ConsumeFreshPreHandoverIfNeededLocked();

        // Capture open windows, per-monitor geometry, DPI & taskbar dimensions BEFORE detaching physical displays
        auto pre_native_monitors = GetAttachedMonitorAreas(false, true);
        std::vector<NativeDisplayRect> captured_specs;
        if (!pre_native_monitors.empty()) {
            CaptureMonitorTaskbarGeometry(pre_native_monitors, captured_specs);
            if (!captured_specs.empty() && captured_specs[0].dpi >= 96 && saved_virtual_specs_.empty()) {
                saved_primary_dpi_ = captured_specs[0].dpi;
            }
        }
        auto pre_snaps = !saved_pre_detach_snaps_.empty()
            ? saved_pre_detach_snaps_
            : CaptureOpenWindowsOnMonitors(pre_native_monitors);
        if (!pre_snaps.empty()) {
            saved_pre_detach_snaps_ = pre_snaps;
        }

        auto native_rects = FindNativeAttachedDisplayRects();
        if (native_rects.empty()) {
            if (saved_virtual_specs_.empty() && !saved_physical_displays_.empty()) {
                saved_virtual_specs_ = saved_physical_displays_;
            }
            const auto* spec_ptr = !saved_virtual_specs_.empty() ? &saved_virtual_specs_ : nullptr;
            EnsureExtendedDesktopLayout(width, height, hz, target_parsec_count, true, saved_primary_dpi_, spec_ptr);
            auto dst_virtual = GetAttachedMonitorAreas(true, false);
            if (dst_virtual.empty()) dst_virtual = GetAttachedMonitorAreas(false, false);
            if (!dst_virtual.empty() && spec_ptr) {
                ApplyMonitorTaskbarDimensions(dst_virtual, *spec_ptr);
                std::this_thread::sleep_for(120ms);
                dst_virtual = GetAttachedMonitorAreas(true, false);
                if (dst_virtual.empty()) dst_virtual = GetAttachedMonitorAreas(false, false);
            }
            if (!pre_snaps.empty() && !dst_virtual.empty()) {
                MigrateSnapshotsToMonitors(pre_snaps, dst_virtual, false);
            }
            local_curtain_.Clear();
            physical_displays_detached_.store(true, std::memory_order_release);
            if (spec_ptr) {
                ScheduleDelayedVirtualSettleLocked(*spec_ptr, pre_snaps);
            }
            return true;
        }

        if (saved_physical_displays_.empty()) {
            saved_physical_displays_ = !captured_specs.empty() ? captured_specs : native_rects;
        }
        if (saved_virtual_specs_.empty()) {
            saved_virtual_specs_ = !captured_specs.empty() ? captured_specs : saved_physical_displays_;
        }
        SavePhysicalSnapshotToRegistryLocked();

        // Attach Parsec displays first (matching monitor resolutions, taskbar sizes & DPI) and promote Parsec 0 to Primary at (0,0) before detaching native displays
        EnsureExtendedDesktopLayout(width, height, hz, target_parsec_count, true, saved_primary_dpi_, &saved_virtual_specs_);
        std::this_thread::sleep_for(250ms);

        for (const auto& spd : saved_physical_displays_) {
            DEVMODEA off_dm = {};
            off_dm.dmSize = sizeof(off_dm);
            off_dm.dmPelsWidth = 0;
            off_dm.dmPelsHeight = 0;
            off_dm.dmPosition.x = 0;
            off_dm.dmPosition.y = 0;
            off_dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT;
            LONG rc = ChangeDisplaySettingsExA(spd.device_name.c_str(), &off_dm, nullptr,
                                               CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
            OMNI_LOG_VDD(LOG_LEVEL_INFO, "Detach native display '%s' ChangeDisplaySettingsExA rc=%ld",
                          spd.device_name.c_str(), rc);
        }
        LONG commit_rc = ChangeDisplaySettingsExA(nullptr, nullptr, nullptr, 0, nullptr);
        OMNI_LOG_VDD(LOG_LEVEL_INFO, "Commit detach native displays ChangeDisplaySettingsExA(NULL) rc=%ld", commit_rc);
        std::this_thread::sleep_for(250ms);

        auto all_parsec_devs = FindAllParsecDisplayNames(false, true);
        auto is_parsec_gdi = [&](const wchar_t* gdi_name) -> bool {
            if (!gdi_name || !gdi_name[0]) return false;
            char narrow[64] = {};
            WideCharToMultiByte(CP_ACP, 0, gdi_name, -1, narrow, sizeof(narrow), nullptr, nullptr);
            for (const auto& pd : all_parsec_devs) {
                if (_stricmp(narrow, pd.c_str()) == 0) return true;
            }
            for (const auto& pd : parsec_devs) {
                if (_stricmp(narrow, pd.c_str()) == 0) return true;
            }
            return false;
        };

        auto remaining_native = FindNativeAttachedDisplayRects();
        if (!remaining_native.empty()) {
            // Try WDDM CCD on QDC_ONLY_ACTIVE_PATHS first (avoids duplicate clone/candidate paths)
            UINT32 num_paths = 0, num_modes = 0;
            if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &num_paths, &num_modes) == ERROR_SUCCESS && num_paths > 0) {
                std::vector<DISPLAYCONFIG_PATH_INFO> paths(num_paths);
                std::vector<DISPLAYCONFIG_MODE_INFO> modes(num_modes);
                if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &num_paths, paths.data(), &num_modes, modes.data(), nullptr) == ERROR_SUCCESS) {
                    paths.resize(num_paths);
                    bool saw_parsec_path = false;
                    for (auto& p : paths) {
                        DISPLAYCONFIG_SOURCE_DEVICE_NAME src_name = {};
                        src_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                        src_name.header.size = sizeof(src_name);
                        src_name.header.adapterId = p.sourceInfo.adapterId;
                        src_name.header.id = p.sourceInfo.id;
                        if (DisplayConfigGetDeviceInfo(&src_name.header) == ERROR_SUCCESS &&
                            is_parsec_gdi(src_name.viewGdiDeviceName)) {
                            saw_parsec_path = true;
                        } else {
                            p.flags &= ~DISPLAYCONFIG_PATH_ACTIVE;
                        }
                    }
                    if (saw_parsec_path) {
                        LONG ccd_rc = SetDisplayConfig(num_paths, paths.data(), num_modes, modes.data(),
                                                       SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES);
                        OMNI_LOG_VDD(LOG_LEVEL_INFO, "WDDM CCD QDC_ONLY_ACTIVE_PATHS(virtual-only) rc=%ld", ccd_rc);
                        std::this_thread::sleep_for(250ms);
                    }
                }
            }
            remaining_native = FindNativeAttachedDisplayRects();
        }

        if (!remaining_native.empty() &&
            static_cast<int>(FindAllParsecDisplayNames(true).size()) < static_cast<int>(parsec_devs.size())) {
            // Fallback to QDC_ALL_PATHS only when some Parsec displays are still not attached
            UINT32 num_paths = 0, num_modes = 0;
            if (GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &num_paths, &num_modes) == ERROR_SUCCESS && num_paths > 0) {
                std::vector<DISPLAYCONFIG_PATH_INFO> paths(num_paths);
                std::vector<DISPLAYCONFIG_MODE_INFO> modes(num_modes);
                if (QueryDisplayConfig(QDC_ALL_PATHS, &num_paths, paths.data(), &num_modes, modes.data(), nullptr) == ERROR_SUCCESS) {
                    paths.resize(num_paths);
                    std::vector<std::string> claimed_parsec_sources;
                    bool saw_parsec_path = false;
                    for (auto& p : paths) {
                        DISPLAYCONFIG_SOURCE_DEVICE_NAME src_name = {};
                        src_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                        src_name.header.size = sizeof(src_name);
                        src_name.header.adapterId = p.sourceInfo.adapterId;
                        src_name.header.id = p.sourceInfo.id;
                        if ((p.flags & DISPLAYCONFIG_PATH_ACTIVE) || p.targetInfo.targetAvailable) {
                            if (DisplayConfigGetDeviceInfo(&src_name.header) == ERROR_SUCCESS &&
                                is_parsec_gdi(src_name.viewGdiDeviceName)) {
                                char narrow[64] = {};
                                WideCharToMultiByte(CP_ACP, 0, src_name.viewGdiDeviceName, -1, narrow, sizeof(narrow), nullptr, nullptr);
                                bool already = false;
                                for (const auto& c : claimed_parsec_sources) {
                                    if (_stricmp(c.c_str(), narrow) == 0) { already = true; break; }
                                }
                                if (!already) {
                                    p.flags |= DISPLAYCONFIG_PATH_ACTIVE;
                                    claimed_parsec_sources.emplace_back(narrow);
                                    saw_parsec_path = true;
                                    continue;
                                }
                            }
                        }
                        p.flags &= ~DISPLAYCONFIG_PATH_ACTIVE;
                    }
                    if (saw_parsec_path) {
                        LONG ccd_rc = SetDisplayConfig(num_paths, paths.data(), num_modes, modes.data(),
                                                       SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES);
                        OMNI_LOG_VDD(LOG_LEVEL_INFO, "WDDM CCD QDC_ALL_PATHS(virtual-only) rc=%ld", ccd_rc);
                        std::this_thread::sleep_for(250ms);
                    }
                }
            }
            remaining_native = FindNativeAttachedDisplayRects();
        }

        // Verify all target Parsec Virtual Displays remain attached and have non-overlapping coordinates
        // (prevents Windows/Hyper-V from silently cloning displays after failed SetDisplayConfig/detach).
        {
            std::vector<RECT> parsec_rects;
            bool layout_broken = false;
            for (const auto& pdev : parsec_devs) {
                DEVMODEA pdm = {};
                pdm.dmSize = sizeof(pdm);
                if (!EnumDisplaySettingsA(pdev.c_str(), ENUM_CURRENT_SETTINGS, &pdm) ||
                    pdm.dmPelsWidth < 640 || pdm.dmPelsHeight < 480) {
                    layout_broken = true;
                    break;
                }
                RECT pr = {
                    pdm.dmPosition.x,
                    pdm.dmPosition.y,
                    pdm.dmPosition.x + static_cast<LONG>(pdm.dmPelsWidth),
                    pdm.dmPosition.y + static_cast<LONG>(pdm.dmPelsHeight)
                };
                for (const auto& prev_pr : parsec_rects) {
                    if (DoRectsIntersect(prev_pr, pr)) {
                        layout_broken = true;
                        break;
                    }
                }
                for (const auto& nr : remaining_native) {
                    if (DoRectsIntersect(nr.rect, pr)) {
                        layout_broken = true;
                        break;
                    }
                }
                if (layout_broken) break;
                parsec_rects.push_back(pr);
            }
            if (layout_broken) {
                OMNI_LOG_VDD(LOG_LEVEL_WARN, "Detected missing/overlapping Parsec display coordinates after detach attempt; repairing extended non-overlapping layout...");
                EnsureExtendedDesktopLayout(width, height, hz, target_parsec_count, true, saved_primary_dpi_, &saved_virtual_specs_);
                std::this_thread::sleep_for(200ms);
                remaining_native = FindNativeAttachedDisplayRects();
            }
        }

        // Wait until all requested Parsec Virtual Displays appear in EnumDisplayMonitors before restoring taskbars or moving windows
        // so Monitor 1 apps are never collapsed onto Monitor 0 while Monitor 1 is still PnP-attaching.
        const size_t expected_virtual = std::max<size_t>(1, parsec_devs.size());
        auto dst_virtual = GetAttachedMonitorAreas(true, false);
        for (int wait_i = 0; wait_i < 12 && dst_virtual.size() < expected_virtual; ++wait_i) {
            std::this_thread::sleep_for(150ms);
            dst_virtual = GetAttachedMonitorAreas(true, false);
        }
        if (dst_virtual.empty()) {
            dst_virtual = GetAttachedMonitorAreas(false, false);
        }

        const auto& tb_specs = !saved_virtual_specs_.empty() ? saved_virtual_specs_ : saved_physical_displays_;

        // Re-sync per-monitor DPI & carry over captured taskbar dimensions before migrating open windows
        if (!dst_virtual.empty() && !tb_specs.empty()) {
            SyncVirtualDisplaysDpiScalesLocked(tb_specs, saved_primary_dpi_);
            dst_virtual = GetAttachedMonitorAreas(true, false);
            if (dst_virtual.empty()) dst_virtual = GetAttachedMonitorAreas(false, false);
            ApplyMonitorTaskbarDimensions(dst_virtual, tb_specs);
            std::this_thread::sleep_for(120ms);
            auto refreshed_virtual = GetAttachedMonitorAreas(true, false);
            if (!refreshed_virtual.empty()) {
                dst_virtual = std::move(refreshed_virtual);
            }
        }

        // Move open Host windows to matching Virtual Monitor(s), then run a settle reconcile pass
        // after Explorer finishes processing WM_DISPLAYCHANGE so secondary-monitor apps stay pinned.
        if (!pre_snaps.empty() && !dst_virtual.empty()) {
            MigrateSnapshotsToMonitors(pre_snaps, dst_virtual, false);
            std::this_thread::sleep_for(650ms);
            if (!tb_specs.empty()) {
                auto final_virtual = GetAttachedMonitorAreas(true, false);
                if (!final_virtual.empty()) {
                    dst_virtual = std::move(final_virtual);
                }
                ApplyMonitorTaskbarDimensions(dst_virtual, tb_specs);
                final_virtual = GetAttachedMonitorAreas(true, false);
                if (!final_virtual.empty()) {
                    dst_virtual = std::move(final_virtual);
                }
            }
            MigrateSnapshotsToMonitors(pre_snaps, dst_virtual, true);
        }

        if (remaining_native.empty()) {
            local_curtain_.Clear();
            physical_displays_detached_.store(true, std::memory_order_release);
            ScheduleDelayedVirtualSettleLocked(tb_specs, pre_snaps);
            OMNI_LOG_VDD(LOG_LEVEL_INFO, "Physical Host displays detached cleanly; running in pure Parsec Virtual-Only mode.");
            return true;
        }

        // Hypervisor / console adapters (such as Microsoft Hyper-V Video) often refuse OS-level detach;
        // shield any non-overlapping local outputs with a capture-excluded, input-transparent privacy curtain
        // while HostStreamPipeline streams exclusively from Parsec Virtual Displays to the Client.
        ApplyPrivacyCurtainForNativeRectsLocked(remaining_native);
        physical_displays_detached_.store(true, std::memory_order_release);
        ScheduleDelayedVirtualSettleLocked(tb_specs, pre_snaps);
        OMNI_LOG_VDD(LOG_LEVEL_WARN, "Host display adapter kept %zu native output(s) attached; activated local privacy curtain and streaming ONLY Parsec Virtual Displays.",
                      remaining_native.size());
        return true;
    }

    static uint32_t QueryMonitorEffectiveDpi(HMONITOR hmon) {
        if (!hmon) return 96;
        using PfnGetDpiForMonitor = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        static PfnGetDpiForMonitor pfn_dpi = []() -> PfnGetDpiForMonitor {
            HMODULE mod = LoadLibraryA("shcore.dll");
            return mod ? reinterpret_cast<PfnGetDpiForMonitor>(GetProcAddress(mod, "GetDpiForMonitor")) : nullptr;
        }();
        if (pfn_dpi) {
            UINT dx = 96, dy = 96;
            if (SUCCEEDED(pfn_dpi(hmon, 0 /* MDT_EFFECTIVE_DPI */, &dx, &dy)) && dx >= 96) {
                return static_cast<uint32_t>(dx);
            }
        }
        HDC hdc = GetDC(nullptr);
        uint32_t sys_dpi = hdc ? static_cast<uint32_t>(GetDeviceCaps(hdc, LOGPIXELSX)) : 96;
        if (hdc) ReleaseDC(nullptr, hdc);
        return (sys_dpi >= 96) ? sys_dpi : 96;
    }

    static void CaptureMonitorTaskbarGeometry(const std::vector<AttachedMonitorArea>& monitors,
                                            std::vector<NativeDisplayRect>& specs) {
        specs.clear();
        if (monitors.empty()) return;
        specs.reserve(monitors.size());

        struct TrayMatch {
            bool found = false;
            omni::common::DisplayWorkRect rect{};
        };
        std::vector<TrayMatch> trays(monitors.size());

        std::thread worker([&]() {
            SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            HDESK hDesk = OpenDesktopA("Default", 0, FALSE,
                                       DESKTOP_READOBJECTS | DESKTOP_ENUMERATE);
            if (hDesk) SetThreadDesktop(hDesk);

            struct Ctx {
                const std::vector<AttachedMonitorArea>* mons;
                std::vector<TrayMatch>* trays;
            } ctx{ &monitors, &trays };

            auto cb = [](HWND hwnd, LPARAM lp) -> BOOL {
                auto* c = reinterpret_cast<Ctx*>(lp);
                char cls[64] = {};
                if (!GetClassNameA(hwnd, cls, sizeof(cls))) return TRUE;
                if (_stricmp(cls, "Shell_TrayWnd") != 0 && _stricmp(cls, "Shell_SecondaryTrayWnd") != 0) {
                    return TRUE;
                }
                RECT tr = {};
                if (!GetWindowRect(hwnd, &tr) || tr.right <= tr.left || tr.bottom <= tr.top) {
                    return TRUE;
                }
                HMONITOR hm = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                size_t matched_idx = SIZE_MAX;
                for (size_t i = 0; i < c->mons->size(); ++i) {
                    if ((*c->mons)[i].hmon == hm) {
                        matched_idx = i;
                        break;
                    }
                }
                if (matched_idx == SIZE_MAX) {
                    std::vector<omni::common::DisplayWorkRect> mrects;
                    mrects.reserve(c->mons->size());
                    for (const auto& m : *c->mons) {
                        mrects.push_back({ m.rc_monitor.left, m.rc_monitor.top, m.rc_monitor.right, m.rc_monitor.bottom });
                    }
                    omni::common::DisplayWorkRect tr_d{ tr.left, tr.top, tr.right, tr.bottom };
                    matched_idx = omni::common::FindBestMonitorIndexForTrayRect(tr_d, mrects.data(), mrects.size());
                }
                if (matched_idx != SIZE_MAX && matched_idx < c->trays->size()) {
                    (*c->trays)[matched_idx].found = true;
                    (*c->trays)[matched_idx].rect = { tr.left, tr.top, tr.right, tr.bottom };
                }
                return TRUE;
            };
            EnumWindows(cb, reinterpret_cast<LPARAM>(&ctx));
            if (hDesk) CloseDesktop(hDesk);
        });
        if (worker.joinable()) worker.join();

        for (size_t i = 0; i < monitors.size(); ++i) {
            const auto& m = monitors[i];
            NativeDisplayRect nd;
            nd.device_name = m.device_name;
            nd.rect = m.rc_monitor;
            nd.is_primary = m.is_primary;
            DEVMODEA dm = {};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsA(m.device_name.c_str(), ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 0) {
                nd.hz = dm.dmDisplayFrequency;
            }
            nd.dpi = QueryMonitorEffectiveDpi(m.hmon);
            omni::common::DisplayWorkRect mon_r{ m.rc_monitor.left, m.rc_monitor.top, m.rc_monitor.right, m.rc_monitor.bottom };
            omni::common::DisplayWorkRect wrk_r{ m.rc_work.left, m.rc_work.top, m.rc_work.right, m.rc_work.bottom };
            omni::common::DetectTaskbarEdgeAndThickness(
                mon_r, wrk_r, trays[i].found ? &trays[i].rect : nullptr,
                nd.taskbar_edge, nd.taskbar_thickness);
            specs.push_back(nd);
            OMNI_LOG_VDD(LOG_LEVEL_INFO,
                          "Captured Host Monitor[%zu] '%s': %ldx%ld@%lu dpi=%u taskbar=(edge=%u, thick=%ldpx)",
                          i, nd.device_name.c_str(),
                          nd.rect.right - nd.rect.left, nd.rect.bottom - nd.rect.top,
                          nd.hz, nd.dpi, nd.taskbar_edge, nd.taskbar_thickness);
        }
    }

    static void ApplyMonitorTaskbarDimensions(const std::vector<AttachedMonitorArea>& dst_monitors,
                                            const std::vector<NativeDisplayRect>& src_specs) {
        if (dst_monitors.empty() || src_specs.empty()) return;
        bool any_tb = false;
        for (const auto& sp : src_specs) {
            if (sp.taskbar_thickness > 0) { any_tb = true; break; }
        }
        if (!any_tb) return;

        std::thread worker([&]() {
            SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            HDESK hDesk = OpenDesktopA("Default", 0, FALSE,
                                       DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_ENUMERATE);
            if (hDesk) SetThreadDesktop(hDesk);

            struct FoundTray {
                HWND hwnd = nullptr;
                size_t mon_idx = 0;
            };
            std::vector<FoundTray> found_trays;
            auto scan_trays = [&]() {
                found_trays.clear();
                struct Ctx {
                    const std::vector<AttachedMonitorArea>* mons;
                    std::vector<FoundTray>* out;
                } ctx{ &dst_monitors, &found_trays };
                auto cb = [](HWND hwnd, LPARAM lp) -> BOOL {
                    auto* c = reinterpret_cast<Ctx*>(lp);
                    char cls[64] = {};
                    if (!GetClassNameA(hwnd, cls, sizeof(cls))) return TRUE;
                    bool is_pri = (_stricmp(cls, "Shell_TrayWnd") == 0);
                    bool is_sec = (_stricmp(cls, "Shell_SecondaryTrayWnd") == 0);
                    if (!is_pri && !is_sec) return TRUE;
                    if (is_pri) {
                        c->out->push_back({ hwnd, 0 });
                        return TRUE;
                    }
                    HMONITOR hm = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                    size_t matched_idx = SIZE_MAX;
                    for (size_t i = 0; i < c->mons->size(); ++i) {
                        if ((*c->mons)[i].hmon == hm) {
                            matched_idx = i;
                            break;
                        }
                    }
                    if (matched_idx == SIZE_MAX) {
                        RECT tr = {};
                        if (GetWindowRect(hwnd, &tr) && tr.right > tr.left && tr.bottom > tr.top) {
                            std::vector<omni::common::DisplayWorkRect> mrects;
                            mrects.reserve(c->mons->size());
                            for (const auto& m : *c->mons) {
                                mrects.push_back({ m.rc_monitor.left, m.rc_monitor.top, m.rc_monitor.right, m.rc_monitor.bottom });
                            }
                            omni::common::DisplayWorkRect tr_d{ tr.left, tr.top, tr.right, tr.bottom };
                            matched_idx = omni::common::FindBestMonitorIndexForTrayRect(tr_d, mrects.data(), mrects.size());
                        }
                    }
                    if (matched_idx != SIZE_MAX) {
                        c->out->push_back({ hwnd, matched_idx });
                    }
                    return TRUE;
                };
                EnumWindows(cb, reinterpret_cast<LPARAM>(&ctx));
            };

            for (int attempt = 0; attempt < 16; ++attempt) {
                scan_trays();
                if (found_trays.size() >= dst_monitors.size()) break;
                std::this_thread::sleep_for(150ms);
            }

            size_t updated = 0;
            auto apply_tray_rect = [&](HWND tray_hwnd, const omni::common::DisplayWorkRect& target) -> bool {
                auto matches_target = [&](const RECT& r) -> bool {
                    return std::abs(r.left - target.left) <= 2 &&
                           std::abs(r.top - target.top) <= 2 &&
                           std::abs(r.right - target.right) <= 2 &&
                           std::abs(r.bottom - target.bottom) <= 2;
                };
                RECT cur = {};
                if (GetWindowRect(tray_hwnd, &cur) && matches_target(cur)) {
                    return false;
                }
                for (int pass = 0; pass < 2; ++pass) {
                    DWORD_PTR msg_res = 0;
                    SendMessageTimeoutA(tray_hwnd, WM_ENTERSIZEMOVE, 0, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 150, &msg_res);
                    SetWindowPos(tray_hwnd, nullptr,
                                 static_cast<int>(target.left), static_cast<int>(target.top),
                                 static_cast<int>(target.right - target.left),
                                 static_cast<int>(target.bottom - target.top),
                                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
                    SendMessageTimeoutA(tray_hwnd, WM_EXITSIZEMOVE, 0, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 150, &msg_res);
                    std::this_thread::sleep_for(90ms);
                    RECT after = {};
                    if (GetWindowRect(tray_hwnd, &after) && matches_target(after)) {
                        return true;
                    }
                }
                return true;
            };

            for (const auto& ft : found_trays) {
                if (!IsWindow(ft.hwnd)) continue;
                size_t sp_idx = std::min(ft.mon_idx, src_specs.size() - 1);
                const auto& sp = src_specs[sp_idx];
                if (sp.taskbar_thickness <= 0) continue;

                const auto& dm = dst_monitors[ft.mon_idx];
                omni::common::DisplayWorkRect dst_r{ dm.rc_monitor.left, dm.rc_monitor.top, dm.rc_monitor.right, dm.rc_monitor.bottom };
                auto target = omni::common::ComputeTargetTaskbarRect(
                    dst_r,
                    sp.taskbar_edge,
                    sp.taskbar_thickness,
                    sp.rect.right - sp.rect.left,
                    sp.rect.bottom - sp.rect.top);
                if (target.right <= target.left || target.bottom <= target.top) continue;

                if (apply_tray_rect(ft.hwnd, target)) {
                    ++updated;
                    RECT final_rc = {};
                    if (GetWindowRect(ft.hwnd, &final_rc)) {
                        OMNI_LOG_VDD(LOG_LEVEL_INFO,
                                      "Taskbar[%zu] synced: target=(%ld,%ld-%ld,%ld) actual=(%ld,%ld-%ld,%ld)",
                                      ft.mon_idx, target.left, target.top, target.right, target.bottom,
                                      final_rc.left, final_rc.top, final_rc.right, final_rc.bottom);
                    }
                }
            }
            if (updated > 0) {
                OMNI_LOG_VDD(LOG_LEVEL_INFO, "Synced taskbar dimensions on %zu monitor(s) to match Host layout.", updated);
            }
            if (hDesk) CloseDesktop(hDesk);
        });
        if (worker.joinable()) worker.join();
    }

    static void SyncVirtualDisplaysDpiScaleLocked(uint32_t target_dpi) {
        std::vector<NativeDisplayRect> empty_specs;
        SyncVirtualDisplaysDpiScalesLocked(empty_specs, target_dpi);
    }

    static void SyncVirtualDisplaysDpiScalesLocked(const std::vector<NativeDisplayRect>& target_specs,
                                                   uint32_t fallback_dpi) {
        auto virtual_areas = GetAttachedMonitorAreas(true, false);
        if (virtual_areas.empty()) return;

        struct DpiGetPkt {
            DISPLAYCONFIG_DEVICE_INFO_HEADER header;
            int32_t minScaleRel;
            int32_t curScaleRel;
            int32_t maxScaleRel;
        };
        struct DpiSetPkt {
            DISPLAYCONFIG_DEVICE_INFO_HEADER header;
            int32_t scaleRel;
        };

        UINT32 num_paths = 0, num_modes = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &num_paths, &num_modes) != ERROR_SUCCESS || num_paths == 0) {
            return;
        }
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(num_paths);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(num_modes);
        if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &num_paths, paths.data(), &num_modes, modes.data(), nullptr) != ERROR_SUCCESS) {
            return;
        }
        paths.resize(num_paths);

        for (const auto& p : paths) {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME src_name = {};
            src_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            src_name.header.size = sizeof(src_name);
            src_name.header.adapterId = p.sourceInfo.adapterId;
            src_name.header.id = p.sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&src_name.header) != ERROR_SUCCESS) continue;

            char narrow[64] = {};
            WideCharToMultiByte(CP_ACP, 0, src_name.viewGdiDeviceName, -1, narrow, sizeof(narrow), nullptr, nullptr);

            HMONITOR match_hmon = nullptr;
            size_t match_ord = 0;
            for (size_t i = 0; i < virtual_areas.size(); ++i) {
                if (_stricmp(narrow, virtual_areas[i].device_name.c_str()) == 0) {
                    match_hmon = virtual_areas[i].hmon;
                    match_ord = i;
                    break;
                }
            }
            if (!match_hmon) continue;

            uint32_t target_dpi = fallback_dpi;
            if (!target_specs.empty()) {
                size_t sp_idx = std::min(match_ord, target_specs.size() - 1);
                if (target_specs[sp_idx].dpi >= 96) {
                    target_dpi = target_specs[sp_idx].dpi;
                }
            }
            if (target_dpi < 96) continue;

            DpiGetPkt get_dpi = {};
            get_dpi.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(-3); // GET_DPI_SCALE
            get_dpi.header.size = sizeof(get_dpi);
            get_dpi.header.adapterId = p.sourceInfo.adapterId;
            get_dpi.header.id = p.sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&get_dpi.header) != ERROR_SUCCESS) continue;

            uint32_t cur_dpi = QueryMonitorEffectiveDpi(match_hmon);
            int32_t desired_rel = omni::common::ComputeTargetDpiScaleRel(
                target_dpi, cur_dpi, get_dpi.curScaleRel, get_dpi.minScaleRel, get_dpi.maxScaleRel);
            if (desired_rel != get_dpi.curScaleRel) {
                DpiSetPkt set_dpi = {};
                set_dpi.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(-4); // SET_DPI_SCALE
                set_dpi.header.size = sizeof(set_dpi);
                set_dpi.header.adapterId = p.sourceInfo.adapterId;
                set_dpi.header.id = p.sourceInfo.id;
                set_dpi.scaleRel = desired_rel;
                LONG rc = DisplayConfigSetDeviceInfo(&set_dpi.header);
                OMNI_LOG_VDD(LOG_LEVEL_INFO,
                              "Synced Parsec display[%zu] '%s' DPI=%u (target=%u, rel %ld->%ld) rc=%ld",
                              match_ord, narrow, cur_dpi, target_dpi, get_dpi.curScaleRel, desired_rel, rc);
            }
        }
    }

    static bool RunSilentCommand(const std::string& cmd_line, const char* work_dir = nullptr, DWORD* out_exit_code = nullptr) {
        STARTUPINFOA si = { sizeof(si) };
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi = {};

        std::vector<char> mutable_cmd(cmd_line.begin(), cmd_line.end());
        mutable_cmd.push_back('\0');

        if (!CreateProcessA(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, work_dir, &si, &pi)) {
            if (out_exit_code) *out_exit_code = GetLastError();
            return false;
        }
        WaitForSingleObject(pi.hProcess, 30000);
        DWORD exit_code = 1;
        GetExitCodeProcess(pi.hProcess, &exit_code);
        if (out_exit_code) *out_exit_code = exit_code;
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return (exit_code == 0);
    }

    std::mutex vdd_mutex_;
    HANDLE vdd_handle_ = INVALID_HANDLE_VALUE;
    std::atomic<bool> running_{false};
    std::atomic<bool> physical_displays_detached_{false};
    std::thread heartbeat_thread_;
    std::vector<int> added_displays_;
    std::vector<NativeDisplayRect> saved_physical_displays_;
    std::vector<NativeDisplayRect> saved_virtual_specs_;
    std::vector<OpenWindowSnapshot> saved_pre_detach_snaps_;
    std::vector<NativeDisplayRect> pre_handover_specs_;
    std::vector<OpenWindowSnapshot> pre_handover_snaps_;
    std::chrono::steady_clock::time_point pre_handover_tp_{};
    std::atomic<uint64_t> settle_generation_{0};
    uint32_t saved_primary_dpi_ = 96;
    LocalPrivacyCurtain local_curtain_;
};

} // namespace omni::host
