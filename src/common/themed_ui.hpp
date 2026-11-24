#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <windowsx.h>
#include <uxtheme.h>

#include <algorithm>
#include <cstring>

#include "theme_manager.hpp"

#pragma comment(lib, "uxtheme.lib")
#pragma comment(lib, "gdi32.lib")

namespace omni::common {

inline int ScaleDpi(int val96, int dpi) {
    int safe_dpi = (dpi > 0) ? dpi : 96;
    return MulDiv(val96, safe_dpi, 96);
}

inline int UnscaleDpi(int px, int dpi) {
    int safe_dpi = (dpi > 0) ? dpi : 96;
    return MulDiv(px, 96, safe_dpi);
}

inline RECT ScaleRectDpi(const RECT& r96, int dpi) {
    return RECT{
        ScaleDpi(r96.left, dpi),
        ScaleDpi(r96.top, dpi),
        ScaleDpi(r96.right, dpi),
        ScaleDpi(r96.bottom, dpi)
    };
}

inline int GetPointMonitorDpi(POINT pt) {
    using PfnGetDpiForMonitor = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    static PfnGetDpiForMonitor pGetDpiForMonitor = []() -> PfnGetDpiForMonitor {
        HMODULE hShcore = LoadLibraryA("Shcore.dll");
        return hShcore ? reinterpret_cast<PfnGetDpiForMonitor>(GetProcAddress(hShcore, "GetDpiForMonitor")) : nullptr;
    }();
    if (pGetDpiForMonitor) {
        HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
        UINT dx = 96, dy = 96;
        if (SUCCEEDED(pGetDpiForMonitor(mon, 0 /* MDT_EFFECTIVE_DPI */, &dx, &dy)) && dx > 0) {
            return static_cast<int>(dx);
        }
    }
    HDC hdc = GetDC(nullptr);
    int dpi = hdc ? GetDeviceCaps(hdc, LOGPIXELSX) : 96;
    if (hdc) ReleaseDC(nullptr, hdc);
    return (dpi > 0) ? dpi : 96;
}

inline int GetWindowDpiSafe(HWND hwnd) {
    using PfnGetDpiForWindow = UINT(WINAPI*)(HWND);
    static PfnGetDpiForWindow pGetDpiForWindow = []() -> PfnGetDpiForWindow {
        HMODULE hUser32 = GetModuleHandleA("user32.dll");
        return hUser32 ? reinterpret_cast<PfnGetDpiForWindow>(GetProcAddress(hUser32, "GetDpiForWindow")) : nullptr;
    }();
    if (hwnd && pGetDpiForWindow) {
        UINT d = pGetDpiForWindow(hwnd);
        if (d > 0) return static_cast<int>(d);
    }
    POINT pt = { 0, 0 };
    if (hwnd) {
        RECT rc{};
        if (GetWindowRect(hwnd, &rc)) {
            pt.x = (rc.left + rc.right) / 2;
            pt.y = (rc.top + rc.bottom) / 2;
        }
    }
    return GetPointMonitorDpi(pt);
}

enum class ThemedBtnKind {
    Primary = 0,
    Secondary = 1,
    Danger = 2,
    NavTabActive = 3,
    NavTabIdle = 4,
};

enum class TopBarBtn {
    None = 0,
    Theme = 1,
    Minimize = 2,
    Close = 3,
};

struct TopBarLayout {
    int  height = 42;
    RECT theme_rc{};
    RECT min_rc{};
    RECT close_rc{};
};

// Marks whether a child control sits on bg_card (1), bg_nav (2), or bg_window (0)
// so WM_CTLCOLOR* matches the exact background brush behind checkboxes/labels.
inline void TagControlSurface(HWND ctrl, int surface_kind) {
    if (ctrl) {
        SetPropA(ctrl, "OmniSurfaceKind", reinterpret_cast<HANDLE>(static_cast<INT_PTR>(surface_kind)));
    }
}

enum class UiFontRole : int {
    Body  = 1,
    Small = 2,
    Title = 3,
    Card  = 4,
    Mono  = 5,
    Code  = 6,
};

inline void TagControlFontRole(HWND ctrl, UiFontRole role) {
    if (ctrl) {
        SetPropA(ctrl, "OmniFontRole", reinterpret_cast<HANDLE>(static_cast<INT_PTR>(role)));
    }
}

struct UiFontSet {
    HFONT title = nullptr;
    HFONT card  = nullptr;
    HFONT body  = nullptr;
    HFONT hint  = nullptr;
    HFONT mono  = nullptr;
    HFONT code  = nullptr;

