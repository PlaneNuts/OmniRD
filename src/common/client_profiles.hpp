#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <wincrypt.h>

#pragma comment(lib, "crypt32.lib")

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

#include "protocol.h"
#include "theme_manager.hpp"

namespace omni::common {

// Resolution preset IDs aligned with Client Launcher display mode dropdown
constexpr int kResPresetMatchNative = 0;
constexpr int kResPresetFullscreen  = 1;
constexpr int kResPreset1366x768    = 2;
constexpr int kResPreset1280x720    = 3;
constexpr int kResPreset1600x900    = 4;
constexpr int kResPreset1920x1080   = 5;
constexpr int kResPreset2560x1440   = 6;
constexpr int kResPreset3840x2160   = 7;
constexpr int kResPresetMax         = kResPreset3840x2160;

struct SavedHostProfile {
    std::string id;
    std::string custom_name;
    std::string host_ip = "127.0.0.1";
    uint16_t    video_port = DEFAULT_VIDEO_UDP_PORT;
    uint16_t    input_port = DEFAULT_INPUT_UDP_PORT;
    std::string access_code;
    bool        rdp_user_logon = true;
    std::string win_username;
    std::string encrypted_password_hex;
    std::string encrypted_trust_token_hex;
    bool        key_one_time = false;
    int64_t     key_expires_epoch = 0; // 0 = Perpetual (no expiry)
    int         num_monitors = 1;
    int         res_preset = kResPresetMatchNative;
    int         win_width = 1366;
    int         win_height = 768;
    bool        match_host_native = true;
    bool        start_fullscreen = false;
    bool        borderless = false;
    bool        enable_mic = true;
    bool        enable_webcam = true;
    bool        enable_host_audio = true;
    int         win_key_mode = 0; // 0=Fullscreen only, 1=On remote PC, 2=On this PC
    bool        enable_clipboard = true;
    bool        enable_printers = true;
    bool        enable_drives = false;
    std::string shared_drives = "*"; // "*" = all fixed drives, or e.g. "C,D"
    std::string preferred_webcam;    // empty = auto-select first available physical camera
    bool        enable_gamepad = true;
    bool        enable_ports = false;
    bool        enable_smart_card_webauthn = false;
    std::string usbip_bus_ids;       // comma-separated BusIDs, e.g. "1-2,1-4"
    bool        enable_location = false;
    bool        is_default = false;
};

struct ClientAppSettings {
    ThemePreference theme = ThemePreference::System;
    bool show_fps_hud = false;
    bool show_debug_console = false;
    bool enhanced_logging = false;
    bool minimize_to_tray = false;
    int  default_monitors = 1;
    int  default_res_preset = kResPresetMatchNative;
    bool default_borderless = false;
    bool default_enable_mic = true;
    bool default_enable_webcam = true;
    bool default_enable_host_audio = true;
    int  default_win_key_mode = 0;
    bool default_enable_clipboard = true;
    bool default_enable_printers = true;
    bool default_enable_drives = false;
    int  ini_version = 3;
};

inline std::string DpapiEncryptSecretToHex(const std::string& plaintext) {
    if (plaintext.empty()) return "";
    DATA_BLOB in_blob{};
    in_blob.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(plaintext.data()));
    in_blob.cbData = static_cast<DWORD>(plaintext.size());
    DATA_BLOB out_blob{};
    if (!CryptProtectData(&in_blob, L"OmniRD_AD", nullptr, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &out_blob) ||
        !out_blob.pbData || out_blob.cbData == 0) {
        return "";
    }
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string hex;
    hex.reserve(static_cast<size_t>(out_blob.cbData) * 2);
    for (DWORD i = 0; i < out_blob.cbData; ++i) {
        BYTE b = out_blob.pbData[i];
        hex.push_back(kHex[(b >> 4) & 0xF]);
        hex.push_back(kHex[b & 0xF]);
    }
    SecureZeroMemory(out_blob.pbData, out_blob.cbData);
    LocalFree(out_blob.pbData);
    return hex;
}

