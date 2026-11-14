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
#include "../common/logger.hpp"

namespace sonic::host {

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

    void LogDiagnostics(const char* context, sonic::common::LogLevel level = sonic::common::LogLevel::Info) {
        auto dev_status = parsec_vdd::QueryDeviceStatus(&parsec_vdd::VDD_CLASS_GUID, parsec_vdd::VDD_HARDWARE_ID);
        bool handle_ok = (vdd_handle_ && vdd_handle_ != INVALID_HANDLE_VALUE);
        int vdd_ver = handle_ok ? parsec_vdd::VddVersion(vdd_handle_) : -1;
        SONIC_LOG_VDD(level, "[%s] VDD status=%s, handle=%s, ver=0.%d, tracked_displays=%zu",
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
            SONIC_LOG_VDD(level, "  Adapter[%lu] dev='%s' str='%s' flags=0x%08lX (att=%d pri=%d mir=%d) cur=%lux%lu@%lu pos=(%ld,%ld)",
                          i, dd.DeviceName, dd.DeviceString, dd.StateFlags,
                          attached ? 1 : 0, primary ? 1 : 0, mirror ? 1 : 0,
                          has_cur ? cur.dmPelsWidth : 0, has_cur ? cur.dmPelsHeight : 0,
                          has_cur ? cur.dmDisplayFrequency : 0,
                          has_cur ? cur.dmPosition.x : 0, has_cur ? cur.dmPosition.y : 0);

            for (DWORD j = 0; j < 4; ++j) {
                DISPLAY_DEVICEA mon = {};
                mon.cb = sizeof(mon);
                if (!EnumDisplayDevicesA(dd.DeviceName, j, &mon, 0)) break;
                SONIC_LOG_VDD(level, "    Monitor[%lu] name='%s' str='%s' id='%s' flags=0x%08lX",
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
    };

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
            SONIC_LOG_VDD(LOG_LEVEL_WARN, "Detected orphaned detached physical displays from previous session; restoring now...");
            RestorePhysicalDisplays(false);
        }
    }

    bool IsVirtualOnlyActive() const {
        return physical_displays_detached_.load(std::memory_order_acquire);
    }

    void RefreshPrivacyCurtain() {
        std::lock_guard<std::mutex> lock(vdd_mutex_);
        if (!physical_displays_detached_.load(std::memory_order_acquire)) return;
        auto remaining_native = FindNativeAttachedDisplayRects();
        if (remaining_native.empty()) {
            local_curtain_.Clear();
        } else {
            local_curtain_.Show(remaining_native);
        }
    }

    bool RestorePhysicalDisplays(bool remove_virtual_after = true) {
        std::lock_guard<std::mutex> lock(vdd_mutex_);
        local_curtain_.Clear();
        LoadPhysicalSnapshotFromRegistryLocked();

        if (!physical_displays_detached_.load() && saved_physical_displays_.empty() &&
            !HasDetachedPhysicalDisplaysInRegistry()) {
            return true;
        }

        auto existing_native = FindNativeAttachedDisplayRects();
        if (existing_native.empty()) {
            if (!saved_physical_displays_.empty()) {
                for (const auto& spd : saved_physical_displays_) {
                    DEVMODEA dm = {};
                    int w = std::max<int>(640, static_cast<int>(spd.rect.right - spd.rect.left));
                    int h = std::max<int>(480, static_cast<int>(spd.rect.bottom - spd.rect.top));
                    BuildTargetDevMode(spd.device_name.c_str(), w, h, static_cast<int>(spd.hz),
                                       spd.rect.left, spd.rect.top, dm);
                    DWORD flags = CDS_UPDATEREGISTRY | CDS_NORESET | (spd.is_primary ? CDS_SET_PRIMARY : 0);
                    LONG rc = ChangeDisplaySettingsExA(spd.device_name.c_str(), &dm, nullptr, flags, nullptr);
                    SONIC_LOG_VDD(LOG_LEVEL_INFO, "Restore physical '%s' (%dx%d@%lu pos=%ld,%ld pri=%d) rc=%ld",
                                  spd.device_name.c_str(), w, h, spd.hz, spd.rect.left, spd.rect.top,
                                  spd.is_primary ? 1 : 0, rc);
                }
                LONG commit_rc = ChangeDisplaySettingsExA(nullptr, nullptr, nullptr, 0, nullptr);
                SONIC_LOG_VDD(LOG_LEVEL_INFO, "Commit RestorePhysicalDisplays ChangeDisplaySettingsExA(NULL) rc=%ld", commit_rc);
                std::this_thread::sleep_for(250ms);
            }

            if (FindNativeAttachedDisplayRects().empty()) {
                LONG sdc_int = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_INTERNAL | SDC_APPLY);
                SONIC_LOG_VDD(LOG_LEVEL_INFO, "Fallback SetDisplayConfig(SDC_TOPOLOGY_INTERNAL | SDC_APPLY) rc=%ld", sdc_int);
                std::this_thread::sleep_for(250ms);
                if (FindNativeAttachedDisplayRects().empty()) {
                    LONG sdc_ext = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY);
                    SONIC_LOG_VDD(LOG_LEVEL_INFO, "Fallback SetDisplayConfig(SDC_TOPOLOGY_EXTEND | SDC_APPLY) rc=%ld", sdc_ext);
                    std::this_thread::sleep_for(250ms);
                }
            }
        }

