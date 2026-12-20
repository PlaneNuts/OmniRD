#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d11_1.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <strmif.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <emmintrin.h>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "nvEncodeAPI.h"
#include "../common/input_routing.hpp"
#include "../common/protocol.h"
#include <d3dcompiler.h>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "strmiids.lib")

namespace omni::host {

using Microsoft::WRL::ComPtr;

namespace detail {

class EncMftAsyncCallback final : public IMFAsyncCallback {
public:
    explicit EncMftAsyncCallback(IMFMediaEventGenerator* gen) : gen_(gen) {}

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
            if (met == METransformNeedInput) need_input_++;
            else if (met == METransformHaveOutput) have_output_++;
            else if (met == MEError) error_ = true;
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

    bool WaitNeedInput(int timeout_ms, bool& out_err) {
        std::unique_lock<std::mutex> lk(mu_);
        auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        cv_.wait_until(lk, dl, [this]() {
            return closed_.load(std::memory_order_relaxed) || error_ || need_input_ > 0;
        });
        out_err = error_;
        if (need_input_ > 0) { need_input_--; return true; }
        return false;
    }

    bool WaitHaveOutput(int timeout_ms, bool& out_err) {
        std::unique_lock<std::mutex> lk(mu_);
        auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        cv_.wait_until(lk, dl, [this]() {
            return closed_.load(std::memory_order_relaxed) || error_ || have_output_ > 0;
        });
        out_err = error_;
        if (have_output_ > 0) { have_output_--; return true; }
        return false;
    }

    bool ConsumeHaveOutput() {
        std::lock_guard<std::mutex> lk(mu_);
        if (have_output_ > 0) { have_output_--; return true; }
        return false;
    }

private:
    ~EncMftAsyncCallback() = default;
    std::atomic<ULONG> ref_count_{1};
    std::atomic<bool> closed_{false};
    std::mutex mu_;
    std::condition_variable cv_;
    ComPtr<IMFMediaEventGenerator> gen_;
    int need_input_ = 0;
    int have_output_ = 0;
    bool error_ = false;
};

} // namespace detail

// Callback fired when NVENC produces an encoded H.264 bitstream packet
using EncodedPacketCallback = std::function<void(
    uint32_t stream_id,
    const uint8_t* data,
    size_t size,
    uint64_t frame_id,
    uint64_t capture_qpc_us,
    bool is_keyframe)>;

// ============================================================================
// Phase 2: Zero-Latency Hardware NVENC D3D11 Encoder
// Registers D3D11_USAGE_DEFAULT textures directly with NVENC (zero CPU copies),
// configured with P1 preset, Ultra-Low-Latency tuning, CBR, 0 B-frames, and
// periodic Intra-Refresh to eliminate I-frame network bursts.
// ============================================================================
class NvencD3D11Encoder {
public:
    NvencD3D11Encoder(uint32_t stream_id) : stream_id_(stream_id) {}
    ~NvencD3D11Encoder() { Shutdown(); }

    NvencD3D11Encoder(const NvencD3D11Encoder&) = delete;
    NvencD3D11Encoder& operator=(const NvencD3D11Encoder&) = delete;

    void SetPacketCallback(EncodedPacketCallback cb) {
        packet_callback_ = std::move(cb);
    }

    void ForceIdr() {
        force_idr_.store(true, std::memory_order_release);
    }

    void SetContextMutex(std::mutex* mtx) {
        shared_ctx_mutex_ = mtx;
    }

    void SetNextFrameIdle(bool is_idle) {
        next_frame_is_idle_.store(is_idle, std::memory_order_release);
    }

    bool IsHevc() const { return is_hevc_.load(std::memory_order_acquire); }
    bool IsHdr10() const { return is_hdr10_.load(std::memory_order_acquire); }
    uint8_t GetStreamFlags() const {
        uint8_t f = 0;
        if (is_hevc_.load(std::memory_order_acquire))  f |= omni::FLAG_CODEC_HEVC;
        if (is_hdr10_.load(std::memory_order_acquire)) {
            f |= omni::FLAG_HDR10_PQ;
        } else {
            f |= sdr_color_flag_.load(std::memory_order_acquire);
        }
        if (emitting_idle_frame_.load(std::memory_order_acquire)) f |= omni::FLAG_IDLE_HEARTBEAT;
        return f;
    }

    // Probes whether the Host GPU's NVENC engine supports 10-bit HEVC Main10 encoding
    // (returns false on Maxwell Gen 1 like GTX 750 Ti, true on Pascal GTX 10-series / Turing / Ampere / Ada+).
    static bool IsHevcMain10Supported(ID3D11Device* d3d_device) {
        if (!d3d_device) return false;
        HMODULE dll = LoadLibraryA("nvEncodeAPI64.dll");
        if (!dll) return false;
        using PFN_Create = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);
        auto create_fn = reinterpret_cast<PFN_Create>(GetProcAddress(dll, "NvEncodeAPICreateInstance"));
        if (!create_fn) { FreeLibrary(dll); return false; }

        NV_ENCODE_API_FUNCTION_LIST fn = {};
        fn.version = NV_ENCODE_API_FUNCTION_LIST_VER;
        if (create_fn(&fn) != NV_ENC_SUCCESS) { FreeLibrary(dll); return false; }

        NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS sp = {};
        sp.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
        sp.device = d3d_device;
        sp.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
        sp.apiVersion = NVENCAPI_VERSION;
        void* enc = nullptr;
        if (fn.nvEncOpenEncodeSessionEx(&sp, &enc) != NV_ENC_SUCCESS || !enc) {
            FreeLibrary(dll);
            return false;
        }

        NV_ENC_CAPS_PARAM cap = {};
        cap.version = NV_ENC_CAPS_PARAM_VER;
        cap.capsToQuery = NV_ENC_CAPS_SUPPORT_10BIT_ENCODE;
        int cap_val = 0;
        bool ok = (fn.nvEncGetEncodeCaps(enc, NV_ENC_CODEC_HEVC_GUID, &cap, &cap_val) == NV_ENC_SUCCESS && cap_val != 0);
        fn.nvEncDestroyEncoder(enc);
        FreeLibrary(dll);
        return ok;
    }

    void SetEncoderBackendPreference(omni::common::EncoderBackendPreference pref) {
        encoder_pref_ = pref;
    }

    bool Initialize(ID3D11Device* d3d_device, ID3D11Texture2D* shared_gpu_texture,
                    uint32_t width, uint32_t height, uint32_t fps = 240,
                    uint32_t bitrate_bps = 35'000'000, bool allow_hevc_hdr10 = false) {
        std::lock_guard<std::mutex> lock(encode_mutex_);
        ShutdownLocked();

        if (!d3d_device || !shared_gpu_texture || width < 16 || height < 16) {
            OMNI_LOG_ENC(LOG_LEVEL_ERROR, "[Encoder %u] Invalid Initialize params (%p, %p, %ux%u)",
                          stream_id_, static_cast<void*>(d3d_device), static_cast<void*>(shared_gpu_texture), width, height);
            return false;
        }

        d3d_device_ = d3d_device;
        d3d_device_->GetImmediateContext(d3d_context_.ReleaseAndGetAddressOf());
        shared_gpu_texture_ = shared_gpu_texture;
        width_ = width;
        height_ = height;

        D3D11_TEXTURE2D_DESC src_desc = {};
        shared_gpu_texture_->GetDesc(&src_desc);
        input_is_fp16_ = (src_desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT);

        // 1. If input is FP16 HDR and client supports HEVC Main10 HDR10, try NVENC HEVC Main10 + PQ CS
        const bool force_software = (encoder_pref_ == omni::common::EncoderBackendPreference::Software);
        if (!force_software && input_is_fp16_ && allow_hevc_hdr10) {
            if (InitHdrComputePipeline(true) && TryInitNvenc(fps, bitrate_bps, true)) {
                use_mf_fallback_ = false;
                is_hevc_.store(true, std::memory_order_release);
                is_hdr10_.store(true, std::memory_order_release);
                initialized_ = true;
                OMNI_LOG_ENC(LOG_LEVEL_INFO, "[NVENC Stream %u] Initialized Hardware HEVC Main10 HDR10 Encoder (%ux%u @ %u fps, %u Mbps)",
                              stream_id_, width_, height_, fps, bitrate_bps / 1'000'000);
                return true;
            }
            // Clean up failed HDR attempt before falling back to SDR H.264
            ReleaseNvencOnlyLocked();
            ReleaseHdrComputeLocked();
        }

        // 2. If input is FP16 HDR but we're encoding SDR H.264, set up GPU tone-mapping FP16 -> BGRA8
        if (input_is_fp16_) {
            if (!InitHdrComputePipeline(false)) {
                OMNI_LOG_ENC(LOG_LEVEL_WARN, "[Encoder %u] Failed to init FP16->SDR tone-map compute shader", stream_id_);
            }
        }

        if (!force_software) {
            if (TryInitNvenc(fps, bitrate_bps, false)) {
                use_mf_fallback_ = false;
                is_hevc_.store(false, std::memory_order_release);
                is_hdr10_.store(false, std::memory_order_release);
                initialized_ = true;
                OMNI_LOG_ENC(LOG_LEVEL_INFO, "[NVENC Stream %u] Initialized Hardware H.264 Encoder (%ux%u @ %u fps, %u Mbps%s)",
                              stream_id_, width_, height_, fps, bitrate_bps / 1'000'000,
                              input_is_fp16_ ? ", FP16->SDR ToneMap" : "");
                return true;
            }
            ReleaseNvencOnlyLocked();

            // Tier 1.5: Hardware Media Foundation H.264 MFT (NVIDIA H.264 Encoder MFT / AMD AMF / Intel QSV).
            // Unlocks full 60+ FPS hardware VEnc on Maxwell Gen 1 (GTX 750 Ti), older NVIDIA drivers (<570),
            // AMD, and Intel GPUs without depending on NVENC SDK 13.1!
            if (TryInitMfHardwareEncoder(fps, bitrate_bps)) {
                use_mf_fallback_ = true;
                is_hevc_.store(false, std::memory_order_release);
                is_hdr10_.store(false, std::memory_order_release);
                initialized_ = true;
                OMNI_LOG_ENC(LOG_LEVEL_INFO, "[MF-HW Stream %u] Initialized Hardware Media Foundation H.264 Encoder '%s' (%ux%u @ %u fps, %u Mbps, zero_copy=%d)",
                              stream_id_, mf_encoder_name_.c_str(), enc_w_, enc_h_, fps, bitrate_bps / 1'000'000,
                              mf_hw_d3d11_zero_copy_ ? 1 : 0);
                return true;
            }
            ReleaseMfOnlyLocked();
        } else {
            OMNI_LOG_ENC(LOG_LEVEL_INFO, "[Encoder %u] Runtime tuning forced Software H.264 encoder (encoder=sw)", stream_id_);
        }

        std::printf("[Encoder %u] Hardware encoders unavailable; falling back to CPU Media Foundation H.264 Encoder...\n",
                    stream_id_);
        if (InitMfSoftwareFallback(fps, bitrate_bps)) {
            use_mf_fallback_ = true;
            is_hevc_.store(false, std::memory_order_release);
            is_hdr10_.store(false, std::memory_order_release);
            initialized_ = true;
            OMNI_LOG_ENC(LOG_LEVEL_INFO, "[MF-SW Stream %u] Initialized Software Media Foundation H.264 Encoder (%ux%u @ %u fps, %u Mbps)",
                          stream_id_, enc_w_, enc_h_, fps, bitrate_bps / 1'000'000);
            return true;
        }

        OMNI_LOG_ENC(LOG_LEVEL_ERROR, "[Encoder %u] Both NVENC and Media Foundation H.264 initialization failed (%ux%u)",
                      stream_id_, width, height);
        ShutdownLocked();
        return false;
    }

    bool TryInitNvenc(uint32_t fps, uint32_t bitrate_bps, bool use_hevc_hdr10 = false) {
        // 1. Dynamically load nvEncodeAPI64.dll from System32
        nvenc_dll_ = LoadLibraryA("nvEncodeAPI64.dll");
        if (!nvenc_dll_) {
            return false;
        }

        using PFN_NvEncodeAPIGetMaxSupportedVersion = NVENCSTATUS(NVENCAPI*)(uint32_t*);
        if (auto get_max_ver = reinterpret_cast<PFN_NvEncodeAPIGetMaxSupportedVersion>(
                GetProcAddress(nvenc_dll_, "NvEncodeAPIGetMaxSupportedVersion"))) {
            uint32_t max_ver = 0;
            if (get_max_ver(&max_ver) == NV_ENC_SUCCESS) {
                uint32_t drv_maj = max_ver >> 4;
                uint32_t drv_min = max_ver & 0xF;
                if (drv_maj < NVENCAPI_MAJOR_VERSION ||
                    (drv_maj == NVENCAPI_MAJOR_VERSION && drv_min < NVENCAPI_MINOR_VERSION)) {
                    OMNI_LOG_ENC(LOG_LEVEL_INFO,
                                  "[NVENC %u] Driver max NVENC API is %u.%u (SDK requires %u.%u); will use Hardware MF H.264 MFT.",
                                  stream_id_, drv_maj, drv_min, NVENCAPI_MAJOR_VERSION, NVENCAPI_MINOR_VERSION);
                    return false;
                }
            }
        }

        using PFN_NvEncodeAPICreateInstance = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);
        auto create_instance = reinterpret_cast<PFN_NvEncodeAPICreateInstance>(
            GetProcAddress(nvenc_dll_, "NvEncodeAPICreateInstance"));
        if (!create_instance) {
            OMNI_LOG_ENC(LOG_LEVEL_WARN, "[NVENC %u] Failed to locate NvEncodeAPICreateInstance", stream_id_);
            return false;
        }

