#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <sddl.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "protocol.h"
#include "../common/logger.hpp"

#pragma comment(lib, "advapi32.lib")

namespace omni::host {

// ============================================================================
// RDP-Style Windows User Authenticator & Group Verifier
// - Authenticates Windows credentials via LogonUserA
// - Enforces membership in local "Administrators" (S-1-5-32-544) or
//   "Remote Desktop Users" (S-1-5-32-555) groups (identical to Windows RDP)
// - Normalizes local / DOMAIN\User / UPN usernames for account matching
//   so remote unlock is permitted only for the same account.
// ============================================================================
class HostSessionManager {
public:
    static std::string ExtractBareUsername(const std::string& raw) {
        std::string s = raw;
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
        size_t slash = s.find_last_of("\\/");
        if (slash != std::string::npos) {
            s = s.substr(slash + 1);
        }
        size_t at = s.find('@');
        if (at != std::string::npos) {
            s = s.substr(0, at);
        }
        for (char& ch : s) {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        return s;
    }

    static bool UsersMatch(const std::string& a, const std::string& b) {
        std::string ba = ExtractBareUsername(a);
        std::string bb = ExtractBareUsername(b);
        return !ba.empty() && ba == bb;
    }

    // Determines whether a local unlock / logon transition must disconnect the active remote session:
    // - Always disconnect if a different Windows user is now active at the local console.
    // - Never treat UAC Winlogon->Default returns (where the session was NOT locked) or Omni_RD
    //   auto-unlock (AD credential provider) transitions as a local physical takeover.
    // - Otherwise disconnect only if the same user unlocked locally without recent remote Winlogon input.
    static bool ShouldDisconnectOnLocalUnlock(
        bool is_rdp_active,
        bool same_user,
        bool recent_remote_winlogon_input,
        bool was_session_locked = true,
        bool auto_unlock_pending = false) {
        if (!is_rdp_active) return false;
        if (!same_user) return true;
        if (auto_unlock_pending) return false;
        if (!was_session_locked) return false;
        return !recent_remote_winlogon_input;
    }

    static AuthStatus AuthenticateWindowsUser(
        const std::string& raw_username,
        const std::string& raw_domain,
        const std::string& password,
        std::string& out_message) {

        std::string user = raw_username;
        std::string domain = raw_domain;
        bool is_upn = false;

        // 1. Support DOMAIN\Username or .\Username syntax in the username box
        size_t slash_pos = user.find('\\');
        if (slash_pos == std::string::npos) {
            slash_pos = user.find('/');
        }
        if (slash_pos != std::string::npos) {
            domain = user.substr(0, slash_pos);
            if (domain.empty()) domain = ".";
            user = user.substr(slash_pos + 1);
        } else if (user.find('@') != std::string::npos) {
            // 2. Support Active Directory UPN format (user@corp.domain.com):
            // LogonUserA requires lpszDomain to be NULL when using UPN format.
            is_upn = true;
            domain.clear();
        }

        if (user.empty()) {
            out_message = "Windows / AD username is required for RDP-style user logon.";
            return AUTH_STATUS_INVALID_CREDENTIALS;
        }

        auto try_logon = [&](const char* usr, const char* dom, HANDLE* out_tok) -> BOOL {
            if (LogonUserA(usr, dom, password.c_str(),
                           LOGON32_LOGON_INTERACTIVE, LOGON32_PROVIDER_DEFAULT, out_tok)) {
                return TRUE;
            }
            if (LogonUserA(usr, dom, password.c_str(),
                           LOGON32_LOGON_NETWORK, LOGON32_PROVIDER_DEFAULT, out_tok)) {
                return TRUE;
            }
            if (LogonUserA(usr, dom, password.c_str(),
                           LOGON32_LOGON_NETWORK_CLEARTEXT, LOGON32_PROVIDER_DEFAULT, out_tok)) {
                return TRUE;
            }
            return FALSE;
        };

        HANDLE hToken = nullptr;
        BOOL logged_on = FALSE;

        if (is_upn) {
            // UPN (user@domain.com): lpszDomain MUST be nullptr
            logged_on = try_logon(user.c_str(), nullptr, &hToken);
        } else if (!domain.empty()) {
            // Explicit domain ("CORP" or ".") was specified
            logged_on = try_logon(user.c_str(), domain.c_str(), &hToken);
        } else {
            // Plain username: first pass nullptr so Windows checks Active Directory joined domain
            // as well as local SAM, then fallback to explicit local machine "." if needed.
            logged_on = try_logon(user.c_str(), nullptr, &hToken);
            if (!logged_on) {
                logged_on = try_logon(user.c_str(), ".", &hToken);
            }
        }

        if (!logged_on || !hToken) {
            DWORD err = GetLastError();
            char buf[160];
            std::snprintf(buf, sizeof(buf),
                          "Windows/AD logon failed for '%s': Invalid credentials (Win32 error %lu).",
                          raw_username.c_str(), err);
            out_message = buf;
            return AUTH_STATUS_INVALID_CREDENTIALS;
        }

        bool authorized = IsUserInAdminOrRdpGroup(hToken);
        CloseHandle(hToken);

        if (!authorized) {
            char buf[160];
            std::snprintf(buf, sizeof(buf),
                          "Access Denied: '%s' must be in 'Administrators' or 'Remote Desktop Users'.",
                          raw_username.c_str());
            out_message = buf;
            return AUTH_STATUS_ACCESS_DENIED_GROUP;
        }

        char ok_buf[160];
        std::snprintf(ok_buf, sizeof(ok_buf),
                      "Authenticated as '%s' (Authorized for Remote Desktop).",
                      raw_username.c_str());
        out_message = ok_buf;
        return AUTH_STATUS_OK;
    }

    static void SetDisconnectCallback(std::function<void()> cb) {
        std::lock_guard<std::mutex> lock(s_mutex_);
        s_disconnect_cb_ = cb;
    }

    static void TriggerLocalTakeover() {
        std::function<void()> cb;
        {
            std::lock_guard<std::mutex> lock(s_mutex_);
            cb = s_disconnect_cb_;
        }
        if (cb) cb();

        LockWorkStation();
        std::printf("[Host] Local physical user initiated console takeover; remote session disconnected and workstation locked.\n");
    }

    // Legacy overlay curtain removed: physical monitor isolation is now handled
    // via Parsec VDD virtual-only display detachment and native Winlogon locking
    // so zero topmost overlay ever intercepts remote mouse/keyboard input.
    static void SetLocalLockScreenCurtain(bool active, const std::string& remote_username = "") {
        std::lock_guard<std::mutex> lock(s_mutex_);
        s_active_user_ = active ? remote_username : "";
    }

    // Dynamically switches the target Host display resolution to match the Client's native fullscreen resolution
    static bool TryMatchClientResolution(uint32_t target_w, uint32_t target_h, uint8_t stream_id = 0) {
        if (target_w < 640 || target_h < 480) return false;

        std::string target_device;
        if (stream_id > 0) {
            struct MonItem { std::string dev; RECT rc{}; bool pri = false; };
            std::vector<MonItem> mons;
            DISPLAY_DEVICEA dd = {};
            dd.cb = sizeof(dd);
            for (DWORD i = 0; EnumDisplayDevicesA(nullptr, i, &dd, 0); ++i) {
                if ((dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) == 0) continue;
                DEVMODEA adm = {};
                adm.dmSize = sizeof(adm);
                if (EnumDisplaySettingsA(dd.DeviceName, ENUM_CURRENT_SETTINGS, &adm)) {
                    MonItem mi;
                    mi.dev = dd.DeviceName;
                    mi.pri = (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0;
                    mi.rc = { adm.dmPosition.x, adm.dmPosition.y,
                              adm.dmPosition.x + static_cast<LONG>(adm.dmPelsWidth),
                              adm.dmPosition.y + static_cast<LONG>(adm.dmPelsHeight) };
                    mons.push_back(std::move(mi));
                }
            }
            std::sort(mons.begin(), mons.end(), [](const MonItem& a, const MonItem& b) {
                if (a.pri != b.pri) return a.pri > b.pri;
                if (a.rc.left != b.rc.left) return a.rc.left < b.rc.left;
                return a.rc.top < b.rc.top;
            });
            if (stream_id < mons.size()) {
                target_device = mons[stream_id].dev;
            }
        }
        const char* dev_ptr = target_device.empty() ? nullptr : target_device.c_str();

        DEVMODEA cur = {};
        cur.dmSize = sizeof(cur);
        uint32_t old_w = 0, old_h = 0;
        if (EnumDisplaySettingsA(dev_ptr, ENUM_CURRENT_SETTINGS, &cur)) {
            old_w = cur.dmPelsWidth;
            old_h = cur.dmPelsHeight;
            if (cur.dmPelsWidth == target_w && cur.dmPelsHeight == target_h) {
                OMNI_LOG_ACT("ResolutionMatch: device='%s' stream=%u already=%ux%u",
                              dev_ptr ? dev_ptr : "Primary", stream_id, target_w, target_h);
                return true; // Already at exact native resolution
            }
        }

        DEVMODEA dm = {};
        dm.dmSize = sizeof(dm);
        dm.dmPelsWidth = target_w;
        dm.dmPelsHeight = target_h;
        dm.dmDisplayOrientation = (target_h > target_w) ? DMDO_90 : DMDO_DEFAULT;
        dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYORIENTATION;

        LONG res = ChangeDisplaySettingsExA(dev_ptr, &dm, nullptr, CDS_UPDATEREGISTRY, nullptr);
        if (res != DISP_CHANGE_SUCCESSFUL && target_h <= target_w) {
            dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
            res = ChangeDisplaySettingsExA(dev_ptr, &dm, nullptr, CDS_UPDATEREGISTRY, nullptr);
        }
        OMNI_LOG_ACT("ResolutionMatch: device='%s' stream=%u from=%ux%u to=%ux%u rc=%ld (%s)",
                      dev_ptr ? dev_ptr : "Primary", stream_id, old_w, old_h, target_w, target_h,
                      res, (res == DISP_CHANGE_SUCCESSFUL) ? "OK" : "FAILED");
        if (res == DISP_CHANGE_SUCCESSFUL) {
            std::printf("[Host] Dynamically matched display '%s' (stream %u) to Client native %ux%u\n",
                        dev_ptr ? dev_ptr : "Primary", stream_id, target_w, target_h);
            return true;
        }
        return false;
    }

private:
    static bool CheckTokenGroupsForSids(HANDLE hToken, PSID admin_sid, PSID rdp_sid) {
        // 1. Check via CheckTokenMembership on an impersonation copy (resolves nested AD groups)
        HANDLE hImpToken = nullptr;
        if (DuplicateToken(hToken, SecurityImpersonation, &hImpToken) && hImpToken) {
            BOOL is_member = FALSE;
            if (admin_sid && CheckTokenMembership(hImpToken, admin_sid, &is_member) && is_member) {
                CloseHandle(hImpToken);
                return true;
            }
            is_member = FALSE;
            if (rdp_sid && CheckTokenMembership(hImpToken, rdp_sid, &is_member) && is_member) {
                CloseHandle(hImpToken);
                return true;
            }
            CloseHandle(hImpToken);
        }

        // 2. Inspect TokenGroups directly (handles UAC split-token SE_GROUP_USE_FOR_DENY_ONLY
        //    as well as Active Directory Domain Admins RID 512 / Enterprise Admins RID 519)
        DWORD needed = 0;
        GetTokenInformation(hToken, TokenGroups, nullptr, 0, &needed);
        if (needed == 0) return false;

        std::vector<uint8_t> buf(needed);
        auto* groups = reinterpret_cast<TOKEN_GROUPS*>(buf.data());
        if (!GetTokenInformation(hToken, TokenGroups, groups, needed, &needed)) {
            return false;
        }

        for (DWORD i = 0; i < groups->GroupCount; ++i) {
            PSID sid = groups->Groups[i].Sid;
            DWORD attr = groups->Groups[i].Attributes;
            if (!IsValidSid(sid)) continue;

            // Accept enabled groups or UAC-filtered Administrator group (SE_GROUP_USE_FOR_DENY_ONLY)
            if ((attr & SE_GROUP_ENABLED) || (attr & SE_GROUP_USE_FOR_DENY_ONLY)) {
                if ((admin_sid && EqualSid(sid, admin_sid)) ||
                    (rdp_sid && EqualSid(sid, rdp_sid))) {
                    return true;
                }

                // Also recognize Active Directory Domain Admins (RID 512) & Enterprise Admins (RID 519)
                PUCHAR sub_count = GetSidSubAuthorityCount(sid);
                if (sub_count && *sub_count >= 2) {
                    DWORD last_rid = *GetSidSubAuthority(sid, *sub_count - 1);
                    if (last_rid == DOMAIN_GROUP_RID_ADMINS ||
                        last_rid == DOMAIN_GROUP_RID_ENTERPRISE_ADMINS) {
                        return true;
                    }
                }
            }
        }
        return false;
    }

    static bool IsUserInAdminOrRdpGroup(HANDLE hToken) {
        BYTE admin_sid_buf[SECURITY_MAX_SID_SIZE];
        BYTE rdp_sid_buf[SECURITY_MAX_SID_SIZE];
        DWORD admin_sz = sizeof(admin_sid_buf);
        DWORD rdp_sz = sizeof(rdp_sid_buf);

        PSID admin_sid = CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admin_sid_buf, &admin_sz)
            ? reinterpret_cast<PSID>(admin_sid_buf) : nullptr;
        PSID rdp_sid = CreateWellKnownSid(WinBuiltinRemoteDesktopUsersSid, nullptr, rdp_sid_buf, &rdp_sz)
            ? reinterpret_cast<PSID>(rdp_sid_buf) : nullptr;

        if (CheckTokenGroupsForSids(hToken, admin_sid, rdp_sid)) {
            return true;
        }

        // Also check UAC linked token if present
        TOKEN_LINKED_TOKEN linked = {};
        DWORD len = 0;
        if (GetTokenInformation(hToken, TokenLinkedToken, &linked, sizeof(linked), &len) && linked.LinkedToken) {
            bool ok = CheckTokenGroupsForSids(linked.LinkedToken, admin_sid, rdp_sid);
            CloseHandle(linked.LinkedToken);
            if (ok) return true;
        }

        return false;
    }

    static inline std::mutex s_mutex_;
    static inline std::string s_active_user_;
    static inline std::function<void()> s_disconnect_cb_;
};

struct ActiveSessionConflict {
    bool has_conflict = false;
    bool is_rdp_session = false;
    bool same_user_rdp_active = false;
    bool no_active_session = false;
    DWORD target_session_id = 0xFFFFFFFF;
    std::string active_username;
};

inline ActiveSessionConflict EvaluateActiveSessionConflict(
    uint8_t session_mode,
    const std::string& incoming_user,
    DWORD console_sid,
    const std::string& console_user,
    bool console_locked,
    DWORD active_rdp_sid,
    const std::string& active_rdp_user,
    bool omni_rd_session_active = false) {
    ActiveSessionConflict out;
    // Any active Windows RDP session (mstsc) will be disconnected on handover to Console,
    // so ALWAYS trigger the warning + approval prompt (even for the same user!).
    if (active_rdp_sid != 0xFFFFFFFF && active_rdp_sid != 0) {
        out.has_conflict = true;
        out.is_rdp_session = true;
        out.same_user_rdp_active =
            (session_mode == SESSION_MODE_RDP_LOGON &&
             !incoming_user.empty() &&
             !active_rdp_user.empty() &&
             HostSessionManager::UsersMatch(active_rdp_user, incoming_user));
        out.target_session_id = active_rdp_sid;
        out.active_username = !active_rdp_user.empty() ? active_rdp_user : "Windows RDP User";
        return out;
    }

    if (session_mode != SESSION_MODE_RDP_LOGON) {
        // Mirror Active Console Session requires an active logged-in unlocked session
        // (physically on Console, via Windows RDP, or via this tool), and ALWAYS prompts Host to accept.
        if (console_sid != 0xFFFFFFFF && console_sid != 0 && !console_locked &&
            (!console_user.empty() || omni_rd_session_active)) {
            out.has_conflict = true;
            out.is_rdp_session = false;
            out.target_session_id = console_sid;
            out.active_username = !console_user.empty() ? console_user : "Omni RD User";
            return out;
        }
        out.no_active_session = true;
        return out;
    }

    if (console_sid != 0xFFFFFFFF && console_sid != 0 && !console_user.empty() && !console_locked) {
        if (!HostSessionManager::UsersMatch(console_user, incoming_user)) {
            out.has_conflict = true;
            out.is_rdp_session = false;
            out.target_session_id = console_sid;
            out.active_username = console_user;
        }
    }
    return out;
}

// Thread-safe state machine for pending remote access / mirror approval (Approve / Deny / Timeout).
class HostAccessRequestCoordinator {
public:
    static constexpr int64_t kAutoApproveTimeoutMs = 30000;
    static constexpr int64_t kMirrorApproveTimeoutMs = 60000;

