#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <objbase.h>
#include <initguid.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mferror.h>
#include <ks.h>
#include <ksmedia.h>
#include <ksproxy.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../common/vcam_shared.h"

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "strmiids.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "user32.lib")

namespace {

using Microsoft::WRL::ComPtr;

// Explicit KS PINNAME_VIDEO_CAPTURE GUID ({FB6C4281-0353-11d1-905F-0000C0CC16BA})
const GUID kPinNameVideoCapture = {
    0xfb6c4281, 0x0353, 0x11d1, { 0x90, 0x5f, 0x00, 0x00, 0xc0, 0xcc, 0x16, 0xba }
};

std::atomic<LONG> g_module_ref_count{0};
HMODULE g_module_handle = nullptr;

inline void ModuleAddRef() { g_module_ref_count.fetch_add(1, std::memory_order_relaxed); }
inline void ModuleRelease() { g_module_ref_count.fetch_sub(1, std::memory_order_release); }

std::mutex g_vcam_log_mutex;
inline void VCamLog(const char* fmt, ...) {
    char msg[512] = {};
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    SYSTEMTIME st{};
    GetLocalTime(&st);
    std::lock_guard<std::mutex> lk(g_vcam_log_mutex);
    CreateDirectoryA("C:\\ProgramData\\Omni_RD", nullptr);
    CreateDirectoryA("C:\\ProgramData\\Omni_RD\\logs", nullptr);
    FILE* f = nullptr;
    if (fopen_s(&f, "C:\\ProgramData\\Omni_RD\\logs\\omni_vcam.log", "a") == 0 && f) {
        std::fprintf(f, "[%04u-%02u-%02u %02u:%02u:%02u.%03u] [PID %lu TID %lu] %s\n",
                     st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                     GetCurrentProcessId(), GetCurrentThreadId(), msg);
        std::fclose(f);
    }
}

class OmniVCamMediaSource;

const char* SubtypeToName(const GUID& subtype) {
    if (subtype == MFVideoFormat_NV12)  return "NV12";
    if (subtype == MFVideoFormat_YUY2)  return "YUY2";
    if (subtype == MFVideoFormat_RGB32) return "RGB32";
    return "OTHER";
}

bool IsSupportedVCamSubtype(const GUID& subtype) {
    return subtype == MFVideoFormat_NV12 ||
           subtype == MFVideoFormat_YUY2 ||
           subtype == MFVideoFormat_RGB32;
}

DWORD CalcFrameBytes(const GUID& subtype, UINT32 width, UINT32 height) {
    if (subtype == MFVideoFormat_NV12)  return (width * height * 3) / 2;
    if (subtype == MFVideoFormat_YUY2)  return width * height * 2;
    return width * height * 4;
}

LONG CalcMinPitch(const GUID& subtype, UINT32 width) {
    if (subtype == MFVideoFormat_NV12)  return static_cast<LONG>(width);
    if (subtype == MFVideoFormat_YUY2)  return static_cast<LONG>(width * 2);
    return static_cast<LONG>(width * 4);
}

HRESULT CreateVideoMediaType(const GUID& subtype, UINT32 width, UINT32 height, UINT32 fps, IMFMediaType** out_type) {
    if (!out_type) return E_POINTER;
    ComPtr<IMFMediaType> mt;
    HRESULT hr = MFCreateMediaType(&mt);
    if (FAILED(hr)) return hr;

    mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    mt->SetGUID(MF_MT_SUBTYPE, subtype);
    mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    mt->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
    mt->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE);
    MFSetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, width, height);
    MFSetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, fps, 1);
    MFSetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE_RANGE_MIN, 15, 1);
    MFSetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE_RANGE_MAX, fps, 1);
    MFSetAttributeRatio(mt.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

    if (subtype == MFVideoFormat_NV12) {
        UINT32 stride = width;
        UINT32 sample_size = (width * height * 3) / 2;
        mt->SetUINT32(MF_MT_DEFAULT_STRIDE, stride);
        mt->SetUINT32(MF_MT_SAMPLE_SIZE, sample_size);
        mt->SetUINT32(MF_MT_AVG_BITRATE, width * height * 12 * fps);
        mt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601);
        mt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        mt->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        mt->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    } else if (subtype == MFVideoFormat_YUY2) {
        UINT32 stride = width * 2;
        UINT32 sample_size = stride * height;
        mt->SetUINT32(MF_MT_DEFAULT_STRIDE, stride);
        mt->SetUINT32(MF_MT_SAMPLE_SIZE, sample_size);
        mt->SetUINT32(MF_MT_AVG_BITRATE, width * height * 16 * fps);
        mt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601);
        mt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        mt->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        mt->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    } else {
        UINT32 stride = width * 4;
        UINT32 sample_size = stride * height;
        mt->SetUINT32(MF_MT_DEFAULT_STRIDE, stride);
        mt->SetUINT32(MF_MT_SAMPLE_SIZE, sample_size);
        mt->SetUINT32(MF_MT_AVG_BITRATE, width * height * 32 * fps);
        mt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_0_255);
    }

    *out_type = mt.Detach();
    return S_OK;
}

