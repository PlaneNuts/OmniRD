#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <shellapi.h>

#include <atomic>
#include <string>

#pragma comment(lib, "shell32.lib")

namespace omni::common {

constexpr const char* kClientGuiMutexName   = "Local\\OmniRDClientGuiSingleton";
constexpr const char* kClientGuiRestoreEv   = "Local\\OmniRDClientRestoreEvent";

class ClientSingleInstanceGuard {
public:
    ClientSingleInstanceGuard() = default;
    ~ClientSingleInstanceGuard() { Release(); }

    ClientSingleInstanceGuard(const ClientSingleInstanceGuard&) = delete;
    ClientSingleInstanceGuard& operator=(const ClientSingleInstanceGuard&) = delete;

    // Returns true if this process is the primary interactive GUI instance.
    // Returns false if another interactive GUI instance already holds the mutex
    // (after optionally signaling it via restore_event_name to restore/focus its window).
    bool AcquireOrSignalExisting(const char* mutex_name = kClientGuiMutexName,
                                 const char* restore_event_name = kClientGuiRestoreEv,
                                 bool signal_existing = true) {
        Release();
        mutex_ = CreateMutexA(nullptr, FALSE, mutex_name);
        if (!mutex_) return true; // Fail open cleanly if OS refuses handle creation
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            if (signal_existing) {
                HANDLE ev = OpenEventA(EVENT_MODIFY_STATE, FALSE, restore_event_name);
                if (ev) {
                    SetEvent(ev);
                    CloseHandle(ev);
                }
            }
            CloseHandle(mutex_);
            mutex_ = nullptr;
            return false;
        }
        restore_event_ = CreateEventA(nullptr, FALSE, FALSE, restore_event_name);
        return true;
    }

    bool PollRestoreRequested() const {
        if (!restore_event_) return false;
        return WaitForSingleObject(restore_event_, 0) == WAIT_OBJECT_0;
    }

    void Release() {
        if (restore_event_) {
            CloseHandle(restore_event_);
            restore_event_ = nullptr;
        }
        if (mutex_) {
            CloseHandle(mutex_);
            mutex_ = nullptr;
        }
    }

private:
    HANDLE mutex_ = nullptr;
    HANDLE restore_event_ = nullptr;
};

enum class ClientTrayAction : int {
    None = 0,
    Restore = 1,
    Disconnect = 2,
    Exit = 3
};

class ClientTrayController {
public:
    ClientTrayController() = default;
    ~ClientTrayController() { Destroy(); }

    void SetNotifyTarget(HWND notify_hwnd, UINT notify_msg) {
        notify_hwnd_ = notify_hwnd;
        notify_msg_ = notify_msg;
    }