    enum class PollOutcome {
        Pending = 0,
        Approved = 1,
        Denied = 2,
        TimedOut = 3
    };

    struct PollResult {
        PollOutcome outcome = PollOutcome::Pending;
        bool spawned_new_prompt = false;
        uint64_t request_seq = 0;
        uint8_t remaining_sec = 30;
    };

    PollResult BeginOrPollRequest(
        const std::string& request_key,
        int64_t now_ms,
        int64_t timeout_ms = kAutoApproveTimeoutMs,
        bool auto_approve_on_timeout = true) {
        std::lock_guard<std::mutex> lk(mtx_);
        int64_t effective_timeout = (timeout_ms >= 5000 && timeout_ms <= 120000) ? timeout_ms : kAutoApproveTimeoutMs;
        if (active_ && request_key_ != request_key) {
            // Stale unanswered request beyond its deadline or superseded by a newer client attempt
            if ((now_ms - started_ms_) > (timeout_ms_ + 10000) ||
                (now_ms - last_poll_ms_) > 8000) {
                active_ = false;
            }
        }

        PollResult res;
        if (!active_ &&
            !last_approved_key_.empty() &&
            last_approved_key_ == request_key &&
            now_ms >= last_approved_ms_ &&
            (now_ms - last_approved_ms_) <= 10000) {
            res.outcome = PollOutcome::Approved;
            res.request_seq = request_seq_;
            res.remaining_sec = 0;
            return res;
        }

        if (!active_ || request_key_ != request_key) {
            active_ = true;
            request_key_ = request_key;
            started_ms_ = now_ms;
            last_poll_ms_ = now_ms;
            timeout_ms_ = effective_timeout;
            auto_approve_ = auto_approve_on_timeout;
            verdict_ = PollOutcome::Pending;
            request_seq_++;
            res.spawned_new_prompt = true;
        } else {
            last_poll_ms_ = now_ms;
        }

        res.request_seq = request_seq_;
        if (verdict_ == PollOutcome::Denied) {
            res.outcome = PollOutcome::Denied;
            res.remaining_sec = 0;
            active_ = false;
            last_approved_key_.clear();
            return res;
        }

        if (verdict_ == PollOutcome::TimedOut) {
            res.outcome = PollOutcome::TimedOut;
            res.remaining_sec = 0;
            active_ = false;
            last_approved_key_.clear();
            return res;
        }

        int64_t elapsed_ms = std::max<int64_t>(0, now_ms - started_ms_);
        if (verdict_ == PollOutcome::Approved) {
            res.outcome = PollOutcome::Approved;
            res.remaining_sec = 0;
            active_ = false;
            last_approved_key_ = request_key;
            last_approved_ms_ = now_ms;
            return res;
        }

        if (elapsed_ms >= timeout_ms_) {
            if (auto_approve_) {
                res.outcome = PollOutcome::Approved;
                res.remaining_sec = 0;
                active_ = false;
                last_approved_key_ = request_key;
                last_approved_ms_ = now_ms;
            } else {
                res.outcome = PollOutcome::TimedOut;
                res.remaining_sec = 0;
                active_ = false;
                last_approved_key_.clear();
            }
            return res;
        }

        int64_t rem_ms = timeout_ms_ - elapsed_ms;
        int64_t max_sec = std::max<int64_t>(1, timeout_ms_ / 1000);
        res.outcome = PollOutcome::Pending;
        res.remaining_sec = static_cast<uint8_t>(std::clamp<int64_t>((rem_ms + 999) / 1000, 1, max_sec));
        return res;
    }

