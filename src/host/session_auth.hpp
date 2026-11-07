#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <sddl.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "protocol.h"

#pragma comment(lib, "advapi32.lib")

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

namespace sonic::host {

// ============================================================================
// RDP-Style Windows User Authenticator, Group Verifier & Local Privacy Lock Screen
// - Authenticates Windows credentials via LogonUserA
// - Enforces membership in local "Administrators" (S-1-5-32-544) or
//   "Remote Desktop Users" (S-1-5-32-555) groups (identical to Windows RDP)
// - Displays a full-screen Windows Lock/Sign-in Screen on the local Host monitor
//   using WDA_EXCLUDEFROMCAPTURE so local observers see only the Lock Screen
//   while the remote Sonic_VD Client sees and controls the live desktop!
// ============================================================================
class HostSessionManager {
public:
    static AuthStatus AuthenticateWindowsUser(
        const std::string& raw_username,
        const std::string& raw_domain,
        const std::string& password,
        std::string& out_message) {

        std::string user = raw_username;
        std::string domain = raw_domain;
        bool is_upn = false;

        // 1. Support DOMAIN\Username or .\Username syntax in the username box
        size_t slash_pos = user.find('\\');
        if (slash_pos == std::string::npos) {
            slash_pos = user.find('/');
        }
        if (slash_pos != std::string::npos) {
            domain = user.substr(0, slash_pos);
            if (domain.empty()) domain = ".";
            user = user.substr(slash_pos + 1);
        } else if (user.find('@') != std::string::npos) {
            // 2. Support Active Directory UPN format (user@corp.domain.com):
            // LogonUserA requires lpszDomain to be NULL when using UPN format.
            is_upn = true;
            domain.clear();
        }

        if (user.empty()) {
            out_message = "Windows / AD username is required for RDP-style user logon.";
            return AUTH_STATUS_INVALID_CREDENTIALS;
        }

        auto try_logon = [&](const char* usr, const char* dom, HANDLE* out_tok) -> BOOL {
            if (LogonUserA(usr, dom, password.c_str(),
                           LOGON32_LOGON_INTERACTIVE, LOGON32_PROVIDER_DEFAULT, out_tok)) {
                return TRUE;
            }
            if (LogonUserA(usr, dom, password.c_str(),
                           LOGON32_LOGON_NETWORK, LOGON32_PROVIDER_DEFAULT, out_tok)) {
                return TRUE;
            }
            if (LogonUserA(usr, dom, password.c_str(),
                           LOGON32_LOGON_NETWORK_CLEARTEXT, LOGON32_PROVIDER_DEFAULT, out_tok)) {
                return TRUE;
            }
            return FALSE;
        };

        HANDLE hToken = nullptr;
        BOOL logged_on = FALSE;

        if (is_upn) {
            // UPN (user@domain.com): lpszDomain MUST be nullptr
            logged_on = try_logon(user.c_str(), nullptr, &hToken);
        } else if (!domain.empty()) {
            // Explicit domain ("CORP" or ".") was specified
            logged_on = try_logon(user.c_str(), domain.c_str(), &hToken);
        } else {
            // Plain username: first pass nullptr so Windows checks Active Directory joined domain
            // as well as local SAM, then fallback to explicit local machine "." if needed.
            logged_on = try_logon(user.c_str(), nullptr, &hToken);
            if (!logged_on) {
                logged_on = try_logon(user.c_str(), ".", &hToken);
            }
        }

        if (!logged_on || !hToken) {
            DWORD err = GetLastError();
            char buf[160];
            std::snprintf(buf, sizeof(buf),
                          "Windows/AD logon failed for '%s': Invalid credentials (Win32 error %lu).",
                          raw_username.c_str(), err);
            out_message = buf;
            return AUTH_STATUS_INVALID_CREDENTIALS;
        }

        bool authorized = IsUserInAdminOrRdpGroup(hToken);
        CloseHandle(hToken);

        if (!authorized) {
            char buf[160];
            std::snprintf(buf, sizeof(buf),
                          "Access Denied: '%s' must be in 'Administrators' or 'Remote Desktop Users'.",
                          raw_username.c_str());
            out_message = buf;
            return AUTH_STATUS_ACCESS_DENIED_GROUP;
        }

        char ok_buf[160];
        std::snprintf(ok_buf, sizeof(ok_buf),
                      "Authenticated as '%s' (Authorized for Remote Desktop).",
                      raw_username.c_str());
        out_message = ok_buf;
        return AUTH_STATUS_OK;
    }

    // Shows or hides the local Host Lock Screen Curtain (invisible to remote capture via WDA_EXCLUDEFROMCAPTURE)
    static void SetDisconnectCallback(std::function<void()> cb) {
        std::lock_guard<std::mutex> lock(s_mutex_);
        s_disconnect_cb_ = cb;
    }

