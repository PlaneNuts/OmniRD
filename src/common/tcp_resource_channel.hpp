#pragma once

// Multiplexed TCP (port 48013) RDP Local Resources channel for Omni_RD:
//   - Channel 1 (Drives)   : Host WebDAV loopback (127.0.0.1:48085) <-> Client sandboxed filesystem
//   - Channel 2 (Printers) : Host TCP/IP PDF spool (127.0.0.1:49100) <-> Client silent PDF print
//   - Channel 3 (Ports)    : Host named pipe (\\.\pipe\OmniRD_COMx) <-> Client COM serial ports
//   - Channel 4 (Location) : Client Geolocator coordinates pushed to Host on session connect

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winnetwk.h>
#include <winspool.h>
#include <wtsapi32.h>
#include <shellapi.h>
#include <setupapi.h>
#include <devguid.h>
#include <roapi.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "protocol.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "mpr.lib")
#pragma comment(lib, "winspool.lib")
#pragma comment(lib, "wtsapi32.lib")
#pragma comment(lib, "setupapi.lib")

namespace omni::common {

constexpr uint32_t kSrdpMagic             = 0x53524450u; // 'SRDP'
constexpr uint16_t kDefaultWebDavPort     = 48085;
constexpr uint16_t kDefaultSpoolTcpPort   = 49100;
constexpr uint32_t kSrdpMaxPayloadBytes   = 16u * 1024u * 1024u;

enum SrdpChannel : uint8_t {
    SRDP_CH_DRIVES   = 1,
    SRDP_CH_PRINTERS = 2,
    SRDP_CH_PORTS    = 3,
    SRDP_CH_LOCATION = 4,
    SRDP_CH_CONTROL  = 5
};

enum SrdpDriveMsg : uint8_t {
    DRV_MSG_LIST_DRIVES_REQ  = 1,
    DRV_MSG_LIST_DRIVES_RESP = 2,
    DRV_MSG_STAT_LIST_REQ    = 3,
    DRV_MSG_STAT_LIST_RESP   = 4,
    DRV_MSG_READ_REQ         = 5,
    DRV_MSG_READ_RESP        = 6,
    DRV_MSG_WRITE_REQ        = 7,
    DRV_MSG_WRITE_RESP       = 8,
    DRV_MSG_MKCOL_REQ        = 9,
    DRV_MSG_MKCOL_RESP       = 10,
    DRV_MSG_DELETE_REQ       = 11,
    DRV_MSG_DELETE_RESP      = 12,
    DRV_MSG_MOVE_REQ         = 13,
    DRV_MSG_MOVE_RESP        = 14
};

enum SrdpPrinterMsg : uint8_t {
    PRT_MSG_JOB_START = 1,
    PRT_MSG_JOB_CHUNK = 2,
    PRT_MSG_JOB_END   = 3,
    PRT_MSG_CAPS      = 4
};

enum SrdpPortMsg : uint8_t {
    COM_MSG_OPEN  = 1,
    COM_MSG_DATA  = 2,
    COM_MSG_CLOSE = 3
};

enum SrdpLocationMsg : uint8_t {
    LOC_MSG_UPDATE = 1
};

enum SrdpControlMsg : uint8_t {
    CTRL_MSG_SESSION_CAPS = 1
};

#pragma pack(push, 1)
struct SrdpFrameHeader {
    uint32_t magic;
    uint8_t  channel;
    uint8_t  msg_type;
    uint16_t reserved;
    uint32_t stream_id;
    uint32_t payload_len;
};
#pragma pack(pop)

// ---------------------------------------------------------------------------
// Path / Drive Sandboxing & Enumeration Utilities
// ---------------------------------------------------------------------------

inline std::vector<char> ParseAllowedDrivesSpec(const std::string& spec) {
    std::vector<char> result;
    DWORD mask = GetLogicalDrives();
    std::string trimmed = spec;
    trimmed.erase(std::remove_if(trimmed.begin(), trimmed.end(),
                                 [](unsigned char c) { return std::isspace(c) != 0; }),
                  trimmed.end());

    bool wildcard = (trimmed.empty() || trimmed == "*");
    std::vector<char> requested;
    if (!wildcard) {
        for (size_t i = 0; i < trimmed.size(); ++i) {
            char c = static_cast<char>(std::toupper(static_cast<unsigned char>(trimmed[i])));
            if (c >= 'A' && c <= 'Z') {
                if (std::find(requested.begin(), requested.end(), c) == requested.end()) {
                    requested.push_back(c);
                }
            }
        }
    }

    for (char letter = 'A'; letter <= 'Z'; ++letter) {
        if ((mask & (1u << (letter - 'A'))) == 0) continue;
        char root[4] = { letter, ':', '\\', '\0' };
        UINT dtype = GetDriveTypeA(root);
        if (wildcard) {
            if (dtype == DRIVE_FIXED) result.push_back(letter);
        } else {
            if (std::find(requested.begin(), requested.end(), letter) != requested.end() &&
                (dtype == DRIVE_FIXED || dtype == DRIVE_REMOVABLE || dtype == DRIVE_REMOTE)) {
                result.push_back(letter);
            }
        }
    }
    return result;
}

inline std::string UrlDecodeUtf8(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() &&
            std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            unsigned int val = 0;
            sscanf_s(s.c_str() + i + 1, "%2x", &val);
            out.push_back(static_cast<char>(val));
            i += 2;
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

// Validates and maps a WebDAV URI path (e.g. "/DavWWWRoot/Drive_C/Users/test.txt"
// or "/C/Users/test.txt") to an exact Windows path on an allowlisted drive.
// Sets is_root_list=true for "/" or "/DavWWWRoot" (so WebDAV lists virtual Drive_<X> folders).
// Rejects traversal (".."), colons, NUL bytes, backslashes inside segments, or disallowed drives.
inline bool SanitizeClientDrivePath(const std::string& raw_uri,
                                    const std::string& shared_drives_spec,
                                    std::string& out_windows_path,
                                    bool* out_is_root_list = nullptr) {
    out_windows_path.clear();
    if (out_is_root_list) *out_is_root_list = false;

    std::string uri = raw_uri;
    size_t qpos = uri.find('?');
    if (qpos != std::string::npos) uri.resize(qpos);
    // Strip scheme://host if a full URL was passed in Destination header
    size_t scheme_pos = uri.find("://");
    if (scheme_pos != std::string::npos) {
        size_t slash = uri.find('/', scheme_pos + 3);
        uri = (slash == std::string::npos) ? "/" : uri.substr(slash);
    }

    uri = UrlDecodeUtf8(uri);
    for (char ch : uri) {
        if (ch == '\0' || static_cast<unsigned char>(ch) < 0x20 || ch == ':') {
            return false;
        }
    }
    std::replace(uri.begin(), uri.end(), '\\', '/');

    std::vector<std::string> parts;
    std::stringstream ss(uri);
    std::string seg;
    while (std::getline(ss, seg, '/')) {
        if (seg.empty() || seg == ".") continue;
        if (seg == "..") return false;
        if (seg.find(':') != std::string::npos) return false;
        parts.push_back(seg);
    }

    if (!parts.empty() && _stricmp(parts[0].c_str(), "DavWWWRoot") == 0) {
        parts.erase(parts.begin());
    }

    if (parts.empty()) {
        if (out_is_root_list) *out_is_root_list = true;
        return true;
    }

    char drive_letter = '\0';
    const std::string& head = parts[0];
    if (head.size() == 1 && std::isalpha(static_cast<unsigned char>(head[0]))) {
        drive_letter = static_cast<char>(std::toupper(static_cast<unsigned char>(head[0])));
    } else if (head.size() == 7 && _strnicmp(head.c_str(), "Drive_", 6) == 0 &&
               std::isalpha(static_cast<unsigned char>(head[6]))) {
        drive_letter = static_cast<char>(std::toupper(static_cast<unsigned char>(head[6])));
    } else {
        return false;
    }

    std::vector<char> allowed = ParseAllowedDrivesSpec(shared_drives_spec);
    if (std::find(allowed.begin(), allowed.end(), drive_letter) == allowed.end()) {
        return false;
    }

    out_windows_path = std::string(1, drive_letter) + ":\\";
    for (size_t i = 1; i < parts.size(); ++i) {
        if (parts[i].find_first_of("<>\"|?*") != std::string::npos) return false;
        if (i > 1) out_windows_path.push_back('\\');
        out_windows_path += parts[i];
    }
    return true;
}

struct LocalDriveInfo {
    char        letter = 'C';
    std::string label;
    uint64_t    total_bytes = 0;
    uint64_t    free_bytes = 0;
};

inline std::vector<LocalDriveInfo> EnumerateLocalFixedDrives() {
    std::vector<LocalDriveInfo> out;
    for (char c : ParseAllowedDrivesSpec("*")) {
        char root[4] = { c, ':', '\\', '\0' };
        char vol_name[128] = { 0 };
        GetVolumeInformationA(root, vol_name, sizeof(vol_name), nullptr, nullptr, nullptr, nullptr, 0);
        ULARGE_INTEGER avail{}, total{};
        GetDiskFreeSpaceExA(root, &avail, &total, nullptr);
        LocalDriveInfo info;
        info.letter = c;
        info.label = vol_name[0] ? std::string(vol_name) : "Local Disk";
        info.total_bytes = total.QuadPart;
        info.free_bytes = avail.QuadPart;
        out.push_back(info);
    }
    return out;
}

inline std::vector<std::string> EnumerateLocalComPorts() {
    std::vector<std::string> ports;
    std::vector<char> buf(65536, 0);
    DWORD len = QueryDosDeviceA(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (len == 0) return ports;
    const char* p = buf.data();
    while (*p) {
        if (_strnicmp(p, "COM", 3) == 0 && std::isdigit(static_cast<unsigned char>(p[3]))) {
            ports.emplace_back(p);
        }
        p += strlen(p) + 1;
    }
    std::sort(ports.begin(), ports.end(), [](const std::string& a, const std::string& b) {
        int na = std::atoi(a.c_str() + 3);
        int nb = std::atoi(b.c_str() + 3);
        return na < nb;
    });
    return ports;
}

inline std::vector<std::string> EnumerateLocalPrinters() {
    std::vector<std::string> printers;
    DWORD needed = 0, returned = 0;
    EnumPrintersW(PRINTER_ENUM_LOCAL | PRINTER_ENUM_CONNECTIONS, nullptr, 4, nullptr, 0, &needed, &returned);
    if (needed == 0) return printers;
    std::vector<uint8_t> buf(needed);
    if (!EnumPrintersW(PRINTER_ENUM_LOCAL | PRINTER_ENUM_CONNECTIONS, nullptr, 4, buf.data(), needed, &needed, &returned)) {
        return printers;
    }
    auto* info = reinterpret_cast<PRINTER_INFO_4W*>(buf.data());
    for (DWORD i = 0; i < returned; ++i) {
        if (!info[i].pPrinterName) continue;
        int n = WideCharToMultiByte(CP_UTF8, 0, info[i].pPrinterName, -1, nullptr, 0, nullptr, nullptr);
        if (n > 1) {
            std::string u8(static_cast<size_t>(n - 1), '\0');
            WideCharToMultiByte(CP_UTF8, 0, info[i].pPrinterName, -1, u8.data(), n, nullptr, nullptr);
            printers.push_back(u8);
        }
    }
    return printers;
}

inline std::string GetDefaultLocalPrinterUtf8() {
    DWORD len = 0;
    GetDefaultPrinterW(nullptr, &len);
    if (len == 0) return "";
    std::wstring w(len, L'\0');
    if (!GetDefaultPrinterW(w.data(), &len) || len <= 1) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return "";
    std::string u8(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, u8.data(), n, nullptr, nullptr);
    return u8;
}

inline std::vector<std::string> EnumerateLocalSecurityAndPnpDevices() {
    std::vector<std::string> out;
    // Query Smart Card readers + HID/FIDO security keys + PnP devices present
    HDEVINFO hDev = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (hDev != INVALID_HANDLE_VALUE) {
        SP_DEVINFO_DATA did{};
        did.cbSize = sizeof(did);
        for (DWORD idx = 0; SetupDiEnumDeviceInfo(hDev, idx, &did); ++idx) {
            wchar_t desc[256] = { 0 };
            wchar_t cls[128] = { 0 };
            SetupDiGetDeviceRegistryPropertyW(hDev, &did, SPDRP_CLASS, nullptr,
                                              reinterpret_cast<PBYTE>(cls), sizeof(cls), nullptr);
            if (!SetupDiGetDeviceRegistryPropertyW(hDev, &did, SPDRP_FRIENDLYNAME, nullptr,
                                                   reinterpret_cast<PBYTE>(desc), sizeof(desc), nullptr)) {
                SetupDiGetDeviceRegistryPropertyW(hDev, &did, SPDRP_DEVICEDESC, nullptr,
                                                  reinterpret_cast<PBYTE>(desc), sizeof(desc), nullptr);
            }
            if (!desc[0]) continue;
            if (_wcsicmp(cls, L"SmartCardReader") == 0 ||
                _wcsicmp(cls, L"SecurityDevices") == 0 ||
                _wcsicmp(cls, L"Biometric") == 0 ||
                wcsstr(desc, L"YubiKey") != nullptr ||
                wcsstr(desc, L"FIDO") != nullptr ||
                wcsstr(desc, L"Smart Card") != nullptr ||
                wcsstr(desc, L"Reader") != nullptr) {
                int n = WideCharToMultiByte(CP_UTF8, 0, desc, -1, nullptr, 0, nullptr, nullptr);
                if (n > 1) {
                    std::string u8(static_cast<size_t>(n - 1), '\0');
                    WideCharToMultiByte(CP_UTF8, 0, desc, -1, u8.data(), n, nullptr, nullptr);
                    if (std::find(out.begin(), out.end(), u8) == out.end()) {
                        out.push_back(u8);
                    }
                }
            }
        }
        SetupDiDestroyDeviceInfoList(hDev);
    }
    return out;
}

// ---------------------------------------------------------------------------
// Low-level TCP Frame I/O
// ---------------------------------------------------------------------------

inline bool SendAllSocket(SOCKET s, const void* data, size_t len) {
    const char* ptr = static_cast<const char*>(data);
    size_t sent = 0;
    while (sent < len) {
        int n = send(s, ptr + sent, static_cast<int>(len - sent), 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

inline bool RecvAllSocket(SOCKET s, void* data, size_t len) {
    char* ptr = static_cast<char*>(data);
    size_t got = 0;
    while (got < len) {
        int n = recv(s, ptr + got, static_cast<int>(len - got), 0);
        if (n <= 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

inline bool SendSrdpFrame(SOCKET s, std::mutex& send_mtx,
                          uint8_t channel, uint8_t msg_type, uint32_t stream_id,
                          const void* payload, uint32_t payload_len) {
    if (s == INVALID_SOCKET || payload_len > kSrdpMaxPayloadBytes) return false;
    SrdpFrameHeader hdr{};
    hdr.magic       = kSrdpMagic;
    hdr.channel     = channel;
    hdr.msg_type    = msg_type;
    hdr.reserved    = 0;
    hdr.stream_id   = stream_id;
    hdr.payload_len = payload_len;

    std::lock_guard<std::mutex> lk(send_mtx);
    if (!SendAllSocket(s, &hdr, sizeof(hdr))) return false;
    if (payload_len > 0 && payload) {
        if (!SendAllSocket(s, payload, payload_len)) return false;
    }
    return true;
}

inline bool RecvSrdpFrame(SOCKET s, SrdpFrameHeader& out_hdr, std::vector<uint8_t>& out_payload) {
    out_payload.clear();
    if (!RecvAllSocket(s, &out_hdr, sizeof(out_hdr))) return false;
    if (out_hdr.magic != kSrdpMagic || out_hdr.payload_len > kSrdpMaxPayloadBytes) {
        return false;
    }
    if (out_hdr.payload_len > 0) {
        out_payload.resize(out_hdr.payload_len);
        if (!RecvAllSocket(s, out_payload.data(), out_hdr.payload_len)) return false;
    }
    return true;
}

// Binary serialization helpers for SRDP Drives RPC payloads
inline void AppendU32(std::vector<uint8_t>& buf, uint32_t v) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&v);
    buf.insert(buf.end(), p, p + 4);
}
inline void AppendU64(std::vector<uint8_t>& buf, uint64_t v) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&v);
    buf.insert(buf.end(), p, p + 8);
}
inline void AppendStrU16(std::vector<uint8_t>& buf, const std::string& s) {
    uint16_t len = static_cast<uint16_t>(std::min<size_t>(s.size(), 65535));
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&len);
    buf.insert(buf.end(), p, p + 2);
    buf.insert(buf.end(), s.data(), s.data() + len);
}

inline bool ReadU32(const uint8_t* d, size_t n, size_t& off, uint32_t& out) {
    if (off + 4 > n) return false;
    std::memcpy(&out, d + off, 4);
    off += 4;
    return true;
}
inline bool ReadU64(const uint8_t* d, size_t n, size_t& off, uint64_t& out) {
    if (off + 8 > n) return false;
    std::memcpy(&out, d + off, 8);
    off += 8;
    return true;
}
inline bool ReadStrU16(const uint8_t* d, size_t n, size_t& off, std::string& out) {
    if (off + 2 > n) return false;
    uint16_t len = 0;
    std::memcpy(&len, d + off, 2);
    off += 2;
    if (off + len > n) return false;
    out.assign(reinterpret_cast<const char*>(d + off), len);
    off += len;
    return true;
}

struct DavEntryInfo {
    bool        is_dir = false;
    uint64_t    size = 0;
    uint64_t    mtime_ft = 0;
    std::string name;
};

// ---------------------------------------------------------------------------
// Silent PDF Printing on Client (Windows.Data.Pdf / ShellExecuteEx fallback)
// ---------------------------------------------------------------------------

inline bool PrintPdfFileSilentlyWin32(const std::string& pdf_path,
                                      const std::string& target_printer_utf8) {
    if (pdf_path.empty()) return false;
    std::wstring wpath(pdf_path.size() + 1, L'\0');
    int nw = MultiByteToWideChar(CP_UTF8, 0, pdf_path.c_str(), -1, wpath.data(), static_cast<int>(wpath.size()));
    if (nw <= 1) return false;
    wpath.resize(static_cast<size_t>(nw - 1));

    // Use ShellExecuteExW("printto" / "print") asynchronously with SEE_MASK_NOASYNC
    std::wstring wprinter;
    if (!target_printer_utf8.empty()) {
        int np = MultiByteToWideChar(CP_UTF8, 0, target_printer_utf8.c_str(), -1, nullptr, 0);
        if (np > 1) {
            wprinter.resize(static_cast<size_t>(np - 1));
            MultiByteToWideChar(CP_UTF8, 0, target_printer_utf8.c_str(), -1, wprinter.data(), np);
        }
    }

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask  = SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC | SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = wprinter.empty() ? L"print" : L"printto";
    sei.lpFile = wpath.c_str();
    std::wstring quoted_printer = L"\"" + wprinter + L"\"";
    sei.lpParameters = wprinter.empty() ? nullptr : quoted_printer.c_str();
    sei.nShow  = SW_HIDE;

    if (!ShellExecuteExW(&sei)) {
        return false;
    }
    if (sei.hProcess) {
        WaitForSingleObject(sei.hProcess, 15000);
        CloseHandle(sei.hProcess);
    }
    return true;
}

// ---------------------------------------------------------------------------
// Host-side WebDAV Loopback + Standard TCP/IP Virtual Printer + COM Named Pipe
// ---------------------------------------------------------------------------

class TcpResourceHostBridge {
public:
    using LogFn = std::function<void(const std::string&)>;

    TcpResourceHostBridge() = default;
    ~TcpResourceHostBridge() { Stop(); }

    void SetLogger(LogFn fn) {
        std::lock_guard<std::mutex> lk(log_mtx_);
        log_fn_ = std::move(fn);
    }

    // Set allowed client IPv4 address (empty = loopback only for tests / unauthenticated safeguard)
    void SetAuthorizedClientIp(const std::string& ip_str) {
        std::lock_guard<std::mutex> lk(auth_ip_mtx_);
        authorized_client_ip_ = ip_str;
    }

    // Tests can disable OS-level WebClient/Spooler provisioning while still testing loopback TCP RPCs
    void SetAutoProvisionOsResources(bool enable) {
        auto_provision_os_resources_.store(enable);
    }

    bool Start(uint16_t tcp_port = DEFAULT_TCP_RESOURCE_PORT,
               uint16_t webdav_port = kDefaultWebDavPort,
               uint16_t spool_port = kDefaultSpoolTcpPort) {
        if (running_.load()) return true;
        if (!wsa_started_) {
            WSADATA wsa{};
            if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) wsa_started_ = true;
        }
        tcp_port_    = tcp_port;
        webdav_port_ = webdav_port;
        spool_port_  = spool_port;

        listen_sock_ = CreateLoopbackOrAnySocket(tcp_port_, false);
        if (listen_sock_ == INVALID_SOCKET) {
            Log("Failed to bind TCP resource bridge port " + std::to_string(tcp_port_));
            return false;
        }
        webdav_listen_sock_ = CreateLoopbackOrAnySocket(webdav_port_, true);
        spool_listen_sock_  = CreateLoopbackOrAnySocket(spool_port_, true);

        running_.store(true);
        accept_thread_ = std::thread([this]() { AcceptLoop(); });
        if (webdav_listen_sock_ != INVALID_SOCKET) {
            webdav_thread_ = std::thread([this]() { WebDavAcceptLoop(); });
        }
        if (spool_listen_sock_ != INVALID_SOCKET) {
            spool_thread_ = std::thread([this]() { SpoolAcceptLoop(); });
        }
        Log("TCP Resource Bridge listening on port " + std::to_string(tcp_port_) +
            " (WebDAV=" + std::to_string(webdav_port_) +
            ", PrintSpool=" + std::to_string(spool_port_) + ")");
        return true;
    }

    void Stop() {
        running_.store(false);

        UnmapHostDriveAndPrinter();
        CloseAllComPipes();

        CloseSocketSafe(listen_sock_);
        CloseSocketSafe(client_sock_);
        CloseSocketSafe(webdav_listen_sock_);
        CloseSocketSafe(spool_listen_sock_);

        if (accept_thread_.joinable()) accept_thread_.join();
        if (webdav_thread_.joinable()) webdav_thread_.join();
        if (spool_thread_.joinable())  spool_thread_.join();
        for (int w = 0; w < 100 && active_bg_tasks_.load(std::memory_order_acquire) > 0; ++w) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        {
            std::lock_guard<std::mutex> lk(pending_mtx_);
            for (auto& kv : pending_rpc_) {
                kv.second->done = true;
                kv.second->cv.notify_all();
            }
            pending_rpc_.clear();
        }
        if (wsa_started_) {
            WSACleanup();
            wsa_started_ = false;
        }
    }

    bool IsClientConnected() const { return client_connected_.load(); }
    uint16_t GetTcpPort() const { return tcp_port_; }
    uint16_t GetWebDavPort() const { return webdav_port_; }
    uint16_t GetSpoolPort() const { return spool_port_; }
    std::string GetMappedDriveLetter() const {
        std::lock_guard<std::mutex> lk(state_mtx_);
        return mapped_drive_letter_;
    }
    std::string GetLastClientLocation() const {
        std::lock_guard<std::mutex> lk(state_mtx_);
        return last_location_text_;
    }

    // Configures WebDAV drive mapping in Console User Session when drives are enabled,
    // and provisions "Omni_RD (<ClientPrinter>)" pointing to 127.0.0.1:<spool_port_>
    void OnClientResourceSessionActive(bool enable_drives, bool enable_printers,
                                       const std::string& client_printer_name,
                                       const std::vector<std::string>& client_com_ports) {
        if (enable_drives) {
            MapHostWebDavDriveInUserSession();
        }
        if (enable_printers) {
            bool already_provisioned = false;
            {
                std::lock_guard<std::mutex> lk(state_mtx_);
                already_provisioned = !provisioned_printer_name_.empty();
            }
            if (!already_provisioned) {
                ProvisionVirtualPrinter(client_printer_name);
            }
        } else {
            UnmapProvisionedPrinterOnly();
        }
        for (const auto& com : client_com_ports) {
            StartComNamedPipeServer(com);
        }
    }

    void OnClientDisconnected() {
        UnmapHostDriveAndPrinter();
        CloseAllComPipes();
        CloseSocketSafe(client_sock_);
        client_connected_.store(false);
    }

    bool WaitForClientConnection(int timeout_ms) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (running_.load() && std::chrono::steady_clock::now() < deadline) {
            if (client_connected_.load()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return client_connected_.load();
    }

private:
    struct PendingRpc {
        std::mutex mtx;
        std::condition_variable cv;
        bool done = false;
        uint8_t msg_type = 0;
        std::vector<uint8_t> payload;
    };

    struct ComPipeSession {
        std::string port_name;
        HANDLE pipe = INVALID_HANDLE_VALUE;
        std::atomic<bool> active{ true };
        std::thread worker;
    };

    void Log(const std::string& msg) {
        std::lock_guard<std::mutex> lk(log_mtx_);
        if (log_fn_) log_fn_("[TCP-Res] " + msg);
    }

    static void CloseSocketSafe(SOCKET& s) {
        if (s != INVALID_SOCKET) {
            shutdown(s, SD_BOTH);
            closesocket(s);
            s = INVALID_SOCKET;
        }
    }

    static SOCKET CreateLoopbackOrAnySocket(uint16_t port, bool loopback_only) {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return INVALID_SOCKET;
        int opt = 1;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = loopback_only ? htonl(INADDR_LOOPBACK) : htonl(INADDR_ANY);
        if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
            listen(s, 16) == SOCKET_ERROR) {
            closesocket(s);
            return INVALID_SOCKET;
        }
        return s;
    }

    bool IsPeerAuthorized(const sockaddr_in& peer) const {
        char ip_buf[64] = { 0 };
        inet_ntop(AF_INET, &peer.sin_addr, ip_buf, sizeof(ip_buf));
        std::lock_guard<std::mutex> lk(auth_ip_mtx_);
        if (authorized_client_ip_.empty()) {
            return strcmp(ip_buf, "127.0.0.1") == 0;
        }
        return strcmp(ip_buf, authorized_client_ip_.c_str()) == 0 ||
               strcmp(ip_buf, "127.0.0.1") == 0;
    }

    void AcceptLoop() {
        while (running_.load()) {
            sockaddr_in peer{};
            int peer_len = sizeof(peer);
            SOCKET s = accept(listen_sock_, reinterpret_cast<sockaddr*>(&peer), &peer_len);
            if (s == INVALID_SOCKET) break;

            if (!IsPeerAuthorized(peer)) {
                char ip_buf[64] = { 0 };
                inet_ntop(AF_INET, &peer.sin_addr, ip_buf, sizeof(ip_buf));
                Log("Rejected unauthorized TCP resource connection from " + std::string(ip_buf));
                closesocket(s);
                continue;
            }

            int nodelay = 1;
            setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

            {
                std::lock_guard<std::mutex> slk(client_send_mtx_);
                CloseSocketSafe(client_sock_);
                client_sock_ = s;
                client_connected_.store(true);
            }
            Log("Client TCP resource channel connected.");

            RecvLoop(s);

            {
                std::lock_guard<std::mutex> slk(client_send_mtx_);
                client_connected_.store(false);
                if (client_sock_ == s) {
                    CloseSocketSafe(client_sock_);
                }
            }
            Log("Client TCP resource channel disconnected.");
        }
    }

    void RecvLoop(SOCKET s) {
        SrdpFrameHeader hdr{};
        std::vector<uint8_t> payload;
        while (running_.load() && RecvSrdpFrame(s, hdr, payload)) {
            if (hdr.channel == SRDP_CH_DRIVES && hdr.stream_id != 0) {
                std::lock_guard<std::mutex> lk(pending_mtx_);
                auto it = pending_rpc_.find(hdr.stream_id);
                if (it != pending_rpc_.end()) {
                    std::lock_guard<std::mutex> rlk(it->second->mtx);
                    it->second->msg_type = hdr.msg_type;
                    it->second->payload  = std::move(payload);
                    it->second->done     = true;
                    it->second->cv.notify_all();
                }
            } else if (hdr.channel == SRDP_CH_PORTS && hdr.msg_type == COM_MSG_DATA) {
                size_t off = 0;
                std::string port_name;
                if (ReadStrU16(payload.data(), payload.size(), off, port_name)) {
                    std::lock_guard<std::mutex> lk(com_mtx_);
                    for (auto& cp : com_pipes_) {
                        if (cp->port_name == port_name && cp->pipe != INVALID_HANDLE_VALUE) {
                            DWORD written = 0;
                            if (off < payload.size()) {
                                WriteFile(cp->pipe, payload.data() + off,
                                          static_cast<DWORD>(payload.size() - off), &written, nullptr);
                            }
                        }
                    }
                }
            } else if (hdr.channel == SRDP_CH_LOCATION && hdr.msg_type == LOC_MSG_UPDATE) {
                std::string loc(payload.begin(), payload.end());
                {
                    std::lock_guard<std::mutex> lk(state_mtx_);
                    last_location_text_ = loc;
                }
                Log("Client Location update: " + loc);
            } else if (hdr.channel == SRDP_CH_CONTROL && hdr.msg_type == CTRL_MSG_SESSION_CAPS) {
                size_t off = 0;
                uint32_t drv_en = 0, prt_en = 0, port_cnt = 0;
                std::string printer_name;
                std::vector<std::string> com_ports;
                if (ReadU32(payload.data(), payload.size(), off, drv_en) &&
                    ReadU32(payload.data(), payload.size(), off, prt_en) &&
                    ReadStrU16(payload.data(), payload.size(), off, printer_name) &&
                    ReadU32(payload.data(), payload.size(), off, port_cnt)) {
                    for (uint32_t i = 0; i < port_cnt && i < 32; ++i) {
                        std::string cn;
                        if (ReadStrU16(payload.data(), payload.size(), off, cn)) {
                            com_ports.push_back(cn);
                        }
                    }
                    Log("Received Client Resource Caps: drives=" + std::to_string(drv_en) +
                        " printers=" + std::to_string(prt_en) +
                        " com_ports=" + std::to_string(com_ports.size()));
                    if (auto_provision_os_resources_.load()) {
                        active_bg_tasks_.fetch_add(1, std::memory_order_acq_rel);
                        std::thread([this, drv_en, prt_en, printer_name, com_ports]() {
                            if (running_.load()) {
                                OnClientResourceSessionActive(drv_en != 0, prt_en != 0, printer_name, com_ports);
                            }
                            active_bg_tasks_.fetch_sub(1, std::memory_order_acq_rel);
                        }).detach();
                    }
                }
            }
        }
    }

    bool CallClientRpc(uint8_t channel, uint8_t req_msg, const std::vector<uint8_t>& req_payload,
                       uint8_t& out_resp_msg, std::vector<uint8_t>& out_resp_payload, int timeout_ms = 5000) {
        SOCKET s = client_sock_;
        if (s == INVALID_SOCKET || !client_connected_.load()) return false;

        uint32_t sid = next_stream_id_.fetch_add(1);
        auto pending = std::make_shared<PendingRpc>();
        {
            std::lock_guard<std::mutex> lk(pending_mtx_);
            pending_rpc_[sid] = pending;
        }

        bool ok = SendSrdpFrame(s, client_send_mtx_, channel, req_msg, sid,
                                req_payload.empty() ? nullptr : req_payload.data(),
                                static_cast<uint32_t>(req_payload.size()));
        if (ok) {
            std::unique_lock<std::mutex> lk(pending->mtx);
            ok = pending->cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                                      [&]() { return pending->done || !running_.load(); });
            if (ok && pending->done) {
                out_resp_msg     = pending->msg_type;
                out_resp_payload = std::move(pending->payload);
            } else {
                ok = false;
            }
        }

        {
            std::lock_guard<std::mutex> lk(pending_mtx_);
            pending_rpc_.erase(sid);
        }
        return ok;
    }

    // -----------------------------------------------------------------------
    // Loopback HTTP/1.1 WebDAV Server (127.0.0.1:48085) -> Client Drives
    // -----------------------------------------------------------------------
    void WebDavAcceptLoop() {
        while (running_.load()) {
            SOCKET s = accept(webdav_listen_sock_, nullptr, nullptr);
            if (s == INVALID_SOCKET) break;
            std::thread([this, s]() {
                HandleWebDavConnection(s);
                closesocket(s);
            }).detach();
        }
    }

    static std::string EscapeXml(const std::string& in) {
        std::string out;
        out.reserve(in.size() + 8);
        for (char c : in) {
            switch (c) {
                case '&':  out += "&amp;"; break;
                case '<':  out += "&lt;"; break;
                case '>':  out += "&gt;"; break;
                case '"':  out += "&quot;"; break;
                case '\'': out += "&apos;"; break;
                default:   out.push_back(c); break;
            }
        }
        return out;
    }

    static std::string FormatHttpDate(uint64_t ft64) {
        FILETIME ft{};
        ft.dwLowDateTime = static_cast<DWORD>(ft64 & 0xFFFFFFFFull);
        ft.dwHighDateTime = static_cast<DWORD>(ft64 >> 32);
        SYSTEMTIME st{};
        if (ft64 == 0 || !FileTimeToSystemTime(&ft, &st)) {
            GetSystemTime(&st);
        }
        static const char* kDays[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
        static const char* kMons[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                       "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
        char buf[64];
        snprintf(buf, sizeof(buf), "%s, %02d %s %04d %02d:%02d:%02d GMT",
                 kDays[st.wDayOfWeek % 7], st.wDay, kMons[(st.wMonth - 1) % 12],
                 st.wYear, st.wHour, st.wMinute, st.wSecond);
        return buf;
    }

    static std::string FormatIso8601(uint64_t ft64) {
        FILETIME ft{};
        ft.dwLowDateTime = static_cast<DWORD>(ft64 & 0xFFFFFFFFull);
        ft.dwHighDateTime = static_cast<DWORD>(ft64 >> 32);
        SYSTEMTIME st{};
        if (ft64 == 0 || !FileTimeToSystemTime(&ft, &st)) {
            GetSystemTime(&st);
        }
        char buf[64];
        snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                 st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        return buf;
    }

    void HandleWebDavConnection(SOCKET s) {
        DWORD tv = 5000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));

        std::string req_buf;
        req_buf.reserve(4096);
        char chunk[4096];
        for (;;) {
            size_t hdr_end = std::string::npos;
            while ((hdr_end = req_buf.find("\r\n\r\n")) == std::string::npos) {
                int n = recv(s, chunk, sizeof(chunk), 0);
                if (n <= 0) return;
                req_buf.append(chunk, static_cast<size_t>(n));
                if (req_buf.size() > 262144) return;
            }

            std::string hdr_text = req_buf.substr(0, hdr_end);
            req_buf.erase(0, hdr_end + 4);

            std::istringstream hss(hdr_text);
            std::string req_line;
            if (!std::getline(hss, req_line)) return;
            if (!req_line.empty() && req_line.back() == '\r') req_line.pop_back();

            std::istringstream rls(req_line);
            std::string method, raw_uri, http_ver;
            rls >> method >> raw_uri >> http_ver;
            if (method.empty() || raw_uri.empty()) return;

            size_t content_len = 0;
            std::string depth_hdr = "1";
            std::string dest_hdr;
            std::string overwrite_hdr = "T";
            bool close_after = false;
            std::string hline;
            while (std::getline(hss, hline)) {
                if (!hline.empty() && hline.back() == '\r') hline.pop_back();
                size_t col = hline.find(':');
                if (col == std::string::npos) continue;
                std::string k = hline.substr(0, col);
                std::string v = hline.substr(col + 1);
                size_t fs = v.find_first_not_of(" \t");
                if (fs != std::string::npos) v = v.substr(fs);
                if (_stricmp(k.c_str(), "Content-Length") == 0) {
                    content_len = static_cast<size_t>(std::strtoull(v.c_str(), nullptr, 10));
                } else if (_stricmp(k.c_str(), "Depth") == 0) {
                    depth_hdr = v;
                } else if (_stricmp(k.c_str(), "Destination") == 0) {
                    dest_hdr = v;
                } else if (_stricmp(k.c_str(), "Overwrite") == 0) {
                    overwrite_hdr = v;
                } else if (_stricmp(k.c_str(), "Connection") == 0 && _stricmp(v.c_str(), "close") == 0) {
                    close_after = true;
                }
            }

            if (content_len > kSrdpMaxPayloadBytes) return;
            std::vector<uint8_t> body;
            body.reserve(content_len);
            if (!req_buf.empty() && content_len > 0) {
                size_t take = std::min(content_len, req_buf.size());
                body.insert(body.end(), req_buf.begin(), req_buf.begin() + take);
                req_buf.erase(0, take);
            }
            while (body.size() < content_len) {
                int n = recv(s, chunk, static_cast<int>(std::min<size_t>(sizeof(chunk), content_len - body.size())), 0);
                if (n <= 0) return;
                body.insert(body.end(), chunk, chunk + n);
            }

            std::string resp;
            if (_stricmp(method.c_str(), "OPTIONS") == 0) {
                resp = "HTTP/1.1 200 OK\r\n"
                       "DAV: 1, 2\r\n"
                       "Allow: OPTIONS, GET, HEAD, PUT, DELETE, MKCOL, MOVE, PROPFIND, LOCK, UNLOCK\r\n"
                       "MS-Author-Via: DAV\r\n"
                       "Content-Length: 0\r\n\r\n";
            } else if (_stricmp(method.c_str(), "LOCK") == 0) {
                std::string xml =
                    "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                    "<D:prop xmlns:D=\"DAV:\"><D:lockdiscovery><D:activelock>"
                    "<D:locktype><D:write/></D:locktype><D:lockscope><D:exclusive/></D:lockscope>"
                    "<D:depth>0</D:depth><D:timeout>Second-3600</D:timeout>"
                    "<D:locktoken><D:href>urn:uuid:omnird-lock-1</D:href></D:locktoken>"
                    "</D:activelock></D:lockdiscovery></D:prop>";
                resp = "HTTP/1.1 200 OK\r\n"
                       "Content-Type: application/xml; charset=utf-8\r\n"
                       "Lock-Token: <urn:uuid:omnird-lock-1>\r\n"
                       "Content-Length: " + std::to_string(xml.size()) + "\r\n\r\n" + xml;
            } else if (_stricmp(method.c_str(), "UNLOCK") == 0 ||
                       _stricmp(method.c_str(), "PROPPATCH") == 0) {
                resp = "HTTP/1.1 204 No Content\r\nContent-Length: 0\r\n\r\n";
            } else if (_stricmp(method.c_str(), "PROPFIND") == 0) {
                uint8_t depth = (depth_hdr == "0") ? 0 : 1;
                std::vector<uint8_t> rpc_req;
                AppendStrU16(rpc_req, raw_uri);
                rpc_req.push_back(depth);
                uint8_t rmsg = 0;
                std::vector<uint8_t> rpay;
                if (!CallClientRpc(SRDP_CH_DRIVES, DRV_MSG_STAT_LIST_REQ, rpc_req, rmsg, rpay)) {
                    resp = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\n\r\n";
                } else {
                    size_t off = 0;
                    uint32_t status = 404, count = 0;
                    ReadU32(rpay.data(), rpay.size(), off, status);
                    if (status != 200) {
                        resp = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n";
                    } else {
                        ReadU32(rpay.data(), rpay.size(), off, count);
                        std::ostringstream xml;
                        xml << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                            << "<D:multistatus xmlns:D=\"DAV:\">\n";
                        std::string base_href = raw_uri;
                        if (base_href.empty()) base_href = "/";
                        for (uint32_t i = 0; i < count; ++i) {
                            uint32_t is_dir = 0;
                            uint64_t sz = 0, mtime = 0;
                            std::string name;
                            if (!ReadU32(rpay.data(), rpay.size(), off, is_dir) ||
                                !ReadU64(rpay.data(), rpay.size(), off, sz) ||
                                !ReadU64(rpay.data(), rpay.size(), off, mtime) ||
                                !ReadStrU16(rpay.data(), rpay.size(), off, name)) {
                                break;
                            }
                            std::string href = (i == 0) ? base_href :
                                (base_href.back() == '/' ? base_href + name : base_href + "/" + name);
                            if (is_dir && !href.empty() && href.back() != '/') href.push_back('/');
                            xml << "<D:response><D:href>" << EscapeXml(href) << "</D:href>"
                                << "<D:propstat><D:prop>"
                                << "<D:displayname>" << EscapeXml(name.empty() ? "DavWWWRoot" : name) << "</D:displayname>"
                                << "<D:getlastmodified>" << FormatHttpDate(mtime) << "</D:getlastmodified>"
                                << "<D:creationdate>" << FormatIso8601(mtime) << "</D:creationdate>";
                            if (is_dir) {
                                xml << "<D:resourcetype><D:collection/></D:resourcetype>";
                            } else {
                                xml << "<D:resourcetype/>"
                                    << "<D:getcontentlength>" << sz << "</D:getcontentlength>"
                                    << "<D:getcontenttype>application/octet-stream</D:getcontenttype>";
                            }
                            xml << "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>\n";
                        }
                        xml << "</D:multistatus>\n";
                        std::string xs = xml.str();
                        resp = "HTTP/1.1 207 Multi-Status\r\n"
                               "Content-Type: application/xml; charset=utf-8\r\n"
                               "Content-Length: " + std::to_string(xs.size()) + "\r\n\r\n" + xs;
                    }
                }
            } else if (_stricmp(method.c_str(), "GET") == 0 || _stricmp(method.c_str(), "HEAD") == 0) {
                std::vector<uint8_t> rpc_req;
                AppendStrU16(rpc_req, raw_uri);
                AppendU64(rpc_req, 0);
                AppendU32(rpc_req, 8u * 1024u * 1024u);
                uint8_t rmsg = 0;
                std::vector<uint8_t> rpay;
                if (!CallClientRpc(SRDP_CH_DRIVES, DRV_MSG_READ_REQ, rpc_req, rmsg, rpay)) {
                    resp = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\n\r\n";
                } else {
                    size_t off = 0;
                    uint32_t status = 404;
                    uint64_t total_sz = 0;
                    ReadU32(rpay.data(), rpay.size(), off, status);
                    ReadU64(rpay.data(), rpay.size(), off, total_sz);
                    if (status != 200) {
                        resp = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n";
                    } else {
                        size_t data_len = rpay.size() > off ? (rpay.size() - off) : 0;
                        std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: " +
                                          std::to_string(data_len) + "\r\n\r\n";
                        if (_stricmp(method.c_str(), "HEAD") == 0) {
                            resp = hdr;
                        } else if (data_len <= 1048576) {
                            resp = hdr;
                            if (data_len > 0) resp.append(reinterpret_cast<const char*>(rpay.data() + off), data_len);
                        } else {
                            SendAllSocket(s, hdr.data(), hdr.size());
                            if (data_len > 0) SendAllSocket(s, rpay.data() + off, data_len);
                            if (close_after) return;
                            continue;
                        }
                    }
                }
            } else if (_stricmp(method.c_str(), "PUT") == 0) {
                std::vector<uint8_t> rpc_req;
                AppendStrU16(rpc_req, raw_uri);
                AppendU64(rpc_req, 0);
                rpc_req.push_back(1); // truncate
                rpc_req.insert(rpc_req.end(), body.begin(), body.end());
                uint8_t rmsg = 0;
                std::vector<uint8_t> rpay;
                uint32_t status = 500;
                if (CallClientRpc(SRDP_CH_DRIVES, DRV_MSG_WRITE_REQ, rpc_req, rmsg, rpay) && rpay.size() >= 4) {
                    size_t off = 0;
                    ReadU32(rpay.data(), rpay.size(), off, status);
                }
                resp = (status == 200 || status == 201) ?
                    "HTTP/1.1 201 Created\r\nContent-Length: 0\r\n\r\n" :
                    "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n";
            } else if (_stricmp(method.c_str(), "MKCOL") == 0) {
                std::vector<uint8_t> rpc_req;
                AppendStrU16(rpc_req, raw_uri);
                uint8_t rmsg = 0;
                std::vector<uint8_t> rpay;
                uint32_t status = 500;
                if (CallClientRpc(SRDP_CH_DRIVES, DRV_MSG_MKCOL_REQ, rpc_req, rmsg, rpay) && rpay.size() >= 4) {
                    size_t off = 0;
                    ReadU32(rpay.data(), rpay.size(), off, status);
                }
                resp = (status == 201) ?
                    "HTTP/1.1 201 Created\r\nContent-Length: 0\r\n\r\n" :
                    "HTTP/1.1 405 Method Not Allowed\r\nContent-Length: 0\r\n\r\n";
            } else if (_stricmp(method.c_str(), "DELETE") == 0) {
                std::vector<uint8_t> rpc_req;
                AppendStrU16(rpc_req, raw_uri);
                uint8_t rmsg = 0;
                std::vector<uint8_t> rpay;
                uint32_t status = 500;
                if (CallClientRpc(SRDP_CH_DRIVES, DRV_MSG_DELETE_REQ, rpc_req, rmsg, rpay) && rpay.size() >= 4) {
                    size_t off = 0;
                    ReadU32(rpay.data(), rpay.size(), off, status);
                }
                resp = (status == 200 || status == 204) ?
                    "HTTP/1.1 204 No Content\r\nContent-Length: 0\r\n\r\n" :
                    "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n";
            } else if (_stricmp(method.c_str(), "MOVE") == 0) {
                std::vector<uint8_t> rpc_req;
                AppendStrU16(rpc_req, raw_uri);
                AppendStrU16(rpc_req, dest_hdr);
                rpc_req.push_back((!overwrite_hdr.empty() && (overwrite_hdr[0] == 'F' || overwrite_hdr[0] == 'f')) ? 0 : 1);
                uint8_t rmsg = 0;
                std::vector<uint8_t> rpay;
                uint32_t status = 500;
                if (CallClientRpc(SRDP_CH_DRIVES, DRV_MSG_MOVE_REQ, rpc_req, rmsg, rpay) && rpay.size() >= 4) {
                    size_t off = 0;
                    ReadU32(rpay.data(), rpay.size(), off, status);
                }
                resp = (status == 201 || status == 204) ?
                    "HTTP/1.1 204 No Content\r\nContent-Length: 0\r\n\r\n" :
                    "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n";
            } else {
                resp = "HTTP/1.1 501 Not Implemented\r\nContent-Length: 0\r\n\r\n";
            }

            if (!SendAllSocket(s, resp.data(), resp.size())) return;
            if (close_after) return;
        }
    }

    // -----------------------------------------------------------------------
    // Host Virtual Printer TCP Spooler Receiver (127.0.0.1:49100 -> SRDP Ch 2)
    // -----------------------------------------------------------------------
    void SpoolAcceptLoop() {
        while (running_.load()) {
            SOCKET s = accept(spool_listen_sock_, nullptr, nullptr);
            if (s == INVALID_SOCKET) break;
            std::thread([this, s]() {
                HandleSpoolConnection(s);
                closesocket(s);
            }).detach();
        }
    }

    void HandleSpoolConnection(SOCKET s) {
        std::vector<uint8_t> buf(65536);
        uint32_t job_id = next_stream_id_.fetch_add(1);
        uint64_t total_bytes = 0;
        bool started = false;

        for (;;) {
            int n = recv(s, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0);
            if (n <= 0) break;
            SOCKET cs = client_sock_;
            if (cs != INVALID_SOCKET && client_connected_.load()) {
                if (!started) {
                    std::vector<uint8_t> jmeta;
                    AppendStrU16(jmeta, "Omni RD Remote Print Job");
                    SendSrdpFrame(cs, client_send_mtx_, SRDP_CH_PRINTERS, PRT_MSG_JOB_START,
                                  job_id, jmeta.data(), static_cast<uint32_t>(jmeta.size()));
                    started = true;
                }
                SendSrdpFrame(cs, client_send_mtx_, SRDP_CH_PRINTERS, PRT_MSG_JOB_CHUNK,
                              job_id, buf.data(), static_cast<uint32_t>(n));
            }
            total_bytes += static_cast<uint64_t>(n);
        }

        if (started) {
            SOCKET cs = client_sock_;
            if (cs != INVALID_SOCKET && client_connected_.load()) {
                SendSrdpFrame(cs, client_send_mtx_, SRDP_CH_PRINTERS, PRT_MSG_JOB_END,
                              job_id, nullptr, 0);
            }
            Log("Forwarded spooled print job #" + std::to_string(job_id) +
                " (" + std::to_string(total_bytes) + " bytes) to Client.");
        }
    }

    // -----------------------------------------------------------------------
    // User-Session WebDAV Drive Letter Mapping + Inbox Print-To-PDF Provisioning
    // -----------------------------------------------------------------------
    void MapHostWebDavDriveInUserSession() {
        // Ensure WebClient service is running (required for Windows WebDAV UNC redirector)
        SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
        if (scm) {
            SC_HANDLE svc = OpenServiceW(scm, L"WebClient", SERVICE_START | SERVICE_QUERY_STATUS);
            if (svc) {
                SERVICE_STATUS st{};
                if (QueryServiceStatus(svc, &st) && st.dwCurrentState != SERVICE_RUNNING) {
                    StartServiceW(svc, 0, nullptr);
                    for (int i = 0; i < 15; ++i) {
                        Sleep(150);
                        if (QueryServiceStatus(svc, &st) && st.dwCurrentState == SERVICE_RUNNING) break;
                    }
                }
                CloseServiceHandle(svc);
            }
            CloseServiceHandle(scm);
        }

        DWORD sess_id = WTSGetActiveConsoleSessionId();
        if (sess_id == 0xFFFFFFFFu) return;
        HANDLE user_tok = nullptr;
        bool impersonating = false;
        if (WTSQueryUserToken(sess_id, &user_tok)) {
            impersonating = (ImpersonateLoggedOnUser(user_tok) != FALSE);
        }

        DWORD used_mask = GetLogicalDrives();
        wchar_t target_letter[4] = L"Z:";
        bool found_slot = false;
        for (char c = 'Z'; c >= 'M'; --c) {
            if ((used_mask & (1u << (c - 'A'))) == 0) {
                target_letter[0] = static_cast<wchar_t>(c);
                found_slot = true;
                break;
            }
        }

        if (found_slot) {
            std::wstring unc = L"\\\\127.0.0.1@" + std::to_wstring(webdav_port_) + L"\\DavWWWRoot";
            NETRESOURCEW nr{};
            nr.dwType = RESOURCETYPE_DISK;
            nr.lpLocalName = target_letter;
            nr.lpRemoteName = unc.data();
            nr.lpProvider = nullptr;

            DWORD err = WNetAddConnection2W(&nr, nullptr, nullptr, 0);
            if (err == NO_ERROR || err == ERROR_ALREADY_ASSIGNED) {
                std::lock_guard<std::mutex> lk(state_mtx_);
                mapped_drive_letter_ = std::string(1, static_cast<char>(target_letter[0])) + ":";
                Log("Mapped Client Drives in Console Session as " + mapped_drive_letter_);
            } else {
                Log("WebDAV drive map returned err=" + std::to_string(err));
            }
        }

        if (impersonating) RevertToSelf();
        if (user_tok) CloseHandle(user_tok);
    }

    void ProvisionVirtualPrinter(const std::string& client_printer_name) {
        std::wstring wport = L"OmniRD_PDF_" + std::to_wstring(spool_port_);
        // Add Standard TCP/IP Port via Print Spooler XcvMonitor
        PRINTER_DEFAULTSW xcv_def{ nullptr, nullptr, SERVER_ACCESS_ADMINISTER };
        HANDLE hXcv = nullptr;
        if (OpenPrinterW(const_cast<LPWSTR>(L",XcvMonitor Standard TCP/IP Port"), &hXcv, &xcv_def)) {
            struct PortDataV1 {
                wchar_t sztPortName[64];
                DWORD dwVersion;
                DWORD dwProtocol;
                DWORD cbSize;
                DWORD dwReserved;
                wchar_t sztHostAddress[49];
                wchar_t sztSNMPCommunity[33];
                DWORD dwDoubleSpool;
                wchar_t sztQueue[33];
                wchar_t sztIPAddress[16];
                BYTE Reserved[540];
                DWORD dwPortNumber;
                DWORD dwSNMPEnabled;
                DWORD dwSNMPDevIndex;
            } pd{};
            wcsncpy_s(pd.sztPortName, wport.c_str(), _TRUNCATE);
            pd.dwVersion = 1;
            pd.dwProtocol = 1; // RAW
            pd.cbSize = sizeof(pd);
            wcsncpy_s(pd.sztHostAddress, L"127.0.0.1", _TRUNCATE);
            wcsncpy_s(pd.sztIPAddress, L"127.0.0.1", _TRUNCATE);
            pd.dwPortNumber = spool_port_;

            DWORD needed = 0, status = 0;
            XcvDataW(hXcv, L"AddPort", reinterpret_cast<PBYTE>(&pd), sizeof(pd),
                     nullptr, 0, &needed, &status);
            ClosePrinter(hXcv);
        }

        std::string pname_u8 = "Omni RD (" +
            (client_printer_name.empty() ? std::string("Default Printer") : client_printer_name) + ")";
        std::wstring wpname(pname_u8.size() + 1, L'\0');
        int nw = MultiByteToWideChar(CP_UTF8, 0, pname_u8.c_str(), -1, wpname.data(), static_cast<int>(wpname.size()));
        if (nw > 1) wpname.resize(static_cast<size_t>(nw - 1));

        PRINTER_INFO_2W pi2{};
        pi2.pPrinterName = wpname.data();
        pi2.pPortName = wport.data();
        pi2.pDriverName = const_cast<LPWSTR>(L"Microsoft Print To PDF");
        pi2.pPrintProcessor = const_cast<LPWSTR>(L"winprint");
        pi2.pDatatype = const_cast<LPWSTR>(L"RAW");
        pi2.Attributes = PRINTER_ATTRIBUTE_LOCAL;

        HANDLE hp = AddPrinterW(nullptr, 2, reinterpret_cast<LPBYTE>(&pi2));
        if (hp) {
            ClosePrinter(hp);
            std::lock_guard<std::mutex> lk(state_mtx_);
            provisioned_printer_name_ = wpname;
            provisioned_port_name_ = wport;
            Log("Provisioned virtual redirected printer: " + pname_u8);
        }
    }

    void UnmapProvisionedPrinterOnly() {
        std::wstring wprinter, wport;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            wprinter = provisioned_printer_name_;
            provisioned_printer_name_.clear();
            wport = provisioned_port_name_;
            provisioned_port_name_.clear();
        }
        if (!wprinter.empty()) {
            PRINTER_DEFAULTSW pd{ nullptr, nullptr, PRINTER_ALL_ACCESS };
            HANDLE hp = nullptr;
            if (OpenPrinterW(wprinter.data(), &hp, &pd)) {
                DeletePrinter(hp);
                ClosePrinter(hp);
            }
        }
        if (!wport.empty()) {
            PRINTER_DEFAULTSW xcv_def{ nullptr, nullptr, SERVER_ACCESS_ADMINISTER };
            HANDLE hXcv = nullptr;
            if (OpenPrinterW(const_cast<LPWSTR>(L",XcvMonitor Standard TCP/IP Port"), &hXcv, &xcv_def)) {
                DWORD needed = 0, status = 0;
                struct { wchar_t sztPortName[64]; DWORD dwVersion; } del_pd{};
                wcsncpy_s(del_pd.sztPortName, wport.c_str(), _TRUNCATE);
                del_pd.dwVersion = 1;
                XcvDataW(hXcv, L"DeletePort", reinterpret_cast<PBYTE>(&del_pd), sizeof(del_pd),
                         nullptr, 0, &needed, &status);
                ClosePrinter(hXcv);
            }
        }
    }

    void UnmapHostDriveAndPrinter() {
        std::string drv;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            drv = mapped_drive_letter_;
            mapped_drive_letter_.clear();
        }

        if (!drv.empty()) {
            DWORD sess_id = WTSGetActiveConsoleSessionId();
            HANDLE user_tok = nullptr;
            bool imp = false;
            if (sess_id != 0xFFFFFFFFu && WTSQueryUserToken(sess_id, &user_tok)) {
                imp = (ImpersonateLoggedOnUser(user_tok) != FALSE);
            }
            wchar_t wdrv[4] = { static_cast<wchar_t>(drv[0]), L':', L'\0', L'\0' };
            WNetCancelConnection2W(wdrv, 0, TRUE);
            if (imp) RevertToSelf();
            if (user_tok) CloseHandle(user_tok);
        }

        UnmapProvisionedPrinterOnly();
    }

