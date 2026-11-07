#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <commctrl.h>
#include <iphlpapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "debug_console.hpp"
#include "desktop_utils.hpp"
#include "dxgi_capturer.hpp"
#include "nvenc_encoder.hpp"
#include "protocol.h"
#include "time_utils.h"
#include "udp_streamer.hpp"
#include "vdd_manager.hpp"
#include "startup_manager.hpp"
#include "version.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

using namespace std::chrono_literals;
using namespace sonic;
using namespace sonic::host;

static std::atomic<bool> g_running{true};
static HWND g_host_hwnd = nullptr;
static HWND g_lbl_status = nullptr;
static HWND g_lbl_stats = nullptr;
static HWND g_chk_console = nullptr;
static HWND g_chk_startup = nullptr;

// Helper to determine the Host PC's primary LAN IPv4 address
static std::string GetLocalLanIp() {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == INVALID_SOCKET) return "127.0.0.1";

    sockaddr_in remote = {};
    remote.sin_family = AF_INET;
    remote.sin_port = htons(53);
    inet_pton(AF_INET, "8.8.8.8", &remote.sin_addr);

    std::string ip = "127.0.0.1";
    if (connect(s, reinterpret_cast<const sockaddr*>(&remote), sizeof(remote)) == 0) {
        sockaddr_in local = {};
        int len = sizeof(local);
        if (getsockname(s, reinterpret_cast<sockaddr*>(&local), &len) == 0) {
            char buf[INET_ADDRSTRLEN] = {};
            if (inet_ntop(AF_INET, &local.sin_addr, buf, sizeof(buf))) {
                ip = buf;
            }
        }
    }
    closesocket(s);
    return ip;
}

static std::string GetHostComputerName() {
    char buf[64] = "SONIC-HOST";
    DWORD sz = sizeof(buf);
    GetComputerNameA(buf, &sz);
    return std::string(buf);
}

static std::string GenerateAccessCode() {
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<int> dist(100000, 999999);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%06d", dist(gen));
    return std::string(buf);
}

static BOOL WINAPI ConsoleCtrlHandler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT || ctrl_type == CTRL_CLOSE_EVENT) {
        g_running.store(false);
        if (g_host_hwnd) PostMessageA(g_host_hwnd, WM_CLOSE, 0, 0);
        return TRUE;
    }
    return FALSE;
}

struct HostDashboardInfo {
    std::string hostname;
    std::string lan_ip;
    std::string access_code;
    std::string gpu_name;
    uint16_t input_port = DEFAULT_INPUT_UDP_PORT;
    size_t monitor_count = 0;
};

static HostDashboardInfo g_dash_info;
static HFONT g_font_header = nullptr;
static HFONT g_font_code = nullptr;
static HFONT g_font_body = nullptr;

static sonic::host::HostNetworkEngine* g_net_engine_ptr = nullptr;

struct HostStreamPipeline {
    std::mutex pipeline_mutex;
    std::vector<std::unique_ptr<DxgiDisplayCapturer>> capturers;
    std::vector<std::unique_ptr<NvencD3D11Encoder>> encoders;
    std::vector<std::thread> capture_threads;
    TopologyPacket topo = {};
    sonic::host::HostNetworkEngine* net_engine = nullptr;
    uint32_t bitrate_mbps = 15;
    std::string gpu_name;

    void Initialize(sonic::host::HostNetworkEngine* engine, uint32_t bitrate, const std::string& gpu) {
        net_engine = engine;
        bitrate_mbps = bitrate;
        gpu_name = gpu;
        std::memcpy(topo.magic, "SNVD", 4);
    }

