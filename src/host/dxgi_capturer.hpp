#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <wtsapi32.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <wrl/client.h>

// Windows.Graphics.Capture (C++/WinRT & Interop) for sandbox/multi-session compatibility
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "time_utils.h"
#include "desktop_utils.hpp"
#include "../common/input_routing.hpp"
#include "../common/logger.hpp"

#pragma comment(lib, "windowsapp.lib")
#pragma comment(lib, "wtsapi32.lib")

namespace omni::host {

using Microsoft::WRL::ComPtr;
using namespace std::chrono_literals;

struct DisplayTargetInfo {
    uint32_t stream_id = 0;
    uint32_t adapter_index = 0;
    uint32_t output_index = 0;
    uint32_t refresh_hz = 240;
    std::wstring device_name;
    RECT desktop_coords = {};
    HMONITOR hmonitor = nullptr;
    bool is_parsec_vdd = false;
};

// Callback fired whenever a new frame is copied into the GPU-resident target ID3D11Texture2D
using FrameCapturedCallback = std::function<void(
    uint32_t stream_id,
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    ID3D11Texture2D* gpu_texture,
    uint32_t width,
    uint32_t height,
    uint64_t frame_id,
    uint64_t capture_qpc_us)>;

// Callback fired when the host display resolution dynamically changes
using ResolutionChangedCallback = std::function<void(uint32_t stream_id, uint32_t width, uint32_t height)>;

// ============================================================================
// Per-Monitor Zero-Copy GPU Display Capturer (60 FPS Floor -> 240 FPS Max)
// Primary: DXGI Desktop Duplication (IDXGIOutput5::DuplicateOutput1 / IDXGIOutput1::DuplicateOutput)
// Fallback: Windows.Graphics.Capture (Direct3D11CaptureFramePool on HMONITOR)
// VM/Secure Desktop Fallback: Persistent Pre-Allocated GDI DIB -> D3D11 Texture
// ============================================================================
class DxgiDisplayCapturer {
public:
    explicit DxgiDisplayCapturer(const DisplayTargetInfo& info) : info_(info) {}
    ~DxgiDisplayCapturer() {
        StopWgc();
        FreeGdiResources();
        ReleaseRotateResourcesLocked();
    }

    void SetFrameCallback(FrameCapturedCallback cb) {
        frame_callback_ = std::move(cb);
    }

    void SetResolutionChangedCallback(ResolutionChangedCallback cb) {
        res_change_callback_ = std::move(cb);
    }

    void SetPositionChangedCallback(std::function<void()> cb) {
        pos_change_callback_ = std::move(cb);
    }

    void SetDesktopCoords(const RECT& r) {
        std::lock_guard<std::mutex> lock(coords_mutex_);
        info_.desktop_coords = r;
    }

    RECT GetDesktopCoords() const {
        std::lock_guard<std::mutex> lock(coords_mutex_);
        return info_.desktop_coords;
    }

    void SetCaptureBackendPreference(omni::common::CaptureBackendPreference pref) {
        capture_pref_ = pref;
    }

    bool Initialize() {
        SwitchThreadToInputDesktop();

        if (!CreateD3D11Device()) {
            return false;
        }

        const bool is_remote = (GetSystemMetrics(SM_REMOTESESSION) != 0);
        const bool prefer_wgc = omni::common::ShouldPreferWgcCapture(capture_pref_, info_.is_parsec_vdd, is_remote);

        if (prefer_wgc) {
            if (InitWgcCapture()) {
                use_wgc_ = true;
                use_gdi_ = false;
                OMNI_LOG_CAP(LOG_LEVEL_INFO,
                              "[Stream %u] Capture backend: Zero-Copy WGC (%ux%u @ %u Hz, fmt=%s, pref=%s, vdd=%d)",
                              info_.stream_id, tex_desc_.Width, tex_desc_.Height, info_.refresh_hz,
                              is_hdr_active_.load(std::memory_order_relaxed) ? "FP16_HDR" : "BGRA8",
                              omni::common::CaptureBackendPreferenceName(capture_pref_),
                              info_.is_parsec_vdd ? 1 : 0);
                return true;
            }
            OMNI_LOG_CAP(LOG_LEVEL_WARN,
                          "[Stream %u] Preferred WGC init failed; falling back to DXGI Desktop Duplication...",
                          info_.stream_id);
        }

        if (InitDxgiDuplication()) {
            use_wgc_ = false;
            use_gdi_ = false;
            OMNI_LOG_CAP(LOG_LEVEL_INFO,
                          "[Stream %u] Capture backend: DXGI Desktop Duplication (%ux%u @ %u Hz, fmt=%u, pref=%s, vdd=%d)",
                          info_.stream_id, tex_desc_.Width, tex_desc_.Height, info_.refresh_hz,
                          static_cast<unsigned>(tex_desc_.Format),
                          omni::common::CaptureBackendPreferenceName(capture_pref_),
                          info_.is_parsec_vdd ? 1 : 0);
            return true;
        }

        // Skip Windows.Graphics.Capture inside RDP / Hyper-V Enhanced Sessions (SM_REMOTESESSION),
        // because WGC CreateForMonitor on an RDP virtual display does not deliver frames reliably;
        // go directly to high-speed GDI BitBlt -> D3D11 Texture in remote sessions.
        if (!prefer_wgc && !is_remote) {
            std::printf("[Stream %u] Falling back to zero-copy Windows.Graphics.Capture (Direct3D11CaptureFramePool)...\n",
                        info_.stream_id);
            if (InitWgcCapture()) {
                use_wgc_ = true;
                use_gdi_ = false;
                OMNI_LOG_CAP(LOG_LEVEL_INFO, "[Stream %u] Capture backend: Zero-Copy WGC + GDI safety net (%ux%u @ %u Hz)",
                              info_.stream_id, tex_desc_.Width, tex_desc_.Height, info_.refresh_hz);
                return true;
            }
        }

        std::printf("[Stream %u] Falling back to Win32 Desktop GDI BitBlt -> D3D11 Texture (VM / Basic Display Mode)...\n",
                    info_.stream_id);
        if (InitGdiFallback()) {
            use_gdi_ = true;
            OMNI_LOG_CAP(LOG_LEVEL_INFO, "[Stream %u] Capture backend: Win32 Desktop GDI -> D3D11 Texture (%ux%u)",
                          info_.stream_id, tex_desc_.Width, tex_desc_.Height);
            return true;
        }

        return false;
    }

    void SetActiveClientFlag(const std::atomic<bool>* flag) { active_client_flag_ = flag; }
    void SetDisplayAwakeFlag(const std::atomic<bool>* flag) { display_awake_flag_ = flag; }
    void SetSharedInputActivityFlag(const std::atomic<int64_t>* flag) { shared_input_us_ = flag; }
    void SetMaxCaptureFps(uint32_t max_fps) { max_capture_fps_ = std::clamp<uint32_t>(max_fps, 30u, 240u); }
    void NotifyUserInput() {
        last_input_us_.store(QpcClock::NowMicroseconds(), std::memory_order_relaxed);
    }
    int64_t GetLatestInputUs() const {
        int64_t local_in = last_input_us_.load(std::memory_order_relaxed);
        int64_t shared_in = shared_input_us_ ? shared_input_us_->load(std::memory_order_relaxed) : 0;
        return std::max(local_in, shared_in);
    }
    bool IsClientActive() const {
        return !active_client_flag_ || active_client_flag_->load(std::memory_order_relaxed);
    }
    bool IsDisplayAwake() const {
        return !display_awake_flag_ || display_awake_flag_->load(std::memory_order_acquire);
    }

    void RunCaptureLoop(std::atomic<bool>& running_flag) {
        StartEncodeDispatchWorker();
        if (use_gdi_) {
            RunGdiLoop(running_flag);
        } else if (use_wgc_) {
            RunWgcLoop(running_flag);
        } else {
            RunDxgiLoop(running_flag);
        }
        StopEncodeDispatchWorker();
    }

    ID3D11Device* GetDevice() const { return encode_d3d_device_ ? encode_d3d_device_.Get() : d3d_device_.Get(); }
    ID3D11DeviceContext* GetContext() const { return encode_d3d_context_ ? encode_d3d_context_.Get() : d3d_context_.Get(); }
    std::mutex* GetContextMutex() const { return encode_d3d_device_ ? &encode_ctx_mutex_ : &ctx_mutex_; }
    ID3D11Texture2D* GetTargetTexture() const { return target_texture_.Get(); }
    uint32_t GetWidth() const { return tex_desc_.Width; }
    uint32_t GetHeight() const { return tex_desc_.Height; }
    uint32_t GetRefreshHz() const { return info_.refresh_hz; }
    uint64_t GetFrameCount() const { return frame_counter_.load(); }
    const DisplayTargetInfo& GetInfo() const { return info_; }
    const char* GetBackendName() const { return use_gdi_ ? "GDI_D3D11" : (use_wgc_ ? "WGC_D3D11" : "DXGI_DD"); }
    bool IsHdrActive() const { return is_hdr_active_.load(std::memory_order_acquire); }
    DXGI_FORMAT GetTextureFormat() const { return tex_desc_.Format; }
    bool IsLastFrameIdle() const { return last_dispatched_idle_.load(std::memory_order_acquire); }

    void WakeForIdr() {
        force_idr_wake_.store(true, std::memory_order_release);
    }

    // Unit-test helper: executes the live D3D11 GPU un-rotation shader on caller-provided textures.
    bool TestUnrotateTextureOnDevice(ID3D11Device* dev,
                                     ID3D11DeviceContext* ctx,
                                     ID3D11Texture2D* src_tex,
                                     ID3D11Texture2D* dst_tex,
                                     DXGI_MODE_ROTATION rot) {
        d3d_device_ = dev;
        d3d_context_ = ctx;
        bool ok = UnrotateTextureGpuLocked(src_tex, dst_tex, rot);
        ReleaseRotateResourcesLocked();
        d3d_device_.Reset();
        d3d_context_.Reset();
        return ok;
    }

    void ConsumePerfWindow(uint64_t& out_frames, double& out_avg_cap_ms, uint64_t& out_dirty, uint64_t& out_idle) {
        out_frames = perf_cap_frames_.exchange(0, std::memory_order_relaxed);
        uint64_t total_us = perf_cap_us_.exchange(0, std::memory_order_relaxed);
        out_dirty = perf_dirty_frames_.exchange(0, std::memory_order_relaxed);
        out_idle = perf_idle_frames_.exchange(0, std::memory_order_relaxed);
        out_avg_cap_ms = (out_frames > 0)
            ? (static_cast<double>(total_us) / (static_cast<double>(out_frames) * 1000.0))
            : 0.0;
    }

    void ConsumePerfExtras(uint64_t& out_overwritten, uint64_t& out_stalls_40ms, double& out_max_gap_ms) {
        out_overwritten = perf_encode_overwritten_.exchange(0, std::memory_order_relaxed);
        out_stalls_40ms = perf_cap_stalls_40ms_.exchange(0, std::memory_order_relaxed);
        uint64_t max_us = perf_cap_max_gap_us_.exchange(0, std::memory_order_relaxed);
        out_max_gap_ms = static_cast<double>(max_us) / 1000.0;
    }

private:
    bool CreateD3D11Device() {
        ComPtr<IDXGIFactory1> factory;
        HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(factory.GetAddressOf()));
        if (FAILED(hr)) return false;

        D3D_FEATURE_LEVEL feature_levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
        D3D_FEATURE_LEVEL created_level;
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;

        ComPtr<IDXGIAdapter1> adapter;
        hr = E_FAIL;
        if (SUCCEEDED(factory->EnumAdapters1(info_.adapter_index, adapter.GetAddressOf())) && adapter) {
            DXGI_ADAPTER_DESC1 desc = {};
            adapter->GetDesc1(&desc);
            // Display-only IddCx virtual adapters do not expose a 3D engine;
            // only create D3D11 directly on the adapter if it is not a display-only virtual adapter.
            bool is_virtual_only =
                (std::wcsstr(desc.Description, L"Parsec") != nullptr) ||
                (std::wcsstr(desc.Description, L"Virtual Display Driver") != nullptr) ||
                (std::wcsstr(desc.Description, L"IddSampleDriver") != nullptr) ||
                (std::wcsstr(desc.Description, L"MttVDD") != nullptr);
            if (!is_virtual_only) {
                hr = D3D11CreateDevice(
                    adapter.Get(),
                    D3D_DRIVER_TYPE_UNKNOWN,
                    nullptr,
                    flags,
                    feature_levels,
                    ARRAYSIZE(feature_levels),
                    D3D11_SDK_VERSION,
                    d3d_device_.ReleaseAndGetAddressOf(),
                    &created_level,
                    d3d_context_.ReleaseAndGetAddressOf());
            }
        }

        if (FAILED(hr) || !d3d_device_) {
            hr = D3D11CreateDevice(
                nullptr,
                D3D_DRIVER_TYPE_HARDWARE,
                nullptr,
                flags,
                feature_levels,
                ARRAYSIZE(feature_levels),
                D3D11_SDK_VERSION,
                d3d_device_.ReleaseAndGetAddressOf(),
                &created_level,
                d3d_context_.ReleaseAndGetAddressOf());
        }

        if (FAILED(hr) || !d3d_device_) {
            hr = D3D11CreateDevice(
                nullptr,
                D3D_DRIVER_TYPE_WARP,
                nullptr,
                flags,
                feature_levels,
                ARRAYSIZE(feature_levels),
                D3D11_SDK_VERSION,
                d3d_device_.ReleaseAndGetAddressOf(),
                &created_level,
                d3d_context_.ReleaseAndGetAddressOf());
        }

        if (FAILED(hr) || !d3d_device_) {
            OMNI_LOG_CAP(LOG_LEVEL_ERROR, "[Stream %u] D3D11CreateDevice failed across all driver types: 0x%08X", info_.stream_id, hr);
            return false;
        }

        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(d3d_device_.As(&mt))) {
            mt->SetMultithreadProtected(TRUE);
        }

