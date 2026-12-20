#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <mmsystem.h>
#include <iphlpapi.h>
#include <wtsapi32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "debug_console.hpp"
#include "desktop_utils.hpp"
#include "dxgi_capturer.hpp"
#include "host_audio_capturer.hpp"
#include "nvenc_encoder.hpp"
#include "protocol.h"
#include "sys_metrics.hpp"
#include "time_utils.h"
#include "udp_streamer.hpp"
#include "vdd_manager.hpp"
#include "startup_manager.hpp"
#include "theme_manager.hpp"
#include "themed_ui.hpp"
#include "version.h"
#include "../common/host_state.hpp"
#include "../common/logger.hpp"
#include "../common/power_policy.hpp"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "wtsapi32.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

using namespace std::chrono_literals;
using namespace omni;
using namespace omni::host;

constexpr UINT WM_TRAYICON       = WM_APP + 50;
constexpr int  ID_TRAY_OPEN       = 2001;
constexpr int  ID_TRAY_DISCONNECT = 2002;
constexpr int  ID_TRAY_STOP       = 2003;
constexpr int  ID_TRAY_LOGS       = 2004;
constexpr int  ID_TRAY_CLEAR_LOGS = 2005;

static std::atomic<bool> g_running{true};
static HWND g_host_hwnd = nullptr;
static HWND g_lbl_displays = nullptr;
static HWND g_lbl_status = nullptr;
static HWND g_lbl_stats = nullptr;
static HWND g_chk_console = nullptr;
static HWND g_chk_startup = nullptr;
static HWND g_chk_enhanced_log = nullptr;
static UINT g_wm_taskbar_created = 0;
static NOTIFYICONDATAA g_tray_nid = {};
static bool g_tray_added = false;
static HANDLE g_show_dash_event = nullptr;
static HANDLE g_graceful_exit_event = nullptr;
static std::atomic<bool> g_handoff_exit{false};
static std::atomic<bool> g_local_unlock_event{false};
static std::atomic<bool> g_saw_session_lock_event{false};

// Helper to determine the Host PC's primary LAN IPv4 address
static std::string GetLocalLanIp() {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == INVALID_SOCKET) return "127.0.0.1";

    sockaddr_in remote = {};
    remote.sin_family = AF_INET;
    remote.sin_port = htons(53);
    inet_pton(AF_INET, "8.8.8.8", &remote.sin_addr);

    std::string ip = "127.0.0.1";
    if (connect(s, reinterpret_cast<const sockaddr*>(&remote), sizeof(remote)) == 0) {
        sockaddr_in local = {};
        int len = sizeof(local);
        if (getsockname(s, reinterpret_cast<sockaddr*>(&local), &len) == 0) {
            char buf[INET_ADDRSTRLEN] = {};
            if (inet_ntop(AF_INET, &local.sin_addr, buf, sizeof(buf))) {
                ip = buf;
            }
        }
    }
    closesocket(s);
    return ip;
}

static std::string GetHostComputerName() {
    char buf[64] = "OMNI-HOST";
    DWORD sz = sizeof(buf);
    GetComputerNameA(buf, &sz);
    return std::string(buf);
}

static BOOL WINAPI ConsoleCtrlHandler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT) {
        g_running.store(false);
        if (g_host_hwnd) PostMessageA(g_host_hwnd, WM_DESTROY, 0, 0);
        return TRUE;
    }
    // Ignore CTRL_LOGOFF_EVENT so SYSTEM service/agent doesn't abort on user logoff
    if (ctrl_type == CTRL_LOGOFF_EVENT) {
        return TRUE;
    }
    return FALSE;
}

struct HostDashboardInfo {
    std::string hostname;
    std::string lan_ip;
    std::string access_code;
    std::string gpu_name;
    uint16_t input_port = DEFAULT_INPUT_UDP_PORT;
    uint16_t video_port = DEFAULT_VIDEO_UDP_PORT;
    size_t monitor_count = 0;
};

static HostDashboardInfo g_dash_info;
static HWND g_lbl_pin = nullptr;
static omni::common::ThemePreference g_host_theme_pref = omni::common::ThemePreference::System;
static omni::common::ThemePalette g_host_palette{};
static omni::common::ThemedBrushSet g_host_brushes{};
static omni::common::UiFontSet g_host_fonts{};
static omni::common::TopBarBtn g_host_hovered_top = omni::common::TopBarBtn::None;

static void ApplyHostTheme(HWND hwnd, omni::common::ThemePreference pref, bool persist) {
    g_host_theme_pref = pref;
    if (persist) {
        omni::common::SaveThemePreference(pref);
    }
    g_host_palette = omni::common::ResolveThemePalette(pref, omni::common::DetectOsLightTheme());
    g_host_brushes.Rebuild(g_host_palette);
    g_host_fonts.Rebuild(g_host_palette.is_dark);
    if (hwnd) {
        omni::common::ApplyModernWindowChrome(hwnd, g_host_palette, 14, true);
        omni::common::ApplyFontsRecursive(hwnd, g_host_fonts);
        omni::common::ApplyControlThemeRecursive(hwnd, g_host_palette.is_dark);
        InvalidateRect(hwnd, nullptr, TRUE);
        UpdateWindow(hwnd);
    }
}

static omni::host::HostNetworkEngine* g_net_engine_ptr = nullptr;
static std::atomic<bool> g_host_displays_awake{true};
static omni::common::HostPowerState g_host_power_state;
static std::mutex g_host_power_mutex;
static omni::common::HighResTimerController g_high_res_timer;

