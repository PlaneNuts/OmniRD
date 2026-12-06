#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <aclapi.h>
#include <bcrypt.h>
#include <sddl.h>
#include <shlobj.h>

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "advapi32.lib")

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace omni::common {

constexpr const char* kConnStringPrefix = "OMNI3-";
constexpr uint32_t kConnStringPbkdf2Iters = 10000;

struct HostExpiryPreset {
    const char* label;
    int64_t     ttl_seconds;
};

inline constexpr HostExpiryPreset kHostExpiryPresets[] = {
    { "5 min",    300 },
    { "15 min",   900 },
    { "30 min",   1800 },
    { "1 hour",   3600 },
    { "2 hours",  7200 },
    { "4 hours",  14400 },
    { "8 hours",  28800 },
    { "12 hours", 43200 },
    { "24 hours", 86400 },
    { "3 days",   259200 },
    { "7 days",   604800 },
    { "30 days",  2592000 },
};
inline constexpr size_t kHostExpiryPresetCount = sizeof(kHostExpiryPresets) / sizeof(kHostExpiryPresets[0]);
inline constexpr int    kHostExpiryDefaultIdx  = 1; // 15 min

struct ConnectionStringOptions {
    std::string host_name;
    std::string host_ip;
    uint16_t    input_port = 48011;
    uint16_t    video_port = 48010;
    bool        one_time = true;
    int64_t     ttl_seconds = 900; // 15 min default; <=0 means no expiry
    std::string passcode;          // optional passcode protection
};

struct DecodedConnectionString {
    std::string host_name;
    std::string host_ip;
    uint16_t    input_port = 48011;
    uint16_t    video_port = 48010;
    int64_t     expires_epoch = 0; // 0 = no expiration
    bool        one_time = true;
    bool        passcode_protected = false;
    std::string invite_id;         // 16 hex chars
    std::string invite_secret;     // 32 hex chars
};

struct HostInviteRecord {
    std::string invite_id;
    std::string secret_hash;
    int64_t     created_epoch = 0;
    int64_t     expires_epoch = 0; // 0 = no expiration
    uint32_t    max_uses = 1;      // 1 = one-time, 0 = unlimited until expired/revoked
    uint32_t    uses_count = 0;
    bool        require_passcode = false;
    bool        revoked = false;
    uint64_t    seq = 0;
    std::string summary;
};

struct TrustedClientRecord {
    std::string client_id;
    std::string client_name;
    std::string client_ip;
    std::string client_info;
    std::string connection_type;
    std::string token_hash;
    int64_t     token_expires_epoch = 0; // 0 = no expiration; >0 = copied from invite Time Limit
    uint32_t    token_max_uses = 0;      // 0 = unlimited until expired/revoked; 1 = one-time use
    uint32_t    token_uses_count = 0;
    int64_t     paired_epoch = 0;
    int64_t     last_connected_epoch = 0;
    std::string last_connected_str;
    uint32_t    session_count = 1;
};

struct HostTrustStore {
    uint64_t next_seq = 1;
    std::vector<HostInviteRecord> invites;
    std::vector<TrustedClientRecord> clients;
    std::map<std::string, uint64_t> revoked_client_seqs;
};

inline std::mutex& GetHostTrustFileMutex() {
    static std::mutex mtx;
    return mtx;
}

inline std::string SanitizeTrustField(std::string s) {
    s.erase(std::remove_if(s.begin(), s.end(), [](unsigned char c) {
        return c == '\r' || c == '\n' || c == '|' || c == '[' || c == ']';
    }), s.end());
    return s;
}

inline std::string SanitizeClientId(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (std::isalnum(c) || c == '-' || c == '_') {
            out.push_back(static_cast<char>(std::tolower(c)));
        }
    }
    return out;
}

inline std::string FormatTrustTimestamp(int64_t epoch_sec) {
    if (epoch_sec <= 0) return "Never";
    std::time_t tt = static_cast<std::time_t>(epoch_sec);
    std::tm tm_buf = {};
    if (localtime_s(&tm_buf, &tt) != 0) return "Unknown";
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
                  tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
                  tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec);
    return std::string(buf);
}

inline bool GenerateRandomBytes(uint8_t* out, size_t len) {
    if (!out || len == 0) return true;
    return BCRYPT_SUCCESS(BCryptGenRandom(
        nullptr, out, static_cast<ULONG>(len), BCRYPT_USE_SYSTEM_PREFERRED_RNG));
}

inline std::string BytesToHex(const uint8_t* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[(data[i] >> 4) & 0xF]);
        out.push_back(kHex[data[i] & 0xF]);
    }
    return out;
}

inline std::string GenerateRandomHex(size_t num_bytes) {
    std::vector<uint8_t> buf(num_bytes, 0);
    GenerateRandomBytes(buf.data(), buf.size());
    return BytesToHex(buf.data(), buf.size());
}

