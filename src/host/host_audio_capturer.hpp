#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <ksmedia.h>
#include <functiondiscoverykeys_devpkey.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "logger.hpp"
#include "protocol.h"

namespace sonic::host {

using Microsoft::WRL::ComPtr;

// ============================================================================
// Host -> Client Low-Latency System Audio Capturer (WASAPI Loopback)
// Captures whatever audio Windows plays on the default playback endpoint and
// converts any format/sample-rate cleanly to 48kHz Stereo 16-bit PCM (5ms chunks).
// ============================================================================
class HostAudioCapturer {
public:
    using AudioPacketCallback = std::function<void(const HostAudioPacket&)>;

    HostAudioCapturer() = default;
    ~HostAudioCapturer() { Shutdown(); }

    HostAudioCapturer(const HostAudioCapturer&) = delete;
    HostAudioCapturer& operator=(const HostAudioCapturer&) = delete;

    void SetAudioPacketCallback(AudioPacketCallback cb) {
        packet_cb_ = std::move(cb);
    }

    void SetActiveClientFlag(const std::atomic<bool>* flag) {
        active_client_flag_ = flag;
    }

    void Start(std::atomic<bool>& running_flag) {
        if (started_.exchange(true)) return;
        capture_thread_ = std::thread([this, &running_flag]() {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            RunLoop(running_flag);
        });
    }

    void Shutdown() {
        started_.store(false);
        if (capture_thread_.joinable()) {
            capture_thread_.join();
        }
    }

    uint64_t GetPacketsSent() const {
        return packets_sent_.load(std::memory_order_relaxed);
    }

private:
    enum class SampleKind { Unknown, Float32, Pcm16, Pcm24, Pcm32 };

    struct MixInfo {
        uint32_t sample_rate = 48000;
        uint16_t channels = 2;
        uint16_t bits_per_sample = 32;
        uint16_t block_align = 8;
        SampleKind kind = SampleKind::Float32;
    };

