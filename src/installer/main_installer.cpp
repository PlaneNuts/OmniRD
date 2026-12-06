#include <windows.h>
#include <commctrl.h>
#include <devguid.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <shlobj.h>
#include <shellapi.h>
#include <urlmon.h>
#include <tlhelp32.h>
#include <netfw.h>
#include <userenv.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfvirtualcamera.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "installer_resources.h"
#include "../common/logger.hpp"
#include "../common/theme_manager.hpp"
#include "../common/themed_ui.hpp"
#include "../common/vcam_shared.h"
#include "../common/version.h"
#include "../host/startup_manager.hpp"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "urlmon.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "userenv.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

// Control IDs
constexpr int IDC_CHK_VDD         = 104;
constexpr int IDC_CHK_VIGEM       = 105;
constexpr int IDC_CHK_VBCABLE     = 106;
constexpr int IDC_CHK_FIREWALL    = 107;
constexpr int IDC_CHK_SHORTCUTS   = 108;
constexpr int IDC_PROGRESS        = 110;
constexpr int IDC_STATUS_TEXT     = 111;
constexpr int IDC_BTN_INSTALL     = 112;
constexpr int IDC_BTN_EXIT        = 113;
constexpr int IDC_EDIT_INSTALL_DIR = 114;
constexpr int IDC_BTN_BROWSE_DIR  = 115;
constexpr int IDC_CHK_STARTUP     = 116;
constexpr int IDC_BTN_UNINSTALL   = 117;

constexpr UINT WM_UPDATE_STATUS   = WM_APP + 1;
constexpr UINT WM_INSTALL_DONE    = WM_APP + 2;
constexpr UINT WM_UNINSTALL_DONE  = WM_APP + 3;

static HWND g_hwnd = nullptr;
static HWND g_chk_vdd = nullptr;
static HWND g_chk_vigem = nullptr;
static HWND g_chk_vbcable = nullptr;
static HWND g_chk_startup = nullptr;
static HWND g_chk_firewall = nullptr;
static HWND g_chk_shortcuts = nullptr;
static HWND g_edit_dir = nullptr;
static HWND g_btn_browse = nullptr;
static HWND g_progress = nullptr;
static HWND g_status = nullptr;
static HWND g_btn_install = nullptr;
static HWND g_btn_uninstall = nullptr;
static std::string g_installed_dir = "C:\\Program Files\\Omni_RD";

constexpr int kInstW       = 600;
constexpr int kInstH       = 636;
constexpr int kInstTopBarH = 42;
static omni::common::ThemePreference g_inst_theme_pref = omni::common::ThemePreference::System;
static omni::common::ThemePalette g_inst_palette{};
static omni::common::ThemedBrushSet g_inst_brushes{};
static omni::common::UiFontSet g_inst_fonts{};
static omni::common::TopBarBtn g_inst_hovered_top = omni::common::TopBarBtn::None;

static void ApplyInstallerTheme(HWND hwnd, omni::common::ThemePreference pref, bool persist) {
    g_inst_theme_pref = pref;
    if (persist) {
        omni::common::SaveThemePreference(pref);
    }
    g_inst_palette = omni::common::ResolveThemePalette(pref, omni::common::DetectOsLightTheme());
    g_inst_brushes.Rebuild(g_inst_palette);
    g_inst_fonts.Rebuild(g_inst_palette.is_dark);
    if (hwnd) {
        omni::common::ApplyModernWindowChrome(hwnd, g_inst_palette, 14, true);
        omni::common::ApplyFontsRecursive(hwnd, g_inst_fonts);
        omni::common::ApplyControlThemeRecursive(hwnd, g_inst_palette.is_dark);
        if (g_progress) {
            SetWindowTheme(g_progress, L"", L"");
            SendMessageA(g_progress, PBM_SETBARCOLOR, 0, static_cast<LPARAM>(g_inst_palette.accent));
            SendMessageA(g_progress, PBM_SETBKCOLOR, 0, static_cast<LPARAM>(g_inst_palette.bg_input));
        }
        InvalidateRect(hwnd, nullptr, TRUE);
        UpdateWindow(hwnd);
    }
}

struct InstallOptions {
    bool install_host = true;
    bool install_client = true;
    bool install_vdd = true;
    bool install_vigem = true;
    bool install_vbcable = true;
    bool run_at_startup = true;
    bool configure_firewall = true;
    bool create_shortcuts = true;
    std::string install_dir = "C:\\Program Files\\Omni_RD";
    std::string target_host_ip = "127.0.0.1";
};

static void PostStatus(int progress_pct, const char* text) {
    char* copy = _strdup(text);
    PostMessageA(g_hwnd, WM_UPDATE_STATUS, static_cast<WPARAM>(progress_pct), reinterpret_cast<LPARAM>(copy));
}

static bool RunCommandHidden(const std::string& cmd_line, const char* work_dir = nullptr) {
    STARTUPINFOA si = { sizeof(si) };
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};

    std::vector<char> mutable_cmd(cmd_line.begin(), cmd_line.end());
    mutable_cmd.push_back('\0');

    if (!CreateProcessA(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, work_dir, &si, &pi)) {
        return false;
    }
    WaitForSingleObject(pi.hProcess, 120000); // Wait up to 2 minutes
    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (exit_code == 0);
}

static std::string GetPayloadDir() {
    char path[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, path, MAX_PATH);
    char* last_slash = std::strrchr(path, '\\');
    if (last_slash) *last_slash = '\0';
    return std::string(path);
}

static bool ExtractEmbeddedOrCopyFile(int resource_id, const std::string& fallback_src, const std::string& dest_path) {
    auto prepare_overwrite = [&](const std::string& path) {
        std::string old_path = path + ".old";
        DeleteFileA(old_path.c_str());
        HANDLE hProbe = CreateFileA(path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hProbe != INVALID_HANDLE_VALUE) {
            CloseHandle(hProbe);
            return;
        }
        if (GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
            if (MoveFileExA(path.c_str(), old_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                MoveFileExA(old_path.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
            }
        }
    };

    HRSRC hRes = FindResourceA(nullptr, MAKEINTRESOURCEA(resource_id), RT_RCDATA);
    if (hRes) {
        HGLOBAL hData = LoadResource(nullptr, hRes);
        DWORD size = SizeofResource(nullptr, hRes);
        const void* ptr = LockResource(hData);
        if (ptr && size > 0) {
            prepare_overwrite(dest_path);
            HANDLE hFile = CreateFileA(dest_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hFile != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                WriteFile(hFile, ptr, size, &written, nullptr);
                CloseHandle(hFile);
                return (written == size);
            }
        }
    }
    prepare_overwrite(dest_path);
    return CopyFileA(fallback_src.c_str(), dest_path.c_str(), FALSE) != 0;
}

static void CreateDesktopShortcut(const std::string& target_exe, const std::string& args,
                                  const std::string& link_name, const std::string& work_dir) {
    char desktop_dir[MAX_PATH] = {};
    if (FAILED(SHGetFolderPathA(nullptr, CSIDL_DESKTOPDIRECTORY, nullptr, 0, desktop_dir))) {
        return;
    }

    std::string lnk_path = std::string(desktop_dir) + "\\" + link_name + ".lnk";
    std::string icon_path = work_dir + "\\omni_rd.ico";

    CoInitialize(nullptr);
    IShellLinkA* psl = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkA, reinterpret_cast<void**>(&psl)))) {
        psl->SetPath(target_exe.c_str());
        psl->SetArguments(args.c_str());
        psl->SetWorkingDirectory(work_dir.c_str());
        psl->SetIconLocation(icon_path.c_str(), 0);

        IPersistFile* ppf = nullptr;
        if (SUCCEEDED(psl->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&ppf)))) {
            WCHAR wsz[MAX_PATH] = {};
            MultiByteToWideChar(CP_ACP, 0, lnk_path.c_str(), -1, wsz, MAX_PATH);
            ppf->Save(wsz, TRUE);
            ppf->Release();
        }
        psl->Release();
    }
}

