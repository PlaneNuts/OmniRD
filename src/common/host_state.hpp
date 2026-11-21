#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <winsvc.h>
#include <aclapi.h>
#include <shellapi.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <string>
#include <vector>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")

namespace omni::common {

constexpr const char* kHostServiceName           = "OmniRDHostService";
constexpr const char* kHostAgentMutexName        = "Global\\OmniRD_Host_Agent_Mutex";
constexpr const char* kHostManualStopEventName   = "Global\\OmniRD_Host_ManualStop_Event";
constexpr const char* kHostDisconnectEventName   = "Global\\OmniRD_Host_Disconnect_Event";
constexpr const char* kHostRefreshOptsEventName  = "Global\\OmniRD_Host_RefreshOpts_Event";
constexpr const char* kHostSharedRegPath         = "SOFTWARE\\Omni_RD";

struct HostClientHistoryEntry {
    std::string client_key;
    std::string client_name;
    std::string client_ip;
    std::string client_info;
    std::string connection_type;
    std::string last_connected_str;
    int64_t     last_connected_epoch = 0;
    uint32_t    session_count = 1;
};

struct HostRuntimeSnapshot {
    bool service_installed = false;
    bool service_running   = false;
    bool agent_running     = false;
    bool manual_stopped    = false;
    bool startup_enabled   = false;
    bool show_console      = false;
    bool verbose_log       = false;

    std::string hostname;
    std::string lan_ip;
    std::string gpu_name;
    std::string access_pin;
    std::string connected_client;
    std::string connected_client_id;
    std::string status_text;
    uint32_t monitor_count   = 0;
    uint32_t video_port      = 48010;
    uint32_t input_port      = 48011;
    uint64_t frames_encoded  = 0;
    uint64_t bytes_sent      = 0;
    uint64_t mic_pkts        = 0;
    uint64_t gamepad_pkts    = 0;
};

inline void InitNullDacl(SECURITY_ATTRIBUTES& sa, SECURITY_DESCRIPTOR& sd) {
    InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
    SetSecurityDescriptorDacl(&sd, TRUE, nullptr, FALSE);
    sa.nLength = sizeof(SECURITY_ATTRIBUTES);
    sa.lpSecurityDescriptor = &sd;
    sa.bInheritHandle = FALSE;
}

inline HANDLE OpenOrCreateSharedEvent(const char* name, BOOL manual_reset, BOOL initial_state) {
    SECURITY_ATTRIBUTES sa = {};
    SECURITY_DESCRIPTOR sd = {};
    InitNullDacl(sa, sd);
    HANDLE h = CreateEventA(&sa, manual_reset, initial_state, name);
    if (!h) {
        h = OpenEventA(EVENT_ALL_ACCESS | SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, name);
    }
    return h;
}

inline HKEY OpenSharedHostRegKey(REGSAM sam = KEY_READ | KEY_WRITE) {
    SECURITY_ATTRIBUTES sa = {};
    SECURITY_DESCRIPTOR sd = {};
    InitNullDacl(sa, sd);

    HKEY hKey = nullptr;
    if (RegCreateKeyExA(HKEY_LOCAL_MACHINE, kHostSharedRegPath, 0, nullptr,
                        REG_OPTION_NON_VOLATILE, sam, &sa, &hKey, nullptr) == ERROR_SUCCESS) {
        if (sam & WRITE_DAC) {
            RegSetKeySecurity(hKey, DACL_SECURITY_INFORMATION, &sd);
        }
        return hKey;
    }
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, kHostSharedRegPath, 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        return hKey;
    }
    return nullptr;
}

inline std::string SanitizeHistoryField(std::string s) {
    s.erase(std::remove_if(s.begin(), s.end(), [](unsigned char c) {
        return c == '\r' || c == '\n' || c == '|';
    }), s.end());
    return s;
}