inline bool ComputeSha256(const void* data, size_t len, uint8_t out_hash[32]) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) {
        return false;
    }
    bool ok = false;
    DWORD hash_len = 0, cb = 0;
    if (BCRYPT_SUCCESS(BCryptGetProperty(hAlg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hash_len), sizeof(DWORD), &cb, 0)) &&
        hash_len == 32 &&
        BCRYPT_SUCCESS(BCryptCreateHash(hAlg, &hHash, nullptr, 0, nullptr, 0, 0))) {
        if ((len == 0 || BCRYPT_SUCCESS(BCryptHashData(hHash, static_cast<PUCHAR>(const_cast<void*>(data)), static_cast<ULONG>(len), 0))) &&
            BCRYPT_SUCCESS(BCryptFinishHash(hHash, out_hash, 32, 0))) {
            ok = true;
        }
        BCryptDestroyHash(hHash);
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

inline std::string ComputeSha256Hex(const std::string& input) {
    uint8_t digest[32] = {};
    if (!ComputeSha256(input.data(), input.size(), digest)) return "";
    return BytesToHex(digest, sizeof(digest));
}

inline bool ConstantTimeEquals(const std::string& a, const std::string& b) {
    if (a.size() != b.size() || a.empty()) return false;
    volatile unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0;
}

inline bool DeriveKeyPbkdf2Sha256(const std::string& passcode,
                                  const uint8_t salt[16],
                                  uint32_t iterations,
                                  uint8_t out_key[32]) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(
            &hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG))) {
        return false;
    }
    NTSTATUS st = BCryptDeriveKeyPBKDF2(
        hAlg,
        reinterpret_cast<PUCHAR>(const_cast<char*>(passcode.data())),
        static_cast<ULONG>(passcode.size()),
        const_cast<PUCHAR>(salt),
        16,
        static_cast<ULONGLONG>(iterations),
        out_key,
        32,
        0);
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return BCRYPT_SUCCESS(st);
}

inline bool Aes256GcmEncrypt(const uint8_t key[32],
                             const uint8_t nonce[12],
                             const uint8_t* aad, size_t aad_len,
                             const uint8_t* pt, size_t pt_len,
                             std::vector<uint8_t>& out_ct,
                             uint8_t out_tag[16]) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_KEY_HANDLE hKey = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_AES_ALGORITHM, nullptr, 0))) {
        return false;
    }
    bool ok = false;
    if (BCRYPT_SUCCESS(BCryptSetProperty(
            hAlg, BCRYPT_CHAINING_MODE,
            reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
            sizeof(BCRYPT_CHAIN_MODE_GCM), 0)) &&
        BCRYPT_SUCCESS(BCryptGenerateSymmetricKey(
            hAlg, &hKey, nullptr, 0, const_cast<PUCHAR>(key), 32, 0))) {
        BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO auth_info;
        BCRYPT_INIT_AUTH_MODE_INFO(auth_info);
        auth_info.pbNonce = const_cast<PUCHAR>(nonce);
        auth_info.cbNonce = 12;
        auth_info.pbAuthData = const_cast<PUCHAR>(aad);
        auth_info.cbAuthData = static_cast<ULONG>(aad_len);
        auth_info.pbTag = out_tag;
        auth_info.cbTag = 16;

        out_ct.resize(pt_len);
        ULONG written = 0;
        NTSTATUS st = BCryptEncrypt(
            hKey,
            const_cast<PUCHAR>(pt),
            static_cast<ULONG>(pt_len),
            &auth_info,
            nullptr, 0,
            out_ct.empty() ? nullptr : out_ct.data(),
            static_cast<ULONG>(out_ct.size()),
            &written,
            0);
        if (BCRYPT_SUCCESS(st)) {
            out_ct.resize(written);
            ok = true;
        }
        BCryptDestroyKey(hKey);
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

inline bool Aes256GcmDecrypt(const uint8_t key[32],
                             const uint8_t nonce[12],
                             const uint8_t* aad, size_t aad_len,
                             const uint8_t* ct, size_t ct_len,
                             const uint8_t tag[16],
                             std::vector<uint8_t>& out_pt) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_KEY_HANDLE hKey = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_AES_ALGORITHM, nullptr, 0))) {
        return false;
    }
    bool ok = false;
    if (BCRYPT_SUCCESS(BCryptSetProperty(
            hAlg, BCRYPT_CHAINING_MODE,
            reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
            sizeof(BCRYPT_CHAIN_MODE_GCM), 0)) &&
        BCRYPT_SUCCESS(BCryptGenerateSymmetricKey(
            hAlg, &hKey, nullptr, 0, const_cast<PUCHAR>(key), 32, 0))) {
        BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO auth_info;
        BCRYPT_INIT_AUTH_MODE_INFO(auth_info);
        auth_info.pbNonce = const_cast<PUCHAR>(nonce);
        auth_info.cbNonce = 12;
        auth_info.pbAuthData = const_cast<PUCHAR>(aad);
        auth_info.cbAuthData = static_cast<ULONG>(aad_len);
        auth_info.pbTag = const_cast<PUCHAR>(tag);
        auth_info.cbTag = 16;

        out_pt.resize(ct_len);
        ULONG written = 0;
        NTSTATUS st = BCryptDecrypt(
            hKey,
            const_cast<PUCHAR>(ct),
            static_cast<ULONG>(ct_len),
            &auth_info,
            nullptr, 0,
            out_pt.empty() ? nullptr : out_pt.data(),
            static_cast<ULONG>(out_pt.size()),
            &written,
            0);
        if (BCRYPT_SUCCESS(st)) {
            out_pt.resize(written);
            ok = true;
        }
        BCryptDestroyKey(hKey);
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

inline std::string Base64UrlEncode(const uint8_t* data, size_t len) {
    static constexpr char kAlpha[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t b0 = data[i];
        uint32_t b1 = (i + 1 < len) ? data[i + 1] : 0;
        uint32_t b2 = (i + 2 < len) ? data[i + 2] : 0;
        uint32_t trip = (b0 << 16) | (b1 << 8) | b2;
        out.push_back(kAlpha[(trip >> 18) & 0x3F]);
        out.push_back(kAlpha[(trip >> 12) & 0x3F]);
        if (i + 1 < len) out.push_back(kAlpha[(trip >> 6) & 0x3F]);
        if (i + 2 < len) out.push_back(kAlpha[trip & 0x3F]);
    }
    return out;
}

inline bool Base64UrlDecode(const std::string& in, std::vector<uint8_t>& out) {
    out.clear();
    if (in.empty()) return false;
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return 26 + (c - 'a');
        if (c >= '0' && c <= '9') return 52 + (c - '0');
        if (c == '-' || c == '+') return 62;
        if (c == '_' || c == '/') return 63;
        return -1;
    };
    uint32_t accum = 0;
    int bits = 0;
    for (char c : in) {
        if (c == '=') break;
        int v = val(c);
        if (v < 0) return false;
        accum = (accum << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((accum >> bits) & 0xFF));
        }
    }
    return !out.empty();
}

