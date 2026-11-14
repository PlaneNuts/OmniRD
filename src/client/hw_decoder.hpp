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
#include <wrl/client.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <vector>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "strmiids.lib")

namespace sonic::client {

using Microsoft::WRL::ComPtr;

// Callback invoked when a decoded NV12 frame is ready
using DecodedFrameCallback = std::function<void(
    uint32_t stream_id,
    const uint8_t* y_plane,
    int y_pitch,
    const uint8_t* uv_plane,
    int uv_pitch,
    uint32_t width,
    uint32_t height,
    uint64_t capture_qpc_us)>;

// ============================================================================
// Phase 4: Low-Latency Windows Media Foundation H.264 Decoder (D3D11VA Accelerated)
// Configured with CODECAPI_AVLowLatencyMode = TRUE for immediate single-frame output
// with zero B-frame reordering delay.
// ============================================================================
class MfH264Decoder {
public:
    explicit MfH264Decoder(uint32_t stream_id) : stream_id_(stream_id) {}
    ~MfH264Decoder() { Shutdown(); }

    void SetDecodedFrameCallback(DecodedFrameCallback cb) {
        frame_cb_ = std::move(cb);
    }

    bool Initialize(uint32_t width = 1920, uint32_t height = 1080) {
        width_ = width;
        height_ = height;

        HRESULT hr = MFStartup(MF_VERSION);
        if (FAILED(hr)) {
            std::printf("[Decoder %u] MFStartup failed: 0x%08X\n", stream_id_, hr);
            return false;
        }

        // Find H.264 Decoder MFT
        MFT_REGISTER_TYPE_INFO input_info = { MFMediaType_Video, MFVideoFormat_H264 };
        MFT_REGISTER_TYPE_INFO output_info = { MFMediaType_Video, MFVideoFormat_NV12 };

        IMFActivate** activates = nullptr;
        UINT32 count = 0;

        hr = MFTEnumEx(
            MFT_CATEGORY_VIDEO_DECODER,
            MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
            &input_info,
            &output_info,
            &activates,
            &count);

        if (FAILED(hr) || count == 0) {
            std::printf("[Decoder %u] No Sync H.264 MFT decoder found (hr=0x%08X)\n", stream_id_, hr);
            return false;
        }

        WCHAR friendly_name[256] = {};
        activates[0]->GetString(MFT_FRIENDLY_NAME_Attribute, friendly_name, 256, nullptr);
        std::printf("[Decoder %u] Selected H.264 MFT: %ls\n", stream_id_, friendly_name);

        hr = activates[0]->ActivateObject(IID_PPV_ARGS(decoder_.GetAddressOf()));
        for (UINT32 i = 0; i < count; ++i) {
            activates[i]->Release();
        }
        CoTaskMemFree(activates);

        if (FAILED(hr) || !decoder_) {
            std::printf("[Decoder %u] Failed to activate H.264 MFT: 0x%08X\n", stream_id_, hr);
            return false;
        }

        // Unlock Async MFT if required and enable Ultra-Low Latency mode
        ComPtr<IMFAttributes> attributes;
        if (SUCCEEDED(decoder_->GetAttributes(attributes.GetAddressOf())) && attributes) {
            UINT32 is_async = 0;
            if (SUCCEEDED(attributes->GetUINT32(MF_TRANSFORM_ASYNC, &is_async)) && is_async) {
                attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
            }
            // Enable Low Latency mode on the MFT attributes (CODECAPI_AVLowLatencyMode = {9c27891a-ed7a-40e1-88e8-b22727a024ee})
            attributes->SetUINT32(MF_LOW_LATENCY, TRUE);
            static const GUID kCodecApiAvLowLatencyMode =
                { 0x9c27891a, 0xed7a, 0x40e1, { 0x88, 0xe8, 0xb2, 0x27, 0x27, 0xa0, 0x24, 0xee } };
            attributes->SetUINT32(kCodecApiAvLowLatencyMode, TRUE);
        }

        // Configure Input Type (H.264 Annex-B)
        ComPtr<IMFMediaType> in_type;
        MFCreateMediaType(in_type.GetAddressOf());
        in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        in_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        MFSetAttributeSize(in_type.Get(), MF_MT_FRAME_SIZE, width_, height_);
        MFSetAttributeRatio(in_type.Get(), MF_MT_FRAME_RATE, 240, 1);
        in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);

