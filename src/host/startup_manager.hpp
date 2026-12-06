#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <winsvc.h>
#include <wtsapi32.h>
#include <userenv.h>
#include <tlhelp32.h>

#include "../common/host_state.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "wtsapi32.lib")
#pragma comment(lib, "userenv.lib")

namespace omni::host {

// ============================================================================
// Native Windows SYSTEM Service & Console Session Watchdog Manager
// - Runs `OmniRDHostService` in Session 0 as NT AUTHORITY\SYSTEM
// - Automatically spawns and supervises `omni_host.exe --agent` as SYSTEM
//   inside the active physical/VM Console Session (WTSGetActiveConsoleSessionId())
// - Persists across cold reboots (pre-logon Winlogon screen), UAC prompts,
//   user sign-ins, fast user switching, and user logoffs!
// ============================================================================
class HostStartupManager {
public:
    static constexpr const char* kServiceName        = "OmniRDHostService";
    static constexpr const char* kServiceDisplayName = "Omni Remote Desktop Host Service";
    static constexpr const char* kAgentMutexName     = "Global\\OmniRD_Host_Agent_Mutex";
    static constexpr const char* kShowDashEventName  = "Global\\OmniRD_Host_ShowDashboard_Event";
    static constexpr const char* kManualStopEventName = "Global\\OmniRD_Host_ManualStop_Event";
    static constexpr const char* kGracefulExitEventName = "Global\\OmniRD_Host_GracefulExit_Event";

    // Creates a permissive SECURITY_DESCRIPTOR (NULL DACL) so both SYSTEM and standard desktop users
    // can open and signal global synchronization events without UAC elevation prompts.
    static void InitPermissiveSecurityAttributes(SECURITY_ATTRIBUTES& sa, SECURITY_DESCRIPTOR& sd) {
        InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
        SetSecurityDescriptorDacl(&sd, TRUE, nullptr, FALSE);
        sa.nLength = sizeof(SECURITY_ATTRIBUTES);
        sa.lpSecurityDescriptor = &sd;
        sa.bInheritHandle = FALSE;
    }

    static HANDLE CreateOrOpenGlobalEvent(const char* name, BOOL manual_reset, BOOL initial_state) {
        SECURITY_ATTRIBUTES sa = {};
        SECURITY_DESCRIPTOR sd = {};
        InitPermissiveSecurityAttributes(sa, sd);
        HANDLE h = CreateEventA(&sa, manual_reset, initial_state, name);
        if (!h) {
            h = OpenEventA(EVENT_ALL_ACCESS | SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, name);
        }
        return h;
    }

    static HANDLE CreateAgentSingleInstanceMutex(bool& out_already_running) {
        SECURITY_ATTRIBUTES sa = {};
        SECURITY_DESCRIPTOR sd = {};
        InitPermissiveSecurityAttributes(sa, sd);
        HANDLE hMutex = CreateMutexA(&sa, FALSE, kAgentMutexName);
        out_already_running = (hMutex != nullptr && GetLastError() == ERROR_ALREADY_EXISTS);
        return hMutex;
    }

    static void SignalShowDashboard() {
        HANDLE hEv = CreateOrOpenGlobalEvent(kShowDashEventName, FALSE, FALSE);
        if (hEv) {
            SetEvent(hEv);
            CloseHandle(hEv);
        }
    }

    static void SetManualStopState(bool stopped) {
        HANDLE hEv = CreateOrOpenGlobalEvent(kManualStopEventName, TRUE, FALSE);
        if (hEv) {
            if (stopped) SetEvent(hEv);
            else ResetEvent(hEv);
            CloseHandle(hEv);
        }
    }

    static bool IsManualStopActive() {
        HANDLE hEv = OpenEventA(SYNCHRONIZE, FALSE, kManualStopEventName);
        if (!hEv) return false;
        bool signaled = (WaitForSingleObject(hEv, 0) == WAIT_OBJECT_0);
        CloseHandle(hEv);
        return signaled;
    }

