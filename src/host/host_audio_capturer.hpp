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
// Avoid Windows SDK devicetopology.h ConnectorType::Network colliding with ntsecapi.h SECURITY_LOGON_TYPE::Network
#pragma push_macro("Network")
#define Network OmniDevTopoNetwork_
#include <endpointvolume.h>
#pragma pop_macro("Network")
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

#include "input_routing.hpp"
#include "logger.hpp"
#include "protocol.h"

namespace omni::host {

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

    static std::wstring GetDeviceIdString(IMMDevice* dev) {
        if (!dev) return {};
        LPWSTR raw_id = nullptr;
        std::wstring out;
        if (SUCCEEDED(dev->GetId(&raw_id)) && raw_id) {
            out = raw_id;
            CoTaskMemFree(raw_id);
        }
        return out;
    }

    static std::wstring QueryDefaultRenderDeviceId(IMMDeviceEnumerator* enumerator) {
        if (!enumerator) return {};
        ComPtr<IMMDevice> dev;
        if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, dev.GetAddressOf())) || !dev) {
            enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, dev.GetAddressOf());
        }
        return GetDeviceIdString(dev.Get());
    }

    bool InitWasapiLoopback(ComPtr<IMMDeviceEnumerator>& enumerator,
                            ComPtr<IAudioClient>& audio_client,
                            ComPtr<IAudioCaptureClient>& capture_client,
                            ComPtr<IAudioEndpointVolume>& endpoint_vol,
                            std::wstring& out_device_id,
                            bool& out_has_db_range,
                            float& out_min_db,
                            float& out_max_db,
                            MixInfo& out_mix) {
        out_device_id.clear();
        endpoint_vol.Reset();
        out_has_db_range = false;
        out_min_db = -65.25f;
        out_max_db = 0.0f;

        if (!enumerator) {
            HRESULT hr = CoCreateInstance(
                __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.GetAddressOf()));
            if (FAILED(hr) || !enumerator) return false;
        }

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
                OMNI_LOG_WARN("[Audio] No active Windows playback endpoint found for Host audio loopback (headless VM without audio device?). Retrying in background...");
            }
            return false;
        }

        out_device_id = GetDeviceIdString(device.Get());

        HRESULT hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                      reinterpret_cast<void**>(audio_client.GetAddressOf()));
        if (FAILED(hr) || !audio_client) return false;

        if (SUCCEEDED(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                       reinterpret_cast<void**>(endpoint_vol.GetAddressOf()))) && endpoint_vol) {
            float inc_db = 0.0f;
            if (SUCCEEDED(endpoint_vol->GetVolumeRange(&out_min_db, &out_max_db, &inc_db))) {
                out_has_db_range = true;
            }
        }

        WAVEFORMATEX* mix_fmt = nullptr;
        hr = audio_client->GetMixFormat(&mix_fmt);
        if (FAILED(hr) || !mix_fmt) return false;

        out_mix = ParseWaveFormat(mix_fmt);
        if (out_mix.kind == SampleKind::Unknown || out_mix.sample_rate == 0) {
            CoTaskMemFree(mix_fmt);
            return false;
        }

        // 12ms shared loopback buffer (~2.5x 5ms packets) cuts end-to-end audio latency in half
        constexpr REFERENCE_TIME kBufferDuration100ns = 120'000;
        hr = audio_client->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_LOOPBACK,
            kBufferDuration100ns,
            0,
            mix_fmt,
            nullptr);
        CoTaskMemFree(mix_fmt);
        if (FAILED(hr)) {
            OMNI_LOG_WARN("[Audio] WASAPI Loopback IAudioClient::Initialize failed: hr=0x%08X",
                           static_cast<uint32_t>(hr));
            return false;
        }

        hr = audio_client->GetService(__uuidof(IAudioCaptureClient),
                                      reinterpret_cast<void**>(capture_client.GetAddressOf()));
        if (FAILED(hr) || !capture_client) return false;

        hr = audio_client->Start();
        if (FAILED(hr)) return false;

        BOOL init_mute = FALSE;
        float init_scalar = 1.0f;
        if (endpoint_vol) {
            endpoint_vol->GetMute(&init_mute);
            endpoint_vol->GetMasterVolumeLevelScalar(&init_scalar);
        }

        logged_no_device_.store(false);
        std::string dev_name = GetEndpointFriendlyName(device.Get());
        OMNI_LOG_INFO("[Audio] Host WASAPI Loopback active on '%s' (%u Hz, %u ch -> 48kHz Stereo PCM, vol=%d%%, mute=%d, db_range=[%.1f, %.1f])",
                       dev_name.c_str(), out_mix.sample_rate, out_mix.channels,
                       static_cast<int>(std::lround(init_scalar * 100.0f)),
                       init_mute ? 1 : 0, out_min_db, out_max_db);
        return true;
    }

    bool IsClientActive() const {
        return !active_client_flag_ || active_client_flag_->load(std::memory_order_relaxed);
    }

    void RunLoop(std::atomic<bool>& running_flag) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);

        ComPtr<IMMDeviceEnumerator> enumerator;
        ComPtr<IAudioClient> audio_client;
        ComPtr<IAudioCaptureClient> capture_client;
        ComPtr<IAudioEndpointVolume> endpoint_vol;
        std::wstring active_device_id;
        bool has_db_range = false;
        float min_db = -65.25f;
        float max_db = 0.0f;
        MixInfo mix;

        std::vector<int16_t> pcm_ring;
        pcm_ring.reserve(4096);

        double resample_pos = 0.0;
        float prev_l = 0.0f, prev_r = 0.0f;
        bool has_prev = false;

        float target_gain = 1.0f;
        float cur_gain = 1.0f;
        auto last_vol_poll = std::chrono::steady_clock::time_point{};
        auto last_dev_poll = std::chrono::steady_clock::time_point{};

        auto refresh_endpoint_gain = [&]() {
            if (!endpoint_vol) {
                target_gain = 1.0f;
                return;
            }
            BOOL muted = FALSE;
            float scalar = 1.0f;
            float level_db = 0.0f;
            bool ok_mute = SUCCEEDED(endpoint_vol->GetMute(&muted));
            bool ok_scalar = SUCCEEDED(endpoint_vol->GetMasterVolumeLevelScalar(&scalar));
            bool ok_db = has_db_range && SUCCEEDED(endpoint_vol->GetMasterVolumeLevel(&level_db));
            target_gain = omni::common::ComputeEndpointVolumeGain(
                ok_mute && (muted != FALSE),
                ok_scalar ? scalar : 1.0f,
                ok_db,
                level_db,
                min_db,
                max_db);
        };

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
                    endpoint_vol.Reset();
                    if (InitWasapiLoopback(enumerator, audio_client, capture_client, endpoint_vol,
                                           active_device_id, has_db_range, min_db, max_db, mix)) {
                        refresh_endpoint_gain();
                        cur_gain = target_gain;
                        last_vol_poll = now;
                        last_dev_poll = now;
                    }
                    pcm_ring.clear();
                    has_prev = false;
                    resample_pos = 0.0;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                continue;
            }

            auto loop_now = std::chrono::steady_clock::now();
            if (last_vol_poll.time_since_epoch().count() == 0 ||
                std::chrono::duration_cast<std::chrono::milliseconds>(loop_now - last_vol_poll).count() >= 40) {
                last_vol_poll = loop_now;
                refresh_endpoint_gain();
            }
            if (enumerator && !active_device_id.empty() &&
                std::chrono::duration_cast<std::chrono::milliseconds>(loop_now - last_dev_poll).count() >= 1500) {
                last_dev_poll = loop_now;
                std::wstring def_id = QueryDefaultRenderDeviceId(enumerator.Get());
                if (!def_id.empty() && def_id != active_device_id) {
                    OMNI_LOG_INFO("[Audio] Host default playback endpoint switched; re-acquiring WASAPI Loopback...");
                    audio_client->Stop();
                    audio_client.Reset();
                    capture_client.Reset();
                    endpoint_vol.Reset();
                    continue;
                }
            }

            UINT32 packet_frames = 0;
            HRESULT hr = capture_client->GetNextPacketSize(&packet_frames);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
                OMNI_LOG_INFO("[Audio] Playback endpoint changed/invalidated; re-acquiring WASAPI Loopback...");
                audio_client->Stop();
                audio_client.Reset();
                capture_client.Reset();
                endpoint_vol.Reset();
                continue;
            }
            if (FAILED(hr)) {
                audio_client.Reset();
                capture_client.Reset();
                endpoint_vol.Reset();
                continue;
            }

            if (packet_frames == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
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
                    endpoint_vol.Reset();
                    break;
                }
                if (FAILED(hr)) break;

                bool muted_out = (target_gain <= 0.00001f && cur_gain <= 0.00001f);
                bool silent = ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0) || !data || muted_out;
                if (silent && silence_hangover <= 0) {
                    // Nothing playing / endpoint muted and hangover tail already sent -> discard cleanly
                    cur_gain = target_gain;
                    capture_client->ReleaseBuffer(num_frames);
                } else {
                    size_t stride_bytes = mix.block_align;
                    size_t sample_bytes = mix.bits_per_sample / 8;
                    if (sample_bytes == 0) sample_bytes = 4;

                    // Smooth gain ramp (~4ms time constant at 48kHz) prevents clicks/pops during volume drags & mute
                    constexpr float kGainRampAlpha = 0.005f;
                    auto step_gain = [&]() -> float {
                        cur_gain += (target_gain - cur_gain) * kGainRampAlpha;
                        if (std::fabs(target_gain - cur_gain) < 0.0001f) cur_gain = target_gain;
                        return cur_gain;
                    };

                    if (mix.sample_rate == HOST_AUDIO_SAMPLE_RATE) {
                        for (UINT32 f = 0; f < num_frames; ++f) {
                            float g = step_gain();
                            float l = 0.0f, r = 0.0f;
                            if (!silent) {
                                const uint8_t* frame_ptr = data + static_cast<size_t>(f) * stride_bytes;
                                float raw_l = ReadSampleNormalized(frame_ptr, mix.kind);
                                float raw_r = (mix.channels >= 2)
                                                  ? ReadSampleNormalized(frame_ptr + sample_bytes, mix.kind)
                                                  : raw_l;
                                l = raw_l * g;
                                r = raw_r * g;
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
                                float g = step_gain();
                                float alpha = static_cast<float>(resample_pos);
                                float out_l = (prev_l + (cur_l - prev_l) * alpha) * g;
                                float out_r = (prev_r + (cur_r - prev_r) * alpha) * g;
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
                                    OMNI_LOG_INFO("[Audio] First Host System Audio packet streamed (48kHz Stereo PCM)");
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

} // namespace omni::host
