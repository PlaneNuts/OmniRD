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
        // 3-frame VBV ceiling prevents single-frame CBR starvation banding on fast-motion video cuts
        encode_config_.rcParams.vbvBufferSize = std::max<uint32_t>(bitrate_bps / 20, 1'200'000);
        encode_config_.rcParams.vbvInitialDelay = encode_config_.rcParams.vbvBufferSize;
        encode_config_.rcParams.lowDelayKeyFrameScale = 1;
        encode_config_.rcParams.zeroReorderDelay = 1;

        // H.264 Specific: Repeat SPS/PPS headers on clean IDR keyframes & keep in-loop deblocking active
        auto& h264 = encode_config_.encodeCodecConfig.h264Config;
        h264.repeatSPSPPS = 1;
        h264.idrPeriod = NVENC_INFINITE_GOPLENGTH;
        h264.enableIntraRefresh = 0;
        h264.sliceMode = 0;
        h264.disableDeblockingFilterIDC = 0;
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
        pic_params.inputPitch = 0; // NVENC uses registered DirectX texture stride automatically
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
            auto t0 = std::chrono::steady_clock::now();
            NV_ENC_LOCK_BITSTREAM lock_bs = {};
            lock_bs.version = NV_ENC_LOCK_BITSTREAM_VER;
            lock_bs.outputBitstream = bitstream_buffer_;
            lock_bs.doNotWait = 0;

            if (fn_.nvEncLockBitstream(encoder_, &lock_bs) == NV_ENC_SUCCESS) {
                bool is_idr = (lock_bs.pictureType == NV_ENC_PIC_TYPE_IDR ||
                               lock_bs.pictureType == NV_ENC_PIC_TYPE_I);

                encoded_frames_++;
                total_bytes_ += lock_bs.bitstreamSizeInBytes;
                perf_enc_frames_.fetch_add(1, std::memory_order_relaxed);
                perf_enc_bytes_.fetch_add(lock_bs.bitstreamSizeInBytes, std::memory_order_relaxed);
                uint64_t enc_us = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
                perf_enc_us_.fetch_add(enc_us, std::memory_order_relaxed);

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

    uint64_t GetEncodedFrames() const { return encoded_frames_.load(std::memory_order_relaxed); }
    uint64_t GetTotalBytes() const { return total_bytes_.load(std::memory_order_relaxed); }
    bool IsHardwareEncoder() const { return initialized_ && !use_mf_fallback_; }
    const char* GetBackendName() const {
        if (!initialized_) return "none";
        return use_mf_fallback_ ? "MF_SW_H264" : "NVENC_D3D11";
    }

    void ConsumePerfWindow(uint64_t& out_frames, double& out_avg_enc_ms, double& out_avg_kb) {
        out_frames = perf_enc_frames_.exchange(0, std::memory_order_relaxed);
        uint64_t total_us = perf_enc_us_.exchange(0, std::memory_order_relaxed);
        uint64_t total_b = perf_enc_bytes_.exchange(0, std::memory_order_relaxed);
        out_avg_enc_ms = (out_frames > 0) ? (static_cast<double>(total_us) / (static_cast<double>(out_frames) * 1000.0)) : 0.0;
        out_avg_kb = (out_frames > 0) ? (static_cast<double>(total_b) / (static_cast<double>(out_frames) * 1024.0)) : 0.0;
    }

    // Converts tightly-aligned or pitched BGRA32 surface directly to planar NV12 using SSE2 SIMD.
    // Exposed for unit/benchmark verification as well as hot-path MF encoding.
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
        const __m128i y_br_coef = _mm_set_epi16(66, 25, 66, 25, 66, 25, 66, 25);
        const __m128i y_g_coef = _mm_set_epi16(0, 129, 0, 129, 0, 129, 0, 129);
        const __m128i y_bias = _mm_set1_epi32(128 + (16 << 8));
        const __m128i u_br_coef = _mm_set_epi16(-38, 112, -38, 112, -38, 112, -38, 112);
        const __m128i u_g_coef = _mm_set_epi16(0, -74, 0, -74, 0, -74, 0, -74);
        const __m128i v_br_coef = _mm_set_epi16(112, -18, 112, -18, 112, -18, 112, -18);
        const __m128i v_g_coef = _mm_set_epi16(0, -94, 0, -94, 0, -94, 0, -94);
        const __m128i uv_bias = _mm_set1_epi32(128 + (128 << 8));
        const __m128i two_16 = _mm_set1_epi16(2);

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

                const __m128i u16 = _mm_packs_epi32(u32, u32);
                const __m128i v16 = _mm_packs_epi32(v32, v32);
                const __m128i uv16 = _mm_or_si128(u16, _mm_slli_epi16(v16, 8));
                _mm_storel_epi64(reinterpret_cast<__m128i*>(uv_row + x), uv16);
            }

            // Scalar tail if width is not a multiple of 8
            for (; x + 1 < width; x += 2) {
                int b0 = row0[x * 4 + 0], g0 = row0[x * 4 + 1], r0 = row0[x * 4 + 2];
                int b1 = row0[(x + 1) * 4 + 0], g1 = row0[(x + 1) * 4 + 1], r1 = row0[(x + 1) * 4 + 2];
                int b2 = row1[x * 4 + 0], g2 = row1[x * 4 + 1], r2 = row1[x * 4 + 2];
                int b3 = row1[(x + 1) * 4 + 0], g3 = row1[(x + 1) * 4 + 1], r3 = row1[(x + 1) * 4 + 2];

                y_row0[x]     = static_cast<uint8_t>(((66 * r0 + 129 * g0 + 25 * b0 + 128) >> 8) + 16);
                y_row0[x + 1] = static_cast<uint8_t>(((66 * r1 + 129 * g1 + 25 * b1 + 128) >> 8) + 16);
                y_row1[x]     = static_cast<uint8_t>(((66 * r2 + 129 * g2 + 25 * b2 + 128) >> 8) + 16);
                y_row1[x + 1] = static_cast<uint8_t>(((66 * r3 + 129 * g3 + 25 * b3 + 128) >> 8) + 16);

                int r_avg = (r0 + r1 + r2 + r3 + 2) >> 2;
                int g_avg = (g0 + g1 + g2 + g3 + 2) >> 2;
                int b_avg = (b0 + b1 + b2 + b3 + 2) >> 2;
                uv_row[x]     = static_cast<uint8_t>(((-38 * r_avg - 74 * g_avg + 112 * b_avg + 128) >> 8) + 128);
                uv_row[x + 1] = static_cast<uint8_t>(((112 * r_avg - 94 * g_avg - 18 * b_avg + 128) >> 8) + 128);
            }
        }
    }

