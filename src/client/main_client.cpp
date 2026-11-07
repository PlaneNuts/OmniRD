#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "connection_dialog.hpp"
#include "hw_decoder.hpp"
#include "input_mapper.hpp"
#include "peripheral_passthrough.hpp"
#include "protocol.h"
#include "time_utils.h"
#include "udp_receiver.hpp"

using namespace std::chrono_literals;
using namespace sonic;
using namespace sonic::client;

// Thread-safe Decoded Frame Buffer per Monitor Stream
struct StreamRenderState {
    uint32_t stream_id = 0;
    SDL_Window* window = nullptr;
    SDL_Renderer* renderer = nullptr;
    SDL_Texture* nv12_texture = nullptr;
    uint32_t tex_width = 0;
    uint32_t tex_height = 0;

    std::mutex frame_mutex;
    bool has_new_frame = false;
    uint32_t frame_width = 1920;
    uint32_t frame_height = 1080;
    int y_pitch = 1920;
    int uv_pitch = 1920;
    uint64_t capture_qpc_us = 0;
    uint64_t rendered_count = 0;
    std::vector<uint8_t> y_data;
    std::vector<uint8_t> uv_data;
};

static uint32_t SdlKeycodeToWin32Vk(SDL_Keycode key) {
    if (key >= SDLK_A && key <= SDLK_Z) return static_cast<uint32_t>('A' + (key - SDLK_A));
    if (key >= SDLK_0 && key <= SDLK_9) return static_cast<uint32_t>('0' + (key - SDLK_0));
    switch (key) {
        case SDLK_RETURN:    return VK_RETURN;
        case SDLK_ESCAPE:    return VK_ESCAPE;
        case SDLK_BACKSPACE: return VK_BACK;
        case SDLK_TAB:       return VK_TAB;
        case SDLK_SPACE:     return VK_SPACE;
        case SDLK_LEFT:      return VK_LEFT;
        case SDLK_RIGHT:     return VK_RIGHT;
        case SDLK_UP:        return VK_UP;
        case SDLK_DOWN:      return VK_DOWN;
        case SDLK_LSHIFT:    return VK_LSHIFT;
        case SDLK_RSHIFT:    return VK_RSHIFT;
        case SDLK_LCTRL:     return VK_LCONTROL;
        case SDLK_RCTRL:     return VK_RCONTROL;
        case SDLK_LALT:      return VK_LMENU;
        case SDLK_RALT:      return VK_RMENU;
        default:             return 0;
    }
}

