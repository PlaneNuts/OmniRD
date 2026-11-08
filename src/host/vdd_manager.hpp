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

    bool EnsureDisplays(int target_total, int /*current_hardware*/ = 0) {
        if (!running_.load()) {
            if (!Initialize()) return false;
        }
        // Always provision the requested count (1 to 3) of dedicated Parsec Virtual Displays
        // so we never mix host basic/physical monitors with virtual displays!
        int needed = std::clamp(target_total, 1, 3);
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

    // Ensures Parsec Virtual Displays are set as the exclusive Primary & Extended desktop monitors,
    // detaching any low-resolution host VM/basic monitors to prevent mixing display types and screen flashing!
    static void EnsureExtendedDesktopLayout(int width = 1920, int height = 1080, int hz = 60) {
        // Collect all Parsec and non-Parsec display device names
        std::vector<std::string> parsec_devs;
        std::vector<std::string> host_devs;

        DISPLAY_DEVICEA dd = {};
        dd.cb = sizeof(dd);
        for (DWORD i = 0; EnumDisplayDevicesA(nullptr, i, &dd, 0); ++i) {
            if (dd.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER) {
                ZeroMemory(&dd, sizeof(dd));
                dd.cb = sizeof(dd);
                continue;
            }

            bool is_parsec = false;
            if (std::strstr(dd.DeviceString, "Parsec") != nullptr) {
                is_parsec = true;
            } else {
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
            } else {
                host_devs.push_back(dd.DeviceName);
            }

            ZeroMemory(&dd, sizeof(dd));
            dd.cb = sizeof(dd);
        }

        if (!parsec_devs.empty()) {
            std::printf("[VDD] Configuring %zu Parsec Virtual Display(s) as exclusive Primary/Extended desktop...\n",
                        parsec_devs.size());

            // 1. Configure 1st Parsec Virtual Display as PRIMARY at (0, 0)
            DEVMODEA dm = {};
            dm.dmSize = sizeof(dm);
            dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL;
            dm.dmPosition.x = 0;
            dm.dmPosition.y = 0;
            dm.dmPelsWidth = static_cast<DWORD>(width);
            dm.dmPelsHeight = static_cast<DWORD>(height);
            dm.dmDisplayFrequency = static_cast<DWORD>(hz);
            dm.dmBitsPerPel = 32;

            ChangeDisplaySettingsExA(parsec_devs[0].c_str(), &dm, nullptr,
                                     CDS_SET_PRIMARY | CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);

            // 2. Configure additional Parsec displays side-by-side at X = 1920, 3840...
            for (size_t p = 1; p < parsec_devs.size(); ++p) {
                dm.dmPosition.x = static_cast<LONG>(p * width);
                dm.dmPosition.y = 0;
                ChangeDisplaySettingsExA(parsec_devs[p].c_str(), &dm, nullptr,
                                         CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
            }

            // 3. Detach native host monitor(s) so Windows does not mirror or fight with 1024x768 basic VM display
            for (const auto& hdev : host_devs) {
                DEVMODEA dm_off = {};
                dm_off.dmSize = sizeof(dm_off);
                dm_off.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
                dm_off.dmPelsWidth = 0;
                dm_off.dmPelsHeight = 0;
                ChangeDisplaySettingsExA(hdev.c_str(), &dm_off, nullptr,
                                         CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
            }

            // 4. Commit desktop changes
            ChangeDisplaySettingsExA(nullptr, nullptr, nullptr, 0, nullptr);
            std::this_thread::sleep_for(250ms);
            RunSilentCommand("DisplaySwitch.exe /extend");
            SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY);
            return;
        }

        // Fallback: If no Parsec displays are installed, arrange whatever native displays exist
        RunSilentCommand("DisplaySwitch.exe /extend");
        SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY);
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