inline uint8_t ClampByte(int v) {
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

void BgraToNv12Scaled(
    const uint8_t* src_bgra,
    uint32_t src_w,
    uint32_t src_h,
    uint32_t src_stride,
    uint8_t* dst_nv12,
    uint32_t dst_w,
    uint32_t dst_h,
    int32_t dst_stride_in = 0) {
    int32_t pitch = (dst_stride_in > 0) ? dst_stride_in : static_cast<int32_t>(dst_w);
    uint8_t* dst_y  = dst_nv12;
    uint8_t* dst_uv = dst_nv12 + static_cast<size_t>(pitch) * dst_h;

    if (src_w == dst_w && src_h == dst_h) {
        for (uint32_t y = 0; y < dst_h; ++y) {
            const uint8_t* px = src_bgra + static_cast<size_t>(y) * src_stride;
            uint8_t* yrow = dst_y + static_cast<size_t>(y) * pitch;
            for (uint32_t x = 0; x < dst_w; ++x, px += 4) {
                int yv = ((66 * px[2] + 129 * px[1] + 25 * px[0] + 128) >> 8) + 16;
                yrow[x] = ClampByte(yv);
            }
        }
        for (uint32_t y = 0; y < dst_h; y += 2) {
            const uint8_t* p0 = src_bgra + static_cast<size_t>(y) * src_stride;
            const uint8_t* p1 = src_bgra + static_cast<size_t>(y + 1 < src_h ? y + 1 : y) * src_stride;
            uint8_t* uvrow = dst_uv + static_cast<size_t>(y / 2) * pitch;
            for (uint32_t x = 0; x < dst_w; x += 2, p0 += 8, p1 += 8) {
                int b = (static_cast<int>(p0[0]) + p0[4] + p1[0] + p1[4]) >> 2;
                int g = (static_cast<int>(p0[1]) + p0[5] + p1[1] + p1[5]) >> 2;
                int r = (static_cast<int>(p0[2]) + p0[6] + p1[2] + p1[6]) >> 2;
                uvrow[x]     = ClampByte(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
                uvrow[x + 1] = ClampByte(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
            }
        }
        return;
    }

    for (uint32_t y = 0; y < dst_h; ++y) {
        uint32_t sy = (y * src_h) / dst_h;
        if (sy >= src_h) sy = src_h - 1;
        const uint8_t* srow = src_bgra + static_cast<size_t>(sy) * src_stride;
        uint8_t* yrow = dst_y + static_cast<size_t>(y) * pitch;

        for (uint32_t x = 0; x < dst_w; ++x) {
            uint32_t sx = (x * src_w) / dst_w;
            if (sx >= src_w) sx = src_w - 1;
            const uint8_t* px = srow + static_cast<size_t>(sx) * 4;
            int b = px[0];
            int g = px[1];
            int r = px[2];
            int yv = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16;
            yrow[x] = ClampByte(yv);
        }
    }

    for (uint32_t y = 0; y < dst_h; y += 2) {
        uint32_t sy0 = (y * src_h) / dst_h;
        uint32_t sy1 = ((y + 1) * src_h) / dst_h;
        if (sy0 >= src_h) sy0 = src_h - 1;
        if (sy1 >= src_h) sy1 = src_h - 1;
        const uint8_t* srow0 = src_bgra + static_cast<size_t>(sy0) * src_stride;
        const uint8_t* srow1 = src_bgra + static_cast<size_t>(sy1) * src_stride;
        uint8_t* uvrow = dst_uv + static_cast<size_t>(y / 2) * pitch;

        for (uint32_t x = 0; x < dst_w; x += 2) {
            uint32_t sx0 = (x * src_w) / dst_w;
            uint32_t sx1 = ((x + 1) * src_w) / dst_w;
            if (sx0 >= src_w) sx0 = src_w - 1;
            if (sx1 >= src_w) sx1 = src_w - 1;

            const uint8_t* p00 = srow0 + static_cast<size_t>(sx0) * 4;
            const uint8_t* p01 = srow0 + static_cast<size_t>(sx1) * 4;
            const uint8_t* p10 = srow1 + static_cast<size_t>(sx0) * 4;
            const uint8_t* p11 = srow1 + static_cast<size_t>(sx1) * 4;

            int b = (static_cast<int>(p00[0]) + p01[0] + p10[0] + p11[0]) >> 2;
            int g = (static_cast<int>(p00[1]) + p01[1] + p10[1] + p11[1]) >> 2;
            int r = (static_cast<int>(p00[2]) + p01[2] + p10[2] + p11[2]) >> 2;

            int u = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
            int v = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
            uvrow[x]     = ClampByte(u);
            uvrow[x + 1] = ClampByte(v);
        }
    }
}

void BgraToYuy2Scaled(
    const uint8_t* src_bgra,
    uint32_t src_w,
    uint32_t src_h,
    uint32_t src_stride,
    uint8_t* dst_yuy2,
    uint32_t dst_w,
    uint32_t dst_h,
    int32_t dst_stride_in = 0) {
    int32_t pitch = (dst_stride_in != 0) ? dst_stride_in : static_cast<int32_t>(dst_w * 2);
    uint32_t pairs = dst_w / 2;
    for (uint32_t y = 0; y < dst_h; ++y) {
        uint32_t sy = (src_h == dst_h) ? y : ((y * src_h) / dst_h);
        if (sy >= src_h) sy = src_h - 1;
        const uint8_t* srow = src_bgra + static_cast<size_t>(sy) * src_stride;
        uint8_t* drow = dst_yuy2 + static_cast<ptrdiff_t>(y) * pitch;

        if (src_w == dst_w) {
            const uint8_t* px = srow;
            uint8_t* dp = drow;
            for (uint32_t p = 0; p < pairs; ++p, px += 8, dp += 4) {
                int b0 = px[0], g0 = px[1], r0 = px[2];
                int b1 = px[4], g1 = px[5], r1 = px[6];
                int y0 = ((66 * r0 + 129 * g0 + 25 * b0 + 128) >> 8) + 16;
                int y1 = ((66 * r1 + 129 * g1 + 25 * b1 + 128) >> 8) + 16;
                int r  = (r0 + r1) >> 1;
                int g  = (g0 + g1) >> 1;
                int b  = (b0 + b1) >> 1;
                int u  = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
                int v  = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
                dp[0] = ClampByte(y0);
                dp[1] = ClampByte(u);
                dp[2] = ClampByte(y1);
                dp[3] = ClampByte(v);
            }
        } else {
            uint8_t* dp = drow;
            for (uint32_t p = 0; p < pairs; ++p, dp += 4) {
                uint32_t sx0 = ((p * 2) * src_w) / dst_w;
                uint32_t sx1 = ((p * 2 + 1) * src_w) / dst_w;
                if (sx0 >= src_w) sx0 = src_w - 1;
                if (sx1 >= src_w) sx1 = src_w - 1;
                const uint8_t* p0 = srow + static_cast<size_t>(sx0) * 4;
                const uint8_t* p1 = srow + static_cast<size_t>(sx1) * 4;
                int b0 = p0[0], g0 = p0[1], r0 = p0[2];
                int b1 = p1[0], g1 = p1[1], r1 = p1[2];
                int y0 = ((66 * r0 + 129 * g0 + 25 * b0 + 128) >> 8) + 16;
                int y1 = ((66 * r1 + 129 * g1 + 25 * b1 + 128) >> 8) + 16;
                int r  = (r0 + r1) >> 1;
                int g  = (g0 + g1) >> 1;
                int b  = (b0 + b1) >> 1;
                int u  = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
                int v  = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
                dp[0] = ClampByte(y0);
                dp[1] = ClampByte(u);
                dp[2] = ClampByte(y1);
                dp[3] = ClampByte(v);
            }
        }
    }
}

void BgraToRgb32Scaled(
    const uint8_t* src_bgra,
    uint32_t src_w,
    uint32_t src_h,
    uint32_t src_stride,
    uint8_t* dst_rgb32,
    uint32_t dst_w,
    uint32_t dst_h,
    int32_t dst_stride_in = 0) {
    int32_t pitch = (dst_stride_in != 0) ? dst_stride_in : static_cast<int32_t>(dst_w * 4);
    if (src_w == dst_w && src_h == dst_h && src_stride == dst_w * 4 && pitch == static_cast<int32_t>(dst_w * 4)) {
        std::memcpy(dst_rgb32, src_bgra, static_cast<size_t>(dst_w) * dst_h * 4);
        return;
    }

    for (uint32_t y = 0; y < dst_h; ++y) {
        uint32_t sy = (y * src_h) / dst_h;
        if (sy >= src_h) sy = src_h - 1;
        const uint8_t* srow = src_bgra + static_cast<size_t>(sy) * src_stride;
        uint8_t* drow = dst_rgb32 + static_cast<ptrdiff_t>(y) * pitch;
        for (uint32_t x = 0; x < dst_w; ++x) {
            uint32_t sx = (x * src_w) / dst_w;
            if (sx >= src_w) sx = src_w - 1;
            const uint8_t* sp = srow + static_cast<size_t>(sx) * 4;
            uint8_t* dp = drow + static_cast<size_t>(x) * 4;
            dp[0] = sp[0];
            dp[1] = sp[1];
            dp[2] = sp[2];
            dp[3] = 255;
        }
    }
}

void RenderStandbyBgraFrame(std::vector<uint8_t>& bgra, uint32_t w, uint32_t h, uint64_t tick_idx) {
    bgra.resize(static_cast<size_t>(w) * h * 4);
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* row = bgra.data() + static_cast<size_t>(y) * w * 4;
        bool grid_y = ((y % 40) == 0);
        for (uint32_t x = 0; x < w; ++x) {
            bool grid_x = ((x % 40) == 0);
            uint8_t* p = row + static_cast<size_t>(x) * 4;
            if (grid_x || grid_y) {
                p[0] = 0x16; p[1] = 0x26; p[2] = 0x1A; p[3] = 0xFF;
            } else {
                p[0] = 0x0C; p[1] = 0x12; p[2] = 0x0E; p[3] = 0xFF;
            }
        }
    }

    // Subtle animated emerald status bar across middle band while waiting for Client webcam stream
    uint32_t cy = h / 2;
    uint32_t bar_w = std::min<uint32_t>(w / 3, 200);
    uint32_t travel = (w > bar_w + 40) ? (w - bar_w - 40) : 1;
    uint32_t bx = 20 + static_cast<uint32_t>((tick_idx * 4) % travel);
    for (uint32_t y = (cy > 2 ? cy - 2 : 0); y <= std::min(h - 1, cy + 2); ++y) {
        uint8_t* row = bgra.data() + static_cast<size_t>(y) * w * 4;
        for (uint32_t x = bx; x < std::min(w, bx + bar_w); ++x) {
            uint8_t* p = row + static_cast<size_t>(x) * 4;
            p[0] = 0x5E; p[1] = 0xE6; p[2] = 0x22; p[3] = 0xFF;
        }
    }
}

class OmniVCamMediaStream final : public IMFMediaStream2, public IMFGetService, public IKsControl, public IMFSampleAllocatorControl {
public:
    OmniVCamMediaStream(IMFMediaSource* parent_source, IMFStreamDescriptor* sd)
        : parent_source_(parent_source), sd_(sd) {
        ModuleAddRef();
        MFCreateEventQueue(&event_queue_);
    }

    ~OmniVCamMediaStream() {
        Shutdown();
        ModuleRelease();
    }

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IMFMediaEventGenerator ||
            riid == IID_IMFMediaStream || riid == __uuidof(IMFMediaStream2)) {
            *ppv = static_cast<IMFMediaStream2*>(this);
        } else if (riid == IID_IMFGetService) {
            *ppv = static_cast<IMFGetService*>(this);
        } else if (riid == __uuidof(IKsControl)) {
            *ppv = static_cast<IKsControl*>(this);
        } else if (riid == __uuidof(IMFSampleAllocatorControl)) {
            *ppv = static_cast<IMFSampleAllocatorControl*>(this);
        } else {
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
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

    // IMFMediaEventGenerator
    STDMETHODIMP GetEvent(DWORD dwFlags, IMFMediaEvent** ppEvent) override {
        ComPtr<IMFMediaEventQueue> eq;
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (is_shutdown_ || !event_queue_) return MF_E_SHUTDOWN;
            eq = event_queue_;
        }
        return eq->GetEvent(dwFlags, ppEvent);
    }

    STDMETHODIMP BeginGetEvent(IMFAsyncCallback* pCallback, IUnknown* punkState) override {
        ComPtr<IMFMediaEventQueue> eq;
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (is_shutdown_ || !event_queue_) return MF_E_SHUTDOWN;
            eq = event_queue_;
        }
        return eq->BeginGetEvent(pCallback, punkState);
    }

    STDMETHODIMP EndGetEvent(IMFAsyncResult* pResult, IMFMediaEvent** ppEvent) override {
        ComPtr<IMFMediaEventQueue> eq;
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (is_shutdown_ || !event_queue_) return MF_E_SHUTDOWN;
            eq = event_queue_;
        }
        return eq->EndGetEvent(pResult, ppEvent);
    }

    STDMETHODIMP QueueEvent(MediaEventType met, REFGUID guidExtendedType, HRESULT hrStatus, const PROPVARIANT* pvValue) override {
        ComPtr<IMFMediaEventQueue> eq;
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (is_shutdown_ || !event_queue_) return MF_E_SHUTDOWN;
            eq = event_queue_;
        }
        return eq->QueueEventParamVar(met, guidExtendedType, hrStatus, pvValue);
    }

    // IMFMediaStream
    STDMETHODIMP GetMediaSource(IMFMediaSource** ppMediaSource) override {
        if (!ppMediaSource) return E_POINTER;
        std::lock_guard<std::mutex> lk(state_mutex_);
        if (is_shutdown_ || !parent_source_) return MF_E_SHUTDOWN;
        *ppMediaSource = parent_source_;
        (*ppMediaSource)->AddRef();
        return S_OK;
    }

    STDMETHODIMP GetStreamDescriptor(IMFStreamDescriptor** ppStreamDescriptor) override {
        if (!ppStreamDescriptor) return E_POINTER;
        std::lock_guard<std::mutex> lk(state_mutex_);
        if (is_shutdown_ || !sd_) return MF_E_SHUTDOWN;
        *ppStreamDescriptor = sd_.Get();
        (*ppStreamDescriptor)->AddRef();
        return S_OK;
    }

    STDMETHODIMP RequestSample(IUnknown* pToken) override {
        std::lock_guard<std::mutex> lk(state_mutex_);
        if (is_shutdown_) return MF_E_SHUTDOWN;
        if (!is_active_ && stream_state_ != MF_STREAM_STATE_PAUSED) {
            return MF_E_MEDIA_SOURCE_WRONGSTATE;
        }

        ComPtr<IUnknown> tok(pToken);
        token_queue_.push_back(std::move(tok));
        cv_.notify_one();
        return S_OK;
    }

    // IMFMediaStream2
    STDMETHODIMP SetStreamState(MF_STREAM_STATE value) override {
        VCamLog("Stream::SetStreamState(%d)", static_cast<int>(value));
        if (value == MF_STREAM_STATE_STOPPED) {
            return Stop();
        }
        if (value == MF_STREAM_STATE_PAUSED) {
            ComPtr<IMFMediaEventQueue> eq;
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                if (is_shutdown_) return MF_E_SHUTDOWN;
                stream_state_ = MF_STREAM_STATE_PAUSED;
                is_paused_ = true;
                eq = event_queue_;
            }
            cv_.notify_all();
            return eq ? eq->QueueEventParamVar(MEStreamPaused, GUID_NULL, S_OK, nullptr) : S_OK;
        }
        if (value == MF_STREAM_STATE_RUNNING) {
            UINT32 w = 1280, h = 720;
            GUID sub = MFVideoFormat_NV12;
            bool need_start = false;
            ComPtr<IMFMediaEventQueue> eq;
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                if (is_shutdown_) return MF_E_SHUTDOWN;
                if (is_active_ && is_paused_) {
                    is_paused_ = false;
                    stream_state_ = MF_STREAM_STATE_RUNNING;
                    SetConsumerActiveLocked(true);
                    eq = event_queue_;
                } else if (!is_active_) {
                    need_start = true;
                    ReadCurrentFormatLocked(w, h, sub);
                } else {
                    stream_state_ = MF_STREAM_STATE_RUNNING;
                    return S_OK;
                }
            }
            if (need_start) {
                return Start(nullptr, w, h, sub);
            }
            cv_.notify_all();
            if (eq) {
                PROPVARIANT var;
                PropVariantInit(&var);
                var.vt = VT_I8;
                var.hVal.QuadPart = MFGetSystemTime();
                eq->QueueEventParamVar(MEStreamStarted, GUID_NULL, S_OK, &var);
                PropVariantClear(&var);
            }
            return S_OK;
        }
        return E_INVALIDARG;
    }

    STDMETHODIMP GetStreamState(MF_STREAM_STATE* value) override {
        if (!value) return E_POINTER;
        std::lock_guard<std::mutex> lk(state_mutex_);
        if (is_shutdown_) return MF_E_SHUTDOWN;
        *value = stream_state_;
        return S_OK;
    }

    // IMFGetService
    STDMETHODIMP GetService(REFGUID /*guidService*/, REFIID riid, LPVOID* ppvObject) override {
        if (!ppvObject) return E_POINTER;
        *ppvObject = nullptr;
        return QueryInterface(riid, ppvObject);
    }

    // IKsControl
    STDMETHODIMP KsProperty(PKSPROPERTY /*Property*/, ULONG /*PropertyLength*/, LPVOID /*PropertyData*/,
                            ULONG /*DataLength*/, ULONG* BytesReturned) override {
        if (BytesReturned) *BytesReturned = 0;
        return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }

    STDMETHODIMP KsMethod(PKSMETHOD /*Method*/, ULONG /*MethodLength*/, LPVOID /*MethodData*/,
                          ULONG /*DataLength*/, ULONG* BytesReturned) override {
        if (BytesReturned) *BytesReturned = 0;
        return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }

    STDMETHODIMP KsEvent(PKSEVENT /*Event*/, ULONG /*EventLength*/, LPVOID /*EventData*/,
                         ULONG /*DataLength*/, ULONG* BytesReturned) override {
        if (BytesReturned) *BytesReturned = 0;
        return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }

    // IMFSampleAllocatorControl
    STDMETHODIMP SetDefaultAllocator(DWORD dwOutputStreamID, IUnknown* pAllocator) override {
        if (dwOutputStreamID != 0) return MF_E_INVALIDSTREAMNUMBER;
        std::lock_guard<std::mutex> lk(state_mutex_);
        if (is_shutdown_) return MF_E_SHUTDOWN;
        allocator_ex_.Reset();
        allocator_.Reset();
        if (pAllocator) {
            if (FAILED(pAllocator->QueryInterface(__uuidof(IMFVideoSampleAllocatorEx),
                                                  reinterpret_cast<void**>(allocator_ex_.GetAddressOf())))) {
                pAllocator->QueryInterface(__uuidof(IMFVideoSampleAllocator),
                                           reinterpret_cast<void**>(allocator_.GetAddressOf()));
            }
        }
        VCamLog("Stream::SetDefaultAllocator(p=%p, ex=%d, base=%d)",
                pAllocator, allocator_ex_ ? 1 : 0, allocator_ ? 1 : 0);
        return S_OK;
    }

    STDMETHODIMP GetAllocatorUsage(DWORD dwOutputStreamID, DWORD* pdwInputStreamID, MFSampleAllocatorUsage* peUsage) override {
        if (dwOutputStreamID != 0) return MF_E_INVALIDSTREAMNUMBER;
        if (!pdwInputStreamID || !peUsage) return E_POINTER;
        *pdwInputStreamID = 0;
        *peUsage = MFSampleAllocatorUsage_UsesProvidedAllocator;
        return S_OK;
    }

    HRESULT UpdateOutputFormat(UINT32 out_w, UINT32 out_h, const GUID& out_subtype, IMFMediaType* notify_mt = nullptr) {
        ComPtr<IMFMediaEventQueue> eq;
        bool was_active = false;
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (is_shutdown_) return MF_E_SHUTDOWN;
            out_w_ = (out_w >= 160 && out_w <= omni::common::kOmniVCamMaxWidth) ? out_w : 1280;
            out_h_ = (out_h >= 120 && out_h <= 1200) ? out_h : 720;
            out_subtype_ = IsSupportedVCamSubtype(out_subtype) ? out_subtype : MFVideoFormat_NV12;
            was_active = is_active_;
            eq = event_queue_;
            VCamLog("Stream::UpdateOutputFormat(%ux%u subtype=%s active=%d)",
                    out_w_, out_h_, SubtypeToName(out_subtype_), was_active ? 1 : 0);
        }
        if (was_active && eq && notify_mt) {
            eq->QueueEventParamUnk(MEStreamFormatChanged, GUID_NULL, S_OK, notify_mt);
        }
        return S_OK;
    }

    HRESULT Start(const PROPVARIANT* pvarStartPosition, UINT32 out_w, UINT32 out_h, const GUID& out_subtype) {
        StopWorker();
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (is_shutdown_) return MF_E_SHUTDOWN;
            out_w_ = (out_w >= 160 && out_w <= omni::common::kOmniVCamMaxWidth) ? out_w : 1280;
            out_h_ = (out_h >= 120 && out_h <= 1200) ? out_h : 720;
            out_subtype_ = IsSupportedVCamSubtype(out_subtype) ? out_subtype : MFVideoFormat_NV12;
            is_active_ = true;
            is_paused_ = false;
            stream_state_ = MF_STREAM_STATE_RUNNING;
            stop_worker_ = false;
            last_delivered_fid_ = 0;
            logged_first_sample_ = false;
            token_queue_.clear();
            SetConsumerActiveLocked(true);
            VCamLog("Stream::Start(req=%ux%u actual=%ux%u subtype=%s)",
                    out_w, out_h, out_w_, out_h_, SubtypeToName(out_subtype_));
        }
        PROPVARIANT var;
        PropVariantInit(&var);
        if (pvarStartPosition && pvarStartPosition->vt != VT_EMPTY) {
            PropVariantCopy(&var, pvarStartPosition);
        } else {
            var.vt = VT_I8;
            var.hVal.QuadPart = MFGetSystemTime();
        }
        ComPtr<IMFMediaEventQueue> eq;
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            eq = event_queue_;
        }
        if (eq) {
            eq->QueueEventParamVar(MEStreamStarted, GUID_NULL, S_OK, &var);
        }
        PropVariantClear(&var);

        worker_thread_ = std::thread([this]() { WorkerLoop(); });
        return S_OK;
    }

    HRESULT Stop() {
        StopWorker();
        ComPtr<IMFMediaEventQueue> eq;
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (is_shutdown_) return MF_E_SHUTDOWN;
            is_active_ = false;
            is_paused_ = false;
            stream_state_ = MF_STREAM_STATE_STOPPED;
            token_queue_.clear();
            SetConsumerActiveLocked(false);
            eq = event_queue_;
        }
        VCamLog("Stream::Stop()");
        return eq ? eq->QueueEventParamVar(MEStreamStopped, GUID_NULL, S_OK, nullptr) : S_OK;
    }

    void Shutdown() {
        StopWorker();
        ComPtr<IMFMediaEventQueue> eq;
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            if (is_shutdown_) return;
            is_shutdown_ = true;
            is_active_ = false;
            is_paused_ = false;
            stream_state_ = MF_STREAM_STATE_STOPPED;
            token_queue_.clear();
            SetConsumerActiveLocked(false);
            UnmapSharedMem();
            eq = event_queue_;
            event_queue_.Reset();
            sd_.Reset();
            parent_source_ = nullptr;
        }
        if (eq) {
            eq->Shutdown();
        }
    }

