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
inline constexpr uint32_t kSonicVCamMaxWidth       = 1280;
inline constexpr uint32_t kSonicVCamMaxHeight      = 720;

#pragma pack(push, 4)
struct SharedWebcamFrameBuffer {
    uint32_t magic;       // kSonicVCamShmMagic ("SCAM")
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t active;      // 1 = live remote client webcam streaming, 0 = standby
    uint32_t reserved;
    uint64_t frame_id;
    uint64_t timestamp_us;
    uint64_t host_tick_ms;
    uint8_t  pixels[kSonicVCamMaxWidth * kSonicVCamMaxHeight * 4]; // Up to 720p BGRA32
};
#pragma pack(pop)

inline std::string GetSharedWebcamFileFallbackPath() {
    char prog_data[MAX_PATH] = {};
    if (GetEnvironmentVariableA("ProgramData", prog_data, sizeof(prog_data)) > 0 && prog_data[0] != '\0') {
        std::string dir = std::string(prog_data) + "\\Sonic_VD";
        CreateDirectoryA(dir.c_str(), nullptr);
        return dir + "\\vcam_shm.bin";
    }
    return "C:\\ProgramData\\Sonic_VD\\vcam_shm.bin";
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

    HANDLE hMap = OpenFileMappingA(FILE_MAP_READ, FALSE, kSonicVCamShmGlobalName);
    if (hMap) return hMap;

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
        hMap = CreateFileMappingA(hFile, nullptr, PAGE_READONLY, 0, sizeof(SharedWebcamFrameBuffer), nullptr);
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

} // namespace sonic::common