    // Ensures HKLM\SOFTWARE\Omni_RD has a permissive NULL DACL so both SYSTEM and standard AD users
    // can read/write persistent session state (AccessPin, ActiveClientIp) across session transitions.
    static HKEY OpenOrCreateSharedRegistryKey(REGSAM sam_desired = KEY_READ | KEY_WRITE) {
        SECURITY_ATTRIBUTES sa = {};
        SECURITY_DESCRIPTOR sd = {};
        InitPermissiveSecurityAttributes(sa, sd);

        HKEY hKey = nullptr;
        if (RegCreateKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Omni_RD", 0, nullptr,
                            REG_OPTION_NON_VOLATILE, sam_desired, &sa, &hKey, nullptr) == ERROR_SUCCESS) {
            if (sam_desired & WRITE_DAC) {
                RegSetKeySecurity(hKey, DACL_SECURITY_INFORMATION, &sd);
            }
            return hKey;
        }
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Omni_RD", 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
            return hKey;
        }
        return nullptr;
    }

    // Persists the 6-digit Host Access PIN in HKLM\SOFTWARE\Omni_RD so it remains stable
    // across user logoffs, session transitions, and reboots.
    static std::string LoadOrSavePersistentPin(const std::string& fallback_pin) {
        HKEY hKey = OpenOrCreateSharedRegistryKey(KEY_READ | KEY_WRITE);
        if (!hKey) {
            hKey = OpenOrCreateSharedRegistryKey(KEY_READ);
        }
        if (hKey) {
            char buf[32] = {};
            DWORD sz = sizeof(buf);
            DWORD type = 0;
            if (RegQueryValueExA(hKey, "AccessPin", nullptr, &type, reinterpret_cast<LPBYTE>(buf), &sz) == ERROR_SUCCESS &&
                type == REG_SZ && std::strlen(buf) == 6) {
                RegCloseKey(hKey);
                return std::string(buf);
            }
            RegSetValueExA(hKey, "AccessPin", 0, REG_SZ,
                           reinterpret_cast<const BYTE*>(fallback_pin.c_str()),
                           static_cast<DWORD>(fallback_pin.size() + 1));
            RegCloseKey(hKey);
        }
        return fallback_pin;
    }

    static DWORD GetCurrentSessionId() {
        DWORD sid = 0;
        if (ProcessIdToSessionId(GetCurrentProcessId(), &sid)) {
            return sid;
        }
        return WTSGetActiveConsoleSessionId();
    }

    static std::string GetActiveConsoleUsername(DWORD session_id = 0xFFFFFFFF) {
        if (session_id == 0xFFFFFFFF) {
            session_id = GetCurrentSessionId();
        }
        if (session_id == 0xFFFFFFFF || session_id == 0) {
            return "";
        }
        LPSTR buf = nullptr;
        DWORD bytes = 0;
        if (!WTSQuerySessionInformationA(WTS_CURRENT_SERVER_HANDLE, session_id, WTSUserName, &buf, &bytes) || !buf) {
            return "";
        }
        std::string user = buf;
        WTSFreeMemory(buf);
        return user;
    }

    static bool IsSessionLocked(DWORD session_id) {
        if (session_id == 0xFFFFFFFF || session_id == 0) {
            return true;
        }
        LPSTR buf = nullptr;
        DWORD bytes = 0;
        if (!WTSQuerySessionInformationA(WTS_CURRENT_SERVER_HANDLE, session_id, WTSSessionInfoEx, &buf, &bytes) || !buf) {
            return false;
        }
        bool locked = false;
        if (bytes >= sizeof(WTSINFOEXA)) {
            const auto* info = reinterpret_cast<const WTSINFOEXA*>(buf);
            if (info->Level == 1) {
                locked = (info->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_LOCK);
            }
        }
        WTSFreeMemory(buf);
        return locked;
    }

    // Returns true when this Host process runs under NT AUTHORITY\SYSTEM (required for WinSta0\Winlogon access).
    static bool IsRunningAsSystem() {
        SID_IDENTIFIER_AUTHORITY nt_auth = SECURITY_NT_AUTHORITY;
        PSID sys_sid = nullptr;
        if (!AllocateAndInitializeSid(&nt_auth, 1, SECURITY_LOCAL_SYSTEM_RID,
                                      0, 0, 0, 0, 0, 0, 0, &sys_sid)) {
            return false;
        }
        BOOL is_sys = FALSE;
        bool ok = (CheckTokenMembership(nullptr, sys_sid, &is_sys) != FALSE && is_sys != FALSE);
        FreeSid(sys_sid);
        return ok;
    }

    // Returns true when this Host process can capture and inject input on the WinSta0\Winlogon desktop.
    static bool CanAccessWinlogonDesktop() {
        if (IsRunningAsSystem()) return true;
        HDESK hWinlogon = OpenDesktopA("Winlogon", 0, FALSE, DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS);
        if (hWinlogon) {
            CloseDesktop(hWinlogon);
            return true;
        }
        return false;
    }

    // Locks the target interactive user's workstation reliably even when the Host Agent runs as SYSTEM.
    static bool LockConsoleWorkStation(DWORD target_sid = 0xFFFFFFFF) {
        DWORD sid = (target_sid != 0xFFFFFFFF) ? target_sid : GetCurrentSessionId();
        if (sid != 0xFFFFFFFF && sid != 0) {
            HANDLE hProcToken = nullptr;
            if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hProcToken)) {
                EnableTokenPrivilege(hProcToken, SE_TCB_NAME);
                EnableTokenPrivilege(hProcToken, SE_ASSIGNPRIMARYTOKEN_NAME);
                EnableTokenPrivilege(hProcToken, SE_INCREASE_QUOTA_NAME);
                CloseHandle(hProcToken);
            }

            HANDLE hUserTok = nullptr;
            if (WTSQueryUserToken(sid, &hUserTok) && hUserTok != nullptr) {
                HANDLE hPrimary = nullptr;
                if (!DuplicateTokenEx(hUserTok, MAXIMUM_ALLOWED, nullptr,
                                      SecurityImpersonation, TokenPrimary, &hPrimary)) {
                    hPrimary = hUserTok;
                    hUserTok = nullptr;
                }
                bool launched = false;
                if (hPrimary) {
                    char sys_dir[MAX_PATH] = "C:\\Windows\\System32";
                    GetSystemDirectoryA(sys_dir, MAX_PATH);
                    std::string cmd = std::string(sys_dir) + "\\rundll32.exe user32.dll,LockWorkStation";
                    std::vector<char> mutable_cmd(cmd.begin(), cmd.end());
                    mutable_cmd.push_back('\0');
                    STARTUPINFOA si = { sizeof(si) };
                    si.lpDesktop = const_cast<LPSTR>("winsta0\\default");
                    PROCESS_INFORMATION pi = {};
                    if (CreateProcessAsUserA(hPrimary, nullptr, mutable_cmd.data(),
                                             nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                                             nullptr, sys_dir, &si, &pi)) {
                        WaitForSingleObject(pi.hProcess, 1500);
                        CloseHandle(pi.hThread);
                        CloseHandle(pi.hProcess);
                        launched = true;
                    }
                    CloseHandle(hPrimary);
                }
                if (hUserTok) CloseHandle(hUserTok);
                if (launched) return true;
            }
        }
        return (::LockWorkStation() != FALSE);
    }

    struct HostSessionsSnapshot {
        DWORD console_sid = 0xFFFFFFFF;
        std::string console_user;
        bool console_locked = true;
        DWORD active_rdp_sid = 0xFFFFFFFF;
        std::string active_rdp_user;
    };

    static HostSessionsSnapshot InspectActiveHostSessions() {
        HostSessionsSnapshot snap;
        DWORD con_sid = WTSGetActiveConsoleSessionId();
        snap.console_sid = con_sid;
        if (con_sid != 0xFFFFFFFF && con_sid != 0) {
            snap.console_user = GetActiveConsoleUsername(con_sid);
            snap.console_locked = snap.console_user.empty() ? true : IsSessionLocked(con_sid);
        }

        WTS_SESSION_INFOA* pSessions = nullptr;
        DWORD count = 0;
        if (WTSEnumerateSessionsA(WTS_CURRENT_SERVER_HANDLE, 0, 1, &pSessions, &count) && pSessions) {
            for (DWORD i = 0; i < count; ++i) {
                DWORD sid = pSessions[i].SessionId;
                if (sid == 0 || pSessions[i].State != WTSActive) continue;
                LPSTR proto_buf = nullptr;
                DWORD proto_bytes = 0;
                USHORT proto = 0;
                if (WTSQuerySessionInformationA(WTS_CURRENT_SERVER_HANDLE, sid, WTSClientProtocolType,
                                                &proto_buf, &proto_bytes) && proto_buf) {
                    if (proto_bytes >= sizeof(USHORT)) {
                        proto = *reinterpret_cast<const USHORT*>(proto_buf);
                    }
                    WTSFreeMemory(proto_buf);
                }
                bool is_rdp_winstation = (pSessions[i].pWinStationName &&
                                          _strnicmp(pSessions[i].pWinStationName, "RDP-", 4) == 0);
                if (proto == 2 || is_rdp_winstation) {
                    std::string u = GetActiveConsoleUsername(sid);
                    snap.active_rdp_sid = sid;
                    snap.active_rdp_user = u;
                    break;
                }
                if (snap.console_user.empty()) {
                    std::string u = GetActiveConsoleUsername(sid);
                    if (!u.empty()) {
                        snap.console_sid = sid;
                        snap.console_user = u;
                        snap.console_locked = IsSessionLocked(sid);
                    }
                }
            }
            WTSFreeMemory(pSessions);
        }
        return snap;
    }

    // Moves an active Windows RDP session cleanly onto the physical Console so Parsec VDD
    // replaces Microsoft Remote Display Adapter and multi-monitor DWM capture succeeds immediately.
    static bool HandoverRdpSessionToConsole(DWORD rdp_sid) {
        if (rdp_sid == 0xFFFFFFFF || rdp_sid == 0) return false;
        if (IsRunningAsSystem()) {
            HANDLE hProcToken = nullptr;
            if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hProcToken)) {
                EnableTokenPrivilege(hProcToken, SE_TCB_NAME);
                CloseHandle(hProcToken);
            }
            char sys_dir[MAX_PATH] = "C:\\Windows\\System32";
            GetSystemDirectoryA(sys_dir, MAX_PATH);
            std::string cmd = std::string(sys_dir) + "\\tscon.exe " + std::to_string(rdp_sid) + " /dest:console";
            std::vector<char> mcmd(cmd.begin(), cmd.end());
            mcmd.push_back('\0');
            STARTUPINFOA si = { sizeof(si) };
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_HIDE;
            PROCESS_INFORMATION pi = {};
            if (CreateProcessA(nullptr, mcmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                               nullptr, sys_dir, &si, &pi)) {
                WaitForSingleObject(pi.hProcess, 4000);
                DWORD exit_code = 1;
                GetExitCodeProcess(pi.hProcess, &exit_code);
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
                if (exit_code == 0) {
                    return true;
                }
            }
        }
        return (WTSDisconnectSession(WTS_CURRENT_SERVER_HANDLE, rdp_sid, FALSE) != FALSE);
    }

    // Spawns `omni_host.exe --access-prompt ...` inside target_sid's interactive Default desktop.
    static HANDLE LaunchAccessPromptInSession(DWORD target_sid,
                                              const std::string& pipe_name,
                                              const std::string& client_label,
                                              const std::string& req_user,
                                              int timeout_sec,
                                              bool auto_approve = true) {
        char exe_path[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, exe_path, MAX_PATH);
        std::string work_dir = exe_path;
        size_t slash = work_dir.find_last_of("\\/");
        if (slash != std::string::npos) work_dir = work_dir.substr(0, slash);

        auto quote = [](const std::string& s) -> std::string {
            std::string q = "\"";
            for (char c : s) {
                if (c != '"') q.push_back(c);
            }
            q.push_back('"');
            return q;
        };

        std::string cmd = quote(exe_path) + " --access-prompt " +
                          quote(pipe_name) + " " +
                          quote(client_label) + " " +
                          quote(req_user) + " " +
                          std::to_string(std::clamp(timeout_sec, 5, 120)) +
                          (auto_approve ? " 1" : " 0");

        if (target_sid != 0xFFFFFFFF && target_sid != 0) {
            HANDLE hProcToken = nullptr;
            if (OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &hProcToken)) {
                EnableTokenPrivilege(hProcToken, SE_TCB_NAME);
                EnableTokenPrivilege(hProcToken, SE_ASSIGNPRIMARYTOKEN_NAME);
                EnableTokenPrivilege(hProcToken, SE_INCREASE_QUOTA_NAME);

                HANDLE hUserTok = nullptr;
                HANDLE hPrimary = nullptr;
                if (WTSQueryUserToken(target_sid, &hUserTok) && hUserTok) {
                    if (!DuplicateTokenEx(hUserTok, MAXIMUM_ALLOWED, nullptr,
                                          SecurityImpersonation, TokenPrimary, &hPrimary)) {
                        hPrimary = nullptr;
                    }
                    CloseHandle(hUserTok);
                } else {
                    if (DuplicateTokenEx(hProcToken, MAXIMUM_ALLOWED, nullptr,
                                         SecurityImpersonation, TokenPrimary, &hPrimary)) {
                        SetTokenInformation(hPrimary, TokenSessionId, &target_sid, sizeof(DWORD));
                    } else {
                        hPrimary = nullptr;
                    }
                }
                CloseHandle(hProcToken);

                if (hPrimary) {
                    LPVOID env_block = nullptr;
                    CreateEnvironmentBlock(&env_block, hPrimary, FALSE);
                    DWORD cflags = CREATE_NO_WINDOW;
                    if (env_block) cflags |= CREATE_UNICODE_ENVIRONMENT;
                    STARTUPINFOA si = { sizeof(si) };
                    si.lpDesktop = const_cast<LPSTR>("winsta0\\default");
                    PROCESS_INFORMATION pi = {};
                    std::vector<char> mcmd(cmd.begin(), cmd.end());
                    mcmd.push_back('\0');
                    BOOL ok = CreateProcessAsUserA(hPrimary, nullptr, mcmd.data(), nullptr, nullptr, FALSE,
                                                 cflags, env_block, work_dir.c_str(), &si, &pi);
                    if (env_block) DestroyEnvironmentBlock(env_block);
                    CloseHandle(hPrimary);
                    if (ok) {
                        CloseHandle(pi.hThread);
                        return pi.hProcess;
                    }
                }
            }
        }

        // Fallback in current session (interactive standalone mode)
        STARTUPINFOA si = { sizeof(si) };
        PROCESS_INFORMATION pi = {};
        std::vector<char> mcmd(cmd.begin(), cmd.end());
        mcmd.push_back('\0');
        if (CreateProcessA(nullptr, mcmd.data(), nullptr, nullptr, FALSE, 0, nullptr,
                           work_dir.c_str(), &si, &pi)) {
            CloseHandle(pi.hThread);
            return pi.hProcess;
        }
        return nullptr;
    }

    // Saves active Client connection state so if an AD/Windows user logs in or out and the agent
    // transitions between pre-logon/locked SYSTEM and the logged-in User process, streaming resumes seamlessly!
    // Pass session_mode = 0xFF when keeping the previously recorded session mode & username (e.g. keepalive).
    static void SaveActiveClientSession(const std::string& client_ip,
                                        uint16_t video_port,
                                        uint8_t monitors,
                                        uint8_t session_mode = 0xFF,
                                        const std::string& session_user = "") {
        HKEY hKey = OpenOrCreateSharedRegistryKey(KEY_READ | KEY_WRITE);
        if (!hKey) return;
        DWORD port_dw = video_port;
        DWORD mons_dw = monitors;
        DWORD ts_dw   = GetTickCount();
        RegSetValueExA(hKey, "ActiveClientIp", 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(client_ip.c_str()),
                       static_cast<DWORD>(client_ip.size() + 1));
        RegSetValueExA(hKey, "ActiveClientPort", 0, REG_DWORD,
                       reinterpret_cast<const BYTE*>(&port_dw), sizeof(DWORD));
        RegSetValueExA(hKey, "ActiveMonitors", 0, REG_DWORD,
                       reinterpret_cast<const BYTE*>(&mons_dw), sizeof(DWORD));
        RegSetValueExA(hKey, "ActiveTick", 0, REG_DWORD,
                       reinterpret_cast<const BYTE*>(&ts_dw), sizeof(DWORD));
        if (session_mode != 0xFF) {
            DWORD mode_dw = session_mode;
            RegSetValueExA(hKey, "ActiveSessionMode", 0, REG_DWORD,
                           reinterpret_cast<const BYTE*>(&mode_dw), sizeof(DWORD));
            RegSetValueExA(hKey, "ActiveSessionUser", 0, REG_SZ,
                           reinterpret_cast<const BYTE*>(session_user.c_str()),
                           static_cast<DWORD>(session_user.size() + 1));
        }
        RegCloseKey(hKey);
    }

    static void ClearActiveClientSession() {
        HKEY hKey = OpenOrCreateSharedRegistryKey(KEY_READ | KEY_WRITE);
        if (!hKey) return;
        RegDeleteValueA(hKey, "ActiveClientIp");
        RegDeleteValueA(hKey, "ActiveClientPort");
        RegDeleteValueA(hKey, "ActiveMonitors");
        RegDeleteValueA(hKey, "ActiveTick");
        RegDeleteValueA(hKey, "ActiveSessionMode");
        RegDeleteValueA(hKey, "ActiveSessionUser");
        RegCloseKey(hKey);
    }

    static bool LoadActiveClientSession(std::string& out_client_ip,
                                        uint16_t& out_video_port,
                                        uint8_t& out_monitors,
                                        uint8_t* out_session_mode = nullptr,
                                        std::string* out_session_user = nullptr) {
        HKEY hKey = OpenOrCreateSharedRegistryKey(KEY_READ);
        if (!hKey) return false;

        char ip_buf[64] = {};
        DWORD ip_sz = sizeof(ip_buf);
        DWORD type = 0;
        if (RegQueryValueExA(hKey, "ActiveClientIp", nullptr, &type, reinterpret_cast<LPBYTE>(ip_buf), &ip_sz) != ERROR_SUCCESS ||
            type != REG_SZ || std::strlen(ip_buf) == 0 || std::strcmp(ip_buf, "127.0.0.1") == 0) {
            RegCloseKey(hKey);
            return false;
        }

        DWORD port_dw = 0, mons_dw = 1, mode_dw = 0;
        DWORD dw_sz = sizeof(DWORD);
        RegQueryValueExA(hKey, "ActiveClientPort", nullptr, nullptr, reinterpret_cast<LPBYTE>(&port_dw), &dw_sz);
        dw_sz = sizeof(DWORD);
        RegQueryValueExA(hKey, "ActiveMonitors", nullptr, nullptr, reinterpret_cast<LPBYTE>(&mons_dw), &dw_sz);
        dw_sz = sizeof(DWORD);
        if (RegQueryValueExA(hKey, "ActiveSessionMode", nullptr, nullptr, reinterpret_cast<LPBYTE>(&mode_dw), &dw_sz) != ERROR_SUCCESS) {
            mode_dw = 0;
        }

        if (out_session_user) {
            char user_buf[128] = {};
            DWORD u_sz = sizeof(user_buf);
            DWORD u_type = 0;
            if (RegQueryValueExA(hKey, "ActiveSessionUser", nullptr, &u_type, reinterpret_cast<LPBYTE>(user_buf), &u_sz) == ERROR_SUCCESS &&
                u_type == REG_SZ) {
                *out_session_user = user_buf;
            } else {
                out_session_user->clear();
            }
        }
        RegCloseKey(hKey);

        out_client_ip = ip_buf;
        out_video_port = (port_dw > 0 && port_dw < 65536) ? static_cast<uint16_t>(port_dw) : 48010;
        out_monitors = static_cast<uint8_t>(mons_dw >= 1 && mons_dw <= 4 ? mons_dw : 1);
        if (out_session_mode) {
            *out_session_mode = static_cast<uint8_t>(mode_dw);
        }
        return true;
    }

    static bool IsStartupEnabled() {
        SC_HANDLE hSCM = OpenSCManagerA(nullptr, nullptr, SC_MANAGER_CONNECT);
        if (!hSCM) return false;

        SC_HANDLE hSvc = OpenServiceA(hSCM, kServiceName, SERVICE_QUERY_CONFIG);
        if (!hSvc) {
            CloseServiceHandle(hSCM);
            return false;
        }

        DWORD needed = 0;
        QueryServiceConfigA(hSvc, nullptr, 0, &needed);
        bool auto_start = false;
        if (needed > 0) {
            std::vector<uint8_t> buf(needed);
            auto* cfg = reinterpret_cast<QUERY_SERVICE_CONFIGA*>(buf.data());
            if (QueryServiceConfigA(hSvc, cfg, needed, &needed)) {
                auto_start = (cfg->dwStartType == SERVICE_AUTO_START);
            }
        }

        CloseServiceHandle(hSvc);
        CloseServiceHandle(hSCM);
        return auto_start;
    }

    // Installs/updates the native Windows Service `OmniRDHostService` and starts it immediately
    // so the Host always runs as a persistent SYSTEM process across logoffs and reboots.
    static bool SetStartupEnabled(bool auto_start_on_boot, const std::string& exe_path) {
        // Clean up any legacy HKLM\Run value so Windows doesn't spawn a second non-SYSTEM copy at user login
        HKEY hRun = nullptr;
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run",
                          0, KEY_WRITE, &hRun) == ERROR_SUCCESS) {
            RegDeleteValueA(hRun, "Omni_RD_Host");
            RegCloseKey(hRun);
        }

        SC_HANDLE hSCM = OpenSCManagerA(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
        if (!hSCM) return false;

        std::string bin_cmd = "\"" + exe_path + "\" --service";
        DWORD start_type = auto_start_on_boot ? SERVICE_AUTO_START : SERVICE_DEMAND_START;

        SC_HANDLE hSvc = OpenServiceA(hSCM, kServiceName, SERVICE_ALL_ACCESS);
        if (hSvc) {
            ChangeServiceConfigA(
                hSvc,
                SERVICE_WIN32_OWN_PROCESS,
                start_type,
                SERVICE_ERROR_NORMAL,
                bin_cmd.c_str(),
                nullptr, nullptr, nullptr,
                "LocalSystem",
                nullptr,
                kServiceDisplayName);
        } else {
            hSvc = CreateServiceA(
                hSCM,
                kServiceName,
                kServiceDisplayName,
                SERVICE_ALL_ACCESS,
                SERVICE_WIN32_OWN_PROCESS,
                start_type,
                SERVICE_ERROR_NORMAL,
                bin_cmd.c_str(),
                nullptr, nullptr, nullptr,
                "LocalSystem",
                nullptr);
        }

        if (!hSvc) {
            CloseServiceHandle(hSCM);
            return false;
        }

        // Configure description and automatic restart recovery actions
        SERVICE_DESCRIPTIONA desc = {};
        desc.lpDescription = const_cast<LPSTR>(
            "Omni_RD Ultra-Low-Latency Multi-Monitor Remote Desktop Host Service. "
            "Maintains pre-logon boot availability and continuous streaming across user logoffs.");
        ChangeServiceConfig2A(hSvc, SERVICE_CONFIG_DESCRIPTION, &desc);

        SC_ACTION actions[3] = {
            { SC_ACTION_RESTART, 1000 },
            { SC_ACTION_RESTART, 2000 },
            { SC_ACTION_RESTART, 5000 }
        };
        SERVICE_FAILURE_ACTIONSA sfa = {};
        sfa.dwResetPeriod = 60;
        sfa.cActions = 3;
        sfa.lpsaActions = actions;
        ChangeServiceConfig2A(hSvc, SERVICE_CONFIG_FAILURE_ACTIONS, &sfa);

        // Clear any manual stop flag and grant desktop users Start/Stop control on the service
        omni::common::GrantUsersControlOnHostService(hSvc);
        DWORD auto_dw = auto_start_on_boot ? 1 : 0;
        if (HKEY hKey = OpenOrCreateSharedRegistryKey(KEY_READ | KEY_WRITE)) {
            RegSetValueExA(hKey, "HostStartupAutoDesired", 0, REG_DWORD,
                           reinterpret_cast<const BYTE*>(&auto_dw), sizeof(DWORD));
            RegCloseKey(hKey);
        }
        SetManualStopState(false);

        SERVICE_STATUS_PROCESS ssp = {};
        DWORD bytes_needed = 0;
        if (QueryServiceStatusEx(hSvc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp), &bytes_needed)) {
            if (ssp.dwCurrentState == SERVICE_STOPPED) {
                StartServiceA(hSvc, 0, nullptr);
            }
        } else {
            StartServiceA(hSvc, 0, nullptr);
        }

        CloseServiceHandle(hSvc);
        CloseServiceHandle(hSCM);
        return true;
    }

    // Ensures the Windows Service is started if installed
    static bool TryStartServiceIfInstalled() {
        SetManualStopState(false);
        SC_HANDLE hSCM = OpenSCManagerA(nullptr, nullptr, SC_MANAGER_CONNECT);
        if (!hSCM) return false;

        SC_HANDLE hSvc = OpenServiceA(hSCM, kServiceName, SERVICE_START | SERVICE_QUERY_STATUS);
        if (!hSvc) {
            CloseServiceHandle(hSCM);
            return false;
        }

        SERVICE_STATUS_PROCESS ssp = {};
        DWORD needed = 0;
        bool running = false;
        if (QueryServiceStatusEx(hSvc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp), &needed)) {
            if (ssp.dwCurrentState == SERVICE_RUNNING || ssp.dwCurrentState == SERVICE_START_PENDING) {
                running = true;
            } else {
                running = (StartServiceA(hSvc, 0, nullptr) != 0);
            }
        }

        CloseServiceHandle(hSvc);
        CloseServiceHandle(hSCM);
        return running;
    }

    // Entry point when `omni_host.exe --service` is launched by Windows Service Control Manager
    static int RunServiceDispatcher() {
        SERVICE_TABLE_ENTRYA table[] = {
            { const_cast<LPSTR>(kServiceName), ServiceMain },
            { nullptr, nullptr }
        };
        if (!StartServiceCtrlDispatcherA(table)) {
            return static_cast<int>(GetLastError());
        }
        return 0;
    }