    ~UiFontSet() { Release(); }

    void Release() {
        if (title) { DeleteObject(title); title = nullptr; }
        if (card)  { DeleteObject(card);  card  = nullptr; }
        if (body)  { DeleteObject(body);  body  = nullptr; }
        if (hint)  { DeleteObject(hint);  hint  = nullptr; }
        if (mono)  { DeleteObject(mono);  mono  = nullptr; }
        if (code)  { DeleteObject(code);  code  = nullptr; }
    }

    HFONT ForRole(UiFontRole role) const {
        switch (role) {
            case UiFontRole::Small: return hint;
            case UiFontRole::Title: return title;
            case UiFontRole::Card:  return card;
            case UiFontRole::Mono:  return mono;
            case UiFontRole::Code:  return code;
            case UiFontRole::Body:
            default:                return body;
        }
    }

    void Rebuild(bool is_dark, int dpi = 96) {
        Release();
        // Grayscale AA avoids Windows GDI ClearType dark-on-light RGB subpixel fringes on dark backgrounds
        // while ClearType Natural keeps light-mode dark ink razor-sharp with symmetrical metrics.
        DWORD q = is_dark ? ANTIALIASED_QUALITY : CLEARTYPE_NATURAL_QUALITY;
        title = CreateFontA(-ScaleDpi(16, dpi), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, q, DEFAULT_PITCH, "Segoe UI");
        card  = CreateFontA(-ScaleDpi(13, dpi), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, q, DEFAULT_PITCH, "Segoe UI");
        body  = CreateFontA(-ScaleDpi(14, dpi), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, q, DEFAULT_PITCH, "Segoe UI");
        hint  = CreateFontA(-ScaleDpi(12, dpi), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, q, DEFAULT_PITCH, "Segoe UI");
        mono  = CreateFontA(-ScaleDpi(13, dpi), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, q, FIXED_PITCH, "Consolas");
        code  = CreateFontA(-ScaleDpi(28, dpi), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, q, FIXED_PITCH, "Consolas");
    }
};

inline void SetCtrlFont(HWND ctrl, const UiFontSet& fonts, UiFontRole role) {
    if (!ctrl) return;
    TagControlFontRole(ctrl, role);
    if (HFONT f = fonts.ForRole(role)) {
        SendMessageA(ctrl, WM_SETFONT, reinterpret_cast<WPARAM>(f), FALSE);
    }
}

inline BOOL CALLBACK FontChildEnumProc(HWND child, LPARAM lparam) {
    const auto* fonts = reinterpret_cast<const UiFontSet*>(lparam);
    if (!fonts) return FALSE;
    INT_PTR raw = reinterpret_cast<INT_PTR>(GetPropA(child, "OmniFontRole"));
    if (raw > 0) {
        if (HFONT f = fonts->ForRole(static_cast<UiFontRole>(raw))) {
            SendMessageA(child, WM_SETFONT, reinterpret_cast<WPARAM>(f), FALSE);
        }
    }
    return TRUE;
}

inline void ApplyFontsRecursive(HWND parent, const UiFontSet& fonts) {
    if (parent) {
        EnumChildWindows(parent, FontChildEnumProc, reinterpret_cast<LPARAM>(&fonts));
    }
}

struct ThemedBrushSet {
    HBRUSH br_window = nullptr;
    HBRUSH br_nav    = nullptr;
    HBRUSH br_card   = nullptr;
    HBRUSH br_input  = nullptr;