int main(int argc, char* argv[]) {
    std::string host_ip = "127.0.0.1";
    uint16_t video_port = DEFAULT_VIDEO_UDP_PORT;
    uint16_t input_port = DEFAULT_INPUT_UDP_PORT;
    int num_windows = 2;
    int win_width = 1280;
    int win_height = 720;
    bool borderless = false;
    bool enable_webcam = false;
    bool enable_mic = true;
    std::string usbip_bus_id;
    int duration_seconds = 0;
    bool show_launcher_gui = true;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--host-ip" && i + 1 < argc) {
            host_ip = argv[++i];
            show_launcher_gui = false;
        } else if (arg == "--port" && i + 1 < argc) {
            video_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        } else if (arg == "--input-port" && i + 1 < argc) {
            input_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        } else if (arg == "--monitors" && i + 1 < argc) {
            num_windows = std::clamp(std::stoi(argv[++i]), 1, 4);
        } else if (arg == "--windowed") {
            borderless = false;
        } else if (arg == "--borderless") {
            borderless = true;
        } else if (arg == "--webcam") {
            enable_webcam = true;
        } else if (arg == "--no-mic") {
            enable_mic = false;
        } else if (arg == "--usbip-bus" && i + 1 < argc) {
            usbip_bus_id = argv[++i];
        } else if (arg == "--size" && i + 2 < argc) {
            win_width = std::stoi(argv[++i]);
            win_height = std::stoi(argv[++i]);
        } else if (arg == "--duration" && i + 1 < argc) {
            duration_seconds = std::stoi(argv[++i]);
            show_launcher_gui = false;
        } else if (arg == "--connect") {
            show_launcher_gui = false;
        }
    }

    if (show_launcher_gui) {
        ClientConnectionConfig cfg;
        cfg.host_ip = host_ip;
        cfg.video_port = video_port;
        cfg.input_port = input_port;
        cfg.num_monitors = num_windows;
        cfg.win_width = win_width;
        cfg.win_height = win_height;
        cfg.borderless = borderless;
        cfg.enable_mic = enable_mic;
        cfg.enable_webcam = enable_webcam;

        if (!ClientLauncherDialog::Show(cfg)) {
            return 0; // User clicked Cancel
        }

        host_ip = cfg.host_ip;
        num_windows = cfg.num_monitors;
        win_width = cfg.win_width;
        win_height = cfg.win_height;
        borderless = cfg.borderless;
        enable_mic = cfg.enable_mic;
        enable_webcam = cfg.enable_webcam;
    }

    std::printf("====================================================================\n");
    std::printf("  Sonic_VD SDL3 Client: Multi-Window Hardware Decode & Input Sync   \n");
    std::printf("====================================================================\n");

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
        std::printf("[Client] SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    // 1. Spawn Independent SDL3 Windows & D3D11 Hardware Renderers per Monitor Stream
    std::vector<std::unique_ptr<StreamRenderState>> streams;
    std::vector<std::unique_ptr<MfH264Decoder>> decoders;

    for (int i = 0; i < num_windows; ++i) {
        auto state = std::make_unique<StreamRenderState>();
        state->stream_id = static_cast<uint32_t>(i);

        char title[64];
        std::snprintf(title, sizeof(title), "Sonic_VD Monitor %d", i);

        SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
        if (borderless) {
            flags |= SDL_WINDOW_BORDERLESS;
        }

        state->window = SDL_CreateWindow(title, win_width, win_height, flags);
        if (!state->window) {
            std::printf("[Client] SDL_CreateWindow failed for stream %d: %s\n", i, SDL_GetError());
            return 1;
        }

        // Position side-by-side cleanly on the client screen
        SDL_SetWindowPosition(state->window, 60 + i * (win_width + 20), 80);

        state->renderer = SDL_CreateRenderer(state->window, "direct3d11");
        if (!state->renderer) {
            state->renderer = SDL_CreateRenderer(state->window, nullptr);
        }
        // Disable VSync for immediate ultra-low-latency frame presentation
        SDL_SetRenderVSync(state->renderer, 0);

        // Immediately clear to dark cyber-slate background so windows never show uninitialized white/black buffers while waiting for Host
        SDL_SetRenderDrawColor(state->renderer, 18, 24, 38, 255);
        SDL_RenderClear(state->renderer);
        SDL_RenderPresent(state->renderer);

        StreamRenderState* state_ptr = state.get();
        auto dec = std::make_unique<MfH264Decoder>(static_cast<uint32_t>(i));
        if (!dec->Initialize(1920, 1080)) {
            std::printf("[Client] Failed to initialize H.264 decoder for stream %d\n", i);
            return 1;
        }

        dec->SetDecodedFrameCallback([state_ptr](
            uint32_t /*stream_id*/,
            const uint8_t* y_plane,
            int y_pitch,
            const uint8_t* uv_plane,
            int uv_pitch,
            uint32_t width,
            uint32_t height,
            uint64_t capture_qpc_us) {
            std::lock_guard<std::mutex> lock(state_ptr->frame_mutex);
            state_ptr->frame_width = width;
            state_ptr->frame_height = height;
            state_ptr->y_pitch = y_pitch;
            state_ptr->uv_pitch = uv_pitch;
            state_ptr->capture_qpc_us = capture_qpc_us;

            size_t y_bytes = static_cast<size_t>(y_pitch) * height;
            size_t uv_bytes = static_cast<size_t>(uv_pitch) * (height / 2);
            state_ptr->y_data.assign(y_plane, y_plane + y_bytes);
            state_ptr->uv_data.assign(uv_plane, uv_plane + uv_bytes);
            state_ptr->has_new_frame = true;
        });

        streams.push_back(std::move(state));
        decoders.push_back(std::move(dec));
    }

    // 2. Initialize Cross-Monitor Input Mapper & Multiplexed UDP Receiver
    CrossMonitorInputMapper input_mapper;
    ClientNetworkEngine net_engine;

    net_engine.SetTopologyCallback([&input_mapper](const TopologyPacket& topo) {
        input_mapper.UpdateTopology(topo);
    });

    std::mutex decode_mutex;
    net_engine.SetFrameCallback([&decoders, &decode_mutex](
        uint8_t stream_id,
        const uint8_t* data,
        size_t size,
        uint16_t /*frame_id*/,
        uint64_t capture_qpc_us) {
        if (stream_id < decoders.size() && decoders[stream_id]) {
            std::lock_guard<std::mutex> lock(decode_mutex);
            decoders[stream_id]->DecodeAccessUnit(data, size, capture_qpc_us);
        }
    });

    if (!net_engine.Initialize(host_ip, video_port, input_port)) {
        std::printf("[Client] Failed to initialize UDP Receiver on port %u\n", video_port);
        return 1;
    }

    // 3. Initialize Phase 6 Peripheral Passthrough (Gamepad, Microphone, Webcam, USB/IP)
    ClientPeripheralPassThrough peripherals(net_engine);
    peripherals.Initialize(true, enable_mic, enable_webcam, usbip_bus_id);
    net_engine.SetRumbleCallback([&peripherals](const GamepadRumblePacket& rumble) {
        peripherals.OnHostRumblePacket(rumble);
    });

    std::printf("[Client] Listening on UDP :%u | Connected to Host %s:%u\n", video_port, host_ip.c_str(), input_port);
    std::printf("[Client] Hotkeys: F8 = Relative Mouse Lock | F9 = Request Keyframe | F10 = Toggle Webcam | ESC = Quit\n\n");

    // 3. Main Low-Latency SDL3 Event & Render Loop
    bool running = true;
    bool relative_mouse_mode = false;
    auto start_time = std::chrono::steady_clock::now();
    auto last_hello_time = start_time;

    auto find_stream_by_window_id = [&streams](SDL_WindowID wid) -> int {
        for (size_t i = 0; i < streams.size(); ++i) {
            if (SDL_GetWindowID(streams[i]->window) == wid) {
                return static_cast<int>(i);
            }
        }
        return 0;
    };

    while (running) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            peripherals.HandleSdlEvent(ev);
            switch (ev.type) {
                case SDL_EVENT_QUIT:
                case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                    running = false;
                    break;

                case SDL_EVENT_KEY_DOWN:
                case SDL_EVENT_KEY_UP: {
                    bool is_down = (ev.type == SDL_EVENT_KEY_DOWN);
                    if (is_down && ev.key.key == SDLK_ESCAPE) {
                        running = false;
                        break;
                    }
                    if (is_down && ev.key.key == SDLK_F8) {
                        relative_mouse_mode = !relative_mouse_mode;
                        for (auto& s : streams) {
                            SDL_SetWindowRelativeMouseMode(s->window, relative_mouse_mode);
                        }
                        std::printf("[Input] Relative Mouse Mode: %s\n", relative_mouse_mode ? "ON" : "OFF");
                        break;
                    }
                    if (is_down && ev.key.key == SDLK_F9) {
                        net_engine.SendControlMessage(INPUT_MSG_REQUEST_IDR);
                        std::printf("[Input] Sent Force-IDR request to Host.\n");
                        break;
                    }
                    if (is_down && ev.key.key == SDLK_F10) {
                        peripherals.ToggleWebcam();
                        break;
                    }

                    uint32_t vk = SdlKeycodeToWin32Vk(ev.key.key);
                    if (vk != 0) {
                        ClientInputPacket pkt = {};
                        pkt.msg_type = INPUT_MSG_KEY;
                        pkt.stream_id = static_cast<uint8_t>(find_stream_by_window_id(ev.key.windowID));
                        pkt.button_or_state = is_down ? 1 : 0;
                        pkt.vk_code = vk;
                        pkt.scan_code = static_cast<uint32_t>(ev.key.scancode);
                        pkt.client_time_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());
                        net_engine.SendInputPacket(pkt);
                    }
                    break;
                }

                case SDL_EVENT_MOUSE_MOTION: {
                    int stream_idx = find_stream_by_window_id(ev.motion.windowID);
                    ClientInputPacket pkt = {};
                    pkt.msg_type = INPUT_MSG_MOUSE_MOVE;
                    pkt.client_time_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());

                    if (relative_mouse_mode) {
                        pkt.is_relative = 1;
                        input_mapper.AccumulateRelativeDelta(
                            ev.motion.xrel, ev.motion.yrel,
                            pkt.rel_dx, pkt.rel_dy,
                            pkt.virtual_x, pkt.virtual_y,
                            pkt.stream_id);
                    } else {
                        pkt.is_relative = 0;
                        pkt.stream_id = static_cast<uint8_t>(stream_idx);
                        int win_w = 1, win_h = 1;
                        SDL_GetWindowSize(streams[stream_idx]->window, &win_w, &win_h);
                        input_mapper.MapWindowPosToHostVirtual(
                            pkt.stream_id, ev.motion.x, ev.motion.y, win_w, win_h,
                            pkt.virtual_x, pkt.virtual_y);
                    }
                    net_engine.SendInputPacket(pkt);
                    break;
                }

                case SDL_EVENT_MOUSE_BUTTON_DOWN:
                case SDL_EVENT_MOUSE_BUTTON_UP: {
                    bool down = (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
                    ClientInputPacket pkt = {};
                    pkt.msg_type = INPUT_MSG_MOUSE_BUTTON;
                    pkt.stream_id = static_cast<uint8_t>(find_stream_by_window_id(ev.button.windowID));
                    pkt.button_or_state = static_cast<uint8_t>((down ? 0x80 : 0x00) | (ev.button.button & 0x7F));
                    pkt.client_time_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());
                    net_engine.SendInputPacket(pkt);
                    break;
                }

                case SDL_EVENT_MOUSE_WHEEL: {
                    ClientInputPacket pkt = {};
                    pkt.msg_type = INPUT_MSG_MOUSE_WHEEL;
                    pkt.stream_id = static_cast<uint8_t>(find_stream_by_window_id(ev.wheel.windowID));
                    pkt.wheel_delta = static_cast<int16_t>(ev.wheel.y * 120.0f);
                    pkt.client_time_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());
                    net_engine.SendInputPacket(pkt);
                    break;
                }

                default:
                    break;
            }
        }

        // Poll & transmit peripheral streams (Gamepad state, 10ms Mic PCM audio, Webcam frames)
        peripherals.PollAndTransmit();

        // Render any newly decoded NV12 frames across all monitor windows
        bool rendered_any = false;
        for (auto& s : streams) {
            std::lock_guard<std::mutex> lock(s->frame_mutex);
            if (!s->has_new_frame) continue;

            if (!s->nv12_texture || s->tex_width != s->frame_width || s->tex_height != s->frame_height) {
                if (s->nv12_texture) SDL_DestroyTexture(s->nv12_texture);
                s->nv12_texture = SDL_CreateTexture(
                    s->renderer,
                    SDL_PIXELFORMAT_NV12,
                    SDL_TEXTUREACCESS_STREAMING,
                    static_cast<int>(s->frame_width),
                    static_cast<int>(s->frame_height));
                s->tex_width = s->frame_width;
                s->tex_height = s->frame_height;
            }

            if (s->nv12_texture) {
                SDL_UpdateNVTexture(
                    s->nv12_texture,
                    nullptr,
                    s->y_data.data(),
                    s->y_pitch,
                    s->uv_data.data(),
                    s->uv_pitch);

                SDL_RenderClear(s->renderer);
                SDL_RenderTexture(s->renderer, s->nv12_texture, nullptr, nullptr);
                SDL_RenderPresent(s->renderer);

                s->has_new_frame = false;
                s->rendered_count++;
                rendered_any = true;

                int64_t now_us = QpcClock::NowMicroseconds();
                double e2e_latency_ms = static_cast<double>(now_us - static_cast<int64_t>(s->capture_qpc_us)) / 1000.0;

                if (s->rendered_count == 1) {
                    char conn_title[128];
                    std::snprintf(conn_title, sizeof(conn_title),
                                  "Sonic_VD Monitor %u — Connected to %s (%ux%u)",
                                  s->stream_id, host_ip.c_str(), s->frame_width, s->frame_height);
                    SDL_SetWindowTitle(s->window, conn_title);
                }

                if (s->rendered_count <= 5 || s->rendered_count % 30 == 0) {
                    std::printf("[Client Window %u | %ux%u] Rendered Frame #%05llu | End-to-End Glass Latency: %6.2f ms\n",
                                s->stream_id,
                                s->frame_width,
                                s->frame_height,
                                static_cast<unsigned long long>(s->rendered_count),
                                e2e_latency_ms);
                }
            }
        }

        // If no frames arrived yet, periodically re-send CLIENT_HELLO every 1s and update window title
        auto now = std::chrono::steady_clock::now();
        if (streams[0]->rendered_count == 0 &&
            std::chrono::duration_cast<std::chrono::milliseconds>(now - last_hello_time).count() >= 1000) {
            net_engine.SendControlMessage(INPUT_MSG_CLIENT_HELLO);
            last_hello_time = now;
            for (size_t i = 0; i < streams.size(); ++i) {
                char wait_title[128];
                std::snprintf(wait_title, sizeof(wait_title),
                              "Sonic_VD Monitor %zu — Waiting for Host (%s:%u)...", i, host_ip.c_str(), input_port);
                SDL_SetWindowTitle(streams[i]->window, wait_title);
                SDL_SetRenderDrawColor(streams[i]->renderer, 18, 24, 38, 255);
                SDL_RenderClear(streams[i]->renderer);
                SDL_RenderPresent(streams[i]->renderer);
            }
        }

        if (duration_seconds > 0 &&
            std::chrono::duration_cast<std::chrono::seconds>(now - start_time).count() >= duration_seconds) {
            running = false;
        }

        if (!rendered_any) {
            std::this_thread::sleep_for(1ms);
        }
    }

    net_engine.Shutdown();

    std::printf("\n====================================================================\n");
    std::printf("[Summary] Client Clean Shutdown:\n");
    for (size_t i = 0; i < streams.size(); ++i) {
        std::printf("  -> Window %zu: Decoded=%llu frames | Rendered=%llu frames\n",
                    i,
                    static_cast<unsigned long long>(decoders[i]->GetDecodedFrames()),
                    static_cast<unsigned long long>(streams[i]->rendered_count));
        if (streams[i]->nv12_texture) SDL_DestroyTexture(streams[i]->nv12_texture);
        if (streams[i]->renderer) SDL_DestroyRenderer(streams[i]->renderer);
        if (streams[i]->window) SDL_DestroyWindow(streams[i]->window);
    }
    std::printf("  -> FEC Parity Recoveries: %llu frame(s)\n",
                static_cast<unsigned long long>(net_engine.GetFecRecoveredCount()));
    std::printf("  -> Peripherals Sent: Gamepad=%llu pkts | Mic Audio=%llu pkts | Webcam=%llu frames\n",
                static_cast<unsigned long long>(peripherals.GetGamepadPacketsSent()),
                static_cast<unsigned long long>(peripherals.GetMicPacketsSent()),
                static_cast<unsigned long long>(peripherals.GetWebcamFramesSent()));
    std::printf("====================================================================\n");

    peripherals.Shutdown();
    SDL_Quit();
    return 0;
}
