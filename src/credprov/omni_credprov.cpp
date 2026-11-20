#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <objbase.h>
#include <shlwapi.h>
#include <sddl.h>
#include <credentialprovider.h>
#include <ntsecapi.h>
#include <wrl/client.h>

#include <atomic>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <string>
#include <thread>

#include "credprov_shared.h"

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "secur32.lib")
#pragma comment(lib, "shlwapi.lib")

// Explicit PROPERTYKEY constants from propkey.h so V2 user matching requires no extra SDK headers
const PROPERTYKEY kPropIdentityQualifiedUserName = {
    { 0xda52b156, 0x3f22, 0x456b, { 0xa9, 0x20, 0x5c, 0x3b, 0x8d, 0xd8, 0xc3, 0x2c } }, 100
};
const PROPERTYKEY kPropIdentityUserName = {
    { 0xc4322503, 0x78ca, 0x49c6, { 0x9a, 0xcc, 0xa6, 0x8e, 0x2a, 0xfd, 0x7b, 0x6b } }, 100
};

namespace {

HINSTANCE g_hInst = nullptr;
std::atomic<LONG> g_module_refs{0};

inline void ModAddRef()  { g_module_refs.fetch_add(1, std::memory_order_relaxed); }
inline void ModRelease() { g_module_refs.fetch_sub(1, std::memory_order_acq_rel); }

constexpr DWORD kFidTitle = 0;
constexpr DWORD kFidStatus = 1;
constexpr DWORD kNumFields = 2;

bool QueryHostUnlockPipe(uint32_t consume_cmd, sonic::common::SonicCredUnlockPayload& out_payload) {
    std::memset(&out_payload, 0, sizeof(out_payload));
    HANDLE hPipe = CreateFileW(
        sonic::common::kSonicCredProvPipeNameW,
        GENERIC_READ | GENERIC_WRITE,
        0,
        nullptr,
        OPEN_EXISTING,
        0,
        nullptr);
    if (hPipe == INVALID_HANDLE_VALUE) {
        return false;
    }

    DWORD mode = PIPE_READMODE_MESSAGE;
    SetNamedPipeHandleState(hPipe, &mode, nullptr, nullptr);

    DWORD bw = 0;
    WriteFile(hPipe, &consume_cmd, sizeof(consume_cmd), &bw, nullptr);

    DWORD br = 0;
    BOOL ok = ReadFile(hPipe, &out_payload, sizeof(out_payload), &br, nullptr);
    CloseHandle(hPipe);

    return ok && br == sizeof(out_payload) &&
           out_payload.magic == sonic::common::kSonicCredProvMagic &&
           out_payload.username[0] != L'\0' &&
           out_payload.password[0] != L'\0';
}

HRESULT DupCoString(const wchar_t* src, PWSTR* out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!src) src = L"";
    size_t len = wcslen(src) + 1;
    PWSTR buf = reinterpret_cast<PWSTR>(CoTaskMemAlloc(len * sizeof(wchar_t)));
    if (!buf) return E_OUTOFMEMORY;
    std::memcpy(buf, src, len * sizeof(wchar_t));
    *out = buf;
    return S_OK;
}

class SonicCredCredential final : public ICredentialProviderCredential2 {
public:
    SonicCredCredential(CREDENTIAL_PROVIDER_USAGE_SCENARIO cpus,
                        const std::wstring& domain,
                        const std::wstring& username,
                        const std::wstring& user_sid)
        : cpus_(cpus), domain_(domain), username_(username), user_sid_(user_sid) {
        ModAddRef();
    }

