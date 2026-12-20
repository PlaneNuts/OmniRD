#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <dxgi.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <devguid.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "startup_manager.hpp"
#include "../common/display_migration.hpp"
#include "../common/window_layout_ledger.hpp"
#include "../common/window_diag_format.hpp"
#include "../common/h264_sps_parser.hpp"
#include "../common/logger.hpp"
#include "../common/protocol.h"

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "cfgmgr32.lib")

namespace omni::host {

using namespace std::chrono_literals;

enum class VddDeviceStatus {
    DEVICE_OK = 0,
    DEVICE_DISABLED,
    DEVICE_DRIVER_ERROR,
    DEVICE_RESTART_REQUIRED,
    DEVICE_NOT_INSTALLED,
    DEVICE_UNKNOWN
};

inline bool ContainsCaseInsensitive(const char* haystack, const char* needle) {
    if (!haystack || !needle || !*needle) return false;
    size_t nlen = std::strlen(needle);
    for (const char* p = haystack; *p; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               std::tolower(static_cast<unsigned char>(p[i])) == std::tolower(static_cast<unsigned char>(needle[i]))) {
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

inline const char* VddDeviceStatusToString(VddDeviceStatus st) {
    switch (st) {
        case VddDeviceStatus::DEVICE_OK:               return "DEVICE_OK";
        case VddDeviceStatus::DEVICE_DISABLED:         return "DEVICE_DISABLED";
        case VddDeviceStatus::DEVICE_DRIVER_ERROR:     return "DEVICE_DRIVER_ERROR";
        case VddDeviceStatus::DEVICE_RESTART_REQUIRED: return "DEVICE_RESTART_REQUIRED";
        case VddDeviceStatus::DEVICE_NOT_INSTALLED:    return "DEVICE_NOT_INSTALLED";
        default:                                       return "UNKNOWN";
    }
}

// ============================================================================
// RAII MttVDD (Virtual Display Driver / IddCx 1.10 HDR) Manager
// Configures vdd_settings.xml + HKLM\SOFTWARE\MikeTheTech\VirtualDisplayDriver,
// manages Root\MttVDD PnP lifecycle, enforces Extended Desktop topology,
// supports 10-bit/HDR10 Advanced Color, and preserves multi-monitor placement.
// ============================================================================
class ParsecVddManager {
public:
    static constexpr const char* kMttVddHardwareId = "Root\\MttVDD";
    static constexpr const char* kMttVddRegPath    = "SOFTWARE\\MikeTheTech\\VirtualDisplayDriver";

    static ParsecVddManager& Instance() {
        static ParsecVddManager s_instance;
        return s_instance;
    }

    ParsecVddManager() = default;
    ~ParsecVddManager() { Shutdown(); }

    ParsecVddManager(const ParsecVddManager&) = delete;
    ParsecVddManager& operator=(const ParsecVddManager&) = delete;

    static bool FindMttVddDevInst(DEVINST& out_devinst) {
        HDEVINFO dev_info = SetupDiGetClassDevsA(&GUID_DEVCLASS_DISPLAY, nullptr, nullptr, DIGCF_PRESENT);
        if (dev_info == INVALID_HANDLE_VALUE) {
            dev_info = SetupDiGetClassDevsA(&GUID_DEVCLASS_DISPLAY, nullptr, nullptr, 0);
        }
        if (dev_info == INVALID_HANDLE_VALUE) return false;

        bool found = false;
        SP_DEVINFO_DATA dev_data = {};
        dev_data.cbSize = sizeof(dev_data);
        for (DWORD idx = 0; SetupDiEnumDeviceInfo(dev_info, idx, &dev_data); ++idx) {
            char hw_buf[512] = {};
            if (SetupDiGetDeviceRegistryPropertyA(dev_info, &dev_data, SPDRP_HARDWAREID, nullptr,
                                                  reinterpret_cast<PBYTE>(hw_buf), sizeof(hw_buf) - 1, nullptr)) {
                for (const char* p = hw_buf; *p; p += std::strlen(p) + 1) {
                    if (ContainsCaseInsensitive(p, "MttVDD")) {
                        out_devinst = dev_data.DevInst;
                        found = true;
                        break;
                    }
                }
            }
            if (found) break;
        }
        SetupDiDestroyDeviceInfoList(dev_info);
        return found;
    }

    static std::string QueryInstalledMttDriverVersion() {
        HDEVINFO dev_info = SetupDiGetClassDevsA(&GUID_DEVCLASS_DISPLAY, nullptr, nullptr, DIGCF_PRESENT);
        if (dev_info == INVALID_HANDLE_VALUE) {
            dev_info = SetupDiGetClassDevsA(&GUID_DEVCLASS_DISPLAY, nullptr, nullptr, 0);
        }
        if (dev_info == INVALID_HANDLE_VALUE) return {};

        std::string version;
        SP_DEVINFO_DATA dev_data = {};
        dev_data.cbSize = sizeof(dev_data);
        for (DWORD idx = 0; SetupDiEnumDeviceInfo(dev_info, idx, &dev_data); ++idx) {
            char hw_buf[512] = {};
            bool is_mtt = false;
            if (SetupDiGetDeviceRegistryPropertyA(dev_info, &dev_data, SPDRP_HARDWAREID, nullptr,
                                                  reinterpret_cast<PBYTE>(hw_buf), sizeof(hw_buf) - 1, nullptr)) {
                for (const char* p = hw_buf; *p; p += std::strlen(p) + 1) {
                    if (ContainsCaseInsensitive(p, "MttVDD")) {
                        is_mtt = true;
                        break;
                    }
                }
            }
            if (!is_mtt) continue;

            char drv_key[256] = {};
            if (SetupDiGetDeviceRegistryPropertyA(dev_info, &dev_data, SPDRP_DRIVER, nullptr,
                                                  reinterpret_cast<PBYTE>(drv_key), sizeof(drv_key) - 1, nullptr) &&
                drv_key[0] != '\0') {
                std::string reg_path = std::string("SYSTEM\\CurrentControlSet\\Control\\Class\\") + drv_key;
                HKEY hKey = nullptr;
                if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, reg_path.c_str(), 0, KEY_READ, &hKey) == ERROR_SUCCESS && hKey) {
                    char ver_buf[128] = {};
                    DWORD sz = sizeof(ver_buf);
                    DWORD type = 0;
                    if (RegQueryValueExA(hKey, "DriverVersion", nullptr, &type,
                                         reinterpret_cast<LPBYTE>(ver_buf), &sz) == ERROR_SUCCESS &&
                        (type == REG_SZ || type == REG_EXPAND_SZ) && ver_buf[0] != '\0') {
                        version = ver_buf;
                    }
                    RegCloseKey(hKey);
                }
            }
            break;
        }
        SetupDiDestroyDeviceInfoList(dev_info);
        return version;
    }

    static bool IsDriverVersionAtLeast(const std::string& ver, int req_major, int req_minor) {
        if (ver.empty()) return false;
        int maj = 0, min = 0;
        if (sscanf_s(ver.c_str(), "%d.%d", &maj, &min) < 2) {
            return false;
        }
        return (maj > req_major) || (maj == req_major && min >= req_minor);
    }

    static VddDeviceStatus QueryMttDeviceStatus() {
        DEVINST devinst = 0;
        if (!FindMttVddDevInst(devinst)) {
            return VddDeviceStatus::DEVICE_NOT_INSTALLED;
        }
        ULONG status = 0, problem = 0;
        if (CM_Get_DevNode_Status(&status, &problem, devinst, 0) != CR_SUCCESS) {
            return VddDeviceStatus::DEVICE_UNKNOWN;
        }
        if ((status & DN_HAS_PROBLEM) != 0) {
            if (problem == CM_PROB_DISABLED) return VddDeviceStatus::DEVICE_DISABLED;
            if (problem == CM_PROB_NEED_RESTART) return VddDeviceStatus::DEVICE_RESTART_REQUIRED;
            return VddDeviceStatus::DEVICE_DRIVER_ERROR;
        }
        if ((status & DN_STARTED) != 0) {
            return VddDeviceStatus::DEVICE_OK;
        }
        return VddDeviceStatus::DEVICE_DISABLED;
    }

    static bool SetMttDeviceEnabled(bool enable) {
        DEVINST devinst = 0;
        if (!FindMttVddDevInst(devinst)) return false;
        CONFIGRET cr = CR_FAILURE;
        const int max_attempts = enable ? 2 : 4;
        for (int attempt = 0; attempt < max_attempts; ++attempt) {
            cr = enable
                ? CM_Enable_DevNode(devinst, 0)
                : CM_Disable_DevNode(devinst, CM_DISABLE_UI_NOT_OK);
            if (cr == CR_SUCCESS) {
                return true;
            }
            if (!enable && (cr == CR_REMOVE_VETOED || cr == CR_DEVLOADER_NOT_READY || cr == 0x00000017)) {
                std::this_thread::sleep_for(250ms);
                if (!FindMttVddDevInst(devinst)) return false;
                continue;
            }
            break;
        }
        OMNI_LOG_VDD(LOG_LEVEL_WARN, "CM_%s_DevNode(Root\\MttVDD) returned 0x%08lX",
                      enable ? "Enable" : "Disable", static_cast<unsigned long>(cr));
        return false;
    }

    static bool RestartMttDevice() {
        auto st = QueryMttDeviceStatus();
        if (st == VddDeviceStatus::DEVICE_NOT_INSTALLED) return false;
        if (st == VddDeviceStatus::DEVICE_OK) {
            SetMttDeviceEnabled(false);
            std::this_thread::sleep_for(300ms);
        }
        if (!SetMttDeviceEnabled(true)) {
            return false;
        }
        auto deadline = std::chrono::steady_clock::now() + 2500ms;
        while (std::chrono::steady_clock::now() < deadline) {
            if (QueryMttDeviceStatus() == VddDeviceStatus::DEVICE_OK) {
                return true;
            }
            std::this_thread::sleep_for(50ms);
        }
        return QueryMttDeviceStatus() == VddDeviceStatus::DEVICE_OK;
    }

    static std::string ResolveMttVddConfigDir() {
        // Prefer existing HKLM\SOFTWARE\MikeTheTech\VirtualDisplayDriver\VDDPATH if set
        HKEY hKey = nullptr;
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, kMttVddRegPath, 0, KEY_READ, &hKey) == ERROR_SUCCESS && hKey) {
            char buf[MAX_PATH] = {};
            DWORD sz = sizeof(buf);
            DWORD type = 0;
            if (RegQueryValueExA(hKey, "VDDPATH", nullptr, &type, reinterpret_cast<LPBYTE>(buf), &sz) == ERROR_SUCCESS &&
                (type == REG_SZ || type == REG_EXPAND_SZ) && buf[0] != '\0') {
                RegCloseKey(hKey);
                return std::string(buf);
            }
            RegCloseKey(hKey);
        }
        // Default to C:\ProgramData\Omni_RD\MttVDD and register VDDPATH so MttVDD.dll reads it
        char prog_data[MAX_PATH] = {};
        std::string base = "C:\\ProgramData";
        if (GetEnvironmentVariableA("ProgramData", prog_data, MAX_PATH) > 0 && prog_data[0] != '\0') {
            base = prog_data;
        }
        std::string dir = base + "\\Omni_RD\\MttVDD";
        CreateDirectoryA((base + "\\Omni_RD").c_str(), nullptr);
        CreateDirectoryA(dir.c_str(), nullptr);

