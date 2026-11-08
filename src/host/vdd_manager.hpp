#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

// Include Parsec Virtual Display Driver core API from workspace
#include "parsec-vdd.h"

namespace sonic::host {

using namespace std::chrono_literals;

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

    bool EnsureDisplays(int target_total, int current_hardware) {
        if (!running_.load()) {
            if (!Initialize()) return false;
        }
        int needed = target_total - current_hardware;
        while (static_cast<int>(added_displays_.size()) < needed) {
            int idx = AddVirtualDisplay();
            if (idx < 0) break;
        }
        EnsureExtendedDesktopLayout();
        return !added_displays_.empty();
    }

    bool Initialize() {
        // 1. Try opening device handle directly first
        vdd_handle_ = parsec_vdd::OpenDeviceHandle(&parsec_vdd::VDD_ADAPTER_GUID);
        if (vdd_handle_ && vdd_handle_ != INVALID_HANDLE_VALUE) {
            int version = parsec_vdd::VddVersion(vdd_handle_);
            std::printf("[VDD] Connected to Parsec VDD (v0.%d)\n", version);
            StartHeartbeat();
            return true;
        }

        // 2. If handle could not be opened, check if parsec-vdd-setup.exe is available to silently install
        char exe_path[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, exe_path, MAX_PATH);
        char* last_slash = std::strrchr(exe_path, '\\');
        if (last_slash) *last_slash = '\0';
        std::string dir(exe_path);

        std::string setup_exe = dir + "\\parsec-vdd-setup.exe";
        if (GetFileAttributesA(setup_exe.c_str()) != INVALID_FILE_ATTRIBUTES) {
            std::printf("[VDD] Auto-installing Parsec VDD via parsec-vdd-setup.exe /S...\n");
            RunSilentCommand("\"" + setup_exe + "\" /S _?=\"" + dir + "\"", dir.c_str());
            std::this_thread::sleep_for(1500ms);
        }

        std::string vdd_work_dir = dir + "\\vdd";
        std::string nefcon = vdd_work_dir + "\\nefconw.exe";
        std::string inf = vdd_work_dir + "\\driver\\mm.inf";
        std::string dll = vdd_work_dir + "\\driver\\mm.dll";
        std::string vddinstall_bat = vdd_work_dir + "\\vddinstall.bat";

        if (GetFileAttributesA(inf.c_str()) != INVALID_FILE_ATTRIBUTES) {
            std::printf("[VDD] Auto-provisioning Parsec VDD driver into DriverStore...\n");
            RunSilentCommand("certutil.exe -addstore -f \"TrustedPublisher\" \"" + dll + "\"", vdd_work_dir.c_str());
            RunSilentCommand("certutil.exe -addstore -f \"Root\" \"" + dll + "\"", vdd_work_dir.c_str());
            RunSilentCommand("pnputil.exe /add-driver \"" + inf + "\" /install", vdd_work_dir.c_str());

            if (GetFileAttributesA(vddinstall_bat.c_str()) != INVALID_FILE_ATTRIBUTES) {
                RunSilentCommand("cmd.exe /c \"" + vddinstall_bat + "\"", vdd_work_dir.c_str());
            } else if (GetFileAttributesA(nefcon.c_str()) != INVALID_FILE_ATTRIBUTES) {
                RunSilentCommand("\"" + nefcon + "\" --remove-device-node --hardware-id Root\\Parsec\\VDA --class-guid \"4D36E968-E325-11CE-BFC1-08002BE10318\"", vdd_work_dir.c_str());
                RunSilentCommand("\"" + nefcon + "\" --create-device-node --class-name Display --class-guid \"4D36E968-E325-11CE-BFC1-08002BE10318\" --hardware-id Root\\Parsec\\VDA", vdd_work_dir.c_str());
                RunSilentCommand("\"" + nefcon + "\" --install-driver --inf-path \"" + inf + "\"", vdd_work_dir.c_str());
            }
            if (GetFileAttributesA(nefcon.c_str()) != INVALID_FILE_ATTRIBUTES) {
                RunSilentCommand("\"" + nefcon + "\" --enable-device-node --hardware-id Root\\Parsec\\VDA", vdd_work_dir.c_str());
            }
            std::this_thread::sleep_for(1500ms);
        }

        vdd_handle_ = parsec_vdd::OpenDeviceHandle(&parsec_vdd::VDD_ADAPTER_GUID);
        if (!vdd_handle_ || vdd_handle_ == INVALID_HANDLE_VALUE) {
            std::printf("[VDD] Parsec VDD handle unavailable (error %lu). Continuing with physical displays only.\n", GetLastError());
            return false;
        }

        int version = parsec_vdd::VddVersion(vdd_handle_);
        std::printf("[VDD] Connected to Parsec VDD (v0.%d)\n", version);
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

    int AddVirtualDisplay(int width = 1920, int height = 1080, int hz = 60) {
        if (!vdd_handle_ || vdd_handle_ == INVALID_HANDLE_VALUE) return -1;

        int idx = parsec_vdd::VddAddDisplay(vdd_handle_);
        if (idx >= 0) {
            added_displays_.push_back(idx);
            std::printf("[VDD] Hot-plugged virtual display index %d. Waiting for Windows topology update...\n", idx);
            std::this_thread::sleep_for(700ms);
            EnsureExtendedDesktopLayout(width, height, hz);
        }
        return idx;
    }

    // Ensures all connected physical and virtual monitors are arranged in Extended Desktop mode
    // (side-by-side at distinct X coordinates) and NEVER stuck in Windows Clone/Duplicate mode at (0,0)!
    static void EnsureExtendedDesktopLayout(int width = 1920, int height = 1080, int hz = 60) {
        // 1. Ask Windows DWM and CCD API to switch any Cloned/Duplicated displays into Extended Desktop mode
        RunSilentCommand("DisplaySwitch.exe /extend");
        SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY);

        DISPLAY_DEVICEA dd = {};
        dd.cb = sizeof(dd);
        int primary_x = 0;
        int primary_y = 0;
        int max_right = 1920;

        // 2. Locate Primary display bounds
        for (DWORD i = 0; EnumDisplayDevicesA(nullptr, i, &dd, 0); ++i) {
            if ((dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) &&
                (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE)) {
                DEVMODEA dm = {};
                dm.dmSize = sizeof(dm);
                if (EnumDisplaySettingsA(dd.DeviceName, ENUM_CURRENT_SETTINGS, &dm)) {
                    primary_x = dm.dmPosition.x;
                    primary_y = dm.dmPosition.y;
                    max_right = dm.dmPosition.x + static_cast<int>(dm.dmPelsWidth);
                }
            }
            ZeroMemory(&dd, sizeof(dd));
            dd.cb = sizeof(dd);
        }

        // Also advance max_right past any already-extended secondary displays (where Position != primary)
        for (DWORD i = 0; EnumDisplayDevicesA(nullptr, i, &dd, 0); ++i) {
            if ((dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) &&
                !(dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE)) {
                DEVMODEA dm = {};
                dm.dmSize = sizeof(dm);
                if (EnumDisplaySettingsA(dd.DeviceName, ENUM_CURRENT_SETTINGS, &dm)) {
                    if (dm.dmPosition.x != primary_x || dm.dmPosition.y != primary_y) {
                        int right = dm.dmPosition.x + static_cast<int>(dm.dmPelsWidth);
                        if (right > max_right) max_right = right;
                    }
                }
            }
            ZeroMemory(&dd, sizeof(dd));
            dd.cb = sizeof(dd);
        }

        // 3. Attach any unattached displays AND un-clone any secondary displays stuck at (primary_x, primary_y)
        bool changed = false;
        for (DWORD i = 0; EnumDisplayDevicesA(nullptr, i, &dd, 0); ++i) {
            if (dd.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER) {
                ZeroMemory(&dd, sizeof(dd));
                dd.cb = sizeof(dd);
                continue;
            }
            if (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) {
                ZeroMemory(&dd, sizeof(dd));
                dd.cb = sizeof(dd);
                continue;
            }

            bool is_attached = (dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
            // Every non-primary, non-mirroring display adapter/endpoint (whether physical or virtual)
            // is eligible to be attached and arranged in Extended Desktop mode!
            bool is_candidate = true;

            if (is_candidate) {
                DEVMODEA dm = {};
                dm.dmSize = sizeof(dm);
                bool has_cur = (EnumDisplaySettingsA(dd.DeviceName, ENUM_CURRENT_SETTINGS, &dm) != FALSE);
                if (!has_cur) {
                    EnumDisplaySettingsA(dd.DeviceName, ENUM_REGISTRY_SETTINGS, &dm);
                }

                // Needs extending if unattached OR if attached in Clone/Duplicate mode at (primary_x, primary_y)
                bool is_cloned_on_primary = is_attached && has_cur &&
                                            (dm.dmPosition.x == primary_x && dm.dmPosition.y == primary_y);

                if (!is_attached || is_cloned_on_primary) {
                    int target_w = (has_cur && dm.dmPelsWidth >= 640) ? static_cast<int>(dm.dmPelsWidth) : width;
                    int target_h = (has_cur && dm.dmPelsHeight >= 480) ? static_cast<int>(dm.dmPelsHeight) : height;
                    int target_hz = (has_cur && dm.dmDisplayFrequency >= 30) ? static_cast<int>(dm.dmDisplayFrequency) : hz;

                    ZeroMemory(&dm, sizeof(dm));
                    dm.dmSize = sizeof(dm);
                    dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL;
                    dm.dmPosition.x = max_right;
                    dm.dmPosition.y = 0;
                    dm.dmPelsWidth = static_cast<DWORD>(target_w);
                    dm.dmPelsHeight = static_cast<DWORD>(target_h);
                    dm.dmDisplayFrequency = static_cast<DWORD>(target_hz);
                    dm.dmBitsPerPel = 32;

                    LONG res = ChangeDisplaySettingsExA(
                        dd.DeviceName, &dm, nullptr, CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
                    if (res != DISP_CHANGE_SUCCESSFUL) {
                        // Retry with basic position and geometry flags
                        dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT;
                        res = ChangeDisplaySettingsExA(
                            dd.DeviceName, &dm, nullptr, CDS_UPDATEREGISTRY, nullptr);
                    }
                    if (res == DISP_CHANGE_SUCCESSFUL) {
                        std::printf("[VDD] Positioned secondary display %s (%dx%d @ %dHz) in Extended mode at X=%d\n",
                                    dd.DeviceName, target_w, target_h, target_hz, max_right);
                        max_right += target_w;
                        changed = true;
                    }
                }
            }

            ZeroMemory(&dd, sizeof(dd));
            dd.cb = sizeof(dd);
        }

        if (changed) {
            ChangeDisplaySettingsExA(nullptr, nullptr, nullptr, 0, nullptr);
            std::this_thread::sleep_for(250ms);
            RunSilentCommand("DisplaySwitch.exe /extend");
            SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY);
        }
    }

    void Shutdown() {
        if (!running_.exchange(false)) return;

        for (int idx : added_displays_) {
            std::printf("[VDD] Removing virtual display index %d...\n", idx);
            parsec_vdd::VddRemoveDisplay(vdd_handle_, idx);
        }
        added_displays_.clear();

        if (heartbeat_thread_.joinable()) {
            heartbeat_thread_.join();
        }
        if (vdd_handle_ && vdd_handle_ != INVALID_HANDLE_VALUE) {
            parsec_vdd::CloseDeviceHandle(vdd_handle_);
            vdd_handle_ = INVALID_HANDLE_VALUE;
        }
    }

private:
    static bool RunSilentCommand(const std::string& cmd_line, const char* work_dir = nullptr) {
        STARTUPINFOA si = { sizeof(si) };
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi = {};

        std::vector<char> mutable_cmd(cmd_line.begin(), cmd_line.end());
        mutable_cmd.push_back('\0');

        if (!CreateProcessA(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, work_dir, &si, &pi)) {
            return false;
        }
        WaitForSingleObject(pi.hProcess, 30000);
        DWORD exit_code = 1;
        GetExitCodeProcess(pi.hProcess, &exit_code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return (exit_code == 0);
    }

    HANDLE vdd_handle_ = INVALID_HANDLE_VALUE;
    std::atomic<bool> running_{false};
    std::thread heartbeat_thread_;
    std::vector<int> added_displays_;
};

} // namespace sonic::host
