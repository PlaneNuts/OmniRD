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

#include "client_profiles.hpp"
#include "debug_console.hpp"
#include "protocol.h"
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
    bool        enable_webcam = false;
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
    static bool Show(ClientConnectionConfig& config) {
        s_config_ = config;
        s_config_.accepted = false;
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
        wc.lpfnWndProc = DialogWndProc;
        wc.hInstance = GetModuleHandleA(nullptr);
        wc.hIcon = LoadIconA(wc.hInstance, MAKEINTRESOURCEA(1));
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = "SonicVDClientLauncherV2";
        RegisterClassExA(&wc);

        int screen_w = GetSystemMetrics(SM_CXSCREEN);
        int screen_h = GetSystemMetrics(SM_CYSCREEN);
        int pos_x = std::max(0, (screen_w - kWinW) / 2);
        int pos_y = std::max(0, (screen_h - kWinH) / 2);

        HWND hwnd = CreateWindowExA(
            WS_EX_APPWINDOW,
            wc.lpszClassName,
            "Sonic_VD v" SONIC_VD_VERSION_STR,
            WS_POPUP | WS_MINIMIZEBOX | WS_SYSMENU,
            pos_x, pos_y, kWinW, kWinH,
            nullptr, nullptr, wc.hInstance, nullptr);

        s_hwnd_ = hwnd;
        sonic::common::ApplyModernWindowChrome(hwnd, s_palette_, 14, true);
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
        s_hwnd_ = nullptr;
        config = s_config_;
        return s_config_.accepted;
    }