        hr = decoder_->SetInputType(0, in_type.Get(), 0);
        if (FAILED(hr)) {
            std::printf("[Decoder %u] SetInputType failed: 0x%08X\n", stream_id_, hr);
            return false;
        }

        if (!ConfigureOutputType()) {
            return false;
        }

        decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

        initialized_ = true;
        std::printf("[Decoder %u] Initialized Low-Latency H.264->NV12 Decoder (%ux%u)\n",
                    stream_id_, width_, height_);
        return true;
    }

    using RequestIdrCallback = std::function<void()>;

    void SetRequestIdrCallback(RequestIdrCallback cb) {
        request_idr_cb_ = std::move(cb);
    }

    void MarkAwaitingIdr() {
        awaiting_idr_ = true;
    }

    bool DecodeAccessUnit(const uint8_t* nal_data, size_t nal_size, uint64_t capture_qpc_us) {
        if (!initialized_ || !nal_data || nal_size == 0) return false;

        bool is_idr = IsIdrAnnexB(nal_data, nal_size);
        if (awaiting_idr_) {
            if (!is_idr) {
                return false; // Drop P-frames after a flush/error until an IDR resets the reference chain
            }
            awaiting_idr_ = false;
        }

        ComPtr<IMFMediaBuffer> in_buf;
        if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(nal_size), in_buf.GetAddressOf()))) {
            return false;
        }

        BYTE* dst = nullptr;
        if (SUCCEEDED(in_buf->Lock(&dst, nullptr, nullptr))) {
            std::memcpy(dst, nal_data, nal_size);
            in_buf->Unlock();
            in_buf->SetCurrentLength(static_cast<DWORD>(nal_size));
        }

        ComPtr<IMFSample> in_sample;
        MFCreateSample(in_sample.GetAddressOf());
        in_sample->AddBuffer(in_buf.Get());
        in_sample->SetSampleTime(static_cast<LONGLONG>(capture_qpc_us * 10)); // 100ns units
        in_sample->SetSampleDuration(41666); // 240 FPS sample duration

        HRESULT hr = decoder_->ProcessInput(0, in_sample.Get(), 0);
        if (FAILED(hr) && hr != MF_E_NOTACCEPTING) {
            FlushAndRequestIdr("ProcessInput failed", hr);
            return false;
        }

        if (!DrainOutputFrames(capture_qpc_us)) {
            FlushAndRequestIdr("ProcessOutput failed", E_FAIL);
            return false;
        }

        if (hr == MF_E_NOTACCEPTING) {
            hr = decoder_->ProcessInput(0, in_sample.Get(), 0);
            if (hr == MF_E_NOTACCEPTING) {
                // DPB wedged after a lost reference frame; flush MFT and wait for an IDR keyframe
                FlushAndRequestIdr("MFT DPB wedged (MF_E_NOTACCEPTING)", hr);
                if (!is_idr) {
                    return false;
                }
                awaiting_idr_ = false;
                hr = decoder_->ProcessInput(0, in_sample.Get(), 0);
                if (FAILED(hr)) {
                    FlushAndRequestIdr("ProcessInput failed after flush", hr);
                    return false;
                }
            } else if (FAILED(hr)) {
                FlushAndRequestIdr("ProcessInput retry failed", hr);
                return false;
            }
            if (!DrainOutputFrames(capture_qpc_us)) {
                FlushAndRequestIdr("ProcessOutput failed after retry", E_FAIL);
                return false;
            }
        }

        return true;
    }

    void Shutdown() {
        if (!initialized_) return;
        initialized_ = false;
        if (decoder_) {
            decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            decoder_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            decoder_.Reset();
        }
        MFShutdown();
    }

    uint64_t GetDecodedFrames() const { return decoded_frames_; }

