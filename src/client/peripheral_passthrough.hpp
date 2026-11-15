#pragma once

#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "logger.hpp"
#include "protocol.h"
#include "time_utils.h"
#include "udp_receiver.hpp"

namespace sonic::client {

// ============================================================================
// Phase 6 (Client): Peripheral Capture & Passthrough Engine (SDL3)
// 1. Gamepads   -> Captures SDL_Gamepad state (axes, triggers, buttons) -> XUSB Report
//                  + Executes Dual-Motor Force-Feedback Rumble from Host
// 2. Microphone -> Captures 48kHz 16-bit Mono PCM via SDL_AudioStream -> 10ms UDP frames
// 3. Webcam     -> Captures local camera frames via SDL_Camera -> Fragmented UDP stream
// 4. Other USB  -> Sends USB/IP BusID attach/detach commands to Host
// ============================================================================
class ClientPeripheralPassThrough {
public:
    explicit ClientPeripheralPassThrough(ClientNetworkEngine& net) : net_(net) {}
    ~ClientPeripheralPassThrough() { Shutdown(); }

    void Initialize(bool enable_gamepad = true, bool enable_mic = true, bool enable_webcam = false,
                    const std::string& usbip_bus_id = "") {
        InitHostAudioPlayback();
        if (enable_gamepad) {
            InitGamepads();
        }
        if (enable_mic) {
            InitMicrophone();
        }
        if (enable_webcam) {
            InitWebcam();
        }
        if (!usbip_bus_id.empty()) {
            SendUsbIpAttach(usbip_bus_id, true);
            active_usbip_bus_ = usbip_bus_id;
        }
    }

    // Called on SDL_EVENT_GAMEPAD_ADDED / REMOVED
    void HandleSdlEvent(const SDL_Event& ev) {
        if (ev.type == SDL_EVENT_GAMEPAD_ADDED) {
            OpenGamepad(ev.gdevice.which);
        } else if (ev.type == SDL_EVENT_GAMEPAD_REMOVED) {
            CloseGamepad(ev.gdevice.which);
        }
    }

    // Polled in the main loop (~250Hz–1000Hz) to stream Gamepad state, Mic PCM, and Webcam frames
    void PollAndTransmit() {
        PollGamepads();
        PollMicrophone();
        PollWebcam();
    }

    // Render low-latency Host System Audio PCM packets via SDL3 AudioStream
    void OnHostAudioPacket(const HostAudioPacket& pkt) {
        if (pkt.sample_count == 0 || pkt.sample_count > HOST_AUDIO_FRAMES_PER_PACKET ||
            pkt.channels != HOST_AUDIO_CHANNELS) {
            return;
        }
        std::lock_guard<std::mutex> lock(playback_mutex_);
        if (!playback_stream_) return;

        // Keep jitter buffer tight (<60ms) so remote audio stays synchronized with 60-240 FPS video
        constexpr int kMaxQueuedBytes = static_cast<int>(HOST_AUDIO_SAMPLE_RATE * HOST_AUDIO_CHANNELS * sizeof(int16_t) * 60 / 1000);
        int queued = SDL_GetAudioStreamQueued(playback_stream_);
        if (queued > kMaxQueuedBytes) {
            SDL_ClearAudioStream(playback_stream_);
        }

        int bytes = static_cast<int>(pkt.sample_count) * static_cast<int>(pkt.channels) * static_cast<int>(sizeof(int16_t));
        if (SDL_PutAudioStreamData(playback_stream_, pkt.pcm_samples, bytes)) {
            int post_queued = std::max(0, SDL_GetAudioStreamQueued(playback_stream_));
            double frame_ms = (static_cast<double>(pkt.sample_count) * 1000.0) / static_cast<double>(pkt.sample_rate);
            double queued_ms = (static_cast<double>(post_queued) * 1000.0) /
                static_cast<double>(HOST_AUDIO_SAMPLE_RATE * HOST_AUDIO_CHANNELS * sizeof(int16_t));
            double inst_ms = frame_ms + net_.GetOneWayLatencyMs() + queued_ms;
            int prev_x10 = audio_latency_ms_x10_.load(std::memory_order_relaxed);
            double smoothed = (prev_x10 >= 0) ? (static_cast<double>(prev_x10) * 0.1 * 0.8 + inst_ms * 0.2) : inst_ms;
            audio_latency_ms_x10_.store(static_cast<int>(smoothed * 10.0 + 0.5), std::memory_order_relaxed);

            uint64_t cnt = host_audio_packets_received_.fetch_add(1, std::memory_order_relaxed) + 1;
            if (cnt == 1) {
                SONIC_LOG_INFO("[Audio] Receiving Host System Audio (%u Hz, %u ch, %u frames/pkt)",
                               pkt.sample_rate, pkt.channels, pkt.sample_count);
            }
        }
    }

