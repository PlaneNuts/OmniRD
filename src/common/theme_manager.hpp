#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <dwmapi.h>
#include <shlobj.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")

namespace sonic::common {

enum class ThemePreference : int {
    System = 0,
    Dark   = 1,
    Light  = 2,
};

struct ThemePalette {
    bool     is_dark        = true;
    COLORREF bg_window      = RGB(8, 12, 10);
    COLORREF bg_nav         = RGB(5, 8, 7);
    COLORREF bg_card        = RGB(13, 21, 16);
    COLORREF bg_card_alt    = RGB(18, 30, 23);
    COLORREF bg_input       = RGB(9, 15, 12);
    COLORREF bg_btn         = RGB(20, 34, 26);
    COLORREF bg_btn_hover   = RGB(28, 49, 36);
    COLORREF accent         = RGB(57, 255, 20);
    COLORREF accent_soft    = RGB(18, 56, 30);
    COLORREF accent_dim     = RGB(32, 168, 82);
    COLORREF text_accent    = RGB(88, 240, 130);
    COLORREF border         = RGB(28, 62, 41);
    COLORREF text_primary   = RGB(238, 248, 242);
    COLORREF text_secondary = RGB(166, 202, 179);
    COLORREF text_on_accent = RGB(5, 16, 8);
    COLORREF danger         = RGB(220, 48, 58);
    COLORREF danger_hover   = RGB(242, 72, 82);
};

inline uint8_t ColorR(COLORREF c) { return GetRValue(c); }
inline uint8_t ColorG(COLORREF c) { return GetGValue(c); }
inline uint8_t ColorB(COLORREF c) { return GetBValue(c); }

inline ThemePalette GetDarkAlienPalette() {
    ThemePalette p;
    p.is_dark        = true;
    p.bg_window      = RGB(11, 15, 13);
    p.bg_nav         = RGB(7, 10, 8);
    p.bg_card        = RGB(17, 25, 20);
    p.bg_card_alt    = RGB(23, 35, 27);
    p.bg_input       = RGB(12, 18, 14);
    p.bg_btn         = RGB(22, 36, 27);
    p.bg_btn_hover   = RGB(31, 51, 38);
    p.accent         = RGB(57, 255, 20);
    p.accent_soft    = RGB(19, 58, 32);
    p.accent_dim     = RGB(36, 176, 86);
    p.text_accent    = RGB(88, 240, 130);
    p.border         = RGB(34, 72, 48);
    p.text_primary   = RGB(238, 248, 242);
    p.text_secondary = RGB(166, 202, 179);
    p.text_on_accent = RGB(5, 15, 8);
    p.danger         = RGB(214, 46, 58);
    p.danger_hover   = RGB(238, 68, 80);
    return p;
}

inline ThemePalette GetLightAlienPalette() {
    ThemePalette p;
    p.is_dark        = false;
    p.bg_window      = RGB(240, 246, 242);
    p.bg_nav         = RGB(225, 236, 229);
    p.bg_card        = RGB(255, 255, 255);
    p.bg_card_alt    = RGB(232, 246, 237);
    p.bg_input       = RGB(248, 252, 249);
    p.bg_btn         = RGB(226, 239, 231);
    p.bg_btn_hover   = RGB(204, 229, 213);
    p.accent         = RGB(11, 158, 68);
    p.accent_soft    = RGB(211, 242, 222);
    p.accent_dim     = RGB(22, 184, 84);
    p.text_accent    = RGB(8, 128, 52);
    p.border         = RGB(176, 207, 186);
    p.text_primary   = RGB(10, 24, 15);
    p.text_secondary = RGB(58, 92, 70);
    p.text_on_accent = RGB(255, 255, 255);
    p.danger         = RGB(196, 36, 48);
    p.danger_hover   = RGB(220, 52, 64);
    return p;
}

inline ThemePalette ResolveThemePalette(ThemePreference pref, bool os_prefers_light) {
    bool use_light = (pref == ThemePreference::Light) ||
                     (pref == ThemePreference::System && os_prefers_light);
    return use_light ? GetLightAlienPalette() : GetDarkAlienPalette();
}

inline ThemePreference CycleThemePreference(ThemePreference cur) {
    switch (cur) {
        case ThemePreference::System: return ThemePreference::Dark;
        case ThemePreference::Dark:   return ThemePreference::Light;
        case ThemePreference::Light:  return ThemePreference::System;
    }
    return ThemePreference::System;
}

inline const char* ThemePrefShortLabel(ThemePreference pref) {
    switch (pref) {
        case ThemePreference::System: return "THEME: AUTO";
        case ThemePreference::Dark:   return "THEME: DARK";
        case ThemePreference::Light:  return "THEME: LIGHT";
    }
    return "THEME: AUTO";
}

inline const char* ThemePrefToString(ThemePreference pref) {
    switch (pref) {
        case ThemePreference::Dark:  return "dark";
        case ThemePreference::Light: return "light";
        default:                     return "system";
    }
}

inline ThemePreference ParseThemePreference(const std::string& raw) {
    std::string low;
    for (char ch : raw) {
        if (!std::isspace(static_cast<unsigned char>(ch))) {
            low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
        }
    }
    if (low == "dark" || low == "1") return ThemePreference::Dark;
    if (low == "light" || low == "2") return ThemePreference::Light;
    return ThemePreference::System;
}

inline bool DetectOsLightTheme() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExA(HKEY_CURRENT_USER,
                      "Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                      0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        DWORD val = 0;
        DWORD size = sizeof(val);
        DWORD type = 0;
        LONG res = RegQueryValueExA(hKey, "AppsUseLightTheme", nullptr, &type,
                                    reinterpret_cast<LPBYTE>(&val), &size);
        RegCloseKey(hKey);
        if (res == ERROR_SUCCESS && type == REG_DWORD) {
            return (val != 0);
        }
    }
    return false; // Default dark if registry key is unavailable
}