    bool IsRecentlyApproved(const std::string& request_key, int64_t now_ms) const {
        std::lock_guard<std::mutex> lk(mtx_);
        return !last_approved_key_.empty() &&
               last_approved_key_ == request_key &&
               now_ms >= last_approved_ms_ &&
               (now_ms - last_approved_ms_) <= 10000;
    }

    void SubmitDecision(uint64_t request_seq, bool approve) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (active_ && request_seq_ == request_seq) {
            verdict_ = approve ? PollOutcome::Approved : PollOutcome::Denied;
        }
    }

    void SubmitTimeoutDecision(uint64_t request_seq) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (active_ && request_seq_ == request_seq && verdict_ == PollOutcome::Pending) {
            verdict_ = auto_approve_ ? PollOutcome::Approved : PollOutcome::TimedOut;
        }
    }

    bool IsPromptStillPending(uint64_t request_seq, int64_t now_ms) const {
        std::lock_guard<std::mutex> lk(mtx_);
        if (!active_ || request_seq_ != request_seq) return false;
        if (verdict_ != PollOutcome::Pending) return false;
        if ((now_ms - started_ms_) >= timeout_ms_) return false;
        if ((now_ms - last_poll_ms_) > 8000) return false;
        return true;
    }

private:
    mutable std::mutex mtx_;
    bool active_ = false;
    std::string request_key_;
    int64_t started_ms_ = 0;
    int64_t last_poll_ms_ = 0;
    int64_t timeout_ms_ = kAutoApproveTimeoutMs;
    bool auto_approve_ = true;
    uint64_t request_seq_ = 0;
    PollOutcome verdict_ = PollOutcome::Pending;
    std::string last_approved_key_;
    int64_t last_approved_ms_ = 0;
};

} // namespace omni::host