private:
    static inline SERVICE_STATUS_HANDLE s_status_handle = nullptr;
    static inline SERVICE_STATUS s_status = {};
    static inline HANDLE s_stop_event = nullptr;
    static inline HANDLE s_wake_event = nullptr;

    static void ReportServiceStatus(DWORD current_state, DWORD exit_code = NO_ERROR, DWORD wait_hint = 0) {
        static DWORD s_check_point = 1;
        s_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
        s_status.dwCurrentState = current_state;
        s_status.dwWin32ExitCode = exit_code;
        s_status.dwWaitHint = wait_hint;

        if (current_state == SERVICE_START_PENDING) {
            s_status.dwControlsAccepted = 0;
        } else {
            s_status.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE;
        }

        if (current_state == SERVICE_RUNNING || current_state == SERVICE_STOPPED) {
            s_status.dwCheckPoint = 0;
        } else {
            s_status.dwCheckPoint = s_check_point++;
        }

        if (s_status_handle) {
            SetServiceStatus(s_status_handle, &s_status);
        }
    }

    static DWORD WINAPI ServiceCtrlHandlerEx(DWORD control, DWORD /*event_type*/, LPVOID /*event_data*/, LPVOID /*context*/) {
        switch (control) {
            case SERVICE_CONTROL_STOP:
            case SERVICE_CONTROL_SHUTDOWN:
                ReportServiceStatus(SERVICE_STOP_PENDING, NO_ERROR, 3000);
                if (s_stop_event) SetEvent(s_stop_event);
                if (s_wake_event) SetEvent(s_wake_event);
                return NO_ERROR;
            case SERVICE_CONTROL_SESSIONCHANGE:
                // Wake watchdog loop immediately on session logon/logoff/lock/unlock/console switch
                if (s_wake_event) SetEvent(s_wake_event);
                return NO_ERROR;
            default:
                return NO_ERROR;
        }
    }

    static void EnableTokenPrivilege(HANDLE hToken, LPCSTR priv_name) {
        TOKEN_PRIVILEGES tp = {};
        if (LookupPrivilegeValueA(nullptr, priv_name, &tp.Privileges[0].Luid)) {
            tp.PrivilegeCount = 1;
            tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
            AdjustTokenPrivileges(hToken, FALSE, &tp, sizeof(tp), nullptr, nullptr);
        }
    }

    static void KillOtherHostAgents(DWORD exclude_pid) {
        HANDLE hSnap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (hSnap == INVALID_HANDLE_VALUE) return;

        PROCESSENTRY32W pe = {};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(hSnap, &pe)) {
            do {
                if (pe.th32ProcessID == exclude_pid || pe.th32ProcessID == GetCurrentProcessId()) continue;
                if (_wcsicmp(pe.szExeFile, L"omni_host.exe") == 0) {
                    HANDLE hProc = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID);
                    if (hProc) {
                        TerminateProcess(hProc, 0);
                        WaitForSingleObject(hProc, 1000);
                        CloseHandle(hProc);
                    }
                }
            } while (Process32NextW(hSnap, &pe));
        }
        CloseHandle(hSnap);
    }

    // Finds the active interactive user session:
    // Checks physical console session first; if no user is signed into the physical console,
    // also checks WTSActive sessions (such as Hyper-V Enhanced Session Mode / vmconnect or RDP)
    // so `omni_host.exe` always launches under the logged-in User's graphical desktop session!
    static DWORD GetActiveInteractiveSessionId(bool& out_has_logged_in_user) {
        out_has_logged_in_user = false;

        HANDLE hProcTok = nullptr;
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hProcTok)) {
            EnableTokenPrivilege(hProcTok, SE_TCB_NAME);
            CloseHandle(hProcTok);
        }

        DWORD console_session = WTSGetActiveConsoleSessionId();
        bool console_has_user = false;
        if (console_session != 0xFFFFFFFF && console_session != 0) {
            HANDLE hTok = nullptr;
            if (WTSQueryUserToken(console_session, &hTok) && hTok != nullptr) {
                CloseHandle(hTok);
                console_has_user = true;
                if (!IsSessionLocked(console_session)) {
                    out_has_logged_in_user = true;
                    return console_session;
                }
            }
        }

        WTS_SESSION_INFOA* pSessions = nullptr;
        DWORD count = 0;
        if (WTSEnumerateSessionsA(WTS_CURRENT_SERVER_HANDLE, 0, 1, &pSessions, &count) && pSessions) {
            DWORD fallback_active_sid = 0xFFFFFFFF;
            for (DWORD i = 0; i < count; ++i) {
                DWORD sid = pSessions[i].SessionId;
                if (pSessions[i].State == WTSActive && sid != 0) {
                    HANDLE hTok = nullptr;
                    if (WTSQueryUserToken(sid, &hTok) && hTok != nullptr) {
                        CloseHandle(hTok);
                        if (!IsSessionLocked(sid)) {
                            WTSFreeMemory(pSessions);
                            out_has_logged_in_user = true;
                            return sid;
                        }
                        if (fallback_active_sid == 0xFFFFFFFF) {
                            fallback_active_sid = sid;
                        }
                    }
                }
            }
            WTSFreeMemory(pSessions);
            if (!console_has_user && fallback_active_sid != 0xFFFFFFFF) {
                out_has_logged_in_user = true;
                return fallback_active_sid;
            }
        }

        if (console_has_user) {
            out_has_logged_in_user = true;
        }
        return console_session;
    }

