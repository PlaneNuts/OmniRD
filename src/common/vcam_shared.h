#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <sddl.h>
#include <cstdint>
#include <cstdio>
#include <string>

#pragma comment(lib, "advapi32.lib")

namespace sonic::common {

// {7A4E5D21-9C3B-4F82-B61E-5C8D9A2F4E10}
inline constexpr GUID CLSID_SonicVDVirtualCamSource = {
    0x7a4e5d21, 0x9c3b, 0x4f82, { 0xb6, 0x1e, 0x5c, 0x8d, 0x9a, 0x2f, 0x4e, 0x10 }
};

inline constexpr wchar_t kSonicVCamClsidStrW[]    = L"{7A4E5D21-9C3B-4F82-B61E-5C8D9A2F4E10}";
inline constexpr char    kSonicVCamClsidStrA[]    = "{7A4E5D21-9C3B-4F82-B61E-5C8D9A2F4E10}";
inline constexpr wchar_t kSonicVCamFriendlyNameW[] = L"Sonic_VD Virtual Webcam";

inline constexpr char    kSonicVCamShmGlobalName[] = "Global\\SonicVD_VirtualWebcam";
inline constexpr char    kSonicVCamShmLocalName[]  = "Local\\SonicVD_VirtualWebcam";
inline constexpr uint32_t kSonicVCamShmMagic       = 0x5343414Du; // "SCAM"
inline constexpr uint32_t kSonicVCamMaxWidth       = 1920;
inline constexpr uint32_t kSonicVCamMaxHeight      = 1080;

#pragma pack(push, 4)
struct SharedWebcamFrameBuffer {
    uint32_t magic;            // kSonicVCamShmMagic ("SCAM")
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t active;           // 1 = live remote client webcam streaming, 0 = standby
    uint32_t consumer_count;   // Number of active Host apps reading the Virtual Webcam
    uint64_t frame_id;
    uint64_t timestamp_us;
    uint64_t host_tick_ms;
    uint64_t consumer_tick_ms; // Latest GetTickCount64() heartbeat from active consumer(s)
    uint8_t  pixels[kSonicVCamMaxWidth * kSonicVCamMaxHeight * 4]; // Up to 720p BGRA32
};
#pragma pack(pop)

inline std::string GetSharedWebcamFileFallbackPath() {
    char env_path[MAX_PATH] = {};
    if (GetEnvironmentVariableA("SONIC_VD_VCAM_TEST_FILE", env_path, sizeof(env_path)) > 0 && env_path[0] != '\0') {
        return std::string(env_path);
    }
    char prog_data[MAX_PATH] = {};
    if (GetEnvironmentVariableA("ProgramData", prog_data, sizeof(prog_data)) > 0 && prog_data[0] != '\0') {
        std::string dir = std::string(prog_data) + "\\Sonic_VD";
        CreateDirectoryA(dir.c_str(), nullptr);
        return dir + "\\vcam_shm.bin";
    }
    return "C:\\ProgramData\\Sonic_VD\\vcam_shm.bin";
}

inline bool IsSharedWebcamTestOverrideActive() {
    char env_path[MAX_PATH] = {};
    return GetEnvironmentVariableA("SONIC_VD_VCAM_TEST_FILE", env_path, sizeof(env_path)) > 0 && env_path[0] != '\0';
}

// Grants full access to SYSTEM/Admins/LocalService/NetworkService, read+write to Authenticated Users
// (so non-elevated re-runs can reuse/open the fallback mapping), and read to AppContainers
// so Windows Camera FrameServer (svchost.exe as NT AUTHORITY\LocalService) can read Host shared memory across Session 0/1.
inline bool CreatePermissiveVCamSecurityDescriptor(PSECURITY_DESCRIPTOR* out_sd) {
    if (!out_sd) return false;
    *out_sd = nullptr;
    return ConvertStringSecurityDescriptorToSecurityDescriptorA(
               "D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;LS)(A;;GA;;;NS)(A;;GRGW;;;AU)(A;;GR;;;AC)",
               SDDL_REVISION_1,
               out_sd,
               nullptr) != FALSE;
}

inline HANDLE OpenSharedWebcamMappingForRead(HANDLE* out_backing_file = nullptr) {
    if (out_backing_file) *out_backing_file = INVALID_HANDLE_VALUE;

    if (!IsSharedWebcamTestOverrideActive()) {
        HANDLE hMap = OpenFileMappingA(FILE_MAP_READ, FALSE, kSonicVCamShmGlobalName);
        if (hMap) return hMap;
    }

    std::string fallback_path = GetSharedWebcamFileFallbackPath();
    HANDLE hFile = CreateFileA(
        fallback_path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hFile != INVALID_HANDLE_VALUE) {
        HANDLE hMap = CreateFileMappingA(hFile, nullptr, PAGE_READONLY, 0, sizeof(SharedWebcamFrameBuffer), nullptr);
        if (hMap) {
            if (out_backing_file) {
                *out_backing_file = hFile;
            } else {
                CloseHandle(hFile);
            }
            return hMap;
        }
        CloseHandle(hFile);
    }
    return nullptr;
}

inline HANDLE OpenSharedWebcamMappingForReadWrite(HANDLE* out_backing_file = nullptr, bool* out_writable = nullptr) {
    if (out_backing_file) *out_backing_file = INVALID_HANDLE_VALUE;
    if (out_writable) *out_writable = false;

    if (!IsSharedWebcamTestOverrideActive()) {
        HANDLE hMap = OpenFileMappingA(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, kSonicVCamShmGlobalName);
        if (hMap) {
            if (out_writable) *out_writable = true;
            return hMap;
        }
    }

    std::string fallback_path = GetSharedWebcamFileFallbackPath();
    HANDLE hFile = CreateFileA(
        fallback_path.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hFile != INVALID_HANDLE_VALUE) {
        HANDLE hMap = CreateFileMappingA(hFile, nullptr, PAGE_READWRITE, 0, sizeof(SharedWebcamFrameBuffer), nullptr);
        if (hMap) {
            if (out_backing_file) {
                *out_backing_file = hFile;
            } else {
                CloseHandle(hFile);
            }
            if (out_writable) *out_writable = true;
            return hMap;
        }
        CloseHandle(hFile);
    }

    return OpenSharedWebcamMappingForRead(out_backing_file);
}

enum class WebcamRawKind : uint8_t {
    PackedRgb = 0,
    PlanarYuv = 1,
    PackedYuv = 2,
    Mjpg = 3,
    Other = 4
};

inline int ScoreWebcamCandidateSpec(
    WebcamRawKind kind,
    int width,
    int height,
    int fps_num,
    int fps_den) {
    int fmt_penalty = 60000;
    switch (kind) {
        case WebcamRawKind::PackedRgb: fmt_penalty = 0; break;
        case WebcamRawKind::PlanarYuv: fmt_penalty = 10; break;
        case WebcamRawKind::PackedYuv: fmt_penalty = 20; break;
        case WebcamRawKind::Mjpg:      fmt_penalty = 400; break;
        case WebcamRawKind::Other:     fmt_penalty = 60000; break;
    }
    int fps = (fps_den > 0) ? (fps_num / fps_den) : 30;
    // Prefer Full-HD 1080p / 720p >= 24fps over 640x480, while still strictly ranking
    // raw RGB/NV12/YUY2 before MJPG at equal resolution and framerate.
    int capped_w = (width > 1920) ? 1920 : width;
    int capped_h = (height > 1080) ? 1080 : height;
    int res_gap = (1920 - capped_w) + ((1080 - capped_h) / 2);
    int over_1080 = (width > 1920) ? ((width - 1920) / 4) : 0;
    int fps_pen = (fps < 15) ? 6000 : ((fps < 24) ? 2000 : 0);
    int tiny_pen = (width < 320 || height < 240) ? 10000 : 0;
    return fmt_penalty + res_gap + over_1080 + fps_pen + tiny_pen;
}

} // namespace sonic::common