inline std::string TrimConnStringToken(std::string s) {
    auto is_ws = [](unsigned char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };
    while (!s.empty() && is_ws(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && is_ws(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s;
}

inline bool InspectConnectionString(const std::string& raw_token,
                                    bool& out_requires_passcode,
                                    std::string& out_error) {
    out_requires_passcode = false;
    out_error.clear();
    std::string tok = TrimConnStringToken(raw_token);
    if (tok.rfind(kConnStringPrefix, 0) != 0) {
        out_error = "Invalid Connection String (must start with 'OMNI3-').";
        return false;
    }
    std::vector<uint8_t> env;
    if (!Base64UrlDecode(tok.substr(std::strlen(kConnStringPrefix)), env)) {
        out_error = "Connection String is malformed or incomplete.";
        return false;
    }
    // Header: magic(4) + flags(1) + salt(16) + iv(12) + tag(16) = 49 bytes minimum
    if (env.size() < 49 || std::memcmp(env.data(), "OMN3", 4) != 0) {
        out_error = "Unrecognized or corrupted Connection String format.";
        return false;
    }
    out_requires_passcode = ((env[4] & 0x01) != 0);
    return true;
}

inline bool EncodeConnectionString(const DecodedConnectionString& payload_in,
                                   const std::string& passcode,
                                   std::string& out_token,
                                   std::string& out_error) {
    out_token.clear();
    out_error.clear();
    if (payload_in.host_ip.empty() || payload_in.invite_id.size() != 16 || payload_in.invite_secret.size() != 32) {
        out_error = "Invalid invite parameters for Connection String.";
        return false;
    }

    std::string hip = payload_in.host_ip.substr(0, 63);
    std::string hname = payload_in.host_name.substr(0, 63);

    // Build inner payload buffer
    std::vector<uint8_t> pt;
    pt.push_back(1); // payload version
    pt.push_back(payload_in.one_time ? 0x01 : 0x00);
    auto push_u16 = [&](uint16_t v) {
        pt.push_back(static_cast<uint8_t>(v & 0xFF));
        pt.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    };
    push_u16(payload_in.input_port);
    push_u16(payload_in.video_port);
    for (int i = 0; i < 8; ++i) {
        pt.push_back(static_cast<uint8_t>((static_cast<uint64_t>(payload_in.expires_epoch) >> (i * 8)) & 0xFF));
    }
    pt.insert(pt.end(), payload_in.invite_id.begin(), payload_in.invite_id.end());
    pt.insert(pt.end(), payload_in.invite_secret.begin(), payload_in.invite_secret.end());
    pt.push_back(static_cast<uint8_t>(hip.size()));
    pt.insert(pt.end(), hip.begin(), hip.end());
    pt.push_back(static_cast<uint8_t>(hname.size()));
    pt.insert(pt.end(), hname.begin(), hname.end());

    const bool has_pass = !passcode.empty();
    uint8_t env_flags = has_pass ? 0x01 : 0x00;
    uint8_t salt[16] = {};
    uint8_t iv[12] = {};
    uint8_t tag[16] = {};
    GenerateRandomBytes(salt, sizeof(salt));
    GenerateRandomBytes(iv, sizeof(iv));

    uint8_t aad[33] = {};
    std::memcpy(aad, "OMN3", 4);
    aad[4] = env_flags;
    std::memcpy(aad + 5, salt, 16);
    std::memcpy(aad + 21, iv, 12);

    std::vector<uint8_t> body;
    if (has_pass) {
        uint8_t key[32] = {};
        if (!DeriveKeyPbkdf2Sha256(passcode, salt, kConnStringPbkdf2Iters, key)) {
            out_error = "Failed to derive encryption key.";
            return false;
        }
        bool enc_ok = Aes256GcmEncrypt(key, iv, aad, sizeof(aad), pt.data(), pt.size(), body, tag);
        SecureZeroMemory(key, sizeof(key));
        if (!enc_ok) {
            out_error = "Failed to encrypt Connection String.";
            return false;
        }
    } else {
        body = pt;
        std::vector<uint8_t> mac_in;
        mac_in.insert(mac_in.end(), aad, aad + sizeof(aad));
        mac_in.insert(mac_in.end(), body.begin(), body.end());
        uint8_t hash[32] = {};
        if (!ComputeSha256(mac_in.data(), mac_in.size(), hash)) {
            out_error = "Failed to sign Connection String.";
            return false;
        }
        std::memcpy(tag, hash, 16);
    }

    std::vector<uint8_t> env;
    env.reserve(49 + body.size());
    env.insert(env.end(), aad, aad + sizeof(aad));
    env.insert(env.end(), tag, tag + 16);
    env.insert(env.end(), body.begin(), body.end());

    out_token = std::string(kConnStringPrefix) + Base64UrlEncode(env.data(), env.size());
    return true;
}

inline bool DecodeConnectionString(const std::string& raw_token,
                                   const std::string& passcode,
                                   DecodedConnectionString& out,
                                   std::string& out_error,
                                   int64_t now_epoch = 0) {
    out = DecodedConnectionString{};
    out_error.clear();

    std::string tok = TrimConnStringToken(raw_token);
    if (tok.rfind(kConnStringPrefix, 0) != 0) {
        out_error = "Invalid Connection String (must start with 'OMNI3-').";
        return false;
    }
    std::vector<uint8_t> env;
    if (!Base64UrlDecode(tok.substr(std::strlen(kConnStringPrefix)), env) ||
        env.size() < 49 || std::memcmp(env.data(), "OMN3", 4) != 0) {
        out_error = "Corrupted or invalid Connection String.";
        return false;
    }

    const uint8_t env_flags = env[4];
    const bool has_pass = ((env_flags & 0x01) != 0);
    const uint8_t* aad = env.data();
    const uint8_t* salt = env.data() + 5;
    const uint8_t* iv = env.data() + 21;
    const uint8_t* tag = env.data() + 33;
    const uint8_t* body = env.data() + 49;
    const size_t body_len = env.size() - 49;

    std::vector<uint8_t> pt;
    if (has_pass) {
        if (passcode.empty()) {
            out_error = "This Connection String requires a passcode.";
            return false;
        }
        uint8_t key[32] = {};
        if (!DeriveKeyPbkdf2Sha256(passcode, salt, kConnStringPbkdf2Iters, key)) {
            out_error = "Failed to derive passcode key.";
            return false;
        }
        bool dec_ok = Aes256GcmDecrypt(key, iv, aad, 33, body, body_len, tag, pt);
        SecureZeroMemory(key, sizeof(key));
        if (!dec_ok) {
            out_error = "Incorrect passcode or corrupted Connection String.";
            return false;
        }
    } else {
        std::vector<uint8_t> mac_in;
        mac_in.insert(mac_in.end(), aad, aad + 33);
        mac_in.insert(mac_in.end(), body, body + body_len);
        uint8_t hash[32] = {};
        if (!ComputeSha256(mac_in.data(), mac_in.size(), hash)) {
            out_error = "Integrity verification failed.";
            return false;
        }
        volatile uint8_t diff = 0;
        for (int i = 0; i < 16; ++i) diff |= (hash[i] ^ tag[i]);
        if (diff != 0) {
            out_error = "Connection String checksum mismatch (copy error or corrupted text).";
            return false;
        }
        pt.assign(body, body + body_len);
    }

    // Minimum inner payload: ver(1) + flags(1) + u16(2) + u16(2) + i64(8) + id(16) + sec(32) + ip_len(1) + name_len(1) = 64 bytes
    if (pt.size() < 64 || pt[0] != 1) {
        out_error = "Unsupported Connection String payload version.";
        return false;
    }

    size_t pos = 1;
    out.one_time = ((pt[pos++] & 0x01) != 0);
    out.passcode_protected = has_pass;
    out.input_port = static_cast<uint16_t>(pt[pos]) | (static_cast<uint16_t>(pt[pos + 1]) << 8);
    pos += 2;
    out.video_port = static_cast<uint16_t>(pt[pos]) | (static_cast<uint16_t>(pt[pos + 1]) << 8);
    pos += 2;
    uint64_t exp_u64 = 0;
    for (int i = 0; i < 8; ++i) {
        exp_u64 |= (static_cast<uint64_t>(pt[pos + i]) << (i * 8));
    }
    pos += 8;
    out.expires_epoch = static_cast<int64_t>(exp_u64);
    out.invite_id.assign(reinterpret_cast<const char*>(pt.data() + pos), 16);
    pos += 16;
    out.invite_secret.assign(reinterpret_cast<const char*>(pt.data() + pos), 32);
    pos += 32;

    if (pos >= pt.size()) {
        out_error = "Malformed Host IP in Connection String.";
        return false;
    }
    uint8_t ip_len = pt[pos++];
    if (pos + ip_len >= pt.size() + 1 || ip_len == 0) {
        out_error = "Invalid Host IP length in Connection String.";
        return false;
    }
    out.host_ip.assign(reinterpret_cast<const char*>(pt.data() + pos), ip_len);
    pos += ip_len;

    if (pos >= pt.size()) {
        out_error = "Malformed Host Name in Connection String.";
        return false;
    }
    uint8_t name_len = pt[pos++];
    if (pos + name_len > pt.size()) {
        out_error = "Invalid Host Name length in Connection String.";
        return false;
    }
    out.host_name.assign(reinterpret_cast<const char*>(pt.data() + pos), name_len);

    int64_t check_now = (now_epoch > 0) ? now_epoch : static_cast<int64_t>(std::time(nullptr));
    if (out.expires_epoch > 0 && check_now > out.expires_epoch) {
        out_error = "This Connection String expired on " + FormatTrustTimestamp(out.expires_epoch) +
                    ". Generate a new one on the Host.";
        return false;
    }
    return true;
}

inline std::string GetDefaultHostTrustPath() {
    char prog_data[MAX_PATH] = {};
    std::string base = "C:\\ProgramData";
    if (GetEnvironmentVariableA("ProgramData", prog_data, sizeof(prog_data)) > 0 && prog_data[0] != '\0') {
        base = prog_data;
    }
    std::string dir = base + "\\Omni_RD";
    CreateDirectoryA(dir.c_str(), nullptr);
    return dir + "\\host_trust.ini";
}

inline void EnsureSharedFileAcl(const std::string& path) {
    // Restrict shared trust state to SYSTEM, Administrators, and Interactive Users (no Everyone/Network/Guest NULL DACL)
    PSECURITY_DESCRIPTOR psd = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorA(
            "D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;IU)",
            SDDL_REVISION_1, &psd, nullptr) && psd) {
        SetFileSecurityA(path.c_str(), DACL_SECURITY_INFORMATION, psd);
        LocalFree(psd);
    }
}

inline std::string GetDefaultClientIdentityPath() {
    char base[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathA(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, base)) && base[0] != '\0') {
        std::string dir = std::string(base) + "\\Omni_RD";
        CreateDirectoryA(dir.c_str(), nullptr);
        return dir + "\\client_identity.ini";
    }
    return "client_identity.ini";
}

inline std::string GetOrCreateClientId(const std::string& path = GetDefaultClientIdentityPath()) {
    static std::mutex id_mtx;
    std::lock_guard<std::mutex> lk(id_mtx);

    {
        std::ifstream in(path);
        if (in.is_open()) {
            std::string line;
            while (std::getline(in, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.rfind("client_id=", 0) == 0) {
                    std::string cid = SanitizeClientId(line.substr(10));
                    if (cid.size() >= 12) return cid;
                }
            }
        }
    }

    size_t sl = path.find_last_of("\\/");
    if (sl != std::string::npos) {
        CreateDirectoryA(path.substr(0, sl).c_str(), nullptr);
    }
    std::string fresh_id = "omni_c_" + GenerateRandomHex(12); // 31 chars (< 40 wire limit)
    std::ofstream out(path, std::ios::trunc);
    if (out.is_open()) {
        out << "client_id=" << fresh_id << "\n";
    }
    return fresh_id;
}

inline HostTrustStore LoadHostTrustStoreUnlocked(const std::string& path) {
    HostTrustStore store;
    std::ifstream in(path);
    if (!in.is_open()) return store;

    enum class Sec { None, Meta, Invite, Client, Revoked };
    Sec sec = Sec::None;
    HostInviteRecord cur_inv;
    TrustedClientRecord cur_cli;
    bool has_inv = false;
    bool has_cli = false;

    auto flush = [&]() {
        if (has_inv && !cur_inv.invite_id.empty()) {
            store.invites.push_back(cur_inv);
        }
        if (has_cli && !cur_cli.client_id.empty()) {
            store.clients.push_back(cur_cli);
        }
        cur_inv = HostInviteRecord{};
        cur_cli = TrustedClientRecord{};
        has_inv = false;
        has_cli = false;
    };

    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;

        if (line.front() == '[' && line.back() == ']') {
            flush();
            std::string s = line.substr(1, line.size() - 2);
            if (_stricmp(s.c_str(), "Meta") == 0) {
                sec = Sec::Meta;
            } else if (_strnicmp(s.c_str(), "Invite.", 7) == 0) {
                sec = Sec::Invite;
                cur_inv.invite_id = s.substr(7);
                has_inv = true;
            } else if (_strnicmp(s.c_str(), "Client.", 7) == 0) {
                sec = Sec::Client;
                cur_cli.client_id = SanitizeClientId(s.substr(7));
                has_cli = true;
            } else if (_stricmp(s.c_str(), "RevokedClients") == 0) {
                sec = Sec::Revoked;
            } else {
                sec = Sec::None;
            }
            continue;
        }

        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);

        if (sec == Sec::Meta) {
            if (k == "next_seq") {
                uint64_t n = _strtoui64(v.c_str(), nullptr, 10);
                if (n >= 1) store.next_seq = n;
            }
        } else if (sec == Sec::Invite && has_inv) {
            if (k == "secret_hash")           cur_inv.secret_hash = v;
            else if (k == "created_epoch")    cur_inv.created_epoch = _strtoi64(v.c_str(), nullptr, 10);
            else if (k == "expires_epoch")    cur_inv.expires_epoch = _strtoi64(v.c_str(), nullptr, 10);
            else if (k == "max_uses")         cur_inv.max_uses = static_cast<uint32_t>(std::strtoul(v.c_str(), nullptr, 10));
            else if (k == "uses_count")       cur_inv.uses_count = static_cast<uint32_t>(std::strtoul(v.c_str(), nullptr, 10));
            else if (k == "require_passcode") cur_inv.require_passcode = (v == "1");
            else if (k == "revoked")          cur_inv.revoked = (v == "1");
            else if (k == "seq")              cur_inv.seq = _strtoui64(v.c_str(), nullptr, 10);
            else if (k == "summary")          cur_inv.summary = v;
        } else if (sec == Sec::Client && has_cli) {
            if (k == "name")             cur_cli.client_name = v;
            else if (k == "ip")          cur_cli.client_ip = v;
            else if (k == "info")        cur_cli.client_info = v;
            else if (k == "type")        cur_cli.connection_type = v;
            else if (k == "token_hash")    cur_cli.token_hash = v;
            else if (k == "token_expires") cur_cli.token_expires_epoch = _strtoi64(v.c_str(), nullptr, 10);
            else if (k == "token_max_uses") cur_cli.token_max_uses = static_cast<uint32_t>(std::strtoul(v.c_str(), nullptr, 10));
            else if (k == "token_uses_count") cur_cli.token_uses_count = static_cast<uint32_t>(std::strtoul(v.c_str(), nullptr, 10));
            else if (k == "paired_epoch")  cur_cli.paired_epoch = _strtoi64(v.c_str(), nullptr, 10);
            else if (k == "last_epoch")  cur_cli.last_connected_epoch = _strtoi64(v.c_str(), nullptr, 10);
            else if (k == "last_str")    cur_cli.last_connected_str = v;
            else if (k == "count")       cur_cli.session_count = std::max<uint32_t>(1, static_cast<uint32_t>(std::strtoul(v.c_str(), nullptr, 10)));
        } else if (sec == Sec::Revoked) {
            std::string cid = SanitizeClientId(k);
            if (!cid.empty()) {
                store.revoked_client_seqs[cid] = _strtoui64(v.c_str(), nullptr, 10);
            }
        }
    }
    flush();

    std::sort(store.clients.begin(), store.clients.end(), [](const TrustedClientRecord& a, const TrustedClientRecord& b) {
        return a.last_connected_epoch > b.last_connected_epoch;
    });
    return store;
}