inline bool DpapiDecryptSecretFromHex(const std::string& hex, std::string& out_plaintext) {
    out_plaintext.clear();
    if (hex.empty() || (hex.size() & 1) != 0) return false;
    std::vector<BYTE> cipher(hex.size() / 2);
    auto hex_nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        return -1;
    };
    for (size_t i = 0; i < cipher.size(); ++i) {
        int hi = hex_nibble(hex[i * 2]);
        int lo = hex_nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        cipher[i] = static_cast<BYTE>((hi << 4) | lo);
    }
    DATA_BLOB in_blob{};
    in_blob.pbData = cipher.data();
    in_blob.cbData = static_cast<DWORD>(cipher.size());
    DATA_BLOB out_blob{};
    BOOL ok = CryptUnprotectData(&in_blob, nullptr, nullptr, nullptr, nullptr,
                                 CRYPTPROTECT_UI_FORBIDDEN, &out_blob);
    SecureZeroMemory(cipher.data(), cipher.size());
    if (!ok || !out_blob.pbData) return false;
    out_plaintext.assign(reinterpret_cast<const char*>(out_blob.pbData), out_blob.cbData);
    SecureZeroMemory(out_blob.pbData, out_blob.cbData);
    LocalFree(out_blob.pbData);
    return true;
}

struct ClientProfileStore {
    ClientAppSettings app_settings;
    std::vector<SavedHostProfile> hosts;
};

inline void ApplyResPresetToProfile(SavedHostProfile& p, int preset_idx) {
    p.res_preset = std::clamp(preset_idx, 0, kResPresetMax);
    p.match_host_native = (p.res_preset == kResPresetMatchNative);
    p.start_fullscreen  = (p.res_preset == kResPresetFullscreen);
    switch (p.res_preset) {
        case kResPresetFullscreen:
            p.win_width = 1920; p.win_height = 1080; p.borderless = true; break;
        case kResPreset1280x720:
            p.win_width = 1280; p.win_height = 720; break;
        case kResPreset1600x900:
            p.win_width = 1600; p.win_height = 900; break;
        case kResPreset1920x1080:
            p.win_width = 1920; p.win_height = 1080; break;
        case kResPreset2560x1440:
            p.win_width = 2560; p.win_height = 1440; break;
        case kResPreset3840x2160:
            p.win_width = 3840; p.win_height = 2160; break;
        default:
            p.win_width = 1366; p.win_height = 768; break;
    }
}

inline SavedHostProfile MakeDefaultProfileFromSettings(const ClientAppSettings& s) {
    SavedHostProfile p;
    p.num_monitors = std::clamp(s.default_monitors, 1, 4);
    p.borderless = s.default_borderless;
    p.enable_mic = s.default_enable_mic;
    p.enable_webcam = s.default_enable_webcam;
    p.enable_host_audio = s.default_enable_host_audio;
    p.win_key_mode = std::clamp(s.default_win_key_mode, 0, 2);
    p.enable_clipboard = s.default_enable_clipboard;
    p.enable_printers = s.default_enable_printers;
    p.enable_drives = s.default_enable_drives;
    ApplyResPresetToProfile(p, s.default_res_preset);
    if (s.default_res_preset != kResPresetFullscreen) {
        p.borderless = s.default_borderless;
    }
    return p;
}

inline std::string SanitizeIniValue(std::string val) {
    val.erase(std::remove_if(val.begin(), val.end(), [](unsigned char c) {
        return c == '\r' || c == '\n';
    }), val.end());
    return val;
}

inline std::string GenerateProfileId(const std::vector<SavedHostProfile>& existing,
                                     const std::string& hint) {
    std::string slug;
    for (unsigned char c : hint) {
        if (std::isalnum(c)) slug.push_back(static_cast<char>(std::tolower(c)));
        else if (!slug.empty() && slug.back() != '_') slug.push_back('_');
    }
    while (!slug.empty() && slug.back() == '_') slug.pop_back();
    if (slug.empty()) slug = "host";

    for (int n = 1; n < 10000; ++n) {
        std::string cand = (n == 1) ? slug : (slug + "_" + std::to_string(n));
        bool clash = false;
        for (const auto& h : existing) {
            if (_stricmp(h.id.c_str(), cand.c_str()) == 0) {
                clash = true;
                break;
            }
        }
        if (!clash) return cand;
    }
    return slug + "_x";
}

