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

    bool RestorePhysicalDisplays(bool remove_virtual_after = true) {
        std::lock_guard<std::mutex> lock(vdd_mutex_);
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

        // Wait up to 2.5s for Windows PnP to expose the newly hot-plugged Parsec adapters
        int exposed_count = static_cast<int>(FindAllParsecDisplayNames(false).size());
        auto deadline = std::chrono::steady_clock::now() + 2500ms;
        while (exposed_count < needed_parsec && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(100ms);
            exposed_count = static_cast<int>(FindAllParsecDisplayNames(false).size());
        }

        int attached_before = static_cast<int>(FindAllParsecDisplayNames(true).size());
        SONIC_LOG_VDD(LOG_LEVEL_INFO, "EnsureDisplays(target=%d, virtual_only=%d, native=%d, needed_parsec=%d): tracked=%zu, exposed_parsec=%d, attached_parsec=%d, changed=%d",
                      needed_total, virtual_only ? 1 : 0, native_count, needed_parsec, added_displays_.size(),
                      exposed_count, attached_before, changed ? 1 : 0);

        bool need_detach = (virtual_only && native_count > 0 && exposed_count > 0);
        if (changed || attached_before < needed_parsec || need_detach) {
            if (need_detach) {
                DetachPhysicalDisplaysLocked(width, height, hz, needed_parsec);
            } else {
                EnsureExtendedDesktopLayout(width, height, hz, needed_parsec, virtual_only);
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

    static std::vector<std::string> FindAllParsecDisplayNames(bool attached_only) {
        std::vector<std::string> parsec_devs;
        DISPLAY_DEVICEA dd = {};
        dd.cb = sizeof(dd);
        for (DWORD i = 0; EnumDisplayDevicesA(nullptr, i, &dd, 0); ++i) {
            bool attached = (dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
            if ((!attached_only || attached) && IsParsecDisplayDevice(dd)) {
                parsec_devs.push_back(dd.DeviceName);
            }
            ZeroMemory(&dd, sizeof(dd));
            dd.cb = sizeof(dd);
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
        std::vector<std::string> parsec_devs = FindAllParsecDisplayNames(false);
        if (target_parsec_count >= 0 && static_cast<int>(parsec_devs.size()) > target_parsec_count) {
            parsec_devs.resize(static_cast<size_t>(target_parsec_count));
        }

        std::vector<std::string> attached_devs = FindAllParsecDisplayNames(true);
        SONIC_LOG_VDD(LOG_LEVEL_INFO, "EnsureExtendedDesktopLayout: native=%zu, parsec=%zu (%zu attached), target_parsec=%d, virtual_only=%d",
                      native_rects.size(), parsec_devs.size(), attached_devs.size(), target_parsec_count, virtual_only ? 1 : 0);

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
                if (sscanf_s(token.c_str(), "%63[^,],%ld,%ld,%lu,%ld,%ld,%d",
                             dev, static_cast<unsigned>(sizeof(dev)), &w, &h, &hz, &x, &y, &pri) == 7 &&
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

    bool DetachPhysicalDisplaysLocked(int width, int height, int hz, int target_parsec_count) {
        std::vector<std::string> parsec_devs = FindAllParsecDisplayNames(false);
        if (target_parsec_count >= 0 && static_cast<int>(parsec_devs.size()) > target_parsec_count) {
            parsec_devs.resize(static_cast<size_t>(target_parsec_count));
        }
        if (parsec_devs.empty()) {
            return false;
        }

        auto native_rects = FindNativeAttachedDisplayRects();
        if (native_rects.empty()) {
            EnsureExtendedDesktopLayout(width, height, hz, target_parsec_count, true);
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

        auto remaining_native = FindNativeAttachedDisplayRects();
        if (!remaining_native.empty()) {
            // Try WDDM CCD SetDisplayConfig disabling non-Parsec paths while keeping Parsec paths active
            UINT32 num_paths = 0, num_modes = 0;
            if (GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &num_paths, &num_modes) == ERROR_SUCCESS && num_paths > 0) {
                std::vector<DISPLAYCONFIG_PATH_INFO> paths(num_paths);
                std::vector<DISPLAYCONFIG_MODE_INFO> modes(num_modes);
                if (QueryDisplayConfig(QDC_ALL_PATHS, &num_paths, paths.data(), &num_modes, modes.data(), nullptr) == ERROR_SUCCESS) {
                    paths.resize(num_paths);
                    auto is_parsec_gdi = [&](const wchar_t* gdi_name) -> bool {
                        if (!gdi_name || !gdi_name[0]) return false;
                        char narrow[64] = {};
                        WideCharToMultiByte(CP_ACP, 0, gdi_name, -1, narrow, sizeof(narrow), nullptr, nullptr);
                        for (const auto& pd : parsec_devs) {
                            if (_stricmp(narrow, pd.c_str()) == 0) return true;
                        }
                        return false;
                    };
                    bool saw_parsec_path = false;
                    for (auto& p : paths) {
                        if (!(p.flags & DISPLAYCONFIG_PATH_ACTIVE)) continue;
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
                        SONIC_LOG_VDD(LOG_LEVEL_INFO, "WDDM CCD SetDisplayConfig(virtual-only) rc=%ld", ccd_rc);
                        std::this_thread::sleep_for(250ms);
                    }
                }
            }
            remaining_native = FindNativeAttachedDisplayRects();
        }

        if (remaining_native.empty()) {
            physical_displays_detached_.store(true, std::memory_order_release);
            SONIC_LOG_VDD(LOG_LEVEL_INFO, "Physical Host displays detached cleanly; running in pure Parsec Virtual-Only mode.");
            return true;
        }

        // Some hypervisor basic display adapters do not permit detaching their sole console output;
        // still mark virtual-only so HostStreamPipeline streams ONLY Parsec Virtual Displays!
        physical_displays_detached_.store(true, std::memory_order_release);
        SONIC_LOG_VDD(LOG_LEVEL_WARN, "Host display adapter kept %zu native output(s) attached; streaming ONLY Parsec Virtual Displays to Client.",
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
};

} // namespace sonic::host
