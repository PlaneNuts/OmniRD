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

namespace sonic::client {

struct ClientConnectionConfig {
    bool        accepted = false;
    std::string host_custom_name;
    std::string host_ip = "127.0.0.1";
    std::string access_code;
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
    bool        show_debug_console = false;
    bool        show_fps_hud = false;
    bool        enhanced_logging = false;
    bool        rdp_user_logon = false;
    std::string win_username;
    std::string win_password;
    int         initial_tab = 0; // 0=Connect, 1=Host, 2=Settings, 3=Logs
};

class ClientLauncherDialog {
public:
    static bool Show(ClientConnectionConfig& config,
                     sonic::common::ClientSingleInstanceGuard* single_instance = nullptr) {
        s_config_ = config;
        s_config_.accepted = false;
        s_single_instance_ = single_instance;
        s_hosts_.clear();
        switch (config.initial_tab) {
            case 1:  s_active_tab_ = Tab::HostServer; break;
            case 2:  s_active_tab_ = Tab::Settings;   break;
            case 3:  s_active_tab_ = Tab::Logs;       break;
            default: s_active_tab_ = Tab::Hosts;      break;
        }
        s_hovered_top_ = sonic::common::TopBarBtn::None;
        s_profiles_path_ = sonic::common::GetDefaultClientProfilesPath();
        s_store_ = sonic::common::LoadClientProfilesFromPath(s_profiles_path_);
        s_theme_pref_ = s_store_.app_settings.theme;
        s_palette_ = sonic::common::ResolveThemePalette(s_theme_pref_, sonic::common::DetectOsLightTheme());
        s_brushes_.Rebuild(s_palette_);

        // Apply saved app settings (unless overridden explicitly before Show)
        s_config_.show_fps_hud = s_store_.app_settings.show_fps_hud;
        s_config_.show_debug_console = s_store_.app_settings.show_debug_console;
        s_config_.enhanced_logging = s_store_.app_settings.enhanced_logging;
        s_config_.minimize_to_tray = s_store_.app_settings.minimize_to_tray;
        DebugConsole::SetVisible(s_config_.show_debug_console);
        sonic::common::Logger::Instance().SetEnhancedLogging(s_config_.enhanced_logging);

        int def_idx = sonic::common::FindDefaultHostIndex(s_store_.hosts);
        if (def_idx >= 0) {
            s_selected_host_id_ = s_store_.hosts[static_cast<size_t>(def_idx)].id;
            ApplyProfileToConfig(s_store_.hosts[static_cast<size_t>(def_idx)], s_config_);
        } else {
            s_selected_host_id_.clear();
            auto def_p = sonic::common::MakeDefaultProfileFromSettings(s_store_.app_settings);
            def_p.host_ip = s_config_.host_ip;
            ApplyProfileToConfig(def_p, s_config_);
        }

        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);

        s_local_ips_cache_ = QueryLocalIpv4Addresses();
        s_host_snap_ = sonic::common::ReadHostRuntimeSnapshot();
        s_prev_side_sig_.clear();

        s_disc_sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s_disc_sock_ != INVALID_SOCKET) {
            BOOL opt = TRUE;
            setsockopt(s_disc_sock_, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&opt), sizeof(opt));
            setsockopt(s_disc_sock_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));

            u_long non_blocking = 1;
            ioctlsocket(s_disc_sock_, FIONBIO, &non_blocking);

            sockaddr_in bind_addr = {};
            bind_addr.sin_family = AF_INET;
            bind_addr.sin_addr.s_addr = INADDR_ANY;
            bind_addr.sin_port = htons(DEFAULT_DISCOVERY_UDP_PORT);
            bind(s_disc_sock_, reinterpret_cast<const sockaddr*>(&bind_addr), sizeof(bind_addr));
        }

        INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_STANDARD_CLASSES | ICC_LISTVIEW_CLASSES };
        InitCommonControlsEx(&icc);

        WNDCLASSEXA wc = { sizeof(wc) };
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = DialogWndProc;
        wc.hInstance = GetModuleHandleA(nullptr);
        wc.hIcon = LoadIconA(wc.hInstance, MAKEINTRESOURCEA(1));
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = "SonicVDClientLauncherV2";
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
        s_dpi_ = sonic::common::GetPointMonitorDpi(cursor_pt);
        int min_w_px = sonic::common::ScaleDpi(kMinWinW, s_dpi_);
        int min_h_px = sonic::common::ScaleDpi(kMinWinH, s_dpi_);
        int work_w = std::max(min_w_px, static_cast<int>(work_rc.right - work_rc.left));
        int work_h = std::max(min_h_px, static_cast<int>(work_rc.bottom - work_rc.top));
        int saved_dip_w = kMinWinW;
        int saved_dip_h = kMinWinH;
        LoadSavedWindowSize(saved_dip_w, saved_dip_h);
        int init_w = std::clamp(sonic::common::ScaleDpi(saved_dip_w, s_dpi_), min_w_px, work_w);
        int init_h = std::clamp(sonic::common::ScaleDpi(saved_dip_h, s_dpi_), min_h_px, work_h);
        s_win_w_ = init_w;
        s_win_h_ = init_h;

        int pos_x = work_rc.left + std::max(0, (work_w - init_w) / 2);
        int pos_y = work_rc.top  + std::max(0, (work_h - init_h) / 2);

        HWND hwnd = CreateWindowExA(
            WS_EX_APPWINDOW,
            wc.lpszClassName,
            "Sonic_VD v" SONIC_VD_VERSION_STR,
            WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU,
            pos_x, pos_y, init_w, init_h,
            nullptr, nullptr, wc.hInstance, nullptr);

        s_hwnd_ = hwnd;
        sonic::common::ApplyModernWindowChrome(hwnd, s_palette_, sonic::common::ScaleDpi(14, s_dpi_), true);
        sonic::common::ApplyControlThemeRecursive(hwnd, s_palette_.is_dark);

        ShowWindow(hwnd, SW_SHOW);
        UpdateWindow(hwnd);

        SendDiscoveryProbe();
        SetTimer(hwnd, 1, 250, nullptr);

        MSG msg;
        while (GetMessageA(&msg, nullptr, 0, 0) > 0) {
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_TAB && s_active_tab_ == Tab::Hosts) {
                if (HandleHostsTabOrder(msg.hwnd)) continue;
            }
            if (!IsDialogMessageA(hwnd, &msg)) {
                TranslateMessage(&msg);
                DispatchMessageA(&msg);
            }
        }

        if (s_disc_sock_ != INVALID_SOCKET) {
            closesocket(s_disc_sock_);
            s_disc_sock_ = INVALID_SOCKET;
        }
        s_tray_.Destroy();
        s_hwnd_ = nullptr;
        config = s_config_;
        return s_config_.accepted;
    }

    static constexpr int kMinWinW   = 860;
    static constexpr int kMinWinH   = 680;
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
        RECT h_card1l{}, h_card1r{}, h_card2{}, h_card3{};
        RECT hs_card1{}, hs_card2{}, hs_card3{};
        RECT s_card1{}, s_card2{}, s_card3{};
        RECT l_card1{};
    };

    static DialogLayout ComputeDialogLayout(int cw, int ch, int dpi = 96) {
        auto s = [&](int dip) { return sonic::common::ScaleDpi(dip, dpi); };
        DialogLayout lay;
        lay.dpi = (dpi > 0) ? dpi : 96;
        lay.cw = std::max(s(kMinWinW), cw);
        lay.ch = std::max(s(kMinWinH), ch);
        lay.cw_dip = std::max(kMinWinW, sonic::common::UnscaleDpi(lay.cw, lay.dpi));
        lay.ch_dip = std::max(kMinWinH, sonic::common::UnscaleDpi(lay.ch, lay.dpi));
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

        int left_w = (lay.main_w - s(10) + 1) / 2;
        int card1_b = s(204 + lay.dh);
        lay.h_card1l = { lay.main_x, s(56), lay.main_x + left_w, card1_b };
        lay.h_card1r = { lay.main_x + left_w + s(10), s(56), lay.main_r, card1_b };
        lay.h_card2  = { lay.main_x, s(216 + lay.dh), lay.main_r, s(384 + lay.dh) };
        lay.h_card3  = { lay.main_x, s(396 + lay.dh), lay.main_r, s(584 + lay.dh) };

        lay.hs_card1 = { lay.main_x, s(56),  lay.main_r, s(214) };
        lay.hs_card2 = { lay.main_x, s(224), lay.main_r, s(338) };
        lay.hs_card3 = { lay.main_x, s(348), lay.main_r, lay.ch - s(88) };

        lay.s_card1  = { lay.main_x, s(56),  lay.main_r, s(224) };
        lay.s_card2  = { lay.main_x, s(238), lay.main_r, s(404) };
        lay.s_card3  = { lay.main_x, s(418), lay.main_r, lay.ch - s(96) };

        lay.l_card1  = { lay.main_x, s(56),  lay.main_r, lay.ch - s(96) };
        return lay;
    }