    // -----------------------------------------------------------------------
    // COM Port Named-Pipe Bridge (\\.\pipe\OmniRD_COMx)
    // -----------------------------------------------------------------------
    void StartComNamedPipeServer(const std::string& com_name) {
        if (com_name.empty()) return;
        std::string pipe_path = "\\\\.\\pipe\\OmniRD_" + com_name;
        HANDLE hp = CreateNamedPipeA(pipe_path.c_str(),
                                     PIPE_ACCESS_DUPLEX,
                                     PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                                     1, 4096, 4096, 0, nullptr);
        if (hp == INVALID_HANDLE_VALUE) return;

        auto cp = std::make_shared<ComPipeSession>();
        cp->port_name = com_name;
        cp->pipe = hp;
        cp->worker = std::thread([this, cp]() {
            if (ConnectNamedPipe(cp->pipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED) {
                SOCKET cs = client_sock_;
                if (cs != INVALID_SOCKET && client_connected_.load()) {
                    std::vector<uint8_t> op;
                    AppendStrU16(op, cp->port_name);
                    SendSrdpFrame(cs, client_send_mtx_, SRDP_CH_PORTS, COM_MSG_OPEN, 0,
                                  op.data(), static_cast<uint32_t>(op.size()));
                }
                std::vector<uint8_t> buf(4096);
                DWORD read_n = 0;
                while (cp->active.load() && running_.load() &&
                       ReadFile(cp->pipe, buf.data(), static_cast<DWORD>(buf.size()), &read_n, nullptr) &&
                       read_n > 0) {
                    SOCKET s = client_sock_;
                    if (s != INVALID_SOCKET && client_connected_.load()) {
                        std::vector<uint8_t> pkt;
                        AppendStrU16(pkt, cp->port_name);
                        pkt.insert(pkt.end(), buf.data(), buf.data() + read_n);
                        SendSrdpFrame(s, client_send_mtx_, SRDP_CH_PORTS, COM_MSG_DATA, 0,
                                      pkt.data(), static_cast<uint32_t>(pkt.size()));
                    }
                }
                SOCKET s = client_sock_;
                if (s != INVALID_SOCKET && client_connected_.load()) {
                    std::vector<uint8_t> cl;
                    AppendStrU16(cl, cp->port_name);
                    SendSrdpFrame(s, client_send_mtx_, SRDP_CH_PORTS, COM_MSG_CLOSE, 0,
                                  cl.data(), static_cast<uint32_t>(cl.size()));
                }
            }
        });

        std::lock_guard<std::mutex> lk(com_mtx_);
        com_pipes_.push_back(cp);
    }

    void CloseAllComPipes() {
        std::vector<std::shared_ptr<ComPipeSession>> pipes;
        {
            std::lock_guard<std::mutex> lk(com_mtx_);
            pipes.swap(com_pipes_);
        }
        for (auto& cp : pipes) {
            cp->active.store(false);
            if (cp->pipe != INVALID_HANDLE_VALUE) {
                CancelIoEx(cp->pipe, nullptr);
                CloseHandle(cp->pipe);
                cp->pipe = INVALID_HANDLE_VALUE;
            }
            if (cp->worker.joinable()) cp->worker.join();
        }
    }

    std::atomic<bool> running_{ false };
    std::atomic<bool> client_connected_{ false };
    std::atomic<bool> auto_provision_os_resources_{ true };
    std::atomic<int>  active_bg_tasks_{ 0 };
    std::atomic<uint32_t> next_stream_id_{ 1 };
    bool              wsa_started_ = false;

    uint16_t tcp_port_    = DEFAULT_TCP_RESOURCE_PORT;
    uint16_t webdav_port_ = kDefaultWebDavPort;
    uint16_t spool_port_  = kDefaultSpoolTcpPort;

    SOCKET listen_sock_        = INVALID_SOCKET;
    SOCKET client_sock_        = INVALID_SOCKET;
    SOCKET webdav_listen_sock_ = INVALID_SOCKET;
    SOCKET spool_listen_sock_  = INVALID_SOCKET;

    std::mutex client_send_mtx_;
    mutable std::mutex auth_ip_mtx_;
    std::string authorized_client_ip_;

    std::mutex pending_mtx_;
    std::map<uint32_t, std::shared_ptr<PendingRpc>> pending_rpc_;

    mutable std::mutex state_mtx_;
    std::string mapped_drive_letter_;
    std::wstring provisioned_printer_name_;
    std::wstring provisioned_port_name_;
    std::string last_location_text_;

    std::mutex com_mtx_;
    std::vector<std::shared_ptr<ComPipeSession>> com_pipes_;

    std::mutex log_mtx_;
    LogFn log_fn_;

    std::thread accept_thread_;
    std::thread webdav_thread_;
    std::thread spool_thread_;
};

// ---------------------------------------------------------------------------
// Client-side TCP Resource Bridge (Drives Sandbox, Silent Print, COM, Location)
// ---------------------------------------------------------------------------

class TcpResourceClientBridge {
public:
    using PrintJobCallback = std::function<void(const std::string& job_name, const std::vector<uint8_t>& pdf_bytes)>;
    using LogFn = std::function<void(const std::string&)>;

