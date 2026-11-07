#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_5.h>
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

#pragma comment(lib, "windowsapp.lib")

namespace sonic::host {

using Microsoft::WRL::ComPtr;
using namespace std::chrono_literals;

struct DisplayTargetInfo {
    uint32_t stream_id;
    uint32_t adapter_index;
    uint32_t output_index;
    std::wstring device_name;
    RECT desktop_coords;
    HMONITOR hmonitor;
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

// ============================================================================
// Per-Monitor Zero-Copy GPU Display Capturer
// Primary: DXGI Desktop Duplication (IDXGIOutput5::DuplicateOutput1 / IDXGIOutput1::DuplicateOutput)
// Fallback: Windows.Graphics.Capture (Direct3D11CaptureFramePool on HMONITOR) when
//           DXGI returns E_ACCESSDENIED (0x80070005) due to active Duplication or Job Sandbox.
// Both paths copy purely on the GPU into a dedicated D3D11_USAGE_DEFAULT texture.
// ============================================================================
class DxgiDisplayCapturer {
public:
    explicit DxgiDisplayCapturer(const DisplayTargetInfo& info) : info_(info) {}
    ~DxgiDisplayCapturer() { StopWgc(); }

    void SetFrameCallback(FrameCapturedCallback cb) {
        frame_callback_ = std::move(cb);
    }

    bool Initialize() {
        ComPtr<IDXGIFactory1> factory;
        HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(factory.GetAddressOf()));
        if (FAILED(hr)) return false;

        ComPtr<IDXGIAdapter1> adapter;
        hr = factory->EnumAdapters1(info_.adapter_index, adapter.GetAddressOf());
        if (FAILED(hr)) return false;

        D3D_FEATURE_LEVEL feature_levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL created_level;
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;

        hr = D3D11CreateDevice(
            adapter.Get(),
            D3D_DRIVER_TYPE_UNKNOWN,
            nullptr,
            flags,
            feature_levels,
            ARRAYSIZE(feature_levels),
            D3D11_SDK_VERSION,
            d3d_device_.GetAddressOf(),
            &created_level,
            d3d_context_.GetAddressOf());

        if (FAILED(hr)) {
            std::printf("[Stream %u] D3D11CreateDevice failed: 0x%08X\n", info_.stream_id, hr);
            return false;
        }

        // Enable multithread protection on D3D11 device (needed for WGC & NVENC interop)
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(d3d_device_.As(&mt))) {
            mt->SetMultithreadProtected(TRUE);
        }

        if (InitDxgiDuplication()) {
            use_wgc_ = false;
            return true;
        }

        std::printf("[Stream %u] Falling back to zero-copy Windows.Graphics.Capture (Direct3D11CaptureFramePool)...\n",
                    info_.stream_id);
        if (InitWgcCapture()) {
            use_wgc_ = true;
            return true;
        }

        std::printf("[Stream %u] Falling back to Win32 Desktop GDI BitBlt -> D3D11 Texture (VM / Basic Display Mode)...\n",
                    info_.stream_id);
        if (InitGdiFallback()) {
            use_gdi_ = true;
            return true;
        }

        return false;
    }

    void RunCaptureLoop(std::atomic<bool>& running_flag) {
        if (use_gdi_) {
            RunGdiLoop(running_flag);
        } else if (use_wgc_) {
            RunWgcLoop(running_flag);
        } else {
            RunDxgiLoop(running_flag);
        }
    }

    ID3D11Device* GetDevice() const { return d3d_device_.Get(); }
    ID3D11DeviceContext* GetContext() const { return d3d_context_.Get(); }
    ID3D11Texture2D* GetTargetTexture() const { return target_texture_.Get(); }
    uint32_t GetWidth() const { return tex_desc_.Width; }
    uint32_t GetHeight() const { return tex_desc_.Height; }
    uint64_t GetFrameCount() const { return frame_counter_.load(); }
    const DisplayTargetInfo& GetInfo() const { return info_; }

private:
    bool AllocateTargetTexture(UINT width, UINT height) {
        target_texture_.Reset();
        ZeroMemory(&tex_desc_, sizeof(tex_desc_));
        tex_desc_.Width = width;
        tex_desc_.Height = height;
        tex_desc_.MipLevels = 1;
        tex_desc_.ArraySize = 1;
        tex_desc_.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        tex_desc_.SampleDesc.Count = 1;
        tex_desc_.Usage = D3D11_USAGE_DEFAULT;
        tex_desc_.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        tex_desc_.CPUAccessFlags = 0;
        tex_desc_.MiscFlags = 0;

        HRESULT hr = d3d_device_->CreateTexture2D(&tex_desc_, nullptr, target_texture_.GetAddressOf());
        if (FAILED(hr)) {
            std::printf("[Stream %u] CreateTexture2D failed: 0x%08X\n", info_.stream_id, hr);
            return false;
        }
        return true;
    }