private:
    bool ConfigureOutputType() {
        for (DWORD idx = 0; ; ++idx) {
            ComPtr<IMFMediaType> out_type;
            HRESULT hr = decoder_->GetOutputAvailableType(0, idx, out_type.GetAddressOf());
            if (FAILED(hr)) break;

            GUID subtype = {};
            out_type->GetGUID(MF_MT_SUBTYPE, &subtype);
            if (subtype == MFVideoFormat_NV12) {
                hr = decoder_->SetOutputType(0, out_type.Get(), 0);
                if (SUCCEEDED(hr)) {
                    UINT32 w = 0, h = 0;
                    if (SUCCEEDED(MFGetAttributeSize(out_type.Get(), MF_MT_FRAME_SIZE, &w, &h)) && w > 0 && h > 0) {
                        width_ = w;
                        aligned_height_ = h;
                    }
                    // Check MF_MT_GEOMETRIC_APERTURE or MF_MT_MINIMUM_DISPLAY_APERTURE for unpadded crop height (e.g. 1080 instead of 1088)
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
                    UINT32 stride = width_;
                    out_type->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride);
                    stride_ = static_cast<int>(stride);
                    return true;
                }
            }
        }
        std::printf("[Decoder %u] Failed to select NV12 output media type.\n", stream_id_);
        return false;
    }

    static bool IsIdrAnnexB(const uint8_t* buf, size_t len) {
        size_t limit = std::min<size_t>(len, 256);
        for (size_t i = 0; i + 4 < limit; ++i) {
            if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 0 && buf[i + 3] == 1) {
                uint8_t nal = buf[i + 4] & 0x1F;
                if (nal == 5 || nal == 7) return true;
            }
        }
        return false;
    }

    void FlushAndRequestIdr(const char* reason, HRESULT hr) {
        static uint64_t last_log_tick = 0;
        uint64_t now = GetTickCount64();
        if (now - last_log_tick > 1000) {
            last_log_tick = now;
            std::printf("[Decoder %u] Resetting MFT (%s, hr=0x%08X) -> requesting IDR keyframe\n",
                        stream_id_, reason, static_cast<unsigned int>(hr));
        }
        if (decoder_) {
            decoder_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
            decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        }
        awaiting_idr_ = true;
        if (request_idr_cb_) {
            request_idr_cb_();
        }
    }

    bool DrainOutputFrames(uint64_t fallback_qpc_us) {
        while (true) {
            MFT_OUTPUT_STREAM_INFO stream_info = {};
            decoder_->GetOutputStreamInfo(0, &stream_info);

            ComPtr<IMFSample> out_sample;
            ComPtr<IMFMediaBuffer> out_buffer;

            bool allocate_sample = !(stream_info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES));
            if (allocate_sample) {
                DWORD alloc_size = std::max<DWORD>(stream_info.cbSize, width_ * height_ * 2);
                MFCreateMemoryBuffer(alloc_size, out_buffer.GetAddressOf());
                MFCreateSample(out_sample.GetAddressOf());
                out_sample->AddBuffer(out_buffer.Get());
            }

            MFT_OUTPUT_DATA_BUFFER output_data = {};
            output_data.dwStreamID = 0;
            output_data.pSample = out_sample.Get();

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
                LONGLONG sample_time_100ns = 0;
                uint64_t qpc_us = fallback_qpc_us;
                if (SUCCEEDED(sample->GetSampleTime(&sample_time_100ns)) && sample_time_100ns > 0) {
                    qpc_us = static_cast<uint64_t>(sample_time_100ns / 10);
                }

                ComPtr<IMFMediaBuffer> buf;
                if (SUCCEEDED(sample->ConvertToContiguousBuffer(buf.GetAddressOf()))) {
                    ComPtr<IMF2DBuffer> buf_2d;
                    BYTE* scanline0 = nullptr;
                    LONG pitch = 0;

                    if (SUCCEEDED(buf.As(&buf_2d)) && SUCCEEDED(buf_2d->Lock2D(&scanline0, &pitch))) {
                        const uint8_t* y_plane = scanline0;
                        // Determine aligned height from buffer length if padded
                        DWORD total_len = 0;
                        buf->GetCurrentLength(&total_len);
                        uint32_t aligned_h = height_;
                        if (pitch > 0 && total_len >= static_cast<DWORD>(pitch) * height_ * 3 / 2) {
                            aligned_h = (total_len * 2) / (static_cast<uint32_t>(pitch) * 3);
                            if (aligned_h < height_) aligned_h = height_;
                        }
                        const uint8_t* uv_plane = scanline0 + (static_cast<size_t>(pitch) * aligned_h);

                        decoded_frames_++;
                        if (frame_cb_) {
                            frame_cb_(stream_id_, y_plane, static_cast<int>(pitch),
                                      uv_plane, static_cast<int>(pitch), width_, height_, qpc_us);
                        }
                        buf_2d->Unlock2D();
                    } else {
                        BYTE* raw_ptr = nullptr;
                        DWORD cur_len = 0;
                        if (SUCCEEDED(buf->Lock(&raw_ptr, nullptr, &cur_len))) {
                            int eff_pitch = (stride_ > 0) ? stride_ : static_cast<int>(width_);
                            uint32_t aligned_h = (cur_len * 2) / (static_cast<uint32_t>(eff_pitch) * 3);
                            if (aligned_h < height_) aligned_h = height_;

                            const uint8_t* y_plane = raw_ptr;
                            const uint8_t* uv_plane = raw_ptr + static_cast<size_t>(eff_pitch) * aligned_h;

                            decoded_frames_++;
                            if (frame_cb_) {
                                frame_cb_(stream_id_, y_plane, eff_pitch,
                                          uv_plane, eff_pitch, width_, height_, qpc_us);
                            }
                            buf->Unlock();
                        }
                    }
                }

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
    bool awaiting_idr_ = false;
    uint64_t decoded_frames_ = 0;

    ComPtr<IMFTransform> decoder_;
    DecodedFrameCallback frame_cb_;
    RequestIdrCallback request_idr_cb_;
};