inline bool SaveHostTrustStoreUnlocked(const HostTrustStore& store, const std::string& path) {
    size_t sl = path.find_last_of("\\/");
    if (sl != std::string::npos) {
        CreateDirectoryA(path.substr(0, sl).c_str(), nullptr);
    }

    std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out.is_open()) return false;

        out << "# Omni_RD v3.0.0 Host Trust & Connection String Store\n";
        out << "[Meta]\n";
        out << "next_seq=" << store.next_seq << "\n\n";

        for (const auto& inv : store.invites) {
            if (inv.invite_id.empty()) continue;
            out << "[Invite." << SanitizeTrustField(inv.invite_id) << "]\n";
            out << "secret_hash=" << SanitizeTrustField(inv.secret_hash) << "\n";
            out << "created_epoch=" << inv.created_epoch << "\n";
            out << "expires_epoch=" << inv.expires_epoch << "\n";
            out << "max_uses=" << inv.max_uses << "\n";
            out << "uses_count=" << inv.uses_count << "\n";
            out << "require_passcode=" << (inv.require_passcode ? 1 : 0) << "\n";
            out << "revoked=" << (inv.revoked ? 1 : 0) << "\n";
            out << "seq=" << inv.seq << "\n";
            out << "summary=" << SanitizeTrustField(inv.summary) << "\n\n";
        }

        for (const auto& c : store.clients) {
            if (c.client_id.empty()) continue;
            out << "[Client." << SanitizeClientId(c.client_id) << "]\n";
            out << "name=" << SanitizeTrustField(c.client_name) << "\n";
            out << "ip=" << SanitizeTrustField(c.client_ip) << "\n";
            out << "info=" << SanitizeTrustField(c.client_info) << "\n";
            out << "type=" << SanitizeTrustField(c.connection_type) << "\n";
            out << "token_hash=" << SanitizeTrustField(c.token_hash) << "\n";
            out << "token_expires=" << c.token_expires_epoch << "\n";
            out << "token_max_uses=" << c.token_max_uses << "\n";
            out << "token_uses_count=" << c.token_uses_count << "\n";
            out << "paired_epoch=" << c.paired_epoch << "\n";
            out << "last_epoch=" << c.last_connected_epoch << "\n";
            out << "last_str=" << SanitizeTrustField(c.last_connected_str) << "\n";
            out << "count=" << c.session_count << "\n\n";
        }

        out << "[RevokedClients]\n";
        for (const auto& kv : store.revoked_client_seqs) {
            out << SanitizeClientId(kv.first) << "=" << kv.second << "\n";
        }
        out.flush();
        if (!out.good()) return false;
    }

    if (!MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        // Fallback when standard user UI updates a SYSTEM-owned file whose DACL grants write
        // but directory rename/replace is denied: write directly in place.
        std::ifstream src_in(tmp, std::ios::binary);
        std::ofstream dst_out(path, std::ios::binary | std::ios::trunc);
        if (!src_in.is_open() || !dst_out.is_open()) {
            DeleteFileA(tmp.c_str());
            return false;
        }
        dst_out << src_in.rdbuf();
        dst_out.flush();
        bool ok = dst_out.good();
        src_in.close();
        dst_out.close();
        DeleteFileA(tmp.c_str());
        if (!ok) return false;
    }
    EnsureSharedFileAcl(path);
    return true;
}