private:
    enum class Tab { Hosts = 0, HostServer = 1, Settings = 2, Logs = 3 };

    static constexpr int kWinW      = 860;
    static constexpr int kWinH      = 680;
    static constexpr int kTopBarH   = 42;
    static constexpr int kSidebarW  = 176;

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
        cfg.host_custom_name = p.custom_name;
        cfg.host_ip          = p.host_ip;
        cfg.video_port       = p.video_port > 0 ? p.video_port : DEFAULT_VIDEO_UDP_PORT;
        cfg.input_port       = p.input_port > 0 ? p.input_port : DEFAULT_INPUT_UDP_PORT;
        cfg.access_code      = p.access_code;
        cfg.rdp_user_logon   = p.rdp_user_logon;
        cfg.win_username     = p.win_username;
        cfg.win_password.clear();
        cfg.num_monitors     = std::clamp(p.num_monitors, 1, 4);
        cfg.win_width        = p.win_width;
        cfg.win_height       = p.win_height;
        cfg.match_host_native = p.match_host_native;
        cfg.start_fullscreen = p.start_fullscreen;
        cfg.borderless       = p.borderless;
        cfg.enable_mic       = p.enable_mic;
        cfg.enable_webcam    = p.enable_webcam;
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

    static void LoadHostIntoForm(const sonic::common::SavedHostProfile& p) {
        SetWindowTextA(s_edit_name_, p.custom_name.c_str());
        SetWindowTextA(s_edit_ip_, p.host_ip.c_str());
        SetWindowTextA(s_edit_pin_, p.access_code.c_str());
        SendMessageA(s_rad_mirror_, BM_SETCHECK, p.rdp_user_logon ? BST_UNCHECKED : BST_CHECKED, 0);
        SendMessageA(s_rad_rdp_, BM_SETCHECK, p.rdp_user_logon ? BST_CHECKED : BST_UNCHECKED, 0);
        SetWindowTextA(s_edit_user_, p.win_username.c_str());
        SetWindowTextA(s_edit_pass_, "");
        EnableWindow(s_edit_user_, p.rdp_user_logon ? TRUE : FALSE);
        EnableWindow(s_edit_pass_, p.rdp_user_logon ? TRUE : FALSE);
        SendMessageA(s_cmb_mons_, CB_SETCURSEL, std::clamp(p.num_monitors - 1, 0, 3), 0);
        SendMessageA(s_cmb_res_, CB_SETCURSEL, std::clamp(p.res_preset, 0, 5), 0);
        SendMessageA(s_chk_border_, BM_SETCHECK, p.borderless ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageA(s_chk_mic_, BM_SETCHECK, p.enable_mic ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageA(s_chk_webcam_, BM_SETCHECK, p.enable_webcam ? BST_CHECKED : BST_UNCHECKED, 0);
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

        int mon_sel = static_cast<int>(SendMessageA(s_cmb_mons_, CB_GETCURSEL, 0, 0));
        p.num_monitors = std::clamp(mon_sel + 1, 1, 4);

        int res_sel = static_cast<int>(SendMessageA(s_cmb_res_, CB_GETCURSEL, 0, 0));
        sonic::common::ApplyResPresetToProfile(p, res_sel);
        if (!p.start_fullscreen) {
            p.borderless = (SendMessageA(s_chk_border_, BM_GETCHECK, 0, 0) == BST_CHECKED);
        }
        p.enable_mic    = (SendMessageA(s_chk_mic_, BM_GETCHECK, 0, 0) == BST_CHECKED);
        p.enable_webcam = (SendMessageA(s_chk_webcam_, BM_GETCHECK, 0, 0) == BST_CHECKED);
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
        s_fonts_.Rebuild(s_palette_.is_dark);
        sonic::common::ApplyModernWindowChrome(hwnd, s_palette_, 14, true);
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

        reg(AddOwnerBtn(hwnd, "+ New",      IDC_BTN_NEW_HOST,  206, 165, 66, 28, sonic::common::UiFontRole::Small));
        reg(AddOwnerBtn(hwnd, "Save Host",  IDC_BTN_SAVE_HOST, 276, 165, 84, 28, sonic::common::UiFontRole::Small));
        reg(AddOwnerBtn(hwnd, "Set Default",IDC_BTN_DEF_HOST,  364, 165, 76, 28, sonic::common::UiFontRole::Small));
        reg(AddOwnerBtn(hwnd, "Delete",     IDC_BTN_DEL_HOST,  444, 165, 56, 28, sonic::common::UiFontRole::Small));

        // Card 1R: LAN Discovery
        s_list_hosts_ = reg(CreateWindowExA(WS_EX_CLIENTEDGE, "LISTBOX", nullptr,
                                            WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                                            536, 86, 294, 72, hwnd, reinterpret_cast<HMENU>(IDC_LAN_LIST), nullptr, nullptr));
        sonic::common::SetCtrlFont(s_list_hosts_, s_fonts_, sonic::common::UiFontRole::Small);

        reg(AddOwnerBtn(hwnd, "Scan LAN",          IDC_BTN_SCAN,       536, 165, 118, 28, sonic::common::UiFontRole::Small));
        reg(AddOwnerBtn(hwnd, "+ Import to Saved", IDC_BTN_IMPORT_LAN, 660, 165, 170, 28, sonic::common::UiFontRole::Small));

        // Card 2: Target Connection & Authentication
        reg(AddLabel(hwnd, "Custom Name:", 206, 250, 96, 20));
        s_edit_name_ = reg(CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", s_config_.host_custom_name.c_str(),
                                           WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
                                           304, 248, 166, 24, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_NAME), nullptr, nullptr));
        reg(AddLabel(hwnd, "Host IP:", 482, 250, 56, 20));
        s_edit_ip_ = reg(CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", s_config_.host_ip.c_str(),
                                         WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
                                         540, 248, 138, 24, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_IP), nullptr, nullptr));
        reg(AddLabel(hwnd, "PIN:", 688, 250, 32, 20));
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

        reg(AddLabel(hwnd, "User / Domain:", 206, 320, 100, 20));
        s_edit_user_ = reg(CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", s_config_.win_username.c_str(),
                                           WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
                                           308, 318, 201, 24, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_USER), nullptr, nullptr));
        reg(AddLabel(hwnd, "Password:", 522, 320, 68, 20));
        s_edit_pass_ = reg(CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", "",
                                           WS_CHILD | WS_VISIBLE | ES_PASSWORD | ES_AUTOHSCROLL | WS_TABSTOP,
                                           592, 318, 236, 24, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_PASS), nullptr, nullptr));
        sonic::common::SetCtrlFont(s_edit_user_, s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_edit_pass_, s_fonts_, sonic::common::UiFontRole::Body);

        reg(AddLabel(hwnd, "Saves custom name, IP, PIN, mode & username per host (passwords are prompted securely at connect).",
                     206, 352, 624, 20, 1, sonic::common::UiFontRole::Small));

        // Card 3: Per-Host Display & Peripheral Defaults
        reg(AddLabel(hwnd, "Monitors to Open:", 206, 434, 122, 20));
        s_cmb_mons_ = reg(CreateWindowExA(0, "COMBOBOX", nullptr, WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST,
                                          332, 430, 128, 120, hwnd, reinterpret_cast<HMENU>(IDC_CMB_MONS), nullptr, nullptr));
        sonic::common::SetCtrlFont(s_cmb_mons_, s_fonts_, sonic::common::UiFontRole::Body);
        PopulateMonitorsCombo(s_cmb_mons_, s_config_.num_monitors);

        reg(AddLabel(hwnd, "Display Mode:", 480, 434, 96, 20));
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
                                            206, 500, 340, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_WEBCAM), nullptr, nullptr));
        sonic::common::SetCtrlFont(s_chk_border_, s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_chk_mic_,    s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_chk_webcam_, s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::TagControlSurface(s_chk_border_, 1);
        sonic::common::TagControlSurface(s_chk_mic_, 1);
        sonic::common::TagControlSurface(s_chk_webcam_, 1);

        s_lbl_host_hint_ = reg(AddLabel(hwnd, "Tip: Click 'Save Host' above to store these display & peripheral options for this host.",
                                        206, 540, 620, 20, 1, sonic::common::UiFontRole::Small));

        // Footer
        reg(AddOwnerBtn(hwnd, "CONNECT TO HOST", IDC_BTN_CONNECT, 566, 606, 170, 40, sonic::common::UiFontRole::Title));
        reg(AddOwnerBtn(hwnd, "Cancel",          IDC_BTN_CANCEL,  746, 606, 98,  40, sonic::common::UiFontRole::Body));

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

        // Card 1: Theme Engine
        s_rad_theme_sys_ = reg(CreateWindowExA(0, "BUTTON", "Match Windows OS Theme (Default)",
                                               WS_CHILD | BS_AUTORADIOBUTTON | WS_GROUP,
                                               208, 92, 340, 24, hwnd, reinterpret_cast<HMENU>(IDC_RAD_THEME_SYS), nullptr, nullptr));
        s_rad_theme_dark_ = reg(CreateWindowExA(0, "BUTTON", "Dark Theme (Obsidian & Neon Green)",
                                                WS_CHILD | BS_AUTORADIOBUTTON,
                                                208, 122, 340, 24, hwnd, reinterpret_cast<HMENU>(IDC_RAD_THEME_DARK), nullptr, nullptr));
        s_rad_theme_light_ = reg(CreateWindowExA(0, "BUTTON", "Light Theme (Crisp Mint & Emerald)",
                                                 WS_CHILD | BS_AUTORADIOBUTTON,
                                                 208, 152, 340, 24, hwnd, reinterpret_cast<HMENU>(IDC_RAD_THEME_LIGHT), nullptr, nullptr));
        sonic::common::SetCtrlFont(s_rad_theme_sys_,   s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_rad_theme_dark_,  s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_rad_theme_light_, s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::TagControlSurface(s_rad_theme_sys_, 1);
        sonic::common::TagControlSurface(s_rad_theme_dark_, 1);
        sonic::common::TagControlSurface(s_rad_theme_light_, 1);

        SendMessageA(s_rad_theme_sys_,   BM_SETCHECK, s_theme_pref_ == sonic::common::ThemePreference::System ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageA(s_rad_theme_dark_,  BM_SETCHECK, s_theme_pref_ == sonic::common::ThemePreference::Dark ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageA(s_rad_theme_light_, BM_SETCHECK, s_theme_pref_ == sonic::common::ThemePreference::Light ? BST_CHECKED : BST_UNCHECKED, 0);

        reg(AddLabel(hwnd, "Applies rounded theme styling across Client, Host Dashboard, Installer, and stream HUD.",
                     208, 186, 615, 20, 1, sonic::common::UiFontRole::Small));

        // Card 2: Defaults for Newly Added Hosts
        reg(AddLabel(hwnd, "Default Monitors:", 208, 282, 118, 20));
        s_cmb_def_mons_ = reg(CreateWindowExA(0, "COMBOBOX", nullptr, WS_CHILD | CBS_DROPDOWNLIST,
                                              330, 278, 130, 120, hwnd, reinterpret_cast<HMENU>(IDC_CMB_DEF_MONS), nullptr, nullptr));
        sonic::common::SetCtrlFont(s_cmb_def_mons_, s_fonts_, sonic::common::UiFontRole::Body);
        PopulateMonitorsCombo(s_cmb_def_mons_, s_store_.app_settings.default_monitors);

        reg(AddLabel(hwnd, "Default Mode:", 482, 282, 92, 20));
        s_cmb_def_res_ = reg(CreateWindowExA(0, "COMBOBOX", nullptr, WS_CHILD | CBS_DROPDOWNLIST,
                                             578, 278, 248, 160, hwnd, reinterpret_cast<HMENU>(IDC_CMB_DEF_RES), nullptr, nullptr));
        sonic::common::SetCtrlFont(s_cmb_def_res_, s_fonts_, sonic::common::UiFontRole::Body);
        PopulatePresetCombo(s_cmb_def_res_, s_store_.app_settings.default_res_preset);

        s_chk_def_border_ = reg(CreateWindowExA(0, "BUTTON", "Borderless Windows by default",
                                                WS_CHILD | BS_AUTOCHECKBOX,
                                                208, 318, 240, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_DEF_BORDER), nullptr, nullptr));
        s_chk_def_mic_ = reg(CreateWindowExA(0, "BUTTON", "Pass Through Microphone by default",
                                             WS_CHILD | BS_AUTOCHECKBOX,
                                             472, 318, 300, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_DEF_MIC), nullptr, nullptr));
        s_chk_def_webcam_ = reg(CreateWindowExA(0, "BUTTON", "Pass Through Local Webcam + Gamepads by default",
                                                WS_CHILD | BS_AUTOCHECKBOX,
                                                208, 350, 360, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_DEF_WEBCAM), nullptr, nullptr));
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
        s_chk_fps_ = reg(CreateWindowExA(0, "BUTTON", "Show Real-Time FPS & Latency Overlay (F7 / Top Bar)",
                                         WS_CHILD | BS_AUTOCHECKBOX,
                                         208, 458, 520, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_FPS), nullptr, nullptr));
        s_chk_console_ = reg(CreateWindowExA(0, "BUTTON", "Show Debug Console Window (CMD Output / F12)",
                                             WS_CHILD | BS_AUTOCHECKBOX,
                                             208, 490, 520, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_CONSOLE), nullptr, nullptr));
        s_chk_enhanced_log_ = reg(CreateWindowExA(0, "BUTTON", "Enable Enhanced Diagnostic Logging (Verbose)",
                                                  WS_CHILD | BS_AUTOCHECKBOX,
                                                  208, 522, 520, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_ENH_LOG), nullptr, nullptr));
        sonic::common::SetCtrlFont(s_chk_fps_,          s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_chk_console_,      s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_chk_enhanced_log_, s_fonts_, sonic::common::UiFontRole::Body);
        SendMessageA(s_chk_fps_,          BM_SETCHECK, s_config_.show_fps_hud ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageA(s_chk_console_,      BM_SETCHECK, s_config_.show_debug_console ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageA(s_chk_enhanced_log_, BM_SETCHECK, s_config_.enhanced_logging ? BST_CHECKED : BST_UNCHECKED, 0);
        sonic::common::TagControlSurface(s_chk_fps_, 1);
        sonic::common::TagControlSurface(s_chk_console_, 1);
        sonic::common::TagControlSurface(s_chk_enhanced_log_, 1);

        s_lbl_set_status_ = reg(AddLabel(hwnd, "", 208, 616, 400, 22, 0, sonic::common::UiFontRole::Small));
        reg(AddOwnerBtn(hwnd, "Save Settings", IDC_BTN_SAVE_SET, 654, 606, 188, 38, sonic::common::UiFontRole::Title));
    }

    static void CreateLogsControls(HWND hwnd) {
        auto reg = [](HWND h) { s_tab_logs_ctrls_.push_back(h); return h; };

        s_lbl_log_path_ = reg(AddLabel(hwnd, "Active Log: Initializing...", 206, 86, 622, 20, 1, sonic::common::UiFontRole::Small));
        s_edit_log_view_ = reg(CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", "",
                                               WS_CHILD | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL | ES_AUTOHSCROLL,
                                               206, 110, 622, 460, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_LOG_VIEW), nullptr, nullptr));
        sonic::common::SetCtrlFont(s_edit_log_view_, s_fonts_, sonic::common::UiFontRole::Mono);

        reg(AddOwnerBtn(hwnd, "Refresh Preview", IDC_BTN_REFRESH_LOG, 194, 606, 150, 38));
        reg(AddOwnerBtn(hwnd, "Open Logs Folder", IDC_BTN_LOGS_DIR,   354, 606, 165, 38));
        s_btn_clear_logs_ = reg(AddOwnerBtn(hwnd, "Clear Logs", IDC_BTN_CLEAR_LOGS, 529, 606, 130, 38));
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
        reg(AddLabel(hwnd, "Session PIN:", 558, 113, 86, 20, 1));
        s_lbl_host_pin_      = reg(AddEllipsisLabel(hwnd, "----", 648, 111, 182, 24, sonic::common::UiFontRole::Title));
        s_lbl_host_telemetry_ = reg(AddEllipsisLabel(hwnd, "Telemetry: Waiting for connection...", 206, 139, 624, 20, sonic::common::UiFontRole::Small));

        s_btn_host_toggle_  = reg(AddOwnerBtn(hwnd, "Start Host Server", IDC_BTN_HOST_TOGGLE,   206, 166, 178, 34, sonic::common::UiFontRole::Body));
        s_btn_host_disconn_ = reg(AddOwnerBtn(hwnd, "Disconnect Client", IDC_BTN_HOST_DISCONN,  396, 166, 164, 34, sonic::common::UiFontRole::Body));
        reg(AddOwnerBtn(hwnd, "Copy IP & PIN", IDC_BTN_HOST_COPY_PIN, 572, 166, 140, 34, sonic::common::UiFontRole::Body));
        s_lbl_host_action_msg_ = reg(AddEllipsisLabel(hwnd, "", 722, 173, 108, 20, sonic::common::UiFontRole::Small));

        // Card 2: Host Server Options ({ 192, 224, 844, 338 })
        s_chk_host_startup_ = reg(CreateWindowExA(0, "BUTTON", "Run Host at Windows Startup (Pre-logon && Lock Screen)",
                                                  WS_CHILD | BS_AUTOCHECKBOX | WS_TABSTOP,
                                                  206, 256, 456, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_HOST_STARTUP), nullptr, nullptr));
        s_chk_host_console_ = reg(CreateWindowExA(0, "BUTTON", "Show Host Debug Console (CMD)",
                                                  WS_CHILD | BS_AUTOCHECKBOX | WS_TABSTOP,
                                                  206, 282, 360, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_HOST_CONSOLE), nullptr, nullptr));
        s_chk_host_verbose_ = reg(CreateWindowExA(0, "BUTTON", "Enable Enhanced Host Logging (Verbose)",
                                                  WS_CHILD | BS_AUTOCHECKBOX | WS_TABSTOP,
                                                  206, 308, 390, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_HOST_VERBOSE), nullptr, nullptr));
        sonic::common::SetCtrlFont(s_chk_host_startup_, s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_chk_host_console_, s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::SetCtrlFont(s_chk_host_verbose_, s_fonts_, sonic::common::UiFontRole::Body);
        sonic::common::TagControlSurface(s_chk_host_startup_, 1);
        sonic::common::TagControlSurface(s_chk_host_console_, 1);
        sonic::common::TagControlSurface(s_chk_host_verbose_, 1);

        reg(AddOwnerBtn(hwnd, "Open Host Log", IDC_BTN_HOST_OPEN_LOG, 676, 276, 154, 34, sonic::common::UiFontRole::Small));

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
        reg(AddOwnerBtn(hwnd, "Refresh Status",       IDC_BTN_HOST_REFRESH,    194, 606, 150, 38));
        reg(AddOwnerBtn(hwnd, "Clear Client History", IDC_BTN_HOST_CLEAR_HIST, 354, 606, 180, 38));
        reg(AddOwnerBtn(hwnd, "Close",                IDC_BTN_HOST_CLOSE,      746, 606, 98,  38));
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

        s_config_.show_fps_hud       = s.show_fps_hud;
        s_config_.show_debug_console = s.show_debug_console;
        s_config_.enhanced_logging   = s.enhanced_logging;
        DebugConsole::SetVisible(s.show_debug_console);
        sonic::common::Logger::Instance().SetEnhancedLogging(s.enhanced_logging);
        sonic::common::SaveThemePreference(s.theme);
        sonic::common::SaveClientProfilesToPath(s_store_, s_profiles_path_);
    }

    static LRESULT CALLBACK DialogWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        sonic::common::TopBarLayout top_lay = sonic::common::ComputeTopBarLayout(kWinW, kTopBarH, true);

        switch (msg) {
            case WM_CREATE: {
                s_fonts_.Rebuild(s_palette_.is_dark);

                s_btn_nav_hosts_    = AddOwnerBtn(hwnd, "Connect",  IDC_NAV_HOSTS,    12, 62,  152, 40, sonic::common::UiFontRole::Body);
                s_btn_nav_host_srv_ = AddOwnerBtn(hwnd, "Host",     IDC_NAV_HOST_SRV, 12, 110, 152, 40, sonic::common::UiFontRole::Body);
                s_btn_nav_settings_ = AddOwnerBtn(hwnd, "Settings", IDC_NAV_SETTINGS, 12, 158, 152, 40, sonic::common::UiFontRole::Body);
                s_btn_nav_logs_     = AddOwnerBtn(hwnd, "Logs",     IDC_NAV_LOGS,     12, 206, 152, 40, sonic::common::UiFontRole::Body);

                CreateHostsControls(hwnd);
                CreateHostServerControls(hwnd);
                CreateSettingsControls(hwnd);
                CreateLogsControls(hwnd);
                SwitchTab(s_active_tab_);
                return 0;
            }

            case WM_NCHITTEST: {
                POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
                ScreenToClient(hwnd, &pt);
                if (pt.y >= 0 && pt.y < kTopBarH &&
                    sonic::common::HitTestTopBarButtons(top_lay, pt) == sonic::common::TopBarBtn::None) {
                    return HTCAPTION;
                }
                return HTCLIENT;
            }

            case WM_NCMOUSEMOVE:
                if (s_hovered_top_ != sonic::common::TopBarBtn::None) {
                    s_hovered_top_ = sonic::common::TopBarBtn::None;
                    RECT bar_rc = { 0, 0, kWinW, kTopBarH };
                    InvalidateRect(hwnd, &bar_rc, FALSE);
                }
                return 0;

            case WM_MOUSEMOVE: {
                POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
                auto h = sonic::common::HitTestTopBarButtons(top_lay, pt);
                if (h != s_hovered_top_) {
                    s_hovered_top_ = h;
                    RECT bar_rc = { 0, 0, kWinW, kTopBarH };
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
                    ShowWindow(hwnd, SW_MINIMIZE);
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
                    mem, rc_client.right, rc_client.bottom, kSidebarW,
                    top_lay, s_palette_, s_theme_pref_,
                    "SONIC_VD  //  REMOTE DESKTOP  v" SONIC_VD_VERSION_STR,
                    s_hovered_top_, s_fonts_.title, s_fonts_.hint);

                // Sidebar bottom info block
                RECT side_card = { 12, 504, kSidebarW - 12, kWinH - 14 };
                sonic::common::DrawTechCard(mem, side_card, s_palette_, "UPLINK SPEC", s_fonts_.card);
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
                RECT side_txt_rc = { 22, 534, kSidebarW - 22, kWinH - 22 };
                DrawTextA(mem, info_txt.c_str(), -1, &side_txt_rc, DT_LEFT | DT_WORDBREAK | DT_END_ELLIPSIS | DT_NOPREFIX);
                SelectObject(mem, old_sf);

                if (s_active_tab_ == Tab::Hosts) {
                    sonic::common::DrawTechCard(mem, { 192, 56, 514, 204 }, s_palette_, "SAVED HOST PROFILES", s_fonts_.card);
                    sonic::common::DrawTechCard(mem, { 524, 56, 844, 204 }, s_palette_, "LAN AUTO-DISCOVERY", s_fonts_.card);
                    sonic::common::DrawTechCard(mem, { 192, 216, 844, 384 }, s_palette_, "TARGET IDENTITY & AUTHENTICATION", s_fonts_.card);
                    sonic::common::DrawTechCard(mem, { 192, 396, 844, 584 }, s_palette_, "PER-HOST DISPLAY & PERIPHERAL DEFAULTS", s_fonts_.card);
                } else if (s_active_tab_ == Tab::HostServer) {
                    sonic::common::DrawTechCard(mem, { 192, 56,  844, 214 }, s_palette_, "LOCAL HOST SERVER & TELEMETRY", s_fonts_.card);
                    sonic::common::DrawTechCard(mem, { 192, 224, 844, 338 }, s_palette_, "HOST SERVER OPTIONS", s_fonts_.card);
                    sonic::common::DrawTechCard(mem, { 192, 348, 844, 592 }, s_palette_, "UNIQUE CLIENT CONNECTION HISTORY", s_fonts_.card);
                } else if (s_active_tab_ == Tab::Settings) {
                    sonic::common::DrawTechCard(mem, { 192, 56, 844, 224 }, s_palette_, "APPEARANCE & THEME", s_fonts_.card);
                    sonic::common::DrawTechCard(mem, { 192, 238, 844, 404 }, s_palette_, "DEFAULTS FOR NEW HOSTS", s_fonts_.card);
                    sonic::common::DrawTechCard(mem, { 192, 418, 844, 584 }, s_palette_, "DEVELOPER & TELEMETRY OPTIONS", s_fonts_.card);
                } else {
                    sonic::common::DrawTechCard(mem, { 192, 56, 844, 584 }, s_palette_, "LIVE DIAGNOSTIC LOGS", s_fonts_.card);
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
                sonic::common::DrawOwnerButton(dis, s_palette_, kind, f);
                return TRUE;
            }

            case WM_TIMER:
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
                    std::string side_sig = GetLocalMachineDisplayIp() + "|" + std::to_string(conn_cnt);
                    if (side_sig != s_prev_side_sig_) {
                        s_prev_side_sig_ = std::move(side_sig);
                        RECT side_rc = { 12, 504, kSidebarW - 12, kWinH - 14 };
                        InvalidateRect(hwnd, &side_rc, FALSE);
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
                } else if (id == IDC_BTN_CONNECT) {
                    auto p = ReadHostFromForm();
                    char pass_buf[128] = "";
                    GetWindowTextA(s_edit_pass_, pass_buf, sizeof(pass_buf));

                    if (p.rdp_user_logon && p.win_username.empty()) {
                        MessageBoxA(hwnd,
                                    "Please enter a Windows or Active Directory username for Windows Logon.",
                                    "Sonic_VD - Windows Logon Required",
                                    MB_ICONWARNING | MB_OK);
                        SetFocus(s_edit_user_);
                        return 0;
                    }

                    // Apply app-level developer settings + selected host settings
                    SaveAppSettingsFromUi();
                    ApplyProfileToConfig(p, s_config_);
                    s_config_.win_password = pass_buf;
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
    static inline HWND s_edit_name_ = nullptr;
    static inline HWND s_edit_ip_ = nullptr;
    static inline HWND s_edit_pin_ = nullptr;
    static inline HWND s_rad_mirror_ = nullptr;
    static inline HWND s_rad_rdp_ = nullptr;
    static inline HWND s_edit_user_ = nullptr;
    static inline HWND s_edit_pass_ = nullptr;
    static inline HWND s_cmb_mons_ = nullptr;
    static inline HWND s_cmb_res_ = nullptr;
    static inline HWND s_chk_border_ = nullptr;
    static inline HWND s_chk_mic_ = nullptr;
    static inline HWND s_chk_webcam_ = nullptr;
    static inline HWND s_lbl_host_hint_ = nullptr;

    static inline HWND s_rad_theme_sys_ = nullptr;
    static inline HWND s_rad_theme_dark_ = nullptr;
    static inline HWND s_rad_theme_light_ = nullptr;
    static inline HWND s_cmb_def_mons_ = nullptr;
    static inline HWND s_cmb_def_res_ = nullptr;
    static inline HWND s_chk_def_border_ = nullptr;
    static inline HWND s_chk_def_mic_ = nullptr;
    static inline HWND s_chk_def_webcam_ = nullptr;
    static inline HWND s_chk_fps_ = nullptr;
    static inline HWND s_chk_console_ = nullptr;
    static inline HWND s_chk_enhanced_log_ = nullptr;
    static inline HWND s_lbl_set_status_ = nullptr;

    static inline HWND s_lbl_log_path_ = nullptr;
    static inline HWND s_edit_log_view_ = nullptr;
    static inline HWND s_btn_clear_logs_ = nullptr;
    static inline int s_clear_feedback_ticks_ = 0;

    static inline HWND s_lbl_host_status_ = nullptr;
    static inline HWND s_lbl_host_ip_port_ = nullptr;
    static inline HWND s_lbl_host_displays_ = nullptr;
    static inline HWND s_lbl_host_pin_ = nullptr;
    static inline HWND s_lbl_host_telemetry_ = nullptr;
    static inline HWND s_lbl_host_action_msg_ = nullptr;
    static inline HWND s_btn_host_toggle_ = nullptr;
    static inline HWND s_btn_host_disconn_ = nullptr;
    static inline HWND s_chk_host_startup_ = nullptr;
    static inline HWND s_chk_host_console_ = nullptr;
    static inline HWND s_chk_host_verbose_ = nullptr;
    static inline HWND s_lv_host_history_ = nullptr;
    static inline sonic::common::HostRuntimeSnapshot s_host_snap_{};
    static inline std::vector<std::string> s_local_ips_cache_;
    static inline bool s_host_running_cached_ = false;
    static inline std::string s_last_hist_sig_;
    static inline std::string s_prev_side_sig_;
    static inline int s_host_poll_ticks_ = 0;
    static inline int s_host_feedback_ticks_ = 0;

    static inline sonic::common::UiFontSet s_fonts_{};
};

} // namespace sonic::client