    ~SonicCredCredential() {
        ModRelease();
    }

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown ||
            riid == __uuidof(ICredentialProviderCredential) ||
            riid == __uuidof(ICredentialProviderCredential2)) {
            *ppv = static_cast<ICredentialProviderCredential2*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(ref_count_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    STDMETHODIMP_(ULONG) Release() override {
        LONG c = ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (c == 0) {
            delete this;
            return 0;
        }
        return static_cast<ULONG>(c);
    }

    // ICredentialProviderCredential
    STDMETHODIMP Advise(ICredentialProviderCredentialEvents* pcpce) override {
        events_ = pcpce;
        return S_OK;
    }

    STDMETHODIMP UnAdvise() override {
        events_.Reset();
        return S_OK;
    }

    STDMETHODIMP SetSelected(BOOL* pbAutoLogon) override {
        if (pbAutoLogon) *pbAutoLogon = TRUE;
        return S_OK;
    }

    STDMETHODIMP SetDeselected() override {
        return S_OK;
    }

    STDMETHODIMP GetFieldState(
        DWORD dwFieldID,
        CREDENTIAL_PROVIDER_FIELD_STATE* pcpfs,
        CREDENTIAL_PROVIDER_FIELD_INTERACTIVE_STATE* pcpfis) override {
        if (!pcpfs || !pcpfis || dwFieldID >= kNumFields) return E_INVALIDARG;
        *pcpfs = CPFS_DISPLAY_IN_SELECTED_TILE;
        *pcpfis = CPFIS_NONE;
        return S_OK;
    }

    STDMETHODIMP GetStringValue(DWORD dwFieldID, PWSTR* ppwsz) override {
        if (!ppwsz) return E_POINTER;
        if (dwFieldID == kFidTitle) {
            return DupCoString(username_.empty() ? L"Sonic_VD Remote Logon" : username_.c_str(), ppwsz);
        }
        if (dwFieldID == kFidStatus) {
            return DupCoString(L"Unlocking Sonic_VD remote session...", ppwsz);
        }
        return E_INVALIDARG;
    }

    STDMETHODIMP GetBitmapValue(DWORD, HBITMAP* phbmp) override {
        if (phbmp) *phbmp = nullptr;
        return E_NOTIMPL;
    }

    STDMETHODIMP GetCheckboxValue(DWORD, BOOL*, PWSTR*) override {
        return E_NOTIMPL;
    }

    STDMETHODIMP GetSubmitButtonValue(DWORD, DWORD*) override {
        return E_NOTIMPL;
    }

    STDMETHODIMP GetComboBoxValueCount(DWORD, DWORD*, DWORD*) override {
        return E_NOTIMPL;
    }

    STDMETHODIMP GetComboBoxValueAt(DWORD, DWORD, PWSTR*) override {
        return E_NOTIMPL;
    }

    STDMETHODIMP SetStringValue(DWORD, LPCWSTR) override {
        return E_NOTIMPL;
    }

    STDMETHODIMP SetCheckboxValue(DWORD, BOOL) override {
        return E_NOTIMPL;
    }

    STDMETHODIMP SetComboBoxSelectedValue(DWORD, DWORD) override {
        return E_NOTIMPL;
    }

    STDMETHODIMP CommandLinkClicked(DWORD) override {
        return E_NOTIMPL;
    }

    STDMETHODIMP GetSerialization(
        CREDENTIAL_PROVIDER_GET_SERIALIZATION_RESPONSE* pcpgsr,
        CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION* pcpcs,
        PWSTR* ppwszOptionalStatusText,
        CREDENTIAL_PROVIDER_STATUS_ICON* pcpsiOptionalStatusIcon) override {
        if (!pcpgsr || !pcpcs) return E_INVALIDARG;
        *pcpgsr = CPGSR_NO_CREDENTIAL_FINISHED;
        std::memset(pcpcs, 0, sizeof(*pcpcs));
        if (ppwszOptionalStatusText) *ppwszOptionalStatusText = nullptr;
        if (pcpsiOptionalStatusIcon) *pcpsiOptionalStatusIcon = CPSI_NONE;

        sonic::common::SonicCredUnlockPayload payload = {};
        if (!QueryHostUnlockPipe(/*consume_cmd=*/1, payload)) {
            SecureZeroMemory(&payload, sizeof(payload));
            return S_OK;
        }

        CLSID clsid = {};
        CLSIDFromString(sonic::common::kSonicCredProvClsidStrW, &clsid);

        ULONG auth_pkg = 0;
        HRESULT hr = sonic::common::RetrieveNegotiateAuthPackage(&auth_pkg);
        if (SUCCEEDED(hr)) {
            bool is_unlock = (cpus_ == CPUS_UNLOCK_WORKSTATION);
            hr = sonic::common::PackKerbInteractiveUnlockLogon(
                payload.domain,
                payload.username,
                payload.password,
                is_unlock,
                &pcpcs->rgbSerialization,
                &pcpcs->cbSerialization);
            if (SUCCEEDED(hr)) {
                pcpcs->ulAuthenticationPackage = auth_pkg;
                pcpcs->clsidCredentialProvider = clsid;
                *pcpgsr = CPGSR_RETURN_CREDENTIAL_FINISHED;
            }
        }
        SecureZeroMemory(&payload, sizeof(payload));
        return hr;
    }

    STDMETHODIMP ReportResult(
        NTSTATUS,
        NTSTATUS,
        PWSTR* ppwszOptionalStatusText,
        CREDENTIAL_PROVIDER_STATUS_ICON* pcpsiOptionalStatusIcon) override {
        if (ppwszOptionalStatusText) *ppwszOptionalStatusText = nullptr;
        if (pcpsiOptionalStatusIcon) *pcpsiOptionalStatusIcon = CPSI_NONE;
        return S_OK;
    }

    // ICredentialProviderCredential2
    STDMETHODIMP GetUserSid(LPWSTR* sid) override {
        if (!sid) return E_POINTER;
        *sid = nullptr;
        if (user_sid_.empty()) return S_FALSE;
        return DupCoString(user_sid_.c_str(), sid);
    }

private:
    std::atomic<LONG> ref_count_{1};
    CREDENTIAL_PROVIDER_USAGE_SCENARIO cpus_ = CPUS_INVALID;
    std::wstring domain_;
    std::wstring username_;
    std::wstring user_sid_;
    Microsoft::WRL::ComPtr<ICredentialProviderCredentialEvents> events_;
};

class SonicCredProvider final : public ICredentialProvider, public ICredentialProviderSetUserArray {
public:
    SonicCredProvider() {
        ModAddRef();
    }

    ~SonicCredProvider() {
        UnAdvise();
        ModRelease();
    }

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(ICredentialProvider)) {
            *ppv = static_cast<ICredentialProvider*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(ICredentialProviderSetUserArray)) {
            *ppv = static_cast<ICredentialProviderSetUserArray*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(ref_count_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    STDMETHODIMP_(ULONG) Release() override {
        LONG c = ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (c == 0) {
            delete this;
            return 0;
        }
        return static_cast<ULONG>(c);
    }

    // ICredentialProviderSetUserArray
    STDMETHODIMP SetUserArray(ICredentialProviderUserArray* users) override {
        std::lock_guard<std::mutex> lk(mu_);
        user_array_ = users;
        return S_OK;
    }

    // ICredentialProvider
    STDMETHODIMP SetUsageScenario(CREDENTIAL_PROVIDER_USAGE_SCENARIO cpus, DWORD) override {
        if (cpus == CPUS_LOGON || cpus == CPUS_UNLOCK_WORKSTATION) {
            cpus_ = cpus;
            return S_OK;
        }
        return E_NOTIMPL;
    }

    STDMETHODIMP SetSerialization(const CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION*) override {
        return E_NOTIMPL;
    }

    STDMETHODIMP Advise(ICredentialProviderEvents* pcpe, UINT_PTR upAdviseContext) override {
        UnAdvise();
        if (!pcpe) return E_INVALIDARG;
        {
            std::lock_guard<std::mutex> lk(mu_);
            events_ = pcpe;
            advise_ctx_ = upAdviseContext;
        }
        stop_watch_.store(false, std::memory_order_release);
        watch_stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        watch_thread_ = std::thread([this]() { WatchReadyEventLoop(); });
        return S_OK;
    }

    STDMETHODIMP UnAdvise() override {
        stop_watch_.store(true, std::memory_order_release);
        if (watch_stop_event_) SetEvent(watch_stop_event_);
        if (watch_thread_.joinable()) watch_thread_.join();
        if (watch_stop_event_) {
            CloseHandle(watch_stop_event_);
            watch_stop_event_ = nullptr;
        }
        std::lock_guard<std::mutex> lk(mu_);
        events_.Reset();
        advise_ctx_ = 0;
        return S_OK;
    }

    STDMETHODIMP GetFieldDescriptorCount(DWORD* pdwCount) override {
        if (!pdwCount) return E_POINTER;
        *pdwCount = kNumFields;
        return S_OK;
    }

    STDMETHODIMP GetFieldDescriptorAt(DWORD dwIndex, CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR** ppcpfd) override {
        if (!ppcpfd || dwIndex >= kNumFields) return E_INVALIDARG;
        auto* pfd = reinterpret_cast<CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR*>(
            CoTaskMemAlloc(sizeof(CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR)));
        if (!pfd) return E_OUTOFMEMORY;
        pfd->dwFieldID = dwIndex;
        pfd->cpft = (dwIndex == kFidTitle) ? CPFT_LARGE_TEXT : CPFT_SMALL_TEXT;
        pfd->guidFieldType = GUID_NULL;
        HRESULT hr = DupCoString((dwIndex == kFidTitle) ? L"Sonic_VD Remote Logon" : L"Status", &pfd->pszLabel);
        if (FAILED(hr)) {
            CoTaskMemFree(pfd);
            return hr;
        }
        *ppcpfd = pfd;
        return S_OK;
    }

    STDMETHODIMP GetCredentialCount(
        DWORD* pdwCount,
        DWORD* pdwDefault,
        BOOL* pbAutoLogonWithDefault) override {
        if (!pdwCount || !pdwDefault || !pbAutoLogonWithDefault) return E_POINTER;

        sonic::common::SonicCredUnlockPayload payload = {};
        if (QueryHostUnlockPipe(/*consume_cmd=*/0, payload)) {
            std::wstring dom = payload.domain;
            std::wstring usr = payload.username;
            SecureZeroMemory(&payload, sizeof(payload));

            std::wstring sid = ResolveTargetUserSid(dom, usr);
            cred_.Attach(new SonicCredCredential(cpus_, dom, usr, sid));
            *pdwCount = 1;
            *pdwDefault = 0;
            *pbAutoLogonWithDefault = TRUE;
            return S_OK;
        }
        SecureZeroMemory(&payload, sizeof(payload));
        cred_.Reset();
        *pdwCount = 0;
        *pdwDefault = CREDENTIAL_PROVIDER_NO_DEFAULT;
        *pbAutoLogonWithDefault = FALSE;
        return S_OK;
    }

    STDMETHODIMP GetCredentialAt(DWORD dwIndex, ICredentialProviderCredential** ppcpc) override {
        if (!ppcpc || dwIndex != 0 || !cred_) return E_INVALIDARG;
        return cred_.CopyTo(ppcpc);
    }

private:
    static std::wstring BareLowerW(const std::wstring& s) {
        size_t pos = s.find_last_of(L"\\/");
        std::wstring b = (pos != std::wstring::npos) ? s.substr(pos + 1) : s;
        size_t at = b.find(L'@');
        if (at != std::wstring::npos) b = b.substr(0, at);
        for (wchar_t& c : b) c = static_cast<wchar_t>(std::towlower(c));
        return b;
    }

    std::wstring ResolveTargetUserSid(const std::wstring& domain, const std::wstring& username) {
        std::wstring target_bare = BareLowerW(username);
        Microsoft::WRL::ComPtr<ICredentialProviderUserArray> arr;
        {
            std::lock_guard<std::mutex> lk(mu_);
            arr = user_array_;
        }
        if (arr) {
            DWORD count = 0;
            if (SUCCEEDED(arr->GetCount(&count)) && count > 0) {
                std::wstring first_sid;
                for (DWORD i = 0; i < count; ++i) {
                    Microsoft::WRL::ComPtr<ICredentialProviderUser> u;
                    if (FAILED(arr->GetAt(i, &u)) || !u) continue;
                    LPWSTR raw_sid = nullptr;
                    if (FAILED(u->GetSid(&raw_sid)) || !raw_sid) continue;
                    std::wstring sid_str(raw_sid);
                    CoTaskMemFree(raw_sid);
                    if (first_sid.empty()) first_sid = sid_str;

                    LPWSTR qname = nullptr, uname = nullptr;
                    bool matched = false;
                    if (SUCCEEDED(u->GetStringValue(kPropIdentityQualifiedUserName, &qname)) && qname) {
                        if (BareLowerW(qname) == target_bare) matched = true;
                        CoTaskMemFree(qname);
                    }
                    if (!matched && SUCCEEDED(u->GetStringValue(kPropIdentityUserName, &uname)) && uname) {
                        if (BareLowerW(uname) == target_bare) matched = true;
                        CoTaskMemFree(uname);
                    }
                    if (matched) return sid_str;
                }
                if (count == 1 && !first_sid.empty()) {
                    return first_sid;
                }
            }
        }

        std::wstring full = domain.empty() ? username : (domain + L"\\" + username);
        BYTE sid_buf[SECURITY_MAX_SID_SIZE] = {};
        DWORD sid_sz = sizeof(sid_buf);
        wchar_t dom_buf[256] = {};
        DWORD dom_sz = ARRAYSIZE(dom_buf);
        SID_NAME_USE use = SidTypeUnknown;
        if (LookupAccountNameW(nullptr, full.c_str(), sid_buf, &sid_sz, dom_buf, &dom_sz, &use)) {
            LPWSTR str_sid = nullptr;
            if (ConvertSidToStringSidW(sid_buf, &str_sid) && str_sid) {
                std::wstring out(str_sid);
                LocalFree(str_sid);
                return out;
            }
        }
        return {};
    }

    void WatchReadyEventLoop() {
        while (!stop_watch_.load(std::memory_order_acquire)) {
            HANDLE hReady = OpenEventW(SYNCHRONIZE, FALSE, sonic::common::kSonicCredProvReadyEventW);
            if (!hReady) {
                if (WaitForSingleObject(watch_stop_event_, 200) == WAIT_OBJECT_0) break;
                continue;
            }
            HANDLE waits[2] = { watch_stop_event_, hReady };
            DWORD wr = WaitForMultipleObjects(2, waits, FALSE, 250);
            CloseHandle(hReady);
            if (wr == WAIT_OBJECT_0 || stop_watch_.load(std::memory_order_acquire)) break;
            if (wr == WAIT_OBJECT_0 + 1) {
                Microsoft::WRL::ComPtr<ICredentialProviderEvents> ev;
                UINT_PTR ctx = 0;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    ev = events_;
                    ctx = advise_ctx_;
                }
                if (ev) {
                    ev->CredentialsChanged(ctx);
                }
                if (WaitForSingleObject(watch_stop_event_, 300) == WAIT_OBJECT_0) break;
            }
        }
    }

    std::atomic<LONG> ref_count_{1};
    CREDENTIAL_PROVIDER_USAGE_SCENARIO cpus_ = CPUS_INVALID;
    Microsoft::WRL::ComPtr<SonicCredCredential> cred_;
    std::mutex mu_;
    Microsoft::WRL::ComPtr<ICredentialProviderEvents> events_;
    Microsoft::WRL::ComPtr<ICredentialProviderUserArray> user_array_;
    UINT_PTR advise_ctx_ = 0;
    std::atomic<bool> stop_watch_{false};
    HANDLE watch_stop_event_ = nullptr;
    std::thread watch_thread_;
};

class SonicCredClassFactory final : public IClassFactory {
public:
    SonicCredClassFactory() { ModAddRef(); }
    ~SonicCredClassFactory() { ModRelease(); }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IClassFactory) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(ref_count_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    STDMETHODIMP_(ULONG) Release() override {
        LONG c = ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (c == 0) {
            delete this;
            return 0;
        }
        return static_cast<ULONG>(c);
    }

    STDMETHODIMP CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppv) override {
        if (pUnkOuter) return CLASS_E_NOAGGREGATION;
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        auto* prov = new (std::nothrow) SonicCredProvider();
        if (!prov) return E_OUTOFMEMORY;
        HRESULT hr = prov->QueryInterface(riid, ppv);
        prov->Release();
        return hr;
    }

    STDMETHODIMP LockServer(BOOL fLock) override {
        if (fLock) ModAddRef();
        else       ModRelease();
        return S_OK;
    }

private:
    std::atomic<LONG> ref_count_{1};
};

} // namespace

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_hInst = hinst;
        DisableThreadLibraryCalls(hinst);
    }
    return TRUE;
}