private:
    void ReadCurrentFormatLocked(UINT32& w, UINT32& h, GUID& sub) {
        w = out_w_;
        h = out_h_;
        sub = out_subtype_;
        if (!sd_) return;
        ComPtr<IMFMediaTypeHandler> handler;
        ComPtr<IMFMediaType> cur_mt;
        if (SUCCEEDED(sd_->GetMediaTypeHandler(&handler)) && handler &&
            SUCCEEDED(handler->GetCurrentMediaType(&cur_mt)) && cur_mt) {
            UINT32 mw = 0, mh = 0;
            GUID msub = GUID_NULL;
            if (SUCCEEDED(MFGetAttributeSize(cur_mt.Get(), MF_MT_FRAME_SIZE, &mw, &mh)) && mw >= 160 && mh >= 120) {
                w = mw;
                h = mh;
            }
            if (SUCCEEDED(cur_mt->GetGUID(MF_MT_SUBTYPE, &msub)) && IsSupportedVCamSubtype(msub)) {
                sub = msub;
            }
        }
    }
    void StopWorker() {
        {
            std::lock_guard<std::mutex> lk(state_mutex_);
            stop_worker_ = true;
        }
        cv_.notify_all();
        if (worker_thread_.joinable()) {
            worker_thread_.join();
        }
    }

    void SetConsumerActiveLocked(bool active) {
        if (active) {
            EnsureSharedMemMapped();
            if (shm_view_rw_ && !counted_as_consumer_) {
                InterlockedIncrement(reinterpret_cast<volatile LONG*>(&shm_view_rw_->consumer_count));
                shm_view_rw_->consumer_tick_ms = GetTickCount64();
                counted_as_consumer_ = true;
            } else if (shm_view_rw_) {
                shm_view_rw_->consumer_tick_ms = GetTickCount64();
            }
        } else {
            if (shm_view_rw_ && counted_as_consumer_) {
                LONG prev = static_cast<LONG>(shm_view_rw_->consumer_count);
                if (prev > 0) {
                    InterlockedDecrement(reinterpret_cast<volatile LONG*>(&shm_view_rw_->consumer_count));
                }
            }
            counted_as_consumer_ = false;
        }
    }

    void EnsureSharedMemMapped() {
        auto now = std::chrono::steady_clock::now();
        if (shm_view_) {
            if (shm_view_->magic == omni::common::kOmniVCamShmMagic) {
                return;
            }
            UnmapSharedMem();
        }
        if (last_shm_probe_.time_since_epoch().count() != 0 &&
            std::chrono::duration_cast<std::chrono::milliseconds>(now - last_shm_probe_).count() < 400) {
            return;
        }
        last_shm_probe_ = now;

        HANDLE hFile = INVALID_HANDLE_VALUE;
        bool writable = false;
        HANDLE hMap = omni::common::OpenSharedWebcamMappingForReadWrite(&hFile, &writable);
        if (hMap) {
            DWORD access = writable ? FILE_MAP_ALL_ACCESS : FILE_MAP_READ;
            void* ptr = MapViewOfFile(hMap, access, 0, 0, sizeof(omni::common::SharedWebcamFrameBuffer));
            if (!ptr && writable) {
                writable = false;
                ptr = MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, sizeof(omni::common::SharedWebcamFrameBuffer));
            }
            if (ptr) {
                shm_backing_file_ = hFile;
                shm_map_ = hMap;
                shm_view_ = static_cast<const omni::common::SharedWebcamFrameBuffer*>(ptr);
                shm_view_rw_ = writable ? static_cast<omni::common::SharedWebcamFrameBuffer*>(ptr) : nullptr;
                return;
            }
            CloseHandle(hMap);
        }
        if (hFile != INVALID_HANDLE_VALUE) {
            CloseHandle(hFile);
        }
    }

    void UnmapSharedMem() {
        if (shm_view_) {
            UnmapViewOfFile(shm_view_);
            shm_view_ = nullptr;
            shm_view_rw_ = nullptr;
        }
        if (shm_map_) {
            CloseHandle(shm_map_);
            shm_map_ = nullptr;
        }
        if (shm_backing_file_ != INVALID_HANDLE_VALUE) {
            CloseHandle(shm_backing_file_);
            shm_backing_file_ = INVALID_HANDLE_VALUE;
        }
    }

    void WorkerLoop() {
        HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        auto next_due = std::chrono::steady_clock::now();
        std::vector<uint8_t> scratch_src;
        std::vector<uint8_t> standby_bgra;
        uint64_t standby_tick = 0;

        while (true) {
            ComPtr<IUnknown> token;
            UINT32 w = 640, h = 480;
            GUID subtype = MFVideoFormat_NV12;
            {
                std::unique_lock<std::mutex> lk(state_mutex_);
                cv_.wait(lk, [&]() {
                    return stop_worker_ || is_shutdown_ || (!is_paused_ && !token_queue_.empty());
                });
                if (stop_worker_ || is_shutdown_) break;
                token = std::move(token_queue_.front());
                token_queue_.pop_front();
                w = out_w_;
                h = out_h_;
                subtype = out_subtype_;
            }

            // Pace at ~30 FPS (or slightly faster when a brand-new live remote frame arrives)
            auto now = std::chrono::steady_clock::now();
            if (now < next_due) {
                std::unique_lock<std::mutex> lk(state_mutex_);
                cv_.wait_until(lk, next_due, [&]() { return stop_worker_ || is_shutdown_; });
                if (stop_worker_ || is_shutdown_) break;
            }
            next_due = std::chrono::steady_clock::now() + std::chrono::milliseconds(33);

            EnsureSharedMemMapped();
            if (shm_view_rw_ && counted_as_consumer_) {
                shm_view_rw_->consumer_tick_ms = GetTickCount64();
            }

            bool have_live = false;
            uint32_t src_w = 0, src_h = 0, src_stride = 0;
            if (shm_view_ && shm_view_->magic == omni::common::kOmniVCamShmMagic) {
                for (int attempt = 0; attempt < 2 && !have_live; ++attempt) {
                    uint64_t fid1 = shm_view_->frame_id;
                    uint32_t active = shm_view_->active;
                    uint64_t tick_ms = shm_view_->host_tick_ms;
                    uint64_t now_tick_ms = GetTickCount64();
                    bool recent = (active != 0) && (tick_ms > 0) && (now_tick_ms >= tick_ms) && ((now_tick_ms - tick_ms) <= 3000);
                    uint32_t sw = shm_view_->width;
                    uint32_t sh = shm_view_->height;
                    uint32_t ss = shm_view_->stride;
                    if (recent && fid1 > 0 && sw >= 64 && sh >= 64 &&
                        sw <= omni::common::kOmniVCamMaxWidth && sh <= omni::common::kOmniVCamMaxHeight &&
                        ss >= sw * 4 && static_cast<size_t>(ss) * sh <= sizeof(shm_view_->pixels)) {
                        size_t copy_bytes = static_cast<size_t>(ss) * sh;
                        scratch_src.resize(copy_bytes);
                        std::memcpy(scratch_src.data(), shm_view_->pixels, copy_bytes);
                        uint64_t fid2 = shm_view_->frame_id;
                        if (fid1 == fid2) {
                            src_w = sw;
                            src_h = sh;
                            src_stride = ss;
                            have_live = true;
                            last_delivered_fid_ = fid2;
                        }
                    } else {
                        break;
                    }
                }
            }

            if (!have_live) {
                standby_tick++;
                RenderStandbyBgraFrame(standby_bgra, w, h, standby_tick);
                src_w = w;
                src_h = h;
                src_stride = w * 4;
            }

            const uint8_t* src_ptr = have_live ? scratch_src.data() : standby_bgra.data();
            DWORD dst_len = CalcFrameBytes(subtype, w, h);
            LONG min_pitch = CalcMinPitch(subtype, w);

            auto write_converted = [&](uint8_t* dst, int32_t pitch) {
                if (subtype == MFVideoFormat_NV12) {
                    BgraToNv12Scaled(src_ptr, src_w, src_h, src_stride, dst, w, h, pitch);
                } else if (subtype == MFVideoFormat_YUY2) {
                    BgraToYuy2Scaled(src_ptr, src_w, src_h, src_stride, dst, w, h, pitch);
                } else {
                    BgraToRgb32Scaled(src_ptr, src_w, src_h, src_stride, dst, w, h, pitch);
                }
            };

            auto sync_2d_current_length = [&](IMFMediaBuffer* buf, LONG abs_pitch) {
                DWORD max_len = 0;
                if (SUCCEEDED(buf->GetMaxLength(&max_len)) && max_len > 0) {
                    DWORD target_len = (subtype == MFVideoFormat_NV12)
                        ? static_cast<DWORD>((static_cast<size_t>(abs_pitch) * h * 3) / 2)
                        : static_cast<DWORD>(static_cast<size_t>(abs_pitch) * h);
                    if (target_len > max_len) target_len = std::min(dst_len, max_len);
                    buf->SetCurrentLength(target_len);
                }
            };

            ComPtr<IMFSample> sample;
            ComPtr<IMFMediaBuffer> buffer;
            {
                ComPtr<IMFVideoSampleAllocatorEx> alloc_ex;
                ComPtr<IMFVideoSampleAllocator> alloc_base;
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    alloc_ex = allocator_ex_;
                    alloc_base = allocator_;
                }
                if (alloc_ex) {
                    alloc_ex->AllocateSample(&sample);
                } else if (alloc_base) {
                    alloc_base->AllocateSample(&sample);
                }
            }

            bool filled = false;
            if (sample && SUCCEEDED(sample->GetBufferByIndex(0, &buffer)) && buffer) {
                ComPtr<IMF2DBuffer2> buf2d2;
                ComPtr<IMF2DBuffer> buf2d;
                if (SUCCEEDED(buffer.As(&buf2d2)) && buf2d2) {
                    BYTE* scan0 = nullptr;
                    LONG pitch = 0;
                    BYTE* buf_start = nullptr;
                    DWORD buf_len = 0;
                    if (SUCCEEDED(buf2d2->Lock2DSize(MF2DBuffer_LockFlags_Write, &scan0, &pitch, &buf_start, &buf_len))) {
                        LONG abs_pitch = (pitch < 0) ? -pitch : pitch;
                        bool pitch_ok = (subtype == MFVideoFormat_NV12)
                            ? (pitch >= min_pitch)
                            : (abs_pitch >= min_pitch);
                        size_t needed_bytes = (subtype == MFVideoFormat_NV12)
                            ? ((static_cast<size_t>(abs_pitch) * h * 3) / 2)
                            : (static_cast<size_t>(abs_pitch) * h);
                        if (scan0 && pitch_ok && static_cast<size_t>(buf_len) >= needed_bytes) {
                            write_converted(scan0, pitch);
                            buf2d2->Unlock2D();
                            sync_2d_current_length(buffer.Get(), abs_pitch);
                            filled = true;
                        } else {
                            buf2d2->Unlock2D();
                        }
                    }
                } else if (SUCCEEDED(buffer.As(&buf2d)) && buf2d) {
                    BYTE* scan0 = nullptr;
                    LONG pitch = 0;
                    if (SUCCEEDED(buf2d->Lock2D(&scan0, &pitch))) {
                        LONG abs_pitch = (pitch < 0) ? -pitch : pitch;
                        bool pitch_ok = (subtype == MFVideoFormat_NV12)
                            ? (pitch >= min_pitch)
                            : (abs_pitch >= min_pitch);
                        if (scan0 && pitch_ok) {
                            write_converted(scan0, pitch);
                            buf2d->Unlock2D();
                            sync_2d_current_length(buffer.Get(), abs_pitch);
                            filled = true;
                        } else {
                            buf2d->Unlock2D();
                        }
                    }
                }
                if (!filled) {
                    BYTE* dst_ptr = nullptr;
                    DWORD max_len = 0;
                    if (SUCCEEDED(buffer->Lock(&dst_ptr, &max_len, nullptr))) {
                        if (dst_ptr && max_len >= dst_len) {
                            write_converted(dst_ptr, 0);
                            buffer->Unlock();
                            buffer->SetCurrentLength(dst_len);
                            filled = true;
                        } else {
                            buffer->Unlock();
                        }
                    }
                }
            }

            if (!filled) {
                sample.Reset();
                buffer.Reset();
                if (SUCCEEDED(MFCreateSample(&sample)) && SUCCEEDED(MFCreateMemoryBuffer(dst_len, &buffer))) {
                    BYTE* dst_ptr = nullptr;
                    DWORD max_len = 0;
                    if (SUCCEEDED(buffer->Lock(&dst_ptr, &max_len, nullptr))) {
                        if (dst_ptr && max_len >= dst_len) {
                            write_converted(dst_ptr, 0);
                            buffer->Unlock();
                            buffer->SetCurrentLength(dst_len);
                            sample->AddBuffer(buffer.Get());
                            filled = true;
                        } else {
                            buffer->Unlock();
                        }
                    }
                }
            }

            if (filled && sample) {
                sample->SetSampleTime(MFGetSystemTime());
                sample->SetSampleDuration(333333);
                sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
                if (token) {
                    sample->SetUnknown(MFSampleExtension_Token, token.Get());
                }

                ComPtr<IMFMediaEventQueue> eq;
                {
                    std::lock_guard<std::mutex> lk(state_mutex_);
                    if (!stop_worker_ && !is_shutdown_ && is_active_ && event_queue_) {
                        eq = event_queue_;
                    }
                }
                if (eq) {
                    HRESULT hq = eq->QueueEventParamUnk(MEMediaSample, GUID_NULL, S_OK, sample.Get());
                    if (standby_tick == 1 || (have_live && !logged_first_sample_)) {
                        logged_first_sample_ = true;
                        VCamLog("WorkerLoop delivered sample (have_live=%d, %ux%u, sub=%s, hq=0x%08lX)",
                                have_live ? 1 : 0, w, h, SubtypeToName(subtype), static_cast<unsigned long>(hq));
                    }
                }
            }
        }

        if (SUCCEEDED(hr_co)) {
            CoUninitialize();
        }
    }

    std::atomic<LONG> ref_count_{1};
    std::mutex state_mutex_;
    std::condition_variable cv_;
    IMFMediaSource* parent_source_ = nullptr;
    ComPtr<IMFStreamDescriptor> sd_;
    ComPtr<IMFMediaEventQueue> event_queue_;
    std::deque<ComPtr<IUnknown>> token_queue_;
    std::thread worker_thread_;
    bool is_shutdown_ = false;
    bool is_active_ = false;
    bool is_paused_ = false;
    bool stop_worker_ = false;
    MF_STREAM_STATE stream_state_ = MF_STREAM_STATE_STOPPED;
    UINT32 out_w_ = 1280;
    UINT32 out_h_ = 720;
    GUID out_subtype_ = MFVideoFormat_NV12;

    HANDLE shm_backing_file_ = INVALID_HANDLE_VALUE;
    HANDLE shm_map_ = nullptr;
    const omni::common::SharedWebcamFrameBuffer* shm_view_ = nullptr;
    omni::common::SharedWebcamFrameBuffer* shm_view_rw_ = nullptr;
    ComPtr<IMFVideoSampleAllocatorEx> allocator_ex_;
    ComPtr<IMFVideoSampleAllocator> allocator_;
    bool counted_as_consumer_ = false;
    bool logged_first_sample_ = false;
    std::chrono::steady_clock::time_point last_shm_probe_{};
    uint64_t last_delivered_fid_ = 0;
};