inline std::string NormalizeClientHistoryKey(const std::string& client_name, const std::string& client_ip) {
    std::string raw = !client_name.empty() ? client_name : client_ip;
    std::string key;
    key.reserve(raw.size());
    for (unsigned char c : raw) {
        if (std::isalnum(c) || c == '.' || c == '-' || c == '_') {
            key.push_back(static_cast<char>(std::tolower(c)));
        }
    }
    return key.empty() ? "unknown_client" : key;
}

inline std::string FormatEpochTimestamp(int64_t epoch_sec) {
    std::time_t tt = static_cast<std::time_t>(epoch_sec);
    std::tm tm_buf = {};
    if (localtime_s(&tm_buf, &tt) != 0) {
        return "Unknown";
    }
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
                  tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
                  tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec);
    return std::string(buf);
}

inline std::string GetDefaultHostHistoryPath() {
    char prog_data[MAX_PATH] = {};
    std::string base = "C:\\ProgramData";
    if (GetEnvironmentVariableA("ProgramData", prog_data, sizeof(prog_data)) > 0) {
        base = prog_data;
    }
    std::string dir = base + "\\Omni_RD";
    CreateDirectoryA(dir.c_str(), nullptr);
    return dir + "\\host_client_history.ini";
}

inline std::vector<HostClientHistoryEntry> LoadHostClientHistory(const std::string& path = GetDefaultHostHistoryPath()) {
    std::vector<HostClientHistoryEntry> out;
    std::ifstream in(path);
    if (!in.is_open()) return out;

    HostClientHistoryEntry cur;
    bool in_entry = false;
    std::string line;
    auto flush_entry = [&]() {
        if (!in_entry) return;
        if (cur.client_key.empty()) {
            cur.client_key = NormalizeClientHistoryKey(cur.client_name, cur.client_ip);
        }
        if (!cur.client_name.empty() || !cur.client_ip.empty()) {
            out.push_back(cur);
        }
        cur = HostClientHistoryEntry{};
        in_entry = false;
    };

    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line.front() == '[' && line.back() == ']') {
            flush_entry();
            std::string sec = line.substr(1, line.size() - 2);
            if (sec.rfind("Client.", 0) == 0) {
                cur = HostClientHistoryEntry{};
                cur.client_key = sec.substr(7);
                in_entry = true;
            }
            continue;
        }
        if (!in_entry) continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);
        if (k == "name") cur.client_name = v;
        else if (k == "ip") cur.client_ip = v;
        else if (k == "info") cur.client_info = v;
        else if (k == "type") cur.connection_type = v;
        else if (k == "last_str") cur.last_connected_str = v;
        else if (k == "last_epoch") cur.last_connected_epoch = _strtoi64(v.c_str(), nullptr, 10);
        else if (k == "count") cur.session_count = static_cast<uint32_t>(std::max<long>(1, std::strtol(v.c_str(), nullptr, 10)));
    }
    flush_entry();

    std::sort(out.begin(), out.end(), [](const HostClientHistoryEntry& a, const HostClientHistoryEntry& b) {
        return a.last_connected_epoch > b.last_connected_epoch;
    });
    return out;
}

inline bool SaveHostClientHistory(const std::vector<HostClientHistoryEntry>& entries,
                                  const std::string& path = GetDefaultHostHistoryPath()) {
    size_t slash = path.find_last_of("\\/");
    if (slash != std::string::npos) {
        CreateDirectoryA(path.substr(0, slash).c_str(), nullptr);
    }

    std::ofstream out(path, std::ios::trunc);
    if (!out.is_open()) return false;
    out << "# Omni_RD Host Unique Client Connection History\n";
    for (const auto& e : entries) {
        std::string key = e.client_key.empty() ? NormalizeClientHistoryKey(e.client_name, e.client_ip) : e.client_key;
        out << "\n[Client." << SanitizeHistoryField(key) << "]\n";
        out << "name=" << SanitizeHistoryField(e.client_name) << "\n";
        out << "ip=" << SanitizeHistoryField(e.client_ip) << "\n";
        out << "info=" << SanitizeHistoryField(e.client_info) << "\n";
        out << "type=" << SanitizeHistoryField(e.connection_type) << "\n";
        out << "last_str=" << SanitizeHistoryField(e.last_connected_str) << "\n";
        out << "last_epoch=" << e.last_connected_epoch << "\n";
        out << "count=" << e.session_count << "\n";
    }
    out.flush();
    return true;
}