STDAPI DllCanUnloadNow() {
    return (g_module_refs.load(std::memory_order_acquire) == 0) ? S_OK : S_FALSE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    CLSID expected = {};
    CLSIDFromString(sonic::common::kSonicCredProvClsidStrW, &expected);
    if (rclsid != expected) return CLASS_E_CLASSNOTAVAILABLE;
    auto* cf = new (std::nothrow) SonicCredClassFactory();
    if (!cf) return E_OUTOFMEMORY;
    HRESULT hr = cf->QueryInterface(riid, ppv);
    cf->Release();
    return hr;
}

STDAPI DllRegisterServer() {
    wchar_t dll_path[MAX_PATH] = {};
    if (!GetModuleFileNameW(g_hInst, dll_path, MAX_PATH)) {
        return HRESULT_FROM_WIN32(GetLastError());
    }

    std::wstring clsid_key = std::wstring(L"SOFTWARE\\Classes\\CLSID\\") + sonic::common::kSonicCredProvClsidStrW;
    HKEY hKey = nullptr;
    LONG rc = RegCreateKeyExW(HKEY_LOCAL_MACHINE, clsid_key.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr);
    if (rc != ERROR_SUCCESS) return HRESULT_FROM_WIN32(rc);
    const wchar_t* desc = L"Sonic_VD Remote Logon Credential Provider";
    RegSetValueExW(hKey, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(desc), static_cast<DWORD>((wcslen(desc) + 1) * sizeof(wchar_t)));
    RegCloseKey(hKey);

    std::wstring inproc_key = clsid_key + L"\\InprocServer32";
    rc = RegCreateKeyExW(HKEY_LOCAL_MACHINE, inproc_key.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr);
    if (rc != ERROR_SUCCESS) return HRESULT_FROM_WIN32(rc);
    RegSetValueExW(hKey, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(dll_path), static_cast<DWORD>((wcslen(dll_path) + 1) * sizeof(wchar_t)));
    const wchar_t* tm = L"Apartment";
    RegSetValueExW(hKey, L"ThreadingModel", 0, REG_SZ, reinterpret_cast<const BYTE*>(tm), static_cast<DWORD>((wcslen(tm) + 1) * sizeof(wchar_t)));
    RegCloseKey(hKey);

    std::wstring cp_key = std::wstring(L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Authentication\\Credential Providers\\") +
                          sonic::common::kSonicCredProvClsidStrW;
    rc = RegCreateKeyExW(HKEY_LOCAL_MACHINE, cp_key.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr);
    if (rc != ERROR_SUCCESS) return HRESULT_FROM_WIN32(rc);
    RegSetValueExW(hKey, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(desc), static_cast<DWORD>((wcslen(desc) + 1) * sizeof(wchar_t)));
    RegCloseKey(hKey);

    return S_OK;
}

STDAPI DllUnregisterServer() {
    std::wstring cp_key = std::wstring(L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Authentication\\Credential Providers\\") +
                          sonic::common::kSonicCredProvClsidStrW;
    SHDeleteKeyW(HKEY_LOCAL_MACHINE, cp_key.c_str());
    std::wstring clsid_key = std::wstring(L"SOFTWARE\\Classes\\CLSID\\") + sonic::common::kSonicCredProvClsidStrW;
    SHDeleteKeyW(HKEY_LOCAL_MACHINE, clsid_key.c_str());
    return S_OK;
}