inline bool IsTrustedClientRecordActiveOrValid(const TrustedClientRecord& c,
                                               bool is_online,
                                               int64_t now_epoch = 0) {
    if (is_online) return true;
    if (c.token_hash.empty()) return false;
    if (c.token_max_uses > 0 && c.token_uses_count >= c.token_max_uses) return false;
    if (c.token_expires_epoch > 0) {
        if (now_epoch <= 0) now_epoch = static_cast<int64_t>(std::time(nullptr));
        if (now_epoch > c.token_expires_epoch) return false;
    }
    return true;
}

inline HostTrustStore LoadHostTrustStore(const std::string& path = GetDefaultHostTrustPath()) {
    std::lock_guard<std::mutex> lk(GetHostTrustFileMutex());
    return LoadHostTrustStoreUnlocked(path);
}

inline bool CreateAndStoreHostInvite(const ConnectionStringOptions& opts,
                                     std::string& out_conn_string,
                                     std::string& out_summary,
                                     std::string& out_error,
                                     const std::string& trust_path = GetDefaultHostTrustPath(),
                                     int64_t now_epoch = 0) {
    out_conn_string.clear();
    out_summary.clear();
    out_error.clear();

    if (opts.host_ip.empty()) {
        out_error = "Host LAN IP is unavailable.";
        return false;
    }

    const int64_t now = (now_epoch > 0) ? now_epoch : static_cast<int64_t>(std::time(nullptr));
    DecodedConnectionString payload;
    payload.host_name = opts.host_name.empty() ? "Omni-Host" : opts.host_name;
    payload.host_ip = opts.host_ip;
    payload.input_port = opts.input_port > 0 ? opts.input_port : 48011;
    payload.video_port = opts.video_port > 0 ? opts.video_port : 48010;
    payload.one_time = opts.one_time;
    payload.expires_epoch = (opts.ttl_seconds > 0) ? (now + opts.ttl_seconds) : 0;
    payload.passcode_protected = !opts.passcode.empty();
    payload.invite_id = GenerateRandomHex(8);      // 16 hex chars
    payload.invite_secret = GenerateRandomHex(16); // 32 hex chars

    if (!EncodeConnectionString(payload, opts.passcode, out_conn_string, out_error)) {
        return false;
    }

    std::string sum = opts.one_time ? "One-Time" : "Reusable";
    if (opts.ttl_seconds > 0) {
        if (opts.ttl_seconds >= 2 * 86400 && (opts.ttl_seconds % 86400) == 0) {
            sum += " | " + std::to_string(opts.ttl_seconds / 86400) + "d";
        } else if (opts.ttl_seconds >= 3600) {
            sum += " | " + std::to_string(opts.ttl_seconds / 3600) + "h";
        } else {
            sum += " | " + std::to_string(std::max<int64_t>(1, opts.ttl_seconds / 60)) + "m";
        }
    } else {
        sum += " | No Expiry";
    }
    if (!opts.passcode.empty()) {
        sum += " | Passcode";
    }
    out_summary = sum;

    std::lock_guard<std::mutex> lk(GetHostTrustFileMutex());
    HostTrustStore store = LoadHostTrustStoreUnlocked(trust_path);

    // Prune stale expired/spent invites older than 7 days to keep file compact
    store.invites.erase(
        std::remove_if(store.invites.begin(), store.invites.end(), [&](const HostInviteRecord& r) {
            if (r.expires_epoch > 0 && now > r.expires_epoch + 86400) return true;
            if (r.max_uses > 0 && r.uses_count >= r.max_uses && now > r.created_epoch + 86400) return true;
            return false;
        }),
        store.invites.end());

    HostInviteRecord rec;
    rec.invite_id = payload.invite_id;
    rec.secret_hash = ComputeSha256Hex(payload.invite_secret);
    rec.created_epoch = now;
    rec.expires_epoch = payload.expires_epoch;
    rec.max_uses = opts.one_time ? 1u : 0u;
    rec.uses_count = 0;
    rec.require_passcode = !opts.passcode.empty();
    rec.revoked = false;
    rec.seq = store.next_seq++;
    rec.summary = sum;
    store.invites.push_back(rec);

    if (!SaveHostTrustStoreUnlocked(store, trust_path)) {
        out_error = "Failed to save connection invite to " + trust_path;
        return false;
    }
    return true;
}

