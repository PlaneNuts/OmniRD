#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <strmif.h>
#include <wrl/client.h>

#pragma comment(lib, "strmiids.lib")

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../common/logger.hpp"
#include "../common/h264_sps_parser.hpp"
#include "../common/protocol.h"

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "strmiids.lib")

namespace omni::client {

using Microsoft::WRL::ComPtr;

// Callback invoked when a decoded NV12 (8-bit SDR) or P010 (10-bit HDR10) frame is ready
using DecodedFrameCallback = std::function<void(
    uint32_t stream_id,
    const uint8_t* y_plane,
    int y_pitch,
    const uint8_t* uv_plane,
    int uv_pitch,
    uint32_t width,
    uint32_t height,
    uint64_t capture_qpc_us,
    bool is_p010_hdr10,
    bool is_idle_heartbeat,
    uint8_t sdr_color_flags)>;

struct DecoderPerfStats {
    bool hardware_accelerated = false;
    std::string decoder_name;
    std::string adapter_name;
    double avg_decode_ms = 0.0;
    uint64_t frames_decoded = 0;
    uint64_t dropped_queue = 0;
    size_t queue_depth = 0;
};

namespace detail {

class MftAsyncCallback final : public IMFAsyncCallback {
public:
    explicit MftAsyncCallback(IMFMediaEventGenerator* gen) : gen_(gen) {}

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFAsyncCallback)) {
            *ppv = static_cast<IMFAsyncCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return ref_count_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    STDMETHODIMP_(ULONG) Release() override {
        ULONG c = ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (c == 0) delete this;
        return c;
    }

    STDMETHODIMP GetParameters(DWORD* pdwFlags, DWORD* pdwQueue) override {
        if (!pdwFlags || !pdwQueue) return E_POINTER;
        *pdwFlags = 0;
        *pdwQueue = MFASYNC_CALLBACK_QUEUE_MULTITHREADED;
        return S_OK;
    }

    STDMETHODIMP Invoke(IMFAsyncResult* pAsyncResult) override {
        ComPtr<IMFMediaEventGenerator> gen_ref;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (closed_ || !gen_) return S_OK;
            gen_ref = gen_;
        }

        ComPtr<IMFMediaEvent> evt;
        HRESULT hr = gen_ref->EndGetEvent(pAsyncResult, evt.GetAddressOf());
        if (FAILED(hr) || !evt) {
            std::lock_guard<std::mutex> lk(mu_);
            error_ = true;
            cv_.notify_all();
            return S_OK;
        }

        MediaEventType met = MEUnknown;
        evt->GetType(&met);

        {
            std::lock_guard<std::mutex> lk(mu_);
            if (closed_) return S_OK;
            if (met == METransformNeedInput) {
                need_input_count_++;
            } else if (met == METransformHaveOutput) {
                have_output_count_++;
            } else if (met == METransformDrainComplete) {
                drain_complete_ = true;
            } else if (met == MEError) {
                error_ = true;
            }
            cv_.notify_all();
        }

        if (!closed_.load(std::memory_order_acquire) && met != METransformDrainComplete) {
            gen_ref->BeginGetEvent(this, nullptr);
        }
        return S_OK;
    }

    void Close() {
        std::lock_guard<std::mutex> lk(mu_);
        closed_.store(true, std::memory_order_release);
        gen_.Reset();
        cv_.notify_all();
    }

    bool WaitForInputOrOutput(int timeout_ms, int& out_need_input, int& out_have_output, bool& out_err) {
        std::unique_lock<std::mutex> lk(mu_);
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        bool signaled = cv_.wait_until(lk, deadline, [this]() {
            return closed_.load(std::memory_order_relaxed) || error_ ||
                   need_input_count_ > 0 || have_output_count_ > 0;
        });
        out_need_input = need_input_count_;
        out_have_output = have_output_count_;
        out_err = error_;
        return signaled && !closed_.load(std::memory_order_relaxed);
    }

    void SnapshotCounts(int& out_need_input, int& out_have_output, bool& out_err) {
        std::lock_guard<std::mutex> lk(mu_);
        out_need_input = need_input_count_;
        out_have_output = have_output_count_;
        out_err = error_;
    }

    bool ConsumeNeedInput() {
        std::lock_guard<std::mutex> lk(mu_);
        if (need_input_count_ > 0) {
            need_input_count_--;
            return true;
        }
        return false;
    }

    bool ConsumeHaveOutput() {
        std::lock_guard<std::mutex> lk(mu_);
        if (have_output_count_ > 0) {
            have_output_count_--;
            return true;
        }
        return false;
    }

    void ResetCounts() {
        std::lock_guard<std::mutex> lk(mu_);
        need_input_count_ = 0;
        have_output_count_ = 0;
        drain_complete_ = false;
        error_ = false;
    }

private:
    ~MftAsyncCallback() = default;

    std::atomic<ULONG> ref_count_{1};
    std::atomic<bool> closed_{false};
    std::mutex mu_;
    std::condition_variable cv_;
    ComPtr<IMFMediaEventGenerator> gen_;
    int need_input_count_ = 0;
    int have_output_count_ = 0;
    bool drain_complete_ = false;
    bool error_ = false;
};

} // namespace detail

// ============================================================================
// Low-Latency Windows Media Foundation H.264 Decoder
// Tier 1: Hardware D3D11VA Async MFT (IMFDXGIDeviceManager -> GPU VDec ASIC)
// Tier 2: Software Sync MFT fallback (reusable pre-allocated samples, 0 heap churn)
// ============================================================================
class MfH264Decoder {
public:
    friend class AsyncStreamDecoder;
    explicit MfH264Decoder(uint32_t stream_id) : stream_id_(stream_id) {}
    ~MfH264Decoder() { Shutdown(); }

    void SetDecodedFrameCallback(DecodedFrameCallback cb) {
        frame_cb_ = std::move(cb);
    }

    using RequestIdrCallback = std::function<void()>;

    void SetRequestIdrCallback(RequestIdrCallback cb) {
        request_idr_cb_ = std::move(cb);
    }

    void MarkAwaitingIdr() {
        awaiting_idr_ = true;
    }

    bool IsHardwareAccelerated() const { return hardware_accelerated_.load(std::memory_order_relaxed); }
    bool IsHevc() const { return hevc_mode_; }
    bool IsHdr10() const { return hdr10_mode_; }
    uint32_t GetWidth() const { return width_; }
    uint32_t GetHeight() const { return height_; }
    std::string GetDecoderName() const { return decoder_name_; }
    std::string GetAdapterName() const { return adapter_name_; }
    uint64_t GetDecodedFrames() const { return decoded_frames_.load(std::memory_order_relaxed); }