inline std::string GetSonicUserConfigDir() {
    char base[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathA(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, base))) {
        std::string dir = std::string(base) + "\\Sonic_VD";
        CreateDirectoryA(dir.c_str(), nullptr);
        return dir;
    }
    return ".";
}

inline std::string GetSharedSettingsPath() {
    return GetSonicUserConfigDir() + "\\settings.ini";
}

inline ThemePreference LoadThemePreferenceFromPath(const std::string& ini_path) {
    std::ifstream in(ini_path);
    if (!in.is_open()) return ThemePreference::System;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("theme=", 0) == 0) {
            return ParseThemePreference(line.substr(6));
        }
    }
    return ThemePreference::System;
}

inline bool SaveThemePreferenceToPath(ThemePreference pref, const std::string& ini_path) {
    std::ofstream out(ini_path, std::ios::trunc);
    if (!out.is_open()) return false;
    out << "theme=" << ThemePrefToString(pref) << "\n";
    return out.good();
}

inline ThemePreference LoadThemePreference() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExA(HKEY_CURRENT_USER, "Software\\Sonic_VD", 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        DWORD val = 0;
        DWORD size = sizeof(val);
        DWORD type = 0;
        LONG res = RegQueryValueExA(hKey, "ThemePreference", nullptr, &type,
                                    reinterpret_cast<LPBYTE>(&val), &size);
        RegCloseKey(hKey);
        if (res == ERROR_SUCCESS && type == REG_DWORD && val <= 2) {
            return static_cast<ThemePreference>(val);
        }
    }
    return LoadThemePreferenceFromPath(GetSharedSettingsPath());
}

inline void SaveThemePreference(ThemePreference pref) {
    HKEY hKey = nullptr;
    if (RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\Sonic_VD", 0, nullptr, 0,
                        KEY_WRITE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
        DWORD val = static_cast<DWORD>(pref);
        RegSetValueExA(hKey, "ThemePreference", 0, REG_DWORD,
                       reinterpret_cast<const BYTE*>(&val), sizeof(val));
        RegCloseKey(hKey);
    }
    SaveThemePreferenceToPath(pref, GetSharedSettingsPath());
}

inline ThemePalette GetActiveThemePalette(ThemePreference* out_pref = nullptr) {
    ThemePreference pref = LoadThemePreference();
    if (out_pref) *out_pref = pref;
    return ResolveThemePalette(pref, DetectOsLightTheme());
}

// Applies modern rounded corners + themed DWM attributes (Win 10 & Win 11 compatible).
inline void ApplyModernWindowChrome(HWND hwnd,
                                    const ThemePalette& pal,
                                    int corner_radius_px = 12,
                                    bool apply_window_region = true) {
    if (!hwnd || !IsWindow(hwnd)) return;

    // DWM attribute IDs guarded for Windows 10/11 SDK compatibility
    constexpr DWORD kDwmUseImmersiveDarkMode = 20;
    constexpr DWORD kDwmWindowCornerPref     = 33;
    constexpr DWORD kDwmBorderColor          = 34;
    constexpr DWORD kDwmCaptionColor         = 35;
    constexpr DWORD kDwmTextColor            = 36;
    constexpr int   kDwmRound                = 2;

    BOOL dark = pal.is_dark ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, kDwmUseImmersiveDarkMode, &dark, sizeof(dark));

    int corner = kDwmRound;
    DwmSetWindowAttribute(hwnd, kDwmWindowCornerPref, &corner, sizeof(corner));

    COLORREF border_col = pal.is_dark ? pal.accent_dim : pal.border;
    DwmSetWindowAttribute(hwnd, kDwmBorderColor, &border_col, sizeof(border_col));

    COLORREF cap_col = pal.bg_nav;
    DwmSetWindowAttribute(hwnd, kDwmCaptionColor, &cap_col, sizeof(cap_col));

    COLORREF txt_col = pal.text_primary;
    DwmSetWindowAttribute(hwnd, kDwmTextColor, &txt_col, sizeof(txt_col));

    if (apply_window_region) {
        RECT rc = {};
        if (GetWindowRect(hwnd, &rc)) {
            int w = rc.right - rc.left;
            int h = rc.bottom - rc.top;
            if (w > 0 && h > 0) {
                HRGN rgn = CreateRoundRectRgn(0, 0, w + 1, h + 1,
                                              corner_radius_px * 2, corner_radius_px * 2);
                if (rgn) {
                    if (SetWindowRgn(hwnd, rgn, TRUE) == 0) {
                        DeleteObject(rgn);
                    }
                }
            }
        }
    }
}

} // namespace sonic::common