// Wakes Windows display power immediately when an authenticated remote client connects
// (so capture does not stay paused in OFF/SUSPENDED waiting for the user to jiggle the mouse!).
static void WakeHostDisplayForRemoteClient() {
    SetThreadExecutionState(ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
    {
        std::lock_guard<std::mutex> lk(g_host_power_mutex);
        g_host_power_state.display_off = false;
        g_host_power_state.suspended = false;
        g_host_power_state.dimmed = false;
    }
    bool was_asleep = !g_host_displays_awake.exchange(true, std::memory_order_release);
    INPUT wake_in = {};
    wake_in.type = INPUT_MOUSE;
    wake_in.mi.dx = 0;
    wake_in.mi.dy = 0;
    wake_in.mi.dwFlags = MOUSEEVENTF_MOVE;
    wake_in.mi.dwExtraInfo = OMNI_INJECTED_INPUT_TAG;
    SendInput(1, &wake_in, sizeof(INPUT));
    if (was_asleep) {
        g_high_res_timer.SetActive(true);
        OMNI_LOG_INFO("[Power] Woke Host display power for connecting remote client.");
    }
}

struct HostStreamPipeline {
    std::mutex pipeline_mutex;
    std::vector<std::unique_ptr<DxgiDisplayCapturer>> capturers;
    std::vector<std::unique_ptr<NvencD3D11Encoder>> encoders;
    std::vector<std::thread> capture_threads;
    TopologyPacket topo = {};
    omni::host::HostNetworkEngine* net_engine = nullptr;
    uint32_t bitrate_mbps = 35;
    std::string gpu_name;
    std::atomic<bool> client_hdr_enabled_{false};

    void Initialize(omni::host::HostNetworkEngine* engine, uint32_t bitrate, const std::string& gpu) {
        net_engine = engine;
        bitrate_mbps = bitrate;
        gpu_name = gpu;
        std::memcpy(topo.magic, "OMRD", 4);
    }

    void UpdateClientHdrCaps(bool hevc_supported, bool hdr10_display, bool hdr_requested) {
        bool host_hevc10_ok = false;
        {
            std::lock_guard<std::mutex> lock(pipeline_mutex);
            if (!capturers.empty() && capturers[0] && capturers[0]->GetDevice()) {
                host_hevc10_ok = NvencD3D11Encoder::IsHevcMain10Supported(capturers[0]->GetDevice());
            }
        }
        bool want_hdr = hevc_supported && hdr10_display && hdr_requested && host_hevc10_ok;
        bool prev = client_hdr_enabled_.exchange(want_hdr, std::memory_order_acq_rel);
        OMNI_LOG_INFO("[Pipeline] Client HDR caps updated: hevc=%d hdr10_disp=%d req=%d host_hevc10=%d -> allow_hdr10=%d (prev=%d)",
                       hevc_supported ? 1 : 0, hdr10_display ? 1 : 0, hdr_requested ? 1 : 0,
                       host_hevc10_ok ? 1 : 0, want_hdr ? 1 : 0, prev ? 1 : 0);
        MttVddManager::Instance().SetHdrDesired(want_hdr);
        if (want_hdr != prev) {
            std::lock_guard<std::mutex> lock(pipeline_mutex);
            for (size_t i = 0; i < capturers.size() && i < encoders.size(); ++i) {
                if (capturers[i] && encoders[i] && capturers[i]->IsHdrActive()) {
                    encoders[i]->Shutdown();
                    uint32_t stream_bitrate = (capturers.size() >= 3)
                        ? std::clamp<uint32_t>(bitrate_mbps * 2 / 3, 16, 25)
                        : ((capturers.size() == 2) ? std::clamp<uint32_t>(bitrate_mbps * 4 / 5, 20, 30) : bitrate_mbps);
                    encoders[i]->Initialize(
                        capturers[i]->GetDevice(),
                        capturers[i]->GetTargetTexture(),
                        capturers[i]->GetWidth(),
                        capturers[i]->GetHeight(),
                        240,
                        stream_bitrate * 1'000'000,
                        want_hdr);
                    encoders[i]->ForceIdr();
                }
            }
        }
    }

    size_t GetDesiredMonitors() const { return desired_monitors_; }
    bool IsVirtualOnlyActive() const { return current_virtual_only_.load(std::memory_order_acquire); }
    bool IsEnsureWorkerActive() const { return ensure_worker_active_.load(std::memory_order_acquire); }

    void RequestMonitorsAsync(size_t requested_count) {
        RequestModeAndMonitorsAsync(requested_count, pending_virtual_only_.load(std::memory_order_acquire), false);
    }

    void RequestModeAndMonitorsAsync(size_t requested_count, bool virtual_only, bool lock_after_virtual_ready = false) {
        if (!g_running.load(std::memory_order_relaxed)) return;
        size_t clamped = std::clamp<size_t>(requested_count, 1, 3);
        desired_monitors_.store(clamped, std::memory_order_release);
        pending_target_monitors_.store(clamped, std::memory_order_release);
        pending_virtual_only_.store(virtual_only, std::memory_order_release);
        if (lock_after_virtual_ready) {
            pending_lock_after_vonly_.store(true, std::memory_order_release);
        } else if (!virtual_only) {
            pending_lock_after_vonly_.store(false, std::memory_order_release);
        }

        // Fast-path: if mode and stream count are already satisfied (and no pending lock), return cleanly
        if (!pending_lock_after_vonly_.load(std::memory_order_acquire) &&
            virtual_only == current_virtual_only_.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lock(pipeline_mutex);
            if (capturers.size() >= clamped) {
                return;
            }
        }

        if (ensure_worker_active_.exchange(true, std::memory_order_acq_rel)) {
            return; // Existing worker will loop and handle updated targets
        }

        std::lock_guard<std::mutex> wlock(ensure_worker_mutex_);
        if (ensure_worker_thread_.joinable()) {
            ensure_worker_thread_.join();
        }
        ensure_worker_thread_ = std::thread([this]() {
            int pnp_retry = 0;
            while (g_running.load(std::memory_order_relaxed)) {
                size_t target = pending_target_monitors_.load(std::memory_order_acquire);
                bool want_vonly = pending_virtual_only_.load(std::memory_order_acquire);
                bool lock_after = pending_lock_after_vonly_.exchange(false, std::memory_order_acq_rel);
                if (want_vonly != current_virtual_only_.load(std::memory_order_acquire) || lock_after) {
                    ReconfigureStreams(target, want_vonly, lock_after);
                } else {
                    EnsureStreams(target, want_vonly);
                }
                size_t latest = pending_target_monitors_.load(std::memory_order_acquire);
                bool latest_vonly = pending_virtual_only_.load(std::memory_order_acquire);
                bool latest_lock = pending_lock_after_vonly_.load(std::memory_order_acquire);
                size_t cur_caps = 0;
                {
                    std::lock_guard<std::mutex> lock(pipeline_mutex);
                    cur_caps = capturers.size();
                }
                if (latest_lock) {
                    continue;
                }
                if (latest_vonly == current_virtual_only_.load(std::memory_order_acquire) && cur_caps >= latest) {
                    break;
                }
                if (!ParsecVddManager::IsRemoteRdpSessionActive() && pnp_retry < 2) {
                    ++pnp_retry;
                    std::this_thread::sleep_for(400ms);
                    std::lock_guard<std::mutex> life_lk(lifecycle_mutex_);
                    last_ensure_attempt_ = std::chrono::steady_clock::time_point{};
                    continue;
                }
                break;
            }
            ensure_worker_active_.store(false, std::memory_order_release);
        });
    }

    void StopAndRestoreForDisconnect(bool lock_workstation_after) {
        desired_monitors_.store(1, std::memory_order_release);
        pending_target_monitors_.store(1, std::memory_order_release);
        pending_virtual_only_.store(false, std::memory_order_release);
        pending_lock_after_vonly_.store(false, std::memory_order_release);

        std::lock_guard<std::mutex> life_lk(lifecycle_mutex_);
        StopStreamsOnlyLocked();
        if (lock_workstation_after) {
            bool lock_ok = HostStartupManager::LockConsoleWorkStation();
            OMNI_LOG_ACT("HostSessionLockOnDisconnect: locked=%d", lock_ok ? 1 : 0);
            if (lock_ok) {
                auto lock_deadline = std::chrono::steady_clock::now() + 450ms;
                while (IsInputDesktopDefault() && std::chrono::steady_clock::now() < lock_deadline) {
                    std::this_thread::sleep_for(25ms);
                }
                SwitchThreadToInputDesktop();
            }
        }
        ParsecVddManager::Instance().RestorePhysicalDisplays(true, /*skip_window_migration=*/lock_workstation_after);
        ParsecVddManager::Instance().RemoveAllVirtualDisplays();
        current_virtual_only_.store(false, std::memory_order_release);
        streams_running_.store(true, std::memory_order_release);
        last_ensure_attempt_ = std::chrono::steady_clock::time_point{};
        last_attempted_target_ = 0;
        EnsureStreamsLocked(1, false);
    }

    void ReconfigureStreams(size_t target_count, bool virtual_only, bool lock_workstation_after = false) {
        std::lock_guard<std::mutex> life_lk(lifecycle_mutex_);
        OMNI_LOG_INFO("[Pipeline] Reconfiguring streams (target=%zu, virtual_only=%d, lock=%d)...",
                       target_count, virtual_only ? 1 : 0, lock_workstation_after ? 1 : 0);
        StopStreamsOnlyLocked();
        if (!virtual_only) {
            if (lock_workstation_after) {
                bool lock_ok = HostStartupManager::LockConsoleWorkStation();
                OMNI_LOG_ACT("HostSessionLockOnDisconnect: locked=%d", lock_ok ? 1 : 0);
                if (lock_ok) {
                    auto lock_deadline = std::chrono::steady_clock::now() + 450ms;
                    while (IsInputDesktopDefault() && std::chrono::steady_clock::now() < lock_deadline) {
                        std::this_thread::sleep_for(25ms);
                    }
                    SwitchThreadToInputDesktop();
                }
            }
            ParsecVddManager::Instance().RestorePhysicalDisplays(true, /*skip_window_migration=*/lock_workstation_after);
            ParsecVddManager::Instance().RemoveAllVirtualDisplays();
            current_virtual_only_.store(false, std::memory_order_release);
        }
        streams_running_.store(true, std::memory_order_release);
        last_ensure_attempt_ = std::chrono::steady_clock::time_point{};
        last_attempted_target_ = 0;
        EnsureStreamsLocked(target_count, virtual_only, virtual_only ? lock_workstation_after : false);
    }

    void EnsureStreams(size_t requested_count, bool virtual_only = false) {
        std::lock_guard<std::mutex> life_lk(lifecycle_mutex_);
        EnsureStreamsLocked(requested_count, virtual_only, false);
    }

    void EnsureStreamsLocked(size_t requested_count, bool virtual_only, bool lock_after_virtual_ready = false) {
        if (!g_host_displays_awake.load(std::memory_order_acquire) &&
            !lock_after_virtual_ready &&
            (!net_engine || !net_engine->HasActiveClient())) {
            return; // Respect Windows idle display-off state when no client is active
        }
        if (in_ensure_streams_.exchange(true)) return;
        struct Guard {
            std::atomic<bool>& f;
            ~Guard() { f.store(false); }
        } guard{ in_ensure_streams_ };
        size_t target_count = std::clamp<size_t>(requested_count, 1, 3);
        desired_monitors_.store(target_count, std::memory_order_release);

        size_t cur_count = 0;
        std::string local_gpu_name;
        {
            std::lock_guard<std::mutex> lock(pipeline_mutex);
            cur_count = capturers.size();
            local_gpu_name = gpu_name;
            if (!lock_after_virtual_ready &&
                cur_count >= target_count &&
                virtual_only == current_virtual_only_.load(std::memory_order_acquire)) {
                SyncTopologyFromDesktopLocked(false);
                return; // Fast-path: requested streams & mode are already active; topology stays live-synced
            }
        }

        auto now = std::chrono::steady_clock::now();
        if (!lock_after_virtual_ready &&
            cur_count > 0 &&
            virtual_only == current_virtual_only_.load(std::memory_order_acquire) &&
            target_count <= last_attempted_target_ &&
            last_ensure_attempt_.time_since_epoch().count() != 0 &&
            std::chrono::duration_cast<std::chrono::seconds>(now - last_ensure_attempt_).count() < 3) {
            return; // Rate-limit keepalive retries without blocking when client requests MORE monitors
        }
        last_ensure_attempt_ = now;
        last_attempted_target_ = target_count;

        SwitchThreadToInputDesktop();

        // Provision Parsec Virtual Displays BEFORE locking workstation & starting capture so
        // physical displays detach while still shielded and Winlogon opens strictly on Parsec VDD.
        OMNI_LOG_INFO("[Pipeline] Client requested %zu monitor(s) (virtual_only=%d). Active capturers: %zu. Ensuring dedicated Parsec VDD...",
                       requested_count, virtual_only ? 1 : 0, cur_count);
        std::printf("[Pipeline] Client requested %zu monitor(s) (%s). Ensuring dedicated Parsec Virtual Displays...\n",
                    target_count, virtual_only ? "Virtual-Only" : "Mirror+Extend");
        bool displays_changed = false;
        {
            struct VddSetupGuard {
                VddSetupGuard() { ParsecVddManager::Instance().SetVirtualSetupInProgress(true); }
                ~VddSetupGuard() { ParsecVddManager::Instance().SetVirtualSetupInProgress(false); }
            } vdd_setup_guard;
            displays_changed = ParsecVddManager::Instance().EnsureDisplays(
                static_cast<int>(target_count), 1920, 1080, 60, virtual_only);
        }
        bool pending_res_applied = ParsecVddManager::Instance().ApplyPendingClientResolutions();
        if (displays_changed || pending_res_applied) {
            auto ready_deadline = std::chrono::steady_clock::now() + 2000ms;
            while (std::chrono::steady_clock::now() < ready_deadline) {
                auto probe = EnumerateActiveOutputs(nullptr, virtual_only);
                if (probe.size() >= target_count) break;
                std::this_thread::sleep_for(50ms);
            }
            // Brief settle after MttVDD/detach/resolution commit so DXGI Desktop Duplication opens without 0x887A0026 reset
            std::this_thread::sleep_for(150ms);
        }
        bool vonly_achieved = !virtual_only ||
                              ParsecVddManager::Instance().IsVirtualOnlyActive() ||
                              !ParsecVddManager::FindAllParsecDisplayNames(true).empty();
        current_virtual_only_.store(virtual_only && vonly_achieved, std::memory_order_release);

        if (lock_after_virtual_ready) {
            bool lock_ok = HostStartupManager::LockConsoleWorkStation();
            OMNI_LOG_ACT("HostSessionLockAfterVirtualReady: locked=%d vonly_achieved=%d",
                          lock_ok ? 1 : 0, vonly_achieved ? 1 : 0);
            if (lock_ok) {
                auto lock_deadline = std::chrono::steady_clock::now() + 450ms;
                while (IsInputDesktopDefault() && std::chrono::steady_clock::now() < lock_deadline) {
                    std::this_thread::sleep_for(25ms);
                }
                SwitchThreadToInputDesktop();
                OMNI_LOG_NET(LOG_LEVEL_INFO, "Post-virtual-detach Winlogon transition check: active_default=%d",
                              IsInputDesktopDefault() ? 1 : 0);
            }
        }

        auto outputs = EnumerateActiveOutputs(&local_gpu_name, virtual_only);
        OMNI_LOG_INFO("[Pipeline] EnumerateActiveOutputs found %zu output(s) on GPU '%s'", outputs.size(), local_gpu_name.c_str());
        {
            ANIMATIONINFO anim{ sizeof(ANIMATIONINFO), 0 };
            BOOL anim_ok = SystemParametersInfoA(SPI_GETANIMATION, sizeof(anim), &anim, 0);
            BOOL client_anim = TRUE;
            BOOL ca_ok = SystemParametersInfoA(SPI_GETCLIENTAREAANIMATION, 0, &client_anim, 0);
            OMNI_LOG_INFO("[Session] Desktop animations: iMinAnimate=%d (ok=%d) ClientArea=%d (ok=%d) virtual_only=%d",
                          anim.iMinAnimate, anim_ok ? 1 : 0, client_anim ? 1 : 0, ca_ok ? 1 : 0,
                          virtual_only ? 1 : 0);
            bool restored_any_anim = false;
            if (anim_ok && anim.iMinAnimate == 0) {
                anim.iMinAnimate = 1;
                SystemParametersInfoA(SPI_SETANIMATION, sizeof(anim), &anim, SPIF_UPDATEINIFILE);
                restored_any_anim = true;
                OMNI_LOG_INFO("[Session] Restored Windows minimize/restore animation (iMinAnimate=1).");
            }
            if (ca_ok && !client_anim) {
                SystemParametersInfoA(SPI_SETCLIENTAREAANIMATION, 0,
                                      reinterpret_cast<void*>(static_cast<uintptr_t>(TRUE)),
                                      SPIF_UPDATEINIFILE);
                restored_any_anim = true;
                OMNI_LOG_INFO("[Session] Restored Windows client-area animations (ClientArea=1).");
            }
            // Ensure Explorer TaskbarAnimations=1 in interactive user HKCU (often cleared by prior RDP sessions)
            {
                HKEY hAdv = nullptr;
                if (RegOpenKeyExA(HKEY_CURRENT_USER,
                                  "Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced",
                                  0, KEY_QUERY_VALUE | KEY_SET_VALUE, &hAdv) == ERROR_SUCCESS && hAdv) {
                    DWORD tb_anim = 1, sz = sizeof(tb_anim), type = 0;
                    if (RegQueryValueExA(hAdv, "TaskbarAnimations", nullptr, &type,
                                         reinterpret_cast<LPBYTE>(&tb_anim), &sz) == ERROR_SUCCESS &&
                        type == REG_DWORD && tb_anim == 0) {
                        tb_anim = 1;
                        RegSetValueExA(hAdv, "TaskbarAnimations", 0, REG_DWORD,
                                       reinterpret_cast<const BYTE*>(&tb_anim), sizeof(tb_anim));
                        restored_any_anim = true;
                        OMNI_LOG_INFO("[Session] Restored Explorer TaskbarAnimations=1.");
                    }
                    RegCloseKey(hAdv);
                }
            }
            if (restored_any_anim) {
                SendNotifyMessageA(HWND_BROADCAST, WM_SETTINGCHANGE, 0,
                                   reinterpret_cast<LPARAM>("WindowMetrics"));
            }
        }
        for (size_t o = 0; o < outputs.size(); ++o) {
            OMNI_LOG_INFO("  Output #%zu: device='%S', coords=(%ld,%ld,%ld,%ld)",
                           o, outputs[o].device_name.c_str(),
                           outputs[o].desktop_coords.left, outputs[o].desktop_coords.top,
                           outputs[o].desktop_coords.right, outputs[o].desktop_coords.bottom);
        }

        size_t available = std::min<size_t>(outputs.size(), target_count);

        // If display topology changed or any existing capturer points to a stale/removed output
        // (e.g. MttVDD restarted from \\.\DISPLAY35 -> DISPLAY36+DISPLAY37), rebuild ALL streams
        // cleanly BEFORE acquiring pipeline_mutex (avoids recursive lock & resets streams_running_=true)!
        bool need_full_rebuild = false;
        size_t prev_cap_count = 0;
        {
            std::lock_guard<std::mutex> check_lk(pipeline_mutex);
            prev_cap_count = capturers.size();
            need_full_rebuild = displays_changed && !capturers.empty();
            if (!need_full_rebuild && !capturers.empty()) {
                for (const auto& existing : capturers) {
                    bool still_present = false;
                    for (size_t o = 0; o < available; ++o) {
                        if (!outputs[o].device_name.empty() &&
                            existing->GetInfo().device_name == outputs[o].device_name) {
                            still_present = true;
                            break;
                        }
                    }
                    if (!still_present) {
                        need_full_rebuild = true;
                        break;
                    }
                }
            }
        }
        if (need_full_rebuild) {
            OMNI_LOG_INFO("[Pipeline] Rebuilding all %zu active stream(s) cleanly after display topology change (outputs=%zu)",
                           prev_cap_count, outputs.size());
            StopStreamsOnlyLocked();
            streams_running_.store(true, std::memory_order_release);
        }

        std::lock_guard<std::mutex> lock(pipeline_mutex);
        gpu_name = local_gpu_name;

        if (available <= capturers.size()) {
            OMNI_LOG_WARN("[Pipeline] Cannot add more streams yet: outputs=%zu, target=%zu, active_capturers=%zu",
                           outputs.size(), target_count, capturers.size());
            return;
        }

        const omni::common::HostStreamTuning stream_tuning = omni::common::LoadHostStreamTuning();
        OMNI_LOG_INFO("[Pipeline] StreamTuning: capture=%s encoder=%s",
                       omni::common::CaptureBackendPreferenceName(stream_tuning.capture),
                       omni::common::EncoderBackendPreferenceName(stream_tuning.encoder));

        bool added_any = false;
        for (size_t i = 0; i < available && capturers.size() < target_count; ++i) {
            // Skip any display output already captured by an active stream
            bool already_captured = false;
            for (const auto& existing : capturers) {
                if (!outputs[i].device_name.empty() && existing->GetInfo().device_name == outputs[i].device_name) {
                    already_captured = true;
                    break;
                }
            }
            if (already_captured) continue;

            uint32_t sid = static_cast<uint32_t>(capturers.size());
            outputs[i].stream_id = sid;
            if (sid > 0 && outputs[i].desktop_coords.left == 0 && outputs[i].desktop_coords.top == 0) {
                LONG w = std::max<LONG>(1920, outputs[i].desktop_coords.right - outputs[i].desktop_coords.left);
                LONG h = std::max<LONG>(1080, outputs[i].desktop_coords.bottom - outputs[i].desktop_coords.top);
                outputs[i].desktop_coords.left = static_cast<LONG>(sid) * w;
                outputs[i].desktop_coords.right = outputs[i].desktop_coords.left + w;
                outputs[i].desktop_coords.bottom = h;
            }

            auto cap = std::make_unique<DxgiDisplayCapturer>(outputs[i]);
            cap->SetCaptureBackendPreference(stream_tuning.capture);
            cap->SetDisplayAwakeFlag(&g_host_displays_awake);
            // In multi-monitor mode, pace each stream cleanly to 60 FPS so Stream 0 never bursts to 120 FPS
            // and starves Stream 1/2 on single-NVENC GPUs (e.g. GTX 750 Ti).
            if (target_count >= 2) {
                cap->SetMaxCaptureFps(60);
            }
            if (net_engine) {
                cap->SetActiveClientFlag(net_engine->ActiveClientFlag());
                cap->SetSharedInputActivityFlag(net_engine->InputActivityTimestampPtr(sid));
            }
            if (!cap->Initialize()) {
                OMNI_LOG_ERROR("[Pipeline] Failed to initialize capturer for Stream %u ('%S')",
                                sid, outputs[i].device_name.c_str());
                continue;
            }

            uint32_t stream_bitrate = bitrate_mbps;
            if (target_count >= 3) {
                stream_bitrate = std::clamp<uint32_t>(bitrate_mbps * 2 / 3, 16, 25);
            } else if (target_count == 2) {
                stream_bitrate = std::clamp<uint32_t>(bitrate_mbps * 4 / 5, 20, 30);
            }

            auto enc = std::make_unique<NvencD3D11Encoder>(sid);
            enc->SetEncoderBackendPreference(stream_tuning.encoder);
            enc->SetContextMutex(cap->GetContextMutex());
            bool allow_hdr10 = client_hdr_enabled_.load(std::memory_order_acquire);
            uint32_t stream_fps = std::clamp<uint32_t>(cap->GetRefreshHz() > 0 ? cap->GetRefreshHz() : 60u, 60u, 120u);
            if (enc->Initialize(
                    cap->GetDevice(),
                    cap->GetTargetTexture(),
                    cap->GetWidth(),
                    cap->GetHeight(),
                    stream_fps,
                    stream_bitrate * 1'000'000,
                    allow_hdr10)) {

                NvencD3D11Encoder* enc_ptr = enc.get();
                enc->SetPacketCallback([this, enc_ptr](
                    uint32_t stream_id,
                    const uint8_t* data,
                    size_t size,
                    uint64_t frame_id,
                    uint64_t capture_qpc_us,
                    bool is_keyframe) {
                    if (net_engine) {
                        net_engine->SendVideoFrame(
                            stream_id, data, size, frame_id, capture_qpc_us, is_keyframe,
                            enc_ptr->GetStreamFlags());
                    }
                });

                DxgiDisplayCapturer* cap_ptr = cap.get();
                cap->SetFrameCallback([this, cap_ptr, enc_ptr](
                    uint32_t, ID3D11Device*, ID3D11DeviceContext*, ID3D11Texture2D*,
                    uint32_t, uint32_t, uint64_t frame_id, uint64_t capture_qpc_us) {
                    if (net_engine && !net_engine->HasActiveClient()) return;
                    enc_ptr->SetNextFrameIdle(cap_ptr->IsLastFrameIdle());
                    enc_ptr->EncodeFrame(frame_id, capture_qpc_us);
                });

                cap->SetPositionChangedCallback([this]() {
                    SyncTopologyFromDesktop(false);
                });
                cap->SetResolutionChangedCallback([this, cap_ptr, enc_ptr, sid, stream_bitrate](
                    uint32_t stream_id, uint32_t new_w, uint32_t new_h) {
                    std::lock_guard<std::mutex> lock(pipeline_mutex);
                    OMNI_LOG_INFO("[Pipeline] Dynamically adapting Stream %u to %ux%u (hdr=%d)...",
                                   stream_id, new_w, new_h, cap_ptr->IsHdrActive() ? 1 : 0);
                    std::printf("[Pipeline] Dynamically adapting Stream %u to %ux%u...\n", stream_id, new_w, new_h);

                    enc_ptr->Shutdown();
                    uint32_t adapt_fps = std::clamp<uint32_t>(cap_ptr->GetRefreshHz() > 0 ? cap_ptr->GetRefreshHz() : 60u, 60u, 120u);
                    if (!enc_ptr->Initialize(
                            cap_ptr->GetDevice(),
                            cap_ptr->GetTargetTexture(),
                            new_w,
                            new_h,
                            adapt_fps,
                            stream_bitrate * 1'000'000,
                            client_hdr_enabled_.load(std::memory_order_acquire))) {
                        OMNI_LOG_ERROR("[Pipeline] Failed to re-initialize encoder for Stream %u (%ux%u)", stream_id, new_w, new_h);
                    }

                    SyncTopologyFromDesktopLocked(true);
                    enc_ptr->ForceIdr();
                });

                encoders.push_back(std::move(enc));
            } else {
                OMNI_LOG_ERROR("[Pipeline] Failed to initialize encoder for Stream %u (%ux%u)",
                                sid, cap->GetWidth(), cap->GetHeight());
                continue;
            }

            const auto& info = cap->GetInfo();
            MonitorDescriptor& md = topo.monitors[topo.num_monitors++];
            md.stream_id = static_cast<uint8_t>(sid);
            md.desktop_left = info.desktop_coords.left;
            md.desktop_top = info.desktop_coords.top;
            md.width = static_cast<int32_t>(cap->GetWidth());
            md.height = static_cast<int32_t>(cap->GetHeight());
            if (sid > 0 && md.desktop_left == 0 && md.desktop_top == 0) {
                md.desktop_left = static_cast<int32_t>(sid) * md.width;
            }

            DxgiDisplayCapturer* cap_ptr = cap.get();
            capture_threads.emplace_back([this, cap_ptr]() {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
                cap_ptr->RunCaptureLoop(streams_running_);
            });

            capturers.push_back(std::move(cap));
            added_any = true;
            std::printf("[Pipeline] Streaming Monitor %u (%dx%d at %d,%d) to Client!\n",
                        sid, md.width, md.height, md.desktop_left, md.desktop_top);
            OMNI_LOG_INFO("[Pipeline] Started Monitor Stream %u ('%S', %dx%d at %d,%d, total_active=%zu)",
                           sid, info.device_name.c_str(), md.width, md.height, md.desktop_left, md.desktop_top, capturers.size());
        }

        if (capturers.size() < target_count) {
            OMNI_LOG_WARN("[Pipeline] Active streams (%zu) < requested (%zu) after EnsureStreams!",
                           capturers.size(), target_count);
        }

        if (added_any && net_engine) {
            // Re-sync exact Windows desktop positions across all streams so client input mapping matches reality
            SyncTopologyFromDesktopLocked(true);
            for (auto& enc : encoders) {
                if (enc) enc->ForceIdr();
            }
        }
    }

    void SyncTopologyFromDesktop(bool force_broadcast) {
        std::lock_guard<std::mutex> lock(pipeline_mutex);
        SyncTopologyFromDesktopLocked(force_broadcast);
    }

    void SyncTopologyFromDesktopLocked(bool force_broadcast) {
        if (capturers.empty()) return;
        TopologyPacket updated = {};
        std::memcpy(updated.magic, "OMRD", 4);
        updated.num_monitors = static_cast<uint8_t>(std::min<size_t>(capturers.size(), 4));

        for (size_t c = 0; c < capturers.size() && c < 4; ++c) {
            const auto& cinfo = capturers[c]->GetInfo();
            RECT cur_rc = capturers[c]->GetDesktopCoords();
            DEVMODEW dm = {};
            dm.dmSize = sizeof(dm);
            if (!cinfo.device_name.empty() &&
                EnumDisplaySettingsW(cinfo.device_name.c_str(), ENUM_CURRENT_SETTINGS, &dm) &&
                dm.dmPelsWidth >= 640 && dm.dmPelsHeight >= 480) {
                cur_rc.left = dm.dmPosition.x;
                cur_rc.top = dm.dmPosition.y;
                cur_rc.right = dm.dmPosition.x + static_cast<LONG>(dm.dmPelsWidth);
                cur_rc.bottom = dm.dmPosition.y + static_cast<LONG>(dm.dmPelsHeight);
                capturers[c]->SetDesktopCoords(cur_rc);
            } else if (cinfo.hmonitor) {
                MONITORINFO mi = { sizeof(mi) };
                if (GetMonitorInfoW(cinfo.hmonitor, &mi)) {
                    cur_rc = mi.rcMonitor;
                    capturers[c]->SetDesktopCoords(cur_rc);
                }
            }
            updated.monitors[c].stream_id = static_cast<uint8_t>(cinfo.stream_id);
            updated.monitors[c].desktop_left = cur_rc.left;
            updated.monitors[c].desktop_top = cur_rc.top;
            updated.monitors[c].width = std::max<int32_t>(1, cur_rc.right - cur_rc.left);
            updated.monitors[c].height = std::max<int32_t>(1, cur_rc.bottom - cur_rc.top);
        }

        bool changed = (updated.num_monitors != topo.num_monitors);
        if (!changed) {
            for (uint8_t i = 0; i < updated.num_monitors; ++i) {
                if (std::memcmp(&updated.monitors[i], &topo.monitors[i], sizeof(MonitorDescriptor)) != 0) {
                    changed = true;
                    break;
                }
            }
        }
        topo = updated;
        if ((changed || force_broadcast) && net_engine) {
            net_engine->UpdateTopology(topo);
            net_engine->BroadcastTopology();
        }
    }

    size_t GetActiveStreamsCount() {
        std::lock_guard<std::mutex> lock(pipeline_mutex);
        return capturers.size();
    }

    std::vector<RECT> GetStreamedRects() {
        std::lock_guard<std::mutex> lock(pipeline_mutex);
        std::vector<RECT> out;
        out.reserve(capturers.size());
        for (const auto& c : capturers) {
            if (c) out.push_back(c->GetDesktopCoords());
        }
        return out;
    }

    std::string GetGpuName() {
        std::lock_guard<std::mutex> lock(pipeline_mutex);
        return gpu_name.empty() ? "Windows Display Adapter" : gpu_name;
    }

    uint64_t GetTotalEncodedFrames() {
        std::lock_guard<std::mutex> lock(pipeline_mutex);
        uint64_t total = 0;
        for (auto& e : encoders) {
            if (e) total += e->GetEncodedFrames();
        }
        return total;
    }

    void ForceIdrAll() {
        std::lock_guard<std::mutex> lock(pipeline_mutex);
        for (auto& enc : encoders) {
            if (enc) enc->ForceIdr();
        }
        for (auto& cap : capturers) {
            if (cap) cap->WakeForIdr();
        }
    }

    void LogPerfSummary(double secs) {
        if (secs <= 0.01) return;
        std::lock_guard<std::mutex> lock(pipeline_mutex);
        for (size_t i = 0; i < capturers.size(); ++i) {
            auto* cap = capturers[i].get();
            auto* enc = (i < encoders.size()) ? encoders[i].get() : nullptr;
            if (!cap) continue;

            uint64_t cap_frames = 0, cap_dirty = 0, cap_idle = 0;
            double cap_avg_ms = 0.0;
            cap->ConsumePerfWindow(cap_frames, cap_avg_ms, cap_dirty, cap_idle);
            double cap_fps = static_cast<double>(cap_frames) / secs;

            uint64_t enc_frames = 0;
            double enc_avg_ms = 0.0, enc_avg_kb = 0.0;
            const char* enc_backend = "none";
            if (enc) {
                enc->ConsumePerfWindow(enc_frames, enc_avg_ms, enc_avg_kb);
                enc_backend = enc->GetBackendName();
            }
            double enc_fps = static_cast<double>(enc_frames) / secs;

            uint64_t cap_overwr = 0, cap_stalls = 0;
            double cap_max_gap_ms = 0.0;
            cap->ConsumePerfExtras(cap_overwr, cap_stalls, cap_max_gap_ms);

            OMNI_LOG_PERF(LOG_LEVEL_INFO,
                           "[Stream %zu | %ux%u] CapFps=%.1f CapAvgMs=%.2f Dirty=%llu Idle=%llu Overwr=%llu Stall40ms=%llu MaxGapMs=%.1f (%s) | EncFps=%.1f EncAvgMs=%.2f AvgKB=%.1f (%s)",
                           i, cap->GetWidth(), cap->GetHeight(),
                           cap_fps, cap_avg_ms,
                           static_cast<unsigned long long>(cap_dirty),
                           static_cast<unsigned long long>(cap_idle),
                           static_cast<unsigned long long>(cap_overwr),
                           static_cast<unsigned long long>(cap_stalls),
                           cap_max_gap_ms,
                           cap->GetBackendName(),
                           enc_fps, enc_avg_ms, enc_avg_kb, enc_backend);
        }
    }

    void StopStreamsOnlyLocked() {
        streams_running_.store(false, std::memory_order_release);
        std::vector<std::thread> threads_to_join;
        {
            std::lock_guard<std::mutex> lock(pipeline_mutex);
            threads_to_join.swap(capture_threads);
        }
        for (auto& t : threads_to_join) {
            if (t.joinable()) t.join();
        }
        std::lock_guard<std::mutex> lock(pipeline_mutex);
        encoders.clear();
        capturers.clear();
        ZeroMemory(&topo, sizeof(topo));
        std::memcpy(topo.magic, "OMRD", 4);
    }

    void StopAll() {
        g_running.store(false);
        streams_running_.store(false);
        {
            std::lock_guard<std::mutex> wlock(ensure_worker_mutex_);
            if (ensure_worker_thread_.joinable()) {
                ensure_worker_thread_.join();
            }
        }
        std::lock_guard<std::mutex> life_lk(lifecycle_mutex_);
        StopStreamsOnlyLocked();
    }

    std::mutex lifecycle_mutex_;
    std::atomic<bool> streams_running_{true};
    std::atomic<bool> current_virtual_only_{false};
    std::atomic<bool> pending_virtual_only_{false};
    std::atomic<bool> pending_lock_after_vonly_{false};
    std::chrono::steady_clock::time_point last_ensure_attempt_{};
    size_t last_attempted_target_ = 0;
    std::atomic<size_t> desired_monitors_{1};
    std::atomic<size_t> pending_target_monitors_{1};
    std::atomic<bool> in_ensure_streams_{false};
    std::atomic<bool> ensure_worker_active_{false};
    std::mutex ensure_worker_mutex_;
    std::thread ensure_worker_thread_;
};

static HostStreamPipeline* g_pipeline_ptr = nullptr;

static void AddOrUpdateTrayIcon(HWND hwnd) {
    ZeroMemory(&g_tray_nid, sizeof(g_tray_nid));
    g_tray_nid.cbSize = sizeof(NOTIFYICONDATAA);
    g_tray_nid.hWnd = hwnd;
    g_tray_nid.uID = 1;
    g_tray_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_tray_nid.uCallbackMessage = WM_TRAYICON;
    g_tray_nid.hIcon = LoadIconA(GetModuleHandleA(nullptr), MAKEINTRESOURCEA(1));
    if (!g_tray_nid.hIcon) {
        g_tray_nid.hIcon = LoadIconA(nullptr, IDI_APPLICATION);
    }
    std::snprintf(g_tray_nid.szTip, sizeof(g_tray_nid.szTip),
                  "Omni RD Host Server v%s (%s)", OMNI_RD_VERSION_STR, g_dash_info.lan_ip.c_str());

    if (g_tray_added) {
        Shell_NotifyIconA(NIM_MODIFY, &g_tray_nid);
    } else {
        g_tray_added = (Shell_NotifyIconA(NIM_ADD, &g_tray_nid) != FALSE);
    }
}

static void RemoveTrayIcon() {
    if (g_tray_added) {
        Shell_NotifyIconA(NIM_DELETE, &g_tray_nid);
        g_tray_added = false;
    }
}

// Hides the Host Dashboard window from the desktop & taskbar into the System Tray
static void MinimizeHostToTray(HWND hwnd) {
    if (!hwnd) return;
    AddOrUpdateTrayIcon(hwnd);
    ShowWindow(hwnd, SW_HIDE);
}

// Launches the unified Omni_RD application directly onto the Host tab if present alongside omni_host.exe
static bool LaunchUnifiedAppOnHostTab() {
    char exe_dir[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exe_dir, MAX_PATH);
    if (char* sl = std::strrchr(exe_dir, '\\')) *sl = '\0';
    std::string client_exe = std::string(exe_dir) + "\\omni_client.exe";
    if (GetFileAttributesA(client_exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    ShellExecuteA(nullptr, "open", client_exe.c_str(), "--tab host", exe_dir, SW_SHOWNORMAL);
    return true;
}

// Restores the Host Dashboard window (or opens the unified Omni_RD app Host tab)
static void RestoreHostFromTray(HWND hwnd) {
    if (LaunchUnifiedAppOnHostTab()) {
        RemoveTrayIcon();
        return;
    }
    if (!hwnd) return;
    AddOrUpdateTrayIcon(hwnd);
    ApplyHostTheme(hwnd, omni::common::LoadThemePreference(), false);
    if (!IsWindowVisible(hwnd)) ShowWindow(hwnd, SW_SHOW);
    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
    SetForegroundWindow(hwnd);
}

constexpr int kHostWinW    = 580;
constexpr int kHostWinH    = 542;
constexpr int kHostTopBarH = 42;

static LRESULT CALLBACK HostDashboardWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (g_wm_taskbar_created != 0 && msg == g_wm_taskbar_created) {
        g_tray_added = false;
        AddOrUpdateTrayIcon(hwnd);
        return 0;
    }

    omni::common::TopBarLayout top_lay = omni::common::ComputeTopBarLayout(kHostWinW, kHostTopBarH, true);

    switch (msg) {
        case WM_CREATE: {
            g_host_theme_pref = omni::common::LoadThemePreference();
            g_host_palette = omni::common::ResolveThemePalette(g_host_theme_pref, omni::common::DetectOsLightTheme());
            g_host_brushes.Rebuild(g_host_palette);
            g_host_fonts.Rebuild(g_host_palette.is_dark);

            auto add_lbl = [&](const char* txt, int x, int y, int w, int h, omni::common::UiFontRole role) {
                HWND ctl = CreateWindowExA(0, "STATIC", txt, WS_CHILD | WS_VISIBLE | SS_NOPREFIX,
                                           x, y, w, h, hwnd, nullptr, nullptr, nullptr);
                omni::common::SetCtrlFont(ctl, g_host_fonts, role);
                omni::common::TagControlSurface(ctl, 1);
                return ctl;
            };

            std::string line1 = "Host Computer Name:   " + g_dash_info.hostname;
            std::string line2 = "Host LAN IP Address:  " + g_dash_info.lan_ip + "  (Port " + std::to_string(g_dash_info.input_port) + ")";
            std::string line3 = "Display & Encoder:    " + std::to_string(g_dash_info.monitor_count) + " Display(s) on " + g_dash_info.gpu_name;

            add_lbl(line1.c_str(), 34, 90, 512, 20, omni::common::UiFontRole::Body);
            add_lbl(line2.c_str(), 34, 114, 512, 20, omni::common::UiFontRole::Body);
            g_lbl_displays = add_lbl(line3.c_str(), 34, 138, 512, 22, omni::common::UiFontRole::Body);

            add_lbl("Host Security:", 34, 182, 155, 24, omni::common::UiFontRole::Body);
            g_lbl_pin = add_lbl("Connection String Trust Active", 196, 178, 340, 32, omni::common::UiFontRole::Body);

            // Live Telemetry Card labels (2-line tall status so long RDP/monitor hints never clip!)
            g_lbl_status = add_lbl("Status: Listening for Client on UDP :48011 (Broadcasting LAN Beacon on :48012)...",
                                   34, 280, 512, 38, omni::common::UiFontRole::Body);
            g_lbl_stats  = add_lbl("Frames Encoded: 0  |  Network Sent: 0.00 MB  |  Peripherals Active: Ready",
                                   34, 326, 512, 28, omni::common::UiFontRole::Body);

            // Server Controls & Diagnostics Card
            g_chk_startup = CreateWindowExA(0, "BUTTON", "Run Host at Windows Startup (Boot before login)",
                                             WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                             34, 412, 340, 22, hwnd, reinterpret_cast<HMENU>(1004), nullptr, nullptr);
            omni::common::SetCtrlFont(g_chk_startup, g_host_fonts, omni::common::UiFontRole::Body);
            SendMessageA(g_chk_startup, BM_SETCHECK, HostStartupManager::IsStartupEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
            omni::common::TagControlSurface(g_chk_startup, 1);

            g_chk_console = CreateWindowExA(0, "BUTTON", "Show Debug Console Window (CMD Output)",
                                            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                            34, 440, 340, 22, hwnd, reinterpret_cast<HMENU>(1002), nullptr, nullptr);
            omni::common::SetCtrlFont(g_chk_console, g_host_fonts, omni::common::UiFontRole::Body);
            SendMessageA(g_chk_console, BM_SETCHECK, DebugConsole::IsVisible() ? BST_CHECKED : BST_UNCHECKED, 0);
            omni::common::TagControlSurface(g_chk_console, 1);

            DebugConsole::SetCloseCallback([](bool visible) {
                if (g_chk_console) {
                    SendMessageA(g_chk_console, BM_SETCHECK, visible ? BST_CHECKED : BST_UNCHECKED, 0);
                }
            });

            g_chk_enhanced_log = CreateWindowExA(0, "BUTTON", "Enable Enhanced Diagnostic Logging (Verbose)",
                                                 WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                                 34, 468, 340, 22, hwnd, reinterpret_cast<HMENU>(1006), nullptr, nullptr);
            omni::common::SetCtrlFont(g_chk_enhanced_log, g_host_fonts, omni::common::UiFontRole::Body);
            SendMessageA(g_chk_enhanced_log, BM_SETCHECK,
                         omni::common::Logger::Instance().IsEnhancedLoggingEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
            omni::common::TagControlSurface(g_chk_enhanced_log, 1);

            HWND btn_disconnect = CreateWindowExA(0, "BUTTON", "Disconnect Client",
                                                  WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                                  390, 412, 156, 30, hwnd, reinterpret_cast<HMENU>(1003), nullptr, nullptr);
            omni::common::SetCtrlFont(btn_disconnect, g_host_fonts, omni::common::UiFontRole::Body);

            HWND btn_stop = CreateWindowExA(0, "BUTTON", "Stop Host Server",
                                            WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                            390, 450, 156, 30, hwnd, reinterpret_cast<HMENU>(1001), nullptr, nullptr);
            omni::common::SetCtrlFont(btn_stop, g_host_fonts, omni::common::UiFontRole::Body);

            HWND btn_logs = CreateWindowExA(0, "BUTTON", "Open Logs Folder",
                                            WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                            34, 496, 155, 28, hwnd, reinterpret_cast<HMENU>(1005), nullptr, nullptr);
            omni::common::SetCtrlFont(btn_logs, g_host_fonts, omni::common::UiFontRole::Small);

            HWND btn_clear_logs = CreateWindowExA(0, "BUTTON", "Clear Logs",
                                                  WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                                  200, 496, 125, 28, hwnd, reinterpret_cast<HMENU>(1007), nullptr, nullptr);
            omni::common::SetCtrlFont(btn_clear_logs, g_host_fonts, omni::common::UiFontRole::Small);
            return 0;
        }

        case WM_NCHITTEST: {
            POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
            ScreenToClient(hwnd, &pt);
            if (pt.y >= 0 && pt.y < kHostTopBarH &&
                omni::common::HitTestTopBarButtons(top_lay, pt) == omni::common::TopBarBtn::None) {
                return HTCAPTION;
            }
            return HTCLIENT;
        }

        case WM_NCMOUSEMOVE:
            if (g_host_hovered_top != omni::common::TopBarBtn::None) {
                g_host_hovered_top = omni::common::TopBarBtn::None;
                RECT bar_rc = { 0, 0, kHostWinW, kHostTopBarH };
                InvalidateRect(hwnd, &bar_rc, FALSE);
            }
            return 0;

        case WM_MOUSEMOVE: {
            POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
            auto h = omni::common::HitTestTopBarButtons(top_lay, pt);
            if (h != g_host_hovered_top) {
                g_host_hovered_top = h;
                RECT bar_rc = { 0, 0, kHostWinW, kHostTopBarH };
                InvalidateRect(hwnd, &bar_rc, FALSE);
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
            auto hit = omni::common::HitTestTopBarButtons(top_lay, pt);
            if (hit == omni::common::TopBarBtn::Close) {
                OMNI_LOG_ACT("HostDashboardMinimized: trigger=close_x");
                MinimizeHostToTray(hwnd);
            } else if (hit == omni::common::TopBarBtn::Minimize) {
                ShowWindow(hwnd, SW_MINIMIZE);
            } else if (hit == omni::common::TopBarBtn::Theme) {
                auto next = omni::common::CycleThemePreference(g_host_theme_pref);
                ApplyHostTheme(hwnd, next, true);
                OMNI_LOG_ACT("HostThemeChanged: %s", omni::common::ThemePrefToString(next));
            }
            return 0;
        }

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc_client;
            GetClientRect(hwnd, &rc_client);

            HDC mem = CreateCompatibleDC(hdc);
            HBITMAP bmp = CreateCompatibleBitmap(hdc, rc_client.right, rc_client.bottom);
            HGDIOBJ old_bmp = SelectObject(mem, bmp);

            omni::common::DrawWindowChromeAndTopBar(
                mem, rc_client.right, rc_client.bottom, 0,
                top_lay, g_host_palette, g_host_theme_pref,
                "OMNI RD  //  HOST SERVER DASHBOARD  v" OMNI_RD_VERSION_STR,
                g_host_hovered_top, g_host_fonts.title, g_host_fonts.hint);

            omni::common::DrawTechCard(mem, { 18, 56,  kHostWinW - 18, 234 }, g_host_palette, "HOST CONNECTION DETAILS (LAN BEACON ACTIVE)", g_host_fonts.card);
            omni::common::DrawTechCard(mem, { 18, 246, kHostWinW - 18, 366 }, g_host_palette, "LIVE STREAMING & PERIPHERAL TELEMETRY", g_host_fonts.card);
            omni::common::DrawTechCard(mem, { 18, 378, kHostWinW - 18, kHostWinH - 14 }, g_host_palette, "SERVER CONTROLS & DIAGNOSTICS", g_host_fonts.card);

            BitBlt(hdc, 0, 0, rc_client.right, rc_client.bottom, mem, 0, 0, SRCCOPY);
            SelectObject(mem, old_bmp);
            DeleteObject(bmp);
            DeleteDC(mem);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            LRESULT r = 0;
            if (omni::common::HandleThemedCtlColor(msg, wparam, lparam, g_host_brushes, g_host_palette, r)) {
                if (reinterpret_cast<HWND>(lparam) == g_lbl_pin) {
                    SetTextColor(reinterpret_cast<HDC>(wparam), g_host_palette.text_accent);
                }
                return r;
            }
            break;
        }

        case WM_DRAWITEM: {
            const DRAWITEMSTRUCT* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
            int id = static_cast<int>(wparam);
            auto kind = (id == 1001) ? omni::common::ThemedBtnKind::Danger : omni::common::ThemedBtnKind::Secondary;
            HFONT f = (id == 1005 || id == 1007) ? g_host_fonts.hint : g_host_fonts.body;
            omni::common::DrawOwnerButton(dis, g_host_palette, kind, f);
            return TRUE;
        }

        case WM_TRAYICON: {
            if (lparam == WM_LBUTTONUP || lparam == WM_LBUTTONDBLCLK) {
                RestoreHostFromTray(hwnd);
            } else if (lparam == WM_RBUTTONUP) {
                POINT pt;
                GetCursorPos(&pt);
                HMENU hMenu = CreatePopupMenu();
                AppendMenuA(hMenu, MF_STRING, ID_TRAY_OPEN, "Open Host Server Dashboard");
                AppendMenuA(hMenu, MF_STRING, ID_TRAY_LOGS, "Open Logs Folder");
                AppendMenuA(hMenu, MF_STRING, ID_TRAY_CLEAR_LOGS, "Clear Logs");
                AppendMenuA(hMenu, MF_STRING, ID_TRAY_DISCONNECT, "Disconnect Remote Client");
                AppendMenuA(hMenu, MF_SEPARATOR, 0, nullptr);
                AppendMenuA(hMenu, MF_STRING, ID_TRAY_STOP, "Stop Host Server");
                SetForegroundWindow(hwnd);
                TrackPopupMenu(hMenu, TPM_BOTTOMALIGN | TPM_LEFTALIGN, pt.x, pt.y, 0, hwnd, nullptr);
                DestroyMenu(hMenu);
            }
            return 0;
        }

        case WM_SYSCOMMAND: {
            if ((wparam & 0xFFF0) == SC_MINIMIZE) {
                OMNI_LOG_ACT("HostDashboardMinimized: trigger=minimize_btn");
                MinimizeHostToTray(hwnd);
                return 0;
            }
            break;
        }

        case WM_DISPLAYCHANGE: {
            OMNI_LOG_ACT("HostDisplayTopologyChanged: res=%ux%u",
                          static_cast<unsigned>(LOWORD(lparam)),
                          static_cast<unsigned>(HIWORD(lparam)));
            if (!g_host_displays_awake.load(std::memory_order_acquire)) {
                OMNI_LOG_INFO("[Power] Ignored WM_DISPLAYCHANGE while Windows displays are asleep/off.");
                return 0;
            }
            if (g_pipeline_ptr && g_running.load(std::memory_order_relaxed)) {
                bool want_vonly = (g_net_engine_ptr && g_net_engine_ptr->IsRdpSessionActive());
                if (want_vonly) {
                    ParsecVddManager::Instance().RefreshPrivacyCurtain();
                }
                g_pipeline_ptr->RequestModeAndMonitorsAsync(g_pipeline_ptr->GetDesiredMonitors(), want_vonly);
                g_pipeline_ptr->SyncTopologyFromDesktop(true);
            }
            return 0;
        }

        case WM_COMMAND:
            if (LOWORD(wparam) == 1001 || LOWORD(wparam) == ID_TRAY_STOP) {
                OMNI_LOG_ACT("HostServerStopped: trigger=%s", LOWORD(wparam) == ID_TRAY_STOP ? "tray_menu" : "dashboard_btn");
                HostStartupManager::SetManualStopState(true);
                g_running.store(false);
                RemoveTrayIcon();
                DestroyWindow(hwnd);
            } else if (LOWORD(wparam) == ID_TRAY_OPEN) {
                OMNI_LOG_ACT("HostDashboardRestored: trigger=tray_menu");
                RestoreHostFromTray(hwnd);
            } else if (LOWORD(wparam) == 1002) {
                bool show = (SendMessageA(g_chk_console, BM_GETCHECK, 0, 0) == BST_CHECKED);
                DebugConsole::SetVisible(show);
                OMNI_LOG_ACT("HostDebugConsole: %s", show ? "ON" : "OFF");
            } else if (LOWORD(wparam) == 1003 || LOWORD(wparam) == ID_TRAY_DISCONNECT) {
                // Disconnect remote client locally from Host Server Dashboard without locking local user out
                OMNI_LOG_ACT("HostDisconnectClient: trigger=%s", LOWORD(wparam) == ID_TRAY_DISCONNECT ? "tray_menu" : "dashboard_btn");
                if (g_net_engine_ptr) {
                    g_net_engine_ptr->CloseActiveClientSession("*", false, "Session closed from Host Server Dashboard");
                }
                HostSessionManager::SetLocalLockScreenCurtain(false, "");
                SetWindowTextA(g_lbl_status, "Status: Remote client disconnected. Local console active.");
            } else if (LOWORD(wparam) == 1004) {
                bool enable = (SendMessageA(g_chk_startup, BM_GETCHECK, 0, 0) == BST_CHECKED);
                char exe_path[MAX_PATH] = {};
                GetModuleFileNameA(nullptr, exe_path, MAX_PATH);
                HostStartupManager::SetStartupEnabled(enable, exe_path);
                OMNI_LOG_ACT("HostAutoStartup: %s", enable ? "ENABLED" : "DISABLED");
            } else if (LOWORD(wparam) == 1005 || LOWORD(wparam) == ID_TRAY_LOGS) {
                OMNI_LOG_ACT("HostOpenLogsFolder: trigger=%s", LOWORD(wparam) == ID_TRAY_LOGS ? "tray_menu" : "dashboard_btn");
                omni::common::OpenLogsFolderInExplorer();
            } else if (LOWORD(wparam) == 1007 || LOWORD(wparam) == ID_TRAY_CLEAR_LOGS) {
                auto stats = omni::common::ClearAllLogs();
                OMNI_LOG_ACT("HostClearLogs: removed_files=%zu", stats.deleted_files);
                char msg_buf[128] = {};
                std::snprintf(msg_buf, sizeof(msg_buf),
                              "Status: Logs cleared (%zu old file(s) removed).",
                              stats.deleted_files);
                SetWindowTextA(g_lbl_status, msg_buf);
            } else if (LOWORD(wparam) == 1006) {
                bool enable = (SendMessageA(g_chk_enhanced_log, BM_GETCHECK, 0, 0) == BST_CHECKED);
                omni::common::Logger::Instance().SetEnhancedLogging(enable);
                OMNI_LOG_ACT("HostEnhancedLogging: %s", enable ? "ON" : "OFF");
                if (enable) {
                    ParsecVddManager::Instance().LogDiagnostics("EnhancedLogEnabled", LOG_LEVEL_INFO);
                    if (g_pipeline_ptr) {
                        OMNI_LOG_INFO("[Diagnostics] Pipeline desired=%zu, active_streams=%zu, gpu='%s'",
                                       g_pipeline_ptr->GetDesiredMonitors(),
                                       g_pipeline_ptr->GetActiveStreamsCount(),
                                       g_pipeline_ptr->GetGpuName().c_str());
                    }
                }
            }
            return 0;

        case WM_CLOSE:
            // Clicking [X] minimizes the Host Dashboard to the System Tray so the user never
            // accidentally kills the Host Server while working or streaming!
            OMNI_LOG_ACT("HostDashboardMinimized: trigger=close_x");
            MinimizeHostToTray(hwnd);
            return 0;

        case WM_WTSSESSION_CHANGE: {
            if (wparam == WTS_SESSION_LOCK) {
                g_saw_session_lock_event.store(true, std::memory_order_release);
            } else if (wparam == WTS_SESSION_UNLOCK) {
                g_local_unlock_event.store(true, std::memory_order_release);
                PostMessageA(hwnd, WM_TIMER, 1, 0);
            }
            return 0;
        }

        case WM_DESTROY:
            WTSUnRegisterSessionNotification(hwnd);
            RemoveTrayIcon();
            g_host_brushes.Release();
            g_host_fonts.Release();
            g_running.store(false);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcA(hwnd, msg, wparam, lparam);
}

// Listens to Windows display-power & sleep broadcasts (`GUID_CONSOLE_DISPLAY_STATE`, `GUID_SESSION_DISPLAY_STATUS`,
// `PBT_APMSUSPEND`) via a dedicated top-level hidden window so both Winlogon and Default desktop sessions
// respect Windows idle display-off settings without forcing monitors back on.
class HostPowerMonitor {
public:
    void Start() {
        if (started_.exchange(true)) return;
        worker_ = std::thread([this]() { ThreadMain(); });
    }

    void Stop() {
        if (!started_.exchange(false)) return;
        HWND hw = hwnd_.load(std::memory_order_acquire);
        if (hw && IsWindow(hw)) {
            PostMessageA(hw, WM_CLOSE, 0, 0);
        }
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    ~HostPowerMonitor() { Stop(); }

private:
    static LRESULT CALLBACK PowerWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        if (msg == WM_POWERBROADCAST) {
            bool changed = false;
            bool suppress = false;
            {
                std::lock_guard<std::mutex> lk(g_host_power_mutex);
                changed = g_host_power_state.HandlePowerBroadcast(wparam, lparam);
                suppress = g_host_power_state.ShouldSuppressDisplayWork();
            }
            if (changed) {
                g_host_displays_awake.store(!suppress, std::memory_order_release);
                if (suppress) {
                    g_high_res_timer.SetActive(false);
                    OMNI_LOG_INFO("[Power] Host display power -> OFF/SUSPENDED (pausing capture & respecting Windows idle display-off policy)");
                } else {
                    OMNI_LOG_INFO("[Power] Host display power -> ON (resuming capture & topology sync)");
                    if (g_net_engine_ptr && g_net_engine_ptr->HasActiveClient()) {
                        g_high_res_timer.SetActive(true);
                        if (g_net_engine_ptr->IsRdpSessionActive()) {
                            ParsecVddManager::Instance().RefreshPrivacyCurtain();
                        }
                        if (g_pipeline_ptr) {
                            g_pipeline_ptr->ForceIdrAll();
                        }
                    }
                }
            }
            return TRUE;
        }
        if (msg == WM_CLOSE) {
            DestroyWindow(hwnd);
            return 0;
        }
        if (msg == WM_DESTROY) {
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcA(hwnd, msg, wparam, lparam);
    }

    void ThreadMain() {
        WNDCLASSEXA wc = { sizeof(wc) };
        wc.lpfnWndProc = PowerWndProc;
        wc.hInstance = GetModuleHandleA(nullptr);
        wc.lpszClassName = "OmniRDPowerMonitorWnd";
        RegisterClassExA(&wc);

        HWND hw = CreateWindowExA(
            0, wc.lpszClassName, "OmniRDPowerMonitor",
            WS_POPUP, 0, 0, 0, 0,
            nullptr, nullptr, wc.hInstance, nullptr);
        if (!hw) return;

        hwnd_.store(hw, std::memory_order_release);
        HPOWERNOTIFY h1 = RegisterPowerSettingNotification(hw, &omni::common::kGuidConsoleDisplayState, DEVICE_NOTIFY_WINDOW_HANDLE);
        HPOWERNOTIFY h2 = RegisterPowerSettingNotification(hw, &omni::common::kGuidSessionDisplayStatus, DEVICE_NOTIFY_WINDOW_HANDLE);
        HPOWERNOTIFY h3 = RegisterPowerSettingNotification(hw, &omni::common::kGuidMonitorPowerOn, DEVICE_NOTIFY_WINDOW_HANDLE);

        MSG msg;
        while (GetMessageA(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }

        if (h1) UnregisterPowerSettingNotification(h1);
        if (h2) UnregisterPowerSettingNotification(h2);
        if (h3) UnregisterPowerSettingNotification(h3);
        hwnd_.store(nullptr, std::memory_order_release);
    }

    std::atomic<bool> started_{false};
    std::atomic<HWND> hwnd_{nullptr};
    std::thread worker_;
};

static int RunHostAccessPromptModal(const std::string& pipe_name,
                                    const std::string& client_label,
                                    const std::string& req_user,
                                    int timeout_sec,
                                    bool auto_approve = true) {
    struct PromptState {
        enum class Verdict { Deny = 0, Approve = 1, Timeout = 2 };
        std::string pipe_name;
        std::string title_bar;
        std::string body_msg;
        std::string status_msg;
        int remaining_sec = 30;
        bool auto_approve = true;
        bool decided = false;
        bool approved = true;
        Verdict verdict = Verdict::Approve;
        bool running = true;
        HWND lbl_timer = nullptr;
        std::function<void(Verdict)> send_fn;
        omni::common::ThemePreference pref = omni::common::ThemePreference::System;
        omni::common::ThemePalette pal{};
        omni::common::ThemedBrushSet brushes{};
        omni::common::UiFontSet fonts{};
        omni::common::TopBarBtn hovered = omni::common::TopBarBtn::None;
        int dpi = 96;
    } st;

    st.pipe_name = pipe_name;
    st.auto_approve = auto_approve;
    st.remaining_sec = std::clamp(timeout_sec, 5, 120);
    st.approved = auto_approve;
    st.verdict = auto_approve ? PromptState::Verdict::Approve : PromptState::Verdict::Deny;
    st.title_bar = auto_approve ? "OMNI RD // ACCESS REQUEST" : "OMNI RD // MIRROR REQUEST";
    if (auto_approve) {
        st.body_msg = std::string("User '") + (req_user.empty() ? "Remote User" : req_user) +
                      "' from " + (client_label.empty() ? "Remote Client" : client_label) +
                      " is requesting access to connect to this Host.\n\n"
                      "Approving will lock/disconnect your current session so they can sign in.";
        st.status_msg = "Auto-approving automatically in " + std::to_string(st.remaining_sec) + " seconds...";
    } else {
        st.body_msg = std::string("Client ") + (client_label.empty() ? "Remote Client" : client_label) +
                      " is requesting to connect and mirror your active desktop session.\n\n"
                      "Accept or deny this Mirror connection request.";
        st.status_msg = "Request expires in " + std::to_string(st.remaining_sec) + " seconds (does not auto-accept)...";
    }

    st.pref = omni::common::LoadThemePreference();
    st.pal = omni::common::ResolveThemePalette(st.pref, omni::common::DetectOsLightTheme());
    st.brushes.Rebuild(st.pal);
    st.dpi = omni::common::GetWindowDpiSafe(nullptr);
    st.fonts.Rebuild(st.pal.is_dark, st.dpi);

    static PromptState* s_pst = nullptr;
    s_pst = &st;

    auto send_verdict = [&](PromptState::Verdict v) {
        if (st.decided) return;
        st.decided = true;
        st.verdict = v;
        st.approved = (v == PromptState::Verdict::Approve);
        if (!st.pipe_name.empty()) {
            HANDLE hp = CreateFileA(st.pipe_name.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (hp == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PIPE_BUSY) {
                WaitNamedPipeA(st.pipe_name.c_str(), 400);
                hp = CreateFileA(st.pipe_name.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            }
            if (hp != INVALID_HANDLE_VALUE) {
                const char* msg = (v == PromptState::Verdict::Approve)
                    ? "APPROVE"
                    : (v == PromptState::Verdict::Timeout ? "TIMEOUT" : "DENY");
                DWORD wr = 0;
                WriteFile(hp, msg, static_cast<DWORD>(std::strlen(msg)), &wr, nullptr);
                FlushFileBuffers(hp);
                CloseHandle(hp);
                OMNI_LOG_ACT("HostAccessPromptVerdictSent: verdict=%s pipe='%s'", msg, st.pipe_name.c_str());
            } else {
                OMNI_LOG_ACT("HostAccessPromptPipeOpenFailed: err=%lu pipe='%s'", GetLastError(), st.pipe_name.c_str());
            }
        }
    };
    st.send_fn = send_verdict;

    WNDCLASSEXA wc = { sizeof(wc) };
    wc.lpfnWndProc = [](HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) -> LRESULT {
        auto* p = s_pst;
        if (!p) return DefWindowProcA(hwnd, msg, wparam, lparam);
        const int top_h = omni::common::ScaleDpi(38, p->dpi);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        auto top_lay = omni::common::ComputeTopBarLayout(rc.right - rc.left, top_h, false, p->dpi, false);

        switch (msg) {
            case WM_NCHITTEST: {
                POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
                ScreenToClient(hwnd, &pt);
                if (pt.y >= 0 && pt.y < top_h &&
                    omni::common::HitTestTopBarButtons(top_lay, pt) == omni::common::TopBarBtn::None) {
                    return HTCAPTION;
                }
                return HTCLIENT;
            }
            case WM_MOUSEMOVE: {
                POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
                auto hit = omni::common::HitTestTopBarButtons(top_lay, pt);
                if (hit != p->hovered) {
                    p->hovered = hit;
                    RECT tr = { 0, 0, rc.right, top_h };
                    InvalidateRect(hwnd, &tr, FALSE);
                }
                TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
                return 0;
            }
            case WM_MOUSELEAVE:
                if (p->hovered != omni::common::TopBarBtn::None) {
                    p->hovered = omni::common::TopBarBtn::None;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            case WM_LBUTTONUP: {
                POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
                if (omni::common::HitTestTopBarButtons(top_lay, pt) == omni::common::TopBarBtn::Close) {
                    PostMessageA(hwnd, WM_COMMAND, IDCANCEL, 0);
                }
                return 0;
            }
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT: {
                PAINTSTRUCT ps;
                HDC hdc = BeginPaint(hwnd, &ps);
                RECT c{};
                GetClientRect(hwnd, &c);
                omni::common::DrawWindowChromeAndTopBar(
                    hdc, c.right - c.left, c.bottom - c.top, 0, top_lay, p->pal, p->pref,
                    p->title_bar.c_str(), p->hovered, p->fonts.title, p->fonts.hint, p->dpi);
                EndPaint(hwnd, &ps);
                return 0;
            }
            case WM_CTLCOLORSTATIC: {
                LRESULT lr = 0;
                if (omni::common::HandleThemedCtlColor(msg, wparam, lparam, p->brushes, p->pal, lr)) {
                    return lr;
                }
                break;
            }
            case WM_DRAWITEM: {
                const DRAWITEMSTRUCT* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
                int id = static_cast<int>(wparam);
                auto kind = (id == IDOK)
                    ? omni::common::ThemedBtnKind::Primary
                    : omni::common::ThemedBtnKind::Danger;
                omni::common::DrawOwnerButton(dis, p->pal, kind, p->fonts.body, p->dpi);
                return TRUE;
            }
            case WM_TIMER: {
                if (p->remaining_sec > 0) {
                    --p->remaining_sec;
                }
                if (p->remaining_sec <= 0) {
                    KillTimer(hwnd, 1);
                    if (p->auto_approve) {
                        if (p->send_fn) p->send_fn(PromptState::Verdict::Approve);
                        p->approved = true;
                        p->verdict = PromptState::Verdict::Approve;
                    } else {
                        if (p->send_fn) p->send_fn(PromptState::Verdict::Timeout);
                        p->approved = false;
                        p->verdict = PromptState::Verdict::Timeout;
                    }
                    p->running = false;
                    DestroyWindow(hwnd);
                    return 0;
                }
                if (p->auto_approve) {
                    p->status_msg = "Auto-approving automatically in " + std::to_string(p->remaining_sec) + " seconds...";
                } else {
                    p->status_msg = "Request expires in " + std::to_string(p->remaining_sec) + " seconds (does not auto-accept)...";
                }
                if (p->lbl_timer) {
                    SetWindowTextA(p->lbl_timer, p->status_msg.c_str());
                }
                return 0;
            }
            case WM_COMMAND: {
                int id = LOWORD(wparam);
                if (id == IDOK) {
                    KillTimer(hwnd, 1);
                    if (p->send_fn) p->send_fn(PromptState::Verdict::Approve);
                    p->approved = true;
                    p->verdict = PromptState::Verdict::Approve;
                    p->running = false;
                    DestroyWindow(hwnd);
                    return 0;
                } else if (id == IDCANCEL) {
                    KillTimer(hwnd, 1);
                    if (p->send_fn) p->send_fn(PromptState::Verdict::Deny);
                    p->approved = false;
                    p->verdict = PromptState::Verdict::Deny;
                    p->running = false;
                    DestroyWindow(hwnd);
                    return 0;
                }
                break;
            }
            case WM_CLOSE:
                KillTimer(hwnd, 1);
                if (p->send_fn) p->send_fn(PromptState::Verdict::Deny);
                p->approved = false;
                p->verdict = PromptState::Verdict::Deny;
                p->running = false;
                DestroyWindow(hwnd);
                return 0;
            case WM_DESTROY:
                p->running = false;
                return 0;
        }
        return DefWindowProcA(hwnd, msg, wparam, lparam);
    };
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = "OmniRDAccessPromptWnd";
    RegisterClassExA(&wc);

    auto sc = [&](int v) { return omni::common::ScaleDpi(v, st.dpi); };
    const int w = sc(486);
    const int h = sc(234);
    RECT wa{};
    SystemParametersInfoA(SPI_GETWORKAREA, 0, &wa, 0);
    int x = wa.left + ((wa.right - wa.left) - w) / 2;
    int y = wa.top + ((wa.bottom - wa.top) - h) / 2;

    HWND hwnd = CreateWindowExA(
        WS_EX_TOPMOST, wc.lpszClassName, "Omni RD - Access Request",
        WS_POPUP | WS_SYSMENU, x, y, w, h, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        send_verdict(st.auto_approve ? PromptState::Verdict::Approve : PromptState::Verdict::Timeout);
        return st.auto_approve ? 0 : 1;
    }

    omni::common::ApplyModernWindowChrome(hwnd, st.pal, sc(12), true);
    int rr = sc(22);
    SetWindowRgn(hwnd, CreateRoundRectRgn(0, 0, w + 1, h + 1, rr, rr), TRUE);

    HWND lbl_body = CreateWindowExA(0, "STATIC", st.body_msg.c_str(), WS_CHILD | WS_VISIBLE | SS_NOPREFIX,
                                    sc(24), sc(56), sc(438), sc(84), hwnd, nullptr, nullptr, nullptr);
    omni::common::SetCtrlFont(lbl_body, st.fonts, omni::common::UiFontRole::Body);
    omni::common::TagControlSurface(lbl_body, 0);

    st.lbl_timer = CreateWindowExA(0, "STATIC", st.status_msg.c_str(), WS_CHILD | WS_VISIBLE | SS_NOPREFIX,
                                   sc(24), sc(144), sc(438), sc(22), hwnd, nullptr, nullptr, nullptr);
    omni::common::SetCtrlFont(st.lbl_timer, st.fonts, omni::common::UiFontRole::Card);
    omni::common::TagControlSurface(st.lbl_timer, 0);

    HWND btn_approve = CreateWindowExA(0, "BUTTON", "Approve", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP,
                                       sc(230), sc(180), sc(116), sc(36), hwnd,
                                       reinterpret_cast<HMENU>(IDOK), nullptr, nullptr);
    HWND btn_deny = CreateWindowExA(0, "BUTTON", "Deny", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP,
                                    sc(356), sc(180), sc(106), sc(36), hwnd,
                                    reinterpret_cast<HMENU>(IDCANCEL), nullptr, nullptr);
    omni::common::SetCtrlFont(btn_approve, st.fonts, omni::common::UiFontRole::Body);
    omni::common::SetCtrlFont(btn_deny, st.fonts, omni::common::UiFontRole::Body);
    omni::common::ApplyControlThemeRecursive(hwnd, st.pal.is_dark);

    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
    UpdateWindow(hwnd);
    SetTimer(hwnd, 1, 1000, nullptr);

    MSG msg;
    while (st.running && GetMessageA(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageA(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
    }

    send_verdict(st.verdict);
    st.brushes.Release();
    st.fonts.Release();
    s_pst = nullptr;
    return st.approved ? 0 : 1;
}

int main(int argc, char* argv[]) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // Above-Normal avoids starving foreground fullscreen games while keeping capture/UDP responsive
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    std::string client_ip = "127.0.0.1";
    uint16_t video_port = DEFAULT_VIDEO_UDP_PORT;
    uint16_t input_port = DEFAULT_INPUT_UDP_PORT;
    uint32_t bitrate_mbps = 48;
    int duration_seconds = 0;
    bool show_gui = true;
    bool start_minimized_in_tray = false;
    bool is_service_mode = false;
    bool is_agent_mode = false;
    bool start_console_visible = false;
    bool start_verbose_log = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--service") {
            is_service_mode = true;
        } else if (arg == "--agent") {
            is_agent_mode = true;
            start_minimized_in_tray = true;
        } else if (arg == "--tray") {
            start_minimized_in_tray = true;
        } else if (arg == "--client-ip" && i + 1 < argc) {
            client_ip = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            video_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        } else if (arg == "--input-port" && i + 1 < argc) {
            input_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        } else if (arg == "--bitrate" && i + 1 < argc) {
            bitrate_mbps = static_cast<uint32_t>(std::stoi(argv[++i]));
        } else if (arg == "--duration" && i + 1 < argc) {
            duration_seconds = std::stoi(argv[++i]);
            show_gui = false; // Automated CLI test mode
        } else if (arg == "--headless") {
            is_agent_mode = true;
        } else if (arg == "--show-console") {
            start_console_visible = true;
        } else if (arg == "--verbose-log") {
            start_verbose_log = true;
        } else if (arg == "--access-prompt" && i + 3 < argc) {
            std::string pipe_n = argv[++i];
            std::string cli_lbl = argv[++i];
            std::string ruser = argv[++i];
            int tsec = (i + 1 < argc) ? std::stoi(argv[++i]) : 30;
            bool auto_app = (i + 1 < argc) ? (std::stoi(argv[++i]) != 0) : true;
            return RunHostAccessPromptModal(pipe_n, cli_lbl, ruser, tsec, auto_app);
        }
    }

    // 2. If invoked by Windows Service Control Manager (`--service`), run Session 0 Watchdog Service
    if (is_service_mode) {
        return HostStartupManager::RunServiceDispatcher();
    }

    // 3. Single-Instance Coordination & SYSTEM Service Handoff:
    // If the user double-clicks "Omni RD Host Server" on the Desktop while the SYSTEM agent is
    // already running in the background/tray, signal the running instance to pop up its Dashboard!
    HostStartupManager::SetManualStopState(false);

    if (duration_seconds == 0) {
        bool already_running = false;
        HANDLE hSingleInstanceMutex = HostStartupManager::CreateAgentSingleInstanceMutex(already_running);
        if (already_running) {
            if (!LaunchUnifiedAppOnHostTab()) {
                HostStartupManager::SignalShowDashboard();
            }
            if (hSingleInstanceMutex) CloseHandle(hSingleInstanceMutex);
            return 0;
        }

        // If launched interactively by a user (not `--agent`) and the Windows Service is installed,
        // start the Windows Service so it spawns the persistent SYSTEM agent, then open unified Omni_RD Host tab.
        if (!is_agent_mode && HostStartupManager::TryStartServiceIfInstalled()) {
            if (hSingleInstanceMutex) CloseHandle(hSingleInstanceMutex);
            for (int wait_i = 0; wait_i < 20; ++wait_i) {
                Sleep(100);
                bool agent_up = false;
                HANDLE hCheck = HostStartupManager::CreateAgentSingleInstanceMutex(agent_up);
                if (hCheck) CloseHandle(hCheck);
                if (agent_up) {
                    if (!LaunchUnifiedAppOnHostTab()) {
                        HostStartupManager::SignalShowDashboard();
                    }
                    return 0;
                }
            }
            // Fallback: re-acquire mutex if service did not spawn agent
            hSingleInstanceMutex = HostStartupManager::CreateAgentSingleInstanceMutex(already_running);
        }
    }

    // Initialize unified single host log file so all host sessions (SYSTEM, Winlogon, Desktop) append to omni_host.log
    omni::common::Logger::Instance().Init("omni_host", /*single_log_file=*/true);
    {
        auto saved_host = omni::common::ReadHostRuntimeSnapshot();
        if (saved_host.verbose_log && !start_verbose_log) start_verbose_log = true;
        if (saved_host.show_console && !start_console_visible && !is_agent_mode) start_console_visible = true;
    }
    if (start_verbose_log) {
        omni::common::Logger::Instance().SetEnhancedLogging(true);
    }
    auto priv = HostStartupManager::QueryCurrentProcessPrivileges();
    OMNI_LOG_INFO("=== Omni RD Host Server v%s (PID: %lu, agent=%d, gui=%d, integrity=%s, elevated=%d, uiAccess=%d) Started ===",
                   OMNI_RD_VERSION_STR, GetCurrentProcessId(), is_agent_mode ? 1 : 0, show_gui ? 1 : 0,
                   priv.integrity.c_str(), priv.elevated ? 1 : 0, priv.ui_access ? 1 : 0);

    g_show_dash_event = HostStartupManager::CreateOrOpenGlobalEvent(
        HostStartupManager::kShowDashEventName, FALSE, FALSE);
    g_graceful_exit_event = HostStartupManager::CreateOrOpenGlobalEvent(
        HostStartupManager::kGracefulExitEventName, TRUE, FALSE);

    // Start Host Windows display-power monitor before Winlogon/desktop loops so idle screen-off is honored in all modes.
    HostPowerMonitor power_monitor;
    power_monitor.Start();

    if (show_gui) {
        DebugConsole::Initialize("Omni RD Host Server - Debug Console (CMD)", start_console_visible);
    } else {
        AttachConsole(ATTACH_PARENT_PROCESS);
    }

    std::printf("====================================================================\n");
    std::printf("  Omni_RD Host: Multi-Monitor Zero-Copy DXGI/WGC -> NVENC -> UDP   \n");
    std::printf("====================================================================\n");

    // Attach to active input desktop (Winlogon at pre-login boot screen, or Default when logged in)
    SwitchThreadToInputDesktop();

    // 4. Initialize Peripheral Manager (ViGEmBus Gamepads, RDP-Style WASAPI Mic Sink, Shared Webcam, USB/IP)
    HostPeripheralManager peripheral_mgr;
    peripheral_mgr.Initialize();

    // 5. Initialize Multiplexed UDP Network Engine & LAN Discovery Beacon
    std::string saved_client_ip;
    uint16_t saved_video_port = 0;
    uint8_t saved_monitors = 1;
    uint8_t saved_session_mode = SESSION_MODE_MIRROR;
    std::string saved_session_user;
    bool has_saved_session = HostStartupManager::LoadActiveClientSession(
        saved_client_ip, saved_video_port, saved_monitors, &saved_session_mode, &saved_session_user);
    if (has_saved_session && client_ip == "127.0.0.1") {
        client_ip = saved_client_ip;
        if (saved_video_port > 0) video_port = saved_video_port;
    }

    HostNetworkEngine net_engine;
    g_net_engine_ptr = &net_engine;
    omni::common::HostCredUnlockServer cred_unlock_srv;
    if (!is_agent_mode || HostStartupManager::IsRunningAsSystem()) {
        cred_unlock_srv.Start();
        net_engine.SetCredUnlockServer(&cred_unlock_srv);
    }
    net_engine.SetPeripheralManager(&peripheral_mgr);
    if (!net_engine.Initialize(client_ip, video_port, input_port)) {
        std::printf("[Error] Failed to initialize UDP Network Engine.\n");
        return 1;
    }
    ParsecVddManager::Instance().SetLayoutStatusCallback([&net_engine](bool ready, const char* stage_msg) {
        net_engine.SendSessionNoticeToActiveClient(
            ready ? SESSION_NOTICE_LAYOUT_READY : SESSION_NOTICE_LAYOUT_SETTLING,
            stage_msg ? stage_msg : "");
    });
    if (duration_seconds > 0 && omni::host::HostNetworkEngine::IsLoopbackClientIp(client_ip)) {
        net_engine.SetLoopbackTestMode(true);
    }

    omni::common::TcpResourceHostBridge tcp_res_bridge;
    tcp_res_bridge.SetLogger([](const std::string& msg) {
        OMNI_LOG_NET(LOG_LEVEL_INFO, "%s", msg.c_str());
    });
    if (!is_agent_mode || HostStartupManager::IsRunningAsSystem()) {
        uint16_t res_port = (input_port == DEFAULT_INPUT_UDP_PORT)
            ? DEFAULT_TCP_RESOURCE_PORT
            : static_cast<uint16_t>(DEFAULT_TCP_RESOURCE_PORT + (input_port % 1000));
        if (tcp_res_bridge.Start(res_port)) {
            net_engine.SetTcpResourceBridge(&tcp_res_bridge);
        }
    }

    bool start_virtual_only = false;
    if (has_saved_session && saved_session_mode == SESSION_MODE_RDP_LOGON) {
        DWORD proc_sid = HostStartupManager::GetCurrentSessionId();
        DWORD console_sid = WTSGetActiveConsoleSessionId();
        if (ParsecVddManager::ShouldAbortSavedRdpSessionOnRdpTakeover(
                has_saved_session, saved_session_mode,
                ParsecVddManager::IsRemoteRdpSessionActive(), proc_sid, console_sid)) {
            std::string reason = "A Windows RDP session took over the Host desktop. Your remote session was disconnected.";
            OMNI_LOG_WARN("[Security] %s (proc_sid=%lu console_sid=%lu)",
                          reason.c_str(),
                          static_cast<unsigned long>(proc_sid),
                          static_cast<unsigned long>(console_sid));
            net_engine.SendSessionNoticeTo(saved_client_ip, saved_video_port,
                                           SESSION_NOTICE_DISCONNECTED_OTHER_USER, reason);
            HostStartupManager::ClearActiveClientSession();
            has_saved_session = false;
        }
        if (has_saved_session && !saved_session_user.empty()) {
            std::string actual_user = HostStartupManager::GetActiveConsoleUsername(proc_sid);
            if (!actual_user.empty() && !HostSessionManager::UsersMatch(actual_user, saved_session_user)) {
                std::string reason = "Another user (" + actual_user +
                                     ") logged in to the Host session. Your remote session was disconnected.";
                OMNI_LOG_WARN("[Security] %s (expected='%s')", reason.c_str(), saved_session_user.c_str());
                net_engine.SendSessionNoticeTo(saved_client_ip, saved_video_port,
                                               SESSION_NOTICE_DISCONNECTED_OTHER_USER, reason);
                HostStartupManager::ClearActiveClientSession();
                has_saved_session = false;
            }
        }
        if (has_saved_session) {
            start_virtual_only = true;
            WakeHostDisplayForRemoteClient();
            ParsecVddManager::Instance().ArmPreUnlockPrivacyCurtain();
        }
    }

    ParsecVddManager::Instance().RestorePhysicalDisplaysIfOrphaned(start_virtual_only);

    if (has_saved_session) {
        net_engine.RestoreActiveClient(saved_client_ip, saved_video_port, saved_session_mode, saved_session_user);
    }

    // 5.5 Initialize Low-Latency Host -> Client WASAPI System Audio Loopback
    HostAudioCapturer audio_capturer;
    audio_capturer.SetActiveClientFlag(net_engine.ActiveClientFlag());
    audio_capturer.SetAudioPacketCallback([&net_engine](const HostAudioPacket& pkt) {
        net_engine.SendHostAudioPacket(pkt);
    });
    audio_capturer.Start(g_running);

    // 6. Initialize Dynamic Stream Capture & Hardware NVENC Pipeline across ALL connected displays
    std::string gpu_name;
    auto initial_outputs = EnumerateActiveOutputs(&gpu_name, start_virtual_only);

    HostStreamPipeline pipeline;
    g_pipeline_ptr = &pipeline;
    pipeline.Initialize(&net_engine, bitrate_mbps, gpu_name);
    if (has_saved_session && saved_session_mode == SESSION_MODE_RDP_LOGON) {
        pipeline.pending_virtual_only_.store(true, std::memory_order_release);
    }

    // Initialize displays immediately ONLY when resuming a persisted session or running interactive/CLI tests.
    // When running idle as a background agent with no connected client, defer DXGI/NVENC allocation until
    // a Client actually connects so Client-only machines incur zero idle capture/VRAM overhead.
    // Run EnsureStreams BEFORE StartWindowLayoutTracker so resuming a Winlogon->User virtual session
    // holds SweepSuppress and restores taskbars/windows from WindowLayoutLedger before HostStartup runs.
    if (has_saved_session || !is_agent_mode || duration_seconds > 0) {
        size_t boot_monitors = start_virtual_only
            ? std::clamp<size_t>(saved_monitors, 1, 3)
            : std::max<size_t>({ static_cast<size_t>(1), initial_outputs.size(), static_cast<size_t>(saved_monitors) });
        pipeline.EnsureStreams(boot_monitors, start_virtual_only);
    } else {
        OMNI_LOG_INFO("[Host] Idle agent mode with no active session; deferring DXGI/NVENC stream startup until Client connects.");
    }

    // Start continuous window placement ledger & taskbar-restore WinEvent tracker
    ParsecVddManager::Instance().StartWindowLayoutTracker();

    if (pipeline.GetActiveStreamsCount() == 0) {
        std::printf("[Host] Waiting for display output initialization; keeping UDP & LAN discovery beacon active on :%u/:%u\n",
                    input_port, DEFAULT_DISCOVERY_UDP_PORT);
    }

    net_engine.SetMonitorsRequestedCallback([&pipeline, &net_engine](uint8_t count) {
        if (net_engine.IsDeferredWinlogonPending()) {
            OMNI_LOG_INFO("[Pipeline] Ignoring premature MonitorCount(%u) while CredProv Winlogon unlock is pending", count);
            return;
        }
        if (!g_host_displays_awake.load(std::memory_order_acquire)) {
            WakeHostDisplayForRemoteClient();
        }
        pipeline.RequestMonitorsAsync(count);
    });

    net_engine.SetHdrCapsCallback([&pipeline](bool hevc_supported, bool hdr10_display, bool hdr_requested) {
        pipeline.UpdateClientHdrCaps(hevc_supported, hdr10_display, hdr_requested);
    });

    net_engine.SetSessionModeCallback([&pipeline](bool rdp_virtual_only, uint8_t monitors, bool lock_after_virtual_ready) {
        WakeHostDisplayForRemoteClient();
        pipeline.RequestModeAndMonitorsAsync(monitors, rdp_virtual_only, lock_after_virtual_ready);
    });

    net_engine.SetSessionEndedCallback([&pipeline](bool was_rdp, bool lock_ws) {
        if (was_rdp) {
            // Dispatch asynchronously so the UDP auth/input receiver thread NEVER blocks during physical restore!
            pipeline.RequestModeAndMonitorsAsync(1, false, lock_ws);
        }
    });

    net_engine.SetForceIdrCallback([&pipeline]() {
        pipeline.ForceIdrAll();
    });

    g_dash_info.hostname = GetHostComputerName();
    g_dash_info.lan_ip = GetLocalLanIp();
    g_dash_info.access_code.clear();
    g_dash_info.gpu_name = pipeline.GetGpuName();
    g_dash_info.input_port = input_port;
    g_dash_info.video_port = video_port;
    g_dash_info.monitor_count = pipeline.GetActiveStreamsCount();

    net_engine.SetBeaconDetails(
        g_dash_info.hostname,
        g_dash_info.lan_ip,
        "",
        g_dash_info.gpu_name,
        static_cast<uint8_t>(std::max<size_t>(1, g_dash_info.monitor_count)),
        input_port,
        video_port);

    std::printf("\n====================================================================\n");
    std::printf("  HOST CONNECTION DETAILS (Ready for Connection Strings):\n");
    std::printf("  -> Host Name   : %s\n", g_dash_info.hostname.c_str());
    std::printf("  -> Host LAN IP : %s:%u\n", g_dash_info.lan_ip.c_str(), input_port);
    std::printf("  -> Trust Mode  : Connection Strings & Paired Client Tokens\n");
    std::printf("  -> Monitors    : %zu active on %s\n", g_dash_info.monitor_count, g_dash_info.gpu_name.c_str());
    std::printf("====================================================================\n\n");

    auto last_vonly_retry_tp = std::chrono::steady_clock::time_point{};
    auto last_ad_idr_pulse_tp = std::chrono::steady_clock::time_point{};
    auto last_guard_poll_tp = std::chrono::steady_clock::time_point{};
    int ad_idr_settle_pulses = 0;
    bool prev_desktop_was_winlogon = IsInputDesktopWinlogon();
    bool prev_session_locked = HostStartupManager::IsSessionLocked(HostStartupManager::GetCurrentSessionId());
    bool prev_rdp_active = false;
    auto check_rdp_session_guard = [&]() {
        bool rdp_active = net_engine.IsRdpSessionActive();
        bool has_wts_unlock = g_local_unlock_event.load(std::memory_order_acquire);
        auto guard_now = std::chrono::steady_clock::now();
        // Once an RDP Logon session is settled on the unlocked Default desktop with virtual isolation active,
        // poll WTS/OpenInputDesktop at 500ms instead of 150ms (6.7x/sec) to avoid unnecessary Win32k desktop locks.
        if (rdp_active && prev_rdp_active && !has_wts_unlock && !prev_session_locked &&
            !prev_desktop_was_winlogon && ad_idr_settle_pulses == 0 && pipeline.IsVirtualOnlyActive() &&
            last_guard_poll_tp.time_since_epoch().count() != 0 &&
            std::chrono::duration_cast<std::chrono::milliseconds>(guard_now - last_guard_poll_tp).count() < 500) {
            return;
        }
        last_guard_poll_tp = guard_now;

        bool desktop_default = IsInputDesktopDefault();
        bool desktop_winlogon = IsInputDesktopWinlogon();
        DWORD cur_sid = HostStartupManager::GetCurrentSessionId();
        bool cur_locked = HostStartupManager::IsSessionLocked(cur_sid);
        bool wts_unlocked = g_local_unlock_event.exchange(false, std::memory_order_acq_rel);
        if (!rdp_active) {
            prev_rdp_active = false;
            ad_idr_settle_pulses = 0;
            g_saw_session_lock_event.store(false, std::memory_order_release);
            prev_desktop_was_winlogon = desktop_winlogon;
            prev_session_locked = cur_locked;
            return;
        }
        if (!prev_rdp_active) {
            prev_rdp_active = true;
            ad_idr_settle_pulses = 6;
            last_ad_idr_pulse_tp = std::chrono::steady_clock::now();
            g_saw_session_lock_event.store(cur_locked, std::memory_order_release);
            prev_desktop_was_winlogon = desktop_winlogon;
            prev_session_locked = cur_locked;
            wts_unlocked = false;
        }
        if (ad_idr_settle_pulses > 0 && desktop_default && pipeline.IsVirtualOnlyActive()) {
            auto now_tp = std::chrono::steady_clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now_tp - last_ad_idr_pulse_tp).count() >= 800) {
                last_ad_idr_pulse_tp = now_tp;
                --ad_idr_settle_pulses;
                pipeline.ForceIdrAll();
            }
        }
        bool in_startup_grace = net_engine.IsInRdpStartupGraceWindow(10'000'000) ||
                                pipeline.IsEnsureWorkerActive();
        std::string actual_user = HostStartupManager::GetActiveConsoleUsername(cur_sid);
        std::string expected_user = net_engine.GetExpectedRdpUser();
        bool same_user = HostSessionManager::UsersMatch(actual_user, expected_user);
        if (!in_startup_grace && !actual_user.empty() && !expected_user.empty() && !same_user) {
            prev_desktop_was_winlogon = desktop_winlogon;
            prev_session_locked = cur_locked;
            g_saw_session_lock_event.store(false, std::memory_order_release);
            net_engine.ForceDisconnectForOtherUser(actual_user, false);
            return;
        }
        if (cur_locked) {
            g_saw_session_lock_event.store(true, std::memory_order_release);
        }
        bool saw_real_lock = g_saw_session_lock_event.load(std::memory_order_acquire);
        bool was_really_locked = prev_session_locked && (prev_desktop_was_winlogon || saw_real_lock);
        bool unlocked_transition = (wts_unlocked || (prev_desktop_was_winlogon && prev_session_locked)) && desktop_default;
        if (!in_startup_grace && unlocked_transition && was_really_locked) {
            bool recent_remote = net_engine.WasRecentRemoteWinlogonActivity(90'000'000) ||
                                 net_engine.WasRecentRemoteActivity(10'000'000);
            bool auto_unlocked = net_engine.WasRecentAutoUnlock(45'000'000);
            if (HostSessionManager::ShouldDisconnectOnLocalUnlock(
                    true, same_user, recent_remote, was_really_locked, auto_unlocked)) {
                prev_desktop_was_winlogon = false;
                prev_session_locked = false;
                g_saw_session_lock_event.store(false, std::memory_order_release);
                std::string takeover_user = !actual_user.empty() ? actual_user : expected_user;
                net_engine.ForceDisconnectForOtherUser(takeover_user, true);
                return;
            }
        }
        if (desktop_default && !cur_locked) {
            g_saw_session_lock_event.store(false, std::memory_order_release);
        }
        prev_desktop_was_winlogon = desktop_winlogon;
        prev_session_locked = cur_locked;
        if (!pipeline.IsVirtualOnlyActive() &&
            !ParsecVddManager::IsRemoteRdpSessionActive() &&
            !net_engine.IsDeferredWinlogonPending()) {
            auto now_tp = std::chrono::steady_clock::now();
            if (!pipeline.IsEnsureWorkerActive() &&
                (desktop_default || last_vonly_retry_tp.time_since_epoch().count() == 0 ||
                 std::chrono::duration_cast<std::chrono::seconds>(now_tp - last_vonly_retry_tp).count() >= 3)) {
                last_vonly_retry_tp = now_tp;
                OMNI_LOG_ACT("RdpSessionPrivacyIsolation: enforcing virtual-only display isolation (desired_monitors=%zu, desktop_default=%d)",
                              pipeline.GetDesiredMonitors(), desktop_default ? 1 : 0);
                pipeline.RequestModeAndMonitorsAsync(pipeline.GetDesiredMonitors(), true);
            }
        }
    };

    omni::common::SystemMetricsSampler perf_sampler;
    auto last_perf_log = std::chrono::steady_clock::now();
    bool logged_first_perf = false;
    uint64_t last_perf_bytes = net_engine.GetBytesSent();
    uint64_t last_perf_pkts = net_engine.GetPacketsSent();
    auto log_periodic_perf = [&]() {
        auto now_tp = std::chrono::steady_clock::now();
        int64_t elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now_tp - last_perf_log).count();
        bool active_client = net_engine.HasActiveClient();
        int64_t interval_ms = active_client ? (logged_first_perf ? 5000 : 3000) : 30000;
        if (elapsed_ms < interval_ms) return;

        uint64_t cur_bytes = net_engine.GetBytesSent();
        uint64_t cur_pkts = net_engine.GetPacketsSent();
        double sec = static_cast<double>(elapsed_ms) / 1000.0;
        double omni_tx_mbps = (cur_bytes >= last_perf_bytes && sec > 0.01)
            ? (static_cast<double>(cur_bytes - last_perf_bytes) * 8.0) / (sec * 1'000'000.0)
            : 0.0;
        double omni_pps = (cur_pkts >= last_perf_pkts && sec > 0.01)
            ? static_cast<double>(cur_pkts - last_perf_pkts) / sec
            : 0.0;

        last_perf_bytes = cur_bytes;
        last_perf_pkts = cur_pkts;
        last_perf_log = now_tp;
        if (active_client) logged_first_perf = true;

        auto snap = perf_sampler.SampleAsyncCached();
        std::string sys_summary = omni::common::SystemMetricsSampler::FormatSummary(snap);
        OMNI_LOG_SYS(LOG_LEVEL_INFO, "[Resource] %s | OmniTx=%.2f Mbps (%.0f pps, FEC=%llu, TxQ=%zu, TxDrop=%llu)",
                      sys_summary.c_str(), omni_tx_mbps, omni_pps,
                      static_cast<unsigned long long>(net_engine.GetFecPacketsSent()),
                      net_engine.GetTxQueueDepth(),
                      static_cast<unsigned long long>(net_engine.GetTxQueueDrops()));
        if (active_client) {
            pipeline.LogPerfSummary(sec);
        }
    };

    HANDLE hUiDisconnectEv = omni::common::OpenOrCreateSharedEvent(omni::common::kHostDisconnectEventName, TRUE, FALSE);
    HANDLE hUiRefreshEv    = omni::common::OpenOrCreateSharedEvent(omni::common::kHostRefreshOptsEventName, TRUE, FALSE);
    auto last_snap_tp = std::chrono::steady_clock::time_point{};
    auto poll_ui_ipc_and_publish_state = [&](bool force_publish) {
        if (hUiDisconnectEv && WaitForSingleObject(hUiDisconnectEv, 0) == WAIT_OBJECT_0) {
            ResetEvent(hUiDisconnectEv);
            std::string target_id = "*";
            bool reject_cli = false;
            omni::common::ConsumeUiDisconnectRequest(target_id, reject_cli);
            OMNI_LOG_ACT("HostDisconnectClient: trigger=unified_ui target=%s reject=%d",
                          target_id.c_str(), reject_cli ? 1 : 0);
            if (reject_cli && !target_id.empty() && target_id != "*") {
                omni::common::RejectAndRemoveTrustedClient(omni::common::GetDefaultHostTrustPath(), target_id);
            }
            std::string notice = reject_cli
                ? "This client was removed/rejected by the Host. A new Connection String is required to reconnect."
                : "Session closed by Host.";
            net_engine.CloseActiveClientSession(target_id, reject_cli, notice);
            HostSessionManager::SetLocalLockScreenCurtain(false, "");
            if (g_lbl_status) {
                SetWindowTextA(g_lbl_status, "Status: Remote client disconnected. Local console active.");
            }
        }
        if (hUiRefreshEv && WaitForSingleObject(hUiRefreshEv, 0) == WAIT_OBJECT_0) {
            auto opts = omni::common::ReadHostRuntimeSnapshot();
            omni::common::Logger::Instance().SetEnhancedLogging(opts.verbose_log);
            if (show_gui && !is_agent_mode) {
                DebugConsole::SetVisible(opts.show_console);
            }
            if (g_chk_enhanced_log) {
                SendMessageA(g_chk_enhanced_log, BM_SETCHECK, opts.verbose_log ? BST_CHECKED : BST_UNCHECKED, 0);
            }
            if (g_chk_console) {
                SendMessageA(g_chk_console, BM_SETCHECK, opts.show_console ? BST_CHECKED : BST_UNCHECKED, 0);
            }
            // Note: do not clear hUiRefreshEv here unless service isn't installed so ServiceMain also sees it
            SC_HANDLE hSCM = OpenSCManagerA(nullptr, nullptr, SC_MANAGER_CONNECT);
            if (!hSCM) {
                ResetEvent(hUiRefreshEv);
            } else {
                SC_HANDLE hSvc = OpenServiceA(hSCM, HostStartupManager::kServiceName, SERVICE_QUERY_STATUS);
                if (!hSvc) ResetEvent(hUiRefreshEv);
                else CloseServiceHandle(hSvc);
                CloseServiceHandle(hSCM);
            }
        }

        auto now_tp = std::chrono::steady_clock::now();
        if (!force_publish && last_snap_tp.time_since_epoch().count() != 0 &&
            std::chrono::duration_cast<std::chrono::milliseconds>(now_tp - last_snap_tp).count() < 500) {
            return;
        }
        last_snap_tp = now_tp;

        omni::common::HostRuntimeSnapshot snap;
        snap.hostname            = g_dash_info.hostname;
        snap.lan_ip              = g_dash_info.lan_ip;
        snap.gpu_name            = g_dash_info.gpu_name;
        snap.access_pin.clear();
        snap.connected_client    = net_engine.GetConnectedClientIp();
        snap.connected_client_id = net_engine.GetConnectedClientId();
        snap.monitor_count    = static_cast<uint32_t>(pipeline.GetActiveStreamsCount());
        snap.video_port       = video_port;
        snap.input_port       = input_port;
        snap.show_console     = DebugConsole::IsVisible();
        snap.verbose_log      = omni::common::Logger::Instance().IsEnhancedLoggingEnabled();
        snap.frames_encoded   = pipeline.GetTotalEncodedFrames();
        snap.bytes_sent       = net_engine.GetBytesSent();
        snap.mic_pkts         = peripheral_mgr.GetMicPackets();
        snap.gamepad_pkts     = peripheral_mgr.GetGamepadPackets();
        if (!snap.connected_client.empty()) {
            snap.status_text = "Connected & Streaming to " + snap.connected_client;
        } else if (!IsInputDesktopDefault()) {
            snap.status_text = "Listening (Pre-Logon / Lock Screen Active) on UDP :" + std::to_string(input_port);
        } else {
            snap.status_text = "Listening on UDP :" + std::to_string(input_port) + " (LAN Beacon Active)";
        }
        omni::common::WriteHostRuntimeSnapshot(snap);
    };
    poll_ui_ipc_and_publish_state(true);

    if (show_gui) {
        // If started at cold boot or locked workstation (active desktop is "Winlogon"),
        // keep streaming & broadcasting the LAN beacon on Winlogon until a user unlocks "Default" desktop!
        while (g_running.load(std::memory_order_relaxed) && !IsInputDesktopDefault()) {
            if (g_graceful_exit_event && WaitForSingleObject(g_graceful_exit_event, 0) == WAIT_OBJECT_0) {
                g_handoff_exit.store(true, std::memory_order_release);
                g_running.store(false);
                break;
            }
            check_rdp_session_guard();
            log_periodic_perf();
            poll_ui_ipc_and_publish_state(false);
            g_high_res_timer.SetActive(net_engine.HasActiveClient() && g_host_displays_awake.load(std::memory_order_acquire));
            if (pipeline.GetActiveStreamsCount() == 0 &&
                !pipeline.IsEnsureWorkerActive() &&
                g_host_displays_awake.load(std::memory_order_acquire) &&
                (!is_agent_mode || net_engine.HasActiveClient())) {
                pipeline.RequestModeAndMonitorsAsync(pipeline.GetDesiredMonitors(), net_engine.IsRdpSessionActive());
            }
            size_t cur_mon = pipeline.GetActiveStreamsCount();
            if (cur_mon > 0 && cur_mon != g_dash_info.monitor_count) {
                g_dash_info.monitor_count = cur_mon;
                g_dash_info.gpu_name = pipeline.GetGpuName();
                net_engine.SetBeaconDetails(
                    g_dash_info.hostname, g_dash_info.lan_ip, g_dash_info.access_code,
                    g_dash_info.gpu_name, static_cast<uint8_t>(cur_mon), input_port, video_port);
            }
            std::string cur_ip = GetLocalLanIp();
            if (cur_ip != "127.0.0.1" && cur_ip != g_dash_info.lan_ip) {
                g_dash_info.lan_ip = cur_ip;
                net_engine.SetBeaconDetails(
                    g_dash_info.hostname, g_dash_info.lan_ip, g_dash_info.access_code,
                    g_dash_info.gpu_name, static_cast<uint8_t>(std::max<size_t>(1, g_dash_info.monitor_count)),
                    input_port, video_port);
            }
            std::this_thread::sleep_for(150ms);
        }

        if (g_running.load(std::memory_order_relaxed)) {
            check_rdp_session_guard();
            // Attach GUI thread to the logged-in user's "Default" desktop
            SwitchThreadToInputDesktop();

            INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_STANDARD_CLASSES };
            InitCommonControlsEx(&icc);
            g_wm_taskbar_created = RegisterWindowMessageA("TaskbarCreated");

            WNDCLASSEXA wc = { sizeof(wc) };
            wc.lpfnWndProc = HostDashboardWndProc;
            wc.hInstance = GetModuleHandleA(nullptr);
            wc.hIcon = LoadIconA(wc.hInstance, MAKEINTRESOURCEA(1));
            wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
            wc.hbrBackground = nullptr;
            wc.lpszClassName = "OmniRDHostDashboardV2";
            RegisterClassExA(&wc);

            g_host_theme_pref = omni::common::LoadThemePreference();
            g_host_palette = omni::common::ResolveThemePalette(g_host_theme_pref, omni::common::DetectOsLightTheme());
            g_host_brushes.Rebuild(g_host_palette);

            int sx = std::max(0, (GetSystemMetrics(SM_CXSCREEN) - kHostWinW) / 2);
            int sy = std::max(0, (GetSystemMetrics(SM_CYSCREEN) - kHostWinH) / 2);

            g_host_hwnd = CreateWindowExA(
                WS_EX_APPWINDOW,
                wc.lpszClassName,
                "Omni RD Host Server Dashboard v" OMNI_RD_VERSION_STR,
                WS_POPUP | WS_MINIMIZEBOX | WS_SYSMENU,
                sx, sy, kHostWinW, kHostWinH,
                nullptr, nullptr, wc.hInstance, nullptr);
            omni::common::ApplyModernWindowChrome(g_host_hwnd, g_host_palette, 14, true);
            omni::common::ApplyControlThemeRecursive(g_host_hwnd, g_host_palette.is_dark);
            WTSRegisterSessionNotification(g_host_hwnd, NOTIFY_FOR_THIS_SESSION);

            // Background `--agent` stays hidden without adding a second tray icon alongside Omni RD Client.
            bool initially_connected = !net_engine.GetConnectedClientIp().empty();
            if (is_agent_mode) {
                ShowWindow(g_host_hwnd, SW_HIDE);
            } else if (start_minimized_in_tray || initially_connected) {
                MinimizeHostToTray(g_host_hwnd);
            } else {
                AddOrUpdateTrayIcon(g_host_hwnd);
                ShowWindow(g_host_hwnd, SW_SHOW);
                UpdateWindow(g_host_hwnd);
            }
            SetTimer(g_host_hwnd, 1, 150, nullptr);

            bool was_connected = initially_connected;
            bool cached_rdp_blocked = false;
            auto last_ip_check_tp = std::chrono::steady_clock::time_point{};
            auto last_topo_poll_tp = std::chrono::steady_clock::time_point{};
            auto last_rdp_check_tp = std::chrono::steady_clock::time_point{};
            MSG msg;
            while (g_running.load(std::memory_order_relaxed) && GetMessageA(&msg, nullptr, 0, 0) > 0) {
                if (msg.message == WM_TIMER && g_host_hwnd) {
                    if (g_graceful_exit_event && WaitForSingleObject(g_graceful_exit_event, 0) == WAIT_OBJECT_0) {
                        g_handoff_exit.store(true, std::memory_order_release);
                        g_running.store(false);
                        DestroyWindow(g_host_hwnd);
                        continue;
                    }
                    auto tick_now = std::chrono::steady_clock::now();
                    check_rdp_session_guard();
                    log_periodic_perf();
                    poll_ui_ipc_and_publish_state(false);
                    // 1. Check if user double-clicked Desktop shortcut to bring Dashboard up from Tray
                    if (g_show_dash_event && WaitForSingleObject(g_show_dash_event, 0) == WAIT_OBJECT_0) {
                        RestoreHostFromTray(g_host_hwnd);
                    }

                    // 2. Re-check physical displays if 0 were active (NEVER block the Win32 GUI message loop on lifecycle_mutex_!)
                    if (pipeline.GetActiveStreamsCount() == 0 &&
                        !pipeline.IsEnsureWorkerActive() &&
                        g_host_displays_awake.load(std::memory_order_acquire) &&
                        (!is_agent_mode || net_engine.HasActiveClient())) {
                        bool want_vonly = net_engine.IsRdpSessionActive();
                        pipeline.RequestModeAndMonitorsAsync(pipeline.GetDesiredMonitors(), want_vonly);
                    }

                    // 3. Refresh LAN IP if DHCP finished after boot (throttled to every 5s so we never churn UDP sockets at 6.7 Hz)
                    bool beacon_dirty = false;
                    if (last_ip_check_tp.time_since_epoch().count() == 0 ||
                        std::chrono::duration_cast<std::chrono::milliseconds>(tick_now - last_ip_check_tp).count() >= 5000) {
                        last_ip_check_tp = tick_now;
                        std::string cur_ip = GetLocalLanIp();
                        if (cur_ip != "127.0.0.1" && cur_ip != g_dash_info.lan_ip) {
                            g_dash_info.lan_ip = cur_ip;
                            beacon_dirty = true;
                        }
                    }

                    // 4. Update monitor count label & LAN beacon if display count or IP changed
                    //    (WM_DISPLAYCHANGE triggers immediate topology sync; background poll runs every 3s to avoid 6.7 Hz EnumDisplaySettingsW stalls)
                    const bool displays_awake = g_host_displays_awake.load(std::memory_order_acquire);
                    size_t active_mons = pipeline.GetActiveStreamsCount();
                    if (active_mons > 0 && displays_awake &&
                        (last_topo_poll_tp.time_since_epoch().count() == 0 ||
                         std::chrono::duration_cast<std::chrono::milliseconds>(tick_now - last_topo_poll_tp).count() >= 3000)) {
                        last_topo_poll_tp = tick_now;
                        pipeline.SyncTopologyFromDesktop(false);
                    }
                    std::string client_conn = net_engine.GetConnectedClientIp();
                    bool is_connected = !client_conn.empty();
                    g_high_res_timer.SetActive(is_connected && displays_awake);
                    if (is_connected && displays_awake && active_mons > 0 &&
                        !pipeline.IsEnsureWorkerActive() &&
                        !ParsecVddManager::IsLedgerSweepSuppressed() &&
                        active_mons >= pipeline.GetDesiredMonitors() &&
                        IsInputDesktopDefault()) {
                        static auto s_last_win_guard = std::chrono::steady_clock::time_point{};
                        if (s_last_win_guard.time_since_epoch().count() == 0 ||
                            std::chrono::duration_cast<std::chrono::milliseconds>(tick_now - s_last_win_guard).count() >= 3000) {
                            s_last_win_guard = tick_now;
                            auto srects = pipeline.GetStreamedRects();
                            if (!srects.empty()) {
                                ParsecVddManager::EnforceWindowsInsideStreamedMonitors(srects);
                            }
                        }
                    }
                    if (active_mons != g_dash_info.monitor_count) {
                        g_dash_info.monitor_count = active_mons;
                        g_dash_info.gpu_name = pipeline.GetGpuName();
                        std::string line3 = "Display & Encoder:    " + std::to_string(g_dash_info.monitor_count) +
                                            " Display(s) on " + g_dash_info.gpu_name;
                        if (g_lbl_displays && IsWindowVisible(g_host_hwnd)) {
                            SetWindowTextA(g_lbl_displays, line3.c_str());
                        }
                        beacon_dirty = true;
                    }

                    if (beacon_dirty) {
                        net_engine.SetBeaconDetails(
                            g_dash_info.hostname,
                            g_dash_info.lan_ip,
                            g_dash_info.access_code,
                            g_dash_info.gpu_name,
                            static_cast<uint8_t>(std::max<size_t>(1, g_dash_info.monitor_count)),
                            input_port,
                            video_port);
                    }

                    // 5. Auto-Minimize Host Window to System Tray when a Client connects!
                    //    Throttle EnumDisplayDevicesA RDP check to 2.5s (fast SM_REMOTESESSION check is instant).
                    if (GetSystemMetrics(SM_REMOTESESSION) != 0) {
                        cached_rdp_blocked = true;
                    } else if (last_rdp_check_tp.time_since_epoch().count() == 0 ||
                               std::chrono::duration_cast<std::chrono::milliseconds>(tick_now - last_rdp_check_tp).count() >= 2500) {
                        last_rdp_check_tp = tick_now;
                        cached_rdp_blocked = ParsecVddManager::IsRemoteRdpSessionActive();
                    }
                    bool rdp_blocked = cached_rdp_blocked;
                    const bool dash_visible = IsWindowVisible(g_host_hwnd) != FALSE;
                    if (is_connected) {
                        if (dash_visible) {
                            std::string st = "Status: Connected & Streaming to Client at " + client_conn;
                            if (rdp_blocked && pipeline.GetDesiredMonitors() > active_mons) {
                                st += " (RDP/Enhanced Session: Switch Host to Basic Session for Multi-Monitor)";
                            }
                            SetWindowTextA(g_lbl_status, st.c_str());
                        }
                        if (!was_connected && !is_agent_mode && dash_visible) {
                            MinimizeHostToTray(g_host_hwnd);
                        }
                    } else if (dash_visible && (was_connected || rdp_blocked)) {
                        std::string st = "Status: Listening for Client on UDP :48011 (Broadcasting LAN Beacon on :48012)...";
                        if (rdp_blocked) {
                            st = "Status: Listening (:48011) - RDP/Enhanced Session active (Multi-Monitor requires Basic Session)";
                        }
                        SetWindowTextA(g_lbl_status, st.c_str());
                    }
                    was_connected = is_connected;

                    if (dash_visible && g_lbl_stats) {
                        uint64_t total_enc = pipeline.GetTotalEncodedFrames();
                        char stat_buf[256];
                        std::snprintf(stat_buf, sizeof(stat_buf),
                                      "Frames Encoded: %llu  |  Sent: %.2f MB  |  Mic Pkts: %llu  |  Gamepad Pkts: %llu",
                                      static_cast<unsigned long long>(total_enc),
                                      static_cast<double>(net_engine.GetBytesSent()) / (1024.0 * 1024.0),
                                      static_cast<unsigned long long>(peripheral_mgr.GetMicPackets()),
                                      static_cast<unsigned long long>(peripheral_mgr.GetGamepadPackets()));
                        SetWindowTextA(g_lbl_stats, stat_buf);
                    }
                }
                TranslateMessage(&msg);
                DispatchMessageA(&msg);
            }
        }
    } else {
        auto start_time = std::chrono::steady_clock::now();
        while (g_running.load(std::memory_order_relaxed)) {
            if (g_graceful_exit_event && WaitForSingleObject(g_graceful_exit_event, 0) == WAIT_OBJECT_0) {
                g_handoff_exit.store(true, std::memory_order_release);
                g_running.store(false);
                break;
            }
            check_rdp_session_guard();
            log_periodic_perf();
            poll_ui_ipc_and_publish_state(false);
            g_high_res_timer.SetActive(net_engine.HasActiveClient() && g_host_displays_awake.load(std::memory_order_acquire));
            std::this_thread::sleep_for(100ms);
            if (duration_seconds > 0) {
                auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::steady_clock::now() - start_time).count();
                if (elapsed >= duration_seconds) {
                    g_running.store(false);
                    break;
                }
            }
        }
    }

    g_running.store(false);
    ParsecVddManager::Instance().SetLayoutStatusCallback(nullptr);
    power_monitor.Stop();
    audio_capturer.Shutdown();
    tcp_res_bridge.Stop();
    cred_unlock_srv.Stop();
    net_engine.Shutdown(g_handoff_exit.load(std::memory_order_acquire));
    pipeline.StopAll();
    if (hUiRefreshEv) {
        CloseHandle(hUiRefreshEv);
        hUiRefreshEv = nullptr;
    }
    if (hUiDisconnectEv) {
        CloseHandle(hUiDisconnectEv);
        hUiDisconnectEv = nullptr;
    }
    if (g_graceful_exit_event) {
        CloseHandle(g_graceful_exit_event);
        g_graceful_exit_event = nullptr;
    }
    if (g_show_dash_event) {
        CloseHandle(g_show_dash_event);
        g_show_dash_event = nullptr;
    }

    std::printf("\n====================================================================\n");
    std::printf("[Summary] Host Pipeline Clean Shutdown:\n");
    std::printf("  -> Network: Sent %llu UDP data packets + %llu FEC parity packets (%.2f MB total)\n",
                static_cast<unsigned long long>(net_engine.GetPacketsSent()),
                static_cast<unsigned long long>(net_engine.GetFecPacketsSent()),
                static_cast<double>(net_engine.GetBytesSent()) / (1024.0 * 1024.0));
    std::printf("  -> Peripherals: Gamepad=%llu pkts | Mic Audio=%llu pkts | Host Audio=%llu pkts | Webcam=%llu frames\n",
                static_cast<unsigned long long>(peripheral_mgr.GetGamepadPackets()),
                static_cast<unsigned long long>(peripheral_mgr.GetMicPackets()),
                static_cast<unsigned long long>(audio_capturer.GetPacketsSent()),
                static_cast<unsigned long long>(peripheral_mgr.GetWebcamFrames()));
    std::printf("====================================================================\n");

    g_high_res_timer.SetActive(false);
    return 0;
}
