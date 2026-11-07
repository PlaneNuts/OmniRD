#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace sonic {

// ============================================================================
// Toggleable Dark-Themed Debug Console (CMD) Window
// - Captures all std::printf / stdout / stderr output via an in-process pipe
// - Uses WS_EX_TOOLWINDOW so it NEVER creates an icon in the Windows Taskbar
// - Can be toggled visible/hidden at any time from the Host Dashboard or Client
// ============================================================================
class DebugConsole {
public:
    static void Initialize(const char* window_title, bool start_visible = false) {
        if (s_initialized_.exchange(true)) {
            SetVisible(start_visible);
            return;
        }

        s_title_ = window_title ? window_title : "Sonic_VD Debug Console";
        s_visible_.store(start_visible);

        SECURITY_ATTRIBUTES sa = {};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;

        char pipe_name[128];
        std::snprintf(pipe_name, sizeof(pipe_name), "\\\\.\\pipe\\SonicVD_DebugConsole_%lu_%llu",
                      GetCurrentProcessId(), static_cast<unsigned long long>(GetTickCount64()));

        s_pipe_read_ = CreateNamedPipeA(
            pipe_name,
            PIPE_ACCESS_INBOUND,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            1,
            65536,
            65536,
            0,
            &sa);

        if (s_pipe_read_ != INVALID_HANDLE_VALUE) {
            FILE* fp_out = nullptr;
            freopen_s(&fp_out, pipe_name, "w", stdout);
            setvbuf(stdout, nullptr, _IONBF, 0);

            FILE* fp_err = nullptr;
            freopen_s(&fp_err, "CONOUT$", "w", stderr);
        }

        s_ui_thread_ = std::thread([start_visible]() {
            WNDCLASSEXA wc = { sizeof(wc) };
            wc.lpfnWndProc = ConsoleWndProc;
            wc.hInstance = GetModuleHandleA(nullptr);
            wc.hIcon = LoadIconA(wc.hInstance, MAKEINTRESOURCEA(1));
            wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
            wc.hbrBackground = CreateSolidBrush(RGB(12, 12, 12));
            wc.lpszClassName = "SonicVDDebugConsoleWnd";
            RegisterClassExA(&wc);

            // WS_EX_TOOLWINDOW prevents any icon from appearing in the Windows Taskbar
            s_hwnd_ = CreateWindowExA(
                WS_EX_TOOLWINDOW,
                wc.lpszClassName,
                s_title_.c_str(),
                WS_OVERLAPPEDWINDOW,
                CW_USEDEFAULT, CW_USEDEFAULT, 780, 440,
                nullptr, nullptr, wc.hInstance, nullptr);

            if (start_visible) {
                ShowWindow(s_hwnd_, SW_SHOW);
                UpdateWindow(s_hwnd_);
            } else {
                ShowWindow(s_hwnd_, SW_HIDE);
            }

            // Spawn reader thread to pump stdout pipe lines into the console window
            std::thread reader_thread([]() {
                if (s_pipe_read_ == INVALID_HANDLE_VALUE) return;
                ConnectNamedPipe(s_pipe_read_, nullptr);
                char buf[2048];
                DWORD bytes_read = 0;
                while (s_running_.load() && ReadFile(s_pipe_read_, buf, sizeof(buf) - 1, &bytes_read, nullptr) && bytes_read > 0) {
                    buf[bytes_read] = '\0';
                    AppendLogText(buf);
                }
            });
            reader_thread.detach();

            MSG msg;
            while (s_running_.load() && GetMessageA(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageA(&msg);
            }
        });
        s_ui_thread_.detach();
    }

    static void SetVisible(bool visible) {
        s_visible_.store(visible);
        if (s_hwnd_) {
            PostMessageA(s_hwnd_, WM_APP + 10, visible ? 1 : 0, 0);
        }
    }

    static bool IsVisible() {
        return s_visible_.load();
    }

    static void SetCloseCallback(std::function<void(bool)> cb) {
        std::lock_guard<std::mutex> lock(s_mutex_);
        s_on_visibility_changed_ = std::move(cb);
    }

private:
    static void AppendLogText(const char* raw_text) {
        std::string formatted;
        formatted.reserve(std::strlen(raw_text) + 32);
        for (const char* p = raw_text; *p != '\0'; ++p) {
            if (*p == '\n' && (p == raw_text || *(p - 1) != '\r')) {
                formatted += "\r\n";
            } else {
                formatted += *p;
            }
        }

        {
            std::lock_guard<std::mutex> lock(s_mutex_);
            s_log_buffer_ += formatted;
            if (s_log_buffer_.size() > 64000) {
                s_log_buffer_.erase(0, s_log_buffer_.size() - 48000);
            }
        }

        if (s_hwnd_) {
            PostMessageA(s_hwnd_, WM_APP + 11, 0, 0);
        }
    }

    static LRESULT CALLBACK ConsoleWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        switch (msg) {
            case WM_CREATE: {
                s_bg_brush_ = CreateSolidBrush(RGB(12, 12, 12));
                s_font_ = CreateFontA(15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, FIXED_PITCH, "Consolas");

                RECT rc;
                GetClientRect(hwnd, &rc);
                s_edit_ = CreateWindowExA(
                    0, "EDIT", "",
                    WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY,
                    4, 4, rc.right - 8, rc.bottom - 8,
                    hwnd, nullptr, nullptr, nullptr);
                SendMessageA(s_edit_, WM_SETFONT, reinterpret_cast<WPARAM>(s_font_), TRUE);
                SendMessageA(s_edit_, EM_SETLIMITTEXT, 0x7FFFFFFF, 0);
                {
                    std::lock_guard<std::mutex> lock(s_mutex_);
                    if (!s_log_buffer_.empty()) {
                        SetWindowTextA(s_edit_, s_log_buffer_.c_str());
                    }
                }
                return 0;
            }

            case WM_SIZE: {
                if (s_edit_) {
                    int w = LOWORD(lparam);
                    int h = HIWORD(lparam);
                    MoveWindow(s_edit_, 4, 4, (w > 8 ? w - 8 : w), (h > 8 ? h - 8 : h), TRUE);
                }
                return 0;
            }

            case WM_CTLCOLORSTATIC:
            case WM_CTLCOLOREDIT: {
                HDC hdc = reinterpret_cast<HDC>(wparam);
                SetTextColor(hdc, RGB(204, 204, 204));
                SetBkColor(hdc, RGB(12, 12, 12));
                return reinterpret_cast<LRESULT>(s_bg_brush_);
            }

            case WM_APP + 10: {
                bool show = (wparam != 0);
                ShowWindow(hwnd, show ? SW_SHOW : SW_HIDE);
                if (show) {
                    SetForegroundWindow(hwnd);
                }
                return 0;
            }

            case WM_APP + 11: {
                if (s_edit_) {
                    std::string copy;
                    {
                        std::lock_guard<std::mutex> lock(s_mutex_);
                        copy = s_log_buffer_;
                    }
                    SetWindowTextA(s_edit_, copy.c_str());
                    int len = GetWindowTextLengthA(s_edit_);
                    SendMessageA(s_edit_, EM_SETSEL, len, len);
                    SendMessageA(s_edit_, EM_SCROLLCARET, 0, 0);
                }
                return 0;
            }

            case WM_CLOSE: {
                // Hide instead of closing so the user can re-open it anytime from the Dashboard
                s_visible_.store(false);
                ShowWindow(hwnd, SW_HIDE);
                std::function<void(bool)> cb;
                {
                    std::lock_guard<std::mutex> lock(s_mutex_);
                    cb = s_on_visibility_changed_;
                }
                if (cb) cb(false);
                return 0;
            }
        }
        return DefWindowProcA(hwnd, msg, wparam, lparam);
    }

    static inline std::atomic<bool> s_initialized_{false};
    static inline std::atomic<bool> s_running_{true};
    static inline std::atomic<bool> s_visible_{false};
    static inline HANDLE s_pipe_read_ = INVALID_HANDLE_VALUE;
    static inline HWND s_hwnd_ = nullptr;
    static inline HWND s_edit_ = nullptr;
    static inline HFONT s_font_ = nullptr;
    static inline HBRUSH s_bg_brush_ = nullptr;
    static inline std::string s_title_;
    static inline std::string s_log_buffer_;
    static inline std::mutex s_mutex_;
    static inline std::thread s_ui_thread_;
    static inline std::function<void(bool)> s_on_visibility_changed_;
};

} // namespace sonic