    TcpResourceClientBridge() = default;
    ~TcpResourceClientBridge() { Stop(); }

    void SetLogger(LogFn fn) {
        std::lock_guard<std::mutex> lk(log_mtx_);
        log_fn_ = std::move(fn);
    }

    // Optional hook used by tests to inspect received print PDFs without hitting physical printer
    void SetPrintJobCallback(PrintJobCallback cb) {
        std::lock_guard<std::mutex> lk(print_cb_mtx_);
        print_cb_ = std::move(cb);
    }

    void StartAsync(const std::string& host_ip, uint16_t tcp_port,
                    bool enable_drives, const std::string& shared_drives_spec,
                    bool enable_printers, const std::string& target_printer_utf8,
                    bool enable_ports, bool enable_location) {
        Stop();
        stop_requested_.store(false);
        connect_thread_ = std::thread([this, host_ip, tcp_port, enable_drives, shared_drives_spec,
                                       enable_printers, target_printer_utf8, enable_ports, enable_location]() {
            if (!stop_requested_.load()) {
                Start(host_ip, tcp_port, enable_drives, shared_drives_spec,
                      enable_printers, target_printer_utf8, enable_ports, enable_location);
            }
        });
    }

    bool Start(const std::string& host_ip, uint16_t tcp_port,
               bool enable_drives, const std::string& shared_drives_spec,
               bool enable_printers, const std::string& target_printer_utf8,
               bool enable_ports, bool enable_location) {
        if (running_.load() || stop_requested_.load()) return running_.load();
        if (!wsa_started_) {
            WSADATA wsa{};
            if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) wsa_started_ = true;
        }
        host_ip_            = host_ip;
        tcp_port_           = tcp_port;
        enable_drives_      = enable_drives;
        shared_drives_spec_ = shared_drives_spec.empty() ? "*" : shared_drives_spec;
        enable_printers_.store(enable_printers, std::memory_order_release);
        target_printer_     = target_printer_utf8;
        enable_ports_       = enable_ports;
        enable_location_    = enable_location;

        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return false;
        int nodelay = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(tcp_port_);
        if (inet_pton(AF_INET, host_ip_.c_str(), &addr.sin_addr) != 1) {
            closesocket(s);
            return false;
        }
        if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
            closesocket(s);
            return false;
        }
        if (stop_requested_.load()) {
            closesocket(s);
            return false;
        }