inline void UpsertClientHistoryEntry(std::vector<HostClientHistoryEntry>& entries,
                                     const HostClientHistoryEntry& raw_incoming) {
    HostClientHistoryEntry incoming = raw_incoming;
    incoming.client_name = SanitizeHistoryField(incoming.client_name);
    incoming.client_ip   = SanitizeHistoryField(incoming.client_ip);
    incoming.client_info = SanitizeHistoryField(incoming.client_info);
    incoming.connection_type = SanitizeHistoryField(incoming.connection_type);
    if (incoming.client_key.empty()) {
        incoming.client_key = NormalizeClientHistoryKey(incoming.client_name, incoming.client_ip);
    }
    if (incoming.last_connected_epoch <= 0) {
        incoming.last_connected_epoch = static_cast<int64_t>(std::time(nullptr));
    }
    if (incoming.last_connected_str.empty()) {
        incoming.last_connected_str = FormatEpochTimestamp(incoming.last_connected_epoch);
    }
    if (incoming.client_name.empty()) {
        incoming.client_name = !incoming.client_ip.empty() ? incoming.client_ip : "Unknown Client";
    }

    bool matched = false;
    for (auto& existing : entries) {
        if (_stricmp(existing.client_key.c_str(), incoming.client_key.c_str()) == 0 ||
            (!incoming.client_ip.empty() && existing.client_name == existing.client_ip &&
             _stricmp(existing.client_ip.c_str(), incoming.client_ip.c_str()) == 0)) {
            existing.client_key           = incoming.client_key;
            existing.client_name          = incoming.client_name;
            existing.client_ip            = incoming.client_ip;
            existing.client_info          = incoming.client_info;
            existing.connection_type      = incoming.connection_type;
            existing.last_connected_str   = incoming.last_connected_str;
            existing.last_connected_epoch = incoming.last_connected_epoch;
            existing.session_count        = std::max<uint32_t>(1, existing.session_count + 1);
            matched = true;
            break;
        }
    }
    if (!matched) {
        incoming.session_count = std::max<uint32_t>(1, incoming.session_count);
        entries.push_back(incoming);
    }

    std::sort(entries.begin(), entries.end(), [](const HostClientHistoryEntry& a, const HostClientHistoryEntry& b) {
        return a.last_connected_epoch > b.last_connected_epoch;
    });
    if (entries.size() > 200) {
        entries.resize(200);
    }
}

inline void RecordClientConnectionToHistory(const std::string& client_hostname,
                                            const std::string& client_ip,
                                            const std::string& client_user,
                                            const std::string& client_version,
                                            uint8_t monitors,
                                            const std::string& connection_type,
                                            const std::string& path = GetDefaultHostHistoryPath()) {
    auto entries = LoadHostClientHistory(path);
    HostClientHistoryEntry e;
    e.client_name = !client_hostname.empty() ? client_hostname : client_ip;
    e.client_ip   = client_ip;
    e.client_key  = NormalizeClientHistoryKey(client_hostname, client_ip);

    std::string info = client_ip;
    if (!client_user.empty()) {
        info += " | User: " + client_user;
    }
    info += " | " + std::to_string(std::max<uint8_t>(1, monitors)) + " Mon";
    if (!client_version.empty()) {
        info += " | v" + client_version;
    }
    e.client_info        = info;
    e.connection_type    = connection_type;
    e.last_connected_epoch = static_cast<int64_t>(std::time(nullptr));
    e.last_connected_str = FormatEpochTimestamp(e.last_connected_epoch);
    UpsertClientHistoryEntry(entries, e);
    SaveHostClientHistory(entries, path);
}

inline bool ClearHostClientHistory(const std::string& path = GetDefaultHostHistoryPath()) {
    std::vector<HostClientHistoryEntry> empty;
    return SaveHostClientHistory(empty, path);
}