    ~ThemedBrushSet() { Release(); }

    void Release() {
        if (br_window) { DeleteObject(br_window); br_window = nullptr; }
        if (br_nav)    { DeleteObject(br_nav);    br_nav    = nullptr; }
        if (br_card)   { DeleteObject(br_card);   br_card   = nullptr; }
        if (br_input)  { DeleteObject(br_input);  br_input  = nullptr; }
    }

    void Rebuild(const ThemePalette& pal) {
        Release();
        br_window = CreateSolidBrush(pal.bg_window);
        br_nav    = CreateSolidBrush(pal.bg_nav);
        br_card   = CreateSolidBrush(pal.bg_card);
        br_input  = CreateSolidBrush(pal.bg_input);
    }
};

inline TopBarLayout ComputeTopBarLayout(int client_w, int bar_h = 42, bool show_theme_pill = true, int dpi = 96, bool show_minimize = true) {
    TopBarLayout lay;
    lay.height = bar_h;
    int m6 = ScaleDpi(6, dpi);
    int m8 = ScaleDpi(8, dpi);
    lay.close_rc = { client_w - ScaleDpi(42, dpi), m6, client_w - ScaleDpi(10, dpi), bar_h - m6 };
    if (show_minimize) {
        lay.min_rc = { client_w - ScaleDpi(78, dpi), m6, client_w - ScaleDpi(46, dpi), bar_h - m6 };
    } else {
        lay.min_rc = { 0, 0, 0, 0 };
    }
    if (show_theme_pill) {
        int theme_r = show_minimize ? (client_w - ScaleDpi(86, dpi)) : (client_w - ScaleDpi(50, dpi));
        int theme_l = theme_r - ScaleDpi(110, dpi);
        lay.theme_rc = { theme_l, m8, theme_r, bar_h - m8 };
    } else {
        lay.theme_rc = { 0, 0, 0, 0 };
    }
    return lay;
}

inline TopBarBtn HitTestTopBarButtons(const TopBarLayout& lay, POINT pt) {
    if (PtInRect(&lay.close_rc, pt)) return TopBarBtn::Close;
    if (lay.min_rc.right > lay.min_rc.left && PtInRect(&lay.min_rc, pt)) return TopBarBtn::Minimize;
    if (lay.theme_rc.right > lay.theme_rc.left && PtInRect(&lay.theme_rc, pt)) return TopBarBtn::Theme;
    return TopBarBtn::None;
}

inline void FillSolidRectColor(HDC hdc, const RECT& rc, COLORREF col) {
    HBRUSH br = CreateSolidBrush(col);
    FillRect(hdc, &rc, br);
    DeleteObject(br);
}

inline void DrawRoundRectFilled(HDC hdc, const RECT& rc, int radius, COLORREF fill, COLORREF border_col) {
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pen  = CreatePen(PS_SOLID, 1, border_col);
    HGDIOBJ old_br  = SelectObject(hdc, br);
    HGDIOBJ old_pen = SelectObject(hdc, pen);
    RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, radius, radius);
    SelectObject(hdc, old_pen);
    SelectObject(hdc, old_br);
    DeleteObject(pen);
    DeleteObject(br);
}

inline void DrawCornerTicks(HDC hdc, const RECT& rc, COLORREF col, int len = 7, int pen_w = 2) {
    HPEN pen = CreatePen(PS_SOLID, (std::max)(1, pen_w), col);
    HGDIOBJ old = SelectObject(hdc, pen);
    // Top-left
    MoveToEx(hdc, rc.left, rc.top + len, nullptr);
    LineTo(hdc, rc.left, rc.top);
    LineTo(hdc, rc.left + len, rc.top);
    // Top-right
    MoveToEx(hdc, rc.right - 1 - len, rc.top, nullptr);
    LineTo(hdc, rc.right - 1, rc.top);
    LineTo(hdc, rc.right - 1, rc.top + len);
    // Bottom-left
    MoveToEx(hdc, rc.left, rc.bottom - 1 - len, nullptr);
    LineTo(hdc, rc.left, rc.bottom - 1);
    LineTo(hdc, rc.left + len, rc.bottom - 1);
    // Bottom-right
    MoveToEx(hdc, rc.right - 1 - len, rc.bottom - 1, nullptr);
    LineTo(hdc, rc.right - 1, rc.bottom - 1);
    LineTo(hdc, rc.right - 1, rc.bottom - 1 - len);
    SelectObject(hdc, old);
    DeleteObject(pen);
}

