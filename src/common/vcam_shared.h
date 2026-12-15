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

namespace omni::common {

// {8B5F6E32-0D4C-4A93-872F-6D9E0B3F5E21}
inline constexpr GUID CLSID_OmniRDVirtualCamSource = {
    0x8b5f6e32, 0x0d4c, 0x4a93, { 0x87, 0x2f, 0x6d, 0x9e, 0x0b, 0x3f, 0x5e, 0x21 }
};

inline constexpr wchar_t kOmniVCamClsidStrW[]    = L"{8B5F6E32-0D4C-4A93-872F-6D9E0B3F5E21}";
inline constexpr char    kOmniVCamClsidStrA[]    = "{8B5F6E32-0D4C-4A93-872F-6D9E0B3F5E21}";
inline constexpr wchar_t kOmniVCamFriendlyNameW[] = L"Omni RD Virtual Webcam";

inline constexpr char    kOmniVCamShmGlobalName[] = "Global\\OmniRD_VirtualWebcam";
inline constexpr char    kOmniVCamShmLocalName[]  = "Local\\OmniRD_VirtualWebcam";
inline constexpr uint32_t kOmniVCamShmMagic       = 0x4F43414Du; // "OCAM"
inline constexpr uint32_t kOmniVCamMaxWidth       = 1920;
inline constexpr uint32_t kOmniVCamMaxHeight      = 1080;
inline constexpr uint32_t kOmniVCamWireMaxWidth   = 1280;
inline constexpr uint32_t kOmniVCamWireMaxHeight  = 720;

#pragma pack(push, 4)
struct SharedWebcamFrameBuffer {
    uint32_t magic;            // kOmniVCamShmMagic ("OCAM")
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t active;           // 1 = live remote client webcam streaming, 0 = standby
    uint32_t consumer_count;   // Number of active Host apps reading the Virtual Webcam
    uint64_t frame_id;
    uint64_t timestamp_us;
    uint64_t host_tick_ms;
    uint64_t consumer_tick_ms; // Latest GetTickCount64() heartbeat from active consumer(s)
    uint8_t  pixels[kOmniVCamMaxWidth * kOmniVCamMaxHeight * 4]; // Up to 720p BGRA32
};
#pragma pack(pop)

inline std::string GetSharedWebcamFileFallbackPath() {
    char env_path[MAX_PATH] = {};
    if (GetEnvironmentVariableA("OMNI_RD_VCAM_TEST_FILE", env_path, sizeof(env_path)) > 0 && env_path[0] != '\0') {
        return std::string(env_path);
    }
    char prog_data[MAX_PATH] = {};
    if (GetEnvironmentVariableA("ProgramData", prog_data, sizeof(prog_data)) > 0 && prog_data[0] != '\0') {
        std::string dir = std::string(prog_data) + "\\Omni_RD";
        CreateDirectoryA(dir.c_str(), nullptr);
        return dir + "\\vcam_shm.bin";
    }
    return "C:\\ProgramData\\Omni_RD\\vcam_shm.bin";
}

inline bool IsSharedWebcamTestOverrideActive() {
    char env_path[MAX_PATH] = {};
    return GetEnvironmentVariableA("OMNI_RD_VCAM_TEST_FILE", env_path, sizeof(env_path)) > 0 && env_path[0] != '\0';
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
        HANDLE hMap = OpenFileMappingA(FILE_MAP_READ, FALSE, kOmniVCamShmGlobalName);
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
        HANDLE hMap = OpenFileMappingA(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, kOmniVCamShmGlobalName);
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
    // Prefer native 720p HD (1280x720 >= 24fps) to match the Virtual Webcam default output
    // without saturating the remote desktop link or wasting CPU on 1080p JPEG encode/decode.
    // 1080p still ranks well ahead of 640x480 when a camera does not expose a 720p mode,
    // and raw RGB/NV12/YUY2 remain strictly ranked before MJPG at equal resolution & framerate.
    int res_gap = 0;
    if (width < static_cast<int>(kOmniVCamWireMaxWidth)) {
        res_gap += (static_cast<int>(kOmniVCamWireMaxWidth) - width);
    } else if (width > static_cast<int>(kOmniVCamWireMaxWidth)) {
        res_gap += (width - static_cast<int>(kOmniVCamWireMaxWidth)) / 3;
    }
    if (height < static_cast<int>(kOmniVCamWireMaxHeight)) {
        res_gap += (static_cast<int>(kOmniVCamWireMaxHeight) - height) / 2;
    } else if (height > static_cast<int>(kOmniVCamWireMaxHeight)) {
        res_gap += (height - static_cast<int>(kOmniVCamWireMaxHeight)) / 6;
    }
    int over_1080 = (width > 1920) ? ((width - 1920) / 2) : 0;
    int fps_pen = (fps < 15) ? 6000 : ((fps < 24) ? 2000 : 0);
    int tiny_pen = (width < 320 || height < 240) ? 10000 : 0;
    return fmt_penalty + res_gap + over_1080 + fps_pen + tiny_pen;
}

} // namespace omni::common