    // Trigger force-feedback rumble on the physical client controller when Host sends a rumble packet
    void OnHostRumblePacket(const GamepadRumblePacket& pkt) {
        std::lock_guard<std::mutex> lock(gamepad_mutex_);
        if (pkt.controller_idx < gamepads_.size() && gamepads_[pkt.controller_idx]) {
            uint16_t low_freq  = static_cast<uint16_t>(pkt.large_motor) * 257; // 0..255 -> 0..65535
            uint16_t high_freq = static_cast<uint16_t>(pkt.small_motor) * 257;
            SDL_RumbleGamepad(gamepads_[pkt.controller_idx], low_freq, high_freq, 250);
        }
    }

    void SendUsbIpAttach(const std::string& bus_id, bool attach) {
        UsbIpControlPacket pkt = {};
        pkt.msg_type = INPUT_MSG_USBIP_ATTACH;
        pkt.action = attach ? 1 : 0;
        pkt.tcp_port = 3240;
        strncpy_s(pkt.bus_id, sizeof(pkt.bus_id), bus_id.c_str(), _TRUNCATE);
        net_.SendRawPeripheralPacket(&pkt, sizeof(pkt));
        std::printf("[Peripherals] Sent USB/IP %s request for BusID '%s'\n",
                    attach ? "ATTACH" : "DETACH", pkt.bus_id);
    }

    void ToggleWebcam() {
        if (camera_) {
            SDL_CloseCamera(camera_);
            camera_ = nullptr;
            std::printf("[Peripherals] Webcam Passthrough stopped.\n");
        } else {
            InitWebcam();
        }
    }

    void Shutdown() {
        if (!active_usbip_bus_.empty()) {
            SendUsbIpAttach(active_usbip_bus_, false);
            active_usbip_bus_.clear();
        }
        if (camera_) {
            SDL_CloseCamera(camera_);
            camera_ = nullptr;
        }
        if (mic_stream_) {
            SDL_DestroyAudioStream(mic_stream_);
            mic_stream_ = nullptr;
        }
        {
            std::lock_guard<std::mutex> plk(playback_mutex_);
            if (playback_stream_) {
                SDL_DestroyAudioStream(playback_stream_);
                playback_stream_ = nullptr;
            }
        }
        std::lock_guard<std::mutex> lock(gamepad_mutex_);
        for (auto* gp : gamepads_) {
            if (gp) SDL_CloseGamepad(gp);
        }
        gamepads_.clear();
    }