static void CleanOldDesktopShortcuts() {
    const int folders[] = { CSIDL_DESKTOPDIRECTORY, CSIDL_COMMON_DESKTOPDIRECTORY };
    for (int csidl : folders) {
        char dir[MAX_PATH] = {};
        if (SUCCEEDED(SHGetFolderPathA(nullptr, csidl, nullptr, 0, dir))) {
            std::string base(dir);
            DeleteFileA((base + "\\Omni_RD.lnk").c_str());
            DeleteFileA((base + "\\Omni RD.lnk").c_str());
            DeleteFileA((base + "\\Omni RD Host Server.lnk").c_str());
            DeleteFileA((base + "\\Omni RD Client.lnk").c_str());
            DeleteFileA((base + "\\Omni Remote Desktop.lnk").c_str());
        }
    }
}

static void StopExistingHostService(bool also_delete = false) {
    SC_HANDLE hSCM = OpenSCManagerA(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!hSCM) return;
    DWORD access = SERVICE_STOP | SERVICE_QUERY_STATUS | (also_delete ? DELETE : 0);
    SC_HANDLE hSvc = OpenServiceA(hSCM, omni::host::HostStartupManager::kServiceName, access);
    if (hSvc) {
        SERVICE_STATUS ss = {};
        ControlService(hSvc, SERVICE_CONTROL_STOP, &ss);
        for (int i = 0; i < 20; ++i) {
            SERVICE_STATUS_PROCESS ssp = {};
            DWORD needed = 0;
            if (QueryServiceStatusEx(hSvc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp), &needed)) {
                if (ssp.dwCurrentState == SERVICE_STOPPED) break;
            }
            Sleep(100);
        }
        if (also_delete) {
            DeleteService(hSvc);
        }
        CloseServiceHandle(hSvc);
    }
    CloseServiceHandle(hSCM);
}

static void TerminateNamedProcesses(const std::vector<std::string>& proc_names) {
    HANDLE hSnap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (hSnap == INVALID_HANDLE_VALUE) return;

    PROCESSENTRY32W pe = {};
    pe.dwSize = sizeof(pe);

    if (Process32FirstW(hSnap, &pe)) {
        do {
            char name_buf[MAX_PATH] = {};
            WideCharToMultiByte(CP_ACP, 0, pe.szExeFile, -1, name_buf, sizeof(name_buf), nullptr, nullptr);
            for (const auto& target : proc_names) {
                if (_stricmp(name_buf, target.c_str()) == 0) {
                    HANDLE hProc = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID);
                    if (hProc) {
                        TerminateProcess(hProc, 0);
                        WaitForSingleObject(hProc, 2000);
                        CloseHandle(hProc);
                    }
                }
            }
        } while (Process32NextW(hSnap, &pe));
    }
    CloseHandle(hSnap);
}

static bool AddFirewallRuleNative(INetFwRules* pRules, const wchar_t* name, const wchar_t* port_str, const wchar_t* desc, long protocol = NET_FW_IP_PROTOCOL_UDP) {
    if (!pRules) return false;

    BSTR bstrName = SysAllocString(name);
    // Remove old rule if present to avoid duplicates
    pRules->Remove(bstrName);

    INetFwRule* pRule = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(NetFwRule), nullptr, CLSCTX_INPROC_SERVER,
                                  __uuidof(INetFwRule), reinterpret_cast<void**>(&pRule));
    if (SUCCEEDED(hr) && pRule) {
        BSTR bstrPort = SysAllocString(port_str);
        BSTR bstrDesc = SysAllocString(desc);

        pRule->put_Name(bstrName);
        pRule->put_Description(bstrDesc);
        pRule->put_Protocol(protocol);
        pRule->put_LocalPorts(bstrPort);
        pRule->put_Direction(NET_FW_RULE_DIR_IN);
        pRule->put_Action(NET_FW_ACTION_ALLOW);
        pRule->put_Enabled(VARIANT_TRUE);
        pRule->put_Profiles(NET_FW_PROFILE2_ALL);

        pRules->Add(pRule);

        SysFreeString(bstrPort);
        SysFreeString(bstrDesc);
        pRule->Release();
    }
    SysFreeString(bstrName);
    return SUCCEEDED(hr);
}

static void ConfigureFirewallNative(bool install_host, bool install_client) {
    CoInitialize(nullptr);

    INetFwPolicy2* pNetFwPolicy2 = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(NetFwPolicy2), nullptr, CLSCTX_INPROC_SERVER,
                                  __uuidof(INetFwPolicy2), reinterpret_cast<void**>(&pNetFwPolicy2));
    if (SUCCEEDED(hr) && pNetFwPolicy2) {
        INetFwRules* pRules = nullptr;
        if (SUCCEEDED(pNetFwPolicy2->get_Rules(&pRules)) && pRules) {
            if (install_host) {
                AddFirewallRuleNative(pRules, L"Omni RD Host UDP 48011", L"48011", L"Allow Omni RD Host Video Streaming and Control");
                AddFirewallRuleNative(pRules, L"Omni RD Host Resources TCP 48013", L"48013", L"Allow Omni RD Host Drives Printers and COM Redirection", NET_FW_IP_PROTOCOL_TCP);
            }
            if (install_client) {
                AddFirewallRuleNative(pRules, L"Omni RD Client UDP 48010", L"48010", L"Allow Omni RD Client UDP Video Receiver");
            }
            AddFirewallRuleNative(pRules, L"Omni RD LAN Discovery UDP 48012", L"48012", L"Allow Omni RD Auto-Discovery LAN Beacon");
            pRules->Release();
        }
        pNetFwPolicy2->Release();
    }
}

static void RemoveFirewallRulesNative() {
    CoInitialize(nullptr);
    INetFwPolicy2* pNetFwPolicy2 = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(NetFwPolicy2), nullptr, CLSCTX_INPROC_SERVER,
                                  __uuidof(INetFwPolicy2), reinterpret_cast<void**>(&pNetFwPolicy2));
    if (SUCCEEDED(hr) && pNetFwPolicy2) {
        INetFwRules* pRules = nullptr;
        if (SUCCEEDED(pNetFwPolicy2->get_Rules(&pRules)) && pRules) {
            const wchar_t* rule_names[] = {
                L"Omni RD Host UDP 48011",
                L"Omni RD Host Resources TCP 48013",
                L"Omni RD Client UDP 48010",
                L"Omni RD LAN Discovery UDP 48012"
            };
            for (const wchar_t* rname : rule_names) {
                BSTR bstr = SysAllocString(rname);
                pRules->Remove(bstr);
                SysFreeString(bstr);
            }
            pRules->Release();
        }
        pNetFwPolicy2->Release();
    }
}

static void RemoveDirectoryRecursive(const std::string& dir) {
    if (dir.empty() || dir.size() < 4) return; // safety guard against root paths
    WIN32_FIND_DATAA fd = {};
    std::string pattern = dir + "\\*";
    HANDLE hFind = FindFirstFileA(pattern.c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (std::strcmp(fd.cFileName, ".") == 0 || std::strcmp(fd.cFileName, "..") == 0) {
                continue;
            }
            std::string full_path = dir + "\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                RemoveDirectoryRecursive(full_path);
            } else {
                SetFileAttributesA(full_path.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileA(full_path.c_str());
            }
        } while (FindNextFileA(hFind, &fd));
        FindClose(hFind);
    }
    RemoveDirectoryA(dir.c_str());
}