    bool InitDxgiDuplication() {
        duplication_.Reset();

        ComPtr<IDXGIDevice> dxgi_device;
        if (FAILED(d3d_device_.As(&dxgi_device))) return false;

        ComPtr<IDXGIAdapter> adapter;
        if (FAILED(dxgi_device->GetAdapter(adapter.GetAddressOf()))) return false;

        ComPtr<IDXGIOutput> output;
        if (FAILED(adapter->EnumOutputs(info_.output_index, output.GetAddressOf()))) return false;

        HRESULT hr = E_FAIL;

        // Try IDXGIOutput5::DuplicateOutput1 first
        ComPtr<IDXGIOutput5> output5;
        if (SUCCEEDED(output.As(&output5))) {
            const DXGI_FORMAT formats[] = { DXGI_FORMAT_B8G8R8A8_UNORM };
            hr = output5->DuplicateOutput1(
                d3d_device_.Get(), 0, ARRAYSIZE(formats), formats, duplication_.GetAddressOf());
        }

        // Fallback to IDXGIOutput1::DuplicateOutput
        if (FAILED(hr)) {
            ComPtr<IDXGIOutput1> output1;
            if (SUCCEEDED(output.As(&output1))) {
                hr = output1->DuplicateOutput(d3d_device_.Get(), duplication_.GetAddressOf());
            }
        }

        if (FAILED(hr)) {
            std::printf("[Stream %u] DXGI DuplicateOutput status: 0x%08X\n", info_.stream_id, hr);
            return false;
        }

        DXGI_OUTDUPL_DESC dupl_desc = {};
        duplication_->GetDesc(&dupl_desc);

        if (!AllocateTargetTexture(dupl_desc.ModeDesc.Width, dupl_desc.ModeDesc.Height)) {
            return false;
        }

        std::lock_guard<std::mutex> lock(console_mutex_);
        std::printf("[Stream %u] Initialized DXGI Duplication (%ux%u @ %u/%u Hz) -> GPU Texture %p\n",
                    info_.stream_id,
                    tex_desc_.Width,
                    tex_desc_.Height,
                    dupl_desc.ModeDesc.RefreshRate.Numerator,
                    dupl_desc.ModeDesc.RefreshRate.Denominator,
                    static_cast<void*>(target_texture_.Get()));
        return true;
    }