    static void TriggerLocalTakeover() {
        if (s_curtain_hwnd_) {
            ShowWindow(s_curtain_hwnd_, SW_HIDE);
        }
        s_curtain_visible_.store(false);

        std::function<void()> cb;
        {
            std::lock_guard<std::mutex> lock(s_mutex_);
            cb = s_disconnect_cb_;
        }
        if (cb) cb();

        LockWorkStation();
        std::printf("[Host] Local physical user initiated console takeover; remote session disconnected and workstation locked.\n");
    }

    static void SetLocalLockScreenCurtain(bool active, const std::string& remote_username = "") {
        {
            std::lock_guard<std::mutex> lock(s_mutex_);
            s_active_user_ = remote_username;
        }

        if (!s_thread_started_.exchange(true)) {
            std::thread([]() { CurtainUiThread(); }).detach();
            // Wait briefly for window creation
            for (int i = 0; i < 20 && !s_curtain_hwnd_; ++i) {
                Sleep(10);
            }
        }

        s_curtain_visible_.store(active);
        if (s_curtain_hwnd_) {
            PostMessageA(s_curtain_hwnd_, WM_APP + 20, active ? 1 : 0, 0);
        }
    }

    // Dynamically switches the Host display resolution to match the Client's native fullscreen resolution
    static bool TryMatchClientResolution(uint32_t target_w, uint32_t target_h) {
        if (target_w < 640 || target_h < 480) return false;

        DEVMODEA cur = {};
        cur.dmSize = sizeof(cur);
        if (EnumDisplaySettingsA(nullptr, ENUM_CURRENT_SETTINGS, &cur)) {
            if (cur.dmPelsWidth == target_w && cur.dmPelsHeight == target_h) {
                return true; // Already at exact native resolution
            }
        }

        DEVMODEA dm = {};
        dm.dmSize = sizeof(dm);
        dm.dmPelsWidth = target_w;
        dm.dmPelsHeight = target_h;
        dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;

        LONG res = ChangeDisplaySettingsExA(nullptr, &dm, nullptr, 0, nullptr);
        if (res == DISP_CHANGE_SUCCESSFUL) {
            std::printf("[Host] Dynamically matched Host display resolution to Client native %ux%u\n",
                        target_w, target_h);
            return true;
        }
        return false;
    }

private:
    static bool CheckTokenGroupsForSids(HANDLE hToken, PSID admin_sid, PSID rdp_sid) {
        // 1. Check via CheckTokenMembership on an impersonation copy (resolves nested AD groups)
        HANDLE hImpToken = nullptr;
        if (DuplicateToken(hToken, SecurityImpersonation, &hImpToken) && hImpToken) {
            BOOL is_member = FALSE;
            if (admin_sid && CheckTokenMembership(hImpToken, admin_sid, &is_member) && is_member) {
                CloseHandle(hImpToken);
                return true;
            }
            is_member = FALSE;
            if (rdp_sid && CheckTokenMembership(hImpToken, rdp_sid, &is_member) && is_member) {
                CloseHandle(hImpToken);
                return true;
            }
            CloseHandle(hImpToken);
        }

        // 2. Inspect TokenGroups directly (handles UAC split-token SE_GROUP_USE_FOR_DENY_ONLY
        //    as well as Active Directory Domain Admins RID 512 / Enterprise Admins RID 519)
        DWORD needed = 0;
        GetTokenInformation(hToken, TokenGroups, nullptr, 0, &needed);
        if (needed == 0) return false;

        std::vector<uint8_t> buf(needed);
        auto* groups = reinterpret_cast<TOKEN_GROUPS*>(buf.data());
        if (!GetTokenInformation(hToken, TokenGroups, groups, needed, &needed)) {
            return false;
        }

        for (DWORD i = 0; i < groups->GroupCount; ++i) {
            PSID sid = groups->Groups[i].Sid;
            DWORD attr = groups->Groups[i].Attributes;
            if (!IsValidSid(sid)) continue;

            // Accept enabled groups or UAC-filtered Administrator group (SE_GROUP_USE_FOR_DENY_ONLY)
            if ((attr & SE_GROUP_ENABLED) || (attr & SE_GROUP_USE_FOR_DENY_ONLY)) {
                if ((admin_sid && EqualSid(sid, admin_sid)) ||
                    (rdp_sid && EqualSid(sid, rdp_sid))) {
                    return true;
                }

                // Also recognize Active Directory Domain Admins (RID 512) & Enterprise Admins (RID 519)
                PUCHAR sub_count = GetSidSubAuthorityCount(sid);
                if (sub_count && *sub_count >= 2) {
                    DWORD last_rid = *GetSidSubAuthority(sid, *sub_count - 1);
                    if (last_rid == DOMAIN_GROUP_RID_ADMINS ||
                        last_rid == DOMAIN_GROUP_RID_ENTERPRISE_ADMINS) {
                        return true;
                    }
                }
            }
        }
        return false;
    }

