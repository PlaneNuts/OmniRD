#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <wincodec.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfvirtualcamera.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <ViGEm/Client.h>
#include "logger.hpp"
#include "protocol.h"
#include "vcam_shared.h"

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfuuid.lib")

namespace omni::host {

using Microsoft::WRL::ComPtr;

// Undocumented Windows CoreAudio COM interface used by Windows Sound Control Panel
// to programmatically switch the active Default Recording / Playback Endpoint (like RDP Audio Redirection)
struct DECLSPEC_UUID("f8679f50-850a-41cf-9c72-430f290290c8") IPolicyConfig;
static const CLSID CLSID_CPolicyConfigClient =
    { 0x870af99c, 0x171d, 0x4f9e, { 0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9 } };

MIDL_INTERFACE("f8679f50-850a-41cf-9c72-430f290290c8")
IPolicyConfig : public IUnknown {
public:
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX*, WAVEFORMATEX*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, struct DeviceShareMode*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, struct DeviceShareMode*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR wszDeviceId, ERole eRole) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};

using omni::common::SharedWebcamFrameBuffer;

// ============================================================================
// Phase 6 (Host): Peripheral Receiver & Virtual Device Injector
// 1. Gamepads  -> ViGEmBus Kernel Bus (Virtual Xbox 360 Controller + Rumble feedback)
// 2. Microphone -> WASAPI Low-Latency Audio Render Endpoint (VB-Cable / Virtual Mic)
// 3. Webcam    -> Named Shared Memory + Windows 11 MF Virtual Camera (omni_vcam.dll)
// 4. Other USB -> USB/IP (`usbip.exe`) dynamic BusID attach/detach over TCP 3240
// ============================================================================
class HostPeripheralManager {
public:
    using RumbleCallback = std::function<void(const GamepadRumblePacket&)>;

    HostPeripheralManager() = default;
    ~HostPeripheralManager() { Shutdown(); }

    void SetRumbleCallback(RumbleCallback cb) {
        rumble_cb_ = std::move(cb);
    }

    bool Initialize() {
        InitVigemGamepadBus();
        {
            std::lock_guard<std::mutex> lock(audio_mutex_);
            InitWasapiVirtualMicSinkLocked();
        }
        InitSharedWebcamSink();
        StartWebcamDecodeWorker();
        return true;
    }

    // 1. Update Virtual Xbox 360 Controller State via ViGEmBus
    void OnGamepadPacket(const GamepadStatePacket& pkt) {
        uint8_t idx = pkt.controller_idx & 0x03;
        gamepad_packets_++;

        std::lock_guard<std::mutex> lock(vigem_mutex_);
        if (!vigem_connected_ || !vigem_client_) return;

        // Lazily plug in virtual Xbox 360 controller for this player slot on first packet
        if (!vigem_targets_[idx]) {
            vigem_targets_[idx] = vigem_target_x360_alloc();
            if (vigem_targets_[idx]) {
                VIGEM_ERROR err = vigem_target_add(vigem_client_, vigem_targets_[idx]);
                if (VIGEM_SUCCESS(err)) {
                    std::printf("[Peripherals] Hot-plugged Virtual Xbox 360 Controller (Slot %u) via ViGEmBus.\n", idx);
                    vigem_target_x360_register_notification(
                        vigem_client_,
                        vigem_targets_[idx],
                        &HostPeripheralManager::OnVigemX360Notification,
                        this);
                } else {
                    vigem_target_free(vigem_targets_[idx]);
                    vigem_targets_[idx] = nullptr;
                }
            }
        }

        if (vigem_targets_[idx]) {
            XUSB_REPORT report = {};
            report.wButtons = pkt.buttons;
            report.bLeftTrigger = pkt.left_trigger;
            report.bRightTrigger = pkt.right_trigger;
            report.sThumbLX = pkt.thumb_lx;
            report.sThumbLY = pkt.thumb_ly;
            report.sThumbRX = pkt.thumb_rx;
            report.sThumbRY = pkt.thumb_ry;
            vigem_target_x360_update(vigem_client_, vigem_targets_[idx], report);
        }
    }

