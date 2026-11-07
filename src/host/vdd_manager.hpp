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
// Hot-plugs virtual displays and maintains the mandatory <100ms heartbeat.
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
        return !added_displays_.empty();
    }

    bool Initialize() {
        parsec_vdd::DeviceStatus status = parsec_vdd::QueryDeviceStatus(
            &parsec_vdd::VDD_CLASS_GUID, parsec_vdd::VDD_HARDWARE_ID);

        if (status != parsec_vdd::DEVICE_OK) {
            std::printf("[VDD] Parsec VDD not ready (status=%d). Continuing with physical displays only.\n", status);
            return false;
        }

        vdd_handle_ = parsec_vdd::OpenDeviceHandle(&parsec_vdd::VDD_ADAPTER_GUID);
        if (!vdd_handle_ || vdd_handle_ == INVALID_HANDLE_VALUE) {
            std::printf("[VDD] Failed to open Parsec VDD device handle.\n");
            return false;
        }

        int version = parsec_vdd::VddVersion(vdd_handle_);
        std::printf("[VDD] Connected to Parsec VDD (v0.%d)\n", version);

        running_.store(true);
        heartbeat_thread_ = std::thread([this]() {
            while (running_.load(std::memory_order_relaxed)) {
                parsec_vdd::VddUpdate(vdd_handle_);
                std::this_thread::sleep_for(80ms);
            }
        });

        return true;
    }

    int AddVirtualDisplay(int width = 1920, int height = 1080, int hz = 60) {
        if (!vdd_handle_ || vdd_handle_ == INVALID_HANDLE_VALUE) return -1;

        int idx = parsec_vdd::VddAddDisplay(vdd_handle_);
        if (idx >= 0) {
            added_displays_.push_back(idx);
            std::printf("[VDD] Hot-plugged virtual display index %d. Waiting for Windows topology update...\n", idx);
            std::this_thread::sleep_for(600ms);
            ExtendDesktopToNewDisplays(width, height, hz);
        }
        return idx;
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
    static void ExtendDesktopToNewDisplays(int width, int height, int hz) {
        DISPLAY_DEVICEA dd = {};
        dd.cb = sizeof(dd);
        int max_right = 0;

        // 1. Find rightmost edge of currently active desktop displays
        for (DWORD i = 0; EnumDisplayDevicesA(nullptr, i, &dd, 0); ++i) {
            if (dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) {
                DEVMODEA dm = {};
                dm.dmSize = sizeof(dm);
                if (EnumDisplaySettingsA(dd.DeviceName, ENUM_CURRENT_SETTINGS, &dm)) {
                    int right = dm.dmPosition.x + static_cast<int>(dm.dmPelsWidth);
                    if (right > max_right) max_right = right;
                }
            }
            ZeroMemory(&dd, sizeof(dd));
            dd.cb = sizeof(dd);
        }

        // 2. Attach any newly plugged unattached displays to the right edge
        for (DWORD i = 0; EnumDisplayDevicesA(nullptr, i, &dd, 0); ++i) {
            if (!(dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) &&
                (dd.StateFlags & DISPLAY_DEVICE_ACTIVE || std::strstr(dd.DeviceString, "Parsec") != nullptr)) {
                DEVMODEA dm = {};
                dm.dmSize = sizeof(dm);
                dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL;
                dm.dmPosition.x = max_right;
                dm.dmPosition.y = 0;
                dm.dmPelsWidth = width;
                dm.dmPelsHeight = height;
                dm.dmDisplayFrequency = hz;
                dm.dmBitsPerPel = 32;

                LONG res = ChangeDisplaySettingsExA(
                    dd.DeviceName, &dm, nullptr, CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
                if (res == DISP_CHANGE_SUCCESSFUL) {
                    ChangeDisplaySettingsExA(nullptr, nullptr, nullptr, 0, nullptr);
                    std::printf("[VDD] Extended desktop onto %s (%dx%d @ %dHz at X=%d)\n",
                                dd.DeviceName, width, height, hz, max_right);
                    max_right += width;
                }
            }
            ZeroMemory(&dd, sizeof(dd));
            dd.cb = sizeof(dd);
        }
    }

    HANDLE vdd_handle_ = INVALID_HANDLE_VALUE;
    std::atomic<bool> running_{false};
    std::thread heartbeat_thread_;
    std::vector<int> added_displays_;
};

} // namespace sonic::host