inline int FindHostIndexById(const std::vector<SavedHostProfile>& hosts, const std::string& id) {
    if (id.empty()) return -1;
    for (size_t i = 0; i < hosts.size(); ++i) {
        if (_stricmp(hosts[i].id.c_str(), id.c_str()) == 0) return static_cast<int>(i);
    }
    return -1;
}

inline int FindDefaultHostIndex(const std::vector<SavedHostProfile>& hosts) {
    for (size_t i = 0; i < hosts.size(); ++i) {
        if (hosts[i].is_default) return static_cast<int>(i);
    }
    return hosts.empty() ? -1 : 0;
}

inline std::string UpsertHostProfile(std::vector<SavedHostProfile>& hosts, SavedHostProfile profile) {
    if (profile.custom_name.empty()) {
        profile.custom_name = profile.host_ip.empty() ? "Unnamed Host" : profile.host_ip;
    }
    if (profile.id.empty()) {
        profile.id = GenerateProfileId(hosts, profile.custom_name);
    }
    profile.num_monitors = std::clamp(profile.num_monitors, 1, 4);

    if (profile.is_default || hosts.empty()) {
        profile.is_default = true;
        for (auto& h : hosts) h.is_default = false;
    }

    int idx = FindHostIndexById(hosts, profile.id);
    if (idx >= 0) {
        hosts[static_cast<size_t>(idx)] = profile;
    } else {
        hosts.push_back(profile);
    }
    return profile.id;
}

inline bool SetDefaultHostProfile(std::vector<SavedHostProfile>& hosts, const std::string& host_id) {
    int target = FindHostIndexById(hosts, host_id);
    if (target < 0) return false;
    for (size_t i = 0; i < hosts.size(); ++i) {
        hosts[i].is_default = (static_cast<int>(i) == target);
    }
    return true;
}

inline bool DeleteHostProfile(std::vector<SavedHostProfile>& hosts, const std::string& host_id) {
    int idx = FindHostIndexById(hosts, host_id);
    if (idx < 0) return false;
    bool was_default = hosts[static_cast<size_t>(idx)].is_default;
    hosts.erase(hosts.begin() + idx);
    if (was_default && !hosts.empty()) {
        hosts[0].is_default = true;
    }
    return true;
}

inline std::string GetDefaultClientProfilesPath() {
    return GetOmniUserConfigDir() + "\\client_profiles.ini";
}

