#pragma once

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

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "client_instance_tray.hpp"
#include "client_profiles.hpp"
#include "../common/connection_trust.hpp"
#include "debug_console.hpp"
#include "protocol.h"
#include "tcp_resource_channel.hpp"
#include "theme_manager.hpp"
#include "themed_ui.hpp"
#include "version.h"
#include "../common/host_state.hpp"
#include "../common/logger.hpp"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace omni::client {

struct ClientConnectionConfig {
    bool        accepted = false;
    std::string host_custom_name;
    std::string host_ip = "127.0.0.1";
    std::string access_code;
    std::string saved_host_id;
    std::string trust_token;
    std::string invite_id;
    std::string invite_secret;
    bool        key_one_time = false;
    int64_t     key_expires_epoch = 0;
    uint16_t    video_port = DEFAULT_VIDEO_UDP_PORT;
    uint16_t    input_port = DEFAULT_INPUT_UDP_PORT;
    int         num_monitors = 1;
    int         win_width = 1366;
    int         win_height = 768;
    bool        match_host_native = true;
    bool        start_fullscreen = false;
    bool        borderless = false;
    bool        enable_mic = true;
    bool        enable_webcam = true;
    bool        enable_host_audio = true;
    int         win_key_mode = 0; // 0=Fullscreen only, 1=On remote PC, 2=On this PC
    bool        enable_clipboard = true;
    bool        enable_printers = true;
    bool        enable_drives = false;
    std::string shared_drives = "*";
    std::string preferred_webcam;
    std::vector<std::string> available_webcams;
    bool        enable_gamepad = true;
    bool        enable_ports = false;
    bool        enable_smart_card_webauthn = false;
    std::string usbip_bus_id;
    bool        enable_location = false;
    bool        minimize_to_tray = false;
    bool        start_in_tray = false;
    bool        show_debug_console = false;
    bool        show_fps_hud = false;
    bool        enhanced_logging = false;
    bool        rdp_user_logon = true;
    bool        allow_mirror_mode = false;
    std::string win_username;
    std::string win_password;
    std::string conn_string_input;
    int         initial_tab = 0; // 0=Connect, 1=Host, 2=Settings, 3=Logs
};

class ClientLauncherDialog {
public:
    static bool Show(ClientConnectionConfig& config,
                     omni::common::ClientTrayCoordinator* tray_coord = nullptr,
                     omni::common::ClientTrayController* tray_ctrl = nullptr) {
        s_config_ = config;
        s_config_.accepted = false;
        s_tray_coord_ = tray_coord;
        s_tray_ = tray_ctrl;
        switch (config.initial_tab) {
            case 1:  s_active_tab_ = Tab::HostServer; break;
            case 2:  s_active_tab_ = Tab::Settings;   break;
            case 3:  s_active_tab_ = Tab::Logs;       break;
            default: s_active_tab_ = Tab::Hosts;      break;
        }
        s_hovered_top_ = omni::common::TopBarBtn::None;
        s_profiles_path_ = omni::common::GetDefaultClientProfilesPath();
        s_store_ = omni::common::LoadClientProfilesFromPath(s_profiles_path_);
        s_theme_pref_ = s_store_.app_settings.theme;
        s_palette_ = omni::common::ResolveThemePalette(s_theme_pref_, omni::common::DetectOsLightTheme());
        s_brushes_.Rebuild(s_palette_);

        // Apply saved app settings (unless overridden explicitly before Show)
        s_config_.show_fps_hud = s_store_.app_settings.show_fps_hud;
        s_config_.show_debug_console = s_store_.app_settings.show_debug_console;
        s_config_.enhanced_logging = s_store_.app_settings.enhanced_logging;
        s_config_.minimize_to_tray = s_store_.app_settings.minimize_to_tray;
        DebugConsole::SetVisible(s_config_.show_debug_console);
        omni::common::Logger::Instance().SetEnhancedLogging(s_config_.enhanced_logging);

        int def_idx = omni::common::FindDefaultHostIndex(s_store_.hosts);
        if (def_idx >= 0) {
            s_selected_host_id_ = s_store_.hosts[static_cast<size_t>(def_idx)].id;
            s_creating_new_profile_ = false;
            ApplyProfileToConfig(s_store_.hosts[static_cast<size_t>(def_idx)], s_config_);
        } else {
            s_selected_host_id_.clear();
            s_creating_new_profile_ = true;
            auto def_p = omni::common::MakeDefaultProfileFromSettings(s_store_.app_settings);
            def_p.host_ip = s_config_.host_ip;
            ApplyProfileToConfig(def_p, s_config_);
        }

        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);

        s_local_ips_cache_ = QueryLocalIpv4Addresses();
        s_host_snap_ = omni::common::ReadHostRuntimeSnapshot();
        s_prev_side_sig_.clear();

        INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_STANDARD_CLASSES | ICC_LISTVIEW_CLASSES };
        InitCommonControlsEx(&icc);

        WNDCLASSEXA wc = { sizeof(wc) };
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = DialogWndProc;
        wc.hInstance = GetModuleHandleA(nullptr);
        wc.hIcon = LoadIconA(wc.hInstance, MAKEINTRESOURCEA(1));
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = "OmniRDClientLauncherV2";
        RegisterClassExA(&wc);

        POINT cursor_pt = {};
        GetCursorPos(&cursor_pt);
        HMONITOR init_mon = MonitorFromPoint(cursor_pt, MONITOR_DEFAULTTONEAREST);
        MONITORINFO init_mi = { sizeof(init_mi) };
        RECT work_rc = {};
        if (init_mon && GetMonitorInfoA(init_mon, &init_mi)) {
            work_rc = init_mi.rcWork;
        } else {
            SystemParametersInfoA(SPI_GETWORKAREA, 0, &work_rc, 0);
        }
        s_dpi_ = omni::common::GetPointMonitorDpi(cursor_pt);
        int min_w_px = omni::common::ScaleDpi(kMinWinW, s_dpi_);
        int min_h_px = omni::common::ScaleDpi(kMinWinH, s_dpi_);
        int work_w = std::max(min_w_px, static_cast<int>(work_rc.right - work_rc.left));
        int work_h = std::max(min_h_px, static_cast<int>(work_rc.bottom - work_rc.top));
        int saved_dip_w = kMinWinW;
        int saved_dip_h = kMinWinH;
        LoadSavedWindowSize(saved_dip_w, saved_dip_h);
        int init_w = std::clamp(omni::common::ScaleDpi(saved_dip_w, s_dpi_), min_w_px, work_w);
        int init_h = std::clamp(omni::common::ScaleDpi(saved_dip_h, s_dpi_), min_h_px, work_h);
        s_win_w_ = init_w;
        s_win_h_ = init_h;

        int pos_x = work_rc.left + std::max(0, (work_w - init_w) / 2);
        int pos_y = work_rc.top  + std::max(0, (work_h - init_h) / 2);

        HWND hwnd = CreateWindowExA(
            WS_EX_APPWINDOW,
            wc.lpszClassName,
            "Omni RD v" OMNI_RD_VERSION_STR,
            WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU,
            pos_x, pos_y, init_w, init_h,
            nullptr, nullptr, wc.hInstance, nullptr);

        s_hwnd_ = hwnd;
        omni::common::ApplyModernWindowChrome(hwnd, s_palette_, omni::common::ScaleDpi(14, s_dpi_), true);
        omni::common::ApplyControlThemeRecursive(hwnd, s_palette_.is_dark);

        if (s_tray_ && (!s_tray_coord_ || s_tray_coord_->OwnsTray())) {
            s_tray_->SetNotifyTarget(hwnd, WM_TRAY_NOTIFY);
            s_tray_->EnsureCreated(false, s_config_.start_in_tray
                ? "Omni Remote Desktop (Click to Open)"
                : "Omni Remote Desktop");
        }
        if (!s_config_.start_in_tray) {
            if (s_tray_coord_) s_tray_coord_->SetHiddenIdleLauncher(false);
            ShowWindow(hwnd, SW_SHOW);
            UpdateWindow(hwnd);
        } else {
            if (s_tray_coord_) s_tray_coord_->SetHiddenIdleLauncher(true);
        }

        SetTimer(hwnd, 1, 250, nullptr);

        MSG msg;
        while (GetMessageA(&msg, nullptr, 0, 0) > 0) {
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_TAB && s_active_tab_ == Tab::Hosts) {
                if (HandleHostsTabOrder(msg.hwnd)) continue;
            }
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN && s_active_tab_ == Tab::Hosts &&
                s_creating_new_profile_ && s_edit_conn_str_ &&
                (msg.hwnd == s_edit_conn_str_ || GetFocus() == s_edit_conn_str_)) {
                PostMessageA(hwnd, WM_COMMAND, MAKEWPARAM(IDC_BTN_DECODE_STR, BN_CLICKED),
                             reinterpret_cast<LPARAM>(s_btn_decode_str_));
                continue;
            }
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN && s_active_tab_ == Tab::Hosts &&
                !s_creating_new_profile_ && s_edit_pass_ &&
                (msg.hwnd == s_edit_pass_ || GetFocus() == s_edit_pass_)) {
                SaveCurrentHostProfileFromForm(true);
                PostMessageA(hwnd, WM_COMMAND, MAKEWPARAM(IDC_BTN_CONNECT, BN_CLICKED),
                             reinterpret_cast<LPARAM>(s_btn_connect_));
                continue;
            }
            if (!IsDialogMessageA(hwnd, &msg)) {
                TranslateMessage(&msg);
                DispatchMessageA(&msg);
            }
        }

        if (s_tray_coord_) s_tray_coord_->SetHiddenIdleLauncher(false);
        if (s_tray_) s_tray_->SetNotifyTarget(nullptr, 0);
        s_tray_ = nullptr;
        s_tray_coord_ = nullptr;
        s_hwnd_ = nullptr;
        config = s_config_;
        return s_config_.accepted;
    }

    static constexpr int kMinWinW   = 880;
    static constexpr int kMinWinH   = 720;
    static constexpr int kTopBarH   = 42;
    static constexpr int kSidebarW  = 176;

    struct DialogLayout {
        int dpi = 96;
        int cw = kMinWinW;
        int ch = kMinWinH;
        int cw_dip = kMinWinW;
        int ch_dip = kMinWinH;
        int dw = 0;
        int dh = 0;
        int top_bar_h = kTopBarH;
        int sidebar_w = kSidebarW;
        int main_x = kSidebarW + 16;
        int main_r = kMinWinW - 16;
        int main_w = 652;
        int footer_y = kMinWinH - 74;
        RECT side_card{};
        RECT side_txt{};
        RECT h_card1l{}, h_card2{}, h_card3{};
        RECT hs_card1{}, hs_card2{}, hs_card3{};
        RECT s_card1{}, s_card2{}, s_card3{};
        RECT l_card1{}, l_card2{};
    };

    static DialogLayout ComputeDialogLayout(int cw, int ch, int dpi = 96) {
        auto s = [&](int dip) { return omni::common::ScaleDpi(dip, dpi); };
        DialogLayout lay;
        lay.dpi = (dpi > 0) ? dpi : 96;
        lay.cw = std::max(s(kMinWinW), cw);
        lay.ch = std::max(s(kMinWinH), ch);
        lay.cw_dip = std::max(kMinWinW, omni::common::UnscaleDpi(lay.cw, lay.dpi));
        lay.ch_dip = std::max(kMinWinH, omni::common::UnscaleDpi(lay.ch, lay.dpi));
        lay.dw = lay.cw_dip - kMinWinW;
        lay.dh = lay.ch_dip - kMinWinH;

        lay.top_bar_h = s(kTopBarH);
        lay.sidebar_w = s(kSidebarW);
        lay.main_x = lay.sidebar_w + s(16);
        lay.main_r = lay.cw - s(16);
        lay.main_w = lay.main_r - lay.main_x;
        lay.footer_y = lay.ch - s(74);

        lay.side_card = { s(12), lay.ch - s(176), lay.sidebar_w - s(12), lay.ch - s(14) };
        lay.side_txt  = { s(22), lay.ch - s(146), lay.sidebar_w - s(22), lay.ch - s(22) };

        int card1_b = s(198 + lay.dh);
        lay.h_card1l = { lay.main_x, s(56), lay.main_r, card1_b };
        lay.h_card2  = { lay.main_x, s(208 + lay.dh), lay.main_r, s(414 + lay.dh) };
        lay.h_card3  = { lay.main_x, s(424 + lay.dh), lay.main_r, s(620 + lay.dh) };

        lay.hs_card1 = { lay.main_x, s(56),  lay.main_r, s(266) };
        lay.hs_card2 = { lay.main_x, s(276), lay.main_r, s(382) };
        lay.hs_card3 = { lay.main_x, s(392), lay.main_r, lay.ch - s(88) };

        lay.s_card1  = { lay.main_x, s(56),  lay.main_r, s(224) };
        lay.s_card2  = { lay.main_x, s(238), lay.main_r, s(404) };
        lay.s_card3  = { lay.main_x, s(418), lay.main_r, lay.ch - s(96) };

        int logs_top = s(56);
        int logs_bot = lay.ch - s(96);
        int logs_h = std::max(s(300), logs_bot - logs_top);
        int conn_h = std::max(s(170), (logs_h * 40) / 100);
        lay.l_card1  = { lay.main_x, logs_top, lay.main_r, logs_top + conn_h };
        lay.l_card2  = { lay.main_x, logs_top + conn_h + s(10), lay.main_r, logs_bot };
        return lay;
    }