class OmniVCamMediaSource final : public IMFMediaSource2, public IMFGetService, public IKsControl, public IMFSampleAllocatorControl {
public:
    static HRESULT CreateInstance(REFIID riid, void** ppv, IMFAttributes* shared_source_attrs = nullptr) {
        if (!ppv) return E_POINTER;
        auto* src = new OmniVCamMediaSource();
        HRESULT hr = src->Initialize(shared_source_attrs);
        if (SUCCEEDED(hr)) {
            hr = src->QueryInterface(riid, ppv);
        }
        src->Release();
        return hr;
    }

    static HRESULT CreateInstanceRaw(OmniVCamMediaSource** out_src, IMFAttributes* shared_source_attrs = nullptr) {
        if (!out_src) return E_POINTER;
        *out_src = nullptr;
        auto* src = new OmniVCamMediaSource();
        HRESULT hr = src->Initialize(shared_source_attrs);
        if (FAILED(hr)) {
            src->Release();
            return hr;
        }
        *out_src = src;
        return S_OK;
    }

    bool IsShutdown() {
        std::lock_guard<std::mutex> lk(mutex_);
        return is_shutdown_;
    }

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IMFMediaEventGenerator ||
            riid == IID_IMFMediaSource || riid == IID_IMFMediaSourceEx ||
            riid == __uuidof(IMFMediaSource2)) {
            *ppv = static_cast<IMFMediaSource2*>(this);
        } else if (riid == IID_IMFGetService) {
            *ppv = static_cast<IMFGetService*>(this);
        } else if (riid == __uuidof(IKsControl)) {
            *ppv = static_cast<IKsControl*>(this);
        } else if (riid == __uuidof(IMFSampleAllocatorControl)) {
            *ppv = static_cast<IMFSampleAllocatorControl*>(this);
        } else {
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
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

    // IMFMediaEventGenerator
    STDMETHODIMP GetEvent(DWORD dwFlags, IMFMediaEvent** ppEvent) override {
        ComPtr<IMFMediaEventQueue> eq;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (is_shutdown_ || !event_queue_) return MF_E_SHUTDOWN;
            eq = event_queue_;
        }
        return eq->GetEvent(dwFlags, ppEvent);
    }

    STDMETHODIMP BeginGetEvent(IMFAsyncCallback* pCallback, IUnknown* punkState) override {
        ComPtr<IMFMediaEventQueue> eq;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (is_shutdown_ || !event_queue_) return MF_E_SHUTDOWN;
            eq = event_queue_;
        }
        return eq->BeginGetEvent(pCallback, punkState);
    }

    STDMETHODIMP EndGetEvent(IMFAsyncResult* pResult, IMFMediaEvent** ppEvent) override {
        ComPtr<IMFMediaEventQueue> eq;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (is_shutdown_ || !event_queue_) return MF_E_SHUTDOWN;
            eq = event_queue_;
        }
        return eq->EndGetEvent(pResult, ppEvent);
    }

    STDMETHODIMP QueueEvent(MediaEventType met, REFGUID guidExtendedType, HRESULT hrStatus, const PROPVARIANT* pvValue) override {
        ComPtr<IMFMediaEventQueue> eq;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (is_shutdown_ || !event_queue_) return MF_E_SHUTDOWN;
            eq = event_queue_;
        }
        return eq->QueueEventParamVar(met, guidExtendedType, hrStatus, pvValue);
    }

    // IMFMediaSource
    STDMETHODIMP GetCharacteristics(DWORD* pdwCharacteristics) override {
        if (!pdwCharacteristics) return E_POINTER;
        std::lock_guard<std::mutex> lk(mutex_);
        if (is_shutdown_) return MF_E_SHUTDOWN;
        *pdwCharacteristics = MFMEDIASOURCE_IS_LIVE;
        return S_OK;
    }

    STDMETHODIMP CreatePresentationDescriptor(IMFPresentationDescriptor** ppPresentationDescriptor) override {
        if (!ppPresentationDescriptor) return E_POINTER;
        std::lock_guard<std::mutex> lk(mutex_);
        if (is_shutdown_ || !pd_) return MF_E_SHUTDOWN;
        return pd_->Clone(ppPresentationDescriptor);
    }

    STDMETHODIMP Start(
        IMFPresentationDescriptor* pPresentationDescriptor,
        const GUID* pguidTimeFormat,
        const PROPVARIANT* pvarStartPosition) override {
        if (!pPresentationDescriptor) return E_INVALIDARG;
        if (pguidTimeFormat && *pguidTimeFormat != GUID_NULL) {
            return MF_E_UNSUPPORTED_TIME_FORMAT;
        }

        ComPtr<OmniVCamMediaStream> stream_copy;
        ComPtr<IMFMediaEventQueue> eq_copy;
        bool emit_new_stream = false;
        bool stream_selected = true;
        UINT32 sel_w = 1280, sel_h = 720;
        GUID sel_subtype = MFVideoFormat_NV12;

        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (is_shutdown_ || !stream_) return MF_E_SHUTDOWN;

            DWORD count = 0;
            pPresentationDescriptor->GetStreamDescriptorCount(&count);
            BOOL selected = FALSE;
            ComPtr<IMFStreamDescriptor> sd;
            if (count > 0 && SUCCEEDED(pPresentationDescriptor->GetStreamDescriptorByIndex(0, &selected, &sd)) && sd) {
                stream_selected = (selected != FALSE);
                ComPtr<IMFMediaTypeHandler> handler;
                ComPtr<IMFMediaType> cur_mt;
                if (SUCCEEDED(sd->GetMediaTypeHandler(&handler)) && SUCCEEDED(handler->GetCurrentMediaType(&cur_mt)) && cur_mt) {
                    MFGetAttributeSize(cur_mt.Get(), MF_MT_FRAME_SIZE, &sel_w, &sel_h);
                    cur_mt->GetGUID(MF_MT_SUBTYPE, &sel_subtype);
                    // Keep internal stream descriptor synced with caller's selected media type
                    if (sd_) {
                        ComPtr<IMFMediaTypeHandler> own_handler;
                        if (SUCCEEDED(sd_->GetMediaTypeHandler(&own_handler)) && own_handler) {
                            own_handler->SetCurrentMediaType(cur_mt.Get());
                        }
                    }
                }
            }

            stream_copy = stream_;
            eq_copy = event_queue_;
            if (stream_selected) {
                emit_new_stream = !started_once_;
                started_once_ = true;
            }
            VCamLog("MediaSource::Start(selected=%d, %ux%u, sub=%s, new_stream=%d)",
                    stream_selected ? 1 : 0, sel_w, sel_h, SubtypeToName(sel_subtype),
                    emit_new_stream ? 1 : 0);
        }

        if (stream_selected) {
            if (eq_copy && stream_copy) {
                MediaEventType met = emit_new_stream ? MENewStream : MEUpdatedStream;
                eq_copy->QueueEventParamUnk(met, GUID_NULL, S_OK, static_cast<IMFMediaStream*>(stream_copy.Get()));
            }

            HRESULT hr = stream_copy->Start(pvarStartPosition, sel_w, sel_h, sel_subtype);
            if (FAILED(hr)) return hr;
        }

        PROPVARIANT var;
        PropVariantInit(&var);
        if (pvarStartPosition && pvarStartPosition->vt != VT_EMPTY) {
            PropVariantCopy(&var, pvarStartPosition);
        } else {
            var.vt = VT_I8;
            var.hVal.QuadPart = MFGetSystemTime();
        }
        eq_copy->QueueEventParamVar(MESourceStarted, GUID_NULL, S_OK, &var);
        PropVariantClear(&var);
        return S_OK;
    }

    STDMETHODIMP Stop() override {
        ComPtr<OmniVCamMediaStream> stream_copy;
        ComPtr<IMFMediaEventQueue> eq_copy;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (is_shutdown_) return MF_E_SHUTDOWN;
            stream_copy = stream_;
            eq_copy = event_queue_;
        }
        if (stream_copy) {
            stream_copy->Stop();
        }
        if (eq_copy) {
            eq_copy->QueueEventParamVar(MESourceStopped, GUID_NULL, S_OK, nullptr);
        }
        return S_OK;
    }

    STDMETHODIMP Pause() override {
        return MF_E_INVALID_STATE_TRANSITION;
    }

    STDMETHODIMP Shutdown() override {
        ComPtr<OmniVCamMediaStream> stream_copy;
        ComPtr<IMFMediaEventQueue> eq_copy;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (is_shutdown_) return S_OK;
            is_shutdown_ = true;
            stream_copy = stream_;
            eq_copy = event_queue_;
            stream_.Reset();
            sd_.Reset();
            pd_.Reset();
            source_attrs_.Reset();
            stream_attrs_.Reset();
            d3d_mgr_.Reset();
        }
        VCamLog("MediaSource::Shutdown()");
        if (stream_copy) {
            stream_copy->Shutdown();
        }
        if (eq_copy) {
            eq_copy->Shutdown();
        }
        return S_OK;
    }

    // IMFMediaSource2
    STDMETHODIMP SetMediaType(DWORD dwStreamID, IMFMediaType* pMediaType) override {
        if (!pMediaType) return E_POINTER;
        if (dwStreamID != 0) return MF_E_INVALIDSTREAMNUMBER;

        GUID major = GUID_NULL, subtype = GUID_NULL;
        UINT32 w = 0, h = 0;
        if (FAILED(pMediaType->GetGUID(MF_MT_MAJOR_TYPE, &major)) || major != MFMediaType_Video ||
            FAILED(pMediaType->GetGUID(MF_MT_SUBTYPE, &subtype)) || !IsSupportedVCamSubtype(subtype) ||
            FAILED(MFGetAttributeSize(pMediaType, MF_MT_FRAME_SIZE, &w, &h)) ||
            w < 160 || w > omni::common::kOmniVCamMaxWidth || h < 120 || h > 1200) {
            VCamLog("MediaSource::SetMediaType rejected (%ux%u sub=%s)", w, h, SubtypeToName(subtype));
            return MF_E_INVALIDMEDIATYPE;
        }

        ComPtr<OmniVCamMediaStream> st;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (is_shutdown_ || !stream_ || !sd_) return MF_E_SHUTDOWN;
            ComPtr<IMFMediaTypeHandler> handler;
            if (SUCCEEDED(sd_->GetMediaTypeHandler(&handler)) && handler) {
                HRESULT hr_set = handler->SetCurrentMediaType(pMediaType);
                if (FAILED(hr_set)) {
                    VCamLog("MediaSource::SetMediaType handler failed hr=0x%08lX (%ux%u sub=%s)",
                            static_cast<unsigned long>(hr_set), w, h, SubtypeToName(subtype));
                    return hr_set;
                }
            }
            st = stream_;
        }
        VCamLog("MediaSource::SetMediaType(%ux%u sub=%s)", w, h, SubtypeToName(subtype));
        return st->UpdateOutputFormat(w, h, subtype, pMediaType);
    }

    // IMFMediaSourceEx
    STDMETHODIMP GetSourceAttributes(IMFAttributes** ppAttributes) override {
        if (!ppAttributes) return E_POINTER;
        std::lock_guard<std::mutex> lk(mutex_);
        if (is_shutdown_ || !source_attrs_) return MF_E_SHUTDOWN;
        *ppAttributes = source_attrs_.Get();
        (*ppAttributes)->AddRef();
        return S_OK;
    }

    STDMETHODIMP GetStreamAttributes(DWORD dwStreamIdentifier, IMFAttributes** ppAttributes) override {
        if (!ppAttributes) return E_POINTER;
        if (dwStreamIdentifier != 0) return MF_E_INVALIDSTREAMNUMBER;
        std::lock_guard<std::mutex> lk(mutex_);
        if (is_shutdown_ || !stream_attrs_) return MF_E_SHUTDOWN;
        *ppAttributes = stream_attrs_.Get();
        (*ppAttributes)->AddRef();
        return S_OK;
    }

    STDMETHODIMP SetD3DManager(IUnknown* pManager) override {
        std::lock_guard<std::mutex> lk(mutex_);
        if (is_shutdown_) return MF_E_SHUTDOWN;
        d3d_mgr_ = pManager;
        VCamLog("MediaSource::SetD3DManager(%p)", pManager);
        return S_OK;
    }

    // IMFGetService
    STDMETHODIMP GetService(REFGUID /*guidService*/, REFIID riid, LPVOID* ppvObject) override {
        if (!ppvObject) return E_POINTER;
        *ppvObject = nullptr;
        return QueryInterface(riid, ppvObject);
    }

    // IMFSampleAllocatorControl
    STDMETHODIMP SetDefaultAllocator(DWORD dwOutputStreamID, IUnknown* pAllocator) override {
        ComPtr<OmniVCamMediaStream> st;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (is_shutdown_ || !stream_) return MF_E_SHUTDOWN;
            st = stream_;
        }
        return st->SetDefaultAllocator(dwOutputStreamID, pAllocator);
    }

    STDMETHODIMP GetAllocatorUsage(DWORD dwOutputStreamID, DWORD* pdwInputStreamID, MFSampleAllocatorUsage* peUsage) override {
        ComPtr<OmniVCamMediaStream> st;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (is_shutdown_ || !stream_) return MF_E_SHUTDOWN;
            st = stream_;
        }
        return st->GetAllocatorUsage(dwOutputStreamID, pdwInputStreamID, peUsage);
    }

    // IKsControl
    STDMETHODIMP KsProperty(PKSPROPERTY /*Property*/, ULONG /*PropertyLength*/, LPVOID /*PropertyData*/,
                            ULONG /*DataLength*/, ULONG* BytesReturned) override {
        if (BytesReturned) *BytesReturned = 0;
        return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }

    STDMETHODIMP KsMethod(PKSMETHOD /*Method*/, ULONG /*MethodLength*/, LPVOID /*MethodData*/,
                          ULONG /*DataLength*/, ULONG* BytesReturned) override {
        if (BytesReturned) *BytesReturned = 0;
        return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }

    STDMETHODIMP KsEvent(PKSEVENT /*Event*/, ULONG /*EventLength*/, LPVOID /*EventData*/,
                         ULONG /*DataLength*/, ULONG* BytesReturned) override {
        if (BytesReturned) *BytesReturned = 0;
        return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }

private:
    OmniVCamMediaSource() { ModuleAddRef(); }
    ~OmniVCamMediaSource() {
        Shutdown();
        ModuleRelease();
    }

    HRESULT Initialize(IMFAttributes* shared_source_attrs = nullptr) {
        HRESULT hr = MFCreateEventQueue(&event_queue_);
        if (FAILED(hr)) return hr;

        if (shared_source_attrs) {
            source_attrs_ = shared_source_attrs;
        } else {
            hr = MFCreateAttributes(&source_attrs_, 4);
            if (FAILED(hr)) return hr;
        }

        hr = MFCreateAttributes(&stream_attrs_, 8);
        if (FAILED(hr)) return hr;
        stream_attrs_->SetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, kPinNameVideoCapture);
        stream_attrs_->SetUINT32(MF_DEVICESTREAM_STREAM_ID, 0);
        stream_attrs_->SetUINT32(MF_DEVICESTREAM_FRAMESERVER_SHARED, 1);
        stream_attrs_->SetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES, 1);
        stream_attrs_->SetUINT32(MF_DEVICESTREAM_MAX_FRAME_BUFFERS, 4);

        static constexpr struct { UINT32 w; UINT32 h; UINT32 fps; } kVCamModes[] = {
            { 1920, 1080, 30 },
            { 1280,  720, 30 },
            { 1600, 1200, 30 },
            { 1280,  960, 30 },
            {  960,  540, 30 },
            {  640,  480, 30 },
            {  640,  360, 30 },
            {  320,  240, 30 },
        };
        constexpr size_t kNumModes = sizeof(kVCamModes) / sizeof(kVCamModes[0]);
        ComPtr<IMFMediaType> types[kNumModes * 3];
        std::vector<IMFMediaType*> raw_types;
        raw_types.reserve(kNumModes * 3);
        for (size_t i = 0; i < kNumModes; ++i) {
            CreateVideoMediaType(MFVideoFormat_NV12,  kVCamModes[i].w, kVCamModes[i].h, kVCamModes[i].fps, &types[i * 3]);
            CreateVideoMediaType(MFVideoFormat_YUY2,  kVCamModes[i].w, kVCamModes[i].h, kVCamModes[i].fps, &types[i * 3 + 1]);
            CreateVideoMediaType(MFVideoFormat_RGB32, kVCamModes[i].w, kVCamModes[i].h, kVCamModes[i].fps, &types[i * 3 + 2]);
            if (types[i * 3])     raw_types.push_back(types[i * 3].Get());
            if (types[i * 3 + 1]) raw_types.push_back(types[i * 3 + 1].Get());
            if (types[i * 3 + 2]) raw_types.push_back(types[i * 3 + 2].Get());
        }

        ComPtr<IMFStreamDescriptor> sd;
        hr = MFCreateStreamDescriptor(0, static_cast<DWORD>(raw_types.size()), raw_types.data(), &sd);
        if (FAILED(hr)) return hr;

        sd->SetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, kPinNameVideoCapture);
        sd->SetUINT32(MF_DEVICESTREAM_STREAM_ID, 0);
        sd->SetUINT32(MF_DEVICESTREAM_FRAMESERVER_SHARED, 1);
        sd->SetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES, 1);
        sd->SetUINT32(MF_DEVICESTREAM_MAX_FRAME_BUFFERS, 4);

        ComPtr<IMFMediaTypeHandler> handler;
        if (SUCCEEDED(sd->GetMediaTypeHandler(&handler)) && handler && !raw_types.empty()) {
            handler->SetCurrentMediaType(raw_types[0]);
        }

        IMFStreamDescriptor* raw_sd[1] = { sd.Get() };
        hr = MFCreatePresentationDescriptor(1, raw_sd, &pd_);
        if (FAILED(hr)) return hr;
        pd_->SelectStream(0);
        sd_ = sd;

        stream_.Attach(new OmniVCamMediaStream(this, sd.Get()));
        return S_OK;
    }

    std::atomic<LONG> ref_count_{1};
    std::mutex mutex_;
    bool is_shutdown_ = false;
    bool started_once_ = false;
    ComPtr<IMFMediaEventQueue> event_queue_;
    ComPtr<IMFAttributes> source_attrs_;
    ComPtr<IMFAttributes> stream_attrs_;
    ComPtr<IMFStreamDescriptor> sd_;
    ComPtr<IMFPresentationDescriptor> pd_;
    ComPtr<OmniVCamMediaStream> stream_;
    ComPtr<IUnknown> d3d_mgr_;
};