    // 2. Push 10ms 48kHz 16-bit PCM Microphone Samples into WASAPI Endpoint
    void OnMicrophonePacket(const MicrophoneAudioPacket& pkt) {
        uint64_t pkt_idx = ++mic_packets_;
        if (!mic_enabled_.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> lock(audio_mutex_);

        if (!audio_client_ || !render_client_) {
            ULONGLONG now_ms = GetTickCount64();
            if (last_mic_init_attempt_ms_ == 0 || (now_ms - last_mic_init_attempt_ms_) >= 1500) {
                last_mic_init_attempt_ms_ = now_ms;
                InitWasapiVirtualMicSinkLocked();
            }
            if (!audio_client_ || !render_client_) {
                return;
            }
        }

        if (pkt_idx == 1 || !mic_logged_first_rx_) {
            mic_logged_first_rx_ = true;
            OMNI_LOG_INFO("[Audio] Receiving Client mic PCM packets on Host (%u Hz, %u ch, sink_ready=%d, vmic_found=%d)",
                           pkt.sample_rate, pkt.channels,
                           (audio_client_ && render_client_) ? 1 : 0,
                           virtual_mic_capture_id_.empty() ? 0 : 1);
        }

        // RDP-style Automatic Default Mic Redirection:
        // On first incoming Client microphone packet, automatically switch the Host's default
        // Recording Endpoint to "CABLE Output" (and save the original physical mic ID to restore on disconnect).
        if (!mic_redirected_ && !virtual_mic_capture_id_.empty()) {
            if (SwitchHostDefaultMicrophone(virtual_mic_capture_id_)) {
                mic_redirected_ = true;
                std::printf("[Peripherals] RDP-Style Mic Redirection ACTIVE: Automatically switched Host Default Mic to Virtual Mic.\n");
                OMNI_LOG_INFO("[Audio] Host Default Microphone switched to Virtual Mic ('CABLE Output')");
            }
        }

        UINT32 padding = 0;
        HRESULT pad_hr = audio_client_->GetCurrentPadding(&padding);
        if (FAILED(pad_hr)) {
            OMNI_LOG_WARN("[Audio] Host Virtual Mic GetCurrentPadding failed hr=0x%08lX; re-acquiring WASAPI sink...",
                           static_cast<unsigned long>(pad_hr));
            ResetWasapiMicSinkLocked();
            return;
        }

        UINT32 available = buffer_frame_count_ - padding;
        UINT32 frames_to_write = std::min<UINT32>(available, pkt.sample_count);
        if (frames_to_write == 0) return;

        BYTE* data = nullptr;
        HRESULT buf_hr = render_client_->GetBuffer(frames_to_write, &data);
        if (SUCCEEDED(buf_hr) && data) {
            if (mix_channels_ == 1 && mix_bits_ == 16 && !mix_is_float_) {
                std::memcpy(data, pkt.pcm_samples, frames_to_write * sizeof(int16_t));
            } else if (mix_is_float_ && mix_bits_ == 32) {
                float* dst = reinterpret_cast<float*>(data);
                for (UINT32 f = 0; f < frames_to_write; ++f) {
                    float sample = static_cast<float>(pkt.pcm_samples[f]) / 32768.0f;
                    for (UINT32 c = 0; c < mix_channels_; ++c) {
                        dst[f * mix_channels_ + c] = sample;
                    }
                }
            } else if (!mix_is_float_ && mix_bits_ == 32) {
                int32_t* dst = reinterpret_cast<int32_t*>(data);
                for (UINT32 f = 0; f < frames_to_write; ++f) {
                    int32_t sample = static_cast<int32_t>(pkt.pcm_samples[f]) << 16;
                    for (UINT32 c = 0; c < mix_channels_; ++c) {
                        dst[f * mix_channels_ + c] = sample;
                    }
                }
            } else if (mix_bits_ == 16) {
                int16_t* dst = reinterpret_cast<int16_t*>(data);
                for (UINT32 f = 0; f < frames_to_write; ++f) {
                    for (UINT32 c = 0; c < mix_channels_; ++c) {
                        dst[f * mix_channels_ + c] = pkt.pcm_samples[f];
                    }
                }
            }
            HRESULT rel_hr = render_client_->ReleaseBuffer(frames_to_write, 0);
            if (FAILED(rel_hr)) {
                OMNI_LOG_WARN("[Audio] Host Virtual Mic ReleaseBuffer failed hr=0x%08lX; re-acquiring WASAPI sink...",
                               static_cast<unsigned long>(rel_hr));
                ResetWasapiMicSinkLocked();
            }
        } else if (FAILED(buf_hr)) {
            OMNI_LOG_WARN("[Audio] Host Virtual Mic GetBuffer failed hr=0x%08lX; re-acquiring WASAPI sink...",
                           static_cast<unsigned long>(buf_hr));
            ResetWasapiMicSinkLocked();
        }
    }

    void OnSessionTopologyOrAudioReset() {
        std::lock_guard<std::mutex> lock(audio_mutex_);
        ResetWasapiMicSinkLocked();
        mic_redirected_ = false;
        mic_logged_first_rx_ = false;
        last_mic_init_attempt_ms_ = 0;
        InitWasapiVirtualMicSinkLocked();
    }

    void SetMicrophoneEnabled(bool enabled) {
        bool prev = mic_enabled_.exchange(enabled, std::memory_order_acq_rel);
        std::lock_guard<std::mutex> lock(audio_mutex_);
        if (!enabled && prev) {
            if (mic_redirected_ && !original_mic_capture_id_.empty()) {
                SwitchHostDefaultMicrophone(original_mic_capture_id_);
                mic_redirected_ = false;
                OMNI_LOG_INFO("[Audio] Client muted microphone -> restored Host Default Microphone");
            }
        } else if (enabled) {
            mic_redirected_ = false;
            mic_logged_first_rx_ = false;
            if (!audio_client_ || !render_client_) {
                last_mic_init_attempt_ms_ = 0;
                InitWasapiVirtualMicSinkLocked();
            }
        }
    }

    // 3. Reassemble Incoming Client Webcam Fragments & Dispatch Decode to Background Worker
    //    (keeps the Host's high-priority UDP Input/Control loop completely free of CPU JPEG decode stalls).
    void OnWebcamFragment(const WebcamFragmentHeader& hdr, const uint8_t* payload, size_t payload_len) {
        std::lock_guard<std::mutex> lock(webcam_mutex_);
        if (hdr.pixel_format == 255) {
            webcam_epoch_.fetch_add(1, std::memory_order_acq_rel);
            {
                std::lock_guard<std::mutex> dlk(webcam_decode_mutex_);
                has_pending_webcam_frame_ = false;
                pending_webcam_frame_.payload.clear();
            }
            {
                std::lock_guard<std::mutex> slk(webcam_shm_mutex_);
                if (shared_webcam_view_) {
                    shared_webcam_view_->active = 0;
                }
            }
            webcam_received_frags_ = 0;
            webcam_total_frags_ = 0;
            webcam_last_frag_len_ = 0;
            webcam_frag_seen_.clear();
            return;
        }
        if (hdr.total_fragments == 0 || hdr.total_fragments > 2048 || hdr.fragment_idx >= hdr.total_fragments) {
            return;
        }

        if (hdr.frame_id != webcam_frame_id_ || hdr.total_fragments != webcam_total_frags_) {
            webcam_frame_id_ = hdr.frame_id;
            webcam_received_frags_ = 0;
            webcam_total_frags_ = hdr.total_fragments;
            webcam_last_frag_len_ = 0;
            webcam_frag_seen_.assign(hdr.total_fragments, 0);
            webcam_accum_.resize(static_cast<size_t>(hdr.total_fragments) * MAX_UDP_PAYLOAD_SIZE);
        }

        size_t offset = static_cast<size_t>(hdr.fragment_idx) * MAX_UDP_PAYLOAD_SIZE;
        if (offset + payload_len <= webcam_accum_.size() && payload_len <= MAX_UDP_PAYLOAD_SIZE) {
            std::memcpy(webcam_accum_.data() + offset, payload, payload_len);
            if (!webcam_frag_seen_[hdr.fragment_idx]) {
                webcam_frag_seen_[hdr.fragment_idx] = 1;
                webcam_received_frags_++;
            }
            if (hdr.fragment_idx == webcam_total_frags_ - 1) {
                webcam_last_frag_len_ = payload_len;
            }
        }

        if (webcam_received_frags_ == webcam_total_frags_ && shared_webcam_view_) {
            size_t total_payload_bytes =
                static_cast<size_t>(webcam_total_frags_ - 1) * MAX_UDP_PAYLOAD_SIZE + webcam_last_frag_len_;
            if (total_payload_bytes > 0 && total_payload_bytes <= webcam_accum_.size()) {
                uint64_t cur_epoch = webcam_epoch_.load(std::memory_order_acquire);
                {
                    std::lock_guard<std::mutex> dlk(webcam_decode_mutex_);
                    pending_webcam_frame_.pixel_format = hdr.pixel_format;
                    pending_webcam_frame_.width = hdr.width;
                    pending_webcam_frame_.height = hdr.height;
                    pending_webcam_frame_.client_time_us = hdr.client_time_us;
                    pending_webcam_frame_.epoch = cur_epoch;
                    pending_webcam_frame_.payload.assign(
                        webcam_accum_.data(), webcam_accum_.data() + total_payload_bytes);
                    has_pending_webcam_frame_ = true;
                }
                webcam_decode_cv_.notify_one();
            }
            webcam_received_frags_ = 0;
            webcam_total_frags_ = 0;
            webcam_last_frag_len_ = 0;
            webcam_frag_seen_.clear();
        }
    }

    bool WaitForWebcamDecodeIdle(uint32_t timeout_ms = 1000) {
        std::unique_lock<std::mutex> lk(webcam_decode_mutex_);
        return webcam_decode_done_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [this]() {
            return !has_pending_webcam_frame_ && !webcam_decode_busy_;
        });
    }