inline ClientProfileStore LoadClientProfilesFromPath(const std::string& ini_path) {
    ClientProfileStore store;
    store.app_settings.theme = LoadThemePreference();

    std::ifstream in(ini_path);
    if (!in.is_open()) return store;

    enum class Sec { None, App, Host };
    Sec cur_sec = Sec::None;
    SavedHostProfile cur_host;
    bool has_host = false;
    int loaded_ini_ver = 1;

    auto flush_host = [&]() {
        if (has_host && (!cur_host.host_ip.empty() || !cur_host.custom_name.empty())) {
            if (cur_host.id.empty()) cur_host.id = GenerateProfileId(store.hosts, cur_host.custom_name);
            cur_host.num_monitors = std::clamp(cur_host.num_monitors, 1, 4);
            store.hosts.push_back(cur_host);
        }
        cur_host = SavedHostProfile{};
        has_host = false;
    };

    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;

        if (line.front() == '[' && line.back() == ']') {
            flush_host();
            std::string sec = line.substr(1, line.size() - 2);
            if (_stricmp(sec.c_str(), "app") == 0) {
                cur_sec = Sec::App;
            } else if (_strnicmp(sec.c_str(), "host.", 5) == 0) {
                cur_sec = Sec::Host;
                cur_host = MakeDefaultProfileFromSettings(store.app_settings);
                cur_host.id = SanitizeIniValue(sec.substr(5));
                has_host = true;
            } else {
                cur_sec = Sec::None;
            }
            continue;
        }

        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);

        auto to_bool = [](const std::string& s) {
            return (s == "1" || _stricmp(s.c_str(), "true") == 0);
        };

        if (cur_sec == Sec::App) {
            if (k == "theme")              store.app_settings.theme = ParseThemePreference(v);
            else if (k == "ini_ver")       loaded_ini_ver = std::atoi(v.c_str());
            else if (k == "show_fps_hud")  store.app_settings.show_fps_hud = to_bool(v);
            else if (k == "show_console")  store.app_settings.show_debug_console = to_bool(v);
            else if (k == "enhanced_log")  store.app_settings.enhanced_logging = to_bool(v);
            else if (k == "minimize_tray") store.app_settings.minimize_to_tray = to_bool(v);
            else if (k == "def_monitors")  store.app_settings.default_monitors = std::clamp(std::atoi(v.c_str()), 1, 4);
            else if (k == "def_preset")    store.app_settings.default_res_preset = std::clamp(std::atoi(v.c_str()), 0, kResPresetMax);
            else if (k == "def_borderless") store.app_settings.default_borderless = to_bool(v);
            else if (k == "def_mic")       store.app_settings.default_enable_mic = to_bool(v);
            else if (k == "def_webcam")    store.app_settings.default_enable_webcam = to_bool(v);
            else if (k == "def_host_audio") store.app_settings.default_enable_host_audio = to_bool(v);
            else if (k == "def_win_keys")  store.app_settings.default_win_key_mode = std::clamp(std::atoi(v.c_str()), 0, 2);
            else if (k == "def_clipboard") store.app_settings.default_enable_clipboard = to_bool(v);
            else if (k == "def_printers")  store.app_settings.default_enable_printers = to_bool(v);
            else if (k == "def_drives")    store.app_settings.default_enable_drives = to_bool(v);
        } else if (cur_sec == Sec::Host && has_host) {
            if (k == "custom_name")        cur_host.custom_name = v;
            else if (k == "host_ip")       cur_host.host_ip = v;
            else if (k == "video_port")    cur_host.video_port = static_cast<uint16_t>(std::atoi(v.c_str()));
            else if (k == "input_port")    cur_host.input_port = static_cast<uint16_t>(std::atoi(v.c_str()));
            else if (k == "access_code")   cur_host.access_code = v;
            else if (k == "rdp_user_logon") cur_host.rdp_user_logon = to_bool(v);
            else if (k == "win_username")  cur_host.win_username = v;
            else if (k == "ad_pass_dpapi") cur_host.encrypted_password_hex = v;
            else if (k == "trust_token_dpapi") cur_host.encrypted_trust_token_hex = v;
            else if (k == "key_one_time")  cur_host.key_one_time = to_bool(v);
            else if (k == "key_expires_epoch") cur_host.key_expires_epoch = _strtoi64(v.c_str(), nullptr, 10);
            else if (k == "num_monitors")  cur_host.num_monitors = std::clamp(std::atoi(v.c_str()), 1, 4);
            else if (k == "res_preset")    ApplyResPresetToProfile(cur_host, std::atoi(v.c_str()));
            else if (k == "win_width")     cur_host.win_width = std::max(640, std::atoi(v.c_str()));
            else if (k == "win_height")    cur_host.win_height = std::max(480, std::atoi(v.c_str()));
            else if (k == "match_native")  cur_host.match_host_native = to_bool(v);
            else if (k == "fullscreen")    cur_host.start_fullscreen = to_bool(v);
            else if (k == "borderless")    cur_host.borderless = to_bool(v);
            else if (k == "enable_mic")    cur_host.enable_mic = to_bool(v);
            else if (k == "enable_webcam") cur_host.enable_webcam = to_bool(v);
            else if (k == "enable_host_audio") cur_host.enable_host_audio = to_bool(v);
            else if (k == "win_key_mode")  cur_host.win_key_mode = std::clamp(std::atoi(v.c_str()), 0, 2);
            else if (k == "enable_clipboard") cur_host.enable_clipboard = to_bool(v);
            else if (k == "enable_printers") cur_host.enable_printers = to_bool(v);
            else if (k == "enable_drives") cur_host.enable_drives = to_bool(v);
            else if (k == "shared_drives") cur_host.shared_drives = v.empty() ? "*" : v;
            else if (k == "preferred_webcam") cur_host.preferred_webcam = v;
            else if (k == "enable_gamepad") cur_host.enable_gamepad = to_bool(v);
            else if (k == "enable_ports")  cur_host.enable_ports = to_bool(v);
            else if (k == "enable_sc_webauthn") cur_host.enable_smart_card_webauthn = to_bool(v);
            else if (k == "usbip_bus_ids") cur_host.usbip_bus_ids = v;
            else if (k == "enable_location") cur_host.enable_location = to_bool(v);
            else if (k == "is_default")    cur_host.is_default = to_bool(v);
        }
    }
    flush_host();
    if (loaded_ini_ver < 2) {
        // Migrate pre-v2.0.16 configs so local client webcam redirection defaults ON alongside mic & gamepads
        store.app_settings.default_enable_webcam = true;
        for (auto& h : store.hosts) {
            h.enable_webcam = true;
        }
    }
    if (loaded_ini_ver < 3) {
        // Migrate pre-v2.0.21 configs: audio playback, clipboard & printers default ON cleanly
        store.app_settings.default_enable_host_audio = true;
        store.app_settings.default_enable_clipboard = true;
        store.app_settings.default_enable_printers = true;
        store.app_settings.ini_version = 3;
    } else {
        store.app_settings.ini_version = loaded_ini_ver;
    }
    return store;
}

