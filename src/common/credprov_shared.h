#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <ntsecapi.h>
#include <sddl.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace sonic::common {

// {6C2E8D41-4F7A-4A5B-9E32-7D8B1A9C3F20}
inline constexpr const wchar_t* kSonicCredProvClsidStrW = L"{6C2E8D41-4F7A-4A5B-9E32-7D8B1A9C3F20}";
inline constexpr const char*    kSonicCredProvClsidStrA = "{6C2E8D41-4F7A-4A5B-9E32-7D8B1A9C3F20}";
inline constexpr const wchar_t* kSonicCredProvPipeNameW = L"\\\\.\\pipe\\SonicVDCredProv";
inline constexpr const wchar_t* kSonicCredProvReadyEventW = L"Global\\SonicVDCredProvReady";
inline constexpr uint32_t       kSonicCredProvMagic     = 0x53435056u; // 'SCPV'

#ifndef STATUS_SUCCESS
constexpr NTSTATUS kStatusSuccess = 0;
#else
constexpr NTSTATUS kStatusSuccess = STATUS_SUCCESS;
#endif

#pragma pack(push, 1)
struct SonicCredUnlockPayload {
    uint32_t magic;
    uint32_t consume_on_read; // 0 = peek (GetCredentialCount), 1 = consume (GetSerialization)
    wchar_t  domain[128];
    wchar_t  username[128];
    wchar_t  password[128];
};
#pragma pack(pop)

inline std::wstring AnsiOrUtf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) {
        len = MultiByteToWideChar(CP_ACP, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        if (len <= 0) return {};
        std::wstring w(static_cast<size_t>(len), L'\0');
        MultiByteToWideChar(CP_ACP, 0, s.data(), static_cast<int>(s.size()), w.data(), len);
        return w;
    }
    std::wstring w(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), len);
    return w;
}

inline void ParseCredAccountAndDomain(
    const std::string& raw_user,
    const std::string& raw_domain,
    std::wstring& out_domain,
    std::wstring& out_user) {
    std::string u = raw_user;
    std::string d = raw_domain;
    while (!u.empty() && (u.front() == ' ' || u.front() == '\t')) u.erase(u.begin());
    while (!u.empty() && (u.back() == ' ' || u.back() == '\t')) u.pop_back();
    while (!d.empty() && (d.front() == ' ' || d.front() == '\t')) d.erase(d.begin());
    while (!d.empty() && (d.back() == ' ' || d.back() == '\t')) d.pop_back();

    size_t slash = u.find('\\');
    if (slash == std::string::npos) slash = u.find('/');
    if (slash != std::string::npos) {
        d = u.substr(0, slash);
        u = u.substr(slash + 1);
    } else if (u.find('@') != std::string::npos) {
        // Active Directory UPN (user@domain.com): LogonDomainName must be empty for LSA
        d.clear();
    }

    if (d == ".") {
        char comp[MAX_COMPUTERNAME_LENGTH + 1] = {};
        DWORD comp_len = sizeof(comp);
        if (GetComputerNameA(comp, &comp_len)) {
            d = comp;
        } else {
            d.clear();
        }
    }

    out_domain = AnsiOrUtf8ToWide(d);
    out_user   = AnsiOrUtf8ToWide(u);
}