        HKEY hWrite = nullptr;
        if (RegCreateKeyExA(HKEY_LOCAL_MACHINE, kMttVddRegPath, 0, nullptr, 0, KEY_WRITE, nullptr, &hWrite, nullptr) == ERROR_SUCCESS && hWrite) {
            RegSetValueExA(hWrite, "VDDPATH", 0, REG_SZ,
                           reinterpret_cast<const BYTE*>(dir.c_str()),
                           static_cast<DWORD>(dir.size() + 1));
            RegCloseKey(hWrite);
        }
        return dir;
    }

    static std::string DetectPrimaryHardwareGpuName() {
        IDXGIFactory1* factory = nullptr;
        if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) || !factory) {
            return "default";
        }
        std::string best = "default";
        IDXGIAdapter1* ad = nullptr;
        for (UINT idx = 0; factory->EnumAdapters1(idx, &ad) != DXGI_ERROR_NOT_FOUND; ++idx) {
            DXGI_ADAPTER_DESC1 desc = {};
            ad->GetDesc1(&desc);
            bool is_sw = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
            bool is_virt = (std::wcsstr(desc.Description, L"Virtual Display Driver") != nullptr) ||
                           (std::wcsstr(desc.Description, L"IddSampleDriver") != nullptr) ||
                           (std::wcsstr(desc.Description, L"MttVDD") != nullptr) ||
                           (std::wcsstr(desc.Description, L"Parsec") != nullptr) ||
                           (std::wcsstr(desc.Description, L"Basic Render Driver") != nullptr);
            if (!is_sw && !is_virt && desc.Description[0] != L'\0') {
                char utf8[128] = {};
                WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, utf8, sizeof(utf8), nullptr, nullptr);
                if (utf8[0] != '\0') {
                    best = utf8;
                    ad->Release();
                    break;
                }
            }
            ad->Release();
            ad = nullptr;
        }
        factory->Release();
        return best;
    }

    static std::string BuildMttConfigSignature(int monitor_count,
                                               bool hdr_enabled,
                                               const std::vector<std::pair<int, int>>& extra_resolutions) {
        std::string sig = "v8_26123_hwc1_1080p_n=" + std::to_string(std::clamp(monitor_count, 1, 4)) +
                          "_hdr=" + std::string(hdr_enabled ? "1" : "0");
        for (const auto& er : extra_resolutions) {
            if (er.first >= 640 && er.second >= 480) {
                sig += "_" + std::to_string(er.first) + "x" + std::to_string(er.second);
            }
        }
        return sig;
    }

    // Generates the official MttVDD 26.12.3 (IddCx 1.11 / multi-monitor per-display swapchain)
    // vdd_settings.xml payload. Keeps total modes compact (<= 45) and max refresh <= 144 Hz
    // for safe pixel-clock calculations across both HDR10 and non-HDR GPUs.
    static std::string BuildMttSettingsXmlContent(int monitor_count,
                                                  bool hdr_enabled,
                                                  const std::vector<std::pair<int, int>>& extra_resolutions = {}) {
        int clamped_count = std::clamp(monitor_count, 1, 4);
        std::string gpu_name = DetectPrimaryHardwareGpuName();

        // Keep 1920x1080 FIRST so MttVDD reports 1920x1080 as its native Mode 0 preferred resolution
        // (previously 1280x720 was first, causing newly attached virtual displays to boot at 720p).
        static const std::pair<int, int> kStandardRes[] = {
            { 1920, 1080 }, { 2560, 1440 }, { 3840, 2160 },
            { 1920, 1200 }, { 2560, 1080 }, { 2560, 1600 },
            { 3440, 1440 }, { 5120, 1440 }, { 1600,  900 },
            { 1366,  768 }, { 1280,  720 }
        };

        std::vector<std::pair<int, int>> all_res;
        for (const auto& r : kStandardRes) all_res.push_back(r);
        for (const auto& er : extra_resolutions) {
            // Keep pixel clock safe under 144 Hz (w*h*144 < 2^31 -> w*h <= 14.9M pixels, e.g. up to 5120x2880@120/144)
            uint64_t px = static_cast<uint64_t>(std::max(0, er.first)) * static_cast<uint64_t>(std::max(0, er.second));
            if (er.first >= 640 && er.second >= 480 && px <= 14'800'000ULL) {
                bool dup = false;
                for (const auto& existing : all_res) {
                    if (existing.first == er.first && existing.second == er.second) { dup = true; break; }
                }
                if (!dup) all_res.push_back(er);
            }
        }

        std::string xml;
        xml.reserve(2560);
        xml += "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n";
        xml += "<vdd_settings>\n";
        xml += "  <monitors>\n";
        xml += "    <count>" + std::to_string(clamped_count) + "</count>\n";
        xml += "  </monitors>\n";
        xml += "  <gpu>\n";
        xml += "    <friendlyname>" + gpu_name + "</friendlyname>\n";
        xml += "  </gpu>\n";
        xml += "  <global>\n";
        xml += "    <g_refresh_rate>60</g_refresh_rate>\n";
        xml += "    <g_refresh_rate>120</g_refresh_rate>\n";
        xml += "    <g_refresh_rate>144</g_refresh_rate>\n";
        xml += "  </global>\n";
        xml += "  <resolutions>\n";
        for (const auto& r : all_res) {
            xml += "    <resolution>\n";
            xml += "      <width>" + std::to_string(r.first) + "</width>\n";
            xml += "      <height>" + std::to_string(r.second) + "</height>\n";
            xml += "      <refresh_rate>60</refresh_rate>\n";
            xml += "    </resolution>\n";
        }
        xml += "  </resolutions>\n";
        // Match official MttVDD 26.12.3 XML sections (also backwards-compatible with EnabledQuery local-name lookup)
        xml += "  <logging>\n";
        xml += "    <SendLogsThroughPipe>false</SendLogsThroughPipe>\n";
        xml += "    <logging>false</logging>\n";
        xml += "    <debuglogging>false</debuglogging>\n";
        xml += "  </logging>\n";
        xml += "  <colour>\n";
        xml += "    <SDR10bit>false</SDR10bit>\n";
        xml += std::string("    <HDRPlus>") + (hdr_enabled ? "true" : "false") + "</HDRPlus>\n";
        xml += "    <ColourFormat>RGB</ColourFormat>\n";
        xml += "  </colour>\n";
        xml += "  <cursor>\n";
        xml += "    <HardwareCursor>true</HardwareCursor>\n";
        xml += "    <CursorMaxX>128</CursorMaxX>\n";
        xml += "    <CursorMaxY>128</CursorMaxY>\n";
        xml += "    <AlphaCursorSupport>true</AlphaCursorSupport>\n";
        xml += "    <XorCursorSupportLevel>2</XorCursorSupportLevel>\n";
        xml += "  </cursor>\n";
        xml += "  <edid>\n";
        xml += "    <CustomEdid>false</CustomEdid>\n";
        xml += "    <CustomDisplayId>false</CustomDisplayId>\n";
        xml += "    <PreventSpoof>false</PreventSpoof>\n";
        xml += "    <EdidCeaOverride>false</EdidCeaOverride>\n";
        xml += "  </edid>\n";
        xml += "  <iddcx>\n";
        xml += "    <D3D12SwapChain>true</D3D12SwapChain>\n";
        xml += "    <VirtualI2c>false</VirtualI2c>\n";
        xml += "    <StaticDesktopReencodeFrameCount>2</StaticDesktopReencodeFrameCount>\n";
        xml += "  </iddcx>\n";
        xml += "</vdd_settings>\n";
        return xml;
    }

    static bool DoesDiskMttXmlMatch(const std::string& desired_xml) {
        std::string xml_path = ResolveMttVddConfigDir() + "\\vdd_settings.xml";
        std::ifstream f(xml_path, std::ios::binary);
        if (!f.is_open()) return false;
        std::string cur((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        return cur == desired_xml;
    }

    static bool WriteMttSettingsXml(int monitor_count,
                                    bool hdr_enabled,
                                    const std::vector<std::pair<int, int>>& extra_resolutions = {},
                                    const std::string& override_dir = {}) {
        std::string dir = override_dir.empty() ? ResolveMttVddConfigDir() : override_dir;
        CreateDirectoryA(dir.c_str(), nullptr);
        std::string xml_path = dir + "\\vdd_settings.xml";
        std::string xml_content = BuildMttSettingsXmlContent(monitor_count, hdr_enabled, extra_resolutions);

        std::ofstream f(xml_path, std::ios::binary | std::ios::trunc);
        if (!f.is_open()) {
            OMNI_LOG_VDD(LOG_LEVEL_WARN, "Failed to write MttVDD settings XML at '%s'", xml_path.c_str());
            return false;
        }
        f.write(xml_content.data(), static_cast<std::streamsize>(xml_content.size()));
        f.close();

        // Mirror MttVDD 26.12.3 registry keys (HDRPLUS and SDR10BIT are mutually exclusive;
        // HARDWARECURSOR=1 keeps the Host cursor off the captured desktop plane so the remote
        // pointer never trails behind the local Client cursor; disable hot-path logging/pipe).
        if (!override_dir.empty()) {
            return true;
        }
        HKEY hKey = nullptr;
        if (RegCreateKeyExA(HKEY_LOCAL_MACHINE, kMttVddRegPath, 0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr) == ERROR_SUCCESS && hKey) {
            DWORD hdr_dw = hdr_enabled ? 1u : 0u;
            DWORD sdr10_dw = 0u;
            DWORD zero_dw = 0u;
            DWORD one_dw = 1u;
            DWORD reencode_dw = 2u;
            RegSetValueExA(hKey, "HDRPLUS", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&hdr_dw), sizeof(hdr_dw));
            RegSetValueExA(hKey, "SDR10BIT", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&sdr10_dw), sizeof(sdr10_dw));
            RegSetValueExA(hKey, "HARDWARECURSOR", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&one_dw), sizeof(one_dw));
            RegSetValueExA(hKey, "D3D12SWAPCHAIN", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&one_dw), sizeof(one_dw));
            RegSetValueExA(hKey, "STATICDESKTOPREENCODEFRAMECOUNT", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&reencode_dw), sizeof(reencode_dw));
            RegSetValueExA(hKey, "LOGS", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&zero_dw), sizeof(zero_dw));
            RegSetValueExA(hKey, "DEBUGLOGS", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&zero_dw), sizeof(zero_dw));
            RegSetValueExA(hKey, "SENDLOGSTHROUGHPIPE", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&zero_dw), sizeof(zero_dw));
            RegSetValueExA(hKey, "HDRPlus", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&hdr_dw), sizeof(hdr_dw));
            RegSetValueExA(hKey, "SDR10bit", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&sdr10_dw), sizeof(sdr10_dw));
            RegSetValueExA(hKey, "HardwareCursor", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&one_dw), sizeof(one_dw));
            RegSetValueExA(hKey, "HardwareCursorEnabled", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&one_dw), sizeof(one_dw));
            const char* fmt = "RGB";
            RegSetValueExA(hKey, "COLOURFORMAT", 0, REG_SZ, reinterpret_cast<const BYTE*>(fmt), 4);
            RegSetValueExA(hKey, "ColourFormat", 0, REG_SZ, reinterpret_cast<const BYTE*>(fmt), 4);
            RegCloseKey(hKey);
        }
        return true;
    }

    // Enables or disables Windows Advanced Color (HDR) on active MttVDD virtual displays via CCD API.
    static bool SetVirtualDisplaysHdrState(bool enable_hdr) {
        UINT32 num_paths = 0, num_modes = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &num_paths, &num_modes) != ERROR_SUCCESS || num_paths == 0) {
            return false;
        }
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(num_paths);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(num_modes);
        if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &num_paths, paths.data(), &num_modes, modes.data(), nullptr) != ERROR_SUCCESS) {
            return false;
        }
        paths.resize(num_paths);

        auto vdd_names = FindAllParsecDisplayNames(true);
        if (vdd_names.empty()) return false;

        bool any_changed = false;
        for (const auto& p : paths) {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME src_name = {};
            src_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            src_name.header.size = sizeof(src_name);
            src_name.header.adapterId = p.sourceInfo.adapterId;
            src_name.header.id = p.sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&src_name.header) != ERROR_SUCCESS) continue;

            char narrow[64] = {};
            WideCharToMultiByte(CP_ACP, 0, src_name.viewGdiDeviceName, -1, narrow, sizeof(narrow), nullptr, nullptr);
            bool is_vdd = false;
            for (const auto& vn : vdd_names) {
                if (_stricmp(vn.c_str(), narrow) == 0) { is_vdd = true; break; }
            }
            if (!is_vdd) continue;

            DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO get_ac = {};
            get_ac.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
            get_ac.header.size = sizeof(get_ac);
            get_ac.header.adapterId = p.targetInfo.adapterId;
            get_ac.header.id = p.targetInfo.id;
            if (DisplayConfigGetDeviceInfo(&get_ac.header) != ERROR_SUCCESS) continue;
            if (!get_ac.advancedColorSupported) continue;
            if (static_cast<bool>(get_ac.advancedColorEnabled) == enable_hdr) continue;

            DISPLAYCONFIG_SET_ADVANCED_COLOR_STATE set_ac = {};
            set_ac.header.type = DISPLAYCONFIG_DEVICE_INFO_SET_ADVANCED_COLOR_STATE;
            set_ac.header.size = sizeof(set_ac);
            set_ac.header.adapterId = p.targetInfo.adapterId;
            set_ac.header.id = p.targetInfo.id;
            set_ac.enableAdvancedColor = enable_hdr ? 1u : 0u;
            LONG rc = DisplayConfigSetDeviceInfo(&set_ac.header);
            OMNI_LOG_VDD(LOG_LEVEL_INFO, "SetAdvancedColor(%s, enable=%d) -> rc=%ld", narrow, enable_hdr ? 1 : 0, rc);
            if (rc == ERROR_SUCCESS) any_changed = true;
        }
        return any_changed;
    }

    void SetHdrDesired(bool enable_hdr) {
        std::lock_guard<std::mutex> lock(vdd_mutex_);
        hdr_desired_ = enable_hdr;
        SetVirtualDisplaysHdrState(enable_hdr);
    }

    bool IsHdrDesired() const {
        return hdr_desired_;
    }

    static bool IsRemoteRdpSessionActive() {
        if (GetSystemMetrics(SM_REMOTESESSION) != 0) {
            return true;
        }
        DISPLAY_DEVICEA dd = {};
        dd.cb = sizeof(dd);
        for (DWORD i = 0; EnumDisplayDevicesA(nullptr, i, &dd, 0); ++i) {
            if ((dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) &&
                ContainsCaseInsensitive(dd.DeviceString, "Remote Display Adapter")) {
                return true;
            }
            ZeroMemory(&dd, sizeof(dd));
            dd.cb = sizeof(dd);
        }
        return false;
    }

    void LogDiagnostics(const char* context, omni::common::LogLevel level = omni::common::LogLevel::Info) {
        auto dev_status = QueryMttDeviceStatus();
        OMNI_LOG_VDD(level, "[%s] MttVDD status=%s, configured_count=%d, hdr_desired=%d",
                      context ? context : "Diag",
                      VddDeviceStatusToString(dev_status),
                      configured_monitor_count_,
                      hdr_desired_ ? 1 : 0);

        DISPLAY_DEVICEA dd = {};
        dd.cb = sizeof(dd);
        for (DWORD i = 0; EnumDisplayDevicesA(nullptr, i, &dd, 0); ++i) {
            bool attached = (dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
            bool primary  = (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0;
            bool mirror   = (dd.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER) != 0;
            DEVMODEA cur = {};
            cur.dmSize = sizeof(cur);
            bool has_cur = EnumDisplaySettingsA(dd.DeviceName, ENUM_CURRENT_SETTINGS, &cur) != FALSE;
            OMNI_LOG_VDD(level, "  Adapter[%lu] dev='%s' str='%s' flags=0x%08lX (att=%d pri=%d mir=%d) cur=%lux%lu@%lu pos=(%ld,%ld)",
                          i, dd.DeviceName, dd.DeviceString, dd.StateFlags,
                          attached ? 1 : 0, primary ? 1 : 0, mirror ? 1 : 0,
                          has_cur ? cur.dmPelsWidth : 0, has_cur ? cur.dmPelsHeight : 0,
                          has_cur ? cur.dmDisplayFrequency : 0,
                          has_cur ? cur.dmPosition.x : 0, has_cur ? cur.dmPosition.y : 0);

            for (DWORD j = 0; j < 4; ++j) {
                DISPLAY_DEVICEA mon = {};
                mon.cb = sizeof(mon);
                if (!EnumDisplayDevicesA(dd.DeviceName, j, &mon, 0)) break;
                OMNI_LOG_VDD(level, "    Monitor[%lu] name='%s' str='%s' id='%s' flags=0x%08lX",
                              j, mon.DeviceName, mon.DeviceString, mon.DeviceID, mon.StateFlags);
            }
            ZeroMemory(&dd, sizeof(dd));
            dd.cb = sizeof(dd);
        }
    }

    struct NativeDisplayRect {
        std::string device_name;
        RECT rect{};
        DWORD hz = 60;
        bool is_primary = false;
        uint32_t dpi = 96;
        uint32_t taskbar_edge = omni::common::kTaskbarEdgeBottom;
        long taskbar_thickness = 0;
    };

    struct RdpLockPolicyDecision {
        bool should_lock_workstation = false;
        bool wait_for_winlogon_desktop = false;
        bool allow_virtual_only_now = false;
        bool enable_privacy_curtain = false;
    };

    // Pure geometry check: true if two display rectangles have non-zero overlapping area.
    static bool DoRectsIntersect(const RECT& a, const RECT& b) {
        LONG left = std::max(a.left, b.left);
        LONG top = std::max(a.top, b.top);
        LONG right = std::min(a.right, b.right);
        LONG bottom = std::min(a.bottom, b.bottom);
        return (right > left) && (bottom > top);
    }

    // Removes any native display rect that intersects an active Parsec Virtual Display rect
    // so LocalPrivacyCurtain never renders on top of a streamed Virtual Display.
    static std::vector<NativeDisplayRect> FilterNonOverlappingNativeRects(
        const std::vector<NativeDisplayRect>& native_rects,
        const std::vector<RECT>& virtual_rects) {
        std::vector<NativeDisplayRect> filtered;
        filtered.reserve(native_rects.size());
        for (const auto& nr : native_rects) {
            bool overlaps_virtual = false;
            for (const auto& vr : virtual_rects) {
                if (DoRectsIntersect(nr.rect, vr)) {
                    overlaps_virtual = true;
                    break;
                }
            }
            if (!overlaps_virtual) {
                filtered.push_back(nr);
            }
        }
        return filtered;
    }

    // Determines Host locking & virtual-only behavior when authenticating a Windows Logon session.
    // Virtual-only display isolation is ALWAYS engaged immediately (even before/at Winlogon) so
    // unlocking Windows remotely never exposes the unlocked desktop on local physical outputs.
    static RdpLockPolicyDecision ComputeRdpConnectPolicy(bool can_access_winlogon,
                                                         bool is_desktop_default) {
        RdpLockPolicyDecision decision;
        // Never lock the workstation or flash LocalPrivacyCurtain on initial connect:
        // attach virtual displays and detach local physical monitors directly so the host
        // screen is disconnected during the session. Workstation lock runs on disconnect
        // right before restoring the physical monitors.
        decision.should_lock_workstation = false;
        decision.wait_for_winlogon_desktop = false;
        decision.enable_privacy_curtain = false;
        if (!can_access_winlogon && !is_desktop_default) {
            decision.allow_virtual_only_now = false;
        } else {
            decision.allow_virtual_only_now = true;
        }
        return decision;
    }

    // Determines whether a low-level WH_MOUSE_LL / WH_KEYBOARD_LL event should be suppressed
    // while Privacy Mode / virtual-only isolation is active on WinSta0\Default.
    // Passes Omni_RD remote-injected SendInput() events (expected_omni_tag / is_injected_flag)
    // and suppresses raw local physical hardware / VM-console input.
    static constexpr DWORD GetPrivacyCurtainExStyle() {
        return WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT;
    }

    static bool ShouldRunWatchdogLedgerSweep(uint64_t tick_count, bool in_virtual_mode) {
        // In virtual mode the outer loop runs every 4th tick (6s), so % 8 runs cleanly every 12s
        // (previously % 7 collided with % 4 -> lcm(4,7)=28 ticks = 42s delay!).
        return in_virtual_mode ? ((tick_count % 8) == 0) : ((tick_count % 7) == 0);
    }

    static bool ShouldBlockLocalHardwareInput(bool privacy_input_lock_enabled,
                                              bool is_injected_flag,
                                              ULONG_PTR extra_info,
                                              ULONG_PTR expected_omni_tag) {
        if (!privacy_input_lock_enabled) return false;
        if (extra_info == expected_omni_tag || is_injected_flag) return false;
        return true;
    }

    static bool ShouldAbortSavedRdpSessionOnRdpTakeover(bool has_saved_session,
                                                        uint8_t saved_session_mode,
                                                        bool is_remote_rdp_session,
                                                        DWORD process_session_id,
                                                        DWORD active_console_session_id) {
        if (!has_saved_session) return false;
        if (saved_session_mode != SESSION_MODE_RDP_LOGON) return false;
        if (!is_remote_rdp_session) return false;
        if (active_console_session_id != 0xFFFFFFFF && process_session_id == active_console_session_id) {
            return false;
        }
        return true;
    }

    void SetPrivacyInputBlocked(bool blocked) {
        // Lock-free w.r.t. vdd_mutex_: LocalPrivacyCurtain uses its own atomic + message queue,
        // so UDP auth/input threads never stall behind display topology or MttVDD work.
        local_curtain_.SetLocalInputBlocked(blocked);
    }

    static std::vector<RECT> GetAttachedVirtualDisplayRects() {
        std::vector<RECT> rects;
        for (const auto& pdev : FindAllParsecDisplayNames(true)) {
            DEVMODEA dm = {};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsA(pdev.c_str(), ENUM_CURRENT_SETTINGS, &dm) &&
                dm.dmPelsWidth >= 640 && dm.dmPelsHeight >= 480) {
                RECT r = {
                    dm.dmPosition.x,
                    dm.dmPosition.y,
                    dm.dmPosition.x + static_cast<LONG>(dm.dmPelsWidth),
                    dm.dmPosition.y + static_cast<LONG>(dm.dmPelsHeight)
                };
                rects.push_back(r);
            }
        }
        return rects;
    }

    void ApplyPrivacyCurtainForNativeRectsLocked(const std::vector<NativeDisplayRect>& native_rects) {
        auto vrects = GetAttachedVirtualDisplayRects();
        auto safe_rects = FilterNonOverlappingNativeRects(native_rects, vrects);
        if (safe_rects.size() < native_rects.size()) {
            OMNI_LOG_VDD(LOG_LEVEL_WARN,
                          "Skipped %zu native rect(s) overlapping Parsec Virtual Displays from LocalPrivacyCurtain.",
                          native_rects.size() - safe_rects.size());
        }
        if (safe_rects.empty()) {
            local_curtain_.Clear();
        } else {
            // When Parsec virtual displays are attached, safe_rects are strictly disjoint from captured
            // monitors so an opaque privacy lock never leaks into the remote stream even if WDA fails.
            bool require_wda = vrects.empty();
            local_curtain_.Show(safe_rects, require_wda);
        }
    }

    // Pre-arms a local privacy shield on WinSta0\Default immediately on RDP_LOGON connect/unlock
    // transitions so physical outputs never flash a single unlocked desktop frame locally.
    void ArmPreUnlockPrivacyCurtain() {
        std::lock_guard<std::mutex> lock(vdd_mutex_);
        auto native_rects = FindNativeAttachedDisplayRects();
        if (native_rects.empty()) {
            local_curtain_.Clear();
            return;
        }
        auto vrects = GetAttachedVirtualDisplayRects();
        auto safe_rects = FilterNonOverlappingNativeRects(native_rects, vrects);
        if (!safe_rects.empty()) {
            local_curtain_.Show(safe_rects, vrects.empty());
        }
    }

    static std::vector<NativeDisplayRect> FindNativeAttachedDisplayRects() {
        std::vector<NativeDisplayRect> res;
        DISPLAY_DEVICEA dd = {};
        dd.cb = sizeof(dd);
        for (DWORD i = 0; EnumDisplayDevicesA(nullptr, i, &dd, 0); ++i) {
            bool attached = (dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
            bool mirror = (dd.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER) != 0;
            if (attached && !mirror && !IsParsecDisplayDevice(dd)) {
                DEVMODEA cur = {};
                cur.dmSize = sizeof(cur);
                if (EnumDisplaySettingsA(dd.DeviceName, ENUM_CURRENT_SETTINGS, &cur) &&
                    cur.dmPelsWidth >= 640 && cur.dmPelsHeight >= 480) {
                    NativeDisplayRect nd;
                    nd.device_name = dd.DeviceName;
                    nd.rect.left = cur.dmPosition.x;
                    nd.rect.top = cur.dmPosition.y;
                    nd.rect.right = cur.dmPosition.x + static_cast<LONG>(cur.dmPelsWidth);
                    nd.rect.bottom = cur.dmPosition.y + static_cast<LONG>(cur.dmPelsHeight);
                    nd.hz = cur.dmDisplayFrequency > 0 ? cur.dmDisplayFrequency : 60;
                    nd.is_primary = (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0 ||
                                    (cur.dmPosition.x == 0 && cur.dmPosition.y == 0);
                    res.push_back(nd);
                }
            }
            ZeroMemory(&dd, sizeof(dd));
            dd.cb = sizeof(dd);
        }
        return res;
    }

    static bool HasDetachedPhysicalDisplaysInRegistry() {
        HKEY hKey = HostStartupManager::OpenOrCreateSharedRegistryKey(KEY_READ);
        if (!hKey) return false;
        DWORD detached_dw = 0;
        DWORD sz = sizeof(DWORD);
        bool res = (RegQueryValueExA(hKey, "PhysicalDisplaysDetached", nullptr, nullptr,
                                     reinterpret_cast<LPBYTE>(&detached_dw), &sz) == ERROR_SUCCESS &&
                    detached_dw != 0);
        RegCloseKey(hKey);
        return res;
    }

    void RestorePhysicalDisplaysIfOrphaned(bool active_rdp_virtual_only) {
        if (!active_rdp_virtual_only && HasDetachedPhysicalDisplaysInRegistry()) {
            OMNI_LOG_VDD(LOG_LEVEL_WARN, "Detected orphaned detached physical displays from previous session; restoring now...");
            RestorePhysicalDisplays(false);
        }
    }

    bool IsVirtualOnlyActive() const {
        return physical_displays_detached_.load(std::memory_order_acquire);
    }

    // Snapshots active monitors, taskbar heights/edges, DPI, and open window placements
    // right BEFORE tscon/session handover so collapsing RDP displays does not erase Monitor 1+ state.
    void CapturePreHandoverSnapshot() {
        std::lock_guard<std::mutex> lock(vdd_mutex_);
        std::vector<AttachedMonitorArea> active_mons;
        RunOnInteractiveDesktop([&]() {
            active_mons = GetAttachedMonitorAreas(false, false);
        });
        if (active_mons.empty()) {
            active_mons = GetAttachedMonitorAreas(false, false);
        }
        LogDesktopInventorySnapshot("PreHandover", active_mons, true);
        if (active_mons.empty()) return;
        std::vector<NativeDisplayRect> specs;
        CaptureMonitorTaskbarGeometry(active_mons, specs);
        auto snaps = CaptureOpenWindowsOnMonitors(active_mons);
        if (!specs.empty()) {
            pre_handover_specs_ = std::move(specs);
            if (pre_handover_specs_[0].dpi >= 96) {
                saved_primary_dpi_ = pre_handover_specs_[0].dpi;
            }
        }
        if (!snaps.empty()) {
            pre_handover_snaps_ = std::move(snaps);
        }
        pre_handover_tp_ = std::chrono::steady_clock::now();
        OMNI_LOG_VDD(LOG_LEVEL_INFO,
                      "Captured pre-handover desktop state: %zu monitor(s), %zu window(s).",
                      pre_handover_specs_.size(), pre_handover_snaps_.size());
    }

    void RefreshPrivacyCurtain() {
        // Never block the Host GUI thread (WM_DISPLAYCHANGE) on vdd_mutex_: if another thread
        // already holds vdd_mutex_, that display transition will sync the curtain when done.
        std::unique_lock<std::mutex> lock(vdd_mutex_, std::try_to_lock);
        if (!lock.owns_lock()) return;
        if (!physical_displays_detached_.load(std::memory_order_acquire)) return;
        auto remaining_native = FindNativeAttachedDisplayRects();
        ApplyPrivacyCurtainForNativeRectsLocked(remaining_native);
    }

    // Executes Win32 display topology calls (ChangeDisplaySettingsExA / SetDisplayConfig) on a fresh
    // thread bound to the live interactive desktop so post-tscon RDP->Console transitions never fail with rc=-1.
    template <typename Fn>
    static void RunOnInteractiveDesktop(Fn&& fn) {
        std::thread worker([&]() {
            SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            HDESK hDesk = OpenInputDesktop(0, FALSE,
                                           DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS |
                                           DESKTOP_ENUMERATE | DESKTOP_SWITCHDESKTOP);
            if (!hDesk) {
                hDesk = OpenDesktopA("Default", 0, FALSE,
                                     DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS |
                                     DESKTOP_ENUMERATE | DESKTOP_SWITCHDESKTOP);
            }
            if (hDesk) {
                SetThreadDesktop(hDesk);
            }
            fn();
            if (hDesk) {
                CloseDesktop(hDesk);
            }
        });
        if (worker.joinable()) worker.join();
    }

    static std::atomic<int>& SweepSuppressCount() {
        static std::atomic<int> s_count{0};
        return s_count;
    }

    static std::atomic<int64_t>& SweepSuppressUntilMs() {
        static std::atomic<int64_t> s_until{0};
        return s_until;
    }

    static int64_t SteadyNowMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    static void PushSweepSuppress() {
        SweepSuppressCount().fetch_add(1, std::memory_order_acq_rel);
    }

    static void PopSweepSuppress(int64_t cooldown_ms = 2000) {
        if (cooldown_ms > 0) {
            int64_t target = SteadyNowMs() + cooldown_ms;
            int64_t prev = SweepSuppressUntilMs().load(std::memory_order_acquire);
            while (target > prev &&
                   !SweepSuppressUntilMs().compare_exchange_weak(prev, target, std::memory_order_acq_rel)) {}
        }
        int prev_cnt = SweepSuppressCount().fetch_sub(1, std::memory_order_acq_rel);
        if (prev_cnt <= 0) {
            SweepSuppressCount().store(0, std::memory_order_release);
        }
    }

    static bool IsLedgerSweepSuppressed() {
        if (SweepSuppressCount().load(std::memory_order_acquire) > 0) return true;
        int64_t until = SweepSuppressUntilMs().load(std::memory_order_acquire);
        return (until > 0 && SteadyNowMs() < until);
    }

    static std::string GetActiveInputDesktopName() {
        HDESK hIn = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
        if (!hIn) return "<unavailable>";
        char name[64] = {};
        DWORD needed = 0;
        bool ok = (GetUserObjectInformationA(hIn, UOI_NAME, name, sizeof(name), &needed) != FALSE);
        CloseDesktop(hIn);
        return (ok && name[0] != '\0') ? std::string(name) : std::string("<unknown>");
    }

    static bool IsDefaultDesktopActiveNow() {
        return _stricmp(GetActiveInputDesktopName().c_str(), "Default") == 0;
    }

    bool RestorePhysicalDisplays(bool remove_virtual_after = true, bool skip_window_migration = false) {
        std::lock_guard<std::mutex> lock(vdd_mutex_);
        struct SweepGuard {
            SweepGuard() { PushSweepSuppress(); }
            ~SweepGuard() { PopSweepSuppress(2000); }
        } sweep_guard;
        local_curtain_.SetLocalInputBlocked(false);
        local_curtain_.Clear();
        LoadPhysicalSnapshotFromRegistryLocked();

        if (!physical_displays_detached_.load() && saved_physical_displays_.empty() &&
            !HasDetachedPhysicalDisplaysInRegistry()) {
            return true;
        }

        // Snapshot open windows on virtual displays into the persistent ledger BEFORE tearing down MttVDD
        // (even when skip_window_migration=true on disconnect-lock, this ~5ms read-only capture ensures
        // reconnecting later via Windows RDP or Physical multi-monitor restores every window accurately).
        auto pre_restore_virtual = GetAttachedMonitorAreas(true, false);
        if (!pre_restore_virtual.empty()) {
            LogDesktopInventorySnapshot("PreRestorePhysical", pre_restore_virtual, true);
        }
        auto virtual_win_snaps = (!pre_restore_virtual.empty() && (!skip_window_migration || pre_restore_virtual.size() >= 2))
            ? CaptureOpenWindowsOnMonitors(pre_restore_virtual, true)
            : std::vector<OpenWindowSnapshot>{};
        if (skip_window_migration) {
            virtual_win_snaps.clear();
        }

        auto existing_native = FindNativeAttachedDisplayRects();
        bool needs_restore_layout = existing_native.empty();
        if (!needs_restore_layout && !saved_physical_displays_.empty()) {
            for (const auto& spd : saved_physical_displays_) {
                bool matched = false;
                for (const auto& cur : existing_native) {
                    if (_stricmp(cur.device_name.c_str(), spd.device_name.c_str()) == 0) {
                        matched = (cur.rect.left == spd.rect.left &&
                                   cur.rect.top == spd.rect.top &&
                                   cur.is_primary == spd.is_primary);
                        break;
                    }
                }
                if (!matched) {
                    needs_restore_layout = true;
                    break;
                }
            }
        }

        if (needs_restore_layout) {
            RunOnInteractiveDesktop([&]() {
                if (!saved_physical_displays_.empty()) {
                    for (const auto& spd : saved_physical_displays_) {
                        DEVMODEA dm = {};
                        int w = std::max<int>(640, static_cast<int>(spd.rect.right - spd.rect.left));
                        int h = std::max<int>(480, static_cast<int>(spd.rect.bottom - spd.rect.top));
                        BuildTargetDevMode(spd.device_name.c_str(), w, h, static_cast<int>(spd.hz),
                                           spd.rect.left, spd.rect.top, dm);
                        DWORD flags = CDS_UPDATEREGISTRY | CDS_NORESET | (spd.is_primary ? CDS_SET_PRIMARY : 0);
                        LONG rc = ChangeDisplaySettingsExA(spd.device_name.c_str(), &dm, nullptr, flags, nullptr);
                        OMNI_LOG_VDD(LOG_LEVEL_INFO, "Restore physical '%s' (%dx%d@%lu pos=%ld,%ld pri=%d) rc=%ld",
                                      spd.device_name.c_str(), w, h, spd.hz, spd.rect.left, spd.rect.top,
                                      spd.is_primary ? 1 : 0, rc);
                    }
                    // Always park any still-attached Parsec displays off to the right in the same batch so (0,0) vacates cleanly
                    // for the restored physical Primary monitor (even when remove_virtual_after == true).
                    {
                        LONG park_x = 0;
                        for (const auto& spd : saved_physical_displays_) park_x = std::max(park_x, spd.rect.right);
                        for (const auto& pd : FindAllParsecDisplayNames(true)) {
                            DEVMODEA dm = {};
                            BuildTargetDevMode(pd.c_str(), 1920, 1080, 60, park_x, 0, dm);
                            ChangeDisplaySettingsExA(pd.c_str(), &dm, nullptr, CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
                            park_x += 1920;
                        }
                    }
                    LONG commit_rc = ChangeDisplaySettingsExA(nullptr, nullptr, nullptr, 0, nullptr);
                    OMNI_LOG_VDD(LOG_LEVEL_INFO, "Commit RestorePhysicalDisplays ChangeDisplaySettingsExA(NULL) rc=%ld", commit_rc);
                    std::this_thread::sleep_for(250ms);
                }

                if (FindNativeAttachedDisplayRects().empty()) {
                    if (saved_physical_displays_.size() != 1) {
                        LONG sdc_ext = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY);
                        OMNI_LOG_VDD(LOG_LEVEL_INFO, "Fallback SetDisplayConfig(SDC_TOPOLOGY_EXTEND | SDC_APPLY) rc=%ld", sdc_ext);
                        std::this_thread::sleep_for(250ms);
                    }
                    if (FindNativeAttachedDisplayRects().empty()) {
                        LONG sdc_int = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_INTERNAL | SDC_APPLY);
                        OMNI_LOG_VDD(LOG_LEVEL_INFO, "Fallback SetDisplayConfig(SDC_TOPOLOGY_INTERNAL | SDC_APPLY) rc=%ld", sdc_int);
                        std::this_thread::sleep_for(250ms);
                    }
                }
            });
        }

        // Wait briefly until all expected physical monitors report as attached before restoring taskbars & migrating windows
        const size_t expected_native = std::max<size_t>(1, saved_physical_displays_.size());
        auto restored_native_monitors = GetAttachedMonitorAreas(false, true);
        for (int wait_attempt = 0; wait_attempt < 6 && restored_native_monitors.size() < expected_native; ++wait_attempt) {
            std::this_thread::sleep_for(150ms);
            restored_native_monitors = GetAttachedMonitorAreas(false, true);
        }

        if (!skip_window_migration && !restored_native_monitors.empty() && !saved_physical_displays_.empty()) {
            ApplyMonitorTaskbarDimensions(restored_native_monitors, saved_physical_displays_);
            restored_native_monitors = GetAttachedMonitorAreas(false, true);
        }

        // Synchronously move open windows back onto the restored physical monitor(s) BEFORE unplugging virtual displays
        if (!skip_window_migration && !virtual_win_snaps.empty() && !restored_native_monitors.empty()) {
            MigrateSnapshotsToMonitors(virtual_win_snaps, restored_native_monitors, false, "PhysicalRestore");
            std::this_thread::sleep_for(120ms);
        }

        // Only remove virtual displays once Windows confirms at least one physical display is attached again!
        if (remove_virtual_after && !FindNativeAttachedDisplayRects().empty()) {
            // Detach virtual displays via ChangeDisplaySettingsExA first (<100ms) so DWM releases
            // composition surfaces immediately without blocking 7.5s in CM_Disable_DevNode (0x17).
            auto still_attached_parsec = FindAllParsecDisplayNames(true);
            if (!still_attached_parsec.empty()) {
                RunOnInteractiveDesktop([&]() {
                    for (const auto& pd : still_attached_parsec) {
                        DEVMODEA off_dm = {};
                        off_dm.dmSize = sizeof(off_dm);
                        off_dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT;
                        ChangeDisplaySettingsExA(pd.c_str(), &off_dm, nullptr,
                                                 CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
                    }
                    ChangeDisplaySettingsExA(nullptr, nullptr, nullptr, 0, nullptr);
                });
                std::this_thread::sleep_for(80ms);
            }
            // Only fall back to CM_Disable_DevNode if a virtual display stubbornly remained attached to desktop
            if (!FindAllParsecDisplayNames(true).empty() && QueryMttDeviceStatus() == VddDeviceStatus::DEVICE_OK) {
                SetMttDeviceEnabled(false);
                configured_monitor_count_ = 0;
                OMNI_LOG_VDD(LOG_LEVEL_INFO, "Disabled MttVDD virtual display adapter after physical restore.");
            }
            if (!skip_window_migration && !virtual_win_snaps.empty()) {
                std::this_thread::sleep_for(120ms);
                auto final_native_monitors = GetAttachedMonitorAreas(false, true);
                if (!final_native_monitors.empty()) {
                    MigrateSnapshotsToMonitors(virtual_win_snaps, final_native_monitors, true);
                }
            }
        }

        ++settle_generation_;
        ResetOffstreamWindowTracker();
        physical_displays_detached_.store(false, std::memory_order_release);
        saved_physical_displays_.clear();
        saved_virtual_specs_.clear();
        saved_pre_detach_snaps_.clear();
        pre_handover_specs_.clear();
        pre_handover_snaps_.clear();
        ClearPhysicalSnapshotRegistryLocked();
        return !FindNativeAttachedDisplayRects().empty();
    }

    void RemoveAllVirtualDisplays() {
        std::lock_guard<std::mutex> lock(vdd_mutex_);
        if (FindNativeAttachedDisplayRects().empty()) {
            // Headless host: never remove the last virtual display
            if (configured_monitor_count_ > 1) {
                WriteMttSettingsXml(1, hdr_desired_);
                RestartMttDevice();
                configured_monitor_count_ = 1;
            }
            return;
        }
        auto attached_parsec = FindAllParsecDisplayNames(true);
        if (!attached_parsec.empty()) {
            RunOnInteractiveDesktop([&]() {
                for (const auto& pd : attached_parsec) {
                    DEVMODEA off_dm = {};
                    off_dm.dmSize = sizeof(off_dm);
                    off_dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT;
                    ChangeDisplaySettingsExA(pd.c_str(), &off_dm, nullptr,
                                             CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
                }
                ChangeDisplaySettingsExA(nullptr, nullptr, nullptr, 0, nullptr);
            });
            std::this_thread::sleep_for(60ms);
        }
        if (!FindAllParsecDisplayNames(true).empty() && QueryMttDeviceStatus() == VddDeviceStatus::DEVICE_OK) {
            SetMttDeviceEnabled(false);
            OMNI_LOG_VDD(LOG_LEVEL_INFO, "Disabled MttVDD virtual displays (physical displays active).");
        }
        configured_monitor_count_ = 0;
        ResetOffstreamWindowTracker();
    }

    bool EnsureDisplays(int target_total, int width = 1920, int height = 1080, int hz = 60, bool virtual_only = false) {
        std::lock_guard<std::mutex> lock(vdd_mutex_);
        struct VirtualSweepGuard {
            bool active;
            explicit VirtualSweepGuard(bool en) : active(en) {
                if (active) PushSweepSuppress();
            }
            ~VirtualSweepGuard() {
                if (active) PopSweepSuppress(2000);
            }
        } virtual_sweep_guard(virtual_only);
        int needed_total = std::clamp(target_total, 1, 4);
        if (!virtual_only && (physical_displays_detached_.load() || HasDetachedPhysicalDisplaysInRegistry())) {
            local_curtain_.SetLocalInputBlocked(false);
            local_curtain_.Clear();
            // Restore native physical displays before configuring Mirror topology
            LoadPhysicalSnapshotFromRegistryLocked();
            auto cur_nat = FindNativeAttachedDisplayRects();
            if (cur_nat.empty() && !saved_physical_displays_.empty()) {
                for (const auto& spd : saved_physical_displays_) {
                    DEVMODEA dm = {};
                    int w = std::max<int>(640, static_cast<int>(spd.rect.right - spd.rect.left));
                    int h = std::max<int>(480, static_cast<int>(spd.rect.bottom - spd.rect.top));
                    BuildTargetDevMode(spd.device_name.c_str(), w, h, static_cast<int>(spd.hz),
                                       spd.rect.left, spd.rect.top, dm);
                    DWORD flags = CDS_UPDATEREGISTRY | CDS_NORESET | (spd.is_primary ? CDS_SET_PRIMARY : 0);
                    ChangeDisplaySettingsExA(spd.device_name.c_str(), &dm, nullptr, flags, nullptr);
                }
                ChangeDisplaySettingsExA(nullptr, nullptr, nullptr, 0, nullptr);
                std::this_thread::sleep_for(250ms);
            }
            physical_displays_detached_.store(false, std::memory_order_release);
            saved_physical_displays_.clear();
            ClearPhysicalSnapshotRegistryLocked();
        }

        auto native_rects = FindNativeAttachedDisplayRects();
        int native_count = static_cast<int>(native_rects.size());
        int needed_virtual = virtual_only ? needed_total : std::max(0, needed_total - native_count);

        if (needed_virtual == 0) {
            bool removed_any = false;
            if (QueryMttDeviceStatus() == VddDeviceStatus::DEVICE_OK) {
                SetMttDeviceEnabled(false);
                configured_monitor_count_ = 0;
                OMNI_LOG_VDD(LOG_LEVEL_INFO, "Disabled unneeded MttVDD virtual displays (native_count=%d, target_total=%d)",
                              native_count, needed_total);
                removed_any = true;
            }
            if (native_count > 1) {
                EnsureExtendedDesktopLayout(width, height, hz, 0, false);
            }
            return removed_any;
        }

        if (IsRemoteRdpSessionActive() && FindAllParsecDisplayNames(false).empty()) {
            static std::atomic<bool> logged_rdp_warn{false};
            if (!logged_rdp_warn.exchange(true)) {
                OMNI_LOG_VDD(LOG_LEVEL_WARN,
                              "Host session is running under Microsoft Remote Display Adapter (RDP / Hyper-V Enhanced Session), "
                              "which prevents Windows from exposing MttVDD Virtual Displays. Switch Host VM to Basic Session / Local Console "
                              "to enable multi-monitor virtual displays.");
            }
            return false;
        }

        if (!running_.load()) {
            if (!Initialize()) {
                OMNI_LOG_VDD(LOG_LEVEL_WARN, "MttVDD unavailable for target_total=%d (needed_virtual=%d); keeping native layout.",
                              needed_total, needed_virtual);
                if (!virtual_only) {
                    EnsureExtendedDesktopLayout(width, height, hz, needed_virtual, false);
                }
                return false;
            }
        }
        bool changed = false;

        int ready_now = CountReadyParsecDisplays();
        auto cur_dev_status = QueryMttDeviceStatus();
        std::vector<std::pair<int, int>> extra_res;
        if (width >= 640 && height >= 480) {
            extra_res.emplace_back(width, height);
        }
        for (const auto& req : client_res_tracker_.SnapshotAll()) {
            if (req.second.first >= 640 && req.second.second >= 480) {
                extra_res.emplace_back(static_cast<int>(req.second.first), static_cast<int>(req.second.second));
            }
        }
        for (const auto& nr : native_rects) {
            int nw = static_cast<int>(nr.rect.right - nr.rect.left);
            int nh = static_cast<int>(nr.rect.bottom - nr.rect.top);
            if (nw >= 640 && nh >= 480) extra_res.emplace_back(nw, nh);
        }
        std::string desired_sig = BuildMttConfigSignature(needed_virtual, hdr_desired_, extra_res);
        std::string desired_xml = BuildMttSettingsXmlContent(needed_virtual, hdr_desired_, extra_res);
        auto now_cfg_tp = std::chrono::steady_clock::now();

        // Fast-path: if MttVDD is ALREADY running with the exact requested count & XML (e.g. after
        // Winlogon -> User session handoff), adopt it immediately in 0ms without any PnP restart!
        if (cur_dev_status == VddDeviceStatus::DEVICE_OK &&
            ready_now == needed_virtual &&
            DoesDiskMttXmlMatch(desired_xml)) {
            configured_monitor_count_ = needed_virtual;
            last_mtt_config_sig_ = desired_sig;
        }

        bool recent_same_sig_restart =
            (cur_dev_status == VddDeviceStatus::DEVICE_OK) &&
            (last_mtt_config_sig_ == desired_sig) &&
            (last_mtt_restart_tp_.time_since_epoch().count() != 0) &&
            (std::chrono::duration_cast<std::chrono::seconds>(now_cfg_tp - last_mtt_restart_tp_).count() < 15);

        bool need_reconfigure = (cur_dev_status != VddDeviceStatus::DEVICE_OK) ||
                                (configured_monitor_count_ != needed_virtual) ||
                                (last_mtt_config_sig_ != desired_sig) ||
                                (ready_now != needed_virtual && !recent_same_sig_restart);
        if (need_reconfigure) {
            WriteMttSettingsXml(needed_virtual, hdr_desired_, extra_res);
            last_mtt_restart_tp_ = now_cfg_tp;
            if (RestartMttDevice()) {
                configured_monitor_count_ = needed_virtual;
                last_mtt_config_sig_ = desired_sig;
                changed = true;
                OMNI_LOG_VDD(LOG_LEVEL_INFO, "Configured & started MttVDD for %d virtual display(s) (hdr=%d, hw_cursor=1).",
                              needed_virtual, hdr_desired_ ? 1 : 0);
            } else {
                OMNI_LOG_VDD(LOG_LEVEL_WARN, "RestartMttDevice failed for %d virtual display(s).", needed_virtual);
            }
        }

        // Wait up to 2.5s (polling every 50ms) for Windows PnP to expose all configured MttVDD monitors
        int ready_count = CountReadyParsecDisplays();
        auto deadline = std::chrono::steady_clock::now() + 2500ms;
        while (ready_count < needed_virtual && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(50ms);
            ready_count = CountReadyParsecDisplays();
        }
        int exposed_count = ready_count;

        // Re-query native attached displays AFTER RestartMttDevice() / PnP settle: disabling Root\MttVDD
        // momentarily during a monitor-count restart causes Windows PnP to auto-reattach physical displays
        // (e.g. \\.\DISPLAY1 waking up from 0 -> 1 native), which MUST be re-detached in virtual_only mode
        // so Windows DWM never drives 3 mixed physical+virtual outputs on a 2-monitor session!
        native_rects = FindNativeAttachedDisplayRects();
        native_count = static_cast<int>(native_rects.size());

        int attached_before = static_cast<int>(FindAllParsecDisplayNames(true).size());
        OMNI_LOG_VDD(LOG_LEVEL_INFO, "EnsureDisplays(target=%d, virtual_only=%d, native=%d, needed_virtual=%d): configured=%d, ready_vdd=%d, attached_vdd=%d, changed=%d",
                      needed_total, virtual_only ? 1 : 0, native_count, needed_virtual, configured_monitor_count_,
                      exposed_count, attached_before, changed ? 1 : 0);

        bool already_detached = physical_displays_detached_.load(std::memory_order_acquire);
        auto now_tp = std::chrono::steady_clock::now();
        bool stray_native_retry = (virtual_only && native_count > 0 && already_detached &&
                                   std::chrono::duration_cast<std::chrono::milliseconds>(now_tp - last_detach_attempt_tp_).count() >= 500);
        bool need_detach = (virtual_only && native_count > 0 && (exposed_count > 0 || attached_before > 0) &&
                            (!already_detached || attached_before != needed_virtual || changed || stray_native_retry));
        if (changed || attached_before != needed_virtual || need_detach) {
            ResetOffstreamWindowTracker();
            if (need_detach) {
                last_detach_attempt_tp_ = now_tp;
                DetachPhysicalDisplaysLocked(width, height, hz, needed_virtual);
            } else {
                ConsumeFreshPreHandoverIfNeededLocked();
                if (virtual_only && saved_virtual_specs_.empty() && saved_physical_displays_.empty()) {
                    LoadPhysicalSnapshotFromRegistryLocked();
                }
                const auto& tb_specs = !saved_virtual_specs_.empty() ? saved_virtual_specs_ : saved_physical_displays_;
                const auto* spec_ptr = (virtual_only && !tb_specs.empty()) ? &tb_specs : nullptr;
                EnsureExtendedDesktopLayout(width, height, hz, needed_virtual, virtual_only, saved_primary_dpi_, spec_ptr);
                if (virtual_only) {
                    auto cur_nat = FindNativeAttachedDisplayRects();
                    if (cur_nat.empty()) {
                        local_curtain_.Clear();
                        physical_displays_detached_.store(true, std::memory_order_release);
                    } else {
                        ApplyPrivacyCurtainForNativeRectsLocked(cur_nat);
                        physical_displays_detached_.store(true, std::memory_order_release);
                    }
                    // Always run delayed settle in virtual_only mode (restores persisted Monitor 2 taskbar
                    // heights from WindowLayoutLedger in ~150-900ms instead of waiting for the background watchdog).
                    ScheduleDelayedVirtualSettleLocked(tb_specs, saved_pre_detach_snaps_);
                }
            }
            // Poll swiftly (50ms) for DWM/CCD mode switch to finish attaching displays
            auto attach_deadline = std::chrono::steady_clock::now() + 1500ms;
            int attached_after = static_cast<int>(FindAllParsecDisplayNames(true).size());
            while (attached_after < needed_virtual && std::chrono::steady_clock::now() < attach_deadline) {
                std::this_thread::sleep_for(50ms);
                attached_after = static_cast<int>(FindAllParsecDisplayNames(true).size());
            }
            if (attached_after > 0) {
                SetVirtualDisplaysHdrState(hdr_desired_);
            }
            if (attached_after < needed_virtual) {
                LogDiagnostics("EnsureDisplays Incomplete", LOG_LEVEL_INFO);
            } else {
                LogDiagnostics("EnsureDisplays Attached", LOG_LEVEL_DEBUG);
            }
            changed = changed || (attached_after != attached_before) || need_detach;
        } else if (virtual_only) {
            ApplyPrivacyCurtainForNativeRectsLocked(native_rects);
        }
        return changed;
    }

    bool Initialize() {
        auto dev_status = QueryMttDeviceStatus();
        std::string installed_ver = QueryInstalledMttDriverVersion();
        OMNI_LOG_VDD(LOG_LEVEL_INFO, "Initializing MttVDD (pre-check status=%s, driver_ver='%s')",
                      VddDeviceStatusToString(dev_status),
                      installed_ver.empty() ? "none" : installed_ver.c_str());

        char exe_path[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, exe_path, MAX_PATH);
        char* last_slash = std::strrchr(exe_path, '\\');
        if (last_slash) *last_slash = '\0';
        std::string dir(exe_path);

        std::string vdd_work_dir = dir + "\\mttvdd";
        std::string nefcon = vdd_work_dir + "\\nefconw.exe";
        std::string inf = vdd_work_dir + "\\driver\\MttVDD.inf";
        std::string cat = vdd_work_dir + "\\driver\\MttVDD.cat";
        if (GetFileAttributesA(cat.c_str()) == INVALID_FILE_ATTRIBUTES) {
            cat = vdd_work_dir + "\\driver\\mttvdd.cat";
        }
        bool has_inf = (GetFileAttributesA(inf.c_str()) != INVALID_FILE_ATTRIBUTES);

        if (dev_status == VddDeviceStatus::DEVICE_OK || dev_status == VddDeviceStatus::DEVICE_DISABLED) {
            // Legacy MttVDD 24.12.24 (DriverVer 11.30.4.434) used a single global SwapChainProcessor
            // across all virtual displays (Issue #449 / PR #482), causing severe dual-monitor stalls.
            // If an older driver is installed and the bundled 26.12.3 INF is present, upgrade in place.
            if (has_inf && !installed_ver.empty() && !IsDriverVersionAtLeast(installed_ver, 26, 12)) {
                OMNI_LOG_VDD(LOG_LEVEL_INFO,
                              "Legacy MttVDD driver '%s' detected (< 26.12); upgrading in place from '%s'...",
                              installed_ver.c_str(), inf.c_str());
                if (GetFileAttributesA(cat.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    std::string cert_cmd =
                        "powershell.exe -NoProfile -ExecutionPolicy Bypass -Command \""
                        "$sig = Get-AuthenticodeSignature '" + cat + "'; "
                        "if ($sig -and $sig.SignerCertificate) { "
                        "$store = New-Object System.Security.Cryptography.X509Certificates.X509Store('TrustedPublisher','LocalMachine'); "
                        "$store.Open('ReadWrite'); $store.Add($sig.SignerCertificate); $store.Close() }\"";
                    RunSilentCommand(cert_cmd, vdd_work_dir.c_str());
                }
                DWORD rc_pnp = 0, rc_nef = 0;
                RunSilentCommand("pnputil.exe /add-driver \"" + inf + "\" /install", vdd_work_dir.c_str(), &rc_pnp);
                if (GetFileAttributesA(nefcon.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    RunSilentCommand("\"" + nefcon + "\" --install-driver --inf-path \"" + inf + "\"",
                                     vdd_work_dir.c_str(), &rc_nef);
                }
                std::this_thread::sleep_for(500ms);
                installed_ver = QueryInstalledMttDriverVersion();
                dev_status = QueryMttDeviceStatus();
                OMNI_LOG_VDD(LOG_LEVEL_INFO,
                              "MttVDD in-place upgrade finished: pnp=%lu nefcon=%lu -> status=%s driver_ver='%s'",
                              rc_pnp, rc_nef, VddDeviceStatusToString(dev_status),
                              installed_ver.empty() ? "unknown" : installed_ver.c_str());
            }
            running_.store(true, std::memory_order_release);
            OMNI_LOG_VDD(LOG_LEVEL_INFO, "MttVDD device node present (status=%s, driver_ver='%s').",
                          VddDeviceStatusToString(dev_status),
                          installed_ver.empty() ? "unknown" : installed_ver.c_str());
            return true;
        }

        // Auto-provision MttVDD from local .\mttvdd\ payload if present
        if (has_inf) {
            OMNI_LOG_VDD(LOG_LEVEL_INFO, "Auto-provisioning MttVDD driver from '%s'...", inf.c_str());
            if (GetFileAttributesA(cat.c_str()) != INVALID_FILE_ATTRIBUTES) {
                std::string cert_cmd =
                    "powershell.exe -NoProfile -ExecutionPolicy Bypass -Command \""
                    "$sig = Get-AuthenticodeSignature '" + cat + "'; "
                    "if ($sig -and $sig.SignerCertificate) { "
                    "$store = New-Object System.Security.Cryptography.X509Certificates.X509Store('TrustedPublisher','LocalMachine'); "
                    "$store.Open('ReadWrite'); $store.Add($sig.SignerCertificate); $store.Close() }\"";
                RunSilentCommand(cert_cmd, vdd_work_dir.c_str());
            }
            DWORD rc_pnp = 0;
            RunSilentCommand("pnputil.exe /add-driver \"" + inf + "\" /install", vdd_work_dir.c_str(), &rc_pnp);
            if (GetFileAttributesA(nefcon.c_str()) != INVALID_FILE_ATTRIBUTES) {
                DWORD rc1 = 0, rc2 = 0, rc3 = 0;
                RunSilentCommand("\"" + nefcon + "\" --remove-device-node --hardware-id Root\\MttVDD --class-guid \"4D36E968-E325-11CE-BFC1-08002BE10318\"", vdd_work_dir.c_str(), &rc1);
                RunSilentCommand("\"" + nefcon + "\" --create-device-node --class-name Display --class-guid \"4D36E968-E325-11CE-BFC1-08002BE10318\" --hardware-id Root\\MttVDD", vdd_work_dir.c_str(), &rc2);
                RunSilentCommand("\"" + nefcon + "\" --install-driver --inf-path \"" + inf + "\"", vdd_work_dir.c_str(), &rc3);
                RunSilentCommand("\"" + nefcon + "\" --enable-device-node --hardware-id Root\\MttVDD", vdd_work_dir.c_str());
                OMNI_LOG_VDD(LOG_LEVEL_INFO, "MttVDD nefconw provision: pnp=%lu remove=%lu create=%lu install=%lu",
                              rc_pnp, rc1, rc2, rc3);
            }
            std::this_thread::sleep_for(1200ms);
        } else {
            OMNI_LOG_VDD(LOG_LEVEL_WARN, "MttVDD INF not found at '%s' (dir='%s')", inf.c_str(), dir.c_str());
        }

        dev_status = QueryMttDeviceStatus();
        if (dev_status == VddDeviceStatus::DEVICE_OK || dev_status == VddDeviceStatus::DEVICE_DISABLED) {
            running_.store(true, std::memory_order_release);
            OMNI_LOG_VDD(LOG_LEVEL_INFO, "MttVDD ready after provisioning (status=%s).", VddDeviceStatusToString(dev_status));
            return true;
        }

        OMNI_LOG_VDD(LOG_LEVEL_WARN, "MttVDD unavailable (status=%s); continuing with physical displays.",
                      VddDeviceStatusToString(dev_status));
        LogDiagnostics("MttVDD Init Fallback", LOG_LEVEL_INFO);
        return false;
    }

    static bool IsParsecDisplayDevice(const DISPLAY_DEVICEA& dd) {
        if (dd.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER) return false;
        auto matches_vdd = [](const char* s) -> bool {
            return ContainsCaseInsensitive(s, "Virtual Display Driver") ||
                   ContainsCaseInsensitive(s, "IddSampleDriver") ||
                   ContainsCaseInsensitive(s, "MttVDD") ||
                   ContainsCaseInsensitive(s, "VDD by MTT") ||
                   ContainsCaseInsensitive(s, "MTT1337") ||
                   ContainsCaseInsensitive(s, "Parsec") ||
                   ContainsCaseInsensitive(s, "PSCCDD0");
        };
        if (matches_vdd(dd.DeviceString) || matches_vdd(dd.DeviceID)) {
            return true;
        }
        const DWORD probe_flags[] = { 0, EDD_GET_DEVICE_INTERFACE_NAME };
        for (DWORD flags : probe_flags) {
            for (DWORD j = 0; j < 8; ++j) {
                DISPLAY_DEVICEA dd_mon = {};
                dd_mon.cb = sizeof(dd_mon);
                if (!EnumDisplayDevicesA(dd.DeviceName, j, &dd_mon, flags)) break;
                if (matches_vdd(dd_mon.DeviceString) || matches_vdd(dd_mon.DeviceID)) {
                    return true;
                }
            }
        }
        return false;
    }

    struct ParsecAdapterCandidate {
        std::string device_name;
        int tier = 0; // 3=attached to desktop, 2=active child monitor / CCD available, 1=child monitor present, 0=dormant
        DWORD enum_idx = 0;
    };

    static std::vector<std::string> QueryCcdAvailableParsecGdiNames() {
        std::vector<std::string> names;
        UINT32 num_paths = 0, num_modes = 0;
        if (GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &num_paths, &num_modes) != ERROR_SUCCESS || num_paths == 0) {
            return names;
        }
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(num_paths);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(num_modes);
        if (QueryDisplayConfig(QDC_ALL_PATHS, &num_paths, paths.data(), &num_modes, modes.data(), nullptr) != ERROR_SUCCESS) {
            return names;
        }
        paths.resize(num_paths);
        for (const auto& p : paths) {
            if (!p.targetInfo.targetAvailable) continue;
            DISPLAYCONFIG_SOURCE_DEVICE_NAME src_name = {};
            src_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            src_name.header.size = sizeof(src_name);
            src_name.header.adapterId = p.sourceInfo.adapterId;
            src_name.header.id = p.sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&src_name.header) == ERROR_SUCCESS && src_name.viewGdiDeviceName[0]) {
                char narrow[64] = {};
                WideCharToMultiByte(CP_ACP, 0, src_name.viewGdiDeviceName, -1, narrow, sizeof(narrow), nullptr, nullptr);
                if (narrow[0]) names.emplace_back(narrow);
            }
        }
        return names;
    }

    static std::vector<ParsecAdapterCandidate> EnumerateParsecCandidates() {
        auto ccd_avail = QueryCcdAvailableParsecGdiNames();
        std::vector<ParsecAdapterCandidate> out;
        DISPLAY_DEVICEA dd = {};
        dd.cb = sizeof(dd);
        for (DWORD i = 0; EnumDisplayDevicesA(nullptr, i, &dd, 0); ++i) {
            if (IsParsecDisplayDevice(dd)) {
                bool attached = (dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
                bool has_child = false;
                bool active_child = false;
                for (DWORD j = 0; j < 4; ++j) {
                    DISPLAY_DEVICEA mon = {};
                    mon.cb = sizeof(mon);
                    if (!EnumDisplayDevicesA(dd.DeviceName, j, &mon, 0)) break;
                    has_child = true;
                    if (mon.StateFlags & (DISPLAY_DEVICE_ATTACHED | DISPLAY_DEVICE_ACTIVE)) {
                        active_child = true;
                        break;
                    }
                }
                if (!active_child) {
                    for (const auto& cn : ccd_avail) {
                        if (_stricmp(cn.c_str(), dd.DeviceName) == 0) {
                            active_child = true;
                            break;
                        }
                    }
                }
                int tier = attached ? 3 : (active_child ? 2 : (has_child ? 1 : 0));
                out.push_back({ dd.DeviceName, tier, i });
            }
            ZeroMemory(&dd, sizeof(dd));
            dd.cb = sizeof(dd);
        }
        std::stable_sort(out.begin(), out.end(), [](const ParsecAdapterCandidate& a, const ParsecAdapterCandidate& b) {
            return a.tier > b.tier;
        });
        return out;
    }

    static int CountReadyParsecDisplays() {
        int count = 0;
        for (const auto& c : EnumerateParsecCandidates()) {
            if (c.tier >= 1) ++count;
        }
        return count;
    }

    static std::vector<std::string> FindAllParsecDisplayNames(bool attached_only, bool ready_only = false) {
        std::vector<std::string> parsec_devs;
        auto cands = EnumerateParsecCandidates();
        for (const auto& c : cands) {
            if (attached_only && c.tier < 3) continue;
            if (ready_only && c.tier < 1) continue;
            parsec_devs.push_back(c.device_name);
        }
        return parsec_devs;
    }

    // Builds a valid DEVMODEA for a display adapter (even when currently detached from desktop),
    // supporting both Landscape (DMDO_DEFAULT) and Portrait (DMDO_90 / DMDO_270) orientations.
    static bool BuildTargetDevMode(const char* dev_name, int width, int height, int hz,
                                   LONG pos_x, LONG pos_y, DEVMODEA& out_dm,
                                   DWORD orientation = DMDO_DEFAULT) {
        ZeroMemory(&out_dm, sizeof(out_dm));
        out_dm.dmSize = sizeof(out_dm);

        DEVMODEA exact_mode = {};
        DEVMODEA same_res_60 = {};
        DEVMODEA swapped_mode = {};
        DEVMODEA first_valid = {};
        bool has_exact = false;
        bool has_res60 = false;
        bool has_swapped = false;
        bool has_first = false;
        const bool is_90_or_270 = (orientation == DMDO_90 || orientation == DMDO_270);

        DEVMODEA cand = {};
        cand.dmSize = sizeof(cand);
        for (DWORD m = 0; EnumDisplaySettingsExA(dev_name, m, &cand, EDS_ROTATEDMODE); ++m) {
            if (!has_first && cand.dmPelsWidth >= 480 && cand.dmPelsHeight >= 480) {
                first_valid = cand;
                has_first = true;
            }
            if (static_cast<int>(cand.dmPelsWidth) == width &&
                static_cast<int>(cand.dmPelsHeight) == height &&
                cand.dmDisplayOrientation == orientation) {
                if (static_cast<int>(cand.dmDisplayFrequency) == hz) {
                    exact_mode = cand;
                    has_exact = true;
                    break;
                }
                if (cand.dmDisplayFrequency == 60 && !has_res60) {
                    same_res_60 = cand;
                    has_res60 = true;
                }
            }
            if (is_90_or_270 && !has_swapped &&
                static_cast<int>(cand.dmPelsWidth) == height &&
                static_cast<int>(cand.dmPelsHeight) == width &&
                cand.dmDisplayOrientation == DMDO_DEFAULT &&
                (static_cast<int>(cand.dmDisplayFrequency) == hz || cand.dmDisplayFrequency == 60)) {
                swapped_mode = cand;
                has_swapped = true;
            }
            ZeroMemory(&cand, sizeof(cand));
            cand.dmSize = sizeof(cand);
        }

        if (has_exact) {
            out_dm = exact_mode;
        } else if (has_res60) {
            out_dm = same_res_60;
        } else if (has_swapped) {
            out_dm = swapped_mode;
            out_dm.dmPelsWidth = static_cast<DWORD>(width);
            out_dm.dmPelsHeight = static_cast<DWORD>(height);
            out_dm.dmDisplayOrientation = orientation;
        } else if (EnumDisplaySettingsA(dev_name, ENUM_CURRENT_SETTINGS, &out_dm) && out_dm.dmPelsWidth >= 480) {
            out_dm.dmPelsWidth = static_cast<DWORD>(width);
            out_dm.dmPelsHeight = static_cast<DWORD>(height);
            out_dm.dmDisplayFrequency = static_cast<DWORD>(hz);
            out_dm.dmDisplayOrientation = orientation;
        } else if (EnumDisplaySettingsA(dev_name, ENUM_REGISTRY_SETTINGS, &out_dm) && out_dm.dmPelsWidth >= 480) {
            out_dm.dmPelsWidth = static_cast<DWORD>(width);
            out_dm.dmPelsHeight = static_cast<DWORD>(height);
            out_dm.dmDisplayFrequency = static_cast<DWORD>(hz);
            out_dm.dmDisplayOrientation = orientation;
        } else if (has_first) {
            out_dm = first_valid;
            out_dm.dmDisplayOrientation = orientation;
        }

        out_dm.dmSize = sizeof(out_dm);
        out_dm.dmPosition.x = pos_x;
        out_dm.dmPosition.y = pos_y;
        out_dm.dmBitsPerPel = 32;
        out_dm.dmDisplayOrientation = orientation;
        if (out_dm.dmPelsWidth < 480 || out_dm.dmPelsHeight < 480) {
            out_dm.dmPelsWidth = static_cast<DWORD>(width);
            out_dm.dmPelsHeight = static_cast<DWORD>(height);
        }
        if (out_dm.dmDisplayFrequency == 0) {
            out_dm.dmDisplayFrequency = static_cast<DWORD>(hz > 0 ? hz : 60);
        }
        out_dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL |
                          DM_DISPLAYFREQUENCY | DM_DISPLAYORIENTATION;
        return true;
    }

    // Ensures Parsec Virtual Displays are attached & arranged alongside any native host display(s),
    // preserving the Host's native Primary Monitor as Monitor 0 and extending Parsec displays as Monitor 1/2
    // (or using Parsec Monitor 0 as Primary when the Host is headless or virtual_only == true).
    static void EnsureExtendedDesktopLayout(int width = 1920, int height = 1080, int hz = 60,
                                            int target_parsec_count = 3, bool virtual_only = false,
                                            uint32_t target_virtual_dpi = 0,
                                            const std::vector<NativeDisplayRect>* target_specs = nullptr) {
        auto native_rects = FindNativeAttachedDisplayRects();
        std::vector<std::string> parsec_devs = FindAllParsecDisplayNames(false, true);
        if (parsec_devs.empty()) {
            parsec_devs = FindAllParsecDisplayNames(false, false);
        }
        if (target_parsec_count >= 0 && static_cast<int>(parsec_devs.size()) > target_parsec_count) {
            parsec_devs.resize(static_cast<size_t>(target_parsec_count));
        }

        auto resolve_spec_mode = [&](size_t idx, int& out_w, int& out_h, int& out_hz) {
            out_w = width;
            out_h = height;
            out_hz = (target_specs && !target_specs->empty() && (*target_specs)[0].hz >= 30)
                ? static_cast<int>((*target_specs)[0].hz)
                : hz;
            if (target_specs && idx < target_specs->size()) {
                const auto& sp = (*target_specs)[idx];
                long sw = sp.rect.right - sp.rect.left;
                long sh = sp.rect.bottom - sp.rect.top;
                if (sw >= 640 && sh >= 480) {
                    out_w = static_cast<int>(sw);
                    out_h = static_cast<int>(sh);
                }
                if (sp.hz >= 30) {
                    // Match captured monitor refresh (e.g. 60Hz physical -> 60Hz virtual) so DWM,
                    // multi-stream GPU encode, and Client pacing lock 1:1 without 120->60 beat/drop spikes.
                    out_hz = static_cast<int>(sp.hz);
                }
            }
        };

        std::vector<std::string> attached_devs = FindAllParsecDisplayNames(true);
        OMNI_LOG_VDD(LOG_LEVEL_INFO, "EnsureExtendedDesktopLayout: native=%zu, parsec=%zu (%zu attached, first='%s'), target_parsec=%d, virtual_only=%d",
                      native_rects.size(), parsec_devs.size(), attached_devs.size(),
                      parsec_devs.empty() ? "none" : parsec_devs[0].c_str(),
                      target_parsec_count, virtual_only ? 1 : 0);

        // Detach any extra attached Parsec displays beyond target_parsec_count so Windows never keeps unstreamed displays active
        RunOnInteractiveDesktop([&]() {
            if (target_parsec_count >= 0 && attached_devs.size() > parsec_devs.size()) {
                for (const auto& adev : attached_devs) {
                    bool keep = false;
                    for (const auto& pdev : parsec_devs) {
                        if (_stricmp(adev.c_str(), pdev.c_str()) == 0) {
                            keep = true;
                            break;
                        }
                    }
                    if (!keep) {
                        DEVMODEA off_dm = {};
                        off_dm.dmSize = sizeof(off_dm);
                        off_dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT;
                        LONG drc = ChangeDisplaySettingsExA(adev.c_str(), &off_dm, nullptr,
                                                            CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
                        OMNI_LOG_VDD(LOG_LEVEL_INFO, "Detached extra Parsec display '%s' beyond target=%d rc=%ld",
                                      adev.c_str(), target_parsec_count, drc);
                    }
                }
            }

            if (!parsec_devs.empty()) {
                // Wake any newly hot-plugged virtual outputs first if Windows left them unattached
                if (attached_devs.size() < parsec_devs.size()) {
                    LONG sdc_rc = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY);
                    OMNI_LOG_VDD(LOG_LEVEL_INFO, "Pre-layout SetDisplayConfig(SDC_TOPOLOGY_EXTEND | SDC_APPLY) rc=%ld", sdc_rc);
                    auto mode_wait_dl = std::chrono::steady_clock::now() + 600ms;
                    while (std::chrono::steady_clock::now() < mode_wait_dl) {
                        std::this_thread::sleep_for(60ms);
                        auto refreshed = FindAllParsecDisplayNames(false);
                        if (!refreshed.empty()) parsec_devs = refreshed;
                        bool all_modes_ready = !parsec_devs.empty();
                        for (const auto& pd : parsec_devs) {
                            DEVMODEA probe_dm = {};
                            probe_dm.dmSize = sizeof(probe_dm);
                            if (!EnumDisplaySettingsA(pd.c_str(), 0, &probe_dm)) {
                                all_modes_ready = false;
                                break;
                            }
                        }
                        if (all_modes_ready) break;
                    }
                    // SetDisplayConfig(SDC_TOPOLOGY_EXTEND | SDC_APPLY) can wake previously detached
                    // physical displays (e.g. \\.\DISPLAY1). Re-scan native_rects so virtual_only
                    // detaches them cleanly instead of leaving a 3-monitor desktop.
                    native_rects = FindNativeAttachedDisplayRects();
                }

                std::printf("[VDD] Configuring %zu Parsec Virtual Display(s) (%dx%d @ %dHz) (%zu native display(s) %s)...\n",
                            parsec_devs.size(), width, height, hz, native_rects.size(),
                            virtual_only ? "to detach" : "preserved");

                auto apply_mode_size = [&](const char* dev_name, LONG req_w, LONG req_h, int req_hz, LONG pos_x, LONG pos_y, bool is_primary) -> LONG {
                    DEVMODEA dm = {};
                    BuildTargetDevMode(dev_name, static_cast<int>(req_w), static_cast<int>(req_h), req_hz, pos_x, pos_y, dm);
                    DWORD flags = CDS_UPDATEREGISTRY | CDS_NORESET | (is_primary ? CDS_SET_PRIMARY : 0);
                    LONG rc = ChangeDisplaySettingsExA(dev_name, &dm, nullptr, flags, nullptr);
                    OMNI_LOG_VDD(LOG_LEVEL_INFO, "ChangeDisplaySettingsExA('%s', %lux%lu@%lu, pos=(%ld,%ld), pri=%d) rc=%ld",
                                  dev_name, dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency, pos_x, pos_y,
                                  is_primary ? 1 : 0, rc);
                    if (rc != DISP_CHANGE_SUCCESSFUL && req_hz != 60) {
                        // Retry exact requested resolution at 60 Hz before falling back to mode 0
                        DEVMODEA dm60 = {};
                        BuildTargetDevMode(dev_name, static_cast<int>(req_w), static_cast<int>(req_h), 60, pos_x, pos_y, dm60);
                        rc = ChangeDisplaySettingsExA(dev_name, &dm60, nullptr, flags, nullptr);
                        OMNI_LOG_VDD(LOG_LEVEL_INFO, "Retry60Hz ChangeDisplaySettingsExA('%s', %lux%lu@%lu) rc=%ld",
                                      dev_name, dm60.dmPelsWidth, dm60.dmPelsHeight, dm60.dmDisplayFrequency, rc);
                    }
                    if (rc != DISP_CHANGE_SUCCESSFUL) {
                        // Fallback: seed purely from enumerated mode 0 + position so driver-preferred timing attaches cleanly
                        DEVMODEA fb = {};
                        fb.dmSize = sizeof(fb);
                        if (EnumDisplaySettingsA(dev_name, 0, &fb)) {
                            fb.dmPosition.x = pos_x;
                            fb.dmPosition.y = pos_y;
                            fb.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT;
                            LONG rc2 = ChangeDisplaySettingsExA(dev_name, &fb, nullptr, flags, nullptr);
                            OMNI_LOG_VDD(LOG_LEVEL_WARN, "Fallback ChangeDisplaySettingsExA('%s', %lux%lu) rc=%ld",
                                          dev_name, fb.dmPelsWidth, fb.dmPelsHeight, rc2);
                            return rc2;
                        }
                    }
                    return rc;
                };
                auto apply_mode_for_index = [&](size_t idx, const char* dev_name, LONG pos_x, LONG pos_y, bool is_primary, LONG& out_applied_w) -> LONG {
                    int pw = width, ph = height, phz = hz;
                    resolve_spec_mode(idx, pw, ph, phz);
                    out_applied_w = static_cast<LONG>(pw);
                    return apply_mode_size(dev_name, pw, ph, phz, pos_x, pos_y, is_primary);
                };

                auto apply_mode_layout_batch = [&]() {
                    if (native_rects.empty() || virtual_only) {
                        // Headless or RDP Virtual-Only mode: Parsec Display 0 becomes Primary at (0,0), extras extend right
                        // matching each physical monitor's resolution & vertical alignment when available;
                        // park any attached native displays cleanly to the right in the same batch so (0,0) vacates atomically.
                        LONG p0_w = static_cast<LONG>(width);
                        apply_mode_for_index(0, parsec_devs[0].c_str(), 0, 0, true, p0_w);
                        LONG pri_top = (target_specs && !target_specs->empty()) ? (*target_specs)[0].rect.top : 0;
                        LONG next_x = p0_w;
                        for (size_t p = 1; p < parsec_devs.size(); ++p) {
                            LONG py = (target_specs && p < target_specs->size())
                                ? ((*target_specs)[p].rect.top - pri_top) : 0;
                            LONG pw_applied = static_cast<LONG>(width);
                            apply_mode_for_index(p, parsec_devs[p].c_str(), next_x, py, false, pw_applied);
                            next_x += pw_applied;
                        }
                        for (const auto& nr : native_rects) {
                            DEVMODEA off_dm = {};
                            off_dm.dmSize = sizeof(off_dm);
                            off_dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT;
                            LONG drc = ChangeDisplaySettingsExA(nr.device_name.c_str(), &off_dm, nullptr,
                                                                CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
                            OMNI_LOG_VDD(LOG_LEVEL_INFO, "Detached native display '%s' in virtual-only layout batch rc=%ld",
                                          nr.device_name.c_str(), drc);
                        }
                    } else {
                        // Mirror Mode: preserve native Host desktop/Primary display untouched! Extend Parsec displays to its right.
                        LONG next_x = 0;
                        LONG base_y = 0;
                        for (const auto& nr : native_rects) {
                            next_x = std::max(next_x, nr.rect.right);
                            if (nr.is_primary) base_y = nr.rect.top;
                        }
                        for (size_t p = 0; p < parsec_devs.size(); ++p) {
                            LONG pw_applied = static_cast<LONG>(width);
                            apply_mode_for_index(p, parsec_devs[p].c_str(), next_x, base_y, false, pw_applied);
                            next_x += pw_applied;
                        }
                    }
                };
                apply_mode_layout_batch();

                // Commit desktop layout cleanly (retry once after PnP settle if Windows returns DISP_CHANGE_FAILED)
                LONG commit_rc = ChangeDisplaySettingsExA(nullptr, nullptr, nullptr, 0, nullptr);
                OMNI_LOG_VDD(LOG_LEVEL_INFO, "Commit ChangeDisplaySettingsExA(NULL) rc=%ld", commit_rc);
                if (commit_rc != DISP_CHANGE_SUCCESSFUL) {
                    std::this_thread::sleep_for(250ms);
                    auto fresh_devs = FindAllParsecDisplayNames(false);
                    if (!fresh_devs.empty()) parsec_devs = fresh_devs;
                    apply_mode_layout_batch();
                    commit_rc = ChangeDisplaySettingsExA(nullptr, nullptr, nullptr, 0, nullptr);
                    OMNI_LOG_VDD(LOG_LEVEL_INFO, "Retry Commit ChangeDisplaySettingsExA(NULL) rc=%ld", commit_rc);
                }

                // If an adapter refused Primary migration and stayed anchored at (0,0) colliding with Parsec Display 0,
                // fall back cleanly to extending Parsec displays to the right of the remaining native display(s).
                if (virtual_only && !native_rects.empty()) {
                    auto post_nat = FindNativeAttachedDisplayRects();
                    DEVMODEA p0_dm = {};
                    p0_dm.dmSize = sizeof(p0_dm);
                    bool p0_ok = EnumDisplaySettingsA(parsec_devs[0].c_str(), ENUM_CURRENT_SETTINGS, &p0_dm);
                    bool overlaps_native = false;
                    if (p0_ok) {
                        for (const auto& nr : post_nat) {
                            if (nr.rect.left == p0_dm.dmPosition.x && nr.rect.top == p0_dm.dmPosition.y) {
                                overlaps_native = true;
                                break;
                            }
                        }
                    }
                    if (overlaps_native) {
                        LONG fallback_x = 0;
                        for (const auto& nr : post_nat) {
                            fallback_x = std::max(fallback_x, nr.rect.right);
                        }
                        OMNI_LOG_VDD(LOG_LEVEL_WARN, "Adapter kept native display at (%ld,%ld); parking %zu Parsec display(s) non-overlapping at x=%ld...",
                                      p0_dm.dmPosition.x, p0_dm.dmPosition.y, parsec_devs.size(), fallback_x);
                        for (size_t p = 0; p < parsec_devs.size(); ++p) {
                            LONG pw_applied = static_cast<LONG>(width);
                            apply_mode_for_index(p, parsec_devs[p].c_str(), fallback_x, 0, false, pw_applied);
                            fallback_x += pw_applied;
                        }
                        ChangeDisplaySettingsExA(nullptr, nullptr, nullptr, 0, nullptr);
                    }
                }

                auto post_attached = FindAllParsecDisplayNames(true);
                if (post_attached.size() < parsec_devs.size()) {
                    OMNI_LOG_VDD(LOG_LEVEL_WARN, "Only %zu/%zu Parsec displays attached after commit; retrying SetDisplayConfig(EXTEND)...",
                                  post_attached.size(), parsec_devs.size());
                    LONG retry_sdc = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY);
                    std::this_thread::sleep_for(300ms);
                    post_attached = FindAllParsecDisplayNames(true);
                    OMNI_LOG_VDD(LOG_LEVEL_INFO, "Retry SetDisplayConfig rc=%ld -> %zu/%zu attached",
                                  retry_sdc, post_attached.size(), parsec_devs.size());
                } else {
                    OMNI_LOG_VDD(LOG_LEVEL_INFO, "Extended desktop topology applied cleanly with %zu attached Parsec Virtual Display(s)",
                                  post_attached.size());
                }
                if (target_specs && !target_specs->empty()) {
                    SyncVirtualDisplaysDpiScalesLocked(*target_specs, target_virtual_dpi);
                } else if (target_virtual_dpi >= 96) {
                    SyncVirtualDisplaysDpiScaleLocked(target_virtual_dpi);
                }
                return;
            }

            // Fallback: If Parsec VDD is unavailable, arrange whatever native displays exist
            LONG native_rc = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY);
            OMNI_LOG_VDD(LOG_LEVEL_INFO, "Extended desktop topology applied to native displays (rc=%ld)", native_rc);
        });
    }

    void StartWindowLayoutTracker() {
        win_event_tracker_.Start();
    }

    void RecordClientResolutionRequest(uint8_t stream_id, uint32_t width, uint32_t height) {
        client_res_tracker_.Record(stream_id, width, height);
    }

    void ClearClientResolutionRequests() {
        client_res_tracker_.Clear();
    }

    void SetVirtualSetupInProgress(bool active) {
        client_res_tracker_.SetVirtualSetupInProgress(active);
    }

    bool ShouldDeferResolutionApply(bool is_rdp_session_active) const {
        return client_res_tracker_.ShouldDeferImmediateApply(
            is_rdp_session_active,
            physical_displays_detached_.load(std::memory_order_acquire));
    }

    bool ApplyPendingClientResolutions() {
        auto pending = client_res_tracker_.SnapshotAll();
        bool any_applied = false;
        for (const auto& item : pending) {
            OMNI_LOG_ACT("ApplyingDeferredClientResolution: stream=%u target=%ux%u",
                          item.first, item.second.first, item.second.second);
            if (SetDisplayResolution(item.first, item.second.first, item.second.second)) {
                any_applied = true;
            }
        }
        return any_applied;
    }

    // Dynamically switches the target streamed monitor's resolution & orientation (Landscape/Portrait)
    // on the live interactive desktop while preserving other monitors' orientations and packing without overlap.
    bool SetDisplayResolution(uint8_t stream_id, uint32_t target_w, uint32_t target_h) {
        if (target_w < 480 || target_h < 480) return false;
        bool ok = false;
        RunOnInteractiveDesktop([&]() {
            struct MonItem {
                std::string dev;
                RECT rc{};
                DWORD hz = 60;
                DWORD orientation = DMDO_DEFAULT;
                bool pri = false;
                bool is_parsec = false;
            };
            std::vector<MonItem> mons;
            bool vonly = physical_displays_detached_.load(std::memory_order_acquire);
            DISPLAY_DEVICEA dd = {};
            dd.cb = sizeof(dd);
            for (DWORD i = 0; EnumDisplayDevicesA(nullptr, i, &dd, 0); ++i) {
                if ((dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) == 0) continue;
                bool is_p = IsParsecDisplayDevice(dd);
                if (vonly && !is_p) continue;
                DEVMODEA adm = {};
                adm.dmSize = sizeof(adm);
                if (EnumDisplaySettingsA(dd.DeviceName, ENUM_CURRENT_SETTINGS, &adm)) {
                    MonItem mi;
                    mi.dev = dd.DeviceName;
                    mi.pri = (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0;
                    mi.is_parsec = is_p;
                    mi.hz = adm.dmDisplayFrequency > 0 ? adm.dmDisplayFrequency : 60;
                    mi.orientation = adm.dmDisplayOrientation;
                    mi.rc = { adm.dmPosition.x, adm.dmPosition.y,
                              adm.dmPosition.x + static_cast<LONG>(adm.dmPelsWidth),
                              adm.dmPosition.y + static_cast<LONG>(adm.dmPelsHeight) };
                    mons.push_back(std::move(mi));
                }
            }
            if (mons.empty()) return;
            std::sort(mons.begin(), mons.end(), [](const MonItem& a, const MonItem& b) {
                if (a.pri != b.pri) return a.pri > b.pri;
                if (a.rc.left != b.rc.left) return a.rc.left < b.rc.left;
                return a.rc.top < b.rc.top;
            });
            size_t idx = (stream_id < mons.size()) ? static_cast<size_t>(stream_id) : 0;
            LONG cur_w = mons[idx].rc.right - mons[idx].rc.left;
            LONG cur_h = mons[idx].rc.bottom - mons[idx].rc.top;
            if (cur_w == static_cast<LONG>(target_w) && cur_h == static_cast<LONG>(target_h)) {
                OMNI_LOG_ACT("ResolutionMatch: device='%s' stream=%u already=%ux%u (ori=%lu)",
                              mons[idx].dev.c_str(), stream_id, target_w, target_h,
                              static_cast<unsigned long>(mons[idx].orientation));
                ok = true;
                return;
            }

            // Stage target resolution/orientation + re-pack all monitors horizontally so no gap/overlap breaks commit
            LONG next_x = 0;
            bool all_staged = true;
            DWORD applied_ori = mons[idx].orientation;
            for (size_t i = 0; i < mons.size(); ++i) {
                int w = (i == idx) ? static_cast<int>(target_w) : static_cast<int>(mons[i].rc.right - mons[i].rc.left);
                int h = (i == idx) ? static_cast<int>(target_h) : static_cast<int>(mons[i].rc.bottom - mons[i].rc.top);
                int hz = static_cast<int>(mons[i].hz);
                DWORD ori = mons[i].orientation;
                if (i == idx) {
                    ori = (target_h > target_w)
                        ? ((mons[i].orientation == DMDO_270) ? DMDO_270 : DMDO_90)
                        : DMDO_DEFAULT;
                    applied_ori = ori;
                }
                DEVMODEA dm = {};
                BuildTargetDevMode(mons[i].dev.c_str(), w, h, hz, next_x, 0, dm, ori);
                DWORD flags = CDS_UPDATEREGISTRY | CDS_NORESET | (mons[i].pri ? CDS_SET_PRIMARY : 0);
                LONG rc = ChangeDisplaySettingsExA(mons[i].dev.c_str(), &dm, nullptr, flags, nullptr);
                if (rc != DISP_CHANGE_SUCCESSFUL && hz != 60) {
                    BuildTargetDevMode(mons[i].dev.c_str(), w, h, 60, next_x, 0, dm, ori);
                    rc = ChangeDisplaySettingsExA(mons[i].dev.c_str(), &dm, nullptr, flags, nullptr);
                }
                if (rc != DISP_CHANGE_SUCCESSFUL && i == idx && target_h > target_w) {
                    // Fallback: try DMDO_270 or native portrait mode with DMDO_DEFAULT
                    DWORD alt_oris[2] = {
                        static_cast<DWORD>(ori == DMDO_90 ? DMDO_270 : DMDO_90),
                        static_cast<DWORD>(DMDO_DEFAULT)
                    };
                    for (DWORD alt_ori : alt_oris) {
                        BuildTargetDevMode(mons[i].dev.c_str(), w, h, 60, next_x, 0, dm, alt_ori);
                        rc = ChangeDisplaySettingsExA(mons[i].dev.c_str(), &dm, nullptr, flags, nullptr);
                        if (rc == DISP_CHANGE_SUCCESSFUL) {
                            applied_ori = alt_ori;
                            break;
                        }
                    }
                }
                if (rc != DISP_CHANGE_SUCCESSFUL && ori == DMDO_DEFAULT) {
                    // Driver fallback: retry without DM_DISPLAYORIENTATION flag
                    dm.dmFields &= ~DM_DISPLAYORIENTATION;
                    rc = ChangeDisplaySettingsExA(mons[i].dev.c_str(), &dm, nullptr, flags, nullptr);
                }
                if (rc != DISP_CHANGE_SUCCESSFUL) {
                    all_staged = false;
                }
                next_x += static_cast<LONG>(w);
            }
            LONG commit_rc = all_staged
                ? ChangeDisplaySettingsExA(nullptr, nullptr, nullptr, 0, nullptr)
                : DISP_CHANGE_FAILED;
            OMNI_LOG_ACT("ResolutionMatch: device='%s' stream=%u from=%ldx%ld to=%ux%u ori=%lu rc=%ld (%s)",
                          mons[idx].dev.c_str(), stream_id, cur_w, cur_h, target_w, target_h,
                          static_cast<unsigned long>(applied_ori),
                          commit_rc, (commit_rc == DISP_CHANGE_SUCCESSFUL) ? "OK" : "FAILED");
            ok = (commit_rc == DISP_CHANGE_SUCCESSFUL);
        });
        return ok;
    }

    using LayoutStatusCallback = std::function<void(bool ready, const char* stage_msg)>;

    void SetLayoutStatusCallback(LayoutStatusCallback cb) {
        std::lock_guard<std::mutex> lk(layout_cb_mutex_);
        layout_status_cb_ = std::move(cb);
    }

    void NotifyLayoutStatus(bool ready, const char* stage_msg) {
        LayoutStatusCallback cb;
        {
            std::lock_guard<std::mutex> lk(layout_cb_mutex_);
            cb = layout_status_cb_;
        }
        if (cb) {
            cb(ready, stage_msg ? stage_msg : "");
        }
    }

    void Shutdown(bool preserve_detached_for_handoff = false) {
        win_event_tracker_.Stop();
        local_curtain_.Shutdown();
        StopEnforceWorker();
        ++settle_generation_;
        if (settle_thread_.joinable()) {
            settle_thread_.join();
        }
        if (!running_.exchange(false)) return;

        if (!preserve_detached_for_handoff) {
            RestorePhysicalDisplays(false);
        }

        {
            std::lock_guard<std::mutex> lock(vdd_mutex_);
            if (!preserve_detached_for_handoff && !FindNativeAttachedDisplayRects().empty()) {
                if (QueryMttDeviceStatus() == VddDeviceStatus::DEVICE_OK) {
                    SetMttDeviceEnabled(false);
                }
            }
            configured_monitor_count_ = 0;
        }
    }

private:
    void SavePhysicalSnapshotToRegistryLocked() const {
        HKEY hKey = HostStartupManager::OpenOrCreateSharedRegistryKey(KEY_READ | KEY_WRITE);
        if (!hKey) return;
        std::string serialized;
        for (const auto& nd : saved_physical_displays_) {
            char rec[256];
            std::snprintf(rec, sizeof(rec), "%s,%ld,%ld,%lu,%ld,%ld,%d,%lu,%lu,%ld;",
                          nd.device_name.c_str(),
                          nd.rect.right - nd.rect.left,
                          nd.rect.bottom - nd.rect.top,
                          static_cast<unsigned long>(nd.hz),
                          nd.rect.left,
                          nd.rect.top,
                          nd.is_primary ? 1 : 0,
                          static_cast<unsigned long>(nd.dpi),
                          static_cast<unsigned long>(nd.taskbar_edge),
                          nd.taskbar_thickness);
            serialized += rec;
        }
        DWORD det_dw = 1;
        RegSetValueExA(hKey, "PhysicalDisplaysDetached", 0, REG_DWORD,
                       reinterpret_cast<const BYTE*>(&det_dw), sizeof(DWORD));
        RegSetValueExA(hKey, "SavedPhysicalDisplays", 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(serialized.c_str()),
                       static_cast<DWORD>(serialized.size() + 1));
        RegCloseKey(hKey);
    }

    void ClearPhysicalSnapshotRegistryLocked() const {
        HKEY hKey = HostStartupManager::OpenOrCreateSharedRegistryKey(KEY_READ | KEY_WRITE);
        if (!hKey) return;
        RegDeleteValueA(hKey, "PhysicalDisplaysDetached");
        RegDeleteValueA(hKey, "SavedPhysicalDisplays");
        RegCloseKey(hKey);
    }

    void LoadPhysicalSnapshotFromRegistryLocked() {
        if (!saved_physical_displays_.empty()) return;
        HKEY hKey = HostStartupManager::OpenOrCreateSharedRegistryKey(KEY_READ);
        if (!hKey) return;
        char buf[1024] = {};
        DWORD sz = sizeof(buf);
        DWORD type = 0;
        if (RegQueryValueExA(hKey, "SavedPhysicalDisplays", nullptr, &type,
                             reinterpret_cast<LPBYTE>(buf), &sz) == ERROR_SUCCESS &&
            type == REG_SZ && buf[0] != '\0') {
            std::string all = buf;
            size_t start = 0;
            while (start < all.size()) {
                size_t semi = all.find(';', start);
                std::string token = (semi == std::string::npos) ? all.substr(start) : all.substr(start, semi - start);
                start = (semi == std::string::npos) ? all.size() : semi + 1;
                if (token.empty()) continue;

                char dev[64] = {};
                long w = 0, h = 0, x = 0, y = 0, tb_thick = 0;
                unsigned long hz = 60, dpi = 96, tb_edge = omni::common::kTaskbarEdgeBottom;
                int pri = 0;
                int parsed = std::sscanf(token.c_str(), "%63[^,],%ld,%ld,%lu,%ld,%ld,%d,%lu,%lu,%ld",
                                         dev, &w, &h, &hz, &x, &y, &pri, &dpi, &tb_edge, &tb_thick);
                if (parsed >= 7 && w >= 640 && h >= 480) {
                    NativeDisplayRect nd;
                    nd.device_name = dev;
                    nd.rect.left = x;
                    nd.rect.top = y;
                    nd.rect.right = x + w;
                    nd.rect.bottom = y + h;
                    nd.hz = static_cast<DWORD>(hz > 0 ? hz : 60);
                    nd.is_primary = (pri != 0);
                    nd.dpi = (parsed >= 8 && dpi >= 96) ? static_cast<uint32_t>(dpi) : 96;
                    nd.taskbar_edge = (parsed >= 9) ? static_cast<uint32_t>(tb_edge) : omni::common::kTaskbarEdgeBottom;
                    nd.taskbar_thickness = (parsed >= 10) ? tb_thick : 0;
                    saved_physical_displays_.push_back(nd);
                }
            }
        }
        RegCloseKey(hKey);
    }

    // Non-interactive, capture-excluded privacy curtain shown strictly over native Host displays
    // that refuse OS-level CCD/GDI detach (e.g., Hyper-V Video / certain OEM basic adapters)
    // during Windows Account Logon virtual-only sessions.
    class LocalPrivacyCurtain {
    public:
        ~LocalPrivacyCurtain() { Shutdown(); }

        void SetLocalInputBlocked(bool blocked) {
            s_block_local_input_.store(blocked, std::memory_order_release);
            if (!blocked && !started_.load(std::memory_order_acquire)) {
                return;
            }
            EnsureThreadStarted();
            if (tid_.load(std::memory_order_acquire) != 0) {
                if (!PostThreadMessageA(tid_.load(std::memory_order_acquire), kMsgSyncCurtain, 0, 0)) {
                    OMNI_LOG_VDD(LOG_LEVEL_WARN, "PostThreadMessageA(kMsgSyncCurtain hook) failed err=%lu", GetLastError());
                }
            }
        }

        void Show(const std::vector<NativeDisplayRect>& rects, bool require_capture_exclusion = true) {
            if (rects.empty()) {
                Clear();
                return;
            }
            EnsureThreadStarted();
            {
                std::lock_guard<std::mutex> lk(mu_);
                desired_rects_ = rects;
                require_capture_exclusion_ = require_capture_exclusion;
            }
            if (tid_.load(std::memory_order_acquire) != 0) {
                if (!PostThreadMessageA(tid_.load(std::memory_order_acquire), kMsgSyncCurtain, 0, 0)) {
                    OMNI_LOG_VDD(LOG_LEVEL_WARN, "PostThreadMessageA(kMsgSyncCurtain) failed err=%lu", GetLastError());
                }
            }
        }

        void Clear() {
            if (!started_.load(std::memory_order_acquire)) return;
            {
                std::lock_guard<std::mutex> lk(mu_);
                desired_rects_.clear();
            }
            if (tid_.load(std::memory_order_acquire) != 0) {
                if (!PostThreadMessageA(tid_.load(std::memory_order_acquire), kMsgSyncCurtain, 0, 0)) {
                    OMNI_LOG_VDD(LOG_LEVEL_WARN, "PostThreadMessageA(kMsgSyncCurtain) failed err=%lu", GetLastError());
                }
            }
        }

        void Shutdown() {
            s_block_local_input_.store(false, std::memory_order_release);
            if (!started_.exchange(false)) return;
            DWORD t = tid_.load(std::memory_order_acquire);
            if (t != 0) {
                PostThreadMessageA(t, WM_QUIT, 0, 0);
            }
            if (worker_.joinable()) {
                worker_.join();
            }
            tid_.store(0, std::memory_order_release);
        }

    private:
        static constexpr UINT kMsgSyncCurtain = WM_APP + 17;
#ifndef WDA_EXCLUDEFROMCAPTURE
        static constexpr DWORD kWdaExcludeFromCapture = 0x00000011;
#else
        static constexpr DWORD kWdaExcludeFromCapture = WDA_EXCLUDEFROMCAPTURE;
#endif
        static inline std::atomic<bool> s_block_local_input_{false};

        static LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wparam, LPARAM lparam) {
            if (nCode == HC_ACTION && s_block_local_input_.load(std::memory_order_acquire)) {
                const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lparam);
                if (ms && ParsecVddManager::ShouldBlockLocalHardwareInput(
                              true,
                              (ms->flags & LLMHF_INJECTED) != 0,
                              ms->dwExtraInfo,
                              OMNI_INJECTED_INPUT_TAG)) {
                    return 1;
                }
            }
            return CallNextHookEx(nullptr, nCode, wparam, lparam);
        }

        static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wparam, LPARAM lparam) {
            if (nCode == HC_ACTION && s_block_local_input_.load(std::memory_order_acquire)) {
                const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lparam);
                bool ctrl_alt = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0 &&
                                (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
                bool is_ctrl_alt_del = (kb && kb->vkCode == VK_DELETE && ctrl_alt);
                bool is_ctrl_alt_end = (kb && kb->vkCode == VK_END && ctrl_alt);
                bool win_held = (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0 ||
                                (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;
                bool is_win_lock = (kb && kb->vkCode == 'L' && win_held);
                if (kb && !is_ctrl_alt_del && !is_ctrl_alt_end && !is_win_lock &&
                    ParsecVddManager::ShouldBlockLocalHardwareInput(
                        true,
                        (kb->flags & LLKHF_INJECTED) != 0,
                        kb->dwExtraInfo,
                        OMNI_INJECTED_INPUT_TAG)) {
                    return 1;
                }
            }
            return CallNextHookEx(nullptr, nCode, wparam, lparam);
        }

        static LRESULT CALLBACK CurtainWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
            switch (msg) {
                case WM_NCHITTEST:
                    return HTTRANSPARENT;
                case WM_SETCURSOR:
                    SetCursor(nullptr);
                    return TRUE;
                case WM_MOUSEACTIVATE:
                    return MA_NOACTIVATE;
                case WM_ERASEBKGND:
                    return 1;
                case WM_PAINT: {
                    PAINTSTRUCT ps;
                    HDC hdc = BeginPaint(hwnd, &ps);
                    RECT rc = {};
                    GetClientRect(hwnd, &rc);

                    HBRUSH bg = CreateSolidBrush(RGB(8, 12, 10));
                    FillRect(hdc, &rc, bg);
                    DeleteObject(bg);

                    int w = rc.right - rc.left;
                    int h = rc.bottom - rc.top;
                    int card_w = std::min(w - 40, 580);
                    int card_h = 156;
                    RECT card = { (w - card_w) / 2, (h - card_h) / 2, (w + card_w) / 2, (h + card_h) / 2 };
                    HBRUSH card_bg = CreateSolidBrush(RGB(13, 21, 17));
                    FillRect(hdc, &card, card_bg);
                    DeleteObject(card_bg);

                    RECT accent = { card.left, card.top, card.right, card.top + 4 };
                    HBRUSH ac_br = CreateSolidBrush(RGB(0, 230, 118));
                    FillRect(hdc, &accent, ac_br);
                    DeleteObject(ac_br);

                    SetBkMode(hdc, TRANSPARENT);
                    HFONT hTitleFont = CreateFontA(24, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                                   OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                                   DEFAULT_PITCH, "Segoe UI");
                    HFONT hBodyFont = CreateFontA(16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                                  OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                                  DEFAULT_PITCH, "Segoe UI");

                    HGDIOBJ old_f = SelectObject(hdc, hTitleFont);
                    SetTextColor(hdc, RGB(236, 253, 245));
                    RECT r1 = { card.left + 20, card.top + 26, card.right - 20, card.top + 62 };
                    DrawTextA(hdc, "Host Display Locked - Remote Session Active", -1, &r1, DT_CENTER | DT_SINGLELINE | DT_NOPREFIX);

                    SelectObject(hdc, hBodyFont);
                    SetTextColor(hdc, RGB(156, 175, 165));
                    RECT r2 = { card.left + 20, card.top + 72, card.right - 20, card.top + 100 };
                    DrawTextA(hdc, "Local display & input are locked for privacy during a remote session.", -1, &r2, DT_CENTER | DT_SINGLELINE | DT_NOPREFIX);

                    SetTextColor(hdc, RGB(74, 222, 128));
                    RECT r3 = { card.left + 20, card.top + 106, card.right - 20, card.top + 134 };
                    DrawTextA(hdc, "Press Ctrl+Alt+Del (or Ctrl+Alt+End) to Sign In Locally.", -1, &r3, DT_CENTER | DT_SINGLELINE | DT_NOPREFIX);

                    SelectObject(hdc, old_f);
                    DeleteObject(hTitleFont);
                    DeleteObject(hBodyFont);
                    EndPaint(hwnd, &ps);
                    return 0;
                }
                default:
                    return DefWindowProcA(hwnd, msg, wparam, lparam);
            }
        }

        void EnsureThreadStarted() {
            std::unique_lock<std::mutex> lk(mu_);
            if (!started_.exchange(true, std::memory_order_acq_rel)) {
                ready_ = false;
                worker_ = std::thread([this]() { ThreadMain(); });
            }
            if (!ready_) {
                cv_.wait_for(lk, 2000ms, [this]() { return ready_; });
            }
        }

        void ThreadMain() {
            SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            HDESK hDesk = OpenDesktopA("Default", 0, FALSE,
                                       DESKTOP_HOOKCONTROL | DESKTOP_CREATEWINDOW |
                                       DESKTOP_WRITEOBJECTS | DESKTOP_READOBJECTS);
            if (!hDesk) {
                hDesk = OpenInputDesktop(0, FALSE, MAXIMUM_ALLOWED);
            }
            if (hDesk) {
                if (!SetThreadDesktop(hDesk)) {
                    OMNI_LOG_VDD(LOG_LEVEL_WARN, "Curtain SetThreadDesktop failed err=%lu", GetLastError());
                }
            }

            MSG msg = {};
            PeekMessageA(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

            WNDCLASSEXA wc = { sizeof(wc) };
            wc.lpfnWndProc = CurtainWndProc;
            wc.hInstance = GetModuleHandleA(nullptr);
            wc.lpszClassName = "OmniRDLocalPrivacyCurtainWnd";
            if (!RegisterClassExA(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
                OMNI_LOG_VDD(LOG_LEVEL_WARN, "Curtain RegisterClassExA failed err=%lu", GetLastError());
            }

            tid_.store(GetCurrentThreadId(), std::memory_order_release);
            {
                std::lock_guard<std::mutex> lk(mu_);
                ready_ = true;
            }
            cv_.notify_all();

            std::vector<HWND> hwnds;
            std::vector<RECT> active_rects;
            HHOOK mouse_hook = nullptr;
            HHOOK kbd_hook = nullptr;
            using PfnSetDisplayAffinity = BOOL(WINAPI*)(HWND, DWORD);
            auto pSetDisplayAffinity = reinterpret_cast<PfnSetDisplayAffinity>(
                GetProcAddress(GetModuleHandleA("user32.dll"), "SetWindowDisplayAffinity"));

            auto sync_hooks = [&]() {
                bool want = s_block_local_input_.load(std::memory_order_acquire);
                if (want) {
                    HMODULE hmod = GetModuleHandleA(nullptr);
                    if (!mouse_hook) {
                        mouse_hook = SetWindowsHookExA(WH_MOUSE_LL, LowLevelMouseProc, hmod, 0);
                        if (!mouse_hook) {
                            OMNI_LOG_VDD(LOG_LEVEL_WARN, "SetWindowsHookExA(WH_MOUSE_LL) failed err=%lu", GetLastError());
                        }
                    }
                    if (!kbd_hook) {
                        kbd_hook = SetWindowsHookExA(WH_KEYBOARD_LL, LowLevelKeyboardProc, hmod, 0);
                        if (!kbd_hook) {
                            OMNI_LOG_VDD(LOG_LEVEL_WARN, "SetWindowsHookExA(WH_KEYBOARD_LL) failed err=%lu", GetLastError());
                        }
                    }
                    if (mouse_hook || kbd_hook) {
                        OMNI_LOG_VDD(LOG_LEVEL_INFO, "Privacy local hardware input lock ARMED (mouse=%d kbd=%d).",
                                      mouse_hook ? 1 : 0, kbd_hook ? 1 : 0);
                    }
                } else {
                    bool had_any = (mouse_hook != nullptr || kbd_hook != nullptr);
                    if (mouse_hook) {
                        UnhookWindowsHookEx(mouse_hook);
                        mouse_hook = nullptr;
                    }
                    if (kbd_hook) {
                        UnhookWindowsHookEx(kbd_hook);
                        kbd_hook = nullptr;
                    }
                    if (had_any) {
                        OMNI_LOG_VDD(LOG_LEVEL_INFO, "Privacy local hardware input lock RELEASED.");
                    }
                }
            };

            auto destroy_list = [](std::vector<HWND>& list) {
                for (HWND h : list) {
                    if (h && IsWindow(h)) DestroyWindow(h);
                }
                list.clear();
            };

            auto sync_windows = [&]() {
                sync_hooks();
                std::vector<NativeDisplayRect> rects;
                bool req_wda = true;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    rects = desired_rects_;
                    req_wda = require_capture_exclusion_;
                }
                if (rects.empty()) {
                    destroy_list(hwnds);
                    active_rects.clear();
                    return;
                }

                // Skip destroy/recreate if exact same rectangles are already active (eliminates blink)
                if (rects.size() == hwnds.size() && rects.size() == active_rects.size()) {
                    bool same = true;
                    for (size_t i = 0; i < rects.size(); ++i) {
                        if (!hwnds[i] || !IsWindow(hwnds[i]) ||
                            rects[i].rect.left   != active_rects[i].left ||
                            rects[i].rect.top    != active_rects[i].top  ||
                            rects[i].rect.right  != active_rects[i].right ||
                            rects[i].rect.bottom != active_rects[i].bottom) {
                            same = false;
                            break;
                        }
                    }
                    if (same) {
                        for (size_t i = 0; i < hwnds.size(); ++i) {
                            int w = std::max<int>(100, active_rects[i].right - active_rects[i].left);
                            int h = std::max<int>(100, active_rects[i].bottom - active_rects[i].top);
                            SetWindowPos(hwnds[i], HWND_TOPMOST,
                                         active_rects[i].left, active_rects[i].top, w, h,
                                         SWP_NOACTIVATE | SWP_SHOWWINDOW);
                        }
                        return;
                    }
                }

                std::vector<HWND> new_hwnds;
                std::vector<RECT> new_rects;
                for (const auto& nd : rects) {
                    int w = std::max<int>(100, nd.rect.right - nd.rect.left);
                    int h = std::max<int>(100, nd.rect.bottom - nd.rect.top);
                    HWND hwnd = CreateWindowExA(
                        ParsecVddManager::GetPrivacyCurtainExStyle(),
                        "OmniRDLocalPrivacyCurtainWnd",
                        "Omni_RD Privacy Lock",
                        WS_POPUP,
                        nd.rect.left, nd.rect.top, w, h,
                        nullptr, nullptr, GetModuleHandleA(nullptr), nullptr);
                    if (!hwnd) {
                        OMNI_LOG_VDD(LOG_LEVEL_WARN, "Curtain CreateWindowExA failed err=%lu", GetLastError());
                        continue;
                    }

                    SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
                    SetWindowPos(hwnd, HWND_TOPMOST, nd.rect.left, nd.rect.top, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
                    bool excluded = (pSetDisplayAffinity && pSetDisplayAffinity(hwnd, kWdaExcludeFromCapture) != FALSE);
                    if (!excluded) {
                        if (req_wda) {
                            OMNI_LOG_VDD(LOG_LEVEL_WARN, "SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE) unavailable (err=%lu); skipping overlapping privacy overlay.", GetLastError());
                            DestroyWindow(hwnd);
                            continue;
                        }
                        OMNI_LOG_VDD(LOG_LEVEL_INFO, "WDA_EXCLUDEFROMCAPTURE unavailable (err=%lu), keeping opaque curtain on non-captured physical display.", GetLastError());
                    }
                    InvalidateRect(hwnd, nullptr, TRUE);
                    new_hwnds.push_back(hwnd);
                    new_rects.push_back(nd.rect);
                }

                destroy_list(hwnds);
                hwnds.swap(new_hwnds);
                active_rects.swap(new_rects);
                OMNI_LOG_VDD(LOG_LEVEL_INFO, "LocalPrivacyCurtain synced: %zu window(s) active (tid=%lu)", hwnds.size(), GetCurrentThreadId());
            };

            sync_hooks();
            while (GetMessageA(&msg, nullptr, 0, 0) > 0) {
                if (msg.hwnd == nullptr && msg.message == kMsgSyncCurtain) {
                    sync_windows();
                    continue;
                }
                TranslateMessage(&msg);
                DispatchMessageA(&msg);
            }

            if (mouse_hook) {
                UnhookWindowsHookEx(mouse_hook);
                mouse_hook = nullptr;
            }
            if (kbd_hook) {
                UnhookWindowsHookEx(kbd_hook);
                kbd_hook = nullptr;
            }
            destroy_list(hwnds);
            active_rects.clear();
            if (hDesk) {
                CloseDesktop(hDesk);
                hDesk = nullptr;
            }
        }

        std::mutex mu_;
        std::condition_variable cv_;
        bool ready_ = false;
        std::atomic<bool> started_{false};
        std::atomic<DWORD> tid_{0};
        std::vector<NativeDisplayRect> desired_rects_;
        bool require_capture_exclusion_ = true;
        std::thread worker_;
    };

    struct AttachedMonitorArea {
        std::string device_name;
        HMONITOR hmon = nullptr;
        RECT rc_monitor{};
        RECT rc_work{};
        bool is_primary = false;
        bool is_parsec = false;
    };

    struct OpenWindowSnapshot {
        HWND hwnd = nullptr;
        std::string app_key;
        size_t src_ordinal = 0;
        RECT src_work{};
        RECT win_rect{};
        bool is_maximized = false;
        bool is_minimized = false;
        WINDOWPLACEMENT wp{};
    };

    static std::string GetWindowLayoutLedgerPath() {
        char prog_data[MAX_PATH] = {};
        std::string base = "C:\\ProgramData";
        if (GetEnvironmentVariableA("ProgramData", prog_data, MAX_PATH) > 0 && prog_data[0] != '\0') {
            base = prog_data;
        }
        std::string dir = base + "\\Omni_RD";
        CreateDirectoryA(dir.c_str(), nullptr);
        return dir + "\\window_layout.ini";
    }

    static omni::common::WindowLayoutLedger& LayoutLedger() {
        static omni::common::WindowLayoutLedger s_ledger;
        static std::once_flag s_load_once;
        std::call_once(s_load_once, []() {
            s_ledger.LoadFromFile(GetWindowLayoutLedgerPath());
        });
        return s_ledger;
    }

    static std::string BuildWindowAppKey(HWND hwnd) {
        if (!hwnd || !IsWindow(hwnd)) return {};
        char cls[128] = {};
        GetClassNameA(hwnd, cls, sizeof(cls));
        std::string exe_base;
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid != 0) {
            HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (hProc) {
                char path_buf[MAX_PATH] = {};
                DWORD sz = MAX_PATH;
                if (QueryFullProcessImageNameA(hProc, 0, path_buf, &sz) && sz > 0) {
                    const char* slash = std::strrchr(path_buf, '\\');
                    exe_base = slash ? (slash + 1) : path_buf;
                }
                CloseHandle(hProc);
            }
        }
        return omni::common::WindowLayoutLedger::BuildAppKey(exe_base, cls);
    }

    static std::string GetWindowTitleSafe(HWND hwnd) {
        if (!hwnd || !IsWindow(hwnd)) return {};
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (omni::common::ShouldSkipWindowForDiagAndMigration(pid, GetCurrentProcessId(), nullptr)) {
            return {};
        }
        char buf[160] = {};
        int len = GetWindowTextA(hwnd, buf, static_cast<int>(sizeof(buf)));
        if (len <= 0) return {};
        return omni::common::SanitizeDiagTitle(std::string(buf, static_cast<size_t>(len)), 48);
    }

    static bool IsWindowDwmCloaked(HWND hwnd) {
        using PfnDwmGetWindowAttribute = HRESULT(WINAPI*)(HWND, DWORD, PVOID, DWORD);
        static PfnDwmGetWindowAttribute pfn_dwm = []() -> PfnDwmGetWindowAttribute {
            HMODULE mod = GetModuleHandleA("dwmapi.dll");
            if (!mod) mod = LoadLibraryA("dwmapi.dll");
            return mod ? reinterpret_cast<PfnDwmGetWindowAttribute>(GetProcAddress(mod, "DwmGetWindowAttribute")) : nullptr;
        }();
        if (!pfn_dwm || !hwnd) return false;
        DWORD cloaked = 0;
        return SUCCEEDED(pfn_dwm(hwnd, 14 /* DWMWA_CLOAKED */, &cloaked, sizeof(cloaked))) && (cloaked != 0);
    }

    static bool IsSkipSystemWindowClass(const char* cls) {
        if (!cls || cls[0] == '\0') return false;
        static const char* const kSkipClasses[] = {
            "Progman", "WorkerW", "Shell_TrayWnd", "Shell_SecondaryTrayWnd",
            "OmniRDLocalPrivacyCurtainWnd", "OmniRDHostDashboard", "OmniRDHostDashboardV2",
            "OmniRDHostPowerMonitor", "OmniRDHostTrayWnd",
            "Windows.UI.Core.CoreWindow", "IME", "MSCTFIME UI",
            "EdgeUiInputTopWndClass", "EdgeUiInputWndClass", "NotifyIconOverflowWindow",
            "TopLevelWindowForOverflowXamlIsland", "Shell_InputSwitchTopLevelWindow",
            "Xaml_WindowedPopupClass", "ForegroundStaging",
            "ApplicationManager_DesktopShellWindow", "SearchHost",
            "DummyDWMListenerWindow", "StartMenuExperienceHost", "ShellExperienceHost"
        };
        for (const char* skip : kSkipClasses) {
            if (_stricmp(cls, skip) == 0) return true;
        }
        return false;
    }

    static const char* ClassifyWindowExclusionReason(HWND hwnd) {
        if (!hwnd || !IsWindow(hwnd)) return "invalid";
        DWORD win_pid = 0;
        GetWindowThreadProcessId(hwnd, &win_pid);
        if (omni::common::ShouldSkipWindowForDiagAndMigration(win_pid, GetCurrentProcessId(), nullptr)) {
            return "own_process";
        }
        if (!IsWindowVisible(hwnd)) return "not_visible";
        LONG_PTR style = GetWindowLongPtrA(hwnd, GWL_STYLE);
        LONG_PTR ex_style = GetWindowLongPtrA(hwnd, GWL_EXSTYLE);
        // Honor official Windows Shell taskbar rule: owned windows with WS_EX_APPWINDOW (e.g. ShareX editors) DO appear on taskbar.
        if (GetWindow(hwnd, GW_OWNER) != nullptr && (ex_style & WS_EX_APPWINDOW) == 0) return "owned_no_appwindow";
        if ((style & WS_CHILD) != 0) return "child";
        if ((ex_style & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT)) != 0) return "tool_or_noactivate";
        if ((ex_style & WS_EX_LAYERED) != 0) {
            BYTE alpha = 255;
            DWORD lwa_flags = 0;
            if (GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &lwa_flags) &&
                (lwa_flags & LWA_ALPHA) != 0 && alpha < 8) {
                return "transparent_alpha";
            }
        }

        char cls[128] = {};
        if (GetClassNameA(hwnd, cls, sizeof(cls)) > 0 && IsSkipSystemWindowClass(cls)) {
            return "skip_class";
        }

        if (!IsIconic(hwnd) &&
            (style & WS_POPUP) != 0 &&
            (style & (WS_CAPTION | WS_THICKFRAME)) == 0 &&
            GetWindowTextLengthA(hwnd) == 0) {
            return "untitled_popup";
        }

        if (IsWindowDwmCloaked(hwnd)) {
            return "cloaked";
        }

        if (!IsIconic(hwnd)) {
            RECT r = {};
            if (!GetWindowRect(hwnd, &r) || (r.right - r.left) < 60 || (r.bottom - r.top) < 40) {
                return "tiny";
            }
        }
        return nullptr;
    }

    static int ResolveMonitorOrdinalForRect(const std::vector<AttachedMonitorArea>& mons, const RECT& ref_rect) {
        if (mons.empty()) return -1;
        HMONITOR hm = MonitorFromRect(&ref_rect, MONITOR_DEFAULTTONULL);
        if (hm) {
            for (size_t i = 0; i < mons.size(); ++i) {
                if (mons[i].hmon == hm) return static_cast<int>(i);
            }
        }
        LONG cx = (ref_rect.left + ref_rect.right) / 2;
        LONG cy = (ref_rect.top + ref_rect.bottom) / 2;
        for (size_t i = 0; i < mons.size(); ++i) {
            const RECT& mr = mons[i].rc_monitor;
            if (cx >= mr.left && cx < mr.right && cy >= mr.top && cy < mr.bottom) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    static omni::common::WindowDiagEntry BuildWindowDiagEntry(
        HWND hwnd,
        const std::vector<AttachedMonitorArea>& mons,
        const std::vector<omni::common::DisplayWorkRect>& mon_rects,
        const char* exclude_reason) {
        omni::common::WindowDiagEntry e;
        e.hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        e.pid = static_cast<uint32_t>(pid);
        e.app_key = BuildWindowAppKey(hwnd);
        e.title = GetWindowTitleSafe(hwnd);
        e.visible = IsWindowVisible(hwnd) != FALSE;
        e.iconic = IsIconic(hwnd) != FALSE;
        e.zoomed = IsZoomed(hwnd) != FALSE;
        e.cloaked = IsWindowDwmCloaked(hwnd);
        e.excluded = (exclude_reason != nullptr);
        if (exclude_reason) e.exclude_reason = exclude_reason;

        RECT wr = {};
        if (GetWindowRect(hwnd, &wr)) {
            e.rect = { wr.left, wr.top, wr.right, wr.bottom };
        }
        WINDOWPLACEMENT wp = {};
        wp.length = sizeof(WINDOWPLACEMENT);
        if (GetWindowPlacement(hwnd, &wp)) {
            e.show_cmd = static_cast<uint32_t>(wp.showCmd);
            if (!mons.empty()) {
                const RECT& pw = mons[0].rc_work;
                e.normal_rect = omni::common::ConvertWorkspaceRectToScreenRect(
                    { wp.rcNormalPosition.left, wp.rcNormalPosition.top,
                      wp.rcNormalPosition.right, wp.rcNormalPosition.bottom },
                    { pw.left, pw.top, pw.right, pw.bottom });
            } else {
                e.normal_rect = { wp.rcNormalPosition.left, wp.rcNormalPosition.top,
                                  wp.rcNormalPosition.right, wp.rcNormalPosition.bottom };
            }
        }

        RECT ref_rect = wr;
        if (e.iconic && (e.normal_rect.right - e.normal_rect.left) >= 60 &&
            (e.normal_rect.bottom - e.normal_rect.top) >= 40) {
            ref_rect = { e.normal_rect.left, e.normal_rect.top, e.normal_rect.right, e.normal_rect.bottom };
        }
        e.live_mon = ResolveMonitorOrdinalForRect(mons, ref_rect);
        e.offscreen = omni::common::IsWindowOffscreenFromMonitors(
            e.rect, e.visible, e.iconic, e.cloaked,
            mon_rects.empty() ? nullptr : mon_rects.data(), mon_rects.size());

        omni::common::WindowPlacementRecord lrec{};
        if (LayoutLedger().LookupByHwnd(e.hwnd, lrec)) {
            e.ledger_hwnd_mon = static_cast<int>(lrec.monitor_ordinal);
        }
        if (LayoutLedger().LookupByAppKey(e.app_key, lrec)) {
            e.ledger_app_mon = static_cast<int>(lrec.monitor_ordinal);
        }
        return e;
    }

    static std::vector<omni::common::WindowDiagEntry> CaptureWindowDiagInventory(
        const std::vector<AttachedMonitorArea>& mons,
        bool include_notable_excluded = true) {
        std::vector<omni::common::WindowDiagEntry> out;
        std::vector<omni::common::DisplayWorkRect> mon_rects;
        mon_rects.reserve(mons.size());
        for (const auto& m : mons) {
            mon_rects.push_back({ m.rc_monitor.left, m.rc_monitor.top, m.rc_monitor.right, m.rc_monitor.bottom });
        }

        std::thread worker([&]() {
            SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            HDESK hDesk = OpenDesktopA("Default", 0, FALSE,
                                       DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_ENUMERATE);
            if (hDesk) SetThreadDesktop(hDesk);

            struct Ctx {
                const std::vector<AttachedMonitorArea>* mons;
                const std::vector<omni::common::DisplayWorkRect>* mon_rects;
                std::vector<omni::common::WindowDiagEntry>* out;
                bool include_notable_excluded;
            } ctx{ &mons, &mon_rects, &out, include_notable_excluded };

            auto cb = [](HWND hwnd, LPARAM lp) -> BOOL {
                auto* c = reinterpret_cast<Ctx*>(lp);
                const char* excl = ClassifyWindowExclusionReason(hwnd);
                if (excl == nullptr) {
                    c->out->push_back(BuildWindowDiagEntry(hwnd, *c->mons, *c->mon_rects, nullptr));
                    return TRUE;
                }
                if (!c->include_notable_excluded) return TRUE;
                // Only record excluded windows that are potentially real user apps (skip own process & shell noise)
                if (std::strcmp(excl, "own_process") == 0 ||
                    std::strcmp(excl, "child") == 0 ||
                    std::strcmp(excl, "skip_class") == 0 ||
                    std::strcmp(excl, "untitled_popup") == 0 ||
                    std::strcmp(excl, "transparent_alpha") == 0 ||
                    std::strcmp(excl, "invalid") == 0) {
                    return TRUE;
                }
                bool is_vis = IsWindowVisible(hwnd) != FALSE;
                if (!is_vis && std::strcmp(excl, "cloaked") != 0) {
                    return TRUE;
                }
                char cls[128] = {};
                if (GetClassNameA(hwnd, cls, sizeof(cls)) > 0 && IsSkipSystemWindowClass(cls)) {
                    return TRUE;
                }
                int title_len = GetWindowTextLengthA(hwnd);
                // Record excluded windows that have a title AND are visible (e.g. cloaked, owned, tiny, toolwindow),
                // OR are cloaked with a non-empty title so hidden UWP/Teams/Edge windows show up in diagnostics!
                if (title_len > 0) {
                    c->out->push_back(BuildWindowDiagEntry(hwnd, *c->mons, *c->mon_rects, excl));
                }
                return TRUE;
            };
            EnumWindows(cb, reinterpret_cast<LPARAM>(&ctx));
            if (hDesk) CloseDesktop(hDesk);
        });
        if (worker.joinable()) worker.join();
        return out;
    }

    static void LogDesktopInventorySnapshot(
        const char* tag,
        const std::vector<AttachedMonitorArea>& mons,
        bool include_notable_excluded = true) {
        DWORD proc_sid = 0;
        ProcessIdToSessionId(GetCurrentProcessId(), &proc_sid);
        DWORD console_sid = WTSGetActiveConsoleSessionId();
        std::string desk_name = GetActiveInputDesktopName();

        std::vector<NativeDisplayRect> tb_specs;
        if (!mons.empty()) {
            CaptureMonitorTaskbarGeometry(mons, tb_specs, false, false);
        }
        auto entries = CaptureWindowDiagInventory(mons, include_notable_excluded);

        size_t eligible_cnt = 0, excluded_cnt = 0, offscreen_cnt = 0;
        for (const auto& e : entries) {
            if (e.excluded) ++excluded_cnt;
            else ++eligible_cnt;
            if (e.offscreen) ++offscreen_cnt;
        }
        size_t lh = 0, la = 0, lt = 0;
        LayoutLedger().GetCounts(lh, la, lt);

        std::string full_tag = std::string("WIN-SNAP:") + (tag ? tag : "Snapshot");
        OMNI_LOG_VDD(LOG_LEVEL_INFO,
                      "[%s] proc_sid=%lu console_sid=%lu desktop=%s monitors=%zu eligible=%zu notable_excl=%zu offscreen=%zu ledger=(hwnds=%zu,apps=%zu,tb=%zu)",
                      full_tag.c_str(), proc_sid, console_sid, desk_name.c_str(),
                      mons.size(), eligible_cnt, excluded_cnt, offscreen_cnt, lh, la, lt);

        for (size_t i = 0; i < mons.size(); ++i) {
            uint32_t tb_edge = omni::common::kTaskbarEdgeBottom;
            long tb_thick = 0;
            uint32_t dpi = 96;
            if (i < tb_specs.size()) {
                tb_edge = tb_specs[i].taskbar_edge;
                tb_thick = tb_specs[i].taskbar_thickness;
                dpi = tb_specs[i].dpi;
            }
            std::string mline = omni::common::FormatMonitorInventoryLine(
                full_tag.c_str(), i, mons[i].device_name, mons[i].is_primary, mons[i].is_parsec,
                { mons[i].rc_monitor.left, mons[i].rc_monitor.top, mons[i].rc_monitor.right, mons[i].rc_monitor.bottom },
                { mons[i].rc_work.left, mons[i].rc_work.top, mons[i].rc_work.right, mons[i].rc_work.bottom },
                tb_edge, tb_thick, dpi);
            OMNI_LOG_VDD(LOG_LEVEL_INFO, "%s", mline.c_str());
        }

        for (const auto& e : entries) {
            std::string wline = omni::common::FormatWindowDiagLine(full_tag.c_str(), e);
            OMNI_LOG_VDD(LOG_LEVEL_INFO, "%s", wline.c_str());
        }
    }

    // Real-time lightweight SetWinEventHook tracker that continuously records every user window move/resize
    // into WindowLayoutLedger and immediately corrects minimized taskbar-restore jumps from Monitor 2 -> Monitor 1.
    class WindowPlacementEventTracker {
    public:
        ~WindowPlacementEventTracker() { Stop(); }

        void Start() {
            if (running_.exchange(true)) return;
            worker_ = std::thread([this]() { ThreadMain(); });
        }

        void Stop() {
            if (!running_.exchange(false)) return;
            DWORD t = tid_.load(std::memory_order_acquire);
            if (t != 0) {
                PostThreadMessageA(t, WM_QUIT, 0, 0);
            }
            if (worker_.joinable()) {
                worker_.join();
            }
            tid_.store(0, std::memory_order_release);
            if (LayoutLedger().IsDirty()) {
                LayoutLedger().SaveToFile(GetWindowLayoutLedgerPath());
            }
        }

    private:
        static void CALLBACK WinEventProc(
            HWINEVENTHOOK /*hook*/,
            DWORD event,
            HWND hwnd,
            LONG idObject,
            LONG idChild,
            DWORD /*idEventThread*/,
            DWORD /*dwmsEventTime*/) {
            if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF || !hwnd) return;
            if (ParsecVddManager::IsLedgerSweepSuppressed()) return;
            if (!ParsecVddManager::IsDefaultDesktopActiveNow()) return;
            if (!ParsecVddManager::ShouldMigrateWindow(hwnd)) return;

            auto mons = ParsecVddManager::GetAttachedMonitorAreas(false, false);
            if (mons.size() <= 1 || ParsecVddManager::IsLedgerSweepSuppressed()) return;

            auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            std::string app_key = ParsecVddManager::BuildWindowAppKey(hwnd);
            std::string title = ParsecVddManager::GetWindowTitleSafe(hwnd);
            uint64_t hid = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));

            if (event == EVENT_SYSTEM_MINIMIZESTART) {
                RECT wr{};
                GetWindowRect(hwnd, &wr);
                HMONITOR cur_hm = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                size_t cur_ord = 0;
                for (size_t i = 0; i < mons.size(); ++i) {
                    if (mons[i].hmon == cur_hm) { cur_ord = i; break; }
                }
                OMNI_LOG_VDD(LOG_LEVEL_INFO,
                              "[WIN-TRACK:MinStart] hwnd=0x%llX app=%s mon=%zu rc=(%ld,%ld..%ld,%ld) title=\"%s\"",
                              static_cast<unsigned long long>(hid), app_key.c_str(), cur_ord,
                              wr.left, wr.top, wr.right, wr.bottom, title.c_str());
                return;
            }

            if (event == EVENT_SYSTEM_MINIMIZEEND) {
                // Per-HWND 2-second cooldown prevents fighting apps (like Excel) that emit bursts of MinimizeEnd events
                static std::unordered_map<uint64_t, int64_t> s_min_cooldown;
                auto it_cd = s_min_cooldown.find(hid);
                if (it_cd != s_min_cooldown.end() && (now_ms - it_cd->second) < 2000) {
                    return;
                }
                if (s_min_cooldown.size() > 256) s_min_cooldown.clear();
                // Check if user un-minimized a window from Monitor 2+ taskbar or a remembered Monitor 2+ app
                // and Windows mistakenly restored it onto Monitor 0.
                HMONITOR cur_hm = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                size_t cur_ord = 0;
                for (size_t i = 0; i < mons.size(); ++i) {
                    if (mons[i].hmon == cur_hm) { cur_ord = i; break; }
                }

                POINT pt{};
                bool has_cur = false;
                size_t cur_mon_ord = 0;
                bool cursor_in_tb = false;
                if (GetCursorPos(&pt)) {
                    for (size_t i = 0; i < mons.size(); ++i) {
                        const RECT& mr = mons[i].rc_monitor;
                        if (pt.x >= mr.left && pt.x < mr.right && pt.y >= mr.top && pt.y < mr.bottom) {
                            has_cur = true;
                            cur_mon_ord = i;
                            break;
                        }
                    }
                    auto pt_in_tray_cls = [&](const char* cls) -> bool {
                        HWND tw = nullptr;
                        while ((tw = FindWindowExA(nullptr, tw, cls, nullptr)) != nullptr) {
                            if (!IsWindowVisible(tw)) continue;
                            RECT tr = {};
                            if (GetWindowRect(tw, &tr) && PtInRect(&tr, pt)) return true;
                        }
                        return false;
                    };
                    cursor_in_tb = pt_in_tray_cls("Shell_TrayWnd") ||
                                   pt_in_tray_cls("Shell_SecondaryTrayWnd");
                }

                omni::common::WindowPlacementRecord lrec_h{}, lrec_a{};
                int lh_mon = LayoutLedger().LookupByHwnd(hid, lrec_h) ? static_cast<int>(lrec_h.monitor_ordinal) : -1;
                int la_mon = LayoutLedger().LookupByAppKey(app_key, lrec_a) ? static_cast<int>(lrec_a.monitor_ordinal) : -1;
                size_t desired_ord = LayoutLedger().ResolveTargetMonitorOrdinal(
                    hid, app_key, cur_ord, mons.size(), true, has_cur, cur_mon_ord, true, cursor_in_tb);
                OMNI_LOG_VDD(LOG_LEVEL_INFO,
                              "[WIN-TRACK:MinEnd] hwnd=0x%llX app=%s cur_mon=%zu -> desired_mon=%zu cursor_mon=%zu(in_tb=%d) ledger=(h:%d,a:%d) title=\"%s\"",
                              static_cast<unsigned long long>(hid), app_key.c_str(), cur_ord, desired_ord,
                              cur_mon_ord, cursor_in_tb ? 1 : 0, lh_mon, la_mon, title.c_str());
                if (desired_ord != cur_ord && desired_ord < mons.size()) {
                    s_min_cooldown[hid] = now_ms;
                    const auto& dst_mon = mons[desired_ord];
                    omni::common::DisplayWorkRect dw{
                        dst_mon.rc_work.left, dst_mon.rc_work.top,
                        dst_mon.rc_work.right, dst_mon.rc_work.bottom
                    };
                    omni::common::WindowPlacementRecord rec{};
                    omni::common::MigratedWindowRect target{};
                    if (LayoutLedger().LookupBest(hid, app_key, rec)) {
                        target = omni::common::WindowLayoutLedger::ResolveRectForTargetMonitor(rec, dw);
                    } else {
                        RECT wr{};
                        GetWindowRect(hwnd, &wr);
                        target = omni::common::SnapOffstreamWindowToWorkRect(
                            { wr.left, wr.top, wr.right, wr.bottom }, dw);
                    }
                    bool was_max = IsZoomed(hwnd) != FALSE;
                    if (was_max) ShowWindow(hwnd, SW_SHOWNORMAL);
                    SetWindowPos(hwnd, nullptr, static_cast<int>(target.x), static_cast<int>(target.y),
                                 static_cast<int>(target.w), static_cast<int>(target.h),
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                    if (was_max) ShowWindow(hwnd, SW_SHOWMAXIMIZED);
                    OMNI_LOG_VDD(LOG_LEVEL_INFO, "WinEvent(MinimizeEnd) restored '%s' onto Monitor %zu (was Monitor %zu).",
                                  app_key.c_str(), desired_ord, cur_ord);
                    return;
                }
            }

            if (event == EVENT_SYSTEM_MOVESIZEEND || event == EVENT_SYSTEM_MINIMIZEEND) {
                if (IsIconic(hwnd) || mons.size() < 2) return;
                if (ParsecVddManager::IsLedgerSweepSuppressed()) return;
                RECT wr{};
                if (!GetWindowRect(hwnd, &wr)) return;
                HMONITOR hm = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                size_t ord = 0;
                for (size_t i = 0; i < mons.size(); ++i) {
                    if (mons[i].hmon == hm) { ord = i; break; }
                }
                const RECT& mw = mons[ord].rc_work;
                auto rec = omni::common::WindowLayoutLedger::MakeRecordFromRects(
                    ord,
                    { mw.left, mw.top, mw.right, mw.bottom },
                    { wr.left, wr.top, wr.right, wr.bottom },
                    IsZoomed(hwnd) != FALSE,
                    false,
                    now_ms);
                LayoutLedger().RecordWindow(hid, app_key, rec);
                if (event == EVENT_SYSTEM_MOVESIZEEND) {
                    OMNI_LOG_VDD(LOG_LEVEL_INFO,
                                  "[WIN-TRACK:MoveEnd] hwnd=0x%llX app=%s mon=%zu state=%s rc=(%ld,%ld..%ld,%ld) title=\"%s\"",
                                  static_cast<unsigned long long>(hid), app_key.c_str(), ord,
                                  rec.is_maximized ? "MAX" : "NORM",
                                  wr.left, wr.top, wr.right, wr.bottom, title.c_str());
                }
            }
        }

        void ThreadMain() {
            SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            HDESK hDesk = OpenDesktopA("Default", 0, FALSE,
                                       DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_ENUMERATE | DESKTOP_HOOKCONTROL);
            if (hDesk) SetThreadDesktop(hDesk);

            tid_.store(GetCurrentThreadId(), std::memory_order_release);
            MSG msg = {};
            PeekMessageA(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

            HWINEVENTHOOK hMove = SetWinEventHook(
                EVENT_SYSTEM_MOVESIZEEND, EVENT_SYSTEM_MOVESIZEEND,
                nullptr, WinEventProc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
            HWINEVENTHOOK hMinStart = SetWinEventHook(
                EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZESTART,
                nullptr, WinEventProc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
            HWINEVENTHOOK hMin = SetWinEventHook(
                EVENT_SYSTEM_MINIMIZEEND, EVENT_SYSTEM_MINIMIZEEND,
                nullptr, WinEventProc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);

            // Ongoing diff-based diagnostic window placement tracker (zero noise when stationary,
            // full visibility into every monitor/window/taskbar transition before & during connections).
            std::unordered_map<uint64_t, std::string> last_diag_fp;
            std::unordered_map<uint64_t, omni::common::WindowDiagEntry> last_diag_entry;
            std::string last_diag_desktop = ParsecVddManager::GetActiveInputDesktopName();
            size_t last_diag_mon_cnt = SIZE_MAX;
            bool last_diag_any_parsec = false;

            auto sync_diag_tracker = [&](const std::vector<AttachedMonitorArea>& cur_mons,
                                         bool cur_any_parsec,
                                         const char* force_full_tag) {
                std::string cur_desk = ParsecVddManager::GetActiveInputDesktopName();
                bool topo_changed = (force_full_tag != nullptr) ||
                                    (cur_mons.size() != last_diag_mon_cnt) ||
                                    (cur_any_parsec != last_diag_any_parsec) ||
                                    (_stricmp(cur_desk.c_str(), last_diag_desktop.c_str()) != 0);
                if (topo_changed) {
                    const char* snap_tag = force_full_tag ? force_full_tag : "TopologyChange";
                    ParsecVddManager::LogDesktopInventorySnapshot(snap_tag, cur_mons, true);
                    auto entries = ParsecVddManager::CaptureWindowDiagInventory(cur_mons, true);
                    last_diag_fp.clear();
                    last_diag_entry.clear();
                    for (const auto& e : entries) {
                        last_diag_fp[e.hwnd] = omni::common::ComputeWindowDiagFingerprint(e);
                        last_diag_entry[e.hwnd] = e;
                    }
                    last_diag_mon_cnt = cur_mons.size();
                    last_diag_any_parsec = cur_any_parsec;
                    last_diag_desktop = cur_desk;
                    return;
                }

                auto entries = ParsecVddManager::CaptureWindowDiagInventory(cur_mons, true);
                std::unordered_map<uint64_t, std::string> next_fp;
                std::unordered_map<uint64_t, omni::common::WindowDiagEntry> next_entry;
                next_fp.reserve(entries.size());
                next_entry.reserve(entries.size());

                for (const auto& e : entries) {
                    std::string fp = omni::common::ComputeWindowDiagFingerprint(e);
                    auto it = last_diag_fp.find(e.hwnd);
                    if (it == last_diag_fp.end()) {
                        std::string line = omni::common::FormatWindowDiagLine("WIN-TRACK:Opened", e);
                        OMNI_LOG_VDD(LOG_LEVEL_INFO, "%s", line.c_str());
                    } else if (it->second != fp) {
                        const auto& prev = last_diag_entry[e.hwnd];
                        std::string line = omni::common::FormatWindowDiagLine("WIN-TRACK:Changed", e);
                        OMNI_LOG_VDD(LOG_LEVEL_INFO, "%s (prev_mon=%d prev_state=%s prev_off=%d)",
                                      line.c_str(), prev.live_mon,
                                      omni::common::WindowDiagStateLabel(prev.iconic, prev.zoomed),
                                      prev.offscreen ? 1 : 0);
                    }
                    if (e.offscreen && !e.excluded) {
                        auto it_prev = last_diag_entry.find(e.hwnd);
                        if (it_prev == last_diag_entry.end() || !it_prev->second.offscreen) {
                            std::string oline = omni::common::FormatWindowDiagLine("WIN-TRACK:OFFSCREEN", e);
                            OMNI_LOG_VDD(LOG_LEVEL_WARN, "%s", oline.c_str());
                        }
                    }
                    next_fp[e.hwnd] = std::move(fp);
                    next_entry[e.hwnd] = e;
                }
                for (const auto& kv : last_diag_entry) {
                    if (next_entry.find(kv.first) == next_entry.end()) {
                        const auto& prev = kv.second;
                        OMNI_LOG_VDD(LOG_LEVEL_INFO,
                                      "[WIN-TRACK:Closed] hwnd=0x%llX app=%s last_mon=%d last_state=%s excl=%d title=\"%s\"",
                                      static_cast<unsigned long long>(prev.hwnd),
                                      prev.app_key.empty() ? "?" : prev.app_key.c_str(),
                                      prev.live_mon,
                                      omni::common::WindowDiagStateLabel(prev.iconic, prev.zoomed),
                                      prev.excluded ? 1 : 0,
                                      omni::common::SanitizeDiagTitle(prev.title).c_str());
                    }
                }
                last_diag_fp = std::move(next_fp);
                last_diag_entry = std::move(next_entry);
            };

            // Immediately snapshot current multi-monitor windows & taskbars on startup so no manual wait
            // is needed after installing or logging into Windows RDP / Physical sessions!
            size_t last_mon_count = 0;
            bool last_any_parsec = false;

            auto specs_to_tb = [](const std::vector<NativeDisplayRect>& sp_list) {
                std::vector<omni::common::PersistedTaskbarSpec> tb;
                tb.reserve(sp_list.size());
                for (size_t i = 0; i < sp_list.size(); ++i) {
                    tb.push_back({
                        i,
                        sp_list[i].taskbar_edge,
                        sp_list[i].taskbar_thickness,
                        sp_list[i].rect.right - sp_list[i].rect.left,
                        sp_list[i].rect.bottom - sp_list[i].rect.top
                    });
                }
                return tb;
            };

            if (!ParsecVddManager::IsLedgerSweepSuppressed()) {
                auto init_mons = ParsecVddManager::GetAttachedMonitorAreas(false, false);
                last_mon_count = init_mons.size();
                for (const auto& m : init_mons) { if (m.is_parsec) { last_any_parsec = true; break; } }
                sync_diag_tracker(init_mons, last_any_parsec, "HostStartup");
                if (init_mons.size() >= 2 && ParsecVddManager::IsDefaultDesktopActiveNow()) {
                    // Never overwrite the persistent ledger during HostStartup when MttVDD virtual
                    // displays are already present (e.g. Winlogon -> User session handoff with a
                    // temporary virtual display before EnsureStreams/SettlePass1 runs).
                    if (last_any_parsec) {
                        OMNI_LOG_VDD(LOG_LEVEL_INFO,
                                      "[WIN-SNAP:HostStartup] Virtual display(s) already active on startup (%zu monitor(s)); preserving persisted ledger for settle pass.",
                                      init_mons.size());
                    } else {
                        std::vector<NativeDisplayRect> init_specs;
                        ParsecVddManager::CaptureMonitorTaskbarGeometry(init_mons, init_specs, true, false);
                        auto live_init_tb = specs_to_tb(init_specs);
                        auto probe_entries = ParsecVddManager::CaptureWindowDiagInventory(init_mons, false);
                        size_t live_non_min_sec = 0, rem_sec = 0, dropped_sec = 0;
                        for (const auto& pe : probe_entries) {
                            if (pe.live_mon > 0 && !pe.iconic) ++live_non_min_sec;
                            if (pe.ledger_hwnd_mon > 0) {
                                ++rem_sec;
                                if (pe.live_mon == 0) ++dropped_sec;
                            }
                        }
                        bool collapsed_wins = omni::common::ShouldBlockCollapsedLedgerOverwrite(
                            live_non_min_sec, rem_sec, probe_entries.size(), dropped_sec);
                        if (collapsed_wins) {
                            OMNI_LOG_VDD(LOG_LEVEL_INFO,
                                          "[WIN-SNAP:HostStartup] Detected collapsed Monitor 1+ windows (live_non_min_sec=%zu, dropped_sec=%zu/%zu, total=%zu); restoring from ledger.",
                                          live_non_min_sec, dropped_sec, rem_sec, probe_entries.size());
                        }
                        if (LayoutLedger().ShouldRestorePersistedTaskbars(live_init_tb.data(), live_init_tb.size(), false) ||
                            collapsed_wins) {
                            // A new external RDP/Console launch started with collapsed Windows taskbars or
                            // collapsed Monitor 2+ windows; restore remembered layout instead of overwriting ledger!
                            ParsecVddManager::PushSweepSuppress();
                            std::vector<NativeDisplayRect> empty_specs;
                            ParsecVddManager::ApplyMonitorTaskbarDimensions(init_mons, empty_specs);
                            init_mons = ParsecVddManager::GetAttachedMonitorAreas(false, false);
                            auto snaps = ParsecVddManager::CaptureOpenWindowsOnMonitors(init_mons, false);
                            if (!snaps.empty() && init_mons.size() >= 2) {
                                ParsecVddManager::MigrateSnapshotsToMonitors(snaps, init_mons, !collapsed_wins, "StartupRestore1");
                                std::this_thread::sleep_for(500ms);
                                init_mons = ParsecVddManager::GetAttachedMonitorAreas(false, false);
                                if (init_mons.size() >= 2) {
                                    ParsecVddManager::ApplyMonitorTaskbarDimensions(init_mons, empty_specs);
                                    init_mons = ParsecVddManager::GetAttachedMonitorAreas(false, false);
                                    ParsecVddManager::MigrateSnapshotsToMonitors(snaps, init_mons, true, "StartupRestore2");
                                }
                            }
                            OMNI_LOG_VDD(LOG_LEVEL_INFO,
                                          "Preserved persisted multi-row taskbars/windows on startup (%zu monitor(s), restored %zu window(s), collapsed_wins=%d).",
                                          init_mons.size(), snaps.size(), collapsed_wins ? 1 : 0);
                            ParsecVddManager::PopSweepSuppress(2000);
                        } else {
                            ParsecVddManager::CaptureMonitorTaskbarGeometry(init_mons, init_specs, true, true);
                            ParsecVddManager::CaptureOpenWindowsOnMonitors(init_mons, true);
                            if (LayoutLedger().IsDirty()) {
                                LayoutLedger().SaveToFile(GetWindowLayoutLedgerPath());
                            }
                        }
                    }
                }
            }

            UINT_PTR save_timer = SetTimer(nullptr, 0, 1500, nullptr);
            uint32_t tick_count = 0;
            while (running_.load(std::memory_order_acquire)) {
                BOOL gm = GetMessageA(&msg, nullptr, 0, 0);
                if (gm <= 0) break;
                if (msg.message == WM_TIMER) {
                    ++tick_count;
                    // While Omni RD virtual displays are actively streaming, back off the 1.5s
                    // EnumDisplayDevicesW/EnumDisplaySettingsW watchdog poll to every 6s (and still
                    // run the ~12s ledger snapshot) so we never stall DWM/DXGI every 1.5s.
                    if (last_any_parsec && (tick_count % 4) != 0) {
                        continue;
                    }
                    if (!ParsecVddManager::IsLedgerSweepSuppressed() &&
                        ParsecVddManager::IsDefaultDesktopActiveNow()) {
                        auto mons = ParsecVddManager::GetAttachedMonitorAreas(false, false);
                        bool any_parsec = false;
                        for (const auto& m : mons) { if (m.is_parsec) { any_parsec = true; break; } }

                        // Detect external multi-monitor reconnect/expansion (e.g., Omni RD disconnected to 1 physical
                        // monitor -> user reconnects via Windows RDP mstsc with 2 monitors, or plugs in Monitor 2).
                        // Restore remembered taskbars & window monitor assignments from WindowLayoutLedger BEFORE
                        // any periodic sweep can overwrite the ledger with Windows' collapsed Monitor 1 layout!
                        bool expanded_to_external_multi =
                            (mons.size() >= 2) && !any_parsec &&
                            (last_mon_count <= 1 || last_any_parsec);
                        if (expanded_to_external_multi) {
                            ParsecVddManager::PushSweepSuppress();
                            std::this_thread::sleep_for(350ms);
                            mons = ParsecVddManager::GetAttachedMonitorAreas(false, false);
                            any_parsec = false;
                            for (const auto& m : mons) { if (m.is_parsec) { any_parsec = true; break; } }
                            if (mons.size() >= 2 && !any_parsec) {
                                std::vector<NativeDisplayRect> empty_specs;
                                ParsecVddManager::ApplyMonitorTaskbarDimensions(mons, empty_specs);
                                mons = ParsecVddManager::GetAttachedMonitorAreas(false, false);
                                auto snaps = ParsecVddManager::CaptureOpenWindowsOnMonitors(mons, false);
                                if (!snaps.empty() && mons.size() >= 2) {
                                    ParsecVddManager::MigrateSnapshotsToMonitors(snaps, mons, false, "ExternalMulti1");
                                    std::this_thread::sleep_for(750ms);
                                    mons = ParsecVddManager::GetAttachedMonitorAreas(false, false);
                                    if (mons.size() >= 2) {
                                        ParsecVddManager::ApplyMonitorTaskbarDimensions(mons, empty_specs);
                                        mons = ParsecVddManager::GetAttachedMonitorAreas(false, false);
                                        ParsecVddManager::MigrateSnapshotsToMonitors(snaps, mons, true, "ExternalMulti2");
                                    }
                                }
                                OMNI_LOG_VDD(LOG_LEVEL_INFO,
                                              "Detected external multi-monitor reconnect (%zu -> %zu, virtual=%d->%d); restored %zu window(s) & taskbars from ledger.",
                                              last_mon_count, mons.size(), last_any_parsec ? 1 : 0, any_parsec ? 1 : 0, snaps.size());
                                sync_diag_tracker(mons, any_parsec, "PostExternalMultiRestore");
                            }
                            last_mon_count = mons.size();
                            last_any_parsec = any_parsec;
                            ParsecVddManager::PopSweepSuppress(2000);
                        } else {
                            last_mon_count = mons.size();
                            last_any_parsec = any_parsec;
                            // Continuously snapshot multi-monitor window & taskbar layouts (~10.5-12s cadence)
                            // so disconnecting RDP or Omni RD into a 1-monitor fallback never loses Monitor 2 state.
                            if (ParsecVddManager::ShouldRunWatchdogLedgerSweep(tick_count, any_parsec)) {
                                if (mons.size() >= 2) {
                                    std::vector<NativeDisplayRect> sweep_specs;
                                    ParsecVddManager::CaptureMonitorTaskbarGeometry(mons, sweep_specs, true, false);
                                    auto live_sweep_tb = specs_to_tb(sweep_specs);
                                    if (LayoutLedger().ShouldRestorePersistedTaskbars(
                                            live_sweep_tb.data(), live_sweep_tb.size(), true)) {
                                        std::vector<NativeDisplayRect> empty_specs;
                                        ParsecVddManager::PushSweepSuppress();
                                        ParsecVddManager::ApplyMonitorTaskbarDimensions(mons, empty_specs);
                                        ParsecVddManager::PopSweepSuppress(1500);
                                    } else {
                                        ParsecVddManager::CaptureMonitorTaskbarGeometry(mons, sweep_specs, true, true);
                                        ParsecVddManager::CaptureOpenWindowsOnMonitors(mons, true);
                                    }
                                }
                                // Continuously record ongoing window placement deltas & topology shifts (1+ monitors)
                                sync_diag_tracker(mons, any_parsec, nullptr);
                            }
                        }
                    } else if (!ParsecVddManager::IsDefaultDesktopActiveNow()) {
                        // Track physical/virtual state across Winlogon so external multi-mon expand still fires after unlock
                        auto mons = ParsecVddManager::GetAttachedMonitorAreas(false, false);
                        bool any_parsec = false;
                        for (const auto& m : mons) { if (m.is_parsec) { any_parsec = true; break; } }
                        if (ParsecVddManager::ShouldRunWatchdogLedgerSweep(tick_count, any_parsec) ||
                            mons.size() != last_mon_count || any_parsec != last_any_parsec) {
                            sync_diag_tracker(mons, any_parsec, nullptr);
                        }
                        last_mon_count = mons.size();
                        last_any_parsec = any_parsec;
                    }
                    if (LayoutLedger().IsDirty()) {
                        LayoutLedger().SaveToFile(GetWindowLayoutLedgerPath());
                    }
                }
                TranslateMessage(&msg);
                DispatchMessageA(&msg);
            }
            if (save_timer) KillTimer(nullptr, save_timer);
            if (hMove) UnhookWinEvent(hMove);
            if (hMinStart) UnhookWinEvent(hMinStart);
            if (hMin) UnhookWinEvent(hMin);
            if (hDesk) CloseDesktop(hDesk);
        }

        std::atomic<bool> running_{false};
        std::atomic<DWORD> tid_{0};
        std::thread worker_;
    };

    static std::vector<AttachedMonitorArea> GetAttachedMonitorAreas(bool parsec_only, bool native_only) {
        struct EnumCtx {
            std::vector<AttachedMonitorArea> out;
            bool parsec_only;
            bool native_only;
        } ctx{ {}, parsec_only, native_only };

        auto cb = [](HMONITOR hmon, HDC, LPRECT, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<EnumCtx*>(lp);
            MONITORINFOEXA mi = {};
            mi.cbSize = sizeof(mi);
            if (!GetMonitorInfoA(hmon, &mi)) return TRUE;

            bool is_parsec = false;
            DISPLAY_DEVICEA dd = {};
            dd.cb = sizeof(dd);
            for (DWORD idx = 0; EnumDisplayDevicesA(nullptr, idx, &dd, 0); ++idx) {
                if (_stricmp(dd.DeviceName, mi.szDevice) == 0) {
                    is_parsec = IsParsecDisplayDevice(dd);
                    break;
                }
            }

            if (c->parsec_only && !is_parsec) return TRUE;
            if (c->native_only && is_parsec) return TRUE;

            AttachedMonitorArea area;
            area.device_name = mi.szDevice;
            area.hmon = hmon;
            area.rc_monitor = mi.rcMonitor;
            area.rc_work = mi.rcWork;
            area.is_primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
            area.is_parsec = is_parsec;
            c->out.push_back(std::move(area));
            return TRUE;
        };
        EnumDisplayMonitors(nullptr, nullptr, cb, reinterpret_cast<LPARAM>(&ctx));

        std::sort(ctx.out.begin(), ctx.out.end(), [](const AttachedMonitorArea& a, const AttachedMonitorArea& b) {
            if (a.is_primary != b.is_primary) return a.is_primary > b.is_primary;
            if (a.rc_monitor.left != b.rc_monitor.left) return a.rc_monitor.left < b.rc_monitor.left;
            return a.rc_monitor.top < b.rc_monitor.top;
        });
        return ctx.out;
    }

    static bool ShouldMigrateWindow(HWND hwnd) {
        return ClassifyWindowExclusionReason(hwnd) == nullptr;
    }

    static std::vector<OpenWindowSnapshot> CaptureOpenWindowsOnMonitors(
        const std::vector<AttachedMonitorArea>& src_monitors,
        bool update_ledger = true) {
        std::vector<OpenWindowSnapshot> snaps;
        if (src_monitors.empty()) return snaps;

        std::thread worker([&]() {
            SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            HDESK hDesk = OpenDesktopA("Default", 0, FALSE,
                                       DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_ENUMERATE);
            if (hDesk) {
                SetThreadDesktop(hDesk);
            }

            struct CapturedItem {
                OpenWindowSnapshot snap;
                RECT ref_rect{};
            };
            struct EnumCtx {
                const std::vector<AttachedMonitorArea>* mons;
                std::vector<CapturedItem>* items;
            } ctx{ &src_monitors, nullptr };
            std::vector<CapturedItem> items;
            ctx.items = &items;

            auto cb = [](HWND hwnd, LPARAM lp) -> BOOL {
                auto* c = reinterpret_cast<EnumCtx*>(lp);
                if (!ShouldMigrateWindow(hwnd)) return TRUE;

                OpenWindowSnapshot s;
                s.hwnd = hwnd;
                s.is_minimized = IsIconic(hwnd) != FALSE;
                s.is_maximized = IsZoomed(hwnd) != FALSE;
                s.wp.length = sizeof(WINDOWPLACEMENT);
                if (!GetWindowPlacement(hwnd, &s.wp)) {
                    s.wp.length = 0;
                }
                if (!GetWindowRect(hwnd, &s.win_rect) && s.wp.length != 0) {
                    s.win_rect = s.wp.rcNormalPosition;
                }

                // For minimized windows, GetWindowRect is (-32000,-32000); inspect rcNormalPosition
                // (converted from WINDOWPLACEMENT workspace coordinates back to screen coordinates).
                RECT ref_rect = s.win_rect;
                if (s.is_minimized && s.wp.length == sizeof(WINDOWPLACEMENT) &&
                    (s.wp.rcNormalPosition.right - s.wp.rcNormalPosition.left) >= 100 &&
                    (s.wp.rcNormalPosition.bottom - s.wp.rcNormalPosition.top) >= 80) {
                    const RECT& pw = (*c->mons)[0].rc_work;
                    auto scr = omni::common::ConvertWorkspaceRectToScreenRect(
                        { s.wp.rcNormalPosition.left, s.wp.rcNormalPosition.top,
                          s.wp.rcNormalPosition.right, s.wp.rcNormalPosition.bottom },
                        { pw.left, pw.top, pw.right, pw.bottom });
                    ref_rect = { scr.left, scr.top, scr.right, scr.bottom };
                }

                HMONITOR hm = MonitorFromRect(&ref_rect, MONITOR_DEFAULTTONEAREST);
                size_t ord = SIZE_MAX;
                for (size_t i = 0; i < c->mons->size(); ++i) {
                    if ((*c->mons)[i].hmon == hm) {
                        ord = i;
                        break;
                    }
                }
                if (ord == SIZE_MAX) {
                    LONG cx = (ref_rect.left + ref_rect.right) / 2;
                    LONG cy = (ref_rect.top + ref_rect.bottom) / 2;
                    for (size_t i = 0; i < c->mons->size(); ++i) {
                        const RECT& mr = (*c->mons)[i].rc_monitor;
                        if (cx >= mr.left && cx < mr.right && cy >= mr.top && cy < mr.bottom) {
                            ord = i;
                            break;
                        }
                    }
                }
                if (ord == SIZE_MAX) return TRUE;

                s.src_ordinal = ord;
                s.src_work = (*c->mons)[ord].rc_work;
                s.app_key = BuildWindowAppKey(hwnd);
                c->items->push_back({ std::move(s), ref_rect });
                return TRUE;
            };
            EnumWindows(cb, reinterpret_cast<LPARAM>(&ctx));

            size_t live_non_min_on_secondary = 0;
            size_t remembered_hwnd_on_secondary = 0;
            size_t dropped_from_secondary = 0;
            for (const auto& it : items) {
                if (it.snap.src_ordinal > 0 && !it.snap.is_minimized) ++live_non_min_on_secondary;
                omni::common::WindowPlacementRecord prev_hwnd_rec{};
                if (LayoutLedger().LookupByHwnd(
                        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(it.snap.hwnd)), prev_hwnd_rec) &&
                    prev_hwnd_rec.monitor_ordinal > 0) {
                    ++remembered_hwnd_on_secondary;
                    if (it.snap.src_ordinal == 0) {
                        ++dropped_from_secondary;
                    }
                }
            }
            bool blocked_collapse = (update_ledger && src_monitors.size() > 1) &&
                omni::common::ShouldBlockCollapsedLedgerOverwrite(
                    live_non_min_on_secondary, remembered_hwnd_on_secondary, items.size(), dropped_from_secondary);
            if (blocked_collapse) {
                OMNI_LOG_VDD(LOG_LEVEL_INFO,
                              "[WIN-SNAP:CollapseGuard] Blocked ledger overwrite on %zu-monitor topology: live_non_min_sec=%zu, dropped_sec=%zu/%zu (total=%zu).",
                              src_monitors.size(), live_non_min_on_secondary, dropped_from_secondary,
                              remembered_hwnd_on_secondary, items.size());
            }

            auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            snaps.reserve(items.size());
            for (auto& it : items) {
                uint64_t hid = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(it.snap.hwnd));
                if (update_ledger && src_monitors.size() > 1 && !blocked_collapse) {
                    // Multi-monitor layout is authoritative: record into persistent ledger!
                    auto rec = omni::common::WindowLayoutLedger::MakeRecordFromRects(
                        it.snap.src_ordinal,
                        { it.snap.src_work.left, it.snap.src_work.top, it.snap.src_work.right, it.snap.src_work.bottom },
                        { it.ref_rect.left, it.ref_rect.top, it.ref_rect.right, it.ref_rect.bottom },
                        it.snap.is_maximized,
                        it.snap.is_minimized,
                        now_ms);
                    LayoutLedger().RecordWindow(hid, it.snap.app_key, rec);
                } else {
                    // Single-monitor capture, external multi-monitor reconnect, or collapsed desktop guard:
                    // recover the remembered monitor ordinal from the persistent ledger so apps return to Monitor 2!
                    omni::common::WindowPlacementRecord remembered{};
                    if (LayoutLedger().LookupBest(hid, it.snap.app_key, remembered) &&
                        remembered.monitor_ordinal > 0) {
                        it.snap.src_ordinal = remembered.monitor_ordinal;
                    }
                }
                snaps.push_back(std::move(it.snap));
            }
            if (LayoutLedger().IsDirty()) {
                LayoutLedger().SaveToFile(GetWindowLayoutLedgerPath());
            }
            if (hDesk) CloseDesktop(hDesk);
        });
        if (worker.joinable()) worker.join();
        return snaps;
    }

    static void MigrateSnapshotsToMonitors(const std::vector<OpenWindowSnapshot>& snaps,
                                           const std::vector<AttachedMonitorArea>& dst_monitors,
                                           bool only_drifted = false,
                                           const char* phase_label = nullptr) {
        if (snaps.empty() || dst_monitors.empty()) return;
        const char* phase = phase_label ? phase_label : (only_drifted ? "reconcile" : "primary");

        std::thread worker([&]() {
            SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            HDESK hDesk = OpenDesktopA("Default", 0, FALSE,
                                       DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_ENUMERATE);
            if (hDesk) {
                SetThreadDesktop(hDesk);
            }

            size_t moved_count = 0;
            size_t already_ok_count = 0;
            size_t skipped_hung_count = 0;
            size_t still_wrong_count = 0;
            omni::common::DisplayWorkRect primary_work{
                dst_monitors[0].rc_work.left, dst_monitors[0].rc_work.top,
                dst_monitors[0].rc_work.right, dst_monitors[0].rc_work.bottom
            };
            std::vector<omni::common::DisplayWorkRect> dst_mon_rects;
            dst_mon_rects.reserve(dst_monitors.size());
            for (const auto& dm : dst_monitors) {
                dst_mon_rects.push_back({ dm.rc_monitor.left, dm.rc_monitor.top, dm.rc_monitor.right, dm.rc_monitor.bottom });
            }
            auto hmon_to_ord = [&](HMONITOR hm) -> int {
                if (!hm) return -1;
                for (size_t i = 0; i < dst_monitors.size(); ++i) {
                    if (dst_monitors[i].hmon == hm) return static_cast<int>(i);
                }
                return -1;
            };
            auto log_post_mig = [&](HWND hwnd,
                                    const OpenWindowSnapshot& snap,
                                    const std::string& win_title,
                                    int live_before_mon,
                                    int lh_mon,
                                    int la_mon,
                                    size_t dst_idx,
                                    const char* state_str,
                                    const char* act_str,
                                    const omni::common::MigratedWindowRect& target_rc) {
                RECT pr = {};
                if (IsWindow(hwnd)) GetWindowRect(hwnd, &pr);
                omni::common::DisplayWorkRect post_rc{ pr.left, pr.top, pr.right, pr.bottom };
                omni::common::DisplayWorkRect post_norm{};
                WINDOWPLACEMENT pwp = {};
                pwp.length = sizeof(WINDOWPLACEMENT);
                if (IsWindow(hwnd) && GetWindowPlacement(hwnd, &pwp)) {
                    post_norm = omni::common::ConvertWorkspaceRectToScreenRect(
                        { pwp.rcNormalPosition.left, pwp.rcNormalPosition.top,
                          pwp.rcNormalPosition.right, pwp.rcNormalPosition.bottom },
                        primary_work);
                }
                bool post_vis = IsWindow(hwnd) && (IsWindowVisible(hwnd) != FALSE);
                bool post_iconic = IsWindow(hwnd) && (IsIconic(hwnd) != FALSE);
                bool post_clk = IsWindow(hwnd) && IsWindowDwmCloaked(hwnd);
                int post_mon = -1;
                if (IsWindow(hwnd)) {
                    if (post_iconic && (post_norm.right - post_norm.left) >= 60 && (post_norm.bottom - post_norm.top) >= 40) {
                        RECT nr_scr{ post_norm.left, post_norm.top, post_norm.right, post_norm.bottom };
                        post_mon = ResolveMonitorOrdinalForRect(dst_monitors, nr_scr);
                    } else {
                        post_mon = hmon_to_ord(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL));
                    }
                }
                bool post_off = omni::common::IsWindowOffscreenFromMonitors(
                    post_rc, post_vis, post_iconic, post_clk,
                    dst_mon_rects.data(), dst_mon_rects.size());
                bool ok = (post_mon == static_cast<int>(dst_idx)) && !post_off;
                std::string mline = omni::common::FormatWindowMigrationLine(
                    phase,
                    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd)),
                    snap.app_key, win_title, snap.src_ordinal, live_before_mon,
                    lh_mon, la_mon, dst_idx, state_str, act_str, target_rc,
                    post_mon, post_rc, post_norm, post_vis, post_clk, post_off, ok);
                OMNI_LOG_VDD(ok ? LOG_LEVEL_INFO : LOG_LEVEL_WARN, "%s", mline.c_str());
            };

            for (const auto& s : snaps) {
                uint64_t hid = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(s.hwnd));
                if (!IsWindow(s.hwnd)) {
                    ++skipped_hung_count;
                    OMNI_LOG_VDD(LOG_LEVEL_INFO, "[WIN-MIG:%s] hwnd=0x%llX app=%s snap_mon=%zu act=gone",
                                  phase, static_cast<unsigned long long>(hid), s.app_key.c_str(), s.src_ordinal);
                    continue;
                }
                std::string win_title = GetWindowTitleSafe(s.hwnd);
                DWORD_PTR ping_res = 0;
                bool is_responsive = !IsHungAppWindow(s.hwnd) &&
                    (SendMessageTimeoutA(s.hwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 120, &ping_res) != 0);

                omni::common::WindowPlacementRecord lrec_h{}, lrec_a{};
                int lh_mon = LayoutLedger().LookupByHwnd(hid, lrec_h) ? static_cast<int>(lrec_h.monitor_ordinal) : -1;
                int la_mon = LayoutLedger().LookupByAppKey(s.app_key, lrec_a) ? static_cast<int>(lrec_a.monitor_ordinal) : -1;
                size_t dst_idx = LayoutLedger().ResolveTargetMonitorOrdinal(
                    hid,
                    s.app_key,
                    s.src_ordinal,
                    dst_monitors.size(),
                    true);
                const AttachedMonitorArea& dst_mon = dst_monitors[dst_idx];

                WINDOWPLACEMENT cur_wp = {};
                cur_wp.length = sizeof(WINDOWPLACEMENT);
                bool has_cur_wp = is_responsive && (GetWindowPlacement(s.hwnd, &cur_wp) != FALSE);
                bool is_min = s.is_minimized || (IsIconic(s.hwnd) != FALSE);
                bool is_max = !is_min && (s.is_maximized || (IsZoomed(s.hwnd) != FALSE));

                auto get_live_minimized_hmon = [&]() -> HMONITOR {
                    const WINDOWPLACEMENT& ref_wp = has_cur_wp ? cur_wp : s.wp;
                    if (ref_wp.length != sizeof(WINDOWPLACEMENT)) return nullptr;
                    auto scr = omni::common::ConvertWorkspaceRectToScreenRect(
                        { ref_wp.rcNormalPosition.left, ref_wp.rcNormalPosition.top,
                          ref_wp.rcNormalPosition.right, ref_wp.rcNormalPosition.bottom },
                        primary_work);
                    RECT r{ scr.left, scr.top, scr.right, scr.bottom };
                    return MonitorFromRect(&r, MONITOR_DEFAULTTONULL);
                };

                HMONITOR live_hm = is_min ? get_live_minimized_hmon()
                                          : MonitorFromWindow(s.hwnd, MONITOR_DEFAULTTONULL);
                int live_before_mon = hmon_to_ord(live_hm);
                bool already_on_target = (dst_mon.hmon != nullptr && live_hm == dst_mon.hmon);
                if (omni::common::ShouldSkipDriftedMigration(only_drifted, already_on_target)) {
                    ++already_ok_count;
                    log_post_mig(s.hwnd, s, win_title, live_before_mon, lh_mon, la_mon, dst_idx,
                                 is_min ? "MIN" : (is_max ? "MAX" : "NORM"), "already_ok", {});
                    continue;
                }

                omni::common::DisplayWorkRect sw{ s.src_work.left, s.src_work.top, s.src_work.right, s.src_work.bottom };
                omni::common::DisplayWorkRect dw{ dst_mon.rc_work.left, dst_mon.rc_work.top, dst_mon.rc_work.right, dst_mon.rc_work.bottom };
                omni::common::DisplayWorkRect wr{ s.win_rect.left, s.win_rect.top, s.win_rect.right, s.win_rect.bottom };
                omni::common::DisplayWorkRect nr{};
                bool has_nr = (s.wp.length == sizeof(WINDOWPLACEMENT));
                if (has_nr) {
                    nr = { s.wp.rcNormalPosition.left, s.wp.rcNormalPosition.top,
                           s.wp.rcNormalPosition.right, s.wp.rcNormalPosition.bottom };
                }

                auto m = omni::common::ComputeMigratedWindowPlacement(
                    sw, dw, wr, nr, is_max, has_nr, is_min);
                auto ws_rc = omni::common::ConvertScreenRectToWorkspaceRect(
                    omni::common::DisplayWorkRect{ m.x, m.y, m.x + m.w, m.y + m.h }, primary_work);

                if (!is_responsive) {
                    // Never abandon heavy/slow-repainting windows (Chromium, Edge, Teams, Outlook) on the wrong
                    // monitor: issue non-blocking SWP_ASYNCWINDOWPOS so the owning queue applies the move safely.
                    if (!is_min) {
                        SetWindowPos(s.hwnd, nullptr, static_cast<int>(m.x), static_cast<int>(m.y),
                                     static_cast<int>(m.w), static_cast<int>(m.h),
                                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
                        ++moved_count;
                        log_post_mig(s.hwnd, s, win_title, live_before_mon, lh_mon, la_mon, dst_idx,
                                     is_max ? "MAX" : "NORM", "async_hung", m);
                    } else {
                        ++skipped_hung_count;
                        log_post_mig(s.hwnd, s, win_title, live_before_mon, lh_mon, la_mon, dst_idx,
                                     "MIN", "skipped_hung", m);
                    }
                    continue;
                }

                if (is_min) {
                    WINDOWPLACEMENT wp = has_cur_wp ? cur_wp : s.wp;
                    wp.length = sizeof(WINDOWPLACEMENT);
                    bool restore_to_max = ((wp.flags & WPF_RESTORETOMAXIMIZED) != 0) || s.is_maximized;
                    wp.flags &= ~WPF_SETMINPOSITION;
                    wp.ptMaxPosition = { -1, -1 };
                    wp.rcNormalPosition = { ws_rc.left, ws_rc.top, ws_rc.right, ws_rc.bottom };

                    // Windows 10 Explorer's multi-monitor taskbar (Shell_TrayWnd vs Shell_SecondaryTrayWnd)
                    // does NOT move a minimized window's taskbar button when SetWindowPlacement is called
                    // with SW_SHOWMINIMIZED alone. A brief non-activating bounce on dst_mon (hidden behind
                    // the Connecting Laser Stage) forces Explorer to reassign the taskbar button to dst_mon!
                    bool need_taskbar_bounce = (dst_monitors.size() > 1) && (!already_on_target || (!only_drifted && dst_idx > 0));
                    if (need_taskbar_bounce) {
                        wp.showCmd = SW_SHOWNOACTIVATE;
                        SetWindowPlacement(s.hwnd, &wp);
                        SetWindowPos(s.hwnd, nullptr, static_cast<int>(m.x), static_cast<int>(m.y),
                                     static_cast<int>(m.w), static_cast<int>(m.h),
                                     SWP_NOZORDER | SWP_NOACTIVATE);
                        ShowWindow(s.hwnd, SW_SHOWMINNOACTIVE);
                    }
                    wp.showCmd = SW_SHOWMINNOACTIVE;
                    if (restore_to_max) {
                        wp.flags |= WPF_RESTORETOMAXIMIZED;
                    }
                    SetWindowPlacement(s.hwnd, &wp);
                    ++moved_count;
                    log_post_mig(s.hwnd, s, win_title, live_before_mon, lh_mon, la_mon, dst_idx,
                                 need_taskbar_bounce ? "MIN+BOUNCE" : "MIN", "moved", m);
                    continue;
                }

                if (is_max) {
                    // Atomically update rcNormalPosition onto dst_mon BEFORE restoring & re-maximizing so
                    // Chromium/Edge/Explorer never re-maximize back onto Monitor 1 using stale normal coords!
                    WINDOWPLACEMENT wp = has_cur_wp ? cur_wp : s.wp;
                    wp.length = sizeof(WINDOWPLACEMENT);
                    wp.flags &= ~WPF_SETMINPOSITION;
                    wp.ptMaxPosition = { -1, -1 };
                    wp.rcNormalPosition = { ws_rc.left, ws_rc.top, ws_rc.right, ws_rc.bottom };
                    wp.showCmd = SW_SHOWNORMAL;
                    SetWindowPlacement(s.hwnd, &wp);
                    SetWindowPos(s.hwnd, nullptr, static_cast<int>(m.x), static_cast<int>(m.y),
                                 static_cast<int>(m.w), static_cast<int>(m.h),
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                    if (dst_mon.hmon && MonitorFromWindow(s.hwnd, MONITOR_DEFAULTTONEAREST) != dst_mon.hmon) {
                        Sleep(25);
                        SetWindowPos(s.hwnd, nullptr, static_cast<int>(m.x), static_cast<int>(m.y),
                                     static_cast<int>(m.w), static_cast<int>(m.h),
                                     SWP_NOZORDER | SWP_NOACTIVATE);
                    }
                    wp.showCmd = SW_SHOWMAXIMIZED;
                    SetWindowPlacement(s.hwnd, &wp);
                    if (!IsZoomed(s.hwnd)) {
                        ShowWindow(s.hwnd, SW_SHOWMAXIMIZED);
                    }
                    // Verify post-maximize monitor (some Chromium/Edge windows snap back on first maximize)
                    if (dst_mon.hmon && MonitorFromWindow(s.hwnd, MONITOR_DEFAULTTONEAREST) != dst_mon.hmon) {
                        ShowWindow(s.hwnd, SW_SHOWNORMAL);
                        Sleep(30);
                        SetWindowPos(s.hwnd, nullptr, static_cast<int>(m.x), static_cast<int>(m.y),
                                     static_cast<int>(m.w), static_cast<int>(m.h),
                                     SWP_NOZORDER | SWP_NOACTIVATE);
                        wp.showCmd = SW_SHOWMAXIMIZED;
                        SetWindowPlacement(s.hwnd, &wp);
                    }
                    if (dst_mon.hmon && MonitorFromWindow(s.hwnd, MONITOR_DEFAULTTONEAREST) != dst_mon.hmon) {
                        ++still_wrong_count;
                    }
                    log_post_mig(s.hwnd, s, win_title, live_before_mon, lh_mon, la_mon, dst_idx,
                                 "MAX", "moved", m);
                } else {
                    SetWindowPos(s.hwnd, nullptr, static_cast<int>(m.x), static_cast<int>(m.y),
                                 static_cast<int>(m.w), static_cast<int>(m.h),
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                    if (dst_mon.hmon && MonitorFromWindow(s.hwnd, MONITOR_DEFAULTTONEAREST) != dst_mon.hmon) {
                        Sleep(20);
                        SetWindowPos(s.hwnd, nullptr, static_cast<int>(m.x), static_cast<int>(m.y),
                                     static_cast<int>(m.w), static_cast<int>(m.h),
                                     SWP_NOZORDER | SWP_NOACTIVATE);
                    }
                    if (dst_mon.hmon && MonitorFromWindow(s.hwnd, MONITOR_DEFAULTTONEAREST) != dst_mon.hmon) {
                        ++still_wrong_count;
                    }
                    log_post_mig(s.hwnd, s, win_title, live_before_mon, lh_mon, la_mon, dst_idx,
                                 "NORM", "moved", m);
                }
                ++moved_count;
            }
            OMNI_LOG_VDD(LOG_LEVEL_INFO,
                          "Migrated(%s) %zu/%zu open window(s) onto %zu target monitor(s) (already_ok=%zu, skipped_hung=%zu, still_wrong_mon=%zu).",
                          phase, moved_count, snaps.size(), dst_monitors.size(),
                          already_ok_count, skipped_hung_count, still_wrong_count);
            if (hDesk) CloseDesktop(hDesk);
        });
        if (worker.joinable()) worker.join();
    }

public:
    static std::mutex& OffstreamGuardMutex() {
        static std::mutex s_guard_mtx;
        return s_guard_mtx;
    }

    static omni::common::OffstreamWindowRetryTracker& OffstreamRetryTracker() {
        static omni::common::OffstreamWindowRetryTracker s_retry_tracker;
        return s_retry_tracker;
    }

    static void ResetOffstreamWindowTracker() {
        std::lock_guard<std::mutex> glk(OffstreamGuardMutex());
        OffstreamRetryTracker().Clear();
    }

    static std::mutex& EnforceThreadMutex() {
        static std::mutex s_thr_mtx;
        return s_thr_mtx;
    }

    static std::thread& EnforceWorkerThread() {
        static std::thread s_worker;
        return s_worker;
    }

    static std::atomic<bool>& EnforceShuttingDown() {
        static std::atomic<bool> s_shutting_down{false};
        return s_shutting_down;
    }

    static void StopEnforceWorker() {
        EnforceShuttingDown().store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lk(EnforceThreadMutex());
        if (EnforceWorkerThread().joinable()) {
            EnforceWorkerThread().join();
        }
    }

    // Non-blocking guard: relocates any visible non-minimized window that lands outside all
    // currently streamed displays onto the cursor's streamed monitor (e.g., when clicking a
    // minimized taskbar item on Monitor 2) or the nearest streamed monitor (never blindly Monitor 1).
    static void EnforceWindowsInsideStreamedMonitors(const std::vector<RECT>& streamed_rects) {
        if (streamed_rects.empty()) return;
        if (EnforceShuttingDown().load(std::memory_order_acquire)) return;
        if (IsLedgerSweepSuppressed()) return;
        // Skip while primary mouse button is held down so interactive cross-edge dragging is never interrupted.
        if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) return;

        static std::atomic<bool> s_in_flight{false};
        if (s_in_flight.exchange(true, std::memory_order_acq_rel)) {
            return;
        }

        std::lock_guard<std::mutex> tlk(EnforceThreadMutex());
        if (EnforceShuttingDown().load(std::memory_order_acquire)) {
            s_in_flight.store(false, std::memory_order_release);
            return;
        }
        if (EnforceWorkerThread().joinable()) {
            EnforceWorkerThread().join();
        }

        std::vector<RECT> rects_copy = streamed_rects;
        const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();

        EnforceWorkerThread() = std::thread([rects_copy = std::move(rects_copy), now_ms]() {
            struct GuardRelease {
                ~GuardRelease() { s_in_flight.store(false, std::memory_order_release); }
            } release_guard;

            SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            HDESK hDesk = OpenDesktopA("Default", 0, FALSE,
                                       DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_ENUMERATE);
            if (hDesk) {
                SetThreadDesktop(hDesk);
            }

            // Resolve HMONITORs and work areas on the SAME desktop & Per-Monitor-V2 DPI context as EnumWindows!
            std::vector<omni::common::DisplayWorkRect> allowed;
            std::vector<omni::common::DisplayWorkRect> work_rects;
            std::vector<HMONITOR> allowed_hmons;
            allowed.reserve(rects_copy.size());
            work_rects.reserve(rects_copy.size());
            allowed_hmons.reserve(rects_copy.size());

            for (const auto& r : rects_copy) {
                allowed.push_back({ r.left, r.top, r.right, r.bottom });
                POINT mid = { (r.left + r.right) / 2, (r.top + r.bottom) / 2 };
                HMONITOR hm = MonitorFromPoint(mid, MONITOR_DEFAULTTONULL);
                if (!hm) hm = MonitorFromRect(&r, MONITOR_DEFAULTTONULL);
                allowed_hmons.push_back(hm);
                RECT wr = r;
                if (hm) {
                    MONITORINFO mi = { sizeof(mi) };
                    if (GetMonitorInfoA(hm, &mi)) {
                        wr = mi.rcWork;
                    }
                }
                work_rects.push_back({ wr.left, wr.top, wr.right, wr.bottom });
            }

            // Detect which streamed monitor currently holds the cursor (for taskbar-click restores on Monitor 2!)
            POINT cur_pt = {};
            bool has_cursor_on_stream = false;
            size_t cursor_stream_idx = 0;
            if (GetCursorPos(&cur_pt)) {
                for (size_t i = 0; i < allowed.size(); ++i) {
                    if (cur_pt.x >= allowed[i].left && cur_pt.x < allowed[i].right &&
                        cur_pt.y >= allowed[i].top  && cur_pt.y < allowed[i].bottom) {
                        has_cursor_on_stream = true;
                        cursor_stream_idx = i;
                        break;
                    }
                }
            }
            HWND fg_hwnd = GetForegroundWindow();

            struct Ctx {
                const std::vector<omni::common::DisplayWorkRect>* allowed;
                const std::vector<omni::common::DisplayWorkRect>* work_rects;
                const std::vector<HMONITOR>* allowed_hmons;
                bool has_cursor_on_stream;
                size_t cursor_stream_idx;
                HWND fg_hwnd;
                int64_t now_ms;
                size_t moved = 0;
            } ctx{ &allowed, &work_rects, &allowed_hmons, has_cursor_on_stream, cursor_stream_idx, fg_hwnd, now_ms, 0 };

            auto cb = [](HWND hwnd, LPARAM lp) -> BOOL {
                auto* c = reinterpret_cast<Ctx*>(lp);
                if (!ShouldMigrateWindow(hwnd)) return TRUE;
                if (IsIconic(hwnd)) return TRUE;

                HMONITOR win_hm = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL);
                if (win_hm) {
                    for (HMONITOR shm : *c->allowed_hmons) {
                        if (shm && shm == win_hm) return TRUE;
                    }
                }

                RECT wr = {};
                if (!GetWindowRect(hwnd, &wr)) return TRUE;
                omni::common::DisplayWorkRect dwr{ wr.left, wr.top, wr.right, wr.bottom };
                if (omni::common::IsWindowVisibleOnAnyStreamedMonitor(dwr, c->allowed->data(), c->allowed->size())) {
                    return TRUE;
                }

                {
                    std::lock_guard<std::mutex> glk(OffstreamGuardMutex());
                    if (!OffstreamRetryTracker().TryAcquire(reinterpret_cast<uintptr_t>(hwnd), c->now_ms)) {
                        return TRUE;
                    }
                }

                DWORD_PTR ping = 0;
                if (!SendMessageTimeoutA(hwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 80, &ping)) {
                    return TRUE;
                }

                size_t target_idx = omni::common::SelectBestStreamedMonitorIndexForOffstreamWindow(
                    dwr, c->allowed->data(), c->allowed->size(),
                    c->has_cursor_on_stream, c->cursor_stream_idx, (hwnd == c->fg_hwnd));
                const auto& dst_work = (*c->work_rects)[target_idx];
                HMONITOR dst_hm = (*c->allowed_hmons)[target_idx];

                bool was_max = IsZoomed(hwnd) != FALSE;
                auto target = omni::common::SnapOffstreamWindowToWorkRect(dwr, dst_work);
                if (was_max) {
                    ShowWindow(hwnd, SW_SHOWNORMAL);
                    SetWindowPos(hwnd, nullptr, static_cast<int>(target.x), static_cast<int>(target.y),
                                 static_cast<int>(target.w), static_cast<int>(target.h),
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                    if (dst_hm && MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) != dst_hm) {
                        Sleep(15);
                        SetWindowPos(hwnd, nullptr, static_cast<int>(target.x), static_cast<int>(target.y),
                                     static_cast<int>(target.w), static_cast<int>(target.h),
                                     SWP_NOZORDER | SWP_NOACTIVATE);
                    }
                    ShowWindow(hwnd, SW_SHOWMAXIMIZED);
                } else {
                    SetWindowPos(hwnd, nullptr, static_cast<int>(target.x), static_cast<int>(target.y),
                                 static_cast<int>(target.w), static_cast<int>(target.h),
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                }
                OMNI_LOG_VDD(LOG_LEVEL_INFO,
                              "[WIN-OFFSTREAM] hwnd=0x%llX app=%s old_rc=(%ld,%ld..%ld,%ld) -> stream_mon=%zu target=(%ld,%ld %ldx%ld) was_max=%d title=\"%s\"",
                              static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(hwnd)),
                              BuildWindowAppKey(hwnd).c_str(),
                              wr.left, wr.top, wr.right, wr.bottom,
                              target_idx, target.x, target.y, target.w, target.h,
                              was_max ? 1 : 0, GetWindowTitleSafe(hwnd).c_str());
                c->moved++;
                return TRUE;
            };

            EnumWindows(cb, reinterpret_cast<LPARAM>(&ctx));
            if (ctx.moved > 0) {
                OMNI_LOG_VDD(LOG_LEVEL_INFO, "Relocated %zu off-stream window(s) onto appropriate streamed monitor.", ctx.moved);
            }
            if (hDesk) CloseDesktop(hDesk);
        });
    }