        ZeroMemory(&fn_, sizeof(fn_));
        fn_.version = NV_ENCODE_API_FUNCTION_LIST_VER;
        NVENCSTATUS status = create_instance(&fn_);
        if (status != NV_ENC_SUCCESS) {
            OMNI_LOG_ENC(LOG_LEVEL_WARN, "[NVENC %u] NvEncodeAPICreateInstance failed: status=%d", stream_id_, status);
            return false;
        }

        // 2. Open DirectX 11 Encode Session
        NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS session_params = {};
        session_params.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
        session_params.device = d3d_device_.Get();
        session_params.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
        session_params.apiVersion = NVENCAPI_VERSION;

        status = fn_.nvEncOpenEncodeSessionEx(&session_params, &encoder_);
        if (status != NV_ENC_SUCCESS || !encoder_) {
            OMNI_LOG_ENC(LOG_LEVEL_WARN, "[NVENC %u] nvEncOpenEncodeSessionEx failed: status=%d", stream_id_, status);
            return false;
        }

        GUID codec_guid = use_hevc_hdr10 ? NV_ENC_CODEC_HEVC_GUID : NV_ENC_CODEC_H264_GUID;

        // 3. Query P3 (sharper desktop edges) or fallback P1 + Ultra-Low-Latency Tuning Config
        NV_ENC_PRESET_CONFIG preset_config = {};
        preset_config.version = NV_ENC_PRESET_CONFIG_VER;
        preset_config.presetCfg.version = NV_ENC_CONFIG_VER;

        GUID chosen_preset = NV_ENC_PRESET_P3_GUID;
        status = fn_.nvEncGetEncodePresetConfigEx(
            encoder_,
            codec_guid,
            chosen_preset,
            NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY,
            &preset_config);
        if (status != NV_ENC_SUCCESS) {
            chosen_preset = NV_ENC_PRESET_P1_GUID;
            status = fn_.nvEncGetEncodePresetConfigEx(
                encoder_,
                codec_guid,
                chosen_preset,
                NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY,
                &preset_config);
        }

        if (status != NV_ENC_SUCCESS) {
            std::printf("[NVENC %u] nvEncGetEncodePresetConfigEx failed: %d\n", stream_id_, status);
            return false;
        }

        encode_config_ = preset_config.presetCfg;
        encode_config_.version = NV_ENC_CONFIG_VER;
        encode_config_.profileGUID = use_hevc_hdr10
            ? NV_ENC_HEVC_PROFILE_MAIN10_GUID
            : NV_ENC_H264_PROFILE_HIGH_GUID;
        encode_config_.frameIntervalP = 1; // bf = 0 (strictly zero B-frames)
        encode_config_.gopLength = NVENC_INFINITE_GOPLENGTH;

        // Rate Control: Spatial-AQ VBR Low-Delay HQ tuned for razor-sharp desktop text + fast motion
        uint32_t eff_fps = std::clamp<uint32_t>(fps, 60, 240);
        encode_config_.rcParams.rateControlMode = NV_ENC_PARAMS_RC_VBR;
        encode_config_.rcParams.targetQuality = 15;
        encode_config_.rcParams.averageBitRate = bitrate_bps;
        encode_config_.rcParams.maxBitRate = bitrate_bps * 2;
        encode_config_.rcParams.vbvBufferSize = std::max<uint32_t>(bitrate_bps / 15, 2'000'000);
        encode_config_.rcParams.vbvInitialDelay = encode_config_.rcParams.vbvBufferSize;
        encode_config_.rcParams.enableAQ = 1;
        encode_config_.rcParams.aqStrength = 8;
        encode_config_.rcParams.enableMinQP = 1;
        encode_config_.rcParams.minQP = { 10, 12, 14 };
        encode_config_.rcParams.enableMaxQP = 1;
        encode_config_.rcParams.maxQP = { 22, 24, 28 };
        encode_config_.rcParams.lowDelayKeyFrameScale = 1;
        encode_config_.rcParams.zeroReorderDelay = 1;

        if (use_hevc_hdr10) {
            auto& hevc = encode_config_.encodeCodecConfig.hevcConfig;
            hevc.repeatSPSPPS = 1;
            hevc.idrPeriod = NVENC_INFINITE_GOPLENGTH;
            hevc.chromaFormatIDC = 1; // 4:2:0
            hevc.inputBitDepth = NV_ENC_BIT_DEPTH_10;
            hevc.outputBitDepth = NV_ENC_BIT_DEPTH_10;
            hevc.hevcVUIParameters.videoSignalTypePresentFlag = 1;
            hevc.hevcVUIParameters.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
            hevc.hevcVUIParameters.videoFullRangeFlag = 0; // Studio/limited range for PQ BT.2020
            hevc.hevcVUIParameters.colourDescriptionPresentFlag = 1;
            hevc.hevcVUIParameters.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT2020;
            hevc.hevcVUIParameters.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_SMPTE2084;
            hevc.hevcVUIParameters.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT2020_NCL;
        } else {
            // H.264 Specific: Repeat SPS/PPS headers on clean IDR keyframes & signal exact Full-Range BT.709
            // so NVENC's hardware ARGB->NV12 conversion preserves 0-255 highlights and thin light-grey UI borders.
            auto& h264 = encode_config_.encodeCodecConfig.h264Config;
            h264.repeatSPSPPS = 1;
            h264.idrPeriod = NVENC_INFINITE_GOPLENGTH;
            h264.enableIntraRefresh = 0;
            h264.sliceMode = 0;
            h264.disableDeblockingFilterIDC = 0;
            h264.chromaFormatIDC = 1;          // 4:2:0
            h264.h264VUIParameters.videoSignalTypePresentFlag = 1;
            h264.h264VUIParameters.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
            h264.h264VUIParameters.videoFullRangeFlag = 1; // Full range (0-255) for exact desktop sRGB accuracy
            h264.h264VUIParameters.colourDescriptionPresentFlag = 1;
            h264.h264VUIParameters.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
            h264.h264VUIParameters.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
            h264.h264VUIParameters.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
            sdr_color_flag_.store(omni::FLAG_COLOR_FULL_709, std::memory_order_release);
        }

        // 4. Initialize Encoder
        ZeroMemory(&init_params_, sizeof(init_params_));
        init_params_.version = NV_ENC_INITIALIZE_PARAMS_VER;
        init_params_.encodeGUID = codec_guid;
        init_params_.presetGUID = chosen_preset;
        init_params_.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
        init_params_.encodeWidth = width_;
        init_params_.encodeHeight = height_;
        init_params_.darWidth = width_;
        init_params_.darHeight = height_;
        init_params_.maxEncodeWidth = width_;
        init_params_.maxEncodeHeight = height_;
        init_params_.frameRateNum = eff_fps;
        init_params_.frameRateDen = 1;
        init_params_.enablePTD = 1; // Picture Type Decision handled by NVENC
        init_params_.encodeConfig = &encode_config_;

        status = fn_.nvEncInitializeEncoder(encoder_, &init_params_);
        if (status != NV_ENC_SUCCESS) {
            std::printf("[NVENC %u] nvEncInitializeEncoder (%s) failed: %d\n",
                        stream_id_, use_hevc_hdr10 ? "HEVC10" : "H264", status);
            return false;
        }

        // 5. Register the D3D11 Texture directly with NVENC
        ID3D11Texture2D* reg_tex = shared_gpu_texture_.Get();
        NV_ENC_BUFFER_FORMAT reg_fmt = NV_ENC_BUFFER_FORMAT_ARGB;
        if (use_hevc_hdr10 && hdr_conv_tex_) {
            reg_tex = hdr_conv_tex_.Get();
            reg_fmt = NV_ENC_BUFFER_FORMAT_ABGR10;
        } else if (input_is_fp16_ && hdr_conv_tex_) {
            reg_tex = hdr_conv_tex_.Get();
            reg_fmt = NV_ENC_BUFFER_FORMAT_ARGB;
        }

        NV_ENC_REGISTER_RESOURCE reg_res = {};
        reg_res.version = NV_ENC_REGISTER_RESOURCE_VER;
        reg_res.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
        reg_res.resourceToRegister = reg_tex;
        reg_res.width = width_;
        reg_res.height = height_;
        reg_res.pitch = 0;
        reg_res.bufferFormat = reg_fmt;
        reg_res.bufferUsage = NV_ENC_INPUT_IMAGE;

        status = fn_.nvEncRegisterResource(encoder_, &reg_res);
        if (status != NV_ENC_SUCCESS) {
            std::printf("[NVENC %u] nvEncRegisterResource failed: %d\n", stream_id_, status);
            return false;
        }
        registered_resource_ = reg_res.registeredResource;

        // 6. Allocate Output Bitstream Buffer
        NV_ENC_CREATE_BITSTREAM_BUFFER create_bs = {};
        create_bs.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
        status = fn_.nvEncCreateBitstreamBuffer(encoder_, &create_bs);
        if (status != NV_ENC_SUCCESS) {
            std::printf("[NVENC %u] nvEncCreateBitstreamBuffer failed: %d\n", stream_id_, status);
            return false;
        }
        bitstream_buffer_ = create_bs.bitstreamBuffer;