struct HostAuthCheckResult {
    bool        authorized = false;
    bool        used_invite = false;
    bool        client_was_rejected = false;
    std::string reason;
};

inline HostAuthCheckResult AuthorizeClientAttempt(const std::string& trust_path,
                                                  const std::string& raw_client_id,
                                                  const std::string& auth_token,
                                                  const std::string& invite_id,
                                                  const std::string& invite_secret,
                                                  int64_t now_epoch = 0) {
    HostAuthCheckResult res;
    const std::string cid = SanitizeClientId(raw_client_id);
    if (cid.size() < 6) {
        res.reason = "Missing Client identity. Update client and pair using a Connection String.";
        return res;
    }

    const int64_t now = (now_epoch > 0) ? now_epoch : static_cast<int64_t>(std::time(nullptr));
    std::lock_guard<std::mutex> lk(GetHostTrustFileMutex());
    const HostTrustStore store = LoadHostTrustStoreUnlocked(trust_path);

    uint64_t rev_seq = 0;
    auto rev_it = store.revoked_client_seqs.find(cid);
    if (rev_it != store.revoked_client_seqs.end()) {
        rev_seq = rev_it->second;
    }

    if (!invite_id.empty() && !invite_secret.empty()) {
        const HostInviteRecord* found = nullptr;
        for (const auto& inv : store.invites) {
            if (_stricmp(inv.invite_id.c_str(), invite_id.c_str()) == 0) {
                found = &inv;
                break;
            }
        }
        if (!found) {
            res.reason = "Connection String is not recognized by this Host.";
            return res;
        }
        if (rev_seq > 0 && found->seq < rev_seq) {
            res.client_was_rejected = true;
            res.reason = "This client was removed by the Host. Generate and use a new Connection String.";
            return res;
        }
        if (found->revoked) {
            res.reason = "This Connection String was revoked by the Host.";
            return res;
        }
        if (!ConstantTimeEquals(ComputeSha256Hex(invite_secret), found->secret_hash)) {
            res.reason = "Invalid Connection String secret.";
            return res;
        }
        if (found->expires_epoch > 0 && now > found->expires_epoch) {
            res.reason = "This Connection String has expired. Generate a new one on the Host.";
            return res;
        }
        if (found->max_uses > 0 && found->uses_count >= found->max_uses) {
            res.reason = "This one-time Connection String has already been used.";
            return res;
        }
        res.authorized = true;
        res.used_invite = true;
        res.reason = "Connection String verified.";
        return res;
    }

    if (!auth_token.empty()) {
        const std::string presented_hash = ComputeSha256Hex(auth_token);
        for (const auto& c : store.clients) {
            if (_stricmp(c.client_id.c_str(), cid.c_str()) == 0) {
                if (!c.token_hash.empty() && ConstantTimeEquals(presented_hash, c.token_hash)) {
                    if (c.token_expires_epoch > 0 && now > c.token_expires_epoch) {
                        res.client_was_rejected = true;
                        res.reason = "Your Connection String / trust token time limit has expired. Paste a new Connection String from the Host.";
                        return res;
                    }
                    if (c.token_max_uses > 0 && c.token_uses_count >= c.token_max_uses) {
                        res.client_was_rejected = true;
                        res.reason = "This one-time access token has already been used. Paste a new Connection String from the Host.";
                        return res;
                    }
                    res.authorized = true;
                    res.used_invite = false;
                    res.reason = "Trusted client verified.";
                    return res;
                }
                res.client_was_rejected = true;
                if (c.token_max_uses > 0 && c.token_uses_count >= c.token_max_uses) {
                    res.reason = "Your previous one-time access has already been used. Paste a new Connection String from the Host.";
                } else {
                    res.reason = "Saved trust token is no longer valid. Paste a new Connection String to reconnect.";
                }
                return res;
            }
        }
        res.client_was_rejected = true;
        res.reason = (rev_seq > 0)
            ? "This client was removed by the Host. A new Connection String is required to reconnect."
            : "This Host does not trust this client yet. Paste a Connection String generated on the Host.";
        return res;
    }

    res.reason = "Connection String required to pair with this Host.";
    return res;
}