inline void WriteHostRuntimeSnapshot(const HostRuntimeSnapshot& s) {
    HKEY hKey = OpenSharedHostRegKey(KEY_READ | KEY_WRITE);
    if (!hKey) return;

    auto set_str = [&](const char* name, const std::string& val) {
        RegSetValueExA(hKey, name, 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(val.c_str()),
                       static_cast<DWORD>(val.size() + 1));
    };
    auto set_dw = [&](const char* name, DWORD val) {
        RegSetValueExA(hKey, name, 0, REG_DWORD,
                       reinterpret_cast<const BYTE*>(&val), sizeof(DWORD));
    };
    auto set_qw = [&](const char* name, uint64_t val) {
        RegSetValueExA(hKey, name, 0, REG_QWORD,
                       reinterpret_cast<const BYTE*>(&val), sizeof(uint64_t));
    };

    set_str("HostName", s.hostname);
    set_str("HostLanIp", s.lan_ip);
    set_str("HostGpuName", s.gpu_name);
    if (!s.access_pin.empty()) set_str("AccessPin", s.access_pin);
    set_str("HostConnectedClient", s.connected_client);
    set_str("HostConnectedClientId", s.connected_client_id);
    set_str("HostStatusText", s.status_text);
    set_dw("HostMonitorCount", s.monitor_count);
    set_dw("HostVideoPort", s.video_port);
    set_dw("HostInputPort", s.input_port);
    set_dw("HostShowConsole", s.show_console ? 1 : 0);
    set_dw("HostVerboseLog", s.verbose_log ? 1 : 0);
    set_qw("HostFramesEncoded", s.frames_encoded);
    set_qw("HostBytesSent", s.bytes_sent);
    set_qw("HostMicPkts", s.mic_pkts);
    set_qw("HostGamepadPkts", s.gamepad_pkts);
    set_dw("HostLastBeatTick", GetTickCount());
    RegCloseKey(hKey);
}

