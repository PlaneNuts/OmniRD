#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d11.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <vector>

#include "nvEncodeAPI.h"

namespace sonic::host {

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
        force_idr_ = true;
    }

    bool Initialize(ID3D11Device* d3d_device, ID3D11Texture2D* shared_gpu_texture,
                    uint32_t width, uint32_t height, uint32_t fps = 60, uint32_t bitrate_bps = 15'000'000) {
        d3d_device_ = d3d_device;
        width_ = width;
        height_ = height;

        // 1. Dynamically load nvEncodeAPI64.dll from System32
        nvenc_dll_ = LoadLibraryA("nvEncodeAPI64.dll");
        if (!nvenc_dll_) {
            std::printf("[NVENC %u] Failed to load nvEncodeAPI64.dll\n", stream_id_);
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
        session_params.device = d3d_device_;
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

        // Rate Control: CBR Low-Delay HQ
        encode_config_.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
        encode_config_.rcParams.averageBitRate = bitrate_bps;
        encode_config_.rcParams.maxBitRate = bitrate_bps;
        encode_config_.rcParams.vbvBufferSize = bitrate_bps / fps; // 1-frame VBV buffer for ultra-low latency
        encode_config_.rcParams.vbvInitialDelay = encode_config_.rcParams.vbvBufferSize;
        encode_config_.rcParams.lowDelayKeyFrameScale = 1;
        encode_config_.rcParams.zeroReorderDelay = 1;

        // H.264 Specific: Periodic Intra-Refresh & Repeat SPS/PPS headers
        auto& h264 = encode_config_.encodeCodecConfig.h264Config;
        h264.repeatSPSPPS = 1;
        h264.idrPeriod = NVENC_INFINITE_GOPLENGTH;
        h264.enableIntraRefresh = 1;
        h264.intraRefreshPeriod = fps;     // Full wave refresh every 1 second (60 frames)
        h264.intraRefreshCnt = 5;          // Refresh across 5 frames to avoid packet bursts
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
        init_params_.frameRateNum = fps;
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
        reg_res.resourceToRegister = shared_gpu_texture;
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

        initialized_ = true;
        std::printf("[NVENC %u] Initialized H.264 Hardware Encoder (%ux%u @ %u fps, %u Mbps, P1/ULL, Intra-Refresh ON)\n",
                    stream_id_, width_, height_, fps, bitrate_bps / 1'000'000);
        return true;
    }

    bool EncodeFrame(uint64_t frame_id, uint64_t capture_qpc_us) {
        if (!initialized_) return false;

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

        // Force IDR on first frame or periodic client sync (~every 120 frames so late joiners can decode immediately)
        if (frame_id == 1 || force_idr_ || (frame_id % 120 == 0)) {
            pic_params.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
            force_idr_ = false;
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
        if (!initialized_) return;
        initialized_ = false;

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

    uint64_t GetEncodedFrames() const { return encoded_frames_; }
    uint64_t GetTotalBytes() const { return total_bytes_; }

private:
    uint32_t stream_id_ = 0;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    bool initialized_ = false;
    bool force_idr_ = false;

    ID3D11Device* d3d_device_ = nullptr;
    HMODULE nvenc_dll_ = nullptr;
    NV_ENCODE_API_FUNCTION_LIST fn_{};
    void* encoder_ = nullptr;
    NV_ENC_CONFIG encode_config_{};
    NV_ENC_INITIALIZE_PARAMS init_params_{};
    NV_ENC_REGISTERED_PTR registered_resource_ = nullptr;
    NV_ENC_OUTPUT_PTR bitstream_buffer_ = nullptr;

    uint64_t encoded_frames_ = 0;
    uint64_t total_bytes_ = 0;
    EncodedPacketCallback packet_callback_;
};

} // namespace sonic::host