    static MixInfo ParseWaveFormat(const WAVEFORMATEX* wf) {
        MixInfo info;
        if (!wf) return info;
        info.sample_rate = wf->nSamplesPerSec;
        info.channels = std::max<uint16_t>(1, wf->nChannels);
        info.bits_per_sample = wf->wBitsPerSample;
        info.block_align = std::max<uint16_t>(1, wf->nBlockAlign);

        if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
            info.kind = SampleKind::Float32;
        } else if (wf->wFormatTag == WAVE_FORMAT_PCM) {
            if (wf->wBitsPerSample == 16) info.kind = SampleKind::Pcm16;
            else if (wf->wBitsPerSample == 24) info.kind = SampleKind::Pcm24;
            else if (wf->wBitsPerSample == 32) info.kind = SampleKind::Pcm32;
        } else if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
            const auto* wfe = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
            if (IsEqualGUID(wfe->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)) {
                info.kind = SampleKind::Float32;
            } else if (IsEqualGUID(wfe->SubFormat, KSDATAFORMAT_SUBTYPE_PCM)) {
                if (wf->wBitsPerSample == 16) info.kind = SampleKind::Pcm16;
                else if (wf->wBitsPerSample == 24) info.kind = SampleKind::Pcm24;
                else if (wf->wBitsPerSample == 32) info.kind = SampleKind::Pcm32;
            }
        }
        return info;
    }

    static float ReadSampleNormalized(const uint8_t* ptr, SampleKind kind) {
        switch (kind) {
            case SampleKind::Float32: {
                float v = 0.0f;
                std::memcpy(&v, ptr, sizeof(float));
                return std::clamp(v, -1.0f, 1.0f);
            }
            case SampleKind::Pcm16: {
                int16_t v = 0;
                std::memcpy(&v, ptr, sizeof(int16_t));
                return static_cast<float>(v) / 32768.0f;
            }
            case SampleKind::Pcm24: {
                int32_t v = (static_cast<int32_t>(ptr[0])) |
                            (static_cast<int32_t>(ptr[1]) << 8) |
                            (static_cast<int32_t>(static_cast<int8_t>(ptr[2])) << 16);
                return static_cast<float>(v) / 8388608.0f;
            }
            case SampleKind::Pcm32: {
                int32_t v = 0;
                std::memcpy(&v, ptr, sizeof(int32_t));
                return static_cast<float>(static_cast<double>(v) / 2147483648.0);
            }
            default:
                return 0.0f;
        }
    }

    static std::string GetEndpointFriendlyName(IMMDevice* dev) {
        if (!dev) return "Unknown Audio Device";
        ComPtr<IPropertyStore> props;
        if (FAILED(dev->OpenPropertyStore(STGM_READ, props.GetAddressOf())) || !props) {
            return "Windows Audio Device";
        }
        PROPVARIANT var_name;
        PropVariantInit(&var_name);
        std::string name = "Windows Audio Device";
        if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &var_name)) &&
            var_name.vt == VT_LPWSTR && var_name.pwszVal) {
            char utf8[256] = {};
            int n = WideCharToMultiByte(CP_UTF8, 0, var_name.pwszVal, -1, utf8, sizeof(utf8), nullptr, nullptr);
            if (n > 0) name = utf8;
        }
        PropVariantClear(&var_name);
        return name;
    }

    bool InitWasapiLoopback(ComPtr<IAudioClient>& audio_client,
                            ComPtr<IAudioCaptureClient>& capture_client,
                            MixInfo& out_mix) {
        ComPtr<IMMDeviceEnumerator> enumerator;
        HRESULT hr = CoCreateInstance(
            __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.GetAddressOf()));
        if (FAILED(hr) || !enumerator) return false;

        ComPtr<IMMDevice> device;
        if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.GetAddressOf())) || !device) {
            enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, device.GetAddressOf());
        }
        if (!device) {
            ComPtr<IMMDeviceCollection> coll;
            if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, coll.GetAddressOf())) && coll) {
                UINT count = 0;
                coll->GetCount(&count);
                if (count > 0) {
                    coll->Item(0, device.GetAddressOf());
                }
            }
        }
        if (!device) {
            if (!logged_no_device_.exchange(true)) {
                SONIC_LOG_WARN("[Audio] No active Windows playback endpoint found for Host audio loopback (headless VM without audio device?). Retrying in background...");
            }
            return false;
        }

        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                              reinterpret_cast<void**>(audio_client.GetAddressOf()));
        if (FAILED(hr) || !audio_client) return false;

        WAVEFORMATEX* mix_fmt = nullptr;
        hr = audio_client->GetMixFormat(&mix_fmt);
        if (FAILED(hr) || !mix_fmt) return false;

        out_mix = ParseWaveFormat(mix_fmt);
        if (out_mix.kind == SampleKind::Unknown || out_mix.sample_rate == 0) {
            CoTaskMemFree(mix_fmt);
            return false;
        }

        // 25ms shared loopback buffer (no EVENTCALLBACK so all physical & virtual drivers succeed cleanly)
        constexpr REFERENCE_TIME kBufferDuration100ns = 250'000;
        hr = audio_client->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_LOOPBACK,
            kBufferDuration100ns,
            0,
            mix_fmt,
            nullptr);
        CoTaskMemFree(mix_fmt);
        if (FAILED(hr)) {
            SONIC_LOG_WARN("[Audio] WASAPI Loopback IAudioClient::Initialize failed: hr=0x%08X",
                           static_cast<uint32_t>(hr));
            return false;
        }

        hr = audio_client->GetService(__uuidof(IAudioCaptureClient),
                                      reinterpret_cast<void**>(capture_client.GetAddressOf()));
        if (FAILED(hr) || !capture_client) return false;

        hr = audio_client->Start();
        if (FAILED(hr)) return false;

        logged_no_device_.store(false);
        std::string dev_name = GetEndpointFriendlyName(device.Get());
        SONIC_LOG_INFO("[Audio] Host WASAPI Loopback active on '%s' (%u Hz, %u ch -> 48kHz Stereo PCM)",
                       dev_name.c_str(), out_mix.sample_rate, out_mix.channels);
        return true;
    }

    bool IsClientActive() const {
        return !active_client_flag_ || active_client_flag_->load(std::memory_order_relaxed);
    }

    void RunLoop(std::atomic<bool>& running_flag) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);

        ComPtr<IAudioClient> audio_client;
        ComPtr<IAudioCaptureClient> capture_client;
        MixInfo mix;

        std::vector<int16_t> pcm_ring;
        pcm_ring.reserve(4096);

        double resample_pos = 0.0;
        float prev_l = 0.0f, prev_r = 0.0f;
        bool has_prev = false;

        int silence_hangover = 0;
        auto last_init_attempt = std::chrono::steady_clock::time_point{};

        while (started_.load(std::memory_order_relaxed) &&
               running_flag.load(std::memory_order_relaxed)) {
            if (!IsClientActive()) {
                pcm_ring.clear();
                has_prev = false;
                resample_pos = 0.0;
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
                continue;
            }

            if (!audio_client || !capture_client) {
                auto now = std::chrono::steady_clock::now();
                if (last_init_attempt.time_since_epoch().count() == 0 ||
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - last_init_attempt).count() >= 2500) {
                    last_init_attempt = now;
                    audio_client.Reset();
                    capture_client.Reset();
                    InitWasapiLoopback(audio_client, capture_client, mix);
                    pcm_ring.clear();
                    has_prev = false;
                    resample_pos = 0.0;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                continue;
            }

            UINT32 packet_frames = 0;
            HRESULT hr = capture_client->GetNextPacketSize(&packet_frames);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
                SONIC_LOG_INFO("[Audio] Playback endpoint changed/invalidated; re-acquiring WASAPI Loopback...");
                audio_client->Stop();
                audio_client.Reset();
                capture_client.Reset();
                continue;
            }
            if (FAILED(hr)) {
                audio_client.Reset();
                capture_client.Reset();
                continue;
            }

            if (packet_frames == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
                continue;
            }

            while (packet_frames > 0 && started_.load(std::memory_order_relaxed) && IsClientActive()) {
                BYTE* data = nullptr;
                UINT32 num_frames = 0;
                DWORD flags = 0;
                hr = capture_client->GetBuffer(&data, &num_frames, &flags, nullptr, nullptr);
                if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
                    audio_client->Stop();
                    audio_client.Reset();
                    capture_client.Reset();
                    break;
                }
                if (FAILED(hr)) break;

                bool silent = ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0) || !data;
                if (silent && silence_hangover <= 0) {
                    // Nothing playing and hangover tail already sent -> discard pure silence cleanly
                    capture_client->ReleaseBuffer(num_frames);
                } else {
                    size_t stride_bytes = mix.block_align;
                    size_t sample_bytes = mix.bits_per_sample / 8;
                    if (sample_bytes == 0) sample_bytes = 4;

                    if (mix.sample_rate == HOST_AUDIO_SAMPLE_RATE) {
                        for (UINT32 f = 0; f < num_frames; ++f) {
                            float l = 0.0f, r = 0.0f;
                            if (!silent) {
                                const uint8_t* frame_ptr = data + static_cast<size_t>(f) * stride_bytes;
                                l = ReadSampleNormalized(frame_ptr, mix.kind);
                                r = (mix.channels >= 2)
                                        ? ReadSampleNormalized(frame_ptr + sample_bytes, mix.kind)
                                        : l;
                            }
                            pcm_ring.push_back(static_cast<int16_t>(std::lrintf(std::clamp(l, -1.0f, 1.0f) * 32767.0f)));
                            pcm_ring.push_back(static_cast<int16_t>(std::lrintf(std::clamp(r, -1.0f, 1.0f) * 32767.0f)));
                        }
                    } else {
                        const double step = static_cast<double>(mix.sample_rate) /
                                            static_cast<double>(HOST_AUDIO_SAMPLE_RATE);
                        for (UINT32 f = 0; f < num_frames; ++f) {
                            float cur_l = 0.0f, cur_r = 0.0f;
                            if (!silent) {
                                const uint8_t* frame_ptr = data + static_cast<size_t>(f) * stride_bytes;
                                cur_l = ReadSampleNormalized(frame_ptr, mix.kind);
                                cur_r = (mix.channels >= 2)
                                            ? ReadSampleNormalized(frame_ptr + sample_bytes, mix.kind)
                                            : cur_l;
                            }
                            if (!has_prev) {
                                prev_l = cur_l;
                                prev_r = cur_r;
                                has_prev = true;
                            }
                            while (resample_pos < 1.0) {
                                float alpha = static_cast<float>(resample_pos);
                                float out_l = prev_l + (cur_l - prev_l) * alpha;
                                float out_r = prev_r + (cur_r - prev_r) * alpha;
                                pcm_ring.push_back(static_cast<int16_t>(std::lrintf(std::clamp(out_l, -1.0f, 1.0f) * 32767.0f)));
                                pcm_ring.push_back(static_cast<int16_t>(std::lrintf(std::clamp(out_r, -1.0f, 1.0f) * 32767.0f)));
                                resample_pos += step;
                            }
                            resample_pos -= 1.0;
                            prev_l = cur_l;
                            prev_r = cur_r;
                        }
                    }
                    capture_client->ReleaseBuffer(num_frames);

                    constexpr size_t kSamplesPerPacket = HOST_AUDIO_FRAMES_PER_PACKET * HOST_AUDIO_CHANNELS;
                    while (pcm_ring.size() >= kSamplesPerPacket) {
                        bool non_zero = false;
                        if (!silent) {
                            for (size_t s = 0; s < kSamplesPerPacket; ++s) {
                                if (pcm_ring[s] != 0) {
                                    non_zero = true;
                                    break;
                                }
                            }
                        }

                        if (non_zero) {
                            silence_hangover = 6; // Send up to 30ms fade tail after sound stops
                        } else if (silence_hangover > 0) {
                            --silence_hangover;
                        }

                        if (non_zero || silence_hangover > 0) {
                            HostAudioPacket pkt = {};
                            pkt.sequence = seq_++;
                            pkt.sample_count = HOST_AUDIO_FRAMES_PER_PACKET;
                            pkt.sample_rate = HOST_AUDIO_SAMPLE_RATE;
                            pkt.channels = HOST_AUDIO_CHANNELS;
                            std::memcpy(pkt.pcm_samples, pcm_ring.data(), kSamplesPerPacket * sizeof(int16_t));
                            if (packet_cb_) {
                                packet_cb_(pkt);
                                uint64_t cnt = packets_sent_.fetch_add(1, std::memory_order_relaxed) + 1;
                                if (cnt == 1) {
                                    SONIC_LOG_INFO("[Audio] First Host System Audio packet streamed (48kHz Stereo PCM)");
                                }
                            }
                        }

                        pcm_ring.erase(pcm_ring.begin(), pcm_ring.begin() + kSamplesPerPacket);
                    }
                }

                if (!capture_client) break;
                hr = capture_client->GetNextPacketSize(&packet_frames);
                if (FAILED(hr)) break;
            }
        }

        if (audio_client) {
            audio_client->Stop();
        }
        CoUninitialize();
    }

    std::atomic<bool> started_{false};
    std::atomic<bool> logged_no_device_{false};
    const std::atomic<bool>* active_client_flag_ = nullptr;
    AudioPacketCallback packet_cb_;
    std::thread capture_thread_;
    uint16_t seq_ = 0;
    std::atomic<uint64_t> packets_sent_{0};
};

} // namespace sonic::host