inline bool SaveClientProfilesToPath(const ClientProfileStore& store, const std::string& ini_path) {
    std::ofstream out(ini_path, std::ios::trunc);
    if (!out.is_open()) return false;

    const auto& s = store.app_settings;
    out << "[app]\n";
    out << "ini_ver=3\n";
    out << "theme=" << ThemePrefToString(s.theme) << "\n";
    out << "show_fps_hud=" << (s.show_fps_hud ? 1 : 0) << "\n";
    out << "show_console=" << (s.show_debug_console ? 1 : 0) << "\n";
    out << "enhanced_log=" << (s.enhanced_logging ? 1 : 0) << "\n";
    out << "minimize_tray=" << (s.minimize_to_tray ? 1 : 0) << "\n";
    out << "def_monitors=" << std::clamp(s.default_monitors, 1, 4) << "\n";
    out << "def_preset=" << std::clamp(s.default_res_preset, 0, kResPresetMax) << "\n";
    out << "def_borderless=" << (s.default_borderless ? 1 : 0) << "\n";
    out << "def_mic=" << (s.default_enable_mic ? 1 : 0) << "\n";
    out << "def_webcam=" << (s.default_enable_webcam ? 1 : 0) << "\n";
    out << "def_host_audio=" << (s.default_enable_host_audio ? 1 : 0) << "\n";
    out << "def_win_keys=" << std::clamp(s.default_win_key_mode, 0, 2) << "\n";
    out << "def_clipboard=" << (s.default_enable_clipboard ? 1 : 0) << "\n";
    out << "def_printers=" << (s.default_enable_printers ? 1 : 0) << "\n";
    out << "def_drives=" << (s.default_enable_drives ? 1 : 0) << "\n\n";

    for (const auto& h : store.hosts) {
        std::string id = h.id.empty() ? "host" : SanitizeIniValue(h.id);
        out << "[host." << id << "]\n";
        out << "custom_name=" << SanitizeIniValue(h.custom_name) << "\n";
        out << "host_ip=" << SanitizeIniValue(h.host_ip) << "\n";
        out << "video_port=" << h.video_port << "\n";
        out << "input_port=" << h.input_port << "\n";
        out << "access_code=" << SanitizeIniValue(h.access_code) << "\n";
        out << "rdp_user_logon=" << (h.rdp_user_logon ? 1 : 0) << "\n";
        out << "win_username=" << SanitizeIniValue(h.win_username) << "\n";
        if (!h.encrypted_password_hex.empty()) {
            out << "ad_pass_dpapi=" << SanitizeIniValue(h.encrypted_password_hex) << "\n";
        }
        if (!h.encrypted_trust_token_hex.empty()) {
            out << "trust_token_dpapi=" << SanitizeIniValue(h.encrypted_trust_token_hex) << "\n";
        }
        out << "key_one_time=" << (h.key_one_time ? 1 : 0) << "\n";
        out << "key_expires_epoch=" << h.key_expires_epoch << "\n";
        out << "num_monitors=" << std::clamp(h.num_monitors, 1, 4) << "\n";
        out << "res_preset=" << std::clamp(h.res_preset, 0, kResPresetMax) << "\n";
        out << "win_width=" << h.win_width << "\n";
        out << "win_height=" << h.win_height << "\n";
        out << "match_native=" << (h.match_host_native ? 1 : 0) << "\n";
        out << "fullscreen=" << (h.start_fullscreen ? 1 : 0) << "\n";
        out << "borderless=" << (h.borderless ? 1 : 0) << "\n";
        out << "enable_mic=" << (h.enable_mic ? 1 : 0) << "\n";
        out << "enable_webcam=" << (h.enable_webcam ? 1 : 0) << "\n";
        out << "enable_host_audio=" << (h.enable_host_audio ? 1 : 0) << "\n";
        out << "win_key_mode=" << std::clamp(h.win_key_mode, 0, 2) << "\n";
        out << "enable_clipboard=" << (h.enable_clipboard ? 1 : 0) << "\n";
        out << "enable_printers=" << (h.enable_printers ? 1 : 0) << "\n";
        out << "enable_drives=" << (h.enable_drives ? 1 : 0) << "\n";
        out << "shared_drives=" << SanitizeIniValue(h.shared_drives.empty() ? "*" : h.shared_drives) << "\n";
        if (!h.preferred_webcam.empty()) {
            out << "preferred_webcam=" << SanitizeIniValue(h.preferred_webcam) << "\n";
        }
        out << "enable_gamepad=" << (h.enable_gamepad ? 1 : 0) << "\n";
        out << "enable_ports=" << (h.enable_ports ? 1 : 0) << "\n";
        out << "enable_sc_webauthn=" << (h.enable_smart_card_webauthn ? 1 : 0) << "\n";
        if (!h.usbip_bus_ids.empty()) {
            out << "usbip_bus_ids=" << SanitizeIniValue(h.usbip_bus_ids) << "\n";
        }
        out << "enable_location=" << (h.enable_location ? 1 : 0) << "\n";
        out << "is_default=" << (h.is_default ? 1 : 0) << "\n\n";
    }
    return out.good();
}