public:
    struct ProcessPrivilegeSummary {
        std::string integrity = "Unknown";
        bool elevated = false;
        bool ui_access = false;
    };

    static ProcessPrivilegeSummary QueryCurrentProcessPrivileges() {
        ProcessPrivilegeSummary out;
        HANDLE hTok = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hTok) || !hTok) {
            return out;
        }
        TOKEN_ELEVATION elev = {};
        DWORD len = 0;
        if (GetTokenInformation(hTok, TokenElevation, &elev, sizeof(elev), &len)) {
            out.elevated = (elev.TokenIsElevated != 0);
        }
        DWORD ui_acc = 0;
        if (GetTokenInformation(hTok, TokenUIAccess, &ui_acc, sizeof(ui_acc), &len)) {
            out.ui_access = (ui_acc != 0);
        }
        DWORD il_len = 0;
        GetTokenInformation(hTok, TokenIntegrityLevel, nullptr, 0, &il_len);
        if (il_len > 0) {
            std::vector<uint8_t> buf(il_len);
            if (GetTokenInformation(hTok, TokenIntegrityLevel, buf.data(), il_len, &il_len)) {
                auto* tml = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf.data());
                if (tml && tml->Label.Sid) {
                    DWORD cnt = *GetSidSubAuthorityCount(tml->Label.Sid);
                    if (cnt > 0) {
                        DWORD rid = *GetSidSubAuthority(tml->Label.Sid, cnt - 1);
                        if (rid >= SECURITY_MANDATORY_SYSTEM_RID)      out.integrity = "System";
                        else if (rid >= SECURITY_MANDATORY_HIGH_RID)   out.integrity = "High";
                        else if (rid >= SECURITY_MANDATORY_MEDIUM_RID) out.integrity = "Medium";
                        else                                           out.integrity = "Low";
                    }
                }
            }
        }
        CloseHandle(hTok);
        return out;
    }

    // Upgrades a WTSQueryUserToken handle into a primary token capable of injecting SendInput()
    // into elevated (High-Integrity) windows such as Admin PowerShell, Task Manager, and Regedit:
    // 1. If the logged-in user is a UAC split-token administrator (TokenElevationTypeLimited),
    //    duplicates their linked High-Integrity admin token (TokenLinkedToken) so input injection,
    //    MttVDD PnP device control, and HKLM configuration work natively.
    // 2. Enables TokenUIAccess=1 (authorized via LocalSystem's SE_TCB_NAME) so even non-admin
    //    standard user sessions bypass Windows UIPI when interacting with elevated windows.
    static bool PrepareElevatedUiAccessUserToken(HANDLE hUserToken,
                                                 HANDLE& out_primary,
                                                 bool& out_used_linked_admin,
                                                 bool& out_ui_access_enabled) {
        out_primary = nullptr;
        out_used_linked_admin = false;
        out_ui_access_enabled = false;
        if (!hUserToken) return false;

        HANDLE source_tok = hUserToken;
        HANDLE linked_tok = nullptr;

        TOKEN_ELEVATION_TYPE elev_type = TokenElevationTypeDefault;
        DWORD ret_len = 0;
        if (GetTokenInformation(hUserToken, TokenElevationType, &elev_type, sizeof(elev_type), &ret_len) &&
            elev_type == TokenElevationTypeLimited) {
            TOKEN_LINKED_TOKEN linked = {};
            if (GetTokenInformation(hUserToken, TokenLinkedToken, &linked, sizeof(linked), &ret_len) &&
                linked.LinkedToken != nullptr) {
                linked_tok = linked.LinkedToken;
                source_tok = linked_tok;
                out_used_linked_admin = true;
            }
        }

        if (!DuplicateTokenEx(source_tok, MAXIMUM_ALLOWED, nullptr,
                              SecurityImpersonation, TokenPrimary, &out_primary)) {
            out_primary = nullptr;
            out_used_linked_admin = false;
            // Fallback to duplicating the original filtered user token if linked token duplication failed
            if (source_tok != hUserToken) {
                DuplicateTokenEx(hUserToken, MAXIMUM_ALLOWED, nullptr,
                                 SecurityImpersonation, TokenPrimary, &out_primary);
            }
        }
        if (linked_tok) {
            CloseHandle(linked_tok);
        }
        if (!out_primary) return false;

        DWORD ui_access = 1;
        if (SetTokenInformation(out_primary, TokenUIAccess, &ui_access, sizeof(ui_access))) {
            out_ui_access_enabled = true;
        }
        return true;
    }