        std::printf("[NVENC %u] Initialized H.264 Hardware Encoder (%ux%u @ %u fps, %u Mbps, P1/ULL, Intra-Refresh ON)\n",
                    stream_id_, width_, height_, fps, bitrate_bps / 1'000'000);
        return true;
    }

    bool EncodeFrame(uint64_t frame_id, uint64_t capture_qpc_us) {
        std::lock_guard<std::mutex> lock(encode_mutex_);
        if (!initialized_) {
            next_frame_is_idle_.store(false, std::memory_order_release);
            emitting_idle_frame_.store(false, std::memory_order_release);
            return false;
        }
        bool is_idle = next_frame_is_idle_.exchange(false, std::memory_order_acq_rel);
        emitting_idle_frame_.store(is_idle, std::memory_order_release);

        // If input is FP16 HDR, dispatch universal GPU pixel shader (FP16 -> PQ R10G10B10A2 or SDR BGRA8)
        if (input_is_fp16_ && hdr_vs_ && hdr_ps_ && hdr_srv_ && hdr_rtv_) {
            if (shared_ctx_mutex_) {
                std::lock_guard<std::mutex> clk(*shared_ctx_mutex_);
                DispatchHdrConvertLocked();
            } else {
                DispatchHdrConvertLocked();
            }
        }

        if (use_mf_fallback_) {
            return EncodeFrameMf(frame_id, capture_qpc_us);
        }

        // 1. Map the registered D3D11 texture for NVENC hardware access
        NV_ENC_MAP_INPUT_RESOURCE map_res = {};
        map_res.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
        map_res.registeredResource = registered_resource_;

        NVENCSTATUS status = fn_.nvEncMapInputResource(encoder_, &map_res);
        if (status != NV_ENC_SUCCESS) {
            std::printf("[NVENC %u] nvEncMapInputResource failed: %d\n", stream_id_, status);
            return false;
        }

        // 2. Encode the frame
        NV_ENC_PIC_PARAMS pic_params = {};
        pic_params.version = NV_ENC_PIC_PARAMS_VER;
        pic_params.inputWidth = width_;
        pic_params.inputHeight = height_;
        pic_params.inputPitch = 0; // NVENC uses registered DirectX texture stride automatically
        pic_params.inputBuffer = map_res.mappedResource;
        pic_params.outputBitstream = bitstream_buffer_;
        pic_params.bufferFmt = map_res.mappedBufferFmt;
        pic_params.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
        pic_params.inputTimeStamp = capture_qpc_us;

        // Force IDR on first frame after (re-)initialization, Frame #1, Frame #30 settle, or on-demand (topology/client IDR request).
        bool forced_now = force_idr_.exchange(false, std::memory_order_acq_rel);
        if (session_encoded_frames_ == 0 || frame_id == 1 || frame_id == 30 || forced_now) {
            pic_params.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
        }

        status = fn_.nvEncEncodePicture(encoder_, &pic_params);

        // 3. Lock and extract encoded bitstream NALUs
        if (status == NV_ENC_SUCCESS) {
            auto t0 = std::chrono::steady_clock::now();
            NV_ENC_LOCK_BITSTREAM lock_bs = {};
            lock_bs.version = NV_ENC_LOCK_BITSTREAM_VER;
            lock_bs.outputBitstream = bitstream_buffer_;
            lock_bs.doNotWait = 0;

            if (fn_.nvEncLockBitstream(encoder_, &lock_bs) == NV_ENC_SUCCESS) {
                bool is_idr = (lock_bs.pictureType == NV_ENC_PIC_TYPE_IDR ||
                               lock_bs.pictureType == NV_ENC_PIC_TYPE_I);
                if (is_idr) {
                    emitting_idle_frame_.store(false, std::memory_order_release);
                }

                encoded_frames_++;
                session_encoded_frames_++;
                total_bytes_ += lock_bs.bitstreamSizeInBytes;
                perf_enc_frames_.fetch_add(1, std::memory_order_relaxed);
                perf_enc_bytes_.fetch_add(lock_bs.bitstreamSizeInBytes, std::memory_order_relaxed);
                uint64_t enc_us = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
                perf_enc_us_.fetch_add(enc_us, std::memory_order_relaxed);

                if (encoded_frames_ <= 5 || encoded_frames_ % 300 == 0) {
                    OMNI_LOG_ENC(LOG_LEVEL_INFO, "[NVENC Stream %u] Frame #%llu encoded: size=%u bytes, IDR=%d",
                                  stream_id_, static_cast<unsigned long long>(frame_id),
                                  lock_bs.bitstreamSizeInBytes, is_idr ? 1 : 0);
                }

                if (packet_callback_) {
                    packet_callback_(
                        stream_id_,
                        static_cast<const uint8_t*>(lock_bs.bitstreamBufferPtr),
                        lock_bs.bitstreamSizeInBytes,
                        frame_id,
                        capture_qpc_us,
                        is_idr);
                }

                fn_.nvEncUnlockBitstream(encoder_, bitstream_buffer_);
            }
        }

        // 4. Unmap input resource
        fn_.nvEncUnmapInputResource(encoder_, map_res.mappedResource);
        return (status == NV_ENC_SUCCESS);
    }

    void Shutdown() {
        std::lock_guard<std::mutex> lock(encode_mutex_);
        ShutdownLocked();
    }

    uint64_t GetEncodedFrames() const { return encoded_frames_.load(std::memory_order_relaxed); }
    uint64_t GetTotalBytes() const { return total_bytes_.load(std::memory_order_relaxed); }
    bool IsHardwareEncoder() const { return initialized_ && (!use_mf_fallback_ || mf_is_async_hw_); }
    const char* GetBackendName() const {
        if (!initialized_) return "none";
        if (!use_mf_fallback_) return is_hevc_.load(std::memory_order_acquire) ? "NVENC_HEVC10" : "NVENC_D3D11";
        if (mf_is_async_hw_) return mf_hw_d3d11_zero_copy_ ? "MF_HW_D3D11" : "MF_HW_H264";
        return "MF_SW_H264";
    }

    void ConsumePerfWindow(uint64_t& out_frames, double& out_avg_enc_ms, double& out_avg_kb) {
        out_frames = perf_enc_frames_.exchange(0, std::memory_order_relaxed);
        uint64_t total_us = perf_enc_us_.exchange(0, std::memory_order_relaxed);
        uint64_t total_b = perf_enc_bytes_.exchange(0, std::memory_order_relaxed);
        out_avg_enc_ms = (out_frames > 0) ? (static_cast<double>(total_us) / (static_cast<double>(out_frames) * 1000.0)) : 0.0;
        out_avg_kb = (out_frames > 0) ? (static_cast<double>(total_b) / (static_cast<double>(out_frames) * 1024.0)) : 0.0;
    }

    // Converts tightly-aligned or pitched BGRA32 surface directly to planar Full-Range (0-255) BT.709 NV12 using SSE2 SIMD.
    // Exact fixed-point weights (scaled by 256):
    //   Y  = ( 54*R + 183*G +  19*B + 128) >> 8                 (54+183+19 = 256 -> white=255, black=0)
    //   Cb = (-29*R -  99*G + 128*B + 128 + (128<<8)) >> 8      (-29-99+128 = 0  -> neutral grey=128)
    //   Cr = (128*R - 116*G -  12*B + 128 + (128<<8)) >> 8      (128-116-12 = 0  -> neutral grey=128)
    static void ConvertBgraToNv12Sse2(
        const uint8_t* src_bgra,
        uint32_t src_pitch,
        uint8_t* dst_nv12,
        uint32_t width,
        uint32_t height) {
        uint8_t* y_plane = dst_nv12;
        uint8_t* uv_plane = dst_nv12 + static_cast<size_t>(width) * height;

        const __m128i mask_00ff_32 = _mm_set1_epi32(0x00FF00FF);
        const __m128i mask_000000ff = _mm_set1_epi32(0x000000FF);
        const __m128i y_br_coef = _mm_set_epi16(54, 19, 54, 19, 54, 19, 54, 19);
        const __m128i y_g_coef = _mm_set_epi16(0, 183, 0, 183, 0, 183, 0, 183);
        const __m128i y_bias = _mm_set1_epi32(128);
        const __m128i u_br_coef = _mm_set_epi16(-29, 128, -29, 128, -29, 128, -29, 128);
        const __m128i u_g_coef = _mm_set_epi16(0, -99, 0, -99, 0, -99, 0, -99);
        const __m128i v_br_coef = _mm_set_epi16(128, -12, 128, -12, 128, -12, 128, -12);
        const __m128i v_g_coef = _mm_set_epi16(0, -116, 0, -116, 0, -116, 0, -116);
        const __m128i uv_bias = _mm_set1_epi32(128 + (128 << 8));
        const __m128i two_16 = _mm_set1_epi16(2);
        const __m128i zero_16 = _mm_setzero_si128();
        const __m128i max255_16 = _mm_set1_epi16(255);

        for (uint32_t y = 0; y + 1 < height; y += 2) {
            const uint8_t* row0 = src_bgra + static_cast<size_t>(y) * src_pitch;
            const uint8_t* row1 = row0 + src_pitch;
            uint8_t* y_row0 = y_plane + static_cast<size_t>(y) * width;
            uint8_t* y_row1 = y_row0 + width;
            uint8_t* uv_row = uv_plane + static_cast<size_t>(y / 2) * width;

            uint32_t x = 0;
            for (; x + 8 <= width; x += 8) {
                const __m128i p0_a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row0 + x * 4));
                const __m128i p0_b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row0 + (x + 4) * 4));
                const __m128i p1_a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row1 + x * 4));
                const __m128i p1_b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row1 + (x + 4) * 4));

                const __m128i br0_a = _mm_and_si128(p0_a, mask_00ff_32);
                const __m128i br0_b = _mm_and_si128(p0_b, mask_00ff_32);
                const __m128i br1_a = _mm_and_si128(p1_a, mask_00ff_32);
                const __m128i br1_b = _mm_and_si128(p1_b, mask_00ff_32);

                const __m128i ga0_a = _mm_srli_epi16(p0_a, 8);
                const __m128i ga0_b = _mm_srli_epi16(p0_b, 8);
                const __m128i ga1_a = _mm_srli_epi16(p1_a, 8);
                const __m128i ga1_b = _mm_srli_epi16(p1_b, 8);

                // Compute 8 Y pixels for row0 & row1
                const __m128i y0_a32 = _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(
                    _mm_madd_epi16(br0_a, y_br_coef), _mm_madd_epi16(ga0_a, y_g_coef)), y_bias), 8);
                const __m128i y0_b32 = _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(
                    _mm_madd_epi16(br0_b, y_br_coef), _mm_madd_epi16(ga0_b, y_g_coef)), y_bias), 8);
                const __m128i y1_a32 = _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(
                    _mm_madd_epi16(br1_a, y_br_coef), _mm_madd_epi16(ga1_a, y_g_coef)), y_bias), 8);
                const __m128i y1_b32 = _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(
                    _mm_madd_epi16(br1_b, y_br_coef), _mm_madd_epi16(ga1_b, y_g_coef)), y_bias), 8);

                const __m128i y0_16 = _mm_packs_epi32(y0_a32, y0_b32);
                const __m128i y1_16 = _mm_packs_epi32(y1_a32, y1_b32);
                _mm_storel_epi64(reinterpret_cast<__m128i*>(y_row0 + x), _mm_packus_epi16(y0_16, y0_16));
                _mm_storel_epi64(reinterpret_cast<__m128i*>(y_row1 + x), _mm_packus_epi16(y1_16, y1_16));

                // 2x2 downsample B/G/R cleanly into four 16-bit averages per channel
                const __m128i br_vsum_a = _mm_add_epi16(br0_a, br1_a);
                const __m128i br_vsum_b = _mm_add_epi16(br0_b, br1_b);
                const __m128i br_q_a = _mm_add_epi16(br_vsum_a, _mm_srli_si128(br_vsum_a, 4));
                const __m128i br_q_b = _mm_add_epi16(br_vsum_b, _mm_srli_si128(br_vsum_b, 4));
                const __m128i br_sum4 = _mm_castps_si128(_mm_shuffle_ps(
                    _mm_castsi128_ps(br_q_a), _mm_castsi128_ps(br_q_b), _MM_SHUFFLE(2, 0, 2, 0)));
                const __m128i br_avg = _mm_srli_epi16(_mm_add_epi16(br_sum4, two_16), 2);

                const __m128i g0_a = _mm_and_si128(ga0_a, mask_000000ff);
                const __m128i g0_b = _mm_and_si128(ga0_b, mask_000000ff);
                const __m128i g1_a = _mm_and_si128(ga1_a, mask_000000ff);
                const __m128i g1_b = _mm_and_si128(ga1_b, mask_000000ff);
                const __m128i g_vsum_a = _mm_add_epi16(g0_a, g1_a);
                const __m128i g_vsum_b = _mm_add_epi16(g0_b, g1_b);
                const __m128i g_q_a = _mm_add_epi16(g_vsum_a, _mm_srli_si128(g_vsum_a, 4));
                const __m128i g_q_b = _mm_add_epi16(g_vsum_b, _mm_srli_si128(g_vsum_b, 4));
                const __m128i g_sum4 = _mm_castps_si128(_mm_shuffle_ps(
                    _mm_castsi128_ps(g_q_a), _mm_castsi128_ps(g_q_b), _MM_SHUFFLE(2, 0, 2, 0)));
                const __m128i g_avg = _mm_srli_epi16(_mm_add_epi16(g_sum4, two_16), 2);

                const __m128i u32 = _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(
                    _mm_madd_epi16(br_avg, u_br_coef), _mm_madd_epi16(g_avg, u_g_coef)), uv_bias), 8);
                const __m128i v32 = _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(
                    _mm_madd_epi16(br_avg, v_br_coef), _mm_madd_epi16(g_avg, v_g_coef)), uv_bias), 8);

                const __m128i u16 = _mm_min_epi16(_mm_max_epi16(_mm_packs_epi32(u32, u32), zero_16), max255_16);
                const __m128i v16 = _mm_min_epi16(_mm_max_epi16(_mm_packs_epi32(v32, v32), zero_16), max255_16);
                const __m128i uv16 = _mm_or_si128(u16, _mm_slli_epi16(v16, 8));
                _mm_storel_epi64(reinterpret_cast<__m128i*>(uv_row + x), uv16);
            }

            // Scalar tail if width is not a multiple of 8
            for (; x + 1 < width; x += 2) {
                int b0 = row0[x * 4 + 0], g0 = row0[x * 4 + 1], r0 = row0[x * 4 + 2];
                int b1 = row0[(x + 1) * 4 + 0], g1 = row0[(x + 1) * 4 + 1], r1 = row0[(x + 1) * 4 + 2];
                int b2 = row1[x * 4 + 0], g2 = row1[x * 4 + 1], r2 = row1[x * 4 + 2];
                int b3 = row1[(x + 1) * 4 + 0], g3 = row1[(x + 1) * 4 + 1], r3 = row1[(x + 1) * 4 + 2];

                y_row0[x]     = static_cast<uint8_t>(std::clamp((54 * r0 + 183 * g0 + 19 * b0 + 128) >> 8, 0, 255));
                y_row0[x + 1] = static_cast<uint8_t>(std::clamp((54 * r1 + 183 * g1 + 19 * b1 + 128) >> 8, 0, 255));
                y_row1[x]     = static_cast<uint8_t>(std::clamp((54 * r2 + 183 * g2 + 19 * b2 + 128) >> 8, 0, 255));
                y_row1[x + 1] = static_cast<uint8_t>(std::clamp((54 * r3 + 183 * g3 + 19 * b3 + 128) >> 8, 0, 255));

                int r_avg = (r0 + r1 + r2 + r3 + 2) >> 2;
                int g_avg = (g0 + g1 + g2 + g3 + 2) >> 2;
                int b_avg = (b0 + b1 + b2 + b3 + 2) >> 2;
                uv_row[x]     = static_cast<uint8_t>(std::clamp(((-29 * r_avg - 99 * g_avg + 128 * b_avg + 128) >> 8) + 128, 0, 255));
                uv_row[x + 1] = static_cast<uint8_t>(std::clamp(((128 * r_avg - 116 * g_avg - 12 * b_avg + 128) >> 8) + 128, 0, 255));
            }
        }
    }