inline HostRuntimeSnapshot ReadHostRuntimeSnapshot() {
    HostRuntimeSnapshot s;

    // 1. Check live Windows Service state
    SC_HANDLE hSCM = OpenSCManagerA(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (hSCM) {
        SC_HANDLE hSvc = OpenServiceA(hSCM, kHostServiceName, SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG);
        if (hSvc) {
            s.service_installed = true;
            SERVICE_STATUS_PROCESS ssp = {};
            DWORD needed = 0;
            if (QueryServiceStatusEx(hSvc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp), &needed)) {
                s.service_running = (ssp.dwCurrentState == SERVICE_RUNNING || ssp.dwCurrentState == SERVICE_START_PENDING);
            }
            needed = 0;
            QueryServiceConfigA(hSvc, nullptr, 0, &needed);
            if (needed > 0) {
                std::vector<uint8_t> buf(needed);
                auto* cfg = reinterpret_cast<QUERY_SERVICE_CONFIGA*>(buf.data());
                if (QueryServiceConfigA(hSvc, cfg, needed, &needed)) {
                    s.startup_enabled = (cfg->dwStartType == SERVICE_AUTO_START);
                }
            }
            CloseServiceHandle(hSvc);
        }
        CloseServiceHandle(hSCM);
    }

    // 2. Check live Host Agent process mutex & manual stop event
    if (HANDLE hMut = OpenMutexA(SYNCHRONIZE, FALSE, kHostAgentMutexName)) {
        s.agent_running = true;
        CloseHandle(hMut);
    }
    if (HANDLE hStop = OpenEventA(SYNCHRONIZE, FALSE, kHostManualStopEventName)) {
        s.manual_stopped = (WaitForSingleObject(hStop, 0) == WAIT_OBJECT_0);
        CloseHandle(hStop);
    }

    // 3. Read shared runtime telemetry from HKLM\SOFTWARE\Omni_RD
    HKEY hKey = OpenSharedHostRegKey(KEY_READ);
    if (hKey) {
        auto get_str = [&](const char* name) -> std::string {
            char buf[256] = {};
            DWORD sz = sizeof(buf);
            DWORD type = 0;
            if (RegQueryValueExA(hKey, name, nullptr, &type, reinterpret_cast<LPBYTE>(buf), &sz) == ERROR_SUCCESS && type == REG_SZ) {
                return std::string(buf);
            }
            return "";
        };
        auto get_dw = [&](const char* name, DWORD def_v = 0) -> DWORD {
            DWORD val = def_v, sz = sizeof(DWORD), type = 0;
            if (RegQueryValueExA(hKey, name, nullptr, &type, reinterpret_cast<LPBYTE>(&val), &sz) == ERROR_SUCCESS && type == REG_DWORD) {
                return val;
            }
            return def_v;
        };
        auto get_qw = [&](const char* name) -> uint64_t {
            uint64_t val = 0;
            DWORD sz = sizeof(uint64_t), type = 0;
            if (RegQueryValueExA(hKey, name, nullptr, &type, reinterpret_cast<LPBYTE>(&val), &sz) == ERROR_SUCCESS && type == REG_QWORD) {
                return val;
            }
            return 0;
        };

        s.hostname            = get_str("HostName");
        s.lan_ip              = get_str("HostLanIp");
        s.gpu_name            = get_str("HostGpuName");
        s.access_pin          = get_str("AccessPin");
        s.connected_client    = get_str("HostConnectedClient");
        s.connected_client_id = get_str("HostConnectedClientId");
        s.status_text         = get_str("HostStatusText");
        s.monitor_count    = get_dw("HostMonitorCount", 0);
        s.video_port       = get_dw("HostVideoPort", 48010);
        s.input_port       = get_dw("HostInputPort", 48011);
        s.show_console     = get_dw("HostShowConsole", 0) != 0;
        s.verbose_log      = get_dw("HostVerboseLog", 0) != 0;
        s.frames_encoded   = get_qw("HostFramesEncoded");
        s.bytes_sent       = get_qw("HostBytesSent");
        s.mic_pkts         = get_qw("HostMicPkts");
        s.gamepad_pkts     = get_qw("HostGamepadPkts");

        DWORD desired_auto = get_dw("HostStartupAutoDesired", 0xFFFFFFFF);
        if (!s.service_installed && desired_auto != 0xFFFFFFFF) {
            s.startup_enabled = (desired_auto != 0);
        }
        RegCloseKey(hKey);
    }

    if (s.hostname.empty()) {
        char comp[MAX_COMPUTERNAME_LENGTH + 1] = {};
        DWORD sz = sizeof(comp);
        if (GetComputerNameA(comp, &sz)) s.hostname = comp;
    }
    return s;
}

inline void WriteHostOptionFlags(bool show_console, bool verbose_log, int startup_auto_desired = -1) {
    HKEY hKey = OpenSharedHostRegKey(KEY_READ | KEY_WRITE);
    if (hKey) {
        DWORD con = show_console ? 1 : 0;
        DWORD vrb = verbose_log ? 1 : 0;
        RegSetValueExA(hKey, "HostShowConsole", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&con), sizeof(DWORD));
        RegSetValueExA(hKey, "HostVerboseLog", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&vrb), sizeof(DWORD));
        if (startup_auto_desired >= 0) {
            DWORD aut = (startup_auto_desired != 0) ? 1 : 0;
            RegSetValueExA(hKey, "HostStartupAutoDesired", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&aut), sizeof(DWORD));
        }
        RegCloseKey(hKey);
    }
    if (HANDLE hEv = OpenOrCreateSharedEvent(kHostRefreshOptsEventName, TRUE, FALSE)) {
        SetEvent(hEv);
        CloseHandle(hEv);
    }
}