    static bool IsUserInAdminOrRdpGroup(HANDLE hToken) {
        BYTE admin_sid_buf[SECURITY_MAX_SID_SIZE];
        BYTE rdp_sid_buf[SECURITY_MAX_SID_SIZE];
        DWORD admin_sz = sizeof(admin_sid_buf);
        DWORD rdp_sz = sizeof(rdp_sid_buf);

        PSID admin_sid = CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admin_sid_buf, &admin_sz)
            ? reinterpret_cast<PSID>(admin_sid_buf) : nullptr;
        PSID rdp_sid = CreateWellKnownSid(WinBuiltinRemoteDesktopUsersSid, nullptr, rdp_sid_buf, &rdp_sz)
            ? reinterpret_cast<PSID>(rdp_sid_buf) : nullptr;

        if (CheckTokenGroupsForSids(hToken, admin_sid, rdp_sid)) {
            return true;
        }

        // Also check UAC linked token if present
        TOKEN_LINKED_TOKEN linked = {};
        DWORD len = 0;
        if (GetTokenInformation(hToken, TokenLinkedToken, &linked, sizeof(linked), &len) && linked.LinkedToken) {
            bool ok = CheckTokenGroupsForSids(linked.LinkedToken, admin_sid, rdp_sid);
            CloseHandle(linked.LinkedToken);
            if (ok) return true;
        }

        return false;
    }