private:
    void ReleaseNvencOnlyLocked() {
        if (encoder_) {
            if (registered_resource_) {
                fn_.nvEncUnregisterResource(encoder_, registered_resource_);
                registered_resource_ = nullptr;
            }
            if (bitstream_buffer_) {
                fn_.nvEncDestroyBitstreamBuffer(encoder_, bitstream_buffer_);
                bitstream_buffer_ = nullptr;
            }
            fn_.nvEncDestroyEncoder(encoder_);
            encoder_ = nullptr;
        }
        if (nvenc_dll_) {
            FreeLibrary(nvenc_dll_);
            nvenc_dll_ = nullptr;
        }
    }

    void ReleaseHdrComputeLocked() {
        hdr_vs_.Reset();
        hdr_ps_.Reset();
        hdr_srv_.Reset();
        hdr_rtv_.Reset();
        hdr_conv_tex_.Reset();
    }

    // Universal D3D11 Fullscreen-Triangle Pixel Shader (D3D11_BIND_RENDER_TARGET):
    // Works on 100% of Feature Level 10_0+ GPUs (including GTX 750 Ti / Maxwell Gen 1)
    // for both DXGI_FORMAT_R10G10B10A2_UNORM (HDR10 PQ) and DXGI_FORMAT_B8G8R8A8_UNORM (SDR tone-map).
    bool InitHdrComputePipeline(bool output_hdr10_pq) {
        ReleaseHdrComputeLocked();
        if (!d3d_device_ || !shared_gpu_texture_) return false;

        HMODULE hCompiler = LoadLibraryA("d3dcompiler_47.dll");
        if (!hCompiler) return false;
        // Keep d3dcompiler_47.dll mapped until AFTER vs_blob/ps_blob/err_blob are used and Released!
        // Unloading before ID3DBlob::GetBufferSize/Release causes 0xC0000005 access violation when
        // d3dcompiler_47.dll had refcount 1 (e.g. MttVDD FP16 displays on Hosts without prior loader ref).
        struct CompilerDllGuard {
            HMODULE mod = nullptr;
            ~CompilerDllGuard() { if (mod) FreeLibrary(mod); }
        } compiler_guard{ hCompiler };

        using PfnD3DCompile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*,
                                               ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
        auto pCompile = reinterpret_cast<PfnD3DCompile>(GetProcAddress(hCompiler, "D3DCompile"));
        if (!pCompile) {
            return false;
        }

        static const char* kHlslVs = R"HLSL(
struct VSOut { float4 pos : SV_Position; };
VSOut main(uint vid : SV_VertexID) {
    VSOut o;
    float2 p = float2((vid == 1) ? 3.0f : -1.0f, (vid == 2) ? -3.0f : 1.0f);
    o.pos = float4(p, 0.0f, 1.0f);
    return o;
}
)HLSL";

        // Pixel shader: scRGB linear FP16 (1.0 = 80 nits) -> BT.2020 SMPTE 2084 PQ (R10G10B10A2_UNORM)
        static const char* kHlslPsPq = R"HLSL(
Texture2D<float4> srcTex : register(t0);
float3 LinearToPQ(float3 L) {
    float3 y = max(L * 0.008f, 0.0f);
    const float m1 = 0.1593017578125f;
    const float m2 = 78.84375f;
    const float c1 = 0.8359375f;
    const float c2 = 18.8515625f;
    const float c3 = 18.6875f;
    float3 ym1 = pow(y, m1);
    return pow((c1 + c2 * ym1) / (1.0f + c3 * ym1), m2);
}
float4 main(float4 pos : SV_Position) : SV_Target {
    int3 coord = int3(int(pos.x), int(pos.y), 0);
    float3 rgb709 = max(srcTex.Load(coord).rgb, 0.0f);
    float3 rgb2020;
    rgb2020.r = dot(rgb709, float3(0.6274040f, 0.3292820f, 0.0433136f));
    rgb2020.g = dot(rgb709, float3(0.0690970f, 0.9195400f, 0.0113612f));
    rgb2020.b = dot(rgb709, float3(0.0163916f, 0.0880132f, 0.8955950f));
    return float4(saturate(LinearToPQ(rgb2020)), 1.0f);
}
)HLSL";

        // Pixel shader: scRGB linear FP16 -> Reinhard tone-mapped sRGB (BGRA8_UNORM)
        static const char* kHlslPsSdr = R"HLSL(