    bool InitWgcCapture() {
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
        } catch (...) {
            // Apartment already initialized on this thread
        }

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
                std::printf("[Stream %u] WGC CreateForMonitor failed: 0x%08X\n", info_.stream_id, hr);
                return false;
            }

            auto size = item.Size();
            if (!AllocateTargetTexture(static_cast<UINT>(size.Width), static_cast<UINT>(size.Height))) {
                return false;
            }

            ComPtr<IDXGIDevice> dxgi_device;
            if (FAILED(d3d_device_.As(&dxgi_device))) return false;

            winrt::com_ptr<::IInspectable> inspectable_device;
            hr = CreateDirect3D11DeviceFromDXGIDevice(dxgi_device.Get(), inspectable_device.put());
            if (FAILED(hr)) return false;

            auto winrt_d3d_device = inspectable_device.as<
                winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();

            wgc_item_ = item;
            wgc_frame_pool_ = winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
                winrt_d3d_device,
                winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                2,
                size);

            wgc_session_ = wgc_frame_pool_.CreateCaptureSession(wgc_item_);
            wgc_frame_arrived_revoker_ = wgc_frame_pool_.FrameArrived(
                winrt::auto_revoke,
                [this](auto&& sender, auto&&) {
                    auto frame = sender.TryGetNextFrame();
                    if (!frame) return;

                    auto surface = frame.Surface();
                    auto access = surface.as<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                    ComPtr<ID3D11Texture2D> acquired_tex;
                    if (SUCCEEDED(access->GetInterface(__uuidof(ID3D11Texture2D),
                                                       reinterpret_cast<void**>(acquired_tex.GetAddressOf())))) {
                        int64_t sys_qpc = frame.SystemRelativeTime().count(); // 100ns units
                        OnGpuTextureAcquired(acquired_tex.Get(), sys_qpc, 0);
                    }
                });

            wgc_session_.StartCapture();

            std::lock_guard<std::mutex> lock(console_mutex_);
            std::printf("[Stream %u] Initialized Zero-Copy WGC (%ux%u) -> GPU Texture %p\n",
                        info_.stream_id,
                        tex_desc_.Width,
                        tex_desc_.Height,
                        static_cast<void*>(target_texture_.Get()));
            return true;
        } catch (const winrt::hresult_error& ex) {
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

    void CaptureDesktopViaGdiToTexture() {
        UINT w = tex_desc_.Width;
        UINT h = tex_desc_.Height;
        if (w == 0 || h == 0) return;

        // Ensure capture thread is attached to the active input desktop (Default or UAC Secure Desktop)
        SwitchThreadToInputDesktop();

        HDC hdc_screen = GetDC(nullptr);
        HDC hdc_mem = CreateCompatibleDC(hdc_screen);

        BITMAPINFO bmi = {};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = static_cast<LONG>(w);
        bmi.bmiHeader.biHeight = -static_cast<LONG>(h); // Top-down DIB
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* dib_pixels = nullptr;
        HBITMAP hbm = CreateDIBSection(hdc_screen, &bmi, DIB_RGB_COLORS, &dib_pixels, nullptr, 0);
        HGDIOBJ old_obj = SelectObject(hdc_mem, hbm);

        // Use SRCCOPY without CAPTUREBLT and without baking a duplicate cursor icon so the cursor never flickers
        BitBlt(hdc_mem, 0, 0, static_cast<int>(w), static_cast<int>(h),
               hdc_screen, info_.desktop_coords.left, info_.desktop_coords.top, SRCCOPY);

        if (dib_pixels) {
            d3d_context_->UpdateSubresource(target_texture_.Get(), 0, nullptr, dib_pixels, w * 4, 0);
        }

        SelectObject(hdc_mem, old_obj);
        DeleteObject(hbm);
        DeleteDC(hdc_mem);
        ReleaseDC(nullptr, hdc_screen);
    }

    void RunGdiLoop(std::atomic<bool>& running_flag) {
        last_capture_us_ = QpcClock::NowMicroseconds();
        UINT w = tex_desc_.Width;
        UINT h = tex_desc_.Height;

        while (running_flag.load(std::memory_order_relaxed)) {
            int64_t start_us = QpcClock::NowMicroseconds();
            CaptureDesktopViaGdiToTexture();

            uint64_t count = ++frame_counter_;
            if (frame_callback_) {
                frame_callback_(
                    info_.stream_id,
                    d3d_device_.Get(),
                    d3d_context_.Get(),
                    target_texture_.Get(),
                    w,
                    h,
                    count,
                    static_cast<uint64_t>(start_us));
            }

            int64_t elapsed_us = QpcClock::NowMicroseconds() - start_us;
            if (elapsed_us < 16666) {
                std::this_thread::sleep_for(std::chrono::microseconds(16666 - elapsed_us));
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
            wgc_item_ = nullptr;
        } catch (...) {}
    }

    void OnGpuTextureAcquired(ID3D11Texture2D* acquired_texture, int64_t present_qpc, uint32_t dirty_bytes) {
        int64_t now_us = QpcClock::NowMicroseconds();
        double loop_delta_ms = static_cast<double>(now_us - last_capture_us_) / 1000.0;
        double dwm_delta_ms = 0.0;
        if (last_present_qpc_ > 0 && present_qpc > last_present_qpc_) {
            // If using WGC, SystemRelativeTime is in 100ns ticks; if DXGI, QPC ticks
            if (use_wgc_) {
                dwm_delta_ms = static_cast<double>(present_qpc - last_present_qpc_) / 10'000.0;
            } else {
                dwm_delta_ms = QpcClock::TicksToMilliseconds(present_qpc - last_present_qpc_);
            }
        }

        last_capture_us_ = now_us;
        last_present_qpc_ = present_qpc;

        // Pure GPU-to-GPU copy into our dedicated NVENC-ready D3D11_USAGE_DEFAULT texture
        d3d_context_->CopyResource(target_texture_.Get(), acquired_texture);
        uint64_t count = ++frame_counter_;

        if (frame_callback_) {
            frame_callback_(
                info_.stream_id,
                d3d_device_.Get(),
                d3d_context_.Get(),
                target_texture_.Get(),
                tex_desc_.Width,
                tex_desc_.Height,
                count,
                static_cast<uint64_t>(now_us));
        }

        if (count <= 5 || count % 30 == 0) {
            std::lock_guard<std::mutex> lock(console_mutex_);
            std::printf(
                "[Stream %u | %ux%u] Frame #%05llu | QPC: %lld us | "
                "Capture Delta: %6.2f ms | DWM Delta: %6.2f ms | DirtyBytes: %u | GPU Tex: %p\n",
                info_.stream_id,
                tex_desc_.Width,
                tex_desc_.Height,
                static_cast<unsigned long long>(count),
                static_cast<long long>(now_us),
                loop_delta_ms,
                dwm_delta_ms,
                dirty_bytes,
                static_cast<void*>(target_texture_.Get()));
        }
    }

    void RunWgcLoop(std::atomic<bool>& running_flag) {
        last_capture_us_ = QpcClock::NowMicroseconds();
        while (running_flag.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(16ms);
        }
        StopWgc();
    }

    void RunDxgiLoop(std::atomic<bool>& running_flag) {
        last_capture_us_ = QpcClock::NowMicroseconds();
        last_present_qpc_ = 0;

        while (running_flag.load(std::memory_order_relaxed)) {
            DXGI_OUTDUPL_FRAME_INFO frame_info = {};
            ComPtr<IDXGIResource> desktop_resource;

            HRESULT hr = duplication_->AcquireNextFrame(33, &frame_info, desktop_resource.GetAddressOf());

            if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
                // Keep sending lightweight refresh frames (~15 FPS when static) from the existing
                // GPU target_texture_ so the Client always converges to the latest screen state
                // without mixing GDI frames (which would cause the cursor to flash)
                if (frame_counter_.load(std::memory_order_relaxed) > 0 && frame_callback_) {
                    int64_t now_us = QpcClock::NowMicroseconds();
                    if (now_us - last_capture_us_ >= 66'000) {
                        last_capture_us_ = now_us;
                        uint64_t count = ++frame_counter_;
                        frame_callback_(
                            info_.stream_id,
                            d3d_device_.Get(),
                            d3d_context_.Get(),
                            target_texture_.Get(),
                            tex_desc_.Width,
                            tex_desc_.Height,
                            count,
                            static_cast<uint64_t>(now_us));
                    }
                }
                continue;
            }

            if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL) {
                // When UAC elevation prompt appears, Windows switches to the Secure Desktop (Winlogon)
                // and revokes DXGI output duplication on the Default desktop.
                SwitchThreadToInputDesktop();
                if (!InitDxgiDuplication()) {
                    // Fall back to capturing the live Secure Desktop (UAC prompt) via GDI
                    // so the remote client sees and can interact with the UAC prompt
                    CaptureDesktopViaGdiToTexture();
                    uint64_t count = ++frame_counter_;
                    int64_t now_us = QpcClock::NowMicroseconds();
                    if (frame_callback_) {
                        frame_callback_(
                            info_.stream_id,
                            d3d_device_.Get(),
                            d3d_context_.Get(),
                            target_texture_.Get(),
                            tex_desc_.Width,
                            tex_desc_.Height,
                            count,
                            static_cast<uint64_t>(now_us));
                    }
                    std::this_thread::sleep_for(33ms);
                }
                continue;
            }

            if (FAILED(hr)) {
                std::printf("[Stream %u] AcquireNextFrame error: 0x%08X\n", info_.stream_id, hr);
                std::this_thread::sleep_for(50ms);
                continue;
            }

            if (desktop_resource) {
                ComPtr<ID3D11Texture2D> acquired_texture;
                if (SUCCEEDED(desktop_resource.As(&acquired_texture))) {
                    OnGpuTextureAcquired(
                        acquired_texture.Get(),
                        frame_info.LastPresentTime.QuadPart,
                        frame_info.TotalMetadataBufferSize);
                }
            }

            duplication_->ReleaseFrame();
        }
    }

    DisplayTargetInfo info_;
    bool use_wgc_ = false;
    bool use_gdi_ = false;
    ComPtr<ID3D11Device> d3d_device_;
    ComPtr<ID3D11DeviceContext> d3d_context_;
    ComPtr<IDXGIOutputDuplication> duplication_;
    ComPtr<ID3D11Texture2D> target_texture_;
    D3D11_TEXTURE2D_DESC tex_desc_{};

    // WGC state
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem wgc_item_{ nullptr };
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool wgc_frame_pool_{ nullptr };
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession wgc_session_{ nullptr };
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::FrameArrived_revoker wgc_frame_arrived_revoker_;

    int64_t last_capture_us_ = 0;
    int64_t last_present_qpc_ = 0;
    std::atomic<uint64_t> frame_counter_{0};
    FrameCapturedCallback frame_callback_;
    static inline std::mutex console_mutex_;
};

