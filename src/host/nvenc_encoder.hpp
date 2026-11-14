#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <strmif.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <vector>

#include "nvEncodeAPI.h"

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "strmiids.lib")

namespace sonic::host {

using Microsoft::WRL::ComPtr;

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

    bool Initialize(ID3D11Device* d3d_device, ID3D11Texture2D* shared_gpu_texture,
                    uint32_t width, uint32_t height, uint32_t fps = 240, uint32_t bitrate_bps = 35'000'000) {
        std::lock_guard<std::mutex> lock(encode_mutex_);
        ShutdownLocked();

        if (!d3d_device || !shared_gpu_texture || width < 16 || height < 16) {
            SONIC_LOG_ENC(LOG_LEVEL_ERROR, "[Encoder %u] Invalid Initialize params (%p, %p, %ux%u)",
                          stream_id_, static_cast<void*>(d3d_device), static_cast<void*>(shared_gpu_texture), width, height);
            return false;
        }

        d3d_device_ = d3d_device;
        d3d_device_->GetImmediateContext(d3d_context_.ReleaseAndGetAddressOf());
        shared_gpu_texture_ = shared_gpu_texture;
        width_ = width;
        height_ = height;

        if (TryInitNvenc(fps, bitrate_bps)) {
            use_mf_fallback_ = false;
            initialized_ = true;
            SONIC_LOG_ENC(LOG_LEVEL_INFO, "[NVENC Stream %u] Initialized Hardware H.264 Encoder (%ux%u @ %u fps, %u Mbps)",
                          stream_id_, width_, height_, fps, bitrate_bps / 1'000'000);
            return true;
        }

        std::printf("[Encoder %u] NVENC unavailable on this GPU/VM. Falling back to Windows Media Foundation H.264 Encoder...\n",
                    stream_id_);
        if (InitMfSoftwareFallback(fps, bitrate_bps)) {
            use_mf_fallback_ = true;
            initialized_ = true;
            SONIC_LOG_ENC(LOG_LEVEL_INFO, "[MF Stream %u] Initialized Media Foundation H.264 Encoder (%ux%u @ %u fps, %u Mbps)",
                          stream_id_, enc_w_, enc_h_, fps, bitrate_bps / 1'000'000);
            return true;
        }

        SONIC_LOG_ENC(LOG_LEVEL_ERROR, "[Encoder %u] Both NVENC and Media Foundation H.264 initialization failed (%ux%u)",
                      stream_id_, width, height);
        ShutdownLocked();
        return false;
    }

    bool TryInitNvenc(uint32_t fps, uint32_t bitrate_bps) {
        // 1. Dynamically load nvEncodeAPI64.dll from System32
        nvenc_dll_ = LoadLibraryA("nvEncodeAPI64.dll");
        if (!nvenc_dll_) {
            return false;
        }

        using PFN_NvEncodeAPICreateInstance = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);
        auto create_instance = reinterpret_cast<PFN_NvEncodeAPICreateInstance>(
            GetProcAddress(nvenc_dll_, "NvEncodeAPICreateInstance"));
        if (!create_instance) {
            std::printf("[NVENC %u] Failed to locate NvEncodeAPICreateInstance\n", stream_id_);
            return false;
        }

        ZeroMemory(&fn_, sizeof(fn_));
        fn_.version = NV_ENCODE_API_FUNCTION_LIST_VER;
        NVENCSTATUS status = create_instance(&fn_);
        if (status != NV_ENC_SUCCESS) {
            std::printf("[NVENC %u] NvEncodeAPICreateInstance failed: %d\n", stream_id_, status);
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
            std::printf("[NVENC %u] nvEncOpenEncodeSessionEx failed: %d\n", stream_id_, status);
            return false;
        }

        // 3. Query P1 Preset + Ultra-Low-Latency Tuning Config
        NV_ENC_PRESET_CONFIG preset_config = {};
        preset_config.version = NV_ENC_PRESET_CONFIG_VER;
        preset_config.presetCfg.version = NV_ENC_CONFIG_VER;

        status = fn_.nvEncGetEncodePresetConfigEx(
            encoder_,
            NV_ENC_CODEC_H264_GUID,
            NV_ENC_PRESET_P1_GUID,
            NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY,
            &preset_config);