        // Create a dedicated second ID3D11Device on the exact same physical GPU adapter for the async
        // Encode Worker thread so IDXGIOutputDuplication::AcquireNextFrame on d3d_device_ NEVER contends
        // on ID3D10Multithread / UMD locks with NVENC or Media Foundation VideoProcessorBlt!
        encode_d3d_device_.Reset();
        encode_d3d_context_.Reset();
        ComPtr<IDXGIDevice> cap_dxgi;
        ComPtr<IDXGIAdapter> cap_adapter;
        if (SUCCEEDED(d3d_device_.As(&cap_dxgi)) && cap_dxgi &&
            SUCCEEDED(cap_dxgi->GetAdapter(cap_adapter.GetAddressOf())) && cap_adapter) {
            D3D_FEATURE_LEVEL enc_level;
            HRESULT hr_enc = D3D11CreateDevice(
                cap_adapter.Get(),
                D3D_DRIVER_TYPE_UNKNOWN,
                nullptr,
                flags,
                feature_levels,
                ARRAYSIZE(feature_levels),
                D3D11_SDK_VERSION,
                encode_d3d_device_.ReleaseAndGetAddressOf(),
                &enc_level,
                encode_d3d_context_.ReleaseAndGetAddressOf());
            if (SUCCEEDED(hr_enc) && encode_d3d_device_) {
                ComPtr<ID3D10Multithread> enc_mt;
                if (SUCCEEDED(encode_d3d_device_.As(&enc_mt)) && enc_mt) {
                    enc_mt->SetMultithreadProtected(TRUE);
                }
            } else {
                encode_d3d_device_.Reset();
                encode_d3d_context_.Reset();
            }
        }
        return true;
    }

    bool RecreateD3D11DeviceAndNotify() {
        std::lock_guard<std::mutex> exec_lk(dispatch_exec_mutex_);
        {
            std::lock_guard<std::mutex> slk(encode_slot_mutex_);
            pending_encode_.valid = false;
            active_encode_slot_ = -1;
        }
        UINT w = tex_desc_.Width >= 640 ? tex_desc_.Width : 1920;
        UINT h = tex_desc_.Height >= 480 ? tex_desc_.Height : 1080;
        {
            std::lock_guard<std::mutex> enc_lk(encode_ctx_mutex_);
            std::lock_guard<std::mutex> ctx_lk(ctx_mutex_);
            duplication_.Reset();
            StopWgc();
            FreeGdiResources();
            ReleaseRotateResourcesLocked();
            cross_device_slots_ready_ = false;
            for (size_t i = 0; i < kCaptureSlotCount; ++i) {
                encode_slot_views_[i].Reset();
                capture_slots_[i].Reset();
            }
            target_texture_.Reset();
            encode_d3d_context_.Reset();
            encode_d3d_device_.Reset();
            d3d_context_.Reset();
            d3d_device_.Reset();
            if (!CreateD3D11Device()) return false;
            if (!AllocateTargetTexture(w, h)) return false;
        }
        OMNI_LOG_CAP(LOG_LEVEL_WARN, "[Stream %u] Recreated D3D11 device after device reset/removal (%ux%u)",
                      info_.stream_id, w, h);
        if (res_change_callback_) {
            res_change_callback_(info_.stream_id, w, h);
        }
        return true;
    }

    bool AllocateTargetTexture(UINT width, UINT height, DXGI_FORMAT fmt = DXGI_FORMAT_B8G8R8A8_UNORM) {
        target_texture_.Reset();
        cross_device_slots_ready_ = false;
        for (size_t i = 0; i < kCaptureSlotCount; ++i) {
            encode_slot_views_[i].Reset();
            capture_slots_[i].Reset();
        }
        ZeroMemory(&tex_desc_, sizeof(tex_desc_));
        tex_desc_.Width = width;
        tex_desc_.Height = height;
        tex_desc_.MipLevels = 1;
        tex_desc_.ArraySize = 1;
        tex_desc_.Format = fmt;
        tex_desc_.SampleDesc.Count = 1;
        tex_desc_.Usage = D3D11_USAGE_DEFAULT;
        tex_desc_.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        tex_desc_.CPUAccessFlags = 0;
        tex_desc_.MiscFlags = 0;

        if (encode_d3d_device_ && encode_d3d_context_) {
            D3D11_TEXTURE2D_DESC shared_desc = tex_desc_;
            shared_desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
            bool all_shared_ok = SUCCEEDED(encode_d3d_device_->CreateTexture2D(&tex_desc_, nullptr, target_texture_.GetAddressOf())) &&
                                 target_texture_;
            for (size_t i = 0; i < kCaptureSlotCount && all_shared_ok; ++i) {
                if (FAILED(d3d_device_->CreateTexture2D(&shared_desc, nullptr, capture_slots_[i].GetAddressOf())) ||
                    !capture_slots_[i]) {
                    all_shared_ok = false;
                    break;
                }
                ComPtr<IDXGIResource> dxgi_res;
                HANDLE shared_h = nullptr;
                if (FAILED(capture_slots_[i].As(&dxgi_res)) || !dxgi_res ||
                    FAILED(dxgi_res->GetSharedHandle(&shared_h)) || !shared_h ||
                    FAILED(encode_d3d_device_->OpenSharedResource(
                        shared_h, __uuidof(ID3D11Texture2D),
                        reinterpret_cast<void**>(encode_slot_views_[i].ReleaseAndGetAddressOf()))) ||
                    !encode_slot_views_[i]) {
                    all_shared_ok = false;
                    break;
                }
            }
            if (all_shared_ok) {
                cross_device_slots_ready_ = true;
                return true;
            }
            // Fallback (e.g. WARP adapter without cross-device shared handles): unify onto d3d_device_
            for (size_t i = 0; i < kCaptureSlotCount; ++i) {
                encode_slot_views_[i].Reset();
                capture_slots_[i].Reset();
            }
            target_texture_.Reset();
            encode_d3d_context_.Reset();
            encode_d3d_device_.Reset();
        }

        HRESULT hr = d3d_device_->CreateTexture2D(&tex_desc_, nullptr, target_texture_.GetAddressOf());
        if (FAILED(hr)) {
            std::printf("[Stream %u] CreateTexture2D failed: 0x%08X\n", info_.stream_id, hr);
            return false;
        }
        for (size_t i = 0; i < kCaptureSlotCount; ++i) {
            if (FAILED(d3d_device_->CreateTexture2D(&tex_desc_, nullptr, capture_slots_[i].GetAddressOf()))) {
                capture_slots_[i].Reset();
            }
        }
        return true;
    }

    // Resolves the exact D3D11 target texture format for DXGI Desktop Duplication.
    // IDXGIOutput5::DuplicateOutput1 with {B8G8R8A8_UNORM} and IDXGIOutput1::DuplicateOutput
    // ALWAYS produce B8G8R8A8_UNORM frames in AcquireNextFrame even if dupl_desc.ModeDesc.Format
    // reports R16G16B16A16_FLOAT on an HDR-capable virtual display (e.g. MttVDD 26.12.3).
    // Matching target_texture_ to FP16 when AcquireNextFrame delivers BGRA8 causes CopyResource
    // to silently fail (all-black screen).
    static DXGI_FORMAT ResolveDxgiTargetFormat(bool requested_fp16_dupl1, DXGI_FORMAT dupl_mode_format) {
        return omni::common::ResolveDxgiCaptureFormat(requested_fp16_dupl1, dupl_mode_format);
    }

    bool InitDxgiDuplication() {
        duplication_.Reset();

        ComPtr<IDXGIDevice> dxgi_device;
        if (FAILED(d3d_device_.As(&dxgi_device))) return false;

        ComPtr<IDXGIAdapter> adapter;
        if (FAILED(dxgi_device->GetAdapter(adapter.GetAddressOf()))) return false;

        // Locate the exact IDXGIOutput matching info_.device_name (e.g. \\.\DISPLAY1 vs \\.\DISPLAY2)
        // so Stream 1 on a secondary/virtual display NEVER accidentally duplicates Output 0 (Stream 0)!
        ComPtr<IDXGIOutput> output;
        ComPtr<IDXGIOutput> candidate;
        for (UINT idx = 0; adapter->EnumOutputs(idx, candidate.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++idx) {
            DXGI_OUTPUT_DESC out_desc = {};
            if (SUCCEEDED(candidate->GetDesc(&out_desc)) && out_desc.AttachedToDesktop) {
                if (!info_.device_name.empty()) {
                    if (_wcsicmp(out_desc.DeviceName, info_.device_name.c_str()) == 0) {
                        output = candidate;
                        info_.desktop_coords = out_desc.DesktopCoordinates;
                        info_.hmonitor = out_desc.Monitor;
                        break;
                    }
                } else if (idx == info_.output_index) {
                    output = candidate;
                    break;
                }
            }
        }
        if (!output) return false;

        // Query HDR10 Advanced Color state via IDXGIOutput6
        bool output_is_hdr = false;
        ComPtr<IDXGIOutput6> output6;
        if (SUCCEEDED(output.As(&output6))) {
            DXGI_OUTPUT_DESC1 desc1 = {};
            if (SUCCEEDED(output6->GetDesc1(&desc1))) {
                output_is_hdr = (desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
            }
        }

        HRESULT hr = E_FAIL;
        bool requested_fp16_dupl1 = false;

        // Try IDXGIOutput5::DuplicateOutput1 first (request FP16 ONLY when output is actively in HDR10)
        ComPtr<IDXGIOutput5> output5;
        if (SUCCEEDED(output.As(&output5))) {
            if (output_is_hdr) {
                const DXGI_FORMAT hdr_formats[] = { DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_B8G8R8A8_UNORM };
                hr = output5->DuplicateOutput1(
                    d3d_device_.Get(), 0, ARRAYSIZE(hdr_formats), hdr_formats, duplication_.GetAddressOf());
                if (SUCCEEDED(hr)) {
                    requested_fp16_dupl1 = true;
                }
            } else {
                const DXGI_FORMAT sdr_formats[] = { DXGI_FORMAT_B8G8R8A8_UNORM };
                hr = output5->DuplicateOutput1(
                    d3d_device_.Get(), 0, ARRAYSIZE(sdr_formats), sdr_formats, duplication_.GetAddressOf());
            }
        }

        // Fallback to IDXGIOutput1::DuplicateOutput (always delivers B8G8R8A8_UNORM)
        if (FAILED(hr)) {
            requested_fp16_dupl1 = false;
            ComPtr<IDXGIOutput1> output1;
            if (SUCCEEDED(output.As(&output1))) {
                hr = output1->DuplicateOutput(d3d_device_.Get(), duplication_.GetAddressOf());
            }
        }

        if (FAILED(hr)) {
            return false;
        }

        DXGI_OUTDUPL_DESC dupl_desc = {};
        duplication_->GetDesc(&dupl_desc);

        DXGI_FORMAT target_fmt = ResolveDxgiTargetFormat(requested_fp16_dupl1, dupl_desc.ModeDesc.Format);
        bool now_hdr = (target_fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) && output_is_hdr;
        bool prev_hdr = is_hdr_active_.exchange(now_hdr, std::memory_order_release);
        dupl_rotation_ = dupl_desc.Rotation;

        if (dupl_desc.ModeDesc.RefreshRate.Denominator > 0) {
            uint32_t hz = dupl_desc.ModeDesc.RefreshRate.Numerator / dupl_desc.ModeDesc.RefreshRate.Denominator;
            info_.refresh_hz = std::clamp<uint32_t>(hz, 60, 240);
        }

        uint32_t desk_w = (info_.desktop_coords.right > info_.desktop_coords.left)
            ? static_cast<uint32_t>(info_.desktop_coords.right - info_.desktop_coords.left) : 0u;
        uint32_t desk_h = (info_.desktop_coords.bottom > info_.desktop_coords.top)
            ? static_cast<uint32_t>(info_.desktop_coords.bottom - info_.desktop_coords.top) : 0u;
        auto rot_plan = omni::common::ComputeDxgiRotationPlan(
            dupl_desc.ModeDesc.Width, dupl_desc.ModeDesc.Height,
            desk_w, desk_h, static_cast<uint32_t>(dupl_desc.Rotation));
        UINT target_w = rot_plan.upright_w;
        UINT target_h = rot_plan.upright_h;

        bool res_changed = false;
        UINT prev_w = tex_desc_.Width;
        UINT prev_h = tex_desc_.Height;
        DXGI_FORMAT prev_fmt = tex_desc_.Format;
        if (tex_desc_.Width != target_w ||
            tex_desc_.Height != target_h ||
            tex_desc_.Format != target_fmt ||
            !target_texture_) {
            std::lock_guard<std::mutex> exec_lk(dispatch_exec_mutex_);
            {
                std::lock_guard<std::mutex> slk(encode_slot_mutex_);
                pending_encode_.valid = false;
                active_encode_slot_ = -1;
            }
            {
                std::lock_guard<std::mutex> ctx_lk(ctx_mutex_);
                if (!AllocateTargetTexture(target_w, target_h, target_fmt)) {
                    return false;
                }
                if (prev_w > 0 && prev_h > 0 &&
                    (prev_w != target_w || prev_h != target_h ||
                     prev_fmt != target_fmt || prev_hdr != now_hdr)) {
                    res_changed = true;
                    FreeGdiResources();
                }
            }
            if (res_changed) {
                OMNI_LOG_CAP(LOG_LEVEL_INFO, "[Stream %u] DXGI display resolution changed from %ux%u to %ux%u (rot=%u, gpu_unrot=%d). Adapting encoder...",
                              info_.stream_id, prev_w, prev_h, tex_desc_.Width, tex_desc_.Height,
                              static_cast<unsigned>(dupl_desc.Rotation), rot_plan.needs_gpu_unrotate ? 1 : 0);
                if (res_change_callback_) {
                    res_change_callback_(info_.stream_id, tex_desc_.Width, tex_desc_.Height);
                }
            }
        }

        std::lock_guard<std::mutex> lock(console_mutex_);
        std::printf("[Stream %u] Initialized DXGI Duplication (%ux%u @ %u Hz, rot=%u) -> GPU Texture %p\n",
                    info_.stream_id,
                    tex_desc_.Width,
                    tex_desc_.Height,
                    info_.refresh_hz,
                    static_cast<unsigned>(dupl_desc.Rotation),
                    static_cast<void*>(target_texture_.Get()));
        return true;
    }

    bool QueryOutputHdrAndRefresh(bool& out_is_hdr) {
        out_is_hdr = false;
        if (!info_.device_name.empty()) {
            DEVMODEW dm = {};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsW(info_.device_name.c_str(), ENUM_CURRENT_SETTINGS, &dm) &&
                dm.dmDisplayFrequency >= 30 && dm.dmDisplayFrequency <= 360) {
                info_.refresh_hz = std::clamp<uint32_t>(dm.dmDisplayFrequency, 60u, 240u);
            } else {
                info_.refresh_hz = 60u;
            }
        } else {
            info_.refresh_hz = 60u;
        }

        ComPtr<IDXGIDevice> dxgi_device;
        if (!d3d_device_ || FAILED(d3d_device_.As(&dxgi_device)) || !dxgi_device) return false;
        ComPtr<IDXGIAdapter> adapter;
        if (FAILED(dxgi_device->GetAdapter(adapter.GetAddressOf())) || !adapter) return false;

        ComPtr<IDXGIOutput> candidate;
        for (UINT idx = 0; adapter->EnumOutputs(idx, candidate.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++idx) {
            DXGI_OUTPUT_DESC out_desc = {};
            if (SUCCEEDED(candidate->GetDesc(&out_desc)) && out_desc.AttachedToDesktop) {
                bool match = !info_.device_name.empty()
                    ? (_wcsicmp(out_desc.DeviceName, info_.device_name.c_str()) == 0)
                    : (idx == info_.output_index);
                if (match) {
                    info_.desktop_coords = out_desc.DesktopCoordinates;
                    info_.hmonitor = out_desc.Monitor;
                    ComPtr<IDXGIOutput6> output6;
                    if (SUCCEEDED(candidate.As(&output6)) && output6) {
                        DXGI_OUTPUT_DESC1 desc1 = {};
                        if (SUCCEEDED(output6->GetDesc1(&desc1))) {
                            out_is_hdr = (desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
                        }
                    }
                    return true;
                }
            }
        }
        return false;
    }

    struct ScopedActiveUserImpersonation {
        HANDLE token = nullptr;
        bool active = false;
        DWORD session_id = 0;
        DWORD last_err = 0;

        bool Engage() {
            if (active) return true;
            if (!ProcessIdToSessionId(GetCurrentProcessId(), &session_id)) {
                session_id = WTSGetActiveConsoleSessionId();
            }
            if (session_id == 0xFFFFFFFF) {
                last_err = ERROR_NO_SUCH_LOGON_SESSION;
                return false;
            }
            if (!WTSQueryUserToken(session_id, &token) || !token) {
                last_err = GetLastError();
                token = nullptr;
                return false;
            }
            if (!ImpersonateLoggedOnUser(token)) {
                last_err = GetLastError();
                CloseHandle(token);
                token = nullptr;
                return false;
            }
            active = true;
            return true;
        }

        ~ScopedActiveUserImpersonation() {
            if (active) {
                RevertToSelf();
                active = false;
            }
            if (token) {
                CloseHandle(token);
                token = nullptr;
            }
        }
    };

    bool InitWgcCapture() {
        bool output_is_hdr = false;
        bool found_dxgi_out = QueryOutputHdrAndRefresh(output_is_hdr);
        if (!info_.hmonitor) {
            OMNI_LOG_CAP(LOG_LEVEL_WARN,
                          "[Stream %u] WGC init failed: info_.hmonitor is NULL (found_dxgi_out=%d, dev='%ls')",
                          info_.stream_id, found_dxgi_out ? 1 : 0, info_.device_name.c_str());
            return false;
        }
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
        } catch (...) {
            // Apartment already initialized on this thread
        }

        ScopedActiveUserImpersonation user_imp;
        try {
            auto interop_factory = winrt::get_activation_factory<
                winrt::Windows::Graphics::Capture::GraphicsCaptureItem,
                IGraphicsCaptureItemInterop>();

            winrt::Windows::Graphics::Capture::GraphicsCaptureItem item{ nullptr };
            HRESULT hr = interop_factory->CreateForMonitor(
                info_.hmonitor,
                winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
                winrt::put_abi(item));

            if (FAILED(hr) || !item) {
                HRESULT first_hr = hr;
                if (user_imp.Engage()) {
                    hr = interop_factory->CreateForMonitor(
                        info_.hmonitor,
                        winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
                        winrt::put_abi(item));
                    if (SUCCEEDED(hr) && item) {
                        OMNI_LOG_CAP(LOG_LEVEL_INFO,
                                      "[Stream %u] WGC CreateForMonitor succeeded via active session user impersonation (sid=%lu, direct_hr=0x%08X)",
                                      info_.stream_id, static_cast<unsigned long>(user_imp.session_id),
                                      static_cast<uint32_t>(first_hr));
                    } else {
                        OMNI_LOG_CAP(LOG_LEVEL_WARN,
                                      "[Stream %u] WGC CreateForMonitor failed both direct (0x%08X) and impersonated (0x%08X, sid=%lu, hmon=%p)",
                                      info_.stream_id, static_cast<uint32_t>(first_hr), static_cast<uint32_t>(hr),
                                      static_cast<unsigned long>(user_imp.session_id), static_cast<void*>(info_.hmonitor));
                        return false;
                    }
                } else {
                    OMNI_LOG_CAP(LOG_LEVEL_WARN,
                                  "[Stream %u] WGC CreateForMonitor failed: hr=0x%08X (impersonate_err=%lu, sid=%lu, hmon=%p)",
                                  info_.stream_id, static_cast<uint32_t>(first_hr),
                                  static_cast<unsigned long>(user_imp.last_err),
                                  static_cast<unsigned long>(user_imp.session_id),
                                  static_cast<void*>(info_.hmonitor));
                    std::printf("[Stream %u] WGC CreateForMonitor failed: 0x%08X\n", info_.stream_id, first_hr);
                    return false;
                }
            }

            auto size = item.Size();
            DXGI_FORMAT target_fmt = output_is_hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
            wgc_pixel_format_ = output_is_hdr
                ? winrt::Windows::Graphics::DirectX::DirectXPixelFormat::R16G16B16A16Float
                : winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized;
            is_hdr_active_.store(output_is_hdr, std::memory_order_release);

            if (!AllocateTargetTexture(static_cast<UINT>(size.Width), static_cast<UINT>(size.Height), target_fmt)) {
                OMNI_LOG_CAP(LOG_LEVEL_WARN, "[Stream %u] WGC AllocateTargetTexture(%dx%d, fmt=%u) failed",
                              info_.stream_id, size.Width, size.Height, static_cast<unsigned>(target_fmt));
                return false;
            }

            ComPtr<IDXGIDevice> dxgi_device;
            hr = d3d_device_.As(&dxgi_device);
            if (FAILED(hr)) {
                OMNI_LOG_CAP(LOG_LEVEL_WARN, "[Stream %u] WGC d3d_device_.As(IDXGIDevice) failed: 0x%08X",
                              info_.stream_id, static_cast<uint32_t>(hr));
                return false;
            }

            winrt::com_ptr<::IInspectable> inspectable_device;
            hr = CreateDirect3D11DeviceFromDXGIDevice(dxgi_device.Get(), inspectable_device.put());
            if (FAILED(hr)) {
                OMNI_LOG_CAP(LOG_LEVEL_WARN, "[Stream %u] WGC CreateDirect3D11DeviceFromDXGIDevice failed: 0x%08X",
                              info_.stream_id, static_cast<uint32_t>(hr));
                return false;
            }

            auto winrt_d3d_device = inspectable_device.as<
                winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();

            wgc_item_ = item;
            wgc_winrt_device_ = winrt_d3d_device;
            wgc_pool_w_ = static_cast<UINT>(size.Width);
            wgc_pool_h_ = static_cast<UINT>(size.Height);
            wgc_frame_pool_ = winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
                winrt_d3d_device,
                wgc_pixel_format_,
                3,
                size);

            wgc_session_ = wgc_frame_pool_.CreateCaptureSession(wgc_item_);
            try {
                // Keep Host mouse cursor out of the captured video plane so it never trails the local Client cursor
                wgc_session_.IsCursorCaptureEnabled(false);
            } catch (...) {}
            try {
                // Disable yellow Win11 WGC capture border cleanly when supported
                wgc_session_.IsBorderRequired(false);
            } catch (...) {}

            wgc_frame_arrived_revoker_ = wgc_frame_pool_.FrameArrived(
                winrt::auto_revoke,
                [this](auto&& sender, auto&&) {
                    auto frame = sender.TryGetNextFrame();
                    if (!frame) return;
                    // Drain any stacked older buffers so latency stays strictly 1 frame
                    while (auto newer = sender.TryGetNextFrame()) {
                        frame = std::move(newer);
                    }
                    if (!IsClientActive() || !IsDisplayAwake()) return;

                    auto surface = frame.Surface();
                    auto access = surface.as<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                    ComPtr<ID3D11Texture2D> acquired_tex;
                    if (SUCCEEDED(access->GetInterface(__uuidof(ID3D11Texture2D),
                                                       reinterpret_cast<void**>(acquired_tex.GetAddressOf())))) {
                        D3D11_TEXTURE2D_DESC src_desc = {};
                        acquired_tex->GetDesc(&src_desc);

                        UINT prev_w = tex_desc_.Width;
                        UINT prev_h = tex_desc_.Height;
                        DXGI_FORMAT prev_fmt = tex_desc_.Format;
                        bool res_changed = false;
                        if (src_desc.Width >= 640 && src_desc.Height >= 480 &&
                            (src_desc.Width != prev_w || src_desc.Height != prev_h || src_desc.Format != prev_fmt)) {
                            std::lock_guard<std::mutex> exec_lk(dispatch_exec_mutex_);
                            {
                                std::lock_guard<std::mutex> slk(encode_slot_mutex_);
                                pending_encode_.valid = false;
                                active_encode_slot_ = -1;
                            }
                            {
                                std::lock_guard<std::mutex> ctx_lk(ctx_mutex_);
                                if (src_desc.Width != tex_desc_.Width ||
                                    src_desc.Height != tex_desc_.Height ||
                                    src_desc.Format != tex_desc_.Format) {
                                    DXGI_FORMAT new_fmt = (src_desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT)
                                        ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
                                    if (AllocateTargetTexture(src_desc.Width, src_desc.Height, new_fmt)) {
                                        is_hdr_active_.store(new_fmt == DXGI_FORMAT_R16G16B16A16_FLOAT, std::memory_order_release);
                                        FreeGdiResources();
                                        res_changed = true;
                                    }
                                }
                            }
                            if (res_changed) {
                                RefreshDesktopCoords();
                                OMNI_LOG_CAP(LOG_LEVEL_INFO, "[Stream %u] WGC resolution changed from %ux%u to %ux%u. Adapting encoder...",
                                              info_.stream_id, prev_w, prev_h, src_desc.Width, src_desc.Height);
                                try {
                                    if (wgc_frame_pool_ && wgc_winrt_device_ &&
                                        (src_desc.Width != wgc_pool_w_ || src_desc.Height != wgc_pool_h_)) {
                                        winrt::Windows::Graphics::SizeInt32 new_sz{
                                            static_cast<int32_t>(src_desc.Width),
                                            static_cast<int32_t>(src_desc.Height)
                                        };
                                        wgc_frame_pool_.Recreate(
                                            wgc_winrt_device_,
                                            wgc_pixel_format_,
                                            3,
                                            new_sz);
                                        wgc_pool_w_ = src_desc.Width;
                                        wgc_pool_h_ = src_desc.Height;
                                    }
                                } catch (...) {}
                                if (res_change_callback_) {
                                    res_change_callback_(info_.stream_id, src_desc.Width, src_desc.Height);
                                }
                            }
                        }

                        int64_t sys_qpc = frame.SystemRelativeTime().count(); // 100ns units
                        last_wgc_event_us_.store(QpcClock::NowMicroseconds(), std::memory_order_relaxed);
                        if (src_desc.Width == tex_desc_.Width && src_desc.Height == tex_desc_.Height) {
                            int64_t copy_t0 = QpcClock::NowMicroseconds();
                            int slot_idx = AcquireFreeCaptureSlot();
                            bool copied = false;
                            {
                                std::lock_guard<std::mutex> ctx_lk(ctx_mutex_);
                                ID3D11Texture2D* dst_tex = (slot_idx >= 0 && capture_slots_[slot_idx])
                                    ? capture_slots_[slot_idx].Get()
                                    : (cross_device_slots_ready_ ? nullptr : target_texture_.Get());
                                if (dst_tex) {
                                    d3d_context_->CopyResource(dst_tex, acquired_tex.Get());
                                    if (cross_device_slots_ready_) d3d_context_->Flush();
                                    copied = true;
                                }
                            }
                            uint64_t copy_us = static_cast<uint64_t>(std::max<int64_t>(0, QpcClock::NowMicroseconds() - copy_t0));
                            if (copied) {
                                DispatchCopiedGpuTexture(
                                    sys_qpc, 0, (slot_idx >= 0 && capture_slots_[slot_idx]) ? slot_idx : -1, copy_us);
                            }
                        }
                    }
                });

            wgc_session_.StartCapture();

            std::lock_guard<std::mutex> lock(console_mutex_);
            std::printf("[Stream %u] Initialized Zero-Copy WGC (%ux%u @ %u Hz) -> GPU Texture %p\n",
                        info_.stream_id,
                        tex_desc_.Width,
                        tex_desc_.Height,
                        info_.refresh_hz,
                        static_cast<void*>(target_texture_.Get()));
            return true;
        } catch (const winrt::hresult_error& ex) {
            OMNI_LOG_CAP(LOG_LEVEL_WARN, "[Stream %u] WGC Exception: 0x%08X",
                          info_.stream_id, static_cast<uint32_t>(ex.code()));
            std::printf("[Stream %u] WGC Exception: 0x%08X\n", info_.stream_id, static_cast<uint32_t>(ex.code()));
            return false;
        }
    }

    bool InitGdiFallback() {
        UINT w = static_cast<UINT>(std::max<LONG>(640, info_.desktop_coords.right - info_.desktop_coords.left));
        UINT h = static_cast<UINT>(std::max<LONG>(480, info_.desktop_coords.bottom - info_.desktop_coords.top));
        if (!AllocateTargetTexture(w, h)) return false;

        std::lock_guard<std::mutex> lock(console_mutex_);
        std::printf("[Stream %u] Initialized VM-Compatible Desktop Capturer (%ux%u)\n",
                    info_.stream_id, w, h);
        return true;
    }

    void FreeGdiResources() {
        if (gdi_hbm_) {
            if (gdi_hdc_mem_ && gdi_old_obj_) {
                SelectObject(gdi_hdc_mem_, gdi_old_obj_);
                gdi_old_obj_ = nullptr;
            }
            DeleteObject(gdi_hbm_);
            gdi_hbm_ = nullptr;
            gdi_dib_pixels_ = nullptr;
        }
        if (gdi_hdc_mem_) {
            DeleteDC(gdi_hdc_mem_);
            gdi_hdc_mem_ = nullptr;
        }
        gdi_w_ = 0;
        gdi_h_ = 0;
    }

    void RefreshDesktopCoords() {
        if (!info_.device_name.empty() && info_.device_name.find(L"DISPLAY_VIRTUAL_") == std::wstring::npos) {
            DEVMODEW dm = {};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsW(info_.device_name.c_str(), ENUM_CURRENT_SETTINGS, &dm) &&
                dm.dmPelsWidth >= 640 && dm.dmPelsHeight >= 480) {
                info_.desktop_coords.left   = dm.dmPosition.x;
                info_.desktop_coords.top    = dm.dmPosition.y;
                info_.desktop_coords.right  = dm.dmPosition.x + static_cast<LONG>(dm.dmPelsWidth);
                info_.desktop_coords.bottom = dm.dmPosition.y + static_cast<LONG>(dm.dmPelsHeight);
            }
        }
    }

    static void SleepUntilQpcUs(int64_t target_us) {
        int64_t remain_us = target_us - QpcClock::NowMicroseconds();
        if (remain_us >= 2000) {
            std::this_thread::sleep_for(std::chrono::milliseconds((remain_us - 500) / 1000));
        }
    }

    static uint64_t ComputeSparseDibHash(const uint8_t* pixels, uint32_t w, uint32_t h) {
        if (!pixels || w < 16 || h < 16) return 0;
        const size_t total_qwords = (static_cast<size_t>(w) * h) / 2; // 2 BGRA pixels per uint64_t
        if (total_qwords == 0) return 0;
        const uint64_t* qwords = reinterpret_cast<const uint64_t*>(pixels);
        // Sample 4096 pixel pairs (~32 KB across L1 cache, <0.01ms) so small UI hovers & minimize frames never miss
        const size_t step = std::max<size_t>(1, total_qwords / 4096);
        uint64_t hash = 0x9E3779B97F4A7C15ULL;
        for (size_t i = 0; i < total_qwords; i += step) {
            hash ^= qwords[i] + 0x9E3779B97F4A7C15ULL + (hash << 6) + (hash >> 2);
        }
        // Include corners & bottom band edge
        hash ^= qwords[total_qwords - 1] * 0xBF58476D1CE4E5B9ULL;
        return hash;
    }

    bool CaptureDesktopViaGdiToTexture(bool* out_content_changed = nullptr,
                                       bool draw_cursor = true,
                                       bool force_upload = false) {
        if (d3d_device_ && FAILED(d3d_device_->GetDeviceRemovedReason())) {
            RecreateD3D11DeviceAndNotify();
        }
        UINT w = tex_desc_.Width;
        UINT h = tex_desc_.Height;
        if (w == 0 || h == 0) return false;

        // Throttled input desktop check: Only attach once every 2 seconds to avoid desktop lock contention & lag
        static thread_local uint64_t last_gdi_desktop_switch_us = 0;
        uint64_t now_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());
        if (now_us - last_gdi_desktop_switch_us >= 2'000'000) {
            SwitchThreadToInputDesktop();
            last_gdi_desktop_switch_us = now_us;
        }

        // Refresh display position & resolution at most every 250ms (instead of every frame)
        // so VM resize or mode changes still adapt quickly without GDI registry syscall overhead.
        if (!info_.device_name.empty() &&
            info_.device_name.find(L"DISPLAY_VIRTUAL_") == std::wstring::npos &&
            (now_us - last_mode_check_us_ >= 250'000)) {
            last_mode_check_us_ = now_us;
            DEVMODEW dm = {};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsW(info_.device_name.c_str(), ENUM_CURRENT_SETTINGS, &dm) &&
                dm.dmPelsWidth >= 640 && dm.dmPelsHeight >= 480) {
                bool pos_changed = false;
                {
                    std::lock_guard<std::mutex> lock(coords_mutex_);
                    pos_changed = (dm.dmPosition.x != info_.desktop_coords.left ||
                                   dm.dmPosition.y != info_.desktop_coords.top);
                    info_.desktop_coords.left   = dm.dmPosition.x;
                    info_.desktop_coords.top    = dm.dmPosition.y;
                    info_.desktop_coords.right  = dm.dmPosition.x + static_cast<LONG>(dm.dmPelsWidth);
                    info_.desktop_coords.bottom = dm.dmPosition.y + static_cast<LONG>(dm.dmPelsHeight);
                }

                if (dm.dmPelsWidth != tex_desc_.Width || dm.dmPelsHeight != tex_desc_.Height) {
                    OMNI_LOG_INFO("[Stream %u] Host display resolution changed from %ux%u to %ux%u. Re-allocating capture & encoder...",
                                   info_.stream_id, tex_desc_.Width, tex_desc_.Height, dm.dmPelsWidth, dm.dmPelsHeight);
                    {
                        std::lock_guard<std::mutex> lock(console_mutex_);
                        std::printf("[Stream %u] Host display resolution changed from %ux%u to %ux%u. Re-allocating capture & encoder buffers...\n",
                                    info_.stream_id, tex_desc_.Width, tex_desc_.Height, dm.dmPelsWidth, dm.dmPelsHeight);
                    }
                    {
                        std::lock_guard<std::mutex> ctx_lk(ctx_mutex_);
                        AllocateTargetTexture(dm.dmPelsWidth, dm.dmPelsHeight);
                        FreeGdiResources();
                        w = tex_desc_.Width;
                        h = tex_desc_.Height;
                    }
                    if (use_wgc_ && wgc_frame_pool_ && wgc_winrt_device_ &&
                        (w != wgc_pool_w_ || h != wgc_pool_h_)) {
                        try {
                            winrt::Windows::Graphics::SizeInt32 new_sz{
                                static_cast<int32_t>(w),
                                static_cast<int32_t>(h)
                            };
                            wgc_frame_pool_.Recreate(
                                wgc_winrt_device_,
                                winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                                2,
                                new_sz);
                            wgc_pool_w_ = w;
                            wgc_pool_h_ = h;
                        } catch (...) {}
                    }
                    if (res_change_callback_) {
                        res_change_callback_(info_.stream_id, dm.dmPelsWidth, dm.dmPelsHeight);
                    }
                    last_dib_hash_ = 0;
                } else if (pos_changed && pos_change_callback_) {
                    pos_change_callback_();
                }
            }
        }

        RECT cur_coords = GetDesktopCoords();
        int src_x = static_cast<int>(cur_coords.left);
        int src_y = static_cast<int>(cur_coords.top);
        if (info_.stream_id > 0 && src_x == 0 && src_y == 0) {
            src_x = static_cast<int>(info_.stream_id * w);
        }

        static thread_local uint64_t last_gdi_err_log_us = 0;
        HDC hdc_screen = GetDC(nullptr);
        if (!hdc_screen) {
            if (now_us - last_gdi_err_log_us >= 5'000'000) {
                last_gdi_err_log_us = now_us;
                OMNI_LOG_CAP(LOG_LEVEL_WARN, "[Stream %u] GetDC(nullptr) failed (err=%lu)", info_.stream_id, GetLastError());
            }
            SwitchThreadToInputDesktop();
            last_gdi_desktop_switch_us = now_us;
            if (out_content_changed) *out_content_changed = true;
            return false;
        }

        if (!gdi_hdc_mem_ || !gdi_hbm_ || gdi_w_ != w || gdi_h_ != h) {
            FreeGdiResources();
            gdi_hdc_mem_ = CreateCompatibleDC(hdc_screen);
            BITMAPINFO bmi = {};
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = static_cast<LONG>(w);
            bmi.bmiHeader.biHeight = -static_cast<LONG>(h); // Top-down DIB
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;

            gdi_hbm_ = CreateDIBSection(hdc_screen, &bmi, DIB_RGB_COLORS, &gdi_dib_pixels_, nullptr, 0);
            if (gdi_hdc_mem_ && gdi_hbm_) {
                gdi_old_obj_ = SelectObject(gdi_hdc_mem_, gdi_hbm_);
                gdi_w_ = w;
                gdi_h_ = h;
                last_dib_hash_ = 0;
            }
        }

        bool content_changed = false;
        if (gdi_hdc_mem_ && gdi_dib_pixels_) {
            // Use pure SRCCOPY (without CAPTUREBLT) to prevent DWM composition invalidation and screen flickering!
            BOOL blt_ok = BitBlt(gdi_hdc_mem_, 0, 0, static_cast<int>(w), static_cast<int>(h),
                                 hdc_screen, src_x, src_y, SRCCOPY);
            if (!blt_ok) {
                if (now_us - last_gdi_err_log_us >= 5'000'000) {
                    last_gdi_err_log_us = now_us;
                    OMNI_LOG_CAP(LOG_LEVEL_WARN, "[Stream %u] BitBlt failed (err=%lu, src=%d,%d %ux%u) - switching input desktop & retrying",
                                  info_.stream_id, GetLastError(), src_x, src_y, w, h);
                }
                // Desktop switched (Winlogon/UAC/Lock): release stale desktop DC, re-attach input desktop, and retry once
                ReleaseDC(nullptr, hdc_screen);
                hdc_screen = nullptr;
                SwitchThreadToInputDesktop();
                last_gdi_desktop_switch_us = now_us;
                hdc_screen = GetDC(nullptr);
                if (hdc_screen) {
                    blt_ok = BitBlt(gdi_hdc_mem_, 0, 0, static_cast<int>(w), static_cast<int>(h),
                                    hdc_screen, src_x, src_y, SRCCOPY);
                }
            }

            if (!blt_ok) {
                if (hdc_screen) ReleaseDC(nullptr, hdc_screen);
                if (out_content_changed) *out_content_changed = false;
                return false;
            }

            uint64_t cursor_sig = 0;
            // Draw the live Host Mouse Cursor directly onto the captured frame only when requested
            // (skipped for DXGI_DD post-animation settle refreshes so HardwareCursor never gets baked in).
            if (draw_cursor) {
                CURSORINFO ci = { sizeof(ci) };
                if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING)) {
                    int cur_x = ci.ptScreenPos.x - src_x;
                    int cur_y = ci.ptScreenPos.y - src_y;
                    if (cur_x >= 0 && cur_x < static_cast<int>(w) &&
                        cur_y >= 0 && cur_y < static_cast<int>(h)) {
                        cursor_sig = (static_cast<uint64_t>(static_cast<uint32_t>(cur_x)) << 32) ^
                                     static_cast<uint64_t>(static_cast<uint32_t>(cur_y)) ^
                                     reinterpret_cast<uintptr_t>(ci.hCursor);
                        ICONINFO ii = {};
                        if (GetIconInfo(ci.hCursor, &ii)) {
                            DrawIconEx(gdi_hdc_mem_,
                                       cur_x - static_cast<int>(ii.xHotspot),
                                       cur_y - static_cast<int>(ii.yHotspot),
                                       ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL | DI_DEFAULTSIZE);
                            if (ii.hbmMask) DeleteObject(ii.hbmMask);
                            if (ii.hbmColor) DeleteObject(ii.hbmColor);
                        }
                    }
                }
            }

            // Ensure all GDI BitBlt/DrawIconEx writes to gdi_dib_pixels_ are flushed before hashing/uploading
            GdiFlush();

            uint64_t cur_hash = ComputeSparseDibHash(static_cast<const uint8_t*>(gdi_dib_pixels_), w, h);
            content_changed = (force_upload || last_dib_hash_ == 0 || cur_hash != last_dib_hash_ || cursor_sig != last_cursor_sig_);
            if (content_changed) {
                last_dib_hash_ = cur_hash;
                last_cursor_sig_ = cursor_sig;
                std::lock_guard<std::mutex> exec_lk(dispatch_exec_mutex_);
                std::lock_guard<std::mutex> clk(*GetContextMutex());
                if (target_texture_ && tex_desc_.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
                    GetContext()->UpdateSubresource(target_texture_.Get(), 0, nullptr, gdi_dib_pixels_, w * 4, 0);
                    GetContext()->Flush();
                }
            }
        }

        if (hdc_screen) ReleaseDC(nullptr, hdc_screen);
        if (out_content_changed) *out_content_changed = content_changed;
        return true;
    }

    void RunGdiLoop(std::atomic<bool>& running_flag) {
        last_capture_us_ = QpcClock::NowMicroseconds();
        last_dirty_us_ = last_capture_us_;
        const int64_t frame_interval_us = 1'000'000 / std::clamp<int64_t>(info_.refresh_hz, 60, 120);
        int64_t next_tick_us = QpcClock::NowMicroseconds() + frame_interval_us;

        while (running_flag.load(std::memory_order_relaxed)) {
            if (!IsClientActive() || !IsDisplayAwake()) {
                std::this_thread::sleep_for(50ms);
                next_tick_us = QpcClock::NowMicroseconds() + frame_interval_us;
                continue;
            }
            int64_t start_us = QpcClock::NowMicroseconds();
            bool content_changed = true;
            CaptureDesktopViaGdiToTexture(&content_changed);
            if (content_changed) {
                RecordDirtyTimestamp(start_us);
            }

            bool is_first = (frame_counter_.load(std::memory_order_relaxed) == 0);
            int64_t activity_age_us = omni::common::ComputeBurstAwareActivityAgeUs(
                start_us, last_dirty_us_, last_burst_dirty_us_, GetLatestInputUs());
            int64_t dirty_age_us = omni::common::ComputeBurstAwareDirtyAgeUs(start_us, last_dirty_us_, last_burst_dirty_us_);
            int64_t idle_floor_us = omni::common::ComputeRefreshAwareIdleFloorIntervalUs(
                activity_age_us, dirty_age_us, info_.refresh_hz);
            bool in_active_window = content_changed || is_first;
            bool forced_idr = force_idr_wake_.exchange(false, std::memory_order_acq_rel);
            bool due_for_idle_heartbeat = ((start_us - last_capture_us_) >= idle_floor_us) || forced_idr;

            if (in_active_window || due_for_idle_heartbeat) {
                last_capture_us_ = start_us;
                uint64_t count = ++frame_counter_;
                EnqueueEncodeFrame(-1, tex_desc_.Width, tex_desc_.Height, count,
                                   static_cast<uint64_t>(start_us), !in_active_window && !forced_idr);
                perf_cap_frames_.fetch_add(1, std::memory_order_relaxed);
                if (content_changed || is_first) perf_dirty_frames_.fetch_add(1, std::memory_order_relaxed);
                else perf_idle_frames_.fetch_add(1, std::memory_order_relaxed);
                uint64_t cap_us = static_cast<uint64_t>(std::max<int64_t>(0, QpcClock::NowMicroseconds() - start_us));
                perf_cap_us_.fetch_add(cap_us, std::memory_order_relaxed);
            }

            // Precision QPC pacing eliminates 15.6ms/integer-ms drift during minimize & window animations
            SleepUntilQpcUs(next_tick_us);
            int64_t after_us = QpcClock::NowMicroseconds();
            next_tick_us += frame_interval_us;
            if (next_tick_us <= after_us) {
                next_tick_us = after_us + frame_interval_us;
            }
        }
    }

    void StopWgc() {
        try {
            wgc_frame_arrived_revoker_.revoke();
            if (wgc_session_) {
                wgc_session_.Close();
                wgc_session_ = nullptr;
            }
            if (wgc_frame_pool_) {
                wgc_frame_pool_.Close();
                wgc_frame_pool_ = nullptr;
            }
            wgc_winrt_device_ = nullptr;
            wgc_item_ = nullptr;
            last_wgc_event_us_.store(0, std::memory_order_relaxed);
        } catch (...) {}
    }

    void DispatchCopiedGpuTexture(int64_t present_qpc, uint32_t dirty_bytes, int slot_idx = -1,
                                  uint64_t copy_us = 0, uint32_t timeouts_since_dirty = 0,
                                  uint32_t mouse_only_since_dirty = 0) {
        int64_t now_us = QpcClock::NowMicroseconds();
        double loop_delta_ms = 0.0;
        double dwm_delta_ms = 0.0;
        double dirty_gap_ms = 0.0;
        double prev_gap_ms = 0.0;
        bool log_cap_stall = false;
        {
            std::lock_guard<std::mutex> tlk(capture_timing_mutex_);
            loop_delta_ms = static_cast<double>(now_us - last_capture_us_) / 1000.0;
            if (last_dirty_us_ > 0 && now_us > last_dirty_us_) {
                dirty_gap_ms = static_cast<double>(now_us - last_dirty_us_) / 1000.0;
            }
            if (last_present_qpc_ > 0 && present_qpc > last_present_qpc_) {
                if (use_wgc_) {
                    dwm_delta_ms = static_cast<double>(present_qpc - last_present_qpc_) / 10'000.0;
                } else {
                    dwm_delta_ms = QpcClock::TicksToMilliseconds(present_qpc - last_present_qpc_);
                }
            }

            // Detect mid-burst capture stalls across both 60fps UI/drags (prev <= 25ms, gap >= 40ms)
            // and 24-30fps video playback (prev <= 50ms, gap >= 65ms), up to 1500ms so 500ms+ freezes
            // are never silently truncated.
            const bool is_60fps_stall = (prev_dirty_gap_ms_ > 0.1 && prev_dirty_gap_ms_ <= 25.0 &&
                                         dirty_gap_ms >= 40.0 && dirty_gap_ms < 1500.0);
            const bool is_video_stall = (prev_dirty_gap_ms_ > 25.0 && prev_dirty_gap_ms_ <= 50.0 &&
                                         dirty_gap_ms >= 65.0 && dirty_gap_ms < 1500.0);
            if (is_60fps_stall || is_video_stall) {
                perf_cap_stalls_40ms_.fetch_add(1, std::memory_order_relaxed);
                uint64_t gap_us = static_cast<uint64_t>(dirty_gap_ms * 1000.0);
                uint64_t cur_max = perf_cap_max_gap_us_.load(std::memory_order_relaxed);
                while (gap_us > cur_max && !perf_cap_max_gap_us_.compare_exchange_weak(cur_max, gap_us, std::memory_order_relaxed)) {}
                if (dirty_gap_ms >= 55.0 && (now_us - last_stall_log_us_) >= 2'000'000) {
                    last_stall_log_us_ = now_us;
                    prev_gap_ms = prev_dirty_gap_ms_;
                    log_cap_stall = true;
                }
            }
            prev_dirty_gap_ms_ = dirty_gap_ms;

            last_capture_us_ = now_us;
            RecordDirtyTimestamp(now_us);
            last_present_qpc_ = present_qpc;
        }

        if (log_cap_stall) {
            OMNI_LOG_CAP(LOG_LEVEL_INFO,
                          "[Stream %u] [CAP-STALL] gap=%.1fms (prev=%.1fms, backend=%s, copy=%.2fms, dwm_dt=%.1fms, timeouts=%u, mouse_only=%u, enc_busy=%d)",
                          info_.stream_id, dirty_gap_ms, prev_gap_ms, GetBackendName(),
                          static_cast<double>(copy_us) / 1000.0, dwm_delta_ms,
                          timeouts_since_dirty, mouse_only_since_dirty,
                          IsEncodeWorkerBusy() ? 1 : 0);
        }

        uint64_t count = ++frame_counter_;
        EnqueueEncodeFrame(slot_idx, tex_desc_.Width, tex_desc_.Height, count,
                           static_cast<uint64_t>(now_us), false);
        perf_cap_frames_.fetch_add(1, std::memory_order_relaxed);
        perf_dirty_frames_.fetch_add(1, std::memory_order_relaxed);
        uint64_t dispatch_us = static_cast<uint64_t>(std::max<int64_t>(0, QpcClock::NowMicroseconds() - now_us));
        perf_cap_us_.fetch_add(copy_us + dispatch_us, std::memory_order_relaxed);

        if (count <= 5 || count % 600 == 0) {
            std::lock_guard<std::mutex> lock(console_mutex_);
            std::printf(
                "[Stream %u | %ux%u] Frame #%05llu | QPC: %lld us | "
                "Capture Delta: %6.2f ms | DWM Delta: %6.2f ms | DirtyBytes: %u\n",
                info_.stream_id,
                tex_desc_.Width,
                tex_desc_.Height,
                static_cast<unsigned long long>(count),
                static_cast<long long>(now_us),
                loop_delta_ms,
                dwm_delta_ms,
                dirty_bytes);
        }
    }

    bool EmitIdleKeepaliveIfDue(int64_t now_us) {
        if (!IsDisplayAwake() || frame_counter_.load(std::memory_order_relaxed) == 0 || !frame_callback_) return false;
        bool forced_wake = force_idr_wake_.exchange(false, std::memory_order_acq_rel);
        {
            std::lock_guard<std::mutex> tlk(capture_timing_mutex_);
            int64_t dirty_age_us = omni::common::ComputeBurstAwareDirtyAgeUs(now_us, last_dirty_us_, last_burst_dirty_us_);
            int64_t activity_age_us = omni::common::ComputeBurstAwareActivityAgeUs(
                now_us, last_dirty_us_, last_burst_dirty_us_, GetLatestInputUs());
            int64_t floor_us = omni::common::ComputeRefreshAwareIdleFloorIntervalUs(
                activity_age_us, dirty_age_us, info_.refresh_hz);
            if (!forced_wake && (now_us - last_capture_us_ < floor_us)) return false;
            if (!forced_wake && IsEncodeWorkerBusy()) return false;
            last_capture_us_ = now_us;
        }
        uint64_t count = ++frame_counter_;
        EnqueueEncodeFrame(-1, tex_desc_.Width, tex_desc_.Height, count,
                           static_cast<uint64_t>(now_us), !forced_wake);
        perf_cap_frames_.fetch_add(1, std::memory_order_relaxed);
        perf_idle_frames_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    void RunWgcLoop(std::atomic<bool>& running_flag) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        int64_t wgc_start_us = QpcClock::NowMicroseconds();
        {
            std::lock_guard<std::mutex> tlk(capture_timing_mutex_);
            last_capture_us_ = wgc_start_us;
            last_dirty_us_ = wgc_start_us;
        }
        bool was_secure_desktop = false;
        while (running_flag.load(std::memory_order_relaxed)) {
            if (!IsClientActive() || !IsDisplayAwake()) {
                std::this_thread::sleep_for(50ms);
                continue;
            }
            int64_t now_us = QpcClock::NowMicroseconds();
            bool on_default_desktop = IsInputDesktopDefault();

            if (!on_default_desktop) {
                // Winlogon / UAC Secure Desktop: WGC cannot capture secure desktops, so stream cleanly via GDI
                was_secure_desktop = true;
                bool changed = false;
                if (CaptureDesktopViaGdiToTexture(&changed)) {
                    bool is_first = (frame_counter_.load(std::memory_order_relaxed) == 0);
                    bool should_emit = false;
                    {
                        std::lock_guard<std::mutex> tlk(capture_timing_mutex_);
                        if (changed) RecordDirtyTimestamp(now_us);
                        int64_t activity_age_us = omni::common::ComputeBurstAwareActivityAgeUs(
                            now_us, last_dirty_us_, last_burst_dirty_us_, GetLatestInputUs());
                        int64_t dirty_age_us = omni::common::ComputeBurstAwareDirtyAgeUs(now_us, last_dirty_us_, last_burst_dirty_us_);
                        int64_t floor_us = omni::common::ComputeRefreshAwareIdleFloorIntervalUs(
                            activity_age_us, dirty_age_us, info_.refresh_hz);
                        if (changed || is_first || (now_us - last_capture_us_) >= floor_us) {
                            last_capture_us_ = now_us;
                            should_emit = true;
                        }
                    }
                    if (should_emit) {
                        uint64_t count = ++frame_counter_;
                        EnqueueEncodeFrame(-1, tex_desc_.Width, tex_desc_.Height, count,
                                           static_cast<uint64_t>(now_us), !changed && !is_first);
                        perf_cap_frames_.fetch_add(1, std::memory_order_relaxed);
                        if (changed || is_first) perf_dirty_frames_.fetch_add(1, std::memory_order_relaxed);
                        else perf_idle_frames_.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                SleepUntilQpcUs(now_us + 16'600);
                continue;
            }

            if (was_secure_desktop) {
                was_secure_desktop = false;
                SwitchThreadToInputDesktop();
                StopWgc();
                InitWgcCapture();
            }

            // Seed 1 initial frame via GDI if WGC has not produced a startup frame on a completely static desktop
            if (frame_counter_.load(std::memory_order_relaxed) == 0 && (now_us - wgc_start_us) >= 350'000) {
                if (CaptureDesktopViaGdiToTexture()) {
                    {
                        std::lock_guard<std::mutex> tlk(capture_timing_mutex_);
                        last_capture_us_ = now_us;
                        last_dirty_us_ = now_us;
                    }
                    uint64_t count = ++frame_counter_;
                    EnqueueEncodeFrame(-1, tex_desc_.Width, tex_desc_.Height, count,
                                       static_cast<uint64_t>(now_us), false);
                    perf_cap_frames_.fetch_add(1, std::memory_order_relaxed);
                    perf_dirty_frames_.fetch_add(1, std::memory_order_relaxed);
                }
            } else {
                // On healthy Default desktop, WGC FreeThreaded FrameArrived handles 100% of dirty frames
                // asynchronously with zero GDI overhead; this loop only emits lightweight 200-250ms keepalives.
                EmitIdleKeepaliveIfDue(now_us);
            }
            std::this_thread::sleep_for(10ms);
        }
        StopWgc();
    }

    void RunDxgiLoop(std::atomic<bool>& running_flag) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        last_capture_us_ = QpcClock::NowMicroseconds();
        last_dirty_us_ = last_capture_us_;
        last_present_qpc_ = 0;
        int64_t last_reinit_attempt_us = 0;
        int64_t last_dxgi_err_log_us = 0;
        int64_t last_dirty_dispatch_us = 0;
        int consec_dxgi_errors = 0;
        int consec_rapid_dirty = 0;
        int consec_mouse_only = 0;
        int settle_refresh_stage = 0; // 2 -> 60ms settle capture; 1 -> 140ms pipeline flush + crisp text QP pass
        uint32_t timeouts_since_dirty = 0;
        uint32_t mouse_only_since_dirty = 0;

        while (running_flag.load(std::memory_order_relaxed)) {
            if (!IsClientActive() || !IsDisplayAwake()) {
                std::this_thread::sleep_for(50ms);
                continue;
            }
            if (!duplication_) {
                int64_t now_us = QpcClock::NowMicroseconds();
                if (now_us - last_reinit_attempt_us >= 250'000) {
                    last_reinit_attempt_us = now_us;
                    SwitchThreadToInputDesktop();
                    if (IsInputDesktopDefault() && InitDxgiDuplication()) {
                        consec_dxgi_errors = 0;
                        continue;
                    }
                }
                // Stream cleanly via GDI while DXGI is transitioning/re-acquiring or on Winlogon;
                // never dispatch blank/unreadable frames if BitBlt fails during desktop switches.
                bool content_changed = false;
                if (CaptureDesktopViaGdiToTexture(&content_changed)) {
                    if (content_changed) {
                        RecordDirtyTimestamp(now_us);
                    }
                    bool is_first = (frame_counter_.load(std::memory_order_relaxed) == 0);
                    int64_t activity_age_us = omni::common::ComputeBurstAwareActivityAgeUs(
                        now_us, last_dirty_us_, last_burst_dirty_us_, GetLatestInputUs());
                    int64_t dirty_age_us = omni::common::ComputeBurstAwareDirtyAgeUs(now_us, last_dirty_us_, last_burst_dirty_us_);
                    int64_t idle_floor_us = omni::common::ComputeRefreshAwareIdleFloorIntervalUs(
                        activity_age_us, dirty_age_us, info_.refresh_hz);
                    bool in_active_window = content_changed || is_first;
                    bool due_for_idle_heartbeat = ((now_us - last_capture_us_) >= idle_floor_us);

                    if (in_active_window || due_for_idle_heartbeat) {
                        last_capture_us_ = now_us;
                        uint64_t count = ++frame_counter_;
                        EnqueueEncodeFrame(-1, tex_desc_.Width, tex_desc_.Height, count,
                                           static_cast<uint64_t>(now_us), !in_active_window);
                    }
                }
                SleepUntilQpcUs(now_us + 16'600);
                continue;
            }

            DXGI_OUTDUPL_FRAME_INFO frame_info = {};
            ComPtr<IDXGIResource> desktop_resource;

            // Keep AcquireNextFrame polling tight (1ms active, 2ms idle with timeBeginPeriod(1)) so
            // DWM dirty frames and idle keepalives never quantize onto 24-28ms boundaries past Jank25ms.
            int64_t pre_acq_us = QpcClock::NowMicroseconds();
            int64_t cur_act_age = omni::common::ComputeBurstAwareActivityAgeUs(
                pre_acq_us, last_dirty_us_, last_burst_dirty_us_, GetLatestInputUs());
            int64_t cur_dirty_age = omni::common::ComputeBurstAwareDirtyAgeUs(
                pre_acq_us, last_dirty_us_, last_burst_dirty_us_);
            UINT acq_timeout_ms = omni::common::ComputeDxgiAcquireTimeoutMs(cur_act_age, cur_dirty_age);
            HRESULT hr = duplication_->AcquireNextFrame(acq_timeout_ms, &frame_info, desktop_resource.GetAddressOf());

            if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
                consec_dxgi_errors = 0;
                consec_mouse_only = 0;
                ++timeouts_since_dirty;
                int64_t now_us = QpcClock::NowMicroseconds();
                if (frame_counter_.load(std::memory_order_relaxed) == 0) {
                    // Seed initial frame immediately even if the desktop is completely static at connect time
                    CaptureDesktopViaGdiToTexture();
                    last_capture_us_ = now_us;
                    last_dirty_us_ = now_us;
                    uint64_t count = ++frame_counter_;
                    EnqueueEncodeFrame(-1, tex_desc_.Width, tex_desc_.Height, count,
                                       static_cast<uint64_t>(now_us), false);
                    perf_cap_frames_.fetch_add(1, std::memory_order_relaxed);
                    perf_dirty_frames_.fetch_add(1, std::memory_order_relaxed);
                } else if (settle_refresh_stage > 0 &&
                           !IsEncodeWorkerBusy() &&
                           ((settle_refresh_stage == 2 && (now_us - last_dirty_us_ >= 60'000)) ||
                            (settle_refresh_stage == 1 && (now_us - last_dirty_us_ >= 140'000)))) {
                    // Two-stage post-animation settle refresh (60ms and 140ms after a burst goes static):
                    // Stage 2 (60ms): captures the true settled DWM desktop (without baking a cursor) to
                    //   clear any minimize/maximize animation tail that didn't emit a final DXGI present.
                    // Stage 1 (140ms): flushes any 1-frame MFT encoder/decoder pipeline buffer AND gives
                    //   H.264 a crisp static-QP text refinement pass so maximized text is sharp without
                    //   moving the mouse. Zero overhead during active video/dragging (<60ms) or deep idle.
                    --settle_refresh_stage;
                    bool refreshed = false;
                    if (tex_desc_.Format == DXGI_FORMAT_B8G8R8A8_UNORM && IsInputDesktopDefault()) {
                        refreshed = CaptureDesktopViaGdiToTexture(nullptr, /*draw_cursor=*/false, /*force_upload=*/true);
                    }
                    if (refreshed || settle_refresh_stage == 0) {
                        {
                            std::lock_guard<std::mutex> tlk(capture_timing_mutex_);
                            last_capture_us_ = now_us;
                        }
                        uint64_t count = ++frame_counter_;
                        EnqueueEncodeFrame(-1, tex_desc_.Width, tex_desc_.Height, count,
                                           static_cast<uint64_t>(now_us), /*is_idle=*/true);
                        perf_cap_frames_.fetch_add(1, std::memory_order_relaxed);
                        perf_idle_frames_.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        EmitIdleKeepaliveIfDue(now_us);
                    }
                } else {
                    // Maintain brief active floor after real pixel activity, then relax to low keepalive
                    // so static/pointer-only monitors never steal CPU/GPU/network from active video.
                    EmitIdleKeepaliveIfDue(now_us);
                }
                continue;
            }

            if (FAILED(hr)) {
                if (!IsDisplayAwake()) {
                    duplication_.Reset();
                    consec_dxgi_errors = 0;
                    std::this_thread::sleep_for(50ms);
                    continue;
                }
                consec_dxgi_errors++;
                int64_t now_us = QpcClock::NowMicroseconds();
                if (now_us - last_dxgi_err_log_us >= 2'000'000) {
                    last_dxgi_err_log_us = now_us;
                    OMNI_LOG_CAP(LOG_LEVEL_WARN,
                                  "[Stream %u] DXGI AcquireNextFrame failed (hr=0x%08X, consec=%d); resetting duplication...",
                                  info_.stream_id, static_cast<uint32_t>(hr), consec_dxgi_errors);
                }
                if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL ||
                    hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
                    hr == DXGI_ERROR_SESSION_DISCONNECTED || consec_dxgi_errors >= 3) {
                    duplication_.Reset();
                    std::this_thread::sleep_for(25ms);
                    if (!IsDisplayAwake()) {
                        consec_dxgi_errors = 0;
                        continue;
                    }
                    SwitchThreadToInputDesktop();
                    if (d3d_device_ && FAILED(d3d_device_->GetDeviceRemovedReason())) {
                        RecreateD3D11DeviceAndNotify();
                    }
                    last_reinit_attempt_us = now_us;
                    InitDxgiDuplication();
                    consec_dxgi_errors = 0;
                    continue;
                }
                std::this_thread::sleep_for(5ms);
                continue;
            }

            consec_dxgi_errors = 0;
            bool desktop_pixels_updated =
                (frame_info.LastPresentTime.QuadPart != 0 ||
                 frame_info.TotalMetadataBufferSize > 0 ||
                 frame_info.AccumulatedFrames > 0);
            bool has_desktop_image = false;
            int captured_slot_idx = -1;
            uint64_t copy_us = 0;
            if ((desktop_pixels_updated || frame_counter_.load(std::memory_order_relaxed) == 0) && desktop_resource) {
                ComPtr<ID3D11Texture2D> acquired_texture;
                if (SUCCEEDED(desktop_resource.As(&acquired_texture))) {
                    D3D11_TEXTURE2D_DESC acq_desc = {};
                    acquired_texture->GetDesc(&acq_desc);
                    auto frame_rot = omni::common::ComputeDxgiRotationPlan(
                        acq_desc.Width, acq_desc.Height,
                        tex_desc_.Width, tex_desc_.Height,
                        static_cast<uint32_t>(dupl_rotation_));
                    if (frame_rot.upright_w == tex_desc_.Width &&
                        frame_rot.upright_h == tex_desc_.Height &&
                        acq_desc.Format != tex_desc_.Format &&
                        (acq_desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                         acq_desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT)) {
                        // Self-heal any runtime DXGI format mismatch before CopyResource so a mismatch
                        // can never silently no-op and stream pure black frames!
                        OMNI_LOG_CAP(LOG_LEVEL_WARN,
                                     "[Stream %u] DXGI acquired frame format (%u) != target (%u); adapting target texture & encoder...",
                                     info_.stream_id, static_cast<unsigned>(acq_desc.Format),
                                     static_cast<unsigned>(tex_desc_.Format));
                        bool realloc_ok = false;
                        {
                            std::lock_guard<std::mutex> exec_lk(dispatch_exec_mutex_);
                            {
                                std::lock_guard<std::mutex> slk(encode_slot_mutex_);
                                pending_encode_.valid = false;
                                active_encode_slot_ = -1;
                            }
                            std::lock_guard<std::mutex> ctx_lk(ctx_mutex_);
                            realloc_ok = AllocateTargetTexture(frame_rot.upright_w, frame_rot.upright_h, acq_desc.Format);
                            if (realloc_ok) {
                                is_hdr_active_.store(acq_desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT,
                                                     std::memory_order_release);
                            }
                        }
                        if (realloc_ok && res_change_callback_) {
                            res_change_callback_(info_.stream_id, frame_rot.upright_w, frame_rot.upright_h);
                        }
                    }
                    if (frame_rot.upright_w == tex_desc_.Width &&
                        frame_rot.upright_h == tex_desc_.Height &&
                        acq_desc.Format == tex_desc_.Format &&
                        target_texture_) {
                        int64_t copy_t0 = QpcClock::NowMicroseconds();
                        int slot_idx = AcquireFreeCaptureSlot();
                        std::lock_guard<std::mutex> ctx_lk(ctx_mutex_);
                        ID3D11Texture2D* dst_tex = (slot_idx >= 0 && capture_slots_[slot_idx])
                            ? capture_slots_[slot_idx].Get()
                            : (cross_device_slots_ready_ ? nullptr : target_texture_.Get());
                        if (dst_tex) {
                            bool copy_ok = true;
                            if (frame_rot.needs_gpu_unrotate) {
                                copy_ok = UnrotateTextureGpuLocked(acquired_texture.Get(), dst_tex, dupl_rotation_);
                            } else {
                                d3d_context_->CopyResource(dst_tex, acquired_texture.Get());
                            }
                            if (copy_ok) {
                                if (cross_device_slots_ready_) {
                                    d3d_context_->Flush();
                                }
                                captured_slot_idx = (slot_idx >= 0 && capture_slots_[slot_idx]) ? slot_idx : -1;
                                has_desktop_image = true;
                            }
                        }
                        copy_us = static_cast<uint64_t>(std::max<int64_t>(0, QpcClock::NowMicroseconds() - copy_t0));
                    } else if (acq_desc.Width >= 480 && acq_desc.Height >= 480) {
                        duplication_->ReleaseFrame();
                        duplication_.Reset();
                        continue;
                    }
                }
            }

            // Release the DXGI frame lock immediately after the <0.05ms GPU CopyResource
            // so Windows DWM is never blocked while NVENC/MFT encodes and Winsock sends packets!
            duplication_->ReleaseFrame();

            if (has_desktop_image) {
                consec_mouse_only = 0;
                if (desktop_pixels_updated) {
                    settle_refresh_stage = 2;
                    int64_t now_us = QpcClock::NowMicroseconds();
                    int64_t min_interval_us = omni::common::ComputeDxgiBurstThrottleIntervalUs(
                        info_.refresh_hz, max_capture_fps_);
                    if (min_interval_us > 0) {
                        int64_t elapsed_us = (last_dirty_dispatch_us > 0) ? (now_us - last_dirty_dispatch_us) : min_interval_us;
                        if (elapsed_us < min_interval_us) {
                            if (++consec_rapid_dirty >= 3) {
                                SleepUntilQpcUs(last_dirty_dispatch_us + min_interval_us);
                            }
                        } else {
                            consec_rapid_dirty = 0;
                        }
                    } else {
                        consec_rapid_dirty = 0;
                    }
                    last_dirty_dispatch_us = QpcClock::NowMicroseconds();
                } else {
                    consec_rapid_dirty = 0;
                }
                DispatchCopiedGpuTexture(
                    frame_info.LastPresentTime.QuadPart,
                    frame_info.TotalMetadataBufferSize,
                    captured_slot_idx,
                    copy_us,
                    timeouts_since_dirty,
                    mouse_only_since_dirty);
                timeouts_since_dirty = 0;
                mouse_only_since_dirty = 0;
            } else {
                consec_rapid_dirty = 0;
                ++mouse_only_since_dirty;
                // Ignore pure LastMouseUpdateTime ticks as dirty frames. Re-enter AcquireNextFrame
                // immediately on the first few ticks so we never sleep past a DWM VBlank present during
                // window drags; once 4+ consecutive pointer-only ticks arrive with zero pixel updates,
                // yield cleanly for 2ms (note: SleepUntilQpcUs ignores <2ms, so sleep_for(2ms) is required
                // to stop AcquireNextFrame/ReleaseFrame from spinning tightly on static secondary monitors).
                int64_t idle_now_us = QpcClock::NowMicroseconds();
                if (!EmitIdleKeepaliveIfDue(idle_now_us)) {
                    if (++consec_mouse_only >= 4) {
                        std::this_thread::sleep_for(2ms);
                    }
                }
            }
        }
    }

    DisplayTargetInfo info_;
    bool use_wgc_ = false;
    bool use_gdi_ = false;
    std::atomic<bool> is_hdr_active_{false};
    ComPtr<ID3D11Device> d3d_device_;
    ComPtr<ID3D11DeviceContext> d3d_context_;
    ComPtr<ID3D11Device> encode_d3d_device_;
    ComPtr<ID3D11DeviceContext> encode_d3d_context_;
    mutable std::mutex ctx_mutex_;
    mutable std::mutex encode_ctx_mutex_;
    const std::atomic<bool>* active_client_flag_ = nullptr;
    const std::atomic<bool>* display_awake_flag_ = nullptr;
    ComPtr<IDXGIOutputDuplication> duplication_;
    ComPtr<ID3D11Texture2D> target_texture_;
    static constexpr size_t kCaptureSlotCount = 3;
    ComPtr<ID3D11Texture2D> capture_slots_[kCaptureSlotCount];
    ComPtr<ID3D11Texture2D> encode_slot_views_[kCaptureSlotCount];
    bool cross_device_slots_ready_ = false;
    D3D11_TEXTURE2D_DESC tex_desc_{};

    struct PendingEncodeFrame {
        bool valid = false;
        bool is_idle = false;
        int slot_idx = -1;
        uint32_t width = 0;
        uint32_t height = 0;
        uint64_t frame_id = 0;
        uint64_t capture_qpc_us = 0;
    };

    int AcquireFreeCaptureSlot() {
        std::lock_guard<std::mutex> slk(encode_slot_mutex_);
        for (int i = 0; i < static_cast<int>(kCaptureSlotCount); ++i) {
            if (i != active_encode_slot_ && (!pending_encode_.valid || i != pending_encode_.slot_idx)) {
                return i;
            }
        }
        return 0;
    }

    bool IsEncodeWorkerBusy() const {
        std::lock_guard<std::mutex> slk(encode_slot_mutex_);
        return pending_encode_.valid || (active_encode_slot_ >= 0);
    }

    void EnqueueEncodeFrame(int slot_idx, uint32_t w, uint32_t h,
                            uint64_t frame_id, uint64_t capture_qpc_us, bool is_idle) {
        if (!encode_worker_running_.load(std::memory_order_acquire)) {
            last_dispatched_idle_.store(is_idle, std::memory_order_release);
            if (slot_idx >= 0 && slot_idx < static_cast<int>(kCaptureSlotCount)) {
                if (cross_device_slots_ready_ && encode_d3d_context_ && encode_slot_views_[slot_idx]) {
                    std::lock_guard<std::mutex> elk(encode_ctx_mutex_);
                    encode_d3d_context_->CopyResource(target_texture_.Get(), encode_slot_views_[slot_idx].Get());
                    encode_d3d_context_->Flush();
                } else if (capture_slots_[slot_idx]) {
                    std::lock_guard<std::mutex> clk(ctx_mutex_);
                    d3d_context_->CopyResource(target_texture_.Get(), capture_slots_[slot_idx].Get());
                }
            }
            if (frame_callback_) {
                frame_callback_(info_.stream_id, GetDevice(), GetContext(),
                                target_texture_.Get(), w, h, frame_id, capture_qpc_us);
            }
            return;
        }
        {
            std::lock_guard<std::mutex> slk(encode_slot_mutex_);
            if (is_idle && (pending_encode_.valid || active_encode_slot_ >= 0)) {
                return; // Never queue an idle keepalive behind an active or pending dirty encode
            }
            if (pending_encode_.valid && !pending_encode_.is_idle) {
                perf_encode_overwritten_.fetch_add(1, std::memory_order_relaxed);
            }
            pending_encode_.valid = true;
            pending_encode_.is_idle = is_idle;
            pending_encode_.slot_idx = slot_idx;
            pending_encode_.width = w;
            pending_encode_.height = h;
            pending_encode_.frame_id = frame_id;
            pending_encode_.capture_qpc_us = capture_qpc_us;
        }
        encode_slot_cv_.notify_one();
    }

    void StartEncodeDispatchWorker() {
        StopEncodeDispatchWorker();
        encode_worker_running_.store(true, std::memory_order_release);
        encode_dispatch_thread_ = std::thread([this]() {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            EncodeDispatchLoop();
        });
    }

    void StopEncodeDispatchWorker() {
        if (!encode_worker_running_.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        encode_slot_cv_.notify_all();
        if (encode_dispatch_thread_.joinable()) {
            encode_dispatch_thread_.join();
        }
        std::lock_guard<std::mutex> slk(encode_slot_mutex_);
        pending_encode_.valid = false;
        active_encode_slot_ = -1;
    }

    void EncodeDispatchLoop() {
        while (true) {
            PendingEncodeFrame item{};
            {
                std::unique_lock<std::mutex> slk(encode_slot_mutex_);
                encode_slot_cv_.wait(slk, [this]() {
                    return pending_encode_.valid || !encode_worker_running_.load(std::memory_order_relaxed);
                });
                if (!pending_encode_.valid && !encode_worker_running_.load(std::memory_order_relaxed)) {
                    break;
                }
                if (!pending_encode_.valid) continue;
                item = pending_encode_;
                pending_encode_.valid = false;
                active_encode_slot_ = item.slot_idx;
            }

            std::lock_guard<std::mutex> exec_lk(dispatch_exec_mutex_);
            if (item.slot_idx >= 0 && item.slot_idx < static_cast<int>(kCaptureSlotCount)) {
                if (cross_device_slots_ready_ && encode_d3d_context_ && encode_slot_views_[item.slot_idx]) {
                    std::lock_guard<std::mutex> elk(encode_ctx_mutex_);
                    if (target_texture_) {
                        encode_d3d_context_->CopyResource(target_texture_.Get(), encode_slot_views_[item.slot_idx].Get());
                        encode_d3d_context_->Flush();
                    }
                } else {
                    std::lock_guard<std::mutex> ctx_lk(ctx_mutex_);
                    if (target_texture_ && capture_slots_[item.slot_idx]) {
                        d3d_context_->CopyResource(target_texture_.Get(), capture_slots_[item.slot_idx].Get());
                    }
                }
            }
            {
                std::lock_guard<std::mutex> slk(encode_slot_mutex_);
                active_encode_slot_ = -1;
            }
            last_dispatched_idle_.store(item.is_idle, std::memory_order_release);
            if (frame_callback_ && target_texture_) {
                frame_callback_(
                    info_.stream_id,
                    GetDevice(),
                    GetContext(),
                    target_texture_.Get(),
                    item.width,
                    item.height,
                    item.frame_id,
                    item.capture_qpc_us);
            }
        }
    }

    void ReleaseRotateResourcesLocked() {
        rotate_vs_.Reset();
        rotate_ps_.Reset();
        rotate_cb_.Reset();
        rotate_src_tex_.Reset();
        rotate_src_w_ = 0;
        rotate_src_h_ = 0;
        rotate_src_fmt_ = DXGI_FORMAT_UNKNOWN;
    }

    struct RotateShaderParams {
        uint32_t rot_mode;
        uint32_t dst_w;
        uint32_t dst_h;
        uint32_t pad0;
    };

    bool EnsureRotatePipelineLocked() {
        if (rotate_vs_ && rotate_ps_ && rotate_cb_) return true;
        if (!d3d_device_) return false;

        // RAII guard declared BEFORE ID3DBlob objects so d3dcompiler_47.dll stays loaded
        // until after every ID3DBlob::Release() finishes!
        struct CompilerDllGuard {
            HMODULE mod = nullptr;
            ~CompilerDllGuard() { if (mod) FreeLibrary(mod); }
        } compiler_guard;

        compiler_guard.mod = LoadLibraryA("d3dcompiler_47.dll");
        if (!compiler_guard.mod) return false;
        using PfnD3DCompile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*,
                                               ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT,
                                               ID3DBlob**, ID3DBlob**);
        auto pCompile = reinterpret_cast<PfnD3DCompile>(GetProcAddress(compiler_guard.mod, "D3DCompile"));
        if (!pCompile) return false;

        static const char* kRotVs = R"HLSL(
float4 main(uint vid : SV_VertexID) : SV_Position {
    float2 pos = float2((vid == 1) ? 3.0f : -1.0f, (vid == 2) ? -3.0f : 1.0f);
    return float4(pos, 0.0f, 1.0f);
}
)HLSL";

        static const char* kRotPs = R"HLSL(
cbuffer RotParams : register(b0) {
    uint rot_mode;
    uint dst_w;
    uint dst_h;
    uint pad0;
};
Texture2D<float4> srcTex : register(t0);
float4 main(float4 pos : SV_Position) : SV_Target {
    uint dx = (uint)pos.x;
    uint dy = (uint)pos.y;
    uint sx = dx;
    uint sy = dy;
    if (rot_mode == 2u) {
        sx = dy;
        sy = (dst_w - 1u) - dx;
    } else if (rot_mode == 3u) {
        sx = (dst_w - 1u) - dx;
        sy = (dst_h - 1u) - dy;
    } else if (rot_mode == 4u) {
        sx = (dst_h - 1u) - dy;
        sy = dx;
    }
    return srcTex.Load(int3(sx, sy, 0));
}
)HLSL";

        ComPtr<ID3DBlob> vs_blob, ps_blob, err_blob;
        HRESULT hr_vs = pCompile(kRotVs, std::strlen(kRotVs), "dxgi_rot_vs", nullptr, nullptr, "main", "vs_4_0",
                                 D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, vs_blob.GetAddressOf(), err_blob.GetAddressOf());
        HRESULT hr_ps = pCompile(kRotPs, std::strlen(kRotPs), "dxgi_rot_ps", nullptr, nullptr, "main", "ps_4_0",
                                 D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, ps_blob.GetAddressOf(), err_blob.ReleaseAndGetAddressOf());
        if (FAILED(hr_vs) || !vs_blob || FAILED(hr_ps) || !ps_blob) {
            return false;
        }
        if (FAILED(d3d_device_->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, rotate_vs_.GetAddressOf())) ||
            FAILED(d3d_device_->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, rotate_ps_.GetAddressOf()))) {
            ReleaseRotateResourcesLocked();
            return false;
        }
        D3D11_BUFFER_DESC cbd = {};
        cbd.ByteWidth = sizeof(RotateShaderParams);
        cbd.Usage = D3D11_USAGE_DEFAULT;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(d3d_device_->CreateBuffer(&cbd, nullptr, rotate_cb_.GetAddressOf()))) {
            ReleaseRotateResourcesLocked();
            return false;
        }
        return true;
    }

    bool UnrotateTextureGpuLocked(ID3D11Texture2D* src_tex,
                                  ID3D11Texture2D* dst_tex,
                                  DXGI_MODE_ROTATION rot) {
        if (!src_tex || !dst_tex || !d3d_device_ || !d3d_context_) return false;
        if (!EnsureRotatePipelineLocked()) return false;

        D3D11_TEXTURE2D_DESC sd = {}, dd = {};
        src_tex->GetDesc(&sd);
        dst_tex->GetDesc(&dd);

        ID3D11Texture2D* srv_tex = src_tex;
        if ((sd.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0) {
            if (!rotate_src_tex_ || rotate_src_w_ != sd.Width || rotate_src_h_ != sd.Height || rotate_src_fmt_ != sd.Format) {
                rotate_src_tex_.Reset();
                D3D11_TEXTURE2D_DESC copy_d = {};
                copy_d.Width = sd.Width;
                copy_d.Height = sd.Height;
                copy_d.MipLevels = 1;
                copy_d.ArraySize = 1;
                copy_d.Format = sd.Format;
                copy_d.SampleDesc.Count = 1;
                copy_d.Usage = D3D11_USAGE_DEFAULT;
                copy_d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                if (FAILED(d3d_device_->CreateTexture2D(&copy_d, nullptr, rotate_src_tex_.GetAddressOf())) || !rotate_src_tex_) {
                    return false;
                }
                rotate_src_w_ = sd.Width;
                rotate_src_h_ = sd.Height;
                rotate_src_fmt_ = sd.Format;
            }
            d3d_context_->CopyResource(rotate_src_tex_.Get(), src_tex);
            srv_tex = rotate_src_tex_.Get();
        }

        ComPtr<ID3D11ShaderResourceView> srv;
        ComPtr<ID3D11RenderTargetView> rtv;
        if (FAILED(d3d_device_->CreateShaderResourceView(srv_tex, nullptr, srv.GetAddressOf())) ||
            FAILED(d3d_device_->CreateRenderTargetView(dst_tex, nullptr, rtv.GetAddressOf()))) {
            return false;
        }

        RotateShaderParams params{ static_cast<uint32_t>(rot), dd.Width, dd.Height, 0u };
        d3d_context_->UpdateSubresource(rotate_cb_.Get(), 0, nullptr, &params, 0, 0);

        D3D11_VIEWPORT vp = { 0.0f, 0.0f, static_cast<float>(dd.Width), static_cast<float>(dd.Height), 0.0f, 1.0f };
        ID3D11RenderTargetView* rtvs[1] = { rtv.Get() };
        ID3D11ShaderResourceView* srvs[1] = { srv.Get() };
        ID3D11Buffer* cbs[1] = { rotate_cb_.Get() };
        d3d_context_->OMSetRenderTargets(1, rtvs, nullptr);
        d3d_context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
        d3d_context_->OMSetDepthStencilState(nullptr, 0);
        d3d_context_->RSSetState(nullptr);
        d3d_context_->RSSetViewports(1, &vp);
        d3d_context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        d3d_context_->IASetInputLayout(nullptr);
        d3d_context_->VSSetShader(rotate_vs_.Get(), nullptr, 0);
        d3d_context_->PSSetShader(rotate_ps_.Get(), nullptr, 0);
        d3d_context_->PSSetConstantBuffers(0, 1, cbs);
        d3d_context_->PSSetShaderResources(0, 1, srvs);
        d3d_context_->Draw(3, 0);

        ID3D11ShaderResourceView* null_srv[1] = { nullptr };
        ID3D11RenderTargetView* null_rtv[1] = { nullptr };
        d3d_context_->PSSetShaderResources(0, 1, null_srv);
        d3d_context_->OMSetRenderTargets(1, null_rtv, nullptr);
        return true;
    }

    // Cached GPU un-rotation resources for Portrait / Rotated DXGI outputs
    DXGI_MODE_ROTATION dupl_rotation_ = DXGI_MODE_ROTATION_IDENTITY;
    ComPtr<ID3D11VertexShader> rotate_vs_;
    ComPtr<ID3D11PixelShader> rotate_ps_;
    ComPtr<ID3D11Buffer> rotate_cb_;
    ComPtr<ID3D11Texture2D> rotate_src_tex_;
    UINT rotate_src_w_ = 0;
    UINT rotate_src_h_ = 0;
    DXGI_FORMAT rotate_src_fmt_ = DXGI_FORMAT_UNKNOWN;

    // Cached GDI fallback resources (avoids kernel CreateDIBSection allocation per frame)
    HDC gdi_hdc_mem_ = nullptr;
    HBITMAP gdi_hbm_ = nullptr;
    HGDIOBJ gdi_old_obj_ = nullptr;
    void* gdi_dib_pixels_ = nullptr;
    UINT gdi_w_ = 0;
    UINT gdi_h_ = 0;

    // WGC state
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem wgc_item_{ nullptr };
    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice wgc_winrt_device_{ nullptr };
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool wgc_frame_pool_{ nullptr };
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession wgc_session_{ nullptr };
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::FrameArrived_revoker wgc_frame_arrived_revoker_;
    winrt::Windows::Graphics::DirectX::DirectXPixelFormat wgc_pixel_format_ =
        winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized;
    UINT wgc_pool_w_ = 0;
    UINT wgc_pool_h_ = 0;

    void RecordDirtyTimestamp(int64_t now_us) {
        if (last_dirty_us_ > 0 && now_us >= last_dirty_us_ && (now_us - last_dirty_us_) < 300'000) {
            last_burst_dirty_us_ = now_us;
        }
        last_dirty_us_ = now_us;
    }

    omni::common::CaptureBackendPreference capture_pref_ = omni::common::CaptureBackendPreference::Auto;
    mutable std::mutex capture_timing_mutex_;
    int64_t last_capture_us_ = 0;
    int64_t last_dirty_us_ = 0;
    int64_t last_burst_dirty_us_ = 0;
    double prev_dirty_gap_ms_ = 0.0;
    int64_t last_stall_log_us_ = 0;
    uint32_t max_capture_fps_ = 120;
    std::atomic<int64_t> last_input_us_{0};
    const std::atomic<int64_t>* shared_input_us_ = nullptr;
    uint64_t last_mode_check_us_ = 0;
    uint64_t last_dib_hash_ = 0;
    uint64_t last_cursor_sig_ = 0;
    int64_t last_present_qpc_ = 0;
    std::atomic<int64_t> last_wgc_event_us_{0};
    std::atomic<bool> force_idr_wake_{false};
    std::atomic<bool> last_dispatched_idle_{false};
    std::atomic<uint64_t> frame_counter_{0};
    std::atomic<uint64_t> perf_cap_frames_{0};
    std::atomic<uint64_t> perf_cap_us_{0};
    std::atomic<uint64_t> perf_dirty_frames_{0};
    std::atomic<uint64_t> perf_idle_frames_{0};
    std::atomic<uint64_t> perf_encode_overwritten_{0};
    std::atomic<uint64_t> perf_cap_stalls_40ms_{0};
    std::atomic<uint64_t> perf_cap_max_gap_us_{0};
    mutable std::mutex encode_slot_mutex_;
    std::condition_variable encode_slot_cv_;
    std::mutex dispatch_exec_mutex_;
    PendingEncodeFrame pending_encode_{};
    int active_encode_slot_ = -1;
    std::atomic<bool> encode_worker_running_{false};
    std::thread encode_dispatch_thread_;
    FrameCapturedCallback frame_callback_;
    ResolutionChangedCallback res_change_callback_;
    std::function<void()> pos_change_callback_;
    mutable std::mutex coords_mutex_;
    static inline std::mutex console_mutex_;
};

// Helper: Enumerate all active Desktop Outputs across DXGI Adapters, Win32 HMONITORs, and GDI Display Devices
// Supports multiple physical monitors across one or more GPUs as well as Virtual Display Drivers & VMs!
inline std::vector<DisplayTargetInfo> EnumerateActiveOutputs(std::string* out_primary_gpu_name = nullptr,
                                                            bool virtual_only = false) {
    SwitchThreadToInputDesktop();

    if (out_primary_gpu_name) {
        out_primary_gpu_name->clear();
    }

    std::vector<DisplayTargetInfo> targets;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(factory.GetAddressOf())))) {
        return targets;
    }

    uint32_t stream_counter = 0;

    // Pass 0 = All Hardware GPUs (and Parsec VDD); Pass 1 = Software / VM Basic Render adapters if Pass 0 found 0 outputs
    for (int pass = 0; pass < 2 && targets.empty(); ++pass) {
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT adapter_idx = 0; factory->EnumAdapters1(adapter_idx, adapter.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++adapter_idx) {
            DXGI_ADAPTER_DESC1 adapter_desc = {};
            adapter->GetDesc1(&adapter_desc);

            bool is_software = (adapter_desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
            if (pass == 0 && is_software) continue;
            if (pass == 1 && !is_software) continue;

            if (out_primary_gpu_name && out_primary_gpu_name->empty() &&
                std::wcsstr(adapter_desc.Description, L"Parsec") == nullptr &&
                std::wcsstr(adapter_desc.Description, L"Virtual Display Driver") == nullptr &&
                std::wcsstr(adapter_desc.Description, L"IddSampleDriver") == nullptr &&
                std::wcsstr(adapter_desc.Description, L"MttVDD") == nullptr) {
                char gpu_buf[128] = {};
                WideCharToMultiByte(CP_UTF8, 0, adapter_desc.Description, -1, gpu_buf, sizeof(gpu_buf), nullptr, nullptr);
                *out_primary_gpu_name = gpu_buf;
            }

            ComPtr<IDXGIOutput> output;
            for (UINT output_idx = 0; adapter->EnumOutputs(output_idx, output.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++output_idx) {
                DXGI_OUTPUT_DESC out_desc = {};
                output->GetDesc(&out_desc);
                if (!out_desc.AttachedToDesktop) continue;

                if (out_primary_gpu_name && out_primary_gpu_name->empty()) {
                    char gpu_buf[128] = {};
                    WideCharToMultiByte(CP_UTF8, 0, adapter_desc.Description, -1, gpu_buf, sizeof(gpu_buf), nullptr, nullptr);
                    *out_primary_gpu_name = gpu_buf;
                }

                DisplayTargetInfo info{};
                info.stream_id = stream_counter++;
                info.adapter_index = adapter_idx;
                info.output_index = output_idx;
                info.refresh_hz = 240;
                info.device_name = out_desc.DeviceName;
                info.desktop_coords = out_desc.DesktopCoordinates;
                info.hmonitor = out_desc.Monitor;
                targets.push_back(info);
            }
        }
    }

    // Also inspect all active Win32 HMONITORs via EnumDisplayMonitors:
    // Ensures that any secondary physical monitor on a hybrid/secondary adapter or VM display driver
    // not enumerated in Pass 0 is still included!
    EnumDisplayMonitors(
        nullptr,
        nullptr,
        [](HMONITOR hmon, HDC, LPRECT, LPARAM lparam) -> BOOL {
            auto* list = reinterpret_cast<std::vector<DisplayTargetInfo>*>(lparam);
            MONITORINFOEXW mi = {};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(hmon, &mi)) {
                for (const auto& existing : *list) {
                    if (existing.hmonitor == hmon || _wcsicmp(existing.device_name.c_str(), mi.szDevice) == 0) {
                        return TRUE; // Already discovered via DXGI EnumOutputs
                    }
                }
                DisplayTargetInfo info{};
                info.stream_id = static_cast<uint32_t>(list->size());
                info.adapter_index = 0;
                info.output_index = static_cast<uint32_t>(list->size());
                info.refresh_hz = 240;
                info.device_name = mi.szDevice;
                info.desktop_coords = mi.rcMonitor;
                info.hmonitor = hmon;
                list->push_back(info);
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&targets));

    // Also inspect EnumDisplayDevicesW + EnumDisplaySettingsW so newly hot-plugged virtual displays
    // or pre-logon Winlogon displays are always discovered with their exact desktop coordinates!
    DISPLAY_DEVICEW dd = {};
    dd.cb = sizeof(dd);
    for (DWORD dev_idx = 0; EnumDisplayDevicesW(nullptr, dev_idx, &dd, 0); ++dev_idx) {
        if ((dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) &&
            !(dd.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER)) {
            bool already_listed = false;
            for (auto& existing : targets) {
                if (_wcsicmp(existing.device_name.c_str(), dd.DeviceName) == 0) {
                    DEVMODEW dm = {};
                    dm.dmSize = sizeof(dm);
                    if (EnumDisplaySettingsW(dd.DeviceName, ENUM_CURRENT_SETTINGS, &dm) &&
                        dm.dmPelsWidth >= 640 && dm.dmPelsHeight >= 480) {
                        existing.desktop_coords.left   = dm.dmPosition.x;
                        existing.desktop_coords.top    = dm.dmPosition.y;
                        existing.desktop_coords.right  = dm.dmPosition.x + static_cast<LONG>(dm.dmPelsWidth);
                        existing.desktop_coords.bottom = dm.dmPosition.y + static_cast<LONG>(dm.dmPelsHeight);
                        existing.refresh_hz = (dm.dmDisplayFrequency > 1)
                            ? std::clamp<uint32_t>(dm.dmDisplayFrequency, 60, 240)
                            : 60;
                    }
                    already_listed = true;
                    break;
                }
            }
            if (!already_listed) {
                DEVMODEW dm = {};
                dm.dmSize = sizeof(dm);
                if (EnumDisplaySettingsW(dd.DeviceName, ENUM_CURRENT_SETTINGS, &dm) &&
                    dm.dmPelsWidth >= 640 && dm.dmPelsHeight >= 480) {
                    DisplayTargetInfo info{};
                    info.stream_id = static_cast<uint32_t>(targets.size());
                    info.adapter_index = 0;
                    info.output_index = static_cast<uint32_t>(targets.size());
                    info.refresh_hz = (dm.dmDisplayFrequency > 1)
                        ? std::clamp<uint32_t>(dm.dmDisplayFrequency, 60, 240)
                        : 60;
                    info.device_name = dd.DeviceName;
                    info.desktop_coords.left   = dm.dmPosition.x;
                    info.desktop_coords.top    = dm.dmPosition.y;
                    info.desktop_coords.right  = dm.dmPosition.x + static_cast<LONG>(dm.dmPelsWidth);
                    info.desktop_coords.bottom = dm.dmPosition.y + static_cast<LONG>(dm.dmPelsHeight);
                    POINT pt = { dm.dmPosition.x + 1, dm.dmPosition.y + 1 };
                    info.hmonitor = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
                    targets.push_back(info);
                }
            }
        }
        ZeroMemory(&dd, sizeof(dd));
        dd.cb = sizeof(dd);
    }

    // Guarantee at least 1 primary desktop stream even on headless VMs, RDP/Enhanced Sessions, or Winlogon
    if (targets.empty()) {
        DisplayTargetInfo fallback{};
        fallback.stream_id = 0;
        fallback.adapter_index = 0;
        fallback.output_index = 0;
        fallback.refresh_hz = 240;
        fallback.device_name = L"\\\\.\\DISPLAY1";
        int cx = GetSystemMetrics(SM_CXSCREEN);
        int cy = GetSystemMetrics(SM_CYSCREEN);
        fallback.desktop_coords = { 0, 0, (cx >= 640 ? cx : 1920), (cy >= 480 ? cy : 1080) };
        POINT pt = { 1, 1 };
        fallback.hmonitor = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
        targets.push_back(fallback);
    }

    if (out_primary_gpu_name && out_primary_gpu_name->empty() && !targets.empty()) {
        *out_primary_gpu_name = "Windows Display Adapter";
    }

    // If Parsec Virtual Displays are active, use ONLY the Parsec Virtual Displays (up to 3)
    // as requested by the user, completely ignoring host basic/physical monitors to avoid mixing display types!
    auto contains_ci_w = [](const wchar_t* hay, const wchar_t* needle) -> bool {
        if (!hay || !needle || !*needle) return false;
        size_t nlen = std::wcslen(needle);
        for (const wchar_t* p = hay; *p; ++p) {
            if (_wcsnicmp(p, needle, nlen) == 0) return true;
        }
        return false;
    };

    auto is_parsec_target = [&](const DisplayTargetInfo& t) -> bool {
        auto matches_vdd_w = [&](const wchar_t* s) -> bool {
            return contains_ci_w(s, L"Virtual Display Driver") ||
                   contains_ci_w(s, L"IddSampleDriver") ||
                   contains_ci_w(s, L"MttVDD") ||
                   contains_ci_w(s, L"VDD by MTT") ||
                   contains_ci_w(s, L"MTT1337") ||
                   contains_ci_w(s, L"Parsec") ||
                   contains_ci_w(s, L"PSCCDD0");
        };
        const DWORD probe_flags[] = { 0, EDD_GET_DEVICE_INTERFACE_NAME };
        for (DWORD flags : probe_flags) {
            for (DWORD j = 0; j < 8; ++j) {
                DISPLAY_DEVICEW dd_mon = {};
                dd_mon.cb = sizeof(dd_mon);
                if (!EnumDisplayDevicesW(t.device_name.c_str(), j, &dd_mon, flags)) break;
                if (matches_vdd_w(dd_mon.DeviceString) || matches_vdd_w(dd_mon.DeviceID)) {
                    return true;
                }
            }
        }
        DISPLAY_DEVICEW dd_adap = {};
        dd_adap.cb = sizeof(dd_adap);
        for (DWORD d = 0; EnumDisplayDevicesW(nullptr, d, &dd_adap, 0); ++d) {
            if (_wcsicmp(dd_adap.DeviceName, t.device_name.c_str()) == 0) {
                if (matches_vdd_w(dd_adap.DeviceString) || matches_vdd_w(dd_adap.DeviceID)) {
                    return true;
                }
                break;
            }
            ZeroMemory(&dd_adap, sizeof(dd_adap));
            dd_adap.cb = sizeof(dd_adap);
        }
        return false;
    };

    auto is_primary_target = [](const DisplayTargetInfo& t) -> bool {
        if (t.hmonitor) {
            MONITORINFOEXW mi = {};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(t.hmonitor, &mi) && (mi.dwFlags & MONITORINFOF_PRIMARY)) {
                return true;
            }
        }
        return (t.desktop_coords.left == 0 && t.desktop_coords.top == 0);
    };

    size_t native_count = 0;
    size_t parsec_count = 0;
    for (auto& t : targets) {
        bool p = is_parsec_target(t);
        t.is_parsec_vdd = p;
        if (p) ++parsec_count;
        else ++native_count;
        OMNI_LOG_CAP(LOG_LEVEL_DEBUG, "[Display] Enumerated target '%S' coords=(%ld,%ld,%ld,%ld) pri=%d parsec=%d",
                      t.device_name.c_str(),
                      t.desktop_coords.left, t.desktop_coords.top,
                      t.desktop_coords.right, t.desktop_coords.bottom,
                      is_primary_target(t) ? 1 : 0, p ? 1 : 0);
    }

    OMNI_LOG_CAP(LOG_LEVEL_INFO, "[Display] Active outputs: %zu total (%zu native, %zu Parsec Virtual, virtual_only=%d)",
                  targets.size(), native_count, parsec_count, virtual_only ? 1 : 0);

    // In Windows Account Logon (virtual-only) mode, stream ONLY Parsec Virtual Displays whenever at least 1
    // Parsec Virtual Display is attached so the Host's physical/console displays are never mirrored.
    if (virtual_only && parsec_count > 0) {
        std::vector<DisplayTargetInfo> filtered;
        filtered.reserve(parsec_count);
        for (const auto& t : targets) {
            if (is_parsec_target(t)) {
                filtered.push_back(t);
            }
        }
        targets.swap(filtered);
    }

    // Sort targets so Windows Primary Monitor is Stream 0,
    // followed by other displays left-to-right.
    std::sort(targets.begin(), targets.end(), [&](const DisplayTargetInfo& a, const DisplayTargetInfo& b) {
        bool a_pri = is_primary_target(a);
        bool b_pri = is_primary_target(b);
        if (a_pri != b_pri) return a_pri > b_pri;

        bool a_par = is_parsec_target(a);
        bool b_par = is_parsec_target(b);
        if (a_par != b_par) return a_par < b_par;

        if (a.desktop_coords.left != b.desktop_coords.left) {
            return a.desktop_coords.left < b.desktop_coords.left;
        }
        return a.desktop_coords.top < b.desktop_coords.top;
    });
    for (size_t i = 0; i < targets.size(); ++i) {
        targets[i].stream_id = static_cast<uint32_t>(i);
    }

    return targets;
}

} // namespace omni::host