        // Only remove virtual displays once Windows confirms at least one physical display is attached again!
        if (remove_virtual_after && !FindNativeAttachedDisplayRects().empty()) {
            while (!added_displays_.empty()) {
                int idx = added_displays_.back();
                added_displays_.pop_back();
                parsec_vdd::VddRemoveDisplay(vdd_handle_, idx);
                SONIC_LOG_VDD(LOG_LEVEL_INFO, "Removed temporary RDP virtual display index %d after physical restore", idx);
            }
        }

        physical_displays_detached_.store(false, std::memory_order_release);
        saved_physical_displays_.clear();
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
                SONIC_LOG_VDD(LOG_LEVEL_INFO, "Removed unneeded virtual display index %d (native_count=%d, target_total=%d)",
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
                SONIC_LOG_VDD(LOG_LEVEL_WARN,
                              "Host session is running under Microsoft Remote Display Adapter (RDP / Hyper-V Enhanced Session), "
                              "which prevents Windows from exposing Parsec Virtual Displays. Switch Host VM to Basic Session / Local Console "
                              "to enable multi-monitor virtual displays.");
            }
            return false;
        }

        if (!running_.load()) {
            if (!Initialize()) {
                SONIC_LOG_VDD(LOG_LEVEL_WARN, "Parsec VDD unavailable for target_total=%d (needed_parsec=%d); keeping native layout.",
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
            SONIC_LOG_VDD(LOG_LEVEL_INFO, "Removed virtual display index %d (needed_parsec=%d)", idx, needed_parsec);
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
        SONIC_LOG_VDD(LOG_LEVEL_INFO, "EnsureDisplays(target=%d, virtual_only=%d, native=%d, needed_parsec=%d): tracked=%zu, ready_parsec=%d, attached_parsec=%d, changed=%d",
                      needed_total, virtual_only ? 1 : 0, native_count, needed_parsec, added_displays_.size(),
                      exposed_count, attached_before, changed ? 1 : 0);

        bool already_detached = physical_displays_detached_.load(std::memory_order_acquire);
        bool need_detach = (virtual_only && native_count > 0 && (exposed_count > 0 || attached_before > 0) &&
                            (!already_detached || attached_before < needed_parsec));
        if (changed || attached_before < needed_parsec || need_detach) {
            if (need_detach) {
                DetachPhysicalDisplaysLocked(width, height, hz, needed_parsec);
            } else {
                EnsureExtendedDesktopLayout(width, height, hz, needed_parsec, virtual_only);
                if (virtual_only && already_detached) {
                    auto cur_nat = FindNativeAttachedDisplayRects();
                    if (!cur_nat.empty()) local_curtain_.Show(cur_nat);
                    else local_curtain_.Clear();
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
            if (native_count > 0) {
                local_curtain_.Show(native_rects);
            } else {
                local_curtain_.Clear();
            }
        }
        return changed;
    }

    bool Initialize() {
        auto dev_status = parsec_vdd::QueryDeviceStatus(&parsec_vdd::VDD_CLASS_GUID, parsec_vdd::VDD_HARDWARE_ID);
        SONIC_LOG_VDD(LOG_LEVEL_INFO, "Initializing Parsec VDD (pre-open QueryDeviceStatus=%s)",
                      VddDeviceStatusToString(dev_status));

        // 1. Try opening device handle directly first
        SetLastError(0);
        vdd_handle_ = parsec_vdd::OpenDeviceHandle(&parsec_vdd::VDD_ADAPTER_GUID);
        if (vdd_handle_ && vdd_handle_ != INVALID_HANDLE_VALUE) {
            int version = parsec_vdd::VddVersion(vdd_handle_);
            std::printf("[VDD] Connected to Parsec VDD (v0.%d)\n", version);
            SONIC_LOG_VDD(LOG_LEVEL_INFO, "Connected to Parsec VDD directly (v0.%d)", version);
            StartHeartbeat();
            return true;
        }
        DWORD first_err = GetLastError();
        SONIC_LOG_VDD(LOG_LEVEL_WARN, "Initial OpenDeviceHandle failed (err=%lu, status=%s). Trying auto-provisioning...",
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
            SONIC_LOG_VDD(LOG_LEVEL_INFO, "Ran parsec-vdd-setup.exe /S (ok=%d, exit=%lu)", ok ? 1 : 0, rc);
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
            SONIC_LOG_VDD(LOG_LEVEL_INFO, "pnputil /add-driver '%s' (ok=%d, exit=%lu)", inf.c_str(), ok_pnp ? 1 : 0, rc_pnp);

            if (GetFileAttributesA(vddinstall_bat.c_str()) != INVALID_FILE_ATTRIBUTES) {
                DWORD rc_bat = 0;
                bool ok_bat = RunSilentCommand("cmd.exe /c \"" + vddinstall_bat + "\"", vdd_work_dir.c_str(), &rc_bat);
                SONIC_LOG_VDD(LOG_LEVEL_INFO, "vddinstall.bat (ok=%d, exit=%lu)", ok_bat ? 1 : 0, rc_bat);
            } else if (GetFileAttributesA(nefcon.c_str()) != INVALID_FILE_ATTRIBUTES) {
                DWORD rc1 = 0, rc2 = 0, rc3 = 0;
                RunSilentCommand("\"" + nefcon + "\" --remove-device-node --hardware-id Root\\Parsec\\VDA --class-guid \"4D36E968-E325-11CE-BFC1-08002BE10318\"", vdd_work_dir.c_str(), &rc1);
                RunSilentCommand("\"" + nefcon + "\" --create-device-node --class-name Display --class-guid \"4D36E968-E325-11CE-BFC1-08002BE10318\" --hardware-id Root\\Parsec\\VDA", vdd_work_dir.c_str(), &rc2);
                RunSilentCommand("\"" + nefcon + "\" --install-driver --inf-path \"" + inf + "\"", vdd_work_dir.c_str(), &rc3);
                SONIC_LOG_VDD(LOG_LEVEL_INFO, "nefconw remove=%lu, create=%lu, install=%lu", rc1, rc2, rc3);
            }
            if (GetFileAttributesA(nefcon.c_str()) != INVALID_FILE_ATTRIBUTES) {
                DWORD rc_en = 0;
                RunSilentCommand("\"" + nefcon + "\" --enable-device-node --hardware-id Root\\Parsec\\VDA", vdd_work_dir.c_str(), &rc_en);
                SONIC_LOG_VDD(LOG_LEVEL_INFO, "nefconw --enable-device-node exit=%lu", rc_en);
            }
            std::this_thread::sleep_for(1500ms);
        } else {
            SONIC_LOG_VDD(LOG_LEVEL_WARN, "Driver INF not found at '%s' (dir='%s')", inf.c_str(), dir.c_str());
        }

        SetLastError(0);
        vdd_handle_ = parsec_vdd::OpenDeviceHandle(&parsec_vdd::VDD_ADAPTER_GUID);
        dev_status = parsec_vdd::QueryDeviceStatus(&parsec_vdd::VDD_CLASS_GUID, parsec_vdd::VDD_HARDWARE_ID);
        if (!vdd_handle_ || vdd_handle_ == INVALID_HANDLE_VALUE) {
            DWORD final_err = GetLastError();
            std::printf("[VDD] Parsec VDD handle unavailable (error %lu). Continuing with physical displays only.\n", final_err);
            if (has_setup_exe || has_inf) {
                SONIC_LOG_VDD(LOG_LEVEL_ERROR, "Parsec VDD handle unavailable after setup (err=%lu, status=%s). Multi-monitor virtual displays cannot be created!",
                              final_err, VddDeviceStatusToString(dev_status));
            } else {
                SONIC_LOG_VDD(LOG_LEVEL_WARN, "Parsec VDD not installed (status=%s) and no driver payload in '%s'; continuing with physical displays.",
                              VddDeviceStatusToString(dev_status), dir.c_str());
            }
            LogDiagnostics("VDD Init Fallback", LOG_LEVEL_INFO);
            return false;
        }

        int version = parsec_vdd::VddVersion(vdd_handle_);
        std::printf("[VDD] Connected to Parsec VDD (v0.%d)\n", version);
        SONIC_LOG_VDD(LOG_LEVEL_INFO, "Connected to Parsec VDD after provisioning (v0.%d, status=%s)",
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
            SONIC_LOG_VDD(LOG_LEVEL_INFO, "Hot-plugged virtual display index %d (total tracked=%zu)",
                          idx, added_displays_.size());
            std::this_thread::sleep_for(200ms);
        } else {
            SONIC_LOG_VDD(LOG_LEVEL_ERROR, "VddAddDisplay failed (rc=%d, err=%lu, total tracked=%zu)",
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
                                            int target_parsec_count = 3, bool virtual_only = false) {
        auto native_rects = FindNativeAttachedDisplayRects();
        std::vector<std::string> parsec_devs = FindAllParsecDisplayNames(false, true);
        if (parsec_devs.empty()) {
            parsec_devs = FindAllParsecDisplayNames(false, false);
        }
        if (target_parsec_count >= 0 && static_cast<int>(parsec_devs.size()) > target_parsec_count) {
            parsec_devs.resize(static_cast<size_t>(target_parsec_count));
        }

        std::vector<std::string> attached_devs = FindAllParsecDisplayNames(true);
        SONIC_LOG_VDD(LOG_LEVEL_INFO, "EnsureExtendedDesktopLayout: native=%zu, parsec=%zu (%zu attached, first='%s'), target_parsec=%d, virtual_only=%d",
                      native_rects.size(), parsec_devs.size(), attached_devs.size(),
                      parsec_devs.empty() ? "none" : parsec_devs[0].c_str(),
                      target_parsec_count, virtual_only ? 1 : 0);

        if (!parsec_devs.empty()) {
            // Wake any newly hot-plugged virtual outputs first if Windows left them unattached
            if (attached_devs.size() < parsec_devs.size()) {
                LONG sdc_rc = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY);
                SONIC_LOG_VDD(LOG_LEVEL_INFO, "Pre-layout SetDisplayConfig(SDC_TOPOLOGY_EXTEND | SDC_APPLY) rc=%ld", sdc_rc);
                std::this_thread::sleep_for(300ms);
            }

            std::printf("[VDD] Configuring %zu Parsec Virtual Display(s) (%dx%d @ %dHz) (%zu native display(s) %s)...\n",
                        parsec_devs.size(), width, height, hz, native_rects.size(),
                        virtual_only ? "to detach" : "preserved");

            auto apply_mode = [&](const char* dev_name, LONG pos_x, LONG pos_y, bool is_primary) {
                DEVMODEA dm = {};
                BuildTargetDevMode(dev_name, width, height, hz, pos_x, pos_y, dm);
                DWORD flags = CDS_UPDATEREGISTRY | CDS_NORESET | (is_primary ? CDS_SET_PRIMARY : 0);
                LONG rc = ChangeDisplaySettingsExA(dev_name, &dm, nullptr, flags, nullptr);
                SONIC_LOG_VDD(LOG_LEVEL_INFO, "ChangeDisplaySettingsExA('%s', %lux%lu@%lu, pos=(%ld,%ld), pri=%d) rc=%ld",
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
                        SONIC_LOG_VDD(LOG_LEVEL_WARN, "Fallback ChangeDisplaySettingsExA('%s', %lux%lu) rc=%ld",
                                      dev_name, fb.dmPelsWidth, fb.dmPelsHeight, rc2);
                    }
                }
            };

            if (native_rects.empty() || virtual_only) {
                // Headless or RDP Virtual-Only mode: Parsec Display 0 becomes Primary at (0,0), extras extend right
                apply_mode(parsec_devs[0].c_str(), 0, 0, true);
                LONG next_x = static_cast<LONG>(width);
                for (size_t p = 1; p < parsec_devs.size(); ++p) {
                    apply_mode(parsec_devs[p].c_str(), next_x, 0, false);
                    next_x += static_cast<LONG>(width);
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
                    apply_mode(parsec_devs[p].c_str(), next_x, base_y, false);
                    next_x += static_cast<LONG>(width);
                }
            }

            // Commit desktop layout cleanly
            LONG commit_rc = ChangeDisplaySettingsExA(nullptr, nullptr, nullptr, 0, nullptr);
            SONIC_LOG_VDD(LOG_LEVEL_INFO, "Commit ChangeDisplaySettingsExA(NULL) rc=%ld", commit_rc);

            auto post_attached = FindAllParsecDisplayNames(true);
            if (post_attached.size() < parsec_devs.size()) {
                SONIC_LOG_VDD(LOG_LEVEL_WARN, "Only %zu/%zu Parsec displays attached after commit; retrying SetDisplayConfig(EXTEND)...",
                              post_attached.size(), parsec_devs.size());
                LONG retry_sdc = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY);
                std::this_thread::sleep_for(300ms);
                post_attached = FindAllParsecDisplayNames(true);
                SONIC_LOG_VDD(LOG_LEVEL_INFO, "Retry SetDisplayConfig rc=%ld -> %zu/%zu attached",
                              retry_sdc, post_attached.size(), parsec_devs.size());
            } else {
                SONIC_LOG_VDD(LOG_LEVEL_INFO, "Extended desktop topology applied cleanly with %zu attached Parsec Virtual Display(s)",
                              post_attached.size());
            }
            return;
        }

        // Fallback: If Parsec VDD is unavailable, arrange whatever native displays exist
        LONG native_rc = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY);
        SONIC_LOG_VDD(LOG_LEVEL_INFO, "Extended desktop topology applied to native displays (rc=%ld)", native_rc);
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
            std::snprintf(rec, sizeof(rec), "%s,%ld,%ld,%lu,%ld,%ld,%d;",
                          nd.device_name.c_str(),
                          nd.rect.right - nd.rect.left,
                          nd.rect.bottom - nd.rect.top,
                          static_cast<unsigned long>(nd.hz),
                          nd.rect.left,
                          nd.rect.top,
                          nd.is_primary ? 1 : 0);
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
                long w = 0, h = 0, x = 0, y = 0;
                unsigned long hz = 60;
                int pri = 0;
                if (std::sscanf(token.c_str(), "%63[^,],%ld,%ld,%lu,%ld,%ld,%d",
                                dev, &w, &h, &hz, &x, &y, &pri) == 7 &&
                    w >= 640 && h >= 480) {
                    NativeDisplayRect nd;
                    nd.device_name = dev;
                    nd.rect.left = x;
                    nd.rect.top = y;
                    nd.rect.right = x + w;
                    nd.rect.bottom = y + h;
                    nd.hz = static_cast<DWORD>(hz > 0 ? hz : 60);
                    nd.is_primary = (pri != 0);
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

        void Show(const std::vector<NativeDisplayRect>& rects) {
            if (rects.empty()) {
                Clear();
                return;
            }
            EnsureThreadStarted();
            {
                std::lock_guard<std::mutex> lk(mu_);
                desired_rects_ = rects;
            }
            if (tid_.load(std::memory_order_acquire) != 0) {
                if (!PostThreadMessageA(tid_.load(std::memory_order_acquire), kMsgSyncCurtain, 0, 0)) {
                    SONIC_LOG_VDD(LOG_LEVEL_WARN, "PostThreadMessageA(kMsgSyncCurtain) failed err=%lu", GetLastError());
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
                    SONIC_LOG_VDD(LOG_LEVEL_WARN, "PostThreadMessageA(kMsgSyncCurtain) failed err=%lu", GetLastError());
                }
            }
        }

        void Shutdown() {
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

        static LRESULT CALLBACK CurtainWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
            switch (msg) {
                case WM_NCHITTEST:
                    return HTTRANSPARENT;
                case WM_MOUSEACTIVATE:
                    return MA_NOACTIVATE;
                case WM_ERASEBKGND:
                    return 1;
                case WM_PAINT: {
                    PAINTSTRUCT ps;
                    HDC hdc = BeginPaint(hwnd, &ps);
                    RECT rc = {};
                    GetClientRect(hwnd, &rc);

                    HBRUSH bg = CreateSolidBrush(RGB(11, 17, 28));
                    FillRect(hdc, &rc, bg);
                    DeleteObject(bg);

                    int w = rc.right - rc.left;
                    int h = rc.bottom - rc.top;
                    int card_w = std::min(w - 40, 560);
                    int card_h = 148;
                    RECT card = { (w - card_w) / 2, (h - card_h) / 2, (w + card_w) / 2, (h + card_h) / 2 };
                    HBRUSH card_bg = CreateSolidBrush(RGB(20, 30, 48));
                    FillRect(hdc, &card, card_bg);
                    DeleteObject(card_bg);

                    RECT accent = { card.left, card.top, card.right, card.top + 4 };
                    HBRUSH ac_br = CreateSolidBrush(RGB(37, 99, 235));
                    FillRect(hdc, &accent, ac_br);
                    DeleteObject(ac_br);

                    SetBkMode(hdc, TRANSPARENT);
                    HFONT hTitleFont = CreateFontA(24, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                                   OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                                   DEFAULT_PITCH, "Segoe UI");
                    HFONT hBodyFont = CreateFontA(16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                                  OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                                  DEFAULT_PITCH, "Segoe UI");

                    HGDIOBJ old_f = SelectObject(hdc, hTitleFont);
                    SetTextColor(hdc, RGB(241, 245, 249));
                    RECT r1 = { card.left + 20, card.top + 24, card.right - 20, card.top + 60 };
                    DrawTextA(hdc, "Sonic_VD Privacy Lock Active", -1, &r1, DT_CENTER | DT_SINGLELINE);

                    SelectObject(hdc, hBodyFont);
                    SetTextColor(hdc, RGB(148, 163, 184));
                    RECT r2 = { card.left + 20, card.top + 68, card.right - 20, card.top + 96 };
                    DrawTextA(hdc, "This Host screen is hidden during an active Windows Account Logon session.", -1, &r2, DT_CENTER | DT_SINGLELINE);

                    SetTextColor(hdc, RGB(96, 165, 250));
                    RECT r3 = { card.left + 20, card.top + 102, card.right - 20, card.top + 130 };
                    DrawTextA(hdc, "Press Ctrl+Alt+Del to switch user or unlock locally.", -1, &r3, DT_CENTER | DT_SINGLELINE);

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
                                       DESKTOP_CREATEWINDOW | DESKTOP_WRITEOBJECTS | DESKTOP_READOBJECTS);
            if (!hDesk) {
                hDesk = OpenInputDesktop(0, FALSE, MAXIMUM_ALLOWED);
            }
            if (hDesk) {
                if (!SetThreadDesktop(hDesk)) {
                    SONIC_LOG_VDD(LOG_LEVEL_WARN, "Curtain SetThreadDesktop failed err=%lu", GetLastError());
                }
            }

            MSG msg = {};
            PeekMessageA(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

            WNDCLASSEXA wc = { sizeof(wc) };
            wc.lpfnWndProc = CurtainWndProc;
            wc.hInstance = GetModuleHandleA(nullptr);
            wc.lpszClassName = "SonicVDLocalPrivacyCurtainWnd";
            if (!RegisterClassExA(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
                SONIC_LOG_VDD(LOG_LEVEL_WARN, "Curtain RegisterClassExA failed err=%lu", GetLastError());
            }

            tid_.store(GetCurrentThreadId(), std::memory_order_release);
            {
                std::lock_guard<std::mutex> lk(mu_);
                ready_ = true;
            }
            cv_.notify_all();

            std::vector<HWND> hwnds;
            std::vector<RECT> active_rects;
            using PfnSetDisplayAffinity = BOOL(WINAPI*)(HWND, DWORD);
            auto pSetDisplayAffinity = reinterpret_cast<PfnSetDisplayAffinity>(
                GetProcAddress(GetModuleHandleA("user32.dll"), "SetWindowDisplayAffinity"));

            auto destroy_list = [](std::vector<HWND>& list) {
                for (HWND h : list) {
                    if (h && IsWindow(h)) DestroyWindow(h);
                }
                list.clear();
            };

            auto sync_windows = [&]() {
                std::vector<NativeDisplayRect> rects;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    rects = desired_rects_;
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
                        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_LAYERED,
                        "SonicVDLocalPrivacyCurtainWnd",
                        "Sonic_VD Privacy Lock",
                        WS_POPUP,
                        nd.rect.left, nd.rect.top, w, h,
                        nullptr, nullptr, GetModuleHandleA(nullptr), nullptr);
                    if (!hwnd) {
                        SONIC_LOG_VDD(LOG_LEVEL_WARN, "Curtain CreateWindowExA failed err=%lu", GetLastError());
                        continue;
                    }

                    SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
                    SetWindowPos(hwnd, HWND_TOPMOST, nd.rect.left, nd.rect.top, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
                    bool excluded = (pSetDisplayAffinity && pSetDisplayAffinity(hwnd, kWdaExcludeFromCapture) != FALSE);
                    if (!excluded) {
                        SONIC_LOG_VDD(LOG_LEVEL_WARN, "SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE) unavailable (err=%lu); skipping local privacy overlay.", GetLastError());
                        DestroyWindow(hwnd);
                        continue;
                    }
                    InvalidateRect(hwnd, nullptr, TRUE);
                    new_hwnds.push_back(hwnd);
                    new_rects.push_back(nd.rect);
                }

                destroy_list(hwnds);
                hwnds.swap(new_hwnds);
                active_rects.swap(new_rects);
                SONIC_LOG_VDD(LOG_LEVEL_INFO, "LocalPrivacyCurtain synced: %zu window(s) active (tid=%lu)", hwnds.size(), GetCurrentThreadId());
            };

            while (GetMessageA(&msg, nullptr, 0, 0) > 0) {
                if (msg.hwnd == nullptr && msg.message == kMsgSyncCurtain) {
                    sync_windows();
                    continue;
                }
                TranslateMessage(&msg);
                DispatchMessageA(&msg);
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
        std::thread worker_;
    };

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

        auto native_rects = FindNativeAttachedDisplayRects();
        if (native_rects.empty()) {
            EnsureExtendedDesktopLayout(width, height, hz, target_parsec_count, true);
            local_curtain_.Clear();
            return true;
        }

        if (saved_physical_displays_.empty()) {
            saved_physical_displays_ = native_rects;
        }
        SavePhysicalSnapshotToRegistryLocked();

        // Attach Parsec displays first and promote Parsec 0 to Primary at (0,0) before detaching native displays
        EnsureExtendedDesktopLayout(width, height, hz, target_parsec_count, true);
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
            SONIC_LOG_VDD(LOG_LEVEL_INFO, "Detach native display '%s' ChangeDisplaySettingsExA rc=%ld",
                          spd.device_name.c_str(), rc);
        }
        LONG commit_rc = ChangeDisplaySettingsExA(nullptr, nullptr, nullptr, 0, nullptr);
        SONIC_LOG_VDD(LOG_LEVEL_INFO, "Commit detach native displays ChangeDisplaySettingsExA(NULL) rc=%ld", commit_rc);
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
                        SONIC_LOG_VDD(LOG_LEVEL_INFO, "WDDM CCD QDC_ONLY_ACTIVE_PATHS(virtual-only) rc=%ld", ccd_rc);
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
                        SONIC_LOG_VDD(LOG_LEVEL_INFO, "WDDM CCD QDC_ALL_PATHS(virtual-only) rc=%ld", ccd_rc);
                        std::this_thread::sleep_for(250ms);
                    }
                }
            }
            remaining_native = FindNativeAttachedDisplayRects();
        }

        // Verify all target Parsec Virtual Displays remain attached and have non-overlapping coordinates
        // (prevents Windows/Hyper-V from silently cloning displays after failed SetDisplayConfig/detach).
        {
            std::vector<POINT> parsec_positions;
            bool layout_broken = false;
            for (const auto& pdev : parsec_devs) {
                DEVMODEA pdm = {};
                pdm.dmSize = sizeof(pdm);
                if (!EnumDisplaySettingsA(pdev.c_str(), ENUM_CURRENT_SETTINGS, &pdm) ||
                    pdm.dmPelsWidth < 640 || pdm.dmPelsHeight < 480) {
                    layout_broken = true;
                    break;
                }
                for (const auto& prev_pt : parsec_positions) {
                    if (prev_pt.x == pdm.dmPosition.x && prev_pt.y == pdm.dmPosition.y) {
                        layout_broken = true;
                        break;
                    }
                }
                for (const auto& nr : remaining_native) {
                    if (nr.rect.left == pdm.dmPosition.x && nr.rect.top == pdm.dmPosition.y) {
                        layout_broken = true;
                        break;
                    }
                }
                if (layout_broken) break;
                parsec_positions.push_back({ pdm.dmPosition.x, pdm.dmPosition.y });
            }
            if (layout_broken) {
                SONIC_LOG_VDD(LOG_LEVEL_WARN, "Detected missing/overlapping Parsec display coordinates after detach attempt; repairing extended non-overlapping layout...");
                EnsureExtendedDesktopLayout(width, height, hz, target_parsec_count, remaining_native.empty());
                std::this_thread::sleep_for(200ms);
                remaining_native = FindNativeAttachedDisplayRects();
            }
        }

        if (remaining_native.empty()) {
            local_curtain_.Clear();
            physical_displays_detached_.store(true, std::memory_order_release);
            SONIC_LOG_VDD(LOG_LEVEL_INFO, "Physical Host displays detached cleanly; running in pure Parsec Virtual-Only mode.");
            return true;
        }

        // Hypervisor / console adapters (such as Microsoft Hyper-V Video) often refuse OS-level detach;
        // shield any remaining local outputs with a capture-excluded, input-transparent privacy curtain
        // while HostStreamPipeline streams exclusively from Parsec Virtual Displays to the Client.
        local_curtain_.Show(remaining_native);
        physical_displays_detached_.store(true, std::memory_order_release);
        SONIC_LOG_VDD(LOG_LEVEL_WARN, "Host display adapter kept %zu native output(s) attached; activated local privacy curtain and streaming ONLY Parsec Virtual Displays.",
                      remaining_native.size());
        return true;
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
    LocalPrivacyCurtain local_curtain_;
};

} // namespace sonic::host
