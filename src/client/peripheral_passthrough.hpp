#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "logger.hpp"
#include "protocol.h"
#include "time_utils.h"
#include "udp_receiver.hpp"
#include "vcam_shared.h"

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "windowscodecs.lib")

namespace omni::client {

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
                    const std::string& usbip_bus_id = "",
                    bool enable_host_audio = true,
                    const std::string& preferred_webcam = "") {
        JoinAudioInitThread();
        StopWebcamWorker();
        audio_shutting_down_.store(false, std::memory_order_release);

        host_audio_playback_enabled_.store(enable_host_audio, std::memory_order_release);
        preferred_webcam_name_ = preferred_webcam;
        gamepad_redirect_enabled_.store(enable_gamepad, std::memory_order_release);
        if (enable_gamepad) {
            InitGamepads();
        }
        mic_redirect_enabled_.store(enable_mic, std::memory_order_release);
        SendMicEnableSignal(enable_mic);

        if (enable_host_audio || enable_mic) {
            // Pre-initialize SDL audio subsystem on main thread, then open slow WASAPI endpoints
            // asynchronously so session connect never blocks ~1.1s waiting on audio devices.
            SDL_InitSubSystem(SDL_INIT_AUDIO);
            audio_init_thread_ = std::thread([this, enable_host_audio, enable_mic]() {
                if (audio_shutting_down_.load(std::memory_order_acquire)) return;
                if (enable_host_audio) {
                    InitHostAudioPlayback();
                }
                if (audio_shutting_down_.load(std::memory_order_acquire)) return;
                if (enable_mic) {
                    InitMicrophone();
                }
            });
        }
        webcam_redirect_enabled_.store(enable_webcam, std::memory_order_release);
        host_wants_webcam_.store(false, std::memory_order_release);
        last_host_webcam_demand_ms_.store(0, std::memory_order_release);
        SendWebcamEnableSignal(enable_webcam);
        if (enable_webcam) {
            EnsureCameraSubsystemInitialized();
            std::printf("[Peripherals] Webcam redirection armed on-demand (camera stays off until Host app requests it).\n");
            OMNI_LOG_INFO("[Webcam] Client webcam redirection armed on-demand (standby until Host consumer opens camera)");
        } else {
            OMNI_LOG_INFO("[Webcam] Client webcam redirection disabled at connect; notified Host to hide virtual camera");
        }
        StartWebcamWorker();
        if (!usbip_bus_id.empty()) {
            SendUsbIpAttach(usbip_bus_id, true);
            active_usbip_bus_ = usbip_bus_id;
        }
    }

    // Called from ClientNetworkEngine receive thread when Host notifies whether an app is reading Virtual Webcam
    void OnWebcamControl(bool want_stream) {
        if (want_stream) {
            last_host_webcam_demand_ms_.store(GetTickCount64(), std::memory_order_release);
            bool prev = host_wants_webcam_.exchange(true, std::memory_order_acq_rel);
            if (!prev) {
                webcam_cv_.notify_one();
            }
        } else {
            bool prev = host_wants_webcam_.exchange(false, std::memory_order_acq_rel);
            if (prev) {
                webcam_cv_.notify_one();
            }
        }
    }

    // Called on SDL_EVENT_GAMEPAD_ADDED / REMOVED
    void HandleSdlEvent(const SDL_Event& ev) {
        if (ev.type == SDL_EVENT_GAMEPAD_ADDED) {
            if (gamepad_redirect_enabled_.load(std::memory_order_acquire)) {
                OpenGamepad(ev.gdevice.which);
            }
        } else if (ev.type == SDL_EVENT_GAMEPAD_REMOVED) {
            CloseGamepad(ev.gdevice.which);
        }
    }

    // Polled in the main loop (~250Hz–1000Hz) to stream Gamepad state and Mic PCM.
    // Webcam capture, JPEG encoding, and paced UDP send run on a dedicated background worker
    // thread so slow camera open/close (~270ms) and JPEG compression never stall video rendering.
    void PollAndTransmit() {
        PollGamepads();
        PollMicrophone();
    }

    // Render low-latency Host System Audio PCM packets via SDL3 AudioStream
    void OnHostAudioPacket(const HostAudioPacket& pkt) {
        if (!host_audio_playback_enabled_.load(std::memory_order_acquire)) return;
        if (pkt.sample_count == 0 || pkt.sample_count > HOST_AUDIO_FRAMES_PER_PACKET ||
            pkt.channels != HOST_AUDIO_CHANNELS) {
            return;
        }
        std::lock_guard<std::mutex> lock(playback_mutex_);
        if (!playback_stream_) return;

        // Keep jitter buffer tight (<18ms) so remote gaming & media audio stays synchronized with 60 FPS video
        constexpr int kMaxQueuedBytes = static_cast<int>(HOST_AUDIO_SAMPLE_RATE * HOST_AUDIO_CHANNELS * sizeof(int16_t) * 18 / 1000);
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
            last_audio_pkt_ms_.store(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count(),
                std::memory_order_relaxed);

            uint64_t cnt = host_audio_packets_received_.fetch_add(1, std::memory_order_relaxed) + 1;
            if (cnt == 1) {
                OMNI_LOG_INFO("[Audio] Receiving Host System Audio (%u Hz, %u ch, %u frames/pkt)",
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
        bool next_enabled = !webcam_redirect_enabled_.load(std::memory_order_acquire);
        if (next_enabled) {
            EnsureCameraSubsystemInitialized();
        }
        webcam_redirect_enabled_.store(next_enabled, std::memory_order_release);
        SendWebcamEnableSignal(next_enabled);
        webcam_cv_.notify_one();
        if (!next_enabled) {
            std::printf("[Peripherals] Webcam redirection disabled.\n");
            OMNI_LOG_INFO("[Webcam] Client webcam redirection disabled; requested Host virtual camera removal");
        } else {
            std::printf("[Peripherals] Webcam redirection armed (will stream when Host app requests camera).\n");
            OMNI_LOG_INFO("[Webcam] Client webcam redirection armed; requested Host virtual camera attach (demand_active=%d)",
                           host_wants_webcam_.load(std::memory_order_acquire) ? 1 : 0);
        }
    }

    void ToggleGamepads() {
        bool next_enabled = !gamepad_redirect_enabled_.load(std::memory_order_acquire);
        gamepad_redirect_enabled_.store(next_enabled, std::memory_order_release);
        if (!next_enabled) {
            std::lock_guard<std::mutex> lock(gamepad_mutex_);
            for (size_t i = 0; i < gamepads_.size() && i < 4; ++i) {
                if (gamepads_[i]) {
                    GamepadStatePacket zero_pkt = {};
                    zero_pkt.msg_type = INPUT_MSG_GAMEPAD_XUSB;
                    zero_pkt.controller_idx = static_cast<uint8_t>(i);
                    zero_pkt.client_time_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());
                    net_.SendRawPeripheralPacket(&zero_pkt, sizeof(zero_pkt));
                    last_gamepad_state_[i] = zero_pkt;
                    SDL_CloseGamepad(gamepads_[i]);
                }
            }
            gamepads_.clear();
            std::printf("[Peripherals] Gamepad passthrough disabled.\n");
            OMNI_LOG_INFO("[Peripherals] Client gamepad redirection disabled");
        } else {
            InitGamepads();
            OMNI_LOG_INFO("[Peripherals] Client gamepad redirection enabled");
        }
    }

    bool IsWebcamEnabled() const { return webcam_redirect_enabled_.load(std::memory_order_acquire); }
    bool IsGamepadEnabled() const { return gamepad_redirect_enabled_.load(std::memory_order_acquire); }
    bool IsMicEnabled() const { return mic_redirect_enabled_.load(std::memory_order_acquire); }
    bool IsHostAudioEnabled() const { return host_audio_playback_enabled_.load(std::memory_order_acquire); }

    void ToggleHostAudio() {
        bool now_en = !host_audio_playback_enabled_.load(std::memory_order_acquire);
        host_audio_playback_enabled_.store(now_en, std::memory_order_release);
        if (!now_en) {
            std::lock_guard<std::mutex> plk(playback_mutex_);
            if (playback_stream_) {
                SDL_DestroyAudioStream(playback_stream_);
                playback_stream_ = nullptr;
            }
            OMNI_LOG_INFO("[Audio] Remote host audio playback disabled/muted");
        } else {
            InitHostAudioPlayback();
            OMNI_LOG_INFO("[Audio] Remote host audio playback enabled");
        }
    }

    void ToggleMic() {
        bool now_en = !mic_redirect_enabled_.load(std::memory_order_acquire);
        mic_redirect_enabled_.store(now_en, std::memory_order_release);
        SendMicEnableSignal(now_en);
        if (!now_en) {
            std::lock_guard<std::mutex> mlk(mic_mutex_);
            if (mic_stream_) {
                SDL_DestroyAudioStream(mic_stream_);
                mic_stream_ = nullptr;
            }
            OMNI_LOG_INFO("[Audio] Client microphone passthrough muted/disabled");
        } else {
            InitMicrophone();
            OMNI_LOG_INFO("[Audio] Client microphone passthrough enabled");
        }
    }

    void SendMicEnableSignal(bool enabled) {
        MicEnablePacket pkt = {};
        pkt.msg_type = INPUT_MSG_MIC_ENABLE;
        pkt.enabled = enabled ? 1 : 0;
        net_.SendRawPeripheralPacket(&pkt, sizeof(pkt));
    }

    void Shutdown() {
        audio_shutting_down_.store(true, std::memory_order_release);
        StopWebcamWorker();
        JoinAudioInitThread();
        if (!active_usbip_bus_.empty()) {
            SendUsbIpAttach(active_usbip_bus_, false);
            active_usbip_bus_.clear();
        }
        {
            std::lock_guard<std::mutex> mlk(mic_mutex_);
            if (mic_stream_) {
                SendMicEnableSignal(false);
                SDL_DestroyAudioStream(mic_stream_);
                mic_stream_ = nullptr;
            }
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
        if (v >= 0) {
            int64_t last_ms = last_audio_pkt_ms_.load(std::memory_order_relaxed);
            int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            // Do not keep an old transient buffer spike frozen on the HUD when Host audio goes silent
            if (last_ms == 0 || (now_ms - last_ms) <= 450) {
                return static_cast<double>(v) * 0.1;
            }
        }
        // Fallback baseline when remote audio is silent: 5ms WASAPI frame + one-way network latency
        double one_way = net_.GetOneWayLatencyMs();
        return (one_way > 0.0 || net_.GetRttMs() >= 0.0) ? (5.0 + one_way) : -1.0;
    }
    uint64_t GetGamepadPacketsSent() const { return gamepad_packets_sent_; }
    uint64_t GetWebcamFramesSent() const { return webcam_frames_sent_.load(std::memory_order_relaxed); }

private:
    void JoinAudioInitThread() {
        if (audio_init_thread_.joinable()) {
            audio_init_thread_.join();
        }
    }

    void InitHostAudioPlayback() {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
            std::printf("[Audio] SDL_INIT_AUDIO playback warning: %s\n", SDL_GetError());
            OMNI_LOG_WARN("[Audio] SDL_INIT_AUDIO failed for Host audio playback: %s", SDL_GetError());
            return;
        }

        // Request ~5.3ms (256-sample) hardware WASAPI buffer instead of OS default 20-40ms for low-latency audio output
        SDL_SetHint("SDL_AUDIO_DEVICE_SAMPLE_FRAMES", "256");

        SDL_AudioSpec spec = {};
        spec.format = SDL_AUDIO_S16;
        spec.channels = HOST_AUDIO_CHANNELS;
        spec.freq = HOST_AUDIO_SAMPLE_RATE;

        SDL_AudioStream* opened = SDL_OpenAudioDeviceStream(
            SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
        if (opened) {
            SDL_ResumeAudioStreamDevice(opened);
            {
                std::lock_guard<std::mutex> lock(playback_mutex_);
                if (playback_stream_) {
                    SDL_DestroyAudioStream(playback_stream_);
                }
                playback_stream_ = opened;
            }
            SDL_AudioDeviceID dev_id = SDL_GetAudioStreamDevice(opened);
            const char* dev_name = dev_id ? SDL_GetAudioDeviceName(dev_id) : nullptr;
            std::printf("[Audio] Remote Host Audio Playback active (48kHz Stereo 16-bit PCM -> %s).\n",
                        (dev_name && dev_name[0]) ? dev_name : "Default Output");
            OMNI_LOG_INFO("[Audio] Client Host Audio Playback ready (48kHz Stereo 16-bit PCM -> '%s')",
                          (dev_name && dev_name[0]) ? dev_name : "Default Output");
        } else {
            std::printf("[Audio] Playback output unavailable (%s).\n", SDL_GetError());
            OMNI_LOG_WARN("[Audio] Failed to open default audio playback device: %s", SDL_GetError());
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
        if (!gamepad_redirect_enabled_.load(std::memory_order_acquire)) return;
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

    static bool IsVirtualLoopbackMicName(const char* name) {
        if (!name) return false;
        return std::strstr(name, "CABLE Output") != nullptr ||
               std::strstr(name, "VB-Audio") != nullptr ||
               std::strstr(name, "VoiceMeeter") != nullptr ||
               std::strstr(name, "Steam Streaming") != nullptr ||
               std::strstr(name, "Omni RD") != nullptr ||
               std::strstr(name, "Omni_RD") != nullptr ||
               std::strstr(name, "Omni Remote Desktop") != nullptr;
    }

    void InitMicrophone() {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
            std::printf("[Peripherals] SDL_INIT_AUDIO warning: %s\n", SDL_GetError());
            OMNI_LOG_WARN("[Audio] SDL_INIT_AUDIO failed for Microphone: %s", SDL_GetError());
            return;
        }

        SDL_AudioSpec spec = {};
        spec.format = SDL_AUDIO_S16;
        spec.channels = MIC_CHANNELS;
        spec.freq = MIC_SAMPLE_RATE;

        SDL_AudioDeviceID chosen_dev = SDL_AUDIO_DEVICE_DEFAULT_RECORDING;
        const char* default_name = SDL_GetAudioDeviceName(SDL_AUDIO_DEVICE_DEFAULT_RECORDING);
        std::string chosen_label = default_name ? default_name : "System Default Microphone";

        // If default recording was left on a virtual cable (e.g., VB-Cable Output), pick the first real physical mic.
        if (IsVirtualLoopbackMicName(default_name)) {
            int rcount = 0;
            SDL_AudioDeviceID* rdevs = SDL_GetAudioRecordingDevices(&rcount);
            if (rdevs) {
                for (int i = 0; i < rcount; ++i) {
                    const char* dn = SDL_GetAudioDeviceName(rdevs[i]);
                    if (dn && !IsVirtualLoopbackMicName(dn)) {
                        chosen_dev = rdevs[i];
                        chosen_label = dn;
                        break;
                    }
                }
                SDL_free(rdevs);
            }
        }

        SDL_AudioStream* opened_mic = SDL_OpenAudioDeviceStream(chosen_dev, &spec, nullptr, nullptr);
        if (!opened_mic && chosen_dev != SDL_AUDIO_DEVICE_DEFAULT_RECORDING) {
            opened_mic = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_RECORDING, &spec, nullptr, nullptr);
            chosen_label = default_name ? default_name : "System Default Microphone";
        }
        if (opened_mic) {
            SDL_ResumeAudioStreamDevice(opened_mic);
            {
                std::lock_guard<std::mutex> mlk(mic_mutex_);
                if (mic_stream_) {
                    SDL_DestroyAudioStream(mic_stream_);
                }
                mic_stream_ = opened_mic;
            }
            std::printf("[Peripherals] Microphone Passthrough active on '%s' (48kHz 16-bit Mono, 10ms frames).\n",
                        chosen_label.c_str());
            OMNI_LOG_INFO("[Audio] Client Microphone Passthrough active on '%s' (48kHz Mono 16-bit PCM)",
                           chosen_label.c_str());
        } else {
            std::printf("[Peripherals] No active recording microphone detected (%s).\n", SDL_GetError());
            OMNI_LOG_WARN("[Audio] No active Client recording microphone detected: %s", SDL_GetError());
        }
    }

    void PollMicrophone() {
        if (!mic_redirect_enabled_.load(std::memory_order_acquire)) return;
        std::unique_lock<std::mutex> mlk(mic_mutex_, std::try_to_lock);
        if (!mlk.owns_lock() || !mic_stream_) return;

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
                if (mic_packets_sent_ == 1) {
                    OMNI_LOG_INFO("[Audio] Streaming Client microphone audio packets to Host (10ms 48kHz Mono PCM)");
                }
            } else {
                break;
            }
        }
    }

    void SendWebcamStopSignal() {
        WebcamFragmentHeader hdr = {};
        hdr.msg_type = INPUT_MSG_WEBCAM_FRAGMENT;
        hdr.pixel_format = 255;
        hdr.width = 0;
        hdr.height = 0;
        hdr.frame_id = ++webcam_frame_id_;
        hdr.fragment_idx = 0;
        hdr.total_fragments = 1;
        hdr.client_time_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());
        net_.SendRawPeripheralPacket(&hdr, sizeof(hdr));
    }

    bool EnsureWicFactory() {
        if (wic_factory_) return true;
        HRESULT hr = CoCreateInstance(
            CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic_factory_));
        if (hr == CO_E_NOTINITIALIZED) {
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            hr = CoCreateInstance(
                CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic_factory_));
        }
        return SUCCEEDED(hr) && wic_factory_;
    }

    bool EncodeBgraToJpeg(const uint8_t* bgra, uint32_t w, uint32_t h, uint32_t src_pitch, std::vector<uint8_t>& out_jpeg) {
        out_jpeg.clear();
        if (!bgra || w == 0 || h == 0 || src_pitch < w * 4 || !EnsureWicFactory()) return false;

        Microsoft::WRL::ComPtr<IStream> mem_stream;
        if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &mem_stream)) || !mem_stream) return false;

        Microsoft::WRL::ComPtr<IWICBitmapEncoder> encoder;
        if (FAILED(wic_factory_->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &encoder))) return false;
        if (FAILED(encoder->Initialize(mem_stream.Get(), WICBitmapEncoderNoCache))) return false;

        Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> frame_enc;
        Microsoft::WRL::ComPtr<IPropertyBag2> props;
        if (FAILED(encoder->CreateNewFrame(&frame_enc, &props))) return false;
        if (props) {
            PROPBAG2 opt = {};
            opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
            VARIANT var;
            VariantInit(&var);
            var.vt = VT_R4;
            var.fltVal = 0.78f;
            props->Write(1, &opt, &var);
        }
        if (FAILED(frame_enc->Initialize(props.Get()))) return false;
        if (FAILED(frame_enc->SetSize(w, h))) return false;

        WICPixelFormatGUID pix_fmt = GUID_WICPixelFormat24bppBGR;
        if (FAILED(frame_enc->SetPixelFormat(&pix_fmt)) || pix_fmt != GUID_WICPixelFormat24bppBGR) return false;

        UINT stride = w * 3;
        webcam_bgr24_.resize(static_cast<size_t>(stride) * h);
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t* src_row = bgra + static_cast<size_t>(y) * src_pitch;
            uint8_t* dst_row = webcam_bgr24_.data() + static_cast<size_t>(y) * stride;
            for (uint32_t x = 0; x < w; ++x) {
                dst_row[x * 3 + 0] = src_row[x * 4 + 0];
                dst_row[x * 3 + 1] = src_row[x * 4 + 1];
                dst_row[x * 3 + 2] = src_row[x * 4 + 2];
            }
        }
        if (FAILED(frame_enc->WritePixels(h, stride, stride * h, webcam_bgr24_.data()))) return false;
        if (FAILED(frame_enc->Commit())) return false;
        if (FAILED(encoder->Commit())) return false;

        STATSTG stat = {};
        if (FAILED(mem_stream->Stat(&stat, STATFLAG_NONAME)) || stat.cbSize.QuadPart == 0 ||
            stat.cbSize.QuadPart > 2 * 1024 * 1024) {
            return false;
        }
        LARGE_INTEGER zero = {};
        mem_stream->Seek(zero, STREAM_SEEK_SET, nullptr);
        out_jpeg.resize(static_cast<size_t>(stat.cbSize.QuadPart));
        ULONG read_bytes = 0;
        if (FAILED(mem_stream->Read(out_jpeg.data(), static_cast<ULONG>(out_jpeg.size()), &read_bytes)) ||
            read_bytes != out_jpeg.size()) {
            out_jpeg.clear();
            return false;
        }
        return true;
    }

    static omni::common::WebcamRawKind ClassifyCameraPixelFormat(SDL_PixelFormat fmt) {
        using K = omni::common::WebcamRawKind;
        switch (fmt) {
            case SDL_PIXELFORMAT_BGRA32:
            case SDL_PIXELFORMAT_RGBA32:
            case SDL_PIXELFORMAT_ARGB32:
            case SDL_PIXELFORMAT_ABGR32:
            case SDL_PIXELFORMAT_BGRX32:
            case SDL_PIXELFORMAT_RGBX32:
            case SDL_PIXELFORMAT_BGR24:
            case SDL_PIXELFORMAT_RGB24:
                return K::PackedRgb;
            case SDL_PIXELFORMAT_NV12:
            case SDL_PIXELFORMAT_NV21:
            case SDL_PIXELFORMAT_IYUV:
            case SDL_PIXELFORMAT_YV12:
                return K::PlanarYuv;
            case SDL_PIXELFORMAT_YUY2:
            case SDL_PIXELFORMAT_UYVY:
            case SDL_PIXELFORMAT_YVYU:
                return K::PackedYuv;
            case SDL_PIXELFORMAT_MJPG:
                return K::Mjpg;
            default:
                return K::Other;
        }
    }

    static int CameraFormatPenalty(SDL_PixelFormat fmt) {
        return omni::common::ScoreWebcamCandidateSpec(ClassifyCameraPixelFormat(fmt), 640, 480, 30, 1);
    }

    SDL_Surface* DecodeMjpgToBgraSurface(const uint8_t* mjpg_bytes, size_t mjpg_len) {
        if (!mjpg_bytes || mjpg_len < 4 || !EnsureWicFactory()) return nullptr;

        Microsoft::WRL::ComPtr<IWICStream> wic_stream;
        if (FAILED(wic_factory_->CreateStream(&wic_stream)) || !wic_stream) return nullptr;
        if (FAILED(wic_stream->InitializeFromMemory(const_cast<BYTE*>(mjpg_bytes), static_cast<DWORD>(mjpg_len)))) {
            return nullptr;
        }

        Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
        if (FAILED(wic_factory_->CreateDecoderFromStream(
                wic_stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) || !decoder) {
            return nullptr;
        }

        Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame_dec;
        if (FAILED(decoder->GetFrame(0, &frame_dec)) || !frame_dec) return nullptr;

        UINT w = 0, h = 0;
        if (FAILED(frame_dec->GetSize(&w, &h)) || w < 64 || h < 64 || w > 4096 || h > 4096) {
            return nullptr;
        }

        Microsoft::WRL::ComPtr<IWICFormatConverter> conv;
        if (FAILED(wic_factory_->CreateFormatConverter(&conv)) || !conv) return nullptr;
        if (FAILED(conv->Initialize(
                frame_dec.Get(), GUID_WICPixelFormat32bppBGRA,
                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
            return nullptr;
        }

        SDL_Surface* surf = SDL_CreateSurface(static_cast<int>(w), static_cast<int>(h), SDL_PIXELFORMAT_BGRA32);
        if (!surf || !surf->pixels) {
            if (surf) SDL_DestroySurface(surf);
            return nullptr;
        }
        if (FAILED(conv->CopyPixels(
                nullptr, static_cast<UINT>(surf->pitch),
                static_cast<UINT>(surf->pitch * h), static_cast<BYTE*>(surf->pixels)))) {
            SDL_DestroySurface(surf);
            return nullptr;
        }
        return surf;
    }

    // Called on the main SDL thread before webcam worker opens physical devices.
    void EnsureCameraSubsystemInitialized() {
        if (camera_subsystem_ready_.load(std::memory_order_acquire)) return;
        if (!SDL_InitSubSystem(SDL_INIT_CAMERA)) {
            std::printf("[Peripherals] SDL_INIT_CAMERA warning: %s\n", SDL_GetError());
            OMNI_LOG_WARN("[Webcam] SDL_INIT_CAMERA failed: %s", SDL_GetError());
            return;
        }
        camera_subsystem_ready_.store(true, std::memory_order_release);
    }

    void StartWebcamWorker() {
        StopWebcamWorker();
        webcam_worker_stop_.store(false, std::memory_order_release);
        webcam_worker_thread_ = std::thread([this]() {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            WebcamWorkerLoop();
        });
    }

    void StopWebcamWorker() {
        webcam_worker_stop_.store(true, std::memory_order_release);
        webcam_cv_.notify_all();
        if (webcam_worker_thread_.joinable()) {
            webcam_worker_thread_.join();
        }
    }

    void InitWebcam() {
        if (!camera_subsystem_ready_.load(std::memory_order_acquire)) {
            return;
        }

        int dev_count = 0;
        SDL_CameraID* devs = SDL_GetCameras(&dev_count);
        if (!devs || dev_count == 0) {
            std::printf("[Peripherals] No local webcam detected for passthrough.\n");
            OMNI_LOG_WARN("[Webcam] No local client camera detected via SDL_GetCameras");
            if (devs) SDL_free(devs);
            return;
        }

        // Collect all physical cameras first (skip Omni RD's own virtual camera)
        std::vector<SDL_CameraID> candidates;
        for (int i = 0; i < dev_count; ++i) {
            const char* cname = SDL_GetCameraName(devs[i]);
            const bool is_own_vcam = (cname == nullptr) ||
                std::strstr(cname, "Omni RD") != nullptr ||
                std::strstr(cname, "Omni_RD") != nullptr ||
                std::strstr(cname, "Omni Remote Desktop") != nullptr;
            if (!is_own_vcam) {
                if (!preferred_webcam_name_.empty() && std::strstr(cname, preferred_webcam_name_.c_str()) != nullptr) {
                    candidates.insert(candidates.begin(), devs[i]);
                } else {
                    candidates.push_back(devs[i]);
                }
            }
        }
        if (candidates.empty()) {
            std::printf("[Peripherals] No physical local webcam detected (only virtual camera present).\n");
            OMNI_LOG_WARN("[Webcam] No physical client camera detected via SDL_GetCameras");
            SDL_free(devs);
            return;
        }

        for (SDL_CameraID chosen_dev : candidates) {
            SDL_CameraSpec desired = {};
            desired.format = SDL_PIXELFORMAT_BGRA32;
            desired.width = 640;
            desired.height = 480;
            desired.framerate_numerator = 30;
            desired.framerate_denominator = 1;
            bool has_spec = false;

            int spec_count = 0;
            SDL_CameraSpec** specs = SDL_GetCameraSupportedFormats(chosen_dev, &spec_count);
            if (specs && spec_count > 0) {
                int best_score = INT_MAX;
                for (int i = 0; i < spec_count; ++i) {
                    const SDL_CameraSpec* sp = specs[i];
                    if (!sp || sp->width <= 0 || sp->height <= 0) continue;
                    int penalty = omni::common::ScoreWebcamCandidateSpec(
                        ClassifyCameraPixelFormat(sp->format),
                        sp->width, sp->height,
                        sp->framerate_numerator, sp->framerate_denominator);
                    if (penalty < best_score) {
                        best_score = penalty;
                        desired = *sp;
                        has_spec = true;
                    }
                }
                SDL_free(specs);
            }

            const char* cam_name = SDL_GetCameraName(chosen_dev);
            camera_ = SDL_OpenCamera(chosen_dev, has_spec ? &desired : nullptr);
            if (!camera_ && has_spec) {
                // Retry with driver default format if the camera rejected explicit desired spec
                camera_ = SDL_OpenCamera(chosen_dev, nullptr);
            }
            if (camera_) {
                SDL_CameraSpec actual = desired;
                SDL_GetCameraFormat(camera_, &actual);
                const char* fmt_name = SDL_GetPixelFormatName(actual.format);
                webcam_perm_warned_ = false;
                webcam_logged_first_frame_ = false;
                last_webcam_sent_us_ = 0;
                std::printf("[Peripherals] Webcam Passthrough active on '%s' (%dx%d fmt=%s)\n",
                            cam_name ? cam_name : "Unknown", actual.width, actual.height,
                            fmt_name ? fmt_name : "Unknown");
                OMNI_LOG_INFO("[Webcam] Opened client camera '%s' (spec=%dx%d fmt=%s)",
                               cam_name ? cam_name : "Unknown", actual.width, actual.height,
                               fmt_name ? fmt_name : "Unknown");
                break;
            }
            std::printf("[Peripherals] Failed to open webcam '%s': %s\n",
                        cam_name ? cam_name : "Unknown", SDL_GetError());
            OMNI_LOG_WARN("[Webcam] SDL_OpenCamera('%s') failed: %s",
                           cam_name ? cam_name : "Unknown", SDL_GetError());
        }
        SDL_free(devs);
    }

    void SendWebcamEnableSignal(bool enabled) {
        WebcamEnablePacket pkt = {};
        pkt.msg_type = INPUT_MSG_WEBCAM_ENABLE;
        pkt.enabled = enabled ? 1 : 0;
        net_.SendRawPeripheralPacket(&pkt, sizeof(pkt));
    }

    void CloseWebcam() {
        if (camera_) {
            SDL_CloseCamera(camera_);
            camera_ = nullptr;
            SendWebcamStopSignal();
            OMNI_LOG_INFO("[Webcam] Closed local client camera (host demand ended or disabled)");
        }
    }

    void WebcamWorkerLoop() {
        HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

        while (!webcam_worker_stop_.load(std::memory_order_acquire)) {
            bool armed = webcam_redirect_enabled_.load(std::memory_order_acquire);
            bool want  = host_wants_webcam_.load(std::memory_order_acquire);
            if (want) {
                uint64_t last_ms = last_host_webcam_demand_ms_.load(std::memory_order_acquire);
                uint64_t now_ms = GetTickCount64();
                if (last_ms == 0 || now_ms < last_ms || (now_ms - last_ms) > 2500) {
                    want = false;
                    host_wants_webcam_.store(false, std::memory_order_release);
                }
            }

            if (!armed || !want) {
                if (camera_) {
                    CloseWebcam();
                }
                std::unique_lock<std::mutex> lk(webcam_cv_mutex_);
                webcam_cv_.wait_for(lk, std::chrono::milliseconds(100), [this]() {
                    return webcam_worker_stop_.load(std::memory_order_acquire) ||
                           (webcam_redirect_enabled_.load(std::memory_order_acquire) &&
                            host_wants_webcam_.load(std::memory_order_acquire));
                });
                continue;
            }

            if (!camera_) {
                uint64_t now_ms = GetTickCount64();
                if (now_ms >= last_open_attempt_ms_ && (now_ms - last_open_attempt_ms_) < 1500) {
                    std::unique_lock<std::mutex> lk(webcam_cv_mutex_);
                    webcam_cv_.wait_for(lk, std::chrono::milliseconds(100), [this]() {
                        return webcam_worker_stop_.load(std::memory_order_acquire) ||
                               !webcam_redirect_enabled_.load(std::memory_order_acquire) ||
                               !host_wants_webcam_.load(std::memory_order_acquire);
                    });
                    continue;
                }
                last_open_attempt_ms_ = now_ms;
                InitWebcam();
                if (!camera_) {
                    std::unique_lock<std::mutex> lk(webcam_cv_mutex_);
                    webcam_cv_.wait_for(lk, std::chrono::milliseconds(100), [this]() {
                        return webcam_worker_stop_.load(std::memory_order_acquire);
                    });
                    continue;
                }
            }

            bool processed = PollWebcamFrameOnWorker();
            if (!processed && !webcam_worker_stop_.load(std::memory_order_acquire)) {
                std::unique_lock<std::mutex> lk(webcam_cv_mutex_);
                webcam_cv_.wait_for(lk, std::chrono::milliseconds(5), [this]() {
                    return webcam_worker_stop_.load(std::memory_order_acquire) ||
                           !webcam_redirect_enabled_.load(std::memory_order_acquire) ||
                           !host_wants_webcam_.load(std::memory_order_acquire);
                });
            }
        }

        CloseWebcam();
        wic_factory_.Reset();
        if (SUCCEEDED(hr_co)) {
            CoUninitialize();
        }
    }

    bool PollWebcamFrameOnWorker() {
        SDL_CameraPermissionState perm = SDL_GetCameraPermissionState(camera_);
        if (perm == SDL_CAMERA_PERMISSION_STATE_DENIED) {
            if (!webcam_perm_warned_) {
                webcam_perm_warned_ = true;
                std::printf("[Peripherals] Webcam permission denied by OS/user.\n");
                OMNI_LOG_WARN("[Webcam] Client camera permission DENIED");
            }
            return false;
        }

        Uint64 timestamp_ns = 0;
        SDL_Surface* frame = SDL_AcquireCameraFrame(camera_, &timestamp_ns);
        if (!frame) return false;

        int64_t now_us = QpcClock::NowMicroseconds();
        // ~25 fps (40ms interval) keeps remote video calls fluid while avoiding network saturation.
        if (last_webcam_sent_us_ > 0 && (now_us - last_webcam_sent_us_) < 40'000) {
            SDL_ReleaseCameraFrame(camera_, frame);
            return false;
        }

        SDL_Surface* converted = nullptr;
        if (frame->format == SDL_PIXELFORMAT_BGRA32) {
            converted = frame;
        } else if (frame->format == SDL_PIXELFORMAT_MJPG) {
            if (frame->pixels && frame->pitch > 4) {
                converted = DecodeMjpgToBgraSurface(
                    static_cast<const uint8_t*>(frame->pixels), static_cast<size_t>(frame->pitch));
            }
        } else {
            converted = SDL_ConvertSurface(frame, SDL_PIXELFORMAT_BGRA32);
        }

        // Release SDL's camera buffer as early as possible when we already converted into a separate surface.
        bool frame_released = false;
        if (converted && converted != frame) {
            SDL_ReleaseCameraFrame(camera_, frame);
            frame_released = true;
        }

        constexpr int kMaxWireW = static_cast<int>(omni::common::kOmniVCamWireMaxWidth);
        constexpr int kMaxWireH = static_cast<int>(omni::common::kOmniVCamWireMaxHeight);
        int target_w = 0;
        int target_h = 0;
        if (converted && converted->pixels) {
            target_w = converted->w;
            target_h = converted->h;
            if (target_w > kMaxWireW || target_h > kMaxWireH) {
                double sx = static_cast<double>(kMaxWireW) / static_cast<double>(target_w);
                double sy = static_cast<double>(kMaxWireH) / static_cast<double>(target_h);
                double sc = std::min(sx, sy);
                target_w = std::max(160, static_cast<int>(target_w * sc)) & ~1;
                target_h = std::max(120, static_cast<int>(target_h * sc)) & ~1;
            } else {
                target_w = std::max(64, target_w) & ~1;
                target_h = std::max(64, target_h) & ~1;
            }
        }

        SDL_Surface* scaled = nullptr;
        if (converted && converted->pixels && (converted->w != target_w || converted->h != target_h)) {
            scaled = SDL_CreateSurface(target_w, target_h, SDL_PIXELFORMAT_BGRA32);
            if (scaled) {
                SDL_Rect dst_r = { 0, 0, target_w, target_h };
                if (!SDL_BlitSurfaceScaled(converted, nullptr, scaled, &dst_r, SDL_SCALEMODE_LINEAR)) {
                    SDL_DestroySurface(scaled);
                    scaled = nullptr;
                }
            }
        }

        SDL_Surface* final_surf = scaled ? scaled : converted;
        if (final_surf && final_surf->pixels && final_surf->w >= 64 && final_surf->h >= 64) {
            uint32_t fw = static_cast<uint32_t>(final_surf->w);
            uint32_t fh = static_cast<uint32_t>(final_surf->h);
            uint32_t src_pitch = static_cast<uint32_t>(final_surf->pitch);
            const uint8_t* src_rows = static_cast<const uint8_t*>(final_surf->pixels);

            uint8_t wire_fmt = 2; // JPEG compressed
            const uint8_t* send_ptr = nullptr;
            size_t total_bytes = 0;
            if (EncodeBgraToJpeg(src_rows, fw, fh, src_pitch, webcam_jpeg_buf_) &&
                !webcam_jpeg_buf_.empty() &&
                webcam_jpeg_buf_.size() <= 2048u * MAX_UDP_PAYLOAD_SIZE) {
                send_ptr = webcam_jpeg_buf_.data();
                total_bytes = webcam_jpeg_buf_.size();
            } else {
                size_t tight_bytes = static_cast<size_t>(fw) * fh * 4;
                if (tight_bytes <= 2048u * MAX_UDP_PAYLOAD_SIZE) {
                    webcam_tight_bgra_.resize(tight_bytes);
                    for (uint32_t y = 0; y < fh; ++y) {
                        std::memcpy(webcam_tight_bgra_.data() + static_cast<size_t>(y) * fw * 4,
                                    src_rows + static_cast<size_t>(y) * src_pitch,
                                    static_cast<size_t>(fw) * 4);
                    }
                    wire_fmt = 0; // Raw BGRA32 fallback
                    send_ptr = webcam_tight_bgra_.data();
                    total_bytes = tight_bytes;
                }
            }

            if (send_ptr && total_bytes > 0 && !webcam_worker_stop_.load(std::memory_order_acquire)) {
                uint16_t total_frags = static_cast<uint16_t>((total_bytes + MAX_UDP_PAYLOAD_SIZE - 1) / MAX_UDP_PAYLOAD_SIZE);
                uint16_t fid = ++webcam_frame_id_;
                uint8_t datagram[sizeof(WebcamFragmentHeader) + MAX_UDP_PAYLOAD_SIZE];

                LARGE_INTEGER qpc_freq = {}, burst_start = {};
                QueryPerformanceFrequency(&qpc_freq);
                QueryPerformanceCounter(&burst_start);

                for (uint16_t f = 0; f < total_frags; ++f) {
                    if (webcam_worker_stop_.load(std::memory_order_acquire)) break;
                    size_t offset = static_cast<size_t>(f) * MAX_UDP_PAYLOAD_SIZE;
                    size_t chunk_len = std::min<size_t>(MAX_UDP_PAYLOAD_SIZE, total_bytes - offset);

                    auto* hdr = reinterpret_cast<WebcamFragmentHeader*>(datagram);
                    hdr->msg_type = INPUT_MSG_WEBCAM_FRAGMENT;
                    hdr->pixel_format = wire_fmt;
                    hdr->width = static_cast<uint16_t>(fw);
                    hdr->height = static_cast<uint16_t>(fh);
                    hdr->frame_id = fid;
                    hdr->fragment_idx = f;
                    hdr->total_fragments = total_frags;
                    hdr->client_time_us = static_cast<uint64_t>(now_us);

                    std::memcpy(datagram + sizeof(WebcamFragmentHeader), send_ptr + offset, chunk_len);
                    net_.SendRawPeripheralPacket(datagram, sizeof(WebcamFragmentHeader) + chunk_len);

                    // Gently pace webcam UDP bursts (~120 us per 6 packets) so webcam uploads
                    // never overflow VPN/router queues or trigger remote desktop video packet loss.
                    if (qpc_freq.QuadPart > 0 && (f + 1 < total_frags) && ((f % 6) == 5)) {
                        LARGE_INTEGER now_qpc = {};
                        do {
                            YieldProcessor();
                            QueryPerformanceCounter(&now_qpc);
                        } while (((now_qpc.QuadPart - burst_start.QuadPart) * 1'000'000LL) / qpc_freq.QuadPart < 120);
                        burst_start = now_qpc;
                    }
                }
                last_webcam_sent_us_ = now_us;
                webcam_frames_sent_.fetch_add(1, std::memory_order_relaxed);
                if (!webcam_logged_first_frame_) {
                    webcam_logged_first_frame_ = true;
                    OMNI_LOG_INFO("[Webcam] Sending live camera frames (%ux%u fmt=%u bytes=%zu frags=%u)",
                                   fw, fh, static_cast<unsigned>(wire_fmt), total_bytes, static_cast<unsigned>(total_frags));
                }
            }
        }

        if (scaled) SDL_DestroySurface(scaled);
        if (converted && converted != frame) SDL_DestroySurface(converted);
        if (!frame_released) SDL_ReleaseCameraFrame(camera_, frame);
        return true;
    }

    ClientNetworkEngine& net_;
    std::mutex gamepad_mutex_;
    std::atomic<bool> gamepad_redirect_enabled_{true};
    std::vector<SDL_Gamepad*> gamepads_;
    GamepadStatePacket last_gamepad_state_[4] = {};

    std::mutex mic_mutex_;
    SDL_AudioStream* mic_stream_ = nullptr;
    std::atomic<bool> mic_redirect_enabled_{true};
    uint16_t mic_seq_ = 0;

    std::thread audio_init_thread_;
    std::atomic<bool> audio_shutting_down_{false};

    std::mutex playback_mutex_;
    SDL_AudioStream* playback_stream_ = nullptr;
    std::atomic<bool> host_audio_playback_enabled_{true};
    std::atomic<uint64_t> host_audio_packets_received_{0};
    std::atomic<int> audio_latency_ms_x10_{-1};
    std::atomic<int64_t> last_audio_pkt_ms_{0};

    std::atomic<bool> camera_subsystem_ready_{false};
    std::thread webcam_worker_thread_;
    std::atomic<bool> webcam_worker_stop_{false};
    std::mutex webcam_cv_mutex_;
    std::condition_variable webcam_cv_;
    SDL_Camera* camera_ = nullptr;
    std::string preferred_webcam_name_;
    std::atomic<bool> webcam_redirect_enabled_{false};
    std::atomic<bool> host_wants_webcam_{false};
    std::atomic<uint64_t> last_host_webcam_demand_ms_{0};
    uint64_t last_open_attempt_ms_ = 0;
    uint16_t webcam_frame_id_ = 0;
    int64_t last_webcam_sent_us_ = 0;
    bool webcam_perm_warned_ = false;
    bool webcam_logged_first_frame_ = false;
    Microsoft::WRL::ComPtr<IWICImagingFactory> wic_factory_;
    std::vector<uint8_t> webcam_bgr24_;
    std::vector<uint8_t> webcam_tight_bgra_;
    std::vector<uint8_t> webcam_jpeg_buf_;
    std::string active_usbip_bus_;

    uint64_t mic_packets_sent_ = 0;
    uint64_t gamepad_packets_sent_ = 0;
    std::atomic<uint64_t> webcam_frames_sent_{0};
};

} // namespace omni::client