    static bool IsHevcHardwareDecodeAvailable() {
        bool started = SUCCEEDED(MFStartup(MF_VERSION));
        MFT_REGISTER_TYPE_INFO in_info  = { MFMediaType_Video, MFVideoFormat_HEVC };
        MFT_REGISTER_TYPE_INFO out_info = { MFMediaType_Video, MFVideoFormat_P010 };
        IMFActivate** acts = nullptr;
        UINT32 cnt = 0;
        HRESULT hr = MFTEnumEx(
            MFT_CATEGORY_VIDEO_DECODER,
            MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
            &in_info, &out_info, &acts, &cnt);
        bool avail = (SUCCEEDED(hr) && cnt > 0);
        if (acts) {
            for (UINT32 i = 0; i < cnt; ++i) acts[i]->Release();
            CoTaskMemFree(acts);
        }
        if (started) MFShutdown();
        return avail;
    }

    void ConsumePerfWindow(uint64_t& out_frames, double& out_avg_ms) {
        uint64_t n = perf_frames_.exchange(0, std::memory_order_relaxed);
        uint64_t us = perf_decode_us_.exchange(0, std::memory_order_relaxed);
        out_frames = n;
        out_avg_ms = (n > 0) ? (static_cast<double>(us) / (static_cast<double>(n) * 1000.0)) : 0.0;
    }

    bool Initialize(uint32_t width = 1920, uint32_t height = 1080, bool use_hevc = false, bool use_hdr10 = false) {
        if (initialized_) {
            Shutdown();
        }
        width_ = width;
        height_ = height;
        hevc_mode_ = use_hevc;
        hdr10_mode_ = use_hdr10;
        output_is_p010_ = false;
        awaiting_idr_ = true;

        HRESULT hr = MFStartup(MF_VERSION);
        if (FAILED(hr)) {
            OMNI_LOG_DEC(LOG_LEVEL_ERROR, "[Decoder %u] MFStartup failed: 0x%08X", stream_id_, hr);
            return false;
        }
        mf_started_ = true;

        if (TryInitHardwareAsyncDecoder()) {
            initialized_ = true;
            OMNI_LOG_DEC(LOG_LEVEL_INFO,
                          "[Decoder %u] Initialized HARDWARE D3D11VA %s Decoder '%s' on GPU '%s' (%ux%u, fmt=%s)",
                          stream_id_, hevc_mode_ ? "HEVC" : "H.264", decoder_name_.c_str(), adapter_name_.c_str(),
                          width_, height_, output_is_p010_ ? "P010" : "NV12");
            std::printf("[Decoder %u] Hardware D3D11VA %s Decoder '%s' (%s, %s)\n",
                        stream_id_, hevc_mode_ ? "HEVC" : "H.264", decoder_name_.c_str(),
                        adapter_name_.c_str(), output_is_p010_ ? "P010 HDR10" : "NV12");
            return true;
        }

        if (InitSoftwareSyncDecoder()) {
            initialized_ = true;
            OMNI_LOG_DEC(LOG_LEVEL_INFO,
                          "[Decoder %u] Initialized Software Sync %s Decoder '%s' (%ux%u, fmt=%s, GPU='%s')",
                          stream_id_, hevc_mode_ ? "HEVC" : "H.264", decoder_name_.c_str(), width_, height_,
                          output_is_p010_ ? "P010" : "NV12",
                          adapter_name_.empty() ? "None/WARP" : adapter_name_.c_str());
            return true;
        }

        OMNI_LOG_DEC(LOG_LEVEL_ERROR, "[Decoder %u] All %s MFT decoders failed to initialize (%ux%u)",
                      stream_id_, hevc_mode_ ? "HEVC" : "H.264", width_, height_);
        Shutdown();
        return false;
    }

    bool DecodeAccessUnit(const uint8_t* nal_data, size_t nal_size, uint64_t capture_qpc_us,
                          bool is_idle_heartbeat = false, uint8_t sdr_color_flags = 0) {
        if (!initialized_ || !nal_data || nal_size == 0) return false;

        bool is_idr = IsIdrAnnexB(nal_data, nal_size, hevc_mode_);
        current_au_idle_ = is_idle_heartbeat && !is_idr;
        current_au_color_flags_ = sdr_color_flags;
        if (awaiting_idr_) {
            if (!is_idr) {
                return false;
            }
            awaiting_idr_ = false;
        }

        auto t_start = std::chrono::steady_clock::now();

        IMFSample* in_sample = PrepareInputSample(nal_data, nal_size, capture_qpc_us);
        if (!in_sample) return false;

        bool ok = false;
        if (is_async_mft_) {
            ok = DecodeAsync(in_sample, is_idr, capture_qpc_us);
            if (!ok && hardware_accelerated_.load(std::memory_order_relaxed) &&
                decoded_frames_.load(std::memory_order_relaxed) == 0) {
                // Hardware decoder failed on initial bitstream: cleanly fall back to software sync decoder
                OMNI_LOG_DEC(LOG_LEVEL_WARN,
                              "[Decoder %u] Hardware D3D11VA decode stalled/failed before first frame; falling back to Software Sync MFT",
                              stream_id_);
                ResetMftOnly();
                if (InitSoftwareSyncDecoder()) {
                    awaiting_idr_ = false;
                    in_sample = PrepareInputSample(nal_data, nal_size, capture_qpc_us);
                    if (in_sample) {
                        ok = DecodeSync(in_sample, is_idr, capture_qpc_us);
                    }
                }
            }
        } else {
            ok = DecodeSync(in_sample, is_idr, capture_qpc_us);
        }

        auto t_end = std::chrono::steady_clock::now();
        uint64_t dt_us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(t_end - t_start).count());
        perf_decode_us_.fetch_add(dt_us, std::memory_order_relaxed);
        perf_frames_.fetch_add(1, std::memory_order_relaxed);
        return ok;
    }

    void Shutdown() {
        if (!initialized_ && !mf_started_) return;
        initialized_ = false;
        ResetMftOnly();
        if (mf_started_) {
            MFShutdown();
            mf_started_ = false;
        }
    }