        sock_ = s;
        running_.store(true);
        recv_thread_ = std::thread([this]() { RecvLoop(); });

        SendSessionCaps();

        if (enable_location_) {
            PublishClientLocationOnce();
        }
        Log("Connected TCP resource bridge to " + host_ip_ + ":" + std::to_string(tcp_port_));
        return true;
    }

    void SetPrintersEnabled(bool enabled) {
        enable_printers_.store(enabled, std::memory_order_release);
        if (IsConnected()) {
            SendSessionCaps();
        }
    }

    bool IsPrintersEnabled() const { return enable_printers_.load(std::memory_order_acquire); }

    void Stop() {
        stop_requested_.store(true);
        running_.store(false);
        if (sock_ != INVALID_SOCKET) {
            shutdown(sock_, SD_BOTH);
            closesocket(sock_);
            sock_ = INVALID_SOCKET;
        }
        if (connect_thread_.joinable() && connect_thread_.get_id() != std::this_thread::get_id()) {
            connect_thread_.join();
        }
        if (recv_thread_.joinable() && recv_thread_.get_id() != std::this_thread::get_id()) {
            recv_thread_.join();
        }
        CloseAllComHandles();
        if (wsa_started_) {
            WSACleanup();
            wsa_started_ = false;
        }
    }

    bool IsConnected() const { return running_.load() && sock_ != INVALID_SOCKET; }