inline void DrawTechCard(HDC hdc, const RECT& rc, const ThemePalette& pal, const char* header_text, HFONT font_header, int dpi = 96) {
    DrawRoundRectFilled(hdc, rc, ScaleDpi(10, dpi), pal.bg_card, pal.border);
    DrawCornerTicks(hdc, rc, pal.accent_dim, ScaleDpi(6, dpi), ScaleDpi(2, dpi));
    if (header_text && header_text[0] != '\0') {
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, pal.text_accent);
        HGDIOBJ old_f = SelectObject(hdc, font_header);
        RECT trc = { rc.left + ScaleDpi(14, dpi), rc.top + ScaleDpi(8, dpi), rc.right - ScaleDpi(12, dpi), rc.top + ScaleDpi(28, dpi) };
        DrawTextA(hdc, header_text, -1, &trc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(hdc, old_f);
    }
}

// Geometric 3-pulse vector mark (non-figurative tech emblem)
inline void DrawGeometricSignalMark(HDC hdc, int x, int y, COLORREF accent, COLORREF dim, int dpi = 96) {
    int pw = (std::max)(1, ScaleDpi(2, dpi));
    HPEN p_accent = CreatePen(PS_SOLID, pw, accent);
    HPEN p_dim    = CreatePen(PS_SOLID, pw, dim);
    HGDIOBJ old   = SelectObject(hdc, p_accent);

    int y2  = y + ScaleDpi(2, dpi);
    int y14 = y + ScaleDpi(14, dpi);
    // Three angled parallel bars / signal chevrons
    MoveToEx(hdc, x, y14, nullptr);
    LineTo(hdc, x + ScaleDpi(6, dpi), y2);
    MoveToEx(hdc, x + ScaleDpi(7, dpi), y14, nullptr);
    LineTo(hdc, x + ScaleDpi(13, dpi), y2);

    SelectObject(hdc, p_dim);
    MoveToEx(hdc, x + ScaleDpi(14, dpi), y14, nullptr);
    LineTo(hdc, x + ScaleDpi(20, dpi), y2);

    SelectObject(hdc, old);
    DeleteObject(p_accent);
    DeleteObject(p_dim);
}