    void EnsureStreams(size_t target_count) {
        std::lock_guard<std::mutex> lock(pipeline_mutex);
        target_count = std::clamp<size_t>(target_count, 1, 4);
        if (target_count <= capturers.size()) return;

        std::printf("[Pipeline] Client requested %zu monitor(s); currently running %zu. Provisioning displays...\n",
                    target_count, capturers.size());

        int cur_count = static_cast<int>(capturers.size());
        if (target_count > cur_count) {
            ParsecVddManager::Instance().EnsureDisplays(static_cast<int>(target_count), cur_count);
            std::this_thread::sleep_for(800ms);
        }

        auto outputs = EnumerateActiveOutputs(&gpu_name);
        size_t available = std::min<size_t>(outputs.size(), 4);
        if (available <= capturers.size()) return;

        for (size_t i = capturers.size(); i < available && capturers.size() < target_count; ++i) {
            auto cap = std::make_unique<DxgiDisplayCapturer>(outputs[i]);
            if (!cap->Initialize()) continue;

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
                enc->SetPacketCallback([this](
                    uint32_t stream_id,
                    const uint8_t* data,
                    size_t size,
                    uint64_t frame_id,
                    uint64_t capture_qpc_us,
                    bool is_keyframe) {
                    if (net_engine) {
                        net_engine->SendVideoFrame(stream_id, data, size, frame_id, capture_qpc_us, is_keyframe);
                    }
                });

                cap->SetFrameCallback([enc_ptr](
                    uint32_t, ID3D11Device*, ID3D11DeviceContext*, ID3D11Texture2D*,
                    uint32_t, uint32_t, uint64_t frame_id, uint64_t capture_qpc_us) {
                    enc_ptr->EncodeFrame(frame_id, capture_qpc_us);
                });

                encoders.push_back(std::move(enc));
            } else {
                continue;
            }

            const auto& info = cap->GetInfo();
            MonitorDescriptor& md = topo.monitors[topo.num_monitors++];
            md.stream_id = static_cast<uint8_t>(sid);
            md.desktop_left = info.desktop_coords.left;
            md.desktop_top = info.desktop_coords.top;
            md.width = static_cast<int32_t>(cap->GetWidth());
            md.height = static_cast<int32_t>(cap->GetHeight());

            DxgiDisplayCapturer* cap_ptr = cap.get();
            capture_threads.emplace_back([cap_ptr]() {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
                cap_ptr->RunCaptureLoop(g_running);
            });

            capturers.push_back(std::move(cap));
            std::printf("[Pipeline] Dynamically streaming monitor %u (%dx%d at %d,%d) to Client!\n",
                        sid, md.width, md.height, md.desktop_left, md.desktop_top);
        }

        if (net_engine) {
            net_engine->UpdateTopology(topo);
            net_engine->BroadcastTopology();
            for (auto& enc : encoders) {
                if (enc) enc->ForceIdr();
            }
        }
    }

    size_t GetActiveStreamsCount() {
        std::lock_guard<std::mutex> lock(pipeline_mutex);
        return capturers.size();
    }

    uint64_t GetTotalEncodedFrames() {
        std::lock_guard<std::mutex> lock(pipeline_mutex);
        uint64_t total = 0;
        for (auto& e : encoders) {
            if (e) total += e->GetEncodedFrames();
        }
        return total;
    }

    void ForceIdrAll() {
        std::lock_guard<std::mutex> lock(pipeline_mutex);
        for (auto& enc : encoders) {
            if (enc) enc->ForceIdr();
        }
    }

    void StopAll() {
        std::lock_guard<std::mutex> lock(pipeline_mutex);
        g_running.store(false);
        for (auto& t : capture_threads) {
            if (t.joinable()) t.join();
        }
        capture_threads.clear();
        encoders.clear();
        capturers.clear();
    }
};

static HostStreamPipeline* g_pipeline_ptr = nullptr;