inline void SignalHostDisconnectFromUi(const std::string& target_client_id = "*", bool reject_client = false) {
    HKEY hKey = OpenSharedHostRegKey(KEY_READ | KEY_WRITE);
    if (hKey) {
        std::string tid = target_client_id.empty() ? "*" : target_client_id;
        RegSetValueExA(hKey, "HostDisconnectTargetId", 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(tid.c_str()),
                       static_cast<DWORD>(tid.size() + 1));
        DWORD rej = reject_client ? 1 : 0;
        RegSetValueExA(hKey, "HostDisconnectReject", 0, REG_DWORD,
                       reinterpret_cast<const BYTE*>(&rej), sizeof(DWORD));
        RegCloseKey(hKey);
    }
    if (HANDLE hEv = OpenOrCreateSharedEvent(kHostDisconnectEventName, TRUE, FALSE)) {
        SetEvent(hEv);
        CloseHandle(hEv);
    }
}

inline void ConsumeUiDisconnectRequest(std::string& out_target_client_id, bool& out_reject_client) {
    out_target_client_id = "*";
    out_reject_client = false;
    HKEY hKey = OpenSharedHostRegKey(KEY_READ | KEY_WRITE);
    if (!hKey) return;
    char buf[128] = {};
    DWORD sz = sizeof(buf), type = 0;
    if (RegQueryValueExA(hKey, "HostDisconnectTargetId", nullptr, &type, reinterpret_cast<LPBYTE>(buf), &sz) == ERROR_SUCCESS &&
        type == REG_SZ && buf[0] != '\0') {
        out_target_client_id = buf;
    }
    DWORD rej = 0;
    sz = sizeof(DWORD); type = 0;
    if (RegQueryValueExA(hKey, "HostDisconnectReject", nullptr, &type, reinterpret_cast<LPBYTE>(&rej), &sz) == ERROR_SUCCESS &&
        type == REG_DWORD) {
        out_reject_client = (rej != 0);
    }
    RegDeleteValueA(hKey, "HostDisconnectTargetId");
    RegDeleteValueA(hKey, "HostDisconnectReject");
    RegCloseKey(hKey);
}

// Grants BUILTIN\Users START / STOP / QUERY rights on OmniRDHostService when created elevated,
// so the unified Omni_RD app can start/stop hosting without UAC prompts.
inline void GrantUsersControlOnHostService(SC_HANDLE hSvc) {
    if (!hSvc) return;
    DWORD needed = 0;
    QueryServiceObjectSecurity(hSvc, DACL_SECURITY_INFORMATION, nullptr, 0, &needed);
    if (needed == 0) return;
    std::vector<BYTE> sd_buf(needed);
    auto* pOldSd = reinterpret_cast<PSECURITY_DESCRIPTOR>(sd_buf.data());
    if (!QueryServiceObjectSecurity(hSvc, DACL_SECURITY_INFORMATION, pOldSd, needed, &needed)) {
        return;
    }

    BOOL dacl_present = FALSE, dacl_defaulted = FALSE;
    PACL pOldDacl = nullptr;
    if (!GetSecurityDescriptorDacl(pOldSd, &dacl_present, &pOldDacl, &dacl_defaulted)) {
        return;
    }

    SID_IDENTIFIER_AUTHORITY nt_auth = SECURITY_NT_AUTHORITY;
    PSID pUsersSid = nullptr;
    if (!AllocateAndInitializeSid(&nt_auth, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_USERS,
                                  0, 0, 0, 0, 0, 0, &pUsersSid)) {
        return;
    }

    EXPLICIT_ACCESSA ea = {};
    ea.grfAccessPermissions = SERVICE_QUERY_CONFIG | SERVICE_QUERY_STATUS | SERVICE_ENUMERATE_DEPENDENTS |
                              SERVICE_START | SERVICE_STOP | SERVICE_INTERROGATE | READ_CONTROL;
    ea.grfAccessMode = GRANT_ACCESS;
    ea.grfInheritance = NO_INHERITANCE;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_GROUP;
    ea.Trustee.ptstrName = reinterpret_cast<LPSTR>(pUsersSid);

    PACL pNewDacl = nullptr;
    if (SetEntriesInAclA(1, &ea, pOldDacl, &pNewDacl) == ERROR_SUCCESS && pNewDacl) {
        SECURITY_DESCRIPTOR new_sd = {};
        InitializeSecurityDescriptor(&new_sd, SECURITY_DESCRIPTOR_REVISION);
        if (SetSecurityDescriptorDacl(&new_sd, TRUE, pNewDacl, FALSE)) {
            SetServiceObjectSecurity(hSvc, DACL_SECURITY_INFORMATION, &new_sd);
        }
        LocalFree(pNewDacl);
    }
    FreeSid(pUsersSid);
}