inline void DrawWindowChromeAndTopBar(HDC hdc,
                                      int client_w,
                                      int client_h,
                                      int sidebar_w,
                                      const TopBarLayout& top_lay,
                                      const ThemePalette& pal,
                                      ThemePreference pref,
                                      const char* title,
                                      TopBarBtn hovered_btn,
                                      HFONT font_title,
                                      HFONT font_small,
                                      int dpi = 96) {
    RECT full_rc = { 0, 0, client_w, client_h };
    FillSolidRectColor(hdc, full_rc, pal.bg_window);

    // Optional left navigation sidebar backdrop
    if (sidebar_w > 0) {
        RECT side_rc = { 0, top_lay.height, sidebar_w, client_h };
        FillSolidRectColor(hdc, side_rc, pal.bg_nav);

        HPEN p_div = CreatePen(PS_SOLID, 1, pal.border);
        HGDIOBJ old = SelectObject(hdc, p_div);
        MoveToEx(hdc, sidebar_w, top_lay.height, nullptr);
        LineTo(hdc, sidebar_w, client_h);
        SelectObject(hdc, old);
        DeleteObject(p_div);
    }

    // Top menu bar fill
    RECT bar_rc = { 0, 0, client_w, top_lay.height };
    FillSolidRectColor(hdc, bar_rc, pal.bg_nav);

    // Bottom neon hairline along top bar
    HPEN p_line = CreatePen(PS_SOLID, 1, pal.accent_dim);
    HGDIOBJ old_p = SelectObject(hdc, p_line);
    MoveToEx(hdc, 0, top_lay.height - 1, nullptr);
    LineTo(hdc, client_w, top_lay.height - 1);
    SelectObject(hdc, old_p);
    DeleteObject(p_line);

    // Geometric emblem & title text
    DrawGeometricSignalMark(hdc, ScaleDpi(14, dpi), (top_lay.height - ScaleDpi(16, dpi)) / 2, pal.accent, pal.accent_dim, dpi);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, pal.text_primary);
    HGDIOBJ old_f = SelectObject(hdc, font_title);
    int btn_left = (top_lay.min_rc.right > top_lay.min_rc.left) ? top_lay.min_rc.left : top_lay.close_rc.left;
    int right_limit = (top_lay.theme_rc.left > 0) ? (top_lay.theme_rc.left - ScaleDpi(8, dpi)) : (btn_left - ScaleDpi(8, dpi));
    RECT title_rc = { ScaleDpi(44, dpi), 0, right_limit, top_lay.height };
    DrawTextA(hdc, title, -1, &title_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(hdc, old_f);

    // Theme Cycle Pill button
    if (top_lay.theme_rc.right > top_lay.theme_rc.left) {
        bool hov = (hovered_btn == TopBarBtn::Theme);
        DrawRoundRectFilled(hdc, top_lay.theme_rc, ScaleDpi(10, dpi),
                            hov ? pal.bg_btn_hover : pal.accent_soft,
                            hov ? pal.accent : pal.accent_dim);
        HGDIOBJ old_sf = SelectObject(hdc, font_small);
        SetTextColor(hdc, pal.is_dark ? pal.text_accent : pal.text_primary);
        DrawTextA(hdc, ThemePrefShortLabel(pref), -1,
                  const_cast<RECT*>(&top_lay.theme_rc),
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(hdc, old_sf);
    }

    int glyph_pen_w = (std::max)(1, ScaleDpi(2, dpi));
    int r8 = ScaleDpi(8, dpi);
    // Minimize button
    if (top_lay.min_rc.right > top_lay.min_rc.left) {
        bool hov = (hovered_btn == TopBarBtn::Minimize);
        DrawRoundRectFilled(hdc, top_lay.min_rc, r8,
                            hov ? pal.bg_btn_hover : pal.bg_nav,
                            hov ? pal.accent_dim : pal.bg_nav);
        HPEN pm = CreatePen(PS_SOLID, glyph_pen_w, pal.text_primary);
        HGDIOBJ op = SelectObject(hdc, pm);
        int cx = (top_lay.min_rc.left + top_lay.min_rc.right) / 2;
        int cy = (top_lay.min_rc.top + top_lay.min_rc.bottom) / 2 + ScaleDpi(2, dpi);
        MoveToEx(hdc, cx - ScaleDpi(5, dpi), cy, nullptr);
        LineTo(hdc, cx + ScaleDpi(6, dpi), cy);
        SelectObject(hdc, op);
        DeleteObject(pm);
    }

    // Close button
    {
        bool hov = (hovered_btn == TopBarBtn::Close);
        DrawRoundRectFilled(hdc, top_lay.close_rc, r8,
                            hov ? pal.danger : pal.bg_nav,
                            hov ? pal.danger : pal.bg_nav);
        HPEN px = CreatePen(PS_SOLID, glyph_pen_w, hov ? RGB(255, 255, 255) : pal.text_primary);
        HGDIOBJ op = SelectObject(hdc, px);
        int cx = (top_lay.close_rc.left + top_lay.close_rc.right) / 2;
        int cy = (top_lay.close_rc.top + top_lay.close_rc.bottom) / 2;
        int d4 = ScaleDpi(4, dpi);
        int d5 = ScaleDpi(5, dpi);
        MoveToEx(hdc, cx - d4, cy - d4, nullptr);
        LineTo(hdc, cx + d5, cy + d5);
        MoveToEx(hdc, cx + d4, cy - d4, nullptr);
        LineTo(hdc, cx - d5, cy + d5);
        SelectObject(hdc, op);
        DeleteObject(px);
    }

    // Crisp outer window frame matching rounded corner aesthetic
    HPEN p_outer = CreatePen(PS_SOLID, 1, pal.is_dark ? pal.accent_dim : pal.border);
    HBRUSH h_null = static_cast<HBRUSH>(GetStockObject(NULL_BRUSH));
    HGDIOBJ ob = SelectObject(hdc, h_null);
    HGDIOBJ oo = SelectObject(hdc, p_outer);
    int r24 = ScaleDpi(24, dpi);
    RoundRect(hdc, 0, 0, client_w, client_h, r24, r24);
    SelectObject(hdc, oo);
    SelectObject(hdc, ob);
    DeleteObject(p_outer);
}

inline void DrawOwnerButton(const DRAWITEMSTRUCT* dis,
                            const ThemePalette& pal,
                            ThemedBtnKind kind,
                            HFONT font,
                            int dpi = 96) {
    if (!dis) return;
    HDC hdc = dis->hDC;
    RECT rc = dis->rcItem;
    bool disabled = (dis->itemState & ODS_DISABLED) != 0;
    bool pressed  = (dis->itemState & ODS_SELECTED) != 0;
    bool focused  = (dis->itemState & ODS_FOCUS) != 0;

    COLORREF fill   = pal.bg_btn;
    COLORREF border = pal.border;
    COLORREF txt    = pal.text_primary;

    if (kind == ThemedBtnKind::Primary) {
        COLORREF primary_fill    = pal.is_dark ? RGB(28, 128, 68) : RGB(24, 136, 70);
        COLORREF primary_pressed = pal.is_dark ? RGB(21, 98, 52)  : RGB(18, 108, 55);
        COLORREF primary_border  = pal.is_dark ? RGB(52, 178, 102) : RGB(20, 114, 58);
        fill   = disabled ? pal.bg_btn : (pressed ? primary_pressed : primary_fill);
        border = disabled ? pal.border : primary_border;
        txt    = disabled ? pal.text_secondary : RGB(244, 252, 247);
    } else if (kind == ThemedBtnKind::Danger) {
        fill   = disabled ? pal.bg_btn : (pressed ? pal.danger_hover : pal.danger);
        border = disabled ? pal.border : pal.danger;
        txt    = disabled ? pal.text_secondary : RGB(255, 255, 255);
    } else if (kind == ThemedBtnKind::NavTabActive) {
        fill   = pal.accent_soft;
        border = pal.accent_dim;
        txt    = pal.is_dark ? pal.text_accent : pal.text_primary;
    } else if (kind == ThemedBtnKind::NavTabIdle) {
        fill   = pressed ? pal.bg_btn_hover : pal.bg_nav;
        border = pal.bg_nav;
        txt    = pal.text_secondary;
    } else {
        fill   = pressed ? pal.bg_btn_hover : pal.bg_btn;
        border = focused ? pal.accent : pal.border;
        txt    = disabled ? pal.text_secondary : pal.text_primary;
    }

    // Paint under-corner backdrop first so rounded corners match parent surface
    COLORREF behind = (kind == ThemedBtnKind::NavTabActive || kind == ThemedBtnKind::NavTabIdle)
                          ? pal.bg_nav : pal.bg_window;
    FillSolidRectColor(hdc, rc, behind);

    int radius = ScaleDpi((kind == ThemedBtnKind::NavTabActive || kind == ThemedBtnKind::NavTabIdle) ? 8 : 10, dpi);
    DrawRoundRectFilled(hdc, rc, radius, fill, border);

    if (kind == ThemedBtnKind::NavTabActive) {
        int m6 = ScaleDpi(6, dpi);
        RECT bar = { rc.left + ScaleDpi(2, dpi), rc.top + m6, rc.left + ScaleDpi(6, dpi), rc.bottom - m6 };
        FillSolidRectColor(hdc, bar, pal.accent);
    }

    char caption[128] = {};
    GetWindowTextA(dis->hwndItem, caption, sizeof(caption));

    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, txt);
    HGDIOBJ old_f = SelectObject(hdc, font);
    RECT trc = rc;
    UINT fmt = DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX;
    if (kind == ThemedBtnKind::NavTabActive || kind == ThemedBtnKind::NavTabIdle) {
        trc.left += ScaleDpi(14, dpi);
        fmt |= DT_LEFT;
    } else {
        fmt |= DT_CENTER;
    }
    DrawTextA(hdc, caption, -1, &trc, fmt);
    SelectObject(hdc, old_f);
}