class OmniVCamActivate final : public IMFActivate {
public:
    static HRESULT CreateInstance(REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        auto* act = new OmniVCamActivate();
        HRESULT hr = act->Initialize();
        if (SUCCEEDED(hr)) {
            hr = act->QueryInterface(riid, ppv);
        }
        act->Release();
        return hr;
    }

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IMFAttributes) || riid == __uuidof(IMFActivate)) {
            *ppv = static_cast<IMFActivate*>(this);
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

    // IMFAttributes (delegated to attrs_)
    STDMETHODIMP GetItem(REFGUID k, PROPVARIANT* v) override { return attrs_->GetItem(k, v); }
    STDMETHODIMP GetItemType(REFGUID k, MF_ATTRIBUTE_TYPE* t) override { return attrs_->GetItemType(k, t); }
    STDMETHODIMP CompareItem(REFGUID k, REFPROPVARIANT v, BOOL* r) override { return attrs_->CompareItem(k, v, r); }
    STDMETHODIMP Compare(IMFAttributes* t, MF_ATTRIBUTES_MATCH_TYPE m, BOOL* r) override { return attrs_->Compare(t, m, r); }
    STDMETHODIMP GetUINT32(REFGUID k, UINT32* v) override { return attrs_->GetUINT32(k, v); }
    STDMETHODIMP GetUINT64(REFGUID k, UINT64* v) override { return attrs_->GetUINT64(k, v); }
    STDMETHODIMP GetDouble(REFGUID k, double* v) override { return attrs_->GetDouble(k, v); }
    STDMETHODIMP GetGUID(REFGUID k, GUID* v) override { return attrs_->GetGUID(k, v); }
    STDMETHODIMP GetStringLength(REFGUID k, UINT32* l) override { return attrs_->GetStringLength(k, l); }
    STDMETHODIMP GetString(REFGUID k, LPWSTR v, UINT32 sz, UINT32* l) override { return attrs_->GetString(k, v, sz, l); }
    STDMETHODIMP GetAllocatedString(REFGUID k, LPWSTR* v, UINT32* l) override { return attrs_->GetAllocatedString(k, v, l); }
    STDMETHODIMP GetBlobSize(REFGUID k, UINT32* sz) override { return attrs_->GetBlobSize(k, sz); }
    STDMETHODIMP GetBlob(REFGUID k, UINT8* b, UINT32 sz, UINT32* out) override { return attrs_->GetBlob(k, b, sz, out); }
    STDMETHODIMP GetAllocatedBlob(REFGUID k, UINT8** b, UINT32* sz) override { return attrs_->GetAllocatedBlob(k, b, sz); }
    STDMETHODIMP GetUnknown(REFGUID k, REFIID riid, LPVOID* ppv) override { return attrs_->GetUnknown(k, riid, ppv); }
    STDMETHODIMP SetItem(REFGUID k, REFPROPVARIANT v) override { return attrs_->SetItem(k, v); }
    STDMETHODIMP DeleteItem(REFGUID k) override { return attrs_->DeleteItem(k); }
    STDMETHODIMP DeleteAllItems() override { return attrs_->DeleteAllItems(); }
    STDMETHODIMP SetUINT32(REFGUID k, UINT32 v) override { return attrs_->SetUINT32(k, v); }
    STDMETHODIMP SetUINT64(REFGUID k, UINT64 v) override { return attrs_->SetUINT64(k, v); }
    STDMETHODIMP SetDouble(REFGUID k, double v) override { return attrs_->SetDouble(k, v); }
    STDMETHODIMP SetGUID(REFGUID k, REFGUID v) override { return attrs_->SetGUID(k, v); }
    STDMETHODIMP SetString(REFGUID k, LPCWSTR v) override { return attrs_->SetString(k, v); }
    STDMETHODIMP SetBlob(REFGUID k, const UINT8* b, UINT32 sz) override { return attrs_->SetBlob(k, b, sz); }
    STDMETHODIMP SetUnknown(REFGUID k, IUnknown* u) override { return attrs_->SetUnknown(k, u); }
    STDMETHODIMP LockStore() override { return attrs_->LockStore(); }
    STDMETHODIMP UnlockStore() override { return attrs_->UnlockStore(); }
    STDMETHODIMP GetCount(UINT32* c) override { return attrs_->GetCount(c); }
    STDMETHODIMP GetItemByIndex(UINT32 i, GUID* k, PROPVARIANT* v) override { return attrs_->GetItemByIndex(i, k, v); }
    STDMETHODIMP CopyAllItems(IMFAttributes* d) override { return attrs_->CopyAllItems(d); }

    // IMFActivate
    STDMETHODIMP ActivateObject(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        std::lock_guard<std::mutex> lk(mutex_);
        if (!source_ || source_->IsShutdown()) {
            source_.Reset();
            OmniVCamMediaSource* raw_src = nullptr;
            HRESULT hr = OmniVCamMediaSource::CreateInstanceRaw(&raw_src, attrs_.Get());
            if (FAILED(hr) || !raw_src) return hr;
            source_.Attach(raw_src);
            VCamLog("Activate::ActivateObject created fresh MediaSource (%p)", raw_src);
        }
        return source_->QueryInterface(riid, ppv);
    }

    STDMETHODIMP ShutdownObject() override {
        ComPtr<OmniVCamMediaSource> src;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            src = std::move(source_);
        }
        if (src) {
            VCamLog("Activate::ShutdownObject shutting down MediaSource (%p)", src.Get());
            src->Shutdown();
        }
        return S_OK;
    }

    STDMETHODIMP DetachObject() override {
        std::lock_guard<std::mutex> lk(mutex_);
        source_.Reset();
        return S_OK;
    }