// Packs KERB_INTERACTIVE_UNLOCK_LOGON using relative byte offsets in UNICODE_STRING::Buffer
// as required by ICredentialProviderCredential::GetSerialization -> Winlogon/LSA.
inline HRESULT PackKerbInteractiveUnlockLogon(
    const std::wstring& domain,
    const std::wstring& username,
    const std::wstring& password,
    bool is_unlock_workstation,
    BYTE** out_buf,
    DWORD* out_size) {
    if (!out_buf || !out_size || username.empty()) return E_INVALIDARG;
    *out_buf = nullptr;
    *out_size = 0;

    const USHORT dom_bytes  = static_cast<USHORT>(std::min<size_t>(domain.size(), 127) * sizeof(wchar_t));
    const USHORT usr_bytes  = static_cast<USHORT>(std::min<size_t>(username.size(), 127) * sizeof(wchar_t));
    const USHORT pwd_bytes  = static_cast<USHORT>(std::min<size_t>(password.size(), 127) * sizeof(wchar_t));

    const DWORD header_sz = static_cast<DWORD>(sizeof(KERB_INTERACTIVE_UNLOCK_LOGON));
    const DWORD total_sz  = header_sz + dom_bytes + usr_bytes + pwd_bytes;

    BYTE* raw = reinterpret_cast<BYTE*>(CoTaskMemAlloc(total_sz));
    if (!raw) return E_OUTOFMEMORY;
    std::memset(raw, 0, total_sz);

    auto* pUnlock = reinterpret_cast<KERB_INTERACTIVE_UNLOCK_LOGON*>(raw);
    pUnlock->Logon.MessageType = is_unlock_workstation ? KerbWorkstationUnlockLogon : KerbInteractiveLogon;
    pUnlock->LogonId = {};

    DWORD offset = header_sz;
    auto pack_str = [&](UNICODE_STRING& us, const std::wstring& src, USHORT bytes) {
        us.Length = bytes;
        us.MaximumLength = bytes;
        if (bytes > 0) {
            std::memcpy(raw + offset, src.data(), bytes);
            us.Buffer = reinterpret_cast<PWSTR>(static_cast<ULONG_PTR>(offset));
            offset += bytes;
        } else {
            us.Buffer = nullptr;
        }
    };

    pack_str(pUnlock->Logon.LogonDomainName, domain, dom_bytes);
    pack_str(pUnlock->Logon.UserName,        username, usr_bytes);
    pack_str(pUnlock->Logon.Password,        password, pwd_bytes);

    *out_buf = raw;
    *out_size = total_sz;
    return S_OK;
}

inline HRESULT RetrieveNegotiateAuthPackage(ULONG* out_pkg) {
    if (!out_pkg) return E_INVALIDARG;
    *out_pkg = 0;

    HANDLE hLsa = nullptr;
    NTSTATUS status = LsaConnectUntrusted(&hLsa);
    if (status != kStatusSuccess || !hLsa) {
        return HRESULT_FROM_WIN32(LsaNtStatusToWinError(status));
    }

    const char* pkg_name = "Negotiate";
    LSA_STRING lsa_pkg = {};
    lsa_pkg.Length = static_cast<USHORT>(std::strlen(pkg_name));
    lsa_pkg.MaximumLength = lsa_pkg.Length + 1;
    lsa_pkg.Buffer = const_cast<PCHAR>(pkg_name);

    ULONG pkg_id = 0;
    status = LsaLookupAuthenticationPackage(hLsa, &lsa_pkg, &pkg_id);
    LsaDeregisterLogonProcess(hLsa);
    if (status != kStatusSuccess) {
        return HRESULT_FROM_WIN32(LsaNtStatusToWinError(status));
    }

    *out_pkg = pkg_id;
    return S_OK;
}

inline SECURITY_ATTRIBUTES CreateSystemOnlySecurityAttributes(PSECURITY_DESCRIPTOR* out_sd) {
    SECURITY_ATTRIBUTES sa = {};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = FALSE;
    *out_sd = nullptr;
    // Allow only NT AUTHORITY\SYSTEM full control (LogonUI.exe & SonicVDHostService both run as SYSTEM)
    ConvertStringSecurityDescriptorToSecurityDescriptorW(
        L"O:SYG:SYD:(A;;GA;;;SY)",
        SDDL_REVISION_1,
        out_sd,
        nullptr);
    sa.lpSecurityDescriptor = *out_sd;
    return sa;
}

// Host-side ephemeral SYSTEM-only named-pipe server for zero-prompt AD/Windows lockscreen unlock.
class HostCredUnlockServer {
public:
    HostCredUnlockServer() = default;
    ~HostCredUnlockServer() { Stop(); }

    void Start() {
        if (running_.exchange(true, std::memory_order_acq_rel)) return;
        PSECURITY_DESCRIPTOR sd = nullptr;
        SECURITY_ATTRIBUTES sa = CreateSystemOnlySecurityAttributes(&sd);
        ready_event_ = CreateEventW(sd ? &sa : nullptr, TRUE, FALSE, kSonicCredProvReadyEventW);
        if (sd) LocalFree(sd);

        worker_ = std::thread([this]() { ServeLoop(); });
    }