inline BOOL CALLBACK ThemeChildEnumProc(HWND child, LPARAM lparam) {
    bool is_dark = (lparam != 0);
    char cls[64] = {};
    GetClassNameA(child, cls, sizeof(cls));
    if (_stricmp(cls, "Button") == 0) {
        LONG style = GetWindowLongA(child, GWL_STYLE) & BS_TYPEMASK;
        if (style == BS_AUTOCHECKBOX || style == BS_CHECKBOX ||
            style == BS_AUTORADIOBUTTON || style == BS_RADIOBUTTON ||
            style == BS_GROUPBOX) {
            // Disabling visual styles lets WM_CTLCOLOR* paint dark/light text & check labels cleanly
            SetWindowTheme(child, L"", L"");
        }
    } else if (_stricmp(cls, "ListBox") == 0 || _stricmp(cls, "Edit") == 0 || _stricmp(cls, "SysListView32") == 0) {
        SetWindowTheme(child, is_dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
    } else if (_stricmp(cls, "ComboBox") == 0) {
        SetWindowTheme(child, is_dark ? L"DarkMode_CFD" : L"Explorer", nullptr);
    }
    InvalidateRect(child, nullptr, TRUE);
    return TRUE;
}

inline void ApplyControlThemeRecursive(HWND parent, bool is_dark) {
    if (parent) {
        EnumChildWindows(parent, ThemeChildEnumProc, static_cast<LPARAM>(is_dark ? 1 : 0));
    }
}

inline bool HandleThemedCtlColor(UINT msg,
                                 WPARAM wparam,
                                 LPARAM lparam,
                                 const ThemedBrushSet& brushes,
                                 const ThemePalette& pal,
                                 LRESULT& out_res) {
    HDC hdc = reinterpret_cast<HDC>(wparam);
    HWND ctrl = reinterpret_cast<HWND>(lparam);
    if (msg == WM_CTLCOLORSTATIC || msg == WM_CTLCOLORBTN) {
        SetTextColor(hdc, pal.text_primary);
        int surface = ctrl ? static_cast<int>(reinterpret_cast<INT_PTR>(GetPropA(ctrl, "OmniSurfaceKind"))) : 0;
        COLORREF bk = (surface == 1) ? pal.bg_card : (surface == 2 ? pal.bg_nav : pal.bg_window);
        HBRUSH br   = (surface == 1) ? brushes.br_card : (surface == 2 ? brushes.br_nav : brushes.br_window);
        SetBkColor(hdc, bk);
        out_res = reinterpret_cast<LRESULT>(br);
        return true;
    }
    if (msg == WM_CTLCOLOREDIT || msg == WM_CTLCOLORLISTBOX) {
        SetTextColor(hdc, pal.text_primary);
        SetBkColor(hdc, pal.bg_input);
        out_res = reinterpret_cast<LRESULT>(brushes.br_input);
        return true;
    }
    return false;
}

} // namespace omni::common