inline std::string FormatProfileExpiryShort(int64_t epoch_sec) {
    if (epoch_sec <= 0) return "";
    std::time_t tt = static_cast<std::time_t>(epoch_sec);
    std::tm ltm{};
    if (localtime_s(&ltm, &tt) != 0) return "";
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d",
                  ltm.tm_year + 1900, ltm.tm_mon + 1, ltm.tm_mday,
                  ltm.tm_hour, ltm.tm_min);
    return std::string(buf);
}

inline std::string FormatSavedHostKeyBadge(const SavedHostProfile& h, int64_t now_epoch = 0) {
    if (now_epoch <= 0) {
        now_epoch = static_cast<int64_t>(std::time(nullptr));
    }
    const bool has_token = !h.encrypted_trust_token_hex.empty();
    const bool has_exp   = (h.key_expires_epoch > 0);
    const bool expired   = has_exp && (now_epoch > h.key_expires_epoch);
    if (has_token) {
        if (expired) return " [EXPIRED]";
        if (has_exp) return " [PAIRED | Exp " + FormatProfileExpiryShort(h.key_expires_epoch) + "]";
        return " [PAIRED | Perpetual]";
    }
    if (h.key_one_time) {
        if (expired) return " [ONE-TIME | EXPIRED]";
        if (has_exp) return " [ONE-TIME | Exp " + FormatProfileExpiryShort(h.key_expires_epoch) + "]";
        return " [ONE-TIME]";
    }
    if (has_exp) {
        if (expired) return " [EXPIRED]";
        return " [PAIR | Exp " + FormatProfileExpiryShort(h.key_expires_epoch) + "]";
    }
    return " [PAIR]";
}

} // namespace omni::common
