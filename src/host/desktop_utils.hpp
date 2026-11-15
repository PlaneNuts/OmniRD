#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <cstdio>
#include "protocol.h"

namespace sonic::host {

// Helper to query the name of a Windows Desktop handle (e.g., "Default" or "Winlogon")
inline bool GetDesktopName(HDESK hDesk, char* out_buf, size_t buf_size) {
    if (!hDesk || !out_buf || buf_size == 0) return false;
    out_buf[0] = '\0';
    DWORD needed = 0;
    return GetUserObjectInformationA(hDesk, UOI_NAME, out_buf, static_cast<DWORD>(buf_size), &needed) != 0;
}

// Returns true if the current active input desktop is the logged-in user "Default" desktop
// (as opposed to "Winlogon" pre-logon screen, lock screen, or UAC secure desktop)
inline bool IsInputDesktopDefault() {
    HDESK hInput = OpenInputDesktop(0, FALSE, MAXIMUM_ALLOWED);
    if (!hInput) {
        hInput = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    }
    if (!hInput) return false;
    char name[128] = {};
    bool is_default = false;
    if (GetDesktopName(hInput, name, sizeof(name))) {
        is_default = (_stricmp(name, "Default") == 0);
    }
    CloseDesktop(hInput);
    return is_default;
}

// Returns true ONLY when OpenInputDesktop succeeds AND the active desktop is "Winlogon".
// Prevents transient OpenInputDesktop failures during display mode switches from masquerading as Winlogon.
inline bool IsInputDesktopWinlogon() {
    HDESK hInput = OpenInputDesktop(0, FALSE, MAXIMUM_ALLOWED);
    if (!hInput) {
        hInput = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    }
    if (!hInput) return false;
    char name[128] = {};
    bool is_winlogon = false;
    if (GetDesktopName(hInput, name, sizeof(name))) {
        is_winlogon = (_stricmp(name, "Winlogon") == 0);
    }
    CloseDesktop(hInput);
    return is_winlogon;
}

// Attaches the caller thread to whichever Windows desktop is currently active
// (e.g., switches seamlessly between "Default" and the "Winlogon" Secure/Login Desktop)
inline bool SwitchThreadToInputDesktop() {
    HDESK hInput = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!hInput) {
        hInput = OpenInputDesktop(0, FALSE, MAXIMUM_ALLOWED);
    }
    if (!hInput) {
        hInput = OpenInputDesktop(0, FALSE, DESKTOP_SWITCHDESKTOP | DESKTOP_WRITEOBJECTS | DESKTOP_READOBJECTS);
    }
    if (!hInput) return false;

    char input_name[128] = {};
    char curr_name[128] = {};
    HDESK hCurr = GetThreadDesktop(GetCurrentThreadId());

    if (GetDesktopName(hInput, input_name, sizeof(input_name)) &&
        GetDesktopName(hCurr, curr_name, sizeof(curr_name)) &&
        _stricmp(input_name, curr_name) == 0) {
        CloseDesktop(hInput);
        return true;
    }

    static thread_local HDESK tl_assigned_desk = nullptr;
    if (SetThreadDesktop(hInput)) {
        if (tl_assigned_desk && tl_assigned_desk != hInput) {
            CloseDesktop(tl_assigned_desk);
        }
        tl_assigned_desk = hInput;
        return true;
    }

    CloseDesktop(hInput);
    return false;
}

inline void EnableProcessPrivilege(LPCSTR priv_name) {
    HANDLE hToken = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hToken)) {
        TOKEN_PRIVILEGES tp = {};
        if (LookupPrivilegeValueA(nullptr, priv_name, &tp.Privileges[0].Luid)) {
            tp.PrivilegeCount = 1;
            tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
            AdjustTokenPrivileges(hToken, FALSE, &tp, sizeof(tp), nullptr, nullptr);
        }
        CloseHandle(hToken);
    }
}

class HostCursorTracker {
public:
    HostCursorTracker() {
        cur_arrow_    = LoadCursor(nullptr, IDC_ARROW);
        cur_ibeam_    = LoadCursor(nullptr, IDC_IBEAM);
        cur_wait_     = LoadCursor(nullptr, IDC_WAIT);
        cur_cross_    = LoadCursor(nullptr, IDC_CROSS);
        cur_sizenwse_ = LoadCursor(nullptr, IDC_SIZENWSE);
        cur_sizenesw_ = LoadCursor(nullptr, IDC_SIZENESW);
        cur_sizewe_   = LoadCursor(nullptr, IDC_SIZEWE);
        cur_sizens_   = LoadCursor(nullptr, IDC_SIZENS);
        cur_sizeall_  = LoadCursor(nullptr, IDC_SIZEALL);
        cur_no_       = LoadCursor(nullptr, IDC_NO);
        cur_hand_     = LoadCursor(nullptr, IDC_HAND);
        cur_appstart_ = LoadCursor(nullptr, IDC_APPSTARTING);
    }

    RemoteCursorType QueryCurrentCursor(bool& out_visible) {
        CURSORINFO ci = { sizeof(ci) };
        if (!GetCursorInfo(&ci)) {
            out_visible = true;
            return CURSOR_TYPE_ARROW;
        }

        out_visible = (ci.flags & CURSOR_SHOWING) != 0;
        if (!out_visible) {
            return CURSOR_TYPE_HIDDEN;
        }

        HCURSOR h = ci.hCursor;
        if (h == cur_sizenwse_) return CURSOR_TYPE_SIZENWSE;
        if (h == cur_sizenesw_) return CURSOR_TYPE_SIZENESW;
        if (h == cur_sizewe_)   return CURSOR_TYPE_SIZEWE;
        if (h == cur_sizens_)   return CURSOR_TYPE_SIZENS;
        if (h == cur_ibeam_)    return CURSOR_TYPE_IBEAM;
        if (h == cur_hand_)     return CURSOR_TYPE_HAND;
        if (h == cur_wait_)     return CURSOR_TYPE_WAIT;
        if (h == cur_cross_)    return CURSOR_TYPE_CROSS;
        if (h == cur_sizeall_)  return CURSOR_TYPE_SIZEALL;
        if (h == cur_no_)       return CURSOR_TYPE_NO;
        if (h == cur_appstart_) return CURSOR_TYPE_APPSTARTING;

        return CURSOR_TYPE_ARROW;
    }

private:
    HCURSOR cur_arrow_    = nullptr;
    HCURSOR cur_ibeam_    = nullptr;
    HCURSOR cur_wait_     = nullptr;
    HCURSOR cur_cross_    = nullptr;
    HCURSOR cur_sizenwse_ = nullptr;
    HCURSOR cur_sizenesw_ = nullptr;
    HCURSOR cur_sizewe_   = nullptr;
    HCURSOR cur_sizens_   = nullptr;
    HCURSOR cur_sizeall_  = nullptr;
    HCURSOR cur_no_       = nullptr;
    HCURSOR cur_hand_     = nullptr;
    HCURSOR cur_appstart_ = nullptr;
};

} // namespace sonic::host