private:
    void ConsumeFreshPreHandoverIfNeededLocked() {
        auto age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - pre_handover_tp_).count();
        if (age_ms < 0 || age_ms > 30000) {
            if (!pre_handover_specs_.empty() || !pre_handover_snaps_.empty()) {
                OMNI_LOG_VDD(LOG_LEVEL_INFO,
                              "[WIN-SNAP:PreHandover] Discarded stale pre-handover snapshot (age=%lldms, specs=%zu, snaps=%zu).",
                              static_cast<long long>(age_ms), pre_handover_specs_.size(), pre_handover_snaps_.size());
            }
            pre_handover_specs_.clear();
            pre_handover_snaps_.clear();
            return;
        }
        if (!pre_handover_specs_.empty() || !pre_handover_snaps_.empty()) {
            OMNI_LOG_VDD(LOG_LEVEL_INFO,
                          "[WIN-SNAP:PreHandover] Consuming fresh pre-handover snapshot (age=%lldms, specs=%zu, snaps=%zu).",
                          static_cast<long long>(age_ms), pre_handover_specs_.size(), pre_handover_snaps_.size());
        }
        if (!pre_handover_specs_.empty()) {
            saved_virtual_specs_ = pre_handover_specs_;
            if (saved_virtual_specs_[0].dpi >= 96) {
                saved_primary_dpi_ = saved_virtual_specs_[0].dpi;
            }
            pre_handover_specs_.clear();
        }
        if (!pre_handover_snaps_.empty()) {
            saved_pre_detach_snaps_ = pre_handover_snaps_;
            pre_handover_snaps_.clear();
        }
    }

    static std::vector<OpenWindowSnapshot> MergeLiveWindowsIntoSnapshots(
        const std::vector<OpenWindowSnapshot>& base_snaps,
        const std::vector<AttachedMonitorArea>& monitors) {
        std::vector<OpenWindowSnapshot> merged = base_snaps;
        auto live = CaptureOpenWindowsOnMonitors(monitors, false);
        for (const auto& ls : live) {
            bool found = false;
            for (const auto& bs : merged) {
                if (bs.hwnd == ls.hwnd) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                merged.push_back(ls);
            }
        }
        return merged;
    }

    void ScheduleDelayedVirtualSettleLocked(const std::vector<NativeDisplayRect>& specs,
                                            const std::vector<OpenWindowSnapshot>& snaps) {
        bool has_ledger_tb = !LayoutLedger().GetTaskbarSpecs().empty();
        bool has_ledger_wins = true; // Re-enumerate live windows & resolve via persisted WindowLayoutLedger
        if (specs.empty() && snaps.empty() && !has_ledger_tb && !has_ledger_wins) {
            NotifyLayoutStatus(true, "Desktop layout synchronized.");
            return;
        }
        uint64_t gen = ++settle_generation_;
        if (settle_thread_.joinable()) {
            settle_thread_.join();
        }
        auto specs_copy = specs;
        auto snaps_copy = snaps;
        uint32_t dpi_copy = saved_primary_dpi_;
        NotifyLayoutStatus(false, "Syncing virtual displays, taskbars & app layout...");
        // Increment sweep suppress BEFORE spawning thread so DetachPhysicalDisplaysLocked returning
        // never opens a race window before settle_thread_ starts or before CredProv finishes unlocking!
        PushSweepSuppress();
        settle_thread_ = std::thread([this, gen, specs_copy, snaps_copy, dpi_copy]() mutable {
            struct SweepAndReadyGuard {
                ParsecVddManager* self;
                SweepAndReadyGuard(ParsecVddManager* s) : self(s) {}
                ~SweepAndReadyGuard() {
                    PopSweepSuppress(2000);
                    self->NotifyLayoutStatus(true, "Desktop layout synchronized.");
                }
            } sweep_guard(this);

            auto wait_cancelled = [&](int total_ms) -> bool {
                int waited = 0;
                while (waited < total_ms) {
                    if (settle_generation_.load(std::memory_order_acquire) != gen ||
                        !physical_displays_detached_.load(std::memory_order_acquire)) {
                        return true;
                    }
                    std::this_thread::sleep_for(50ms);
                    waited += 50;
                }
                return (settle_generation_.load(std::memory_order_acquire) != gen ||
                        !physical_displays_detached_.load(std::memory_order_acquire));
            };

            // Wait up to 4.5s for CredProv unlock (Winlogon -> Default) so all user windows on
            // Desktop\Default have un-cloaked before capturing & applying monitor placement.
            bool waited_for_unlock = !IsDefaultDesktopActiveNow();
            for (int uw = 0; uw < 90 && !IsDefaultDesktopActiveNow(); ++uw) {
                if (wait_cancelled(50)) return;
            }
            if (waited_for_unlock && wait_cancelled(250)) return;

            // Pass 1 (fast async ~150ms): restore DPI, taskbars, and ALL open window placements
            // while Client holds the sleek Connecting Laser Stage animation!
            if (wait_cancelled(150)) return;
            auto cur_virtual = GetAttachedMonitorAreas(true, false);
            for (int w = 0; w < 10 && cur_virtual.empty(); ++w) {
                if (wait_cancelled(50)) return;
                cur_virtual = GetAttachedMonitorAreas(true, false);
            }
            if (cur_virtual.empty()) cur_virtual = GetAttachedMonitorAreas(false, false);
            std::vector<OpenWindowSnapshot> combined_snaps = snaps_copy;
            if (!cur_virtual.empty()) {
                if (!specs_copy.empty()) {
                    SyncVirtualDisplaysDpiScalesLocked(specs_copy, dpi_copy);
                    cur_virtual = GetAttachedMonitorAreas(true, false);
                    if (cur_virtual.empty()) cur_virtual = GetAttachedMonitorAreas(false, false);
                }
                ApplyMonitorTaskbarDimensions(cur_virtual, specs_copy);
                cur_virtual = GetAttachedMonitorAreas(true, false);
                if (cur_virtual.empty()) cur_virtual = GetAttachedMonitorAreas(false, false);
                if (!cur_virtual.empty()) {
                    LogDesktopInventorySnapshot("BeforeSettlePass1", cur_virtual, true);
                    combined_snaps = MergeLiveWindowsIntoSnapshots(combined_snaps, cur_virtual);
                    if (!combined_snaps.empty()) {
                        MigrateSnapshotsToMonitors(combined_snaps, cur_virtual, false, "SettlePass1");
                    }
                }
            }

            // Pass 2 (reconcile ~750ms): re-merge any newly unlocked/uncloaked windows & fix Explorer drift
            if (wait_cancelled(750)) return;
            cur_virtual = GetAttachedMonitorAreas(true, false);
            if (cur_virtual.empty()) cur_virtual = GetAttachedMonitorAreas(false, false);
            if (cur_virtual.empty()) return;
            ApplyMonitorTaskbarDimensions(cur_virtual, specs_copy);
            cur_virtual = GetAttachedMonitorAreas(true, false);
            if (cur_virtual.empty()) cur_virtual = GetAttachedMonitorAreas(false, false);
            combined_snaps = MergeLiveWindowsIntoSnapshots(combined_snaps, cur_virtual);
            if (!combined_snaps.empty() && !cur_virtual.empty()) {
                MigrateSnapshotsToMonitors(combined_snaps, cur_virtual, true, "SettlePass2");
            }

            // Reveal Client desktop cleanly right after Pass 2, then run one quiet Pass 3 safety sweep
            // 800ms later to catch slow-repainting/late-uncloaking Electron/Edge windows and secondary taskbar snapbacks.
            NotifyLayoutStatus(true, "Desktop layout synchronized.");
            if (wait_cancelled(800)) return;
            cur_virtual = GetAttachedMonitorAreas(true, false);
            if (cur_virtual.empty()) cur_virtual = GetAttachedMonitorAreas(false, false);
            if (!cur_virtual.empty()) {
                ApplyMonitorTaskbarDimensions(cur_virtual, specs_copy);
                cur_virtual = GetAttachedMonitorAreas(true, false);
                if (cur_virtual.empty()) cur_virtual = GetAttachedMonitorAreas(false, false);
                if (!cur_virtual.empty()) {
                    combined_snaps = MergeLiveWindowsIntoSnapshots(combined_snaps, cur_virtual);
                    if (!combined_snaps.empty()) {
                        MigrateSnapshotsToMonitors(combined_snaps, cur_virtual, true, "SettlePass3");
                    }
                    LogDesktopInventorySnapshot("PostSettlePass3", cur_virtual, true);
                }
            }
        });
    }

    bool DetachPhysicalDisplaysLocked(int width, int height, int hz, int target_parsec_count) {
        struct SweepGuard {
            SweepGuard() { PushSweepSuppress(); }
            ~SweepGuard() { PopSweepSuppress(2000); }
        } sweep_guard;
        NotifyLayoutStatus(false, "Syncing virtual displays, taskbars & app layout...");

        std::vector<std::string> parsec_devs = FindAllParsecDisplayNames(false, true);
        if (parsec_devs.empty()) {
            parsec_devs = FindAllParsecDisplayNames(false, false);
        }
        if (target_parsec_count >= 0 && static_cast<int>(parsec_devs.size()) > target_parsec_count) {
            parsec_devs.resize(static_cast<size_t>(target_parsec_count));
        }
        if (parsec_devs.empty()) {
            return false;
        }

        // Consume any fresh pre-handover RDP/session snapshot captured before tscon tore down RDP monitors
        ConsumeFreshPreHandoverIfNeededLocked();

        // Capture open windows, per-monitor geometry, DPI & taskbar dimensions BEFORE detaching physical displays
        // Only overwrite LayoutLedger when we actually see >= 2 live monitors on unlocked Default desktop!
        auto pre_all_monitors = GetAttachedMonitorAreas(false, false);
        LogDesktopInventorySnapshot("PreDetach", pre_all_monitors, true);
        auto pre_native_monitors = GetAttachedMonitorAreas(false, true);
        bool authoritative_pre_multi = (pre_native_monitors.size() >= 2) && IsDefaultDesktopActiveNow();
        std::vector<NativeDisplayRect> captured_specs;
        if (!pre_native_monitors.empty()) {
            CaptureMonitorTaskbarGeometry(pre_native_monitors, captured_specs, false, authoritative_pre_multi);
            if (!captured_specs.empty() && captured_specs[0].dpi >= 96 && saved_virtual_specs_.empty()) {
                saved_primary_dpi_ = captured_specs[0].dpi;
            }
        }
        auto pre_snaps = !saved_pre_detach_snaps_.empty()
            ? saved_pre_detach_snaps_
            : CaptureOpenWindowsOnMonitors(pre_native_monitors, authoritative_pre_multi);
        if (!pre_snaps.empty()) {
            saved_pre_detach_snaps_ = pre_snaps;
        }

        auto native_rects = FindNativeAttachedDisplayRects();
        if (native_rects.empty()) {
            if (saved_virtual_specs_.empty() && !saved_physical_displays_.empty()) {
                saved_virtual_specs_ = saved_physical_displays_;
            }
            const auto* spec_ptr = !saved_virtual_specs_.empty() ? &saved_virtual_specs_ : nullptr;
            EnsureExtendedDesktopLayout(width, height, hz, target_parsec_count, true, saved_primary_dpi_, spec_ptr);
            auto dst_virtual = GetAttachedMonitorAreas(true, false);
            if (dst_virtual.empty()) dst_virtual = GetAttachedMonitorAreas(false, false);
            if (!dst_virtual.empty()) {
                std::vector<NativeDisplayRect> empty_specs;
                ApplyMonitorTaskbarDimensions(dst_virtual, spec_ptr ? *spec_ptr : empty_specs);
                std::this_thread::sleep_for(120ms);
                dst_virtual = GetAttachedMonitorAreas(true, false);
                if (dst_virtual.empty()) dst_virtual = GetAttachedMonitorAreas(false, false);
            }
            if (!pre_snaps.empty() && !dst_virtual.empty()) {
                MigrateSnapshotsToMonitors(pre_snaps, dst_virtual, false, "PreDetachVirtualOnly");
            }
            local_curtain_.Clear();
            physical_displays_detached_.store(true, std::memory_order_release);
            {
                std::vector<NativeDisplayRect> empty_specs;
                ScheduleDelayedVirtualSettleLocked(spec_ptr ? *spec_ptr : empty_specs, pre_snaps);
            }
            return true;
        }

        if (saved_physical_displays_.empty()) {
            saved_physical_displays_ = !captured_specs.empty() ? captured_specs : native_rects;
        }
        if (saved_virtual_specs_.empty()) {
            saved_virtual_specs_ = !captured_specs.empty() ? captured_specs : saved_physical_displays_;
        }
        SavePhysicalSnapshotToRegistryLocked();

        // Attach MttVDD displays first (matching monitor resolutions, taskbar sizes & DPI) and promote Virtual 0 to Primary at (0,0) before detaching native displays
        EnsureExtendedDesktopLayout(width, height, hz, target_parsec_count, true, saved_primary_dpi_, &saved_virtual_specs_);
        std::this_thread::sleep_for(120ms);

        // Detach ALL currently attached native displays on the live interactive desktop
        auto cur_native_to_detach = FindNativeAttachedDisplayRects();
        if (cur_native_to_detach.empty()) {
            cur_native_to_detach = saved_physical_displays_;
        }
        RunOnInteractiveDesktop([&]() {
            for (const auto& spd : cur_native_to_detach) {
                DEVMODEA off_dm = {};
                off_dm.dmSize = sizeof(off_dm);
                off_dm.dmPelsWidth = 0;
                off_dm.dmPelsHeight = 0;
                off_dm.dmPosition.x = 0;
                off_dm.dmPosition.y = 0;
                off_dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT;
                LONG rc = ChangeDisplaySettingsExA(spd.device_name.c_str(), &off_dm, nullptr,
                                                   CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
                OMNI_LOG_VDD(LOG_LEVEL_INFO, "Detach native display '%s' ChangeDisplaySettingsExA rc=%ld",
                              spd.device_name.c_str(), rc);
            }
            LONG commit_rc = ChangeDisplaySettingsExA(nullptr, nullptr, nullptr, 0, nullptr);
            OMNI_LOG_VDD(LOG_LEVEL_INFO, "Commit detach native displays ChangeDisplaySettingsExA(NULL) rc=%ld", commit_rc);
            std::this_thread::sleep_for(120ms);
        });

        auto all_parsec_devs = FindAllParsecDisplayNames(false, true);
        auto is_parsec_gdi = [&](const wchar_t* gdi_name) -> bool {
            if (!gdi_name || !gdi_name[0]) return false;
            char narrow[64] = {};
            WideCharToMultiByte(CP_ACP, 0, gdi_name, -1, narrow, sizeof(narrow), nullptr, nullptr);
            for (const auto& pd : all_parsec_devs) {
                if (_stricmp(narrow, pd.c_str()) == 0) return true;
            }
            for (const auto& pd : parsec_devs) {
                if (_stricmp(narrow, pd.c_str()) == 0) return true;
            }
            return false;
        };

        auto remaining_native = FindNativeAttachedDisplayRects();
        if (!remaining_native.empty()) {
            // WDDM CCD virtual-only switch on the live interactive desktop:
            // Collect ONLY active MttVDD paths, sort left-to-right, rebuild a clean compact modes array
            // (eliminating unreferenced physical modes that triggered ERROR_INVALID_PARAMETER=87),
            // and place Virtual 0 strictly at (0,0) Primary so Windows cleanly detaches the physical display.
            RunOnInteractiveDesktop([&]() {
                UINT32 num_paths = 0, num_modes = 0;
                if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &num_paths, &num_modes) == ERROR_SUCCESS && num_paths > 0) {
                    std::vector<DISPLAYCONFIG_PATH_INFO> paths(num_paths);
                    std::vector<DISPLAYCONFIG_MODE_INFO> modes(num_modes);
                    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &num_paths, paths.data(), &num_modes, modes.data(), nullptr) == ERROR_SUCCESS) {
                        paths.resize(num_paths);
                        modes.resize(num_modes);
                        struct VirtPath {
                            DISPLAYCONFIG_PATH_INFO path;
                            std::string gdi_name;
                            LONG orig_x = 0;
                        };
                        std::vector<VirtPath> vpaths;
                        for (const auto& p : paths) {
                            DISPLAYCONFIG_SOURCE_DEVICE_NAME src_name = {};
                            src_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                            src_name.header.size = sizeof(src_name);
                            src_name.header.adapterId = p.sourceInfo.adapterId;
                            src_name.header.id = p.sourceInfo.id;
                            if (DisplayConfigGetDeviceInfo(&src_name.header) == ERROR_SUCCESS &&
                                is_parsec_gdi(src_name.viewGdiDeviceName)) {
                                char narrow[64] = {};
                                WideCharToMultiByte(CP_ACP, 0, src_name.viewGdiDeviceName, -1, narrow, sizeof(narrow), nullptr, nullptr);
                                bool dup = false;
                                for (const auto& existing : vpaths) {
                                    if (_stricmp(existing.gdi_name.c_str(), narrow) == 0) { dup = true; break; }
                                }
                                if (!dup) {
                                    LONG ox = 0;
                                    if (p.sourceInfo.modeInfoIdx < modes.size() &&
                                        modes[p.sourceInfo.modeInfoIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
                                        ox = modes[p.sourceInfo.modeInfoIdx].sourceMode.position.x;
                                    }
                                    vpaths.push_back({ p, narrow, ox });
                                }
                            }
                        }
                        std::sort(vpaths.begin(), vpaths.end(), [](const VirtPath& a, const VirtPath& b) {
                            if (a.orig_x != b.orig_x) return a.orig_x < b.orig_x;
                            return _stricmp(a.gdi_name.c_str(), b.gdi_name.c_str()) < 0;
                        });
                        if (target_parsec_count > 0 && static_cast<int>(vpaths.size()) > target_parsec_count) {
                            vpaths.resize(static_cast<size_t>(target_parsec_count));
                        }
                        if (!vpaths.empty()) {
                            auto try_apply_compact_ccd = [&](bool include_target_modes) -> LONG {
                                std::vector<DISPLAYCONFIG_PATH_INFO> out_paths;
                                std::vector<DISPLAYCONFIG_MODE_INFO> out_modes;
                                out_paths.reserve(vpaths.size());
                                out_modes.reserve(vpaths.size() * 2);
                                LONG next_x = 0;
                                for (size_t i = 0; i < vpaths.size(); ++i) {
                                    DISPLAYCONFIG_PATH_INFO p = vpaths[i].path;
                                    p.flags |= DISPLAYCONFIG_PATH_ACTIVE;

                                    if (p.sourceInfo.modeInfoIdx < modes.size() &&
                                        modes[p.sourceInfo.modeInfoIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
                                        DISPLAYCONFIG_MODE_INFO sm = modes[p.sourceInfo.modeInfoIdx];
                                        sm.sourceMode.position.x = next_x;
                                        sm.sourceMode.position.y = 0;
                                        LONG sw = static_cast<LONG>(sm.sourceMode.width >= 640 ? sm.sourceMode.width : static_cast<UINT32>(width));
                                        next_x += sw;
                                        p.sourceInfo.modeInfoIdx = static_cast<UINT32>(out_modes.size());
                                        out_modes.push_back(sm);
                                    } else {
                                        p.sourceInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
                                    }

                                    if (include_target_modes &&
                                        p.targetInfo.modeInfoIdx < modes.size() &&
                                        modes[p.targetInfo.modeInfoIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) {
                                        DISPLAYCONFIG_MODE_INFO tm = modes[p.targetInfo.modeInfoIdx];
                                        p.targetInfo.modeInfoIdx = static_cast<UINT32>(out_modes.size());
                                        out_modes.push_back(tm);
                                    } else {
                                        p.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
                                    }
                                    out_paths.push_back(p);
                                }
                                return SetDisplayConfig(
                                    static_cast<UINT32>(out_paths.size()),
                                    out_paths.data(),
                                    static_cast<UINT32>(out_modes.size()),
                                    out_modes.data(),
                                    SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES);
                            };

                            LONG ccd_rc = try_apply_compact_ccd(true);
                            OMNI_LOG_VDD(LOG_LEVEL_INFO, "WDDM CCD compact(virtual-only, kept=%zu, with_target=1) rc=%ld",
                                          vpaths.size(), ccd_rc);
                            if (ccd_rc != ERROR_SUCCESS) {
                                ccd_rc = try_apply_compact_ccd(false);
                                OMNI_LOG_VDD(LOG_LEVEL_INFO, "WDDM CCD compact(virtual-only, kept=%zu, source_only=1) rc=%ld",
                                              vpaths.size(), ccd_rc);
                            }
                            std::this_thread::sleep_for(150ms);
                        }
                    }
                }
            });
            remaining_native = FindNativeAttachedDisplayRects();
        }

        if (!remaining_native.empty() &&
            static_cast<int>(FindAllParsecDisplayNames(true).size()) < static_cast<int>(parsec_devs.size())) {
            // Fallback to QDC_ALL_PATHS only when some Parsec displays are still not attached
            RunOnInteractiveDesktop([&]() {
                UINT32 num_paths = 0, num_modes = 0;
                if (GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &num_paths, &num_modes) == ERROR_SUCCESS && num_paths > 0) {
                    std::vector<DISPLAYCONFIG_PATH_INFO> paths(num_paths);
                    std::vector<DISPLAYCONFIG_MODE_INFO> modes(num_modes);
                    if (QueryDisplayConfig(QDC_ALL_PATHS, &num_paths, paths.data(), &num_modes, modes.data(), nullptr) == ERROR_SUCCESS) {
                        paths.resize(num_paths);
                        std::vector<std::string> claimed_parsec_sources;
                        bool saw_parsec_path = false;
                        for (auto& p : paths) {
                            DISPLAYCONFIG_SOURCE_DEVICE_NAME src_name = {};
                            src_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                            src_name.header.size = sizeof(src_name);
                            src_name.header.adapterId = p.sourceInfo.adapterId;
                            src_name.header.id = p.sourceInfo.id;
                            if ((p.flags & DISPLAYCONFIG_PATH_ACTIVE) || p.targetInfo.targetAvailable) {
                                if (DisplayConfigGetDeviceInfo(&src_name.header) == ERROR_SUCCESS &&
                                    is_parsec_gdi(src_name.viewGdiDeviceName)) {
                                    char narrow[64] = {};
                                    WideCharToMultiByte(CP_ACP, 0, src_name.viewGdiDeviceName, -1, narrow, sizeof(narrow), nullptr, nullptr);
                                    bool already = false;
                                    for (const auto& c : claimed_parsec_sources) {
                                        if (_stricmp(c.c_str(), narrow) == 0) { already = true; break; }
                                    }
                                    if (!already) {
                                        p.flags |= DISPLAYCONFIG_PATH_ACTIVE;
                                        claimed_parsec_sources.emplace_back(narrow);
                                        saw_parsec_path = true;
                                        continue;
                                    }
                                }
                            }
                            p.flags &= ~DISPLAYCONFIG_PATH_ACTIVE;
                        }
                        if (saw_parsec_path) {
                            LONG ccd_rc = SetDisplayConfig(num_paths, paths.data(), num_modes, modes.data(),
                                                           SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES);
                            OMNI_LOG_VDD(LOG_LEVEL_INFO, "WDDM CCD QDC_ALL_PATHS(virtual-only) rc=%ld", ccd_rc);
                            std::this_thread::sleep_for(250ms);
                        }
                    }
                }
            });
            remaining_native = FindNativeAttachedDisplayRects();
        }

        // Verify all target Parsec Virtual Displays remain attached and have non-overlapping coordinates
        // (prevents Windows/Hyper-V from silently cloning displays after failed SetDisplayConfig/detach).
        {
            std::vector<RECT> parsec_rects;
            bool layout_broken = false;
            for (const auto& pdev : parsec_devs) {
                DEVMODEA pdm = {};
                pdm.dmSize = sizeof(pdm);
                if (!EnumDisplaySettingsA(pdev.c_str(), ENUM_CURRENT_SETTINGS, &pdm) ||
                    pdm.dmPelsWidth < 640 || pdm.dmPelsHeight < 480) {
                    layout_broken = true;
                    break;
                }
                RECT pr = {
                    pdm.dmPosition.x,
                    pdm.dmPosition.y,
                    pdm.dmPosition.x + static_cast<LONG>(pdm.dmPelsWidth),
                    pdm.dmPosition.y + static_cast<LONG>(pdm.dmPelsHeight)
                };
                for (const auto& prev_pr : parsec_rects) {
                    if (DoRectsIntersect(prev_pr, pr)) {
                        layout_broken = true;
                        break;
                    }
                }
                for (const auto& nr : remaining_native) {
                    if (DoRectsIntersect(nr.rect, pr)) {
                        layout_broken = true;
                        break;
                    }
                }
                if (layout_broken) break;
                parsec_rects.push_back(pr);
            }
            if (layout_broken) {
                OMNI_LOG_VDD(LOG_LEVEL_WARN, "Detected missing/overlapping Parsec display coordinates after detach attempt; repairing extended non-overlapping layout...");
                EnsureExtendedDesktopLayout(width, height, hz, target_parsec_count, true, saved_primary_dpi_, &saved_virtual_specs_);
                std::this_thread::sleep_for(200ms);
                remaining_native = FindNativeAttachedDisplayRects();
            }
        }

        const auto& tb_specs = !saved_virtual_specs_.empty() ? saved_virtual_specs_ : saved_physical_displays_;

        // Defer taskbar resizing & window migration to the async settle worker so DXGI capture and
        // video streaming begin immediately (~2s connect instead of blocking 10+ seconds in Explorer)!
        if (remaining_native.empty()) {
            local_curtain_.Clear();
            physical_displays_detached_.store(true, std::memory_order_release);
            ScheduleDelayedVirtualSettleLocked(tb_specs, pre_snaps);
            OMNI_LOG_VDD(LOG_LEVEL_INFO, "Physical Host displays detached cleanly; running in pure MttVDD Virtual-Only mode.");
            return true;
        }

        // Hypervisor / console adapters (such as Microsoft Hyper-V Video) often refuse OS-level detach;
        // shield any non-overlapping local outputs with a capture-excluded, input-transparent privacy curtain
        // while HostStreamPipeline streams exclusively from MttVDD Virtual Displays to the Client.
        ApplyPrivacyCurtainForNativeRectsLocked(remaining_native);
        physical_displays_detached_.store(true, std::memory_order_release);
        ScheduleDelayedVirtualSettleLocked(tb_specs, pre_snaps);
        OMNI_LOG_VDD(LOG_LEVEL_WARN, "Host display adapter kept %zu native output(s) attached; activated local privacy curtain and streaming ONLY MttVDD Virtual Displays.",
                      remaining_native.size());
        return true;
    }

    static uint32_t QueryMonitorEffectiveDpi(HMONITOR hmon) {
        if (!hmon) return 96;
        using PfnGetDpiForMonitor = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        static PfnGetDpiForMonitor pfn_dpi = []() -> PfnGetDpiForMonitor {
            HMODULE mod = LoadLibraryA("shcore.dll");
            return mod ? reinterpret_cast<PfnGetDpiForMonitor>(GetProcAddress(mod, "GetDpiForMonitor")) : nullptr;
        }();
        if (pfn_dpi) {
            UINT dx = 96, dy = 96;
            if (SUCCEEDED(pfn_dpi(hmon, 0 /* MDT_EFFECTIVE_DPI */, &dx, &dy)) && dx >= 96) {
                return static_cast<uint32_t>(dx);
            }
        }
        HDC hdc = GetDC(nullptr);
        uint32_t sys_dpi = hdc ? static_cast<uint32_t>(GetDeviceCaps(hdc, LOGPIXELSX)) : 96;
        if (hdc) ReleaseDC(nullptr, hdc);
        return (sys_dpi >= 96) ? sys_dpi : 96;
    }

    static void CaptureMonitorTaskbarGeometry(const std::vector<AttachedMonitorArea>& monitors,
                                              std::vector<NativeDisplayRect>& specs,
                                              bool quiet = false,
                                              bool update_ledger = true) {
        specs.clear();
        if (monitors.empty()) return;
        specs.reserve(monitors.size());

        struct TrayMatch {
            bool found = false;
            omni::common::DisplayWorkRect rect{};
        };
        std::vector<TrayMatch> trays(monitors.size());

        std::thread worker([&]() {
            SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            HDESK hDesk = OpenDesktopA("Default", 0, FALSE,
                                       DESKTOP_READOBJECTS | DESKTOP_ENUMERATE);
            if (hDesk) SetThreadDesktop(hDesk);

            struct Ctx {
                const std::vector<AttachedMonitorArea>* mons;
                std::vector<TrayMatch>* trays;
            } ctx{ &monitors, &trays };

            auto cb = [](HWND hwnd, LPARAM lp) -> BOOL {
                auto* c = reinterpret_cast<Ctx*>(lp);
                if (!IsWindowVisible(hwnd)) return TRUE;
                char cls[64] = {};
                if (!GetClassNameA(hwnd, cls, sizeof(cls))) return TRUE;
                if (_stricmp(cls, "Shell_TrayWnd") != 0 && _stricmp(cls, "Shell_SecondaryTrayWnd") != 0) {
                    return TRUE;
                }
                RECT tr = {};
                if (!GetWindowRect(hwnd, &tr) || (tr.right - tr.left) < 24 || (tr.bottom - tr.top) < 24) {
                    return TRUE;
                }
                HMONITOR hm = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                size_t matched_idx = SIZE_MAX;
                for (size_t i = 0; i < c->mons->size(); ++i) {
                    if ((*c->mons)[i].hmon == hm) {
                        matched_idx = i;
                        break;
                    }
                }
                if (matched_idx == SIZE_MAX) {
                    std::vector<omni::common::DisplayWorkRect> mrects;
                    mrects.reserve(c->mons->size());
                    for (const auto& m : *c->mons) {
                        mrects.push_back({ m.rc_monitor.left, m.rc_monitor.top, m.rc_monitor.right, m.rc_monitor.bottom });
                    }
                    omni::common::DisplayWorkRect tr_d{ tr.left, tr.top, tr.right, tr.bottom };
                    matched_idx = omni::common::FindBestMonitorIndexForTrayRect(tr_d, mrects.data(), mrects.size());
                }
                if (matched_idx != SIZE_MAX && matched_idx < c->trays->size()) {
                    (*c->trays)[matched_idx].found = true;
                    (*c->trays)[matched_idx].rect = { tr.left, tr.top, tr.right, tr.bottom };
                }
                return TRUE;
            };
            EnumWindows(cb, reinterpret_cast<LPARAM>(&ctx));
            if (hDesk) CloseDesktop(hDesk);
        });
        if (worker.joinable()) worker.join();

        for (size_t i = 0; i < monitors.size(); ++i) {
            const auto& m = monitors[i];
            NativeDisplayRect nd;
            nd.device_name = m.device_name;
            nd.rect = m.rc_monitor;
            nd.is_primary = m.is_primary;
            DEVMODEA dm = {};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsA(m.device_name.c_str(), ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 0) {
                nd.hz = dm.dmDisplayFrequency;
            }
            nd.dpi = QueryMonitorEffectiveDpi(m.hmon);
            omni::common::DisplayWorkRect mon_r{ m.rc_monitor.left, m.rc_monitor.top, m.rc_monitor.right, m.rc_monitor.bottom };
            omni::common::DisplayWorkRect wrk_r{ m.rc_work.left, m.rc_work.top, m.rc_work.right, m.rc_work.bottom };
            omni::common::DetectTaskbarEdgeAndThickness(
                mon_r, wrk_r, trays[i].found ? &trays[i].rect : nullptr,
                nd.taskbar_edge, nd.taskbar_thickness);
            specs.push_back(nd);
            if (!quiet) {
                OMNI_LOG_VDD(LOG_LEVEL_INFO,
                              "Captured Host Monitor[%zu] '%s': %ldx%ld@%lu dpi=%u taskbar=(edge=%u, thick=%ldpx)",
                              i, nd.device_name.c_str(),
                              nd.rect.right - nd.rect.left, nd.rect.bottom - nd.rect.top,
                              nd.hz, nd.dpi, nd.taskbar_edge, nd.taskbar_thickness);
            }
        }
        if (update_ledger && monitors.size() >= 2 && !specs.empty()) {
            std::vector<omni::common::PersistedTaskbarSpec> tb_list;
            tb_list.reserve(specs.size());
            for (size_t i = 0; i < specs.size(); ++i) {
                if (specs[i].taskbar_thickness >= 24) {
                    tb_list.push_back({
                        i,
                        specs[i].taskbar_edge,
                        specs[i].taskbar_thickness,
                        specs[i].rect.right - specs[i].rect.left,
                        specs[i].rect.bottom - specs[i].rect.top
                    });
                }
            }
            if (!tb_list.empty()) {
                LayoutLedger().RecordTaskbarSpecs(tb_list);
            }
        }
    }

    static bool ReadTaskbarUnlockedRegistry(bool& out_unlocked) {
        // When omni_host runs as SYSTEM, HKEY_CURRENT_USER points to HKU\.DEFAULT instead of the logged-in
        // user's hive. Find the active interactive user session (works for BOTH Windows RDP mstsc AND Console/Omni RD)
        // via WTSEnumerateSessionsA(WTSActive), falling back to WTSGetActiveConsoleSessionId().
        HKEY hUserRoot = nullptr;
        DWORD sid = 0xFFFFFFFF;
        PWTS_SESSION_INFOA pSessions = nullptr;
        DWORD session_count = 0;
        if (WTSEnumerateSessionsA(WTS_CURRENT_SERVER_HANDLE, 0, 1, &pSessions, &session_count) && pSessions) {
            for (DWORD i = 0; i < session_count; ++i) {
                if (pSessions[i].State == WTSActive && pSessions[i].SessionId != 0) {
                    sid = pSessions[i].SessionId;
                    break;
                }
            }
            WTSFreeMemory(pSessions);
        }
        if (sid == 0xFFFFFFFF) {
            sid = WTSGetActiveConsoleSessionId();
        }
        if (sid != 0xFFFFFFFF) {
            HANDLE hTok = nullptr;
            if (WTSQueryUserToken(sid, &hTok) && hTok) {
                if (ImpersonateLoggedOnUser(hTok)) {
                    RegOpenCurrentUser(KEY_READ, &hUserRoot);
                    RevertToSelf();
                }
                CloseHandle(hTok);
            }
        }
        HKEY root = hUserRoot ? hUserRoot : HKEY_CURRENT_USER;
        HKEY hKey = nullptr;
        LONG open_rc = RegOpenKeyExA(root,
                                     "Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced",
                                     0, KEY_READ, &hKey);
        if (hUserRoot) RegCloseKey(hUserRoot);
        if (open_rc != ERROR_SUCCESS) {
            return false;
        }
        DWORD val = 0, sz = sizeof(val), type = 0;
        LONG rc = RegQueryValueExA(hKey, "TaskbarSizeMove", nullptr, &type,
                                   reinterpret_cast<LPBYTE>(&val), &sz);
        RegCloseKey(hKey);
        if (rc != ERROR_SUCCESS || type != REG_DWORD) return false;
        out_unlocked = (val != 0);
        return true;
    }

    static void ApplyMonitorTaskbarDimensions(const std::vector<AttachedMonitorArea>& dst_monitors,
                                              const std::vector<NativeDisplayRect>& src_specs) {
        if (dst_monitors.empty()) return;

        // Build per-monitor target specs by merging live src_specs with persisted WindowLayoutLedger specs
        // so a 1-monitor physical gap (e.g. after RDP disconnect) STILL restores Monitor 1's 2-row height!
        std::vector<omni::common::PersistedTaskbarSpec> live_tb;
        live_tb.reserve(src_specs.size());
        for (size_t i = 0; i < src_specs.size(); ++i) {
            live_tb.push_back({
                i,
                src_specs[i].taskbar_edge,
                src_specs[i].taskbar_thickness,
                src_specs[i].rect.right - src_specs[i].rect.left,
                src_specs[i].rect.bottom - src_specs[i].rect.top
            });
        }
        std::vector<omni::common::PersistedTaskbarSpec> resolved_tb(dst_monitors.size());
        std::vector<bool> has_resolved(dst_monitors.size(), false);
        bool any_tb = false;
        for (size_t i = 0; i < dst_monitors.size(); ++i) {
            if (LayoutLedger().ResolveMergedTaskbarSpec(
                    i, live_tb.empty() ? nullptr : live_tb.data(), live_tb.size(), resolved_tb[i])) {
                has_resolved[i] = true;
                any_tb = true;
            }
        }
        if (!any_tb) return;

        std::thread worker([&]() {
            SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            HDESK hDesk = OpenDesktopA("Default", 0, FALSE,
                                       DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_ENUMERATE);
            if (hDesk) SetThreadDesktop(hDesk);

            std::unique_ptr<bool[]> dst_is_pri(new bool[dst_monitors.size()]());
            for (size_t i = 0; i < dst_monitors.size(); ++i) {
                dst_is_pri[i] = dst_monitors[i].is_primary;
            }

            struct FoundTray {
                HWND hwnd = nullptr;
                size_t mon_idx = 0;
                bool is_primary_tray = false;
            };
            std::vector<FoundTray> found_trays;
            HWND primary_shell_tray = nullptr;

            auto scan_trays = [&]() {
                found_trays.clear();
                primary_shell_tray = nullptr;
                struct Ctx {
                    const std::vector<AttachedMonitorArea>* mons;
                    const bool* dst_is_pri;
                    size_t dst_count;
                    std::vector<FoundTray>* out;
                    HWND* pri_tray;
                } ctx{ &dst_monitors, dst_is_pri.get(), dst_monitors.size(), &found_trays, &primary_shell_tray };
                auto cb = [](HWND hwnd, LPARAM lp) -> BOOL {
                    auto* c = reinterpret_cast<Ctx*>(lp);
                    char cls[64] = {};
                    if (!GetClassNameA(hwnd, cls, sizeof(cls))) return TRUE;
                    bool is_pri = (_stricmp(cls, "Shell_TrayWnd") == 0);
                    bool is_sec = (_stricmp(cls, "Shell_SecondaryTrayWnd") == 0);
                    if (!is_pri && !is_sec) return TRUE;
                    if (is_pri && !(*c->pri_tray)) {
                        *c->pri_tray = hwnd;
                    }
                    HMONITOR hm = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                    size_t matched_idx = SIZE_MAX;
                    for (size_t i = 0; i < c->mons->size(); ++i) {
                        if ((*c->mons)[i].hmon == hm) {
                            matched_idx = i;
                            break;
                        }
                    }
                    if (matched_idx == SIZE_MAX) {
                        RECT tr = {};
                        if (GetWindowRect(hwnd, &tr) && tr.right > tr.left && tr.bottom > tr.top) {
                            std::vector<omni::common::DisplayWorkRect> mrects;
                            mrects.reserve(c->mons->size());
                            for (const auto& m : *c->mons) {
                                mrects.push_back({ m.rc_monitor.left, m.rc_monitor.top, m.rc_monitor.right, m.rc_monitor.bottom });
                            }
                            omni::common::DisplayWorkRect tr_d{ tr.left, tr.top, tr.right, tr.bottom };
                            matched_idx = omni::common::FindBestMonitorIndexForTrayRect(tr_d, mrects.data(), mrects.size());
                        }
                    }
                    size_t target_idx = omni::common::SelectTrayTargetMonitorIndex(
                        is_pri, matched_idx, c->dst_is_pri, c->dst_count);
                    if (target_idx != SIZE_MAX) {
                        // Deduplicate by target_idx so two tray windows NEVER collide on the same monitor!
                        bool replaced = false;
                        for (auto& existing : *c->out) {
                            if (existing.mon_idx == target_idx) {
                                // Prefer Shell_TrayWnd on a primary monitor; prefer Shell_SecondaryTrayWnd on non-primary.
                                bool prefer_new = c->dst_is_pri[target_idx] ? is_pri : is_sec;
                                if (prefer_new) {
                                    existing = { hwnd, target_idx, is_pri };
                                }
                                replaced = true;
                                break;
                            }
                        }
                        if (!replaced) {
                            c->out->push_back({ hwnd, target_idx, is_pri });
                        }
                    }
                    return TRUE;
                };
                EnumWindows(cb, reinterpret_cast<LPARAM>(&ctx));
            };

            for (int attempt = 0; attempt < 16; ++attempt) {
                scan_trays();
                if (found_trays.size() >= dst_monitors.size()) break;
                std::this_thread::sleep_for(50ms);
            }

            if (found_trays.empty()) {
                if (hDesk) CloseDesktop(hDesk);
                return;
            }

            auto matches_target = [](const RECT& r, const omni::common::DisplayWorkRect& target) -> bool {
                return (r.right - r.left) >= 200 &&
                       (r.bottom - r.top) >= 24 &&
                       std::abs(r.left - target.left) <= 3 &&
                       std::abs(r.top - target.top) <= 3 &&
                       std::abs(r.right - target.right) <= 3 &&
                       std::abs(r.bottom - target.bottom) <= 3;
            };

            // Determine whether any taskbar actually needs resizing or visibility recovery
            bool any_needs_resize = false;
            for (const auto& ft : found_trays) {
                if (!IsWindow(ft.hwnd) || !has_resolved[ft.mon_idx]) continue;
                const auto& dm = dst_monitors[ft.mon_idx];
                const auto& sp = resolved_tb[ft.mon_idx];
                omni::common::DisplayWorkRect dst_r{ dm.rc_monitor.left, dm.rc_monitor.top, dm.rc_monitor.right, dm.rc_monitor.bottom };
                auto target = omni::common::ComputeTargetTaskbarRect(dst_r, sp.edge, sp.thickness, sp.ref_mon_w, sp.ref_mon_h);
                RECT cur = {};
                if (!GetWindowRect(ft.hwnd, &cur) || !IsWindowVisible(ft.hwnd) || !matches_target(cur, target)) {
                    any_needs_resize = true;
                    break;
                }
            }
            if (!any_needs_resize) {
                if (hDesk) CloseDesktop(hDesk);
                return;
            }

            // Temporarily unlock Windows 10/ExplorerPatcher taskbar if locked (TaskbarSizeMove == 0),
            // because Explorer silently rejects programmatic multi-row taskbar resizes while locked.
            bool unlocked_now = false;
            bool had_reg = ReadTaskbarUnlockedRegistry(unlocked_now);
            bool toggled_unlock = false;
            if ((!had_reg || !unlocked_now) && primary_shell_tray && IsWindow(primary_shell_tray)) {
                DWORD_PTR cmd_res = 0;
                SendMessageTimeoutA(primary_shell_tray, WM_COMMAND, 424 /* IDM_LOCKTASKBAR */, 0,
                                    SMTO_ABORTIFHUNG | SMTO_NORMAL, 300, &cmd_res);
                std::this_thread::sleep_for(80ms);
                bool after_unlocked = false;
                if (ReadTaskbarUnlockedRegistry(after_unlocked) && after_unlocked) {
                    toggled_unlock = true;
                    unlocked_now = true;
                }
            }

            size_t updated = 0;
            auto sync_stuckrects_edge_and_notify = [&](HWND tray_hwnd, uint32_t edge,
                                                       const omni::common::DisplayWorkRect& target) {
                HKEY hSr = nullptr;
                if (RegOpenKeyExA(HKEY_CURRENT_USER,
                                  "Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StuckRects3",
                                  0, KEY_QUERY_VALUE | KEY_SET_VALUE, &hSr) == ERROR_SUCCESS) {
                    std::vector<BYTE> blob(128, 0);
                    DWORD sz = static_cast<DWORD>(blob.size()), type = 0;
                    if (RegQueryValueExA(hSr, "Settings", nullptr, &type, blob.data(), &sz) == ERROR_SUCCESS &&
                        type == REG_BINARY && sz >= 40) {
                        uint32_t edge_dw = edge;
                        std::memcpy(blob.data() + 12, &edge_dw, sizeof(edge_dw));
                        RECT r_val = { target.left, target.top, target.right, target.bottom };
                        std::memcpy(blob.data() + 24, &r_val, sizeof(r_val));
                        RegSetValueExA(hSr, "Settings", 0, REG_BINARY, blob.data(), sz);
                    }
                    RegCloseKey(hSr);
                }
                DWORD_PTR sr_res = 0;
                SendMessageTimeoutA(tray_hwnd, WM_SETTINGCHANGE, 0,
                                    reinterpret_cast<LPARAM>("TraySettings"),
                                    SMTO_ABORTIFHUNG | SMTO_NORMAL, 250, &sr_res);
                SendNotifyMessageA(HWND_BROADCAST, WM_SETTINGCHANGE, 0,
                                   reinterpret_cast<LPARAM>("TraySettings"));
                std::this_thread::sleep_for(120ms);
            };

            auto apply_tray_rect = [&](HWND tray_hwnd, uint32_t edge, const RECT& mon_rc,
                                       const omni::common::DisplayWorkRect& target, RECT& out_before) -> bool {
                auto is_valid_tray_rect = [](const RECT& r) -> bool {
                    return (r.right - r.left) >= 200 && (r.bottom - r.top) >= 24;
                };

                out_before = {};
                bool has_before = false;
                for (int w = 0; w < 5; ++w) {
                    has_before = (GetWindowRect(tray_hwnd, &out_before) != FALSE);
                    if (has_before && is_valid_tray_rect(out_before)) break;
                    std::this_thread::sleep_for(120ms);
                }
                if (!has_before || !is_valid_tray_rect(out_before)) {
                    // Never send WM_SIZING/SetWindowPos while Explorer is mid-transition with a 0-width tray rect!
                    OMNI_LOG_VDD(LOG_LEVEL_INFO,
                                  "Deferring taskbar sync while tray rect is transitioning (%ld,%ld-%ld,%ld)",
                                  out_before.left, out_before.top, out_before.right, out_before.bottom);
                    return false;
                }

                bool was_visible = (IsWindowVisible(tray_hwnd) != FALSE);
                if (was_visible && matches_target(out_before, target)) {
                    return false;
                }
                if (!was_visible) {
                    ShowWindow(tray_hwnd, SW_SHOWNOACTIVATE);
                }

                bool wrong_edge =
                    (edge == omni::common::kTaskbarEdgeBottom && out_before.top <= mon_rc.top + 8 && out_before.bottom < mon_rc.bottom - 100) ||
                    (edge == omni::common::kTaskbarEdgeTop && out_before.bottom >= mon_rc.bottom - 8 && out_before.top > mon_rc.top + 100);
                if (wrong_edge) {
                    sync_stuckrects_edge_and_notify(tray_hwnd, edge, target);
                }

                WPARAM wmsz = WMSZ_TOP;
                if (edge == omni::common::kTaskbarEdgeTop) wmsz = WMSZ_BOTTOM;
                else if (edge == omni::common::kTaskbarEdgeLeft) wmsz = WMSZ_RIGHT;
                else if (edge == omni::common::kTaskbarEdgeRight) wmsz = WMSZ_LEFT;

                for (int pass = 0; pass < 2; ++pass) {
                    DWORD_PTR msg_res = 0;
                    SendMessageTimeoutA(tray_hwnd, WM_ENTERSIZEMOVE, 0, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 150, &msg_res);
                    RECT sizing_rc = { target.left, target.top, target.right, target.bottom };
                    if (wrong_edge) {
                        SendMessageTimeoutA(tray_hwnd, WM_MOVING, 0, reinterpret_cast<LPARAM>(&sizing_rc),
                                            SMTO_ABORTIFHUNG | SMTO_NORMAL, 150, &msg_res);
                    }
                    SendMessageTimeoutA(tray_hwnd, WM_SIZING, wmsz, reinterpret_cast<LPARAM>(&sizing_rc),
                                        SMTO_ABORTIFHUNG | SMTO_NORMAL, 150, &msg_res);
                    if (!is_valid_tray_rect(sizing_rc)) {
                        sizing_rc = { target.left, target.top, target.right, target.bottom };
                    }
                    SetWindowPos(tray_hwnd, nullptr,
                                 static_cast<int>(sizing_rc.left), static_cast<int>(sizing_rc.top),
                                 static_cast<int>(sizing_rc.right - sizing_rc.left),
                                 static_cast<int>(sizing_rc.bottom - sizing_rc.top),
                                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW | SWP_FRAMECHANGED);
                    SendMessageTimeoutA(tray_hwnd, WM_EXITSIZEMOVE, 0, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 150, &msg_res);
                    std::this_thread::sleep_for(120ms);

                    RECT after = {};
                    if (GetWindowRect(tray_hwnd, &after)) {
                        // Anti-Collapse Safety Guard: NEVER allow Explorer to leave a 0px/invisible taskbar!
                        if (!is_valid_tray_rect(after) || !IsWindowVisible(tray_hwnd)) {
                            RECT recover = out_before;
                            ShowWindow(tray_hwnd, SW_SHOWNOACTIVATE);
                            SetWindowPos(tray_hwnd, nullptr,
                                         static_cast<int>(recover.left), static_cast<int>(recover.top),
                                         static_cast<int>(recover.right - recover.left),
                                         static_cast<int>(recover.bottom - recover.top),
                                         SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
                            OMNI_LOG_VDD(LOG_LEVEL_WARN,
                                          "Recovered collapsed/hidden taskbar (was %ld,%ld-%ld,%ld -> restored %ld,%ld-%ld,%ld)",
                                          after.left, after.top, after.right, after.bottom,
                                          recover.left, recover.top, recover.right, recover.bottom);
                            return false;
                        }
                        if (matches_target(after, target)) {
                            return true;
                        }
                    }
                }
                RECT final_chk = {};
                GetWindowRect(tray_hwnd, &final_chk);
                return matches_target(final_chk, target);
            };

            for (const auto& ft : found_trays) {
                if (!IsWindow(ft.hwnd) || !has_resolved[ft.mon_idx]) continue;
                const auto& sp = resolved_tb[ft.mon_idx];
                if (sp.thickness <= 0) continue;

                const auto& dm = dst_monitors[ft.mon_idx];
                omni::common::DisplayWorkRect dst_r{ dm.rc_monitor.left, dm.rc_monitor.top, dm.rc_monitor.right, dm.rc_monitor.bottom };
                auto target = omni::common::ComputeTargetTaskbarRect(
                    dst_r, sp.edge, sp.thickness, sp.ref_mon_w, sp.ref_mon_h);
                if (target.right <= target.left || target.bottom <= target.top) continue;

                RECT before_rc = {};
                if (apply_tray_rect(ft.hwnd, sp.edge, dm.rc_monitor, target, before_rc)) {
                    ++updated;
                    RECT final_rc = {};
                    if (GetWindowRect(ft.hwnd, &final_rc)) {
                        OMNI_LOG_VDD(LOG_LEVEL_INFO,
                                      "Taskbar[%zu] (%s, pri_mon=%d, unlocked=%d) synced: before=(%ld,%ld-%ld,%ld) target=(%ld,%ld-%ld,%ld) actual=(%ld,%ld-%ld,%ld) vis=%d",
                                      ft.mon_idx, ft.is_primary_tray ? "Primary" : "Secondary",
                                      dm.is_primary ? 1 : 0, unlocked_now ? 1 : 0,
                                      before_rc.left, before_rc.top, before_rc.right, before_rc.bottom,
                                      target.left, target.top, target.right, target.bottom,
                                      final_rc.left, final_rc.top, final_rc.right, final_rc.bottom,
                                      IsWindowVisible(ft.hwnd) ? 1 : 0);
                    }
                }
            }

            // Re-lock taskbar cleanly if we temporarily unlocked it
            if (toggled_unlock && primary_shell_tray && IsWindow(primary_shell_tray)) {
                DWORD_PTR cmd_res = 0;
                SendMessageTimeoutA(primary_shell_tray, WM_COMMAND, 424 /* IDM_LOCKTASKBAR */, 0,
                                    SMTO_ABORTIFHUNG | SMTO_NORMAL, 300, &cmd_res);
            }

            if (updated > 0) {
                OMNI_LOG_VDD(LOG_LEVEL_INFO, "Synced taskbar dimensions on %zu monitor(s) to match Host layout.", updated);
            }
            if (hDesk) CloseDesktop(hDesk);
        });
        if (worker.joinable()) worker.join();
    }

    static void SyncVirtualDisplaysDpiScaleLocked(uint32_t target_dpi) {
        std::vector<NativeDisplayRect> empty_specs;
        SyncVirtualDisplaysDpiScalesLocked(empty_specs, target_dpi);
    }

    static void SyncVirtualDisplaysDpiScalesLocked(const std::vector<NativeDisplayRect>& target_specs,
                                                   uint32_t fallback_dpi) {
        auto virtual_areas = GetAttachedMonitorAreas(true, false);
        if (virtual_areas.empty()) return;

        struct DpiGetPkt {
            DISPLAYCONFIG_DEVICE_INFO_HEADER header;
            int32_t minScaleRel;
            int32_t curScaleRel;
            int32_t maxScaleRel;
        };
        struct DpiSetPkt {
            DISPLAYCONFIG_DEVICE_INFO_HEADER header;
            int32_t scaleRel;
        };

        UINT32 num_paths = 0, num_modes = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &num_paths, &num_modes) != ERROR_SUCCESS || num_paths == 0) {
            return;
        }
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(num_paths);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(num_modes);
        if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &num_paths, paths.data(), &num_modes, modes.data(), nullptr) != ERROR_SUCCESS) {
            return;
        }
        paths.resize(num_paths);

        for (const auto& p : paths) {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME src_name = {};
            src_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            src_name.header.size = sizeof(src_name);
            src_name.header.adapterId = p.sourceInfo.adapterId;
            src_name.header.id = p.sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&src_name.header) != ERROR_SUCCESS) continue;

            char narrow[64] = {};
            WideCharToMultiByte(CP_ACP, 0, src_name.viewGdiDeviceName, -1, narrow, sizeof(narrow), nullptr, nullptr);

            HMONITOR match_hmon = nullptr;
            size_t match_ord = 0;
            for (size_t i = 0; i < virtual_areas.size(); ++i) {
                if (_stricmp(narrow, virtual_areas[i].device_name.c_str()) == 0) {
                    match_hmon = virtual_areas[i].hmon;
                    match_ord = i;
                    break;
                }
            }
            if (!match_hmon) continue;

            uint32_t target_dpi = fallback_dpi;
            if (!target_specs.empty()) {
                size_t sp_idx = std::min(match_ord, target_specs.size() - 1);
                if (target_specs[sp_idx].dpi >= 96) {
                    target_dpi = target_specs[sp_idx].dpi;
                }
            }
            if (target_dpi < 96) continue;

            DpiGetPkt get_dpi = {};
            get_dpi.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(-3); // GET_DPI_SCALE
            get_dpi.header.size = sizeof(get_dpi);
            get_dpi.header.adapterId = p.sourceInfo.adapterId;
            get_dpi.header.id = p.sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&get_dpi.header) != ERROR_SUCCESS) continue;

            uint32_t cur_dpi = QueryMonitorEffectiveDpi(match_hmon);
            int32_t desired_rel = omni::common::ComputeTargetDpiScaleRel(
                target_dpi, cur_dpi, get_dpi.curScaleRel, get_dpi.minScaleRel, get_dpi.maxScaleRel);
            if (desired_rel != get_dpi.curScaleRel) {
                DpiSetPkt set_dpi = {};
                set_dpi.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(-4); // SET_DPI_SCALE
                set_dpi.header.size = sizeof(set_dpi);
                set_dpi.header.adapterId = p.sourceInfo.adapterId;
                set_dpi.header.id = p.sourceInfo.id;
                set_dpi.scaleRel = desired_rel;
                LONG rc = DisplayConfigSetDeviceInfo(&set_dpi.header);
                OMNI_LOG_VDD(LOG_LEVEL_INFO,
                              "Synced Parsec display[%zu] '%s' DPI=%u (target=%u, rel %ld->%ld) rc=%ld",
                              match_ord, narrow, cur_dpi, target_dpi, get_dpi.curScaleRel, desired_rel, rc);
            }
        }
    }

    static bool RunSilentCommand(const std::string& cmd_line, const char* work_dir = nullptr, DWORD* out_exit_code = nullptr) {
        STARTUPINFOA si = { sizeof(si) };
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi = {};

        std::vector<char> mutable_cmd(cmd_line.begin(), cmd_line.end());
        mutable_cmd.push_back('\0');

        if (!CreateProcessA(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, work_dir, &si, &pi)) {
            if (out_exit_code) *out_exit_code = GetLastError();
            return false;
        }
        WaitForSingleObject(pi.hProcess, 30000);
        DWORD exit_code = 1;
        GetExitCodeProcess(pi.hProcess, &exit_code);
        if (out_exit_code) *out_exit_code = exit_code;
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return (exit_code == 0);
    }

    std::mutex vdd_mutex_;
    std::atomic<bool> running_{false};
    std::atomic<bool> physical_displays_detached_{false};
    int configured_monitor_count_ = 0;
    bool hdr_desired_ = false;
    std::string last_mtt_config_sig_;
    std::chrono::steady_clock::time_point last_mtt_restart_tp_{};
    std::chrono::steady_clock::time_point last_detach_attempt_tp_{};
    std::thread settle_thread_;
    std::vector<NativeDisplayRect> saved_physical_displays_;
    std::vector<NativeDisplayRect> saved_virtual_specs_;
    std::vector<OpenWindowSnapshot> saved_pre_detach_snaps_;
    std::vector<NativeDisplayRect> pre_handover_specs_;
    std::vector<OpenWindowSnapshot> pre_handover_snaps_;
    std::chrono::steady_clock::time_point pre_handover_tp_{};
    std::atomic<uint64_t> settle_generation_{0};
    uint32_t saved_primary_dpi_ = 96;
    LocalPrivacyCurtain local_curtain_;
    WindowPlacementEventTracker win_event_tracker_;
    omni::common::PendingClientResolutionTracker client_res_tracker_;
    std::mutex layout_cb_mutex_;
    LayoutStatusCallback layout_status_cb_;
};

using MttVddManager = ParsecVddManager;

} // namespace omni::host