private:
    enum class Tab { Hosts = 0, HostServer = 1, Settings = 2, Logs = 3 };

    static void LoadSavedWindowSize(int& w, int& h) {
        HKEY hk = nullptr;
        if (RegOpenKeyExA(HKEY_CURRENT_USER, "Software\\Omni_RD", 0, KEY_READ, &hk) == ERROR_SUCCESS) {
            DWORD vw = 0, vh = 0, sz = sizeof(DWORD), t = 0;
            if (RegQueryValueExA(hk, "LauncherWinW", nullptr, &t, reinterpret_cast<LPBYTE>(&vw), &sz) == ERROR_SUCCESS && t == REG_DWORD) {
                w = static_cast<int>(vw);
            }
            sz = sizeof(DWORD); t = 0;
            if (RegQueryValueExA(hk, "LauncherWinH", nullptr, &t, reinterpret_cast<LPBYTE>(&vh), &sz) == ERROR_SUCCESS && t == REG_DWORD) {
                h = static_cast<int>(vh);
            }
            RegCloseKey(hk);
        }
    }

    static void SaveWindowSize(int w, int h) {
        if (w < kMinWinW || h < kMinWinH) return;
        HKEY hk = nullptr;
        if (RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\Omni_RD", 0, nullptr, 0, KEY_WRITE, nullptr, &hk, nullptr) == ERROR_SUCCESS) {
            DWORD vw = static_cast<DWORD>(w);
            DWORD vh = static_cast<DWORD>(h);
            RegSetValueExA(hk, "LauncherWinW", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&vw), sizeof(DWORD));
            RegSetValueExA(hk, "LauncherWinH", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&vh), sizeof(DWORD));
            RegCloseKey(hk);
        }
    }

    // Navigation IDs
    static constexpr int IDC_NAV_HOSTS       = 3001;
    static constexpr int IDC_NAV_SETTINGS    = 3002;
    static constexpr int IDC_NAV_LOGS        = 3003;
    static constexpr int IDC_NAV_HOST_SRV    = 3004;

    // Hosts Tab IDs
    static constexpr int IDC_SAVED_LIST      = 3101;
    static constexpr int IDC_BTN_NEW_HOST    = 3103;
    static constexpr int IDC_BTN_SAVE_HOST   = 3104;
    static constexpr int IDC_BTN_DEF_HOST    = 3105;
    static constexpr int IDC_BTN_DEL_HOST    = 3106;
    static constexpr int IDC_EDIT_NAME       = 3109;
    static constexpr int IDC_EDIT_IP         = 3110;
    static constexpr int IDC_EDIT_CONN_STR   = 3111;
    static constexpr int IDC_RAD_MIRROR      = 3112;
    static constexpr int IDC_RAD_RDP         = 3113;
    static constexpr int IDC_EDIT_USER       = 3114;
    static constexpr int IDC_EDIT_PASS       = 3115;
    static constexpr int IDC_CMB_MONS        = 3116;
    static constexpr int IDC_CMB_RES         = 3117;
    static constexpr int IDC_CHK_BORDER      = 3118;
    static constexpr int IDC_BTN_CONNECT     = 3121;
    static constexpr int IDC_BTN_CANCEL      = 3122;
    static constexpr int IDC_BTN_LOCAL_RES         = 3123;
    static constexpr int IDC_BTN_DECODE_STR        = 3124;
    static constexpr int IDC_BTN_SAVE_DISPLAY_HOST = 3125;

    // Settings Tab IDs
    static constexpr int IDC_RAD_THEME_SYS   = 3201;
    static constexpr int IDC_RAD_THEME_DARK  = 3202;
    static constexpr int IDC_RAD_THEME_LIGHT = 3203;
    static constexpr int IDC_CMB_DEF_MONS    = 3204;
    static constexpr int IDC_CMB_DEF_RES     = 3205;
    static constexpr int IDC_CHK_DEF_BORDER  = 3206;
    static constexpr int IDC_CHK_DEF_MIC     = 3207;
    static constexpr int IDC_CHK_DEF_WEBCAM  = 3208;
    static constexpr int IDC_CHK_FPS         = 3209;
    static constexpr int IDC_CHK_CONSOLE     = 3210;
    static constexpr int IDC_CHK_ENH_LOG     = 3211;
    static constexpr int IDC_BTN_SAVE_SET    = 3212;
    static constexpr int IDC_CHK_MIN_TRAY    = 3213;

    // Logs Tab IDs
    static constexpr int IDC_EDIT_LOG_VIEW       = 3301;
    static constexpr int IDC_BTN_REFRESH_LOG     = 3302;
    static constexpr int IDC_BTN_LOGS_DIR        = 3303;
    static constexpr int IDC_BTN_CLEAR_LOGS      = 3304;
    static constexpr int IDC_BTN_COLLECT_LOGS    = 3305;
    static constexpr int IDC_LV_CONN_LOG         = 3306;
    static constexpr int IDC_BTN_CLEAR_CONN_LOG  = 3307;

    // Host Server Tab IDs
    static constexpr int IDC_LV_HOST_HISTORY        = 3401;
    static constexpr int IDC_BTN_HOST_TOGGLE        = 3402;
    static constexpr int IDC_BTN_HOST_CLOSE_SESSION = 3403;
    static constexpr int IDC_BTN_HOST_REMOVE_CLIENT = 3404;
    static constexpr int IDC_CHK_HOST_STARTUP       = 3405;
    static constexpr int IDC_CHK_HOST_CONSOLE       = 3406;
    static constexpr int IDC_CHK_HOST_VERBOSE       = 3407;
    static constexpr int IDC_BTN_HOST_OPEN_LOG      = 3408;
    static constexpr int IDC_BTN_HOST_REFRESH       = 3409;
    static constexpr int IDC_BTN_HOST_CLOSE         = 3411;
    static constexpr int IDC_CHK_HOST_ONETIME       = 3412;
    static constexpr int IDC_CHK_HOST_EXPIRY        = 3413;
    static constexpr int IDC_CMB_HOST_EXPIRY        = 3414;
    static constexpr int IDC_CHK_HOST_PASSCODE      = 3415;
    static constexpr int IDC_EDIT_HOST_PASSCODE     = 3416;
    static constexpr int IDC_BTN_HOST_GEN_STR       = 3417;
    static constexpr int IDC_EDIT_HOST_CONN_STR     = 3418;
    static constexpr int IDC_BTN_HOST_COPY_STR      = 3419;
    static constexpr int IDC_BTN_HOST_COLLECT_LOGS  = 3420;
    static constexpr UINT WM_TRAY_NOTIFY           = WM_APP + 78;

    static bool HandleTrayAction(HWND hwnd) {
        if (!s_tray_ || (s_tray_coord_ && !s_tray_coord_->OwnsTray())) {
            return false;
        }
        auto tray_act = s_tray_->ConsumeAction();
        if (tray_act == omni::common::ClientTrayAction::Restore) {
            if (s_tray_coord_) {
                s_tray_coord_->SignalRestoreAll();
                s_tray_coord_->SetHiddenIdleLauncher(false);
            }
            s_tray_->EnsureCreated(false, "Omni Remote Desktop");
            if (!IsWindowVisible(hwnd)) ShowWindow(hwnd, SW_SHOW);
            if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
            SetForegroundWindow(hwnd);
            return false;
        }
        if (tray_act == omni::common::ClientTrayAction::NewWindow) {
            OMNI_LOG_ACT("TrayNewConnectionWindow");
            omni::common::LaunchNewClientInstance(s_config_.allow_mirror_mode);
            return false;
        }
        if (tray_act == omni::common::ClientTrayAction::Exit) {
            if (s_tray_coord_) {
                s_tray_coord_->SignalCloseAll();
                s_tray_coord_->SetHiddenIdleLauncher(false);
            }
            s_config_.accepted = false;
            DestroyWindow(hwnd);
            return true;
        }
        return false;
    }

    static void ApplyProfileToConfig(const omni::common::SavedHostProfile& p, ClientConnectionConfig& cfg) {
        cfg.host_custom_name         = p.custom_name;
        cfg.host_ip                  = p.host_ip;
        cfg.saved_host_id            = p.id;
        cfg.video_port               = p.video_port > 0 ? p.video_port : DEFAULT_VIDEO_UDP_PORT;
        cfg.input_port               = p.input_port > 0 ? p.input_port : DEFAULT_INPUT_UDP_PORT;
        cfg.access_code              = p.access_code;
        cfg.rdp_user_logon           = p.rdp_user_logon;
        cfg.win_username             = p.win_username;
        cfg.win_password.clear();
        cfg.trust_token.clear();
        if (!p.encrypted_trust_token_hex.empty()) {
            omni::common::DpapiDecryptSecretFromHex(p.encrypted_trust_token_hex, cfg.trust_token);
        }
        cfg.num_monitors             = std::clamp(p.num_monitors, 1, 4);
        cfg.win_width                = p.win_width;
        cfg.win_height               = p.win_height;
        cfg.match_host_native        = p.match_host_native;
        cfg.start_fullscreen         = p.start_fullscreen;
        cfg.borderless               = p.borderless;
        cfg.enable_mic               = p.enable_mic;
        cfg.enable_webcam            = p.enable_webcam;
        cfg.enable_host_audio        = p.enable_host_audio;
        cfg.win_key_mode             = std::clamp(p.win_key_mode, 0, 2);
        cfg.enable_clipboard         = p.enable_clipboard;
        cfg.enable_printers          = p.enable_printers;
        cfg.enable_drives            = p.enable_drives;
        cfg.shared_drives            = p.shared_drives.empty() ? "*" : p.shared_drives;
        cfg.preferred_webcam         = p.preferred_webcam;
        cfg.enable_gamepad           = p.enable_gamepad;
        cfg.enable_ports             = false;
        cfg.enable_smart_card_webauthn = false;
        cfg.usbip_bus_id.clear();
        cfg.enable_location          = false;
    }

    static bool HandleHostsTabOrder(HWND msg_hwnd) {
        HWND focused = GetFocus();
        bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (focused == s_edit_conn_str_ || msg_hwnd == s_edit_conn_str_) {
            HWND target = shift ? s_btn_new_host_ : s_btn_decode_str_;
            if (target && IsWindowVisible(target)) SetFocus(target);
            return true;
        }
        if (focused == s_edit_name_ || msg_hwnd == s_edit_name_) {
            HWND target = shift ? s_list_saved_ : s_edit_ip_;
            if (target && IsWindowVisible(target)) {
                SetFocus(target);
                if (target == s_edit_ip_) SendMessageA(target, EM_SETSEL, 0, -1);
            }
            return true;
        }
        if (focused == s_edit_user_ || msg_hwnd == s_edit_user_) {
            HWND target = shift ? s_edit_ip_ : s_edit_pass_;
            SetFocus(target);
            SendMessageA(target, EM_SETSEL, 0, -1);
            return true;
        }
        if (focused == s_edit_pass_ || msg_hwnd == s_edit_pass_) {
            HWND target = shift ? s_edit_user_ : s_cmb_mons_;
            SetFocus(target);
            if (target == s_edit_user_) SendMessageA(target, EM_SETSEL, 0, -1);
            return true;
        }
        if (focused == s_edit_ip_ || msg_hwnd == s_edit_ip_) {
            HWND target = shift ? s_edit_name_
                                : ((SendMessageA(s_rad_rdp_, BM_GETCHECK, 0, 0) == BST_CHECKED) ? s_edit_user_ : s_cmb_mons_);
            SetFocus(target);
            if (target == s_edit_name_ || target == s_edit_user_) SendMessageA(target, EM_SETSEL, 0, -1);
            return true;
        }
        return false;
    }

    static constexpr int kModalTopBarH = 38;

    static bool HandleModalTopBarMessage(HWND hwnd,
                                           UINT msg,
                                           WPARAM wparam,
                                           LPARAM lparam,
                                           const char* title,
                                           omni::common::TopBarBtn& hovered_btn,
                                           LRESULT& out_res) {
        int dpi = (s_dpi_ > 0) ? s_dpi_ : 96;
        int top_h = omni::common::ScaleDpi(kModalTopBarH, dpi);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        int cw = std::max(1, static_cast<int>(rc.right));
        int ch = std::max(1, static_cast<int>(rc.bottom));
        auto top_lay = omni::common::ComputeTopBarLayout(cw, top_h, false, dpi, false);

        switch (msg) {
            case WM_NCHITTEST: {
                POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
                ScreenToClient(hwnd, &pt);
                if (pt.y >= 0 && pt.y < top_h &&
                    omni::common::HitTestTopBarButtons(top_lay, pt) == omni::common::TopBarBtn::None) {
                    out_res = HTCAPTION;
                    return true;
                }
                out_res = HTCLIENT;
                return true;
            }
            case WM_NCMOUSEMOVE:
                if (hovered_btn != omni::common::TopBarBtn::None) {
                    hovered_btn = omni::common::TopBarBtn::None;
                    RECT bar_rc = { 0, 0, cw, top_h };
                    InvalidateRect(hwnd, &bar_rc, FALSE);
                }
                out_res = 0;
                return true;
            case WM_MOUSEMOVE: {
                POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
                auto h = omni::common::HitTestTopBarButtons(top_lay, pt);
                if (h != hovered_btn) {
                    hovered_btn = h;
                    RECT bar_rc = { 0, 0, cw, top_h };
                    InvalidateRect(hwnd, &bar_rc, FALSE);
                }
                out_res = 0;
                return true;
            }
            case WM_LBUTTONUP: {
                POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
                if (omni::common::HitTestTopBarButtons(top_lay, pt) == omni::common::TopBarBtn::Close) {
                    PostMessageA(hwnd, WM_CLOSE, 0, 0);
                }
                out_res = 0;
                return true;
            }
            case WM_ERASEBKGND:
                out_res = 1;
                return true;
            case WM_PAINT: {
                PAINTSTRUCT ps;
                HDC hdc = BeginPaint(hwnd, &ps);
                HDC mem = CreateCompatibleDC(hdc);
                HBITMAP bmp = CreateCompatibleBitmap(hdc, cw, ch);
                HGDIOBJ old_bmp = SelectObject(mem, bmp);
                omni::common::DrawWindowChromeAndTopBar(
                    mem, cw, ch, 0, top_lay, s_palette_, s_theme_pref_,
                    title ? title : "OMNI RD", hovered_btn, s_fonts_.title, s_fonts_.hint, dpi);
                BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
                SelectObject(mem, old_bmp);
                DeleteObject(bmp);
                DeleteDC(mem);
                EndPaint(hwnd, &ps);
                out_res = 0;
                return true;
            }
            case WM_CTLCOLORSTATIC:
            case WM_CTLCOLORBTN:
            case WM_CTLCOLOREDIT:
                if (omni::common::HandleThemedCtlColor(msg, wparam, lparam, s_brushes_, s_palette_, out_res)) {
                    return true;
                }
                break;
        }
        return false;
    }

    struct PasscodeModalState {
        bool accepted = false;
        bool running = true;
        HWND edit_pass = nullptr;
        omni::common::TopBarBtn hovered_top = omni::common::TopBarBtn::None;
        std::string passcode;
    };
    static inline PasscodeModalState* s_pass_modal_ = nullptr;

    static LRESULT CALLBACK PasscodeModalProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        PasscodeModalState* st = s_pass_modal_;
        omni::common::TopBarBtn dummy_hov = omni::common::TopBarBtn::None;
        LRESULT top_res = 0;
        if (HandleModalTopBarMessage(hwnd, msg, wparam, lparam,
                                     "CONNECTION STRING PASSCODE",
                                     st ? st->hovered_top : dummy_hov, top_res)) {
            return top_res;
        }
        switch (msg) {
            case WM_DRAWITEM: {
                const DRAWITEMSTRUCT* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
                int id = static_cast<int>(wparam);
                omni::common::ThemedBtnKind kind = (id == IDOK)
                    ? omni::common::ThemedBtnKind::Primary
                    : omni::common::ThemedBtnKind::Secondary;
                omni::common::DrawOwnerButton(dis, s_palette_, kind, s_fonts_.body, s_dpi_);
                return TRUE;
            }
            case WM_COMMAND: {
                int id = LOWORD(wparam);
                if (id == IDOK && st) {
                    char pbuf[128] = {};
                    GetWindowTextA(st->edit_pass, pbuf, sizeof(pbuf));
                    st->passcode = pbuf;
                    SecureZeroMemory(pbuf, sizeof(pbuf));
                    st->accepted = true;
                    st->running = false;
                    DestroyWindow(hwnd);
                    return 0;
                } else if (id == IDCANCEL && st) {
                    st->accepted = false;
                    st->running = false;
                    DestroyWindow(hwnd);
                    return 0;
                }
                break;
            }
            case WM_CLOSE:
                if (st) {
                    st->accepted = false;
                    st->running = false;
                }
                DestroyWindow(hwnd);
                return 0;
        }
        return DefWindowProcA(hwnd, msg, wparam, lparam);
    }

    static bool PromptConnectionPasscodeModal(HWND parent, std::string& out_passcode) {
        out_passcode.clear();
        PasscodeModalState st;
        s_pass_modal_ = &st;

        WNDCLASSEXA wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = PasscodeModalProc;
        wc.hInstance = GetModuleHandleA(nullptr);
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.lpszClassName = "OmniRDPasscodeModal";
        RegisterClassExA(&wc);

        auto sc = [](int v) { return omni::common::ScaleDpi(v, s_dpi_ > 0 ? s_dpi_ : 96); };
        const DWORD modal_style = WS_POPUP | WS_SYSMENU;
        int w = sc(428);
        int h = sc(168 + kModalTopBarH);
        RECT prc{};
        GetWindowRect(parent, &prc);
        int px = prc.left + ((prc.right - prc.left) - w) / 2;
        int py = prc.top + ((prc.bottom - prc.top) - h) / 2;

        HWND dlg = CreateWindowExA(0, wc.lpszClassName, "Connection String Passcode",
                                   modal_style, px, py, w, h, parent, nullptr, wc.hInstance, nullptr);
        if (!dlg) {
            s_pass_modal_ = nullptr;
            return false;
        }
        omni::common::ApplyModernWindowChrome(dlg, s_palette_, sc(12), true);
        int rr = sc(24);
        SetWindowRgn(dlg, CreateRoundRectRgn(0, 0, w + 1, h + 1, rr, rr), TRUE);

        int y0 = kModalTopBarH;
        HWND lbl = CreateWindowExA(0, "STATIC",
                                 "This Connection String requires a passcode.\r\nEnter the passcode set on the Host:",
                                 WS_CHILD | WS_VISIBLE | SS_NOPREFIX,
                                 sc(18), sc(y0 + 14), sc(392), sc(38), dlg, nullptr, nullptr, nullptr);
        omni::common::SetCtrlFont(lbl, s_fonts_, omni::common::UiFontRole::Body);
        omni::common::TagControlSurface(lbl, 0);

        st.edit_pass = CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", "",
                                       WS_CHILD | WS_VISIBLE | ES_PASSWORD | ES_AUTOHSCROLL | WS_TABSTOP,
                                       sc(18), sc(y0 + 62), sc(392), sc(26), dlg, nullptr, nullptr, nullptr);
        omni::common::SetCtrlFont(st.edit_pass, s_fonts_, omni::common::UiFontRole::Body);

        HWND btn_ok = CreateWindowExA(0, "BUTTON", "Unlock", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP,
                                      sc(190), sc(y0 + 110), sc(110), sc(34), dlg,
                                      reinterpret_cast<HMENU>(IDOK), nullptr, nullptr);
        HWND btn_cancel = CreateWindowExA(0, "BUTTON", "Cancel", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP,
                                          sc(310), sc(y0 + 110), sc(100), sc(34), dlg,
                                          reinterpret_cast<HMENU>(IDCANCEL), nullptr, nullptr);
        omni::common::SetCtrlFont(btn_ok, s_fonts_, omni::common::UiFontRole::Body);
        omni::common::SetCtrlFont(btn_cancel, s_fonts_, omni::common::UiFontRole::Body);
        omni::common::ApplyControlThemeRecursive(dlg, s_palette_.is_dark);

        EnableWindow(parent, FALSE);
        ShowWindow(dlg, SW_SHOW);
        UpdateWindow(dlg);
        SetFocus(st.edit_pass);

        MSG msg;
        while (st.running && GetMessageA(&msg, nullptr, 0, 0) > 0) {
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
                PostMessageA(dlg, WM_CLOSE, 0, 0);
                continue;
            }
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN &&
                (msg.hwnd == st.edit_pass || GetFocus() == st.edit_pass)) {
                PostMessageA(dlg, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), reinterpret_cast<LPARAM>(btn_ok));
                continue;
            }
            if (!IsDialogMessageA(dlg, &msg)) {
                TranslateMessage(&msg);
                DispatchMessageA(&msg);
            }
        }

        EnableWindow(parent, TRUE);
        SetForegroundWindow(parent);
        s_pass_modal_ = nullptr;
        out_passcode = std::move(st.passcode);
        return st.accepted;
    }

    static void UpdateTrustStatusUi() {
        if (!s_lbl_trust_badge_) return;
        const int64_t now_ep = static_cast<int64_t>(std::time(nullptr));
        if (!s_cur_invite_id_.empty() && !s_cur_invite_secret_.empty()) {
            if (s_cur_key_one_time_) {
                SetWindowTextA(s_lbl_trust_badge_, "Ready (One-Time Key)");
            } else if (s_cur_key_expires_epoch_ > 0) {
                std::string lbl = "Ready (Exp " + omni::common::FormatProfileExpiryShort(s_cur_key_expires_epoch_) + ")";
                SetWindowTextA(s_lbl_trust_badge_, lbl.c_str());
            } else {
                SetWindowTextA(s_lbl_trust_badge_, "Ready (Perpetual)");
            }
        } else if (!s_cur_trust_token_.empty()) {
            if (s_cur_key_expires_epoch_ > 0 && now_ep > s_cur_key_expires_epoch_) {
                SetWindowTextA(s_lbl_trust_badge_, "Key Expired");
            } else if (s_cur_key_expires_epoch_ > 0) {
                std::string lbl = "Exp " + omni::common::FormatProfileExpiryShort(s_cur_key_expires_epoch_);
                SetWindowTextA(s_lbl_trust_badge_, lbl.c_str());
            } else {
                SetWindowTextA(s_lbl_trust_badge_, "Paired (Perpetual)");
            }
        } else if (s_cur_key_one_time_) {
            SetWindowTextA(s_lbl_trust_badge_, "One-Time (Re-Pair)");
        } else {
            SetWindowTextA(s_lbl_trust_badge_, "Needs Conn. String");
        }
    }

    static void CommitDecodedConnectionStringAsNewProfile(
        HWND parent,
        const omni::common::DecodedConnectionString& dec,
        const std::string& raw,
        bool was_passcode_unlocked) {
        s_decoded_conn_str_raw_  = raw;
        s_config_.conn_string_input = raw;
        s_cur_invite_id_         = dec.invite_id;
        s_cur_invite_secret_     = dec.invite_secret;
        s_cur_invite_vport_      = dec.video_port;
        s_cur_invite_iport_      = dec.input_port;
        s_cur_key_one_time_      = dec.one_time;
        s_cur_key_expires_epoch_ = dec.expires_epoch;
        s_cur_trust_token_.clear();

        auto new_p = omni::common::MakeDefaultProfileFromSettings(s_store_.app_settings);
        new_p.id.clear(); // Always create a brand-new saved profile entry when processing a key
        new_p.custom_name       = dec.host_name.empty() ? dec.host_ip : dec.host_name;
        new_p.host_ip           = dec.host_ip;
        new_p.video_port        = dec.video_port > 0 ? dec.video_port : DEFAULT_VIDEO_UDP_PORT;
        new_p.input_port        = dec.input_port > 0 ? dec.input_port : DEFAULT_INPUT_UDP_PORT;
        new_p.rdp_user_logon    = true;
        new_p.key_one_time      = dec.one_time;
        new_p.key_expires_epoch = dec.expires_epoch;
        new_p.encrypted_trust_token_hex.clear();

        s_selected_host_id_ = omni::common::UpsertHostProfile(s_store_.hosts, new_p);
        omni::common::SaveClientProfilesToPath(s_store_, s_profiles_path_);
        int saved_idx = omni::common::FindHostIndexById(s_store_.hosts, s_selected_host_id_);
        PopulateSavedHostsList();

        s_creating_new_profile_ = false;
        if (saved_idx >= 0) {
            LoadHostIntoForm(s_store_.hosts[static_cast<size_t>(saved_idx)], true);
        } else {
            SetWindowTextA(s_edit_name_, new_p.custom_name.c_str());
            SetWindowTextA(s_edit_ip_, new_p.host_ip.c_str());
            UpdateTrustStatusUi();
        }
        SyncTargetIdentityVisibility();
        if (parent) {
            RECT rc{};
            GetClientRect(parent, &rc);
            LayoutDialogControls(parent, rc.right, rc.bottom);
            InvalidateRect(parent, nullptr, TRUE);
        }
        if (s_lbl_auth_tip_) {
            std::string msg = (was_passcode_unlocked ? "Unlocked & saved profile '" : "Saved new profile '") +
                              new_p.custom_name + "' (" + new_p.host_ip + ")";
            if (dec.one_time) msg += " [One-Time]";
            if (dec.expires_epoch > 0) msg += " [Exp: " + omni::common::FormatProfileExpiryShort(dec.expires_epoch) + "]";
            else if (!dec.one_time) msg += " [Perpetual]";
            msg += ". Enter Windows/AD credentials & click CONNECT.";
            SetWindowTextA(s_lbl_auth_tip_, msg.c_str());
        }
        OMNI_LOG_ACT("ProcessKeyCreatedProfile: id=%s name=%s ip=%s one_time=%d exp=%lld",
                      s_selected_host_id_.c_str(), new_p.custom_name.c_str(), new_p.host_ip.c_str(),
                      dec.one_time ? 1 : 0, static_cast<long long>(dec.expires_epoch));
        if (s_edit_user_ && IsWindowVisible(s_edit_user_)) {
            SetFocus(s_edit_user_);
        }
    }

    static bool DecodeConnectionStringBox(HWND parent, bool allow_passcode_prompt, bool silent_if_incomplete = false) {
        if (!s_edit_conn_str_) return false;
        char buf[1024] = {};
        GetWindowTextA(s_edit_conn_str_, buf, sizeof(buf));
        std::string raw = omni::common::TrimConnStringToken(buf);
        if (raw.empty()) return false;

        bool req_pass = false;
        std::string err;
        if (!omni::common::InspectConnectionString(raw, req_pass, err)) {
            if (!silent_if_incomplete) {
                MessageBoxA(parent, err.c_str(), "Omni RD - Invalid Connection String", MB_ICONWARNING | MB_OK);
            }
            return false;
        }

        std::string pass;
        if (req_pass) {
            if (!allow_passcode_prompt) {
                if (s_lbl_auth_tip_) {
                    SetWindowTextA(s_lbl_auth_tip_, "Passcode-protected Connection String detected. Click 'Process Key' (or press Enter) to unlock & save profile.");
                }
                return false;
            }
            while (true) {
                if (!PromptConnectionPasscodeModal(parent, pass)) {
                    return false;
                }
                omni::common::DecodedConnectionString dec;
                if (omni::common::DecodeConnectionString(raw, pass, dec, err)) {
                    CommitDecodedConnectionStringAsNewProfile(parent, dec, raw, true);
                    SecureZeroMemory(pass.data(), pass.size());
                    return true;
                }
                SecureZeroMemory(pass.data(), pass.size());
                if (err.find("expired") != std::string::npos) {
                    MessageBoxA(parent, err.c_str(), "Omni RD - Connection String Expired", MB_ICONWARNING | MB_OK);
                    return false;
                }
                int retry = MessageBoxA(parent,
                                        (err + "\n\nWould you like to re-enter the passcode?").c_str(),
                                        "Omni RD - Passcode Incorrect",
                                        MB_RETRYCANCEL | MB_ICONWARNING);
                if (retry != IDRETRY) return false;
            }
        }

        omni::common::DecodedConnectionString dec;
        if (!omni::common::DecodeConnectionString(raw, "", dec, err)) {
            if (!silent_if_incomplete) {
                MessageBoxA(parent, err.c_str(), "Omni RD - Invalid Connection String", MB_ICONWARNING | MB_OK);
            }
            return false;
        }
        CommitDecodedConnectionStringAsNewProfile(parent, dec, raw, false);
        return true;
    }

    static HWND AddLabel(HWND parent, const char* text, int x, int y, int w, int h,
                         int surface_kind = 1,
                         omni::common::UiFontRole role = omni::common::UiFontRole::Body) {
        HWND ctl = CreateWindowExA(0, "STATIC", text, WS_CHILD | WS_VISIBLE | SS_NOPREFIX,
                                   x, y, w, h, parent, nullptr, nullptr, nullptr);
        omni::common::SetCtrlFont(ctl, s_fonts_, role);
        omni::common::TagControlSurface(ctl, surface_kind);
        return ctl;
    }

    static HWND AddOwnerBtn(HWND parent, const char* text, int id, int x, int y, int w, int h,
                            omni::common::UiFontRole role = omni::common::UiFontRole::Body) {
        HWND ctl = CreateWindowExA(0, "BUTTON", text, WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP,
                                   x, y, w, h, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
        omni::common::SetCtrlFont(ctl, s_fonts_, role);
        return ctl;
    }

    static void PopulatePresetCombo(HWND cmb, int sel_idx) {
        SendMessageA(cmb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("Match Host Native (1:1)"));
        SendMessageA(cmb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("Full Screen Borderless"));
        SendMessageA(cmb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("1366 x 768"));
        SendMessageA(cmb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("1280 x 720"));
        SendMessageA(cmb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("1600 x 900"));
        SendMessageA(cmb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("1920 x 1080"));
        SendMessageA(cmb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("2560 x 1440 (QHD)"));
        SendMessageA(cmb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("3840 x 2160 (4K)"));
        SendMessageA(cmb, CB_SETCURSEL, std::clamp(sel_idx, 0, omni::common::kResPresetMax), 0);
    }

    static void PopulateMonitorsCombo(HWND cmb, int count) {
        SendMessageA(cmb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("1 Monitor"));
        SendMessageA(cmb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("2 Monitors"));
        SendMessageA(cmb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("3 Monitors"));
        SendMessageA(cmb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("4 Monitors"));
        SendMessageA(cmb, CB_SETCURSEL, std::clamp(count - 1, 0, 3), 0);
    }

    static void PopulateSavedHostsList() {
        if (!s_list_saved_) return;
        SendMessageA(s_list_saved_, LB_RESETCONTENT, 0, 0);
        int sel_to_apply = -1;
        for (size_t i = 0; i < s_store_.hosts.size(); ++i) {
            const auto& h = s_store_.hosts[i];
            std::string trust_tag = omni::common::FormatSavedHostKeyBadge(h);
            char line[256];
            std::snprintf(line, sizeof(line), "%s%s (%s) | %dM%s",
                          h.is_default ? "* " : "",
                          h.custom_name.c_str(),
                          h.host_ip.c_str(),
                          h.num_monitors,
                          trust_tag.c_str());
            SendMessageA(s_list_saved_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(line));
            if (_stricmp(h.id.c_str(), s_selected_host_id_.c_str()) == 0) {
                sel_to_apply = static_cast<int>(i);
            }
        }
        if (sel_to_apply >= 0) {
            SendMessageA(s_list_saved_, LB_SETCURSEL, sel_to_apply, 0);
        }
    }

    static inline constexpr const char* kSavedPassMask = "__SAVED_PW__";

    static LRESULT CALLBACK PasswordEditSubclassProc(
        HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam, UINT_PTR /*uid*/, DWORD_PTR /*ref*/) {
        switch (msg) {
            case WM_COPY:
            case WM_CUT:
            case WM_CONTEXTMENU:
                return 0; // Block copying, cutting, or context-menu inspection of password text
            case EM_SETPASSWORDCHAR:
                if (wparam == 0) return 0; // Never allow unmasking password characters
                break;
            case WM_KEYDOWN: {
                bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                if (ctrl && (wparam == 'C' || wparam == 'X' || wparam == VK_INSERT)) {
                    return 0;
                }
                if (s_pass_is_saved_mask_ && (wparam == VK_BACK || wparam == VK_DELETE)) {
                    s_pass_is_saved_mask_ = false;
                    s_saved_pass_dpapi_hex_.clear();
                    SetWindowTextA(hwnd, "");
                    return 0;
                }
                break;
            }
            case WM_CHAR: {
                if (wparam == '\r' || wparam == '\n') {
                    return 0;
                }
                if (wparam == '\t' || wparam == 0x1B) {
                    break;
                }
                if (s_pass_is_saved_mask_ && wparam >= 0x20) {
                    s_pass_is_saved_mask_ = false;
                    s_saved_pass_dpapi_hex_.clear();
                    SetWindowTextA(hwnd, "");
                }
                break;
            }
            case WM_NCDESTROY:
                RemoveWindowSubclass(hwnd, PasswordEditSubclassProc, 1);
                break;
        }
        return DefSubclassProc(hwnd, msg, wparam, lparam);
    }

    static std::vector<std::string> EnumerateLocalCameraNames() {
        return s_config_.available_webcams;
    }

    static void UpdateLocalResourcesSummary() {
        if (!s_lbl_host_hint_) return;
        std::string sum = "Active Passthrough: ";
        if (s_cur_enable_host_audio_) sum += "Audio ";
        if (s_cur_enable_mic_)        sum += "Mic ";
        if (s_cur_enable_webcam_)     sum += "Webcam ";
        if (s_cur_enable_gamepad_)    sum += "Gamepad ";
        if (s_cur_enable_clipboard_)  sum += "Clip ";
        if (s_cur_enable_printers_)   sum += "Print ";
        static const char* kWinKeys[] = { "WinKeys:Fullscreen", "WinKeys:Remote", "WinKeys:Local" };
        sum += "| ";
        sum += kWinKeys[std::clamp(s_cur_win_key_mode_, 0, 2)];
        SetWindowTextA(s_lbl_host_hint_, sum.c_str());
    }

    struct LocalResModalState {
        bool accepted = false;
        bool running = true;
        HWND parent = nullptr;
        omni::common::TopBarBtn hovered_top = omni::common::TopBarBtn::None;
        HWND chk_audio = nullptr;
        HWND chk_mic = nullptr;
        HWND cmb_winkeys = nullptr;
        HWND chk_clip = nullptr;
        HWND chk_print = nullptr;
        HWND chk_cam = nullptr;
        HWND cmb_cam = nullptr;
        HWND chk_pad = nullptr;
        std::vector<std::string> cam_names;
    };
    static inline LocalResModalState* s_res_modal_ = nullptr;

    static LRESULT CALLBACK LocalResModalProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        auto* st = s_res_modal_;
        omni::common::TopBarBtn dummy_hov = omni::common::TopBarBtn::None;
        LRESULT top_res = 0;
        if (HandleModalTopBarMessage(hwnd, msg, wparam, lparam,
                                     "PASSTHROUGH SETTINGS",
                                     st ? st->hovered_top : dummy_hov, top_res)) {
            return top_res;
        }
        switch (msg) {
            case WM_DRAWITEM: {
                const DRAWITEMSTRUCT* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
                int id = static_cast<int>(wparam);
                omni::common::ThemedBtnKind kind = (id == IDOK)
                    ? omni::common::ThemedBtnKind::Primary
                    : omni::common::ThemedBtnKind::Secondary;
                omni::common::DrawOwnerButton(dis, s_palette_, kind, s_fonts_.body, s_dpi_);
                return TRUE;
            }
            case WM_COMMAND: {
                int id = LOWORD(wparam);
                if (id == IDOK && st) {
                    s_cur_enable_host_audio_ = (SendMessageA(st->chk_audio, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    s_cur_enable_mic_        = (SendMessageA(st->chk_mic, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    s_cur_win_key_mode_      = std::clamp(static_cast<int>(SendMessageA(st->cmb_winkeys, CB_GETCURSEL, 0, 0)), 0, 2);
                    s_cur_enable_clipboard_  = (SendMessageA(st->chk_clip, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    s_cur_enable_printers_   = (SendMessageA(st->chk_print, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    s_cur_enable_drives_     = false;

                    s_cur_enable_webcam_ = (SendMessageA(st->chk_cam, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    int cam_sel = static_cast<int>(SendMessageA(st->cmb_cam, CB_GETCURSEL, 0, 0));
                    if (cam_sel <= 0 || cam_sel > static_cast<int>(st->cam_names.size())) {
                        s_cur_preferred_webcam_.clear();
                    } else {
                        s_cur_preferred_webcam_ = st->cam_names[static_cast<size_t>(cam_sel - 1)];
                    }

                    s_cur_enable_gamepad_ = (SendMessageA(st->chk_pad, BM_GETCHECK, 0, 0) == BST_CHECKED);

                    st->accepted = true;
                    st->running = false;
                    DestroyWindow(hwnd);
                    return 0;
                } else if (id == IDCANCEL && st) {
                    st->accepted = false;
                    st->running = false;
                    DestroyWindow(hwnd);
                    return 0;
                }
                break;
            }
            case WM_CLOSE:
                if (st) {
                    st->accepted = false;
                    st->running = false;
                }
                DestroyWindow(hwnd);
                return 0;
        }
        return DefWindowProcA(hwnd, msg, wparam, lparam);
    }

    static void ShowLocalResourcesModal(HWND parent) {
        LocalResModalState st;
        st.parent = parent;
        st.cam_names = EnumerateLocalCameraNames();
        s_res_modal_ = &st;

        WNDCLASSEXA wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = LocalResModalProc;
        wc.hInstance = GetModuleHandleA(nullptr);
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.lpszClassName = "OmniRDLocalResourcesModal";
        RegisterClassExA(&wc);

        auto sc = [](int v) { return omni::common::ScaleDpi(v, s_dpi_ > 0 ? s_dpi_ : 96); };
        const DWORD modal_style = WS_POPUP | WS_SYSMENU;
        int w = sc(552);
        int h = sc(336 + kModalTopBarH);
        RECT prc{};
        GetWindowRect(parent, &prc);
        int px = prc.left + ((prc.right - prc.left) - w) / 2;
        int py = prc.top + ((prc.bottom - prc.top) - h) / 2;

        HWND dlg = CreateWindowExA(0, wc.lpszClassName,
                                   "Passthrough Settings",
                                   modal_style,
                                   px, py, w, h, parent, nullptr, wc.hInstance, nullptr);
        if (!dlg) {
            s_res_modal_ = nullptr;
            return;
        }
        omni::common::ApplyModernWindowChrome(dlg, s_palette_, sc(12), true);
        int rr = sc(24);
        SetWindowRgn(dlg, CreateRoundRectRgn(0, 0, w + 1, h + 1, rr, rr), TRUE);

        auto add_lbl = [&](const char* txt, int x, int y, int cw, int ch, omni::common::UiFontRole role = omni::common::UiFontRole::Body) {
            HWND c = CreateWindowExA(0, "STATIC", txt, WS_CHILD | WS_VISIBLE | SS_NOPREFIX,
                                     sc(x), sc(y), sc(cw), sc(ch), dlg, nullptr, nullptr, nullptr);
            omni::common::SetCtrlFont(c, s_fonts_, role);
            omni::common::TagControlSurface(c, 0);
            return c;
        };
        auto add_chk = [&](const char* txt, bool checked, int x, int y, int cw, int ch, int id = 0) {
            HWND c = CreateWindowExA(0, "BUTTON", txt, WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX | WS_TABSTOP,
                                     sc(x), sc(y), sc(cw), sc(ch), dlg,
                                     reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
            omni::common::SetCtrlFont(c, s_fonts_, omni::common::UiFontRole::Body);
            omni::common::TagControlSurface(c, 0);
            SendMessageA(c, BM_SETCHECK, checked ? BST_CHECKED : BST_UNCHECKED, 0);
            return c;
        };

        int y = kModalTopBarH + 14;
        add_lbl("Remote Audio", 18, y, 220, 20, omni::common::UiFontRole::Card);
        y += 24;
        st.chk_audio = add_chk("Play Host computer audio on this computer", s_cur_enable_host_audio_, 28, y, 480, 22);
        y += 26;
        st.chk_mic = add_chk("Record from this computer's microphone (Mic Passthrough)", s_cur_enable_mic_, 28, y, 480, 22);

        y += 32;
        add_lbl("Keyboard - Apply Windows key combinations:", 18, y, 360, 20, omni::common::UiFontRole::Card);
        y += 24;
        st.cmb_winkeys = CreateWindowExA(0, "COMBOBOX", nullptr, WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_TABSTOP,
                                         sc(28), sc(y), sc(480), sc(120), dlg, nullptr, nullptr, nullptr);
        omni::common::SetCtrlFont(st.cmb_winkeys, s_fonts_, omni::common::UiFontRole::Body);
        SendMessageA(st.cmb_winkeys, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("Only when using the full screen"));
        SendMessageA(st.cmb_winkeys, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("On the remote computer"));
        SendMessageA(st.cmb_winkeys, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("On this computer"));
        SendMessageA(st.cmb_winkeys, CB_SETCURSEL, std::clamp(s_cur_win_key_mode_, 0, 2), 0);

        y += 36;
        add_lbl("Local Devices and Resources", 18, y, 320, 20, omni::common::UiFontRole::Card);
        y += 24;
        st.chk_clip = add_chk("Clipboard (Text, Images && Files)", s_cur_enable_clipboard_, 28, y, 250, 22);
        st.chk_print = add_chk("Printers (Silent PDF Redirection)", s_cur_enable_printers_, 290, y, 240, 22);

        y += 28;
        st.chk_cam = add_chk("Webcam:", s_cur_enable_webcam_, 28, y, 100, 22);
        st.cmb_cam = CreateWindowExA(0, "COMBOBOX", nullptr, WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_TABSTOP,
                                     sc(136), sc(y - 1), sc(388), sc(160), dlg, nullptr, nullptr, nullptr);
        omni::common::SetCtrlFont(st.cmb_cam, s_fonts_, omni::common::UiFontRole::Body);
        SendMessageA(st.cmb_cam, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("Auto (First Available Physical Camera)"));
        int cam_sel_idx = 0;
        for (size_t i = 0; i < st.cam_names.size(); ++i) {
            SendMessageA(st.cmb_cam, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(st.cam_names[i].c_str()));
            if (!s_cur_preferred_webcam_.empty() &&
                _stricmp(st.cam_names[i].c_str(), s_cur_preferred_webcam_.c_str()) == 0) {
                cam_sel_idx = static_cast<int>(i + 1);
            }
        }
        SendMessageA(st.cmb_cam, CB_SETCURSEL, cam_sel_idx, 0);

        y += 30;
        st.chk_pad = add_chk("Gamepads && Controllers (ViGEmBus)", s_cur_enable_gamepad_, 28, y, 320, 22);

        HWND btn_ok = CreateWindowExA(0, "BUTTON", "Apply & Save", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP,
                                      sc(306), sc(kModalTopBarH + 284), sc(120), sc(36), dlg,
                                      reinterpret_cast<HMENU>(IDOK), nullptr, nullptr);
        HWND btn_cancel = CreateWindowExA(0, "BUTTON", "Cancel", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP,
                                          sc(436), sc(kModalTopBarH + 284), sc(100), sc(36), dlg,
                                          reinterpret_cast<HMENU>(IDCANCEL), nullptr, nullptr);
        omni::common::SetCtrlFont(btn_ok, s_fonts_, omni::common::UiFontRole::Body);
        omni::common::SetCtrlFont(btn_cancel, s_fonts_, omni::common::UiFontRole::Body);
        omni::common::ApplyControlThemeRecursive(dlg, s_palette_.is_dark);

        EnableWindow(parent, FALSE);
        ShowWindow(dlg, SW_SHOW);
        UpdateWindow(dlg);

        MSG msg;
        while (st.running && GetMessageA(&msg, nullptr, 0, 0) > 0) {
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
                PostMessageA(dlg, WM_CLOSE, 0, 0);
                continue;
            }
            if (!IsDialogMessageA(dlg, &msg)) {
                TranslateMessage(&msg);
                DispatchMessageA(&msg);
            }
        }

        EnableWindow(parent, TRUE);
        SetForegroundWindow(parent);
        s_res_modal_ = nullptr;
        if (st.accepted) {
            UpdateLocalResourcesSummary();
        }
    }

    static void LoadHostIntoForm(const omni::common::SavedHostProfile& p, bool preserve_conn_str = false) {
        if (!preserve_conn_str) {
            if (s_edit_conn_str_) SetWindowTextA(s_edit_conn_str_, "");
            s_decoded_conn_str_raw_.clear();
            s_cur_invite_id_.clear();
            s_cur_invite_secret_.clear();
        }
        s_cur_invite_vport_ = p.video_port > 0 ? p.video_port : DEFAULT_VIDEO_UDP_PORT;
        s_cur_invite_iport_ = p.input_port > 0 ? p.input_port : DEFAULT_INPUT_UDP_PORT;
        if (!preserve_conn_str) {
            s_cur_key_one_time_ = p.key_one_time;
            s_cur_key_expires_epoch_ = p.key_expires_epoch;
        }
        s_cur_trust_token_.clear();
        if (!p.encrypted_trust_token_hex.empty()) {
            omni::common::DpapiDecryptSecretFromHex(p.encrypted_trust_token_hex, s_cur_trust_token_);
        }
        SetWindowTextA(s_edit_name_, p.custom_name.c_str());
        SetWindowTextA(s_edit_ip_, p.host_ip.c_str());
        UpdateTrustStatusUi();
        if (s_lbl_auth_tip_) {
            if (!s_cur_trust_token_.empty()) {
                SetWindowTextA(s_lbl_auth_tip_, "Paired host trust key loaded. Click 'CONNECT TO HOST' to reconnect (AD passwords DPAPI-encrypted).");
            } else if (!s_cur_invite_id_.empty() && !s_cur_invite_secret_.empty()) {
                SetWindowTextA(s_lbl_auth_tip_, "Connection key ready. Enter Windows/AD credentials and click 'CONNECT TO HOST'.");
            } else if (s_creating_new_profile_) {
                SetWindowTextA(s_lbl_auth_tip_, "Paste a Connection String from the Host above and click 'Process Key' to create a new profile.");
            } else {
                SetWindowTextA(s_lbl_auth_tip_, "This profile needs a new Connection String. Click '+ New' above and process a fresh key from the Host.");
            }
        }
        const bool effective_rdp = s_config_.allow_mirror_mode ? p.rdp_user_logon : true;
        SendMessageA(s_rad_mirror_, BM_SETCHECK, effective_rdp ? BST_UNCHECKED : BST_CHECKED, 0);
        SendMessageA(s_rad_rdp_, BM_SETCHECK, effective_rdp ? BST_CHECKED : BST_UNCHECKED, 0);
        SetWindowTextA(s_edit_user_, p.win_username.c_str());
        s_saved_pass_dpapi_hex_ = p.encrypted_password_hex;
        if (!s_saved_pass_dpapi_hex_.empty()) {
            s_pass_is_saved_mask_ = true;
            SetWindowTextA(s_edit_pass_, kSavedPassMask);
        } else {
            s_pass_is_saved_mask_ = false;
            SetWindowTextA(s_edit_pass_, "");
        }
        EnableWindow(s_edit_user_, effective_rdp ? TRUE : FALSE);
        EnableWindow(s_edit_pass_, effective_rdp ? TRUE : FALSE);
        SendMessageA(s_cmb_mons_, CB_SETCURSEL, std::clamp(p.num_monitors - 1, 0, 3), 0);
        SendMessageA(s_cmb_res_, CB_SETCURSEL, std::clamp(p.res_preset, 0, omni::common::kResPresetMax), 0);
        SendMessageA(s_chk_border_, BM_SETCHECK, p.borderless ? BST_CHECKED : BST_UNCHECKED, 0);
        s_cur_enable_mic_         = p.enable_mic;
        s_cur_enable_webcam_      = p.enable_webcam;
        s_cur_enable_host_audio_  = p.enable_host_audio;
        s_cur_win_key_mode_       = std::clamp(p.win_key_mode, 0, 2);
        s_cur_enable_clipboard_   = p.enable_clipboard;
        s_cur_enable_printers_    = p.enable_printers;
        s_cur_enable_drives_      = p.enable_drives;
        s_cur_shared_drives_      = p.shared_drives.empty() ? "*" : p.shared_drives;
        s_cur_preferred_webcam_   = p.preferred_webcam;
        s_cur_enable_gamepad_     = p.enable_gamepad;
        UpdateLocalResourcesSummary();
    }

    static omni::common::SavedHostProfile ReadHostFromForm() {
        char name_buf[128] = {};
        char ip_buf[128] = "127.0.0.1";
        char user_buf[128] = {};
        GetWindowTextA(s_edit_name_, name_buf, sizeof(name_buf));
        GetWindowTextA(s_edit_ip_, ip_buf, sizeof(ip_buf));
        GetWindowTextA(s_edit_user_, user_buf, sizeof(user_buf));

        omni::common::SavedHostProfile p;
        p.id = s_selected_host_id_;
        int existing = omni::common::FindHostIndexById(s_store_.hosts, p.id);
        if (existing >= 0) {
            p.is_default = s_store_.hosts[static_cast<size_t>(existing)].is_default;
            p.encrypted_trust_token_hex = s_store_.hosts[static_cast<size_t>(existing)].encrypted_trust_token_hex;
            p.video_port = s_store_.hosts[static_cast<size_t>(existing)].video_port;
            p.input_port = s_store_.hosts[static_cast<size_t>(existing)].input_port;
        }
        if (s_cur_invite_vport_ > 0) p.video_port = s_cur_invite_vport_;
        if (s_cur_invite_iport_ > 0) p.input_port = s_cur_invite_iport_;
        if (!s_cur_trust_token_.empty()) {
            p.encrypted_trust_token_hex = omni::common::DpapiEncryptSecretToHex(s_cur_trust_token_);
        } else if (!s_cur_invite_id_.empty()) {
            p.encrypted_trust_token_hex.clear();
        }
        p.key_one_time = s_cur_key_one_time_;
        p.key_expires_epoch = s_cur_key_expires_epoch_;
        p.custom_name = name_buf;
        p.host_ip     = ip_buf;
        p.rdp_user_logon = s_config_.allow_mirror_mode
            ? (SendMessageA(s_rad_rdp_, BM_GETCHECK, 0, 0) == BST_CHECKED)
            : true;
        p.win_username = user_buf;

        if (s_pass_is_saved_mask_ && !s_saved_pass_dpapi_hex_.empty()) {
            p.encrypted_password_hex = s_saved_pass_dpapi_hex_;
        } else {
            char pass_buf[256] = {};
            GetWindowTextA(s_edit_pass_, pass_buf, sizeof(pass_buf));
            if (pass_buf[0] != '\0' && std::strcmp(pass_buf, kSavedPassMask) != 0) {
                p.encrypted_password_hex = omni::common::DpapiEncryptSecretToHex(pass_buf);
            }
            SecureZeroMemory(pass_buf, sizeof(pass_buf));
        }

        int mon_sel = static_cast<int>(SendMessageA(s_cmb_mons_, CB_GETCURSEL, 0, 0));
        p.num_monitors = std::clamp(mon_sel + 1, 1, 4);

        int res_sel = static_cast<int>(SendMessageA(s_cmb_res_, CB_GETCURSEL, 0, 0));
        omni::common::ApplyResPresetToProfile(p, res_sel);
        if (!p.start_fullscreen) {
            p.borderless = (SendMessageA(s_chk_border_, BM_GETCHECK, 0, 0) == BST_CHECKED);
        }
        p.enable_mic                = s_cur_enable_mic_;
        p.enable_webcam             = s_cur_enable_webcam_;
        p.enable_host_audio         = s_cur_enable_host_audio_;
        p.win_key_mode              = std::clamp(s_cur_win_key_mode_, 0, 2);
        p.enable_clipboard          = s_cur_enable_clipboard_;
        p.enable_printers           = s_cur_enable_printers_;
        p.enable_drives             = s_cur_enable_drives_;
        p.shared_drives             = s_cur_shared_drives_.empty() ? "*" : s_cur_shared_drives_;
        p.preferred_webcam          = s_cur_preferred_webcam_;
        p.enable_gamepad            = s_cur_enable_gamepad_;
        p.enable_ports              = false;
        p.enable_smart_card_webauthn = false;
        p.usbip_bus_ids.clear();
        p.enable_location           = false;
        return p;
    }

    static LRESULT CALLBACK ThemedListViewSubclassProc(
        HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam,
        UINT_PTR /*uIdSubclass*/, DWORD_PTR /*dwRefData*/) {
        if (msg == WM_NOTIFY) {
            const NMHDR* nm = reinterpret_cast<const NMHDR*>(lparam);
            if (nm && nm->code == NM_CUSTOMDRAW && nm->hwndFrom == ListView_GetHeader(hwnd)) {
                auto* cd = reinterpret_cast<NMCUSTOMDRAW*>(lparam);
                if (cd->dwDrawStage == CDDS_PREPAINT) {
                    RECT hdr_rc{};
                    GetClientRect(nm->hwndFrom, &hdr_rc);
                    omni::common::FillSolidRectColor(cd->hdc, hdr_rc, s_palette_.bg_card);
                    return CDRF_NOTIFYITEMDRAW;
                }
                if (cd->dwDrawStage == CDDS_ITEMPREPAINT) {
                    omni::common::FillSolidRectColor(cd->hdc, cd->rc, s_palette_.bg_card);
                    HPEN sep_pen = CreatePen(PS_SOLID, 1, s_palette_.border);
                    HGDIOBJ old_pen = SelectObject(cd->hdc, sep_pen);
                    MoveToEx(cd->hdc, cd->rc.right - 1, cd->rc.top + 3, nullptr);
                    LineTo(cd->hdc, cd->rc.right - 1, cd->rc.bottom - 3);
                    MoveToEx(cd->hdc, cd->rc.left, cd->rc.bottom - 1, nullptr);
                    LineTo(cd->hdc, cd->rc.right, cd->rc.bottom - 1);
                    SelectObject(cd->hdc, old_pen);
                    DeleteObject(sep_pen);

                    char text_buf[128] = {};
                    HDITEMA hdi = {};
                    hdi.mask = HDI_TEXT;
                    hdi.pszText = text_buf;
                    hdi.cchTextMax = sizeof(text_buf);
                    Header_GetItem(nm->hwndFrom, static_cast<int>(cd->dwItemSpec), &hdi);

                    RECT txt_rc = cd->rc;
                    txt_rc.left += 6;
                    txt_rc.right -= 4;
                    SetBkMode(cd->hdc, TRANSPARENT);
                    SetTextColor(cd->hdc, s_palette_.text_secondary);
                    HGDIOBJ old_f = SelectObject(cd->hdc, s_fonts_.hint ? s_fonts_.hint : s_fonts_.body);
                    DrawTextA(cd->hdc, text_buf, -1, &txt_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                    SelectObject(cd->hdc, old_f);
                    return CDRF_SKIPDEFAULT;
                }
            }
        }
        return DefSubclassProc(hwnd, msg, wparam, lparam);
    }

    static void RefreshConnectionLogView(bool force = false) {
        if (!s_lv_conn_log_) return;
        auto entries = omni::common::LoadHostClientHistory();
        std::string sig;
        sig.reserve(entries.size() * 64);
        for (const auto& e : entries) {
            sig += e.client_key + "|" + e.client_name + "|" + e.client_ip + "|" +
                   e.connection_type + "|" + e.last_connected_str + "|" +
                   std::to_string(e.session_count) + "\n";
        }
        if (!force && sig == s_last_conn_log_sig_) return;
        s_last_conn_log_sig_ = std::move(sig);

        SendMessageA(s_lv_conn_log_, WM_SETREDRAW, FALSE, 0);
        ListView_DeleteAllItems(s_lv_conn_log_);
        for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
            const auto& e = entries[static_cast<size_t>(i)];
            LVITEMA item = {};
            item.mask = LVIF_TEXT;
            item.iItem = i;
            std::string cname = e.client_name.empty() ? e.client_ip : e.client_name;
            item.pszText = const_cast<char*>(cname.c_str());
            ListView_InsertItem(s_lv_conn_log_, &item);
            std::string ip_s = e.client_ip.empty() ? "--" : e.client_ip;
            std::string info = e.client_info.empty() ? ip_s : e.client_info;
            std::string ctype = e.connection_type.empty() ? "Windows/AD Logon" : e.connection_type;
            std::string ts = e.last_connected_str.empty() ? "Unknown" : e.last_connected_str;
            if (e.session_count > 1) {
                ts += " (" + std::to_string(e.session_count) + "x)";
            }
            ListView_SetItemText(s_lv_conn_log_, i, 1, const_cast<char*>(ip_s.c_str()));
            ListView_SetItemText(s_lv_conn_log_, i, 2, const_cast<char*>(info.c_str()));
            ListView_SetItemText(s_lv_conn_log_, i, 3, const_cast<char*>(ctype.c_str()));
            ListView_SetItemText(s_lv_conn_log_, i, 4, const_cast<char*>(ts.c_str()));
        }
        SendMessageA(s_lv_conn_log_, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(s_lv_conn_log_, nullptr, TRUE);

        if (s_lbl_conn_log_summary_) {
            char buf[96] = {};
            if (entries.empty()) {
                std::snprintf(buf, sizeof(buf), "No incoming Host connections recorded yet.");
            } else {
                std::snprintf(buf, sizeof(buf), "%zu unique client(s) in Host connection history.", entries.size());
            }
            SetWindowTextA(s_lbl_conn_log_summary_, buf);
        }
    }

    static void RefreshLogViewer() {
        RefreshConnectionLogView(true);
        if (!s_edit_log_view_ || !s_lbl_log_path_) return;
        std::string path = omni::common::Logger::Instance().GetCurrentLogPath();
        std::string hdr = path.empty() ? "Active Log: (not initialized)" : ("Active Log: " + path);
        SetWindowTextA(s_lbl_log_path_, hdr.c_str());
        std::string tail = omni::common::Logger::Instance().ReadRecentLogTail(24576);
        SetWindowTextA(s_edit_log_view_, tail.c_str());
        int len = GetWindowTextLengthA(s_edit_log_view_);
        SendMessageA(s_edit_log_view_, EM_SETSEL, len, len);
        SendMessageA(s_edit_log_view_, EM_SCROLLCARET, 0, 0);
    }

    static void SyncTargetIdentityVisibility() {
        if (s_active_tab_ != Tab::Hosts) return;
        const bool show_conn_str = s_creating_new_profile_;
        const int sw_conn = show_conn_str ? SW_SHOW : SW_HIDE;
        const int sw_host = show_conn_str ? SW_HIDE : SW_SHOW;

        if (s_lbl_conn_str_)   ShowWindow(s_lbl_conn_str_,   sw_conn);
        if (s_edit_conn_str_)  ShowWindow(s_edit_conn_str_,  sw_conn);
        if (s_btn_decode_str_) ShowWindow(s_btn_decode_str_, sw_conn);

        if (s_lbl_name_)        ShowWindow(s_lbl_name_,        sw_host);
        if (s_edit_name_)       ShowWindow(s_edit_name_,       sw_host);
        if (s_lbl_ip_)          ShowWindow(s_lbl_ip_,          sw_host);
        if (s_edit_ip_)         ShowWindow(s_edit_ip_,         sw_host);
        if (s_lbl_trust_badge_) ShowWindow(s_lbl_trust_badge_, sw_host);
        if (s_rad_rdp_)         ShowWindow(s_rad_rdp_,         sw_host);
        if (s_rad_mirror_)      ShowWindow(s_rad_mirror_,      (!show_conn_str && s_config_.allow_mirror_mode) ? SW_SHOW : SW_HIDE);
        if (s_lbl_user_)        ShowWindow(s_lbl_user_,        sw_host);
        if (s_edit_user_)       ShowWindow(s_edit_user_,       sw_host);
        if (s_lbl_pass_)        ShowWindow(s_lbl_pass_,        sw_host);
        if (s_edit_pass_)       ShowWindow(s_edit_pass_,       sw_host);
        if (s_btn_save_host_)   ShowWindow(s_btn_save_host_,   sw_host);
        if (s_lbl_auth_tip_)    ShowWindow(s_lbl_auth_tip_,    SW_SHOW);
    }

    static void SwitchTab(Tab new_tab) {
        s_active_tab_ = new_tab;
        int sw_hosts    = (new_tab == Tab::Hosts)      ? SW_SHOW : SW_HIDE;
        int sw_host_srv = (new_tab == Tab::HostServer) ? SW_SHOW : SW_HIDE;
        int sw_set      = (new_tab == Tab::Settings)   ? SW_SHOW : SW_HIDE;
        int sw_logs     = (new_tab == Tab::Logs)       ? SW_SHOW : SW_HIDE;

        for (HWND h : s_tab_hosts_ctrls_)    ShowWindow(h, sw_hosts);
        if (new_tab == Tab::Hosts) {
            SyncTargetIdentityVisibility();
        }
        for (HWND h : s_tab_host_srv_ctrls_) ShowWindow(h, sw_host_srv);
        for (HWND h : s_tab_settings_ctrls_) ShowWindow(h, sw_set);
        for (HWND h : s_tab_logs_ctrls_)     ShowWindow(h, sw_logs);

        if (new_tab == Tab::HostServer) {
            s_last_hist_sig_.clear();
            RefreshHostTab(true);
        }
        if (new_tab == Tab::Logs) RefreshLogViewer();
        InvalidateRect(s_btn_nav_hosts_, nullptr, TRUE);
        InvalidateRect(s_btn_nav_host_srv_, nullptr, TRUE);
        InvalidateRect(s_btn_nav_settings_, nullptr, TRUE);
        InvalidateRect(s_btn_nav_logs_, nullptr, TRUE);
        InvalidateRect(s_hwnd_, nullptr, TRUE);
    }

    static void ApplyThemedListView(HWND lv) {
        if (!lv) return;
        ListView_SetBkColor(lv, s_palette_.bg_input);
        ListView_SetTextBkColor(lv, s_palette_.bg_input);
        ListView_SetTextColor(lv, s_palette_.text_primary);
        if (HWND hdr = ListView_GetHeader(lv)) {
            SetWindowTheme(hdr, s_palette_.is_dark ? L"DarkMode_ItemsView" : L"Explorer", nullptr);
            InvalidateRect(hdr, nullptr, TRUE);
        }
        InvalidateRect(lv, nullptr, TRUE);
    }

    static void ApplyHostListViewTheme() {
        ApplyThemedListView(s_lv_host_history_);
        ApplyThemedListView(s_lv_conn_log_);
    }

    static void ApplyThemeAndRedraw(HWND hwnd, omni::common::ThemePreference pref) {
        s_theme_pref_ = pref;
        s_store_.app_settings.theme = pref;
        omni::common::SaveThemePreference(pref);
        omni::common::SaveClientProfilesToPath(s_store_, s_profiles_path_);

        s_palette_ = omni::common::ResolveThemePalette(pref, omni::common::DetectOsLightTheme());
        s_brushes_.Rebuild(s_palette_);
        s_fonts_.Rebuild(s_palette_.is_dark, s_dpi_);
        omni::common::ApplyModernWindowChrome(hwnd, s_palette_, omni::common::ScaleDpi(14, s_dpi_), !IsZoomed(hwnd));
        omni::common::ApplyFontsRecursive(hwnd, s_fonts_);
        omni::common::ApplyControlThemeRecursive(hwnd, s_palette_.is_dark);
        ApplyHostListViewTheme();

        if (s_rad_theme_sys_) {
            SendMessageA(s_rad_theme_sys_, BM_SETCHECK, pref == omni::common::ThemePreference::System ? BST_CHECKED : BST_UNCHECKED, 0);
            SendMessageA(s_rad_theme_dark_, BM_SETCHECK, pref == omni::common::ThemePreference::Dark ? BST_CHECKED : BST_UNCHECKED, 0);
            SendMessageA(s_rad_theme_light_, BM_SETCHECK, pref == omni::common::ThemePreference::Light ? BST_CHECKED : BST_UNCHECKED, 0);
        }
        InvalidateRect(hwnd, nullptr, TRUE);
        UpdateWindow(hwnd);
    }

    static std::vector<std::string> QueryLocalIpv4Addresses() {
        std::vector<std::string> ips;
        char hostbuf[256] = {};
        if (gethostname(hostbuf, sizeof(hostbuf)) == 0) {
            addrinfo hints = {};
            hints.ai_family = AF_INET;
            addrinfo* res = nullptr;
            if (getaddrinfo(hostbuf, nullptr, &hints, &res) == 0 && res) {
                for (addrinfo* p = res; p != nullptr; p = p->ai_next) {
                    auto* sa = reinterpret_cast<sockaddr_in*>(p->ai_addr);
                    char str[INET_ADDRSTRLEN] = {};
                    if (inet_ntop(AF_INET, &sa->sin_addr, str, sizeof(str))) {
                        ips.emplace_back(str);
                    }
                }
                freeaddrinfo(res);
            }
        }
        return ips;
    }

    static std::string GetLocalMachineDisplayIp() {
        if (!s_host_snap_.lan_ip.empty() && s_host_snap_.lan_ip != "127.0.0.1" && s_host_snap_.lan_ip != "0.0.0.0") {
            return s_host_snap_.lan_ip;
        }
        for (const auto& ip : s_local_ips_cache_) {
            if (!ip.empty() && ip != "127.0.0.1" && ip != "0.0.0.0") {
                return ip;
            }
        }
        return "127.0.0.1";
    }

    static bool SaveCurrentHostProfileFromForm(bool quiet) {
        auto p = ReadHostFromForm();
        if (p.host_ip.empty()) {
            if (!quiet && s_lbl_host_hint_) {
                SetWindowTextA(s_lbl_host_hint_, "Enter a valid Host IP before saving.");
            }
            return false;
        }
        s_selected_host_id_ = omni::common::UpsertHostProfile(s_store_.hosts, p);
        omni::common::SaveClientProfilesToPath(s_store_, s_profiles_path_);
        PopulateSavedHostsList();
        if (s_lbl_host_hint_) {
            SetWindowTextA(s_lbl_host_hint_, ("Saved host profile & defaults for '" + p.custom_name + "'.").c_str());
        }
        OMNI_LOG_ACT("SavedHostProfile: id=%s name=%s ip=%s mons=%d mic=%d webcam=%d",
                      s_selected_host_id_.c_str(), p.custom_name.c_str(), p.host_ip.c_str(),
                      p.num_monitors, p.enable_mic ? 1 : 0, p.enable_webcam ? 1 : 0);
        return true;
    }

    static void HideLauncherToTray(HWND hwnd) {
        ShowWindow(hwnd, SW_HIDE);
        if (s_tray_coord_) s_tray_coord_->SetHiddenIdleLauncher(true);
        if (s_tray_ && (!s_tray_coord_ || s_tray_coord_->OwnsTray())) {
            s_tray_->EnsureCreated(false, "Omni Remote Desktop (Click to Open)");
        }
    }

    static void HandleLauncherCloseOrCancel(HWND hwnd) {
        if (s_tray_coord_ && s_tray_coord_->OwnsTray()) {
            HideLauncherToTray(hwnd);
        } else {
            if (s_tray_coord_) s_tray_coord_->SetHiddenIdleLauncher(false);
            s_config_.accepted = false;
            DestroyWindow(hwnd);
        }
    }

    static void CreateHostsControls(HWND hwnd) {
        auto reg = [](HWND h) { s_tab_hosts_ctrls_.push_back(h); return h; };

        // Card 1: Saved Host Profiles (Full Width)
        s_list_saved_ = reg(CreateWindowExA(WS_EX_CLIENTEDGE, "LISTBOX", nullptr,
                                            WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                                            206, 86, 624, 72, hwnd, reinterpret_cast<HMENU>(IDC_SAVED_LIST), nullptr, nullptr));
        omni::common::SetCtrlFont(s_list_saved_, s_fonts_, omni::common::UiFontRole::Small);

        s_btn_new_host_   = reg(AddOwnerBtn(hwnd, "+ New",       IDC_BTN_NEW_HOST,   206, 165, 196, 28, omni::common::UiFontRole::Small));
        s_btn_def_host_   = reg(AddOwnerBtn(hwnd, "Set Default", IDC_BTN_DEF_HOST,   410, 165, 224, 28, omni::common::UiFontRole::Small));
        s_btn_del_host_   = reg(AddOwnerBtn(hwnd, "Delete",      IDC_BTN_DEL_HOST,   642, 165, 188, 28, omni::common::UiFontRole::Small));

        // Card 2: Target Connection & Connection String Authentication
        s_lbl_conn_str_ = reg(AddLabel(hwnd, "Conn. String:", 206, 242, 96, 20));
        s_edit_conn_str_ = reg(CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", "",
                                               WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
                                               304, 240, 396, 24, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_CONN_STR), nullptr, nullptr));
        s_btn_decode_str_ = reg(AddOwnerBtn(hwnd, "Process Key", IDC_BTN_DECODE_STR, 708, 240, 140, 24, omni::common::UiFontRole::Small));
        omni::common::SetCtrlFont(s_edit_conn_str_, s_fonts_, omni::common::UiFontRole::Body);

        s_lbl_name_ = reg(AddLabel(hwnd, "Custom Name:", 206, 276, 96, 20));
        s_edit_name_ = reg(CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", s_config_.host_custom_name.c_str(),
                                           WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
                                           304, 274, 170, 24, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_NAME), nullptr, nullptr));
        s_lbl_ip_ = reg(AddLabel(hwnd, "Host IP:", 484, 276, 56, 20));
        s_edit_ip_ = reg(CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", s_config_.host_ip.c_str(),
                                         WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
                                         542, 274, 148, 24, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_IP), nullptr, nullptr));
        s_lbl_trust_badge_ = reg(AddEllipsisLabel(hwnd, "Needs Conn. String", 698, 276, 150, 20, omni::common::UiFontRole::Small));
        omni::common::SetCtrlFont(s_edit_name_, s_fonts_, omni::common::UiFontRole::Body);
        omni::common::SetCtrlFont(s_edit_ip_,   s_fonts_, omni::common::UiFontRole::Body);

        s_rad_rdp_ = reg(CreateWindowExA(0, "BUTTON", "Windows / AD User Logon (Virtual Displays && Lock)",
                                         WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON | WS_GROUP,
                                         206, 308, 384, 22, hwnd, reinterpret_cast<HMENU>(IDC_RAD_RDP), nullptr, nullptr));
        s_rad_mirror_ = reg(CreateWindowExA(0, "BUTTON", "Mirror Active Console Session",
                                            WS_CHILD | (s_config_.allow_mirror_mode ? WS_VISIBLE : 0) | BS_AUTORADIOBUTTON,
                                            598, 308, 236, 22, hwnd, reinterpret_cast<HMENU>(IDC_RAD_MIRROR), nullptr, nullptr));
        omni::common::SetCtrlFont(s_rad_rdp_,    s_fonts_, omni::common::UiFontRole::Body);
        omni::common::SetCtrlFont(s_rad_mirror_, s_fonts_, omni::common::UiFontRole::Body);
        omni::common::TagControlSurface(s_rad_rdp_, 1);
        omni::common::TagControlSurface(s_rad_mirror_, 1);

        s_lbl_user_ = reg(AddLabel(hwnd, "User / Domain:", 206, 342, 100, 20));
        s_edit_user_ = reg(CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", s_config_.win_username.c_str(),
                                           WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
                                           308, 340, 201, 24, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_USER), nullptr, nullptr));
        s_lbl_pass_ = reg(AddLabel(hwnd, "Password:", 522, 342, 68, 20));
        s_edit_pass_ = reg(CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", "",
                                           WS_CHILD | WS_VISIBLE | ES_PASSWORD | ES_AUTOHSCROLL | WS_TABSTOP,
                                           592, 340, 236, 24, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_PASS), nullptr, nullptr));
        SetWindowSubclass(s_edit_pass_, PasswordEditSubclassProc, 1, 0);
        omni::common::SetCtrlFont(s_edit_user_, s_fonts_, omni::common::UiFontRole::Body);
        omni::common::SetCtrlFont(s_edit_pass_, s_fonts_, omni::common::UiFontRole::Body);

        s_lbl_auth_tip_ = reg(AddLabel(hwnd, "Paste a Connection String from the Host to pair, or select an already-paired Saved Host above.",
                                       206, 374, 494, 32, 1, omni::common::UiFontRole::Small));
        s_btn_save_host_ = reg(AddOwnerBtn(hwnd, "Save Host", IDC_BTN_SAVE_HOST, 708, 373, 140, 28, omni::common::UiFontRole::Small));

        // Card 3: Per-Host Display & Peripheral Defaults
        s_lbl_mons_ = reg(AddLabel(hwnd, "Monitors to Open:", 206, 434, 122, 20));
        s_cmb_mons_ = reg(CreateWindowExA(0, "COMBOBOX", nullptr, WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST,
                                          332, 430, 128, 120, hwnd, reinterpret_cast<HMENU>(IDC_CMB_MONS), nullptr, nullptr));
        omni::common::SetCtrlFont(s_cmb_mons_, s_fonts_, omni::common::UiFontRole::Body);
        PopulateMonitorsCombo(s_cmb_mons_, s_config_.num_monitors);

        s_lbl_res_ = reg(AddLabel(hwnd, "Display Mode:", 480, 434, 96, 20));
        s_cmb_res_ = reg(CreateWindowExA(0, "COMBOBOX", nullptr, WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST,
                                         580, 430, 248, 160, hwnd, reinterpret_cast<HMENU>(IDC_CMB_RES), nullptr, nullptr));
        omni::common::SetCtrlFont(s_cmb_res_, s_fonts_, omni::common::UiFontRole::Body);
        PopulatePresetCombo(s_cmb_res_, 0);

        s_chk_border_ = reg(CreateWindowExA(0, "BUTTON", "Borderless Windows",
                                            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                            206, 470, 190, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_BORDER), nullptr, nullptr));
        s_btn_local_res_ = reg(AddOwnerBtn(hwnd, "Passthrough Settings...", IDC_BTN_LOCAL_RES, 412, 466, 250, 28, omni::common::UiFontRole::Small));
        omni::common::SetCtrlFont(s_chk_border_, s_fonts_, omni::common::UiFontRole::Body);
        omni::common::TagControlSurface(s_chk_border_, 1);

        s_lbl_host_hint_ = reg(AddLabel(hwnd, "Tip: Click 'Save Host' to store these display & passthrough options for this host.",
                                        206, 512, 494, 36, 1, omni::common::UiFontRole::Small));
        s_btn_save_display_host_ = reg(AddOwnerBtn(hwnd, "Save Host", IDC_BTN_SAVE_DISPLAY_HOST, 708, 512, 140, 28, omni::common::UiFontRole::Small));

        // Footer
        s_btn_connect_ = reg(AddOwnerBtn(hwnd, "CONNECT TO HOST", IDC_BTN_CONNECT, 566, 606, 170, 40, omni::common::UiFontRole::Title));
        s_btn_cancel_  = reg(AddOwnerBtn(hwnd, "Cancel",          IDC_BTN_CANCEL,  746, 606, 98,  40, omni::common::UiFontRole::Body));

        // Populate initial form values from default/first profile
        int def_idx = omni::common::FindHostIndexById(s_store_.hosts, s_selected_host_id_);
        if (def_idx >= 0) {
            LoadHostIntoForm(s_store_.hosts[static_cast<size_t>(def_idx)]);
        } else {
            auto temp = omni::common::MakeDefaultProfileFromSettings(s_store_.app_settings);
            temp.host_ip = s_config_.host_ip;
            LoadHostIntoForm(temp);
        }
        if (!s_config_.conn_string_input.empty() && s_edit_conn_str_) {
            SetWindowTextA(s_edit_conn_str_, s_config_.conn_string_input.c_str());
            DecodeConnectionStringBox(hwnd, false, true);
        }
        PopulateSavedHostsList();
    }

    static void CreateSettingsControls(HWND hwnd) {
        auto reg = [](HWND h) { s_tab_settings_ctrls_.push_back(h); return h; };
        auto reg_fixed = [&](HWND h, int x, int y, int w, int ht) {
            reg(h);
            s_fixed_dip_ctrls_.push_back({ h, x, y, w, ht });
            return h;
        };

        // Card 1: Theme Engine
        s_rad_theme_sys_ = reg_fixed(CreateWindowExA(0, "BUTTON", "Match Windows OS Theme (Default)",
                                               WS_CHILD | BS_AUTORADIOBUTTON | WS_GROUP,
                                               208, 92, 340, 24, hwnd, reinterpret_cast<HMENU>(IDC_RAD_THEME_SYS), nullptr, nullptr),
                                     208, 92, 340, 24);
        s_rad_theme_dark_ = reg_fixed(CreateWindowExA(0, "BUTTON", "Dark Theme (Obsidian & Neon Green)",
                                                WS_CHILD | BS_AUTORADIOBUTTON,
                                                208, 122, 340, 24, hwnd, reinterpret_cast<HMENU>(IDC_RAD_THEME_DARK), nullptr, nullptr),
                                      208, 122, 340, 24);
        s_rad_theme_light_ = reg_fixed(CreateWindowExA(0, "BUTTON", "Light Theme (Crisp Mint & Emerald)",
                                                 WS_CHILD | BS_AUTORADIOBUTTON,
                                                 208, 152, 340, 24, hwnd, reinterpret_cast<HMENU>(IDC_RAD_THEME_LIGHT), nullptr, nullptr),
                                       208, 152, 340, 24);
        omni::common::SetCtrlFont(s_rad_theme_sys_,   s_fonts_, omni::common::UiFontRole::Body);
        omni::common::SetCtrlFont(s_rad_theme_dark_,  s_fonts_, omni::common::UiFontRole::Body);
        omni::common::SetCtrlFont(s_rad_theme_light_, s_fonts_, omni::common::UiFontRole::Body);
        omni::common::TagControlSurface(s_rad_theme_sys_, 1);
        omni::common::TagControlSurface(s_rad_theme_dark_, 1);
        omni::common::TagControlSurface(s_rad_theme_light_, 1);

        SendMessageA(s_rad_theme_sys_,   BM_SETCHECK, s_theme_pref_ == omni::common::ThemePreference::System ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageA(s_rad_theme_dark_,  BM_SETCHECK, s_theme_pref_ == omni::common::ThemePreference::Dark ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageA(s_rad_theme_light_, BM_SETCHECK, s_theme_pref_ == omni::common::ThemePreference::Light ? BST_CHECKED : BST_UNCHECKED, 0);

        s_lbl_theme_hint_ = reg(AddLabel(hwnd, "Applies rounded theme styling across Client, Host Dashboard, Installer, and stream HUD.",
                                         208, 186, 615, 20, 1, omni::common::UiFontRole::Small));

        // Card 2: Defaults for Newly Added Hosts
        reg_fixed(AddLabel(hwnd, "Default Monitors:", 208, 282, 118, 20), 208, 282, 118, 20);
        s_cmb_def_mons_ = reg_fixed(CreateWindowExA(0, "COMBOBOX", nullptr, WS_CHILD | CBS_DROPDOWNLIST,
                                              330, 278, 130, 120, hwnd, reinterpret_cast<HMENU>(IDC_CMB_DEF_MONS), nullptr, nullptr),
                                    330, 278, 130, 120);
        omni::common::SetCtrlFont(s_cmb_def_mons_, s_fonts_, omni::common::UiFontRole::Body);
        PopulateMonitorsCombo(s_cmb_def_mons_, s_store_.app_settings.default_monitors);

        reg_fixed(AddLabel(hwnd, "Default Mode:", 482, 282, 92, 20), 482, 282, 92, 20);
        s_cmb_def_res_ = reg(CreateWindowExA(0, "COMBOBOX", nullptr, WS_CHILD | CBS_DROPDOWNLIST,
                                             578, 278, 248, 160, hwnd, reinterpret_cast<HMENU>(IDC_CMB_DEF_RES), nullptr, nullptr));
        omni::common::SetCtrlFont(s_cmb_def_res_, s_fonts_, omni::common::UiFontRole::Body);
        PopulatePresetCombo(s_cmb_def_res_, s_store_.app_settings.default_res_preset);

        s_chk_def_border_ = reg_fixed(CreateWindowExA(0, "BUTTON", "Borderless Windows by default",
                                                WS_CHILD | BS_AUTOCHECKBOX,
                                                208, 318, 240, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_DEF_BORDER), nullptr, nullptr),
                                      208, 318, 240, 22);
        s_chk_def_mic_ = reg_fixed(CreateWindowExA(0, "BUTTON", "Pass Through Microphone by default",
                                             WS_CHILD | BS_AUTOCHECKBOX,
                                             472, 318, 300, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_DEF_MIC), nullptr, nullptr),
                                   472, 318, 300, 22);
        s_chk_def_webcam_ = reg_fixed(CreateWindowExA(0, "BUTTON", "Pass Through Local Webcam + Gamepads by default",
                                                WS_CHILD | BS_AUTOCHECKBOX,
                                                208, 350, 360, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_DEF_WEBCAM), nullptr, nullptr),
                                      208, 350, 360, 22);
        omni::common::SetCtrlFont(s_chk_def_border_, s_fonts_, omni::common::UiFontRole::Body);
        omni::common::SetCtrlFont(s_chk_def_mic_,    s_fonts_, omni::common::UiFontRole::Body);
        omni::common::SetCtrlFont(s_chk_def_webcam_, s_fonts_, omni::common::UiFontRole::Body);
        SendMessageA(s_chk_def_border_, BM_SETCHECK, s_store_.app_settings.default_borderless ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageA(s_chk_def_mic_,    BM_SETCHECK, s_store_.app_settings.default_enable_mic ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageA(s_chk_def_webcam_, BM_SETCHECK, s_store_.app_settings.default_enable_webcam ? BST_CHECKED : BST_UNCHECKED, 0);
        omni::common::TagControlSurface(s_chk_def_border_, 1);
        omni::common::TagControlSurface(s_chk_def_mic_, 1);
        omni::common::TagControlSurface(s_chk_def_webcam_, 1);

        // Card 3: Developer & Telemetry Options
        s_chk_fps_ = reg_fixed(CreateWindowExA(0, "BUTTON", "Show Real-Time FPS & Latency Overlay (F7 / Top Bar)",
                                         WS_CHILD | BS_AUTOCHECKBOX,
                                         208, 458, 520, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_FPS), nullptr, nullptr),
                               208, 458, 520, 22);
        s_chk_console_ = reg_fixed(CreateWindowExA(0, "BUTTON", "Show Debug Console Window (CMD Output / F12)",
                                             WS_CHILD | BS_AUTOCHECKBOX,
                                             208, 490, 520, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_CONSOLE), nullptr, nullptr),
                                   208, 490, 520, 22);
        s_chk_enhanced_log_ = reg_fixed(CreateWindowExA(0, "BUTTON", "Enable Enhanced Diagnostic Logging (Verbose)",
                                                  WS_CHILD | BS_AUTOCHECKBOX,
                                                  208, 522, 520, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_ENH_LOG), nullptr, nullptr),
                                        208, 522, 520, 22);
        s_chk_min_tray_ = reg_fixed(CreateWindowExA(0, "BUTTON", "Minimize to System Tray when minimized (Restore/Disconnect from tray)",
                                              WS_CHILD | BS_AUTOCHECKBOX,
                                              208, 552, 560, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_MIN_TRAY), nullptr, nullptr),
                                    208, 552, 560, 22);
        omni::common::SetCtrlFont(s_chk_fps_,          s_fonts_, omni::common::UiFontRole::Body);
        omni::common::SetCtrlFont(s_chk_console_,      s_fonts_, omni::common::UiFontRole::Body);
        omni::common::SetCtrlFont(s_chk_enhanced_log_, s_fonts_, omni::common::UiFontRole::Body);
        omni::common::SetCtrlFont(s_chk_min_tray_,     s_fonts_, omni::common::UiFontRole::Body);
        SendMessageA(s_chk_fps_,          BM_SETCHECK, s_config_.show_fps_hud ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageA(s_chk_console_,      BM_SETCHECK, s_config_.show_debug_console ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageA(s_chk_enhanced_log_, BM_SETCHECK, s_config_.enhanced_logging ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageA(s_chk_min_tray_,     BM_SETCHECK, s_store_.app_settings.minimize_to_tray ? BST_CHECKED : BST_UNCHECKED, 0);
        omni::common::TagControlSurface(s_chk_fps_, 1);
        omni::common::TagControlSurface(s_chk_console_, 1);
        omni::common::TagControlSurface(s_chk_enhanced_log_, 1);
        omni::common::TagControlSurface(s_chk_min_tray_, 1);

        s_lbl_set_status_ = reg(AddLabel(hwnd, "", 208, 616, 400, 22, 0, omni::common::UiFontRole::Small));
        s_btn_save_set_   = reg(AddOwnerBtn(hwnd, "Save Settings", IDC_BTN_SAVE_SET, 654, 606, 188, 38, omni::common::UiFontRole::Title));
    }

    static void CreateLogsControls(HWND hwnd) {
        auto reg = [](HWND h) { s_tab_logs_ctrls_.push_back(h); return h; };

        // Top Pane: Connection Log (Host incoming client history)
        s_lv_conn_log_ = reg(CreateWindowExA(
            WS_EX_CLIENTEDGE, WC_LISTVIEWA, "",
            WS_CHILD | WS_VSCROLL | WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
            206, 86, 642, 140, hwnd, reinterpret_cast<HMENU>(IDC_LV_CONN_LOG), nullptr, nullptr));
        omni::common::SetCtrlFont(s_lv_conn_log_, s_fonts_, omni::common::UiFontRole::Small);
        ListView_SetExtendedListViewStyle(s_lv_conn_log_, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
        SetWindowSubclass(s_lv_conn_log_, ThemedListViewSubclassProc, 1, 0);

        auto add_col = [&](int idx, const char* title, int width) {
            LVCOLUMNA col = {};
            col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
            col.pszText = const_cast<char*>(title);
            col.cx = width;
            col.iSubItem = idx;
            ListView_InsertColumn(s_lv_conn_log_, idx, &col);
        };
        add_col(0, "Client Name",     130);
        add_col(1, "Client IP",       115);
        add_col(2, "Client Info",     165);
        add_col(3, "Connection Type", 115);
        add_col(4, "Last Connected",  115);
        ApplyThemedListView(s_lv_conn_log_);

        s_lbl_conn_log_summary_ = reg(AddEllipsisLabel(hwnd, "No incoming Host connections recorded yet.",
                                                       206, 232, 490, 20, omni::common::UiFontRole::Small));
        s_btn_clear_conn_log_   = reg(AddOwnerBtn(hwnd, "Clear History", IDC_BTN_CLEAR_CONN_LOG, 718, 228, 130, 24, omni::common::UiFontRole::Small));

        // Bottom Pane: Live Diagnostic Logs
        s_lbl_log_path_ = reg(AddLabel(hwnd, "Active Log: Initializing...", 206, 298, 622, 20, 1, omni::common::UiFontRole::Small));
        s_edit_log_view_ = reg(CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", "",
                                               WS_CHILD | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL | ES_AUTOHSCROLL,
                                               206, 322, 622, 250, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_LOG_VIEW), nullptr, nullptr));
        omni::common::SetCtrlFont(s_edit_log_view_, s_fonts_, omni::common::UiFontRole::Mono);

        s_btn_refresh_log_  = reg(AddOwnerBtn(hwnd, "Refresh Preview",  IDC_BTN_REFRESH_LOG,  194, 606, 140, 38));
        s_btn_logs_dir_     = reg(AddOwnerBtn(hwnd, "Open Logs Folder", IDC_BTN_LOGS_DIR,     344, 606, 155, 38));
        s_btn_collect_logs_ = reg(AddOwnerBtn(hwnd, "Collect Logs...",  IDC_BTN_COLLECT_LOGS, 509, 606, 155, 38));
        s_btn_clear_logs_   = reg(AddOwnerBtn(hwnd, "Clear Logs",       IDC_BTN_CLEAR_LOGS,   674, 606, 125, 38));
    }

    static HWND AddEllipsisLabel(HWND parent, const char* text, int x, int y, int w, int h,
                                 omni::common::UiFontRole role = omni::common::UiFontRole::Body) {
        HWND ctl = CreateWindowExA(0, "STATIC", text, WS_CHILD | WS_VISIBLE | SS_NOPREFIX | SS_ENDELLIPSIS,
                                   x, y, w, h, parent, nullptr, nullptr, nullptr);
        omni::common::SetCtrlFont(ctl, s_fonts_, role);
        omni::common::TagControlSurface(ctl, 1);
        return ctl;
    }

    static void CreateHostServerControls(HWND hwnd) {
        auto reg = [](HWND h) { s_tab_host_srv_ctrls_.push_back(h); return h; };

        // Card 1: Local Host Server & Connection Strings ({ 192, 56, main_r, 266 })
        s_lbl_host_status_   = reg(AddEllipsisLabel(hwnd, "Status: Checking Host Service...", 206, 86, 360, 20));
        s_lbl_host_ip_port_  = reg(AddEllipsisLabel(hwnd, "LAN IP: --  (UDP 48010/48011)", 574, 86, 274, 20));
        s_lbl_host_displays_ = reg(AddEllipsisLabel(hwnd, "Displays: --  |  GPU: --", 206, 108, 360, 20));
        s_lbl_host_telemetry_ = reg(AddEllipsisLabel(hwnd, "Telemetry: Waiting for connection...", 574, 108, 274, 20, omni::common::UiFontRole::Small));

        s_btn_host_toggle_    = reg(AddOwnerBtn(hwnd, "Start Host Server", IDC_BTN_HOST_TOGGLE, 206, 134, 152, 28, omni::common::UiFontRole::Small));
        s_chk_host_onetime_   = reg(CreateWindowExA(0, "BUTTON", "One-Time Use", WS_CHILD | BS_AUTOCHECKBOX | WS_TABSTOP,
                                                    368, 137, 112, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_HOST_ONETIME), nullptr, nullptr));
        s_chk_host_expiry_    = reg(CreateWindowExA(0, "BUTTON", "Time Limit:", WS_CHILD | BS_AUTOCHECKBOX | WS_TABSTOP,
                                                    486, 137, 88, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_HOST_EXPIRY), nullptr, nullptr));
        s_cmb_host_expiry_    = reg(CreateWindowExA(0, "COMBOBOX", nullptr, WS_CHILD | CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
                                                    576, 135, 86, 240, hwnd, reinterpret_cast<HMENU>(IDC_CMB_HOST_EXPIRY), nullptr, nullptr));
        s_chk_host_passcode_  = reg(CreateWindowExA(0, "BUTTON", "Passcode:", WS_CHILD | BS_AUTOCHECKBOX | WS_TABSTOP,
                                                    670, 137, 84, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_HOST_PASSCODE), nullptr, nullptr));
        s_edit_host_passcode_ = reg(CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", "", WS_CHILD | ES_PASSWORD | ES_AUTOHSCROLL | WS_TABSTOP,
                                                    756, 135, 92, 24, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_HOST_PASSCODE), nullptr, nullptr));
        omni::common::SetCtrlFont(s_chk_host_onetime_,   s_fonts_, omni::common::UiFontRole::Small);
        omni::common::SetCtrlFont(s_chk_host_expiry_,    s_fonts_, omni::common::UiFontRole::Small);
        omni::common::SetCtrlFont(s_cmb_host_expiry_,    s_fonts_, omni::common::UiFontRole::Small);
        omni::common::SetCtrlFont(s_chk_host_passcode_,  s_fonts_, omni::common::UiFontRole::Small);
        omni::common::SetCtrlFont(s_edit_host_passcode_, s_fonts_, omni::common::UiFontRole::Small);
        omni::common::TagControlSurface(s_chk_host_onetime_,  1);
        omni::common::TagControlSurface(s_chk_host_expiry_,   1);
        omni::common::TagControlSurface(s_chk_host_passcode_, 1);
        SendMessageA(s_chk_host_onetime_,  BM_SETCHECK, BST_CHECKED, 0);
        SendMessageA(s_chk_host_expiry_,   BM_SETCHECK, BST_CHECKED, 0);
        SendMessageA(s_chk_host_passcode_, BM_SETCHECK, BST_UNCHECKED, 0);
        EnableWindow(s_edit_host_passcode_, FALSE);
        for (size_t i = 0; i < omni::common::kHostExpiryPresetCount; ++i) {
            SendMessageA(s_cmb_host_expiry_, CB_ADDSTRING, 0,
                         reinterpret_cast<LPARAM>(omni::common::kHostExpiryPresets[i].label));
        }
        SendMessageA(s_cmb_host_expiry_, CB_SETCURSEL, omni::common::kHostExpiryDefaultIdx, 0);

        s_btn_host_gen_str_   = reg(AddOwnerBtn(hwnd, "Generate String", IDC_BTN_HOST_GEN_STR, 206, 172, 146, 28, omni::common::UiFontRole::Small));
        s_edit_host_conn_str_ = reg(CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", "",
                                                    WS_CHILD | ES_READONLY | ES_AUTOHSCROLL | WS_TABSTOP,
                                                    360, 174, 344, 24, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_HOST_CONN_STR), nullptr, nullptr));
        omni::common::SetCtrlFont(s_edit_host_conn_str_, s_fonts_, omni::common::UiFontRole::Small);
        s_btn_host_copy_str_  = reg(AddOwnerBtn(hwnd, "Copy String", IDC_BTN_HOST_COPY_STR, 712, 172, 136, 28, omni::common::UiFontRole::Small));

        s_lbl_host_invite_info_ = reg(AddEllipsisLabel(hwnd, "No new Connection String generated yet. Choose options above and click 'Generate String'.",
                                                       206, 210, 470, 20, omni::common::UiFontRole::Small));
        s_lbl_host_action_msg_  = reg(AddEllipsisLabel(hwnd, "", 684, 210, 164, 20, omni::common::UiFontRole::Small));

        // Card 2: Host Server Options ({ 192, 276, main_r, 382 })
        auto reg_host_fixed = [&](HWND h, int x, int y, int w, int ht) {
            reg(h);
            s_fixed_dip_ctrls_.push_back({ h, x, y, w, ht });
            return h;
        };
        s_chk_host_startup_ = reg_host_fixed(CreateWindowExA(0, "BUTTON", "Run Host at Windows Startup (Pre-logon && Lock Screen)",
                                                  WS_CHILD | BS_AUTOCHECKBOX | WS_TABSTOP,
                                                  206, 304, 456, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_HOST_STARTUP), nullptr, nullptr),
                                             206, 304, 456, 22);
        s_chk_host_console_ = reg_host_fixed(CreateWindowExA(0, "BUTTON", "Show Host Debug Console (CMD)",
                                                  WS_CHILD | BS_AUTOCHECKBOX | WS_TABSTOP,
                                                  206, 328, 360, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_HOST_CONSOLE), nullptr, nullptr),
                                             206, 328, 360, 22);
        s_chk_host_verbose_ = reg_host_fixed(CreateWindowExA(0, "BUTTON", "Enable Enhanced Host Logging (Verbose)",
                                                  WS_CHILD | BS_AUTOCHECKBOX | WS_TABSTOP,
                                                  206, 352, 390, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_HOST_VERBOSE), nullptr, nullptr),
                                             206, 352, 390, 22);
        omni::common::SetCtrlFont(s_chk_host_startup_, s_fonts_, omni::common::UiFontRole::Body);
        omni::common::SetCtrlFont(s_chk_host_console_, s_fonts_, omni::common::UiFontRole::Body);
        omni::common::SetCtrlFont(s_chk_host_verbose_, s_fonts_, omni::common::UiFontRole::Body);
        omni::common::TagControlSurface(s_chk_host_startup_, 1);
        omni::common::TagControlSurface(s_chk_host_console_, 1);
        omni::common::TagControlSurface(s_chk_host_verbose_, 1);

        s_btn_host_open_log_     = reg(AddOwnerBtn(hwnd, "Open Host Log",   IDC_BTN_HOST_OPEN_LOG,     694, 304, 154, 30, omni::common::UiFontRole::Small));
        s_btn_host_collect_logs_ = reg(AddOwnerBtn(hwnd, "Collect Logs...", IDC_BTN_HOST_COLLECT_LOGS, 694, 340, 154, 30, omni::common::UiFontRole::Small));

        // Card 3: Trusted Clients & Active Sessions ({ 192, 392, main_r, ch - 88 })
        s_lv_host_history_ = reg(CreateWindowExA(
            WS_EX_CLIENTEDGE, WC_LISTVIEWA, "",
            WS_CHILD | WS_VSCROLL | WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
            206, 422, 642, 160, hwnd, reinterpret_cast<HMENU>(IDC_LV_HOST_HISTORY), nullptr, nullptr));
        omni::common::SetCtrlFont(s_lv_host_history_, s_fonts_, omni::common::UiFontRole::Small);
        ListView_SetExtendedListViewStyle(s_lv_host_history_, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
        SetWindowSubclass(s_lv_host_history_, ThemedListViewSubclassProc, 1, 0);
        ApplyHostListViewTheme();

        auto add_col = [&](int idx, const char* title, int width) {
            LVCOLUMNA col = {};
            col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
            col.pszText = const_cast<char*>(title);
            col.cx = width;
            col.iSubItem = idx;
            ListView_InsertColumn(s_lv_host_history_, idx, &col);
        };
        add_col(0, "Client Name",     130);
        add_col(1, "Status",          115);
        add_col(2, "Client Info / IP",175);
        add_col(3, "Connection Type", 110);
        add_col(4, "Last Connected",  110);

        s_btn_host_close_session_   = reg(AddOwnerBtn(hwnd, "Close Open Session",      IDC_BTN_HOST_CLOSE_SESSION,  206, 594, 174, 28, omni::common::UiFontRole::Small));
        s_btn_host_remove_client_   = reg(AddOwnerBtn(hwnd, "Reject / Remove Client",  IDC_BTN_HOST_REMOVE_CLIENT,  390, 594, 186, 28, omni::common::UiFontRole::Small));
        s_lbl_host_client_feedback_ = reg(AddEllipsisLabel(hwnd, "", 586, 598, 260, 20, omni::common::UiFontRole::Small));
        EnableWindow(s_btn_host_close_session_, FALSE);
        EnableWindow(s_btn_host_remove_client_, FALSE);

        // Footer
        s_btn_host_refresh_ = reg(AddOwnerBtn(hwnd, "Refresh Status", IDC_BTN_HOST_REFRESH, 194, 646, 150, 38));
        s_btn_host_close_   = reg(AddOwnerBtn(hwnd, "Close",          IDC_BTN_HOST_CLOSE,   766, 646, 98,  38));
    }

    static void LayoutDialogControls(HWND hwnd, int cw, int ch) {
        if (!hwnd || !s_btn_connect_) return;
        int dpi = (s_dpi_ > 0) ? s_dpi_ : 96;
        auto s = [&](int dip) { return omni::common::ScaleDpi(dip, dpi); };
        DialogLayout lay = ComputeDialogLayout(cw, ch, dpi);
        int dw = lay.dw;
        int dh = lay.dh;

        HDWP hdwp = BeginDeferWindowPos(72);
        auto mv = [&](HWND h, int x, int y, int w, int ht) {
            if (!h) return;
            if (hdwp) {
                hdwp = DeferWindowPos(hdwp, h, nullptr, x, y, w, ht, SWP_NOZORDER | SWP_NOACTIVATE);
            } else {
                SetWindowPos(h, nullptr, x, y, w, ht, SWP_NOZORDER | SWP_NOACTIVATE);
            }
        };

        for (const auto& fc : s_fixed_dip_ctrls_) {
            mv(fc.hwnd, s(fc.x), s(fc.y), s(fc.w), s(fc.h));
        }

        // 1. Connect Tab
        int c1l_x = lay.h_card1l.left + s(14);
        int c1l_w = (lay.h_card1l.right - lay.h_card1l.left) - s(28);
        mv(s_list_saved_, c1l_x, s(86), c1l_w, s(66 + dh));
        int btn_y1 = s(158 + dh);
        int gap_s = s(8);
        int w_new  = std::max(s(100), (c1l_w - gap_s * 2) * 30 / 100);
        int w_def  = std::max(s(120), (c1l_w - gap_s * 2) * 40 / 100);
        int w_del  = std::max(s(100), c1l_w - (w_new + w_def + gap_s * 2));
        mv(s_btn_new_host_, c1l_x, btn_y1, w_new, s(28));
        mv(s_btn_def_host_, c1l_x + w_new + gap_s, btn_y1, w_def, s(28));
        mv(s_btn_del_host_, c1l_x + w_new + w_def + gap_s * 2, btn_y1, w_del, s(28));

        int dec_w = s(140);
        int dec_x = lay.main_r - s(16) - dec_w;
        int cs_y  = s_creating_new_profile_ ? s(266 + dh) : s(240 + dh);
        mv(s_lbl_conn_str_,  s(206), cs_y + s(2), s(96), s(20));
        mv(s_edit_conn_str_, s(304), cs_y,        std::max(s(220), dec_x - s(8) - s(304)), s(24));
        mv(s_btn_decode_str_, dec_x, cs_y,        dec_w, s(24));

        int dw_name = (dw * 45) / 100;
        int dw_ip   = (dw * 30) / 100;
        int x_ip_lbl  = s(484 + dw_name);
        int x_ip_ed   = s(542 + dw_name);
        int x_trust   = s(698 + dw_name + dw_ip);
        mv(s_lbl_name_,        s(206),   s(248 + dh), s(96),            s(20));
        mv(s_edit_name_,       s(304),   s(246 + dh), s(170 + dw_name), s(24));
        mv(s_lbl_ip_,          x_ip_lbl, s(248 + dh), s(56),            s(20));
        mv(s_edit_ip_,         x_ip_ed,  s(246 + dh), s(148 + dw_ip),   s(24));
        mv(s_lbl_trust_badge_, x_trust,  s(248 + dh), std::max(s(120), lay.main_r - s(14) - x_trust), s(20));

        int x_rad_mirror = s(598 + dw / 2);
        if (s_config_.allow_mirror_mode) {
            mv(s_rad_rdp_,    s(206),       s(286 + dh), std::max(s(380), x_rad_mirror - s(206) - s(8)), s(22));
            mv(s_rad_mirror_, x_rad_mirror, s(286 + dh), std::max(s(234), lay.main_r - x_rad_mirror - s(10)), s(22));
        } else {
            mv(s_rad_rdp_,    s(206),       s(286 + dh), std::max(s(420), lay.main_r - s(206) - s(16)), s(22));
            mv(s_rad_mirror_, x_rad_mirror, s(286 + dh), s(10), s(10));
        }

        int dw_u = dw / 2;
        int x_pass_lbl = s(522 + dw_u);
        int x_pass_ed  = s(592 + dw_u);
        mv(s_lbl_user_,     s(206),     s(324 + dh), s(100),        s(20));
        mv(s_edit_user_,    s(308),     s(322 + dh), s(201 + dw_u), s(24));
        mv(s_lbl_pass_,     x_pass_lbl, s(324 + dh), s(68),         s(20));
        mv(s_edit_pass_,    x_pass_ed,  s(322 + dh), std::max(s(160), lay.main_r - s(16) - x_pass_ed), s(24));
        int tip_w = std::max(s(220), dec_x - s(12) - s(206));
        if (s_creating_new_profile_) {
            mv(s_lbl_auth_tip_, s(206), s(306 + dh), std::max(s(320), lay.main_r - s(16) - s(206)), s(40));
        } else {
            mv(s_lbl_auth_tip_, s(206), s(362 + dh), tip_w, s(34));
        }
        mv(s_btn_save_host_, dec_x,     s(362 + dh), dec_w, s(28));

        mv(s_lbl_mons_,  s(206), s(460 + dh), s(122), s(20));
        mv(s_cmb_mons_,  s(332), s(456 + dh), s(128), s(120));
        mv(s_lbl_res_,   s(480), s(460 + dh), s(96),  s(20));
        mv(s_cmb_res_,   s(580), s(456 + dh), std::max(s(220), lay.main_r - s(16) - s(580)), s(160));
        mv(s_chk_border_,    s(206),          s(498 + dh), s(190), s(22));
        mv(s_btn_local_res_, s(412 + dw / 4), s(494 + dh), std::max(s(220), lay.main_r - s(16) - s(412 + dw / 4)), s(28));
        mv(s_lbl_host_hint_, s(206),          s(540 + dh), tip_w, s(36));
        mv(s_btn_save_display_host_, dec_x,   s(540 + dh), dec_w, s(28));
        mv(s_btn_connect_, lay.main_r - s(278), lay.footer_y, s(170), s(40));
        mv(s_btn_cancel_,  lay.main_r - s(98),  lay.footer_y, s(98),  s(40));

        // 2. Host Tab
        int col2_x = s(574 + dw / 2);
        int left_col_w = col2_x - s(206) - s(8);
        int right_col_w = std::max(s(250), lay.main_r - col2_x - s(14));
        mv(s_lbl_host_status_,    s(206), s(86),  left_col_w,  s(20));
        mv(s_lbl_host_ip_port_,   col2_x, s(86),  right_col_w, s(20));
        mv(s_lbl_host_displays_,  s(206), s(108), left_col_w,  s(20));
        mv(s_lbl_host_telemetry_, col2_x, s(108), right_col_w, s(20));

        mv(s_btn_host_toggle_,    s(206), s(134), s(152), s(28));
        mv(s_chk_host_onetime_,   s(368), s(137), s(112), s(22));
        mv(s_chk_host_expiry_,    s(486), s(137), s(88),  s(22));
        mv(s_cmb_host_expiry_,    s(576), s(135), s(86),  s(240));
        mv(s_chk_host_passcode_,  s(670), s(137), s(84),  s(22));
        mv(s_edit_host_passcode_, s(756), s(135), std::max(s(86), lay.main_r - s(16) - s(756)), s(24));

        int copy_w = s(136);
        int copy_x = lay.main_r - s(16) - copy_w;
        mv(s_btn_host_gen_str_,   s(206), s(172), s(146), s(28));
        mv(s_edit_host_conn_str_, s(360), s(174), std::max(s(220), copy_x - s(8) - s(360)), s(24));
        mv(s_btn_host_copy_str_,  copy_x, s(172), copy_w, s(28));

        int act_w = s(164);
        int act_x = lay.main_r - s(16) - act_w;
        mv(s_lbl_host_invite_info_, s(206), s(210), std::max(s(320), act_x - s(8) - s(206)), s(20));
        mv(s_lbl_host_action_msg_,  act_x,  s(210), act_w, s(20));
        mv(s_btn_host_open_log_,     lay.main_r - s(170), s(304), s(154), s(30));
        mv(s_btn_host_collect_logs_, lay.main_r - s(170), s(340), s(154), s(30));

        int lv_w = lay.main_w - s(28);
        int lv_h = std::max(s(120), static_cast<int>(lay.hs_card3.bottom - s(422) - s(48)));
        mv(s_lv_host_history_,          s(206), s(422), lv_w, lv_h);
        mv(s_btn_host_close_session_,   s(206), lay.hs_card3.bottom - s(38), s(174), s(28));
        mv(s_btn_host_remove_client_,   s(390), lay.hs_card3.bottom - s(38), s(186), s(28));
        mv(s_lbl_host_client_feedback_, s(586), lay.hs_card3.bottom - s(34), std::max(s(120), lay.main_r - s(16) - s(586)), s(20));
        mv(s_btn_host_refresh_,         lay.main_x + s(2),   lay.footer_y, s(150), s(38));
        mv(s_btn_host_close_,           lay.main_r - s(98),  lay.footer_y, s(98),  s(38));

        // 3. Settings Tab
        mv(s_lbl_theme_hint_, s(208), s(186), lay.main_w - s(37), s(20));
        mv(s_cmb_def_res_,    s(578), s(278), std::max(s(220), lay.main_r - s(18) - s(578)), s(160));
        mv(s_lbl_set_status_, s(208), lay.footer_y + s(10), std::max(s(160), lay.main_w - s(220)), s(22));
        mv(s_btn_save_set_,   lay.main_r - s(190), lay.footer_y, s(188), s(38));

        // 4. Logs Tab (Top: Connection Log | Bottom: Live Diagnostic Logs)
        int cl_top = lay.l_card1.top + s(30);
        int cl_w   = lay.main_w - s(28);
        int cl_h   = std::max(s(88), static_cast<int>(lay.l_card1.bottom - cl_top - s(38)));
        int clr_h_w = s(126);
        int clr_h_x = lay.main_r - s(14) - clr_h_w;
        mv(s_lv_conn_log_,          s(206), cl_top, cl_w, cl_h);
        mv(s_lbl_conn_log_summary_, s(206), lay.l_card1.bottom - s(28), std::max(s(160), clr_h_x - s(8) - s(206)), s(20));
        mv(s_btn_clear_conn_log_,   clr_h_x, lay.l_card1.bottom - s(32), clr_h_w, s(24));

        int ll_hdr_y  = lay.l_card2.top + s(28);
        int ll_edit_y = ll_hdr_y + s(22);
        mv(s_lbl_log_path_,     s(206), ll_hdr_y,  lay.main_w - s(30), s(20));
        mv(s_edit_log_view_,    s(206), ll_edit_y, lay.main_w - s(30), std::max(s(100), static_cast<int>(lay.l_card2.bottom - ll_edit_y - s(12))));
        mv(s_btn_refresh_log_,  lay.main_x + s(2),   lay.footer_y, s(140), s(38));
        mv(s_btn_logs_dir_,     lay.main_x + s(152), lay.footer_y, s(155), s(38));
        mv(s_btn_collect_logs_, lay.main_x + s(317), lay.footer_y, s(155), s(38));
        mv(s_btn_clear_logs_,   lay.main_x + s(482), lay.footer_y, s(125), s(38));

        if (hdwp) EndDeferWindowPos(hdwp);

        auto size_5_cols = [&](HWND lv, int total_w) {
            if (!lv) return;
            int col_total = std::max(s(580), total_w - s(4));
            int c0 = (col_total * 19) / 100;
            int c1 = (col_total * 18) / 100;
            int c2 = (col_total * 27) / 100;
            int c3 = (col_total * 18) / 100;
            int c4 = std::max(s(80), col_total - c0 - c1 - c2 - c3);
            ListView_SetColumnWidth(lv, 0, c0);
            ListView_SetColumnWidth(lv, 1, c1);
            ListView_SetColumnWidth(lv, 2, c2);
            ListView_SetColumnWidth(lv, 3, c3);
            ListView_SetColumnWidth(lv, 4, c4);
        };
        size_5_cols(s_lv_host_history_, lv_w);
        size_5_cols(s_lv_conn_log_, cl_w);
    }

    static bool IsHostClientRowOnline(const omni::common::TrustedClientRecord& c) {
        if (s_host_snap_.connected_client.empty()) return false;
        if (!s_host_snap_.connected_client_id.empty()) {
            return _stricmp(c.client_id.c_str(), s_host_snap_.connected_client_id.c_str()) == 0;
        }
        return !c.client_ip.empty() && s_host_snap_.connected_client.find(c.client_ip) != std::string::npos;
    }

    static void UpdateHostClientButtonsState() {
        if (!s_lv_host_history_) return;
        int sel = ListView_GetNextItem(s_lv_host_history_, -1, LVNI_SELECTED);
        bool has_sel = (sel >= 0 && sel < static_cast<int>(s_host_clients_.size()));
        bool is_online = has_sel && IsHostClientRowOnline(s_host_clients_[static_cast<size_t>(sel)]);
        if (s_btn_host_close_session_) {
            EnableWindow(s_btn_host_close_session_, is_online ? TRUE : FALSE);
            InvalidateRect(s_btn_host_close_session_, nullptr, FALSE);
        }
        if (s_btn_host_remove_client_) {
            EnableWindow(s_btn_host_remove_client_, has_sel ? TRUE : FALSE);
            InvalidateRect(s_btn_host_remove_client_, nullptr, FALSE);
        }
    }

    static void RefreshHostTab(bool sync_checkboxes) {
        s_host_snap_ = omni::common::ReadHostRuntimeSnapshot();
        bool running = s_host_snap_.agent_running || s_host_snap_.service_running;
        s_host_running_cached_ = running;

        if (s_lbl_host_status_) {
            std::string st = std::string("Status: ") +
                             (running ? "ACTIVE (Hosting)" : "STOPPED") +
                             "  |  Host: " +
                             (s_host_snap_.hostname.empty() ? "Local PC" : s_host_snap_.hostname);
            SetWindowTextA(s_lbl_host_status_, st.c_str());
        }
        if (s_lbl_host_ip_port_) {
            char buf[128] = {};
            std::snprintf(buf, sizeof(buf), "LAN IP: %s  (UDP %u/%u)",
                          s_host_snap_.lan_ip.empty() ? "127.0.0.1" : s_host_snap_.lan_ip.c_str(),
                          s_host_snap_.video_port ? s_host_snap_.video_port : 48010,
                          s_host_snap_.input_port ? s_host_snap_.input_port : 48011);
            SetWindowTextA(s_lbl_host_ip_port_, buf);
        }
        if (s_lbl_host_displays_) {
            char buf[160] = {};
            std::snprintf(buf, sizeof(buf), "Displays: %u  |  GPU: %s",
                          s_host_snap_.monitor_count,
                          s_host_snap_.gpu_name.empty() ? "Pending" : s_host_snap_.gpu_name.c_str());
            SetWindowTextA(s_lbl_host_displays_, buf);
        }
        if (s_lbl_host_telemetry_) {
            char buf[256] = {};
            double mb = static_cast<double>(s_host_snap_.bytes_sent) / (1024.0 * 1024.0);
            if (!s_host_snap_.connected_client.empty()) {
                std::snprintf(buf, sizeof(buf),
                              "Session: %s | %.1f MB | Mic:%llu Pad:%llu",
                              s_host_snap_.connected_client.c_str(),
                              mb,
                              static_cast<unsigned long long>(s_host_snap_.mic_pkts),
                              static_cast<unsigned long long>(s_host_snap_.gamepad_pkts));
            } else {
                std::snprintf(buf, sizeof(buf), "%s  (Frames: %llu | %.1f MB)",
                              running ? "Listening (No Active Session)" : "Host Server Stopped",
                              static_cast<unsigned long long>(s_host_snap_.frames_encoded),
                              mb);
            }
            SetWindowTextA(s_lbl_host_telemetry_, buf);
        }

        if (s_btn_host_toggle_) {
            SetWindowTextA(s_btn_host_toggle_, running ? "Stop Host Server" : "Start Host Server");
            InvalidateRect(s_btn_host_toggle_, nullptr, FALSE);
        }

        if (sync_checkboxes) {
            if (s_chk_host_startup_) {
                SendMessageA(s_chk_host_startup_, BM_SETCHECK, s_host_snap_.startup_enabled ? BST_CHECKED : BST_UNCHECKED, 0);
            }
            if (s_chk_host_console_) {
                SendMessageA(s_chk_host_console_, BM_SETCHECK, s_host_snap_.show_console ? BST_CHECKED : BST_UNCHECKED, 0);
            }
            if (s_chk_host_verbose_) {
                SendMessageA(s_chk_host_verbose_, BM_SETCHECK, s_host_snap_.verbose_log ? BST_CHECKED : BST_UNCHECKED, 0);
            }
        }

        if (s_lv_host_history_) {
            auto trust_store = omni::common::LoadHostTrustStore();
            const int64_t now_ep = static_cast<int64_t>(std::time(nullptr));
            std::vector<omni::common::TrustedClientRecord> visible_clients;
            visible_clients.reserve(trust_store.clients.size());
            std::string sig;
            sig.reserve(trust_store.clients.size() * 80);
            for (const auto& c : trust_store.clients) {
                bool online = IsHostClientRowOnline(c);
                if (!omni::common::IsTrustedClientRecordActiveOrValid(c, online, now_ep)) {
                    continue;
                }
                visible_clients.push_back(c);
                sig += c.client_id + "|" + (online ? "1" : "0") + "|" +
                       std::to_string(c.last_connected_epoch) + "|" + c.connection_type + "|" + c.client_info + "\n";
            }
            if (sig != s_last_hist_sig_) {
                std::string prev_sel_id;
                int prev_sel = ListView_GetNextItem(s_lv_host_history_, -1, LVNI_SELECTED);
                if (prev_sel >= 0 && prev_sel < static_cast<int>(s_host_clients_.size())) {
                    prev_sel_id = s_host_clients_[static_cast<size_t>(prev_sel)].client_id;
                }
                s_last_hist_sig_ = std::move(sig);
                s_host_clients_ = std::move(visible_clients);

                SendMessageA(s_lv_host_history_, WM_SETREDRAW, FALSE, 0);
                ListView_DeleteAllItems(s_lv_host_history_);
                int restore_sel = -1;
                for (int i = 0; i < static_cast<int>(s_host_clients_.size()); ++i) {
                    const auto& c = s_host_clients_[static_cast<size_t>(i)];
                    bool online = IsHostClientRowOnline(c);
                    LVITEMA item = {};
                    item.mask = LVIF_TEXT;
                    item.iItem = i;
                    std::string cname = c.client_name.empty() ? c.client_ip : c.client_name;
                    item.pszText = const_cast<char*>(cname.c_str());
                    ListView_InsertItem(s_lv_host_history_, &item);
                    std::string st_txt = online ? "ONLINE (Active)" : "Trusted";
                    std::string info = c.client_info.empty() ? c.client_ip : c.client_info;
                    std::string ctype = c.connection_type.empty() ? "Mirror" : c.connection_type;
                    std::string ts = c.last_connected_str.empty() ? "Unknown" : c.last_connected_str;
                    ListView_SetItemText(s_lv_host_history_, i, 1, const_cast<char*>(st_txt.c_str()));
                    ListView_SetItemText(s_lv_host_history_, i, 2, const_cast<char*>(info.c_str()));
                    ListView_SetItemText(s_lv_host_history_, i, 3, const_cast<char*>(ctype.c_str()));
                    ListView_SetItemText(s_lv_host_history_, i, 4, const_cast<char*>(ts.c_str()));
                    if (!prev_sel_id.empty() && _stricmp(c.client_id.c_str(), prev_sel_id.c_str()) == 0) {
                        restore_sel = i;
                    }
                }
                if (restore_sel >= 0) {
                    ListView_SetItemState(s_lv_host_history_, restore_sel, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
                } else if (!s_host_clients_.empty()) {
                    ListView_SetItemState(s_lv_host_history_, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
                }
                SendMessageA(s_lv_host_history_, WM_SETREDRAW, TRUE, 0);
                InvalidateRect(s_lv_host_history_, nullptr, TRUE);
            }
            UpdateHostClientButtonsState();
        }
    }

    static void SaveAppSettingsFromUi() {
        auto& s = s_store_.app_settings;
        if (SendMessageA(s_rad_theme_dark_, BM_GETCHECK, 0, 0) == BST_CHECKED)       s.theme = omni::common::ThemePreference::Dark;
        else if (SendMessageA(s_rad_theme_light_, BM_GETCHECK, 0, 0) == BST_CHECKED) s.theme = omni::common::ThemePreference::Light;
        else                                                                          s.theme = omni::common::ThemePreference::System;

        s.default_monitors      = std::clamp(static_cast<int>(SendMessageA(s_cmb_def_mons_, CB_GETCURSEL, 0, 0)) + 1, 1, 4);
        s.default_res_preset    = std::clamp(static_cast<int>(SendMessageA(s_cmb_def_res_, CB_GETCURSEL, 0, 0)), 0, omni::common::kResPresetMax);
        s.default_borderless    = (SendMessageA(s_chk_def_border_, BM_GETCHECK, 0, 0) == BST_CHECKED);
        s.default_enable_mic    = (SendMessageA(s_chk_def_mic_, BM_GETCHECK, 0, 0) == BST_CHECKED);
        s.default_enable_webcam = (SendMessageA(s_chk_def_webcam_, BM_GETCHECK, 0, 0) == BST_CHECKED);
        s.show_fps_hud          = (SendMessageA(s_chk_fps_, BM_GETCHECK, 0, 0) == BST_CHECKED);
        s.show_debug_console    = (SendMessageA(s_chk_console_, BM_GETCHECK, 0, 0) == BST_CHECKED);
        s.enhanced_logging      = (SendMessageA(s_chk_enhanced_log_, BM_GETCHECK, 0, 0) == BST_CHECKED);
        s.minimize_to_tray      = s_chk_min_tray_ ? (SendMessageA(s_chk_min_tray_, BM_GETCHECK, 0, 0) == BST_CHECKED) : s.minimize_to_tray;

        s_config_.show_fps_hud       = s.show_fps_hud;
        s_config_.show_debug_console = s.show_debug_console;
        s_config_.enhanced_logging   = s.enhanced_logging;
        s_config_.minimize_to_tray   = s.minimize_to_tray;
        DebugConsole::SetVisible(s.show_debug_console);
        omni::common::Logger::Instance().SetEnhancedLogging(s.enhanced_logging);
        omni::common::SaveThemePreference(s.theme);
        omni::common::SaveClientProfilesToPath(s_store_, s_profiles_path_);
    }

    static LRESULT CALLBACK DialogWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        int dpi = (s_dpi_ > 0) ? s_dpi_ : 96;
        int min_w_px = omni::common::ScaleDpi(kMinWinW, dpi);
        int min_h_px = omni::common::ScaleDpi(kMinWinH, dpi);
        int top_h_px = omni::common::ScaleDpi(kTopBarH, dpi);
        RECT cur_rc = {};
        GetClientRect(hwnd, &cur_rc);
        int cur_w = std::max(min_w_px, static_cast<int>(cur_rc.right));
        omni::common::TopBarLayout top_lay = omni::common::ComputeTopBarLayout(cur_w, top_h_px, true, dpi);

        switch (msg) {
            case WM_CREATE: {
                s_dpi_ = omni::common::GetWindowDpiSafe(hwnd);
                s_fixed_dip_ctrls_.clear();
                s_tab_hosts_ctrls_.clear();
                s_tab_host_srv_ctrls_.clear();
                s_tab_settings_ctrls_.clear();
                s_tab_logs_ctrls_.clear();
                s_fonts_.Rebuild(s_palette_.is_dark, s_dpi_);

                auto add_nav = [&](const char* txt, int id, int x, int y, int w, int h) {
                    HWND btn = AddOwnerBtn(hwnd, txt, id, x, y, w, h, omni::common::UiFontRole::Body);
                    s_fixed_dip_ctrls_.push_back({ btn, x, y, w, h });
                    return btn;
                };
                s_btn_nav_hosts_    = add_nav("Connect",  IDC_NAV_HOSTS,    12, 62,  152, 40);
                s_btn_nav_host_srv_ = add_nav("Host",     IDC_NAV_HOST_SRV, 12, 110, 152, 40);
                s_btn_nav_settings_ = add_nav("Settings", IDC_NAV_SETTINGS, 12, 158, 152, 40);
                s_btn_nav_logs_     = add_nav("Logs",     IDC_NAV_LOGS,     12, 206, 152, 40);

                CreateHostsControls(hwnd);
                CreateHostServerControls(hwnd);
                CreateSettingsControls(hwnd);
                CreateLogsControls(hwnd);
                LayoutDialogControls(hwnd, s_win_w_, s_win_h_);
                SwitchTab(s_active_tab_);
                return 0;
            }

            case WM_DPICHANGED: {
                int new_dpi = LOWORD(wparam);
                if (new_dpi <= 0) new_dpi = omni::common::GetWindowDpiSafe(hwnd);
                if (new_dpi > 0) {
                    s_dpi_ = new_dpi;
                    s_fonts_.Rebuild(s_palette_.is_dark, s_dpi_);
                    omni::common::ApplyFontsRecursive(hwnd, s_fonts_);
                    const RECT* suggested = reinterpret_cast<const RECT*>(lparam);
                    if (suggested) {
                        SetWindowPos(hwnd, nullptr,
                                     suggested->left, suggested->top,
                                     suggested->right - suggested->left,
                                     suggested->bottom - suggested->top,
                                     SWP_NOZORDER | SWP_NOACTIVATE);
                    }
                    RECT rc_now = {};
                    GetClientRect(hwnd, &rc_now);
                    LayoutDialogControls(hwnd, rc_now.right, rc_now.bottom);
                    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_NOERASE | RDW_ALLCHILDREN);
                }
                return 0;
            }

            case WM_GETMINMAXINFO: {
                auto* mmi = reinterpret_cast<MINMAXINFO*>(lparam);
                if (mmi) {
                    int mmi_dpi = s_hwnd_ ? omni::common::GetWindowDpiSafe(hwnd) : dpi;
                    mmi->ptMinTrackSize.x = omni::common::ScaleDpi(kMinWinW, mmi_dpi);
                    mmi->ptMinTrackSize.y = omni::common::ScaleDpi(kMinWinH, mmi_dpi);
                    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                    MONITORINFO mi = { sizeof(mi) };
                    if (GetMonitorInfoA(mon, &mi)) {
                        mmi->ptMaxPosition.x = mi.rcWork.left - mi.rcMonitor.left;
                        mmi->ptMaxPosition.y = mi.rcWork.top  - mi.rcMonitor.top;
                        mmi->ptMaxSize.x     = mi.rcWork.right - mi.rcWork.left;
                        mmi->ptMaxSize.y     = mi.rcWork.bottom - mi.rcWork.top;
                    }
                }
                return 0;
            }

            case WM_NCCALCSIZE: {
                if (wparam == TRUE) {
                    if (IsZoomed(hwnd)) {
                        auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lparam);
                        HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                        MONITORINFO mi = { sizeof(mi) };
                        if (GetMonitorInfoA(mon, &mi)) {
                            params->rgrc[0] = mi.rcWork;
                        }
                    }
                    return 0;
                }
                break;
            }

            case WM_NCHITTEST: {
                POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
                ScreenToClient(hwnd, &pt);
                if (!IsZoomed(hwnd)) {
                    int kGrip = std::max(6, omni::common::ScaleDpi(8, dpi));
                    bool l = (pt.x < kGrip);
                    bool r = (pt.x >= cur_rc.right - kGrip);
                    bool t = (pt.y < kGrip);
                    bool b = (pt.y >= cur_rc.bottom - kGrip);
                    if (t && l) return HTTOPLEFT;
                    if (t && r) return HTTOPRIGHT;
                    if (b && l) return HTBOTTOMLEFT;
                    if (b && r) return HTBOTTOMRIGHT;
                    if (l) return HTLEFT;
                    if (r) return HTRIGHT;
                    if (t) return HTTOP;
                    if (b) return HTBOTTOM;
                }
                if (pt.y >= 0 && pt.y < top_h_px &&
                    omni::common::HitTestTopBarButtons(top_lay, pt) == omni::common::TopBarBtn::None) {
                    return HTCAPTION;
                }
                return HTCLIENT;
            }

            case WM_SIZE: {
                if (wparam != SIZE_MINIMIZED) {
                    int nw = LOWORD(lparam);
                    int nh = HIWORD(lparam);
                    if (nw >= min_w_px && nh >= min_h_px) {
                        s_win_w_ = nw;
                        s_win_h_ = nh;
                        if (IsZoomed(hwnd)) {
                            SetWindowRgn(hwnd, nullptr, TRUE);
                        } else {
                            SaveWindowSize(std::max(kMinWinW, omni::common::UnscaleDpi(nw, dpi)),
                                           std::max(kMinWinH, omni::common::UnscaleDpi(nh, dpi)));
                            int rr = omni::common::ScaleDpi(28, dpi);
                            HRGN rgn = CreateRoundRectRgn(0, 0, nw + 1, nh + 1, rr, rr);
                            if (rgn && SetWindowRgn(hwnd, rgn, TRUE) == 0) {
                                DeleteObject(rgn);
                            }
                        }
                        LayoutDialogControls(hwnd, nw, nh);
                        RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_NOERASE | RDW_ALLCHILDREN);
                    }
                }
                return 0;
            }

            case WM_NCMOUSEMOVE:
                if (s_hovered_top_ != omni::common::TopBarBtn::None) {
                    s_hovered_top_ = omni::common::TopBarBtn::None;
                    RECT bar_rc = { 0, 0, cur_w, top_h_px };
                    InvalidateRect(hwnd, &bar_rc, FALSE);
                }
                return 0;

            case WM_MOUSEMOVE: {
                POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
                auto h = omni::common::HitTestTopBarButtons(top_lay, pt);
                if (h != s_hovered_top_) {
                    s_hovered_top_ = h;
                    RECT bar_rc = { 0, 0, cur_w, top_h_px };
                    InvalidateRect(hwnd, &bar_rc, FALSE);
                }
                return 0;
            }

            case WM_LBUTTONUP: {
                POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
                auto hit = omni::common::HitTestTopBarButtons(top_lay, pt);
                if (hit == omni::common::TopBarBtn::Close) {
                    HandleLauncherCloseOrCancel(hwnd);
                } else if (hit == omni::common::TopBarBtn::Minimize) {
                    if (s_store_.app_settings.minimize_to_tray) {
                        HideLauncherToTray(hwnd);
                    } else {
                        ShowWindow(hwnd, SW_MINIMIZE);
                    }
                } else if (hit == omni::common::TopBarBtn::Theme) {
                    auto next = omni::common::CycleThemePreference(s_theme_pref_);
                    ApplyThemeAndRedraw(hwnd, next);
                    OMNI_LOG_ACT("ClientThemeChanged: %s", omni::common::ThemePrefToString(next));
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

                // Double-buffer paint to eliminate flicker
                HDC mem = CreateCompatibleDC(hdc);
                HBITMAP bmp = CreateCompatibleBitmap(hdc, rc_client.right, rc_client.bottom);
                HGDIOBJ old_bmp = SelectObject(mem, bmp);

                omni::common::DrawWindowChromeAndTopBar(
                    mem, rc_client.right, rc_client.bottom, omni::common::ScaleDpi(kSidebarW, dpi),
                    top_lay, s_palette_, s_theme_pref_,
                    "OMNI RD  //  REMOTE DESKTOP  v" OMNI_RD_VERSION_STR,
                    s_hovered_top_, s_fonts_.title, s_fonts_.hint, dpi);

                // Sidebar bottom info block + responsive card layout
                DialogLayout lay = ComputeDialogLayout(rc_client.right, rc_client.bottom, dpi);
                omni::common::DrawTechCard(mem, lay.side_card, s_palette_, "UPLINK SPEC", s_fonts_.card, dpi);
                SetBkMode(mem, TRANSPARENT);
                SetTextColor(mem, s_palette_.text_secondary);
                HGDIOBJ old_sf = SelectObject(mem, s_fonts_.hint);
                std::string local_ip_disp = GetLocalMachineDisplayIp();
                bool host_active = s_host_snap_.agent_running || s_host_snap_.service_running;
                int connected_cnt = (host_active && !s_host_snap_.connected_client.empty()) ? 1 : 0;
                std::string info_txt = "Default Host:\n" +
                                       (s_config_.host_custom_name.empty() ? s_config_.host_ip : s_config_.host_custom_name) +
                                       "\n\nMachine IP:\n" + local_ip_disp +
                                       "\n\nClients Connected:\n" + std::to_string(connected_cnt);
                DrawTextA(mem, info_txt.c_str(), -1, &lay.side_txt, DT_LEFT | DT_WORDBREAK | DT_END_ELLIPSIS | DT_NOPREFIX);
                SelectObject(mem, old_sf);

                if (s_active_tab_ == Tab::Hosts) {
                    omni::common::DrawTechCard(mem, lay.h_card1l, s_palette_, "SAVED HOST PROFILES", s_fonts_.card, dpi);
                    omni::common::DrawTechCard(mem, lay.h_card2,  s_palette_,
                                               s_creating_new_profile_ ? "NEW PROFILE - CONNECTION STRING" : "TARGET IDENTITY",
                                               s_fonts_.card, dpi);
                    omni::common::DrawTechCard(mem, lay.h_card3,  s_palette_, "PER-HOST DISPLAY & PERIPHERAL DEFAULTS", s_fonts_.card, dpi);
                } else if (s_active_tab_ == Tab::HostServer) {
                    omni::common::DrawTechCard(mem, lay.hs_card1, s_palette_, "HOST SERVER & CONNECTION STRINGS", s_fonts_.card, dpi);
                    omni::common::DrawTechCard(mem, lay.hs_card2, s_palette_, "HOST SERVER OPTIONS", s_fonts_.card, dpi);
                    omni::common::DrawTechCard(mem, lay.hs_card3, s_palette_, "TRUSTED CLIENTS & ACTIVE SESSIONS", s_fonts_.card, dpi);
                } else if (s_active_tab_ == Tab::Settings) {
                    omni::common::DrawTechCard(mem, lay.s_card1, s_palette_, "APPEARANCE & THEME", s_fonts_.card, dpi);
                    omni::common::DrawTechCard(mem, lay.s_card2, s_palette_, "DEFAULTS FOR NEW HOSTS", s_fonts_.card, dpi);
                    omni::common::DrawTechCard(mem, lay.s_card3, s_palette_, "DEVELOPER & TELEMETRY OPTIONS", s_fonts_.card, dpi);
                } else {
                    omni::common::DrawTechCard(mem, lay.l_card1, s_palette_, "CONNECTION LOG", s_fonts_.card, dpi);
                    omni::common::DrawTechCard(mem, lay.l_card2, s_palette_, "LIVE DIAGNOSTIC LOGS", s_fonts_.card, dpi);
                }

                // Subtle bottom-right resize grip indicator when window is not maximized
                if (!IsZoomed(hwnd)) {
                    int g_off  = omni::common::ScaleDpi(8, dpi);
                    int g_step = omni::common::ScaleDpi(4, dpi);
                    int g_dot  = std::max(2, omni::common::ScaleDpi(2, dpi));
                    for (int g = 0; g < 3; ++g) {
                        for (int h_idx = 0; h_idx <= g; ++h_idx) {
                            int gx = rc_client.right - g_off - h_idx * g_step;
                            int gy = rc_client.bottom - g_off - (g - h_idx) * g_step;
                            RECT dot = { gx, gy, gx + g_dot, gy + g_dot };
                            omni::common::FillSolidRectColor(mem, dot, s_palette_.accent_dim);
                        }
                    }
                }

                BitBlt(hdc, 0, 0, rc_client.right, rc_client.bottom, mem, 0, 0, SRCCOPY);
                SelectObject(mem, old_bmp);
                DeleteObject(bmp);
                DeleteDC(mem);
                EndPaint(hwnd, &ps);
                return 0;
            }

            case WM_CTLCOLORSTATIC:
            case WM_CTLCOLORBTN:
            case WM_CTLCOLOREDIT:
            case WM_CTLCOLORLISTBOX: {
                LRESULT r = 0;
                if (omni::common::HandleThemedCtlColor(msg, wparam, lparam, s_brushes_, s_palette_, r)) {
                    return r;
                }
                break;
            }

            case WM_DRAWITEM: {
                const DRAWITEMSTRUCT* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
                int id = static_cast<int>(wparam);
                omni::common::ThemedBtnKind kind = omni::common::ThemedBtnKind::Secondary;
                if (id == IDC_NAV_HOSTS) {
                    kind = (s_active_tab_ == Tab::Hosts) ? omni::common::ThemedBtnKind::NavTabActive : omni::common::ThemedBtnKind::NavTabIdle;
                } else if (id == IDC_NAV_HOST_SRV) {
                    kind = (s_active_tab_ == Tab::HostServer) ? omni::common::ThemedBtnKind::NavTabActive : omni::common::ThemedBtnKind::NavTabIdle;
                } else if (id == IDC_NAV_SETTINGS) {
                    kind = (s_active_tab_ == Tab::Settings) ? omni::common::ThemedBtnKind::NavTabActive : omni::common::ThemedBtnKind::NavTabIdle;
                } else if (id == IDC_NAV_LOGS) {
                    kind = (s_active_tab_ == Tab::Logs) ? omni::common::ThemedBtnKind::NavTabActive : omni::common::ThemedBtnKind::NavTabIdle;
                } else if (id == IDC_BTN_CONNECT || id == IDC_BTN_SAVE_SET || id == IDC_BTN_SAVE_HOST || id == IDC_BTN_SAVE_DISPLAY_HOST || id == IDC_BTN_HOST_GEN_STR) {
                    kind = omni::common::ThemedBtnKind::Primary;
                } else if (id == IDC_BTN_HOST_TOGGLE) {
                    kind = s_host_running_cached_ ? omni::common::ThemedBtnKind::Danger : omni::common::ThemedBtnKind::Primary;
                } else if (id == IDC_BTN_DEL_HOST || id == IDC_BTN_HOST_CLOSE_SESSION || id == IDC_BTN_HOST_REMOVE_CLIENT) {
                    kind = omni::common::ThemedBtnKind::Danger;
                }
                HFONT f = (id == IDC_BTN_CONNECT || id == IDC_BTN_SAVE_SET) ? s_fonts_.title : s_fonts_.body;
                omni::common::DrawOwnerButton(dis, s_palette_, kind, f, dpi);
                return TRUE;
            }

            case WM_NOTIFY: {
                const NMHDR* nm = reinterpret_cast<const NMHDR*>(lparam);
                if (nm && nm->hwndFrom == s_lv_host_history_ && nm->code == LVN_ITEMCHANGED) {
                    UpdateHostClientButtonsState();
                }
                break;
            }

            case WM_SYSCOMMAND:
                if ((wparam & 0xFFF0) == SC_MINIMIZE && s_store_.app_settings.minimize_to_tray) {
                    HideLauncherToTray(hwnd);
                    return 0;
                }
                break;

            case WM_TRAY_NOTIFY:
                HandleTrayAction(hwnd);
                return 0;

            case WM_TIMER:
                if (s_tray_coord_ && s_tray_coord_->PollCloseAllRequested()) {
                    s_tray_coord_->SetHiddenIdleLauncher(false);
                    s_config_.accepted = false;
                    DestroyWindow(hwnd);
                    return 0;
                }
                if (s_tray_coord_ && s_tray_coord_->PollRestoreAllRequested()) {
                    s_tray_coord_->SetHiddenIdleLauncher(false);
                    if (s_tray_ && s_tray_coord_->OwnsTray()) {
                        s_tray_->EnsureCreated(false, "Omni Remote Desktop");
                    }
                    if (!IsWindowVisible(hwnd)) ShowWindow(hwnd, SW_SHOW);
                    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
                    SetForegroundWindow(hwnd);
                }
                if (s_tray_coord_ && s_tray_ && !s_tray_coord_->OwnsTray()) {
                    if (s_tray_coord_->TryAcquireTrayOwnership()) {
                        s_tray_->SetNotifyTarget(hwnd, WM_TRAY_NOTIFY);
                        s_tray_->EnsureCreated(false, IsWindowVisible(hwnd)
                            ? "Omni Remote Desktop"
                            : "Omni Remote Desktop (Click to Open)");
                        OMNI_LOG_INFO("Acquired single system tray icon ownership (launcher)");
                    }
                }
                if (HandleTrayAction(hwnd)) {
                    return 0;
                }
                if (++s_host_poll_ticks_ >= 4) {
                    s_host_poll_ticks_ = 0;
                    if (s_active_tab_ == Tab::HostServer) {
                        RefreshHostTab(false);
                    } else {
                        s_host_snap_ = omni::common::ReadHostRuntimeSnapshot();
                        if (s_active_tab_ == Tab::Logs) {
                            RefreshConnectionLogView(false);
                        }
                    }
                    bool host_active = s_host_snap_.agent_running || s_host_snap_.service_running;
                    int conn_cnt = (host_active && !s_host_snap_.connected_client.empty()) ? 1 : 0;
                    std::string def_disp = s_config_.host_custom_name.empty() ? s_config_.host_ip : s_config_.host_custom_name;
                    std::string side_sig = def_disp + "|" + GetLocalMachineDisplayIp() + "|" + std::to_string(conn_cnt);
                    if (side_sig != s_prev_side_sig_) {
                        s_prev_side_sig_ = std::move(side_sig);
                        DialogLayout lay = ComputeDialogLayout(cur_w, std::max(min_h_px, static_cast<int>(cur_rc.bottom)), dpi);
                        InvalidateRect(hwnd, &lay.side_card, FALSE);
                    }
                }
                if (s_clear_feedback_ticks_ > 0 && --s_clear_feedback_ticks_ == 0 && s_btn_clear_logs_) {
                    SetWindowTextA(s_btn_clear_logs_, "Clear Logs");
                }
                if (s_collect_feedback_ticks_ > 0 && --s_collect_feedback_ticks_ == 0) {
                    if (s_btn_collect_logs_) SetWindowTextA(s_btn_collect_logs_, "Collect Logs...");
                    if (s_btn_host_collect_logs_) SetWindowTextA(s_btn_host_collect_logs_, "Collect Logs...");
                }
                if (s_host_feedback_ticks_ > 0 && --s_host_feedback_ticks_ == 0 && s_lbl_host_action_msg_) {
                    SetWindowTextA(s_lbl_host_action_msg_, "");
                }
                if (s_host_client_feedback_ticks_ > 0 && --s_host_client_feedback_ticks_ == 0 && s_lbl_host_client_feedback_) {
                    SetWindowTextA(s_lbl_host_client_feedback_, "");
                }
                return 0;

            case WM_COMMAND: {
                int id = LOWORD(wparam);
                int code = HIWORD(wparam);

                if (id == IDC_NAV_HOSTS)         { SwitchTab(Tab::Hosts); return 0; }
                if (id == IDC_NAV_HOST_SRV)      { SwitchTab(Tab::HostServer); return 0; }
                if (id == IDC_NAV_SETTINGS)      { SwitchTab(Tab::Settings); return 0; }
                if (id == IDC_NAV_LOGS)          { SwitchTab(Tab::Logs); return 0; }

                if (id == IDC_SAVED_LIST && (code == LBN_SELCHANGE || code == LBN_DBLCLK)) {
                    int sel = static_cast<int>(SendMessageA(s_list_saved_, LB_GETCURSEL, 0, 0));
                    if (sel >= 0 && sel < static_cast<int>(s_store_.hosts.size())) {
                        const auto& p = s_store_.hosts[static_cast<size_t>(sel)];
                        s_selected_host_id_ = p.id;
                        s_creating_new_profile_ = false;
                        s_config_.conn_string_input.clear();
                        LoadHostIntoForm(p);
                        SyncTargetIdentityVisibility();
                        LayoutDialogControls(hwnd, cur_rc.right, cur_rc.bottom);
                        InvalidateRect(hwnd, nullptr, TRUE);
                    }
                } else if (id == IDC_EDIT_CONN_STR && code == EN_CHANGE) {
                    char cbuf[1024] = {};
                    GetWindowTextA(s_edit_conn_str_, cbuf, sizeof(cbuf));
                    s_config_.conn_string_input = omni::common::TrimConnStringToken(cbuf);
                    if (s_lbl_auth_tip_ && s_creating_new_profile_) {
                        if (s_config_.conn_string_input.rfind(omni::common::kConnStringPrefix, 0) == 0) {
                            SetWindowTextA(s_lbl_auth_tip_, "Connection String detected. Click 'Process Key' (or press Enter) to create and populate the new profile.");
                        } else {
                            SetWindowTextA(s_lbl_auth_tip_, "Paste a Connection String from the Host above and click 'Process Key' to create a new profile.");
                        }
                    }
                } else if (id == IDC_BTN_DECODE_STR) {
                    char cbuf[1024] = {};
                    if (s_edit_conn_str_) GetWindowTextA(s_edit_conn_str_, cbuf, sizeof(cbuf));
                    if (omni::common::TrimConnStringToken(cbuf).empty()) {
                        MessageBoxA(hwnd,
                                    "Paste a Connection String in the field above, then click 'Process Key'.",
                                    "Omni RD - Connection String Empty",
                                    MB_ICONINFORMATION | MB_OK);
                        if (s_edit_conn_str_) SetFocus(s_edit_conn_str_);
                    } else {
                        DecodeConnectionStringBox(hwnd, true, false);
                    }
                } else if (id == IDC_BTN_NEW_HOST) {
                    s_creating_new_profile_ = true;
                    s_selected_host_id_.clear();
                    s_config_.conn_string_input.clear();
                    auto fresh = omni::common::MakeDefaultProfileFromSettings(s_store_.app_settings);
                    fresh.host_ip.clear();
                    LoadHostIntoForm(fresh);
                    SendMessageA(s_list_saved_, LB_SETCURSEL, static_cast<WPARAM>(-1), 0);
                    SyncTargetIdentityVisibility();
                    LayoutDialogControls(hwnd, cur_rc.right, cur_rc.bottom);
                    InvalidateRect(hwnd, nullptr, TRUE);
                    if (s_edit_conn_str_) SetFocus(s_edit_conn_str_);
                    if (s_lbl_auth_tip_) {
                        SetWindowTextA(s_lbl_auth_tip_, "Paste a Connection String from the Host above and click 'Process Key' to create a new profile.");
                    }
                } else if (id == IDC_BTN_SAVE_HOST || id == IDC_BTN_SAVE_DISPLAY_HOST) {
                    if (s_creating_new_profile_) {
                        MessageBoxA(hwnd,
                                    "Paste a Connection String and click 'Process Key' first to create this profile.",
                                    "Omni RD - Process Key First",
                                    MB_ICONINFORMATION | MB_OK);
                        if (s_edit_conn_str_) SetFocus(s_edit_conn_str_);
                    } else {
                        SaveCurrentHostProfileFromForm(false);
                    }
                } else if (id == IDC_BTN_DEF_HOST) {
                    int sel = static_cast<int>(SendMessageA(s_list_saved_, LB_GETCURSEL, 0, 0));
                    if (sel >= 0 && sel < static_cast<int>(s_store_.hosts.size())) {
                        std::string hid = s_store_.hosts[static_cast<size_t>(sel)].id;
                        omni::common::SetDefaultHostProfile(s_store_.hosts, hid);
                        omni::common::SaveClientProfilesToPath(s_store_, s_profiles_path_);
                        PopulateSavedHostsList();
                        SetWindowTextA(s_lbl_host_hint_, ("Default host set to '" + s_store_.hosts[static_cast<size_t>(sel)].custom_name + "'.").c_str());
                    }
                } else if (id == IDC_BTN_DEL_HOST) {
                    int sel = static_cast<int>(SendMessageA(s_list_saved_, LB_GETCURSEL, 0, 0));
                    if (sel >= 0 && sel < static_cast<int>(s_store_.hosts.size())) {
                        std::string removed_name = s_store_.hosts[static_cast<size_t>(sel)].custom_name;
                        omni::common::DeleteHostProfile(s_store_.hosts, s_store_.hosts[static_cast<size_t>(sel)].id);
                        omni::common::SaveClientProfilesToPath(s_store_, s_profiles_path_);
                        int next_def = omni::common::FindDefaultHostIndex(s_store_.hosts);
                        s_config_.conn_string_input.clear();
                        if (next_def >= 0) {
                            s_creating_new_profile_ = false;
                            s_selected_host_id_ = s_store_.hosts[static_cast<size_t>(next_def)].id;
                            LoadHostIntoForm(s_store_.hosts[static_cast<size_t>(next_def)]);
                        } else {
                            s_creating_new_profile_ = true;
                            s_selected_host_id_.clear();
                            auto fresh = omni::common::MakeDefaultProfileFromSettings(s_store_.app_settings);
                            fresh.host_ip.clear();
                            LoadHostIntoForm(fresh);
                        }
                        PopulateSavedHostsList();
                        SyncTargetIdentityVisibility();
                        LayoutDialogControls(hwnd, cur_rc.right, cur_rc.bottom);
                        InvalidateRect(hwnd, nullptr, TRUE);
                        SetWindowTextA(s_lbl_host_hint_, ("Deleted saved host '" + removed_name + "'.").c_str());
                    }
                } else if (id == IDC_RAD_MIRROR || id == IDC_RAD_RDP) {
                    bool rdp = (SendMessageA(s_rad_rdp_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    EnableWindow(s_edit_user_, rdp ? TRUE : FALSE);
                    EnableWindow(s_edit_pass_, rdp ? TRUE : FALSE);
                    OMNI_LOG_ACT("LauncherSessionMode: %s", rdp ? "RDP_LOGON" : "MIRROR");
                    if (rdp) SetFocus(s_edit_user_);
                } else if (id == IDC_RAD_THEME_SYS || id == IDC_RAD_THEME_DARK || id == IDC_RAD_THEME_LIGHT) {
                    auto next = omni::common::ThemePreference::System;
                    if (id == IDC_RAD_THEME_DARK) next = omni::common::ThemePreference::Dark;
                    else if (id == IDC_RAD_THEME_LIGHT) next = omni::common::ThemePreference::Light;
                    ApplyThemeAndRedraw(hwnd, next);
                    OMNI_LOG_ACT("SettingsThemeChanged: %s", omni::common::ThemePrefToString(next));
                } else if (id == IDC_CHK_CONSOLE) {
                    bool show = (SendMessageA(s_chk_console_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    DebugConsole::SetVisible(show);
                    OMNI_LOG_ACT("LauncherDebugConsole: %s", show ? "ON" : "OFF");
                } else if (id == IDC_CHK_ENH_LOG) {
                    bool enh = (SendMessageA(s_chk_enhanced_log_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    omni::common::Logger::Instance().SetEnhancedLogging(enh);
                    OMNI_LOG_ACT("LauncherEnhancedLog: %s", enh ? "ON" : "OFF");
                } else if (id == IDC_BTN_SAVE_SET) {
                    SaveAppSettingsFromUi();
                    if (s_lbl_set_status_) SetWindowTextA(s_lbl_set_status_, "Settings saved to profile.");
                    OMNI_LOG_ACT("LauncherSettingsSaved: theme=%s fps_hud=%d console=%d enh_log=%d",
                                  omni::common::ThemePrefToString(s_store_.app_settings.theme),
                                  s_store_.app_settings.show_fps_hud ? 1 : 0,
                                  s_store_.app_settings.show_debug_console ? 1 : 0,
                                  s_store_.app_settings.enhanced_logging ? 1 : 0);
                } else if (id == IDC_BTN_REFRESH_LOG) {
                    RefreshLogViewer();
                } else if (id == IDC_BTN_LOGS_DIR) {
                    OMNI_LOG_ACT("LauncherOpenLogsFolder");
                    omni::common::OpenLogsFolderInExplorer();
                } else if (id == IDC_BTN_COLLECT_LOGS || id == IDC_BTN_HOST_COLLECT_LOGS) {
                    HandleCollectLogsAction(hwnd);
                } else if (id == IDC_BTN_CLEAR_CONN_LOG) {
                    if (MessageBoxA(hwnd,
                                    "Clear all recorded Host incoming connection history from the Connection Log?",
                                    "Omni RD - Clear Connection Log",
                                    MB_YESNO | MB_ICONQUESTION) == IDYES) {
                        omni::common::ClearHostClientHistory();
                        OMNI_LOG_ACT("LauncherClearConnectionLog");
                        RefreshConnectionLogView(true);
                    }
                } else if (id == IDC_BTN_CLEAR_LOGS) {
                    omni::common::ClearAllLogs();
                    OMNI_LOG_ACT("LauncherClearLogs");
                    RefreshLogViewer();
                    if (s_btn_clear_logs_) {
                        SetWindowTextA(s_btn_clear_logs_, "Logs Cleared!");
                        s_clear_feedback_ticks_ = 6;
                    }
                } else if (id == IDC_BTN_HOST_TOGGLE) {
                    bool running = s_host_snap_.agent_running || s_host_snap_.service_running;
                    bool ok = running ? omni::common::StopHostEngineFromUi()
                                      : omni::common::StartHostEngineFromUi();
                    OMNI_LOG_ACT("HostTabToggle: action=%s ok=%d", running ? "STOP" : "START", ok ? 1 : 0);
                    if (s_lbl_host_action_msg_) {
                        SetWindowTextA(s_lbl_host_action_msg_, ok ? (running ? "Stopping..." : "Starting...") : "Start Failed");
                        s_host_feedback_ticks_ = 8;
                    }
                    RefreshHostTab(false);
                } else if (id == IDC_CHK_HOST_EXPIRY) {
                    if (s_cmb_host_expiry_) {
                        BOOL en = (SendMessageA(s_chk_host_expiry_, BM_GETCHECK, 0, 0) == BST_CHECKED) ? TRUE : FALSE;
                        EnableWindow(s_cmb_host_expiry_, en);
                    }
                } else if (id == IDC_CHK_HOST_PASSCODE) {
                    if (s_edit_host_passcode_) {
                        BOOL en = (SendMessageA(s_chk_host_passcode_, BM_GETCHECK, 0, 0) == BST_CHECKED) ? TRUE : FALSE;
                        EnableWindow(s_edit_host_passcode_, en);
                        if (en) SetFocus(s_edit_host_passcode_);
                        else SetWindowTextA(s_edit_host_passcode_, "");
                    }
                } else if (id == IDC_BTN_HOST_GEN_STR) {
                    omni::common::ConnectionStringOptions opts;
                    opts.host_name = s_host_snap_.hostname.empty() ? "Omni-Host" : s_host_snap_.hostname;
                    opts.host_ip   = GetLocalMachineDisplayIp();
                    opts.video_port = s_host_snap_.video_port ? static_cast<uint16_t>(s_host_snap_.video_port) : DEFAULT_VIDEO_UDP_PORT;
                    opts.input_port = s_host_snap_.input_port ? static_cast<uint16_t>(s_host_snap_.input_port) : DEFAULT_INPUT_UDP_PORT;
                    opts.one_time = (s_chk_host_onetime_ && SendMessageA(s_chk_host_onetime_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    bool use_exp = (s_chk_host_expiry_ && SendMessageA(s_chk_host_expiry_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    if (use_exp && s_cmb_host_expiry_) {
                        int max_idx = static_cast<int>(omni::common::kHostExpiryPresetCount) - 1;
                        int esel = std::clamp(static_cast<int>(SendMessageA(s_cmb_host_expiry_, CB_GETCURSEL, 0, 0)), 0, max_idx);
                        opts.ttl_seconds = omni::common::kHostExpiryPresets[esel].ttl_seconds;
                    } else {
                        opts.ttl_seconds = 0;
                    }
                    bool use_pass = (s_chk_host_passcode_ && SendMessageA(s_chk_host_passcode_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    if (use_pass && s_edit_host_passcode_) {
                        char pbuf[128] = {};
                        GetWindowTextA(s_edit_host_passcode_, pbuf, sizeof(pbuf));
                        opts.passcode = pbuf;
                        SecureZeroMemory(pbuf, sizeof(pbuf));
                        if (opts.passcode.empty()) {
                            MessageBoxA(hwnd, "Enter a passcode or uncheck 'Passcode' before generating.", "Omni RD - Passcode Required", MB_ICONWARNING | MB_OK);
                            SetFocus(s_edit_host_passcode_);
                            return 0;
                        }
                    }
                    std::string conn_str, summary, gen_err;
                    if (omni::common::CreateAndStoreHostInvite(opts, conn_str, summary, gen_err)) {
                        if (s_edit_host_conn_str_) SetWindowTextA(s_edit_host_conn_str_, conn_str.c_str());
                        if (s_lbl_host_invite_info_) SetWindowTextA(s_lbl_host_invite_info_, ("Active Invite: " + summary + " (" + opts.host_ip + ")").c_str());
                        if (s_lbl_host_action_msg_) {
                            SetWindowTextA(s_lbl_host_action_msg_, "Generated!");
                            s_host_feedback_ticks_ = 8;
                        }
                        OMNI_LOG_ACT("HostGeneratedConnString: %s", summary.c_str());
                    } else {
                        MessageBoxA(hwnd, gen_err.c_str(), "Omni RD - Connection String Error", MB_ICONERROR | MB_OK);
                    }
                } else if (id == IDC_BTN_HOST_COPY_STR) {
                    char clip[1024] = {};
                    if (s_edit_host_conn_str_) GetWindowTextA(s_edit_host_conn_str_, clip, sizeof(clip));
                    if (clip[0] != '\0' && OpenClipboard(hwnd)) {
                        EmptyClipboard();
                        size_t len = std::strlen(clip);
                        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, len + 1);
                        if (hMem) {
                            void* ptr = GlobalLock(hMem);
                            if (ptr) {
                                std::memcpy(ptr, clip, len + 1);
                                GlobalUnlock(hMem);
                            }
                            SetClipboardData(CF_TEXT, hMem);
                        }
                        CloseClipboard();
                        if (s_lbl_host_action_msg_) {
                            SetWindowTextA(s_lbl_host_action_msg_, "Copied!");
                            s_host_feedback_ticks_ = 8;
                        }
                    } else if (clip[0] == '\0' && s_lbl_host_action_msg_) {
                        SetWindowTextA(s_lbl_host_action_msg_, "Generate first");
                        s_host_feedback_ticks_ = 8;
                    }
                } else if (id == IDC_BTN_HOST_CLOSE_SESSION) {
                    int sel = s_lv_host_history_ ? ListView_GetNextItem(s_lv_host_history_, -1, LVNI_SELECTED) : -1;
                    if (sel >= 0 && sel < static_cast<int>(s_host_clients_.size())) {
                        const auto& c = s_host_clients_[static_cast<size_t>(sel)];
                        std::string cname = c.client_name.empty() ? c.client_ip : c.client_name;
                        omni::common::SignalHostDisconnectFromUi(c.client_id, false);
                        OMNI_LOG_ACT("HostTabCloseSession: client_id=%s name=%s", c.client_id.c_str(), c.client_name.c_str());
                        if (s_lbl_host_client_feedback_) {
                            std::string close_msg = "Closing session for '" + cname + "'...";
                            SetWindowTextA(s_lbl_host_client_feedback_, close_msg.c_str());
                            s_host_client_feedback_ticks_ = 12;
                        }
                        if (s_lbl_host_action_msg_) {
                            SetWindowTextA(s_lbl_host_action_msg_, "Closing session...");
                            s_host_feedback_ticks_ = 8;
                        }
                    }
                } else if (id == IDC_BTN_HOST_REMOVE_CLIENT) {
                    int sel = s_lv_host_history_ ? ListView_GetNextItem(s_lv_host_history_, -1, LVNI_SELECTED) : -1;
                    if (sel >= 0 && sel < static_cast<int>(s_host_clients_.size())) {
                        auto c = s_host_clients_[static_cast<size_t>(sel)];
                        std::string cname = c.client_name.empty() ? c.client_ip : c.client_name;
                        std::string confirm = "Reject and remove trusted client '" + cname +
                                              "'?\n\nAny active session will be closed immediately, and a new Connection String will be required to reconnect.";
                        if (MessageBoxA(hwnd, confirm.c_str(), "Omni RD - Reject / Remove Client", MB_YESNO | MB_ICONWARNING) == IDYES) {
                            bool local_ok = omni::common::RejectAndRemoveTrustedClient(omni::common::GetDefaultHostTrustPath(), c.client_id);
                            omni::common::SignalHostDisconnectFromUi(c.client_id, true);
                            OMNI_LOG_ACT("HostTabRejectRemoveClient: client_id=%s name=%s local_ok=%d",
                                          c.client_id.c_str(), c.client_name.c_str(), local_ok ? 1 : 0);
                            if (!local_ok) {
                                // Give elevated Host service a moment to process the IPC revocation & persist trust store.
                                for (int attempt = 0; attempt < 6; ++attempt) {
                                    Sleep(80);
                                    auto check_store = omni::common::LoadHostTrustStore();
                                    bool still_there = false;
                                    for (const auto& rec : check_store.clients) {
                                        if (_stricmp(rec.client_id.c_str(), c.client_id.c_str()) == 0) {
                                            still_there = true;
                                            break;
                                        }
                                    }
                                    if (!still_there) {
                                        local_ok = true;
                                        break;
                                    }
                                }
                            }
                            s_last_hist_sig_.clear();
                            RefreshHostTab(false);
                            std::string fb = local_ok
                                ? ("Removed '" + cname + "' from trusted clients.")
                                : ("Removal requested for '" + cname + "' (start Host or run elevated if locked).");
                            if (s_lbl_host_client_feedback_) {
                                SetWindowTextA(s_lbl_host_client_feedback_, fb.c_str());
                                s_host_client_feedback_ticks_ = 14;
                            }
                            if (s_lbl_host_action_msg_) {
                                SetWindowTextA(s_lbl_host_action_msg_, local_ok ? "Client Removed" : "Remove Pending");
                                s_host_feedback_ticks_ = 8;
                            }
                        }
                    }
                } else if (id == IDC_CHK_HOST_STARTUP || id == IDC_CHK_HOST_CONSOLE || id == IDC_CHK_HOST_VERBOSE) {
                    bool startup = (SendMessageA(s_chk_host_startup_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    bool console = (SendMessageA(s_chk_host_console_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    bool verbose = (SendMessageA(s_chk_host_verbose_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    omni::common::WriteHostOptionFlags(console, verbose, startup ? 1 : 0);
                    OMNI_LOG_ACT("HostTabOptions: startup=%d console=%d verbose=%d",
                                  startup ? 1 : 0, console ? 1 : 0, verbose ? 1 : 0);
                    if (s_lbl_host_action_msg_) {
                        SetWindowTextA(s_lbl_host_action_msg_, "Saved!");
                        s_host_feedback_ticks_ = 6;
                    }
                } else if (id == IDC_BTN_HOST_OPEN_LOG) {
                    std::string hlog = omni::common::GetLogsDirectory() + "\\omni_host.log";
                    if (GetFileAttributesA(hlog.c_str()) != INVALID_FILE_ATTRIBUTES) {
                        ShellExecuteA(hwnd, "open", hlog.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    } else {
                        omni::common::OpenLogsFolderInExplorer();
                    }
                } else if (id == IDC_BTN_HOST_REFRESH) {
                    s_last_hist_sig_.clear();
                    RefreshHostTab(true);
                    if (s_lbl_host_action_msg_) {
                        SetWindowTextA(s_lbl_host_action_msg_, "Refreshed");
                        s_host_feedback_ticks_ = 6;
                    }
                } else if (id == IDC_BTN_CANCEL || id == IDC_BTN_HOST_CLOSE) {
                    OMNI_LOG_ACT("LauncherCloseOrMinimizeFromButton");
                    HandleLauncherCloseOrCancel(hwnd);
                } else if (id == IDC_BTN_LOCAL_RES) {
                    ShowLocalResourcesModal(hwnd);
                } else if (id == IDC_CHK_MIN_TRAY) {
                    bool min_tray = (SendMessageA(s_chk_min_tray_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    s_store_.app_settings.minimize_to_tray = min_tray;
                    s_config_.minimize_to_tray = min_tray;
                } else if (id == IDC_BTN_CONNECT) {
                    if (s_creating_new_profile_ && s_edit_conn_str_) {
                        char cbuf[1024] = {};
                        GetWindowTextA(s_edit_conn_str_, cbuf, sizeof(cbuf));
                        std::string raw_cs = omni::common::TrimConnStringToken(cbuf);
                        s_config_.conn_string_input = raw_cs;
                        if (raw_cs.empty()) {
                            MessageBoxA(hwnd,
                                        "Paste a Connection String from the Host and click 'Process Key' first.",
                                        "Omni RD - Connection String Required",
                                        MB_ICONWARNING | MB_OK);
                            SetFocus(s_edit_conn_str_);
                            return 0;
                        }
                        if (raw_cs != s_decoded_conn_str_raw_) {
                            if (!DecodeConnectionStringBox(hwnd, true, false)) {
                                return 0;
                            }
                            // Profile is now created & populated; let user enter AD username if blank
                            char ubuf[128] = {};
                            if (s_edit_user_) GetWindowTextA(s_edit_user_, ubuf, sizeof(ubuf));
                            if (ubuf[0] == '\0') {
                                return 0;
                            }
                        }
                    }

                    if (s_cur_invite_id_.empty() && s_cur_trust_token_.empty()) {
                        MessageBoxA(hwnd,
                                    "This profile needs a new Connection String before connecting.\nClick '+ New' above and paste a fresh Connection String generated on the Host.",
                                    "Omni RD - Connection String Required",
                                    MB_ICONWARNING | MB_OK);
                        if (s_btn_new_host_) SetFocus(s_btn_new_host_);
                        return 0;
                    }

                    auto p = ReadHostFromForm();
                    std::string resolved_password;
                    if (s_pass_is_saved_mask_ && !s_saved_pass_dpapi_hex_.empty()) {
                        omni::common::DpapiDecryptSecretFromHex(s_saved_pass_dpapi_hex_, resolved_password);
                    } else {
                        char pass_buf[256] = {};
                        GetWindowTextA(s_edit_pass_, pass_buf, sizeof(pass_buf));
                        if (std::strcmp(pass_buf, kSavedPassMask) != 0) {
                            resolved_password = pass_buf;
                        }
                        SecureZeroMemory(pass_buf, sizeof(pass_buf));
                    }

                    if (p.rdp_user_logon && p.win_username.empty()) {
                        SecureZeroMemory(resolved_password.data(), resolved_password.size());
                        MessageBoxA(hwnd,
                                    "Please enter a Windows or Active Directory username for Windows Logon.",
                                    "Omni RD - Windows Logon Required",
                                    MB_ICONWARNING | MB_OK);
                        SetFocus(s_edit_user_);
                        return 0;
                    }

                    // Apply app-level developer settings + selected host settings
                    SaveAppSettingsFromUi();
                    if (!s_selected_host_id_.empty() &&
                        omni::common::FindHostIndexById(s_store_.hosts, s_selected_host_id_) >= 0) {
                        omni::common::UpsertHostProfile(s_store_.hosts, p);
                        omni::common::SaveClientProfilesToPath(s_store_, s_profiles_path_);
                    }
                    ApplyProfileToConfig(p, s_config_);
                    s_config_.invite_id = s_cur_invite_id_;
                    s_config_.invite_secret = s_cur_invite_secret_;
                    s_config_.key_one_time = s_cur_key_one_time_;
                    s_config_.key_expires_epoch = s_cur_key_expires_epoch_;
                    if (!s_cur_trust_token_.empty()) {
                        s_config_.trust_token = s_cur_trust_token_;
                    }
                    if (s_cur_invite_vport_ > 0) s_config_.video_port = s_cur_invite_vport_;
                    if (s_cur_invite_iport_ > 0) s_config_.input_port = s_cur_invite_iport_;
                    s_config_.win_password = resolved_password;
                    if (!resolved_password.empty()) {
                        SecureZeroMemory(resolved_password.data(), resolved_password.size());
                    }
                    OMNI_LOG_ACT("LauncherConnect: name=%s host=%s monitors=%d res=%dx%d match_native=%s fullscreen=%s borderless=%s mic=%s webcam=%s hud=%s console=%s enhanced_log=%s mode=%s",
                                  s_config_.host_custom_name.c_str(),
                                  s_config_.host_ip.c_str(), s_config_.num_monitors,
                                  s_config_.win_width, s_config_.win_height,
                                  s_config_.match_host_native ? "ON" : "OFF",
                                  s_config_.start_fullscreen ? "ON" : "OFF",
                                  s_config_.borderless ? "ON" : "OFF",
                                  s_config_.enable_mic ? "ON" : "OFF",
                                  s_config_.enable_webcam ? "ON" : "OFF",
                                  s_config_.show_fps_hud ? "ON" : "OFF",
                                  s_config_.show_debug_console ? "ON" : "OFF",
                                  s_config_.enhanced_logging ? "ON" : "OFF",
                                  s_config_.rdp_user_logon ? "RDP_LOGON" : "MIRROR");
                    s_config_.accepted = true;
                    DestroyWindow(hwnd);
                }
                return 0;
            }

            case WM_CLOSE:
                OMNI_LOG_ACT("LauncherCloseRequested");
                HandleLauncherCloseOrCancel(hwnd);
                return 0;

            case WM_DESTROY:
                if (s_tray_coord_) s_tray_coord_->SetHiddenIdleLauncher(false);
                if (s_tray_) s_tray_->SetNotifyTarget(nullptr, 0);
                s_tab_hosts_ctrls_.clear();
                s_tab_host_srv_ctrls_.clear();
                s_tab_settings_ctrls_.clear();
                s_tab_logs_ctrls_.clear();
                s_brushes_.Release();
                s_fonts_.Release();
                PostQuitMessage(0);
                return 0;
        }
        return DefWindowProcA(hwnd, msg, wparam, lparam);
    }

    static inline ClientConnectionConfig s_config_{};
    static inline omni::common::ClientProfileStore s_store_{};
    static inline std::string s_profiles_path_;
    static inline std::string s_selected_host_id_;
    static inline bool        s_creating_new_profile_ = false;
    static inline omni::common::ThemePreference s_theme_pref_ = omni::common::ThemePreference::System;
    static inline omni::common::ThemePalette s_palette_{};
    static inline omni::common::ThemedBrushSet s_brushes_{};
    static inline omni::common::TopBarBtn s_hovered_top_ = omni::common::TopBarBtn::None;
    static inline Tab s_active_tab_ = Tab::Hosts;
    static inline HWND s_hwnd_ = nullptr;
    static inline int s_win_w_ = kMinWinW;
    static inline int s_win_h_ = kMinWinH;

    static inline std::vector<HWND> s_tab_hosts_ctrls_;
    static inline std::vector<HWND> s_tab_host_srv_ctrls_;
    static inline std::vector<HWND> s_tab_settings_ctrls_;
    static inline std::vector<HWND> s_tab_logs_ctrls_;

    static inline HWND s_btn_nav_hosts_    = nullptr;
    static inline HWND s_btn_nav_host_srv_ = nullptr;
    static inline HWND s_btn_nav_settings_ = nullptr;
    static inline HWND s_btn_nav_logs_     = nullptr;

    static inline HWND s_list_saved_ = nullptr;
    static inline HWND s_btn_new_host_ = nullptr;
    static inline HWND s_btn_save_host_ = nullptr;
    static inline HWND s_btn_save_display_host_ = nullptr;
    static inline HWND s_btn_def_host_ = nullptr;
    static inline HWND s_btn_del_host_ = nullptr;
    static inline HWND s_lbl_conn_str_ = nullptr;
    static inline HWND s_edit_conn_str_ = nullptr;
    static inline HWND s_btn_decode_str_ = nullptr;
    static inline HWND s_lbl_name_ = nullptr;
    static inline HWND s_edit_name_ = nullptr;
    static inline HWND s_lbl_ip_ = nullptr;
    static inline HWND s_edit_ip_ = nullptr;
    static inline HWND s_lbl_trust_badge_ = nullptr;
    static inline std::string s_decoded_conn_str_raw_;
    static inline std::string s_cur_invite_id_;
    static inline std::string s_cur_invite_secret_;
    static inline uint16_t    s_cur_invite_vport_ = DEFAULT_VIDEO_UDP_PORT;
    static inline uint16_t    s_cur_invite_iport_ = DEFAULT_INPUT_UDP_PORT;
    static inline bool        s_cur_key_one_time_ = false;
    static inline int64_t     s_cur_key_expires_epoch_ = 0;
    static inline std::string s_cur_trust_token_;
    static inline HWND s_rad_mirror_ = nullptr;
    static inline HWND s_rad_rdp_ = nullptr;
    static inline HWND s_lbl_user_ = nullptr;
    static inline HWND s_edit_user_ = nullptr;
    static inline HWND s_lbl_pass_ = nullptr;
    static inline HWND s_edit_pass_ = nullptr;
    static inline std::string s_saved_pass_dpapi_hex_;
    static inline bool s_pass_is_saved_mask_ = false;
    static inline HWND s_lbl_auth_tip_ = nullptr;
    static inline HWND s_lbl_mons_ = nullptr;
    static inline HWND s_cmb_mons_ = nullptr;
    static inline HWND s_lbl_res_ = nullptr;
    static inline HWND s_cmb_res_ = nullptr;
    static inline HWND s_chk_border_ = nullptr;
    static inline HWND s_btn_local_res_ = nullptr;
    static inline HWND s_lbl_host_hint_ = nullptr;
    static inline bool s_cur_enable_mic_ = true;
    static inline bool s_cur_enable_webcam_ = true;
    static inline bool s_cur_enable_host_audio_ = true;
    static inline int  s_cur_win_key_mode_ = 0;
    static inline bool s_cur_enable_clipboard_ = true;
    static inline bool s_cur_enable_printers_ = true;
    static inline bool s_cur_enable_drives_ = false;
    static inline std::string s_cur_shared_drives_ = "*";
    static inline std::string s_cur_preferred_webcam_;
    static inline bool s_cur_enable_gamepad_ = true;
    static inline HWND s_btn_connect_ = nullptr;
    static inline HWND s_btn_cancel_ = nullptr;

    static inline HWND s_rad_theme_sys_ = nullptr;
    static inline HWND s_rad_theme_dark_ = nullptr;
    static inline HWND s_rad_theme_light_ = nullptr;
    static inline HWND s_lbl_theme_hint_ = nullptr;
    static inline HWND s_cmb_def_mons_ = nullptr;
    static inline HWND s_cmb_def_res_ = nullptr;
    static inline HWND s_chk_def_border_ = nullptr;
    static inline HWND s_chk_def_mic_ = nullptr;
    static inline HWND s_chk_def_webcam_ = nullptr;
    static inline HWND s_chk_fps_ = nullptr;
    static inline HWND s_chk_console_ = nullptr;
    static inline HWND s_chk_enhanced_log_ = nullptr;
    static inline HWND s_chk_min_tray_ = nullptr;
    static inline omni::common::ClientTrayCoordinator* s_tray_coord_ = nullptr;
    static inline omni::common::ClientTrayController* s_tray_ = nullptr;
    static inline HWND s_lbl_set_status_ = nullptr;
    static inline HWND s_btn_save_set_ = nullptr;

    static inline HWND s_lv_conn_log_ = nullptr;
    static inline HWND s_lbl_conn_log_summary_ = nullptr;
    static inline HWND s_btn_clear_conn_log_ = nullptr;
    static inline std::string s_last_conn_log_sig_;
    static inline HWND s_lbl_log_path_ = nullptr;
    static inline HWND s_edit_log_view_ = nullptr;
    static void HandleCollectLogsAction(HWND hwnd) {
        std::string initial_dir = omni::common::GetUserDownloadsDirectory();
        std::string chosen_dir;
        if (!omni::common::PickDirectoryWithModernDialog(
                hwnd, initial_dir, "Select Folder to Save Omni RD Logs ZIP", chosen_dir)) {
            return;
        }
        std::string zip_path;
        size_t file_count = 0;
        std::string err;
        bool ok = omni::common::CollectAndZipAllLogs(chosen_dir, zip_path, file_count, err);
        if (ok) {
            OMNI_LOG_ACT("LauncherCollectLogs: files=%zu zip='%s'", file_count, zip_path.c_str());
            if (s_btn_collect_logs_) SetWindowTextA(s_btn_collect_logs_, "Logs Saved!");
            if (s_btn_host_collect_logs_) SetWindowTextA(s_btn_host_collect_logs_, "Logs Saved!");
            s_collect_feedback_ticks_ = 6;
            if (s_lbl_host_action_msg_) {
                SetWindowTextA(s_lbl_host_action_msg_, "Logs Zipped!");
                s_host_feedback_ticks_ = 6;
            }
            std::string msg = "Collected " + std::to_string(file_count) + " diagnostic file(s) into:\n\n" +
                              zip_path + "\n\nOpen the destination folder now?";
            if (MessageBoxA(hwnd, msg.c_str(), "Omni RD - Logs Collected", MB_YESNO | MB_ICONINFORMATION) == IDYES) {
                std::string sel_arg = "/select,\"" + zip_path + "\"";
                ShellExecuteA(hwnd, "open", "explorer.exe", sel_arg.c_str(), nullptr, SW_SHOWNORMAL);
            }
        } else {
            OMNI_LOG_WARN("LauncherCollectLogs failed: %s", err.c_str());
            std::string msg = "Could not collect Omni RD logs:\n\n" + err;
            MessageBoxA(hwnd, msg.c_str(), "Omni RD - Collect Logs", MB_OK | MB_ICONWARNING);
        }
    }

    static inline HWND s_btn_refresh_log_ = nullptr;
    static inline HWND s_btn_logs_dir_ = nullptr;
    static inline HWND s_btn_collect_logs_ = nullptr;
    static inline HWND s_btn_clear_logs_ = nullptr;
    static inline int s_clear_feedback_ticks_ = 0;
    static inline int s_collect_feedback_ticks_ = 0;

    static inline HWND s_lbl_host_status_ = nullptr;
    static inline HWND s_lbl_host_ip_port_ = nullptr;
    static inline HWND s_lbl_host_displays_ = nullptr;
    static inline HWND s_lbl_host_telemetry_ = nullptr;
    static inline HWND s_lbl_host_invite_info_ = nullptr;
    static inline HWND s_lbl_host_action_msg_ = nullptr;
    static inline HWND s_btn_host_toggle_ = nullptr;
    static inline HWND s_chk_host_onetime_ = nullptr;
    static inline HWND s_chk_host_expiry_ = nullptr;
    static inline HWND s_cmb_host_expiry_ = nullptr;
    static inline HWND s_chk_host_passcode_ = nullptr;
    static inline HWND s_edit_host_passcode_ = nullptr;
    static inline HWND s_btn_host_gen_str_ = nullptr;
    static inline HWND s_edit_host_conn_str_ = nullptr;
    static inline HWND s_btn_host_copy_str_ = nullptr;
    static inline HWND s_chk_host_startup_ = nullptr;
    static inline HWND s_chk_host_console_ = nullptr;
    static inline HWND s_chk_host_verbose_ = nullptr;
    static inline HWND s_btn_host_open_log_ = nullptr;
    static inline HWND s_btn_host_collect_logs_ = nullptr;
    static inline HWND s_lv_host_history_ = nullptr;
    static inline HWND s_btn_host_close_session_ = nullptr;
    static inline HWND s_btn_host_remove_client_ = nullptr;
    static inline HWND s_lbl_host_client_feedback_ = nullptr;
    static inline HWND s_btn_host_refresh_ = nullptr;
    static inline HWND s_btn_host_close_ = nullptr;
    static inline std::vector<omni::common::TrustedClientRecord> s_host_clients_;
    static inline omni::common::HostRuntimeSnapshot s_host_snap_{};
    static inline std::vector<std::string> s_local_ips_cache_;
    static inline bool s_host_running_cached_ = false;
    static inline std::string s_last_hist_sig_;
    static inline std::string s_prev_side_sig_;
    static inline int s_host_poll_ticks_ = 0;
    static inline int s_host_feedback_ticks_ = 0;
    static inline int s_host_client_feedback_ticks_ = 0;

    struct FixedDipCtrl {
        HWND hwnd = nullptr;
        int x = 0, y = 0, w = 0, h = 0;
    };
    static inline int s_dpi_ = 96;
    static inline std::vector<FixedDipCtrl> s_fixed_dip_ctrls_;
    static inline omni::common::UiFontSet s_fonts_{};
};

} // namespace omni::client
