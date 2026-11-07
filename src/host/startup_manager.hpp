#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <string>
#include <vector>

namespace sonic::host {

class HostStartupManager {
public:
    static bool IsStartupEnabled() {
        // 1. Check if the high-privilege boot task exists
        HKEY hKey = nullptr;
        LONG res = RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                                 "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run",
                                 0, KEY_READ, &hKey);
        bool in_hklm = false;
        if (res == ERROR_SUCCESS) {
            char path[MAX_PATH] = {};
            DWORD sz = sizeof(path);
            if (RegQueryValueExA(hKey, "Sonic_VD_Host", nullptr, nullptr, reinterpret_cast<LPBYTE>(path), &sz) == ERROR_SUCCESS) {
                in_hklm = true;
            }
            CloseHandle(hKey);
        }

        // 2. Also check scheduled task
        bool task_exists = RunSilentCommand("schtasks.exe /query /tn \"Sonic_VD_Host_Boot\"");
        return in_hklm || task_exists;
    }

    static bool SetStartupEnabled(bool enable, const std::string& exe_path) {
        if (enable) {
            std::string quoted_exe = "\"" + exe_path + "\"";

            // 1. Create a high-priority boot startup task running as SYSTEM at system boot before user login
            std::string task_cmd = "schtasks.exe /create /tn \"Sonic_VD_Host_Boot\" /tr \"\\\"" + exe_path +
                                   "\\\" --headless\" /sc ONSTART /ru \"SYSTEM\" /rl HIGHEST /f";
            RunSilentCommand(task_cmd);

            // 2. Also register in HKLM Run for user session fallback
            HKEY hKey = nullptr;
            if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                              "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run",
                              0, KEY_WRITE, &hKey) == ERROR_SUCCESS) {
                RegSetValueExA(hKey, "Sonic_VD_Host", 0, REG_SZ,
                               reinterpret_cast<const BYTE*>(quoted_exe.c_str()),
                               static_cast<DWORD>(quoted_exe.length() + 1));
                CloseHandle(hKey);
            }
            return true;
        } else {
            // Remove boot task and HKLM Run entry
            RunSilentCommand("schtasks.exe /delete /tn \"Sonic_VD_Host_Boot\" /f");

            HKEY hKey = nullptr;
            if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                              "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run",
                              0, KEY_WRITE, &hKey) == ERROR_SUCCESS) {
                RegDeleteValueA(hKey, "Sonic_VD_Host");
                CloseHandle(hKey);
            }
            return true;
        }
    }

private:
    static bool RunSilentCommand(const std::string& cmd_line) {
        STARTUPINFOA si = { sizeof(si) };
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi = {};

        std::vector<char> mutable_cmd(cmd_line.begin(), cmd_line.end());
        mutable_cmd.push_back('\0');

        if (!CreateProcessA(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            return false;
        }
        WaitForSingleObject(pi.hProcess, 10000);
        DWORD exit_code = 1;
        GetExitCodeProcess(pi.hProcess, &exit_code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return (exit_code == 0);
    }
};

} // namespace sonic::host