    void ClearWebcamStream() {
        std::lock_guard<std::mutex> lock(webcam_mutex_);
        webcam_epoch_.fetch_add(1, std::memory_order_acq_rel);
        {
            std::lock_guard<std::mutex> dlk(webcam_decode_mutex_);
            has_pending_webcam_frame_ = false;
            pending_webcam_frame_.payload.clear();
        }
        {
            std::lock_guard<std::mutex> slk(webcam_shm_mutex_);
            if (shared_webcam_view_) {
                shared_webcam_view_->active = 0;
            }
        }
        webcam_received_frags_ = 0;
        webcam_total_frags_ = 0;
        webcam_last_frag_len_ = 0;
        webcam_frag_seen_.clear();
    }

    // 4. Generic USB/IP Device Passthrough (Attaches remote USB device exported by Client usbipd)
    void OnUsbIpControl(const std::string& client_ip, const UsbIpControlPacket& pkt) {
        char safe_bus_id[33] = {};
        std::memcpy(safe_bus_id, pkt.bus_id, 32);

        // Validate bus_id contains only digits, dashes, and dots to prevent command injection
        for (int i = 0; safe_bus_id[i] != '\0'; ++i) {
            char c = safe_bus_id[i];
            if (!((c >= '0' && c <= '9') || c == '-' || c == '.')) {
                std::printf("[Peripherals] Rejected invalid USB/IP BusID.\n");
                return;
            }
        }

        char cmd[256];
        if (pkt.action == 1) {
            std::snprintf(cmd, sizeof(cmd), "usbip.exe attach -r %s -b %s", client_ip.c_str(), safe_bus_id);
        } else {
            std::snprintf(cmd, sizeof(cmd), "usbip.exe detach -p 00");
        }

        std::printf("[Peripherals] Executing USB/IP passthrough command: %s\n", cmd);
        STARTUPINFOA si = { sizeof(si) };
        PROCESS_INFORMATION pi = {};
        if (CreateProcessA(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        } else {
            std::printf("[Peripherals] Note: usbip.exe not found in PATH (install usbipd-win / usbip client for raw USB passthrough).\n");
        }
    }

    void Shutdown() {
        // Clean up ViGEmBus targets
        {
            std::lock_guard<std::mutex> lock(vigem_mutex_);
            if (vigem_client_) {
                for (int i = 0; i < 4; ++i) {
                    if (vigem_targets_[i]) {
                        if (vigem_connected_) vigem_target_remove(vigem_client_, vigem_targets_[i]);
                        vigem_target_free(vigem_targets_[i]);
                        vigem_targets_[i] = nullptr;
                    }
                }
                if (vigem_connected_) vigem_disconnect(vigem_client_);
                vigem_free(vigem_client_);
                vigem_client_ = nullptr;
                vigem_connected_ = false;
            }
        }

        // Clean up WASAPI audio & automatically restore Host's original physical Microphone
        {
            std::lock_guard<std::mutex> lock(audio_mutex_);
            if (mic_redirected_ && !original_mic_capture_id_.empty()) {
                SwitchHostDefaultMicrophone(original_mic_capture_id_);
                mic_redirected_ = false;
                std::printf("[Peripherals] Restored Host Default Microphone back to original physical device.\n");
            }
            if (audio_client_) {
                audio_client_->Stop();
                audio_client_.Reset();
            }
            render_client_.Reset();
        }

        // Clean up Windows Virtual Camera & Shared Memory Webcam Sink
        StopWebcamDecodeWorker();
        ShutdownVirtualCamera();
        if (mf_started_) {
            MFShutdown();
            mf_started_ = false;
        }
        {
            std::lock_guard<std::mutex> lock(webcam_mutex_);
            std::lock_guard<std::mutex> slk(webcam_shm_mutex_);
            if (shared_webcam_view_) {
                shared_webcam_view_->active = 0;
                UnmapViewOfFile(shared_webcam_view_);
                shared_webcam_view_ = nullptr;
            }
            if (shared_webcam_map_) {
                CloseHandle(shared_webcam_map_);
                shared_webcam_map_ = nullptr;
            }
            if (shared_webcam_file_ != INVALID_HANDLE_VALUE) {
                CloseHandle(shared_webcam_file_);
                shared_webcam_file_ = INVALID_HANDLE_VALUE;
            }
        }
    }

    uint64_t GetGamepadPackets() const { return gamepad_packets_.load(); }
    uint64_t GetMicPackets() const { return mic_packets_.load(); }
    uint64_t GetWebcamFrames() const { return webcam_frames_.load(); }

    void SetVirtualCameraEnabled(bool enabled) {
        bool prev = webcam_enabled_.exchange(enabled, std::memory_order_acq_rel);
        if (!enabled) {
            webcam_epoch_.fetch_add(1, std::memory_order_acq_rel);
            {
                std::lock_guard<std::mutex> dlk(webcam_decode_mutex_);
                has_pending_webcam_frame_ = false;
                pending_webcam_frame_.payload.clear();
            }
            {
                std::lock_guard<std::mutex> lock(webcam_mutex_);
                std::lock_guard<std::mutex> slk(webcam_shm_mutex_);
                if (shared_webcam_view_) {
                    shared_webcam_view_->active = 0;
                    shared_webcam_view_->frame_id = 0;
                    shared_webcam_view_->consumer_count = 0;
                }
            }
            std::lock_guard<std::mutex> vlk(vcam_lifecycle_mutex_);
            ShutdownVirtualCamera(/*remove_device=*/true);
            OMNI_LOG_INFO("[Webcam] Client toggled webcam OFF -> Virtual Camera stopped & removed from Host");
        } else {
            std::lock_guard<std::mutex> vlk(vcam_lifecycle_mutex_);
            if (!virtual_camera_) {
                InitVirtualCamera(/*allow_retry=*/true);
            }
            if (!prev) {
                OMNI_LOG_INFO("[Webcam] Client toggled webcam ON -> Virtual Camera active on Host");
            }
        }
    }

    bool HasActiveVirtualCamera() const { return virtual_camera_ != nullptr; }

    bool IsWebcamConsumerActive() const {
        const SharedWebcamFrameBuffer* view = shared_webcam_view_;
        if (!view || view->magic != omni::common::kOmniVCamShmMagic) return false;
        if (view->consumer_count == 0) return false;
        uint64_t ctick = view->consumer_tick_ms;
        uint64_t now_ms = GetTickCount64();
        return (ctick > 0) && (now_ms >= ctick) && ((now_ms - ctick) <= 3000);
    }

private:
    static VOID CALLBACK OnVigemX360Notification(
        PVIGEM_CLIENT /*Client*/,
        PVIGEM_TARGET /*Target*/,
        UCHAR LargeMotor,
        UCHAR SmallMotor,
        UCHAR LedNumber,
        LPVOID UserData) {
        auto* self = static_cast<HostPeripheralManager*>(UserData);
        if (self && self->rumble_cb_) {
            GamepadRumblePacket rumble = {};
            rumble.controller_idx = 0;
            rumble.large_motor = LargeMotor;
            rumble.small_motor = SmallMotor;
            rumble.led_number = LedNumber;
            self->rumble_cb_(rumble);
        }
    }

    void InitVigemGamepadBus() {
        vigem_client_ = vigem_alloc();
        if (vigem_client_ && VIGEM_SUCCESS(vigem_connect(vigem_client_))) {
            vigem_connected_ = true;
            std::printf("[Peripherals] Connected to ViGEmBus Kernel Driver (Virtual Xbox 360 / DualShock 4 ready).\n");
        } else {
            vigem_connected_ = false;
            std::printf("[Peripherals] ViGEmBus driver not running (Host installer will provision ViGEmBus automatically).\n");
        }
    }

    void ResetWasapiMicSinkLocked() {
        if (audio_client_) {
            audio_client_->Stop();
            audio_client_.Reset();
        }
        render_client_.Reset();
        buffer_frame_count_ = 0;
    }

    void InitWasapiVirtualMicSinkLocked() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ResetWasapiMicSinkLocked();

        ComPtr<IMMDeviceEnumerator> enumerator;
        HRESULT hr = CoCreateInstance(
            __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(enumerator.GetAddressOf()));
        if (FAILED(hr)) return;

        // Look for "CABLE Input" (VB-Audio Virtual Cable) first so remote mic routes into Host's virtual microphone;
        // otherwise fall back to default audio render endpoint.
        ComPtr<IMMDevice> selected_device;
        ComPtr<IMMDeviceCollection> collection;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATEMASK_ALL, collection.GetAddressOf()))) {
            UINT count = 0;
            collection->GetCount(&count);
            for (UINT i = 0; i < count; ++i) {
                ComPtr<IMMDevice> dev;
                if (SUCCEEDED(collection->Item(i, dev.GetAddressOf()))) {
                    ComPtr<IPropertyStore> props;
                    if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, props.GetAddressOf()))) {
                        PROPVARIANT var_name;
                        PropVariantInit(&var_name);
                        if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &var_name)) && var_name.vt == VT_LPWSTR) {
                            if (std::wcsstr(var_name.pwszVal, L"CABLE Input") != nullptr ||
                                std::wcsstr(var_name.pwszVal, L"VoiceMeeter") != nullptr) {
                                LPWSTR render_id = nullptr;
                                if (SUCCEEDED(dev->GetId(&render_id)) && render_id) {
                                    ComPtr<IPolicyConfig> pc;
                                    if (SUCCEEDED(CoCreateInstance(CLSID_CPolicyConfigClient, nullptr, CLSCTX_ALL,
                                                                   __uuidof(IPolicyConfig), reinterpret_cast<void**>(pc.GetAddressOf()))) && pc) {
                                        pc->SetEndpointVisibility(render_id, 1);
                                    }
                                    CoTaskMemFree(render_id);
                                }
                                selected_device = dev;
                                std::wprintf(L"[Peripherals] Bound Client Microphone Passthrough to Virtual Audio Cable: %ls\n",
                                             var_name.pwszVal);
                                OMNI_LOG_INFO("[Audio] Selected Host virtual mic render sink: '%ls'", var_name.pwszVal);
                            }
                        }
                        PropVariantClear(&var_name);
                    }
                }
                if (selected_device) break;
            }
        }

        // Discover "CABLE Output" (Recording/Capture endpoint) and save the user's current physical Default Mic
        // so we can automatically switch on connect and restore on disconnect (just like Windows RDP)
        DiscoverCaptureMicEndpoints(enumerator.Get());

        if (!selected_device) {
            if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eCommunications, selected_device.GetAddressOf()))) {
                OMNI_LOG_WARN("[Audio] No virtual or default communications render endpoint found for Host Mic Sink");
                return;
            }
            std::printf("[Peripherals] Initialized WASAPI Audio Sink on Default Communications Endpoint (install VB-Cable to expose as Virtual Mic).\n");
            OMNI_LOG_WARN("[Audio] VB-Cable ('CABLE Input') not found; fell back to default communications render endpoint");
        }

        if (FAILED(selected_device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                             reinterpret_cast<void**>(audio_client_.GetAddressOf())))) {
            OMNI_LOG_WARN("[Audio] IAudioClient::Activate failed for Host Mic Sink");
            return;
        }

        // Initialize with clean 48kHz 16-bit Mono PCM + AUTOCONVERTPCM first so VB-Audio Virtual Cable
        // (which returns an 8ch/192k WAVEFORMATEXTENSIBLE mix format) does not reject with AUDCLNT_E_UNSUPPORTED_FORMAT.
        DWORD ac_flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        auto try_pcm_init = [&](WORD ch) -> HRESULT {
            WAVEFORMATEX pcm = {};
            pcm.wFormatTag = WAVE_FORMAT_PCM;
            pcm.nChannels = ch;
            pcm.nSamplesPerSec = MIC_SAMPLE_RATE;
            pcm.wBitsPerSample = 16;
            pcm.nBlockAlign = static_cast<WORD>(ch * 2);
            pcm.nAvgBytesPerSec = pcm.nSamplesPerSec * pcm.nBlockAlign;
            pcm.cbSize = 0;
            HRESULT init_hr = audio_client_->Initialize(
                AUDCLNT_SHAREMODE_SHARED, ac_flags, 200000, 0, &pcm, nullptr);
            if (SUCCEEDED(init_hr)) {
                mix_channels_ = ch;
                mix_bits_ = 16;
                mix_is_float_ = false;
            }
            return init_hr;
        };

        hr = try_pcm_init(1);
        if (FAILED(hr)) {
            hr = try_pcm_init(2);
        }
        if (FAILED(hr)) {
            WAVEFORMATEX* mix_fmt = nullptr;
            if (SUCCEEDED(audio_client_->GetMixFormat(&mix_fmt)) && mix_fmt) {
                mix_channels_ = mix_fmt->nChannels;
                mix_bits_ = mix_fmt->wBitsPerSample;
                mix_is_float_ = (mix_fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
                if (mix_fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mix_fmt->cbSize >= 22) {
                    const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(mix_fmt);
                    mix_is_float_ = IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != FALSE;
                }
                mix_fmt->nSamplesPerSec = MIC_SAMPLE_RATE;
                mix_fmt->nAvgBytesPerSec = mix_fmt->nSamplesPerSec * mix_fmt->nBlockAlign;
                hr = audio_client_->Initialize(
                    AUDCLNT_SHAREMODE_SHARED, ac_flags, 200000, 0, mix_fmt, nullptr);
                CoTaskMemFree(mix_fmt);
            }
        }
        if (FAILED(hr)) {
            OMNI_LOG_WARN("[Audio] Host Virtual Mic WASAPI Initialize failed hr=0x%08lX", static_cast<unsigned long>(hr));
            audio_client_.Reset();
            return;
        }

        audio_client_->GetBufferSize(&buffer_frame_count_);
        if (SUCCEEDED(audio_client_->GetService(IID_PPV_ARGS(render_client_.GetAddressOf())))) {
            audio_client_->Start();
            OMNI_LOG_INFO("[Audio] Host Virtual Mic WASAPI sink started (%u Hz, %u ch, %u-bit %s, buf=%u frames)",
                           MIC_SAMPLE_RATE, mix_channels_, mix_bits_, mix_is_float_ ? "float" : "pcm", buffer_frame_count_);
        }
    }

    static bool IsVirtualCaptureEndpointName(const wchar_t* name) {
        if (!name) return false;
        return std::wcsstr(name, L"CABLE Output") != nullptr ||
               std::wcsstr(name, L"VB-Audio") != nullptr ||
               std::wcsstr(name, L"VoiceMeeter") != nullptr;
    }

    void DiscoverCaptureMicEndpoints(IMMDeviceEnumerator* enumerator) {
        if (!enumerator) return;

        auto get_dev_name = [](IMMDevice* d) -> std::wstring {
            if (!d) return L"";
            ComPtr<IPropertyStore> props;
            if (FAILED(d->OpenPropertyStore(STGM_READ, props.GetAddressOf())) || !props) return L"";
            PROPVARIANT v;
            PropVariantInit(&v);
            std::wstring out;
            if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR && v.pwszVal) {
                out = v.pwszVal;
            }
            PropVariantClear(&v);
            return out;
        };

        // 1. Save current default physical Capture (Recording) endpoint ID if it isn't already our virtual mic
        ComPtr<IMMDevice> current_default_mic;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eCapture, eCommunications, current_default_mic.GetAddressOf())) &&
            current_default_mic) {
            std::wstring cur_name = get_dev_name(current_default_mic.Get());
            if (!IsVirtualCaptureEndpointName(cur_name.c_str())) {
                LPWSTR id_str = nullptr;
                if (SUCCEEDED(current_default_mic->GetId(&id_str)) && id_str) {
                    original_mic_capture_id_ = id_str;
                    CoTaskMemFree(id_str);
                }
            }
        }

        // 2. Find "CABLE Output" Capture endpoint ID (and fallback physical mic if default was already virtual)
        ComPtr<IMMDeviceCollection> capture_devs;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATEMASK_ALL, capture_devs.GetAddressOf()))) {
            UINT count = 0;
            capture_devs->GetCount(&count);
            for (UINT i = 0; i < count; ++i) {
                ComPtr<IMMDevice> dev;
                if (SUCCEEDED(capture_devs->Item(i, dev.GetAddressOf()))) {
                    std::wstring fname = get_dev_name(dev.Get());
                    if (fname.empty()) continue;
                    LPWSTR id_str = nullptr;
                    if (!SUCCEEDED(dev->GetId(&id_str)) || !id_str) continue;

                    if (IsVirtualCaptureEndpointName(fname.c_str())) {
                        if (virtual_mic_capture_id_.empty()) {
                            virtual_mic_capture_id_ = id_str;
                            ComPtr<IPolicyConfig> pc;
                            if (SUCCEEDED(CoCreateInstance(CLSID_CPolicyConfigClient, nullptr, CLSCTX_ALL,
                                                           __uuidof(IPolicyConfig), reinterpret_cast<void**>(pc.GetAddressOf()))) && pc) {
                                pc->SetEndpointVisibility(id_str, 1);
                            }
                        }
                    } else if (original_mic_capture_id_.empty()) {
                        DWORD state = 0;
                        if (SUCCEEDED(dev->GetState(&state)) && state == DEVICE_STATE_ACTIVE) {
                            original_mic_capture_id_ = id_str;
                        }
                    }
                    CoTaskMemFree(id_str);
                }
            }
        }
    }

    static bool SwitchHostDefaultMicrophone(const std::wstring& device_id) {
        if (device_id.empty()) return false;
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ComPtr<IPolicyConfig> policy_config;
        HRESULT hr = CoCreateInstance(
            CLSID_CPolicyConfigClient,
            nullptr,
            CLSCTX_ALL,
            __uuidof(IPolicyConfig),
            reinterpret_cast<void**>(policy_config.GetAddressOf()));

        if (SUCCEEDED(hr) && policy_config) {
            HRESULT hr_c = policy_config->SetDefaultEndpoint(device_id.c_str(), eConsole);
            HRESULT hr_m = policy_config->SetDefaultEndpoint(device_id.c_str(), eMultimedia);
            HRESULT hr_k = policy_config->SetDefaultEndpoint(device_id.c_str(), eCommunications);
            if (SUCCEEDED(hr_c) || SUCCEEDED(hr_m) || SUCCEEDED(hr_k)) {
                return true;
            }
            OMNI_LOG_WARN("[Audio] SwitchHostDefaultMicrophone SetDefaultEndpoint failed hr=0x%08lX/0x%08lX",
                           static_cast<unsigned long>(hr_c), static_cast<unsigned long>(hr_k));
            return false;
        }
        OMNI_LOG_WARN("[Audio] SwitchHostDefaultMicrophone CoCreateInstance(IPolicyConfig) failed hr=0x%08lX",
                       static_cast<unsigned long>(hr));
        return false;
    }

    bool DecodeJpegToBgra(
        const uint8_t* jpeg_data,
        size_t jpeg_size,
        std::vector<uint8_t>& out_bgra,
        uint32_t& out_w,
        uint32_t& out_h) {
        out_w = 0;
        out_h = 0;
        if (!jpeg_data || jpeg_size < 4) return false;
        if (!wic_factory_) {
            HRESULT hr = CoCreateInstance(
                CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic_factory_));
            if (hr == CO_E_NOTINITIALIZED) {
                CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                hr = CoCreateInstance(
                    CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic_factory_));
            }
            if (FAILED(hr) || !wic_factory_) return false;
        }

        ComPtr<IWICStream> wic_stream;
        if (FAILED(wic_factory_->CreateStream(&wic_stream)) || !wic_stream) return false;
        if (FAILED(wic_stream->InitializeFromMemory(const_cast<BYTE*>(jpeg_data), static_cast<DWORD>(jpeg_size)))) {
            return false;
        }

        ComPtr<IWICBitmapDecoder> decoder;
        if (FAILED(wic_factory_->CreateDecoderFromStream(
                wic_stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) || !decoder) {
            return false;
        }
        ComPtr<IWICBitmapFrameDecode> frame;
        if (FAILED(decoder->GetFrame(0, &frame)) || !frame) return false;

        UINT w = 0, h = 0;
        if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0 ||
            w > omni::common::kOmniVCamMaxWidth || h > omni::common::kOmniVCamMaxHeight) {
            return false;
        }

        ComPtr<IWICFormatConverter> conv;
        if (FAILED(wic_factory_->CreateFormatConverter(&conv)) || !conv) return false;
        if (FAILED(conv->Initialize(
                frame.Get(), GUID_WICPixelFormat32bppBGRA,
                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
            return false;
        }

        UINT stride = w * 4;
        out_bgra.resize(static_cast<size_t>(stride) * h);
        if (FAILED(conv->CopyPixels(nullptr, stride, static_cast<UINT>(out_bgra.size()), out_bgra.data()))) {
            return false;
        }
        out_w = w;
        out_h = h;
        return true;
    }

    static bool EnsureVirtualCameraComRegistered() {
        char exe_path[MAX_PATH] = {};
        if (!GetModuleFileNameA(nullptr, exe_path, MAX_PATH)) return false;
        char* slash = std::strrchr(exe_path, '\\');
        if (!slash) return false;
        *(slash + 1) = '\0';
        std::string dll_path = std::string(exe_path) + "omni_vcam.dll";
        if (GetFileAttributesA(dll_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
            OMNI_LOG_WARN("[Webcam] omni_vcam.dll not found alongside omni_host.exe (%s)", dll_path.c_str());
            return false;
        }

        std::string reg_key = std::string("SOFTWARE\\Classes\\CLSID\\") + omni::common::kOmniVCamClsidStrA + "\\InprocServer32";
        char cur_val[MAX_PATH] = {};
        DWORD cur_sz = sizeof(cur_val);
        if (RegGetValueA(HKEY_LOCAL_MACHINE, reg_key.c_str(), nullptr, RRF_RT_REG_SZ, nullptr, cur_val, &cur_sz) == ERROR_SUCCESS &&
            _stricmp(cur_val, dll_path.c_str()) == 0) {
            return true;
        }

        HMODULE hMod = LoadLibraryExA(dll_path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (hMod) {
            using PfnDllRegisterServer = HRESULT(STDAPICALLTYPE*)();
            auto pReg = reinterpret_cast<PfnDllRegisterServer>(GetProcAddress(hMod, "DllRegisterServer"));
            HRESULT hr = pReg ? pReg() : E_FAIL;
            FreeLibrary(hMod);
            if (SUCCEEDED(hr)) {
                OMNI_LOG_INFO("[Webcam] Registered COM virtual camera source '%s'", dll_path.c_str());
                return true;
            }
            OMNI_LOG_WARN("[Webcam] DllRegisterServer('%s') returned hr=0x%08lX", dll_path.c_str(), static_cast<unsigned long>(hr));
        } else {
            OMNI_LOG_WARN("[Webcam] LoadLibrary('%s') failed err=%lu", dll_path.c_str(), GetLastError());
        }
        return false;
    }

    void InitVirtualCamera(bool allow_retry = false) {
        EnsureVirtualCameraComRegistered();

        HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        (void)hr_co;
        if (!mf_started_) {
            HRESULT hr_mf = MFStartup(MF_VERSION, MFSTARTUP_FULL);
            if (SUCCEEDED(hr_mf)) {
                mf_started_ = true;
            } else {
                OMNI_LOG_WARN("[Webcam] MFStartup(MFSTARTUP_FULL) returned hr=0x%08lX", static_cast<unsigned long>(hr_mf));
            }
        }

        HMODULE hSensorGroup = GetModuleHandleA("mfsensorgroup.dll");
        if (!hSensorGroup) hSensorGroup = LoadLibraryA("mfsensorgroup.dll");
        if (!hSensorGroup) {
            OMNI_LOG_WARN("[Webcam] mfsensorgroup.dll unavailable on this Windows version (requires Windows 11+)");
            return;
        }

        using PfnMFIsVCamSupported = HRESULT(STDAPICALLTYPE*)(MFVirtualCameraType, BOOL*);
        using PfnMFCreateVCam = HRESULT(STDAPICALLTYPE*)(
            MFVirtualCameraType, MFVirtualCameraLifetime, MFVirtualCameraAccess,
            LPCWSTR, LPCWSTR, const GUID*, ULONG, IMFVirtualCamera**);

        auto pIsSupported = reinterpret_cast<PfnMFIsVCamSupported>(GetProcAddress(hSensorGroup, "MFIsVirtualCameraTypeSupported"));
        auto pCreateVCam  = reinterpret_cast<PfnMFCreateVCam>(GetProcAddress(hSensorGroup, "MFCreateVirtualCamera"));
        if (!pCreateVCam) {
            std::printf("[Peripherals] MFCreateVirtualCamera export not found in mfsensorgroup.dll.\n");
            OMNI_LOG_WARN("[Webcam] MFCreateVirtualCamera export not found in mfsensorgroup.dll");
            return;
        }

        if (pIsSupported) {
            BOOL supported = FALSE;
            if (SUCCEEDED(pIsSupported(MFVirtualCameraType_SoftwareCameraSource, &supported)) && !supported) {
                std::printf("[Peripherals] MFVirtualCameraType_SoftwareCameraSource not supported on this OS.\n");
                OMNI_LOG_WARN("[Webcam] MFVirtualCameraType_SoftwareCameraSource not supported on this OS");
                return;
            }
        }

        auto try_create_and_start = [&](MFVirtualCameraLifetime lt, MFVirtualCameraAccess acc,
                                        ComPtr<IMFVirtualCamera>& out_vcam, HRESULT& out_hr) -> bool {
            out_vcam.Reset();
            out_hr = pCreateVCam(
                MFVirtualCameraType_SoftwareCameraSource,
                lt,
                acc,
                omni::common::kOmniVCamFriendlyNameW,
                omni::common::kOmniVCamClsidStrW,
                nullptr,
                0,
                &out_vcam);
            if (FAILED(out_hr) || !out_vcam) {
                return false;
            }
            out_hr = out_vcam->Start(nullptr);
            if (FAILED(out_hr)) {
                out_vcam->Shutdown();
                out_vcam.Reset();
                return false;
            }
            return true;
        };

        ComPtr<IMFVirtualCamera> vcam;
        HRESULT hr_sess_all = E_FAIL;
        HRESULT hr_sess_cu = E_FAIL;
        // Prefer Session + AllUsers so omni_host.exe owns the clean handle lifecycle and lets
        // CAM: ON/OFF show or remove the device immediately (retry only on explicit toggle settle).
        bool started = false;
        const int max_attempts = allow_retry ? 4 : 1;
        for (int attempt = 0; attempt < max_attempts && !started; ++attempt) {
            if (attempt > 0) Sleep(150);
            started = try_create_and_start(MFVirtualCameraLifetime_Session, MFVirtualCameraAccess_AllUsers, vcam, hr_sess_all);
            if (!started && (hr_sess_all == E_ACCESSDENIED || hr_sess_all == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED))) {
                started = try_create_and_start(MFVirtualCameraLifetime_Session, MFVirtualCameraAccess_CurrentUser, vcam, hr_sess_cu);
                break;
            }
            if (hr_sess_all != static_cast<HRESULT>(0xC00D36B2L)) {
                break;
            }
        }
        if (!started) {
            std::printf("[Peripherals] MFVirtualCamera Start failed (Session_All=0x%08lX, CurrentUser=0x%08lX)\n",
                        static_cast<unsigned long>(hr_sess_all),
                        static_cast<unsigned long>(hr_sess_cu));
            OMNI_LOG_WARN("[Webcam] MFVirtualCamera failed (Session_All=0x%08lX, CurrentUser=0x%08lX)",
                           static_cast<unsigned long>(hr_sess_all),
                           static_cast<unsigned long>(hr_sess_cu));
            return;
        }

        virtual_camera_ = std::move(vcam);
        virtual_camera_is_system_ = false;
        std::printf("[Peripherals] Windows Virtual Webcam ('Omni RD Virtual Webcam') started in Device Manager & apps.\n");
        OMNI_LOG_INFO("[Webcam] Started Windows Virtual Camera 'Omni RD Virtual Webcam' (CLSID=%s)",
                       omni::common::kOmniVCamClsidStrA);
    }

    void ShutdownVirtualCamera(bool remove_device = true) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (virtual_camera_) {
            virtual_camera_->Stop();
            if (remove_device) {
                virtual_camera_->Remove();
            }
            virtual_camera_->Shutdown();
            virtual_camera_.Reset();
            virtual_camera_is_system_ = false;
            OMNI_LOG_INFO("[Webcam] Stopped%s Windows Virtual Camera 'Omni RD Virtual Webcam'",
                           remove_device ? " & removed" : "");
        }
        if (remove_device) {
            HMODULE hSg = GetModuleHandleA("mfsensorgroup.dll");
            if (hSg) {
                using PfnMFCreateVCam = HRESULT(STDAPICALLTYPE*)(
                    MFVirtualCameraType, MFVirtualCameraLifetime, MFVirtualCameraAccess,
                    LPCWSTR, LPCWSTR, const GUID*, ULONG, IMFVirtualCamera**);
                auto pCreateVCam = reinterpret_cast<PfnMFCreateVCam>(GetProcAddress(hSg, "MFCreateVirtualCamera"));
                if (pCreateVCam) {
                    ComPtr<IMFVirtualCamera> sys_vcam;
                    if (SUCCEEDED(pCreateVCam(MFVirtualCameraType_SoftwareCameraSource,
                                              MFVirtualCameraLifetime_System,
                                              MFVirtualCameraAccess_AllUsers,
                                              omni::common::kOmniVCamFriendlyNameW,
                                              omni::common::kOmniVCamClsidStrW,
                                              nullptr, 0, &sys_vcam)) && sys_vcam) {
                        sys_vcam->Stop();
                        sys_vcam->Remove();
                        sys_vcam->Shutdown();
                    }
                }
            }
        }
    }

    void InitSharedWebcamSink() {
        PSECURITY_DESCRIPTOR pSd = nullptr;
        SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, FALSE };
        if (omni::common::CreatePermissiveVCamSecurityDescriptor(&pSd)) {
            sa.lpSecurityDescriptor = pSd;
        }
        LPSECURITY_ATTRIBUTES psa = sa.lpSecurityDescriptor ? &sa : nullptr;

        if (!omni::common::IsSharedWebcamTestOverrideActive()) {
            shared_webcam_map_ = CreateFileMappingA(
                INVALID_HANDLE_VALUE,
                psa,
                PAGE_READWRITE,
                0,
                sizeof(SharedWebcamFrameBuffer),
                omni::common::kOmniVCamShmGlobalName);
        }

        const char* active_target = omni::common::kOmniVCamShmGlobalName;
        if (!shared_webcam_map_) {
            std::string fallback_path = omni::common::GetSharedWebcamFileFallbackPath();
            shared_webcam_file_ = CreateFileA(
                fallback_path.c_str(),
                GENERIC_READ | GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                psa,
                OPEN_ALWAYS,
                FILE_ATTRIBUTE_NORMAL,
                nullptr);
            if (shared_webcam_file_ != INVALID_HANDLE_VALUE) {
                shared_webcam_map_ = CreateFileMappingA(
                    shared_webcam_file_,
                    psa,
                    PAGE_READWRITE,
                    0,
                    sizeof(SharedWebcamFrameBuffer),
                    nullptr);
                active_target = fallback_path.c_str();
            } else {
                OMNI_LOG_WARN("[Webcam] CreateFileA('%s') failed err=%lu", fallback_path.c_str(), GetLastError());
            }
        }

        if (pSd) {
            LocalFree(pSd);
            pSd = nullptr;
        }

        if (shared_webcam_map_) {
            shared_webcam_view_ = static_cast<SharedWebcamFrameBuffer*>(
                MapViewOfFile(shared_webcam_map_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedWebcamFrameBuffer)));
            if (shared_webcam_view_) {
                shared_webcam_view_->magic = omni::common::kOmniVCamShmMagic;
                shared_webcam_view_->width = 640;
                shared_webcam_view_->height = 480;
                shared_webcam_view_->stride = 640 * 4;
                shared_webcam_view_->active = 0;
                shared_webcam_view_->consumer_count = 0;
                shared_webcam_view_->frame_id = 0;
                shared_webcam_view_->timestamp_us = 0;
                shared_webcam_view_->host_tick_ms = 0;
                shared_webcam_view_->consumer_tick_ms = 0;
                std::printf("[Peripherals] Initialized Virtual Webcam Shared Sink ('%s').\n", active_target);
                OMNI_LOG_INFO("[Webcam] Initialized Virtual Webcam Shared Sink ('%s')", active_target);
            }
        } else {
            OMNI_LOG_WARN("[Webcam] CreateFileMappingA for Virtual Webcam failed err=%lu", GetLastError());
        }

        InitVirtualCamera();
    }

    struct PendingWebcamFrame {
        uint8_t pixel_format = 0;
        uint16_t width = 0;
        uint16_t height = 0;
        uint64_t client_time_us = 0;
        uint64_t epoch = 0;
        std::vector<uint8_t> payload;
    };

    void StartWebcamDecodeWorker() {
        StopWebcamDecodeWorker();
        webcam_decode_running_.store(true, std::memory_order_release);
        webcam_decode_thread_ = std::thread([this]() {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            WebcamDecodeLoop();
        });
    }

    void StopWebcamDecodeWorker() {
        webcam_decode_running_.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> dlk(webcam_decode_mutex_);
            has_pending_webcam_frame_ = false;
            pending_webcam_frame_.payload.clear();
        }
        webcam_decode_cv_.notify_all();
        if (webcam_decode_thread_.joinable()) {
            webcam_decode_thread_.join();
        }
    }

    void WebcamDecodeLoop() {
        HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

        while (true) {
            PendingWebcamFrame job;
            {
                std::unique_lock<std::mutex> lk(webcam_decode_mutex_);
                webcam_decode_cv_.wait(lk, [this]() {
                    return !webcam_decode_running_.load(std::memory_order_acquire) || has_pending_webcam_frame_;
                });
                if (!webcam_decode_running_.load(std::memory_order_acquire)) {
                    break;
                }
                job = std::move(pending_webcam_frame_);
                has_pending_webcam_frame_ = false;
                webcam_decode_busy_ = true;
            }

            if (job.epoch == webcam_epoch_.load(std::memory_order_acquire)) {
                uint32_t out_w = 0, out_h = 0;
                const uint8_t* src_bgra = nullptr;
                size_t src_bytes = 0;

                if (job.pixel_format == 2) {
                    if (DecodeJpegToBgra(job.payload.data(), job.payload.size(), webcam_decoded_bgra_, out_w, out_h) &&
                        out_w >= 64 && out_h >= 64 &&
                        out_w <= omni::common::kOmniVCamMaxWidth && out_h <= omni::common::kOmniVCamMaxHeight) {
                        src_bgra = webcam_decoded_bgra_.data();
                        src_bytes = static_cast<size_t>(out_w) * out_h * 4;
                    }
                } else if (job.pixel_format == 0 &&
                           job.width >= 64 && job.height >= 64 &&
                           job.width <= omni::common::kOmniVCamMaxWidth && job.height <= omni::common::kOmniVCamMaxHeight) {
                    size_t expected = static_cast<size_t>(job.width) * job.height * 4;
                    if (job.payload.size() >= expected && expected <= sizeof(SharedWebcamFrameBuffer::pixels)) {
                        out_w = job.width;
                        out_h = job.height;
                        src_bgra = job.payload.data();
                        src_bytes = expected;
                    }
                }

                if (src_bgra && src_bytes > 0) {
                    std::lock_guard<std::mutex> slk(webcam_shm_mutex_);
                    if (shared_webcam_view_ &&
                        src_bytes <= sizeof(shared_webcam_view_->pixels) &&
                        job.epoch == webcam_epoch_.load(std::memory_order_acquire)) {
                        shared_webcam_view_->width = out_w;
                        shared_webcam_view_->height = out_h;
                        shared_webcam_view_->stride = out_w * 4;
                        shared_webcam_view_->timestamp_us = job.client_time_us;
                        shared_webcam_view_->host_tick_ms = GetTickCount64();
                        shared_webcam_view_->active = 1;
                        std::memcpy(shared_webcam_view_->pixels, src_bgra, src_bytes);
                        InterlockedIncrement64(reinterpret_cast<volatile LONG64*>(&shared_webcam_view_->frame_id));
                        uint64_t cnt = ++webcam_frames_;
                        if (cnt == 1) {
                            OMNI_LOG_INFO("[Webcam] Receiving remote client webcam stream (%ux%u, fmt=%u) -> Virtual Webcam active",
                                           out_w, out_h, static_cast<unsigned>(job.pixel_format));
                        }
                    }
                }
            }

            {
                std::lock_guard<std::mutex> lk(webcam_decode_mutex_);
                webcam_decode_busy_ = false;
            }
            webcam_decode_done_cv_.notify_all();
        }

        wic_factory_.Reset();
        if (SUCCEEDED(hr_co)) {
            CoUninitialize();
        }
    }

    // ViGEmBus Statically Linked State
    std::mutex vigem_mutex_;
    PVIGEM_CLIENT vigem_client_ = nullptr;
    bool vigem_connected_ = false;
    PVIGEM_TARGET vigem_targets_[4] = {};
    RumbleCallback rumble_cb_;

    // WASAPI Audio Render Sink & Automatic RDP-Style Endpoint Switcher State
    std::mutex audio_mutex_;
    ComPtr<IAudioClient> audio_client_;
    ComPtr<IAudioRenderClient> render_client_;
    UINT32 buffer_frame_count_ = 0;
    UINT32 mix_channels_ = 2;
    UINT32 mix_bits_ = 32;
    bool mix_is_float_ = true;
    std::atomic<bool> mic_enabled_{true};
    bool mic_redirected_ = false;
    bool mic_logged_first_rx_ = false;
    ULONGLONG last_mic_init_attempt_ms_ = 0;
    std::wstring original_mic_capture_id_;
    std::wstring virtual_mic_capture_id_;

    // Shared Memory Webcam Sink + Windows 11 Virtual Camera State
    std::mutex webcam_mutex_;
    std::mutex webcam_shm_mutex_;
    std::mutex webcam_decode_mutex_;
    std::condition_variable webcam_decode_cv_;
    std::condition_variable webcam_decode_done_cv_;
    std::thread webcam_decode_thread_;
    std::atomic<bool> webcam_decode_running_{false};
    std::atomic<uint64_t> webcam_epoch_{1};
    bool has_pending_webcam_frame_ = false;
    bool webcam_decode_busy_ = false;
    PendingWebcamFrame pending_webcam_frame_;
    std::mutex vcam_lifecycle_mutex_;
    std::atomic<bool> webcam_enabled_{true};
    HANDLE shared_webcam_file_ = INVALID_HANDLE_VALUE;
    HANDLE shared_webcam_map_ = nullptr;
    SharedWebcamFrameBuffer* shared_webcam_view_ = nullptr;
    ComPtr<IMFVirtualCamera> virtual_camera_;
    bool virtual_camera_is_system_ = false;
    bool mf_started_ = false;
    ComPtr<IWICImagingFactory> wic_factory_;
    uint16_t webcam_frame_id_ = 0;
    uint16_t webcam_received_frags_ = 0;
    uint16_t webcam_total_frags_ = 0;
    size_t webcam_last_frag_len_ = 0;
    std::vector<uint8_t> webcam_frag_seen_;
    std::vector<uint8_t> webcam_accum_;
    std::vector<uint8_t> webcam_decoded_bgra_;

    // Telemetry counters
    std::atomic<uint64_t> gamepad_packets_{0};
    std::atomic<uint64_t> mic_packets_{0};
    std::atomic<uint64_t> webcam_frames_{0};
};

} // namespace omni::host