static LRESULT CALLBACK HostDashboardWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
        case WM_CREATE: {
            g_font_header = CreateFontA(22, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, "Segoe UI");
            g_font_code   = CreateFontA(28, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, "Consolas");
            g_font_body   = CreateFontA(15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, "Segoe UI");

            HWND title = CreateWindowExA(0, "STATIC", "Sonic_VD Host Server v" SONIC_VD_VERSION_STR " - Ready for Connections",
                                         WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 22, 16, 470, 28, hwnd, nullptr, nullptr, nullptr);
            SendMessageA(title, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_header), TRUE);

            HWND grp_conn = CreateWindowExA(0, "BUTTON", "Host Connection Details (Share with Client or Auto-Discover on LAN)",
                                            WS_CHILD | WS_VISIBLE | BS_GROUPBOX, 20, 52, 470, 155, hwnd, nullptr, nullptr, nullptr);
            SendMessageA(grp_conn, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_body), TRUE);

            std::string line1 = "Host Computer Name:   " + g_dash_info.hostname;
            std::string line2 = "Host LAN IP Address:  " + g_dash_info.lan_ip + "  (Port " + std::to_string(g_dash_info.input_port) + ")";
            std::string line3 = "Display & Encoder:    " + std::to_string(g_dash_info.monitor_count) + " Display(s) on " + g_dash_info.gpu_name;

            HWND l1 = CreateWindowExA(0, "STATIC", line1.c_str(), WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 36, 78, 435, 20, hwnd, nullptr, nullptr, nullptr);
            HWND l2 = CreateWindowExA(0, "STATIC", line2.c_str(), WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 36, 102, 435, 20, hwnd, nullptr, nullptr, nullptr);
            HWND l3 = CreateWindowExA(0, "STATIC", line3.c_str(), WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 36, 126, 435, 20, hwnd, nullptr, nullptr, nullptr);
            SendMessageA(l1, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_body), TRUE);
            SendMessageA(l2, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_body), TRUE);
            SendMessageA(l3, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_body), TRUE);

            HWND lbl_pin_title = CreateWindowExA(0, "STATIC", "Session Access PIN:", WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 36, 162, 150, 24, hwnd, nullptr, nullptr, nullptr);
            SendMessageA(lbl_pin_title, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_body), TRUE);

            HWND lbl_pin = CreateWindowExA(0, "STATIC", g_dash_info.access_code.c_str(), WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 195, 155, 200, 34, hwnd, nullptr, nullptr, nullptr);
            SendMessageA(lbl_pin, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_code), TRUE);

            // Live Telemetry Group
            HWND grp_stat = CreateWindowExA(0, "BUTTON", "Live Streaming && Peripheral Status",
                                            WS_CHILD | WS_VISIBLE | BS_GROUPBOX, 20, 218, 470, 96, hwnd, nullptr, nullptr, nullptr);
            SendMessageA(grp_stat, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_body), TRUE);

            g_lbl_status = CreateWindowExA(0, "STATIC", "Status: Listening for Client on UDP :48011 (Broadcasting LAN Beacon on :48012)...",
                                           WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 36, 244, 440, 22, hwnd, nullptr, nullptr, nullptr);
            g_lbl_stats  = CreateWindowExA(0, "STATIC", "Frames Encoded: 0  |  Network Sent: 0.00 MB  |  Peripherals Active: Ready",
                                           WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 36, 272, 440, 22, hwnd, nullptr, nullptr, nullptr);
            SendMessageA(g_lbl_status, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_body), TRUE);
            SendMessageA(g_lbl_stats, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_body), TRUE);

            // Startup Checkbox (Boot before login)
            g_chk_startup = CreateWindowExA(0, "BUTTON", "Run Host at Windows Startup (Boot before login)",
                                             WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                             22, 326, 320, 24, hwnd, reinterpret_cast<HMENU>(1004), nullptr, nullptr);
            SendMessageA(g_chk_startup, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_body), TRUE);
            SendMessageA(g_chk_startup, BM_SETCHECK, HostStartupManager::IsStartupEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);

            // Disconnect & Unlock Local Console Button
            HWND btn_disconnect = CreateWindowExA(0, "BUTTON", "Disconnect & Lock",
                                                  WS_CHILD | WS_VISIBLE,
                                                  350, 324, 140, 26, hwnd, reinterpret_cast<HMENU>(1003), nullptr, nullptr);
            SendMessage(btn_disconnect, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_body), TRUE);

            // Toggleable Debug Console (CMD) Checkbox (No Taskbar Icon)
            g_chk_console = CreateWindowExA(0, "BUTTON", "Show Debug Console Window (CMD Output)",
                                            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                            22, 356, 320, 24, hwnd, reinterpret_cast<HMENU>(1002), nullptr, nullptr);
            SendMessageA(g_chk_console, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_body), TRUE);
            SendMessageA(g_chk_console, BM_SETCHECK, DebugConsole::IsVisible() ? BST_CHECKED : BST_UNCHECKED, 0);

            DebugConsole::SetCloseCallback([](bool visible) {
                if (g_chk_console) {
                    SendMessageA(g_chk_console, BM_SETCHECK, visible ? BST_CHECKED : BST_UNCHECKED, 0);
                }
            });

            HWND btn_stop = CreateWindowExA(0, "BUTTON", "Stop Host Server",
                                            WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                                            350, 354, 140, 28, hwnd, reinterpret_cast<HMENU>(1001), nullptr, nullptr);
            SendMessageA(btn_stop, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_body), TRUE);
            return 0;
        }
        case WM_COMMAND:
            if (LOWORD(wparam) == 1001) {
                g_running.store(false);
                DestroyWindow(hwnd);
            } else if (LOWORD(wparam) == 1002) {
                bool show = (SendMessageA(g_chk_console, BM_GETCHECK, 0, 0) == BST_CHECKED);
                DebugConsole::SetVisible(show);
            } else if (LOWORD(wparam) == 1003) {
                // Disconnect remote client locally from Host Server Dashboard.
                // The local user remains right here on their desktop - DO NOT call LockWorkStation()!
                if (g_net_engine_ptr) {
                    g_net_engine_ptr->DisconnectCurrentClient("Session disconnected locally from Host Server Dashboard");
                }
                HostSessionManager::SetLocalLockScreenCurtain(false, "");
                SetWindowTextA(g_lbl_status, "Status: Remote client disconnected. Local console active.");
            } else if (LOWORD(wparam) == 1004) {
                bool enable = (SendMessageA(g_chk_startup, BM_GETCHECK, 0, 0) == BST_CHECKED);
                char exe_path[MAX_PATH] = {};
                GetModuleFileNameA(nullptr, exe_path, MAX_PATH);
                HostStartupManager::SetStartupEnabled(enable, exe_path);
            }
            return 0;
        case WM_CLOSE:
            g_running.store(false);
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            g_running.store(false);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcA(hwnd, msg, wparam, lparam);
}

