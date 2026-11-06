#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "dxgi_capturer.hpp"
#include "nvenc_encoder.hpp"
#include "protocol.h"
#include "time_utils.h"
#include "udp_streamer.hpp"
#include "vdd_manager.hpp"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")

using namespace std::chrono_literals;
using namespace sonic;
using namespace sonic::host;

static std::atomic<bool> g_running{true};

static BOOL WINAPI ConsoleCtrlHandler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT || ctrl_type == CTRL_CLOSE_EVENT) {
        g_running.store(false);
        return TRUE;
    }
    return FALSE;
}

int main(int argc, char* argv[]) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    std::string client_ip = "127.0.0.1";
    uint16_t video_port = DEFAULT_VIDEO_UDP_PORT;
    uint16_t input_port = DEFAULT_INPUT_UDP_PORT;
    uint32_t bitrate_mbps = 15;
    int duration_seconds = 0; // 0 = run until Ctrl+C

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--client-ip" && i + 1 < argc) {
            client_ip = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            video_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        } else if (arg == "--input-port" && i + 1 < argc) {
            input_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        } else if (arg == "--bitrate" && i + 1 < argc) {
            bitrate_mbps = static_cast<uint32_t>(std::stoi(argv[++i]));
        } else if (arg == "--duration" && i + 1 < argc) {
            duration_seconds = std::stoi(argv[++i]);
        }
    }

    std::printf("====================================================================\n");
    std::printf("  Sonic_VD Host: Multi-Monitor Zero-Copy DXGI/WGC -> NVENC -> UDP   \n");
    std::printf("====================================================================\n");

    // 1. Enumerate Displays & Hot-Plug Parsec VDD if fewer than 2 monitors are active
    ParsecVddManager vdd_manager;
    auto outputs = EnumerateActiveOutputs();
    std::printf("[Host] Detected %zu active desktop display(s).\n", outputs.size());

    if (outputs.size() < 2) {
        std::printf("[Host] Fewer than 2 displays found. Attempting to hot-plug virtual display via Parsec VDD...\n");
        if (vdd_manager.Initialize()) {
            int needed = 2 - static_cast<int>(outputs.size());
            for (int i = 0; i < needed; ++i) {
                vdd_manager.AddVirtualDisplay(1920, 1080, 60);
            }
            outputs = EnumerateActiveOutputs();
            std::printf("[Host] Re-enumerated %zu active desktop display(s).\n", outputs.size());
        }
    }

    if (outputs.empty()) {
        std::printf("[Error] No active DXGI outputs found.\n");
        return 1;
    }

    size_t num_streams = std::min<size_t>(outputs.size(), 2);

    // 2. Initialize Peripheral Manager (ViGEmBus Gamepads, WASAPI Mic Sink, Shared Webcam, USB/IP)
    HostPeripheralManager peripheral_mgr;
    peripheral_mgr.Initialize();

    // 3. Initialize Multiplexed UDP Network Engine
    HostNetworkEngine net_engine;
    net_engine.SetPeripheralManager(&peripheral_mgr);
    if (!net_engine.Initialize(client_ip, video_port, input_port)) {
        std::printf("[Error] Failed to initialize UDP Network Engine.\n");
        return 1;
    }

    // 3. Initialize Per-Monitor Capturers & Hardware NVENC Encoders
    std::vector<std::unique_ptr<DxgiDisplayCapturer>> capturers;
    std::vector<std::unique_ptr<NvencD3D11Encoder>> encoders;
    TopologyPacket topo = {};
    std::memcpy(topo.magic, "SNVD", 4);

    for (size_t i = 0; i < num_streams; ++i) {
        auto cap = std::make_unique<DxgiDisplayCapturer>(outputs[i]);
        if (!cap->Initialize()) {
            continue;
        }

        uint32_t sid = static_cast<uint32_t>(capturers.size());
        auto enc = std::make_unique<NvencD3D11Encoder>(sid);

        if (enc->Initialize(
                cap->GetDevice(),
                cap->GetTargetTexture(),
                cap->GetWidth(),
                cap->GetHeight(),
                60,
                bitrate_mbps * 1'000'000)) {

            NvencD3D11Encoder* enc_ptr = enc.get();
            enc->SetPacketCallback([&net_engine](
                uint32_t stream_id,
                const uint8_t* data,
                size_t size,
                uint64_t frame_id,
                uint64_t capture_qpc_us,
                bool is_keyframe) {
                net_engine.SendVideoFrame(stream_id, data, size, frame_id, capture_qpc_us, is_keyframe);
            });

            cap->SetFrameCallback([enc_ptr](
                uint32_t /*stream_id*/,
                ID3D11Device* /*device*/,
                ID3D11DeviceContext* /*context*/,
                ID3D11Texture2D* /*gpu_texture*/,
                uint32_t /*width*/,
                uint32_t /*height*/,
                uint64_t frame_id,
                uint64_t capture_qpc_us) {
                enc_ptr->EncodeFrame(frame_id, capture_qpc_us);
            });

            encoders.push_back(std::move(enc));
        }

        // Populate topology descriptor for this monitor
        const auto& info = cap->GetInfo();
        MonitorDescriptor& md = topo.monitors[topo.num_monitors++];
        md.stream_id = static_cast<uint8_t>(sid);
        md.desktop_left = info.desktop_coords.left;
        md.desktop_top = info.desktop_coords.top;
        md.width = static_cast<int32_t>(cap->GetWidth());
        md.height = static_cast<int32_t>(cap->GetHeight());

        capturers.push_back(std::move(cap));
    }

    if (capturers.empty()) {
        std::printf("[Error] Failed to initialize any display capturers.\n");
        return 1;
    }

    net_engine.UpdateTopology(topo);
    net_engine.SetForceIdrCallback([&encoders]() {
        for (auto& enc : encoders) {
            if (enc) enc->ForceIdr();
        }
    });
    net_engine.BroadcastTopology();

    // 4. Spawn Concurrent High-Priority Capture + NVENC Threads
    std::vector<std::thread> capture_threads;
    std::printf("\n[Run] Streaming %zu monitor(s) concurrently. Press Ctrl+C to stop.\n\n", capturers.size());

    for (auto& cap : capturers) {
        capture_threads.emplace_back([&cap]() {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            cap->RunCaptureLoop(g_running);
        });
    }

    auto start_time = std::chrono::steady_clock::now();
    while (g_running.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(100ms);
        if (duration_seconds > 0) {
            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now() - start_time).count();
            if (elapsed >= duration_seconds) {
                g_running.store(false);
                break;
            }
        }
    }

    for (auto& t : capture_threads) {
        if (t.joinable()) t.join();
    }

    std::printf("\n====================================================================\n");
    std::printf("[Summary] Host Pipeline Clean Shutdown:\n");
    for (size_t i = 0; i < capturers.size(); ++i) {
        uint64_t enc_frames = (i < encoders.size() && encoders[i]) ? encoders[i]->GetEncodedFrames() : 0;
        double enc_mb = (i < encoders.size() && encoders[i])
            ? static_cast<double>(encoders[i]->GetTotalBytes()) / (1024.0 * 1024.0)
            : 0.0;
        std::printf("  -> Stream %zu: Captured=%llu frames | NVENC Encoded=%llu frames (%.2f MB)\n",
                    i,
                    static_cast<unsigned long long>(capturers[i]->GetFrameCount()),
                    static_cast<unsigned long long>(enc_frames),
                    enc_mb);
    }
    std::printf("  -> Network: Sent %llu UDP data packets + %llu FEC parity packets (%.2f MB total)\n",
                static_cast<unsigned long long>(net_engine.GetPacketsSent()),
                static_cast<unsigned long long>(net_engine.GetFecPacketsSent()),
                static_cast<double>(net_engine.GetBytesSent()) / (1024.0 * 1024.0));
    std::printf("  -> Peripherals: Gamepad=%llu pkts | Mic Audio=%llu pkts | Webcam=%llu frames\n",
                static_cast<unsigned long long>(peripheral_mgr.GetGamepadPackets()),
                static_cast<unsigned long long>(peripheral_mgr.GetMicPackets()),
                static_cast<unsigned long long>(peripheral_mgr.GetWebcamFrames()));
    std::printf("====================================================================\n");

    return 0;
}