private:
    void ResetMftOnly() {
        if (async_cb_) {
            async_cb_->Close();
            async_cb_.Reset();
        }
        event_gen_.Reset();
        if (decoder_) {
            decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            decoder_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            decoder_.Reset();
        }
        in_sample_.Reset();
        in_buf_.Reset();
        in_buf_cap_ = 0;
        out_sample_.Reset();
        out_buf_.Reset();
        out_buf_cap_ = 0;
        staging_tex_.Reset();
        staging_w_ = 0;
        staging_h_ = 0;
        dxgi_mgr_.Reset();
        d3d_ctx_.Reset();
        d3d_dev_.Reset();
        is_async_mft_ = false;
        hardware_accelerated_.store(false, std::memory_order_relaxed);
    }

    bool InitD3D11HardwareManager() {
        ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(factory.GetAddressOf())))) {
            return false;
        }

        ComPtr<IDXGIAdapter1> chosen_adapter;
        for (UINT idx = 0; ; ++idx) {
            ComPtr<IDXGIAdapter1> ad;
            if (factory->EnumAdapters1(idx, ad.GetAddressOf()) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_ADAPTER_DESC1 desc = {};
            ad->GetDesc1(&desc);
            bool is_sw = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
            bool is_virtual = (std::wcsstr(desc.Description, L"Parsec") != nullptr) ||
                              (std::wcsstr(desc.Description, L"Virtual Display Driver") != nullptr) ||
                              (std::wcsstr(desc.Description, L"IddSampleDriver") != nullptr) ||
                              (std::wcsstr(desc.Description, L"MttVDD") != nullptr);
            bool is_basic = (std::wcsstr(desc.Description, L"Basic Render Driver") != nullptr);
            if (!is_sw && !is_virtual && !is_basic) {
                char name_utf8[128] = {};
                WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name_utf8, sizeof(name_utf8), nullptr, nullptr);
                adapter_name_ = name_utf8;
                chosen_adapter = ad;
                break;
            }
        }

        if (!chosen_adapter) {
            return false; // Software/WARP VM: skip hardware VDec attempt
        }

        D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
        D3D_FEATURE_LEVEL created = D3D_FEATURE_LEVEL_11_0;
        UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        HRESULT hr = D3D11CreateDevice(
            chosen_adapter.Get(),
            D3D_DRIVER_TYPE_UNKNOWN,
            nullptr,
            flags,
            levels,
            ARRAYSIZE(levels),
            D3D11_SDK_VERSION,
            d3d_dev_.GetAddressOf(),
            &created,
            d3d_ctx_.GetAddressOf());
        if (FAILED(hr) || !d3d_dev_) {
            return false;
        }
        {
            ComPtr<IDXGIDevice1> dxgi_dev1;
            if (SUCCEEDED(d3d_dev_.As(&dxgi_dev1)) && dxgi_dev1) {
                dxgi_dev1->SetMaximumFrameLatency(1);
            }
        }

        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(d3d_dev_.As(&mt)) && mt) {
            mt->SetMultithreadProtected(TRUE);
        }

        HMODULE hMfPlat = GetModuleHandleA("mfplat.dll");
        if (!hMfPlat) hMfPlat = LoadLibraryA("mfplat.dll");
        if (!hMfPlat) return false;

        using PFN_MFCreateDXGIDeviceManager = HRESULT(WINAPI*)(UINT*, IMFDXGIDeviceManager**);
        auto pCreateMgr = reinterpret_cast<PFN_MFCreateDXGIDeviceManager>(
            GetProcAddress(hMfPlat, "MFCreateDXGIDeviceManager"));
        if (!pCreateMgr) return false;

        UINT reset_token = 0;
        hr = pCreateMgr(&reset_token, dxgi_mgr_.GetAddressOf());
        if (FAILED(hr) || !dxgi_mgr_) return false;

        hr = dxgi_mgr_->ResetDevice(d3d_dev_.Get(), reset_token);
        return SUCCEEDED(hr);
    }

    static std::string WideToUtf8(const WCHAR* ws) {
        if (!ws || !ws[0]) return "";
        char buf[256] = {};
        WideCharToMultiByte(CP_UTF8, 0, ws, -1, buf, sizeof(buf), nullptr, nullptr);
        return std::string(buf);
    }

    void ApplyLowLatencySettings(IMFTransform* mft) {
        if (!mft) return;
        ComPtr<IMFAttributes> attributes;
        if (SUCCEEDED(mft->GetAttributes(attributes.GetAddressOf())) && attributes) {
            UINT32 is_async = 0;
            if (SUCCEEDED(attributes->GetUINT32(MF_TRANSFORM_ASYNC, &is_async)) && is_async) {
                attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
            }
            attributes->SetUINT32(MF_LOW_LATENCY, TRUE);
            static const GUID kCodecApiAvLowLatencyMode =
                { 0x9c27891a, 0xed7a, 0x40e1, { 0x88, 0xe8, 0xb2, 0x27, 0x27, 0xa0, 0x24, 0xee } };
            attributes->SetUINT32(kCodecApiAvLowLatencyMode, TRUE);
        }

        ComPtr<ICodecAPI> codec_api;
        if (SUCCEEDED(mft->QueryInterface(IID_PPV_ARGS(codec_api.GetAddressOf()))) && codec_api) {
            VARIANT v_low = {};
            v_low.vt = VT_BOOL;
            v_low.boolVal = VARIANT_TRUE;
            codec_api->SetValue(&CODECAPI_AVLowLatencyMode, &v_low);

            VARIANT v_dxva = {};
            v_dxva.vt = VT_BOOL;
            v_dxva.boolVal = VARIANT_TRUE;
            codec_api->SetValue(&CODECAPI_AVDecVideoAcceleration_H264, &v_dxva);
        }
    }

    bool TryActivateAndBindHardwareMft(IMFActivate* activate, bool require_d3d11_aware) {
        WCHAR friendly_name[256] = {};
        activate->GetString(MFT_FRIENDLY_NAME_Attribute, friendly_name, 256, nullptr);
        decoder_name_ = WideToUtf8(friendly_name);

        HRESULT hr = activate->ActivateObject(IID_PPV_ARGS(decoder_.GetAddressOf()));
        if (FAILED(hr) || !decoder_) {
            return false;
        }

        ApplyLowLatencySettings(decoder_.Get());

        if (require_d3d11_aware) {
            UINT32 d3d11_aware = 0;
            ComPtr<IMFAttributes> attrs;
            if (SUCCEEDED(decoder_->GetAttributes(attrs.GetAddressOf())) && attrs) {
                attrs->GetUINT32(MF_SA_D3D11_AWARE, &d3d11_aware);
            }
            if (!d3d11_aware) {
                decoder_.Reset();
                return false;
            }
        }

        // Bind D3D11 Device Manager to hardware decoder BEFORE SetInputType
        hr = decoder_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(dxgi_mgr_.Get()));
        if (FAILED(hr)) {
            OMNI_LOG_DEC(LOG_LEVEL_WARN, "[Decoder %u] HW MFT '%s' rejected MFT_MESSAGE_SET_D3D_MANAGER (hr=0x%08X)",
                          stream_id_, decoder_name_.c_str(), static_cast<unsigned int>(hr));
            decoder_.Reset();
            return false;
        }

        ComPtr<IMFMediaType> in_type;
        MFCreateMediaType(in_type.GetAddressOf());
        in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        in_type->SetGUID(MF_MT_SUBTYPE, hevc_mode_ ? MFVideoFormat_HEVC : MFVideoFormat_H264);
        MFSetAttributeSize(in_type.Get(), MF_MT_FRAME_SIZE, width_, height_);
        MFSetAttributeRatio(in_type.Get(), MF_MT_FRAME_RATE, 240, 1);
        in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);

        hr = decoder_->SetInputType(0, in_type.Get(), 0);
        if (FAILED(hr) || !ConfigureOutputType()) {
            decoder_.Reset();
            return false;
        }

        UINT32 is_async = 0;
        ComPtr<IMFAttributes> attrs;
        if (SUCCEEDED(decoder_->GetAttributes(attrs.GetAddressOf())) && attrs) {
            attrs->GetUINT32(MF_TRANSFORM_ASYNC, &is_async);
        }

        if (is_async && SUCCEEDED(decoder_.As(&event_gen_)) && event_gen_) {
            is_async_mft_ = true;
            async_cb_.Attach(new detail::MftAsyncCallback(event_gen_.Get()));
            hr = event_gen_->BeginGetEvent(async_cb_.Get(), nullptr);
            if (FAILED(hr)) {
                async_cb_.Reset();
                event_gen_.Reset();
                decoder_.Reset();
                return false;
            }
        } else {
            is_async_mft_ = false;
        }

        decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        hardware_accelerated_.store(true, std::memory_order_relaxed);
        return true;
    }

    bool TryInitHardwareAsyncDecoder() {
        if (!InitD3D11HardwareManager()) {
            return false;
        }

        MFT_REGISTER_TYPE_INFO input_info = { MFMediaType_Video, hevc_mode_ ? MFVideoFormat_HEVC : MFVideoFormat_H264 };
        MFT_REGISTER_TYPE_INFO output_info = { MFMediaType_Video, hdr10_mode_ ? MFVideoFormat_P010 : MFVideoFormat_NV12 };

        const UINT32 passes[] = {
            MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
            MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER
        };
        for (size_t p = 0; p < 2; ++p) {
            IMFActivate** activates = nullptr;
            UINT32 count = 0;
            HRESULT hr = MFTEnumEx(
                MFT_CATEGORY_VIDEO_DECODER,
                passes[p],
                &input_info,
                &output_info,
                &activates,
                &count);
            if (SUCCEEDED(hr) && count > 0) {
                bool bound = false;
                for (UINT32 i = 0; i < count && !bound; ++i) {
                    bound = TryActivateAndBindHardwareMft(activates[i], p == 1);
                }
                for (UINT32 i = 0; i < count; ++i) activates[i]->Release();
                CoTaskMemFree(activates);
                if (bound) {
                    return true;
                }
            }
        }

        ResetMftOnly();
        return false;
    }

    bool InitSoftwareSyncDecoder() {
        MFT_REGISTER_TYPE_INFO input_info = { MFMediaType_Video, hevc_mode_ ? MFVideoFormat_HEVC : MFVideoFormat_H264 };
        MFT_REGISTER_TYPE_INFO output_info = { MFMediaType_Video, hdr10_mode_ ? MFVideoFormat_P010 : MFVideoFormat_NV12 };

        IMFActivate** activates = nullptr;
        UINT32 count = 0;
        HRESULT hr = MFTEnumEx(
            MFT_CATEGORY_VIDEO_DECODER,
            MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
            &input_info,
            &output_info,
            &activates,
            &count);
        if (FAILED(hr) || count == 0) {
            OMNI_LOG_DEC(LOG_LEVEL_ERROR, "[Decoder %u] No Sync H.264 MFT decoder found (hr=0x%08X)", stream_id_, hr);
            return false;
        }

        WCHAR friendly_name[256] = {};
        activates[0]->GetString(MFT_FRIENDLY_NAME_Attribute, friendly_name, 256, nullptr);
        decoder_name_ = WideToUtf8(friendly_name);

        hr = activates[0]->ActivateObject(IID_PPV_ARGS(decoder_.GetAddressOf()));
        for (UINT32 i = 0; i < count; ++i) activates[i]->Release();
        CoTaskMemFree(activates);

        if (FAILED(hr) || !decoder_) {
            return false;
        }

        ApplyLowLatencySettings(decoder_.Get());

        ComPtr<IMFMediaType> in_type;
        MFCreateMediaType(in_type.GetAddressOf());
        in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        in_type->SetGUID(MF_MT_SUBTYPE, hevc_mode_ ? MFVideoFormat_HEVC : MFVideoFormat_H264);
        MFSetAttributeSize(in_type.Get(), MF_MT_FRAME_SIZE, width_, height_);
        MFSetAttributeRatio(in_type.Get(), MF_MT_FRAME_RATE, 240, 1);
        in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);

        hr = decoder_->SetInputType(0, in_type.Get(), 0);
        if (FAILED(hr) || !ConfigureOutputType()) {
            return false;
        }

        decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        is_async_mft_ = false;
        hardware_accelerated_.store(false, std::memory_order_relaxed);
        return true;
    }

    IMFSample* PrepareInputSample(const uint8_t* nal_data, size_t nal_size, uint64_t capture_qpc_us) {
        if (!in_buf_ || in_buf_cap_ < nal_size) {
            size_t alloc_sz = std::max<size_t>(nal_size, 256 * 1024);
            in_buf_.Reset();
            in_sample_.Reset();
            if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(alloc_sz), in_buf_.GetAddressOf()))) {
                in_buf_cap_ = 0;
                return nullptr;
            }
            if (FAILED(MFCreateSample(in_sample_.GetAddressOf()))) {
                in_buf_.Reset();
                in_buf_cap_ = 0;
                return nullptr;
            }
            in_sample_->AddBuffer(in_buf_.Get());
            in_buf_cap_ = alloc_sz;
        }

        BYTE* dst = nullptr;
        if (FAILED(in_buf_->Lock(&dst, nullptr, nullptr))) {
            return nullptr;
        }
        std::memcpy(dst, nal_data, nal_size);
        in_buf_->Unlock();
        in_buf_->SetCurrentLength(static_cast<DWORD>(nal_size));

        in_sample_->SetSampleTime(static_cast<LONGLONG>(capture_qpc_us * 10));
        in_sample_->SetSampleDuration(166666);
        return in_sample_.Get();
    }

    bool DecodeAsync(IMFSample* in_sample, bool is_idr, uint64_t capture_qpc_us) {
        if (!async_cb_) return false;

        // First drain any pending outputs before feeding
        int need_in = 0, have_out = 0;
        bool err = false;
        async_cb_->SnapshotCounts(need_in, have_out, err);
        while (async_cb_->ConsumeHaveOutput()) {
            if (!DrainSingleOutput(capture_qpc_us)) {
                FlushAndRequestIdr("HW Async ProcessOutput failed", E_FAIL);
                return false;
            }
        }

        // Wait up to 80ms for METransformNeedInput (draining any outputs that arrive meanwhile)
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(80);
        while (!async_cb_->ConsumeNeedInput()) {
            if (err) {
                FlushAndRequestIdr("HW Async MFT event error", E_FAIL);
                return false;
            }
            int remain_ms = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
            if (remain_ms <= 0) {
                return false;
            }
            async_cb_->WaitForInputOrOutput(remain_ms, need_in, have_out, err);
            while (async_cb_->ConsumeHaveOutput()) {
                if (!DrainSingleOutput(capture_qpc_us)) {
                    FlushAndRequestIdr("HW Async ProcessOutput failed", E_FAIL);
                    return false;
                }
            }
        }

        HRESULT hr = decoder_->ProcessInput(0, in_sample, 0);
        if (FAILED(hr)) {
            FlushAndRequestIdr("HW Async ProcessInput failed", hr);
            return false;
        }

        // Drain immediately or wait briefly (<= 16ms) for low-latency single-frame output
        async_cb_->SnapshotCounts(need_in, have_out, err);
        if (have_out == 0) {
            async_cb_->WaitForInputOrOutput(16, need_in, have_out, err);
        }
        while (async_cb_->ConsumeHaveOutput()) {
            if (!DrainSingleOutput(capture_qpc_us)) {
                FlushAndRequestIdr("HW Async post-input ProcessOutput failed", E_FAIL);
                return false;
            }
        }
        (void)is_idr;
        return true;
    }

    bool DecodeSync(IMFSample* in_sample, bool is_idr, uint64_t capture_qpc_us) {
        HRESULT hr = decoder_->ProcessInput(0, in_sample, 0);
        if (FAILED(hr) && hr != MF_E_NOTACCEPTING) {
            FlushAndRequestIdr("ProcessInput failed", hr);
            return false;
        }

        if (!DrainSyncOutputs(capture_qpc_us)) {
            FlushAndRequestIdr("ProcessOutput failed", E_FAIL);
            return false;
        }

        if (hr == MF_E_NOTACCEPTING) {
            hr = decoder_->ProcessInput(0, in_sample, 0);
            if (hr == MF_E_NOTACCEPTING) {
                FlushAndRequestIdr("MFT DPB wedged (MF_E_NOTACCEPTING)", hr);
                if (!is_idr) return false;
                awaiting_idr_ = false;
                hr = decoder_->ProcessInput(0, in_sample, 0);
                if (FAILED(hr)) {
                    FlushAndRequestIdr("ProcessInput failed after flush", hr);
                    return false;
                }
            } else if (FAILED(hr)) {
                FlushAndRequestIdr("ProcessInput retry failed", hr);
                return false;
            }
            if (!DrainSyncOutputs(capture_qpc_us)) {
                FlushAndRequestIdr("ProcessOutput failed after retry", E_FAIL);
                return false;
            }
        }
        return true;
    }

    bool ConfigureOutputType() {
        const GUID preferred_fmt = hdr10_mode_ ? MFVideoFormat_P010 : MFVideoFormat_NV12;
        const GUID fallback_fmt  = MFVideoFormat_NV12;
        for (int pass = 0; pass < 2; ++pass) {
            const GUID target_fmt = (pass == 0) ? preferred_fmt : fallback_fmt;
            if (pass == 1 && preferred_fmt == fallback_fmt) break;
            for (DWORD idx = 0; ; ++idx) {
                ComPtr<IMFMediaType> out_type;
                HRESULT hr = decoder_->GetOutputAvailableType(0, idx, out_type.GetAddressOf());
                if (FAILED(hr)) break;

                GUID subtype = {};
                out_type->GetGUID(MF_MT_SUBTYPE, &subtype);
                if (subtype == target_fmt) {
                    hr = decoder_->SetOutputType(0, out_type.Get(), 0);
                    if (SUCCEEDED(hr)) {
                        output_is_p010_ = (subtype == MFVideoFormat_P010);
                        UINT32 w = 0, h = 0;
                        if (SUCCEEDED(MFGetAttributeSize(out_type.Get(), MF_MT_FRAME_SIZE, &w, &h)) && w > 0 && h > 0) {
                            width_ = w;
                            aligned_height_ = h;
                        }
                        MFVideoArea area = {};
                        UINT32 blob_size = 0;
                        if (SUCCEEDED(out_type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof(area), &blob_size)) ||
                            SUCCEEDED(out_type->GetBlob(MF_MT_GEOMETRIC_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof(area), &blob_size))) {
                            if (area.Area.cx > 0 && area.Area.cy > 0) {
                                width_ = static_cast<uint32_t>(area.Area.cx);
                                height_ = static_cast<uint32_t>(area.Area.cy);
                            }
                        } else if (aligned_height_ == 1088) {
                            height_ = 1080;
                        } else {
                            height_ = aligned_height_;
                        }
                        UINT32 stride = output_is_p010_ ? (width_ * 2) : width_;
                        out_type->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride);
                        stride_ = static_cast<int>(stride);
                        return true;
                    }
                }
            }
        }
        OMNI_LOG_DEC(LOG_LEVEL_ERROR, "[Decoder %u] Failed to select %s output media type.",
                      stream_id_, hdr10_mode_ ? "P010/NV12" : "NV12");
        return false;
    }

    static bool IsIdrAnnexB(const uint8_t* buf, size_t len, bool is_hevc = false) {
        size_t limit = std::min<size_t>(len, 256);
        for (size_t i = 0; i + 4 < limit; ++i) {
            if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 0 && buf[i + 3] == 1) {
                if (is_hevc) {
                    uint8_t nal = (buf[i + 4] >> 1) & 0x3F;
                    if (nal == 19 || nal == 20 || nal == 21 || nal == 32 || nal == 33) return true;
                } else {
                    uint8_t nal = buf[i + 4] & 0x1F;
                    if (nal == 5 || nal == 7) return true;
                }
            }
        }
        return false;
    }

    void FlushAndRequestIdr(const char* reason, HRESULT hr) {
        static uint64_t last_log_tick = 0;
        uint64_t now = GetTickCount64();
        if (now - last_log_tick > 1000) {
            last_log_tick = now;
            OMNI_LOG_DEC(LOG_LEVEL_WARN, "[Decoder %u] Resetting MFT (%s, hr=0x%08X) -> requesting IDR keyframe",
                          stream_id_, reason, static_cast<unsigned int>(hr));
        }
        if (decoder_) {
            if (async_cb_) async_cb_->ResetCounts();
            decoder_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
            decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        }
        awaiting_idr_ = true;
        if (request_idr_cb_) {
            request_idr_cb_();
        }
    }

    void DeliverDecodedSample(IMFSample* sample, uint64_t fallback_qpc_us) {
        if (!sample) return;
        LONGLONG sample_time_100ns = 0;
        uint64_t qpc_us = fallback_qpc_us;
        if (SUCCEEDED(sample->GetSampleTime(&sample_time_100ns)) && sample_time_100ns > 0) {
            qpc_us = static_cast<uint64_t>(sample_time_100ns / 10);
        }

        // Fast Path A: Hardware D3D11VA texture surface -> staging CopySubresourceRegion
        ComPtr<IMFMediaBuffer> buf0;
        if (SUCCEEDED(sample->GetBufferByIndex(0, buf0.GetAddressOf())) && buf0) {
            ComPtr<IMFDXGIBuffer> dxgi_buf;
            if (d3d_dev_ && d3d_ctx_ && SUCCEEDED(buf0.As(&dxgi_buf)) && dxgi_buf) {
                ComPtr<ID3D11Texture2D> gpu_tex;
                UINT subresource_idx = 0;
                if (SUCCEEDED(dxgi_buf->GetResource(IID_PPV_ARGS(gpu_tex.GetAddressOf()))) &&
                    SUCCEEDED(dxgi_buf->GetSubresourceIndex(&subresource_idx)) && gpu_tex) {
                    D3D11_TEXTURE2D_DESC gdesc = {};
                    gpu_tex->GetDesc(&gdesc);
                    if (!staging_tex_ || staging_w_ != gdesc.Width || staging_h_ != gdesc.Height || staging_fmt_ != gdesc.Format) {
                        staging_tex_.Reset();
                        D3D11_TEXTURE2D_DESC sdesc = {};
                        sdesc.Width = gdesc.Width;
                        sdesc.Height = gdesc.Height;
                        sdesc.MipLevels = 1;
                        sdesc.ArraySize = 1;
                        sdesc.Format = gdesc.Format;
                        sdesc.SampleDesc.Count = 1;
                        sdesc.Usage = D3D11_USAGE_STAGING;
                        sdesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                        if (SUCCEEDED(d3d_dev_->CreateTexture2D(&sdesc, nullptr, staging_tex_.GetAddressOf()))) {
                            staging_w_ = gdesc.Width;
                            staging_h_ = gdesc.Height;
                            staging_fmt_ = gdesc.Format;
                        }
                    }
                    if (staging_tex_) {
                        d3d_ctx_->CopySubresourceRegion(staging_tex_.Get(), 0, 0, 0, 0, gpu_tex.Get(), subresource_idx, nullptr);
                        D3D11_MAPPED_SUBRESOURCE mapped = {};
                        if (SUCCEEDED(d3d_ctx_->Map(staging_tex_.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
                            const bool is_p010 = output_is_p010_ || (gdesc.Format == DXGI_FORMAT_P010);
                            const uint32_t out_w = (gdesc.Width > 0) ? std::min<uint32_t>(width_, gdesc.Width) : width_;
                            const uint32_t out_h = (gdesc.Height > 0) ? std::min<uint32_t>(height_, gdesc.Height) : height_;
                            const uint32_t min_pitch = is_p010 ? (out_w * 2u) : out_w;
                            if (out_w >= 64 && out_h >= 64 && mapped.RowPitch >= min_pitch) {
                                uint32_t plane_h = std::max<uint32_t>(gdesc.Height, out_h);
                                const uint8_t* y_plane = static_cast<const uint8_t*>(mapped.pData);
                                const uint8_t* uv_plane = y_plane + static_cast<size_t>(mapped.RowPitch) * plane_h;
                                decoded_frames_.fetch_add(1, std::memory_order_relaxed);
                                if (frame_cb_) {
                                    frame_cb_(stream_id_, y_plane, static_cast<int>(mapped.RowPitch),
                                              uv_plane, static_cast<int>(mapped.RowPitch), out_w, out_h, qpc_us,
                                              is_p010, current_au_idle_, current_au_color_flags_);
                                }
                            }
                            d3d_ctx_->Unmap(staging_tex_.Get(), 0);
                            return;
                        }
                    }
                }
            }
        }

        // Standard Path B: Contiguous IMF2DBuffer / IMFMediaBuffer CPU lock
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(sample->ConvertToContiguousBuffer(buf.GetAddressOf())) || !buf) {
            return;
        }

        ComPtr<IMF2DBuffer> buf_2d;
        BYTE* scanline0 = nullptr;
        LONG pitch = 0;

        if (SUCCEEDED(buf.As(&buf_2d)) && SUCCEEDED(buf_2d->Lock2D(&scanline0, &pitch))) {
            const uint8_t* y_plane = scanline0;
            DWORD total_len = 0;
            buf->GetCurrentLength(&total_len);
            uint32_t aligned_h = height_;
            if (pitch > 0 && total_len >= static_cast<DWORD>(pitch) * height_ * 3 / 2) {
                aligned_h = (total_len * 2) / (static_cast<uint32_t>(pitch) * 3);
                if (aligned_h < height_) aligned_h = height_;
            }
            const uint8_t* uv_plane = scanline0 + (static_cast<size_t>(pitch) * aligned_h);

            decoded_frames_.fetch_add(1, std::memory_order_relaxed);
            if (frame_cb_) {
                frame_cb_(stream_id_, y_plane, static_cast<int>(pitch),
                          uv_plane, static_cast<int>(pitch), width_, height_, qpc_us,
                          output_is_p010_, current_au_idle_, current_au_color_flags_);
            }
            buf_2d->Unlock2D();
        } else {
            BYTE* raw_ptr = nullptr;
            DWORD cur_len = 0;
            if (SUCCEEDED(buf->Lock(&raw_ptr, nullptr, &cur_len))) {
                int min_pitch = static_cast<int>(output_is_p010_ ? (width_ * 2) : width_);
                int eff_pitch = std::max<int>((stride_ > 0) ? stride_ : min_pitch, min_pitch);
                uint32_t aligned_h = (cur_len * 2) / (static_cast<uint32_t>(eff_pitch) * 3);
                if (aligned_h < height_) aligned_h = height_;

                const uint8_t* y_plane = raw_ptr;
                const uint8_t* uv_plane = raw_ptr + static_cast<size_t>(eff_pitch) * aligned_h;

                decoded_frames_.fetch_add(1, std::memory_order_relaxed);
                if (frame_cb_) {
                    frame_cb_(stream_id_, y_plane, eff_pitch,
                              uv_plane, eff_pitch, width_, height_, qpc_us,
                              output_is_p010_, current_au_idle_, current_au_color_flags_);
                }
                buf->Unlock();
            }
        }
    }

    bool DrainSingleOutput(uint64_t fallback_qpc_us) {
        MFT_OUTPUT_STREAM_INFO stream_info = {};
        decoder_->GetOutputStreamInfo(0, &stream_info);

        bool allocate_sample = !(stream_info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES));
        MFT_OUTPUT_DATA_BUFFER output_data = {};
        output_data.dwStreamID = 0;

        if (allocate_sample) {
            DWORD needed = std::max<DWORD>(stream_info.cbSize, width_ * aligned_height_ * 2);
            if (!out_buf_ || out_buf_cap_ < needed) {
                out_buf_.Reset();
                out_sample_.Reset();
                MFCreateMemoryBuffer(needed, out_buf_.GetAddressOf());
                MFCreateSample(out_sample_.GetAddressOf());
                if (out_sample_ && out_buf_) out_sample_->AddBuffer(out_buf_.Get());
                out_buf_cap_ = needed;
            }
            if (out_buf_) out_buf_->SetCurrentLength(0);
            output_data.pSample = out_sample_.Get();
        }

        DWORD status = 0;
        HRESULT hr = decoder_->ProcessOutput(0, 1, &output_data, &status);
        if (output_data.pEvents) {
            output_data.pEvents->Release();
        }

        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            ConfigureOutputType();
            return DrainSingleOutput(fallback_qpc_us);
        }

        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            return true;
        }

        if (FAILED(hr)) {
            return false;
        }

        IMFSample* sample = output_data.pSample;
        if (sample) {
            DeliverDecodedSample(sample, fallback_qpc_us);
            if (!allocate_sample) {
                sample->Release();
            }
        }
        return true;
    }

    bool DrainSyncOutputs(uint64_t fallback_qpc_us) {
        while (true) {
            MFT_OUTPUT_STREAM_INFO stream_info = {};
            decoder_->GetOutputStreamInfo(0, &stream_info);

            bool allocate_sample = !(stream_info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES));
            MFT_OUTPUT_DATA_BUFFER output_data = {};
            output_data.dwStreamID = 0;

            if (allocate_sample) {
                DWORD needed = std::max<DWORD>(stream_info.cbSize, width_ * aligned_height_ * 2);
                if (!out_buf_ || out_buf_cap_ < needed) {
                    out_buf_.Reset();
                    out_sample_.Reset();
                    MFCreateMemoryBuffer(needed, out_buf_.GetAddressOf());
                    MFCreateSample(out_sample_.GetAddressOf());
                    if (out_sample_ && out_buf_) out_sample_->AddBuffer(out_buf_.Get());
                    out_buf_cap_ = needed;
                }
                if (out_buf_) out_buf_->SetCurrentLength(0);
                output_data.pSample = out_sample_.Get();
            }

            DWORD status = 0;
            HRESULT hr = decoder_->ProcessOutput(0, 1, &output_data, &status);
            if (output_data.pEvents) {
                output_data.pEvents->Release();
            }

            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                ConfigureOutputType();
                continue;
            }

            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                break;
            }

            if (FAILED(hr)) {
                return false;
            }

            IMFSample* sample = output_data.pSample;
            if (sample) {
                DeliverDecodedSample(sample, fallback_qpc_us);
                if (!allocate_sample) {
                    sample->Release();
                }
            }
        }
        return true;
    }

    uint32_t stream_id_ = 0;
    uint32_t width_ = 1920;
    uint32_t height_ = 1080;
    uint32_t aligned_height_ = 1088;
    int stride_ = 1920;
    bool initialized_ = false;
    bool mf_started_ = false;
    bool awaiting_idr_ = true;
    bool is_async_mft_ = false;
    bool hevc_mode_ = false;
    bool hdr10_mode_ = false;
    bool output_is_p010_ = false;
    std::atomic<bool> hardware_accelerated_{false};
    std::string decoder_name_;
    std::string adapter_name_;

    std::atomic<uint64_t> decoded_frames_{0};
    std::atomic<uint64_t> perf_frames_{0};
    std::atomic<uint64_t> perf_decode_us_{0};
    bool current_au_idle_ = false;
    uint8_t current_au_color_flags_ = 0;

    ComPtr<ID3D11Device> d3d_dev_;
    ComPtr<ID3D11DeviceContext> d3d_ctx_;
    ComPtr<IMFDXGIDeviceManager> dxgi_mgr_;
    ComPtr<ID3D11Texture2D> staging_tex_;
    UINT staging_w_ = 0;
    UINT staging_h_ = 0;
    DXGI_FORMAT staging_fmt_ = DXGI_FORMAT_UNKNOWN;

    ComPtr<IMFTransform> decoder_;
    ComPtr<IMFMediaEventGenerator> event_gen_;
    ComPtr<detail::MftAsyncCallback> async_cb_;

    ComPtr<IMFMediaBuffer> in_buf_;
    ComPtr<IMFSample> in_sample_;
    size_t in_buf_cap_ = 0;

    ComPtr<IMFMediaBuffer> out_buf_;
    ComPtr<IMFSample> out_sample_;
    DWORD out_buf_cap_ = 0;

    DecodedFrameCallback frame_cb_;
    RequestIdrCallback request_idr_cb_;
};