static void PerformUninstallThread(std::string install_dir) {
    while (!install_dir.empty() && (install_dir.back() == '\\' || install_dir.back() == '/')) {
        install_dir.pop_back();
    }
    if (install_dir.empty()) {
        install_dir = "C:\\Program Files\\Omni_RD";
    }
    g_installed_dir = install_dir;

    PostStatus(15, "Stopping & removing Omni_RD Host SYSTEM Service...");
    StopExistingHostService(true);

    PostStatus(35, "Terminating any running Omni_RD Host & Client processes...");
    TerminateNamedProcesses({"omni_host.exe", "omni_client.exe"});
    Sleep(500);

    std::string vcam_dll = install_dir + "\\omni_vcam.dll";
    if (GetFileAttributesA(vcam_dll.c_str()) != INVALID_FILE_ATTRIBUTES) {
        PostStatus(45, "Removing & unregistering Omni_RD Windows Virtual Webcam...");
        // Clean up persistent system virtual camera device node before unregistering COM DLL
        HMODULE hMfPlat = LoadLibraryA("mfplat.dll");
        HMODULE hSg = LoadLibraryA("mfsensorgroup.dll");
        if (hMfPlat && hSg) {
            using PfnMFStartup = HRESULT(STDAPICALLTYPE*)(ULONG, DWORD);
            using PfnMFShutdown = HRESULT(STDAPICALLTYPE*)();
            using PfnMFCreateVCam = HRESULT(STDAPICALLTYPE*)(
                MFVirtualCameraType, MFVirtualCameraLifetime, MFVirtualCameraAccess,
                LPCWSTR, LPCWSTR, const GUID*, ULONG, IMFVirtualCamera**);
            auto pStart = reinterpret_cast<PfnMFStartup>(GetProcAddress(hMfPlat, "MFStartup"));
            auto pStop  = reinterpret_cast<PfnMFShutdown>(GetProcAddress(hMfPlat, "MFShutdown"));
            auto pCreateVCam = reinterpret_cast<PfnMFCreateVCam>(GetProcAddress(hSg, "MFCreateVirtualCamera"));
            if (pStart && pCreateVCam && SUCCEEDED(pStart(MF_VERSION, MFSTARTUP_FULL))) {
                Microsoft::WRL::ComPtr<IMFVirtualCamera> vcam;
                if (SUCCEEDED(pCreateVCam(MFVirtualCameraType_SoftwareCameraSource,
                                          MFVirtualCameraLifetime_System,
                                          MFVirtualCameraAccess_AllUsers,
                                          omni::common::kOmniVCamFriendlyNameW,
                                          omni::common::kOmniVCamClsidStrW,
                                          nullptr, 0, &vcam)) && vcam) {
                    vcam->Stop();
                    vcam->Remove();
                    vcam->Shutdown();
                }
                if (pStop) pStop();
            }
        }
        if (hSg) FreeLibrary(hSg);
        if (hMfPlat) FreeLibrary(hMfPlat);
        RunCommandHidden("regsvr32.exe /u /s \"" + vcam_dll + "\"");
    }
    std::string cp_dll = install_dir + "\\omni_credprov.dll";
    if (GetFileAttributesA(cp_dll.c_str()) != INVALID_FILE_ATTRIBUTES) {
        RunCommandHidden("regsvr32.exe /u /s \"" + cp_dll + "\"");
    }

    PostStatus(55, "Removing Virtual Display Driver (MttVDD) node...");
    std::string nefcon = install_dir + "\\mttvdd\\nefconw.exe";
    if (GetFileAttributesA(nefcon.c_str()) == INVALID_FILE_ATTRIBUTES) {
        nefcon = install_dir + "\\vdd\\nefconw.exe";
    }
    if (GetFileAttributesA(nefcon.c_str()) != INVALID_FILE_ATTRIBUTES) {
        RunCommandHidden("\"" + nefcon + "\" --remove-device-node --hardware-id Root\\MttVDD --class-guid \"4D36E968-E325-11CE-BFC1-08002BE10318\"");
        RunCommandHidden("\"" + nefcon + "\" --remove-device-node --hardware-id Root\\Parsec\\VDA --class-guid \"4D36E968-E325-11CE-BFC1-08002BE10318\"");
    }

    PostStatus(70, "Removing Windows Firewall rules & Registry keys...");
    RemoveFirewallRulesNative();

    HKEY hRun = nullptr;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_SET_VALUE, &hRun) == ERROR_SUCCESS) {
        RegDeleteValueA(hRun, "Omni_RD_Host");
        RegCloseKey(hRun);
    }
    RegDeleteTreeA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Omni_RD");
    RegDeleteKeyA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Omni_RD");
    RegDeleteTreeA(HKEY_CURRENT_USER, "Software\\Omni_RD");
    RegDeleteKeyA(HKEY_CURRENT_USER, "Software\\Omni_RD");
    RegDeleteKeyA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Omni_RD");

    PostStatus(85, "Removing Desktop shortcuts, saved connection lists, logs & installation directory...");
    CleanOldDesktopShortcuts();
    RemoveDirectoryRecursive(install_dir);

    char prog_data[MAX_PATH] = {};
    if (GetEnvironmentVariableA("ProgramData", prog_data, sizeof(prog_data)) > 0 && prog_data[0] != '\0') {
        RemoveDirectoryRecursive(std::string(prog_data) + "\\Omni_RD");
    } else {
        RemoveDirectoryRecursive("C:\\ProgramData\\Omni_RD");
    }
    char local_app[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathA(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local_app)) && local_app[0] != '\0') {
        RemoveDirectoryRecursive(std::string(local_app) + "\\Omni_RD");
    }

    PostStatus(100, "Full Uninstall Complete! All Omni_RD components and saved connection lists removed.");
    if (g_hwnd) {
        PostMessageA(g_hwnd, WM_UNINSTALL_DONE, 0, 0);
    }
}

static void RegisterWindowsUninstaller(const std::string& install_dir) {
    // 1. Copy the current installer executable into install_dir as uninstall.exe
    char current_installer[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, current_installer, MAX_PATH);
    std::string uninst_exe = install_dir + "\\uninstall.exe";
    CopyFileA(current_installer, uninst_exe.c_str(), FALSE);

    // 2. Register in Windows Add/Remove Programs (HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Omni_RD)
    HKEY hKey = nullptr;
    if (RegCreateKeyExA(HKEY_LOCAL_MACHINE,
                        "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Omni_RD",
                        0, nullptr, REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
        const char* name = "Omni Remote Desktop";
        const char* ver = OMNI_RD_VERSION_STR;
        const char* pub = "Omni Remote Desktop Project";
        std::string uninst_cmd = "\"" + uninst_exe + "\" --uninstall";
        std::string icon_path = install_dir + "\\omni_rd.ico";

        RegSetValueExA(hKey, "DisplayName", 0, REG_SZ, reinterpret_cast<const BYTE*>(name), static_cast<DWORD>(strlen(name) + 1));
        RegSetValueExA(hKey, "DisplayVersion", 0, REG_SZ, reinterpret_cast<const BYTE*>(ver), static_cast<DWORD>(strlen(ver) + 1));
        RegSetValueExA(hKey, "Publisher", 0, REG_SZ, reinterpret_cast<const BYTE*>(pub), static_cast<DWORD>(strlen(pub) + 1));
        RegSetValueExA(hKey, "DisplayIcon", 0, REG_SZ, reinterpret_cast<const BYTE*>(icon_path.c_str()), static_cast<DWORD>(icon_path.length() + 1));
        RegSetValueExA(hKey, "InstallLocation", 0, REG_SZ, reinterpret_cast<const BYTE*>(install_dir.c_str()), static_cast<DWORD>(install_dir.length() + 1));
        RegSetValueExA(hKey, "UninstallString", 0, REG_SZ, reinterpret_cast<const BYTE*>(uninst_cmd.c_str()), static_cast<DWORD>(uninst_cmd.length() + 1));
        CloseHandle(hKey);
    }
}

static std::wstring AcpToWide(const std::string& s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_ACP, 0, s.c_str(), -1, nullptr, 0);
    if (needed <= 1) return {};
    std::wstring out(static_cast<size_t>(needed - 1), L'\0');
    MultiByteToWideChar(CP_ACP, 0, s.c_str(), -1, out.data(), needed);
    return out;
}