    uint64_t GetMicPacketsSent() const { return mic_packets_sent_; }
    uint64_t GetHostAudioPacketsReceived() const { return host_audio_packets_received_.load(std::memory_order_relaxed); }
    double GetEstimatedAudioLatencyMs() const {
        int v = audio_latency_ms_x10_.load(std::memory_order_relaxed);
        if (v >= 0) return static_cast<double>(v) * 0.1;
        // Fallback baseline when remote audio is silent: 5ms WASAPI frame + one-way network latency
        double one_way = net_.GetOneWayLatencyMs();
        return (one_way > 0.0 || net_.GetRttMs() >= 0.0) ? (5.0 + one_way) : -1.0;
    }
    uint64_t GetGamepadPacketsSent() const { return gamepad_packets_sent_; }
    uint64_t GetWebcamFramesSent() const { return webcam_frames_sent_; }

private:
    void InitHostAudioPlayback() {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
            std::printf("[Audio] SDL_INIT_AUDIO playback warning: %s\n", SDL_GetError());
            SONIC_LOG_WARN("[Audio] SDL_INIT_AUDIO failed for Host audio playback: %s", SDL_GetError());
            return;
        }

        SDL_AudioSpec spec = {};
        spec.format = SDL_AUDIO_S16;
        spec.channels = HOST_AUDIO_CHANNELS;
        spec.freq = HOST_AUDIO_SAMPLE_RATE;

        std::lock_guard<std::mutex> lock(playback_mutex_);
        playback_stream_ = SDL_OpenAudioDeviceStream(
            SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
        if (playback_stream_) {
            SDL_ResumeAudioStreamDevice(playback_stream_);
            std::printf("[Audio] Remote Host Audio Playback active (48kHz Stereo 16-bit PCM).\n");
            SONIC_LOG_INFO("[Audio] Client Host Audio Playback ready (48kHz Stereo 16-bit PCM -> Default Output)");
        } else {
            std::printf("[Audio] Playback output unavailable (%s).\n", SDL_GetError());
            SONIC_LOG_WARN("[Audio] Failed to open default audio playback device: %s", SDL_GetError());
        }
    }
    void InitGamepads() {
        if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
            std::printf("[Peripherals] SDL_INIT_GAMEPAD warning: %s\n", SDL_GetError());
            return;
        }
        int count = 0;
        SDL_JoystickID* ids = SDL_GetGamepads(&count);
        if (ids) {
            for (int i = 0; i < count && i < 4; ++i) {
                OpenGamepad(ids[i]);
            }
            SDL_free(ids);
        }
        std::printf("[Peripherals] Gamepad Passthrough active (%d controller(s) connected).\n", count);
    }

    void OpenGamepad(SDL_JoystickID id) {
        std::lock_guard<std::mutex> lock(gamepad_mutex_);
        if (gamepads_.size() >= 4) return;
        SDL_Gamepad* gp = SDL_OpenGamepad(id);
        if (gp) {
            gamepads_.push_back(gp);
            std::printf("[Peripherals] Opened Controller '%s' -> Mapped to Host Virtual X360 Slot %zu\n",
                        SDL_GetGamepadName(gp), gamepads_.size() - 1);
        }
    }

    void CloseGamepad(SDL_JoystickID id) {
        std::lock_guard<std::mutex> lock(gamepad_mutex_);
        for (auto it = gamepads_.begin(); it != gamepads_.end(); ++it) {
            if (*it && SDL_GetGamepadID(*it) == id) {
                std::printf("[Peripherals] Disconnected Controller '%s'\n", SDL_GetGamepadName(*it));
                SDL_CloseGamepad(*it);
                gamepads_.erase(it);
                break;
            }
        }
    }

