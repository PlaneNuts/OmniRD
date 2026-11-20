#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <mmsystem.h>
#include <cstring>

#pragma comment(lib, "winmm.lib")

namespace omni::common {

// Explicit GUID definitions to avoid <initguid.h> ordering pitfalls across TUs.
// GUID_CONSOLE_DISPLAY_STATE: {6FE69556-704A-47A0-8F24-C28D936FDA47} (0=Off, 1=On, 2=Dimmed)
inline constexpr GUID kGuidConsoleDisplayState = {
    0x6fe69556, 0x704a, 0x47a0, { 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47 }
};

// GUID_SESSION_DISPLAY_STATUS: {2B84C20E-AD23-4DDF-93DB-05FFBD7EFCA5} (0=Off, 1=On, 2=Dimmed)
inline constexpr GUID kGuidSessionDisplayStatus = {
    0x2b84c20e, 0xad23, 0x4ddf, { 0x93, 0xdb, 0x05, 0xff, 0xbd, 0x7e, 0xfc, 0xa5 }
};

// GUID_MONITOR_POWER_ON: {02731015-4510-4526-99E6-E5A17EBD1AEA} (0=Off, nonzero=On)
inline constexpr GUID kGuidMonitorPowerOn = {
    0x02731015, 0x4510, 0x4526, { 0x99, 0xe6, 0xe5, 0xa1, 0x7e, 0xbd, 0x1a, 0xea }
};

struct HostPowerState {
    bool display_off = false;
    bool suspended   = false;
    bool dimmed      = false;

    bool ShouldSuppressDisplayWork() const {
        return display_off || suspended;
    }

    // Updates state from WM_POWERBROADCAST; returns true when ShouldSuppressDisplayWork() changes.
    bool HandlePowerBroadcast(WPARAM wparam, LPARAM lparam) {
        const bool prev_suppress = ShouldSuppressDisplayWork();

        if (wparam == PBT_APMSUSPEND) {
            suspended = true;
            display_off = true;
            dimmed = false;
        } else if (wparam == PBT_APMRESUMEAUTOMATIC) {
            suspended = false;
        } else if (wparam == PBT_APMRESUMESUSPEND) {
            suspended = false;
            display_off = false;
            dimmed = false;
        } else if (wparam == PBT_POWERSETTINGCHANGE && lparam != 0) {
            const auto* pbs = reinterpret_cast<const POWERBROADCAST_SETTING*>(lparam);
            if (pbs->DataLength >= sizeof(DWORD)) {
                DWORD val = 1;
                std::memcpy(&val, pbs->Data, sizeof(DWORD));
                if (IsEqualGUID(pbs->PowerSetting, kGuidConsoleDisplayState) ||
                    IsEqualGUID(pbs->PowerSetting, kGuidSessionDisplayStatus)) {
                    if (val == 0) {
                        display_off = true;
                        dimmed = false;
                    } else if (val == 2) {
                        display_off = false;
                        dimmed = true;
                    } else {
                        display_off = false;
                        dimmed = false;
                        suspended = false;
                    }
                } else if (IsEqualGUID(pbs->PowerSetting, kGuidMonitorPowerOn)) {
                    display_off = (val == 0);
                    if (!display_off) {
                        dimmed = false;
                        suspended = false;
                    }
                }
            }
        }

        return prev_suppress != ShouldSuppressDisplayWork();
    }
};

// Enables 1ms multimedia timer resolution strictly while actively streaming with awake displays,
// releasing it immediately when disconnected or when Windows puts displays to sleep.
class HighResTimerController {
public:
    HighResTimerController() = default;
    ~HighResTimerController() { SetActive(false); }

    HighResTimerController(const HighResTimerController&) = delete;
    HighResTimerController& operator=(const HighResTimerController&) = delete;

    void SetActive(bool enable) {
        if (enable == active_) return;
        if (enable) {
            if (timeBeginPeriod(1) == TIMERR_NOERROR) {
                active_ = true;
            }
        } else {
            timeEndPeriod(1);
            active_ = false;
        }
    }

    bool IsActive() const { return active_; }

private:
    bool active_ = false;
};

} // namespace omni::common