// Launch omni_client.exe --tray under the interactive Explorer user's non-elevated token
// so UIPI and per-user %LOCALAPPDATA% match normal desktop launches.
static void LaunchClientInTrayAsDesktopUser(const std::string& install_dir) {
    HWND shell_wnd = GetShellWindow();
    if (!shell_wnd) return; // Headless / non-interactive session has no taskbar tray

    std::string exe_path = install_dir + "\\omni_client.exe";
    if (GetFileAttributesA(exe_path.c_str()) == INVALID_FILE_ATTRIBUTES) return;

    bool launched = false;
    DWORD shell_pid = 0;
    GetWindowThreadProcessId(shell_wnd, &shell_pid);
    if (shell_pid != 0) {
        HANDLE shell_proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, shell_pid);
        if (shell_proc) {
            HANDLE shell_tok = nullptr;
            if (OpenProcessToken(shell_proc, TOKEN_DUPLICATE, &shell_tok)) {
                HANDLE primary_tok = nullptr;
                if (DuplicateTokenEx(
                        shell_tok,
                        TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY | TOKEN_DUPLICATE | TOKEN_ADJUST_DEFAULT | TOKEN_ADJUST_SESSIONID,
                        nullptr,
                        SecurityImpersonation,
                        TokenPrimary,
                        &primary_tok)) {
                    LPVOID env_block = nullptr;
                    DWORD create_flags = 0;
                    if (CreateEnvironmentBlock(&env_block, primary_tok, FALSE)) {
                        create_flags |= CREATE_UNICODE_ENVIRONMENT;
                    }
                    std::wstring exe_w = AcpToWide(exe_path);
                    std::wstring dir_w = AcpToWide(install_dir);
                    std::wstring cmd_w = L"\"" + exe_w + L"\" --tray";
                    std::vector<wchar_t> cmd_buf(cmd_w.begin(), cmd_w.end());
                    cmd_buf.push_back(L'\0');

                    STARTUPINFOW si{};
                    si.cb = sizeof(si);
                    si.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");
                    PROCESS_INFORMATION pi{};
                    if (CreateProcessWithTokenW(
                            primary_tok,
                            LOGON_WITH_PROFILE,
                            exe_w.c_str(),
                            cmd_buf.data(),
                            create_flags,
                            env_block,
                            dir_w.c_str(),
                            &si,
                            &pi)) {
                        launched = true;
                        CloseHandle(pi.hThread);
                        CloseHandle(pi.hProcess);
                    }
                    if (env_block) DestroyEnvironmentBlock(env_block);
                    CloseHandle(primary_tok);
                }
                CloseHandle(shell_tok);
            }
            CloseHandle(shell_proc);
        }
    }

    if (!launched) {
        ShellExecuteA(nullptr, "open", exe_path.c_str(), "--tray", install_dir.c_str(), SW_HIDE);
    }
}