    void PollGamepads() {
        std::lock_guard<std::mutex> lock(gamepad_mutex_);
        for (size_t i = 0; i < gamepads_.size() && i < 4; ++i) {
            SDL_Gamepad* gp = gamepads_[i];
            if (!gp) continue;

            uint16_t btns = 0;
            if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_UP))        btns |= 0x0001;
            if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_DOWN))      btns |= 0x0002;
            if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_LEFT))      btns |= 0x0004;
            if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_RIGHT))     btns |= 0x0008;
            if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_START))          btns |= 0x0010;
            if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_BACK))           btns |= 0x0020;
            if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_LEFT_STICK))     btns |= 0x0040;
            if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_RIGHT_STICK))    btns |= 0x0080;
            if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER))  btns |= 0x0100;
            if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) btns |= 0x0200;
            if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_GUIDE))          btns |= 0x0400;
            if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_SOUTH))          btns |= 0x1000; // A
            if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_EAST))           btns |= 0x2000; // B
            if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_WEST))           btns |= 0x4000; // X
            if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_NORTH))          btns |= 0x8000; // Y

            GamepadStatePacket pkt = {};
            pkt.msg_type = INPUT_MSG_GAMEPAD_XUSB;
            pkt.controller_idx = static_cast<uint8_t>(i);
            pkt.buttons = btns;
            pkt.left_trigger  = static_cast<uint8_t>(std::clamp(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) / 128, 0, 255));
            pkt.right_trigger = static_cast<uint8_t>(std::clamp(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) / 128, 0, 255));
            pkt.thumb_lx = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX);
            // Invert Y axis to match Windows XInput convention (Up = +32767)
            int32_t ly = -static_cast<int32_t>(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTY));
            int32_t ry = -static_cast<int32_t>(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTY));
            pkt.thumb_ly = static_cast<int16_t>(std::clamp(ly, -32768, 32767));
            pkt.thumb_rx = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTX);
            pkt.thumb_ry = static_cast<int16_t>(std::clamp(ry, -32768, 32767));
            pkt.client_time_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());

            // Only transmit when state changes to save bandwidth
            if (std::memcmp(&pkt.buttons, &last_gamepad_state_[i].buttons,
                            sizeof(GamepadStatePacket) - offsetof(GamepadStatePacket, buttons) - sizeof(uint64_t)) != 0) {
                last_gamepad_state_[i] = pkt;
                net_.SendRawPeripheralPacket(&pkt, sizeof(pkt));
                gamepad_packets_sent_++;
            }
        }
    }

    void InitMicrophone() {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
            std::printf("[Peripherals] SDL_INIT_AUDIO warning: %s\n", SDL_GetError());
            return;
        }

        SDL_AudioSpec spec = {};
        spec.format = SDL_AUDIO_S16;
        spec.channels = MIC_CHANNELS;
        spec.freq = MIC_SAMPLE_RATE;

        mic_stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_RECORDING, &spec, nullptr, nullptr);
        if (mic_stream_) {
            SDL_ResumeAudioStreamDevice(mic_stream_);
            std::printf("[Peripherals] Microphone Passthrough active (48kHz 16-bit Mono, 10ms low-latency frames).\n");
        } else {
            std::printf("[Peripherals] No active recording microphone detected (%s).\n", SDL_GetError());
        }
    }

    void PollMicrophone() {
        if (!mic_stream_) return;

        constexpr int kFrameBytes = static_cast<int>(MIC_SAMPLES_PER_PACKET * sizeof(int16_t));
        while (SDL_GetAudioStreamAvailable(mic_stream_) >= kFrameBytes) {
            MicrophoneAudioPacket pkt = {};
            pkt.msg_type = INPUT_MSG_MIC_PCM;
            pkt.channels = MIC_CHANNELS;
            pkt.sequence = mic_seq_++;
            pkt.sample_rate = MIC_SAMPLE_RATE;
            pkt.sample_count = MIC_SAMPLES_PER_PACKET;
            pkt.client_time_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());

            int read = SDL_GetAudioStreamData(mic_stream_, pkt.pcm_samples, kFrameBytes);
            if (read == kFrameBytes) {
                net_.SendRawPeripheralPacket(&pkt, sizeof(pkt));
                mic_packets_sent_++;
            } else {
                break;
            }
        }
    }

    void InitWebcam() {
        if (!SDL_InitSubSystem(SDL_INIT_CAMERA)) {
            std::printf("[Peripherals] SDL_INIT_CAMERA warning: %s\n", SDL_GetError());
            return;
        }

        int dev_count = 0;
        SDL_CameraID* devs = SDL_GetCameras(&dev_count);
        if (!devs || dev_count == 0) {
            std::printf("[Peripherals] No local webcam detected for passthrough.\n");
            if (devs) SDL_free(devs);
            return;
        }

        SDL_CameraSpec desired = {};
        desired.format = SDL_PIXELFORMAT_BGRA32;
        desired.width = 640;
        desired.height = 360;
        desired.framerate_numerator = 30;
        desired.framerate_denominator = 1;

        camera_ = SDL_OpenCamera(devs[0], &desired);
        if (camera_) {
            std::printf("[Peripherals] Webcam Passthrough active on '%s'\n", SDL_GetCameraName(devs[0]));
        }
        SDL_free(devs);
    }

    void PollWebcam() {
        if (!camera_) return;

        Uint64 timestamp_ns = 0;
        SDL_Surface* frame = SDL_AcquireCameraFrame(camera_, &timestamp_ns);
        if (!frame) return;

        // Convert surface to 320x240 BGRA32 for ultra-low-latency UDP transmission if needed
        SDL_Surface* converted = SDL_ConvertSurface(frame, SDL_PIXELFORMAT_BGRA32);
        if (converted && converted->pixels) {
            size_t total_bytes = static_cast<size_t>(converted->w) * converted->h * 4;
            // Cap to 640x480 max payload
            total_bytes = std::min<size_t>(total_bytes, 640 * 480 * 4);

            uint16_t total_frags = static_cast<uint16_t>((total_bytes + MAX_UDP_PAYLOAD_SIZE - 1) / MAX_UDP_PAYLOAD_SIZE);
            uint16_t fid = ++webcam_frame_id_;
            uint64_t now_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());

            uint8_t datagram[sizeof(WebcamFragmentHeader) + MAX_UDP_PAYLOAD_SIZE];
            const uint8_t* src_bytes = static_cast<const uint8_t*>(converted->pixels);

            for (uint16_t f = 0; f < total_frags; ++f) {
                size_t offset = static_cast<size_t>(f) * MAX_UDP_PAYLOAD_SIZE;
                size_t chunk_len = std::min<size_t>(MAX_UDP_PAYLOAD_SIZE, total_bytes - offset);

                auto* hdr = reinterpret_cast<WebcamFragmentHeader*>(datagram);
                hdr->msg_type = INPUT_MSG_WEBCAM_FRAGMENT;
                hdr->pixel_format = 0;
                hdr->width = static_cast<uint16_t>(converted->w);
                hdr->height = static_cast<uint16_t>(converted->h);
                hdr->frame_id = fid;
                hdr->fragment_idx = f;
                hdr->total_fragments = total_frags;
                hdr->client_time_us = now_us;

                std::memcpy(datagram + sizeof(WebcamFragmentHeader), src_bytes + offset, chunk_len);
                net_.SendRawPeripheralPacket(datagram, sizeof(WebcamFragmentHeader) + chunk_len);
            }
            webcam_frames_sent_++;
            SDL_DestroySurface(converted);
        }

        SDL_ReleaseCameraFrame(camera_, frame);
    }

    ClientNetworkEngine& net_;
    std::mutex gamepad_mutex_;
    std::vector<SDL_Gamepad*> gamepads_;
    GamepadStatePacket last_gamepad_state_[4] = {};

    SDL_AudioStream* mic_stream_ = nullptr;
    uint16_t mic_seq_ = 0;

    std::mutex playback_mutex_;
    SDL_AudioStream* playback_stream_ = nullptr;
    std::atomic<uint64_t> host_audio_packets_received_{0};
    std::atomic<int> audio_latency_ms_x10_{-1};

    SDL_Camera* camera_ = nullptr;
    uint16_t webcam_frame_id_ = 0;
    std::string active_usbip_bus_;

    uint64_t mic_packets_sent_ = 0;
    uint64_t gamepad_packets_sent_ = 0;
    uint64_t webcam_frames_sent_ = 0;
};

} // namespace sonic::client