private:
    // Spawns `omni_host.exe --agent` inside the active Interactive / Console Session:
    // - When a Windows / Active Directory user is logged in and unlocked (`allow_user_token == true` and
    //   `WTSQueryUserToken` succeeds), spawns the Host Agent AS THE LOGGED-IN USER so it natively captures
    //   DWM surfaces, multi-monitor layout, and taskbar system tray.
    // - When NO user is logged in yet OR the console session is LOCKED (showing Winlogon lock/sign-in screen),
    //   spawns the Host Agent as SYSTEM in the console session so it can attach to Winlogon (`OpenInputDesktop`)
    //   for pre-logon & remote native Lock Screen unlocking!
    static bool SpawnAgentInConsoleSession(DWORD console_session_id,
                                           HANDLE* out_process_handle,
                                           bool* out_used_user_token = nullptr,
                                           bool allow_user_token = true) {
        if (!out_process_handle) return false;
        *out_process_handle = nullptr;
        if (out_used_user_token) *out_used_user_token = false;

        HANDLE hProcToken = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &hProcToken)) {
            return false;
        }

        EnableTokenPrivilege(hProcToken, SE_TCB_NAME);
        EnableTokenPrivilege(hProcToken, SE_ASSIGNPRIMARYTOKEN_NAME);
        EnableTokenPrivilege(hProcToken, SE_INCREASE_QUOTA_NAME);

        char exe_path[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, exe_path, MAX_PATH);
        std::string work_dir = exe_path;
        size_t slash = work_dir.find_last_of("\\/");
        if (slash != std::string::npos) {
            work_dir = work_dir.substr(0, slash);
        }

        std::string cmd = "\"" + std::string(exe_path) + "\" --agent";

        // 1. Try launching as the logged-in User (Local or Active Directory user) when session is unlocked.
        //    Upgrade UAC split-token admins via TokenLinkedToken + enable TokenUIAccess=1 so SendInput()
        //    never gets blocked by Windows UIPI when an Admin PowerShell / elevated window is open!
        HANDLE hUserToken = nullptr;
        if (allow_user_token && WTSQueryUserToken(console_session_id, &hUserToken) && hUserToken != nullptr) {
            HANDLE hUserPrimary = nullptr;
            bool used_linked_admin = false;
            bool ui_access_enabled = false;
            if (!PrepareElevatedUiAccessUserToken(hUserToken, hUserPrimary, used_linked_admin, ui_access_enabled)) {
                hUserPrimary = hUserToken;
                hUserToken = nullptr;
            }

            if (hUserPrimary) {
                LPVOID env_block = nullptr;
                CreateEnvironmentBlock(&env_block, hUserPrimary, FALSE);
                DWORD creation_flags = CREATE_NO_WINDOW | HIGH_PRIORITY_CLASS;
                if (env_block) creation_flags |= CREATE_UNICODE_ENVIRONMENT;

                STARTUPINFOA si = { sizeof(si) };
                si.lpDesktop = const_cast<LPSTR>("winsta0\\default");
                PROCESS_INFORMATION pi = {};
                std::vector<char> mutable_cmd(cmd.begin(), cmd.end());
                mutable_cmd.push_back('\0');

                BOOL created = CreateProcessAsUserA(
                    hUserPrimary,
                    nullptr,
                    mutable_cmd.data(),
                    nullptr,
                    nullptr,
                    FALSE,
                    creation_flags,
                    env_block,
                    work_dir.c_str(),
                    &si,
                    &pi);

                // Safety fallback: if a restrictive GPO/AppLocker policy rejects TokenUIAccess on CreateProcessAsUserA,
                // retry with TokenUIAccess=0 so the Host agent still launches cleanly.
                if (!created && ui_access_enabled) {
                    DWORD zero_ui = 0;
                    SetTokenInformation(hUserPrimary, TokenUIAccess, &zero_ui, sizeof(zero_ui));
                    ui_access_enabled = false;
                    created = CreateProcessAsUserA(
                        hUserPrimary,
                        nullptr,
                        mutable_cmd.data(),
                        nullptr,
                        nullptr,
                        FALSE,
                        creation_flags,
                        env_block,
                        work_dir.c_str(),
                        &si,
                        &pi);
                }

                if (env_block) DestroyEnvironmentBlock(env_block);
                CloseHandle(hUserPrimary);
                if (hUserToken) CloseHandle(hUserToken);

                if (created) {
                    CloseHandle(hProcToken);
                    CloseHandle(pi.hThread);
                    *out_process_handle = pi.hProcess;
                    if (out_used_user_token) *out_used_user_token = true;
                    return true;
                }
            } else if (hUserToken) {
                CloseHandle(hUserToken);
            }
        }

        // 2. Fallback to SYSTEM token in Console Session when at pre-logon Winlogon screen (nobody logged in yet)
        HANDLE hSysPrimary = nullptr;
        if (!DuplicateTokenEx(hProcToken, MAXIMUM_ALLOWED, nullptr,
                              SecurityImpersonation, TokenPrimary, &hSysPrimary)) {
            CloseHandle(hProcToken);
            return false;
        }
        CloseHandle(hProcToken);

        if (!SetTokenInformation(hSysPrimary, TokenSessionId, &console_session_id, sizeof(DWORD))) {
            CloseHandle(hSysPrimary);
            return false;
        }
        DWORD sys_ui_access = 1;
        bool sys_ui_set = (SetTokenInformation(hSysPrimary, TokenUIAccess, &sys_ui_access, sizeof(sys_ui_access)) != FALSE);

        LPVOID sys_env = nullptr;
        CreateEnvironmentBlock(&sys_env, hSysPrimary, FALSE);
        DWORD sys_flags = CREATE_NO_WINDOW | HIGH_PRIORITY_CLASS;
        if (sys_env) sys_flags |= CREATE_UNICODE_ENVIRONMENT;

        STARTUPINFOA si = { sizeof(si) };
        si.lpDesktop = const_cast<LPSTR>("winsta0\\default");
        PROCESS_INFORMATION pi = {};
        std::vector<char> mutable_cmd(cmd.begin(), cmd.end());
        mutable_cmd.push_back('\0');

        BOOL created = CreateProcessAsUserA(
            hSysPrimary,
            nullptr,
            mutable_cmd.data(),
            nullptr,
            nullptr,
            FALSE,
            sys_flags,
            sys_env,
            work_dir.c_str(),
            &si,
            &pi);

        if (!created && sys_ui_set) {
            DWORD zero_ui = 0;
            SetTokenInformation(hSysPrimary, TokenUIAccess, &zero_ui, sizeof(zero_ui));
            created = CreateProcessAsUserA(
                hSysPrimary,
                nullptr,
                mutable_cmd.data(),
                nullptr,
                nullptr,
                FALSE,
                sys_flags,
                sys_env,
                work_dir.c_str(),
                &si,
                &pi);
        }

        if (sys_env) DestroyEnvironmentBlock(sys_env);
        CloseHandle(hSysPrimary);

        if (!created) {
            return false;
        }

        CloseHandle(pi.hThread);
        *out_process_handle = pi.hProcess;
        if (out_used_user_token) *out_used_user_token = false;
        return true;
    }

    static void WINAPI ServiceMain(DWORD /*argc*/, LPSTR* /*argv*/) {
        s_status_handle = RegisterServiceCtrlHandlerExA(kServiceName, ServiceCtrlHandlerEx, nullptr);
        if (!s_status_handle) return;

        ReportServiceStatus(SERVICE_START_PENDING, NO_ERROR, 3000);
        s_stop_event = CreateEventA(nullptr, TRUE, FALSE, nullptr);
        s_wake_event = CreateEventA(nullptr, FALSE, FALSE, nullptr);

        // Ensure HKLM\SOFTWARE\Omni_RD has a permissive DACL so standard AD users and SYSTEM share state
        HKEY hInitKey = OpenOrCreateSharedRegistryKey(KEY_READ | KEY_WRITE | WRITE_DAC);
        if (hInitKey) RegCloseKey(hInitKey);

        // Create global synchronization events with NULL DACL so desktop users can signal them
        HANDLE hShowEv = CreateOrOpenGlobalEvent(kShowDashEventName, FALSE, FALSE);
        HANDLE hStopEv = CreateOrOpenGlobalEvent(kManualStopEventName, TRUE, FALSE);
        HANDLE hGracefulEv = CreateOrOpenGlobalEvent(kGracefulExitEventName, TRUE, FALSE);
        HANDLE hRefreshOptsEv = omni::common::OpenOrCreateSharedEvent(
            omni::common::kHostRefreshOptsEventName, TRUE, FALSE);
        HANDLE hDisconnectEv = omni::common::OpenOrCreateSharedEvent(
            omni::common::kHostDisconnectEventName, TRUE, FALSE);
        if (hDisconnectEv) ResetEvent(hDisconnectEv);
        if (hGracefulEv) ResetEvent(hGracefulEv);

        ReportServiceStatus(SERVICE_RUNNING);

        HANDLE hAgentProc = nullptr;
        DWORD agent_session_id = 0xFFFFFFFF;
        bool agent_had_user = false;

        auto apply_desired_startup_type = [&]() {
            HKEY hKey = OpenOrCreateSharedRegistryKey(KEY_READ);
            if (!hKey) return;
            DWORD auto_dw = 0xFFFFFFFF, sz = sizeof(DWORD), type = 0;
            if (RegQueryValueExA(hKey, "HostStartupAutoDesired", nullptr, &type,
                                 reinterpret_cast<LPBYTE>(&auto_dw), &sz) == ERROR_SUCCESS &&
                type == REG_DWORD) {
                SC_HANDLE hSCM = OpenSCManagerA(nullptr, nullptr, SC_MANAGER_CONNECT);
                if (hSCM) {
                    SC_HANDLE hSvc = OpenServiceA(hSCM, kServiceName, SERVICE_CHANGE_CONFIG);
                    if (hSvc) {
                        DWORD st = (auto_dw != 0) ? SERVICE_AUTO_START : SERVICE_DEMAND_START;
                        ChangeServiceConfigA(hSvc, SERVICE_NO_CHANGE, st, SERVICE_NO_CHANGE,
                                             nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
                        CloseServiceHandle(hSvc);
                    }
                    CloseServiceHandle(hSCM);
                }
            }
            RegCloseKey(hKey);
        };

        auto stop_agent_gracefully = [&](DWORD wait_ms) {
            if (!hAgentProc) return;
            if (hGracefulEv) SetEvent(hGracefulEv);
            if (WaitForSingleObject(hAgentProc, wait_ms) != WAIT_OBJECT_0) {
                TerminateProcess(hAgentProc, 0);
                WaitForSingleObject(hAgentProc, 1500);
            }
            if (hGracefulEv) ResetEvent(hGracefulEv);
            CloseHandle(hAgentProc);
            hAgentProc = nullptr;
        };

        HANDLE wait_handles[2] = { s_stop_event, s_wake_event };
        while (WaitForMultipleObjects(2, wait_handles, FALSE, 500) != WAIT_OBJECT_0) {
            if (hRefreshOptsEv && WaitForSingleObject(hRefreshOptsEv, 0) == WAIT_OBJECT_0) {
                apply_desired_startup_type();
                ResetEvent(hRefreshOptsEv);
            }
            // If user explicitly clicked "Stop Host Server" in the Dashboard, pause agent until restarted
            if (IsManualStopActive()) {
                stop_agent_gracefully(1500);
                continue;
            }

            bool has_logged_in_user = false;
            DWORD target_session = GetActiveInteractiveSessionId(has_logged_in_user);
            if (target_session == 0xFFFFFFFF) {
                // Session is momentarily transitioning (e.g. during user logoff/logon)
                continue;
            }

            // Keep the console agent running with SYSTEM integrity inside the active console session
            // across Winlogon <-> Default lock/unlock and UAC transitions so SendInput is never
            // blocked by UIPI and UDP :48011 never drops/races during unlock handoffs.
            if (hAgentProc) {
                if (WaitForSingleObject(hAgentProc, 0) == WAIT_OBJECT_0) {
                    // Agent exited (e.g. user logged out of Windows session) -> close handle so we respawn immediately
                    CloseHandle(hAgentProc);
                    hAgentProc = nullptr;
                } else if (target_session != agent_session_id || (agent_had_user && !has_logged_in_user)) {
                    // Console session switched (Fast User Switching) or logged-in user signed out completely
                    stop_agent_gracefully(1800);
                } else if (!agent_had_user && has_logged_in_user) {
                    agent_had_user = true;
                }
            }

            if (!hAgentProc) {
                KillOtherHostAgents(0);
                if (SpawnAgentInConsoleSession(target_session, &hAgentProc, nullptr, false)) {
                    agent_session_id = target_session;
                    agent_had_user = has_logged_in_user;
                }
            }
        }

        stop_agent_gracefully(2000);
        if (hDisconnectEv) CloseHandle(hDisconnectEv);
        if (hRefreshOptsEv) CloseHandle(hRefreshOptsEv);
        if (hGracefulEv) CloseHandle(hGracefulEv);
        if (s_wake_event) {
            CloseHandle(s_wake_event);
            s_wake_event = nullptr;
        }
        if (hShowEv) CloseHandle(hShowEv);
        if (hStopEv) CloseHandle(hStopEv);
        if (s_stop_event) {
            CloseHandle(s_stop_event);
            s_stop_event = nullptr;
        }

        ReportServiceStatus(SERVICE_STOPPED);
    }
};

} // namespace omni::host