static void PerformInstallationThread(InstallOptions opts) {
    std::string src_dir = GetPayloadDir();
    std::string install_dir = opts.install_dir;
    while (!install_dir.empty() && (install_dir.back() == '\\' || install_dir.back() == '/')) {
        install_dir.pop_back();
    }
    if (install_dir.empty()) {
        install_dir = "C:\\Program Files\\Omni_RD";
    }
    g_installed_dir = install_dir;

    // 0. Clean up previous versions (stop service & terminate running processes natively via Win32 API)
    PostStatus(5, "Closing any active Omni_RD service & processes from previous versions...");
    StopExistingHostService();
    TerminateNamedProcesses({"omni_host.exe", "omni_client.exe"});
    Sleep(500);

    std::string create_msg = "Creating installation directory " + install_dir + "...";
    PostStatus(10, create_msg.c_str());
    SHCreateDirectoryExA(nullptr, install_dir.c_str(), nullptr);
    CreateDirectoryA(install_dir.c_str(), nullptr);
    omni::common::EnsureSharedLogsDirectoryAcl();

    // 1. Extract / Copy Core Binaries
    if (opts.install_host) {
        PostStatus(20, "Installing Omni_RD Host Engine & Windows Virtual Webcam (omni_host.exe, omni_vcam.dll)...");
        ExtractEmbeddedOrCopyFile(IDR_PAYLOAD_HOST, src_dir + "\\omni_host.exe", install_dir + "\\omni_host.exe");
        std::string vcam_dest = install_dir + "\\omni_vcam.dll";
        if (ExtractEmbeddedOrCopyFile(IDR_PAYLOAD_VCAM, src_dir + "\\omni_vcam.dll", vcam_dest)) {
            // Clear any leftover System-lifetime registration from earlier versions before re-registering COM DLL,
            // so omni_host.exe owns a clean Session+AllUsers handle without 0xA00F4243 conflicts.
            HMODULE hMfPlat = LoadLibraryA("mfplat.dll");
            HMODULE hSg = LoadLibraryA("mfsensorgroup.dll");
            if (hMfPlat && hSg) {
                using PfnMFStartup = HRESULT(STDAPICALLTYPE*)(ULONG, DWORD);
                using PfnMFShutdown = HRESULT(STDAPICALLTYPE*)();
                using PfnMFCreateVCam = HRESULT(STDAPICALLTYPE*)(
                    MFVirtualCameraType, MFVirtualCameraLifetime, MFVirtualCameraAccess,
                    LPCWSTR, LPCWSTR, const GUID*, ULONG, IMFVirtualCamera**);
                auto pStart = reinterpret_cast<PfnMFStartup>(GetProcAddress(hMfPlat, "MFStartup"));
                auto pStop  = reinterpret_cast<PfnMFShutdown>(GetProcAddress(hMfPlat, "MFShutdown"));
                auto pCreateVCam = reinterpret_cast<PfnMFCreateVCam>(GetProcAddress(hSg, "MFCreateVirtualCamera"));
                if (pStart && pCreateVCam && SUCCEEDED(pStart(MF_VERSION, MFSTARTUP_FULL))) {
                    Microsoft::WRL::ComPtr<IMFVirtualCamera> vcam;
                    HRESULT hrc = pCreateVCam(MFVirtualCameraType_SoftwareCameraSource,
                                              MFVirtualCameraLifetime_System,
                                              MFVirtualCameraAccess_AllUsers,
                                              omni::common::kOmniVCamFriendlyNameW,
                                              omni::common::kOmniVCamClsidStrW,
                                              nullptr, 0, &vcam);
                    if (SUCCEEDED(hrc) && vcam) {
                        vcam->Stop();
                        vcam->Remove();
                        vcam->Shutdown();
                    }
                    if (pStop) pStop();
                }
            }
            if (hSg) FreeLibrary(hSg);
            if (hMfPlat) FreeLibrary(hMfPlat);
            // If FrameServer still held the old omni_vcam.dll open (.old backup was created),
            // stop FrameServer so the old DLL unloads immediately without needing a reboot.
            std::string vcam_old = vcam_dest + ".old";
            if (GetFileAttributesA(vcam_old.c_str()) != INVALID_FILE_ATTRIBUTES) {
                RunCommandHidden("net.exe stop FrameServer");
                Sleep(300);
                DeleteFileA(vcam_old.c_str());
            }
            RunCommandHidden("regsvr32.exe /s \"" + vcam_dest + "\"");
        }
        std::string cp_dest = install_dir + "\\omni_credprov.dll";
        if (ExtractEmbeddedOrCopyFile(IDR_PAYLOAD_CREDPROV, src_dir + "\\omni_credprov.dll", cp_dest)) {
            RunCommandHidden("regsvr32.exe /s \"" + cp_dest + "\"");
            // Allow OmniRDHostService (LocalSystem) to simulate SAS / unlock lockscreen cleanly on AD auth
            HKEY hPol = nullptr;
            if (RegCreateKeyExA(HKEY_LOCAL_MACHINE,
                                "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\System",
                                0, nullptr, REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &hPol, nullptr) == ERROR_SUCCESS) {
                DWORD sas_val = 1; // Services allowed to generate Software SAS
                RegSetValueExA(hPol, "SoftwareSASGeneration", 0, REG_DWORD,
                               reinterpret_cast<const BYTE*>(&sas_val), sizeof(sas_val));
                CloseHandle(hPol);
            }
        }
    }

    if (opts.install_client) {
        PostStatus(30, "Installing Omni_RD SDL3 Client (omni_client.exe & SDL3.dll)...");
        ExtractEmbeddedOrCopyFile(IDR_PAYLOAD_CLIENT, src_dir + "\\omni_client.exe", install_dir + "\\omni_client.exe");
        ExtractEmbeddedOrCopyFile(IDR_PAYLOAD_SDL3, src_dir + "\\SDL3.dll", install_dir + "\\SDL3.dll");
    }

    ExtractEmbeddedOrCopyFile(IDR_PAYLOAD_README, src_dir + "\\README.md", install_dir + "\\README.md");
    ExtractEmbeddedOrCopyFile(IDR_PAYLOAD_ICON, src_dir + "\\omni_rd.ico", install_dir + "\\omni_rd.ico");

    // 2. Configure Windows Firewall Rules via official Windows Firewall COM API (INetFwPolicy2)
    if (opts.configure_firewall) {
        PostStatus(45, "Configuring Windows Firewall rules for UDP ports 48010, 48011, & 48012...");
        ConfigureFirewallNative(opts.install_host, opts.install_client);
    }

    // 3. Provision Virtual Display Driver (MttVDD 26.12.3 / IddCx 1.11 HDR) (Host)
    if (opts.install_host && opts.install_vdd) {
        PostStatus(60, "Extracting & provisioning Virtual Display Driver (MttVDD 26.12.3)...");

        std::string vdd_zip = install_dir + "\\mtt-vdd-driver.zip";
        std::string vdd_dir = install_dir + "\\mttvdd";
        CreateDirectoryA(vdd_dir.c_str(), nullptr);

        // Clear any stale legacy driver files so upgrading from MttVDD 24.12.24 -> 26.12.3 is clean
        DeleteFileA((vdd_dir + "\\driver\\MttVDD.dll").c_str());
        DeleteFileA((vdd_dir + "\\driver\\MttVDD.inf").c_str());
        DeleteFileA((vdd_dir + "\\driver\\MttVDD.cat").c_str());
        DeleteFileA((vdd_dir + "\\driver\\mttvdd.cat").c_str());

        bool zip_extracted = ExtractEmbeddedOrCopyFile(IDR_PAYLOAD_MTTVDD_ZIP, src_dir + "\\mtt-vdd-driver.zip", vdd_zip);
        if (zip_extracted && GetFileAttributesA(vdd_zip.c_str()) != INVALID_FILE_ATTRIBUTES) {
            RunCommandHidden("tar.exe -xf \"" + vdd_zip + "\" -C \"" + vdd_dir + "\"", install_dir.c_str());
            DeleteFileA(vdd_zip.c_str());
        }

        std::string nefcon   = vdd_dir + "\\nefconw.exe";
        std::string inf_path = vdd_dir + "\\driver\\MttVDD.inf";
        std::string cat_path = vdd_dir + "\\driver\\MttVDD.cat";
        if (GetFileAttributesA(cat_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
            cat_path = vdd_dir + "\\driver\\mttvdd.cat";
        }

        // Import SignPath Foundation certificate from mttvdd.cat into LocalMachine\TrustedPublisher for silent install
        if (GetFileAttributesA(cat_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
            std::string cert_cmd =
                "powershell.exe -NoProfile -ExecutionPolicy Bypass -Command \""
                "$sig = Get-AuthenticodeSignature '" + cat_path + "'; "
                "if ($sig -and $sig.SignerCertificate) { "
                "$store = New-Object System.Security.Cryptography.X509Certificates.X509Store('TrustedPublisher','LocalMachine'); "
                "$store.Open('ReadWrite'); $store.Add($sig.SignerCertificate); $store.Close() }\"";
            RunCommandHidden(cert_cmd, vdd_dir.c_str());
        }

        // Clean up any legacy Parsec VDD device node if upgrading from an older Omni RD version
        if (GetFileAttributesA(nefcon.c_str()) != INVALID_FILE_ATTRIBUTES) {
            RunCommandHidden("\"" + nefcon + "\" --remove-device-node --hardware-id Root\\Parsec\\VDA --class-guid \"4D36E968-E325-11CE-BFC1-08002BE10318\"", vdd_dir.c_str());
        }

        if (GetFileAttributesA(inf_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
            RunCommandHidden("pnputil.exe /add-driver \"" + inf_path + "\" /install", vdd_dir.c_str());
            if (GetFileAttributesA(nefcon.c_str()) != INVALID_FILE_ATTRIBUTES) {
                RunCommandHidden("\"" + nefcon + "\" --remove-device-node --hardware-id Root\\MttVDD --class-guid \"4D36E968-E325-11CE-BFC1-08002BE10318\"", vdd_dir.c_str());
                RunCommandHidden("\"" + nefcon + "\" --create-device-node --class-name Display --class-guid \"4D36E968-E325-11CE-BFC1-08002BE10318\" --hardware-id Root\\MttVDD", vdd_dir.c_str());
                RunCommandHidden("\"" + nefcon + "\" --install-driver --inf-path \"" + inf_path + "\"", vdd_dir.c_str());
                // Disable Root\MttVDD natively via cfgmgr32 until Omni Host starts a virtual display session
                // (prevents ghost extra monitor on idle/Client PCs and fixes 3-monitor Windows RDP splits).
                {
                    HDEVINFO di = SetupDiGetClassDevsA(&GUID_DEVCLASS_DISPLAY, nullptr, nullptr, DIGCF_PRESENT);
                    if (di != INVALID_HANDLE_VALUE) {
                        SP_DEVINFO_DATA dd = {};
                        dd.cbSize = sizeof(dd);
                        for (DWORD idx = 0; SetupDiEnumDeviceInfo(di, idx, &dd); ++idx) {
                            char hw[512] = {};
                            if (SetupDiGetDeviceRegistryPropertyA(di, &dd, SPDRP_HARDWAREID, nullptr,
                                                                  reinterpret_cast<PBYTE>(hw), sizeof(hw) - 1, nullptr)) {
                                for (const char* p = hw; *p; p += std::strlen(p) + 1) {
                                    if (_stricmp(p, "Root\\MttVDD") == 0 || _stricmp(p, "MttVDD") == 0) {
                                        CM_Disable_DevNode(dd.DevInst, CM_DISABLE_UI_NOT_OK);
                                        break;
                                    }
                                }
                            }
                        }
                        SetupDiDestroyDeviceInfoList(di);
                    }
                }
                // Pre-configure MttVDD config directory with writable ACLs for user-mode Host agents
                // and enable HardwareCursor so DWM never bakes a duplicate trailing cursor into DXGI streams.
                {
                    char prog_data[MAX_PATH] = {};
                    std::string pd = (GetEnvironmentVariableA("ProgramData", prog_data, MAX_PATH) > 0 && prog_data[0])
                        ? std::string(prog_data) : std::string("C:\\ProgramData");
                    std::string mtt_cfg_dir = pd + "\\Omni_RD\\MttVDD";
                    CreateDirectoryA((pd + "\\Omni_RD").c_str(), nullptr);
                    CreateDirectoryA(mtt_cfg_dir.c_str(), nullptr);
                    RunCommandHidden("icacls \"" + mtt_cfg_dir + "\" /grant \"*S-1-5-4:(OI)(CI)M\" /T /C /Q");
                    HKEY hVdd = nullptr;
                    if (RegCreateKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\MikeTheTech\\VirtualDisplayDriver",
                                        0, nullptr, 0, KEY_WRITE, nullptr, &hVdd, nullptr) == ERROR_SUCCESS && hVdd) {
                        RegSetValueExA(hVdd, "VDDPATH", 0, REG_SZ,
                                       reinterpret_cast<const BYTE*>(mtt_cfg_dir.c_str()),
                                       static_cast<DWORD>(mtt_cfg_dir.size() + 1));
                        DWORD one = 1u, zero = 0u;
                        RegSetValueExA(hVdd, "HARDWARECURSOR", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&one), sizeof(one));
                        RegSetValueExA(hVdd, "D3D12SWAPCHAIN", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&one), sizeof(one));
                        RegSetValueExA(hVdd, "HDRPLUS", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&zero), sizeof(zero));
                        RegSetValueExA(hVdd, "SDR10BIT", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&zero), sizeof(zero));
                        RegSetValueExA(hVdd, "LOGS", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&zero), sizeof(zero));
                        RegSetValueExA(hVdd, "DEBUGLOGS", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&zero), sizeof(zero));
                        RegSetValueExA(hVdd, "SENDLOGSTHROUGHPIPE", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&zero), sizeof(zero));
                        RegSetValueExA(hVdd, "HardwareCursor", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&one), sizeof(one));
                        RegSetValueExA(hVdd, "HardwareCursorEnabled", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&one), sizeof(one));
                        RegSetValueExA(hVdd, "HDRPlus", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&zero), sizeof(zero));
                        RegSetValueExA(hVdd, "SDR10bit", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&zero), sizeof(zero));
                        const char* fmt = "RGB";
                        RegSetValueExA(hVdd, "COLOURFORMAT", 0, REG_SZ, reinterpret_cast<const BYTE*>(fmt), 4);
                        RegSetValueExA(hVdd, "ColourFormat", 0, REG_SZ, reinterpret_cast<const BYTE*>(fmt), 4);
                        RegCloseKey(hVdd);
                    }
                }
            }
        }
    }

    // 4. Provision ViGEmBus Virtual Gamepad Driver (Host)
    if (opts.install_host && opts.install_vigem) {
        PostStatus(75, "Downloading & installing ViGEmBus Virtual Controller Driver v1.22.0...");
        std::string vigem_installer = install_dir + "\\ViGEmBus_1.22.0_x64_x86_arm64.exe";
        if (GetFileAttributesA((src_dir + "\\ViGEmBus_1.22.0_x64_x86_arm64.exe").c_str()) != INVALID_FILE_ATTRIBUTES) {
            CopyFileA((src_dir + "\\ViGEmBus_1.22.0_x64_x86_arm64.exe").c_str(), vigem_installer.c_str(), FALSE);
        } else {
            URLDownloadToFileA(
                nullptr,
                "https://github.com/nefarius/ViGEmBus/releases/download/v1.22.0/ViGEmBus_1.22.0_x64_x86_arm64.exe",
                vigem_installer.c_str(),
                0,
                nullptr);
        }
        if (GetFileAttributesA(vigem_installer.c_str()) != INVALID_FILE_ATTRIBUTES) {
            RunCommandHidden("\"" + vigem_installer + "\" /exenoui /qn");
        }
    }

    // 5. Provision VB-Audio Virtual Cable if not already present (Host)
    if (opts.install_host && opts.install_vbcable) {
        PostStatus(85, "Checking Virtual Microphone Audio Driver (VB-Cable)...");
        std::string vbcable_zip = install_dir + "\\VBCABLE_Driver_Pack43.zip";
        std::string vbcable_dir = install_dir + "\\vbcable";
        HRESULT hr = URLDownloadToFileA(
            nullptr,
            "https://download.vb-audio.com/Download_CABLE/VBCABLE_Driver_Pack43.zip",
            vbcable_zip.c_str(),
            0,
            nullptr);
        if (SUCCEEDED(hr)) {
            CreateDirectoryA(vbcable_dir.c_str(), nullptr);
            RunCommandHidden("tar.exe -xf \"" + vbcable_zip + "\" -C \"" + vbcable_dir + "\"");
            DeleteFileA(vbcable_zip.c_str());
            RunCommandHidden("\"" + vbcable_dir + "\\VBCABLE_Setup_x64.exe\" -i -h");
        }
    }

    // 6. Register & Start High-Priority Windows SYSTEM Service (Host)
    if (opts.install_host) {
        PostStatus(92, "Registering & starting Omni_RD Host SYSTEM Service (Pre-logon & Logoff persistent)...");
        omni::host::HostStartupManager::SetStartupEnabled(opts.run_at_startup, install_dir + "\\omni_host.exe");
    }

    // 7. Create unified Desktop Shortcut
    if (opts.create_shortcuts) {
        PostStatus(95, "Creating unified Desktop shortcut...");
        CleanOldDesktopShortcuts();
        CreateDesktopShortcut(install_dir + "\\omni_client.exe", "", "Omni Remote Desktop", install_dir);
    }

    // 8. Register Windows Add/Remove Programs uninstaller
    RegisterWindowsUninstaller(install_dir);

    // 9. Start Omni RD Client minimized in the System Tray so it is ready to open immediately
    if (opts.install_client) {
        PostStatus(98, "Starting Omni Remote Desktop in the System Tray...");
        LaunchClientInTrayAsDesktopUser(install_dir);
    }

    std::string done_msg = "Installation Complete! Omni Remote Desktop is ready in " + install_dir + ".";
    PostStatus(100, done_msg.c_str());
    if (g_hwnd) {
        PostMessageA(g_hwnd, WM_INSTALL_DONE, 0, 0);
    }
}