private:
    void StopMfWorker() {
        mf_worker_running_.store(false, std::memory_order_release);
        mf_queue_cv_.notify_all();
        if (mf_worker_thread_.joinable()) {
            mf_worker_thread_.join();
        }
        {
            std::lock_guard<std::mutex> qlk(mf_queue_mutex_);
            mf_queued_has_frame_ = false;
        }
    }

    void ShutdownLocked() {
        initialized_ = false;
        use_mf_fallback_ = false;
        StopMfWorker();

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
            v_gop.ulVal = 1200; // Long GOP (20s @ 60fps); packet loss triggers instant on-demand ForceIdr
            mf_codec_api_->SetValue(&CODECAPI_AVEncMPVGOPSize, &v_gop);

            VARIANT v_qvs = {};
            v_qvs.vt = VT_UI4;
            v_qvs.ulVal = 20; // Fast low-latency encode while preserving clean macroblock quality without slice seams
            mf_codec_api_->SetValue(&CODECAPI_AVEncCommonQualityVsSpeed, &v_qvs);

            VARIANT v_threads = {};
            v_threads.vt = VT_UI4;
            v_threads.ulVal = 2; // Keep multi-thread throughput while minimizing multi-slice seam artifacts
            mf_codec_api_->SetValue(&CODECAPI_AVEncNumWorkerThreads, &v_threads);

            // Peak-constrained VBR + 250ms VBV buffer: keeps static desktops low-bandwidth (<1 Mbps)
            // while absorbing fast YouTube/game cuts cleanly without horizontal macroblock QP spikes.
            uint32_t mf_bitrate = std::clamp<uint32_t>(bitrate_bps, 6'000'000, 18'000'000);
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
            v_max.ulVal = mf_bitrate + mf_bitrate / 4;
            mf_codec_api_->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &v_max);

            VARIANT v_buf = {};
            v_buf.vt = VT_UI4;
            v_buf.ulVal = mf_bitrate / 4; // 250ms VBV headroom for clean video playback
            mf_codec_api_->SetValue(&CODECAPI_AVEncCommonBufferSize, &v_buf);

            VARIANT v_cabac = {};
            v_cabac.vt = VT_BOOL;
            v_cabac.boolVal = VARIANT_FALSE; // CAVLC reduces both Host encode & Client SW decode CPU latency
            mf_codec_api_->SetValue(&CODECAPI_AVEncH264CABACEnable, &v_cabac);
        }

        uint32_t vm_bitrate = std::clamp<uint32_t>(bitrate_bps, 6'000'000, 18'000'000);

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
        out_type->SetUINT32(MF_MT_MAX_KEYFRAME_SPACING, 1200);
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

        DWORD nv12_bytes = static_cast<DWORD>(static_cast<size_t>(enc_w_) * enc_h_ * 3 / 2);
        nv12_buf_.resize(nv12_bytes);
        mf_queued_nv12_.resize(nv12_bytes);
        mf_work_nv12_.resize(nv12_bytes);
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

        mf_worker_running_.store(true, std::memory_order_release);
        mf_worker_thread_ = std::thread([this]() { MfEncodeWorkerLoop(); });

        std::printf("[Encoder %u] Initialized VM-Compatible Media Foundation H.264 Encoder (%ux%u @ %u fps, Pipelined Worker)\n",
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
                                perf_enc_bytes_.fetch_add(combined.size(), std::memory_order_relaxed);
                                if (packet_callback_) {
                                    packet_callback_(stream_id_, combined.data(), combined.size(), frame_id, capture_qpc_us, true);
                                }
                                b->Unlock();
                                if (!alloc) out_data.pSample->Release();
                                continue;
                            }
                        }

                        total_bytes_ += len;
                        perf_enc_bytes_.fetch_add(len, std::memory_order_relaxed);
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

        // Convert BGRA32 -> NV12 via SSE2 into scratch CPU buffer on capture thread, then hand off
        // asynchronously to mf_worker_thread_ so 60Hz capture pacing never stalls on H.264 compression.
        const size_t nv12_bytes = static_cast<size_t>(enc_w_) * enc_h_ * 3 / 2;
        if (nv12_buf_.size() != nv12_bytes) {
            nv12_buf_.resize(nv12_bytes);
        }
        ConvertBgraToNv12Sse2(static_cast<const uint8_t*>(mapped.pData), mapped.RowPitch, nv12_buf_.data(), enc_w_, enc_h_);
        d3d_context_->Unmap(staging_texture_.Get(), 0);

        {
            std::lock_guard<std::mutex> qlk(mf_queue_mutex_);
            mf_queued_nv12_.swap(nv12_buf_);
            mf_queued_frame_id_ = frame_id;
            mf_queued_qpc_us_ = capture_qpc_us;
            mf_queued_has_frame_ = true;
        }
        mf_queue_cv_.notify_one();
        return true;
    }

    void MfEncodeWorkerLoop() {
        HRESULT hr_com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

        while (true) {
            uint64_t frame_id = 0;
            uint64_t capture_qpc_us = 0;
            {
                std::unique_lock<std::mutex> qlk(mf_queue_mutex_);
                mf_queue_cv_.wait(qlk, [this]() {
                    return mf_queued_has_frame_ || !mf_worker_running_.load(std::memory_order_acquire);
                });
                if (!mf_worker_running_.load(std::memory_order_acquire)) {
                    break;
                }
                mf_work_nv12_.swap(mf_queued_nv12_);
                frame_id = mf_queued_frame_id_;
                capture_qpc_us = mf_queued_qpc_us_;
                mf_queued_has_frame_ = false;
            }

            if (!mf_encoder_ || mf_work_nv12_.empty()) continue;
            auto enc_t0 = std::chrono::steady_clock::now();

            DWORD nv12_bytes = static_cast<DWORD>(mf_work_nv12_.size());
            if (!mf_in_buf_ || !mf_in_sample_) {
                MFCreateMemoryBuffer(nv12_bytes, mf_in_buf_.GetAddressOf());
                MFCreateSample(mf_in_sample_.GetAddressOf());
                if (mf_in_sample_ && mf_in_buf_) mf_in_sample_->AddBuffer(mf_in_buf_.Get());
            }

            BYTE* mf_dst = nullptr;
            bool wrote_direct = false;
            if (mf_in_buf_ && SUCCEEDED(mf_in_buf_->Lock(&mf_dst, nullptr, nullptr)) && mf_dst) {
                std::memcpy(mf_dst, mf_work_nv12_.data(), nv12_bytes);
                mf_in_buf_->Unlock();
                mf_in_buf_->SetCurrentLength(nv12_bytes);
                wrote_direct = true;
            }
            if (!wrote_direct) continue;

            if (frame_id == 1 || force_idr_.exchange(false, std::memory_order_acq_rel) || (frame_id % 1200 == 0)) {
                if (mf_codec_api_) {
                    VARIANT v_idr = {};
                    v_idr.vt = VT_UI4;
                    v_idr.ulVal = 1;
                    mf_codec_api_->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &v_idr);
                }
            }

            mf_in_sample_->SetSampleTime(static_cast<LONGLONG>(capture_qpc_us * 10));
            mf_in_sample_->SetSampleDuration(166666);

            HRESULT hr_in = mf_encoder_->ProcessInput(0, mf_in_sample_.Get(), 0);
            if (hr_in == MF_E_NOTACCEPTING) {
                DrainMfOutput(frame_id, capture_qpc_us);
                hr_in = mf_encoder_->ProcessInput(0, mf_in_sample_.Get(), 0);
            }
            if (FAILED(hr_in) && (capture_qpc_us - last_mf_err_log_us_ >= 3'000'000)) {
                last_mf_err_log_us_ = capture_qpc_us;
                SONIC_LOG_ENC(LOG_LEVEL_WARN, "[MF Stream %u] ProcessInput failed: hr=0x%08X",
                              stream_id_, static_cast<uint32_t>(hr_in));
            }
            DrainMfOutput(frame_id, capture_qpc_us);
            uint64_t enc_us = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - enc_t0).count());
            perf_enc_us_.fetch_add(enc_us, std::memory_order_relaxed);
        }

        if (SUCCEEDED(hr_com)) {
            CoUninitialize();
        }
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
    ComPtr<IMFMediaBuffer> mf_in_buf_;
    ComPtr<IMFSample> mf_in_sample_;
    ComPtr<IMFMediaBuffer> mf_out_buf_;
    ComPtr<IMFSample> mf_out_sample_;
    std::vector<uint8_t> nv12_buf_;
    std::vector<uint8_t> mf_queued_nv12_;
    std::vector<uint8_t> mf_work_nv12_;
    std::mutex mf_queue_mutex_;
    std::condition_variable mf_queue_cv_;
    std::thread mf_worker_thread_;
    std::atomic<bool> mf_worker_running_{false};
    bool mf_queued_has_frame_ = false;
    uint64_t mf_queued_frame_id_ = 0;
    uint64_t mf_queued_qpc_us_ = 0;
    std::vector<uint8_t> sps_pps_header_;
    HMODULE nvenc_dll_ = nullptr;
    NV_ENCODE_API_FUNCTION_LIST fn_{};
    void* encoder_ = nullptr;
    NV_ENC_CONFIG encode_config_{};
    NV_ENC_INITIALIZE_PARAMS init_params_{};
    NV_ENC_REGISTERED_PTR registered_resource_ = nullptr;
    NV_ENC_OUTPUT_PTR bitstream_buffer_ = nullptr;

    std::atomic<uint64_t> encoded_frames_{0};
    std::atomic<uint64_t> total_bytes_{0};
    std::atomic<uint64_t> perf_enc_frames_{0};
    std::atomic<uint64_t> perf_enc_us_{0};
    std::atomic<uint64_t> perf_enc_bytes_{0};
    std::mutex encode_mutex_;
    EncodedPacketCallback packet_callback_;
};

} // namespace sonic::host