// ============================================================================
// Asynchronous Stream Decoder Worker
// Decouples UDP network packet reception from Media Foundation H.264 decoding.
// Trims stale backlog cleanly up to newest IDR so glass-to-glass latency stays minimal.
// ============================================================================
class AsyncStreamDecoder {
public:
    explicit AsyncStreamDecoder(uint32_t stream_id)
        : stream_id_(stream_id), decoder_(stream_id) {}

    ~AsyncStreamDecoder() {
        Stop();
    }

    AsyncStreamDecoder(const AsyncStreamDecoder&) = delete;
    AsyncStreamDecoder& operator=(const AsyncStreamDecoder&) = delete;

    bool Initialize(uint32_t width = 1920, uint32_t height = 1080) {
        if (!decoder_.Initialize(width, height)) return false;
        running_.store(true);
        worker_ = std::thread([this]() {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            RunWorker();
        });
        return true;
    }

    void SetDecodedFrameCallback(DecodedFrameCallback cb) {
        decoder_.SetDecodedFrameCallback(std::move(cb));
    }

    void SetRequestIdrCallback(MfH264Decoder::RequestIdrCallback cb) {
        request_idr_cb_ = cb;
        decoder_.SetRequestIdrCallback(std::move(cb));
    }

    void PushAccessUnit(const uint8_t* data, size_t size, uint64_t capture_qpc_us, uint8_t codec_flags = 0) {
        if (!running_.load(std::memory_order_relaxed) || !data || size == 0) return;
        PendingFrame pf;
        pf.data.assign(data, data + size);
        pf.qpc_us = capture_qpc_us;
        pf.codec_flags = codec_flags;
        bool trigger_idr = false;
        {
            std::lock_guard<std::mutex> lock(mailbox_mutex_);
            if (queue_.size() > 1) {
                for (size_t i = queue_.size(); i > 0; --i) {
                    if (IsIdrFrame(queue_[i - 1].data, (queue_[i - 1].codec_flags & omni::FLAG_CODEC_HEVC) != 0)) {
                        size_t drop_n = i - 1;
                        if (drop_n > 0) {
                            queue_.erase(queue_.begin(), queue_.begin() + static_cast<ptrdiff_t>(drop_n));
                            dropped_queue_.fetch_add(drop_n, std::memory_order_relaxed);
                        }
                        break;
                    }
                }
            }
            if (queue_.size() >= 10) {
                dropped_queue_.fetch_add(queue_.size(), std::memory_order_relaxed);
                queue_.clear();
                decoder_.MarkAwaitingIdr();
                trigger_idr = true;
            }
            if (!trigger_idr || IsIdrFrame(pf.data, (pf.codec_flags & omni::FLAG_CODEC_HEVC) != 0)) {
                queue_.push_back(std::move(pf));
            }
        }
        if (trigger_idr && request_idr_cb_) {
            request_idr_cb_();
        }
        mailbox_cv_.notify_one();
    }