inline bool StartHostEngineFromUi() {
    if (HANDLE hStop = OpenOrCreateSharedEvent(kHostManualStopEventName, TRUE, FALSE)) {
        ResetEvent(hStop);
        CloseHandle(hStop);
    }

    // 1. Prefer starting the native SYSTEM service if installed
    SC_HANDLE hSCM = OpenSCManagerA(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (hSCM) {
        SC_HANDLE hSvc = OpenServiceA(hSCM, kHostServiceName, SERVICE_START | SERVICE_QUERY_STATUS);
        if (hSvc) {
            SERVICE_STATUS_PROCESS ssp = {};
            DWORD needed = 0;
            bool ok = false;
            if (QueryServiceStatusEx(hSvc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp), &needed)) {
                if (ssp.dwCurrentState == SERVICE_RUNNING || ssp.dwCurrentState == SERVICE_START_PENDING) {
                    ok = true;
                } else {
                    ok = (StartServiceA(hSvc, 0, nullptr) != 0);
                }
            }
            CloseServiceHandle(hSvc);
            CloseServiceHandle(hSCM);
            if (ok) return true;
        } else {
            CloseServiceHandle(hSCM);
        }
    }

    // 2. Fallback: launch omni_host.exe --agent --tray alongside this executable
    char exe_dir[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exe_dir, MAX_PATH);
    if (char* sl = std::strrchr(exe_dir, '\\')) *sl = '\0';
    std::string host_exe = std::string(exe_dir) + "\\omni_host.exe";
    if (GetFileAttributesA(host_exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    STARTUPINFOA si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    std::string cmd = "\"" + host_exe + "\" --agent --tray";
    std::vector<char> mut(cmd.begin(), cmd.end());
    mut.push_back('\0');
    if (CreateProcessA(nullptr, mut.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, exe_dir, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
    }
    return false;
}

inline bool StopHostEngineFromUi() {
    if (HANDLE hStop = OpenOrCreateSharedEvent(kHostManualStopEventName, TRUE, FALSE)) {
        SetEvent(hStop);
        CloseHandle(hStop);
    }
    SC_HANDLE hSCM = OpenSCManagerA(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (hSCM) {
        SC_HANDLE hSvc = OpenServiceA(hSCM, kHostServiceName, SERVICE_STOP | SERVICE_QUERY_STATUS);
        if (hSvc) {
            SERVICE_STATUS ss = {};
            bool ok = (ControlService(hSvc, SERVICE_CONTROL_STOP, &ss) != 0);
            CloseServiceHandle(hSvc);
            CloseServiceHandle(hSCM);
            if (ok) return true;
        } else {
            CloseServiceHandle(hSCM);
        }
    }
    // Also ask any standalone --agent process cleanly via GracefulExit event
    if (HANDLE hExit = OpenOrCreateSharedEvent("Global\\OmniRD_Host_GracefulExit_Event", TRUE, FALSE)) {
        SetEvent(hExit);
        CloseHandle(hExit);
    }
    return true;
}

inline bool IsSelfHostBeacon(const std::string& beacon_hostname,
                             const std::string& beacon_ip,
                             const std::string& local_hostname,
                             const std::vector<std::string>& local_ips) {
    if (!local_hostname.empty() && !beacon_hostname.empty() &&
        _stricmp(beacon_hostname.c_str(), local_hostname.c_str()) == 0) {
        return true;
    }
    if (!beacon_ip.empty()) {
        if (beacon_ip == "127.0.0.1" || beacon_ip == "0.0.0.0") {
            return true;
        }
        for (const auto& ip : local_ips) {
            if (!ip.empty() && _stricmp(beacon_ip.c_str(), ip.c_str()) == 0) {
                return true;
            }
        }
    }
    return false;
}

} // namespace omni::common
