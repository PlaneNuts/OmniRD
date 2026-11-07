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

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "wtsapi32.lib")
#pragma comment(lib, "userenv.lib")

namespace sonic::host {

// ============================================================================
// Native Windows SYSTEM Service & Console Session Watchdog Manager
// - Runs `SonicVDHostService` in Session 0 as NT AUTHORITY\SYSTEM
// - Automatically spawns and supervises `sonic_host.exe --agent` as SYSTEM
//   inside the active physical/VM Console Session (WTSGetActiveConsoleSessionId())
// - Persists across cold reboots (pre-logon Winlogon screen), UAC prompts,
//   user sign-ins, fast user switching, and user logoffs!
// ============================================================================
class HostStartupManager {
public:
    static constexpr const char* kServiceName        = "SonicVDHostService";
    static constexpr const char* kServiceDisplayName = "Sonic_VD Host Server Service";
    static constexpr const char* kAgentMutexName     = "Global\\SonicVD_Host_Agent_Mutex";
    static constexpr const char* kShowDashEventName  = "Global\\SonicVD_Host_ShowDashboard_Event";
    static constexpr const char* kManualStopEventName = "Global\\SonicVD_Host_ManualStop_Event";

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

    // Persists the 6-digit Host Access PIN in HKLM\SOFTWARE\Sonic_VD so it remains stable
    // across user logoffs, session transitions, and reboots.
    static std::string LoadOrSavePersistentPin(const std::string& fallback_pin) {
        HKEY hKey = nullptr;
        if (RegCreateKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Sonic_VD", 0, nullptr,
                            REG_OPTION_NON_VOLATILE, KEY_READ | KEY_WRITE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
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

    // Installs/updates the native Windows Service `SonicVDHostService` and starts it immediately
    // so the Host always runs as a persistent SYSTEM process across logoffs and reboots.
    static bool SetStartupEnabled(bool auto_start_on_boot, const std::string& exe_path) {
        // Clean up any legacy HKLM\Run value so Windows doesn't spawn a second non-SYSTEM copy at user login
        HKEY hRun = nullptr;
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run",
                          0, KEY_WRITE, &hRun) == ERROR_SUCCESS) {
            RegDeleteValueA(hRun, "Sonic_VD_Host");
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
            "Sonic_VD Ultra-Low-Latency Multi-Monitor Remote Desktop Host Service. "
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

        // Clear any manual stop flag and ensure the service is running now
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

    // Entry point when `sonic_host.exe --service` is launched by Windows Service Control Manager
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
                return NO_ERROR;
            case SERVICE_CONTROL_SESSIONCHANGE:
                // Wake watchdog loop immediately on session logon/logoff/console switch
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
                if (_wcsicmp(pe.szExeFile, L"sonic_host.exe") == 0) {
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

    // Spawns `sonic_host.exe --agent` as NT AUTHORITY\SYSTEM directly inside the active Console Session
    // so it has full GPU DXGI access, Winlogon pre-login screen capture, UAC Secure Desktop access,
    // and survives across user logoffs via the Session 0 watchdog.
    static bool SpawnAgentInConsoleSession(DWORD console_session_id, HANDLE* out_process_handle) {
        if (!out_process_handle) return false;
        *out_process_handle = nullptr;

        HANDLE hProcToken = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &hProcToken)) {
            return false;
        }

        EnableTokenPrivilege(hProcToken, SE_TCB_NAME);
        EnableTokenPrivilege(hProcToken, SE_ASSIGNPRIMARYTOKEN_NAME);
        EnableTokenPrivilege(hProcToken, SE_INCREASE_QUOTA_NAME);
        EnableTokenPrivilege(hProcToken, SE_DEBUG_NAME);

        HANDLE hPrimaryToken = nullptr;
        if (!DuplicateTokenEx(hProcToken, MAXIMUM_ALLOWED, nullptr,
                              SecurityImpersonation, TokenPrimary, &hPrimaryToken)) {
            CloseHandle(hProcToken);
            return false;
        }
        CloseHandle(hProcToken);

        // Bind the SYSTEM primary token to the active physical/VM Console Session
        if (!SetTokenInformation(hPrimaryToken, TokenSessionId, &console_session_id, sizeof(DWORD))) {
            CloseHandle(hPrimaryToken);
            return false;
        }

        // Also enable UIAccess on the token so it can interact seamlessly across windows
        DWORD ui_access = 1;
        SetTokenInformation(hPrimaryToken, TokenUIAccess, &ui_access, sizeof(DWORD));

        char exe_path[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, exe_path, MAX_PATH);
        std::string work_dir = exe_path;
        size_t slash = work_dir.find_last_of("\\/");
        if (slash != std::string::npos) {
            work_dir = work_dir.substr(0, slash);
        }

        std::string cmd = "\"" + std::string(exe_path) + "\" --agent";
        std::vector<char> mutable_cmd(cmd.begin(), cmd.end());
        mutable_cmd.push_back('\0');

        STARTUPINFOA si = { sizeof(si) };
        si.lpDesktop = const_cast<LPSTR>("winsta0\\default");
        PROCESS_INFORMATION pi = {};

        LPVOID env_block = nullptr;
        CreateEnvironmentBlock(&env_block, hPrimaryToken, FALSE);
        DWORD creation_flags = CREATE_NO_WINDOW | HIGH_PRIORITY_CLASS;
        if (env_block) {
            creation_flags |= CREATE_UNICODE_ENVIRONMENT;
        }

        BOOL created = CreateProcessAsUserA(
            hPrimaryToken,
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

        if (env_block) {
            DestroyEnvironmentBlock(env_block);
        }
        CloseHandle(hPrimaryToken);

        if (!created) {
            return false;
        }

        CloseHandle(pi.hThread);
        *out_process_handle = pi.hProcess;
        return true;
    }

    static void WINAPI ServiceMain(DWORD /*argc*/, LPSTR* /*argv*/) {
        s_status_handle = RegisterServiceCtrlHandlerExA(kServiceName, ServiceCtrlHandlerEx, nullptr);
        if (!s_status_handle) return;

        ReportServiceStatus(SERVICE_START_PENDING, NO_ERROR, 3000);
        s_stop_event = CreateEventA(nullptr, TRUE, FALSE, nullptr);

        // Create global synchronization events with NULL DACL so desktop users can signal them
        HANDLE hShowEv = CreateOrOpenGlobalEvent(kShowDashEventName, FALSE, FALSE);
        HANDLE hStopEv = CreateOrOpenGlobalEvent(kManualStopEventName, TRUE, FALSE);

        ReportServiceStatus(SERVICE_RUNNING);

        HANDLE hAgentProc = nullptr;
        DWORD agent_session_id = 0xFFFFFFFF;

        while (WaitForSingleObject(s_stop_event, 800) == WAIT_TIMEOUT) {
            // If user explicitly clicked "Stop Host Server" in the Dashboard, pause agent until restarted
            if (IsManualStopActive()) {
                if (hAgentProc) {
                    TerminateProcess(hAgentProc, 0);
                    WaitForSingleObject(hAgentProc, 1500);
                    CloseHandle(hAgentProc);
                    hAgentProc = nullptr;
                }
                continue;
            }

            DWORD console_session = WTSGetActiveConsoleSessionId();
            if (console_session == 0xFFFFFFFF) {
                // Console session is momentarily transitioning (e.g. during user logoff/logon)
                continue;
            }

            if (hAgentProc) {
                if (WaitForSingleObject(hAgentProc, 0) == WAIT_OBJECT_0) {
                    // Agent exited (e.g. user logged out of Windows session) -> close handle so we respawn immediately
                    CloseHandle(hAgentProc);
                    hAgentProc = nullptr;
                } else if (console_session != agent_session_id) {
                    // Active console switched to a new session ID -> move agent to the new console session
                    TerminateProcess(hAgentProc, 0);
                    WaitForSingleObject(hAgentProc, 1000);
                    CloseHandle(hAgentProc);
                    hAgentProc = nullptr;
                }
            }

            if (!hAgentProc) {
                KillOtherHostAgents(0);
                if (SpawnAgentInConsoleSession(console_session, &hAgentProc)) {
                    agent_session_id = console_session;
                }
            }
        }

        if (hAgentProc) {
            TerminateProcess(hAgentProc, 0);
            WaitForSingleObject(hAgentProc, 2000);
            CloseHandle(hAgentProc);
            hAgentProc = nullptr;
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

} // namespace sonic::host