        if (status != NV_ENC_SUCCESS) {
            std::printf("[NVENC %u] nvEncGetEncodePresetConfigEx failed: %d\n", stream_id_, status);
            return false;
        }

        encode_config_ = preset_config.presetCfg;
        encode_config_.version = NV_ENC_CONFIG_VER;
        encode_config_.profileGUID = NV_ENC_H264_PROFILE_HIGH_GUID;
        encode_config_.frameIntervalP = 1; // bf = 0 (strictly zero B-frames)
        encode_config_.gopLength = NVENC_INFINITE_GOPLENGTH;

        // Rate Control: CBR Low-Delay HQ tuned for 60-240 FPS high-refresh streaming
        uint32_t eff_fps = std::clamp<uint32_t>(fps, 60, 240);
        encode_config_.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
        encode_config_.rcParams.averageBitRate = bitrate_bps;
        encode_config_.rcParams.maxBitRate = bitrate_bps + (bitrate_bps / 2);
        encode_config_.rcParams.vbvBufferSize = std::max<uint32_t>(bitrate_bps / 60, 600'000);
        encode_config_.rcParams.vbvInitialDelay = encode_config_.rcParams.vbvBufferSize;
        encode_config_.rcParams.lowDelayKeyFrameScale = 1;
        encode_config_.rcParams.zeroReorderDelay = 1;

        // H.264 Specific: Repeat SPS/PPS headers on clean IDR keyframes (no conflicting Intra-Refresh wave)
        auto& h264 = encode_config_.encodeCodecConfig.h264Config;
        h264.repeatSPSPPS = 1;
        h264.idrPeriod = NVENC_INFINITE_GOPLENGTH;
        h264.enableIntraRefresh = 0;
        h264.sliceMode = 0;
        h264.chromaFormatIDC = 1;          // 4:2:0

        // 4. Initialize Encoder
        ZeroMemory(&init_params_, sizeof(init_params_));
        init_params_.version = NV_ENC_INITIALIZE_PARAMS_VER;
        init_params_.encodeGUID = NV_ENC_CODEC_H264_GUID;
        init_params_.presetGUID = NV_ENC_PRESET_P1_GUID;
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
            std::printf("[NVENC %u] nvEncInitializeEncoder failed: %d\n", stream_id_, status);
            return false;
        }

        // 5. Register the D3D11 Texture directly with NVENC (DXGI_FORMAT_B8G8R8A8_UNORM -> NV_ENC_BUFFER_FORMAT_ARGB)
        NV_ENC_REGISTER_RESOURCE reg_res = {};
        reg_res.version = NV_ENC_REGISTER_RESOURCE_VER;
        reg_res.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
        reg_res.resourceToRegister = shared_gpu_texture_.Get();
        reg_res.width = width_;
        reg_res.height = height_;
        reg_res.pitch = 0;
        reg_res.bufferFormat = NV_ENC_BUFFER_FORMAT_ARGB;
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
        if (!initialized_) return false;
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
        pic_params.inputPitch = width_ * 4;
        pic_params.inputBuffer = map_res.mappedResource;
        pic_params.outputBitstream = bitstream_buffer_;
        pic_params.bufferFmt = map_res.mappedBufferFmt;
        pic_params.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
        pic_params.inputTimeStamp = capture_qpc_us;

        // Force IDR on first frame or on-demand/periodic sync (~every 300 frames; missed packets trigger instant IDR)
        if (frame_id == 1 || force_idr_.exchange(false, std::memory_order_acq_rel) || (frame_id % 300 == 0)) {
            pic_params.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
        }

        status = fn_.nvEncEncodePicture(encoder_, &pic_params);