private:
    struct ActivePrintJob {
        std::string name;
        std::vector<uint8_t> bytes;
    };

    struct OpenComPort {
        HANDLE h = INVALID_HANDLE_VALUE;
        std::atomic<bool> active{ true };
        std::thread reader;
    };

    void SendSessionCaps() {
        std::vector<uint8_t> caps;
        AppendU32(caps, enable_drives_ ? 1u : 0u);
        AppendU32(caps, enable_printers_.load(std::memory_order_acquire) ? 1u : 0u);
        std::string prt_label = target_printer_.empty() ? GetDefaultLocalPrinterUtf8() : target_printer_;
        AppendStrU16(caps, prt_label);
        std::vector<std::string> com_ports = enable_ports_ ? EnumerateLocalComPorts() : std::vector<std::string>{};
        AppendU32(caps, static_cast<uint32_t>(com_ports.size()));
        for (const auto& cp : com_ports) {
            AppendStrU16(caps, cp);
        }
        SendSrdpFrame(sock_, send_mtx_, SRDP_CH_CONTROL, CTRL_MSG_SESSION_CAPS, 0,
                      caps.data(), static_cast<uint32_t>(caps.size()));
    }

    void Log(const std::string& msg) {
        std::lock_guard<std::mutex> lk(log_mtx_);
        if (log_fn_) log_fn_("[TCP-Res-Cli] " + msg);
    }

    void RecvLoop() {
        SrdpFrameHeader hdr{};
        std::vector<uint8_t> payload;
        while (running_.load() && RecvSrdpFrame(sock_, hdr, payload)) {
            if (hdr.channel == SRDP_CH_DRIVES && enable_drives_) {
                HandleDriveRpc(hdr, payload);
            } else if (hdr.channel == SRDP_CH_PRINTERS && enable_printers_.load(std::memory_order_acquire)) {
                HandlePrinterFrame(hdr, payload);
            } else if (hdr.channel == SRDP_CH_PORTS && enable_ports_) {
                HandlePortFrame(hdr, payload);
            }
        }
        running_.store(false);
    }

    void HandleDriveRpc(const SrdpFrameHeader& hdr, const std::vector<uint8_t>& payload) {
        size_t off = 0;
        std::string raw_uri;
        if (!ReadStrU16(payload.data(), payload.size(), off, raw_uri)) return;

        std::string win_path;
        bool is_root = false;
        bool allowed = SanitizeClientDrivePath(raw_uri, shared_drives_spec_, win_path, &is_root);

        if (hdr.msg_type == DRV_MSG_STAT_LIST_REQ) {
            uint8_t depth = (off < payload.size()) ? payload[off] : 1;
            std::vector<uint8_t> out;
            if (!allowed) {
                AppendU32(out, 404);
                SendSrdpFrame(sock_, send_mtx_, SRDP_CH_DRIVES, DRV_MSG_STAT_LIST_RESP,
                              hdr.stream_id, out.data(), static_cast<uint32_t>(out.size()));
                return;
            }
            std::vector<DavEntryInfo> entries;
            if (is_root) {
                DavEntryInfo root_e;
                root_e.is_dir = true;
                entries.push_back(root_e);
                if (depth > 0) {
                    for (char drv : ParseAllowedDrivesSpec(shared_drives_spec_)) {
                        DavEntryInfo de;
                        de.is_dir = true;
                        de.name = "Drive_" + std::string(1, drv);
                        entries.push_back(de);
                    }
                }
            } else {
                WIN32_FILE_ATTRIBUTE_DATA fad{};
                if (!GetFileAttributesExA(win_path.c_str(), GetFileExInfoStandard, &fad)) {
                    AppendU32(out, 404);
                    SendSrdpFrame(sock_, send_mtx_, SRDP_CH_DRIVES, DRV_MSG_STAT_LIST_RESP,
                                  hdr.stream_id, out.data(), static_cast<uint32_t>(out.size()));
                    return;
                }
                DavEntryInfo self_e;
                self_e.is_dir = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                self_e.size = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
                self_e.mtime_ft = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                                  fad.ftLastWriteTime.dwLowDateTime;
                entries.push_back(self_e);

                if (self_e.is_dir && depth > 0) {
                    std::string pattern = win_path;
                    if (!pattern.empty() && pattern.back() != '\\') pattern.push_back('\\');
                    pattern += "*";
                    WIN32_FIND_DATAA fd{};
                    HANDLE hf = FindFirstFileA(pattern.c_str(), &fd);
                    if (hf != INVALID_HANDLE_VALUE) {
                        do {
                            if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
                            if ((fd.dwFileAttributes & (FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_HIDDEN)) != 0) continue;
                            DavEntryInfo ce;
                            ce.is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                            ce.size = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                            ce.mtime_ft = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
                                          fd.ftLastWriteTime.dwLowDateTime;
                            ce.name = fd.cFileName;
                            entries.push_back(ce);
                        } while (FindNextFileA(hf, &fd) && entries.size() < 4096);
                        FindClose(hf);
                    }
                }
            }
            AppendU32(out, 200);
            AppendU32(out, static_cast<uint32_t>(entries.size()));
            for (const auto& e : entries) {
                AppendU32(out, e.is_dir ? 1u : 0u);
                AppendU64(out, e.size);
                AppendU64(out, e.mtime_ft);
                AppendStrU16(out, e.name);
            }
            SendSrdpFrame(sock_, send_mtx_, SRDP_CH_DRIVES, DRV_MSG_STAT_LIST_RESP,
                          hdr.stream_id, out.data(), static_cast<uint32_t>(out.size()));
        } else if (hdr.msg_type == DRV_MSG_READ_REQ) {
            uint64_t foff = 0;
            uint32_t max_len = 0;
            ReadU64(payload.data(), payload.size(), off, foff);
            ReadU32(payload.data(), payload.size(), off, max_len);
            std::vector<uint8_t> out;
            if (!allowed || is_root) {
                AppendU32(out, 404);
                AppendU64(out, 0);
            } else {
                std::ifstream f(win_path, std::ios::binary | std::ios::ate);
                if (!f.is_open()) {
                    AppendU32(out, 404);
                    AppendU64(out, 0);
                } else {
                    uint64_t total_sz = static_cast<uint64_t>(f.tellg());
                    AppendU32(out, 200);
                    AppendU64(out, total_sz);
                    if (foff < total_sz && max_len > 0) {
                        constexpr uint32_t kMaxDriveReadChunk = 4u * 1024u * 1024u;
                        uint32_t capped_len = std::min<uint32_t>(max_len, kMaxDriveReadChunk);
                        uint32_t to_read = static_cast<uint32_t>(std::min<uint64_t>(capped_len, total_sz - foff));
                        size_t base = out.size();
                        out.resize(base + to_read);
                        f.seekg(static_cast<std::streamoff>(foff));
                        f.read(reinterpret_cast<char*>(out.data() + base), to_read);
                    }
                }
            }
            SendSrdpFrame(sock_, send_mtx_, SRDP_CH_DRIVES, DRV_MSG_READ_RESP,
                          hdr.stream_id, out.data(), static_cast<uint32_t>(out.size()));
        } else if (hdr.msg_type == DRV_MSG_WRITE_REQ) {
            uint64_t foff = 0;
            ReadU64(payload.data(), payload.size(), off, foff);
            uint8_t trunc_flag = (off < payload.size()) ? payload[off++] : 1;
            std::vector<uint8_t> out;
            uint32_t status = 403;
            if (allowed && !is_root) {
                std::ios::openmode mode = std::ios::binary | std::ios::out |
                                          (trunc_flag ? std::ios::trunc : std::ios::app);
                std::ofstream f(win_path, mode);
                if (f.is_open()) {
                    if (off < payload.size()) {
                        f.write(reinterpret_cast<const char*>(payload.data() + off),
                                static_cast<std::streamsize>(payload.size() - off));
                    }
                    f.flush();
                    status = f.good() ? 201 : 500;
                }
            }
            AppendU32(out, status);
            SendSrdpFrame(sock_, send_mtx_, SRDP_CH_DRIVES, DRV_MSG_WRITE_RESP,
                          hdr.stream_id, out.data(), static_cast<uint32_t>(out.size()));
        } else if (hdr.msg_type == DRV_MSG_MKCOL_REQ) {
            std::vector<uint8_t> out;
            uint32_t status = 403;
            if (allowed && !is_root && CreateDirectoryA(win_path.c_str(), nullptr)) {
                status = 201;
            }
            AppendU32(out, status);
            SendSrdpFrame(sock_, send_mtx_, SRDP_CH_DRIVES, DRV_MSG_MKCOL_RESP,
                          hdr.stream_id, out.data(), static_cast<uint32_t>(out.size()));
        } else if (hdr.msg_type == DRV_MSG_DELETE_REQ) {
            std::vector<uint8_t> out;
            uint32_t status = 404;
            if (allowed && !is_root) {
                std::error_code ec;
                if (std::filesystem::remove_all(win_path, ec) > 0 && !ec) status = 204;
            }
            AppendU32(out, status);
            SendSrdpFrame(sock_, send_mtx_, SRDP_CH_DRIVES, DRV_MSG_DELETE_RESP,
                          hdr.stream_id, out.data(), static_cast<uint32_t>(out.size()));
        } else if (hdr.msg_type == DRV_MSG_MOVE_REQ) {
            std::string dst_uri, dst_win;
            bool dst_root = false;
            ReadStrU16(payload.data(), payload.size(), off, dst_uri);
            uint8_t overwrite = (off < payload.size()) ? payload[off++] : 1;
            bool dst_ok = SanitizeClientDrivePath(dst_uri, shared_drives_spec_, dst_win, &dst_root);
            std::vector<uint8_t> out;
            uint32_t status = 403;
            if (allowed && !is_root && dst_ok && !dst_root) {
                DWORD flags = MOVEFILE_COPY_ALLOWED | (overwrite ? MOVEFILE_REPLACE_EXISTING : 0);
                if (MoveFileExA(win_path.c_str(), dst_win.c_str(), flags)) status = 204;
            }
            AppendU32(out, status);
            SendSrdpFrame(sock_, send_mtx_, SRDP_CH_DRIVES, DRV_MSG_MOVE_RESP,
                          hdr.stream_id, out.data(), static_cast<uint32_t>(out.size()));
        }
    }

    void HandlePrinterFrame(const SrdpFrameHeader& hdr, const std::vector<uint8_t>& payload) {
        if (hdr.msg_type == PRT_MSG_JOB_START) {
            ActivePrintJob job;
            size_t off = 0;
            ReadStrU16(payload.data(), payload.size(), off, job.name);
            active_print_jobs_[hdr.stream_id] = std::move(job);
        } else if (hdr.msg_type == PRT_MSG_JOB_CHUNK) {
            auto it = active_print_jobs_.find(hdr.stream_id);
            if (it != active_print_jobs_.end() && it->second.bytes.size() + payload.size() <= 64u * 1024u * 1024u) {
                it->second.bytes.insert(it->second.bytes.end(), payload.begin(), payload.end());
            }
        } else if (hdr.msg_type == PRT_MSG_JOB_END) {
            auto it = active_print_jobs_.find(hdr.stream_id);
            if (it != active_print_jobs_.end()) {
                ActivePrintJob finished = std::move(it->second);
                active_print_jobs_.erase(it);

                PrintJobCallback cb;
                {
                    std::lock_guard<std::mutex> lk(print_cb_mtx_);
                    cb = print_cb_;
                }
                if (cb) {
                    cb(finished.name, finished.bytes);
                } else if (!finished.bytes.empty()) {
                    std::thread([printer = target_printer_, bytes = std::move(finished.bytes)]() {
                        char tmp_dir[MAX_PATH] = { 0 };
                        GetTempPathA(MAX_PATH, tmp_dir);
                        std::string tmp_pdf = std::string(tmp_dir) + "OmniRD_Print_" +
                                              std::to_string(GetTickCount64()) + ".pdf";
                        {
                            std::ofstream out(tmp_pdf, std::ios::binary | std::ios::trunc);
                            out.write(reinterpret_cast<const char*>(bytes.data()),
                                      static_cast<std::streamsize>(bytes.size()));
                        }
                        PrintPdfFileSilentlyWin32(tmp_pdf, printer);
                        DeleteFileA(tmp_pdf.c_str());
                    }).detach();
                }
            }
        }
    }

    void HandlePortFrame(const SrdpFrameHeader& hdr, const std::vector<uint8_t>& payload) {
        size_t off = 0;
        std::string port_name;
        if (!ReadStrU16(payload.data(), payload.size(), off, port_name)) return;
        // Validate strict COM<N> name
        if (_strnicmp(port_name.c_str(), "COM", 3) != 0 ||
            !std::isdigit(static_cast<unsigned char>(port_name[3]))) return;

        if (hdr.msg_type == COM_MSG_OPEN) {
            std::string dev = "\\\\.\\" + port_name;
            HANDLE h = CreateFileA(dev.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE) return;
            COMMTIMEOUTS cto{ 50, 0, 50, 0, 50 };
            SetCommTimeouts(h, &cto);
            auto op = std::make_shared<OpenComPort>();
            op->h = h;
            op->reader = std::thread([this, port_name, op]() {
                std::vector<uint8_t> buf(1024);
                DWORD n = 0;
                while (op->active.load() && running_.load()) {
                    if (ReadFile(op->h, buf.data(), static_cast<DWORD>(buf.size()), &n, nullptr) && n > 0) {
                        std::vector<uint8_t> pkt;
                        AppendStrU16(pkt, port_name);
                        pkt.insert(pkt.end(), buf.data(), buf.data() + n);
                        SendSrdpFrame(sock_, send_mtx_, SRDP_CH_PORTS, COM_MSG_DATA, 0,
                                      pkt.data(), static_cast<uint32_t>(pkt.size()));
                    } else {
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                }
            });
            std::lock_guard<std::mutex> lk(com_mtx_);
            open_com_ports_[port_name] = op;
        } else if (hdr.msg_type == COM_MSG_DATA) {
            std::lock_guard<std::mutex> lk(com_mtx_);
            auto it = open_com_ports_.find(port_name);
            if (it != open_com_ports_.end() && it->second->h != INVALID_HANDLE_VALUE && off < payload.size()) {
                DWORD written = 0;
                WriteFile(it->second->h, payload.data() + off,
                          static_cast<DWORD>(payload.size() - off), &written, nullptr);
            }
        } else if (hdr.msg_type == COM_MSG_CLOSE) {
            std::shared_ptr<OpenComPort> op;
            {
                std::lock_guard<std::mutex> lk(com_mtx_);
                auto it = open_com_ports_.find(port_name);
                if (it != open_com_ports_.end()) {
                    op = it->second;
                    open_com_ports_.erase(it);
                }
            }
            if (op) {
                op->active.store(false);
                if (op->h != INVALID_HANDLE_VALUE) CloseHandle(op->h);
                if (op->reader.joinable()) op->reader.join();
            }
        }
    }

    void CloseAllComHandles() {
        std::map<std::string, std::shared_ptr<OpenComPort>> copy;
        {
            std::lock_guard<std::mutex> lk(com_mtx_);
            copy.swap(open_com_ports_);
        }
        for (auto& kv : copy) {
            kv.second->active.store(false);
            if (kv.second->h != INVALID_HANDLE_VALUE) CloseHandle(kv.second->h);
            if (kv.second->reader.joinable()) kv.second->reader.join();
        }
    }

    void PublishClientLocationOnce() {
        // Query Win32/timezone location fallback so location metadata always forwards cleanly
        TIME_ZONE_INFORMATION tzi{};
        GetTimeZoneInformation(&tzi);
        int n = WideCharToMultiByte(CP_UTF8, 0, tzi.StandardName, -1, nullptr, 0, nullptr, nullptr);
        std::string tz_u8 = "UTC";
        if (n > 1) {
            tz_u8.resize(static_cast<size_t>(n - 1));
            WideCharToMultiByte(CP_UTF8, 0, tzi.StandardName, -1, tz_u8.data(), n, nullptr, nullptr);
        }
        std::string msg = "ClientTZ=" + tz_u8 + " (Location Sharing Enabled)";
        if (sock_ != INVALID_SOCKET && running_.load()) {
            SendSrdpFrame(sock_, send_mtx_, SRDP_CH_LOCATION, LOC_MSG_UPDATE, 0,
                          msg.data(), static_cast<uint32_t>(msg.size()));
        }
    }

    std::atomic<bool> running_{ false };
    std::atomic<bool> stop_requested_{ false };
    bool wsa_started_ = false;
    std::string host_ip_;
    uint16_t    tcp_port_ = DEFAULT_TCP_RESOURCE_PORT;
    bool              enable_drives_ = false;
    std::string       shared_drives_spec_ = "*";
    std::atomic<bool> enable_printers_{ true };
    std::string target_printer_;
    bool        enable_ports_ = false;
    bool        enable_location_ = false;

    SOCKET sock_ = INVALID_SOCKET;
    std::mutex send_mtx_;
    std::thread connect_thread_;
    std::thread recv_thread_;

    std::map<uint32_t, ActivePrintJob> active_print_jobs_;
    std::mutex print_cb_mtx_;
    PrintJobCallback print_cb_;

    std::mutex com_mtx_;
    std::map<std::string, std::shared_ptr<OpenComPort>> open_com_ports_;

    std::mutex log_mtx_;
    LogFn log_fn_;
};

} // namespace omni::common