    static void CurtainUiThread() {
        WNDCLASSEXA wc = { sizeof(wc) };
        wc.lpfnWndProc = CurtainWndProc;
        wc.hInstance = GetModuleHandleA(nullptr);
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = CreateSolidBrush(RGB(10, 22, 46));
        wc.lpszClassName = "SonicVDRdpLockCurtainWnd";
        RegisterClassExA(&wc);

        int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
        int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
        int vw = std::max(1920, GetSystemMetrics(SM_CXVIRTUALSCREEN));
        int vh = std::max(1080, GetSystemMetrics(SM_CYVIRTUALSCREEN));

        // WS_EX_LAYERED allows alpha blending, while WDA_EXCLUDEFROMCAPTURE hides this window
        // from DXGI/WGC/GDI screen capture so ONLY the local physical monitor/VM console sees it!
        // We omit WS_EX_TRANSPARENT so the physical monitor user can click the button to take over session.
        s_curtain_hwnd_ = CreateWindowExA(
            WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TOOLWINDOW,
            wc.lpszClassName,
            "Sonic_VD Local Console Lock Screen",
            WS_POPUP,
            vx, vy, vw, vh,
            nullptr, nullptr, wc.hInstance, nullptr);

        SetLayeredWindowAttributes(s_curtain_hwnd_, 0, 255, LWA_ALPHA);
        SetWindowDisplayAffinity(s_curtain_hwnd_, WDA_EXCLUDEFROMCAPTURE);

        SetTimer(s_curtain_hwnd_, 1, 1000, nullptr);

        MSG msg;
        while (GetMessageA(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
    }

    static LRESULT CALLBACK CurtainWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        switch (msg) {
            case WM_CREATE: {
                s_font_clock_ = CreateFontA(84, 0, 0, 0, FW_LIGHT, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, "Segoe UI Light");
                s_font_title_ = CreateFontA(32, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, "Segoe UI");
                s_font_sub_   = CreateFontA(20, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, "Segoe UI");
                return 0;
            }

            case WM_APP + 20: {
                bool show = (wparam != 0);
                if (show) {
                    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
                    int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
                    int vw = std::max(1920, GetSystemMetrics(SM_CXVIRTUALSCREEN));
                    int vh = std::max(1080, GetSystemMetrics(SM_CYVIRTUALSCREEN));
                    SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
                    SetWindowPos(hwnd, HWND_TOPMOST, vx, vy, vw, vh, SWP_SHOWWINDOW | SWP_NOACTIVATE);
                    InvalidateRect(hwnd, nullptr, TRUE);
                } else {
                    ShowWindow(hwnd, SW_HIDE);
                }
                return 0;
            }

            case WM_TIMER: {
                if (s_curtain_visible_.load()) {
                    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }

            case WM_KEYDOWN: {
                if (wparam == VK_SPACE || wparam == VK_RETURN || wparam == VK_ESCAPE) {
                    TriggerLocalTakeover();
                }
                return 0;
            }

            case WM_LBUTTONDOWN: {
                int mouse_x = LOWORD(lparam);
                int mouse_y = HIWORD(lparam);
                RECT rc;
                GetClientRect(hwnd, &rc);
                int btn_w = 360;
                int btn_h = 50;
                int btn_x = (rc.right - rc.left - btn_w) / 2;
                int btn_y = rc.top + 490;
                if (mouse_x >= btn_x && mouse_x <= btn_x + btn_w &&
                    mouse_y >= btn_y && mouse_y <= btn_y + btn_h) {
                    TriggerLocalTakeover();
                }
                return 0;
            }

            case WM_PAINT: {
                PAINTSTRUCT ps;
                HDC hdc = BeginPaint(hwnd, &ps);

                RECT rc;
                GetClientRect(hwnd, &rc);

                HBRUSH bg = CreateSolidBrush(RGB(10, 22, 46));
                FillRect(hdc, &rc, bg);
                DeleteObject(bg);

                SetBkMode(hdc, TRANSPARENT);

                // Current Time (Windows 11 Lock Screen style)
                SYSTEMTIME st;
                GetLocalTime(&st);
                char time_str[32];
                std::snprintf(time_str, sizeof(time_str), "%02u:%02u", st.wHour, st.wMinute);

                SetTextColor(hdc, RGB(255, 255, 255));
                SelectObject(hdc, s_font_clock_);
                RECT rc_clock = { rc.left, rc.top + 140, rc.right, rc.top + 250 };
                DrawTextA(hdc, time_str, -1, &rc_clock, DT_CENTER | DT_SINGLELINE | DT_VCENTER);

                // Lock Headline
                SelectObject(hdc, s_font_title_);
                SetTextColor(hdc, RGB(56, 189, 248));
                RECT rc_head = { rc.left, rc.top + 310, rc.right, rc.top + 365 };
                DrawTextA(hdc, "Windows Session Locked - Remote Desktop Active", -1, &rc_head, DT_CENTER | DT_SINGLELINE | DT_VCENTER);

                // User Details
                std::string user_line;
                {
                    std::lock_guard<std::mutex> lock(s_mutex_);
                    user_line = "Currently signed in remotely as:  " + (s_active_user_.empty() ? "Remote User" : s_active_user_);
                }
                SelectObject(hdc, s_font_sub_);
                SetTextColor(hdc, RGB(210, 225, 245));
                RECT rc_user = { rc.left, rc.top + 380, rc.right, rc.top + 420 };
                DrawTextA(hdc, user_line.c_str(), -1, &rc_user, DT_CENTER | DT_SINGLELINE | DT_VCENTER);

                SetTextColor(hdc, RGB(145, 165, 195));
                RECT rc_hint = { rc.left, rc.top + 430, rc.right, rc.top + 470 };
                DrawTextA(hdc, "Local console display is hidden for privacy while the Sonic_VD remote session is connected.",
                          -1, &rc_hint, DT_CENTER | DT_SINGLELINE | DT_VCENTER);

                // Unlock & Take Over Local Session Button
                int btn_w = 360;
                int btn_h = 50;
                int btn_x = (rc.right - rc.left - btn_w) / 2;
                int btn_y = rc.top + 490;
                RECT rc_btn = { btn_x, btn_y, btn_x + btn_w, btn_y + btn_h };
                HBRUSH btn_brush = CreateSolidBrush(RGB(14, 116, 144));
                FillRect(hdc, &rc_btn, btn_brush);
                DeleteObject(btn_brush);
                FrameRect(hdc, &rc_btn, static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));

                SelectObject(hdc, s_font_sub_);
                SetTextColor(hdc, RGB(255, 255, 255));
                DrawTextA(hdc, "Unlock & Take Over Local Session", -1, &rc_btn, DT_CENTER | DT_SINGLELINE | DT_VCENTER);

                // Instruction hint below button
                SetTextColor(hdc, RGB(148, 163, 184));
                RECT rc_hint2 = { rc.left, btn_y + 58, rc.right, btn_y + 85 };
                DrawTextA(hdc, "Click button or press Space / Enter to sign in locally on this PC",
                          -1, &rc_hint2, DT_CENTER | DT_SINGLELINE | DT_VCENTER);

                EndPaint(hwnd, &ps);
                return 0;
            }
        }
        return DefWindowProcA(hwnd, msg, wparam, lparam);
    }

    static inline std::atomic<bool> s_thread_started_{false};
    static inline std::atomic<bool> s_curtain_visible_{false};
    static inline HWND s_curtain_hwnd_ = nullptr;
    static inline HFONT s_font_clock_ = nullptr;
    static inline HFONT s_font_title_ = nullptr;
    static inline HFONT s_font_sub_ = nullptr;
    static inline std::mutex s_mutex_;
    static inline std::string s_active_user_;
    static inline std::function<void()> s_disconnect_cb_;
};

} // namespace sonic::host