    void Stop() {
        running_.store(false, std::memory_order_release);
        ClearArmedCredential();
        // Wake blocked ConnectNamedPipe by opening a brief client connection if needed
        HANDLE hWake = CreateFileW(kSonicCredProvPipeNameW, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (hWake != INVALID_HANDLE_VALUE) CloseHandle(hWake);
        if (worker_.joinable()) worker_.join();
        if (ready_event_) {
            CloseHandle(ready_event_);
            ready_event_ = nullptr;
        }
    }

    void ArmUnlock(const std::string& raw_username, const std::string& raw_domain, const std::string& password) {
        if (raw_username.empty() || password.empty()) return;
        std::wstring dom, usr;
        ParseCredAccountAndDomain(raw_username, raw_domain, dom, usr);
        std::wstring pwd = AnsiOrUtf8ToWide(password);
        if (usr.empty() || pwd.empty()) {
            if (!pwd.empty()) SecureZeroMemory(pwd.data(), pwd.size() * sizeof(wchar_t));
            return;
        }

        {
            std::lock_guard<std::mutex> lk(mu_);
            SecureZeroPayloadLocked();
            payload_.magic = kSonicCredProvMagic;
            payload_.consume_on_read = 0;
            wcsncpy_s(payload_.domain, dom.c_str(), _TRUNCATE);
            wcsncpy_s(payload_.username, usr.c_str(), _TRUNCATE);
            wcsncpy_s(payload_.password, pwd.c_str(), _TRUNCATE);
            armed_tick_ms_ = GetTickCount64();
            armed_ = true;
        }
        SecureZeroMemory(pwd.data(), pwd.size() * sizeof(wchar_t));
        if (ready_event_) SetEvent(ready_event_);
    }

    void ClearArmedCredential() {
        std::lock_guard<std::mutex> lk(mu_);
        SecureZeroPayloadLocked();
        armed_ = false;
        armed_tick_ms_ = 0;
        if (ready_event_) ResetEvent(ready_event_);
    }

private:
    void SecureZeroPayloadLocked() {
        SecureZeroMemory(&payload_, sizeof(payload_));
    }

    void ServeLoop() {
        while (running_.load(std::memory_order_acquire)) {
            PSECURITY_DESCRIPTOR sd = nullptr;
            SECURITY_ATTRIBUTES sa = CreateSystemOnlySecurityAttributes(&sd);
            HANDLE hPipe = CreateNamedPipeW(
                kSonicCredProvPipeNameW,
                PIPE_ACCESS_DUPLEX,
                PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
                4,
                sizeof(SonicCredUnlockPayload),
                sizeof(uint32_t),
                2000,
                sd ? &sa : nullptr);
            if (sd) LocalFree(sd);
            if (hPipe == INVALID_HANDLE_VALUE) {
                Sleep(250);
                continue;
            }

            BOOL connected = ConnectNamedPipe(hPipe, nullptr) ? TRUE : (GetLastError() == ERROR_PIPE_CONNECTED);
            if (connected && running_.load(std::memory_order_acquire)) {
                uint32_t req_cmd = 0; // 0 = peek, 1 = consume
                DWORD br = 0;
                ReadFile(hPipe, &req_cmd, sizeof(req_cmd), &br, nullptr);

                SonicCredUnlockPayload out_pkt = {};
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    ULONGLONG now_ms = GetTickCount64();
                    if (armed_ && now_ms >= armed_tick_ms_ && (now_ms - armed_tick_ms_) <= 25000) {
                        out_pkt = payload_;
                        out_pkt.consume_on_read = req_cmd;
                        if (req_cmd == 1) {
                            SecureZeroPayloadLocked();
                            armed_ = false;
                            if (ready_event_) ResetEvent(ready_event_);
                        }
                    } else if (armed_) {
                        SecureZeroPayloadLocked();
                        armed_ = false;
                        if (ready_event_) ResetEvent(ready_event_);
                    }
                }
                DWORD bw = 0;
                WriteFile(hPipe, &out_pkt, sizeof(out_pkt), &bw, nullptr);
                FlushFileBuffers(hPipe);
                SecureZeroMemory(&out_pkt, sizeof(out_pkt));
            }
            DisconnectNamedPipe(hPipe);
            CloseHandle(hPipe);
        }
    }

    std::atomic<bool> running_{false};
    std::thread worker_;
    HANDLE ready_event_ = nullptr;
    std::mutex mu_;
    SonicCredUnlockPayload payload_{};
    bool armed_ = false;
    ULONGLONG armed_tick_ms_ = 0;
};

} // namespace sonic::common