private:
    OmniVCamActivate() { ModuleAddRef(); }
    ~OmniVCamActivate() {
        // NOTE: Do NOT call ShutdownObject() here! Callers (including Windows FrameServer)
        // invoke ActivateObject() and then release IMFActivate while keeping the returned
        // IMFMediaSource alive; shutting down in ~OmniVCamActivate() caused MF_E_SHUTDOWN (0xC00D3E85).
        source_.Reset();
        attrs_.Reset();
        ModuleRelease();
    }

    HRESULT Initialize() {
        return MFCreateAttributes(&attrs_, 8);
    }

    std::atomic<LONG> ref_count_{1};
    std::mutex mutex_;
    ComPtr<IMFAttributes> attrs_;
    ComPtr<OmniVCamMediaSource> source_;
};

class OmniVCamClassFactory final : public IClassFactory {
public:
    OmniVCamClassFactory() { ModuleAddRef(); }
    ~OmniVCamClassFactory() { ModuleRelease(); }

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
        if (riid == __uuidof(IMFMediaSource) || riid == __uuidof(IMFMediaSourceEx) || riid == __uuidof(IMFMediaSource2)) {
            return OmniVCamMediaSource::CreateInstance(riid, ppv);
        }
        return OmniVCamActivate::CreateInstance(riid, ppv);
    }

    STDMETHODIMP LockServer(BOOL fLock) override {
        if (fLock) ModuleAddRef();
        else ModuleRelease();
        return S_OK;
    }