inline bool CommitClientPairingAndSession(const std::string& trust_path,
                                          const std::string& raw_client_id,
                                          const std::string& client_name,
                                          const std::string& client_ip,
                                          const std::string& client_info,
                                          const std::string& conn_type,
                                          const std::string& used_invite_id,
                                          bool issue_new_token,
                                          std::string& out_issued_token,
                                          int64_t now_epoch = 0) {
    out_issued_token.clear();
    const std::string cid = SanitizeClientId(raw_client_id);
    if (cid.size() < 6) return false;

    const int64_t now = (now_epoch > 0) ? now_epoch : static_cast<int64_t>(std::time(nullptr));
    std::lock_guard<std::mutex> lk(GetHostTrustFileMutex());
    HostTrustStore store = LoadHostTrustStoreUnlocked(trust_path);

    bool have_inv = false;
    int64_t inv_expires = 0;
    uint32_t inv_max_uses = 0;
    if (!used_invite_id.empty()) {
        for (auto& inv : store.invites) {
            if (_stricmp(inv.invite_id.c_str(), used_invite_id.c_str()) == 0) {
                inv.uses_count++;
                have_inv = true;
                inv_expires = inv.expires_epoch;
                inv_max_uses = inv.max_uses;
                break;
            }
        }
    }

    const bool allow_persistent_token = issue_new_token && (!have_inv || inv_max_uses == 0);
    std::string new_token_hash;
    if (allow_persistent_token) {
        out_issued_token = GenerateRandomHex(32); // 64 hex chars (256-bit persistent trust token)
        new_token_hash = ComputeSha256Hex(out_issued_token);
    }

    bool updated = false;
    for (auto& c : store.clients) {
        if (_stricmp(c.client_id.c_str(), cid.c_str()) == 0) {
            c.client_name = client_name.empty() ? c.client_name : client_name;
            c.client_ip = client_ip;
            c.client_info = client_info;
            c.connection_type = conn_type;
            if (have_inv) {
                c.token_expires_epoch = inv_expires;
                c.token_max_uses = inv_max_uses;
                c.token_uses_count = 1;
                if (inv_max_uses > 0) {
                    c.token_hash.clear();
                } else if (!new_token_hash.empty()) {
                    c.token_hash = new_token_hash;
                }
            } else {
                if (!new_token_hash.empty()) {
                    c.token_hash = new_token_hash;
                }
                c.token_uses_count = std::max<uint32_t>(1, c.token_uses_count + 1);
            }
            c.last_connected_epoch = now;
            c.last_connected_str = FormatTrustTimestamp(now);
            c.session_count = std::max<uint32_t>(1, c.session_count + 1);
            updated = true;
            break;
        }
    }
    if (!updated) {
        if (!have_inv && new_token_hash.empty() && allow_persistent_token) {
            out_issued_token = GenerateRandomHex(32);
            new_token_hash = ComputeSha256Hex(out_issued_token);
        }
        TrustedClientRecord rec;
        rec.client_id = cid;
        rec.client_name = client_name.empty() ? client_ip : client_name;
        rec.client_ip = client_ip;
        rec.client_info = client_info;
        rec.connection_type = conn_type;
        rec.token_hash = new_token_hash;
        rec.token_expires_epoch = have_inv ? inv_expires : 0;
        rec.token_max_uses = have_inv ? inv_max_uses : 0;
        rec.token_uses_count = 1;
        rec.paired_epoch = now;
        rec.last_connected_epoch = now;
        rec.last_connected_str = FormatTrustTimestamp(now);
        rec.session_count = 1;
        store.clients.push_back(rec);
    }

    return SaveHostTrustStoreUnlocked(store, trust_path);
}

inline bool RejectAndRemoveTrustedClient(const std::string& trust_path,
                                         const std::string& raw_client_id) {
    const std::string cid = SanitizeClientId(raw_client_id);
    if (cid.empty()) return false;

    std::lock_guard<std::mutex> lk(GetHostTrustFileMutex());
    HostTrustStore store = LoadHostTrustStoreUnlocked(trust_path);
    store.clients.erase(
        std::remove_if(store.clients.begin(), store.clients.end(), [&](const TrustedClientRecord& c) {
            return _stricmp(c.client_id.c_str(), cid.c_str()) == 0;
        }),
        store.clients.end());
    store.revoked_client_seqs[cid] = store.next_seq++;
    return SaveHostTrustStoreUnlocked(store, trust_path);
}

} // namespace omni::common