    void Stop() {
        if (!running_.exchange(false)) return;
        mailbox_cv_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
        decoder_.Shutdown();
    }

    uint64_t GetDecodedFrames() const { return decoder_.GetDecodedFrames(); }
    bool IsHardwareAccelerated() const { return decoder_.IsHardwareAccelerated(); }
    std::string GetDecoderName() const { return decoder_.GetDecoderName(); }
    std::string GetAdapterName() const { return decoder_.GetAdapterName(); }

    DecoderPerfStats ConsumePerfStats() {
        DecoderPerfStats st;
        st.hardware_accelerated = decoder_.IsHardwareAccelerated();
        st.decoder_name = decoder_.GetDecoderName();
        st.adapter_name = decoder_.GetAdapterName();
        decoder_.ConsumePerfWindow(st.frames_decoded, st.avg_decode_ms);
        st.dropped_queue = dropped_queue_.exchange(0, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(mailbox_mutex_);
            st.queue_depth = queue_.size();
        }
        return st;
    }

private:
    struct PendingFrame {
        std::vector<uint8_t> data;
        uint64_t qpc_us = 0;
        uint8_t codec_flags = 0;
    };

    static bool IsIdrFrame(const std::vector<uint8_t>& buf, bool is_hevc = false) {
        return MfH264Decoder::IsIdrAnnexB(buf.data(), buf.size(), is_hevc);
    }