    bool EnsureCreated(bool show_disconnect_item, const char* tooltip = "Omni Remote Desktop") {
        show_disconnect_ = show_disconnect_item;
        last_tooltip_ = (tooltip && tooltip[0] != '\0') ? tooltip : "Omni Remote Desktop";
        if (wm_taskbar_created_ == 0) {
            wm_taskbar_created_ = RegisterWindowMessageA("TaskbarCreated");
        }
        if (!hwnd_) {
            WNDCLASSEXA wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = TrayWndProc;
            wc.hInstance = GetModuleHandleA(nullptr);
            wc.lpszClassName = "OmniRDClientTrayMsgWnd";
            RegisterClassExA(&wc);

            hwnd_ = CreateWindowExA(0, wc.lpszClassName, "OmniRDClientTray", 0,
                                    0, 0, 0, 0, nullptr, nullptr, wc.hInstance, this);
            if (!hwnd_) return false;
        }

        NOTIFYICONDATAA nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd_;
        nid.uID = 101;
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        nid.uCallbackMessage = kTrayCallbackMsg;
        HINSTANCE hinst = GetModuleHandleA(nullptr);
        nid.hIcon = static_cast<HICON>(LoadImageA(
            hinst, MAKEINTRESOURCEA(1), IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
        if (!nid.hIcon) nid.hIcon = LoadIconA(hinst, MAKEINTRESOURCEA(1));
        if (!nid.hIcon) nid.hIcon = LoadIconA(nullptr, IDI_APPLICATION);
        strncpy_s(nid.szTip, sizeof(nid.szTip), last_tooltip_.c_str(), _TRUNCATE);

        if (!icon_added_) {
            icon_added_ = (Shell_NotifyIconA(NIM_ADD, &nid) != FALSE);
        } else {
            if (!Shell_NotifyIconA(NIM_MODIFY, &nid)) {
                icon_added_ = (Shell_NotifyIconA(NIM_ADD, &nid) != FALSE);
            }
        }
        return icon_added_;
    }

    bool IsIconActive() const { return icon_added_; }

    void Destroy() {
        if (icon_added_ && hwnd_) {
            NOTIFYICONDATAA nid{};
            nid.cbSize = sizeof(nid);
            nid.hWnd = hwnd_;
            nid.uID = 101;
            Shell_NotifyIconA(NIM_DELETE, &nid);
            icon_added_ = false;
        }
        if (hwnd_) {
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
    }

    ClientTrayAction ConsumeAction() {
        PumpTrayMessages();
        int v = pending_action_.exchange(0, std::memory_order_acq_rel);
        return static_cast<ClientTrayAction>(v);
    }

    void PumpTrayMessages() {
        if (!hwnd_) return;
        MSG m{};
        while (PeekMessageA(&m, hwnd_, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageA(&m);
        }
    }

private:
    static constexpr UINT kTrayCallbackMsg = WM_APP + 77;
    static constexpr UINT kCmdRestore      = 1001;
    static constexpr UINT kCmdDisconnect   = 1002;
    static constexpr UINT kCmdExit         = 1003;

    void QueueAction(ClientTrayAction act) {
        pending_action_.store(static_cast<int>(act), std::memory_order_release);
        if (notify_hwnd_ && notify_msg_ != 0 && IsWindow(notify_hwnd_)) {
            PostMessageA(notify_hwnd_, notify_msg_, 0, 0);
        }
    }

    static LRESULT CALLBACK TrayWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTA*>(lparam);
            SetWindowLongPtrA(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        auto* self = reinterpret_cast<ClientTrayController*>(GetWindowLongPtrA(hwnd, GWLP_USERDATA));
        if (self && self->wm_taskbar_created_ != 0 && msg == self->wm_taskbar_created_) {
            self->icon_added_ = false;
            self->EnsureCreated(self->show_disconnect_, self->last_tooltip_.c_str());
            return 0;
        }
        if (self && msg == kTrayCallbackMsg) {
            if (lparam == WM_LBUTTONDBLCLK || lparam == WM_LBUTTONUP) {
                self->QueueAction(ClientTrayAction::Restore);
            } else if (lparam == WM_RBUTTONUP || lparam == WM_CONTEXTMENU) {
                POINT pt{};
                GetCursorPos(&pt);
                HMENU menu = CreatePopupMenu();
                if (menu) {
                    AppendMenuA(menu, MF_STRING, kCmdRestore, "Open / Restore Omni RD Window");
                    if (self->show_disconnect_) {
                        AppendMenuA(menu, MF_STRING, kCmdDisconnect, "Disconnect Session");
                    }
                    AppendMenuA(menu, MF_SEPARATOR, 0, nullptr);
                    AppendMenuA(menu, MF_STRING, kCmdExit, "Close Omni RD");
                    SetForegroundWindow(hwnd);
                    UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
                    DestroyMenu(menu);
                    if (cmd == kCmdRestore) {
                        self->QueueAction(ClientTrayAction::Restore);
                    } else if (cmd == kCmdDisconnect) {
                        self->QueueAction(ClientTrayAction::Disconnect);
                    } else if (cmd == kCmdExit) {
                        self->QueueAction(ClientTrayAction::Exit);
                    }
                }
            }
            return 0;
        }
        return DefWindowProcA(hwnd, msg, wparam, lparam);
    }

    HWND hwnd_ = nullptr;
    HWND notify_hwnd_ = nullptr;
    UINT notify_msg_ = 0;
    UINT wm_taskbar_created_ = 0;
    bool icon_added_ = false;
    bool show_disconnect_ = false;
    std::string last_tooltip_ = "Omni Remote Desktop";
    std::atomic<int> pending_action_{ 0 };
};

} // namespace omni::common
