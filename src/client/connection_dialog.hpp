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

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "debug_console.hpp"
#include "protocol.h"
#include "version.h"
#include "../common/logger.hpp"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace sonic::client {

struct ClientConnectionConfig {
    bool        accepted = false;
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
};

class ClientLauncherDialog {
public:
    static bool Show(ClientConnectionConfig& config) {
        s_config_ = config;
        s_config_.accepted = false;
        s_hosts_.clear();

        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);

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
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW);
        wc.lpszClassName = "SonicVDClientLauncher";
        RegisterClassExA(&wc);

        HWND hwnd = CreateWindowExA(
            WS_EX_APPWINDOW,
            wc.lpszClassName,
            "Sonic_VD Client v" SONIC_VD_VERSION_STR " - Connect to Remote Host",
            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
            CW_USEDEFAULT, CW_USEDEFAULT, 595, 702,
            nullptr, nullptr, wc.hInstance, nullptr);

        ShowWindow(hwnd, SW_SHOW);
        UpdateWindow(hwnd);

        SendDiscoveryProbe();
        SetTimer(hwnd, 1, 250, nullptr);

        MSG msg;
        while (GetMessageA(&msg, nullptr, 0, 0) > 0) {
            // Infallible Tab key switching between connection fields (especially User <-> Password)
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_TAB) {
                HWND focused = GetFocus();
                bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                if (focused == s_edit_user_ || msg.hwnd == s_edit_user_) {
                    HWND target = shift ? s_edit_pin_ : s_edit_pass_;
                    SetFocus(target);
                    SendMessageA(target, EM_SETSEL, 0, -1);
                    continue;
                } else if (focused == s_edit_pass_ || msg.hwnd == s_edit_pass_) {
                    if (shift) {
                        SetFocus(s_edit_user_);
                        SendMessageA(s_edit_user_, EM_SETSEL, 0, -1);
                    } else {
                        SetFocus(s_cmb_mons_);
                    }
                    continue;
                } else if (focused == s_edit_ip_ || msg.hwnd == s_edit_ip_) {
                    if (!shift) {
                        SetFocus(s_edit_pin_);
                        SendMessageA(s_edit_pin_, EM_SETSEL, 0, -1);
                    }
                    continue;
                } else if (focused == s_edit_pin_ || msg.hwnd == s_edit_pin_) {
                    if (shift) {
                        SetFocus(s_edit_ip_);
                        SendMessageA(s_edit_ip_, EM_SETSEL, 0, -1);
                    } else {
                        if (s_config_.rdp_user_logon) {
                            SetFocus(s_edit_user_);
                            SendMessageA(s_edit_user_, EM_SETSEL, 0, -1);
                        } else {
                            SetFocus(s_cmb_mons_);
                        }
                    }
                    continue;
                }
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

        config = s_config_;
        return s_config_.accepted;
    }

