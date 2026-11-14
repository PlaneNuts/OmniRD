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
#include "../common/logger.hpp"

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

    bool EnsureDisplays(int target_total, int width = 1920, int height = 1080, int hz = 60) {
        if (!running_.load()) {
            if (!Initialize()) return false;
        }
        int needed = std::clamp(target_total, 1, 3);
        bool changed = false;

        while (static_cast<int>(added_displays_.size()) < needed) {
            int idx = AddVirtualDisplay();
            if (idx < 0) break;
            changed = true;
        }
        while (static_cast<int>(added_displays_.size()) > needed) {
            int idx = added_displays_.back();
            added_displays_.pop_back();
            parsec_vdd::VddRemoveDisplay(vdd_handle_, idx);
            changed = true;
        }

        // Wait up to 2.0s for Windows PnP to expose the newly hot-plugged Parsec adapters
        auto deadline = std::chrono::steady_clock::now() + 2000ms;
        while (std::chrono::steady_clock::now() < deadline) {
            if (static_cast<int>(FindAllParsecDisplayNames(false).size()) >= needed) {
                break;
            }
            std::this_thread::sleep_for(100ms);
        }

        if (changed || static_cast<int>(FindAllParsecDisplayNames(true).size()) < needed) {
            EnsureExtendedDesktopLayout(width, height, hz, needed);
        }
        return changed;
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
        std::string vddinstall_bat = vdd_work_dir + "\\vddinstall.bat";

        if (GetFileAttributesA(inf.c_str()) != INVALID_FILE_ATTRIBUTES) {
            std::printf("[VDD] Auto-provisioning Parsec VDD driver into DriverStore...\n");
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

    int AddVirtualDisplay(int /*width*/ = 1920, int /*height*/ = 1080, int /*hz*/ = 60) {
        if (!vdd_handle_ || vdd_handle_ == INVALID_HANDLE_VALUE) return -1;

        int idx = parsec_vdd::VddAddDisplay(vdd_handle_);
        if (idx >= 0) {
            added_displays_.push_back(idx);
            std::printf("[VDD] Hot-plugged virtual display index %d.\n", idx);
            std::this_thread::sleep_for(150ms);
        }
        return idx;
    }

    static std::vector<std::string> FindAllParsecDisplayNames(bool attached_only) {
        std::vector<std::string> parsec_devs;
        DISPLAY_DEVICEA dd = {};
        dd.cb = sizeof(dd);
        for (DWORD i = 0; EnumDisplayDevicesA(nullptr, i, &dd, 0); ++i) {
            if (dd.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER) {
                ZeroMemory(&dd, sizeof(dd));
                dd.cb = sizeof(dd);
                continue;
            }
            if (attached_only && !(dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) {
                ZeroMemory(&dd, sizeof(dd));
                dd.cb = sizeof(dd);
                continue;
            }

            bool is_parsec = (std::strstr(dd.DeviceString, "Parsec") != nullptr);
            if (!is_parsec) {
                DISPLAY_DEVICEA dd_mon = {};
                dd_mon.cb = sizeof(dd_mon);
                if (EnumDisplayDevicesA(dd.DeviceName, 0, &dd_mon, 0)) {
                    if (std::strstr(dd_mon.DeviceString, "Parsec") != nullptr ||
                        std::strstr(dd_mon.DeviceID, "PSCCDD0") != nullptr ||
                        std::strstr(dd_mon.DeviceID, "Parsec") != nullptr) {
                        is_parsec = true;
                    }
                }
            }
            if (is_parsec) {
                parsec_devs.push_back(dd.DeviceName);
            }
            ZeroMemory(&dd, sizeof(dd));
            dd.cb = sizeof(dd);
        }
        return parsec_devs;
    }

    // Ensures Parsec Virtual Displays are attached & arranged as Primary & Extended desktop monitors,
    // supporting 1-3 client monitors even when the host has 0 or 1 physical monitor plugged in.
    static void EnsureExtendedDesktopLayout(int width = 1920, int height = 1080, int hz = 60, int target_count = 3) {
        std::vector<std::string> parsec_devs = FindAllParsecDisplayNames(false);
        if (static_cast<int>(parsec_devs.size()) > target_count) {
            parsec_devs.resize(static_cast<size_t>(target_count));
        }

        std::vector<std::string> attached_devs = FindAllParsecDisplayNames(true);
        SONIC_LOG_INFO("[VDD] EnumDisplayDevices found %zu Parsec display(s) (%zu attached)",
                       parsec_devs.size(), attached_devs.size());

        if (!parsec_devs.empty()) {
            // Wake any newly hot-plugged virtual outputs first if Windows left them unattached
            if (attached_devs.size() < parsec_devs.size()) {
                SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY);
                std::this_thread::sleep_for(250ms);
            }

            std::printf("[VDD] Configuring %zu Parsec Virtual Display(s) (%dx%d @ %dHz) as Primary/Extended desktop...\n",
                        parsec_devs.size(), width, height, hz);

            auto apply_mode = [&](const char* dev_name, LONG pos_x, LONG pos_y, bool is_primary) {
                DEVMODEA dm = {};
                dm.dmSize = sizeof(dm);
                dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL;
                dm.dmPosition.x = pos_x;
                dm.dmPosition.y = pos_y;
                dm.dmPelsWidth = static_cast<DWORD>(width);
                dm.dmPelsHeight = static_cast<DWORD>(height);
                dm.dmDisplayFrequency = static_cast<DWORD>(hz);
                dm.dmBitsPerPel = 32;

                DWORD flags = CDS_UPDATEREGISTRY | CDS_NORESET | (is_primary ? CDS_SET_PRIMARY : 0);
                LONG rc = ChangeDisplaySettingsExA(dev_name, &dm, nullptr, flags, nullptr);
                if (rc != DISP_CHANGE_SUCCESSFUL && hz != 60) {
                    dm.dmDisplayFrequency = 60;
                    ChangeDisplaySettingsExA(dev_name, &dm, nullptr, flags, nullptr);
                }
            };

            apply_mode(parsec_devs[0].c_str(), 0, 0, true);
            for (size_t p = 1; p < parsec_devs.size(); ++p) {
                apply_mode(parsec_devs[p].c_str(), static_cast<LONG>(p * width), 0, false);
            }

            // Commit desktop layout cleanly (do NOT call SetDisplayConfig after ChangeDisplaySettingsExA,
            // which can revert positions or detach newly configured virtual screens).
            ChangeDisplaySettingsExA(nullptr, nullptr, nullptr, 0, nullptr);
            SONIC_LOG_VDD(LOG_LEVEL_INFO, "Extended desktop topology applied with %zu Parsec Virtual Display(s)", parsec_devs.size());
            return;
        }

        // Fallback: If Parsec VDD is unavailable, arrange whatever native displays exist
        SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY);
        SONIC_LOG_VDD(LOG_LEVEL_INFO, "Extended desktop topology applied to native displays");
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