int main(int argc, char* argv[]) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    EnableProcessPrivilege(SE_DEBUG_NAME);
    EnableProcessPrivilege(SE_TCB_NAME);
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    std::string client_ip = "127.0.0.1";
    uint16_t video_port = DEFAULT_VIDEO_UDP_PORT;
    uint16_t input_port = DEFAULT_INPUT_UDP_PORT;
    uint32_t bitrate_mbps = 15;
    int duration_seconds = 0;
    bool show_gui = true;
    bool start_console_visible = false;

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
            show_gui = false; // Automated CLI test mode
        } else if (arg == "--headless") {
            show_gui = false;
        } else if (arg == "--show-console") {
            start_console_visible = true;
        }
    }

    if (show_gui) {
        DebugConsole::Initialize("Sonic_VD Host Server - Debug Console (CMD)", start_console_visible);
    } else {
        AttachConsole(ATTACH_PARENT_PROCESS);
    }

    std::printf("====================================================================\n");
    std::printf("  Sonic_VD Host: Multi-Monitor Zero-Copy DXGI/WGC -> NVENC -> UDP   \n");
    std::printf("====================================================================\n");

    // Attach thread to active input desktop (handles Winlogon lock screen at boot)
    SwitchThreadToInputDesktop();

    // 1. Initialize Peripheral Manager (ViGEmBus Gamepads, RDP-Style WASAPI Mic Sink, Shared Webcam, USB/IP)
    HostPeripheralManager peripheral_mgr;
    peripheral_mgr.Initialize();

    // 2. Initialize Multiplexed UDP Network Engine & LAN Discovery Beacon
    HostNetworkEngine net_engine;
    g_net_engine_ptr = &net_engine;
    net_engine.SetPeripheralManager(&peripheral_mgr);
    if (!net_engine.Initialize(client_ip, video_port, input_port)) {
        std::printf("[Error] Failed to initialize UDP Network Engine.\n");
        return 1;
    }

    // 3. Initialize Dynamic Stream Capture & Hardware NVENC Pipeline
    std::string gpu_name;
    EnumerateActiveOutputs(&gpu_name);

    HostStreamPipeline pipeline;
    g_pipeline_ptr = &pipeline;
    pipeline.Initialize(&net_engine, bitrate_mbps, gpu_name);

    // Pre-seed stream 0 if active display available
    pipeline.EnsureStreams(1);

    if (pipeline.GetActiveStreamsCount() == 0) {
        std::printf("[Host] No active display captured yet at startup; keeping network & LAN discovery beacon active on UDP :%u/:%u\n",
                    input_port, DEFAULT_DISCOVERY_UDP_PORT);
    }

    net_engine.SetMonitorsRequestedCallback([&pipeline](uint8_t count) {
        pipeline.EnsureStreams(count);
    });

    net_engine.SetForceIdrCallback([&pipeline]() {
        pipeline.ForceIdrAll();
    });

    g_dash_info.hostname = GetHostComputerName();
    g_dash_info.lan_ip = GetLocalLanIp();
    g_dash_info.access_code = GenerateAccessCode();
    g_dash_info.gpu_name = gpu_name;
    g_dash_info.input_port = input_port;
    g_dash_info.monitor_count = pipeline.GetActiveStreamsCount();

    net_engine.SetBeaconDetails(
        g_dash_info.hostname,
        g_dash_info.lan_ip,
        g_dash_info.access_code,
        g_dash_info.gpu_name,
        static_cast<uint8_t>(pipeline.GetActiveStreamsCount()),
        input_port,
        video_port);

    std::printf("\n====================================================================\n");
    std::printf("  HOST CONNECTION DETAILS (Ready for Client):\n");
    std::printf("  -> Host Name   : %s\n", g_dash_info.hostname.c_str());
    std::printf("  -> Host LAN IP : %s:%u\n", g_dash_info.lan_ip.c_str(), input_port);
    std::printf("  -> Access PIN  : %s\n", g_dash_info.access_code.c_str());
    std::printf("====================================================================\n\n");

    if (show_gui) {
        INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_STANDARD_CLASSES };
        InitCommonControlsEx(&icc);

        WNDCLASSEXA wc = { sizeof(wc) };
        wc.lpfnWndProc = HostDashboardWndProc;
        wc.hInstance = GetModuleHandleA(nullptr);
        wc.hIcon = LoadIconA(wc.hInstance, MAKEINTRESOURCEA(1));
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW);
        wc.lpszClassName = "SonicVDHostDashboard";
        RegisterClassExA(&wc);

        g_host_hwnd = CreateWindowExA(
            WS_EX_APPWINDOW,
            wc.lpszClassName,
            "Sonic_VD Host Server Dashboard v" SONIC_VD_VERSION_STR,
            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
            CW_USEDEFAULT, CW_USEDEFAULT, 525, 440,
            nullptr, nullptr, wc.hInstance, nullptr);

        ShowWindow(g_host_hwnd, SW_SHOW);
        UpdateWindow(g_host_hwnd);
        SetTimer(g_host_hwnd, 1, 500, nullptr);

        MSG msg;
        while (g_running.load(std::memory_order_relaxed) && GetMessageA(&msg, nullptr, 0, 0) > 0) {
            if (msg.message == WM_TIMER && g_host_hwnd) {
                std::string client_conn = net_engine.GetConnectedClientIp();
                if (!client_conn.empty()) {
                    std::string st = "Status: Connected & Streaming to Client at " + client_conn;
                    SetWindowTextA(g_lbl_status, st.c_str());
                }
                uint64_t total_enc = pipeline.GetTotalEncodedFrames();
                g_dash_info.monitor_count = pipeline.GetActiveStreamsCount();
                char stat_buf[256];
                std::snprintf(stat_buf, sizeof(stat_buf),
                              "Frames Encoded: %llu  |  Sent: %.2f MB  |  Mic Pkts: %llu  |  Gamepad Pkts: %llu",
                              static_cast<unsigned long long>(total_enc),
                              static_cast<double>(net_engine.GetBytesSent()) / (1024.0 * 1024.0),
                              static_cast<unsigned long long>(peripheral_mgr.GetMicPackets()),
                              static_cast<unsigned long long>(peripheral_mgr.GetGamepadPackets()));
                SetWindowTextA(g_lbl_stats, stat_buf);
            }
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
    } else {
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
    }

    pipeline.StopAll();

    std::printf("\n====================================================================\n");
    std::printf("[Summary] Host Pipeline Clean Shutdown:\n");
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