private:
    enum class Tab { Hosts = 0, HostServer = 1, Settings = 2, Logs = 3 };

    static void LoadSavedWindowSize(int& w, int& h) {
        HKEY hk = nullptr;
        if (RegOpenKeyExA(HKEY_CURRENT_USER, "Software\\Sonic_VD", 0, KEY_READ, &hk) == ERROR_SUCCESS) {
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
        if (RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\Sonic_VD", 0, nullptr, 0, KEY_WRITE, nullptr, &hk, nullptr) == ERROR_SUCCESS) {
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
    static constexpr int IDC_LAN_LIST        = 3102;
    static constexpr int IDC_BTN_NEW_HOST    = 3103;
    static constexpr int IDC_BTN_SAVE_HOST   = 3104;
    static constexpr int IDC_BTN_DEF_HOST    = 3105;
    static constexpr int IDC_BTN_DEL_HOST    = 3106;
    static constexpr int IDC_BTN_SCAN        = 3107;
    static constexpr int IDC_BTN_IMPORT_LAN  = 3108;
    static constexpr int IDC_EDIT_NAME       = 3109;
    static constexpr int IDC_EDIT_IP         = 3110;
    static constexpr int IDC_EDIT_PIN        = 3111;
    static constexpr int IDC_RAD_MIRROR      = 3112;
    static constexpr int IDC_RAD_RDP         = 3113;
    static constexpr int IDC_EDIT_USER       = 3114;
    static constexpr int IDC_EDIT_PASS       = 3115;
    static constexpr int IDC_CMB_MONS        = 3116;
    static constexpr int IDC_CMB_RES         = 3117;
    static constexpr int IDC_CHK_BORDER      = 3118;
    static constexpr int IDC_CHK_MIC         = 3119;
    static constexpr int IDC_CHK_WEBCAM      = 3120;
    static constexpr int IDC_BTN_CONNECT     = 3121;
    static constexpr int IDC_BTN_CANCEL      = 3122;
    static constexpr int IDC_BTN_LOCAL_RES   = 3123;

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
    static constexpr int IDC_EDIT_LOG_VIEW   = 3301;
    static constexpr int IDC_BTN_REFRESH_LOG = 3302;
    static constexpr int IDC_BTN_LOGS_DIR    = 3303;
    static constexpr int IDC_BTN_CLEAR_LOGS  = 3304;

    // Host Server Tab IDs
    static constexpr int IDC_LV_HOST_HISTORY     = 3401;
    static constexpr int IDC_BTN_HOST_TOGGLE     = 3402;
    static constexpr int IDC_BTN_HOST_DISCONN    = 3403;
    static constexpr int IDC_BTN_HOST_COPY_PIN   = 3404;
    static constexpr int IDC_CHK_HOST_STARTUP    = 3405;
    static constexpr int IDC_CHK_HOST_CONSOLE    = 3406;
    static constexpr int IDC_CHK_HOST_VERBOSE    = 3407;
    static constexpr int IDC_BTN_HOST_OPEN_LOG   = 3408;
    static constexpr int IDC_BTN_HOST_REFRESH    = 3409;
    static constexpr int IDC_BTN_HOST_CLEAR_HIST = 3410;
    static constexpr int IDC_BTN_HOST_CLOSE      = 3411;

    static void ApplyProfileToConfig(const sonic::common::SavedHostProfile& p, ClientConnectionConfig& cfg) {
        cfg.host_custom_name         = p.custom_name;
        cfg.host_ip                  = p.host_ip;
        cfg.video_port               = p.video_port > 0 ? p.video_port : DEFAULT_VIDEO_UDP_PORT;
        cfg.input_port               = p.input_port > 0 ? p.input_port : DEFAULT_INPUT_UDP_PORT;
        cfg.access_code              = p.access_code;
        cfg.rdp_user_logon           = p.rdp_user_logon;
        cfg.win_username             = p.win_username;
        cfg.win_password.clear();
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
        cfg.enable_ports             = p.enable_ports;
        cfg.enable_smart_card_webauthn = p.enable_smart_card_webauthn;
        cfg.usbip_bus_id             = p.usbip_bus_ids;
        cfg.enable_location          = p.enable_location;
    }

    static bool HandleHostsTabOrder(HWND msg_hwnd) {
        HWND focused = GetFocus();
        bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (focused == s_edit_user_ || msg_hwnd == s_edit_user_) {
            HWND target = shift ? s_edit_pin_ : s_edit_pass_;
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
            HWND target = shift ? s_edit_name_ : s_edit_pin_;
            SetFocus(target);
            SendMessageA(target, EM_SETSEL, 0, -1);
            return true;
        }
        if (focused == s_edit_pin_ || msg_hwnd == s_edit_pin_) {
            HWND target = shift ? s_edit_ip_
                                : ((SendMessageA(s_rad_rdp_, BM_GETCHECK, 0, 0) == BST_CHECKED) ? s_edit_user_ : s_cmb_mons_);
            SetFocus(target);
            if (target == s_edit_ip_ || target == s_edit_user_) SendMessageA(target, EM_SETSEL, 0, -1);
            return true;
        }
        return false;
    }

    static HWND AddLabel(HWND parent, const char* text, int x, int y, int w, int h,
                         int surface_kind = 1,
                         sonic::common::UiFontRole role = sonic::common::UiFontRole::Body) {
        HWND ctl = CreateWindowExA(0, "STATIC", text, WS_CHILD | WS_VISIBLE | SS_NOPREFIX,
                                   x, y, w, h, parent, nullptr, nullptr, nullptr);
        sonic::common::SetCtrlFont(ctl, s_fonts_, role);
        sonic::common::TagControlSurface(ctl, surface_kind);
        return ctl;
    }

    static HWND AddOwnerBtn(HWND parent, const char* text, int id, int x, int y, int w, int h,
                            sonic::common::UiFontRole role = sonic::common::UiFontRole::Body) {
        HWND ctl = CreateWindowExA(0, "BUTTON", text, WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP,
                                   x, y, w, h, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
        sonic::common::SetCtrlFont(ctl, s_fonts_, role);
        return ctl;
    }

    static void PopulatePresetCombo(HWND cmb, int sel_idx) {
        SendMessageA(cmb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("Match Host Native (1:1)"));
        SendMessageA(cmb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("Full Screen Borderless"));
        SendMessageA(cmb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("1366 x 768"));
        SendMessageA(cmb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("1280 x 720"));
        SendMessageA(cmb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("1600 x 900"));
        SendMessageA(cmb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("1920 x 1080"));
        SendMessageA(cmb, CB_SETCURSEL, std::clamp(sel_idx, 0, 5), 0);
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
            std::string online_tag;
            for (const auto& b : s_hosts_) {
                if (std::strcmp(b.host_ip, h.host_ip.c_str()) == 0) {
                    online_tag = " [ONLINE]";
                    break;
                }
            }
            char line[256];
            std::snprintf(line, sizeof(line), "%s%s (%s) | %d Mon%s",
                          h.is_default ? "* " : "",
                          h.custom_name.c_str(),
                          h.host_ip.c_str(),
                          h.num_monitors,
                          online_tag.c_str());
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
                if (wparam == '\r' || wparam == '\n' || wparam == '\t' || wparam == 0x1B) {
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
        std::string sum = "Active Resources: ";
        if (s_cur_enable_host_audio_) sum += "Audio+";
        if (s_chk_mic_ && SendMessageA(s_chk_mic_, BM_GETCHECK, 0, 0) == BST_CHECKED) sum += "Mic ";
        if (s_chk_webcam_ && SendMessageA(s_chk_webcam_, BM_GETCHECK, 0, 0) == BST_CHECKED) sum += "Cam ";
        if (s_cur_enable_gamepad_) sum += "Gamepad ";
        if (s_cur_enable_clipboard_) sum += "Clip ";
        if (s_cur_enable_printers_) sum += "Print ";
        if (s_cur_enable_drives_) sum += ("Drives(" + s_cur_shared_drives_ + ") ");
        if (s_cur_enable_ports_) sum += "COM ";
        if (s_cur_enable_sc_webauthn_) sum += "SecKey ";
        if (s_cur_enable_location_) sum += "Loc ";
        static const char* kWinKeys[] = { "WinKeys:Fullscreen", "WinKeys:Remote", "WinKeys:Local" };
        sum += "| ";
        sum += kWinKeys[std::clamp(s_cur_win_key_mode_, 0, 2)];
        SetWindowTextA(s_lbl_host_hint_, sum.c_str());
    }

    struct LocalResModalState {
        bool accepted = false;
        bool running = true;
        HWND parent = nullptr;
        HWND chk_audio = nullptr;
        HWND chk_mic = nullptr;
        HWND cmb_winkeys = nullptr;
        HWND chk_clip = nullptr;
        HWND chk_print = nullptr;
        HWND chk_drives = nullptr;
        HWND edit_drives = nullptr;
        HWND chk_cam = nullptr;
        HWND cmb_cam = nullptr;
        HWND chk_pad = nullptr;
        HWND chk_ports = nullptr;
        HWND chk_sc = nullptr;
        HWND edit_usbip = nullptr;
        HWND chk_loc = nullptr;
        std::vector<std::string> cam_names;
    };
    static inline LocalResModalState* s_res_modal_ = nullptr;

    static LRESULT CALLBACK LocalResModalProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        auto* st = s_res_modal_;
        switch (msg) {
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT: {
                PAINTSTRUCT ps;
                HDC hdc = BeginPaint(hwnd, &ps);
                RECT rc{};
                GetClientRect(hwnd, &rc);
                sonic::common::FillSolidRectColor(hdc, rc, s_palette_.bg_window);
                EndPaint(hwnd, &ps);
                return 0;
            }
            case WM_CTLCOLORSTATIC:
            case WM_CTLCOLORBTN:
            case WM_CTLCOLOREDIT: {
                LRESULT r = 0;
                if (sonic::common::HandleThemedCtlColor(msg, wparam, lparam, s_brushes_, s_palette_, r)) {
                    return r;
                }
                break;
            }
            case WM_DRAWITEM: {
                const DRAWITEMSTRUCT* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
                int id = static_cast<int>(wparam);
                sonic::common::ThemedBtnKind kind = (id == IDOK)
                    ? sonic::common::ThemedBtnKind::Primary
                    : sonic::common::ThemedBtnKind::Secondary;
                sonic::common::DrawOwnerButton(dis, s_palette_, kind, s_fonts_.body, s_dpi_);
                return TRUE;
            }
            case WM_COMMAND: {
                int id = LOWORD(wparam);
                if (id == IDOK && st) {
                    s_cur_enable_host_audio_ = (SendMessageA(st->chk_audio, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    bool mic_on = (SendMessageA(st->chk_mic, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    if (s_chk_mic_) SendMessageA(s_chk_mic_, BM_SETCHECK, mic_on ? BST_CHECKED : BST_UNCHECKED, 0);
                    s_cur_win_key_mode_ = std::clamp(static_cast<int>(SendMessageA(st->cmb_winkeys, CB_GETCURSEL, 0, 0)), 0, 2);
                    s_cur_enable_clipboard_ = (SendMessageA(st->chk_clip, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    s_cur_enable_printers_  = (SendMessageA(st->chk_print, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    s_cur_enable_drives_    = (SendMessageA(st->chk_drives, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    char dbuf[64] = {};
                    GetWindowTextA(st->edit_drives, dbuf, sizeof(dbuf));
                    s_cur_shared_drives_ = dbuf[0] ? std::string(dbuf) : "*";

                    bool cam_on = (SendMessageA(st->chk_cam, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    if (s_chk_webcam_) SendMessageA(s_chk_webcam_, BM_SETCHECK, cam_on ? BST_CHECKED : BST_UNCHECKED, 0);
                    int cam_sel = static_cast<int>(SendMessageA(st->cmb_cam, CB_GETCURSEL, 0, 0));
                    if (cam_sel <= 0 || cam_sel > static_cast<int>(st->cam_names.size())) {
                        s_cur_preferred_webcam_.clear();
                    } else {
                        s_cur_preferred_webcam_ = st->cam_names[static_cast<size_t>(cam_sel - 1)];
                    }

                    s_cur_enable_gamepad_     = (SendMessageA(st->chk_pad, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    s_cur_enable_ports_       = (SendMessageA(st->chk_ports, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    s_cur_enable_sc_webauthn_ = (SendMessageA(st->chk_sc, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    char ubuf[64] = {};
                    GetWindowTextA(st->edit_usbip, ubuf, sizeof(ubuf));
                    s_cur_usbip_bus_ids_ = ubuf;
                    s_cur_enable_location_ = (SendMessageA(st->chk_loc, BM_GETCHECK, 0, 0) == BST_CHECKED);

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
        wc.lpszClassName = "SonicVDLocalResourcesModal";
        RegisterClassExA(&wc);

        auto sc = [](int v) { return sonic::common::ScaleDpi(v, s_dpi_ > 0 ? s_dpi_ : 96); };
        int w = sc(560), h = sc(565);
        RECT prc{};
        GetWindowRect(parent, &prc);
        int px = prc.left + ((prc.right - prc.left) - w) / 2;
        int py = prc.top + ((prc.bottom - prc.top) - h) / 2;

        HWND dlg = CreateWindowExA(WS_EX_DLGMODALFRAME, wc.lpszClassName,
                                   "Local Resources & Devices (RDP Parity)",
                                   WS_POPUP | WS_CAPTION | WS_SYSMENU,
                                   px, py, w, h, parent, nullptr, wc.hInstance, nullptr);
        if (!dlg) {
            s_res_modal_ = nullptr;
            return;
        }
        sonic::common::ApplyModernWindowChrome(dlg, s_palette_, sc(8), true);

        auto add_lbl = [&](const char* txt, int x, int y, int cw, int ch, sonic::common::UiFontRole role = sonic::common::UiFontRole::Body) {
            HWND c = CreateWindowExA(0, "STATIC", txt, WS_CHILD | WS_VISIBLE | SS_NOPREFIX,
                                     sc(x), sc(y), sc(cw), sc(ch), dlg, nullptr, nullptr, nullptr);
            sonic::common::SetCtrlFont(c, s_fonts_, role);
            sonic::common::TagControlSurface(c, 0);
            return c;
        };
        auto add_chk = [&](const char* txt, bool checked, int x, int y, int cw, int ch, int id = 0) {
            HWND c = CreateWindowExA(0, "BUTTON", txt, WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX | WS_TABSTOP,
                                     sc(x), sc(y), sc(cw), sc(ch), dlg,
                                     reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
            sonic::common::SetCtrlFont(c, s_fonts_, sonic::common::UiFontRole::Body);
            sonic::common::TagControlSurface(c, 0);
            SendMessageA(c, BM_SETCHECK, checked ? BST_CHECKED : BST_UNCHECKED, 0);
            return c;
        };

        int y = 14;
        add_lbl("Remote Audio", 18, y, 220, 20, sonic::common::UiFontRole::Card);
        y += 24;
        st.chk_audio = add_chk("Play Host computer audio on this computer", s_cur_enable_host_audio_, 28, y, 480, 22);
        y += 26;
        bool cur_mic = s_chk_mic_ ? (SendMessageA(s_chk_mic_, BM_GETCHECK, 0, 0) == BST_CHECKED) : true;
        st.chk_mic = add_chk("Record from this computer's microphone (Mic Passthrough)", cur_mic, 28, y, 480, 22);

        y += 32;
        add_lbl("Keyboard - Apply Windows key combinations:", 18, y, 360, 20, sonic::common::UiFontRole::Card);
        y += 24;
        st.cmb_winkeys = CreateWindowExA(0, "COMBOBOX", nullptr, WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_TABSTOP,
                                         sc(28), sc(y), sc(480), sc(120), dlg, nullptr, nullptr, nullptr);
        sonic::common::SetCtrlFont(st.cmb_winkeys, s_fonts_, sonic::common::UiFontRole::Body);
        SendMessageA(st.cmb_winkeys, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("Only when using the full screen"));
        SendMessageA(st.cmb_winkeys, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("On the remote computer"));
        SendMessageA(st.cmb_winkeys, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("On this computer"));
        SendMessageA(st.cmb_winkeys, CB_SETCURSEL, std::clamp(s_cur_win_key_mode_, 0, 2), 0);

        y += 36;
        add_lbl("Local Devices and Resources", 18, y, 320, 20, sonic::common::UiFontRole::Card);
        y += 24;
        st.chk_clip = add_chk("Clipboard (Text, Images && Files)", s_cur_enable_clipboard_, 28, y, 250, 22);
        st.chk_print = add_chk("Printers (Silent PDF Redirection)", s_cur_enable_printers_, 290, y, 240, 22);

        y += 28;
        st.chk_drives = add_chk("Drives (WebDAV): Filter:", 28 ? s_cur_enable_drives_ : false, 28, y, 185, 22);
        st.edit_drives = CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT",
                                         s_cur_shared_drives_.empty() ? "*" : s_cur_shared_drives_.c_str(),
                                         WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
                                         sc(220), sc(y - 1), sc(90), sc(24), dlg, nullptr, nullptr, nullptr);
        sonic::common::SetCtrlFont(st.edit_drives, s_fonts_, sonic::common::UiFontRole::Body);
        auto fixed_drvs = sonic::common::EnumerateLocalFixedDrives();
        std::string drv_hint = "(*=All fixed, or C,D | Detected:";
        for (const auto& d : fixed_drvs) {
            drv_hint += " ";
            drv_hint.push_back(d.letter);
            drv_hint.push_back(':');
        }
        drv_hint += ")";
        add_lbl(drv_hint.c_str(), 316, y + 3, 224, 18, sonic::common::UiFontRole::Small);

        y += 30;
        bool cur_cam = s_chk_webcam_ ? (SendMessageA(s_chk_webcam_, BM_GETCHECK, 0, 0) == BST_CHECKED) : true;
        st.chk_cam = add_chk("Video capture:", cur_cam, 28, y, 130, 22);
        st.cmb_cam = CreateWindowExA(0, "COMBOBOX", nullptr, WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_TABSTOP,
                                     sc(164), sc(y - 1), sc(360), sc(160), dlg, nullptr, nullptr, nullptr);
        sonic::common::SetCtrlFont(st.cmb_cam, s_fonts_, sonic::common::UiFontRole::Body);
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
        st.chk_pad = add_chk("Gamepads && Controllers (ViGEmBus)", s_cur_enable_gamepad_, 28, y, 265, 22);
        auto com_ports = sonic::common::EnumerateLocalComPorts();
        std::string com_lbl = "Ports (COM" + (com_ports.empty() ? std::string(": None)") : (": " + com_ports[0] + ")"));
        st.chk_ports = add_chk(com_lbl.c_str(), s_cur_enable_ports_, 300, y, 225, 22);

        y += 28;
        st.chk_sc = add_chk("Smart Cards / WebAuthn Security Keys", s_cur_enable_sc_webauthn_, 28, y, 480, 22);
        y += 26;
        auto sec_devs = sonic::common::EnumerateLocalSecurityAndPnpDevices();
        std::string sec_hint = sec_devs.empty()
            ? "Detected security devices: None (enter optional USB/IP BusID):"
            : ("Detected: " + sec_devs[0] + " | USB/IP BusID:");
        add_lbl(sec_hint.c_str(), 44, y + 2, 340, 20, sonic::common::UiFontRole::Small);
        st.edit_usbip = CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", s_cur_usbip_bus_ids_.c_str(),
                                        WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
                                        sc(392), sc(y), sc(132), sc(24), dlg, nullptr, nullptr, nullptr);
        sonic::common::SetCtrlFont(st.edit_usbip, s_fonts_, sonic::common::UiFontRole::Body);

        y += 30;
        st.chk_loc = add_chk("Location (Share Client Geolocation / Timezone)", s_cur_enable_location_, 28, y, 480, 22);

        HWND btn_ok = CreateWindowExA(0, "BUTTON", "Apply && Save", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP,
                                      sc(300), sc(480), sc(120), sc(36), dlg,
                                      reinterpret_cast<HMENU>(IDOK), nullptr, nullptr);
        HWND btn_cancel = CreateWindowExA(0, "BUTTON", "Cancel", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP,
                                          sc(430), sc(480), sc(100), sc(36), dlg,
                                          reinterpret_cast<HMENU>(IDCANCEL), nullptr, nullptr);
        sonic::common::SetCtrlFont(btn_ok, s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(btn_cancel, s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::ApplyControlThemeRecursive(dlg, s_palette_.is_dark);

        EnableWindow(parent, FALSE);
        ShowWindow(dlg, SW_SHOW);
        UpdateWindow(dlg);

        MSG msg;
        while (st.running && GetMessageA(&msg, nullptr, 0, 0) > 0) {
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

    static void LoadHostIntoForm(const sonic::common::SavedHostProfile& p) {
        SetWindowTextA(s_edit_name_, p.custom_name.c_str());
        SetWindowTextA(s_edit_ip_, p.host_ip.c_str());
        SetWindowTextA(s_edit_pin_, p.access_code.c_str());
        SendMessageA(s_rad_mirror_, BM_SETCHECK, p.rdp_user_logon ? BST_UNCHECKED : BST_CHECKED, 0);
        SendMessageA(s_rad_rdp_, BM_SETCHECK, p.rdp_user_logon ? BST_CHECKED : BST_UNCHECKED, 0);
        SetWindowTextA(s_edit_user_, p.win_username.c_str());
        s_saved_pass_dpapi_hex_ = p.encrypted_password_hex;
        if (!s_saved_pass_dpapi_hex_.empty()) {
            s_pass_is_saved_mask_ = true;
            SetWindowTextA(s_edit_pass_, kSavedPassMask);
        } else {
            s_pass_is_saved_mask_ = false;
            SetWindowTextA(s_edit_pass_, "");
        }
        EnableWindow(s_edit_user_, p.rdp_user_logon ? TRUE : FALSE);
        EnableWindow(s_edit_pass_, p.rdp_user_logon ? TRUE : FALSE);
        SendMessageA(s_cmb_mons_, CB_SETCURSEL, std::clamp(p.num_monitors - 1, 0, 3), 0);
        SendMessageA(s_cmb_res_, CB_SETCURSEL, std::clamp(p.res_preset, 0, 5), 0);
        SendMessageA(s_chk_border_, BM_SETCHECK, p.borderless ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageA(s_chk_mic_, BM_SETCHECK, p.enable_mic ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageA(s_chk_webcam_, BM_SETCHECK, p.enable_webcam ? BST_CHECKED : BST_UNCHECKED, 0);
        s_cur_enable_host_audio_  = p.enable_host_audio;
        s_cur_win_key_mode_       = std::clamp(p.win_key_mode, 0, 2);
        s_cur_enable_clipboard_   = p.enable_clipboard;
        s_cur_enable_printers_    = p.enable_printers;
        s_cur_enable_drives_      = p.enable_drives;
        s_cur_shared_drives_      = p.shared_drives.empty() ? "*" : p.shared_drives;
        s_cur_preferred_webcam_   = p.preferred_webcam;
        s_cur_enable_gamepad_     = p.enable_gamepad;
        s_cur_enable_ports_       = p.enable_ports;
        s_cur_enable_sc_webauthn_ = p.enable_smart_card_webauthn;
        s_cur_usbip_bus_ids_      = p.usbip_bus_ids;
        s_cur_enable_location_    = p.enable_location;
        UpdateLocalResourcesSummary();
    }

    static sonic::common::SavedHostProfile ReadHostFromForm() {
        char name_buf[128] = {};
        char ip_buf[128] = "127.0.0.1";
        char pin_buf[32] = {};
        char user_buf[128] = {};
        GetWindowTextA(s_edit_name_, name_buf, sizeof(name_buf));
        GetWindowTextA(s_edit_ip_, ip_buf, sizeof(ip_buf));
        GetWindowTextA(s_edit_pin_, pin_buf, sizeof(pin_buf));
        GetWindowTextA(s_edit_user_, user_buf, sizeof(user_buf));

        sonic::common::SavedHostProfile p;
        p.id = s_selected_host_id_;
        int existing = sonic::common::FindHostIndexById(s_store_.hosts, p.id);
        if (existing >= 0) {
            p.is_default = s_store_.hosts[static_cast<size_t>(existing)].is_default;
        }
        p.custom_name = name_buf;
        p.host_ip     = ip_buf;
        p.access_code = pin_buf;
        p.rdp_user_logon = (SendMessageA(s_rad_rdp_, BM_GETCHECK, 0, 0) == BST_CHECKED);
        p.win_username = user_buf;

        if (s_pass_is_saved_mask_ && !s_saved_pass_dpapi_hex_.empty()) {
            p.encrypted_password_hex = s_saved_pass_dpapi_hex_;
        } else {
            char pass_buf[256] = {};
            GetWindowTextA(s_edit_pass_, pass_buf, sizeof(pass_buf));
            if (pass_buf[0] != '\0' && std::strcmp(pass_buf, kSavedPassMask) != 0) {
                p.encrypted_password_hex = sonic::common::DpapiEncryptSecretToHex(pass_buf);
            }
            SecureZeroMemory(pass_buf, sizeof(pass_buf));
        }

        int mon_sel = static_cast<int>(SendMessageA(s_cmb_mons_, CB_GETCURSEL, 0, 0));
        p.num_monitors = std::clamp(mon_sel + 1, 1, 4);

        int res_sel = static_cast<int>(SendMessageA(s_cmb_res_, CB_GETCURSEL, 0, 0));
        sonic::common::ApplyResPresetToProfile(p, res_sel);
        if (!p.start_fullscreen) {
            p.borderless = (SendMessageA(s_chk_border_, BM_GETCHECK, 0, 0) == BST_CHECKED);
        }
        p.enable_mic                = (SendMessageA(s_chk_mic_, BM_GETCHECK, 0, 0) == BST_CHECKED);
        p.enable_webcam             = (SendMessageA(s_chk_webcam_, BM_GETCHECK, 0, 0) == BST_CHECKED);
        p.enable_host_audio         = s_cur_enable_host_audio_;
        p.win_key_mode              = std::clamp(s_cur_win_key_mode_, 0, 2);
        p.enable_clipboard          = s_cur_enable_clipboard_;
        p.enable_printers           = s_cur_enable_printers_;
        p.enable_drives             = s_cur_enable_drives_;
        p.shared_drives             = s_cur_shared_drives_.empty() ? "*" : s_cur_shared_drives_;
        p.preferred_webcam          = s_cur_preferred_webcam_;
        p.enable_gamepad            = s_cur_enable_gamepad_;
        p.enable_ports              = s_cur_enable_ports_;
        p.enable_smart_card_webauthn = s_cur_enable_sc_webauthn_;
        p.usbip_bus_ids             = s_cur_usbip_bus_ids_;
        p.enable_location           = s_cur_enable_location_;
        return p;
    }

    static void RefreshLogViewer() {
        if (!s_edit_log_view_ || !s_lbl_log_path_) return;
        std::string path = sonic::common::Logger::Instance().GetCurrentLogPath();
        std::string hdr = path.empty() ? "Active Log: (not initialized)" : ("Active Log: " + path);
        SetWindowTextA(s_lbl_log_path_, hdr.c_str());
        std::string tail = sonic::common::Logger::Instance().ReadRecentLogTail(24576);
        SetWindowTextA(s_edit_log_view_, tail.c_str());
        int len = GetWindowTextLengthA(s_edit_log_view_);
        SendMessageA(s_edit_log_view_, EM_SETSEL, len, len);
        SendMessageA(s_edit_log_view_, EM_SCROLLCARET, 0, 0);
    }

    static void SwitchTab(Tab new_tab) {
        s_active_tab_ = new_tab;
        int sw_hosts    = (new_tab == Tab::Hosts)      ? SW_SHOW : SW_HIDE;
        int sw_host_srv = (new_tab == Tab::HostServer) ? SW_SHOW : SW_HIDE;
        int sw_set      = (new_tab == Tab::Settings)   ? SW_SHOW : SW_HIDE;
        int sw_logs     = (new_tab == Tab::Logs)       ? SW_SHOW : SW_HIDE;

        for (HWND h : s_tab_hosts_ctrls_)    ShowWindow(h, sw_hosts);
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

    static void ApplyHostListViewTheme() {
        if (!s_lv_host_history_) return;
        ListView_SetBkColor(s_lv_host_history_, s_palette_.bg_input);
        ListView_SetTextBkColor(s_lv_host_history_, s_palette_.bg_input);
        ListView_SetTextColor(s_lv_host_history_, s_palette_.text_primary);
        if (HWND hdr = ListView_GetHeader(s_lv_host_history_)) {
            SetWindowTheme(hdr, s_palette_.is_dark ? L"DarkMode_ItemsView" : L"Explorer", nullptr);
        }
    }

    static void ApplyThemeAndRedraw(HWND hwnd, sonic::common::ThemePreference pref) {
        s_theme_pref_ = pref;
        s_store_.app_settings.theme = pref;
        sonic::common::SaveThemePreference(pref);
        sonic::common::SaveClientProfilesToPath(s_store_, s_profiles_path_);

        s_palette_ = sonic::common::ResolveThemePalette(pref, sonic::common::DetectOsLightTheme());
        s_brushes_.Rebuild(s_palette_);
        s_fonts_.Rebuild(s_palette_.is_dark, s_dpi_);
        sonic::common::ApplyModernWindowChrome(hwnd, s_palette_, sonic::common::ScaleDpi(14, s_dpi_), !IsZoomed(hwnd));
        sonic::common::ApplyFontsRecursive(hwnd, s_fonts_);
        sonic::common::ApplyControlThemeRecursive(hwnd, s_palette_.is_dark);
        ApplyHostListViewTheme();

        if (s_rad_theme_sys_) {
            SendMessageA(s_rad_theme_sys_, BM_SETCHECK, pref == sonic::common::ThemePreference::System ? BST_CHECKED : BST_UNCHECKED, 0);
            SendMessageA(s_rad_theme_dark_, BM_SETCHECK, pref == sonic::common::ThemePreference::Dark ? BST_CHECKED : BST_UNCHECKED, 0);
            SendMessageA(s_rad_theme_light_, BM_SETCHECK, pref == sonic::common::ThemePreference::Light ? BST_CHECKED : BST_UNCHECKED, 0);
        }
        InvalidateRect(hwnd, nullptr, TRUE);
        UpdateWindow(hwnd);
    }

    static void SendDiscoveryProbe() {
        if (s_disc_sock_ == INVALID_SOCKET) return;
        HostDiscoveryBeacon probe = {};
        std::memcpy(probe.magic, "SNDC", 4);
        probe.is_probe = 1;

        sockaddr_in bcast = {};
        bcast.sin_family = AF_INET;
        bcast.sin_port = htons(DEFAULT_DISCOVERY_UDP_PORT);
        bcast.sin_addr.s_addr = INADDR_BROADCAST;
        sendto(s_disc_sock_, reinterpret_cast<const char*>(&probe), sizeof(probe),
               0, reinterpret_cast<const sockaddr*>(&bcast), sizeof(bcast));

        sockaddr_in loop = {};
        loop.sin_family = AF_INET;
        loop.sin_port = htons(DEFAULT_DISCOVERY_UDP_PORT);
        inet_pton(AF_INET, "127.0.0.1", &loop.sin_addr);
        sendto(s_disc_sock_, reinterpret_cast<const char*>(&probe), sizeof(probe),
               0, reinterpret_cast<const sockaddr*>(&loop), sizeof(loop));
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

    static void PollDiscoveryBeacons() {
        if (s_disc_sock_ == INVALID_SOCKET) return;
        char local_comp[MAX_COMPUTERNAME_LENGTH + 1] = {};
        DWORD comp_sz = sizeof(local_comp);
        GetComputerNameA(local_comp, &comp_sz);

        bool saved_list_dirty = false;
        while (true) {
            HostDiscoveryBeacon beacon = {};
            sockaddr_in sender = {};
            int sender_len = sizeof(sender);
            int r = recvfrom(s_disc_sock_, reinterpret_cast<char*>(&beacon), sizeof(beacon),
                             0, reinterpret_cast<sockaddr*>(&sender), &sender_len);
            if (r < static_cast<int>(sizeof(HostDiscoveryBeacon))) break;
            if (std::memcmp(beacon.magic, "SNDC", 4) != 0 || beacon.is_probe != 0) continue;

            char sender_ip[INET_ADDRSTRLEN] = {};
            if (inet_ntop(AF_INET, &sender.sin_addr, sender_ip, sizeof(sender_ip))) {
                if (std::strcmp(sender_ip, "127.0.0.1") != 0 && std::strcmp(sender_ip, "0.0.0.0") != 0) {
                    strncpy_s(beacon.host_ip, sizeof(beacon.host_ip), sender_ip, _TRUNCATE);
                }
            }

            if (sonic::common::IsSelfHostBeacon(beacon.hostname, beacon.host_ip, local_comp, s_local_ips_cache_)) {
                continue;
            }

            char line[256];
            std::snprintf(line, sizeof(line), "%s (%s) | %uM | PIN:%s",
                          beacon.hostname, beacon.host_ip, beacon.active_monitors,
                          beacon.access_code);

            int existing_idx = -1;
            for (size_t i = 0; i < s_hosts_.size(); ++i) {
                if (_stricmp(s_hosts_[i].hostname, beacon.hostname) == 0) {
                    existing_idx = static_cast<int>(i);
                    break;
                }
            }

            if (existing_idx >= 0) {
                auto& prev = s_hosts_[existing_idx];
                bool prev_is_loopback = (std::strcmp(prev.host_ip, "127.0.0.1") == 0);
                bool new_is_loopback  = (std::strcmp(beacon.host_ip, "127.0.0.1") == 0);
                if (!prev_is_loopback && new_is_loopback) {
                    strncpy_s(beacon.host_ip, sizeof(beacon.host_ip), prev.host_ip, _TRUNCATE);
                    std::snprintf(line, sizeof(line), "%s (%s) | %uM | PIN:%s",
                                  beacon.hostname, beacon.host_ip, beacon.active_monitors,
                                  beacon.access_code);
                }
                if (std::strcmp(prev.host_ip, beacon.host_ip) != 0 ||
                    prev.active_monitors != beacon.active_monitors ||
                    std::strcmp(prev.access_code, beacon.access_code) != 0 ||
                    std::strcmp(prev.gpu_name, beacon.gpu_name) != 0) {
                    int cur_sel = static_cast<int>(SendMessageA(s_list_hosts_, LB_GETCURSEL, 0, 0));
                    prev = beacon;
                    SendMessageA(s_list_hosts_, LB_DELETESTRING, existing_idx, 0);
                    SendMessageA(s_list_hosts_, LB_INSERTSTRING, existing_idx, reinterpret_cast<LPARAM>(line));
                    if (cur_sel == existing_idx) {
                        SendMessageA(s_list_hosts_, LB_SETCURSEL, existing_idx, 0);
                    }
                    saved_list_dirty = true;
                }
            } else {
                s_hosts_.push_back(beacon);
                int idx = static_cast<int>(SendMessageA(s_list_hosts_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(line)));
                saved_list_dirty = true;
                // Only auto-populate form fields on initial discovery if user has no saved hosts yet
                if (s_hosts_.size() == 1 && s_store_.hosts.empty()) {
                    SendMessageA(s_list_hosts_, LB_SETCURSEL, idx, 0);
                    SetWindowTextA(s_edit_name_, beacon.hostname);
                    SetWindowTextA(s_edit_ip_, beacon.host_ip);
                    SetWindowTextA(s_edit_pin_, beacon.access_code);
                    if (beacon.active_monitors >= 1 && beacon.active_monitors <= 4) {
                        SendMessageA(s_cmb_mons_, CB_SETCURSEL, beacon.active_monitors - 1, 0);
                    }
                }
            }
        }
        if (saved_list_dirty) PopulateSavedHostsList();
    }

    static void CreateHostsControls(HWND hwnd) {
        auto reg = [](HWND h) { s_tab_hosts_ctrls_.push_back(h); return h; };

        // Card 1L: Saved Hosts
        s_list_saved_ = reg(CreateWindowExA(WS_EX_CLIENTEDGE, "LISTBOX", nullptr,
                                            WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                                            206, 86, 294, 72, hwnd, reinterpret_cast<HMENU>(IDC_SAVED_LIST), nullptr, nullptr));
        sonic::common::SetCtrlFont(s_list_saved_, s_fonts_, sonic::common::UiFontRole::Small);

        s_btn_new_host_   = reg(AddOwnerBtn(hwnd, "+ New",       IDC_BTN_NEW_HOST,   206, 165, 66, 28, sonic::common::UiFontRole::Small));
        s_btn_save_host_  = reg(AddOwnerBtn(hwnd, "Save Host",   IDC_BTN_SAVE_HOST,  276, 165, 84, 28, sonic::common::UiFontRole::Small));
        s_btn_def_host_   = reg(AddOwnerBtn(hwnd, "Set Default", IDC_BTN_DEF_HOST,   364, 165, 76, 28, sonic::common::UiFontRole::Small));
        s_btn_del_host_   = reg(AddOwnerBtn(hwnd, "Delete",      IDC_BTN_DEL_HOST,   444, 165, 56, 28, sonic::common::UiFontRole::Small));

        // Card 1R: LAN Discovery
        s_list_hosts_ = reg(CreateWindowExA(WS_EX_CLIENTEDGE, "LISTBOX", nullptr,
                                            WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                                            536, 86, 294, 72, hwnd, reinterpret_cast<HMENU>(IDC_LAN_LIST), nullptr, nullptr));
        sonic::common::SetCtrlFont(s_list_hosts_, s_fonts_, sonic::common::UiFontRole::Small);

        s_btn_scan_       = reg(AddOwnerBtn(hwnd, "Scan LAN",          IDC_BTN_SCAN,       536, 165, 118, 28, sonic::common::UiFontRole::Small));
        s_btn_import_lan_ = reg(AddOwnerBtn(hwnd, "+ Import to Saved", IDC_BTN_IMPORT_LAN, 660, 165, 170, 28, sonic::common::UiFontRole::Small));

        // Card 2: Target Connection & Authentication
        s_lbl_name_ = reg(AddLabel(hwnd, "Custom Name:", 206, 250, 96, 20));
        s_edit_name_ = reg(CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", s_config_.host_custom_name.c_str(),
                                           WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
                                           304, 248, 166, 24, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_NAME), nullptr, nullptr));
        s_lbl_ip_ = reg(AddLabel(hwnd, "Host IP:", 482, 250, 56, 20));
        s_edit_ip_ = reg(CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", s_config_.host_ip.c_str(),
                                         WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
                                         540, 248, 138, 24, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_IP), nullptr, nullptr));
        s_lbl_pin_ = reg(AddLabel(hwnd, "PIN:", 688, 250, 32, 20));
        s_edit_pin_ = reg(CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", s_config_.access_code.c_str(),
                                          WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
                                          722, 248, 106, 24, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_PIN), nullptr, nullptr));
        sonic::common::SetCtrlFont(s_edit_name_, s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_edit_ip_,   s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_edit_pin_,  s_fonts_, sonic::common::UiFontRole::Body);

        s_rad_mirror_ = reg(CreateWindowExA(0, "BUTTON", "Mirror Active Console Session",
                                            WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON | WS_GROUP,
                                            206, 286, 234, 22, hwnd, reinterpret_cast<HMENU>(IDC_RAD_MIRROR), nullptr, nullptr));
        s_rad_rdp_ = reg(CreateWindowExA(0, "BUTTON", "Windows / AD User Logon (Virtual Displays && Lock)",
                                         WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON,
                                         446, 286, 388, 22, hwnd, reinterpret_cast<HMENU>(IDC_RAD_RDP), nullptr, nullptr));
        sonic::common::SetCtrlFont(s_rad_mirror_, s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_rad_rdp_,    s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::TagControlSurface(s_rad_mirror_, 1);
        sonic::common::TagControlSurface(s_rad_rdp_, 1);

        s_lbl_user_ = reg(AddLabel(hwnd, "User / Domain:", 206, 320, 100, 20));
        s_edit_user_ = reg(CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", s_config_.win_username.c_str(),
                                           WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
                                           308, 318, 201, 24, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_USER), nullptr, nullptr));
        s_lbl_pass_ = reg(AddLabel(hwnd, "Password:", 522, 320, 68, 20));
        s_edit_pass_ = reg(CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", "",
                                           WS_CHILD | WS_VISIBLE | ES_PASSWORD | ES_AUTOHSCROLL | WS_TABSTOP,
                                           592, 318, 236, 24, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_PASS), nullptr, nullptr));
        SetWindowSubclass(s_edit_pass_, PasswordEditSubclassProc, 1, 0);
        sonic::common::SetCtrlFont(s_edit_user_, s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_edit_pass_, s_fonts_, sonic::common::UiFontRole::Body);

        s_lbl_auth_tip_ = reg(AddLabel(hwnd, "Saves profile per host; AD passwords are DPAPI-encrypted on disk (cannot be viewed or copied).",
                                       206, 352, 624, 20, 1, sonic::common::UiFontRole::Small));

        // Card 3: Per-Host Display & Peripheral Defaults
        s_lbl_mons_ = reg(AddLabel(hwnd, "Monitors to Open:", 206, 434, 122, 20));
        s_cmb_mons_ = reg(CreateWindowExA(0, "COMBOBOX", nullptr, WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST,
                                          332, 430, 128, 120, hwnd, reinterpret_cast<HMENU>(IDC_CMB_MONS), nullptr, nullptr));
        sonic::common::SetCtrlFont(s_cmb_mons_, s_fonts_, sonic::common::UiFontRole::Body);
        PopulateMonitorsCombo(s_cmb_mons_, s_config_.num_monitors);

        s_lbl_res_ = reg(AddLabel(hwnd, "Display Mode:", 480, 434, 96, 20));
        s_cmb_res_ = reg(CreateWindowExA(0, "COMBOBOX", nullptr, WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST,
                                         580, 430, 248, 160, hwnd, reinterpret_cast<HMENU>(IDC_CMB_RES), nullptr, nullptr));
        sonic::common::SetCtrlFont(s_cmb_res_, s_fonts_, sonic::common::UiFontRole::Body);
        PopulatePresetCombo(s_cmb_res_, 0);

        s_chk_border_ = reg(CreateWindowExA(0, "BUTTON", "Borderless Windows",
                                            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                            206, 470, 190, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_BORDER), nullptr, nullptr));
        s_chk_mic_ = reg(CreateWindowExA(0, "BUTTON", "Pass Through Microphone (Auto-Redirect)",
                                         WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                         412, 470, 320, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_MIC), nullptr, nullptr));
        s_chk_webcam_ = reg(CreateWindowExA(0, "BUTTON", "Pass Through Local Webcam + Gamepads",
                                            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                            206, 500, 290, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_WEBCAM), nullptr, nullptr));
        s_btn_local_res_ = reg(AddOwnerBtn(hwnd, "Local Resources && Devices...", IDC_BTN_LOCAL_RES, 506, 496, 250, 28, sonic::common::UiFontRole::Small));
        sonic::common::SetCtrlFont(s_chk_border_, s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_chk_mic_,    s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_chk_webcam_, s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::TagControlSurface(s_chk_border_, 1);
        sonic::common::TagControlSurface(s_chk_mic_, 1);
        sonic::common::TagControlSurface(s_chk_webcam_, 1);

        s_lbl_host_hint_ = reg(AddLabel(hwnd, "Tip: Click 'Save Host' above to store these display & peripheral options for this host.",
                                        206, 540, 620, 20, 1, sonic::common::UiFontRole::Small));

        // Footer
        s_btn_connect_ = reg(AddOwnerBtn(hwnd, "CONNECT TO HOST", IDC_BTN_CONNECT, 566, 606, 170, 40, sonic::common::UiFontRole::Title));
        s_btn_cancel_  = reg(AddOwnerBtn(hwnd, "Cancel",          IDC_BTN_CANCEL,  746, 606, 98,  40, sonic::common::UiFontRole::Body));

        // Populate initial form values from default/first profile
        int def_idx = sonic::common::FindHostIndexById(s_store_.hosts, s_selected_host_id_);
        if (def_idx >= 0) {
            LoadHostIntoForm(s_store_.hosts[static_cast<size_t>(def_idx)]);
        } else {
            auto temp = sonic::common::MakeDefaultProfileFromSettings(s_store_.app_settings);
            temp.host_ip = s_config_.host_ip;
            LoadHostIntoForm(temp);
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
        sonic::common::SetCtrlFont(s_rad_theme_sys_,   s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_rad_theme_dark_,  s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_rad_theme_light_, s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::TagControlSurface(s_rad_theme_sys_, 1);
        sonic::common::TagControlSurface(s_rad_theme_dark_, 1);
        sonic::common::TagControlSurface(s_rad_theme_light_, 1);

        SendMessageA(s_rad_theme_sys_,   BM_SETCHECK, s_theme_pref_ == sonic::common::ThemePreference::System ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageA(s_rad_theme_dark_,  BM_SETCHECK, s_theme_pref_ == sonic::common::ThemePreference::Dark ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageA(s_rad_theme_light_, BM_SETCHECK, s_theme_pref_ == sonic::common::ThemePreference::Light ? BST_CHECKED : BST_UNCHECKED, 0);

        s_lbl_theme_hint_ = reg(AddLabel(hwnd, "Applies rounded theme styling across Client, Host Dashboard, Installer, and stream HUD.",
                                         208, 186, 615, 20, 1, sonic::common::UiFontRole::Small));

        // Card 2: Defaults for Newly Added Hosts
        reg_fixed(AddLabel(hwnd, "Default Monitors:", 208, 282, 118, 20), 208, 282, 118, 20);
        s_cmb_def_mons_ = reg_fixed(CreateWindowExA(0, "COMBOBOX", nullptr, WS_CHILD | CBS_DROPDOWNLIST,
                                              330, 278, 130, 120, hwnd, reinterpret_cast<HMENU>(IDC_CMB_DEF_MONS), nullptr, nullptr),
                                    330, 278, 130, 120);
        sonic::common::SetCtrlFont(s_cmb_def_mons_, s_fonts_, sonic::common::UiFontRole::Body);
        PopulateMonitorsCombo(s_cmb_def_mons_, s_store_.app_settings.default_monitors);

        reg_fixed(AddLabel(hwnd, "Default Mode:", 482, 282, 92, 20), 482, 282, 92, 20);
        s_cmb_def_res_ = reg(CreateWindowExA(0, "COMBOBOX", nullptr, WS_CHILD | CBS_DROPDOWNLIST,
                                             578, 278, 248, 160, hwnd, reinterpret_cast<HMENU>(IDC_CMB_DEF_RES), nullptr, nullptr));
        sonic::common::SetCtrlFont(s_cmb_def_res_, s_fonts_, sonic::common::UiFontRole::Body);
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
        sonic::common::SetCtrlFont(s_chk_def_border_, s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_chk_def_mic_,    s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_chk_def_webcam_, s_fonts_, sonic::common::UiFontRole::Body);
        SendMessageA(s_chk_def_border_, BM_SETCHECK, s_store_.app_settings.default_borderless ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageA(s_chk_def_mic_,    BM_SETCHECK, s_store_.app_settings.default_enable_mic ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageA(s_chk_def_webcam_, BM_SETCHECK, s_store_.app_settings.default_enable_webcam ? BST_CHECKED : BST_UNCHECKED, 0);
        sonic::common::TagControlSurface(s_chk_def_border_, 1);
        sonic::common::TagControlSurface(s_chk_def_mic_, 1);
        sonic::common::TagControlSurface(s_chk_def_webcam_, 1);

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
        sonic::common::SetCtrlFont(s_chk_fps_,          s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_chk_console_,      s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_chk_enhanced_log_, s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_chk_min_tray_,     s_fonts_, sonic::common::UiFontRole::Body);
        SendMessageA(s_chk_fps_,          BM_SETCHECK, s_config_.show_fps_hud ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageA(s_chk_console_,      BM_SETCHECK, s_config_.show_debug_console ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageA(s_chk_enhanced_log_, BM_SETCHECK, s_config_.enhanced_logging ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageA(s_chk_min_tray_,     BM_SETCHECK, s_store_.app_settings.minimize_to_tray ? BST_CHECKED : BST_UNCHECKED, 0);
        sonic::common::TagControlSurface(s_chk_fps_, 1);
        sonic::common::TagControlSurface(s_chk_console_, 1);
        sonic::common::TagControlSurface(s_chk_enhanced_log_, 1);
        sonic::common::TagControlSurface(s_chk_min_tray_, 1);

        s_lbl_set_status_ = reg(AddLabel(hwnd, "", 208, 616, 400, 22, 0, sonic::common::UiFontRole::Small));
        s_btn_save_set_   = reg(AddOwnerBtn(hwnd, "Save Settings", IDC_BTN_SAVE_SET, 654, 606, 188, 38, sonic::common::UiFontRole::Title));
    }

    static void CreateLogsControls(HWND hwnd) {
        auto reg = [](HWND h) { s_tab_logs_ctrls_.push_back(h); return h; };

        s_lbl_log_path_ = reg(AddLabel(hwnd, "Active Log: Initializing...", 206, 86, 622, 20, 1, sonic::common::UiFontRole::Small));
        s_edit_log_view_ = reg(CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", "",
                                               WS_CHILD | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL | ES_AUTOHSCROLL,
                                               206, 110, 622, 460, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_LOG_VIEW), nullptr, nullptr));
        sonic::common::SetCtrlFont(s_edit_log_view_, s_fonts_, sonic::common::UiFontRole::Mono);

        s_btn_refresh_log_ = reg(AddOwnerBtn(hwnd, "Refresh Preview",  IDC_BTN_REFRESH_LOG, 194, 606, 150, 38));
        s_btn_logs_dir_    = reg(AddOwnerBtn(hwnd, "Open Logs Folder", IDC_BTN_LOGS_DIR,    354, 606, 165, 38));
        s_btn_clear_logs_  = reg(AddOwnerBtn(hwnd, "Clear Logs",       IDC_BTN_CLEAR_LOGS,  529, 606, 130, 38));
    }

    static HWND AddEllipsisLabel(HWND parent, const char* text, int x, int y, int w, int h,
                                 sonic::common::UiFontRole role = sonic::common::UiFontRole::Body) {
        HWND ctl = CreateWindowExA(0, "STATIC", text, WS_CHILD | WS_VISIBLE | SS_NOPREFIX | SS_ENDELLIPSIS,
                                   x, y, w, h, parent, nullptr, nullptr, nullptr);
        sonic::common::SetCtrlFont(ctl, s_fonts_, role);
        sonic::common::TagControlSurface(ctl, 1);
        return ctl;
    }

    static void CreateHostServerControls(HWND hwnd) {
        auto reg = [](HWND h) { s_tab_host_srv_ctrls_.push_back(h); return h; };

        // Card 1: Local Host Server & Telemetry ({ 192, 56, 844, 214 })
        s_lbl_host_status_   = reg(AddEllipsisLabel(hwnd, "Status: Checking Host Service...", 206, 88, 344, 20));
        s_lbl_host_ip_port_  = reg(AddEllipsisLabel(hwnd, "LAN IP: --  (UDP 48010/48011)", 558, 88, 272, 20));
        s_lbl_host_displays_ = reg(AddEllipsisLabel(hwnd, "Displays: --  |  GPU: --", 206, 113, 344, 20));
        s_lbl_host_pin_lbl_  = reg(AddLabel(hwnd, "Session PIN:", 558, 113, 86, 20, 1));
        s_lbl_host_pin_      = reg(AddEllipsisLabel(hwnd, "----", 648, 111, 182, 24, sonic::common::UiFontRole::Title));
        s_lbl_host_telemetry_ = reg(AddEllipsisLabel(hwnd, "Telemetry: Waiting for connection...", 206, 139, 624, 20, sonic::common::UiFontRole::Small));

        s_btn_host_toggle_  = reg(AddOwnerBtn(hwnd, "Start Host Server", IDC_BTN_HOST_TOGGLE,   206, 166, 178, 34, sonic::common::UiFontRole::Body));
        s_btn_host_disconn_ = reg(AddOwnerBtn(hwnd, "Disconnect Client", IDC_BTN_HOST_DISCONN,  396, 166, 164, 34, sonic::common::UiFontRole::Body));
        s_btn_host_copy_pin_ = reg(AddOwnerBtn(hwnd, "Copy IP & PIN", IDC_BTN_HOST_COPY_PIN, 572, 166, 140, 34, sonic::common::UiFontRole::Body));
        s_lbl_host_action_msg_ = reg(AddEllipsisLabel(hwnd, "", 722, 173, 108, 20, sonic::common::UiFontRole::Small));

        // Card 2: Host Server Options ({ 192, 224, 844, 338 })
        auto reg_host_fixed = [&](HWND h, int x, int y, int w, int ht) {
            reg(h);
            s_fixed_dip_ctrls_.push_back({ h, x, y, w, ht });
            return h;
        };
        s_chk_host_startup_ = reg_host_fixed(CreateWindowExA(0, "BUTTON", "Run Host at Windows Startup (Pre-logon && Lock Screen)",
                                                  WS_CHILD | BS_AUTOCHECKBOX | WS_TABSTOP,
                                                  206, 256, 456, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_HOST_STARTUP), nullptr, nullptr),
                                             206, 256, 456, 22);
        s_chk_host_console_ = reg_host_fixed(CreateWindowExA(0, "BUTTON", "Show Host Debug Console (CMD)",
                                                  WS_CHILD | BS_AUTOCHECKBOX | WS_TABSTOP,
                                                  206, 282, 360, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_HOST_CONSOLE), nullptr, nullptr),
                                             206, 282, 360, 22);
        s_chk_host_verbose_ = reg_host_fixed(CreateWindowExA(0, "BUTTON", "Enable Enhanced Host Logging (Verbose)",
                                                  WS_CHILD | BS_AUTOCHECKBOX | WS_TABSTOP,
                                                  206, 308, 390, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_HOST_VERBOSE), nullptr, nullptr),
                                             206, 308, 390, 22);
        sonic::common::SetCtrlFont(s_chk_host_startup_, s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_chk_host_console_, s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_chk_host_verbose_, s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::TagControlSurface(s_chk_host_startup_, 1);
        sonic::common::TagControlSurface(s_chk_host_console_, 1);
        sonic::common::TagControlSurface(s_chk_host_verbose_, 1);

        s_btn_host_open_log_ = reg(AddOwnerBtn(hwnd, "Open Host Log", IDC_BTN_HOST_OPEN_LOG, 676, 276, 154, 34, sonic::common::UiFontRole::Small));

        // Card 3: Unique Client Connection History ({ 192, 348, 844, 592 })
        s_lv_host_history_ = reg(CreateWindowExA(
            WS_EX_CLIENTEDGE, WC_LISTVIEWA, "",
            WS_CHILD | WS_VSCROLL | WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
            206, 380, 624, 198, hwnd, reinterpret_cast<HMENU>(IDC_LV_HOST_HISTORY), nullptr, nullptr));
        sonic::common::SetCtrlFont(s_lv_host_history_, s_fonts_, sonic::common::UiFontRole::Small);
        ListView_SetExtendedListViewStyle(s_lv_host_history_, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
        ApplyHostListViewTheme();

        auto add_col = [&](int idx, const char* title, int width) {
            LVCOLUMNA col = {};
            col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
            col.pszText = const_cast<char*>(title);
            col.cx = width;
            col.iSubItem = idx;
            ListView_InsertColumn(s_lv_host_history_, idx, &col);
        };
        add_col(0, "Client Name",     146);
        add_col(1, "Client Info / IP",212);
        add_col(2, "Connection Type", 132);
        add_col(3, "Last Connected",  130);

        // Footer ({ 192..844, y=606 })
        s_btn_host_refresh_    = reg(AddOwnerBtn(hwnd, "Refresh Status",       IDC_BTN_HOST_REFRESH,    194, 606, 150, 38));
        s_btn_host_clear_hist_ = reg(AddOwnerBtn(hwnd, "Clear Client History", IDC_BTN_HOST_CLEAR_HIST, 354, 606, 180, 38));
        s_btn_host_close_      = reg(AddOwnerBtn(hwnd, "Close",                IDC_BTN_HOST_CLOSE,      746, 606, 98,  38));
    }

    static void LayoutDialogControls(HWND hwnd, int cw, int ch) {
        if (!hwnd || !s_btn_connect_) return;
        int dpi = (s_dpi_ > 0) ? s_dpi_ : 96;
        auto s = [&](int dip) { return sonic::common::ScaleDpi(dip, dpi); };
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
        mv(s_list_saved_, c1l_x, s(86), c1l_w, s(72 + dh));
        int btn_y1 = s(165 + dh);
        int gap_s = s(4);
        int w_new  = s(66 + (dw / 12));
        int w_save = s(84 + (dw / 10));
        int w_def  = s(76 + (dw / 10));
        int w_del  = std::max(s(56), c1l_w - (w_new + w_save + w_def + gap_s * 3));
        mv(s_btn_new_host_,  c1l_x, btn_y1, w_new, s(28));
        mv(s_btn_save_host_, c1l_x + w_new + gap_s, btn_y1, w_save, s(28));
        mv(s_btn_def_host_,  c1l_x + w_new + w_save + gap_s * 2, btn_y1, w_def, s(28));
        mv(s_btn_del_host_,  c1l_x + w_new + w_save + w_def + gap_s * 3, btn_y1, w_del, s(28));

        int c1r_x = lay.h_card1r.left + s(12);
        int c1r_w = (lay.h_card1r.right - lay.h_card1r.left) - s(26);
        mv(s_list_hosts_, c1r_x, s(86), c1r_w, s(72 + dh));
        int gap_r = s(6);
        int w_scan = std::max(s(118), (c1r_w - gap_r) * 41 / 100);
        int w_imp  = std::max(s(150), c1r_w - gap_r - w_scan);
        mv(s_btn_scan_,       c1r_x, btn_y1, w_scan, s(28));
        mv(s_btn_import_lan_, c1r_x + w_scan + gap_r, btn_y1, w_imp, s(28));

        int dw_name = (dw * 45) / 100;
        int dw_ip   = (dw * 35) / 100;
        int x_ip_lbl  = s(482 + dw_name);
        int x_ip_ed   = s(540 + dw_name);
        int x_pin_lbl = s(688 + dw_name + dw_ip);
        int x_pin_ed  = s(722 + dw_name + dw_ip);
        mv(s_lbl_name_,  s(206),    s(250 + dh), s(96),            s(20));
        mv(s_edit_name_, s(304),    s(248 + dh), s(166 + dw_name), s(24));
        mv(s_lbl_ip_,    x_ip_lbl,  s(250 + dh), s(56),            s(20));
        mv(s_edit_ip_,   x_ip_ed,   s(248 + dh), s(138 + dw_ip),   s(24));
        mv(s_lbl_pin_,   x_pin_lbl, s(250 + dh), s(32),            s(20));
        mv(s_edit_pin_,  x_pin_ed,  s(248 + dh), std::max(s(90), lay.main_r - s(16) - x_pin_ed), s(24));

        int x_rad_rdp = s(446 + dw / 4);
        mv(s_rad_mirror_, s(206),    s(286 + dh), s(234), s(22));
        mv(s_rad_rdp_,    x_rad_rdp, s(286 + dh), std::max(s(388), lay.main_r - x_rad_rdp - s(10)), s(22));

        int dw_u = dw / 2;
        int x_pass_lbl = s(522 + dw_u);
        int x_pass_ed  = s(592 + dw_u);
        mv(s_lbl_user_,     s(206),     s(320 + dh), s(100),        s(20));
        mv(s_edit_user_,    s(308),     s(318 + dh), s(201 + dw_u), s(24));
        mv(s_lbl_pass_,     x_pass_lbl, s(320 + dh), s(68),         s(20));
        mv(s_edit_pass_,    x_pass_ed,  s(318 + dh), std::max(s(160), lay.main_r - s(16) - x_pass_ed), s(24));
        mv(s_lbl_auth_tip_, s(206),     s(352 + dh), lay.main_w - s(28), s(20));

        mv(s_lbl_mons_,  s(206), s(434 + dh), s(122), s(20));
        mv(s_cmb_mons_,  s(332), s(430 + dh), s(128), s(120));
        mv(s_lbl_res_,   s(480), s(434 + dh), s(96),  s(20));
        mv(s_cmb_res_,   s(580), s(430 + dh), std::max(s(220), lay.main_r - s(16) - s(580)), s(160));
        mv(s_chk_border_, s(206),          s(470 + dh), s(190), s(22));
        mv(s_chk_mic_,    s(412 + dw / 4), s(470 + dh), s(320), s(22));
        mv(s_chk_webcam_, s(206),          s(500 + dh), s(290), s(22));
        mv(s_btn_local_res_, s(506 + dw / 4), s(496 + dh), std::max(s(230), lay.main_r - s(16) - s(506 + dw / 4)), s(28));
        mv(s_lbl_host_hint_, s(206), s(540 + dh), lay.main_w - s(28), s(20));
        mv(s_btn_connect_, lay.main_r - s(278), lay.footer_y, s(170), s(40));
        mv(s_btn_cancel_,  lay.main_r - s(98),  lay.footer_y, s(98),  s(40));

        // 2. Host Tab
        int col2_x = s(558 + dw / 2);
        int left_col_w = col2_x - s(206) - s(8);
        int right_col_w = std::max(s(272), lay.main_r - col2_x - s(14));
        mv(s_lbl_host_status_,    s(206),         s(88),  left_col_w,  s(20));
        mv(s_lbl_host_ip_port_,   col2_x,         s(88),  right_col_w, s(20));
        mv(s_lbl_host_displays_,  s(206),         s(113), left_col_w,  s(20));
        mv(s_lbl_host_pin_lbl_,   col2_x,         s(113), s(86),       s(20));
        mv(s_lbl_host_pin_,       col2_x + s(90), s(111), std::max(s(140), lay.main_r - (col2_x + s(90)) - s(14)), s(24));
        mv(s_lbl_host_telemetry_, s(206),         s(139), lay.main_w - s(28), s(20));
        mv(s_btn_host_toggle_,    s(206),         s(166), s(178), s(34));
        mv(s_btn_host_disconn_,   s(396),         s(166), s(164), s(34));
        mv(s_btn_host_copy_pin_,  s(572),         s(166), s(140), s(34));
        mv(s_lbl_host_action_msg_,s(722),         s(173), std::max(s(90), lay.main_r - s(722) - s(14)), s(20));
        mv(s_btn_host_open_log_,  lay.main_r - s(168), s(276), s(154), s(34));

        int lv_w = lay.main_w - s(28);
        int lv_h = std::max(s(140), static_cast<int>(lay.hs_card3.bottom - s(380) - s(14)));
        mv(s_lv_host_history_, s(206), s(380), lv_w, lv_h);
        mv(s_btn_host_refresh_,    lay.main_x + s(2),   lay.footer_y, s(150), s(38));
        mv(s_btn_host_clear_hist_, lay.main_x + s(162), lay.footer_y, s(180), s(38));
        mv(s_btn_host_close_,      lay.main_r - s(98),  lay.footer_y, s(98),  s(38));

        // 3. Settings Tab
        mv(s_lbl_theme_hint_, s(208), s(186), lay.main_w - s(37), s(20));
        mv(s_cmb_def_res_,    s(578), s(278), std::max(s(220), lay.main_r - s(18) - s(578)), s(160));
        mv(s_lbl_set_status_, s(208), lay.footer_y + s(10), std::max(s(160), lay.main_w - s(220)), s(22));
        mv(s_btn_save_set_,   lay.main_r - s(190), lay.footer_y, s(188), s(38));

        // 4. Logs Tab
        mv(s_lbl_log_path_,    s(206), s(86),  lay.main_w - s(30), s(20));
        mv(s_edit_log_view_,   s(206), s(110), lay.main_w - s(30), std::max(s(200), static_cast<int>(lay.l_card1.bottom - s(110) - s(14))));
        mv(s_btn_refresh_log_, lay.main_x + s(2),   lay.footer_y, s(150), s(38));
        mv(s_btn_logs_dir_,    lay.main_x + s(162), lay.footer_y, s(165), s(38));
        mv(s_btn_clear_logs_,  lay.main_x + s(337), lay.footer_y, s(130), s(38));

        if (hdwp) EndDeferWindowPos(hdwp);

        if (s_lv_host_history_) {
            int col_total = std::max(s(580), lv_w - s(4));
            int c0 = (col_total * 24) / 100;
            int c1 = (col_total * 34) / 100;
            int c2 = (col_total * 21) / 100;
            int c3 = std::max(s(80), col_total - c0 - c1 - c2);
            ListView_SetColumnWidth(s_lv_host_history_, 0, c0);
            ListView_SetColumnWidth(s_lv_host_history_, 1, c1);
            ListView_SetColumnWidth(s_lv_host_history_, 2, c2);
            ListView_SetColumnWidth(s_lv_host_history_, 3, c3);
        }
    }

    static void RefreshHostTab(bool sync_checkboxes) {
        s_host_snap_ = sonic::common::ReadHostRuntimeSnapshot();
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
        if (s_lbl_host_pin_) {
            SetWindowTextA(s_lbl_host_pin_,
                           s_host_snap_.access_pin.empty() ? "Not Generated" : s_host_snap_.access_pin.c_str());
        }
        if (s_lbl_host_telemetry_) {
            char buf[256] = {};
            double mb = static_cast<double>(s_host_snap_.bytes_sent) / (1024.0 * 1024.0);
            if (!s_host_snap_.connected_client.empty()) {
                std::snprintf(buf, sizeof(buf),
                              "Connected: %s  |  Frames: %llu  |  Sent: %.1f MB  |  Mic: %llu  |  Gamepad: %llu",
                              s_host_snap_.connected_client.c_str(),
                              static_cast<unsigned long long>(s_host_snap_.frames_encoded),
                              mb,
                              static_cast<unsigned long long>(s_host_snap_.mic_pkts),
                              static_cast<unsigned long long>(s_host_snap_.gamepad_pkts));
            } else if (!s_host_snap_.status_text.empty()) {
                std::snprintf(buf, sizeof(buf), "Telemetry: %s  (Frames: %llu | Sent: %.1f MB)",
                              s_host_snap_.status_text.c_str(),
                              static_cast<unsigned long long>(s_host_snap_.frames_encoded),
                              mb);
            } else {
                std::snprintf(buf, sizeof(buf), "Telemetry: %s",
                              running ? "Listening for client connections..." : "Host server is currently stopped.");
            }
            SetWindowTextA(s_lbl_host_telemetry_, buf);
        }

        if (s_btn_host_toggle_) {
            SetWindowTextA(s_btn_host_toggle_, running ? "Stop Host Server" : "Start Host Server");
            InvalidateRect(s_btn_host_toggle_, nullptr, FALSE);
        }
        if (s_btn_host_disconn_) {
            bool has_client = !s_host_snap_.connected_client.empty();
            EnableWindow(s_btn_host_disconn_, has_client ? TRUE : FALSE);
            InvalidateRect(s_btn_host_disconn_, nullptr, FALSE);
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
            auto entries = sonic::common::LoadHostClientHistory();
            std::string sig;
            sig.reserve(entries.size() * 64);
            for (const auto& e : entries) {
                sig += e.client_key + "|" + std::to_string(e.last_connected_epoch) + "|" +
                       e.connection_type + "|" + e.client_info + "\n";
            }
            if (sig != s_last_hist_sig_) {
                s_last_hist_sig_ = std::move(sig);
                SendMessageA(s_lv_host_history_, WM_SETREDRAW, FALSE, 0);
                ListView_DeleteAllItems(s_lv_host_history_);
                for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
                    const auto& e = entries[static_cast<size_t>(i)];
                    LVITEMA item = {};
                    item.mask = LVIF_TEXT;
                    item.iItem = i;
                    item.pszText = const_cast<char*>(e.client_name.c_str());
                    ListView_InsertItem(s_lv_host_history_, &item);
                    std::string info = e.client_info.empty() ? e.client_ip : e.client_info;
                    std::string ctype = e.connection_type.empty() ? "Mirror" : e.connection_type;
                    std::string ts = e.last_connected_str.empty() ? "Unknown" : e.last_connected_str;
                    ListView_SetItemText(s_lv_host_history_, i, 1, const_cast<char*>(info.c_str()));
                    ListView_SetItemText(s_lv_host_history_, i, 2, const_cast<char*>(ctype.c_str()));
                    ListView_SetItemText(s_lv_host_history_, i, 3, const_cast<char*>(ts.c_str()));
                }
                SendMessageA(s_lv_host_history_, WM_SETREDRAW, TRUE, 0);
                InvalidateRect(s_lv_host_history_, nullptr, TRUE);
            }
        }
    }

    static void SaveAppSettingsFromUi() {
        auto& s = s_store_.app_settings;
        if (SendMessageA(s_rad_theme_dark_, BM_GETCHECK, 0, 0) == BST_CHECKED)       s.theme = sonic::common::ThemePreference::Dark;
        else if (SendMessageA(s_rad_theme_light_, BM_GETCHECK, 0, 0) == BST_CHECKED) s.theme = sonic::common::ThemePreference::Light;
        else                                                                          s.theme = sonic::common::ThemePreference::System;

        s.default_monitors      = std::clamp(static_cast<int>(SendMessageA(s_cmb_def_mons_, CB_GETCURSEL, 0, 0)) + 1, 1, 4);
        s.default_res_preset    = std::clamp(static_cast<int>(SendMessageA(s_cmb_def_res_, CB_GETCURSEL, 0, 0)), 0, 5);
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
        sonic::common::Logger::Instance().SetEnhancedLogging(s.enhanced_logging);
        sonic::common::SaveThemePreference(s.theme);
        sonic::common::SaveClientProfilesToPath(s_store_, s_profiles_path_);
    }

    static LRESULT CALLBACK DialogWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        int dpi = (s_dpi_ > 0) ? s_dpi_ : 96;
        int min_w_px = sonic::common::ScaleDpi(kMinWinW, dpi);
        int min_h_px = sonic::common::ScaleDpi(kMinWinH, dpi);
        int top_h_px = sonic::common::ScaleDpi(kTopBarH, dpi);
        RECT cur_rc = {};
        GetClientRect(hwnd, &cur_rc);
        int cur_w = std::max(min_w_px, static_cast<int>(cur_rc.right));
        sonic::common::TopBarLayout top_lay = sonic::common::ComputeTopBarLayout(cur_w, top_h_px, true, dpi);

        switch (msg) {
            case WM_CREATE: {
                s_dpi_ = sonic::common::GetWindowDpiSafe(hwnd);
                s_fixed_dip_ctrls_.clear();
                s_tab_hosts_ctrls_.clear();
                s_tab_host_srv_ctrls_.clear();
                s_tab_settings_ctrls_.clear();
                s_tab_logs_ctrls_.clear();
                s_fonts_.Rebuild(s_palette_.is_dark, s_dpi_);

                auto add_nav = [&](const char* txt, int id, int x, int y, int w, int h) {
                    HWND btn = AddOwnerBtn(hwnd, txt, id, x, y, w, h, sonic::common::UiFontRole::Body);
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
                if (new_dpi <= 0) new_dpi = sonic::common::GetWindowDpiSafe(hwnd);
                if (new_dpi > 0) {
                    s_dpi_ = new_dpi;
                    s_fonts_.Rebuild(s_palette_.is_dark, s_dpi_);
                    sonic::common::ApplyFontsRecursive(hwnd, s_fonts_);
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
                    int mmi_dpi = s_hwnd_ ? sonic::common::GetWindowDpiSafe(hwnd) : dpi;
                    mmi->ptMinTrackSize.x = sonic::common::ScaleDpi(kMinWinW, mmi_dpi);
                    mmi->ptMinTrackSize.y = sonic::common::ScaleDpi(kMinWinH, mmi_dpi);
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
                    int kGrip = std::max(6, sonic::common::ScaleDpi(8, dpi));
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
                    sonic::common::HitTestTopBarButtons(top_lay, pt) == sonic::common::TopBarBtn::None) {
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
                            SaveWindowSize(std::max(kMinWinW, sonic::common::UnscaleDpi(nw, dpi)),
                                           std::max(kMinWinH, sonic::common::UnscaleDpi(nh, dpi)));
                            int rr = sonic::common::ScaleDpi(28, dpi);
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
                if (s_hovered_top_ != sonic::common::TopBarBtn::None) {
                    s_hovered_top_ = sonic::common::TopBarBtn::None;
                    RECT bar_rc = { 0, 0, cur_w, top_h_px };
                    InvalidateRect(hwnd, &bar_rc, FALSE);
                }
                return 0;

            case WM_MOUSEMOVE: {
                POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
                auto h = sonic::common::HitTestTopBarButtons(top_lay, pt);
                if (h != s_hovered_top_) {
                    s_hovered_top_ = h;
                    RECT bar_rc = { 0, 0, cur_w, top_h_px };
                    InvalidateRect(hwnd, &bar_rc, FALSE);
                }
                return 0;
            }

            case WM_LBUTTONUP: {
                POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
                auto hit = sonic::common::HitTestTopBarButtons(top_lay, pt);
                if (hit == sonic::common::TopBarBtn::Close) {
                    s_config_.accepted = false;
                    DestroyWindow(hwnd);
                } else if (hit == sonic::common::TopBarBtn::Minimize) {
                    if (s_store_.app_settings.minimize_to_tray) {
                        ShowWindow(hwnd, SW_HIDE);
                        s_tray_.EnsureCreated(false, "Sonic_VD Remote Desktop (In Tray)");
                    } else {
                        ShowWindow(hwnd, SW_MINIMIZE);
                    }
                } else if (hit == sonic::common::TopBarBtn::Theme) {
                    auto next = sonic::common::CycleThemePreference(s_theme_pref_);
                    ApplyThemeAndRedraw(hwnd, next);
                    SONIC_LOG_ACT("ClientThemeChanged: %s", sonic::common::ThemePrefToString(next));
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

                sonic::common::DrawWindowChromeAndTopBar(
                    mem, rc_client.right, rc_client.bottom, sonic::common::ScaleDpi(kSidebarW, dpi),
                    top_lay, s_palette_, s_theme_pref_,
                    "SONIC_VD  //  REMOTE DESKTOP  v" SONIC_VD_VERSION_STR,
                    s_hovered_top_, s_fonts_.title, s_fonts_.hint, dpi);

                // Sidebar bottom info block + responsive card layout
                DialogLayout lay = ComputeDialogLayout(rc_client.right, rc_client.bottom, dpi);
                sonic::common::DrawTechCard(mem, lay.side_card, s_palette_, "UPLINK SPEC", s_fonts_.card, dpi);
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
                    sonic::common::DrawTechCard(mem, lay.h_card1l, s_palette_, "SAVED HOST PROFILES", s_fonts_.card, dpi);
                    sonic::common::DrawTechCard(mem, lay.h_card1r, s_palette_, "LAN AUTO-DISCOVERY", s_fonts_.card, dpi);
                    sonic::common::DrawTechCard(mem, lay.h_card2,  s_palette_, "TARGET IDENTITY & AUTHENTICATION", s_fonts_.card, dpi);
                    sonic::common::DrawTechCard(mem, lay.h_card3,  s_palette_, "PER-HOST DISPLAY & PERIPHERAL DEFAULTS", s_fonts_.card, dpi);
                } else if (s_active_tab_ == Tab::HostServer) {
                    sonic::common::DrawTechCard(mem, lay.hs_card1, s_palette_, "LOCAL HOST SERVER & TELEMETRY", s_fonts_.card, dpi);
                    sonic::common::DrawTechCard(mem, lay.hs_card2, s_palette_, "HOST SERVER OPTIONS", s_fonts_.card, dpi);
                    sonic::common::DrawTechCard(mem, lay.hs_card3, s_palette_, "UNIQUE CLIENT CONNECTION HISTORY", s_fonts_.card, dpi);
                } else if (s_active_tab_ == Tab::Settings) {
                    sonic::common::DrawTechCard(mem, lay.s_card1, s_palette_, "APPEARANCE & THEME", s_fonts_.card, dpi);
                    sonic::common::DrawTechCard(mem, lay.s_card2, s_palette_, "DEFAULTS FOR NEW HOSTS", s_fonts_.card, dpi);
                    sonic::common::DrawTechCard(mem, lay.s_card3, s_palette_, "DEVELOPER & TELEMETRY OPTIONS", s_fonts_.card, dpi);
                } else {
                    sonic::common::DrawTechCard(mem, lay.l_card1, s_palette_, "LIVE DIAGNOSTIC LOGS", s_fonts_.card, dpi);
                }

                // Subtle bottom-right resize grip indicator when window is not maximized
                if (!IsZoomed(hwnd)) {
                    int g_off  = sonic::common::ScaleDpi(8, dpi);
                    int g_step = sonic::common::ScaleDpi(4, dpi);
                    int g_dot  = std::max(2, sonic::common::ScaleDpi(2, dpi));
                    for (int g = 0; g < 3; ++g) {
                        for (int h_idx = 0; h_idx <= g; ++h_idx) {
                            int gx = rc_client.right - g_off - h_idx * g_step;
                            int gy = rc_client.bottom - g_off - (g - h_idx) * g_step;
                            RECT dot = { gx, gy, gx + g_dot, gy + g_dot };
                            sonic::common::FillSolidRectColor(mem, dot, s_palette_.accent_dim);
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
                if (sonic::common::HandleThemedCtlColor(msg, wparam, lparam, s_brushes_, s_palette_, r)) {
                    return r;
                }
                break;
            }

            case WM_DRAWITEM: {
                const DRAWITEMSTRUCT* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
                int id = static_cast<int>(wparam);
                sonic::common::ThemedBtnKind kind = sonic::common::ThemedBtnKind::Secondary;
                if (id == IDC_NAV_HOSTS) {
                    kind = (s_active_tab_ == Tab::Hosts) ? sonic::common::ThemedBtnKind::NavTabActive : sonic::common::ThemedBtnKind::NavTabIdle;
                } else if (id == IDC_NAV_HOST_SRV) {
                    kind = (s_active_tab_ == Tab::HostServer) ? sonic::common::ThemedBtnKind::NavTabActive : sonic::common::ThemedBtnKind::NavTabIdle;
                } else if (id == IDC_NAV_SETTINGS) {
                    kind = (s_active_tab_ == Tab::Settings) ? sonic::common::ThemedBtnKind::NavTabActive : sonic::common::ThemedBtnKind::NavTabIdle;
                } else if (id == IDC_NAV_LOGS) {
                    kind = (s_active_tab_ == Tab::Logs) ? sonic::common::ThemedBtnKind::NavTabActive : sonic::common::ThemedBtnKind::NavTabIdle;
                } else if (id == IDC_BTN_CONNECT || id == IDC_BTN_SAVE_SET || id == IDC_BTN_SAVE_HOST) {
                    kind = sonic::common::ThemedBtnKind::Primary;
                } else if (id == IDC_BTN_HOST_TOGGLE) {
                    kind = s_host_running_cached_ ? sonic::common::ThemedBtnKind::Danger : sonic::common::ThemedBtnKind::Primary;
                } else if (id == IDC_BTN_DEL_HOST || id == IDC_BTN_HOST_DISCONN) {
                    kind = sonic::common::ThemedBtnKind::Danger;
                }
                HFONT f = (id == IDC_BTN_CONNECT || id == IDC_BTN_SAVE_SET) ? s_fonts_.title : s_fonts_.body;
                sonic::common::DrawOwnerButton(dis, s_palette_, kind, f, dpi);
                return TRUE;
            }

            case WM_SYSCOMMAND:
                if ((wparam & 0xFFF0) == SC_MINIMIZE && s_store_.app_settings.minimize_to_tray) {
                    ShowWindow(hwnd, SW_HIDE);
                    s_tray_.EnsureCreated(false, "Sonic_VD Remote Desktop (In Tray)");
                    return 0;
                }
                break;

            case WM_TIMER:
                if (s_single_instance_ && s_single_instance_->PollRestoreRequested()) {
                    s_tray_.Destroy();
                    ShowWindow(hwnd, SW_SHOW);
                    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
                    SetForegroundWindow(hwnd);
                }
                {
                    auto tray_act = s_tray_.ConsumeAction();
                    if (tray_act == sonic::common::ClientTrayAction::Restore) {
                        s_tray_.Destroy();
                        ShowWindow(hwnd, SW_SHOW);
                        if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
                        SetForegroundWindow(hwnd);
                    } else if (tray_act == sonic::common::ClientTrayAction::Exit) {
                        s_config_.accepted = false;
                        DestroyWindow(hwnd);
                        return 0;
                    }
                }
                PollDiscoveryBeacons();
                if (++s_host_poll_ticks_ >= 4) {
                    s_host_poll_ticks_ = 0;
                    if (s_active_tab_ == Tab::HostServer) {
                        RefreshHostTab(false);
                    } else {
                        s_host_snap_ = sonic::common::ReadHostRuntimeSnapshot();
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
                if (s_host_feedback_ticks_ > 0 && --s_host_feedback_ticks_ == 0 && s_lbl_host_action_msg_) {
                    SetWindowTextA(s_lbl_host_action_msg_, "");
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
                        LoadHostIntoForm(p);
                        SetWindowTextA(s_lbl_host_hint_, ("Loaded saved profile: " + p.custom_name).c_str());
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                } else if (id == IDC_LAN_LIST && (code == LBN_SELCHANGE || code == LBN_DBLCLK)) {
                    int sel = static_cast<int>(SendMessageA(s_list_hosts_, LB_GETCURSEL, 0, 0));
                    if (sel >= 0 && sel < static_cast<int>(s_hosts_.size())) {
                        const auto& b = s_hosts_[static_cast<size_t>(sel)];
                        // Match existing saved profile by IP or start fresh so Save Host never clobbers another host
                        int matched_saved = -1;
                        for (size_t i = 0; i < s_store_.hosts.size(); ++i) {
                            if (s_store_.hosts[i].host_ip == b.host_ip) {
                                matched_saved = static_cast<int>(i);
                                break;
                            }
                        }
                        if (matched_saved >= 0) {
                            const auto& saved = s_store_.hosts[static_cast<size_t>(matched_saved)];
                            s_selected_host_id_ = saved.id;
                            SendMessageA(s_list_saved_, LB_SETCURSEL, matched_saved, 0);
                            LoadHostIntoForm(saved);
                            SetWindowTextA(s_edit_pin_, b.access_code);
                            SetWindowTextA(s_lbl_host_hint_, ("Matched saved host '" + saved.custom_name + "' with live PIN.").c_str());
                        } else {
                            s_selected_host_id_.clear();
                            SendMessageA(s_list_saved_, LB_SETCURSEL, static_cast<WPARAM>(-1), 0);
                            SetWindowTextA(s_edit_name_, b.hostname);
                            SetWindowTextA(s_edit_ip_, b.host_ip);
                            SetWindowTextA(s_edit_pin_, b.access_code);
                            if (b.active_monitors >= 1 && b.active_monitors <= 4) {
                                SendMessageA(s_cmb_mons_, CB_SETCURSEL, b.active_monitors - 1, 0);
                            }
                            SetWindowTextA(s_lbl_host_hint_, "Discovered LAN host selected. Click 'Save Host' to bookmark with custom options.");
                        }
                        if (code == LBN_DBLCLK) {
                            SendMessageA(hwnd, WM_COMMAND, IDC_BTN_IMPORT_LAN, 0);
                        }
                    }
                } else if (id == IDC_BTN_NEW_HOST) {
                    s_selected_host_id_.clear();
                    auto fresh = sonic::common::MakeDefaultProfileFromSettings(s_store_.app_settings);
                    fresh.host_ip.clear();
                    LoadHostIntoForm(fresh);
                    SendMessageA(s_list_saved_, LB_SETCURSEL, static_cast<WPARAM>(-1), 0);
                    SetFocus(s_edit_name_);
                    SetWindowTextA(s_lbl_host_hint_, "Enter a custom name, Host IP, and options, then click 'Save Host'.");
                } else if (id == IDC_BTN_SAVE_HOST) {
                    auto p = ReadHostFromForm();
                    if (p.host_ip.empty()) {
                        SetWindowTextA(s_lbl_host_hint_, "Enter a valid Host IP before saving.");
                        return 0;
                    }
                    s_selected_host_id_ = sonic::common::UpsertHostProfile(s_store_.hosts, p);
                    sonic::common::SaveClientProfilesToPath(s_store_, s_profiles_path_);
                    PopulateSavedHostsList();
                    SetWindowTextA(s_lbl_host_hint_, ("Saved host profile & defaults for '" + p.custom_name + "'.").c_str());
                    SONIC_LOG_ACT("SavedHostProfile: id=%s name=%s ip=%s mons=%d mic=%d webcam=%d",
                                  s_selected_host_id_.c_str(), p.custom_name.c_str(), p.host_ip.c_str(),
                                  p.num_monitors, p.enable_mic ? 1 : 0, p.enable_webcam ? 1 : 0);
                } else if (id == IDC_BTN_DEF_HOST) {
                    int sel = static_cast<int>(SendMessageA(s_list_saved_, LB_GETCURSEL, 0, 0));
                    if (sel >= 0 && sel < static_cast<int>(s_store_.hosts.size())) {
                        std::string hid = s_store_.hosts[static_cast<size_t>(sel)].id;
                        sonic::common::SetDefaultHostProfile(s_store_.hosts, hid);
                        sonic::common::SaveClientProfilesToPath(s_store_, s_profiles_path_);
                        PopulateSavedHostsList();
                        SetWindowTextA(s_lbl_host_hint_, ("Default host set to '" + s_store_.hosts[static_cast<size_t>(sel)].custom_name + "'.").c_str());
                    }
                } else if (id == IDC_BTN_DEL_HOST) {
                    int sel = static_cast<int>(SendMessageA(s_list_saved_, LB_GETCURSEL, 0, 0));
                    if (sel >= 0 && sel < static_cast<int>(s_store_.hosts.size())) {
                        std::string removed_name = s_store_.hosts[static_cast<size_t>(sel)].custom_name;
                        sonic::common::DeleteHostProfile(s_store_.hosts, s_store_.hosts[static_cast<size_t>(sel)].id);
                        sonic::common::SaveClientProfilesToPath(s_store_, s_profiles_path_);
                        int next_def = sonic::common::FindDefaultHostIndex(s_store_.hosts);
                        if (next_def >= 0) {
                            s_selected_host_id_ = s_store_.hosts[static_cast<size_t>(next_def)].id;
                            LoadHostIntoForm(s_store_.hosts[static_cast<size_t>(next_def)]);
                        } else {
                            s_selected_host_id_.clear();
                        }
                        PopulateSavedHostsList();
                        SetWindowTextA(s_lbl_host_hint_, ("Deleted saved host '" + removed_name + "'.").c_str());
                    }
                } else if (id == IDC_BTN_SCAN) {
                    s_hosts_.clear();
                    SendMessageA(s_list_hosts_, LB_RESETCONTENT, 0, 0);
                    SendDiscoveryProbe();
                    SONIC_LOG_ACT("LauncherScanNetwork");
                } else if (id == IDC_BTN_IMPORT_LAN) {
                    int sel = static_cast<int>(SendMessageA(s_list_hosts_, LB_GETCURSEL, 0, 0));
                    if (sel >= 0 && sel < static_cast<int>(s_hosts_.size())) {
                        const auto& b = s_hosts_[static_cast<size_t>(sel)];
                        auto p = sonic::common::MakeDefaultProfileFromSettings(s_store_.app_settings);
                        for (const auto& existing : s_store_.hosts) {
                            if (existing.host_ip == b.host_ip) {
                                p = existing;
                                break;
                            }
                        }
                        if (p.custom_name.empty()) p.custom_name = b.hostname[0] ? b.hostname : b.host_ip;
                        p.host_ip     = b.host_ip;
                        p.access_code = b.access_code;
                        p.num_monitors = std::clamp<int>(b.active_monitors, 1, 4);
                        s_selected_host_id_ = sonic::common::UpsertHostProfile(s_store_.hosts, p);
                        sonic::common::SaveClientProfilesToPath(s_store_, s_profiles_path_);
                        LoadHostIntoForm(p);
                        PopulateSavedHostsList();
                        SetWindowTextA(s_lbl_host_hint_, ("Saved '" + p.custom_name + "' in Saved Hosts.").c_str());
                    }
                } else if (id == IDC_RAD_MIRROR || id == IDC_RAD_RDP) {
                    bool rdp = (SendMessageA(s_rad_rdp_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    EnableWindow(s_edit_user_, rdp ? TRUE : FALSE);
                    EnableWindow(s_edit_pass_, rdp ? TRUE : FALSE);
                    SONIC_LOG_ACT("LauncherSessionMode: %s", rdp ? "RDP_LOGON" : "MIRROR");
                    if (rdp) SetFocus(s_edit_user_);
                } else if (id == IDC_RAD_THEME_SYS || id == IDC_RAD_THEME_DARK || id == IDC_RAD_THEME_LIGHT) {
                    auto next = sonic::common::ThemePreference::System;
                    if (id == IDC_RAD_THEME_DARK) next = sonic::common::ThemePreference::Dark;
                    else if (id == IDC_RAD_THEME_LIGHT) next = sonic::common::ThemePreference::Light;
                    ApplyThemeAndRedraw(hwnd, next);
                    SONIC_LOG_ACT("SettingsThemeChanged: %s", sonic::common::ThemePrefToString(next));
                } else if (id == IDC_CHK_CONSOLE) {
                    bool show = (SendMessageA(s_chk_console_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    DebugConsole::SetVisible(show);
                    SONIC_LOG_ACT("LauncherDebugConsole: %s", show ? "ON" : "OFF");
                } else if (id == IDC_CHK_ENH_LOG) {
                    bool enh = (SendMessageA(s_chk_enhanced_log_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    sonic::common::Logger::Instance().SetEnhancedLogging(enh);
                    SONIC_LOG_ACT("LauncherEnhancedLog: %s", enh ? "ON" : "OFF");
                } else if (id == IDC_BTN_SAVE_SET) {
                    SaveAppSettingsFromUi();
                    if (s_lbl_set_status_) SetWindowTextA(s_lbl_set_status_, "Settings saved to profile.");
                    SONIC_LOG_ACT("LauncherSettingsSaved: theme=%s fps_hud=%d console=%d enh_log=%d",
                                  sonic::common::ThemePrefToString(s_store_.app_settings.theme),
                                  s_store_.app_settings.show_fps_hud ? 1 : 0,
                                  s_store_.app_settings.show_debug_console ? 1 : 0,
                                  s_store_.app_settings.enhanced_logging ? 1 : 0);
                } else if (id == IDC_BTN_REFRESH_LOG) {
                    RefreshLogViewer();
                } else if (id == IDC_BTN_LOGS_DIR) {
                    SONIC_LOG_ACT("LauncherOpenLogsFolder");
                    sonic::common::OpenLogsFolderInExplorer();
                } else if (id == IDC_BTN_CLEAR_LOGS) {
                    sonic::common::ClearAllLogs();
                    SONIC_LOG_ACT("LauncherClearLogs");
                    RefreshLogViewer();
                    if (s_btn_clear_logs_) {
                        SetWindowTextA(s_btn_clear_logs_, "Logs Cleared!");
                        s_clear_feedback_ticks_ = 6;
                    }
                } else if (id == IDC_BTN_HOST_TOGGLE) {
                    bool running = s_host_snap_.agent_running || s_host_snap_.service_running;
                    bool ok = running ? sonic::common::StopHostEngineFromUi()
                                      : sonic::common::StartHostEngineFromUi();
                    SONIC_LOG_ACT("HostTabToggle: action=%s ok=%d", running ? "STOP" : "START", ok ? 1 : 0);
                    if (s_lbl_host_action_msg_) {
                        SetWindowTextA(s_lbl_host_action_msg_, ok ? (running ? "Stopping..." : "Starting...") : "Start Failed");
                        s_host_feedback_ticks_ = 8;
                    }
                    RefreshHostTab(false);
                } else if (id == IDC_BTN_HOST_DISCONN) {
                    sonic::common::SignalHostDisconnectFromUi();
                    SONIC_LOG_ACT("HostTabDisconnectClient");
                    if (s_lbl_host_action_msg_) {
                        SetWindowTextA(s_lbl_host_action_msg_, "Disconnecting...");
                        s_host_feedback_ticks_ = 8;
                    }
                } else if (id == IDC_BTN_HOST_COPY_PIN) {
                    std::string clip = (s_host_snap_.lan_ip.empty() ? "127.0.0.1" : s_host_snap_.lan_ip) +
                                       " | PIN: " +
                                       (s_host_snap_.access_pin.empty() ? "None" : s_host_snap_.access_pin);
                    if (OpenClipboard(hwnd)) {
                        EmptyClipboard();
                        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, clip.size() + 1);
                        if (hMem) {
                            void* ptr = GlobalLock(hMem);
                            if (ptr) {
                                std::memcpy(ptr, clip.c_str(), clip.size() + 1);
                                GlobalUnlock(hMem);
                            }
                            SetClipboardData(CF_TEXT, hMem);
                        }
                        CloseClipboard();
                    }
                    if (s_lbl_host_action_msg_) {
                        SetWindowTextA(s_lbl_host_action_msg_, "Copied!");
                        s_host_feedback_ticks_ = 8;
                    }
                } else if (id == IDC_CHK_HOST_STARTUP || id == IDC_CHK_HOST_CONSOLE || id == IDC_CHK_HOST_VERBOSE) {
                    bool startup = (SendMessageA(s_chk_host_startup_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    bool console = (SendMessageA(s_chk_host_console_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    bool verbose = (SendMessageA(s_chk_host_verbose_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    sonic::common::WriteHostOptionFlags(console, verbose, startup ? 1 : 0);
                    SONIC_LOG_ACT("HostTabOptions: startup=%d console=%d verbose=%d",
                                  startup ? 1 : 0, console ? 1 : 0, verbose ? 1 : 0);
                    if (s_lbl_host_action_msg_) {
                        SetWindowTextA(s_lbl_host_action_msg_, "Saved!");
                        s_host_feedback_ticks_ = 6;
                    }
                } else if (id == IDC_BTN_HOST_OPEN_LOG) {
                    std::string hlog = sonic::common::GetLogsDirectory() + "\\sonic_host.log";
                    if (GetFileAttributesA(hlog.c_str()) != INVALID_FILE_ATTRIBUTES) {
                        ShellExecuteA(hwnd, "open", hlog.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    } else {
                        sonic::common::OpenLogsFolderInExplorer();
                    }
                } else if (id == IDC_BTN_HOST_REFRESH) {
                    s_last_hist_sig_.clear();
                    RefreshHostTab(true);
                    if (s_lbl_host_action_msg_) {
                        SetWindowTextA(s_lbl_host_action_msg_, "Refreshed");
                        s_host_feedback_ticks_ = 6;
                    }
                } else if (id == IDC_BTN_HOST_CLEAR_HIST) {
                    sonic::common::ClearHostClientHistory();
                    s_last_hist_sig_.clear();
                    RefreshHostTab(false);
                    SONIC_LOG_ACT("HostTabClearHistory");
                } else if (id == IDC_BTN_CANCEL || id == IDC_BTN_HOST_CLOSE) {
                    SONIC_LOG_ACT("LauncherCancel");
                    s_config_.accepted = false;
                    DestroyWindow(hwnd);
                } else if (id == IDC_BTN_LOCAL_RES) {
                    ShowLocalResourcesModal(hwnd);
                } else if (id == IDC_CHK_MIC || id == IDC_CHK_WEBCAM) {
                    UpdateLocalResourcesSummary();
                } else if (id == IDC_CHK_MIN_TRAY) {
                    bool min_tray = (SendMessageA(s_chk_min_tray_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    s_store_.app_settings.minimize_to_tray = min_tray;
                    s_config_.minimize_to_tray = min_tray;
                } else if (id == IDC_BTN_CONNECT) {
                    auto p = ReadHostFromForm();
                    std::string resolved_password;
                    if (s_pass_is_saved_mask_ && !s_saved_pass_dpapi_hex_.empty()) {
                        sonic::common::DpapiDecryptSecretFromHex(s_saved_pass_dpapi_hex_, resolved_password);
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
                                    "Sonic_VD - Windows Logon Required",
                                    MB_ICONWARNING | MB_OK);
                        SetFocus(s_edit_user_);
                        return 0;
                    }

                    // Apply app-level developer settings + selected host settings
                    SaveAppSettingsFromUi();
                    if (!s_selected_host_id_.empty() &&
                        sonic::common::FindHostIndexById(s_store_.hosts, s_selected_host_id_) >= 0) {
                        sonic::common::UpsertHostProfile(s_store_.hosts, p);
                        sonic::common::SaveClientProfilesToPath(s_store_, s_profiles_path_);
                    }
                    ApplyProfileToConfig(p, s_config_);
                    s_config_.win_password = resolved_password;
                    if (!resolved_password.empty()) {
                        SecureZeroMemory(resolved_password.data(), resolved_password.size());
                    }
                    SONIC_LOG_ACT("LauncherConnect: name=%s host=%s monitors=%d res=%dx%d match_native=%s fullscreen=%s borderless=%s mic=%s webcam=%s hud=%s console=%s enhanced_log=%s mode=%s",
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
                s_config_.accepted = false;
                DestroyWindow(hwnd);
                return 0;

            case WM_DESTROY:
                s_tray_.Destroy();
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
    static inline sonic::common::ClientProfileStore s_store_{};
    static inline std::string s_profiles_path_;
    static inline std::string s_selected_host_id_;
    static inline sonic::common::ThemePreference s_theme_pref_ = sonic::common::ThemePreference::System;
    static inline sonic::common::ThemePalette s_palette_{};
    static inline sonic::common::ThemedBrushSet s_brushes_{};
    static inline sonic::common::TopBarBtn s_hovered_top_ = sonic::common::TopBarBtn::None;
    static inline Tab s_active_tab_ = Tab::Hosts;
    static inline HWND s_hwnd_ = nullptr;
    static inline int s_win_w_ = kMinWinW;
    static inline int s_win_h_ = kMinWinH;

    static inline SOCKET s_disc_sock_ = INVALID_SOCKET;
    static inline std::vector<HostDiscoveryBeacon> s_hosts_;

    static inline std::vector<HWND> s_tab_hosts_ctrls_;
    static inline std::vector<HWND> s_tab_host_srv_ctrls_;
    static inline std::vector<HWND> s_tab_settings_ctrls_;
    static inline std::vector<HWND> s_tab_logs_ctrls_;

    static inline HWND s_btn_nav_hosts_    = nullptr;
    static inline HWND s_btn_nav_host_srv_ = nullptr;
    static inline HWND s_btn_nav_settings_ = nullptr;
    static inline HWND s_btn_nav_logs_     = nullptr;

    static inline HWND s_list_saved_ = nullptr;
    static inline HWND s_list_hosts_ = nullptr;
    static inline HWND s_btn_new_host_ = nullptr;
    static inline HWND s_btn_save_host_ = nullptr;
    static inline HWND s_btn_def_host_ = nullptr;
    static inline HWND s_btn_del_host_ = nullptr;
    static inline HWND s_btn_scan_ = nullptr;
    static inline HWND s_btn_import_lan_ = nullptr;
    static inline HWND s_lbl_name_ = nullptr;
    static inline HWND s_edit_name_ = nullptr;
    static inline HWND s_lbl_ip_ = nullptr;
    static inline HWND s_edit_ip_ = nullptr;
    static inline HWND s_lbl_pin_ = nullptr;
    static inline HWND s_edit_pin_ = nullptr;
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
    static inline HWND s_chk_mic_ = nullptr;
    static inline HWND s_chk_webcam_ = nullptr;
    static inline HWND s_btn_local_res_ = nullptr;
    static inline HWND s_lbl_host_hint_ = nullptr;
    static inline bool s_cur_enable_host_audio_ = true;
    static inline int  s_cur_win_key_mode_ = 0;
    static inline bool s_cur_enable_clipboard_ = true;
    static inline bool s_cur_enable_printers_ = true;
    static inline bool s_cur_enable_drives_ = false;
    static inline std::string s_cur_shared_drives_ = "*";
    static inline std::string s_cur_preferred_webcam_;
    static inline bool s_cur_enable_gamepad_ = true;
    static inline bool s_cur_enable_ports_ = false;
    static inline bool s_cur_enable_sc_webauthn_ = false;
    static inline std::string s_cur_usbip_bus_ids_;
    static inline bool s_cur_enable_location_ = false;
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
    static inline sonic::common::ClientSingleInstanceGuard* s_single_instance_ = nullptr;
    static inline sonic::common::ClientTrayController s_tray_{};
    static inline HWND s_lbl_set_status_ = nullptr;
    static inline HWND s_btn_save_set_ = nullptr;

    static inline HWND s_lbl_log_path_ = nullptr;
    static inline HWND s_edit_log_view_ = nullptr;
    static inline HWND s_btn_refresh_log_ = nullptr;
    static inline HWND s_btn_logs_dir_ = nullptr;
    static inline HWND s_btn_clear_logs_ = nullptr;
    static inline int s_clear_feedback_ticks_ = 0;

    static inline HWND s_lbl_host_status_ = nullptr;
    static inline HWND s_lbl_host_ip_port_ = nullptr;
    static inline HWND s_lbl_host_displays_ = nullptr;
    static inline HWND s_lbl_host_pin_lbl_ = nullptr;
    static inline HWND s_lbl_host_pin_ = nullptr;
    static inline HWND s_lbl_host_telemetry_ = nullptr;
    static inline HWND s_lbl_host_action_msg_ = nullptr;
    static inline HWND s_btn_host_toggle_ = nullptr;
    static inline HWND s_btn_host_disconn_ = nullptr;
    static inline HWND s_btn_host_copy_pin_ = nullptr;
    static inline HWND s_chk_host_startup_ = nullptr;
    static inline HWND s_chk_host_console_ = nullptr;
    static inline HWND s_chk_host_verbose_ = nullptr;
    static inline HWND s_btn_host_open_log_ = nullptr;
    static inline HWND s_lv_host_history_ = nullptr;
    static inline HWND s_btn_host_refresh_ = nullptr;
    static inline HWND s_btn_host_clear_hist_ = nullptr;
    static inline HWND s_btn_host_close_ = nullptr;
    static inline sonic::common::HostRuntimeSnapshot s_host_snap_{};
    static inline std::vector<std::string> s_local_ips_cache_;
    static inline bool s_host_running_cached_ = false;
    static inline std::string s_last_hist_sig_;
    static inline std::string s_prev_side_sig_;
    static inline int s_host_poll_ticks_ = 0;
    static inline int s_host_feedback_ticks_ = 0;

    struct FixedDipCtrl {
        HWND hwnd = nullptr;
        int x = 0, y = 0, w = 0, h = 0;
    };
    static inline int s_dpi_ = 96;
    static inline std::vector<FixedDipCtrl> s_fixed_dip_ctrls_;
    static inline sonic::common::UiFontSet s_fonts_{};
};

} // namespace sonic::client