private:
    std::atomic<LONG> ref_count_{1};
};

HRESULT RegisterInHive(HKEY root, const char* dll_path) {
    std::string clsid_key = std::string("SOFTWARE\\Classes\\CLSID\\") + omni::common::kOmniVCamClsidStrA;
    HKEY hClsid = nullptr;
    LONG rc = RegCreateKeyExA(root, clsid_key.c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &hClsid, nullptr);
    if (rc != ERROR_SUCCESS) return HRESULT_FROM_WIN32(rc);

    const char* name = "Omni RD Virtual Webcam Source";
    RegSetValueExA(hClsid, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(name), static_cast<DWORD>(std::strlen(name) + 1));

    HKEY hInproc = nullptr;
    rc = RegCreateKeyExA(hClsid, "InprocServer32", 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &hInproc, nullptr);
    if (rc == ERROR_SUCCESS) {
        RegSetValueExA(hInproc, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(dll_path), static_cast<DWORD>(std::strlen(dll_path) + 1));
        const char* tm = "Both";
        RegSetValueExA(hInproc, "ThreadingModel", 0, REG_SZ, reinterpret_cast<const BYTE*>(tm), static_cast<DWORD>(std::strlen(tm) + 1));
        RegCloseKey(hInproc);
    }
    RegCloseKey(hClsid);
    return HRESULT_FROM_WIN32(rc);
}

void UnregisterFromHive(HKEY root) {
    std::string clsid_key = std::string("SOFTWARE\\Classes\\CLSID\\") + omni::common::kOmniVCamClsidStrA;
    RegDeleteTreeA(root, clsid_key.c_str());
}

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID /*reserved*/) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module_handle = hModule;
        DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}

STDAPI DllCanUnloadNow() {
    return (g_module_ref_count.load(std::memory_order_acquire) == 0) ? S_OK : S_FALSE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (rclsid != omni::common::CLSID_OmniRDVirtualCamSource) {
        return CLASS_E_CLASSNOTAVAILABLE;
    }
    auto* cf = new OmniVCamClassFactory();
    HRESULT hr = cf->QueryInterface(riid, ppv);
    cf->Release();
    return hr;
}

STDAPI DllRegisterServer() {
    char dll_path[MAX_PATH] = {};
    if (!GetModuleFileNameA(g_module_handle, dll_path, MAX_PATH)) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    HRESULT hr = RegisterInHive(HKEY_LOCAL_MACHINE, dll_path);
    if (hr == E_ACCESSDENIED || hr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED)) {
        hr = RegisterInHive(HKEY_CURRENT_USER, dll_path);
    }
    return hr;
}

STDAPI DllUnregisterServer() {
    UnregisterFromHive(HKEY_LOCAL_MACHINE);
    UnregisterFromHive(HKEY_CURRENT_USER);
    return S_OK;
}