// Helper: Enumerate all active Desktop Outputs across DXGI Adapters
// Supports both Physical NVIDIA/AMD/Intel GPUs and Virtual Machine (Hyper-V / VMware / VirtualBox / WARP) adapters!
inline std::vector<DisplayTargetInfo> EnumerateActiveOutputs(std::string* out_primary_gpu_name = nullptr) {
    std::vector<DisplayTargetInfo> targets;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(factory.GetAddressOf())))) {
        return targets;
    }

    uint32_t stream_counter = 0;

    // Pass 0 = Hardware GPUs first; Pass 1 = Software / VM Basic Render adapters if Pass 0 found 0 outputs
    for (int pass = 0; pass < 2 && targets.empty(); ++pass) {
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT adapter_idx = 0; factory->EnumAdapters1(adapter_idx, adapter.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++adapter_idx) {
            DXGI_ADAPTER_DESC1 adapter_desc = {};
            adapter->GetDesc1(&adapter_desc);

            bool is_software = (adapter_desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
            if (pass == 0 && is_software) continue;
            if (pass == 1 && !is_software) continue;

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
                info.device_name = out_desc.DeviceName;
                info.desktop_coords = out_desc.DesktopCoordinates;
                info.hmonitor = out_desc.Monitor;
                targets.push_back(info);
            }
        }
    }

    // Ultimate VM Fallback: If EnumOutputs returned 0 on the VM's display driver,
    // enumerate active Win32 HMONITORs via EnumDisplayMonitors and bind to Adapter 0!
    if (targets.empty()) {
        if (out_primary_gpu_name && out_primary_gpu_name->empty()) {
            *out_primary_gpu_name = "Virtual Machine Display Adapter";
        }
        EnumDisplayMonitors(
            nullptr,
            nullptr,
            [](HMONITOR hmon, HDC, LPRECT, LPARAM lparam) -> BOOL {
                auto* list = reinterpret_cast<std::vector<DisplayTargetInfo>*>(lparam);
                MONITORINFOEXW mi = {};
                mi.cbSize = sizeof(mi);
                if (GetMonitorInfoW(hmon, &mi)) {
                    DisplayTargetInfo info{};
                    info.stream_id = static_cast<uint32_t>(list->size());
                    info.adapter_index = 0;
                    info.output_index = static_cast<uint32_t>(list->size());
                    info.device_name = mi.szDevice;
                    info.desktop_coords = mi.rcMonitor;
                    info.hmonitor = hmon;
                    list->push_back(info);
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&targets));
    }

    return targets;
}

} // namespace sonic::host