Texture2D<float4> srcTex : register(t0);
float3 LinearToSRGB(float3 c) {
    c = saturate(c);
    float3 lo = c * 12.92f;
    float3 hi = 1.055f * pow(c, 1.0f / 2.4f) - 0.055f;
    return lerp(lo, hi, step(0.0031308f, c));
}
float4 main(float4 pos : SV_Position) : SV_Target {
    int3 coord = int3(int(pos.x), int(pos.y), 0);
    float3 rgb = max(srcTex.Load(coord).rgb, 0.0f);
    float3 mapped = rgb / (1.0f + rgb * 0.35f);
    return float4(LinearToSRGB(mapped), 1.0f);
}
)HLSL";

        ComPtr<ID3DBlob> vs_blob, ps_blob, err_blob;
        HRESULT hr_vs = pCompile(kHlslVs, std::strlen(kHlslVs), "hdr_vs", nullptr, nullptr, "main", "vs_4_0",
                                 D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, vs_blob.GetAddressOf(), err_blob.GetAddressOf());
        const char* ps_src = output_hdr10_pq ? kHlslPsPq : kHlslPsSdr;
        HRESULT hr_ps = pCompile(ps_src, std::strlen(ps_src), "hdr_ps", nullptr, nullptr, "main", "ps_4_0",
                                 D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, ps_blob.GetAddressOf(), err_blob.ReleaseAndGetAddressOf());
        if (FAILED(hr_vs) || !vs_blob || FAILED(hr_ps) || !ps_blob) return false;

        if (FAILED(d3d_device_->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, hdr_vs_.GetAddressOf())) ||
            FAILED(d3d_device_->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, hdr_ps_.GetAddressOf()))) {
            ReleaseHdrComputeLocked();
            return false;
        }

        D3D11_TEXTURE2D_DESC out_desc = {};
        out_desc.Width = width_;
        out_desc.Height = height_;
        out_desc.MipLevels = 1;
        out_desc.ArraySize = 1;
        out_desc.Format = output_hdr10_pq ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
        out_desc.SampleDesc.Count = 1;
        out_desc.Usage = D3D11_USAGE_DEFAULT;
        out_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(d3d_device_->CreateTexture2D(&out_desc, nullptr, hdr_conv_tex_.GetAddressOf()))) {
            ReleaseHdrComputeLocked();
            return false;
        }
        if (FAILED(d3d_device_->CreateShaderResourceView(shared_gpu_texture_.Get(), nullptr, hdr_srv_.GetAddressOf())) ||
            FAILED(d3d_device_->CreateRenderTargetView(hdr_conv_tex_.Get(), nullptr, hdr_rtv_.GetAddressOf()))) {
            ReleaseHdrComputeLocked();
            return false;
        }
        return true;
    }

    void DispatchHdrConvertLocked() {
        D3D11_VIEWPORT vp = {};
        vp.Width = static_cast<FLOAT>(width_);
        vp.Height = static_cast<FLOAT>(height_);
        vp.MaxDepth = 1.0f;

        ID3D11RenderTargetView* rtvs[1] = { hdr_rtv_.Get() };
        ID3D11ShaderResourceView* srvs[1] = { hdr_srv_.Get() };
        d3d_context_->IASetInputLayout(nullptr);
        d3d_context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        d3d_context_->RSSetState(nullptr);
        d3d_context_->RSSetViewports(1, &vp);
        d3d_context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
        d3d_context_->OMSetDepthStencilState(nullptr, 0);
        d3d_context_->OMSetRenderTargets(1, rtvs, nullptr);
        d3d_context_->VSSetShader(hdr_vs_.Get(), nullptr, 0);
        d3d_context_->PSSetShader(hdr_ps_.Get(), nullptr, 0);
        d3d_context_->PSSetShaderResources(0, 1, srvs);
        d3d_context_->Draw(3, 0);

        ID3D11ShaderResourceView* null_srv[1] = { nullptr };
        ID3D11RenderTargetView* null_rtv[1] = { nullptr };
        d3d_context_->PSSetShaderResources(0, 1, null_srv);
        d3d_context_->OMSetRenderTargets(1, null_rtv, nullptr);
    }

    void ReleaseMfOnlyLocked() {
        if (mf_async_cb_) {
            mf_async_cb_->Close();
            mf_async_cb_.Reset();
        }
        mf_event_gen_.Reset();
        mf_is_async_hw_ = false;
        mf_hw_d3d11_zero_copy_ = false;
        mf_encoder_name_.clear();
        mf_dxgi_mgr_.Reset();
        vp_in_view_.Reset();
        for (size_t i = 0; i < kNv12RingSize; ++i) {
            vp_out_views_[i].Reset();
            nv12_gpu_ring_[i].Reset();
        }
        nv12_ring_idx_ = 0;
        video_proc_.Reset();
        video_proc_enum_.Reset();
        video_ctx_.Reset();
        video_dev_.Reset();
        mf_codec_api_.Reset();
        mf_in_sample_.Reset();
        mf_in_buf_.Reset();
        mf_out_sample_.Reset();
        mf_out_buf_.Reset();
        if (mf_encoder_) {
            mf_encoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            mf_encoder_.Reset();
        }
        if (mf_started_) {
            MFShutdown();
            mf_started_ = false;
        }
        sps_pps_header_.clear();
        nv12_buf_.clear();
        staging_texture_.Reset();
    }

    void ShutdownLocked() {
        initialized_ = false;
        session_encoded_frames_ = 0;
        use_mf_fallback_ = false;
        input_is_fp16_ = false;
        is_hevc_.store(false, std::memory_order_release);
        is_hdr10_.store(false, std::memory_order_release);

        ReleaseNvencOnlyLocked();
        ReleaseHdrComputeLocked();
        ReleaseMfOnlyLocked();
        shared_gpu_texture_.Reset();
        d3d_context_.Reset();
        d3d_device_.Reset();
    }

    bool TryInitMfHardwareEncoder(uint32_t fps, uint32_t bitrate_bps) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(MFStartup(MF_VERSION))) return false;
        mf_started_ = true;

        uint32_t mf_fps = std::clamp<uint32_t>(fps, 30, 60);
        enc_w_ = width_ & ~1u;
        enc_h_ = height_ & ~1u;
        if (enc_w_ < 16 || enc_h_ < 16) return false;

        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = enc_w_;
        desc.Height = enc_h_;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(d3d_device_->CreateTexture2D(&desc, nullptr, staging_texture_.GetAddressOf()))) {
            return false;
        }

        MFT_REGISTER_TYPE_INFO in_info  = { MFMediaType_Video, MFVideoFormat_NV12 };
        MFT_REGISTER_TYPE_INFO out_info = { MFMediaType_Video, MFVideoFormat_H264 };

        IMFActivate** activates = nullptr;
        UINT32 count = 0;
        HRESULT hr = MFTEnumEx(
            MFT_CATEGORY_VIDEO_ENCODER,
            MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
            &in_info, &out_info, &activates, &count);
        if (FAILED(hr) || count == 0) return false;

        bool bound = false;
        for (UINT32 i = 0; i < count && !bound; ++i) {
            WCHAR wname[256] = {};
            activates[i]->GetString(MFT_FRIENDLY_NAME_Attribute, wname, 256, nullptr);
            char name_utf8[256] = {};
            WideCharToMultiByte(CP_UTF8, 0, wname, -1, name_utf8, sizeof(name_utf8), nullptr, nullptr);

            ComPtr<IMFTransform> mft;
            if (FAILED(activates[i]->ActivateObject(IID_PPV_ARGS(mft.GetAddressOf()))) || !mft) continue;

            ComPtr<IMFAttributes> attrs;
            UINT32 d3d11_aware = 0;
            if (SUCCEEDED(mft->GetAttributes(attrs.GetAddressOf())) && attrs) {
                UINT32 is_async = 0;
                if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &is_async)) && is_async) {
                    attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
                }
                attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
                attrs->GetUINT32(MF_SA_D3D11_AWARE, &d3d11_aware);
            }

            // Try binding D3D11 Device Manager + GPU VideoProcessor (BGRA->NV12 in VRAM, zero CPU copy!)
            bool zero_copy_ready = false;
            if (d3d11_aware && d3d_device_) {
                ComPtr<ID3D10Multithread> mt;
                if (SUCCEEDED(d3d_device_.As(&mt)) && mt) {
                    mt->SetMultithreadProtected(TRUE);
                }
                HMODULE hMfPlat = GetModuleHandleA("mfplat.dll");
                if (!hMfPlat) hMfPlat = LoadLibraryA("mfplat.dll");
                using PFN_MFCreateDXGIDeviceManager = HRESULT(WINAPI*)(UINT*, IMFDXGIDeviceManager**);
                auto pCreateMgr = hMfPlat ? reinterpret_cast<PFN_MFCreateDXGIDeviceManager>(
                    GetProcAddress(hMfPlat, "MFCreateDXGIDeviceManager")) : nullptr;
                ComPtr<IMFDXGIDeviceManager> mgr;
                UINT reset_tok = 0;
                if (pCreateMgr && SUCCEEDED(pCreateMgr(&reset_tok, mgr.GetAddressOf())) && mgr &&
                    SUCCEEDED(mgr->ResetDevice(d3d_device_.Get(), reset_tok)) &&
                    SUCCEEDED(mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(mgr.Get())))) {
                    if (InitGpuBgraToNv12VideoProcessor()) {
                        mf_dxgi_mgr_ = mgr;
                        zero_copy_ready = true;
                    }
                }
            }

            ComPtr<ICodecAPI> capi;
            auto apply_mf_hw_capi = [&](ICodecAPI* api) {
                if (!api) return;
                VARIANT v_low = {}; v_low.vt = VT_BOOL; v_low.boolVal = VARIANT_TRUE;
                api->SetValue(&CODECAPI_AVLowLatencyMode, &v_low);
                VARIANT v_bf = {}; v_bf.vt = VT_UI4; v_bf.ulVal = 0;
                api->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &v_bf);
                VARIANT v_gop = {}; v_gop.vt = VT_UI4; v_gop.ulVal = 3600; // 60s GOP avoids 5s 678KB IDR stalls; client requests IDR on any gap
                api->SetValue(&CODECAPI_AVEncMPVGOPSize, &v_gop);
                VARIANT v_qvs = {}; v_qvs.vt = VT_UI4; v_qvs.ulVal = 0; // Ultra-low latency speed bias
                api->SetValue(&CODECAPI_AVEncCommonQualityVsSpeed, &v_qvs);

                // Prefer Quality-mode VBR (Quality=86 + MaxQP=26) so static desktops emit tiny P-skip frames (<0.1 Mbps)
                // while subtle 1px light-grey UI borders (#DEE2E6) and pale section headers stay crisp instead of washing to white.
                VARIANT v_rc = {}; v_rc.vt = VT_UI4; v_rc.ulVal = eAVEncCommonRateControlMode_Quality;
                if (SUCCEEDED(api->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v_rc))) {
                    VARIANT v_qual = {}; v_qual.vt = VT_UI4; v_qual.ulVal = 86;
                    api->SetValue(&CODECAPI_AVEncCommonQuality, &v_qual);
                    VARIANT v_max = {}; v_max.vt = VT_UI4; v_max.ulVal = bitrate_bps;
                    api->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &v_max);
                } else {
                    v_rc.ulVal = eAVEncCommonRateControlMode_PeakConstrainedVBR;
                    if (FAILED(api->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v_rc))) {
                        v_rc.ulVal = eAVEncCommonRateControlMode_CBR;
                        api->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v_rc);
                    }
                    VARIANT v_qual = {}; v_qual.vt = VT_UI4; v_qual.ulVal = 86;
                    api->SetValue(&CODECAPI_AVEncCommonQuality, &v_qual);
                    VARIANT v_br = {}; v_br.vt = VT_UI4;
                    v_br.ulVal = std::clamp<UINT32>(bitrate_bps / 5, 4'000'000u, 10'000'000u);
                    api->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v_br);
                    VARIANT v_max = {}; v_max.vt = VT_UI4; v_max.ulVal = bitrate_bps;
                    api->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &v_max);
                }
                VARIANT v_max_qp = {}; v_max_qp.vt = VT_UI4; v_max_qp.ulVal = 26;
                api->SetValue(&CODECAPI_AVEncVideoMaxQP, &v_max_qp);
                VARIANT v_buf = {}; v_buf.vt = VT_UI4; v_buf.ulVal = std::max<UINT32>(bitrate_bps / 5, 4'000'000u);
                api->SetValue(&CODECAPI_AVEncCommonBufferSize, &v_buf);
            };
            if (SUCCEEDED(mft.As(&capi)) && capi) {
                apply_mf_hw_capi(capi.Get());
            }

            if (!zero_copy_ready) {
                sdr_color_flag_.store(omni::FLAG_COLOR_FULL_709, std::memory_order_release);
            }
            const bool use_full_range_709 = (sdr_color_flag_.load(std::memory_order_acquire) == omni::FLAG_COLOR_FULL_709);
            auto set_bt709_attrs = [&](IMFMediaType* mt) {
                if (!mt) return;
                mt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, use_full_range_709 ? MFNominalRange_0_255 : MFNominalRange_16_235);
                mt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
                mt->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
                mt->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
            };

            ComPtr<IMFMediaType> out_type;
            MFCreateMediaType(out_type.GetAddressOf());
            out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            out_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
            out_type->SetUINT32(MF_MT_AVG_BITRATE, bitrate_bps);
            out_type->SetUINT32(MF_MT_MAX_KEYFRAME_SPACING, 3600);
            out_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            out_type->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
            MFSetAttributeSize(out_type.Get(), MF_MT_FRAME_SIZE, enc_w_, enc_h_);
            MFSetAttributeRatio(out_type.Get(), MF_MT_FRAME_RATE, mf_fps, 1);
            MFSetAttributeRatio(out_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            set_bt709_attrs(out_type.Get());
            if (FAILED(mft->SetOutputType(0, out_type.Get(), 0))) {
                out_type->DeleteItem(MF_MT_VIDEO_NOMINAL_RANGE);
                out_type->DeleteItem(MF_MT_YUV_MATRIX);
                out_type->DeleteItem(MF_MT_VIDEO_PRIMARIES);
                out_type->DeleteItem(MF_MT_TRANSFER_FUNCTION);
                if (FAILED(mft->SetOutputType(0, out_type.Get(), 0))) continue;
            }

            ComPtr<IMFMediaType> in_type;
            MFCreateMediaType(in_type.GetAddressOf());
            in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            in_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
            in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            MFSetAttributeSize(in_type.Get(), MF_MT_FRAME_SIZE, enc_w_, enc_h_);
            MFSetAttributeRatio(in_type.Get(), MF_MT_FRAME_RATE, mf_fps, 1);
            MFSetAttributeRatio(in_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            set_bt709_attrs(in_type.Get());
            if (FAILED(mft->SetInputType(0, in_type.Get(), 0))) {
                in_type->DeleteItem(MF_MT_VIDEO_NOMINAL_RANGE);
                in_type->DeleteItem(MF_MT_YUV_MATRIX);
                in_type->DeleteItem(MF_MT_VIDEO_PRIMARIES);
                in_type->DeleteItem(MF_MT_TRANSFER_FUNCTION);
                if (FAILED(mft->SetInputType(0, in_type.Get(), 0))) continue;
            }

            // Re-assert strict 0-B-frame / VBR / GOP settings AFTER media type negotiation
            // so hardware MFT drivers (e.g. NVIDIA Maxwell H.264 MFT) never revert to 30 Mbps filler or 300-frame GOP.
            apply_mf_hw_capi(capi.Get());

            ComPtr<IMFMediaEventGenerator> ev_gen;
            if (FAILED(mft.As(&ev_gen)) || !ev_gen) continue;

            ComPtr<detail::EncMftAsyncCallback> cb;
            cb.Attach(new detail::EncMftAsyncCallback(ev_gen.Get()));
            if (FAILED(ev_gen->BeginGetEvent(cb.Get(), nullptr))) {
                cb->Close();
                continue;
            }

            mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
            mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

            mf_encoder_ = mft;
            mf_codec_api_ = capi;
            mf_event_gen_ = ev_gen;
            mf_async_cb_ = cb;
            mf_is_async_hw_ = true;
            mf_hw_d3d11_zero_copy_ = zero_copy_ready;
            mf_encoder_name_ = name_utf8[0] ? std::string(name_utf8) : "Hardware H.264 MFT";
            if (!zero_copy_ready) {
                nv12_buf_.resize(static_cast<size_t>(enc_w_) * enc_h_ * 3 / 2);
            }
            bound = true;
        }

        for (UINT32 i = 0; i < count; ++i) activates[i]->Release();
        CoTaskMemFree(activates);
        return bound;
    }

    bool InitMfSoftwareFallback(uint32_t fps, uint32_t bitrate_bps) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(MFStartup(MF_VERSION))) return false;
        mf_started_ = true;

        // Windows Media Foundation H.264 software encoder (CLSID_CMSH264EncoderMFT) enforces
        // H.264 Level 5.1 MaxMBPS limits (max 60 FPS media type attribute at 1920x1080).
        // Clamp media type attribute to 60 FPS so SetOutputType/SetInputType never fail with MF_E_INVALIDMEDIATYPE!
        uint32_t mf_fps = std::clamp<uint32_t>(fps, 30, 60);

        // H.264 NV12 requires even dimensions; crop odd edges (e.g. 1578x795 Hyper-V window) to prevent MF_E_INVALIDMEDIATYPE
        enc_w_ = width_ & ~1u;
        enc_h_ = height_ & ~1u;
        if (enc_w_ < 16 || enc_h_ < 16) return false;

        // Allocate CPU-readable staging texture for VM fallback
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = enc_w_;
        desc.Height = enc_h_;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(d3d_device_->CreateTexture2D(&desc, nullptr, staging_texture_.GetAddressOf()))) {
            return false;
        }

        MFT_REGISTER_TYPE_INFO in_info = { MFMediaType_Video, MFVideoFormat_NV12 };
        MFT_REGISTER_TYPE_INFO out_info = { MFMediaType_Video, MFVideoFormat_H264 };

        IMFActivate** activates = nullptr;
        UINT32 count = 0;
        HRESULT hr = MFTEnumEx(
            MFT_CATEGORY_VIDEO_ENCODER,
            MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
            &in_info, &out_info, &activates, &count);

        if (FAILED(hr) || count == 0) return false;
        hr = activates[0]->ActivateObject(IID_PPV_ARGS(mf_encoder_.GetAddressOf()));
        for (UINT32 i = 0; i < count; ++i) activates[i]->Release();
        CoTaskMemFree(activates);
        if (FAILED(hr) || !mf_encoder_) return false;

        ComPtr<IMFAttributes> attrs;
        if (SUCCEEDED(mf_encoder_->GetAttributes(attrs.GetAddressOf())) && attrs) {
            UINT32 is_async = 0;
            if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &is_async)) && is_async) {
                attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
            }
            attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
        }

        // Configure ICodecAPI for strict Ultra-Low-Latency, 0 B-Frames, High Crispness Quality, and GOP=30
        if (SUCCEEDED(mf_encoder_.As(&mf_codec_api_)) && mf_codec_api_) {
            VARIANT v_low_lat = {};
            v_low_lat.vt = VT_BOOL;
            v_low_lat.boolVal = VARIANT_TRUE;
            mf_codec_api_->SetValue(&CODECAPI_AVLowLatencyMode, &v_low_lat);

            VARIANT v_bframes = {};
            v_bframes.vt = VT_UI4;
            v_bframes.ulVal = 0;
            mf_codec_api_->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &v_bframes);

            VARIANT v_gop = {};
            v_gop.vt = VT_UI4;
            v_gop.ulVal = 150; // Crisp keyframe cadence (~2.5-5s) so AD desktop/logon clears quickly without stalling
            mf_codec_api_->SetValue(&CODECAPI_AVEncMPVGOPSize, &v_gop);

            VARIANT v_qvs = {};
            v_qvs.vt = VT_UI4;
            v_qvs.ulVal = 30; // Low-latency speed bias so CPU fallback stays >=60 FPS at 1080p
            mf_codec_api_->SetValue(&CODECAPI_AVEncCommonQualityVsSpeed, &v_qvs);

            VARIANT v_threads = {};
            v_threads.vt = VT_UI4;
            unsigned int hw_thr = std::thread::hardware_concurrency();
            v_threads.ulVal = std::clamp<UINT32>(hw_thr / 2u, 4u, 8u);
            mf_codec_api_->SetValue(&CODECAPI_AVEncNumWorkerThreads, &v_threads);

            // Peak-constrained VBR + 250ms VBV buffer: keeps static desktops low-bandwidth (<1 Mbps)
            // while absorbing fast YouTube/game cuts cleanly without horizontal macroblock QP spikes.
            uint32_t mf_bitrate = std::clamp<uint32_t>(bitrate_bps, 10'000'000, 32'000'000);
            VARIANT v_rc = {};
            v_rc.vt = VT_UI4;
            v_rc.ulVal = 2; // eAVEncCommonRateControlMode_PeakConstrainedVBR
            mf_codec_api_->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v_rc);

            VARIANT v_qual = {};
            v_qual.vt = VT_UI4;
            v_qual.ulVal = 88;
            mf_codec_api_->SetValue(&CODECAPI_AVEncCommonQuality, &v_qual);

            VARIANT v_mean = {};
            v_mean.vt = VT_UI4;
            v_mean.ulVal = mf_bitrate;
            mf_codec_api_->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v_mean);

            VARIANT v_max = {};
            v_max.vt = VT_UI4;
            v_max.ulVal = mf_bitrate + mf_bitrate / 2;
            mf_codec_api_->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &v_max);

            VARIANT v_buf = {};
            v_buf.vt = VT_UI4;
            v_buf.ulVal = mf_bitrate / 4; // 250ms VBV headroom for clean video playback
            mf_codec_api_->SetValue(&CODECAPI_AVEncCommonBufferSize, &v_buf);

            VARIANT v_cabac = {};
            v_cabac.vt = VT_BOOL;
            v_cabac.boolVal = VARIANT_TRUE;
            mf_codec_api_->SetValue(&CODECAPI_AVEncH264CABACEnable, &v_cabac);
        }

        uint32_t vm_bitrate = std::clamp<uint32_t>(bitrate_bps, 10'000'000, 32'000'000);

        sdr_color_flag_.store(omni::FLAG_COLOR_FULL_709, std::memory_order_release);
        // Configure Output Type (H.264 High Profile with 0 B-frame delay for crisp desktop text)
        ComPtr<IMFMediaType> out_type;
        MFCreateMediaType(out_type.GetAddressOf());
        out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        out_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        out_type->SetUINT32(MF_MT_AVG_BITRATE, vm_bitrate);
        MFSetAttributeSize(out_type.Get(), MF_MT_FRAME_SIZE, enc_w_, enc_h_);
        MFSetAttributeRatio(out_type.Get(), MF_MT_FRAME_RATE, mf_fps, 1);
        out_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        out_type->SetUINT32(MF_MT_MPEG2_PROFILE, 100); // eAVEncH264VProfile_High
        out_type->SetUINT32(MF_MT_MAX_KEYFRAME_SPACING, 150);
        out_type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_0_255);
        out_type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        out_type->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        out_type->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        if (FAILED(mf_encoder_->SetOutputType(0, out_type.Get(), 0))) {
            out_type->DeleteItem(MF_MT_VIDEO_NOMINAL_RANGE);
            out_type->DeleteItem(MF_MT_YUV_MATRIX);
            out_type->DeleteItem(MF_MT_VIDEO_PRIMARIES);
            out_type->DeleteItem(MF_MT_TRANSFER_FUNCTION);
            if (FAILED(mf_encoder_->SetOutputType(0, out_type.Get(), 0))) {
                out_type->SetUINT32(MF_MT_MPEG2_PROFILE, 66); // Fallback to Baseline if High not supported
                if (FAILED(mf_encoder_->SetOutputType(0, out_type.Get(), 0))) return false;
            }
        }

        // Configure Input Type (NV12 Full-Range BT.709)
        ComPtr<IMFMediaType> in_type;
        MFCreateMediaType(in_type.GetAddressOf());
        in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        in_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        MFSetAttributeSize(in_type.Get(), MF_MT_FRAME_SIZE, enc_w_, enc_h_);
        MFSetAttributeRatio(in_type.Get(), MF_MT_FRAME_RATE, mf_fps, 1);
        in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        in_type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_0_255);
        in_type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        in_type->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        in_type->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        if (FAILED(mf_encoder_->SetInputType(0, in_type.Get(), 0))) {
            in_type->DeleteItem(MF_MT_VIDEO_NOMINAL_RANGE);
            in_type->DeleteItem(MF_MT_YUV_MATRIX);
            in_type->DeleteItem(MF_MT_VIDEO_PRIMARIES);
            in_type->DeleteItem(MF_MT_TRANSFER_FUNCTION);
            if (FAILED(mf_encoder_->SetInputType(0, in_type.Get(), 0))) return false;
        }

        // Extract SPS/PPS sequence header if exposed by MFT output media type
        ComPtr<IMFMediaType> cur_out;
        if (SUCCEEDED(mf_encoder_->GetOutputCurrentType(0, cur_out.GetAddressOf())) && cur_out) {
            UINT32 seq_len = 0;
            if (SUCCEEDED(cur_out->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &seq_len)) && seq_len > 0) {
                sps_pps_header_.resize(seq_len);
                cur_out->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, sps_pps_header_.data(), seq_len, &seq_len);
            }
        }

        mf_encoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        mf_encoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

        DWORD nv12_bytes = static_cast<DWORD>(static_cast<size_t>(enc_w_) * enc_h_ * 3 / 2);
        nv12_buf_.resize(nv12_bytes);
        if (SUCCEEDED(MFCreateMemoryBuffer(nv12_bytes, mf_in_buf_.GetAddressOf())) && mf_in_buf_) {
            if (SUCCEEDED(MFCreateSample(mf_in_sample_.GetAddressOf())) && mf_in_sample_) {
                mf_in_sample_->AddBuffer(mf_in_buf_.Get());
            }
        }
        MFT_OUTPUT_STREAM_INFO sinfo = {};
        mf_encoder_->GetOutputStreamInfo(0, &sinfo);
        if (!(sinfo.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
            DWORD out_sz = std::max<DWORD>(sinfo.cbSize, 512 * 1024);
            if (SUCCEEDED(MFCreateMemoryBuffer(out_sz, mf_out_buf_.GetAddressOf())) && mf_out_buf_) {
                if (SUCCEEDED(MFCreateSample(mf_out_sample_.GetAddressOf())) && mf_out_sample_) {
                    mf_out_sample_->AddBuffer(mf_out_buf_.Get());
                }
            }
        }

        std::printf("[Encoder %u] Initialized VM-Compatible Media Foundation H.264 Encoder (%ux%u @ %u fps)\n",
                    stream_id_, enc_w_, enc_h_, fps);
        return true;
    }

    void DrainMfOutput(uint64_t frame_id, uint64_t capture_qpc_us) {
        while (true) {
            MFT_OUTPUT_STREAM_INFO sinfo = {};
            mf_encoder_->GetOutputStreamInfo(0, &sinfo);

            bool alloc = !(sinfo.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES));
            MFT_OUTPUT_DATA_BUFFER out_data = {};
            if (alloc) {
                if (!mf_out_sample_ || !mf_out_buf_) {
                    DWORD out_sz = std::max<DWORD>(sinfo.cbSize, 512 * 1024);
                    MFCreateMemoryBuffer(out_sz, mf_out_buf_.GetAddressOf());
                    MFCreateSample(mf_out_sample_.GetAddressOf());
                    if (mf_out_sample_ && mf_out_buf_) mf_out_sample_->AddBuffer(mf_out_buf_.Get());
                }
                if (mf_out_buf_) mf_out_buf_->SetCurrentLength(0);
                out_data.pSample = mf_out_sample_.Get();
            }

            DWORD status = 0;
            HRESULT hr = mf_encoder_->ProcessOutput(0, 1, &out_data, &status);
            if (out_data.pEvents) out_data.pEvents->Release();
            if (FAILED(hr)) break;

            if (out_data.pSample) {
                ComPtr<IMFMediaBuffer> b;
                if (SUCCEEDED(out_data.pSample->ConvertToContiguousBuffer(b.GetAddressOf()))) {
                    BYTE* ptr = nullptr;
                    DWORD len = 0;
                    if (SUCCEEDED(b->Lock(&ptr, nullptr, &len)) && len > 0) {
                        UINT32 clean_pt = 0;
                        out_data.pSample->GetUINT32(MFSampleExtension_CleanPoint, &clean_pt);
                        bool is_idr = (clean_pt != 0) || (encoded_frames_ == 0);
                        if (is_idr) {
                            emitting_idle_frame_.store(false, std::memory_order_release);
                        }
                        uint64_t emit_cap_qpc_us = capture_qpc_us;
                        LONGLONG sample_ts_100ns = 0;
                        if (SUCCEEDED(out_data.pSample->GetSampleTime(&sample_ts_100ns)) && sample_ts_100ns > 0) {
                            uint64_t ts_qpc = static_cast<uint64_t>(sample_ts_100ns / 10);
                            if (ts_qpc <= capture_qpc_us) {
                                uint64_t q_delay_us = capture_qpc_us - ts_qpc;
                                if (q_delay_us >= 18'000 && (capture_qpc_us - last_mf_err_log_us_ >= 3'000'000)) {
                                    last_mf_err_log_us_ = capture_qpc_us;
                                    OMNI_LOG_ENC(LOG_LEVEL_WARN,
                                                  "[MF-HW Stream %u] MFT internal queue delay=%.2f ms (fed=%llu, out=%llu)",
                                                  stream_id_, static_cast<double>(q_delay_us) / 1000.0,
                                                  static_cast<unsigned long long>(mf_frames_fed_),
                                                  static_cast<unsigned long long>(encoded_frames_ + 1));
                                }
                                emit_cap_qpc_us = ts_qpc;
                            }
                        }

                        // Capture SPS/PPS from first keyframe if MFT didn't provide MF_MT_MPEG_SEQUENCE_HEADER
                        if (sps_pps_header_.empty() && len > 8) {
                            for (DWORD i = 0; i + 4 < len; ++i) {
                                if (ptr[i] == 0 && ptr[i + 1] == 0 && ptr[i + 2] == 0 && ptr[i + 3] == 1) {
                                    uint8_t nal_type = ptr[i + 4] & 0x1F;
                                    if (nal_type == 5 && i > 0) { // Found IDR slice; everything before it is SPS/PPS
                                        sps_pps_header_.assign(ptr, ptr + i);
                                        break;
                                    }
                                }
                            }
                        }

                        encoded_frames_++;
                        perf_enc_frames_.fetch_add(1, std::memory_order_relaxed);
                        if (encoded_frames_ <= 5 || encoded_frames_ % 300 == 0) {
                            OMNI_LOG_ENC(LOG_LEVEL_INFO, "[MF Stream %u] Frame #%llu encoded: size=%lu bytes, IDR=%d",
                                          stream_id_, static_cast<unsigned long long>(frame_id),
                                          len, is_idr ? 1 : 0);
                        }
                        if (is_idr && !sps_pps_header_.empty()) {
                            // Check if this keyframe already starts with SPS (NAL type 7)
                            bool has_sps = false;
                            for (DWORD i = 0; i + 4 < std::min<DWORD>(len, 64); ++i) {
                                if (ptr[i] == 0 && ptr[i + 1] == 0 && ptr[i + 2] == 0 && ptr[i + 3] == 1 &&
                                    (ptr[i + 4] & 0x1F) == 7) {
                                    has_sps = true;
                                    break;
                                }
                            }
                            if (!has_sps) {
                                std::vector<uint8_t> combined;
                                combined.reserve(sps_pps_header_.size() + len);
                                combined.insert(combined.end(), sps_pps_header_.begin(), sps_pps_header_.end());
                                combined.insert(combined.end(), ptr, ptr + len);
                                total_bytes_ += combined.size();
                                perf_enc_bytes_.fetch_add(combined.size(), std::memory_order_relaxed);
                                if (packet_callback_) {
                                    packet_callback_(stream_id_, combined.data(), combined.size(), frame_id, emit_cap_qpc_us, true);
                                }
                                b->Unlock();
                                if (!alloc) out_data.pSample->Release();
                                if (mf_is_async_hw_) break;
                                continue;
                            }
                        }

                        total_bytes_ += len;
                        perf_enc_bytes_.fetch_add(len, std::memory_order_relaxed);
                        if (packet_callback_) {
                            packet_callback_(stream_id_, ptr, len, frame_id, emit_cap_qpc_us, is_idr);
                        }
                        b->Unlock();
                    }
                }
                if (!alloc) out_data.pSample->Release();
            }
            if (mf_is_async_hw_) break;
        }
    }

    bool InitGpuBgraToNv12VideoProcessor() {
        if (!d3d_device_ || !d3d_context_ || !shared_gpu_texture_) return false;
        ID3D11Texture2D* src_tex = (input_is_fp16_ && hdr_conv_tex_) ? hdr_conv_tex_.Get() : shared_gpu_texture_.Get();

        if (FAILED(d3d_device_.As(&video_dev_)) || !video_dev_) return false;
        if (FAILED(d3d_context_.As(&video_ctx_)) || !video_ctx_) return false;

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC cdesc = {};
        cdesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        cdesc.InputWidth = enc_w_;
        cdesc.InputHeight = enc_h_;
        cdesc.OutputWidth = enc_w_;
        cdesc.OutputHeight = enc_h_;
        cdesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

        if (FAILED(video_dev_->CreateVideoProcessorEnumerator(&cdesc, video_proc_enum_.ReleaseAndGetAddressOf())) || !video_proc_enum_) {
            return false;
        }
        if (FAILED(video_dev_->CreateVideoProcessor(video_proc_enum_.Get(), 0, video_proc_.ReleaseAndGetAddressOf())) || !video_proc_) {
            return false;
        }

        // Disable driver automatic video enhancement (dynamic contrast / edge boost) so desktop colors & borders stay exact
        video_ctx_->VideoProcessorSetStreamAutoProcessingMode(video_proc_.Get(), 0, FALSE);

        // Explicitly lock BGRA sRGB (0-255, BT.709) -> NV12 YCbCr Full-Range (0-255, BT.709)
        bool vp_supports_full_709 = true;
        ComPtr<ID3D11VideoProcessorEnumerator1> vpenum1;
        if (SUCCEEDED(video_proc_enum_.As(&vpenum1)) && vpenum1) {
            BOOL supp = FALSE;
            if (SUCCEEDED(vpenum1->CheckVideoProcessorFormatConversion(
                    DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709,
                    DXGI_FORMAT_NV12, DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709, &supp))) {
                vp_supports_full_709 = (supp == TRUE);
            }
        }
        ComPtr<ID3D11VideoContext1> vctx1;
        if (SUCCEEDED(video_ctx_.As(&vctx1)) && vctx1) {
            vctx1->VideoProcessorSetStreamColorSpace1(video_proc_.Get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
            vctx1->VideoProcessorSetOutputColorSpace1(
                video_proc_.Get(),
                vp_supports_full_709 ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709
                                     : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        } else {
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE cs = {};
            cs.Usage = 0; // Playback
            cs.RGB_Range = 0; // Full range (0-255)
            cs.YCbCr_Matrix = 1; // BT.709
            cs.YCbCr_xvYCC = 0;
            cs.Nominal_Range = vp_supports_full_709 ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255
                                                    : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
            video_ctx_->VideoProcessorSetStreamColorSpace(video_proc_.Get(), 0, &cs);
            video_ctx_->VideoProcessorSetOutputColorSpace(video_proc_.Get(), &cs);
        }

        // Self-calibrate actual GPU VideoProcessor output range with a 1-time 16x16 black/white probe (<0.2 ms)
        // so Host & Client can never disagree on Full (0-255) vs Studio (16-235) regardless of GPU driver quirks.
        uint8_t verified_flag = vp_supports_full_709 ? omni::FLAG_COLOR_FULL_709 : omni::FLAG_COLOR_LIMITED_709;
        {
            constexpr UINT kPW = 16, kPH = 16;
            uint32_t probe_bgra[kPW * kPH];
            for (UINT py = 0; py < kPH; ++py) {
                for (UINT px = 0; px < kPW; ++px) {
                    probe_bgra[py * kPW + px] = (px < kPW / 2) ? 0xFF000000u : 0xFFFFFFFFu;
                }
            }
            D3D11_TEXTURE2D_DESC psrc_d = {};
            psrc_d.Width = kPW; psrc_d.Height = kPH; psrc_d.MipLevels = 1; psrc_d.ArraySize = 1;
            psrc_d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; psrc_d.SampleDesc.Count = 1;
            psrc_d.Usage = D3D11_USAGE_DEFAULT; psrc_d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA psrc_init = { probe_bgra, kPW * 4, 0 };

            D3D11_TEXTURE2D_DESC pdst_d = {};
            pdst_d.Width = kPW; pdst_d.Height = kPH; pdst_d.MipLevels = 1; pdst_d.ArraySize = 1;
            pdst_d.Format = DXGI_FORMAT_NV12; pdst_d.SampleDesc.Count = 1;
            pdst_d.Usage = D3D11_USAGE_DEFAULT; pdst_d.BindFlags = D3D11_BIND_RENDER_TARGET;

            D3D11_TEXTURE2D_DESC pstg_d = pdst_d;
            pstg_d.Usage = D3D11_USAGE_STAGING; pstg_d.BindFlags = 0; pstg_d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

            D3D11_VIDEO_PROCESSOR_CONTENT_DESC pcd = {};
            pcd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
            pcd.InputWidth = kPW; pcd.InputHeight = kPH; pcd.OutputWidth = kPW; pcd.OutputHeight = kPH;
            pcd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

            ComPtr<ID3D11Texture2D> psrc, pdst, pstg;
            ComPtr<ID3D11VideoProcessorEnumerator> penum;
            ComPtr<ID3D11VideoProcessor> pproc;
            ComPtr<ID3D11VideoProcessorInputView> pinv;
            ComPtr<ID3D11VideoProcessorOutputView> poutv;
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC pivd = {};
            pivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC povd = {};
            povd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;

            if (SUCCEEDED(d3d_device_->CreateTexture2D(&psrc_d, &psrc_init, psrc.GetAddressOf())) &&
                SUCCEEDED(d3d_device_->CreateTexture2D(&pdst_d, nullptr, pdst.GetAddressOf())) &&
                SUCCEEDED(d3d_device_->CreateTexture2D(&pstg_d, nullptr, pstg.GetAddressOf())) &&
                SUCCEEDED(video_dev_->CreateVideoProcessorEnumerator(&pcd, penum.GetAddressOf())) &&
                SUCCEEDED(video_dev_->CreateVideoProcessor(penum.Get(), 0, pproc.GetAddressOf())) &&
                SUCCEEDED(video_dev_->CreateVideoProcessorInputView(psrc.Get(), penum.Get(), &pivd, pinv.GetAddressOf())) &&
                SUCCEEDED(video_dev_->CreateVideoProcessorOutputView(pdst.Get(), penum.Get(), &povd, poutv.GetAddressOf()))) {
                video_ctx_->VideoProcessorSetStreamAutoProcessingMode(pproc.Get(), 0, FALSE);
                if (vctx1) {
                    vctx1->VideoProcessorSetStreamColorSpace1(pproc.Get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
                    vctx1->VideoProcessorSetOutputColorSpace1(
                        pproc.Get(),
                        vp_supports_full_709 ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709
                                             : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
                } else {
                    D3D11_VIDEO_PROCESSOR_COLOR_SPACE cs = {};
                    cs.RGB_Range = 0; cs.YCbCr_Matrix = 1;
                    cs.Nominal_Range = vp_supports_full_709 ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255
                                                            : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
                    video_ctx_->VideoProcessorSetStreamColorSpace(pproc.Get(), 0, &cs);
                    video_ctx_->VideoProcessorSetOutputColorSpace(pproc.Get(), &cs);
                }
                D3D11_VIDEO_PROCESSOR_STREAM pstream = {};
                pstream.Enable = TRUE;
                pstream.pInputSurface = pinv.Get();
                HRESULT hr_p = S_OK;
                D3D11_MAPPED_SUBRESOURCE pmapped = {};
                if (shared_ctx_mutex_) {
                    std::lock_guard<std::mutex> clk(*shared_ctx_mutex_);
                    hr_p = video_ctx_->VideoProcessorBlt(pproc.Get(), poutv.Get(), 0, 1, &pstream);
                    if (SUCCEEDED(hr_p)) {
                        d3d_context_->CopyResource(pstg.Get(), pdst.Get());
                        hr_p = d3d_context_->Map(pstg.Get(), 0, D3D11_MAP_READ, 0, &pmapped);
                        if (SUCCEEDED(hr_p)) {
                            const uint8_t* row = static_cast<const uint8_t*>(pmapped.pData) + (kPH / 2) * pmapped.RowPitch;
                            uint8_t y_blk = row[4];
                            uint8_t y_wht = row[12];
                            verified_flag = (y_wht >= 248 && y_blk <= 6) ? omni::FLAG_COLOR_FULL_709 : omni::FLAG_COLOR_LIMITED_709;
                            OMNI_LOG_ENC(LOG_LEVEL_INFO, "[MF-HW Stream %u] GPU VideoProcessor color probe: Y(black)=%u Y(white)=%u -> %s",
                                         stream_id_, y_blk, y_wht,
                                         verified_flag == omni::FLAG_COLOR_FULL_709 ? "BT.709 Full (0-255)" : "BT.709 Limited (16-235)");
                            d3d_context_->Unmap(pstg.Get(), 0);
                        }
                    }
                } else {
                    hr_p = video_ctx_->VideoProcessorBlt(pproc.Get(), poutv.Get(), 0, 1, &pstream);
                    if (SUCCEEDED(hr_p)) {
                        d3d_context_->CopyResource(pstg.Get(), pdst.Get());
                        hr_p = d3d_context_->Map(pstg.Get(), 0, D3D11_MAP_READ, 0, &pmapped);
                        if (SUCCEEDED(hr_p)) {
                            const uint8_t* row = static_cast<const uint8_t*>(pmapped.pData) + (kPH / 2) * pmapped.RowPitch;
                            uint8_t y_blk = row[4];
                            uint8_t y_wht = row[12];
                            verified_flag = (y_wht >= 248 && y_blk <= 6) ? omni::FLAG_COLOR_FULL_709 : omni::FLAG_COLOR_LIMITED_709;
                            OMNI_LOG_ENC(LOG_LEVEL_INFO, "[MF-HW Stream %u] GPU VideoProcessor color probe: Y(black)=%u Y(white)=%u -> %s",
                                         stream_id_, y_blk, y_wht,
                                         verified_flag == omni::FLAG_COLOR_FULL_709 ? "BT.709 Full (0-255)" : "BT.709 Limited (16-235)");
                            d3d_context_->Unmap(pstg.Get(), 0);
                        }
                    }
                }
            }
        }
        sdr_color_flag_.store(verified_flag, std::memory_order_release);

        D3D11_TEXTURE2D_DESC ndesc = {};
        ndesc.Width = enc_w_;
        ndesc.Height = enc_h_;
        ndesc.MipLevels = 1;
        ndesc.ArraySize = 1;
        ndesc.Format = DXGI_FORMAT_NV12;
        ndesc.SampleDesc.Count = 1;
        ndesc.Usage = D3D11_USAGE_DEFAULT;
        ndesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd = {};
        ivd.FourCC = 0;
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ivd.Texture2D.MipSlice = 0;
        if (FAILED(video_dev_->CreateVideoProcessorInputView(src_tex, video_proc_enum_.Get(), &ivd, vp_in_view_.ReleaseAndGetAddressOf()))) {
            return false;
        }

        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd = {};
        ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        ovd.Texture2D.MipSlice = 0;
        for (size_t i = 0; i < kNv12RingSize; ++i) {
            if (FAILED(d3d_device_->CreateTexture2D(&ndesc, nullptr, nv12_gpu_ring_[i].ReleaseAndGetAddressOf())) || !nv12_gpu_ring_[i]) {
                return false;
            }
            if (FAILED(video_dev_->CreateVideoProcessorOutputView(nv12_gpu_ring_[i].Get(), video_proc_enum_.Get(), &ovd, vp_out_views_[i].ReleaseAndGetAddressOf()))) {
                return false;
            }
        }
        nv12_ring_idx_ = 0;
        return true;
    }

    bool EncodeFrameMf(uint64_t frame_id, uint64_t capture_qpc_us) {
        if (!mf_encoder_ || !d3d_context_ || !shared_gpu_texture_) return false;
        ID3D11Texture2D* src_tex = (input_is_fp16_ && hdr_conv_tex_) ? hdr_conv_tex_.Get() : shared_gpu_texture_.Get();

        auto enc_t0 = std::chrono::steady_clock::now();
        ComPtr<IMFSample> sample_to_feed;

        const size_t slot = nv12_ring_idx_ % kNv12RingSize;
        if (mf_hw_d3d11_zero_copy_ && video_ctx_ && video_proc_ && vp_in_view_ && vp_out_views_[slot] && nv12_gpu_ring_[slot]) {
            nv12_ring_idx_ = (slot + 1) % kNv12RingSize;
            // Zero-copy GPU BGRA -> NV12 conversion into a 4-surface ring buffer in VRAM
            // (prevents Async MFT from ever racing with the next frame's VideoProcessorBlt!)
            D3D11_VIDEO_PROCESSOR_STREAM stream = {};
            stream.Enable = TRUE;
            stream.pInputSurface = vp_in_view_.Get();
            HRESULT hr_vp = S_OK;
            if (shared_ctx_mutex_) {
                std::lock_guard<std::mutex> clk(*shared_ctx_mutex_);
                hr_vp = video_ctx_->VideoProcessorBlt(video_proc_.Get(), vp_out_views_[slot].Get(), 0, 1, &stream);
                if (SUCCEEDED(hr_vp)) d3d_context_->Flush();
            } else {
                hr_vp = video_ctx_->VideoProcessorBlt(video_proc_.Get(), vp_out_views_[slot].Get(), 0, 1, &stream);
                if (SUCCEEDED(hr_vp)) d3d_context_->Flush();
            }
            if (FAILED(hr_vp)) {
                return false;
            }
            ComPtr<IMFMediaBuffer> dxgi_buf;
            if (FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), nv12_gpu_ring_[slot].Get(), 0, FALSE, dxgi_buf.GetAddressOf())) || !dxgi_buf) {
                return false;
            }
            ComPtr<IMF2DBuffer> b2d;
            DWORD contig_len = static_cast<DWORD>(static_cast<size_t>(enc_w_) * enc_h_ * 3 / 2);
            if (SUCCEEDED(dxgi_buf.As(&b2d)) && b2d) {
                b2d->GetContiguousLength(&contig_len);
            }
            dxgi_buf->SetCurrentLength(contig_len);
            if (FAILED(MFCreateSample(sample_to_feed.GetAddressOf())) || !sample_to_feed) return false;
            sample_to_feed->AddBuffer(dxgi_buf.Get());
        } else {
            if (!staging_texture_) return false;
            const size_t nv12_bytes_sz = static_cast<size_t>(enc_w_) * enc_h_ * 3 / 2;
            DWORD nv12_bytes = static_cast<DWORD>(nv12_bytes_sz);
            if (!mf_in_buf_ || !mf_in_sample_) {
                MFCreateMemoryBuffer(nv12_bytes, mf_in_buf_.GetAddressOf());
                MFCreateSample(mf_in_sample_.GetAddressOf());
                if (mf_in_sample_ && mf_in_buf_) mf_in_sample_->AddBuffer(mf_in_buf_.Get());
            }

            bool wrote_direct = false;
            HRESULT hr_map = S_OK;
            auto copy_and_convert = [&]() {
                if (enc_w_ == width_ && enc_h_ == height_) {
                    d3d_context_->CopyResource(staging_texture_.Get(), src_tex);
                } else {
                    D3D11_BOX src_box = { 0, 0, 0, enc_w_, enc_h_, 1 };
                    d3d_context_->CopySubresourceRegion(staging_texture_.Get(), 0, 0, 0, 0, src_tex, 0, &src_box);
                }
                D3D11_MAPPED_SUBRESOURCE mapped = {};
                hr_map = d3d_context_->Map(staging_texture_.Get(), 0, D3D11_MAP_READ, 0, &mapped);
                if (SUCCEEDED(hr_map)) {
                    BYTE* mf_dst = nullptr;
                    if (mf_in_buf_ && SUCCEEDED(mf_in_buf_->Lock(&mf_dst, nullptr, nullptr)) && mf_dst) {
                        ConvertBgraToNv12Sse2(static_cast<const uint8_t*>(mapped.pData), mapped.RowPitch, mf_dst, enc_w_, enc_h_);
                        mf_in_buf_->Unlock();
                        mf_in_buf_->SetCurrentLength(nv12_bytes);
                        wrote_direct = true;
                    }
                    d3d_context_->Unmap(staging_texture_.Get(), 0);
                }
            };
            if (shared_ctx_mutex_) {
                std::lock_guard<std::mutex> clk(*shared_ctx_mutex_);
                copy_and_convert();
            } else {
                copy_and_convert();
            }
            if (FAILED(hr_map)) {
                if (capture_qpc_us - last_mf_err_log_us_ >= 3'000'000) {
                    last_mf_err_log_us_ = capture_qpc_us;
                    HRESULT rem = d3d_device_ ? d3d_device_->GetDeviceRemovedReason() : S_OK;
                    OMNI_LOG_ENC(LOG_LEVEL_ERROR, "[MF Stream %u] D3D11 Map failed: hr=0x%08X (DeviceRemovedReason=0x%08X)",
                                  stream_id_, static_cast<uint32_t>(hr_map), static_cast<uint32_t>(rem));
                }
                return false;
            }
            if (!wrote_direct) return false;
            sample_to_feed = mf_in_sample_;
        }

        if (frame_id == 1 || frame_id == 30 ||
            force_idr_.exchange(false, std::memory_order_acq_rel)) {
            if (mf_codec_api_) {
                VARIANT v_idr = {};
                v_idr.vt = VT_UI4;
                v_idr.ulVal = 1;
                mf_codec_api_->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &v_idr);
            }
        }

        sample_to_feed->SetSampleTime(static_cast<LONGLONG>(capture_qpc_us * 10));
        sample_to_feed->SetSampleDuration(166666);

        HRESULT hr_in = S_OK;
        auto stage_vp_end = std::chrono::steady_clock::now();
        double vp_ms = std::chrono::duration<double, std::milli>(stage_vp_end - enc_t0).count();
        double wait_in_ms = 0.0;
        double wait_out_ms = 0.0;
        double drain_ms = 0.0;
        if (mf_is_async_hw_ && mf_async_cb_) {
            while (mf_async_cb_->ConsumeHaveOutput()) {
                DrainMfOutput(frame_id, capture_qpc_us);
            }
            bool cb_err = false;
            auto t_in0 = std::chrono::steady_clock::now();
            if (!mf_async_cb_->WaitNeedInput(40, cb_err) || cb_err) {
                if (capture_qpc_us - last_mf_err_log_us_ >= 3'000'000) {
                    last_mf_err_log_us_ = capture_qpc_us;
                    OMNI_LOG_ENC(LOG_LEVEL_WARN,
                                  "[MF Stream %u] [ENC-STALL] WaitNeedInput(40ms) timed out/err (cb_err=%d, vp=%.1fms)",
                                  stream_id_, cb_err ? 1 : 0, vp_ms);
                }
                return false;
            }
            wait_in_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_in0).count();
            hr_in = mf_encoder_->ProcessInput(0, sample_to_feed.Get(), 0);
            if (SUCCEEDED(hr_in)) {
                ++mf_frames_fed_;
                auto t_out0 = std::chrono::steady_clock::now();
                bool got_out = mf_async_cb_->WaitHaveOutput(40, cb_err) && !cb_err;
                wait_out_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_out0).count();
                if (got_out) {
                    auto t_dr0 = std::chrono::steady_clock::now();
                    DrainMfOutput(frame_id, capture_qpc_us);
                    while (mf_async_cb_->ConsumeHaveOutput()) {
                        DrainMfOutput(frame_id, capture_qpc_us);
                    }
                    drain_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_dr0).count();
                } else if (capture_qpc_us - last_mf_err_log_us_ >= 3'000'000) {
                    last_mf_err_log_us_ = capture_qpc_us;
                    OMNI_LOG_ENC(LOG_LEVEL_WARN,
                                  "[MF Stream %u] [ENC-STALL] WaitHaveOutput(40ms) timed out/err (cb_err=%d, vp=%.1fms, in=%.1fms)",
                                  stream_id_, cb_err ? 1 : 0, vp_ms, wait_in_ms);
                }
            }
        } else {
            hr_in = mf_encoder_->ProcessInput(0, sample_to_feed.Get(), 0);
            if (hr_in == MF_E_NOTACCEPTING) {
                DrainMfOutput(frame_id, capture_qpc_us);
                hr_in = mf_encoder_->ProcessInput(0, sample_to_feed.Get(), 0);
            }
            DrainMfOutput(frame_id, capture_qpc_us);
        }
        if (FAILED(hr_in) && (capture_qpc_us - last_mf_err_log_us_ >= 3'000'000)) {
            last_mf_err_log_us_ = capture_qpc_us;
            OMNI_LOG_ENC(LOG_LEVEL_WARN, "[MF Stream %u] ProcessInput failed: hr=0x%08X",
                          stream_id_, static_cast<uint32_t>(hr_in));
        }
        uint64_t enc_us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - enc_t0).count());
        if (enc_us >= 25'000 && (capture_qpc_us - last_mf_err_log_us_ >= 3'000'000)) {
            last_mf_err_log_us_ = capture_qpc_us;
            OMNI_LOG_ENC(LOG_LEVEL_INFO,
                          "[MF Stream %u] [ENC-STALL] total=%.1fms (vp=%.1fms, wait_in=%.1fms, wait_out=%.1fms, drain=%.1fms, backend=%s)",
                          stream_id_, static_cast<double>(enc_us) / 1000.0,
                          vp_ms, wait_in_ms, wait_out_ms, drain_ms, GetBackendName());
        }
        perf_enc_us_.fetch_add(enc_us, std::memory_order_relaxed);
        return SUCCEEDED(hr_in);
    }

    uint32_t stream_id_ = 0;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t enc_w_ = 0;
    uint32_t enc_h_ = 0;
    bool initialized_ = false;
    std::atomic<bool> force_idr_{false};
    std::atomic<bool> next_frame_is_idle_{false};
    std::atomic<bool> emitting_idle_frame_{false};
    std::atomic<bool> is_hevc_{false};
    std::atomic<bool> is_hdr10_{false};
    std::atomic<uint8_t> sdr_color_flag_{omni::FLAG_COLOR_FULL_709};
    bool input_is_fp16_ = false;
    bool use_mf_fallback_ = false;
    bool mf_started_ = false;
    uint64_t last_mf_err_log_us_ = 0;

    ComPtr<ID3D11Device> d3d_device_;
    ComPtr<ID3D11Texture2D> shared_gpu_texture_;
    ComPtr<ID3D11DeviceContext> d3d_context_;
    ComPtr<ID3D11VertexShader> hdr_vs_;
    ComPtr<ID3D11PixelShader> hdr_ps_;
    ComPtr<ID3D11ShaderResourceView> hdr_srv_;
    ComPtr<ID3D11RenderTargetView> hdr_rtv_;
    ComPtr<ID3D11Texture2D> hdr_conv_tex_;
    ComPtr<ID3D11Texture2D> staging_texture_;
    ComPtr<IMFTransform> mf_encoder_;
    ComPtr<IMFMediaEventGenerator> mf_event_gen_;
    ComPtr<detail::EncMftAsyncCallback> mf_async_cb_;
    ComPtr<IMFDXGIDeviceManager> mf_dxgi_mgr_;
    ComPtr<ID3D11VideoDevice> video_dev_;
    ComPtr<ID3D11VideoContext> video_ctx_;
    ComPtr<ID3D11VideoProcessorEnumerator> video_proc_enum_;
    ComPtr<ID3D11VideoProcessor> video_proc_;
    static constexpr size_t kNv12RingSize = 4;
    ComPtr<ID3D11VideoProcessorInputView> vp_in_view_;
    ComPtr<ID3D11VideoProcessorOutputView> vp_out_views_[kNv12RingSize];
    ComPtr<ID3D11Texture2D> nv12_gpu_ring_[kNv12RingSize];
    size_t nv12_ring_idx_ = 0;
    omni::common::EncoderBackendPreference encoder_pref_ = omni::common::EncoderBackendPreference::Auto;
    bool mf_is_async_hw_ = false;
    bool mf_hw_d3d11_zero_copy_ = false;
    std::string mf_encoder_name_;
    ComPtr<ICodecAPI> mf_codec_api_;
    ComPtr<IMFMediaBuffer> mf_in_buf_;
    ComPtr<IMFSample> mf_in_sample_;
    ComPtr<IMFMediaBuffer> mf_out_buf_;
    ComPtr<IMFSample> mf_out_sample_;
    std::vector<uint8_t> nv12_buf_;
    std::vector<uint8_t> sps_pps_header_;
    HMODULE nvenc_dll_ = nullptr;
    NV_ENCODE_API_FUNCTION_LIST fn_{};
    void* encoder_ = nullptr;
    NV_ENC_CONFIG encode_config_{};
    NV_ENC_INITIALIZE_PARAMS init_params_{};
    NV_ENC_REGISTERED_PTR registered_resource_ = nullptr;
    NV_ENC_OUTPUT_PTR bitstream_buffer_ = nullptr;

    std::atomic<uint64_t> encoded_frames_{0};
    uint64_t session_encoded_frames_ = 0;
    uint64_t mf_frames_fed_ = 0;
    std::atomic<uint64_t> total_bytes_{0};
    std::atomic<uint64_t> perf_enc_frames_{0};
    std::atomic<uint64_t> perf_enc_us_{0};
    std::atomic<uint64_t> perf_enc_bytes_{0};
    std::mutex encode_mutex_;
    std::mutex* shared_ctx_mutex_ = nullptr;
    EncodedPacketCallback packet_callback_;
};

} // namespace omni::host