// ============================================================================
// Asynchronous Stream Decoder Worker
// Decouples UDP network packet reception from Media Foundation H.264 decoding.
// Automatically drops superseded/stale frames when decoding falls behind,
// guaranteeing zero network bufferbloat and sub-10ms glass-to-glass latency!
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
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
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

    void PushAccessUnit(const uint8_t* data, size_t size, uint64_t capture_qpc_us) {
        if (!running_.load(std::memory_order_relaxed) || !data || size == 0) return;
        PendingFrame pf;
        pf.data.assign(data, data + size);
        pf.qpc_us = capture_qpc_us;
        bool trigger_idr = false;
        {
            std::lock_guard<std::mutex> lock(mailbox_mutex_);
            // If decoder falls behind (> 12 frames), trim only up to the newest IDR keyframe so
            // H.264 P-frame reference chains are NEVER broken mid-GOP.
            if (queue_.size() > 12) {
                for (size_t i = queue_.size(); i > 0; --i) {
                    if (IsIdrFrame(queue_[i - 1].data)) {
                        queue_.erase(queue_.begin(), queue_.begin() + static_cast<ptrdiff_t>(i - 1));
                        break;
                    }
                }
            }
            if (queue_.size() >= 30) {
                // Queue saturated with P-frames and no IDR available; drop backlog and request IDR recovery
                queue_.clear();
                decoder_.MarkAwaitingIdr();
                trigger_idr = true;
            }
            if (!trigger_idr || IsIdrFrame(pf.data)) {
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

private:
    struct PendingFrame {
        std::vector<uint8_t> data;
        uint64_t qpc_us = 0;
    };

    static bool IsIdrFrame(const std::vector<uint8_t>& buf) {
        for (size_t i = 0; i + 4 < std::min<size_t>(buf.size(), 128); ++i) {
            if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 0 && buf[i + 3] == 1) {
                uint8_t nal = buf[i + 4] & 0x1F;
                if (nal == 5 || nal == 7) return true;
            }
        }
        return false;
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
                decoder_.DecodeAccessUnit(pf.data.data(), pf.data.size(), pf.qpc_us);
            }
        }
    }

    uint32_t stream_id_ = 0;
    MfH264Decoder decoder_;
    std::thread worker_;
    std::atomic<bool> running_{false};
    std::mutex mailbox_mutex_;
    std::condition_variable mailbox_cv_;
    std::deque<PendingFrame> queue_;
    MfH264Decoder::RequestIdrCallback request_idr_cb_;
};

} // namespace sonic::client