        // 3. Lock and extract encoded bitstream NALUs
        if (status == NV_ENC_SUCCESS) {
            NV_ENC_LOCK_BITSTREAM lock_bs = {};
            lock_bs.version = NV_ENC_LOCK_BITSTREAM_VER;
            lock_bs.outputBitstream = bitstream_buffer_;
            lock_bs.doNotWait = 0;

            if (fn_.nvEncLockBitstream(encoder_, &lock_bs) == NV_ENC_SUCCESS) {
                bool is_idr = (lock_bs.pictureType == NV_ENC_PIC_TYPE_IDR ||
                               lock_bs.pictureType == NV_ENC_PIC_TYPE_I);

                encoded_frames_++;
                total_bytes_ += lock_bs.bitstreamSizeInBytes;

                if (encoded_frames_ <= 5 || encoded_frames_ % 300 == 0) {
                    SONIC_LOG_ENC(LOG_LEVEL_INFO, "[NVENC Stream %u] Frame #%llu encoded: size=%u bytes, IDR=%d",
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

    uint64_t GetEncodedFrames() const { return encoded_frames_; }
    uint64_t GetTotalBytes() const { return total_bytes_; }

private:
    void ShutdownLocked() {
        initialized_ = false;
        use_mf_fallback_ = false;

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
        mf_codec_api_.Reset();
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
        shared_gpu_texture_.Reset();
        d3d_context_.Reset();
        d3d_device_.Reset();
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
            v_gop.ulVal = 300;
            mf_codec_api_->SetValue(&CODECAPI_AVEncMPVGOPSize, &v_gop);

            // Peak-constrained VBR + tight VBV buffer: keeps static desktops low-bandwidth (<1 Mbps)
            // while capping IDR bursts so keyframes never explode into 1.2 MB UDP storms.
            uint32_t mf_bitrate = std::clamp<uint32_t>(bitrate_bps, 8'000'000, 24'000'000);
            VARIANT v_rc = {};
            v_rc.vt = VT_UI4;
            v_rc.ulVal = 2; // eAVEncCommonRateControlMode_PeakConstrainedVBR
            mf_codec_api_->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v_rc);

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
            v_buf.ulVal = mf_bitrate / 4; // 250ms VBV ceiling
            mf_codec_api_->SetValue(&CODECAPI_AVEncCommonBufferSize, &v_buf);

            VARIANT v_cabac = {};
            v_cabac.vt = VT_BOOL;
            v_cabac.boolVal = VARIANT_TRUE;
            mf_codec_api_->SetValue(&CODECAPI_AVEncH264CABACEnable, &v_cabac);
        }

        uint32_t vm_bitrate = std::clamp<uint32_t>(bitrate_bps, 8'000'000, 24'000'000);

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
        out_type->SetUINT32(MF_MT_MAX_KEYFRAME_SPACING, 300);
        if (FAILED(mf_encoder_->SetOutputType(0, out_type.Get(), 0))) {
            out_type->SetUINT32(MF_MT_MPEG2_PROFILE, 66); // Fallback to Baseline if High not supported
            if (FAILED(mf_encoder_->SetOutputType(0, out_type.Get(), 0))) return false;
        }

        // Configure Input Type (NV12)
        ComPtr<IMFMediaType> in_type;
        MFCreateMediaType(in_type.GetAddressOf());
        in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        in_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        MFSetAttributeSize(in_type.Get(), MF_MT_FRAME_SIZE, enc_w_, enc_h_);
        MFSetAttributeRatio(in_type.Get(), MF_MT_FRAME_RATE, mf_fps, 1);
        in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        if (FAILED(mf_encoder_->SetInputType(0, in_type.Get(), 0))) return false;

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

        nv12_buf_.resize(static_cast<size_t>(enc_w_) * enc_h_ * 3 / 2);
        std::printf("[Encoder %u] Initialized VM-Compatible Media Foundation H.264 Encoder (%ux%u @ %u fps)\n",
                    stream_id_, enc_w_, enc_h_, fps);
        return true;
    }

    void DrainMfOutput(uint64_t frame_id, uint64_t capture_qpc_us) {
        while (true) {
            MFT_OUTPUT_STREAM_INFO sinfo = {};
            mf_encoder_->GetOutputStreamInfo(0, &sinfo);

            ComPtr<IMFSample> out_sample;
            ComPtr<IMFMediaBuffer> out_buf;
            bool alloc = !(sinfo.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES));
            if (alloc) {
                MFCreateMemoryBuffer(std::max<DWORD>(sinfo.cbSize, 256 * 1024), out_buf.GetAddressOf());
                MFCreateSample(out_sample.GetAddressOf());
                out_sample->AddBuffer(out_buf.Get());
            }

            MFT_OUTPUT_DATA_BUFFER out_data = {};
            out_data.pSample = out_sample.Get();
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
                        if (encoded_frames_ <= 5 || encoded_frames_ % 300 == 0) {
                            SONIC_LOG_ENC(LOG_LEVEL_INFO, "[MF Stream %u] Frame #%llu encoded: size=%lu bytes, IDR=%d",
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
                                if (packet_callback_) {
                                    packet_callback_(stream_id_, combined.data(), combined.size(), frame_id, capture_qpc_us, true);
                                }
                                b->Unlock();
                                if (!alloc) out_data.pSample->Release();
                                continue;
                            }
                        }

                        total_bytes_ += len;
                        if (packet_callback_) {
                            packet_callback_(stream_id_, ptr, len, frame_id, capture_qpc_us, is_idr);
                        }
                        b->Unlock();
                    }
                }
                if (!alloc) out_data.pSample->Release();
            }
        }
    }

    bool EncodeFrameMf(uint64_t frame_id, uint64_t capture_qpc_us) {
        if (!mf_encoder_ || !staging_texture_ || !d3d_context_ || !shared_gpu_texture_) return false;

        if (enc_w_ == width_ && enc_h_ == height_) {
            d3d_context_->CopyResource(staging_texture_.Get(), shared_gpu_texture_.Get());
        } else {
            D3D11_BOX src_box = { 0, 0, 0, enc_w_, enc_h_, 1 };
            d3d_context_->CopySubresourceRegion(staging_texture_.Get(), 0, 0, 0, 0, shared_gpu_texture_.Get(), 0, &src_box);
        }
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        HRESULT hr_map = d3d_context_->Map(staging_texture_.Get(), 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(hr_map)) {
            if (capture_qpc_us - last_mf_err_log_us_ >= 3'000'000) {
                last_mf_err_log_us_ = capture_qpc_us;
                HRESULT rem = d3d_device_ ? d3d_device_->GetDeviceRemovedReason() : S_OK;
                SONIC_LOG_ENC(LOG_LEVEL_ERROR, "[MF Stream %u] D3D11 Map failed: hr=0x%08X (DeviceRemovedReason=0x%08X)",
                              stream_id_, static_cast<uint32_t>(hr_map), static_cast<uint32_t>(rem));
            }
            return false;
        }

        // Fast BGRA32 -> NV12 conversion for VM software encoder fallback
        const uint8_t* src_bgra = static_cast<const uint8_t*>(mapped.pData);
        uint8_t* y_plane = nv12_buf_.data();
        uint8_t* uv_plane = y_plane + static_cast<size_t>(enc_w_) * enc_h_;

        for (uint32_t y = 0; y < enc_h_; ++y) {
            const uint8_t* row = src_bgra + static_cast<size_t>(y) * mapped.RowPitch;
            const uint8_t* next_row = (y + 1 < enc_h_) ? (row + mapped.RowPitch) : row;
            uint8_t* y_row = y_plane + static_cast<size_t>(y) * enc_w_;
            uint8_t* uv_row = uv_plane + static_cast<size_t>(y / 2) * enc_w_;

            for (uint32_t x = 0; x + 1 < enc_w_; x += 2) {
                int b0 = row[x * 4 + 0], g0 = row[x * 4 + 1], r0 = row[x * 4 + 2];
                int b1 = row[(x + 1) * 4 + 0], g1 = row[(x + 1) * 4 + 1], r1 = row[(x + 1) * 4 + 2];

                y_row[x]     = static_cast<uint8_t>(((66 * r0 + 129 * g0 + 25 * b0 + 128) >> 8) + 16);
                y_row[x + 1] = static_cast<uint8_t>(((66 * r1 + 129 * g1 + 25 * b1 + 128) >> 8) + 16);

                if ((y & 1) == 0) {
                    int b2 = next_row[x * 4 + 0], g2 = next_row[x * 4 + 1], r2 = next_row[x * 4 + 2];
                    int b3 = next_row[(x + 1) * 4 + 0], g3 = next_row[(x + 1) * 4 + 1], r3 = next_row[(x + 1) * 4 + 2];
                    int r_avg = (r0 + r1 + r2 + r3 + 2) >> 2;
                    int g_avg = (g0 + g1 + g2 + g3 + 2) >> 2;
                    int b_avg = (b0 + b1 + b2 + b3 + 2) >> 2;
                    uv_row[x]     = static_cast<uint8_t>(((-38 * r_avg - 74 * g_avg + 112 * b_avg + 128) >> 8) + 128);
                    uv_row[x + 1] = static_cast<uint8_t>(((112 * r_avg - 94 * g_avg - 18 * b_avg + 128) >> 8) + 128);
                }
            }
        }
        d3d_context_->Unmap(staging_texture_.Get(), 0);

        // Honor ForceIdr() or periodic 300-frame IDR sync (missed UDP frames trigger instant ForceIdr)
        if (frame_id == 1 || force_idr_.exchange(false, std::memory_order_acq_rel) || (frame_id % 300 == 0)) {
            if (mf_codec_api_) {
                VARIANT v_idr = {};
                v_idr.vt = VT_UI4;
                v_idr.ulVal = 1;
                mf_codec_api_->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &v_idr);
            }
        }

        ComPtr<IMFMediaBuffer> in_buf;
        MFCreateMemoryBuffer(static_cast<DWORD>(nv12_buf_.size()), in_buf.GetAddressOf());
        BYTE* dst = nullptr;
        if (SUCCEEDED(in_buf->Lock(&dst, nullptr, nullptr))) {
            std::memcpy(dst, nv12_buf_.data(), nv12_buf_.size());
            in_buf->Unlock();
            in_buf->SetCurrentLength(static_cast<DWORD>(nv12_buf_.size()));
        }

        ComPtr<IMFSample> sample;
        MFCreateSample(sample.GetAddressOf());
        sample->AddBuffer(in_buf.Get());
        sample->SetSampleTime(static_cast<LONGLONG>(capture_qpc_us * 10));
        sample->SetSampleDuration(166666);

        HRESULT hr_in = mf_encoder_->ProcessInput(0, sample.Get(), 0);
        if (hr_in == MF_E_NOTACCEPTING) {
            DrainMfOutput(frame_id, capture_qpc_us);
            hr_in = mf_encoder_->ProcessInput(0, sample.Get(), 0);
        }
        if (FAILED(hr_in) && (capture_qpc_us - last_mf_err_log_us_ >= 3'000'000)) {
            last_mf_err_log_us_ = capture_qpc_us;
            SONIC_LOG_ENC(LOG_LEVEL_WARN, "[MF Stream %u] ProcessInput failed: hr=0x%08X",
                          stream_id_, static_cast<uint32_t>(hr_in));
        }
        DrainMfOutput(frame_id, capture_qpc_us);
        return true;
    }

    uint32_t stream_id_ = 0;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t enc_w_ = 0;
    uint32_t enc_h_ = 0;
    bool initialized_ = false;
    std::atomic<bool> force_idr_{false};
    bool use_mf_fallback_ = false;
    bool mf_started_ = false;
    uint64_t last_mf_err_log_us_ = 0;

    ComPtr<ID3D11Device> d3d_device_;
    ComPtr<ID3D11Texture2D> shared_gpu_texture_;
    ComPtr<ID3D11DeviceContext> d3d_context_;
    ComPtr<ID3D11Texture2D> staging_texture_;
    ComPtr<IMFTransform> mf_encoder_;
    ComPtr<ICodecAPI> mf_codec_api_;
    std::vector<uint8_t> nv12_buf_;
    std::vector<uint8_t> sps_pps_header_;
    HMODULE nvenc_dll_ = nullptr;
    NV_ENCODE_API_FUNCTION_LIST fn_{};
    void* encoder_ = nullptr;
    NV_ENC_CONFIG encode_config_{};
    NV_ENC_INITIALIZE_PARAMS init_params_{};
    NV_ENC_REGISTERED_PTR registered_resource_ = nullptr;
    NV_ENC_OUTPUT_PTR bitstream_buffer_ = nullptr;

    uint64_t encoded_frames_ = 0;
    uint64_t total_bytes_ = 0;
    std::mutex encode_mutex_;
    EncodedPacketCallback packet_callback_;
};

} // namespace sonic::host