private:
    static constexpr int IDC_HOST_LIST   = 301;
    static constexpr int IDC_BTN_SCAN    = 302;
    static constexpr int IDC_EDIT_IP     = 303;
    static constexpr int IDC_EDIT_PIN    = 304;
    static constexpr int IDC_CMB_MONS    = 305;
    static constexpr int IDC_CMB_RES     = 306;
    static constexpr int IDC_CHK_BORDER  = 307;
    static constexpr int IDC_CHK_MIC     = 308;
    static constexpr int IDC_CHK_WEBCAM  = 309;
    static constexpr int IDC_BTN_CONNECT = 310;
    static constexpr int IDC_BTN_CANCEL  = 311;
    static constexpr int IDC_CHK_CONSOLE = 312;
    static constexpr int IDC_RAD_MIRROR  = 313;
    static constexpr int IDC_RAD_RDP     = 314;
    static constexpr int IDC_EDIT_USER   = 315;
    static constexpr int IDC_EDIT_PASS   = 316;
    static constexpr int IDC_CHK_FPS     = 317;
    static constexpr int IDC_BTN_LOGS       = 318;
    static constexpr int IDC_CHK_ENHANCED_LOG = 319;
    static constexpr int IDC_BTN_CLEAR_LOGS = 320;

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

    static void PollDiscoveryBeacons() {
        if (s_disc_sock_ == INVALID_SOCKET) return;
        while (true) {
            HostDiscoveryBeacon beacon = {};
            sockaddr_in sender = {};
            int sender_len = sizeof(sender);
            int r = recvfrom(s_disc_sock_, reinterpret_cast<char*>(&beacon), sizeof(beacon),
                             0, reinterpret_cast<sockaddr*>(&sender), &sender_len);
            if (r < static_cast<int>(sizeof(HostDiscoveryBeacon))) break;
            if (std::memcmp(beacon.magic, "SNDC", 4) != 0 || beacon.is_probe != 0) continue;

            // Use the actual UDP packet sender IP whenever it's a valid non-loopback LAN address
            // (prevents showing 127.0.0.1 if the Host booted before DHCP finished)
            char sender_ip[INET_ADDRSTRLEN] = {};
            if (inet_ntop(AF_INET, &sender.sin_addr, sender_ip, sizeof(sender_ip))) {
                if (std::strcmp(sender_ip, "127.0.0.1") != 0 && std::strcmp(sender_ip, "0.0.0.0") != 0) {
                    strncpy_s(beacon.host_ip, sizeof(beacon.host_ip), sender_ip, _TRUNCATE);
                }
            }

            char line[256];
            std::snprintf(line, sizeof(line), "%s  (%s)  |  %u Display(s)  |  PIN: %s  |  %s",
                          beacon.hostname, beacon.host_ip, beacon.active_monitors,
                          beacon.access_code, beacon.gpu_name);

            // Deduplicate by hostname so a single Host never appears twice (e.g. 127.0.0.1 + LAN IP)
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

                // Prefer real LAN IP over 127.0.0.1
                if (!prev_is_loopback && new_is_loopback) {
                    strncpy_s(beacon.host_ip, sizeof(beacon.host_ip), prev.host_ip, _TRUNCATE);
                    std::snprintf(line, sizeof(line), "%s  (%s)  |  %u Display(s)  |  PIN: %s  |  %s",
                                  beacon.hostname, beacon.host_ip, beacon.active_monitors,
                                  beacon.access_code, beacon.gpu_name);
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
                        SetWindowTextA(s_edit_ip_, beacon.host_ip);
                        SetWindowTextA(s_edit_pin_, beacon.access_code);
                    }
                }
            } else {
                s_hosts_.push_back(beacon);
                int idx = static_cast<int>(SendMessageA(s_list_hosts_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(line)));
                if (s_hosts_.size() == 1) {
                    SendMessageA(s_list_hosts_, LB_SETCURSEL, idx, 0);
                    SetWindowTextA(s_edit_ip_, beacon.host_ip);
                    SetWindowTextA(s_edit_pin_, beacon.access_code);
                    if (beacon.active_monitors >= 1 && beacon.active_monitors <= 4) {
                        SendMessageA(s_cmb_mons_, CB_SETCURSEL, beacon.active_monitors - 1, 0);
                    }
                }
            }
        }
    }

    static LRESULT CALLBACK DialogWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        switch (msg) {
            case WM_CREATE: {
                s_font_title_ = CreateFontA(22, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, "Segoe UI");
                s_font_ui_    = CreateFontA(15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, "Segoe UI");

                HWND title = CreateWindowExA(0, "STATIC", "Sonic_VD v" SONIC_VD_VERSION_STR " - High-Speed Remote Desktop Client",
                                             WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 22, 16, 530, 28, hwnd, nullptr, nullptr, nullptr);
                SendMessageA(title, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_title_), TRUE);

                // 1. Discovered Hosts on LAN
                HWND grp_disc = CreateWindowExA(0, "BUTTON", "1. Discovered Hosts on Local Network (Click to Select)",
                                                WS_CHILD | WS_VISIBLE | BS_GROUPBOX, 20, 48, 540, 122, hwnd, nullptr, nullptr, nullptr);
                SendMessageA(grp_disc, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);

                s_list_hosts_ = CreateWindowExA(WS_EX_CLIENTEDGE, "LISTBOX", nullptr,
                                                WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY,
                                                34, 70, 415, 86, hwnd, reinterpret_cast<HMENU>(IDC_HOST_LIST), nullptr, nullptr);
                SendMessageA(s_list_hosts_, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);

                HWND btn_scan = CreateWindowExA(0, "BUTTON", "Scan LAN",
                                                WS_CHILD | WS_VISIBLE,
                                                458, 70, 88, 32, hwnd, reinterpret_cast<HMENU>(IDC_BTN_SCAN), nullptr, nullptr);
                SendMessageA(btn_scan, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);

                // 2. Host Target Details
                HWND grp_target = CreateWindowExA(0, "BUTTON", "2. Host Connection Details",
                                                  WS_CHILD | WS_VISIBLE | BS_GROUPBOX, 20, 178, 540, 68, hwnd, nullptr, nullptr, nullptr);
                SendMessageA(grp_target, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);

                HWND lbl_ip = CreateWindowExA(0, "STATIC", "Host IP Address:", WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 36, 206, 115, 22, hwnd, nullptr, nullptr, nullptr);
                s_edit_ip_ = CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", s_config_.host_ip.c_str(),
                                             WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
                                             152, 204, 165, 24, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_IP), nullptr, nullptr);

                HWND lbl_pin = CreateWindowExA(0, "STATIC", "Access PIN:", WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 335, 206, 80, 22, hwnd, nullptr, nullptr, nullptr);
                s_edit_pin_ = CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", s_config_.access_code.c_str(),
                                              WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
                                              418, 204, 125, 24, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_PIN), nullptr, nullptr);

                SendMessageA(lbl_ip, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);
                SendMessageA(s_edit_ip_, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);
                SendMessageA(lbl_pin, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);
                SendMessageA(s_edit_pin_, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);

                // 3. Session Mode & Windows / Active Directory Logon
                HWND grp_auth = CreateWindowExA(0, "BUTTON", "3. Session Mode && Windows / Active Directory User Logon",
                                                WS_CHILD | WS_VISIBLE | BS_GROUPBOX, 20, 254, 540, 130, hwnd, nullptr, nullptr, nullptr);
                SendMessageA(grp_auth, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);

                s_rad_mirror_ = CreateWindowExA(0, "BUTTON", "Mirror Active Console Session (Direct Screen Share)",
                                                WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON | WS_GROUP,
                                                36, 278, 490, 22, hwnd, reinterpret_cast<HMENU>(IDC_RAD_MIRROR), nullptr, nullptr);
                s_rad_rdp_    = CreateWindowExA(0, "BUTTON", "Windows / AD User Logon (Virtual Displays + Native Lock)",
                                                WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON,
                                                36, 303, 505, 22, hwnd, reinterpret_cast<HMENU>(IDC_RAD_RDP), nullptr, nullptr);

                SendMessageA(s_rad_mirror_, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);
                SendMessageA(s_rad_rdp_, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);
                SendMessageA(s_rad_mirror_, BM_SETCHECK, s_config_.rdp_user_logon ? BST_UNCHECKED : BST_CHECKED, 0);
                SendMessageA(s_rad_rdp_, BM_SETCHECK, s_config_.rdp_user_logon ? BST_CHECKED : BST_UNCHECKED, 0);

                HWND lbl_user = CreateWindowExA(0, "STATIC", "User / Domain:", WS_CHILD | WS_VISIBLE | SS_NOPREFIX,
                                                36, 334, 98, 22, hwnd, nullptr, nullptr, nullptr);
                s_edit_user_ = CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", s_config_.win_username.c_str(),
                                               WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
                                               136, 332, 175, 24, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_USER), nullptr, nullptr);

                HWND lbl_pass = CreateWindowExA(0, "STATIC", "Password:", WS_CHILD | WS_VISIBLE | SS_NOPREFIX,
                                                322, 334, 68, 22, hwnd, nullptr, nullptr, nullptr);
                s_edit_pass_ = CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", s_config_.win_password.c_str(),
                                               WS_CHILD | WS_VISIBLE | ES_PASSWORD | ES_AUTOHSCROLL | WS_TABSTOP,
                                               392, 332, 152, 24, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_PASS), nullptr, nullptr);

                HWND lbl_ad_hint = CreateWindowExA(0, "STATIC", "Supports local user, DOMAIN\\user, or user@domain.com (Requires Admin / Remote Desktop Users)",
                                                   WS_CHILD | WS_VISIBLE | SS_NOPREFIX,
                                                   36, 360, 515, 18, hwnd, nullptr, nullptr, nullptr);

                SendMessageA(lbl_user, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);
                SendMessageA(s_edit_user_, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);
                SendMessageA(lbl_pass, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);
                SendMessageA(s_edit_pass_, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);
                SendMessageA(lbl_ad_hint, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);

                EnableWindow(s_edit_user_, s_config_.rdp_user_logon ? TRUE : FALSE);
                EnableWindow(s_edit_pass_, s_config_.rdp_user_logon ? TRUE : FALSE);

                // 4. Display, Peripheral & Developer Options
                HWND grp_disp = CreateWindowExA(0, "BUTTON", "4. Display, Peripherals && Developer Options",
                                                WS_CHILD | WS_VISIBLE | BS_GROUPBOX, 20, 392, 540, 208, hwnd, nullptr, nullptr, nullptr);
                SendMessageA(grp_disp, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);

                HWND lbl_mons = CreateWindowExA(0, "STATIC", "Monitors to Open:", WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 36, 420, 120, 22, hwnd, nullptr, nullptr, nullptr);
                s_cmb_mons_ = CreateWindowExA(0, "COMBOBOX", nullptr,
                                              WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST,
                                              158, 416, 115, 120, hwnd, reinterpret_cast<HMENU>(IDC_CMB_MONS), nullptr, nullptr);
                SendMessageA(s_cmb_mons_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("1 Monitor"));
                SendMessageA(s_cmb_mons_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("2 Monitors"));
                SendMessageA(s_cmb_mons_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("3 Monitors"));
                SendMessageA(s_cmb_mons_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("4 Monitors"));
                SendMessageA(s_cmb_mons_, CB_SETCURSEL, std::clamp(s_config_.num_monitors - 1, 0, 3), 0);

                HWND lbl_res = CreateWindowExA(0, "STATIC", "Display Mode:", WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 286, 420, 92, 22, hwnd, nullptr, nullptr, nullptr);
                s_cmb_res_ = CreateWindowExA(0, "COMBOBOX", nullptr,
                                             WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST,
                                             380, 416, 165, 160, hwnd, reinterpret_cast<HMENU>(IDC_CMB_RES), nullptr, nullptr);
                SendMessageA(s_cmb_res_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("Match Host Native (1:1)"));
                SendMessageA(s_cmb_res_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("Full Screen Borderless"));
                SendMessageA(s_cmb_res_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("1366 x 768"));
                SendMessageA(s_cmb_res_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("1280 x 720"));
                SendMessageA(s_cmb_res_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("1600 x 900"));
                SendMessageA(s_cmb_res_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("1920 x 1080"));
                SendMessageA(s_cmb_res_, CB_SETCURSEL, s_config_.start_fullscreen ? 1 : 0, 0);

                s_chk_border_  = CreateWindowExA(0, "BUTTON", "Borderless Windows",
                                                 WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                                 36, 452, 160, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_BORDER), nullptr, nullptr);
                s_chk_mic_     = CreateWindowExA(0, "BUTTON", "Pass Through Microphone (Auto-Redirect)",
                                                 WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                                 210, 452, 325, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_MIC), nullptr, nullptr);
                s_chk_webcam_  = CreateWindowExA(0, "BUTTON", "Pass Through Local Webcam + Gamepads",
                                                 WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                                 36, 480, 320, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_WEBCAM), nullptr, nullptr);
                s_chk_fps_     = CreateWindowExA(0, "BUTTON", "Developer: Show Real-Time FPS & Latency Overlay (F7 / Top Bar)",
                                                 WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                                 36, 508, 490, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_FPS), nullptr, nullptr);
                s_chk_console_ = CreateWindowExA(0, "BUTTON", "Developer: Show Debug Console Window (CMD Output / F12)",
                                                 WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                                 36, 536, 490, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_CONSOLE), nullptr, nullptr);
                s_chk_enhanced_log_ = CreateWindowExA(0, "BUTTON", "Developer: Enable Enhanced Diagnostic Logging (Verbose)",
                                                      WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                                      36, 564, 490, 22, hwnd, reinterpret_cast<HMENU>(IDC_CHK_ENHANCED_LOG), nullptr, nullptr);

                SendMessageA(s_chk_border_, BM_SETCHECK, s_config_.borderless ? BST_CHECKED : BST_UNCHECKED, 0);
                SendMessageA(s_chk_mic_, BM_SETCHECK, s_config_.enable_mic ? BST_CHECKED : BST_UNCHECKED, 0);
                SendMessageA(s_chk_webcam_, BM_SETCHECK, s_config_.enable_webcam ? BST_CHECKED : BST_UNCHECKED, 0);
                SendMessageA(s_chk_fps_, BM_SETCHECK, s_config_.show_fps_hud ? BST_CHECKED : BST_UNCHECKED, 0);
                SendMessageA(s_chk_console_, BM_SETCHECK, s_config_.show_debug_console ? BST_CHECKED : BST_UNCHECKED, 0);
                SendMessageA(s_chk_enhanced_log_, BM_SETCHECK, s_config_.enhanced_logging ? BST_CHECKED : BST_UNCHECKED, 0);

                SendMessageA(lbl_mons, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);
                SendMessageA(s_cmb_mons_, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);
                SendMessageA(lbl_res, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);
                SendMessageA(s_cmb_res_, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);
                SendMessageA(s_chk_border_, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);
                SendMessageA(s_chk_mic_, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);
                SendMessageA(s_chk_webcam_, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);
                SendMessageA(s_chk_fps_, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);
                SendMessageA(s_chk_console_, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);
                SendMessageA(s_chk_enhanced_log_, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);

                // Logs / Connect / Cancel Buttons
                HWND btn_logs = CreateWindowExA(0, "BUTTON", "Open Logs Folder",
                                                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                                34, 614, 134, 34, hwnd, reinterpret_cast<HMENU>(IDC_BTN_LOGS), nullptr, nullptr);
                s_btn_clear_logs_ = CreateWindowExA(0, "BUTTON", "Clear Logs",
                                                    WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                                    176, 614, 118, 34, hwnd, reinterpret_cast<HMENU>(IDC_BTN_CLEAR_LOGS), nullptr, nullptr);
                HWND btn_connect = CreateWindowExA(0, "BUTTON", "Connect to Host",
                                                   WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                                                   315, 614, 130, 34, hwnd, reinterpret_cast<HMENU>(IDC_BTN_CONNECT), nullptr, nullptr);
                HWND btn_cancel  = CreateWindowExA(0, "BUTTON", "Cancel",
                                                   WS_CHILD | WS_VISIBLE,
                                                   455, 614, 100, 34, hwnd, reinterpret_cast<HMENU>(IDC_BTN_CANCEL), nullptr, nullptr);
                SendMessageA(btn_logs, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);
                SendMessageA(s_btn_clear_logs_, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);
                SendMessageA(btn_connect, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);
                SendMessageA(btn_cancel, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_ui_), TRUE);
                return 0;
            }

            case WM_TIMER:
                PollDiscoveryBeacons();
                if (s_clear_feedback_ticks_ > 0) {
                    --s_clear_feedback_ticks_;
                    if (s_clear_feedback_ticks_ == 0 && s_btn_clear_logs_) {
                        SetWindowTextA(s_btn_clear_logs_, "Clear Logs");
                    }
                }
                return 0;

            case WM_COMMAND: {
                int id = LOWORD(wparam);
                int code = HIWORD(wparam);

                if (id == IDC_HOST_LIST && (code == LBN_SELCHANGE || code == LBN_DBLCLK)) {
                    int sel = static_cast<int>(SendMessageA(s_list_hosts_, LB_GETCURSEL, 0, 0));
                    if (sel >= 0 && sel < static_cast<int>(s_hosts_.size())) {
                        SetWindowTextA(s_edit_ip_, s_hosts_[sel].host_ip);
                        SetWindowTextA(s_edit_pin_, s_hosts_[sel].access_code);
                        if (s_hosts_[sel].active_monitors >= 1 && s_hosts_[sel].active_monitors <= 4) {
                            SendMessageA(s_cmb_mons_, CB_SETCURSEL, s_hosts_[sel].active_monitors - 1, 0);
                        }
                    }
                } else if (id == IDC_RAD_MIRROR || id == IDC_RAD_RDP) {
                    bool rdp = (SendMessageA(s_rad_rdp_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    s_config_.rdp_user_logon = rdp;
                    EnableWindow(s_edit_user_, rdp ? TRUE : FALSE);
                    EnableWindow(s_edit_pass_, rdp ? TRUE : FALSE);
                    SONIC_LOG_ACT("LauncherSessionMode: %s", rdp ? "RDP_LOGON" : "MIRROR");
                    if (rdp) {
                        SetFocus(s_edit_user_);
                    }
                } else if (id == IDC_CHK_CONSOLE) {
                    bool show = (SendMessageA(s_chk_console_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    s_config_.show_debug_console = show;
                    DebugConsole::SetVisible(show);
                    SONIC_LOG_ACT("LauncherDebugConsole: %s", show ? "ON" : "OFF");
                } else if (id == IDC_CHK_ENHANCED_LOG) {
                    bool enh = (SendMessageA(s_chk_enhanced_log_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    s_config_.enhanced_logging = enh;
                    sonic::common::Logger::Instance().SetEnhancedLogging(enh);
                    SONIC_LOG_ACT("LauncherEnhancedLog: %s", enh ? "ON" : "OFF");
                } else if (id == IDC_BTN_SCAN) {
                    s_hosts_.clear();
                    SendMessageA(s_list_hosts_, LB_RESETCONTENT, 0, 0);
                    SendDiscoveryProbe();
                    SONIC_LOG_ACT("LauncherScanNetwork");
                } else if (id == IDC_BTN_LOGS) {
                    SONIC_LOG_ACT("LauncherOpenLogsFolder");
                    sonic::common::OpenLogsFolderInExplorer();
                } else if (id == IDC_BTN_CLEAR_LOGS) {
                    sonic::common::ClearAllLogs();
                    SONIC_LOG_ACT("LauncherClearLogs");
                    if (s_btn_clear_logs_) {
                        SetWindowTextA(s_btn_clear_logs_, "Logs Cleared!");
                        s_clear_feedback_ticks_ = 6; // Revert label after ~1.5s
                    }
                } else if (id == IDC_BTN_CANCEL) {
                    SONIC_LOG_ACT("LauncherCancel");
                    s_config_.accepted = false;
                    DestroyWindow(hwnd);
                } else if (id == IDC_BTN_CONNECT) {
                    char ip_buf[128] = "127.0.0.1";
                    char pin_buf[32] = "";
                    char user_buf[128] = "";
                    char pass_buf[128] = "";
                    GetWindowTextA(s_edit_ip_, ip_buf, sizeof(ip_buf));
                    GetWindowTextA(s_edit_pin_, pin_buf, sizeof(pin_buf));
                    GetWindowTextA(s_edit_user_, user_buf, sizeof(user_buf));
                    GetWindowTextA(s_edit_pass_, pass_buf, sizeof(pass_buf));

                    s_config_.rdp_user_logon = (SendMessageA(s_rad_rdp_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    s_config_.win_username = user_buf;
                    s_config_.win_password = pass_buf;

                    if (s_config_.rdp_user_logon && s_config_.win_username.empty()) {
                        MessageBoxA(hwnd,
                                    "Please enter a Windows or Active Directory username (e.g. Administrator, DOMAIN\\user, or user@domain.com) for RDP-style User Logon.",
                                    "Sonic_VD - Windows Logon Required",
                                    MB_ICONWARNING | MB_OK);
                        SetFocus(s_edit_user_);
                        return 0;
                    }

                    s_config_.host_ip = ip_buf;
                    s_config_.access_code = pin_buf;

                    int mon_sel = static_cast<int>(SendMessageA(s_cmb_mons_, CB_GETCURSEL, 0, 0));
                    s_config_.num_monitors = std::clamp(mon_sel + 1, 1, 4);

                    int res_sel = static_cast<int>(SendMessageA(s_cmb_res_, CB_GETCURSEL, 0, 0));
                    s_config_.match_host_native = (res_sel == 0);
                    s_config_.start_fullscreen  = (res_sel == 1);
                    if (res_sel == 0)      { s_config_.win_width = 1366; s_config_.win_height = 768; }
                    else if (res_sel == 1) { s_config_.win_width = 1920; s_config_.win_height = 1080; s_config_.borderless = true; }
                    else if (res_sel == 2) { s_config_.win_width = 1366; s_config_.win_height = 768; }
                    else if (res_sel == 3) { s_config_.win_width = 1280; s_config_.win_height = 720; }
                    else if (res_sel == 4) { s_config_.win_width = 1600; s_config_.win_height = 900; }
                    else                   { s_config_.win_width = 1920; s_config_.win_height = 1080; }

                    if (!s_config_.start_fullscreen) {
                        s_config_.borderless = (SendMessageA(s_chk_border_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    }
                    s_config_.enable_mic = (SendMessageA(s_chk_mic_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    s_config_.enable_webcam = (SendMessageA(s_chk_webcam_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    s_config_.show_fps_hud = (SendMessageA(s_chk_fps_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    s_config_.show_debug_console = (SendMessageA(s_chk_console_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    s_config_.enhanced_logging = (SendMessageA(s_chk_enhanced_log_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    sonic::common::Logger::Instance().SetEnhancedLogging(s_config_.enhanced_logging);
                    SONIC_LOG_ACT("LauncherConnect: host=%s monitors=%d res=%dx%d match_native=%s fullscreen=%s borderless=%s mic=%s webcam=%s hud=%s console=%s enhanced_log=%s mode=%s",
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
                PostQuitMessage(0);
                return 0;
        }
        return DefWindowProcA(hwnd, msg, wparam, lparam);
    }

    static inline ClientConnectionConfig s_config_{};
    static inline SOCKET s_disc_sock_ = INVALID_SOCKET;
    static inline std::vector<HostDiscoveryBeacon> s_hosts_;
    static inline HWND s_list_hosts_ = nullptr;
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
    static inline HWND s_chk_fps_ = nullptr;
    static inline HWND s_chk_console_ = nullptr;
    static inline HWND s_chk_enhanced_log_ = nullptr;
    static inline HWND s_btn_clear_logs_ = nullptr;
    static inline int s_clear_feedback_ticks_ = 0;
    static inline HFONT s_font_title_ = nullptr;
    static inline HFONT s_font_ui_ = nullptr;
};

} // namespace sonic::client