static LRESULT CALLBACK InstallerWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    omni::common::TopBarLayout top_lay = omni::common::ComputeTopBarLayout(kInstW, kInstTopBarH, true);

    switch (msg) {
        case WM_CREATE: {
            g_inst_theme_pref = omni::common::LoadThemePreference();
            g_inst_palette = omni::common::ResolveThemePalette(g_inst_theme_pref, omni::common::DetectOsLightTheme());
            g_inst_brushes.Rebuild(g_inst_palette);
            g_inst_fonts.Rebuild(g_inst_palette.is_dark);

            auto add_chk = [&](const char* txt, int x, int y, int w, int id) {
                HWND h = CreateWindowExA(0, "BUTTON", txt, WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                         x, y, w, 22, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
                omni::common::SetCtrlFont(h, g_inst_fonts, omni::common::UiFontRole::Body);
                SendMessageA(h, BM_SETCHECK, BST_CHECKED, 0);
                omni::common::TagControlSurface(h, 1);
                return h;
            };

            // Card 1: Unified Application Suite
            HWND lbl_suite = CreateWindowExA(0, "STATIC",
                "Omni Remote Desktop (Omni RD) installs as a single unified application combining both the "
                "Remote Client Viewer and the Background Host Server (managed from the Host tab).",
                WS_CHILD | WS_VISIBLE | SS_NOPREFIX,
                36, 86, 528, 52, hwnd, nullptr, nullptr, nullptr);
            omni::common::SetCtrlFont(lbl_suite, g_inst_fonts, omni::common::UiFontRole::Body);
            omni::common::TagControlSurface(lbl_suite, 1);

            // Card 2: Automated Driver & System Provisioning
            g_chk_vdd       = add_chk("Install Virtual Display Driver (MttVDD 26.12.3 / IddCx 1.11 HDR)", 36, 194, 528, IDC_CHK_VDD);
            g_chk_vigem     = add_chk("Install ViGEmBus Kernel Driver v1.22 (Virtual Xbox 360 Gamepads)",      36, 220, 528, IDC_CHK_VIGEM);
            g_chk_vbcable   = add_chk("Install VB-Audio Virtual Cable (Virtual Microphone Passthrough)",       36, 246, 528, IDC_CHK_VBCABLE);
            g_chk_startup   = add_chk("Launch Host at Windows Boot (Pre-logon startup before user logs in)",   36, 272, 528, IDC_CHK_STARTUP);
            g_chk_firewall  = add_chk("Automatically configure Windows Firewall UDP ports (48010 && 48011)",   36, 298, 528, IDC_CHK_FIREWALL);
            g_chk_shortcuts = add_chk("Create unified Desktop Shortcut (Omni Remote Desktop) for launch",      36, 324, 528, IDC_CHK_SHORTCUTS);

            // Card 3: Installation Directory & Architecture
            HWND lbl_dir = CreateWindowExA(0, "STATIC", "Install Folder:", WS_CHILD | WS_VISIBLE | SS_NOPREFIX,
                                           36, 404, 102, 20, hwnd, nullptr, nullptr, nullptr);
            omni::common::SetCtrlFont(lbl_dir, g_inst_fonts, omni::common::UiFontRole::Body);
            omni::common::TagControlSurface(lbl_dir, 1);

            g_edit_dir = CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", "C:\\Program Files\\Omni_RD",
                                         WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                         142, 401, 340, 24, hwnd, reinterpret_cast<HMENU>(IDC_EDIT_INSTALL_DIR), nullptr, nullptr);
            omni::common::SetCtrlFont(g_edit_dir, g_inst_fonts, omni::common::UiFontRole::Body);

            g_btn_browse = CreateWindowExA(0, "BUTTON", "Browse...",
                                           WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                           490, 399, 76, 28, hwnd, reinterpret_cast<HMENU>(IDC_BTN_BROWSE_DIR), nullptr, nullptr);
            omni::common::SetCtrlFont(g_btn_browse, g_inst_fonts, omni::common::UiFontRole::Small);

            HWND lbl_arch = CreateWindowExA(0, "STATIC",
                "Both the Host Engine and Client Viewer install together into one folder so any PC can "
                "host or connect seamlessly from the same app.",
                WS_CHILD | WS_VISIBLE | SS_NOPREFIX,
                36, 440, 528, 36, hwnd, nullptr, nullptr, nullptr);
            omni::common::SetCtrlFont(lbl_arch, g_inst_fonts, omni::common::UiFontRole::Small);
            omni::common::TagControlSurface(lbl_arch, 1);

            // Progress Bar & Status
            g_progress = CreateWindowExA(0, PROGRESS_CLASSA, nullptr,
                                         WS_CHILD | WS_VISIBLE | PBS_SMOOTH,
                                         20, 514, kInstW - 40, 18, hwnd, reinterpret_cast<HMENU>(IDC_PROGRESS), nullptr, nullptr);
            SendMessageA(g_progress, PBM_SETRANGE, 0, MAKELPARAM(0, 100));

            g_status = CreateWindowExA(0, "STATIC", "Ready to install Omni RD v" OMNI_RD_VERSION_STR ".",
                                       WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 20, 540, kInstW - 40, 22, hwnd,
                                       reinterpret_cast<HMENU>(IDC_STATUS_TEXT), nullptr, nullptr);
            omni::common::SetCtrlFont(g_status, g_inst_fonts, omni::common::UiFontRole::Body);
            omni::common::TagControlSurface(g_status, 0);

            // Footer Buttons
            g_btn_uninstall = CreateWindowExA(0, "BUTTON", "Full Uninstall",
                                              WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                              20, 578, 136, 36, hwnd, reinterpret_cast<HMENU>(IDC_BTN_UNINSTALL), nullptr, nullptr);
            g_btn_install = CreateWindowExA(0, "BUTTON", "Install Now",
                                            WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                            328, 578, 138, 36, hwnd, reinterpret_cast<HMENU>(IDC_BTN_INSTALL), nullptr, nullptr);
            HWND btn_exit = CreateWindowExA(0, "BUTTON", "Close",
                                            WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                            476, 578, 104, 36, hwnd, reinterpret_cast<HMENU>(IDC_BTN_EXIT), nullptr, nullptr);
            omni::common::SetCtrlFont(g_btn_uninstall, g_inst_fonts, omni::common::UiFontRole::Body);
            omni::common::SetCtrlFont(g_btn_install, g_inst_fonts, omni::common::UiFontRole::Title);
            omni::common::SetCtrlFont(btn_exit, g_inst_fonts, omni::common::UiFontRole::Body);
            return 0;
        }

        case WM_NCHITTEST: {
            POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
            ScreenToClient(hwnd, &pt);
            if (pt.y >= 0 && pt.y < kInstTopBarH &&
                omni::common::HitTestTopBarButtons(top_lay, pt) == omni::common::TopBarBtn::None) {
                return HTCAPTION;
            }
            return HTCLIENT;
        }

        case WM_NCMOUSEMOVE:
            if (g_inst_hovered_top != omni::common::TopBarBtn::None) {
                g_inst_hovered_top = omni::common::TopBarBtn::None;
                RECT bar_rc = { 0, 0, kInstW, kInstTopBarH };
                InvalidateRect(hwnd, &bar_rc, FALSE);
            }
            return 0;

        case WM_MOUSEMOVE: {
            POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
            auto h = omni::common::HitTestTopBarButtons(top_lay, pt);
            if (h != g_inst_hovered_top) {
                g_inst_hovered_top = h;
                RECT bar_rc = { 0, 0, kInstW, kInstTopBarH };
                InvalidateRect(hwnd, &bar_rc, FALSE);
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
            auto hit = omni::common::HitTestTopBarButtons(top_lay, pt);
            if (hit == omni::common::TopBarBtn::Close) {
                PostQuitMessage(0);
            } else if (hit == omni::common::TopBarBtn::Minimize) {
                ShowWindow(hwnd, SW_MINIMIZE);
            } else if (hit == omni::common::TopBarBtn::Theme) {
                auto next = omni::common::CycleThemePreference(g_inst_theme_pref);
                ApplyInstallerTheme(hwnd, next, true);
            }
            return 0;
        }

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc_client;
            GetClientRect(hwnd, &rc_client);

            HDC mem = CreateCompatibleDC(hdc);
            HBITMAP bmp = CreateCompatibleBitmap(hdc, rc_client.right, rc_client.bottom);
            HGDIOBJ old_bmp = SelectObject(mem, bmp);

            omni::common::DrawWindowChromeAndTopBar(
                mem, rc_client.right, rc_client.bottom, 0,
                top_lay, g_inst_palette, g_inst_theme_pref,
                "OMNI RD  //  UNIFIED SETUP  v" OMNI_RD_VERSION_STR,
                g_inst_hovered_top, g_inst_fonts.title, g_inst_fonts.hint);

            omni::common::DrawTechCard(mem, { 20, 56,  kInstW - 20, 152 }, g_inst_palette, "1. UNIFIED OMNI RD APPLICATION", g_inst_fonts.card);
            omni::common::DrawTechCard(mem, { 20, 162, kInstW - 20, 360 }, g_inst_palette, "2. AUTOMATED DRIVER & SYSTEM PROVISIONING", g_inst_fonts.card);
            omni::common::DrawTechCard(mem, { 20, 370, kInstW - 20, 488 }, g_inst_palette, "3. INSTALLATION DIRECTORY & ARCHITECTURE", g_inst_fonts.card);

            BitBlt(hdc, 0, 0, rc_client.right, rc_client.bottom, mem, 0, 0, SRCCOPY);
            SelectObject(mem, old_bmp);
            DeleteObject(bmp);
            DeleteDC(mem);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN:
        case WM_CTLCOLOREDIT: {
            LRESULT r = 0;
            if (omni::common::HandleThemedCtlColor(msg, wparam, lparam, g_inst_brushes, g_inst_palette, r)) {
                return r;
            }
            break;
        }

        case WM_DRAWITEM: {
            const DRAWITEMSTRUCT* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
            int id = static_cast<int>(wparam);
            auto kind = omni::common::ThemedBtnKind::Secondary;
            if (id == IDC_BTN_INSTALL) kind = omni::common::ThemedBtnKind::Primary;
            else if (id == IDC_BTN_UNINSTALL) kind = omni::common::ThemedBtnKind::Danger;
            HFONT f = (id == IDC_BTN_INSTALL) ? g_inst_fonts.title : ((id == IDC_BTN_BROWSE_DIR) ? g_inst_fonts.hint : g_inst_fonts.body);
            omni::common::DrawOwnerButton(dis, g_inst_palette, kind, f);
            return TRUE;
        }

        case WM_COMMAND: {
            int id = LOWORD(wparam);
            if (id == IDC_BTN_BROWSE_DIR) {
                CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                BROWSEINFOA bi = {};
                bi.hwndOwner = hwnd;
                bi.lpszTitle = "Select destination folder for Omni_RD installation:";
                bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_USENEWUI;
                LPITEMIDLIST pidl = SHBrowseForFolderA(&bi);
                if (pidl) {
                    char selected_path[MAX_PATH] = {};
                    if (SHGetPathFromIDListA(pidl, selected_path)) {
                        std::string folder = selected_path;
                        while (!folder.empty() && (folder.back() == '\\' || folder.back() == '/')) {
                            folder.pop_back();
                        }
                        // Append \Omni_RD unless user already selected a folder named Omni_RD
                        const std::string suffix = "\\Omni_RD";
                        if (folder.size() < suffix.size() ||
                            _stricmp(folder.c_str() + folder.size() - suffix.size(), suffix.c_str()) != 0) {
                            folder += "\\Omni_RD";
                        }
                        SetWindowTextA(g_edit_dir, folder.c_str());
                    }
                    CoTaskMemFree(pidl);
                }
            } else if (id == IDC_BTN_EXIT) {
                PostQuitMessage(0);
            } else if (id == IDC_BTN_UNINSTALL) {
                char dir_buf[MAX_PATH] = "C:\\Program Files\\Omni_RD";
                GetWindowTextA(g_edit_dir, dir_buf, sizeof(dir_buf));
                std::string target_dir = dir_buf;
                std::string prompt = "Are you sure you want to perform a Full Uninstall of Omni_RD?\n\n"
                                     "This will stop and delete the Omni_RD Host SYSTEM Service, terminate active processes, "
                                     "remove virtual display nodes, delete firewall rules & shortcuts, clear saved host/client "
                                     "connection lists & trust keys, and remove:\n" + target_dir;
                if (MessageBoxA(hwnd, prompt.c_str(), "Confirm Omni Remote Desktop Uninstall", MB_YESNO | MB_ICONWARNING) == IDYES) {
                    EnableWindow(g_btn_uninstall, FALSE);
                    EnableWindow(g_btn_install, FALSE);
                    EnableWindow(g_edit_dir, FALSE);
                    EnableWindow(g_btn_browse, FALSE);
                    std::thread(PerformUninstallThread, target_dir).detach();
                }
            } else if (id == IDC_BTN_INSTALL) {
                EnableWindow(g_btn_uninstall, FALSE);
                EnableWindow(g_btn_install, FALSE);
                EnableWindow(g_edit_dir, FALSE);
                EnableWindow(g_btn_browse, FALSE);

                InstallOptions opts;
                opts.install_host = true;
                opts.install_client = true;
                opts.install_vdd = (SendMessageA(g_chk_vdd, BM_GETCHECK, 0, 0) == BST_CHECKED);
                opts.install_vigem = (SendMessageA(g_chk_vigem, BM_GETCHECK, 0, 0) == BST_CHECKED);
                opts.install_vbcable = (SendMessageA(g_chk_vbcable, BM_GETCHECK, 0, 0) == BST_CHECKED);
                opts.run_at_startup = (SendMessageA(g_chk_startup, BM_GETCHECK, 0, 0) == BST_CHECKED);
                opts.configure_firewall = (SendMessageA(g_chk_firewall, BM_GETCHECK, 0, 0) == BST_CHECKED);
                opts.create_shortcuts = (SendMessageA(g_chk_shortcuts, BM_GETCHECK, 0, 0) == BST_CHECKED);

                char dir_buf[MAX_PATH] = "C:\\Program Files\\Omni_RD";
                GetWindowTextA(g_edit_dir, dir_buf, sizeof(dir_buf));
                opts.install_dir = dir_buf;

                std::thread(PerformInstallationThread, opts).detach();
            }
            return 0;
        }

        case WM_UPDATE_STATUS: {
            int pct = static_cast<int>(wparam);
            char* text = reinterpret_cast<char*>(lparam);
            SendMessageA(g_progress, PBM_SETPOS, pct, 0);
            if (text) {
                SetWindowTextA(g_status, text);
                free(text);
            }
            return 0;
        }

        case WM_INSTALL_DONE: {
            std::string msg_text = "Omni Remote Desktop has been installed to " + g_installed_dir + "!\n\n"
                                   "Omni RD is now running in your system tray (click the tray icon or Desktop shortcut anytime to open it).";
            MessageBoxA(hwnd,
                        msg_text.c_str(),
                        "Omni Remote Desktop Setup Complete",
                        MB_OK | MB_ICONINFORMATION);
            SetWindowTextA(g_btn_install, "Installed");
            EnableWindow(g_btn_uninstall, TRUE);
            return 0;
        }

        case WM_UNINSTALL_DONE: {
            std::string msg_text = "Omni Remote Desktop has been completely uninstalled from " + g_installed_dir + ".\n\n"
                                   "All services, processes, virtual display nodes, firewall rules, and shortcuts have been removed.";
            MessageBoxA(hwnd,
                        msg_text.c_str(),
                        "Omni Remote Desktop Uninstall Complete",
                        MB_OK | MB_ICONINFORMATION);
            SetWindowTextA(g_btn_uninstall, "Uninstalled");
            EnableWindow(g_btn_install, TRUE);
            EnableWindow(g_edit_dir, TRUE);
            EnableWindow(g_btn_browse, TRUE);
            return 0;
        }

        case WM_DESTROY:
            g_inst_brushes.Release();
            g_inst_fonts.Release();
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcA(hwnd, msg, wparam, lparam);
}

// Check if running as Administrator; if not, relaunch self with UAC "runas" elevation
static bool EnsureElevated(const char* cmd_args) {
    BOOL is_admin = FALSE;
    PSID admin_group = nullptr;
    SID_IDENTIFIER_AUTHORITY nt_authority = SECURITY_NT_AUTHORITY;
    if (AllocateAndInitializeSid(&nt_authority, 2, SECURITY_BUILTIN_DOMAIN_RID,
                                 DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &admin_group)) {
        CheckTokenMembership(nullptr, admin_group, &is_admin);
        FreeSid(admin_group);
    }
    if (is_admin) return true;

    char exe_path[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exe_path, MAX_PATH);
    ShellExecuteA(nullptr, "runas", exe_path, cmd_args, nullptr, SW_SHOWNORMAL);
    return false;
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR lpCmdLine, int nCmdShow) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // Support unattended silent CLI installation:
    //   omni_setup.exe --silent-all [--install-dir "D:\Omni_RD"]
    //   omni_setup.exe --silent-host [--install-dir "D:\Omni_RD"]
    //   omni_setup.exe --silent-client [--install-dir "D:\Omni_RD"]
    std::string args = lpCmdLine ? lpCmdLine : "";

    if (!EnsureElevated(args.c_str())) {
        return 0;
    }

    if (args.find("--uninstall") != std::string::npos) {
        std::string install_dir = "C:\\Program Files\\Omni_RD";
        size_t dir_pos = args.find("--install-dir");
        if (dir_pos != std::string::npos) {
            size_t val_start = args.find_first_not_of(' ', dir_pos + 13);
            if (val_start != std::string::npos) {
                if (args[val_start] == '"') {
                    size_t val_end = args.find('"', val_start + 1);
                    if (val_end != std::string::npos) {
                        install_dir = args.substr(val_start + 1, val_end - val_start - 1);
                    }
                } else {
                    size_t val_end = args.find(' ', val_start);
                    install_dir = args.substr(val_start, val_end - val_start);
                }
            }
        }
        PerformUninstallThread(install_dir);
        return 0;
    }

    if (args.find("--silent") != std::string::npos) {
        InstallOptions opts;
        opts.install_host = true;
        opts.install_client = true;
        size_t dir_pos = args.find("--install-dir");
        if (dir_pos != std::string::npos) {
            size_t val_start = args.find_first_not_of(' ', dir_pos + 13);
            if (val_start != std::string::npos) {
                if (args[val_start] == '"') {
                    size_t val_end = args.find('"', val_start + 1);
                    if (val_end != std::string::npos) {
                        opts.install_dir = args.substr(val_start + 1, val_end - val_start - 1);
                    }
                } else {
                    size_t val_end = args.find(' ', val_start);
                    opts.install_dir = args.substr(val_start, val_end - val_start);
                }
            }
        }
        PerformInstallationThread(opts);
        return 0;
    }

    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    WNDCLASSEXA wc = { sizeof(wc) };
    wc.lpfnWndProc = InstallerWndProc;
    wc.hInstance = hInstance;
    wc.hIcon = LoadIconA(hInstance, MAKEINTRESOURCEA(1));
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = "OmniRDInstallerWndV2";
    RegisterClassExA(&wc);

    int sx = (std::max)(0, (GetSystemMetrics(SM_CXSCREEN) - kInstW) / 2);
    int sy = (std::max)(0, (GetSystemMetrics(SM_CYSCREEN) - kInstH) / 2);

    g_hwnd = CreateWindowExA(
        WS_EX_APPWINDOW,
        wc.lpszClassName,
        "Omni Remote Desktop Installer v" OMNI_RD_VERSION_STR,
        WS_POPUP | WS_MINIMIZEBOX | WS_SYSMENU,
        sx, sy, kInstW, kInstH,
        nullptr, nullptr, hInstance, nullptr);

    ApplyInstallerTheme(g_hwnd, omni::common::LoadThemePreference(), false);
    ShowWindow(g_hwnd, nCmdShow);
    UpdateWindow(g_hwnd);

    MSG msg;
    while (GetMessageA(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return 0;
}