    void RunWorker() {
        while (running_.load(std::memory_order_relaxed)) {
            PendingFrame pf;
            {
                std::unique_lock<std::mutex> lock(mailbox_mutex_);
                mailbox_cv_.wait(lock, [this]() {
                    return !running_.load(std::memory_order_relaxed) || !queue_.empty();
                });
                if (!running_.load(std::memory_order_relaxed)) break;

                pf = std::move(queue_.front());
                queue_.pop_front();
            }

            if (!pf.data.empty()) {
                bool want_hevc  = (pf.codec_flags & omni::FLAG_CODEC_HEVC) != 0;
                bool want_hdr10 = (pf.codec_flags & omni::FLAG_HDR10_PQ) != 0;
                uint32_t target_w = decoder_.GetWidth();
                uint32_t target_h = decoder_.GetHeight();
                bool res_changed = false;
                if (!want_hevc && IsIdrFrame(pf.data, false)) {
                    uint32_t sps_w = 0, sps_h = 0;
                    if (omni::common::ParseH264SpsDimensions(pf.data.data(), pf.data.size(), sps_w, sps_h) &&
                        sps_w >= 320 && sps_h >= 240 &&
                        (sps_w != decoder_.GetWidth() || sps_h != decoder_.GetHeight())) {
                        target_w = sps_w;
                        target_h = sps_h;
                        res_changed = true;
                    }
                }
                if (want_hevc != decoder_.IsHevc() || want_hdr10 != decoder_.IsHdr10() || res_changed) {
                    OMNI_LOG_DEC(LOG_LEVEL_INFO,
                                  "[Decoder %u] Re-initializing decoder -> %ux%u (prev %ux%u, hevc=%d, hdr10=%d)",
                                  stream_id_, target_w, target_h, decoder_.GetWidth(), decoder_.GetHeight(),
                                  want_hevc ? 1 : 0, want_hdr10 ? 1 : 0);
                    decoder_.Initialize(target_w > 0 ? target_w : 1920,
                                        target_h > 0 ? target_h : 1080,
                                        want_hevc, want_hdr10);
                }
                bool is_idle_hb = (pf.codec_flags & omni::FLAG_IDLE_HEARTBEAT) != 0;
                uint8_t color_flags = pf.codec_flags & (omni::FLAG_COLOR_FULL_709 | omni::FLAG_COLOR_LIMITED_709);
                decoder_.DecodeAccessUnit(pf.data.data(), pf.data.size(), pf.qpc_us, is_idle_hb, color_flags);
            }
        }
    }

    uint32_t stream_id_ = 0;
    MfH264Decoder decoder_;
    std::thread worker_;
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> dropped_queue_{0};
    std::mutex mailbox_mutex_;
    std::condition_variable mailbox_cv_;
    std::deque<PendingFrame> queue_;
    MfH264Decoder::RequestIdrCallback request_idr_cb_;
};

} // namespace omni::client
