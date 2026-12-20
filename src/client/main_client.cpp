#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <mmsystem.h>

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "synchronization.lib")

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <emmintrin.h>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "clipboard_sync.hpp"
#include "client_instance_tray.hpp"
#include "../common/connection_trust.hpp"
#include "connection_dialog.hpp"
#include "debug_console.hpp"
#include "hw_decoder.hpp"
#include "sys_metrics.hpp"
#include "input_mapper.hpp"
#include "input_routing.hpp"
#include "peripheral_passthrough.hpp"
#include "protocol.h"
#include "tcp_resource_channel.hpp"
#include "theme_manager.hpp"
#include "time_utils.h"
#include "toolbar_and_metrics.hpp"
#include "udp_receiver.hpp"
#include "version.h"
#include "../common/logger.hpp"

using namespace std::chrono_literals;
using namespace omni;
using namespace omni::client;

// Thread-safe Decoded Frame Buffer & Smart-Sizing UI State per Monitor Stream
struct StreamRenderState {
    uint32_t stream_id = 0;
    SDL_Window* window = nullptr;
    SDL_Renderer* renderer = nullptr;
    SDL_Texture* nv12_texture = nullptr;
    uint32_t tex_width = 0;
    uint32_t tex_height = 0;
    bool tex_is_p010 = false;
    uint8_t tex_sdr_color_flags = 0xFF;
    bool tex_is_nearest = false;
    std::atomic<bool> should_cpu_sharpen{true};

    bool is_fullscreen = false;
    bool native_sized_once = false;
    uint32_t desired_host_w = 0;
    uint32_t desired_host_h = 0;
    bool res_sync_retried = false;
    std::chrono::steady_clock::time_point res_req_sent_tp{};
    int saved_x = 60;
    int saved_y = 80;
    int saved_w = 1366;
    int saved_h = 768;

    float mouse_x = 0.0f;
    float mouse_y = 500.0f;
    bool toolbar_open = false;
    bool options_menu_open = false;
    omni::common::SessionOptionId hovered_option = omni::common::SessionOptionId::None;
    bool relative_mouse_mode = false;
    bool input_locked = false;
    bool gamepad_enabled = true;
    bool webcam_enabled = false;
    bool clipboard_enabled = true;
    bool printers_enabled = true;
    bool mic_enabled = true;
    bool audio_enabled = true;

    // Movable & Resizable Developer FPS / Latency HUD metrics
    float hud_x = 16.0f;
    float hud_y = 48.0f;
    float hud_w = 620.0f;
    float hud_h = 92.0f;
    bool hud_dragging = false;
    bool hud_resizing = false;
    float hud_drag_offset_x = 0.0f;
    float hud_drag_offset_y = 0.0f;

    double current_fps = 0.0;
    double current_latency_ms = 0.0;
    double current_audio_latency_ms = -1.0;
    double current_bitrate_mbps = 0.0;
    int64_t session_uptime_sec = 0;
    uint64_t fec_recovered = 0;
    uint64_t fps_frame_counter = 0;
    std::chrono::steady_clock::time_point last_fps_tick = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point last_frame_arrival = std::chrono::steady_clock::now();

    std::mutex frame_mutex;
    bool has_new_frame = false;
    bool frame_is_p010 = false;
    uint8_t frame_sdr_color_flags = 0;
    bool pending_is_idle = false;
    bool render_is_idle = false;
    uint32_t frame_width = 1920;
    uint32_t frame_height = 1080;
    int y_pitch = 1920;
    int uv_pitch = 1920;
    uint64_t capture_qpc_us = 0;
    uint64_t rendered_count = 0;
    std::vector<uint8_t> pending_y;
    std::vector<uint8_t> pending_uv;
    std::vector<uint8_t> render_y;
    std::vector<uint8_t> render_uv;

    // Resize debounce & title/performance tracking (main thread only)
    int last_known_w = 0;
    int last_known_h = 0;
    int resize_start_w = 0;
    int resize_start_h = 0;
    bool resize_log_pending = false;
    std::chrono::steady_clock::time_point last_resize_event_tp{};
    std::chrono::steady_clock::time_point last_present_time = std::chrono::steady_clock::now();
    uint32_t last_title_fw = 0;
    uint32_t last_title_fh = 0;
    int last_title_w = 0;
    int last_title_h = 0;
    bool ui_dirty = false;
    bool host_layout_settling = false;
    std::string host_layout_status;
    int64_t connecting_anim_target_ms = 5000;
    std::chrono::steady_clock::time_point connect_start_tp = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point last_ui_motion_tp = std::chrono::steady_clock::now();
    uint64_t perf_ren_frames = 0;
    uint64_t perf_ren_us = 0;
    uint64_t perf_overwritten_frames = 0;
    uint64_t total_network_dropped = 0;
    uint64_t total_decode_dropped = 0;
    uint64_t total_overwritten_dropped = 0;
    double cumulative_latency_ms = 0.0;
    uint64_t cumulative_latency_samples = 0;
    bool has_prev_present_tp = false;
    std::chrono::steady_clock::time_point prev_frame_present_tp{};
    uint64_t prev_frame_cap_qpc = 0;
    std::atomic<bool> has_rendered_dirty_frame{false};
    std::atomic<bool> has_first_present{false};
    std::atomic<bool> was_in_idle_heartbeat{false};
    std::atomic<uint32_t> cb_delivered_frames{0};
    std::atomic<uint32_t> last_cb_w{0};
    std::atomic<uint32_t> last_cb_h{0};
    std::atomic<bool> last_cb_p010{false};
    uint64_t last_stream_rx_bytes = 0;
    double measured_stream_mbps = 0.0;
    omni::common::FramePacingTracker pacing_tracker;
};

static bool IsStreamInConnectingStage(const StreamRenderState* s,
                                      std::chrono::steady_clock::time_point now) {
    if (!s) return false;
    if (!s->nv12_texture) return true;
    int64_t elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - s->connect_start_tp).count();
    int64_t target_ms = std::clamp<int64_t>(s->connecting_anim_target_ms,
                                            omni::common::kConnectAnimMinMs,
                                            omni::common::kConnectAnimMaxMs);
    if (elapsed_ms < target_ms) return true;
    // Keep the connecting laser animation smoothly active while the Host finishes setting up
    // virtual displays, resizing multi-row taskbars, and placing open windows (4.5s hard safety ceiling).
    if (s->host_layout_settling && elapsed_ms < 4500) {
        return true;
    }
    return false;
}

static void UpdateStreamWindowTitle(StreamRenderState* s, const std::string& host_name, size_t total_monitors = 1) {
    if (!s || !s->window) return;
    int cur_w = 0, cur_h = 0;
    SDL_GetWindowSize(s->window, &cur_w, &cur_h);
    if (cur_w == s->last_title_w && cur_h == s->last_title_h &&
        s->frame_width == s->last_title_fw && s->frame_height == s->last_title_fh) {
        return;
    }
    s->last_title_w = cur_w;
    s->last_title_h = cur_h;
    s->last_title_fw = s->frame_width;
    s->last_title_fh = s->frame_height;
    std::string title_str = omni::common::FormatStreamWindowTitle(
        host_name, s->stream_id, total_monitors, OMNI_RD_VERSION_STR,
        s->frame_width, s->frame_height, cur_w, cur_h, false);
    SDL_SetWindowTitle(s->window, title_str.c_str());
}

// Translates Host cursor types into local SDL3 system cursors for dynamic synchronization
static SDL_Cursor* GetSdlCursorForRemoteType(uint8_t type) {
    static SDL_Cursor* s_cursors[16] = {};
    static bool s_initialized = false;
    if (!s_initialized) {
        s_initialized = true;
        s_cursors[CURSOR_TYPE_ARROW]       = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_DEFAULT);
        s_cursors[CURSOR_TYPE_IBEAM]       = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_TEXT);
        s_cursors[CURSOR_TYPE_WAIT]        = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_WAIT);
        s_cursors[CURSOR_TYPE_CROSS]       = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_CROSSHAIR);
        s_cursors[CURSOR_TYPE_SIZENWSE]    = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_NWSE_RESIZE);
        s_cursors[CURSOR_TYPE_SIZENESW]    = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_NESW_RESIZE);
        s_cursors[CURSOR_TYPE_SIZEWE]      = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_EW_RESIZE);
        s_cursors[CURSOR_TYPE_SIZENS]      = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_NS_RESIZE);
        s_cursors[CURSOR_TYPE_SIZEALL]     = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_MOVE);
        s_cursors[CURSOR_TYPE_NO]          = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_NOT_ALLOWED);
        s_cursors[CURSOR_TYPE_HAND]        = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_POINTER);
        s_cursors[CURSOR_TYPE_APPSTARTING] = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_PROGRESS);
    }
    if (type < 12 && s_cursors[type]) {
        return s_cursors[type];
    }
    return s_cursors[CURSOR_TYPE_ARROW];
}

// SDL3 Hit-Test Callback enabling:
// 1. 8-direction native edge/corner resizing on Borderless windows (when not fullscreen)
// 2. Native window dragging ONLY when expanded toolbar grip is visible or Alt + Left-Drag
static SDL_HitTestResult SDLCALL BorderlessWindowHitTest(SDL_Window* win, const SDL_Point* pt, void* data) {
    auto* state = static_cast<StreamRenderState*>(data);
    if (state && (state->relative_mouse_mode || state->is_fullscreen)) {
        return SDL_HITTEST_NORMAL;
    }

    int w = 0, h = 0;
    SDL_GetWindowSize(win, &w, &h);
    if (w <= 0 || h <= 0) return SDL_HITTEST_NORMAL;

    // Hold Alt + Left-Drag anywhere in the window to move it effortlessly
    if ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0) {
        return SDL_HITTEST_DRAGGABLE;
    }

    bool toolbar_open = (state && state->toolbar_open);
    auto lay = omni::common::ComputeSessionToolbarLayout(w, false, false, false);

    bool is_borderless = (SDL_GetWindowFlags(win) & SDL_WINDOW_BORDERLESS) != 0;
    if (is_borderless) {
        constexpr int kEdge = 8;
        constexpr int kCorner = 16;

        bool left   = (pt->x < kEdge);
        bool right  = (pt->x >= w - kEdge);
        bool top    = (pt->y < kEdge);
        bool bottom = (pt->y >= h - kEdge);

        if (pt->x < kCorner && pt->y < kCorner)               return SDL_HITTEST_RESIZE_TOPLEFT;
        if (pt->x >= w - kCorner && pt->y < kCorner)          return SDL_HITTEST_RESIZE_TOPRIGHT;
        if (pt->x < kCorner && pt->y >= h - kCorner)          return SDL_HITTEST_RESIZE_BOTTOMLEFT;
        if (pt->x >= w - kCorner && pt->y >= h - kCorner)     return SDL_HITTEST_RESIZE_BOTTOMRIGHT;
        if (left)                                             return SDL_HITTEST_RESIZE_LEFT;
        if (right)                                            return SDL_HITTEST_RESIZE_RIGHT;
        if (bottom)                                           return SDL_HITTEST_RESIZE_BOTTOM;

        // Top edge outside the active pill (or expanded bar) acts as top resize border
        const auto& active_zone = toolbar_open ? lay.bar_rect : lay.pill_rect;
        if (top && (static_cast<float>(pt->x) < active_zone.x ||
                    static_cast<float>(pt->x) > active_zone.x + active_zone.w)) {
            return SDL_HITTEST_RESIZE_TOP;
        }
    }

    return SDL_HITTEST_NORMAL;
}

// Helper to toggle Full-Screen Borderless covering the entire physical monitor (including taskbar)
// and requesting the Host to match the Client monitor's native resolution 1:1
static void ToggleStreamFullscreen(StreamRenderState* s, bool global_borderless, ClientNetworkEngine& net_engine) {
    if (!s || !s->window) return;

    HWND hwnd = static_cast<HWND>(SDL_GetPointerProperty(
        SDL_GetWindowProperties(s->window),
        SDL_PROP_WINDOW_WIN32_HWND_POINTER,
        nullptr));

    if (!s->is_fullscreen) {
        SDL_GetWindowPosition(s->window, &s->saved_x, &s->saved_y);
        SDL_GetWindowSize(s->window, &s->saved_w, &s->saved_h);
        s->is_fullscreen = true;

        SDL_SetWindowBordered(s->window, false);

        int mon_x = 0, mon_y = 0, mon_w = 1920, mon_h = 1080;
        if (hwnd) {
            HMONITOR hmon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi = {};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoA(hmon, &mi)) {
                // rcMonitor is the full physical screen rect including the Windows taskbar
                mon_x = mi.rcMonitor.left;
                mon_y = mi.rcMonitor.top;
                mon_w = mi.rcMonitor.right - mi.rcMonitor.left;
                mon_h = mi.rcMonitor.bottom - mi.rcMonitor.top;
            }
        }

        SDL_SetWindowPosition(s->window, mon_x, mon_y);
        SDL_SetWindowSize(s->window, mon_w, mon_h);

        if (hwnd) {
            // Place window at top of Z-order covering the local Windows taskbar completely
            LONG_PTR style = GetWindowLongPtrA(hwnd, GWL_STYLE);
            style &= ~(WS_CAPTION | WS_THICKFRAME);
            style |= WS_POPUP;
            SetWindowLongPtrA(hwnd, GWL_STYLE, style);
            SetWindowPos(hwnd, HWND_TOP, mon_x, mon_y, mon_w, mon_h,
                         SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        }

        // Request Host to match our native fullscreen monitor resolution for 1:1 crispness
        s->desired_host_w = static_cast<uint32_t>(mon_w);
        s->desired_host_h = static_cast<uint32_t>(mon_h);
        s->res_sync_retried = false;
        s->res_req_sent_tp = std::chrono::steady_clock::now();
        net_engine.SendResolutionRequest(static_cast<uint8_t>(s->stream_id),
                                         s->desired_host_w,
                                         s->desired_host_h);
        s->last_known_w = mon_w;
        s->last_known_h = mon_h;
        s->resize_log_pending = false;
        std::printf("[Client] Window %u Full-Screen Borderless ON (%dx%d covering taskbar, requested native Host match)\n",
                    s->stream_id, mon_w, mon_h);
        OMNI_LOG_ACT("Fullscreen ON: stream=%u monitor_rect=(%d,%d %dx%d) saved_window=%dx%d requested_host_res=%dx%d",
                      s->stream_id, mon_x, mon_y, mon_w, mon_h, s->saved_w, s->saved_h, mon_w, mon_h);
    } else {
        s->is_fullscreen = false;
        s->desired_host_w = 0;
        s->desired_host_h = 0;
        s->res_sync_retried = false;
        SDL_SetWindowBordered(s->window, !global_borderless);
        SDL_SetWindowSize(s->window, s->saved_w, s->saved_h);
        SDL_SetWindowPosition(s->window, s->saved_x, s->saved_y);
        if (hwnd) {
            SetWindowPos(hwnd, HWND_NOTOPMOST, s->saved_x, s->saved_y, s->saved_w, s->saved_h,
                         SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        }
        if (global_borderless) {
            SDL_SetWindowHitTest(s->window, BorderlessWindowHitTest, s);
        } else {
            SDL_SetWindowHitTest(s->window, nullptr, nullptr);
        }
        s->last_known_w = s->saved_w;
        s->last_known_h = s->saved_h;
        s->resize_log_pending = false;
        std::printf("[Client] Window %u Full-Screen Borderless OFF (restored %dx%d)\n",
                    s->stream_id, s->saved_w, s->saved_h);
        OMNI_LOG_ACT("Fullscreen OFF: stream=%u restored_window=(%d,%d %dx%d) borderless=%s",
                      s->stream_id, s->saved_x, s->saved_y, s->saved_w, s->saved_h,
                      global_borderless ? "ON" : "OFF");
    }
}

inline void SetSdlColor(SDL_Renderer* r, COLORREF c, uint8_t alpha = 255) {
    SDL_SetRenderDrawColor(r,
                           omni::common::ColorR(c),
                           omni::common::ColorG(c),
                           omni::common::ColorB(c),
                           alpha);
}

static void DrawSdlCornerBrackets(SDL_Renderer* r, float x, float y, float w, float h, float len, COLORREF c, uint8_t a) {
    SetSdlColor(r, c, a);
    // Top-left
    SDL_RenderLine(r, x, y + len, x, y); SDL_RenderLine(r, x, y, x + len, y);
    // Top-right
    SDL_RenderLine(r, x + w - len, y, x + w, y); SDL_RenderLine(r, x + w, y, x + w, y + len);
    // Bottom-left
    SDL_RenderLine(r, x, y + h - len, x, y + h); SDL_RenderLine(r, x, y + h, x + len, y + h);
    // Bottom-right
    SDL_RenderLine(r, x + w - len, y + h, x + w, y + h); SDL_RenderLine(r, x + w, y + h, x + w, y + h - len);
}

// Fast SSE2 5-tap edge-preserving Luma unsharp filter (~0.25ms on 1080p)
// Restores crisp text stems, icons, and thin borders without adding chroma ringing.
static void ApplyLumaSharpenSse2(std::vector<uint8_t>& y_plane,
                                 uint32_t width,
                                 uint32_t height,
                                 int pitch,
                                 std::vector<uint8_t>& scratch) {
    if (width < 32 || height < 4 || pitch < static_cast<int>(width)) return;
    const size_t total = static_cast<size_t>(pitch) * height;
    if (y_plane.size() < total) return;

    scratch.resize(total);
    std::memcpy(scratch.data(), y_plane.data(), total);

    const uint8_t* src = scratch.data();
    uint8_t* dst = y_plane.data();
    const __m128i zero = _mm_setzero_si128();

    for (uint32_t y = 1; y + 1 < height; ++y) {
        const uint8_t* row_u = src + static_cast<size_t>(y - 1) * pitch;
        const uint8_t* row_c = src + static_cast<size_t>(y) * pitch;
        const uint8_t* row_d = src + static_cast<size_t>(y + 1) * pitch;
        uint8_t* out_row = dst + static_cast<size_t>(y) * pitch;

        uint32_t x = 1;
        for (; x + 16 < width; x += 16) {
            __m128i c  = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row_c + x));
            __m128i l  = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row_c + x - 1));
            __m128i r  = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row_c + x + 1));
            __m128i u  = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row_u + x));
            __m128i d  = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row_d + x));

            // Compute balanced ~0.094x Laplacian sharpen in 16-bit signed arithmetic: out = c + 3*(4*c - l - r - u - d)/32
            // Halfway between off (0) and strong (3/16) to keep text crisp without oversharpening halos.
            __m128i c_lo = _mm_unpacklo_epi8(c, zero);
            __m128i c_hi = _mm_unpackhi_epi8(c, zero);

            auto sharpen_half = [&](__m128i ch, __m128i lh, __m128i rh, __m128i uh, __m128i dh) -> __m128i {
                __m128i c4 = _mm_slli_epi16(ch, 2);
                __m128i nb = _mm_add_epi16(_mm_add_epi16(lh, rh), _mm_add_epi16(uh, dh));
                __m128i diff = _mm_sub_epi16(c4, nb);
                // boost = (diff * 3) / 32 = ((diff << 1) + diff) >> 5
                __m128i boost = _mm_srai_epi16(_mm_add_epi16(_mm_slli_epi16(diff, 1), diff), 5);
                return _mm_add_epi16(ch, boost);
            };

            __m128i res_lo = sharpen_half(c_lo, _mm_unpacklo_epi8(l, zero), _mm_unpacklo_epi8(r, zero),
                                          _mm_unpacklo_epi8(u, zero), _mm_unpacklo_epi8(d, zero));
            __m128i res_hi = sharpen_half(c_hi, _mm_unpackhi_epi8(l, zero), _mm_unpackhi_epi8(r, zero),
                                          _mm_unpackhi_epi8(u, zero), _mm_unpackhi_epi8(d, zero));

            _mm_storeu_si128(reinterpret_cast<__m128i*>(out_row + x), _mm_packus_epi16(res_lo, res_hi));
        }

        for (; x + 1 < width; ++x) {
            int c = row_c[x];
            int diff = (c * 4) - (row_c[x - 1] + row_c[x + 1] + row_u[x] + row_d[x]);
            int val = c + ((diff * 3) >> 5);
            out_row[x] = static_cast<uint8_t>(val < 0 ? 0 : (val > 255 ? 255 : val));
        }
    }
}

// Animated laser conduit + high-speed data pulses bridging Client and Host (5.0s - 7.0s random showcase)
static void RenderConnectingLaserStage(SDL_Renderer* ren,
                                       int win_w,
                                       int win_h,
                                       uint32_t stream_id,
                                       const std::string& host_label,
                                       const std::string& host_node_name,
                                       const std::string& client_node_name,
                                       int64_t elapsed_ms,
                                       int64_t target_anim_ms,
                                       bool stream_ready,
                                       const omni::common::ThemePalette& pal,
                                       bool host_layout_settling = false,
                                       const std::string& host_layout_status = "") {
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    SetSdlColor(ren, pal.bg_window, 255);
    SDL_RenderClear(ren);

    // Subtle geometric tech grid backdrop
    SetSdlColor(ren, pal.border, pal.is_dark ? 55 : 90);
    for (int gx = 0; gx < win_w; gx += 48) {
        SDL_RenderLine(ren, static_cast<float>(gx), 0.0f, static_cast<float>(gx), static_cast<float>(win_h));
    }
    for (int gy = 0; gy < win_h; gy += 48) {
        SDL_RenderLine(ren, 0.0f, static_cast<float>(gy), static_cast<float>(win_w), static_cast<float>(gy));
    }

    float max_sw = std::max(240.0f, static_cast<float>(win_w) - 32.0f);
    float max_sh = std::max(200.0f, static_cast<float>(win_h) - 32.0f);
    float stage_w = std::min(700.0f, std::min(max_sw, std::max(320.0f, static_cast<float>(win_w) - 80.0f)));
    float stage_h = std::min(305.0f, std::min(max_sh, std::max(240.0f, static_cast<float>(win_h) - 80.0f)));
    float sx = (static_cast<float>(win_w) - stage_w) * 0.5f;
    float sy = (static_cast<float>(win_h) - stage_h) * 0.5f;

    SDL_FRect card = { sx, sy, stage_w, stage_h };
    SetSdlColor(ren, pal.bg_card, 240);
    SDL_RenderFillRect(ren, &card);
    SetSdlColor(ren, pal.border, 255);
    SDL_RenderRect(ren, &card);
    DrawSdlCornerBrackets(ren, sx, sy, stage_w, stage_h, 14.0f, pal.accent, 255);

    SDL_Rect card_clip = {
        static_cast<int>(sx + 2.0f),
        static_cast<int>(sy + 2.0f),
        std::max(1, static_cast<int>(stage_w - 4.0f)),
        std::max(1, static_cast<int>(stage_h - 4.0f))
    };
    SDL_SetRenderClipRect(ren, &card_clip);

    double t_sec = static_cast<double>(SDL_GetTicks()) * 0.001;

    // Header strip inside connecting card
    SDL_FRect hdr = { sx + 1.0f, sy + 1.0f, stage_w - 2.0f, 30.0f };
    SetSdlColor(ren, pal.bg_nav, 255);
    SDL_RenderFillRect(ren, &hdr);
    SetSdlColor(ren, pal.accent, 255);
    SDL_RenderDebugText(ren, sx + 16.0f, sy + 10.0f, "OMNI RD // UPLINK HANDSHAKE");

    char mon_badge[64];
    std::snprintf(mon_badge, sizeof(mon_badge), "STREAM %u", stream_id);
    float badge_w = static_cast<float>(std::strlen(mon_badge)) * 8.0f;
    SetSdlColor(ren, pal.text_secondary, 255);
    SDL_RenderDebugText(ren, std::max(sx + 250.0f, sx + stage_w - 18.0f - badge_w), sy + 10.0f, mon_badge);

    // Host node (left, streaming data) & Client node (right, receiving display)
    float side_pad = (stage_w < 420.0f) ? 16.0f : 32.0f;
    float node_w = std::clamp((stage_w - 2.0f * side_pad - 64.0f) * 0.5f, 96.0f, 152.0f);
    float node_h = 84.0f;
    float left_x  = sx + side_pad;
    float right_x = sx + stage_w - side_pad - node_w;
    float node_y  = sy + 58.0f;
    float beam_x1 = left_x + node_w + 8.0f;
    float beam_x2 = right_x - 8.0f;
    float beam_y  = node_y + node_h * 0.5f;
    float beam_len = std::max(40.0f, beam_x2 - beam_x1);

    auto fit_node_label = [&](const std::string& name, const char* fallback) -> std::string {
        std::string s = name.empty() ? std::string(fallback) : name;
        size_t max_c = static_cast<size_t>(std::max(8.0f, (node_w - 8.0f) / 8.0f));
        if (s.size() > max_c) {
            return (max_c > 3) ? (s.substr(0, max_c - 3) + "...") : s.substr(0, max_c);
        }
        return s;
    };
    std::string h_disp = fit_node_label(host_node_name, "HOST");
    std::string c_disp = fit_node_label(client_node_name, "CLIENT");

    // Pulsing aura around endpoints synced with laser burst phase
    float pulse_glow = 0.5f + 0.5f * static_cast<float>(std::sin(t_sec * 6.0));
    uint8_t aura_alpha = static_cast<uint8_t>(40 + pulse_glow * 75.0f);
    SDL_FRect h_aura = { left_x - 4.0f, node_y - 4.0f, node_w + 8.0f, node_h + 8.0f };
    SDL_FRect c_aura = { right_x - 4.0f, node_y - 4.0f, node_w + 8.0f, node_h + 8.0f };
    SetSdlColor(ren, pal.accent, aura_alpha);
    SDL_RenderRect(ren, &h_aura);
    SDL_RenderRect(ren, &c_aura);

    // Host box (left) + parallel rack LED bars geometry
    SDL_FRect h_box = { left_x, node_y, node_w, node_h };
    SetSdlColor(ren, pal.bg_card_alt, 255);
    SDL_RenderFillRect(ren, &h_box);
    SetSdlColor(ren, pal.accent_dim, 255);
    SDL_RenderRect(ren, &h_box);
    for (int bar = 0; bar < 3; ++bar) {
        float by = node_y + 16.0f + static_cast<float>(bar) * 13.0f;
        SDL_FRect led_bar = { left_x + 16.0f, by, node_w - 32.0f, 7.0f };
        SetSdlColor(ren, pal.accent_soft, 255);
        SDL_RenderFillRect(ren, &led_bar);
        SDL_FRect led_dot = { left_x + 20.0f, by + 2.0f, 10.0f, 3.0f };
        SetSdlColor(ren, pal.accent, static_cast<uint8_t>(160 + (bar == static_cast<int>(t_sec * 5.0) % 3 ? 95 : 0)));
        SDL_RenderFillRect(ren, &led_dot);
    }
    float hw_px = static_cast<float>(h_disp.size()) * 8.0f;
    SDL_RenderDebugText(ren, left_x + std::max(4.0f, (node_w - hw_px) * 0.5f), node_y + 62.0f, h_disp.c_str());

    // Client box (right) + terminal bezel geometry
    SDL_FRect c_box = { right_x, node_y, node_w, node_h };
    SetSdlColor(ren, pal.bg_card_alt, 255);
    SDL_RenderFillRect(ren, &c_box);
    SetSdlColor(ren, pal.accent_dim, 255);
    SDL_RenderRect(ren, &c_box);
    SDL_FRect c_scr = { right_x + 14.0f, node_y + 14.0f, std::max(16.0f, node_w - 28.0f), 38.0f };
    SetSdlColor(ren, pal.accent_soft, 255);
    SDL_RenderFillRect(ren, &c_scr);
    SetSdlColor(ren, pal.accent, 230);
    SDL_RenderRect(ren, &c_scr);
    float cw_px = static_cast<float>(c_disp.size()) * 8.0f;
    SDL_RenderDebugText(ren, right_x + std::max(4.0f, (node_w - cw_px) * 0.5f), node_y + 62.0f, c_disp.c_str());

    // Multi-layer glowing laser beam core (Host -> Client data stream)
    SDL_FRect outer_beam = { beam_x1, beam_y - 6.0f, beam_len, 12.0f };
    SetSdlColor(ren, pal.accent, pal.is_dark ? 32 : 45);
    SDL_RenderFillRect(ren, &outer_beam);

    SDL_FRect mid_beam = { beam_x1, beam_y - 2.0f, beam_len, 4.0f };
    SetSdlColor(ren, pal.accent_dim, 150);
    SDL_RenderFillRect(ren, &mid_beam);

    SetSdlColor(ren, pal.accent, 230);
    SDL_RenderLine(ren, beam_x1, beam_y, beam_x2, beam_y);

    // Subtle secondary return telemetry track (Client -> Host ACK/input)
    SetSdlColor(ren, pal.accent_dim, 110);
    SDL_RenderLine(ren, beam_x1, beam_y + 14.0f, beam_x2, beam_y + 14.0f);

    // High-speed forward laser pulses + trailing photon tails (Host -> Client)
    static constexpr double kPulseOffsets[] = { 0.00, 0.17, 0.31, 0.49, 0.64, 0.78, 0.91 };
    static constexpr double kPulseSpeeds[]  = { 1.85, 2.35, 1.65, 2.60, 2.10, 2.45, 1.95 };
    for (int i = 0; i < 7; ++i) {
        double phase = std::fmod(t_sec * kPulseSpeeds[i] + kPulseOffsets[i], 1.0);
        float px = beam_x1 + static_cast<float>(phase) * std::max(4.0f, beam_len - 22.0f);
        // Trailing bloom clipped strictly within [beam_x1, beam_x2]
        float tail_x = std::max(beam_x1, px - 24.0f);
        float tail_w = std::min(26.0f, std::max(0.0f, beam_x2 - tail_x));
        SDL_FRect tail = { tail_x, beam_y - 3.0f, tail_w, 6.0f };
        SetSdlColor(ren, pal.accent, 115);
        SDL_RenderFillRect(ren, &tail);
        // Bright laser bolt core
        float head_w = std::min(18.0f, std::max(2.0f, beam_x2 - px));
        SDL_FRect head = { px, beam_y - 4.0f, head_w, 8.0f };
        SetSdlColor(ren, pal.is_dark ? RGB(205, 255, 210) : pal.accent, 255);
        SDL_RenderFillRect(ren, &head);

        // Impact spark flash at Client node when a pulse arrives
        if (phase > 0.90) {
            SDL_FRect spark = { beam_x2 - 2.0f, beam_y - 16.0f, 4.0f, 32.0f };
            SetSdlColor(ren, pal.accent, 210);
            SDL_RenderFillRect(ren, &spark);
        }
    }

    // Fast return ACK blips (Client -> Host)
    for (int j = 0; j < 3; ++j) {
        double phase = std::fmod(t_sec * (1.45 + 0.35 * j) + j * 0.33, 1.0);
        float rx = beam_x2 - static_cast<float>(phase) * std::max(4.0f, beam_len - 14.0f);
        float ack_x = std::max(beam_x1, rx - 12.0f);
        float ack_w = std::min(14.0f, std::max(2.0f, beam_x2 - ack_x));
        SDL_FRect ack = { ack_x, beam_y + 12.0f, ack_w, 4.0f };
        SetSdlColor(ren, pal.accent, 210);
        SDL_RenderFillRect(ren, &ack);
    }

    // Live connection status copy below stage beam (ellipsized to card width so text stays inside bounds)
    auto fit_line = [&](const std::string& raw) -> std::string {
        size_t max_chars = static_cast<size_t>(std::max(16.0f, (stage_w - 56.0f) / 8.0f));
        if (raw.size() <= max_chars) return raw;
        if (max_chars <= 3) return raw.substr(0, max_chars);
        return raw.substr(0, max_chars - 3) + "...";
    };

    int dots = static_cast<int>(t_sec * 3.0) % 4;
    std::string dot_str(static_cast<size_t>(dots), '.');
    double denom_ms = static_cast<double>(std::max<int64_t>(1000, host_layout_settling ? 2400 : target_anim_ms));
    double pct = std::clamp(static_cast<double>(std::max<int64_t>(0, elapsed_ms)) / denom_ms, 0.0, host_layout_settling ? 0.96 : 1.0);
    int pct_int = static_cast<int>(pct * 100.0 + 0.5);
    char wait_msg[192];
    if (host_layout_settling) {
        const char* status_txt = !host_layout_status.empty()
            ? host_layout_status.c_str()
            : "Syncing virtual displays, taskbars & app layout";
        std::snprintf(wait_msg, sizeof(wait_msg),
                      "Source: %s | %s (%d%%)%s",
                      host_label.c_str(), status_txt, pct_int, dot_str.c_str());
    } else if (stream_ready) {
        std::snprintf(wait_msg, sizeof(wait_msg),
                      "Source: %s | Stream Locked (%d%%) - Engaging Display%s",
                      host_label.c_str(), pct_int, dot_str.c_str());
    } else if (stream_id > 0) {
        std::snprintf(wait_msg, sizeof(wait_msg),
                      "Source: %s  |  Receiving Virtual Display %u (%d%%)%s",
                      host_label.c_str(), stream_id, pct_int, dot_str.c_str());
    } else {
        std::snprintf(wait_msg, sizeof(wait_msg),
                      "Source: %s  |  Receiving Host Video Stream & Telemetry%s",
                      host_label.c_str(), dot_str.c_str());
    }
    SetSdlColor(ren, pal.text_primary, 255);
    SDL_RenderDebugText(ren, sx + 28.0f, sy + stage_h - 86.0f, fit_line(wait_msg).c_str());

    SetSdlColor(ren, pal.text_secondary, 255);
    const char* tip = host_layout_settling
                          ? "Restoring multi-row taskbars and application monitor positions in the background..."
                          : (stream_ready
                                 ? "Encrypted video stream stabilized; warming up frame buffers..."
                                 : ((stream_id > 0)
                                        ? "Establishing multi-monitor channel (Host must be on Local Console / Winlogon)."
                                        : "Authenticating encrypted UDP telemetry, audio/mic, and input channels..."));
    SDL_RenderDebugText(ren, sx + 28.0f, sy + stage_h - 62.0f, fit_line(tip).c_str());

    // Uplink handshake neon progress bar (5.0s - 7.0s randomized showcase)
    float bar_x = sx + 28.0f;
    float bar_y = sy + stage_h - 34.0f;
    float bar_w = std::max(40.0f, stage_w - 56.0f);
    float bar_h = 10.0f;
    SDL_FRect bar_track = { bar_x, bar_y, bar_w, bar_h };
    SetSdlColor(ren, pal.bg_card_alt, 255);
    SDL_RenderFillRect(ren, &bar_track);
    SetSdlColor(ren, pal.border, 255);
    SDL_RenderRect(ren, &bar_track);
    float fill_w = std::clamp(static_cast<float>(pct) * (bar_w - 4.0f), 0.0f, std::max(0.0f, bar_w - 4.0f));
    if (fill_w > 0.5f) {
        SDL_FRect bar_fill = { bar_x + 2.0f, bar_y + 2.0f, fill_w, bar_h - 4.0f };
        SetSdlColor(ren, pal.accent, 245);
        SDL_RenderFillRect(ren, &bar_fill);
    }

    SDL_SetRenderClipRect(ren, nullptr);
}

// Renders the smart-sized NV12 desktop texture + Developer FPS/Latency HUD + Top Session Control Bar
static void RenderStreamWindow(StreamRenderState* s,
                               const std::string& host_label,
                               bool show_fps_hud,
                               const omni::common::ThemePalette& pal,
                               const std::string& host_node_name = "",
                               const std::string& client_node_name = "") {
    if (!s || !s->renderer || !s->window) return;

    int win_w = 1280, win_h = 720;
    SDL_GetWindowSize(s->window, &win_w, &win_h);
    int pix_w = win_w, pix_h = win_h;
    SDL_GetWindowSizeInPixels(s->window, &pix_w, &pix_h);

    auto now_tp = std::chrono::steady_clock::now();
    int64_t conn_elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        now_tp - s->connect_start_tp).count();
    bool show_connecting_stage = IsStreamInConnectingStage(s, now_tp);

    if (!show_connecting_stage) {
        // Use pixel-exact NEAREST sampling when physical pixel size matches Host resolution 1:1 for razor-sharp text,
        // and smooth LINEAR filtering (+ Luma edge sharpening) when custom-resized
        bool is_native_1to1 = (static_cast<uint32_t>(pix_w) == s->tex_width &&
                               static_cast<uint32_t>(pix_h) == s->tex_height);
        if (is_native_1to1 != s->tex_is_nearest) {
            SDL_SetTextureScaleMode(s->nv12_texture,
                                    is_native_1to1 ? SDL_SCALEMODE_NEAREST : SDL_SCALEMODE_LINEAR);
            s->tex_is_nearest = is_native_1to1;
        }

        SDL_RenderTexture(s->renderer, s->nv12_texture, nullptr, nullptr);
    } else {
        RenderConnectingLaserStage(s->renderer, win_w, win_h, s->stream_id, host_label,
                                   host_node_name, client_node_name,
                                   conn_elapsed_ms, s->connecting_anim_target_ms,
                                   s->nv12_texture != nullptr, pal,
                                   s->host_layout_settling, s->host_layout_status);
    }
    s->ui_dirty = false;

    // Draw Developer FPS & Latency Overlay HUD (toggled via F7 or Top Bar "STATS (F7)")
    if (show_fps_hud) {
        SDL_SetRenderDrawBlendMode(s->renderer, SDL_BLENDMODE_BLEND);
        float max_hud_w = std::max(220.0f, static_cast<float>(win_w) - 16.0f);
        float max_hud_h = std::max(92.0f, static_cast<float>(win_h) - 16.0f);
        float hw = std::min(std::max(s->hud_w, 620.0f), max_hud_w);
        float hh = std::min(std::max(s->hud_h, 92.0f), max_hud_h);
        float hx = std::clamp(s->hud_x, 4.0f, std::max(4.0f, static_cast<float>(win_w) - hw - 4.0f));
        float hy = std::clamp(s->hud_y, 4.0f, std::max(4.0f, static_cast<float>(win_h) - hh - 4.0f));
        SDL_FRect hud_bg = { hx, hy, hw, hh };

        SetSdlColor(s->renderer, pal.bg_card, 236);
        SDL_RenderFillRect(s->renderer, &hud_bg);

        SDL_Rect hud_clip = {
            static_cast<int>(hx + 1.0f), static_cast<int>(hy + 1.0f),
            std::max(1, static_cast<int>(hw - 2.0f)), std::max(1, static_cast<int>(hh - 2.0f))
        };
        SDL_SetRenderClipRect(s->renderer, &hud_clip);

        SDL_FRect header_bg = { hx, hy, hw, 18.0f };
        SetSdlColor(s->renderer, pal.bg_nav, 245);
        SDL_RenderFillRect(s->renderer, &header_bg);

        SetSdlColor(s->renderer, pal.accent, 255);
        SDL_RenderDebugText(s->renderer, hx + 8.0f, hy + 3.0f, "::: STATS HUD (DRAG TO MOVE) :::");
        SetSdlColor(s->renderer, pal.danger, 255);
        SDL_RenderDebugText(s->renderer, hx + hw - 26.0f, hy + 3.0f, "[X]");

        SetSdlColor(s->renderer, pal.accent_dim, 225);
        SDL_RenderRect(s->renderer, &hud_bg);

        SDL_FRect resize_grip = { hx + hw - 14.0f, hy + hh - 14.0f, 12.0f, 12.0f };
        SetSdlColor(s->renderer, pal.accent, 200);
        SDL_RenderRect(s->renderer, &resize_grip);

        std::string uptime_str = omni::common::FormatDurationHhMmSs(s->session_uptime_sec);
        char audio_str[24];
        if (s->current_audio_latency_ms >= 0.0) {
            std::snprintf(audio_str, sizeof(audio_str), "%4.1f ms", s->current_audio_latency_ms);
        } else {
            std::snprintf(audio_str, sizeof(audio_str), "--");
        }
        const auto& pace = s->pacing_tracker.GetLastWindowSummary();
        uint64_t total_drop = s->total_network_dropped + s->total_decode_dropped + s->total_overwritten_dropped;
        uint64_t total_denom = s->rendered_count + total_drop;
        double drop_pct = (total_denom > 0)
            ? (100.0 * static_cast<double>(total_drop) / static_cast<double>(total_denom))
            : 0.0;
        uint64_t total_stalls = s->pacing_tracker.GetSessionJank25ms();

        char line1[160];
        char line2[160];
        char line3[160];
        char line4[160];
        bool is_1to1 = (static_cast<uint32_t>(win_w) == s->frame_width &&
                        static_cast<uint32_t>(win_h) == s->frame_height);
        std::snprintf(line1, sizeof(line1),
                      "FPS: %5.1f | Video: %5.2f ms | Audio: %-7s | %5.2f Mbps",
                      s->current_fps, s->current_latency_ms, audio_str, s->current_bitrate_mbps);
        std::snprintf(line2, sizeof(line2),
                      "Uptime: %s | Host: %ux%u -> Display: %dx%d (%s)",
                      uptime_str.c_str(),
                      s->frame_width, s->frame_height, win_w, win_h,
                      is_1to1 ? "1:1 Native" : "Scaled");
        std::snprintf(line3, sizeof(line3),
                      "Rendered: %llu | Dropped: %llu (%.2f%%) | Stalls: %llu | FEC: %llu",
                      static_cast<unsigned long long>(s->rendered_count),
                      static_cast<unsigned long long>(total_drop),
                      drop_pct,
                      static_cast<unsigned long long>(total_stalls),
                      static_cast<unsigned long long>(s->fec_recovered));
        std::snprintf(line4, sizeof(line4),
                      "P50: %4.1fms | P95: %4.1fms | Jitter: %4.1fms | Smooth: %5.1f%% [F7]",
                      pace.p50_ms, pace.p95_ms, pace.jitter_ms, pace.smoothness_pct);

        SetSdlColor(s->renderer, pal.accent, 255);
        SDL_RenderDebugText(s->renderer, hx + 10.0f, hy + 22.0f, line1);
        SetSdlColor(s->renderer, pal.text_primary, 255);
        SDL_RenderDebugText(s->renderer, hx + 10.0f, hy + 38.0f, line2);
        SetSdlColor(s->renderer, pal.text_secondary, 255);
        SDL_RenderDebugText(s->renderer, hx + 10.0f, hy + 54.0f, line3);
        SetSdlColor(s->renderer, pal.accent_dim, 255);
        SDL_RenderDebugText(s->renderer, hx + 10.0f, hy + 70.0f, line4);
        SDL_SetRenderClipRect(s->renderer, nullptr);
    }

    // Draw Top-Center Floating Session Control Bar using shared layout geometry & strict pill hover
    const bool is_portrait = (s->frame_height > s->frame_width && s->frame_width > 0);
    auto tb_lay = omni::common::ComputeSessionToolbarLayout(
        win_w, s->is_fullscreen, show_fps_hud, s->input_locked, s->options_menu_open, is_portrait);
    bool show_expanded_bar = (!s->relative_mouse_mode && s->toolbar_open);

    if (show_expanded_bar) {
        SDL_SetRenderDrawBlendMode(s->renderer, SDL_BLENDMODE_BLEND);
        SDL_FRect bg = { tb_lay.bar_rect.x, tb_lay.bar_rect.y, tb_lay.bar_rect.w, tb_lay.bar_rect.h };
        SetSdlColor(s->renderer, pal.bg_nav, 244);
        SDL_RenderFillRect(s->renderer, &bg);
        SetSdlColor(s->renderer, pal.accent_dim, 255);
        SDL_RenderRect(s->renderer, &bg);

        SDL_FRect grip = { tb_lay.grip_rect.x, tb_lay.grip_rect.y, tb_lay.grip_rect.w, tb_lay.grip_rect.h };
        SetSdlColor(s->renderer, pal.accent_soft, 255);
        SDL_RenderFillRect(s->renderer, &grip);
        SetSdlColor(s->renderer, pal.accent, 255);
        SDL_RenderDebugText(s->renderer, tb_lay.grip_text_x, tb_lay.grip_text_y, tb_lay.grip_label);

        for (int i = 0; i < tb_lay.button_count; ++i) {
            const auto& btn = tb_lay.buttons[i];
            SDL_FRect r = { btn.rect.x, btn.rect.y, btn.rect.w, btn.rect.h };
            if (btn.danger)      SetSdlColor(s->renderer, pal.danger, 255);
            else if (btn.active) SetSdlColor(s->renderer, pal.accent, 255);
            else                 SetSdlColor(s->renderer, pal.bg_btn, 255);
            SDL_RenderFillRect(s->renderer, &r);
            SetSdlColor(s->renderer, btn.danger ? pal.danger : pal.border, 255);
            SDL_RenderRect(s->renderer, &r);
            SetSdlColor(s->renderer,
                        btn.danger ? RGB(255, 255, 255)
                                   : (btn.active ? pal.text_on_accent : pal.text_primary),
                        255);
            SDL_RenderDebugText(s->renderer, btn.text_x, btn.text_y, btn.label);
        }

        if (s->options_menu_open) {
            auto opt_lay = omni::common::ComputeSessionOptionsMenuLayout(
                tb_lay, s->gamepad_enabled, s->webcam_enabled, s->clipboard_enabled,
                s->printers_enabled, s->mic_enabled, s->audio_enabled);
            SDL_FRect menu_bg = {
                opt_lay.menu_rect.x, opt_lay.menu_rect.y, opt_lay.menu_rect.w, opt_lay.menu_rect.h
            };
            SetSdlColor(s->renderer, pal.bg_nav, 248);
            SDL_RenderFillRect(s->renderer, &menu_bg);
            SetSdlColor(s->renderer, pal.accent_dim, 255);
            SDL_RenderRect(s->renderer, &menu_bg);

            for (int i = 0; i < omni::common::SessionOptionsMenuLayout::kItemCount; ++i) {
                const auto& it = opt_lay.items[i];
                bool hov = (s->hovered_option == it.id);
                SDL_FRect rr = { it.rect.x, it.rect.y, it.rect.w, it.rect.h };
                SetSdlColor(s->renderer, hov ? pal.accent_soft : pal.bg_btn, hov ? 250 : 210);
                SDL_RenderFillRect(s->renderer, &rr);
                SetSdlColor(s->renderer, hov ? pal.accent : pal.border, 190);
                SDL_RenderRect(s->renderer, &rr);

                SDL_FRect ck = { it.check_rect.x, it.check_rect.y, it.check_rect.w, it.check_rect.h };
                if (it.enabled) {
                    SetSdlColor(s->renderer, pal.accent, 255);
                    SDL_RenderFillRect(s->renderer, &ck);
                    SetSdlColor(s->renderer, pal.text_on_accent, 255);
                    SDL_RenderLine(s->renderer, ck.x + 2.5f, ck.y + 6.0f, ck.x + 5.0f, ck.y + 9.0f);
                    SDL_RenderLine(s->renderer, ck.x + 5.0f, ck.y + 9.0f, ck.x + 9.5f, ck.y + 3.0f);
                } else {
                    SetSdlColor(s->renderer, pal.bg_nav, 255);
                    SDL_RenderFillRect(s->renderer, &ck);
                    SetSdlColor(s->renderer, pal.border, 255);
                    SDL_RenderRect(s->renderer, &ck);
                }

                SetSdlColor(s->renderer, pal.text_primary, 255);
                SDL_RenderDebugText(s->renderer, it.text_x, it.text_y, it.label);
                SetSdlColor(s->renderer, it.enabled ? pal.accent : pal.text_secondary, 255);
                SDL_RenderDebugText(s->renderer, it.state_x, it.text_y, it.enabled ? "ON" : "OFF");
            }
        }
    } else if (!s->relative_mouse_mode) {
        SDL_FRect pill = { tb_lay.pill_rect.x, tb_lay.pill_rect.y, tb_lay.pill_rect.w, tb_lay.pill_rect.h };
        SetSdlColor(s->renderer, pal.accent, 210);
        SDL_RenderFillRect(s->renderer, &pill);
    }

    SDL_RenderPresent(s->renderer);
}

static uint32_t SdlKeyToWin32Vk(SDL_Scancode scancode, SDL_Keycode key, uint16_t raw_scan, SDL_Keymod mod = 0) {
    // 1. Handle physical Numpad keys BEFORE MapVirtualKeyA(raw_scan): Windows MapVirtualKeyA maps
    //    numpad scancodes (0x47..0x53) to VK_HOME/VK_UP/VK_END/VK_CLEAR regardless of NumLock state,
    //    which breaks typing numbers 0..9 on the Numpad!
    const bool numlock_on = ((mod & SDL_KMOD_NUM) != 0);
    if (scancode >= SDL_SCANCODE_KP_1 && scancode <= SDL_SCANCODE_KP_9) {
        if (numlock_on || (key >= SDLK_KP_1 && key <= SDLK_KP_9)) {
            return static_cast<uint32_t>(VK_NUMPAD1 + (scancode - SDL_SCANCODE_KP_1));
        }
        static constexpr UINT kKpNavVks[9] = {
            VK_END, VK_DOWN, VK_NEXT, VK_LEFT, VK_CLEAR, VK_RIGHT, VK_HOME, VK_UP, VK_PRIOR
        };
        return static_cast<uint32_t>(kKpNavVks[scancode - SDL_SCANCODE_KP_1]);
    }
    switch (scancode) {
        case SDL_SCANCODE_KP_0:
            return (numlock_on || key == SDLK_KP_0) ? static_cast<uint32_t>(VK_NUMPAD0)
                                                   : static_cast<uint32_t>(VK_INSERT);
        case SDL_SCANCODE_KP_PERIOD:
            return (numlock_on || key == SDLK_KP_PERIOD) ? static_cast<uint32_t>(VK_DECIMAL)
                                                        : static_cast<uint32_t>(VK_DELETE);
        case SDL_SCANCODE_KP_DIVIDE:    return VK_DIVIDE;
        case SDL_SCANCODE_KP_MULTIPLY:  return VK_MULTIPLY;
        case SDL_SCANCODE_KP_MINUS:     return VK_SUBTRACT;
        case SDL_SCANCODE_KP_PLUS:      return VK_ADD;
        case SDL_SCANCODE_KP_ENTER:     return VK_RETURN;
        default: break;
    }

    // 2. If we have a native Windows scan code from SDL on Windows client, map it directly
    if (raw_scan != 0) {
        UINT vk = MapVirtualKeyA(raw_scan & 0xFFu, MAPVK_VSC_TO_VK_EX);
        if (vk != 0) return vk;
    }

    // 2. Map punctuation & OEM symbols by physical scancode (consistent regardless of Shift/Caps/Alt state)
    switch (scancode) {
        case SDL_SCANCODE_SEMICOLON:    return VK_OEM_1;      // ; and :
        case SDL_SCANCODE_EQUALS:       return VK_OEM_PLUS;   // = and +
        case SDL_SCANCODE_COMMA:        return VK_OEM_COMMA;  // , and <
        case SDL_SCANCODE_MINUS:        return VK_OEM_MINUS;  // - and _
        case SDL_SCANCODE_PERIOD:       return VK_OEM_PERIOD; // . and >
        case SDL_SCANCODE_SLASH:        return VK_OEM_2;      // / and ?
        case SDL_SCANCODE_GRAVE:        return VK_OEM_3;      // ` and ~
        case SDL_SCANCODE_LEFTBRACKET:  return VK_OEM_4;      // [ and {
        case SDL_SCANCODE_BACKSLASH:    return VK_OEM_5;      // \ and |
        case SDL_SCANCODE_RIGHTBRACKET: return VK_OEM_6;      // ] and }
        case SDL_SCANCODE_APOSTROPHE:   return VK_OEM_7;      // ' and "
        default: break;
    }

    // 3. Map letters, numbers, function keys, and keypad keys by scancode
    if (scancode >= SDL_SCANCODE_A && scancode <= SDL_SCANCODE_Z) {
        return static_cast<uint32_t>('A' + (scancode - SDL_SCANCODE_A));
    }
    if (scancode >= SDL_SCANCODE_1 && scancode <= SDL_SCANCODE_9) {
        return static_cast<uint32_t>('1' + (scancode - SDL_SCANCODE_1));
    }
    if (scancode == SDL_SCANCODE_0) return static_cast<uint32_t>('0');
    if (scancode >= SDL_SCANCODE_F1 && scancode <= SDL_SCANCODE_F12) {
        return static_cast<uint32_t>(VK_F1 + (scancode - SDL_SCANCODE_F1));
    }
    if (scancode >= SDL_SCANCODE_F13 && scancode <= SDL_SCANCODE_F24) {
        return static_cast<uint32_t>(VK_F13 + (scancode - SDL_SCANCODE_F13));
    }
    if (scancode >= SDL_SCANCODE_KP_1 && scancode <= SDL_SCANCODE_KP_9) {
        return static_cast<uint32_t>(VK_NUMPAD1 + (scancode - SDL_SCANCODE_KP_1));
    }

    // Standard Control & Editing Keys by scancode
    switch (scancode) {
        case SDL_SCANCODE_RETURN:       return VK_RETURN;
        case SDL_SCANCODE_ESCAPE:       return VK_ESCAPE;
        case SDL_SCANCODE_BACKSPACE:    return VK_BACK;
        case SDL_SCANCODE_TAB:          return VK_TAB;
        case SDL_SCANCODE_SPACE:        return VK_SPACE;
        case SDL_SCANCODE_LEFT:         return VK_LEFT;
        case SDL_SCANCODE_RIGHT:        return VK_RIGHT;
        case SDL_SCANCODE_UP:           return VK_UP;
        case SDL_SCANCODE_DOWN:         return VK_DOWN;
        case SDL_SCANCODE_LSHIFT:       return VK_LSHIFT;
        case SDL_SCANCODE_RSHIFT:       return VK_RSHIFT;
        case SDL_SCANCODE_LCTRL:        return VK_LCONTROL;
        case SDL_SCANCODE_RCTRL:        return VK_RCONTROL;
        case SDL_SCANCODE_LALT:         return VK_LMENU;
        case SDL_SCANCODE_RALT:         return VK_RMENU;
        case SDL_SCANCODE_LGUI:         return VK_LWIN;
        case SDL_SCANCODE_RGUI:         return VK_RWIN;
        case SDL_SCANCODE_APPLICATION:  return VK_APPS;
        case SDL_SCANCODE_INSERT:       return VK_INSERT;
        case SDL_SCANCODE_DELETE:       return VK_DELETE;
        case SDL_SCANCODE_HOME:         return VK_HOME;
        case SDL_SCANCODE_END:          return VK_END;
        case SDL_SCANCODE_PAGEUP:       return VK_PRIOR;
        case SDL_SCANCODE_PAGEDOWN:     return VK_NEXT;
        case SDL_SCANCODE_CAPSLOCK:     return VK_CAPITAL;
        case SDL_SCANCODE_SCROLLLOCK:   return VK_SCROLL;
        case SDL_SCANCODE_NUMLOCKCLEAR: return VK_NUMLOCK;
        case SDL_SCANCODE_PRINTSCREEN:  return VK_SNAPSHOT;
        case SDL_SCANCODE_PAUSE:        return VK_PAUSE;
        case SDL_SCANCODE_MUTE:         return VK_VOLUME_MUTE;
        case SDL_SCANCODE_VOLUMEUP:     return VK_VOLUME_UP;
        case SDL_SCANCODE_VOLUMEDOWN:   return VK_VOLUME_DOWN;
        case SDL_SCANCODE_SLEEP:        return VK_SLEEP;
        case SDL_SCANCODE_KP_0:         return VK_NUMPAD0;
        case SDL_SCANCODE_KP_PERIOD:    return VK_DECIMAL;
        case SDL_SCANCODE_KP_DIVIDE:    return VK_DIVIDE;
        case SDL_SCANCODE_KP_MULTIPLY:  return VK_MULTIPLY;
        case SDL_SCANCODE_KP_MINUS:     return VK_SUBTRACT;
        case SDL_SCANCODE_KP_PLUS:      return VK_ADD;
        case SDL_SCANCODE_KP_ENTER:     return VK_RETURN;
        default: break;
    }

    // 4. Fallback to keycode or VkKeyScanA
    if (key > 0 && key < 128) {
        SHORT vk_scan = VkKeyScanA(static_cast<char>(key));
        if (vk_scan != -1) {
            return static_cast<uint32_t>(LOBYTE(vk_scan));
        }
    }
    return 0;
}

struct LowLevelWinKeyHookContext {
    std::mutex mtx;
    ClientNetworkEngine* net = nullptr;
    omni::common::WinKeyRedirectMode mode = omni::common::WinKeyRedirectMode::FullscreenOnly;
    bool relative_mouse_mode = false;
    std::vector<HWND> stream_hwnds;
    std::vector<bool> stream_is_fullscreen;
    std::vector<bool> stream_input_locked;
    std::array<bool, 256> remote_keys_down{};
    std::array<uint8_t, 256> remote_key_stream_id{};
    std::array<uint32_t, 256> remote_key_scan_code{};
    HHOOK hook = nullptr;
};
static LowLevelWinKeyHookContext g_winkey_ctx;

static void FlushHeldRemoteKeysFromHook() {
    std::vector<ClientInputPacket> release_pkts;
    ClientNetworkEngine* net_ptr = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_winkey_ctx.mtx);
        net_ptr = g_winkey_ctx.net;
        if (net_ptr) {
            for (uint32_t vk = 1; vk < 256; ++vk) {
                if (g_winkey_ctx.remote_keys_down[vk]) {
                    g_winkey_ctx.remote_keys_down[vk] = false;
                    ClientInputPacket pkt{};
                    pkt.msg_type = INPUT_MSG_KEY;
                    pkt.stream_id = g_winkey_ctx.remote_key_stream_id[vk];
                    pkt.button_or_state = 0;
                    pkt.vk_code = vk;
                    pkt.scan_code = g_winkey_ctx.remote_key_scan_code[vk];
                    pkt.client_time_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());
                    release_pkts.push_back(pkt);
                }
            }
        } else {
            g_winkey_ctx.remote_keys_down.fill(false);
        }
    }
    if (net_ptr) {
        for (const auto& pkt : release_pkts) {
            net_ptr->SendInputPacket(pkt);
        }
    }
}

static LRESULT CALLBACK OmniLowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && lParam) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        const uint32_t vk = kb->vkCode;
        const bool is_down = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
        const bool is_up   = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
        if ((is_down || is_up) && vk > 0 && vk < 256) {
            const bool alt_down  = (kb->flags & LLKHF_ALTDOWN) != 0 || (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
            const bool ctrl_down = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
            const uint32_t wire_scan = omni::common::EncodeLowLevelWireScanCode(
                vk, kb->scanCode, (kb->flags & LLKHF_EXTENDED) != 0);

            ClientNetworkEngine* net_ptr = nullptr;
            uint8_t stream_id = 0;
            bool forward = false;
            {
                std::lock_guard<std::mutex> lk(g_winkey_ctx.mtx);
                if (g_winkey_ctx.net) {
                    HWND fg = GetForegroundWindow();
                    bool focused = false;
                    bool focused_fs = false;
                    bool focused_locked = false;
                    for (size_t i = 0; i < g_winkey_ctx.stream_hwnds.size(); ++i) {
                        if (g_winkey_ctx.stream_hwnds[i] && g_winkey_ctx.stream_hwnds[i] == fg) {
                            focused = true;
                            stream_id = static_cast<uint8_t>(i);
                            focused_fs = (i < g_winkey_ctx.stream_is_fullscreen.size())
                                ? g_winkey_ctx.stream_is_fullscreen[i] : false;
                            focused_locked = (i < g_winkey_ctx.stream_input_locked.size())
                                ? g_winkey_ctx.stream_input_locked[i] : false;
                            break;
                        }
                    }

                    if (is_up && g_winkey_ctx.remote_keys_down[vk]) {
                        // Always deliver matching keyup to remote for any key whose keydown we intercepted,
                        // even if focus or fullscreen changed while the key was held.
                        g_winkey_ctx.remote_keys_down[vk] = false;
                        stream_id = g_winkey_ctx.remote_key_stream_id[vk];
                        net_ptr = g_winkey_ctx.net;
                        forward = true;
                    } else if (focused) {
                        const bool capture_all = omni::common::ShouldCaptureAllKeysForRemote(
                            static_cast<int>(g_winkey_ctx.mode), true, focused_fs, focused_locked);
                        if (omni::common::ShouldLowLevelHookInterceptKey(
                                vk, capture_all, alt_down, ctrl_down, g_winkey_ctx.relative_mouse_mode)) {
                            if (is_down) {
                                g_winkey_ctx.remote_keys_down[vk] = true;
                                g_winkey_ctx.remote_key_stream_id[vk] = stream_id;
                                g_winkey_ctx.remote_key_scan_code[vk] = wire_scan;
                                net_ptr = g_winkey_ctx.net;
                                forward = true;
                            }
                            // For an unpaired keyup (key pressed before entering remote focus), allow
                            // CallNextHookEx to run so local Windows never leaves a modifier stuck down.
                        }
                    }
                }
            }

            if (forward && net_ptr) {
                ClientInputPacket pkt{};
                pkt.msg_type = INPUT_MSG_KEY;
                pkt.stream_id = stream_id;
                pkt.button_or_state = is_down ? 1 : 0;
                pkt.vk_code = vk;
                pkt.scan_code = wire_scan;
                pkt.client_time_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());
                net_ptr->SendInputPacket(pkt);
                return 1; // Intercept so local Windows (PrintScreen, Win combos, Alt+F4, F-keys, media keys) never steals it
            }
        }
    }
    return CallNextHookEx(g_winkey_ctx.hook, nCode, wParam, lParam);
}

int main(int argc, char* argv[]) {
    // Enable 1ms High-Resolution System Timer and Per-Monitor V2 DPI Awareness for 60-240 FPS rendering
    timeBeginPeriod(1);
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    omni::common::Logger::Instance().Init("omni_client");
    OMNI_LOG_INFO("=== Omni RD Client v%s (PID: %lu) Started ===", OMNI_RD_VERSION_STR, GetCurrentProcessId());

    std::string host_ip = "127.0.0.1";
    uint16_t video_port = DEFAULT_VIDEO_UDP_PORT;
    uint16_t input_port = DEFAULT_INPUT_UDP_PORT;
    int num_windows = 1;
    int win_width = 1366;
    int win_height = 768;
    bool match_host_native = true;
    bool start_fullscreen = false;
    bool borderless = false;
    bool enable_webcam = true;
    bool enable_mic = true;
    bool enable_host_audio = true;
    int  win_key_mode = 0;
    bool enable_clipboard = true;
    bool enable_printers = true;
    bool enable_drives = false;
    std::string shared_drives = "*";
    std::string preferred_webcam;
    bool enable_gamepad = true;
    bool enable_ports = false;
    bool enable_smart_card_webauthn = false;
    bool enable_location = false;
    bool minimize_to_tray = false;
    bool start_in_tray = false;
    bool allow_multiple = false;
    bool force_new_window = false;
    bool admin_mode = false;
    bool show_debug_console = false;
    bool show_fps_hud = false;
    bool rdp_user_logon = true;
    std::string win_username;
    std::string win_password;
    std::string conn_string_input;
    std::string usbip_bus_id;
    int duration_seconds = 0;
    bool show_launcher_gui = true;
    int initial_tab = 0;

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
        } else if (arg == "--fullscreen") {
            start_fullscreen = true;
        } else if (arg == "--webcam") {
            enable_webcam = true;
        } else if (arg == "--no-webcam") {
            enable_webcam = false;
        } else if (arg == "--webcam-name" && i + 1 < argc) {
            preferred_webcam = argv[++i];
        } else if (arg == "--no-mic") {
            enable_mic = false;
        } else if (arg == "--no-audio") {
            enable_host_audio = false;
        } else if (arg == "--no-gamepad") {
            enable_gamepad = false;
        } else if (arg == "--no-clipboard") {
            enable_clipboard = false;
        } else if (arg == "--no-printers") {
            enable_printers = false;
        } else if (arg == "--drives" && i + 1 < argc) {
            enable_drives = true;
            shared_drives = argv[++i];
        } else if (arg == "--ports") {
            enable_ports = true;
        } else if (arg == "--smartcard") {
            enable_smart_card_webauthn = true;
        } else if (arg == "--location") {
            enable_location = true;
        } else if (arg == "--win-keys" && i + 1 < argc) {
            win_key_mode = std::clamp(std::stoi(argv[++i]), 0, 2);
        } else if (arg == "--minimize-to-tray") {
            minimize_to_tray = true;
        } else if (arg == "--tray") {
            start_in_tray = true;
        } else if (arg == "--new-window") {
            force_new_window = true;
        } else if (arg == "--allow-multiple") {
            allow_multiple = true;
        } else if (_stricmp(arg.c_str(), "-admin") == 0 || _stricmp(arg.c_str(), "--admin") == 0) {
            admin_mode = true;
        } else if (arg == "--show-console") {
            show_debug_console = true;
        } else if (arg == "--show-fps") {
            show_fps_hud = true;
        } else if (arg == "--verbose-log") {
            omni::common::Logger::Instance().SetEnhancedLogging(true);
        } else if (arg == "--usbip-bus" && i + 1 < argc) {
            usbip_bus_id = argv[++i];
        } else if (arg == "--size" && i + 2 < argc) {
            win_width = std::stoi(argv[++i]);
            win_height = std::stoi(argv[++i]);
            match_host_native = false;
        } else if (arg == "--duration" && i + 1 < argc) {
            duration_seconds = std::stoi(argv[++i]);
            show_launcher_gui = false;
            rdp_user_logon = false;
        } else if (arg == "--connect") {
            show_launcher_gui = false;
        } else if (arg == "--host") {
            initial_tab = 1;
        } else if (arg == "--tab" && i + 1 < argc) {
            std::string tab = argv[++i];
            if (_stricmp(tab.c_str(), "host") == 0) initial_tab = 1;
            else if (_stricmp(tab.c_str(), "settings") == 0) initial_tab = 2;
            else if (_stricmp(tab.c_str(), "logs") == 0) initial_tab = 3;
            else initial_tab = 0;
        }
    }

    const bool is_interactive_gui = (duration_seconds == 0 && !allow_multiple);
    // Destroy order matters: app_tray (NIM_DELETE) runs BEFORE tray_coord releases the mutex
    // so there is zero overlap of two system tray icons during ownership failover.
    omni::common::ClientTrayCoordinator tray_coord;
    omni::common::ClientTrayController app_tray;
    if (is_interactive_gui) {
        tray_coord.Initialize();
        bool owns_tray = tray_coord.TryAcquireTrayOwnership();
        if (start_in_tray && !owns_tray) {
            OMNI_LOG_INFO("Another Omni RD instance already owns the system tray icon; skipping duplicate --tray launch.");
            timeEndPeriod(1);
            return 0;
        }
        if (!owns_tray && !start_in_tray && !force_new_window && show_launcher_gui &&
            tray_coord.TryWakeHiddenIdleLauncher()) {
            OMNI_LOG_INFO("Signaled existing idle tray Launcher window to restore and exiting.");
            timeEndPeriod(1);
            return 0;
        }
        OMNI_LOG_INFO("Multi-instance client ready (tray_owner=%s, force_new_window=%s)",
                      owns_tray ? "YES" : "NO", force_new_window ? "YES" : "NO");
    }

    if (duration_seconds > 0) {
        AttachConsole(ATTACH_PARENT_PROCESS);
    } else {
        DebugConsole::Initialize("Omni RD v" OMNI_RD_VERSION_STR " - Debug Console (CMD)", show_debug_console);
    }

    // Ensure clicking an unfocused monitor window (especially switching between multi-monitor
    // Client windows or returning from local desktop) focuses AND delivers the click on press #1.
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
    // Unscaled raw relative mouse deltas (1:1 gaming precision) & low-latency audio buffer hints.
    SDL_SetHint("SDL_MOUSE_RELATIVE_SYSTEM_SCALE", "0");
    SDL_SetHint("SDL_AUDIO_DEVICE_SAMPLE_FRAMES", "256");
    // Never inhibit Windows idle screen-off / sleep timers while Client windows are open.
    SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "1");

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
        std::printf("[Client] SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
    SDL_EnableScreenSaver();

    // Outer session loop so clicking "DISCONNECT" cleanly returns to the Connection Dialog
    while (true) {
        std::string host_display_label = host_ip;
        std::string host_node_name = host_ip;
        std::string client_id = omni::common::GetOrCreateClientId();
        std::string saved_host_id;
        std::string client_trust_token;
        std::string invite_id;
        std::string invite_secret;
        bool        invite_one_time = false;
        int64_t     invite_expires_epoch = 0;
        std::string client_node_name = "OMNI-CLIENT";
        {
            char cn[64] = {};
            DWORD csz = sizeof(cn);
            if (GetComputerNameA(cn, &csz) && cn[0]) {
                client_node_name = cn;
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
            cfg.match_host_native = match_host_native;
            cfg.start_fullscreen = start_fullscreen;
            cfg.borderless = borderless;
            cfg.enable_mic = enable_mic;
            cfg.enable_webcam = enable_webcam;
            cfg.enable_host_audio = enable_host_audio;
            cfg.win_key_mode = win_key_mode;
            cfg.enable_clipboard = enable_clipboard;
            cfg.enable_printers = enable_printers;
            cfg.enable_drives = enable_drives;
            cfg.shared_drives = shared_drives;
            cfg.preferred_webcam = preferred_webcam;
            cfg.available_webcams.clear();
            if (SDL_InitSubSystem(SDL_INIT_CAMERA)) {
                int cam_cnt = 0;
                SDL_CameraID* cam_ids = SDL_GetCameras(&cam_cnt);
                if (cam_ids) {
                    for (int ci = 0; ci < cam_cnt; ++ci) {
                        const char* cname = SDL_GetCameraName(cam_ids[ci]);
                        if (cname && cname[0]) cfg.available_webcams.emplace_back(cname);
                    }
                    SDL_free(cam_ids);
                }
            }
            cfg.enable_gamepad = enable_gamepad;
            cfg.enable_ports = enable_ports;
            cfg.enable_smart_card_webauthn = enable_smart_card_webauthn;
            cfg.usbip_bus_id = usbip_bus_id;
            cfg.enable_location = enable_location;
            cfg.minimize_to_tray = minimize_to_tray;
            cfg.start_in_tray = start_in_tray;
            start_in_tray = false; // only start hidden on initial --tray launch
            cfg.show_fps_hud = show_fps_hud;
            cfg.show_debug_console = DebugConsole::IsVisible();
            cfg.enhanced_logging = omni::common::Logger::Instance().IsEnhancedLoggingEnabled();
            cfg.rdp_user_logon = rdp_user_logon;
            cfg.allow_mirror_mode = admin_mode;
            cfg.win_username = win_username;
            cfg.win_password = win_password;
            cfg.conn_string_input = conn_string_input;
            cfg.initial_tab = initial_tab;
            initial_tab = 0; // subsequent disconnects return to Connect tab by default

            if (!ClientLauncherDialog::Show(
                    cfg,
                    is_interactive_gui ? &tray_coord : nullptr,
                    is_interactive_gui ? &app_tray : nullptr)) {
                break; // User clicked Cancel or closed the Launcher Dialog
            }

            host_ip = cfg.host_ip;
            video_port = cfg.video_port > 0 ? cfg.video_port : DEFAULT_VIDEO_UDP_PORT;
            input_port = cfg.input_port > 0 ? cfg.input_port : DEFAULT_INPUT_UDP_PORT;
            saved_host_id = cfg.saved_host_id;
            client_trust_token = cfg.trust_token;
            invite_id = cfg.invite_id;
            invite_secret = cfg.invite_secret;
            invite_one_time = cfg.key_one_time;
            invite_expires_epoch = cfg.key_expires_epoch;
            host_display_label = cfg.host_custom_name.empty()
                                     ? cfg.host_ip
                                     : (cfg.host_custom_name + " (" + cfg.host_ip + ")");
            host_node_name = cfg.host_custom_name.empty() ? cfg.host_ip : cfg.host_custom_name;
            num_windows = cfg.num_monitors;
            win_width = cfg.win_width;
            win_height = cfg.win_height;
            match_host_native = cfg.match_host_native;
            start_fullscreen = cfg.start_fullscreen;
            borderless = cfg.borderless;
            enable_mic = cfg.enable_mic;
            enable_webcam = cfg.enable_webcam;
            enable_host_audio = cfg.enable_host_audio;
            win_key_mode = cfg.win_key_mode;
            enable_clipboard = cfg.enable_clipboard;
            enable_printers = cfg.enable_printers;
            enable_drives = cfg.enable_drives;
            shared_drives = cfg.shared_drives;
            preferred_webcam = cfg.preferred_webcam;
            enable_gamepad = cfg.enable_gamepad;
            enable_ports = cfg.enable_ports;
            enable_smart_card_webauthn = cfg.enable_smart_card_webauthn;
            usbip_bus_id = cfg.usbip_bus_id;
            enable_location = cfg.enable_location;
            minimize_to_tray = cfg.minimize_to_tray;
            show_fps_hud = cfg.show_fps_hud;
            rdp_user_logon = cfg.rdp_user_logon;
            win_username = cfg.win_username;
            win_password = cfg.win_password;
            conn_string_input = cfg.conn_string_input;
            DebugConsole::SetVisible(cfg.show_debug_console);
        }

        if (is_interactive_gui && tray_coord.OwnsTray()) {
            std::string tip = "Omni RD - Connecting to " + host_node_name + "...";
            app_tray.EnsureCreated(false, tip.c_str());
        }

        const omni::common::ThemePalette session_palette = omni::common::GetActiveThemePalette();

        std::printf("====================================================================\n");
        std::printf("  Omni RD v%s SDL3 Client: Multi-Window Hardware Decode & Input Sync\n", OMNI_RD_VERSION_STR);
        std::printf("====================================================================\n");

        int64_t session_connect_anim_ms = omni::common::ComputeRandomConnectingAnimMs();
        OMNI_LOG_INFO("Connecting to host %s (video port %u, input port %u), monitors=%d, res=%dx%d, mode=%s, connect_anim=%.1fs",
                       host_ip.c_str(), video_port, input_port, num_windows, win_width, win_height,
                       rdp_user_logon ? "Windows/AD Logon" : "Mirror Session",
                       static_cast<double>(session_connect_anim_ms) / 1000.0);
        OMNI_LOG_ACT("SessionStart: host=%s monitors=%d req_res=%dx%d match_host_native=%s start_fullscreen=%s borderless=%s mic=%s webcam=%s stats_hud=%s console=%s enhanced_log=%s mode=%s usbip=%s connect_anim_ms=%lld",
                      host_ip.c_str(), num_windows, win_width, win_height,
                      match_host_native ? "ON" : "OFF",
                      start_fullscreen ? "ON" : "OFF",
                      borderless ? "ON" : "OFF",
                      enable_mic ? "ON" : "OFF",
                      enable_webcam ? "ON" : "OFF",
                      show_fps_hud ? "ON" : "OFF",
                      DebugConsole::IsVisible() ? "ON" : "OFF",
                      omni::common::Logger::Instance().IsEnhancedLoggingEnabled() ? "ON" : "OFF",
                      rdp_user_logon ? "RDP_LOGON" : "MIRROR",
                      usbip_bus_id.empty() ? "none" : usbip_bus_id.c_str(),
                      static_cast<long long>(session_connect_anim_ms));

        // 1. Initialize Cross-Monitor Input Mapper & Multiplexed UDP Receiver first
        CrossMonitorInputMapper input_mapper;
        ClientNetworkEngine net_engine;
        std::atomic<uint32_t> actual_host_monitors{0};
        std::atomic<uint8_t> g_remote_cursor_type{0};
        std::atomic<bool> cursor_shape_dirty{false};
        SDL_Cursor* last_applied_cursor = nullptr;
        auto apply_cursor_if_changed = [&last_applied_cursor](SDL_Cursor* desired) {
            if (desired && desired != last_applied_cursor) {
                SDL_SetCursor(desired);
                last_applied_cursor = desired;
            }
        };

        net_engine.SetCursorCallback([&g_remote_cursor_type, &cursor_shape_dirty](const CursorShapePacket& pkt) {
            g_remote_cursor_type.store(pkt.cursor_type, std::memory_order_release);
            cursor_shape_dirty.store(true, std::memory_order_release);
        });

        net_engine.SetTopologyCallback([&input_mapper, &actual_host_monitors](const TopologyPacket& topo) {
            input_mapper.UpdateTopology(topo);
            if (topo.num_monitors >= 1 && topo.num_monitors <= 4) {
                actual_host_monitors.store(topo.num_monitors, std::memory_order_relaxed);
            }
        });

        std::mutex auth_mutex;
        bool auth_received = false;
        SessionAuthResponseExtendedPacket auth_resp = {};
        net_engine.SetAuthResultCallback([&auth_mutex, &auth_received, &auth_resp](const SessionAuthResponseExtendedPacket& resp) {
            std::lock_guard<std::mutex> lock(auth_mutex);
            auth_resp = resp;
            auth_received = true;
        });

        std::mutex notice_mutex;
        std::string remote_disconnect_notice;
        std::atomic<bool> remote_disconnect_triggered{false};
        std::atomic<bool> remote_disconnect_rejected{false};
        std::atomic<bool> host_layout_settling_flag{false};
        std::string host_layout_status_text;
        std::atomic<uint8_t> any_new_frame_ready{0};
        HANDLE frame_ready_event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
        net_engine.SetSessionNoticeCallback([&notice_mutex, &remote_disconnect_notice,
                                             &remote_disconnect_triggered, &remote_disconnect_rejected,
                                             &host_layout_settling_flag, &host_layout_status_text,
                                             &any_new_frame_ready, frame_ready_event](
                                                const SessionNoticePacket& notice) {
            if (notice.notice_type == SESSION_NOTICE_LAYOUT_SETTLING ||
                notice.notice_type == SESSION_NOTICE_LAYOUT_READY) {
                bool settling = (notice.notice_type == SESSION_NOTICE_LAYOUT_SETTLING);
                {
                    std::lock_guard<std::mutex> lock(notice_mutex);
                    host_layout_status_text = notice.message;
                }
                host_layout_settling_flag.store(settling, std::memory_order_release);
                any_new_frame_ready.store(1, std::memory_order_release);
                if (frame_ready_event) SetEvent(frame_ready_event);
                WakeByAddressSingle(&any_new_frame_ready);
                return;
            }
            if (notice.notice_type == SESSION_NOTICE_DISCONNECTED_OTHER_USER ||
                notice.notice_type == SESSION_NOTICE_DISCONNECTED_BY_HOST ||
                notice.notice_type == SESSION_NOTICE_CLIENT_REJECTED) {
                {
                    std::lock_guard<std::mutex> lock(notice_mutex);
                    remote_disconnect_notice = notice.message;
                }
                if (notice.notice_type == SESSION_NOTICE_CLIENT_REJECTED) {
                    remote_disconnect_rejected.store(true, std::memory_order_release);
                }
                remote_disconnect_triggered.store(true, std::memory_order_release);
                any_new_frame_ready.store(1, std::memory_order_release);
                if (frame_ready_event) SetEvent(frame_ready_event);
                WakeByAddressSingle(&any_new_frame_ready);
            }
        });

        std::vector<std::unique_ptr<StreamRenderState>> streams;
        std::vector<std::unique_ptr<AsyncStreamDecoder>> decoders;

        std::mutex remote_clip_mutex;
        std::condition_variable clip_cv;
        std::string pending_remote_clip;
        uint8_t pending_remote_clip_format = omni::CLIPBOARD_FORMAT_TEXT;
        bool has_pending_remote_clip = false;
        std::atomic<bool> clip_enabled_flag{enable_clipboard};
        std::atomic<bool> clip_worker_running{false};
        net_engine.SetClipboardCallback([&remote_clip_mutex, &clip_cv, &pending_remote_clip, &pending_remote_clip_format, &has_pending_remote_clip](const std::string& payload, uint8_t format) {
            {
                std::lock_guard<std::mutex> lock(remote_clip_mutex);
                pending_remote_clip = payload;
                pending_remote_clip_format = format;
                has_pending_remote_clip = true;
            }
            clip_cv.notify_one();
        });

        net_engine.SetFrameCallback([&decoders, &net_engine](
            uint8_t stream_id,
            const uint8_t* data,
            size_t size,
            uint16_t frame_id,
            uint64_t capture_qpc_us,
            uint8_t codec_flags) {
            if (frame_id <= 5 || frame_id % 120 == 0) {
                int64_t recv_time_us = QpcClock::NowMicroseconds();
                double latency_ms = 0.0;
                if (net_engine.HasClockOffset()) {
                    int64_t host_cap_client_time = static_cast<int64_t>(capture_qpc_us) - net_engine.GetClockOffsetUs();
                    latency_ms = static_cast<double>(recv_time_us - host_cap_client_time) / 1000.0;
                }
                OMNI_LOG_DEC(LOG_LEVEL_DEBUG, "[Stream %u] Frame #%u received: size=%zu bytes, latency=%.2f ms, flags=0x%02X",
                              stream_id, frame_id, size, latency_ms, codec_flags);
            }
            if (stream_id < decoders.size() && decoders[stream_id]) {
                decoders[stream_id]->PushAccessUnit(data, size, capture_qpc_us, codec_flags);
            }
        });

        OMNI_LOG_NET(LOG_LEVEL_INFO, "Connecting to Host %s (Video Port: %u, Input Port: %u, Mode: %s)",
                      host_ip.c_str(), video_port, input_port, rdp_user_logon ? "RDP_LOGON" : "MIRROR");

        const bool wait_for_host_auth = (rdp_user_logon || show_launcher_gui);
        if (!net_engine.Initialize(host_ip, video_port, input_port, static_cast<uint8_t>(num_windows), !wait_for_host_auth)) {
            std::printf("[Client] Failed to initialize UDP Receiver on port %u\n", video_port);
            OMNI_LOG_NET(LOG_LEVEL_ERROR, "Failed to initialize UDP Receiver on port %u", video_port);
            break;
        }

        // 2. Send Session Mode / Windows & Active Directory Logon Handshake + Client Identity & Trust/Invite Credentials
        SessionAuthExtendedPacket auth_ext = {};
        SessionAuthRequestPacket& auth_req = auth_ext.base;
        auth_req.msg_type = INPUT_MSG_AUTH_LOGON;
        auth_req.session_mode = rdp_user_logon
            ? static_cast<uint8_t>(SESSION_MODE_RDP_LOGON)
            : static_cast<uint8_t>(SESSION_MODE_MIRROR);
        auth_req.client_video_port = net_engine.GetLocalVideoPort();
        auth_req.requested_monitors = static_cast<uint8_t>(std::clamp(num_windows, 1, 4));
        std::snprintf(auth_req.username, sizeof(auth_req.username), "%s", win_username.c_str());
        std::snprintf(auth_req.password, sizeof(auth_req.password), "%s", win_password.c_str());

        char local_comp[64] = {};
        DWORD comp_sz = sizeof(local_comp);
        if (!GetComputerNameA(local_comp, &comp_sz)) {
            std::snprintf(local_comp, sizeof(local_comp), "Omni-Client");
        }
        char local_user[64] = {};
        DWORD user_sz = sizeof(local_user);
        GetUserNameA(local_user, &user_sz);
        std::snprintf(auth_ext.client_hostname, sizeof(auth_ext.client_hostname), "%s", local_comp);
        std::snprintf(auth_ext.client_user, sizeof(auth_ext.client_user), "%s", local_user);
        std::snprintf(auth_ext.client_version, sizeof(auth_ext.client_version), "%s", OMNI_RD_VERSION_STR);
        std::snprintf(auth_ext.client_id, sizeof(auth_ext.client_id), "%s", client_id.c_str());
        std::snprintf(auth_ext.auth_token, sizeof(auth_ext.auth_token), "%s", client_trust_token.c_str());
        std::snprintf(auth_ext.invite_id, sizeof(auth_ext.invite_id), "%s", invite_id.c_str());
        std::snprintf(auth_ext.invite_secret, sizeof(auth_ext.invite_secret), "%s", invite_secret.c_str());
        auth_ext.request_access = 0;
        auth_ext.reserved_v4[0] = AUTH_TRANSPORT_SYMMETRIC_UDP;

        net_engine.SendAuthRequest(auth_ext);

        if (wait_for_host_auth) {
            std::printf("[Auth] Authenticating session with Host %s...\n", host_ip.c_str());
            auto auth_start = std::chrono::steady_clock::now();
            auto last_retry = auth_start;
            while (true) {
                {
                    std::lock_guard<std::mutex> lock(auth_mutex);
                    if (auth_received) break;
                }
                auto now = std::chrono::steady_clock::now();
                if (std::chrono::duration_cast<std::chrono::milliseconds>(now - auth_start).count() > 3500) {
                    break;
                }
                if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_retry).count() >= 400) {
                    net_engine.SendAuthRequest(auth_ext);
                    last_retry = now;
                }
                std::this_thread::sleep_for(15ms);
            }

            bool got_resp = false;
            SessionAuthResponseExtendedPacket resp_copy = {};
            {
                std::lock_guard<std::mutex> lock(auth_mutex);
                got_resp = auth_received;
                resp_copy = auth_resp;
            }

            auto clear_saved_host_trust_token = [&]() {
                client_trust_token.clear();
                std::string ppath = omni::common::GetDefaultClientProfilesPath();
                auto store = omni::common::LoadClientProfilesFromPath(ppath);
                bool dirty = false;
                for (auto& h : store.hosts) {
                    if ((!saved_host_id.empty() && _stricmp(h.id.c_str(), saved_host_id.c_str()) == 0) ||
                        h.host_ip == host_ip) {
                        if (!h.encrypted_trust_token_hex.empty()) {
                            h.encrypted_trust_token_hex.clear();
                            dirty = true;
                        }
                    }
                }
                if (dirty) omni::common::SaveClientProfilesToPath(store, ppath);
            };

            if (!got_resp) {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
                net_engine.Shutdown();
                OMNI_LOG_NET(LOG_LEVEL_ERROR, "Timed out waiting for Host authentication response from %s", host_ip.c_str());
                MessageBoxA(nullptr,
                            "Timed out waiting for Host authentication response.\nVerify the Host IP address and ensure Omni RD Host Server is running.",
                            "Omni RD - Host Unreachable",
                            MB_ICONERROR | MB_OK);
                if (show_launcher_gui) continue;
                break;
            }

            if (resp_copy.base.status == AUTH_STATUS_NO_ACTIVE_SESSION) {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
                net_engine.Shutdown();
                const char* no_sess_msg = (resp_copy.base.message[0] != '\0')
                    ? resp_copy.base.message
                    : "No active session to mirror";
                OMNI_LOG_NET(LOG_LEVEL_WARN, "Mirror connection rejected: %s", no_sess_msg);
                MessageBoxA(nullptr, no_sess_msg, "Omni RD - No Active Session", MB_ICONWARNING | MB_OK);
                if (show_launcher_gui) continue;
                break;
            }

            if (resp_copy.base.status == AUTH_STATUS_OTHER_USER_ACTIVE ||
                resp_copy.base.status == AUTH_STATUS_ACCESS_PENDING) {
                const bool is_pending_direct = (resp_copy.base.status == AUTH_STATUS_ACCESS_PENDING);
                const bool is_mirror_wait =
                    (resp_copy.conflict_flags & 0x02) != 0 ||
                    (resp_copy.base.conflict_flags & 0x02) != 0 ||
                    (auth_ext.base.session_mode != SESSION_MODE_RDP_LOGON);
                const int64_t client_wait_timeout_sec = is_mirror_wait ? 68 : 38;
                // Show themed Warning dialog offering "Request Access" or "Cancel" for AD Logon conflicts
                auto show_conflict_warning = [&](const std::string& conflict_msg) -> bool {
                    struct WarnState {
                        std::string text;
                        bool request_access = false;
                        bool running = true;
                        omni::common::ThemePreference pref = omni::common::ThemePreference::System;
                        omni::common::ThemePalette pal{};
                        omni::common::ThemedBrushSet brushes{};
                        omni::common::UiFontSet fonts{};
                        omni::common::TopBarBtn hovered = omni::common::TopBarBtn::None;
                        int dpi = 96;
                    } ws;
                    ws.text = conflict_msg +
                              "\n\nConnecting now will lock/take over their active session.\n"
                              "Request access to connect? (Host can Approve or Deny; auto-approves in 30s if unattended.)";
                    ws.pref = omni::common::LoadThemePreference();
                    ws.pal = omni::common::ResolveThemePalette(ws.pref, omni::common::DetectOsLightTheme());
                    ws.brushes.Rebuild(ws.pal);
                    ws.dpi = omni::common::GetWindowDpiSafe(nullptr);
                    ws.fonts.Rebuild(ws.pal.is_dark, ws.dpi);

                    static WarnState* s_ws = nullptr;
                    s_ws = &ws;

                    WNDCLASSEXA wc = { sizeof(wc) };
                    wc.lpfnWndProc = [](HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) -> LRESULT {
                        auto* s = s_ws;
                        if (!s) return DefWindowProcA(hwnd, msg, wparam, lparam);
                        const int top_h = omni::common::ScaleDpi(38, s->dpi);
                        RECT rc{};
                        GetClientRect(hwnd, &rc);
                        auto top_lay = omni::common::ComputeTopBarLayout(rc.right - rc.left, top_h, false, s->dpi, false);
                        switch (msg) {
                            case WM_NCHITTEST: {
                                POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
                                ScreenToClient(hwnd, &pt);
                                if (pt.y >= 0 && pt.y < top_h &&
                                    omni::common::HitTestTopBarButtons(top_lay, pt) == omni::common::TopBarBtn::None) {
                                    return HTCAPTION;
                                }
                                return HTCLIENT;
                            }
                            case WM_MOUSEMOVE: {
                                POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
                                auto hit = omni::common::HitTestTopBarButtons(top_lay, pt);
                                if (hit != s->hovered) {
                                    s->hovered = hit;
                                    RECT tr = { 0, 0, rc.right, top_h };
                                    InvalidateRect(hwnd, &tr, FALSE);
                                }
                                return 0;
                            }
                            case WM_LBUTTONUP: {
                                POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
                                if (omni::common::HitTestTopBarButtons(top_lay, pt) == omni::common::TopBarBtn::Close) {
                                    PostMessageA(hwnd, WM_COMMAND, IDCANCEL, 0);
                                }
                                return 0;
                            }
                            case WM_ERASEBKGND:
                                return 1;
                            case WM_PAINT: {
                                PAINTSTRUCT ps;
                                HDC hdc = BeginPaint(hwnd, &ps);
                                RECT c{};
                                GetClientRect(hwnd, &c);
                                omni::common::DrawWindowChromeAndTopBar(
                                    hdc, c.right - c.left, c.bottom - c.top, 0, top_lay, s->pal, s->pref,
                                    "OMNI RD // ACTIVE SESSION WARNING", s->hovered, s->fonts.title, s->fonts.hint, s->dpi);
                                EndPaint(hwnd, &ps);
                                return 0;
                            }
                            case WM_CTLCOLORSTATIC: {
                                LRESULT lr = 0;
                                if (omni::common::HandleThemedCtlColor(msg, wparam, lparam, s->brushes, s->pal, lr)) {
                                    return lr;
                                }
                                break;
                            }
                            case WM_DRAWITEM: {
                                const DRAWITEMSTRUCT* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
                                int id = static_cast<int>(wparam);
                                auto kind = (id == IDOK) ? omni::common::ThemedBtnKind::Primary
                                                         : omni::common::ThemedBtnKind::Secondary;
                                omni::common::DrawOwnerButton(dis, s->pal, kind, s->fonts.body, s->dpi);
                                return TRUE;
                            }
                            case WM_COMMAND: {
                                int id = LOWORD(wparam);
                                if (id == IDOK) {
                                    s->request_access = true;
                                    s->running = false;
                                    DestroyWindow(hwnd);
                                    return 0;
                                } else if (id == IDCANCEL) {
                                    s->request_access = false;
                                    s->running = false;
                                    DestroyWindow(hwnd);
                                    return 0;
                                }
                                break;
                            }
                            case WM_CLOSE:
                                s->request_access = false;
                                s->running = false;
                                DestroyWindow(hwnd);
                                return 0;
                            case WM_DESTROY:
                                s->running = false;
                                return 0;
                        }
                        return DefWindowProcA(hwnd, msg, wparam, lparam);
                    };
                    wc.hInstance = GetModuleHandleA(nullptr);
                    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
                    wc.lpszClassName = "OmniRDConflictWarnWnd";
                    RegisterClassExA(&wc);

                    MSG qm{};
                    while (PeekMessageA(&qm, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE)) {}

                    auto sc = [&](int v) { return omni::common::ScaleDpi(v, ws.dpi); };
                    const int w = sc(500);
                    const int h = sc(226);
                    RECT wa{};
                    SystemParametersInfoA(SPI_GETWORKAREA, 0, &wa, 0);
                    HWND hwnd = CreateWindowExA(
                        WS_EX_TOPMOST, wc.lpszClassName, "Omni RD - Active Session Warning",
                        WS_POPUP | WS_SYSMENU,
                        wa.left + ((wa.right - wa.left) - w) / 2,
                        wa.top + ((wa.bottom - wa.top) - h) / 2,
                        w, h, nullptr, nullptr, wc.hInstance, nullptr);
                    if (!hwnd) {
                        ws.brushes.Release();
                        ws.fonts.Release();
                        return false;
                    }
                    omni::common::ApplyModernWindowChrome(hwnd, ws.pal, sc(12), true);
                    int rr = sc(22);
                    SetWindowRgn(hwnd, CreateRoundRectRgn(0, 0, w + 1, h + 1, rr, rr), TRUE);
                    HWND lbl = CreateWindowExA(0, "STATIC", ws.text.c_str(), WS_CHILD | WS_VISIBLE | SS_NOPREFIX,
                                               sc(24), sc(56), sc(452), sc(106), hwnd, nullptr, nullptr, nullptr);
                    omni::common::SetCtrlFont(lbl, ws.fonts, omni::common::UiFontRole::Body);
                    omni::common::TagControlSurface(lbl, 0);
                    HWND btn_req = CreateWindowExA(0, "BUTTON", "Request Access", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP,
                                                   sc(218), sc(172), sc(142), sc(36), hwnd,
                                                   reinterpret_cast<HMENU>(IDOK), nullptr, nullptr);
                    HWND btn_can = CreateWindowExA(0, "BUTTON", "Cancel", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP,
                                                   sc(370), sc(172), sc(106), sc(36), hwnd,
                                                   reinterpret_cast<HMENU>(IDCANCEL), nullptr, nullptr);
                    omni::common::SetCtrlFont(btn_req, ws.fonts, omni::common::UiFontRole::Body);
                    omni::common::SetCtrlFont(btn_can, ws.fonts, omni::common::UiFontRole::Body);
                    omni::common::ApplyControlThemeRecursive(hwnd, ws.pal.is_dark);
                    ShowWindow(hwnd, SW_SHOW);
                    SetForegroundWindow(hwnd);
                    UpdateWindow(hwnd);

                    MSG msg;
                    while (ws.running && IsWindow(hwnd) && GetMessageA(&msg, nullptr, 0, 0) > 0) {
                        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
                            PostMessageA(hwnd, WM_COMMAND, IDCANCEL, 0);
                            continue;
                        }
                        if (!IsDialogMessageA(hwnd, &msg)) {
                            TranslateMessage(&msg);
                            DispatchMessageA(&msg);
                        }
                    }
                    if (IsWindow(hwnd)) {
                        DestroyWindow(hwnd);
                    }
                    while (PeekMessageA(&qm, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE)) {}
                    ws.brushes.Release();
                    ws.fonts.Release();
                    s_ws = nullptr;
                    return ws.request_access;
                };

                if (!is_pending_direct && !show_conflict_warning(resp_copy.base.message)) {
                    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
                    net_engine.Shutdown();
                    if (show_launcher_gui) continue;
                    break;
                }

                // Wait for Host Approve / Deny / Timeout
                OMNI_LOG_ACT("AccessRequestSubmittedByClient: host=%s user=%s mirror=%d direct_pending=%d",
                             host_ip.c_str(), win_username.c_str(),
                             is_mirror_wait ? 1 : 0, is_pending_direct ? 1 : 0);
                {
                    std::lock_guard<std::mutex> lock(auth_mutex);
                    auth_received = false;
                }
                auth_ext.request_access = 1;
                net_engine.SendAuthRequest(auth_ext);

                bool canceled_by_user = false;
                bool timed_out_wait = false;
                {
                    struct WaitState {
                        std::string status_text = "Sending access request to Host (auto-approves in 30s)...";
                        HWND lbl_status = nullptr;
                        bool running = true;
                        bool canceled = false;
                        bool timed_out = false;
                        std::chrono::steady_clock::time_point start_tp = std::chrono::steady_clock::now();
                        std::function<int()> poll_fn;
                        omni::common::ThemePreference pref = omni::common::ThemePreference::System;
                        omni::common::ThemePalette pal{};
                        omni::common::ThemedBrushSet brushes{};
                        omni::common::UiFontSet fonts{};
                        omni::common::TopBarBtn hovered = omni::common::TopBarBtn::None;
                        int dpi = 96;
                    } wait_st;
                    if (is_pending_direct && resp_copy.base.message[0] != '\0') {
                        wait_st.status_text = resp_copy.base.message;
                    } else if (is_mirror_wait) {
                        wait_st.status_text = "Waiting for Host user to accept Mirror connection (expires in 60s)...";
                    }

                    wait_st.poll_fn = [&]() -> int {
                        bool got = false;
                        SessionAuthResponseExtendedPacket latest{};
                        {
                            std::lock_guard<std::mutex> lk(auth_mutex);
                            if (auth_received) {
                                got = true;
                                latest = auth_resp;
                                if (latest.base.status == AUTH_STATUS_ACCESS_PENDING) {
                                    auth_received = false;
                                }
                            }
                        }
                        if (got) {
                            resp_copy = latest;
                            if (latest.base.status == AUTH_STATUS_ACCESS_PENDING) {
                                wait_st.status_text = latest.base.message;
                                if (wait_st.lbl_status) SetWindowTextA(wait_st.lbl_status, wait_st.status_text.c_str());
                                net_engine.SendAuthRequest(auth_ext);
                                return 0; // still pending
                            }
                            got_resp = true;
                            return 1; // terminal verdict received
                        }
                        if (std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::steady_clock::now() - wait_st.start_tp).count() >= client_wait_timeout_sec) {
                            return -1; // timeout
                        }
                        net_engine.SendAuthRequest(auth_ext);
                        return 0;
                    };

                    wait_st.pref = omni::common::LoadThemePreference();
                    wait_st.pal = omni::common::ResolveThemePalette(wait_st.pref, omni::common::DetectOsLightTheme());
                    wait_st.brushes.Rebuild(wait_st.pal);
                    wait_st.dpi = omni::common::GetWindowDpiSafe(nullptr);
                    wait_st.fonts.Rebuild(wait_st.pal.is_dark, wait_st.dpi);

                    static WaitState* s_wt = nullptr;
                    s_wt = &wait_st;

                    WNDCLASSEXA wc = { sizeof(wc) };
                    wc.lpfnWndProc = [](HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) -> LRESULT {
                        auto* s = s_wt;
                        if (!s) return DefWindowProcA(hwnd, msg, wparam, lparam);
                        const int top_h = omni::common::ScaleDpi(38, s->dpi);
                        RECT rc{};
                        GetClientRect(hwnd, &rc);
                        auto top_lay = omni::common::ComputeTopBarLayout(rc.right - rc.left, top_h, false, s->dpi, false);
                        switch (msg) {
                            case WM_NCHITTEST: {
                                POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
                                ScreenToClient(hwnd, &pt);
                                if (pt.y >= 0 && pt.y < top_h &&
                                    omni::common::HitTestTopBarButtons(top_lay, pt) == omni::common::TopBarBtn::None) {
                                    return HTCAPTION;
                                }
                                return HTCLIENT;
                            }
                            case WM_MOUSEMOVE: {
                                POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
                                auto hit = omni::common::HitTestTopBarButtons(top_lay, pt);
                                if (hit != s->hovered) {
                                    s->hovered = hit;
                                    RECT tr = { 0, 0, rc.right, top_h };
                                    InvalidateRect(hwnd, &tr, FALSE);
                                }
                                return 0;
                            }
                            case WM_LBUTTONUP: {
                                POINT pt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
                                if (omni::common::HitTestTopBarButtons(top_lay, pt) == omni::common::TopBarBtn::Close) {
                                    PostMessageA(hwnd, WM_COMMAND, IDCANCEL, 0);
                                }
                                return 0;
                            }
                            case WM_ERASEBKGND:
                                return 1;
                            case WM_PAINT: {
                                PAINTSTRUCT ps;
                                HDC hdc = BeginPaint(hwnd, &ps);
                                RECT c{};
                                GetClientRect(hwnd, &c);
                                omni::common::DrawWindowChromeAndTopBar(
                                    hdc, c.right - c.left, c.bottom - c.top, 0, top_lay, s->pal, s->pref,
                                    "OMNI RD // REQUESTING ACCESS", s->hovered, s->fonts.title, s->fonts.hint, s->dpi);
                                EndPaint(hwnd, &ps);
                                return 0;
                            }
                            case WM_CTLCOLORSTATIC: {
                                LRESULT lr = 0;
                                if (omni::common::HandleThemedCtlColor(msg, wparam, lparam, s->brushes, s->pal, lr)) {
                                    return lr;
                                }
                                break;
                            }
                            case WM_DRAWITEM: {
                                const DRAWITEMSTRUCT* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
                                omni::common::DrawOwnerButton(dis, s->pal, omni::common::ThemedBtnKind::Secondary, s->fonts.body, s->dpi);
                                return TRUE;
                            }
                            case WM_TIMER: {
                                int pr = s->poll_fn ? s->poll_fn() : -1;
                                if (pr != 0) {
                                    KillTimer(hwnd, 1);
                                    if (pr < 0) s->timed_out = true;
                                    s->running = false;
                                    DestroyWindow(hwnd);
                                }
                                return 0;
                            }
                            case WM_COMMAND:
                                if (LOWORD(wparam) == IDCANCEL) {
                                    KillTimer(hwnd, 1);
                                    s->canceled = true;
                                    s->running = false;
                                    DestroyWindow(hwnd);
                                    return 0;
                                }
                                break;
                            case WM_CLOSE:
                                KillTimer(hwnd, 1);
                                s->canceled = true;
                                s->running = false;
                                DestroyWindow(hwnd);
                                return 0;
                            case WM_DESTROY:
                                s->running = false;
                                return 0;
                        }
                        return DefWindowProcA(hwnd, msg, wparam, lparam);
                    };
                    wc.hInstance = GetModuleHandleA(nullptr);
                    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
                    wc.lpszClassName = "OmniRDWaitAccessWnd";
                    RegisterClassExA(&wc);

                    MSG qm{};
                    while (PeekMessageA(&qm, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE)) {}

                    auto sc = [&](int v) { return omni::common::ScaleDpi(v, wait_st.dpi); };
                    const int w = sc(460);
                    const int h = sc(168);
                    RECT wa{};
                    SystemParametersInfoA(SPI_GETWORKAREA, 0, &wa, 0);
                    HWND hwnd = CreateWindowExA(
                        WS_EX_TOPMOST, wc.lpszClassName, "Omni RD - Requesting Access",
                        WS_POPUP | WS_SYSMENU,
                        wa.left + ((wa.right - wa.left) - w) / 2,
                        wa.top + ((wa.bottom - wa.top) - h) / 2,
                        w, h, nullptr, nullptr, wc.hInstance, nullptr);
                    if (hwnd) {
                        omni::common::ApplyModernWindowChrome(hwnd, wait_st.pal, sc(12), true);
                        int rr = sc(22);
                        SetWindowRgn(hwnd, CreateRoundRectRgn(0, 0, w + 1, h + 1, rr, rr), TRUE);
                        wait_st.lbl_status = CreateWindowExA(0, "STATIC", wait_st.status_text.c_str(), WS_CHILD | WS_VISIBLE | SS_NOPREFIX,
                                                             sc(24), sc(58), sc(412), sc(48), hwnd, nullptr, nullptr, nullptr);
                        omni::common::SetCtrlFont(wait_st.lbl_status, wait_st.fonts, omni::common::UiFontRole::Body);
                        omni::common::TagControlSurface(wait_st.lbl_status, 0);
                        HWND btn_can = CreateWindowExA(0, "BUTTON", "Cancel", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP,
                                                       sc(330), sc(114), sc(106), sc(36), hwnd,
                                                       reinterpret_cast<HMENU>(IDCANCEL), nullptr, nullptr);
                        omni::common::SetCtrlFont(btn_can, wait_st.fonts, omni::common::UiFontRole::Body);
                        omni::common::ApplyControlThemeRecursive(hwnd, wait_st.pal.is_dark);
                        ShowWindow(hwnd, SW_SHOW);
                        SetForegroundWindow(hwnd);
                        UpdateWindow(hwnd);
                        SetTimer(hwnd, 1, 250, nullptr);

                        MSG msg;
                        while (wait_st.running && IsWindow(hwnd) && GetMessageA(&msg, nullptr, 0, 0) > 0) {
                            if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
                                PostMessageA(hwnd, WM_COMMAND, IDCANCEL, 0);
                                continue;
                            }
                            if (!IsDialogMessageA(hwnd, &msg)) {
                                TranslateMessage(&msg);
                                DispatchMessageA(&msg);
                            }
                        }
                        if (IsWindow(hwnd)) {
                            DestroyWindow(hwnd);
                        }
                        while (PeekMessageA(&qm, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE)) {}
                    } else {
                        wait_st.timed_out = true;
                    }
                    canceled_by_user = wait_st.canceled;
                    timed_out_wait = wait_st.timed_out;
                    wait_st.brushes.Release();
                    wait_st.fonts.Release();
                    s_wt = nullptr;
                }

                if (canceled_by_user) {
                    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
                    net_engine.Shutdown();
                    if (show_launcher_gui) continue;
                    break;
                }
                if (timed_out_wait) {
                    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
                    net_engine.Shutdown();
                    const char* timeout_msg = is_mirror_wait
                        ? "The connection was not accepted in the given amount of time."
                        : "Timed out waiting for Host approval response.";
                    MessageBoxA(nullptr,
                                timeout_msg,
                                "Omni RD - Access Request Timeout",
                                MB_ICONWARNING | MB_OK);
                    if (show_launcher_gui) continue;
                    break;
                }
            }

            if (resp_copy.base.status != AUTH_STATUS_OK) {
                if (resp_copy.client_rejected != 0) {
                    clear_saved_host_trust_token();
                }
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
                net_engine.Shutdown();
                OMNI_LOG_NET(LOG_LEVEL_ERROR, "Host authentication denied: %s", resp_copy.base.message);
                const char* err_title = (resp_copy.base.status == AUTH_STATUS_REQUEST_TIMEOUT)
                    ? "Omni RD - Connection Timed Out"
                    : (resp_copy.client_rejected ? "Omni RD - Client Removed / Access Denied" : "Omni RD - Host Access Denied");
                const UINT err_icon = (resp_copy.base.status == AUTH_STATUS_REQUEST_TIMEOUT)
                    ? (MB_ICONWARNING | MB_OK)
                    : (MB_ICONERROR | MB_OK);
                MessageBoxA(nullptr,
                            resp_copy.base.message,
                            err_title,
                            err_icon);
                if (show_launcher_gui) continue;
                break;
            }

            if (resp_copy.trust_issued != 0 && resp_copy.issued_trust_token[0] != '\0') {
                client_trust_token = resp_copy.issued_trust_token;
                std::string enc_tok = omni::common::DpapiEncryptSecretToHex(client_trust_token);
                if (!enc_tok.empty()) {
                    std::string ppath = omni::common::GetDefaultClientProfilesPath();
                    auto store = omni::common::LoadClientProfilesFromPath(ppath);
                    int idx = omni::common::FindHostIndexById(store.hosts, saved_host_id);
                    if (idx < 0) {
                        for (size_t hi = 0; hi < store.hosts.size(); ++hi) {
                            if (store.hosts[hi].host_ip == host_ip && store.hosts[hi].video_port == video_port) {
                                idx = static_cast<int>(hi);
                                break;
                            }
                        }
                    }
                    omni::common::SavedHostProfile prof = (idx >= 0)
                        ? store.hosts[static_cast<size_t>(idx)]
                        : omni::common::MakeDefaultProfileFromSettings(store.app_settings);
                    if (prof.custom_name.empty()) {
                        prof.custom_name = (host_node_name != host_ip && !host_node_name.empty()) ? host_node_name : host_ip;
                    }
                    prof.host_ip = host_ip;
                    prof.video_port = video_port;
                    prof.input_port = input_port;
                    prof.num_monitors = std::clamp(num_windows, 1, 4);
                    prof.rdp_user_logon = rdp_user_logon;
                    prof.win_username = win_username;
                    prof.encrypted_trust_token_hex = enc_tok;
                    prof.key_one_time = false;
                    prof.key_expires_epoch = invite_expires_epoch;
                    omni::common::UpsertHostProfile(store.hosts, prof);
                    omni::common::SaveClientProfilesToPath(store, ppath);
                }
                invite_id.clear();
                invite_secret.clear();
            } else if (!invite_id.empty()) {
                // One-time invites do not issue a reusable trust token; clear any stale saved trust token
                // and persist the One-Time / Expiry metadata on the saved host profile for clear UI visibility.
                clear_saved_host_trust_token();
                std::string ppath = omni::common::GetDefaultClientProfilesPath();
                auto store = omni::common::LoadClientProfilesFromPath(ppath);
                int idx = omni::common::FindHostIndexById(store.hosts, saved_host_id);
                if (idx < 0) {
                    for (size_t hi = 0; hi < store.hosts.size(); ++hi) {
                        if (store.hosts[hi].host_ip == host_ip && store.hosts[hi].video_port == video_port) {
                            idx = static_cast<int>(hi);
                            break;
                        }
                    }
                }
                if (idx >= 0) {
                    auto& prof = store.hosts[static_cast<size_t>(idx)];
                    prof.key_one_time = invite_one_time;
                    prof.key_expires_epoch = invite_expires_epoch;
                    prof.encrypted_trust_token_hex.clear();
                    omni::common::SaveClientProfilesToPath(store, ppath);
                }
            }

            std::printf("[Auth] %s\n", resp_copy.base.message);
            OMNI_LOG_NET(LOG_LEVEL_INFO, "Host authentication accepted: %s", resp_copy.base.message);
            net_engine.SendControlMessage(INPUT_MSG_CLIENT_HELLO, static_cast<uint8_t>(num_windows));
        }

        // Shared modal-loop wakeup state: if Win32 enters a synchronous WM_ENTERSIZEMOVE drag/resize loop
        // inside SDL_PollEvent, decode workers call InvalidateRect() on their stream HWND so WM_PAINT wakes
        // the modal GetMessage loop and SDL_AddEventWatch presents fresh frames on all monitors with zero stalls.
        std::atomic<bool> in_sdl_poll_event{false};
        std::atomic<int64_t> last_main_loop_us{0};
        std::atomic<int64_t> last_modal_inval_us{0};
        std::atomic<uint64_t> modal_watch_presents{0};

        // 3. Spawn Independent SDL3 Windows & D3D11 Hardware Renderers per Monitor Stream
        for (int i = 0; i < num_windows; ++i) {
            auto state = std::make_unique<StreamRenderState>();
            state->stream_id = static_cast<uint32_t>(i);
            state->connecting_anim_target_ms = session_connect_anim_ms;
            state->saved_w = win_width;
            state->saved_h = win_height;
            state->last_known_w = win_width;
            state->last_known_h = win_height;

            std::string init_title = omni::common::FormatStreamWindowTitle(
                host_node_name, static_cast<uint32_t>(i), static_cast<size_t>(num_windows),
                OMNI_RD_VERSION_STR, 0, 0, 0, 0, true);

            SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
            if (borderless) {
                flags |= SDL_WINDOW_BORDERLESS;
            }

            int init_win_w = win_width;
            int init_win_h = win_height;
            if (!start_fullscreen) {
                RECT wa = {};
                if (SystemParametersInfoA(SPI_GETWORKAREA, 0, &wa, 0)) {
                    int wa_w = std::max(640, static_cast<int>(wa.right - wa.left));
                    int wa_h = std::max(480, static_cast<int>(wa.bottom - wa.top));
                    if (init_win_w > wa_w || init_win_h > wa_h) {
                        double scale = std::min(static_cast<double>(wa_w - 24) / static_cast<double>(init_win_w),
                                                static_cast<double>(wa_h - 48) / static_cast<double>(init_win_h));
                        init_win_w = std::max(640, static_cast<int>(init_win_w * scale));
                        init_win_h = std::max(480, static_cast<int>(init_win_h * scale));
                    }
                }
            }
            state->window = SDL_CreateWindow(init_title.c_str(), init_win_w, init_win_h, flags);
            if (!state->window) {
                std::printf("[Client] SDL_CreateWindow failed for stream %d: %s\n", i, SDL_GetError());
                SDL_Quit();
                return 1;
            }

            if (HWND sdl_hwnd = static_cast<HWND>(SDL_GetPointerProperty(
                    SDL_GetWindowProperties(state->window),
                    SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr))) {
                omni::common::ApplyModernWindowChrome(sdl_hwnd, session_palette, 12, false);
            }

            // Enable custom hit-testing for borderless window moving & 8-way edge/corner resizing
            if (borderless) {
                SDL_SetWindowHitTest(state->window, BorderlessWindowHitTest, state.get());
            } else {
                SDL_SetWindowHitTest(state->window, nullptr, nullptr);
            }
            SDL_SetWindowMinimumSize(state->window, 480, 270);

            // Position side-by-side cleanly on the client screen
            SDL_SetWindowPosition(state->window, 40 + i * (win_width + 20), 50);

            // Detect if the client display hosting this window has Windows HDR enabled
            bool disp_hdr = false;
            if (SDL_DisplayID did = SDL_GetDisplayForWindow(state->window)) {
                SDL_PropertiesID dprops = SDL_GetDisplayProperties(did);
                if (dprops) {
                    disp_hdr = SDL_GetBooleanProperty(dprops, SDL_PROP_DISPLAY_HDR_ENABLED_BOOLEAN, false);
                }
            }
            if (disp_hdr) {
                SDL_PropertiesID rprops = SDL_CreateProperties();
                SDL_SetPointerProperty(rprops, SDL_PROP_RENDERER_CREATE_WINDOW_POINTER, state->window);
                SDL_SetStringProperty(rprops, SDL_PROP_RENDERER_CREATE_NAME_STRING, "direct3d11");
                SDL_SetNumberProperty(rprops, SDL_PROP_RENDERER_CREATE_OUTPUT_COLORSPACE_NUMBER, SDL_COLORSPACE_HDR10);
                state->renderer = SDL_CreateRendererWithProperties(rprops);
                SDL_DestroyProperties(rprops);
            }
            if (!state->renderer) {
                state->renderer = SDL_CreateRenderer(state->window, "direct3d11");
            }
            if (!state->renderer) {
                state->renderer = SDL_CreateRenderer(state->window, nullptr);
            }
            if (state->renderer) {
                // Disable blocking VSync so 1-3 monitor windows can present immediately up to 240 FPS
                // without DWM VBlank stalls; keep DXGI frame latency relaxed (>1) on multi-window sessions
                // so secondary monitor swapchains never block the single render/input thread for 20-55ms.
                SDL_SetRenderVSync(state->renderer, 0);
                SDL_PropertiesID rprops_d3d = SDL_GetRendererProperties(state->renderer);
                if (rprops_d3d) {
                    auto* d3d_dev = static_cast<ID3D11Device*>(SDL_GetPointerProperty(
                        rprops_d3d, SDL_PROP_RENDERER_D3D11_DEVICE_POINTER, nullptr));
                    if (d3d_dev) {
                        Microsoft::WRL::ComPtr<IDXGIDevice1> dxgi_dev1;
                        if (SUCCEEDED(d3d_dev->QueryInterface(IID_PPV_ARGS(dxgi_dev1.GetAddressOf()))) && dxgi_dev1) {
                            dxgi_dev1->SetMaximumFrameLatency((num_windows > 1) ? 3u : 2u);
                        }
                    }
                }
            }

            if (start_fullscreen) {
                ToggleStreamFullscreen(state.get(), borderless, net_engine);
            } else if (!match_host_native && win_width >= 2560 && win_height >= 1440) {
                // Explicit high-resolution preset (e.g. 2560x1440 QHD or 3840x2160 4K): request Host virtual display match
                state->desired_host_w = static_cast<uint32_t>(win_width);
                state->desired_host_h = static_cast<uint32_t>(win_height);
                state->res_sync_retried = false;
                state->res_req_sent_tp = std::chrono::steady_clock::now();
                net_engine.SendResolutionRequest(static_cast<uint8_t>(state->stream_id),
                                                 state->desired_host_w,
                                                 state->desired_host_h);
                OMNI_LOG_ACT("PresetResolutionRequest: stream=%u requested_host_res=%ux%u (window=%dx%d)",
                              state->stream_id, state->desired_host_w, state->desired_host_h, init_win_w, init_win_h);
            }

            RenderStreamWindow(state.get(), host_display_label, show_fps_hud, session_palette, host_node_name, client_node_name);

            StreamRenderState* state_ptr = state.get();
            auto dec = std::make_unique<AsyncStreamDecoder>(static_cast<uint32_t>(i));
            if (!dec->Initialize(1920, 1080)) {
                std::printf("[Client] Failed to initialize asynchronous H.264 decoder for stream %d\n", i);
                SDL_Quit();
                return 1;
            }
            const char* sdl_ren_name = state->renderer ? SDL_GetRendererName(state->renderer) : "none";
            OMNI_LOG_ACT("StreamInit: stream=%d window=%dx%d fullscreen=%s borderless=%s renderer=%s decoder=%s (%s @ %s)",
                          i, state->last_known_w, state->last_known_h,
                          state->is_fullscreen ? "ON" : "OFF",
                          borderless ? "ON" : "OFF",
                          sdl_ren_name ? sdl_ren_name : "unknown",
                          dec->IsHardwareAccelerated() ? "HW_D3D11VA" : "SW_MFT",
                          dec->GetDecoderName().c_str(),
                          dec->GetAdapterName().c_str());

            dec->SetRequestIdrCallback([&net_engine]() {
                net_engine.SendControlMessage(INPUT_MSG_REQUEST_IDR);
            });

            HWND state_hwnd = state->window
                ? static_cast<HWND>(SDL_GetPointerProperty(
                    SDL_GetWindowProperties(state->window),
                    SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr))
                : nullptr;
            dec->SetDecodedFrameCallback([state_ptr, state_hwnd, &any_new_frame_ready, frame_ready_event,
                                          &in_sdl_poll_event, &last_main_loop_us, &last_modal_inval_us](
                uint32_t /*stream_id*/,
                const uint8_t* y_plane,
                int y_pitch,
                const uint8_t* uv_plane,
                int uv_pitch,
                uint32_t width,
                uint32_t height,
                uint64_t capture_qpc_us,
                bool is_p010_hdr10,
                bool is_idle_heartbeat,
                uint8_t sdr_color_flags) {
                state_ptr->cb_delivered_frames.fetch_add(1, std::memory_order_relaxed);
                state_ptr->last_cb_w.store(width, std::memory_order_relaxed);
                state_ptr->last_cb_h.store(height, std::memory_order_relaxed);
                state_ptr->last_cb_p010.store(is_p010_hdr10, std::memory_order_relaxed);
                // Always render decoded idle/settle frames (Host static keepalives are only 1 FPS,
                // costing <0.03% GPU). Discarding is_idle_heartbeat frames here previously dropped
                // final minimize/maximize animation frames flushed from MFT pipelines as well as
                // post-maximize H.264 QP text-sharpening refinement frames until the mouse moved!
                if (is_idle_heartbeat) {
                    state_ptr->was_in_idle_heartbeat.store(true, std::memory_order_release);
                } else {
                    state_ptr->has_rendered_dirty_frame.store(true, std::memory_order_release);
                }
                thread_local std::vector<uint8_t> tl_y;
                thread_local std::vector<uint8_t> tl_uv;
                thread_local std::vector<uint8_t> tl_sharpen_scratch;
                size_t y_bytes = static_cast<size_t>(y_pitch) * height;
                size_t uv_bytes = static_cast<size_t>(uv_pitch) * (height / 2);
                tl_y.assign(y_plane, y_plane + y_bytes);
                tl_uv.assign(uv_plane, uv_plane + uv_bytes);
                // Offload CPU Luma sharpening onto each stream's parallel decode worker thread
                // so the Client main input+present loop runs with zero CPU pixel-filtering stalls.
                if (!is_p010_hdr10 && state_ptr->should_cpu_sharpen.load(std::memory_order_relaxed)) {
                    ApplyLumaSharpenSse2(tl_y, width, height, y_pitch, tl_sharpen_scratch);
                }

                {
                    std::lock_guard<std::mutex> lock(state_ptr->frame_mutex);
                    if (state_ptr->has_new_frame && !state_ptr->pending_is_idle &&
                        state_ptr->has_first_present.load(std::memory_order_acquire)) {
                        state_ptr->perf_overwritten_frames++;
                    }
                    state_ptr->frame_width = width;
                    state_ptr->frame_height = height;
                    state_ptr->y_pitch = y_pitch;
                    state_ptr->uv_pitch = uv_pitch;
                    state_ptr->capture_qpc_us = capture_qpc_us;
                    state_ptr->frame_is_p010 = is_p010_hdr10;
                    state_ptr->frame_sdr_color_flags = sdr_color_flags;
                    state_ptr->pending_is_idle = is_idle_heartbeat;
                    state_ptr->pending_y.swap(tl_y);
                    state_ptr->pending_uv.swap(tl_uv);
                    state_ptr->has_new_frame = true;
                }
                any_new_frame_ready.store(1, std::memory_order_release);
                if (frame_ready_event) SetEvent(frame_ready_event);
                WakeByAddressSingle(&any_new_frame_ready);
                if (state_hwnd && in_sdl_poll_event.load(std::memory_order_acquire)) {
                    int64_t now_cb_us = QpcClock::NowMicroseconds();
                    if (now_cb_us - last_main_loop_us.load(std::memory_order_relaxed) >= 8'000) {
                        int64_t prev_inv = last_modal_inval_us.load(std::memory_order_relaxed);
                        if ((now_cb_us - prev_inv) >= 6'000 &&
                            last_modal_inval_us.compare_exchange_strong(prev_inv, now_cb_us)) {
                            InvalidateRect(state_hwnd, nullptr, FALSE);
                        }
                    }
                }
            });

            streams.push_back(std::move(state));
            decoders.push_back(std::move(dec));
        }

        // Advertise Client HEVC Main10 & HDR10 Display capabilities to Host
        {
            bool any_hdr_disp = false;
            for (const auto& s : streams) {
                if (s && s->window) {
                    if (SDL_DisplayID did = SDL_GetDisplayForWindow(s->window)) {
                        SDL_PropertiesID dp = SDL_GetDisplayProperties(did);
                        if (dp && SDL_GetBooleanProperty(dp, SDL_PROP_DISPLAY_HDR_ENABLED_BOOLEAN, false)) {
                            any_hdr_disp = true;
                            break;
                        }
                    }
                }
            }
            bool hevc_hw_avail = MfH264Decoder::IsHevcHardwareDecodeAvailable();
            net_engine.SendHdrCaps(hevc_hw_avail, any_hdr_disp, any_hdr_disp);
            OMNI_LOG_ACT("AdvertisedHdrCaps: hevc_p010=%d client_hdr_display=%d",
                          hevc_hw_avail ? 1 : 0, any_hdr_disp ? 1 : 0);
        }

        // Request an immediate IDR keyframe now that decoders are ready, passing requested monitors
        net_engine.SendControlMessage(INPUT_MSG_REQUEST_IDR, static_cast<uint8_t>(num_windows));

        // 4. Initialize Phase 6 Peripheral Passthrough (Gamepad, Microphone, Webcam, USB/IP, Audio)
        ClientPeripheralPassThrough peripherals(net_engine);
        peripherals.Initialize(enable_gamepad, enable_mic, enable_webcam, usbip_bus_id,
                               enable_host_audio, preferred_webcam);
        for (auto& s : streams) {
            s->gamepad_enabled = peripherals.IsGamepadEnabled();
            s->webcam_enabled = peripherals.IsWebcamEnabled();
            s->clipboard_enabled = enable_clipboard;
            s->printers_enabled = enable_printers;
            s->mic_enabled = peripherals.IsMicEnabled();
            s->audio_enabled = peripherals.IsHostAudioEnabled();
        }
        net_engine.SetRumbleCallback([&peripherals](const GamepadRumblePacket& rumble) {
            peripherals.OnHostRumblePacket(rumble);
        });
        net_engine.SetHostAudioCallback([&peripherals](const HostAudioPacket& audio) {
            peripherals.OnHostAudioPacket(audio);
        });
        net_engine.SetWebcamControlCallback([&peripherals](bool want_stream) {
            peripherals.OnWebcamControl(want_stream);
        });

        // 4.5 Start Multiplexed TCP Local Resources Bridge (Printers, COM Ports, Location)
        omni::common::TcpResourceClientBridge tcp_res_client;
        tcp_res_client.SetLogger([](const std::string& msg) {
            OMNI_LOG_NET(LOG_LEVEL_INFO, "%s", msg.c_str());
        });
        {
            uint16_t res_port = (input_port == DEFAULT_INPUT_UDP_PORT)
                ? DEFAULT_TCP_RESOURCE_PORT
                : static_cast<uint16_t>(DEFAULT_TCP_RESOURCE_PORT + (input_port % 1000));
            tcp_res_client.StartAsync(host_ip, res_port, false, shared_drives,
                                      enable_printers, "", enable_ports, enable_location);
        }

        // 4.6 Install WH_KEYBOARD_LL hook when running interactive session so Win/Alt+Tab follow RDP rule
        if (is_interactive_gui && tray_coord.OwnsTray()) {
            std::string tip = "Omni RD - Connected to " + host_node_name;
            app_tray.EnsureCreated(true, tip.c_str());
        }
        {
            std::lock_guard<std::mutex> lk(g_winkey_ctx.mtx);
            g_winkey_ctx.net = &net_engine;
            g_winkey_ctx.mode = static_cast<omni::common::WinKeyRedirectMode>(std::clamp(win_key_mode, 0, 2));
            g_winkey_ctx.relative_mouse_mode = false;
            g_winkey_ctx.stream_hwnds.clear();
            g_winkey_ctx.stream_is_fullscreen.clear();
            g_winkey_ctx.stream_input_locked.clear();
            g_winkey_ctx.remote_keys_down.fill(false);
            g_winkey_ctx.remote_key_stream_id.fill(0);
            g_winkey_ctx.remote_key_scan_code.fill(0);
            for (const auto& s : streams) {
                HWND h = static_cast<HWND>(SDL_GetPointerProperty(
                    SDL_GetWindowProperties(s->window),
                    SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
                g_winkey_ctx.stream_hwnds.push_back(h);
                g_winkey_ctx.stream_is_fullscreen.push_back(s->is_fullscreen);
                g_winkey_ctx.stream_input_locked.push_back(s->input_locked);
            }
        }
        if (duration_seconds == 0 && win_key_mode != 2) {
            g_winkey_ctx.hook = SetWindowsHookExA(WH_KEYBOARD_LL, OmniLowLevelKeyboardProc, GetModuleHandleA(nullptr), 0);
        }

        std::printf("[Client] Listening on UDP :%u | Connected to Host %s:%u\n",
                    net_engine.GetLocalVideoPort(), host_ip.c_str(), input_port);
        std::printf("[Client] Hotkeys: F5=Crisp Sharpen | F6=FullScreen | F7=FPS/Latency HUD | F8=Mouse Lock | F9=Force Keyframe | F11=Borderless | F12=Debug Console\n\n");

        // 5. Main Low-Latency SDL3 Event & Render Loop
        bool running = true;
        bool disconnect_to_launcher = false;
        bool relative_mouse_mode = false;
        bool sharpen_enabled = true;
        auto start_time = std::chrono::steady_clock::now();
        auto last_hello_time = start_time;
        clip_worker_running.store(true, std::memory_order_release);
        std::thread clip_worker_thread([&]() {
            omni::common::ClipboardSyncState clipboard_sync;
            clipboard_sync.SeedSequence(GetClipboardSequenceNumber());
            while (clip_worker_running.load(std::memory_order_acquire)) {
                std::string to_apply;
                uint8_t apply_fmt = omni::CLIPBOARD_FORMAT_TEXT;
                bool do_apply = false;
                {
                    std::unique_lock<std::mutex> lk(remote_clip_mutex);
                    clip_cv.wait_for(lk, std::chrono::milliseconds(120), [&]() {
                        return !clip_worker_running.load(std::memory_order_acquire) || has_pending_remote_clip;
                    });
                    if (!clip_worker_running.load(std::memory_order_acquire)) break;
                    if (has_pending_remote_clip) {
                        to_apply.swap(pending_remote_clip);
                        apply_fmt = pending_remote_clip_format;
                        has_pending_remote_clip = false;
                        do_apply = clip_enabled_flag.load(std::memory_order_acquire);
                    }
                }
                if (!clip_enabled_flag.load(std::memory_order_acquire)) continue;

                int64_t clip_now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                if (do_apply && clipboard_sync.ApplyRemotePayload(to_apply, apply_fmt, clip_now_ms)) {
                    OMNI_LOG_ACT("ClipboardAppliedClientFromHost: fmt=%u bytes=%zu",
                                  static_cast<unsigned>(apply_fmt), to_apply.size());
                }

                std::string local_clip;
                uint8_t local_fmt = omni::CLIPBOARD_FORMAT_TEXT;
                if (clipboard_sync.PollLocalPayload(local_clip, local_fmt, clip_now_ms)) {
                    net_engine.SendClipboardPayload(local_clip, local_fmt);
                    OMNI_LOG_ACT("ClipboardSentClientToHost: fmt=%u bytes=%zu",
                                  static_cast<unsigned>(local_fmt), local_clip.size());
                }
            }
        });
        auto last_ui_redraw = start_time;
        auto last_bitrate_time = start_time;
        uint64_t last_bytes_received = net_engine.GetBytesReceived();
        double measured_bitrate_mbps = 0.0;
        omni::common::SystemMetricsSampler perf_sampler;
        auto last_perf_log = start_time;
        bool logged_first_perf = false;
        uint64_t last_perf_bytes = net_engine.GetBytesReceived();
        uint64_t last_perf_pkts = net_engine.GetPacketsReceived();

        auto find_stream_by_window_id = [&streams](SDL_WindowID wid) -> int {
            for (size_t i = 0; i < streams.size(); ++i) {
                if (SDL_GetWindowID(streams[i]->window) == wid) {
                    return static_cast<int>(i);
                }
            }
            return -1;
        };

        auto build_stream_window_rects = [&streams]() -> std::vector<omni::common::ClientStreamWindowRect> {
            std::vector<omni::common::ClientStreamWindowRect> rects;
            rects.reserve(streams.size());
            for (const auto& s : streams) {
                omni::common::ClientStreamWindowRect r{};
                r.stream_id = static_cast<int>(s->stream_id);
                SDL_GetWindowPosition(s->window, &r.left, &r.top);
                SDL_GetWindowSize(s->window, &r.width, &r.height);
                rects.push_back(r);
            }
            return rects;
        };

        int last_drag_reroute_pair = -1;
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

        // Calibrate Host-Client QPC clock offset immediately at connect instead of waiting 500ms
        net_engine.SendPing();
        auto last_ping_time = std::chrono::steady_clock::now();
        bool logged_clock_sync = false;
        uint64_t main_loop_stalls_25ms = 0;
        double max_loop_stall_ms = 0.0;

        bool has_pending_abs_move = false;
        int pending_move_stream = 0;
        float pending_move_x = 0.0f;
        float pending_move_y = 0.0f;
        int pending_move_w = 1280;
        int pending_move_h = 720;
        bool has_pending_rel_move = false;
        float pending_rel_dx = 0.0f;
        float pending_rel_dy = 0.0f;
        int64_t last_motion_flush_us = 0;

        // Shared frame presentation routine used by both the main render loop and the Win32 modal resize/move event watch.
        auto present_decoded_frame = [&](StreamRenderState* s) -> bool {
            bool got_frame = false;
            bool is_p010 = false;
            uint8_t sdr_color_flags = 0;
            uint64_t cap_qpc = 0;
            uint32_t fw = 0, fh = 0;
            int yp = 0, uvp = 0;
            {
                std::lock_guard<std::mutex> lock(s->frame_mutex);
                if (s->has_new_frame) {
                    s->render_y.swap(s->pending_y);
                    s->render_uv.swap(s->pending_uv);
                    fw = s->frame_width;
                    fh = s->frame_height;
                    yp = s->y_pitch;
                    uvp = s->uv_pitch;
                    cap_qpc = s->capture_qpc_us;
                    is_p010 = s->frame_is_p010;
                    sdr_color_flags = s->frame_sdr_color_flags;
                    s->render_is_idle = s->pending_is_idle;
                    s->has_new_frame = false;
                    s->rendered_count++;
                    got_frame = true;
                }
            }
            if (!got_frame) return false;

            auto ren_t0 = std::chrono::steady_clock::now();
            if (!s->nv12_texture || s->tex_width != fw || s->tex_height != fh ||
                s->tex_is_p010 != is_p010 || (!is_p010 && s->tex_sdr_color_flags != sdr_color_flags)) {
                if (s->nv12_texture) SDL_DestroyTexture(s->nv12_texture);
                if (is_p010) {
                    SDL_PropertiesID tprops = SDL_CreateProperties();
                    SDL_SetNumberProperty(tprops, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, SDL_PIXELFORMAT_P010);
                    SDL_SetNumberProperty(tprops, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_STREAMING);
                    SDL_SetNumberProperty(tprops, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, static_cast<Sint64>(fw));
                    SDL_SetNumberProperty(tprops, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, static_cast<Sint64>(fh));
                    SDL_SetNumberProperty(tprops, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, SDL_COLORSPACE_BT2020_LIMITED);
                    s->nv12_texture = SDL_CreateTextureWithProperties(s->renderer, tprops);
                    SDL_DestroyProperties(tprops);
                } else {
                    SDL_Colorspace nv12_cs = SDL_COLORSPACE_BT601_LIMITED;
                    const char* cs_name = "BT601_LIMITED (legacy)";
                    if (sdr_color_flags & omni::FLAG_COLOR_FULL_709) {
                        nv12_cs = SDL_COLORSPACE_BT709_FULL;
                        cs_name = "BT709_FULL (0-255)";
                    } else if (sdr_color_flags & omni::FLAG_COLOR_LIMITED_709) {
                        nv12_cs = SDL_COLORSPACE_BT709_LIMITED;
                        cs_name = "BT709_LIMITED (16-235)";
                    }
                    SDL_PropertiesID tprops = SDL_CreateProperties();
                    SDL_SetNumberProperty(tprops, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, SDL_PIXELFORMAT_NV12);
                    SDL_SetNumberProperty(tprops, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_STREAMING);
                    SDL_SetNumberProperty(tprops, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, static_cast<Sint64>(fw));
                    SDL_SetNumberProperty(tprops, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, static_cast<Sint64>(fh));
                    SDL_SetNumberProperty(tprops, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, nv12_cs);
                    s->nv12_texture = SDL_CreateTextureWithProperties(s->renderer, tprops);
                    SDL_DestroyProperties(tprops);
                    OMNI_LOG_DEC(LOG_LEVEL_INFO, "[Stream %u] Created NV12 texture %ux%u colorspace=%s",
                                 s->stream_id, fw, fh, cs_name);
                }
                if (s->nv12_texture) {
                    SDL_SetTextureScaleMode(s->nv12_texture, SDL_SCALEMODE_LINEAR);
                    s->tex_is_nearest = false;
                }
                s->tex_width = fw;
                s->tex_height = fh;
                s->tex_is_p010 = is_p010;
                s->tex_sdr_color_flags = sdr_color_flags;
            }

            if (s->nv12_texture) {
                int ren_pw = 0, ren_ph = 0;
                if (s->renderer) SDL_GetCurrentRenderOutputSize(s->renderer, &ren_pw, &ren_ph);
                bool is_native_1to1_frame = (static_cast<uint32_t>(ren_pw) == fw &&
                                             static_cast<uint32_t>(ren_ph) == fh);
                s->should_cpu_sharpen.store(
                    sharpen_enabled && !is_p010 && !is_native_1to1_frame && !relative_mouse_mode,
                    std::memory_order_relaxed);
                SDL_UpdateNVTexture(
                    s->nv12_texture,
                    nullptr,
                    s->render_y.data(),
                    yp,
                    s->render_uv.data(),
                    uvp);
            }

            // Self-healing post-settle resolution sync: if a connect-time resolution request (e.g. 4K Fullscreen
            // or 4K Preset) arrived while an older Host was still attaching virtual displays, re-send it once
            // after the stream settles so the remote display matches 1:1 automatically.
            if (s->desired_host_w >= 640 && s->desired_host_h >= 480 &&
                !s->res_sync_retried && !s->host_layout_settling && s->rendered_count >= 2 &&
                (fw != s->desired_host_w || fh != s->desired_host_h)) {
                auto sync_now = std::chrono::steady_clock::now();
                if (s->res_req_sent_tp.time_since_epoch().count() == 0 ||
                    std::chrono::duration_cast<std::chrono::milliseconds>(sync_now - s->res_req_sent_tp).count() >= 1200) {
                    s->res_sync_retried = true;
                    s->res_req_sent_tp = sync_now;
                    net_engine.SendResolutionRequest(static_cast<uint8_t>(s->stream_id),
                                                     s->desired_host_w,
                                                     s->desired_host_h);
                    OMNI_LOG_ACT("PostSettleResolutionResync: stream=%u host_actual=%ux%u -> re-requested=%ux%u",
                                  s->stream_id, fw, fh, s->desired_host_w, s->desired_host_h);
                }
            }

            if (match_host_native && !s->is_fullscreen && !s->native_sized_once &&
                fw >= 640 && fh >= 480) {
                s->native_sized_once = true;
                int scr_w = GetSystemMetrics(SM_CXSCREEN);
                int scr_h = GetSystemMetrics(SM_CYSCREEN);
                if (static_cast<int>(fw) <= scr_w && static_cast<int>(fh) <= scr_h) {
                    SDL_SetWindowSize(s->window, static_cast<int>(fw), static_cast<int>(fh));
                    s->saved_w = static_cast<int>(fw);
                    s->saved_h = static_cast<int>(fh);
                    s->last_known_w = static_cast<int>(fw);
                    s->last_known_h = static_cast<int>(fh);
                    s->resize_log_pending = false;
                    OMNI_LOG_ACT("NativeResizeApplied: stream=%u size=%ux%u (MatchHostNative=ON)",
                                  s->stream_id, fw, fh);
                }
            }

            auto frame_now = std::chrono::steady_clock::now();
            if (!s->render_is_idle) {
                s->fps_frame_counter++;
            }
            auto fps_dt_ms = std::chrono::duration_cast<std::chrono::milliseconds>(frame_now - s->last_fps_tick).count();
            if (fps_dt_ms >= 500) {
                s->current_fps = (static_cast<double>(s->fps_frame_counter) * 1000.0) / static_cast<double>(fps_dt_ms);
                s->fps_frame_counter = 0;
                s->last_fps_tick = frame_now;
            }

            int64_t now_us = QpcClock::NowMicroseconds();
            if (net_engine.HasClockOffset()) {
                int64_t host_cap_client_time = static_cast<int64_t>(cap_qpc) - net_engine.GetClockOffsetUs();
                double true_latency_ms = static_cast<double>(now_us - host_cap_client_time) / 1000.0;
                if (true_latency_ms >= 0.0 && true_latency_ms < 500.0) {
                    s->current_latency_ms = true_latency_ms;
                }
            } else {
                // Before the first Pong calibrates Host<->Client QPC epoch offset, avoid subtracting
                // uncalibrated cross-machine clocks; seed from one-way RTT/2 + pipeline decode estimate.
                double one_way_ms = std::max(0.0, net_engine.GetOneWayLatencyMs());
                double est_ms = std::clamp(one_way_ms + 3.5, 2.0, 25.0);
                s->current_latency_ms = (s->current_latency_ms == 0.0)
                    ? est_ms
                    : (s->current_latency_ms * 0.7 + est_ms * 0.3);
            }
            s->last_frame_arrival = frame_now;
            s->current_bitrate_mbps = (s->stream_id < 4) ? s->measured_stream_mbps : measured_bitrate_mbps;
            s->current_audio_latency_ms = peripherals.GetEstimatedAudioLatencyMs();
            s->session_uptime_sec = std::chrono::duration_cast<std::chrono::seconds>(frame_now - start_time).count();
            s->fec_recovered = net_engine.GetFecRecoveredCount();
            if (s->current_latency_ms > 0.0) {
                s->cumulative_latency_ms += s->current_latency_ms;
                s->cumulative_latency_samples++;
            }

            RenderStreamWindow(s, host_display_label, show_fps_hud, session_palette, host_node_name, client_node_name);
            s->has_first_present.store(true, std::memory_order_release);
            s->last_present_time = std::chrono::steady_clock::now();
            bool skip_idle_interval = s->render_is_idle ||
                                      s->was_in_idle_heartbeat.exchange(false, std::memory_order_acq_rel);
            if (skip_idle_interval) {
                s->pacing_tracker.ResetCadence();
            } else if (s->has_prev_present_tp) {
                double dt_ms = std::chrono::duration<double, std::milli>(
                    s->last_present_time - s->prev_frame_present_tp).count();
                double host_cap_dt_ms = (s->prev_frame_cap_qpc > 0 && cap_qpc > s->prev_frame_cap_qpc)
                    ? (static_cast<double>(cap_qpc - s->prev_frame_cap_qpc) / 1000.0)
                    : -1.0;
                s->pacing_tracker.RecordPresentInterval(dt_ms, host_cap_dt_ms);
            }
            if (!s->render_is_idle) {
                s->prev_frame_present_tp = s->last_present_time;
                s->prev_frame_cap_qpc = cap_qpc;
                s->has_prev_present_tp = true;
            }
            uint64_t ren_elapsed_us = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(s->last_present_time - ren_t0).count());
            if (ren_elapsed_us >= 20'000) {
                OMNI_LOG_PERF(LOG_LEVEL_DEBUG, "[RenderStall] stream=%u ren=%.1fms",
                              s->stream_id, static_cast<double>(ren_elapsed_us) / 1000.0);
            }
            s->perf_ren_frames++;
            s->perf_ren_us += ren_elapsed_us;
            return true;
        };

        struct ModalRenderWatchState {
            std::thread::id main_thread_id = std::this_thread::get_id();
            std::atomic<bool>* in_poll = nullptr;
            std::atomic<uint64_t>* modal_presents = nullptr;
            std::vector<std::unique_ptr<StreamRenderState>>* streams_ptr = nullptr;
            std::function<bool(StreamRenderState*)> present_fn;
            std::atomic<bool> reentrant{false};
            int64_t last_present_us[4] = {};
            int64_t last_dur_us[4] = {};
        } modal_watch_state;
        modal_watch_state.in_poll = &in_sdl_poll_event;
        modal_watch_state.modal_presents = &modal_watch_presents;
        modal_watch_state.streams_ptr = &streams;
        modal_watch_state.present_fn = present_decoded_frame;

        auto modal_event_watch = [](void* userdata, SDL_Event* ev) -> bool {
            if (!ev || !userdata) return true;
            // Only present on EXPOSED during modal Win32 drag/size loops; presenting mid-WM_MOVING/SIZING
            // causes DWM swapchain resize locks (~28ms Present stalls) across all streams.
            if (ev->type != SDL_EVENT_WINDOW_EXPOSED) {
                return true;
            }
            auto* ctx = static_cast<ModalRenderWatchState*>(userdata);
            if (std::this_thread::get_id() != ctx->main_thread_id) return true;
            if (!ctx->in_poll || !ctx->in_poll->load(std::memory_order_relaxed)) return true;
            if (ctx->reentrant.exchange(true, std::memory_order_acq_rel)) return true;
            for (size_t si = 0; si < ctx->streams_ptr->size() && si < 4; ++si) {
                auto& st = (*ctx->streams_ptr)[si];
                int64_t now_us = QpcClock::NowMicroseconds();
                int64_t min_gap_us = (ctx->last_dur_us[si] >= 16'000) ? 16'500 : 8'000;
                if (now_us - ctx->last_present_us[si] < min_gap_us) continue;
                int64_t t0_us = now_us;
                if (ctx->present_fn(st.get())) {
                    int64_t t1_us = QpcClock::NowMicroseconds();
                    ctx->last_present_us[si] = t1_us;
                    ctx->last_dur_us[si] = t1_us - t0_us;
                    ctx->modal_presents->fetch_add(1, std::memory_order_relaxed);
                }
            }
            ctx->reentrant.store(false, std::memory_order_release);
            return true;
        };
        SDL_AddEventWatch(modal_event_watch, &modal_watch_state);

        auto toggle_borderless_all = [&streams, &borderless]() {
            borderless = !borderless;
            for (auto& s : streams) {
                if (!s->is_fullscreen) {
                    SDL_SetWindowBordered(s->window, !borderless);
                    if (borderless) {
                        SDL_SetWindowHitTest(s->window, BorderlessWindowHitTest, s.get());
                    } else {
                        SDL_SetWindowHitTest(s->window, nullptr, nullptr);
                    }
                }
            }
            std::printf("[Client] Window Borderless Mode: %s\n", borderless ? "ON" : "OFF");
            OMNI_LOG_ACT("BorderlessMode: %s (streams=%zu)", borderless ? "ON" : "OFF", streams.size());
        };

        last_main_loop_us.store(QpcClock::NowMicroseconds(), std::memory_order_relaxed);
        int64_t prev_pump_us = 0, prev_periph_us = 0, prev_present_us = 0, prev_wait_us = 0;
        int64_t last_stall_log_us = 0;
        auto last_tray_owner_poll_tp = std::chrono::steady_clock::now();

        while (running) {
            int64_t loop_tick_us = QpcClock::NowMicroseconds();
            int64_t prev_tick_us = last_main_loop_us.exchange(loop_tick_us, std::memory_order_relaxed);
            if (prev_tick_us > 0) {
                double loop_dt_ms = static_cast<double>(loop_tick_us - prev_tick_us) / 1000.0;
                if (loop_dt_ms > max_loop_stall_ms) {
                    max_loop_stall_ms = loop_dt_ms;
                }
                if (loop_dt_ms >= 25.0) {
                    ++main_loop_stalls_25ms;
                    if (loop_tick_us - last_stall_log_us >= 1'000'000) {
                        last_stall_log_us = loop_tick_us;
                        OMNI_LOG_PERF(LOG_LEVEL_DEBUG,
                                      "[LoopStall] total=%.1fms (pump=%.1fms periph=%.1fms present=%.1fms wait=%.1fms modal_ren=%llu)",
                                      loop_dt_ms,
                                      static_cast<double>(prev_pump_us) / 1000.0,
                                      static_cast<double>(prev_periph_us) / 1000.0,
                                      static_cast<double>(prev_present_us) / 1000.0,
                                      static_cast<double>(prev_wait_us) / 1000.0,
                                      static_cast<unsigned long long>(modal_watch_presents.load(std::memory_order_relaxed)));
                    }
                }
            }
            prev_pump_us = 0;
            prev_periph_us = 0;
            prev_present_us = 0;
            prev_wait_us = 0;
            auto restore_session_windows = [&]() {
                if (is_interactive_gui && tray_coord.OwnsTray()) {
                    std::string tip = "Omni RD - Connected to " + host_node_name;
                    app_tray.EnsureCreated(true, tip.c_str());
                }
                for (const auto& s : streams) {
                    if (!s->window) continue;
                    SDL_WindowFlags wf = SDL_GetWindowFlags(s->window);
                    if (wf & SDL_WINDOW_HIDDEN) {
                        SDL_ShowWindow(s->window);
                    }
                    if (wf & SDL_WINDOW_MINIMIZED) {
                        SDL_RestoreWindow(s->window);
                    }
                    SDL_RaiseWindow(s->window);
                }
            };
            if (is_interactive_gui) {
                if (tray_coord.PollCloseAllRequested()) {
                    OMNI_LOG_ACT("SessionDisconnect: reason=tray_close_all");
                    net_engine.SendDisconnect();
                    disconnect_to_launcher = false;
                    running = false;
                    break;
                }
                if (tray_coord.PollRestoreAllRequested()) {
                    restore_session_windows();
                }
                if (!tray_coord.OwnsTray()) {
                    auto tray_poll_now = std::chrono::steady_clock::now();
                    if (std::chrono::duration_cast<std::chrono::milliseconds>(
                            tray_poll_now - last_tray_owner_poll_tp).count() >= 250) {
                        last_tray_owner_poll_tp = tray_poll_now;
                        if (tray_coord.TryAcquireTrayOwnership()) {
                            std::string tip = "Omni RD - Connected to " + host_node_name;
                            app_tray.EnsureCreated(true, tip.c_str());
                            OMNI_LOG_INFO("Acquired single system tray icon ownership (session: %s)", host_node_name.c_str());
                        }
                    }
                }
                if (tray_coord.OwnsTray()) {
                    auto tray_act = app_tray.ConsumeAction();
                    if (tray_act == omni::common::ClientTrayAction::Restore) {
                        tray_coord.SignalRestoreAll();
                        restore_session_windows();
                    } else if (tray_act == omni::common::ClientTrayAction::NewWindow) {
                        OMNI_LOG_ACT("TrayNewConnectionWindow");
                        omni::common::LaunchNewClientInstance(admin_mode);
                    } else if (tray_act == omni::common::ClientTrayAction::Disconnect) {
                        net_engine.SendDisconnect();
                        disconnect_to_launcher = show_launcher_gui;
                        running = false;
                        break;
                    } else if (tray_act == omni::common::ClientTrayAction::Exit) {
                        tray_coord.SignalCloseAll();
                        net_engine.SendDisconnect();
                        disconnect_to_launcher = false;
                        running = false;
                        break;
                    }
                }
            }
            {
                std::lock_guard<std::mutex> lk(g_winkey_ctx.mtx);
                g_winkey_ctx.relative_mouse_mode = relative_mouse_mode;
                if (g_winkey_ctx.stream_is_fullscreen.size() != streams.size()) {
                    g_winkey_ctx.stream_is_fullscreen.resize(streams.size(), false);
                }
                if (g_winkey_ctx.stream_input_locked.size() != streams.size()) {
                    g_winkey_ctx.stream_input_locked.resize(streams.size(), false);
                }
                for (size_t i = 0; i < streams.size(); ++i) {
                    g_winkey_ctx.stream_is_fullscreen[i] = streams[i]->is_fullscreen;
                    g_winkey_ctx.stream_input_locked[i] = streams[i]->input_locked;
                }
            }
            if (remote_disconnect_triggered.load(std::memory_order_acquire)) {
                disconnect_to_launcher = show_launcher_gui;
                running = false;
                break;
            }
            if (cursor_shape_dirty.exchange(false, std::memory_order_acq_rel) && !relative_mouse_mode) {
                apply_cursor_if_changed(GetSdlCursorForRemoteType(g_remote_cursor_type.load(std::memory_order_acquire)));
            }

            auto encode_abs_mouse_pkt = [&](ClientInputPacket& pkt, float win_x, float win_y, int win_w, int win_h) {
                input_mapper.MapWindowPosToHostVirtual(
                    pkt.stream_id, win_x, win_y, win_w, win_h,
                    pkt.virtual_x, pkt.virtual_y, false);
                double nx = std::clamp(static_cast<double>(win_x) / static_cast<double>(std::max(1, win_w)), 0.0, 1.0);
                double ny = std::clamp(static_cast<double>(win_y) / static_cast<double>(std::max(1, win_h)), 0.0, 1.0);
                uint32_t nx16 = static_cast<uint32_t>(std::lround(nx * 65535.0));
                uint32_t ny16 = static_cast<uint32_t>(std::lround(ny * 65535.0));
                pkt.vk_code = (nx16 << 16) | ny16;
                pkt.scan_code = 0x534E4D32u; // 'SNM2': normalized stream-local fallback coordinates
            };

            auto flush_pending_mouse_move = [&]() {
                if (has_pending_abs_move) {
                    ClientInputPacket pkt = {};
                    pkt.msg_type = INPUT_MSG_MOUSE_MOVE;
                    pkt.is_relative = 0;
                    pkt.stream_id = static_cast<uint8_t>(pending_move_stream);
                    pkt.client_time_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());
                    encode_abs_mouse_pkt(pkt, pending_move_x, pending_move_y, pending_move_w, pending_move_h);
                    net_engine.SendInputPacket(pkt);
                    has_pending_abs_move = false;
                }
                if (has_pending_rel_move) {
                    ClientInputPacket pkt = {};
                    pkt.msg_type = INPUT_MSG_MOUSE_MOVE;
                    pkt.is_relative = 1;
                    pkt.client_time_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());
                    input_mapper.AccumulateRelativeDelta(
                        pending_rel_dx, pending_rel_dy,
                        pkt.rel_dx, pkt.rel_dy,
                        pkt.virtual_x, pkt.virtual_y,
                        pkt.stream_id);
                    net_engine.SendInputPacket(pkt);
                    has_pending_rel_move = false;
                    pending_rel_dx = 0.0f;
                    pending_rel_dy = 0.0f;
                }
            };

            auto pump_sdl_events = [&]() {
                SDL_Event ev;
                in_sdl_poll_event.store(true, std::memory_order_release);
                while (SDL_PollEvent(&ev)) {
                    in_sdl_poll_event.store(false, std::memory_order_release);
                    peripherals.HandleSdlEvent(ev);
                    switch (ev.type) {
                    case SDL_EVENT_QUIT:
                        OMNI_LOG_ACT("SessionDisconnect: reason=sdl_quit");
                        net_engine.SendDisconnect();
                        running = false;
                        disconnect_to_launcher = false;
                        break;

                    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                        OMNI_LOG_ACT("SessionDisconnect: reason=window_close return_to_launcher=%s",
                                      show_launcher_gui ? "YES" : "NO");
                        net_engine.SendDisconnect();
                        running = false;
                        disconnect_to_launcher = show_launcher_gui;
                        break;

                    case SDL_EVENT_WINDOW_MINIMIZED:
                        if (minimize_to_tray) {
                            for (const auto& s : streams) {
                                if (s->window) SDL_HideWindow(s->window);
                            }
                            if (is_interactive_gui && tray_coord.OwnsTray()) {
                                std::string tip = "Omni RD - Connected to " + host_node_name;
                                app_tray.EnsureCreated(true, tip.c_str());
                            }
                            OMNI_LOG_ACT("SessionMinimizedToTray");
                        }
                        break;

                    case SDL_EVENT_WINDOW_RESIZED:
                    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: {
                        int idx = find_stream_by_window_id(ev.window.windowID);
                        if (idx < 0) break;
                        auto* st = streams[idx].get();
                        int cur_w = 0, cur_h = 0;
                        SDL_GetWindowSize(st->window, &cur_w, &cur_h);
                        if (cur_w != st->last_known_w || cur_h != st->last_known_h) {
                            if (!st->resize_log_pending) {
                                st->resize_start_w = st->last_known_w;
                                st->resize_start_h = st->last_known_h;
                            }
                            st->last_known_w = cur_w;
                            st->last_known_h = cur_h;
                            st->resize_log_pending = true;
                            st->last_resize_event_tp = std::chrono::steady_clock::now();
                        }
                        UpdateStreamWindowTitle(st, host_node_name, streams.size());
                        st->ui_dirty = true;
                        break;
                    }

                    case SDL_EVENT_WINDOW_EXPOSED: {
                        int idx = find_stream_by_window_id(ev.window.windowID);
                        if (idx < 0) break;
                        streams[idx]->ui_dirty = true;
                        break;
                    }

                    case SDL_EVENT_WINDOW_MOUSE_LEAVE: {
                        int idx = find_stream_by_window_id(ev.window.windowID);
                        if (idx < 0) break;
                        auto* st = streams[idx].get();
                        if (st->toolbar_open) {
                            // Do not collapse if the OS pointer is still inside the expanded top toolbar zone
                            // (e.g., touching the very top edge near WM_NCMOUSELEAVE).
                            bool still_in_bar = false;
                            HWND win_hwnd = static_cast<HWND>(SDL_GetPointerProperty(
                                SDL_GetWindowProperties(st->window),
                                SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
                            POINT pt_scr{};
                            int cur_w = 1280, cur_h = 720;
                            SDL_GetWindowSize(st->window, &cur_w, &cur_h);
                            if (win_hwnd && GetCursorPos(&pt_scr) && ScreenToClient(win_hwnd, &pt_scr)) {
                                auto lay = omni::common::ComputeSessionToolbarLayout(
                                    cur_w, st->is_fullscreen, show_fps_hud, st->input_locked, st->options_menu_open,
                                    st->frame_height > st->frame_width && st->frame_width > 0);
                                auto opt_lay = omni::common::ComputeSessionOptionsMenuLayout(
                                    lay, st->gamepad_enabled, st->webcam_enabled, st->clipboard_enabled,
                                    st->printers_enabled, st->mic_enabled, st->audio_enabled);
                                still_in_bar = lay.bar_rect.Contains(
                                    static_cast<float>(pt_scr.x), static_cast<float>(pt_scr.y), 6.0f, 6.0f) ||
                                    (st->options_menu_open && opt_lay.menu_rect.Contains(
                                        static_cast<float>(pt_scr.x), static_cast<float>(pt_scr.y), 6.0f, 6.0f));
                            }
                            if (!still_in_bar) {
                                st->toolbar_open = false;
                                st->options_menu_open = false;
                                st->hovered_option = omni::common::SessionOptionId::None;
                                st->ui_dirty = true;
                            }
                        }
                        if (!st->toolbar_open) {
                            st->mouse_y = 500.0f;
                        }
                        break;
                    }

                    case SDL_EVENT_WINDOW_FOCUS_LOST: {
                        HWND fg = GetForegroundWindow();
                        bool focus_still_on_stream = false;
                        {
                            std::lock_guard<std::mutex> lk(g_winkey_ctx.mtx);
                            for (HWND h : g_winkey_ctx.stream_hwnds) {
                                if (h && h == fg) {
                                    focus_still_on_stream = true;
                                    break;
                                }
                            }
                        }
                        if (!focus_still_on_stream) {
                            FlushHeldRemoteKeysFromHook();
                        }
                        break;
                    }

                    case SDL_EVENT_KEY_DOWN:
                    case SDL_EVENT_KEY_UP: {
                        bool is_down = (ev.type == SDL_EVENT_KEY_DOWN);
                        int win_idx = find_stream_by_window_id(ev.key.windowID);
                        if (win_idx < 0) break;
                        const bool capture_all_remote = omni::common::ShouldCaptureAllKeysForRemote(
                            win_key_mode, true, streams[win_idx]->is_fullscreen, streams[win_idx]->input_locked);
                        if (!capture_all_remote) {
                            if (is_down && ev.key.key == SDLK_F5 && (ev.key.mod & (SDL_KMOD_ALT | SDL_KMOD_CTRL)) == 0) {
                                sharpen_enabled = !sharpen_enabled;
                                std::printf("[Client] Luma Edge Sharpening: %s\n", sharpen_enabled ? "ON" : "OFF");
                                OMNI_LOG_ACT("SharpenToggle: %s (hotkey=F5)", sharpen_enabled ? "ON" : "OFF");
                                break;
                            }
                            if (is_down && ev.key.key == SDLK_F6) {
                                ToggleStreamFullscreen(streams[win_idx].get(), borderless, net_engine);
                                streams[win_idx]->ui_dirty = true;
                                break;
                            }
                            if (is_down && ev.key.key == SDLK_F7) {
                                show_fps_hud = !show_fps_hud;
                                std::printf("[Client] Developer FPS & Latency HUD: %s\n", show_fps_hud ? "ON" : "OFF");
                                OMNI_LOG_ACT("StatsHud: %s (hotkey=F7 stream=%d)", show_fps_hud ? "ON" : "OFF", win_idx);
                                for (auto& s : streams) s->ui_dirty = true;
                                break;
                            }
                            if (is_down && ev.key.key == SDLK_F8) {
                                relative_mouse_mode = !relative_mouse_mode;
                                for (auto& s : streams) {
                                    s->relative_mouse_mode = relative_mouse_mode;
                                    if (relative_mouse_mode) {
                                        s->toolbar_open = false;
                                        s->options_menu_open = false;
                                        s->hovered_option = omni::common::SessionOptionId::None;
                                    }
                                    SDL_SetWindowRelativeMouseMode(s->window, relative_mouse_mode);
                                    s->ui_dirty = true;
                                }
                                std::printf("[Input] Relative Mouse Mode: %s\n", relative_mouse_mode ? "ON" : "OFF");
                                OMNI_LOG_ACT("RelativeMouseLock: %s (hotkey=F8)", relative_mouse_mode ? "ON" : "OFF");
                                break;
                            }
                            if (is_down && ev.key.key == SDLK_F9) {
                                if (ev.key.mod & SDL_KMOD_SHIFT) {
                                    net_engine.SendControlMessage(INPUT_MSG_REQUEST_IDR);
                                    std::printf("[Input] Sent Force-IDR request to Host (Shift+F9).\n");
                                    OMNI_LOG_ACT("ForceIdrRequest: hotkey=Shift+F9");
                                } else {
                                    OMNI_LOG_ACT("OpenLogsFolder: hotkey=F9");
                                    omni::common::OpenLogsFolderInExplorer();
                                }
                                break;
                            }
                            if (is_down && ev.key.key == SDLK_F10) {
                                peripherals.ToggleWebcam();
                                bool cam_on = peripherals.IsWebcamEnabled();
                                for (auto& s : streams) {
                                    s->webcam_enabled = cam_on;
                                    s->ui_dirty = true;
                                }
                                OMNI_LOG_ACT("WebcamToggle: %s (hotkey=F10)", cam_on ? "ON" : "OFF");
                                break;
                            }
                            if (is_down && ev.key.key == SDLK_F11) {
                                toggle_borderless_all();
                                for (auto& s : streams) s->ui_dirty = true;
                                break;
                            }
                            if (is_down && ev.key.key == SDLK_F12) {
                                bool new_vis = !DebugConsole::IsVisible();
                                DebugConsole::SetVisible(new_vis);
                                OMNI_LOG_ACT("DebugConsole: %s (hotkey=F12)", new_vis ? "ON" : "OFF");
                                for (auto& s : streams) s->ui_dirty = true;
                                break;
                            }
                        } else if (relative_mouse_mode && is_down && ev.key.key == SDLK_F8) {
                            // Safety escape when Relative Mouse Mode hid the top toolbar pill
                            relative_mouse_mode = false;
                            for (auto& s : streams) {
                                s->relative_mouse_mode = false;
                                SDL_SetWindowRelativeMouseMode(s->window, false);
                                s->ui_dirty = true;
                            }
                            std::printf("[Input] Relative Mouse Mode: OFF (F8 escape)\n");
                            OMNI_LOG_ACT("RelativeMouseLock: OFF (hotkey=F8 escape)");
                            break;
                        }

                        if (!streams[win_idx]->input_locked) {
                            uint32_t vk = SdlKeyToWin32Vk(ev.key.scancode, ev.key.key, ev.key.raw, ev.key.mod);
                            if (vk == VK_LWIN || vk == VK_RWIN) {
                                if (!omni::common::ShouldForwardSystemKeyCombo(
                                        win_key_mode, true, streams[win_idx]->is_fullscreen, streams[win_idx]->input_locked)) {
                                    break; // Keep Windows key strictly on local PC
                                }
                            }
                            if (vk != 0) {
                                ClientInputPacket pkt = {};
                                pkt.msg_type = INPUT_MSG_KEY;
                                pkt.stream_id = static_cast<uint8_t>(win_idx);
                                pkt.button_or_state = is_down ? 1 : 0;
                                pkt.vk_code = vk;
                                uint32_t base_scan = (ev.key.raw != 0)
                                    ? static_cast<uint32_t>(ev.key.raw & 0xFFu)
                                    : static_cast<uint32_t>(MapVirtualKeyA(vk, MAPVK_VK_TO_VSC) & 0xFFu);
                                bool is_kp_non_ext = (ev.key.scancode >= SDL_SCANCODE_KP_1 && ev.key.scancode <= SDL_SCANCODE_KP_0) ||
                                                     ev.key.scancode == SDL_SCANCODE_KP_PERIOD ||
                                                     ev.key.scancode == SDL_SCANCODE_KP_MULTIPLY ||
                                                     ev.key.scancode == SDL_SCANCODE_KP_MINUS ||
                                                     ev.key.scancode == SDL_SCANCODE_KP_PLUS;
                                bool is_ext_sc = (ev.key.scancode == SDL_SCANCODE_KP_ENTER ||
                                                  ev.key.scancode == SDL_SCANCODE_KP_DIVIDE ||
                                                  (!is_kp_non_ext && omni::common::IsStandardExtendedKeyVk(vk)));
                                pkt.scan_code = base_scan | (is_ext_sc ? 0xE000u : 0x0100u);
                                pkt.client_time_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());
                                net_engine.SendInputPacket(pkt);
                            }
                        }
                        break;
                    }

                    case SDL_EVENT_MOUSE_MOTION: {
                        int stream_idx = find_stream_by_window_id(ev.motion.windowID);
                        if (stream_idx < 0) break;
                        auto* st = streams[stream_idx].get();
                        int cur_w = st->last_known_w;
                        int cur_h = st->last_known_h;
                        if (cur_w <= 0 || cur_h <= 0) {
                            SDL_GetWindowSize(st->window, &cur_w, &cur_h);
                            st->last_known_w = cur_w;
                            st->last_known_h = cur_h;
                        }

                        bool was_open = st->toolbar_open;
                        bool was_opt_open = st->options_menu_open;
                        auto was_hov_opt = st->hovered_option;
                        st->mouse_x = ev.motion.x;
                        st->mouse_y = ev.motion.y;
                        bool now_open = false;
                        bool now_opt_open = false;
                        omni::common::UpdateToolbarAndOptionsOpenState(
                            was_open, was_opt_open, relative_mouse_mode, cur_w, ev.motion.x, ev.motion.y,
                            now_open, now_opt_open);
                        st->toolbar_open = now_open;
                        st->options_menu_open = now_opt_open;
                        if (now_opt_open) {
                            auto tb_tmp = omni::common::ComputeSessionToolbarLayout(
                                cur_w, st->is_fullscreen, show_fps_hud, st->input_locked, true,
                                st->frame_height > st->frame_width && st->frame_width > 0);
                            auto opt_tmp = omni::common::ComputeSessionOptionsMenuLayout(
                                tb_tmp, st->gamepad_enabled, st->webcam_enabled, st->clipboard_enabled,
                                st->printers_enabled, st->mic_enabled, st->audio_enabled);
                            st->hovered_option = omni::common::HitTestSessionOptionsItem(
                                opt_tmp, true, ev.motion.x, ev.motion.y);
                        } else {
                            st->hovered_option = omni::common::SessionOptionId::None;
                        }
                        auto ui_now = std::chrono::steady_clock::now();
                        if (was_open != now_open || was_opt_open != now_opt_open || was_hov_opt != st->hovered_option) {
                            st->ui_dirty = true;
                            st->last_ui_motion_tp = ui_now;
                        } else if (now_open &&
                                   std::chrono::duration_cast<std::chrono::milliseconds>(
                                       ui_now - st->last_ui_motion_tp).count() >= 16) {
                            st->ui_dirty = true;
                            st->last_ui_motion_tp = ui_now;
                        }

                        // Handle Movable / Resizable Developer Stats HUD
                        if (st->hud_dragging) {
                            st->hud_x = std::clamp(ev.motion.x - st->hud_drag_offset_x, 0.0f, static_cast<float>(cur_w) - 120.0f);
                            st->hud_y = std::clamp(ev.motion.y - st->hud_drag_offset_y, 0.0f, static_cast<float>(cur_h) - 40.0f);
                            if (std::chrono::duration_cast<std::chrono::milliseconds>(
                                    ui_now - st->last_ui_motion_tp).count() >= 16) {
                                st->ui_dirty = true;
                                st->last_ui_motion_tp = ui_now;
                            }
                            break;
                        }
                        if (st->hud_resizing) {
                            st->hud_w = std::clamp(ev.motion.x - st->hud_x, 620.0f, static_cast<float>(cur_w) - st->hud_x);
                            st->hud_h = std::clamp(ev.motion.y - st->hud_y, 92.0f, static_cast<float>(cur_h) - st->hud_y);
                            if (std::chrono::duration_cast<std::chrono::milliseconds>(
                                    ui_now - st->last_ui_motion_tp).count() >= 16) {
                                st->ui_dirty = true;
                                st->last_ui_motion_tp = ui_now;
                            }
                            break;
                        }

                        // Update dynamic cursor feedback based on window borders and remote cursor state
                        if (!relative_mouse_mode) {
                            float hw = std::max(st->hud_w, 620.0f);
                            float hh = std::max(st->hud_h, 92.0f);

                            if (st->toolbar_open) {
                                apply_cursor_if_changed(GetSdlCursorForRemoteType(CURSOR_TYPE_ARROW));
                            } else if (show_fps_hud && ev.motion.x >= st->hud_x + hw - 16.0f && ev.motion.x <= st->hud_x + hw &&
                                       ev.motion.y >= st->hud_y + hh - 16.0f && ev.motion.y <= st->hud_y + hh) {
                                apply_cursor_if_changed(GetSdlCursorForRemoteType(CURSOR_TYPE_SIZENWSE));
                            } else if (show_fps_hud && ev.motion.x >= st->hud_x && ev.motion.x <= st->hud_x + hw &&
                                       ev.motion.y >= st->hud_y && ev.motion.y <= st->hud_y + 18.0f) {
                                apply_cursor_if_changed(GetSdlCursorForRemoteType(CURSOR_TYPE_SIZEALL));
                            } else if (borderless && !st->is_fullscreen) {
                                constexpr float kEdge = 8.0f;
                                constexpr float kCorner = 18.0f;
                                float x = ev.motion.x, y = ev.motion.y;
                                float w = static_cast<float>(cur_w), h = static_cast<float>(cur_h);

                                if ((x < kCorner && y < kCorner) || (x >= w - kCorner && y >= h - kCorner)) {
                                    apply_cursor_if_changed(GetSdlCursorForRemoteType(CURSOR_TYPE_SIZENWSE));
                                } else if ((x >= w - kCorner && y < kCorner) || (x < kCorner && y >= h - kCorner)) {
                                    apply_cursor_if_changed(GetSdlCursorForRemoteType(CURSOR_TYPE_SIZENESW));
                                } else if (x < kEdge || x >= w - kEdge) {
                                    apply_cursor_if_changed(GetSdlCursorForRemoteType(CURSOR_TYPE_SIZEWE));
                                } else if (y < kEdge || y >= h - kEdge) {
                                    apply_cursor_if_changed(GetSdlCursorForRemoteType(CURSOR_TYPE_SIZENS));
                                } else {
                                    apply_cursor_if_changed(GetSdlCursorForRemoteType(g_remote_cursor_type.load(std::memory_order_acquire)));
                                }
                            } else {
                                apply_cursor_if_changed(GetSdlCursorForRemoteType(g_remote_cursor_type.load(std::memory_order_acquire)));
                            }
                        }

                        if (!st->input_locked && !st->options_menu_open && !st->toolbar_open) {
                            if (relative_mouse_mode) {
                                pending_rel_dx += ev.motion.xrel;
                                pending_rel_dy += ev.motion.yrel;
                                has_pending_rel_move = true;
                            } else {
                                bool out_of_src = (ev.motion.x < 0.0f || ev.motion.x >= static_cast<float>(cur_w) ||
                                                   ev.motion.y < 0.0f || ev.motion.y >= static_cast<float>(cur_h));
                                bool allow_cross = (ev.motion.state != 0) || out_of_src;
                                int target_stream = stream_idx;
                                float target_x = ev.motion.x;
                                float target_y = ev.motion.y;
                                int target_w = cur_w;
                                int target_h = cur_h;

                                if (allow_cross && out_of_src && streams.size() > 1) {
                                    auto resolved = omni::common::ResolveClientMouseTarget(
                                        stream_idx, ev.motion.x, ev.motion.y, true, build_stream_window_rects());
                                    target_stream = resolved.stream_id;
                                    target_x = resolved.local_x;
                                    target_y = resolved.local_y;
                                    target_w = resolved.win_w;
                                    target_h = resolved.win_h;
                                    if (resolved.rerouted) {
                                        int pair_key = (stream_idx << 8) | target_stream;
                                        if (last_drag_reroute_pair != pair_key) {
                                            last_drag_reroute_pair = pair_key;
                                            OMNI_LOG_ACT("CrossWindowDragReroute: from_stream=%d to_stream=%d global_rel=(%.0f,%.0f) target_local=(%.0f,%.0f)",
                                                          stream_idx, target_stream, ev.motion.x, ev.motion.y, target_x, target_y);
                                        }
                                    }
                                } else if (!out_of_src) {
                                    last_drag_reroute_pair = -1;
                                }

                                if (target_stream >= 0 && static_cast<size_t>(target_stream) < streams.size() &&
                                    !streams[target_stream]->input_locked) {
                                    pending_move_stream = target_stream;
                                    pending_move_x = target_x;
                                    pending_move_y = target_y;
                                    pending_move_w = target_w;
                                    pending_move_h = target_h;
                                    has_pending_abs_move = true;
                                }
                            }
                            // Flush mouse moves mid-burst cleanly (immediate in relative mode; 250 Hz ceiling
                            // in desktop pointer mode) without stalling final coordinates at pump_sdl_events() end.
                            int64_t m_now_us = QpcClock::NowMicroseconds();
                            int64_t flush_interval_us = omni::common::ComputeMouseMotionFlushIntervalUs(relative_mouse_mode);
                            if (flush_interval_us <= 0 || (m_now_us - last_motion_flush_us >= flush_interval_us)) {
                                flush_pending_mouse_move();
                                last_motion_flush_us = m_now_us;
                            }
                        }
                        break;
                    }

                    case SDL_EVENT_MOUSE_BUTTON_DOWN:
                    case SDL_EVENT_MOUSE_BUTTON_UP: {
                        flush_pending_mouse_move();
                        int stream_idx = find_stream_by_window_id(ev.button.windowID);
                        if (stream_idx < 0) break;
                        auto* st = streams[stream_idx].get();
                        bool down = (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN);

                        // If Developer HUD is active, intercept clicks for drag, resize, and close
                        if (show_fps_hud && !relative_mouse_mode) {
                            float hw = std::max(st->hud_w, 620.0f);
                            float hh = std::max(st->hud_h, 92.0f);
                            bool in_hud = (ev.button.x >= st->hud_x && ev.button.x <= st->hud_x + hw &&
                                           ev.button.y >= st->hud_y && ev.button.y <= st->hud_y + hh);

                            if (down) {
                                if (in_hud) {
                                    // Clicked [X] to dismiss HUD
                                    if (ev.button.x >= st->hud_x + hw - 30.0f && ev.button.y <= st->hud_y + 20.0f) {
                                        show_fps_hud = false;
                                        OMNI_LOG_ACT("StatsHud: OFF (trigger=hud_close_btn stream=%d)", stream_idx);
                                        for (auto& s : streams) s->ui_dirty = true;
                                        break;
                                    }
                                    // Clicked bottom-right resize grip
                                    if (ev.button.x >= st->hud_x + hw - 16.0f && ev.button.y >= st->hud_y + hh - 16.0f) {
                                        st->hud_resizing = true;
                                        break;
                                    }
                                    // Clicked header / body to drag HUD
                                    st->hud_dragging = true;
                                    st->hud_drag_offset_x = ev.button.x - st->hud_x;
                                    st->hud_drag_offset_y = ev.button.y - st->hud_y;
                                    break;
                                }
                            } else {
                                if (st->hud_dragging || st->hud_resizing) {
                                    if (st->hud_dragging) {
                                        OMNI_LOG_ACT("HudMoved: stream=%d pos=(%.0f,%.0f)", stream_idx, st->hud_x, st->hud_y);
                                    }
                                    if (st->hud_resizing) {
                                        OMNI_LOG_ACT("HudResized: stream=%d size=%.0fx%.0f", stream_idx, st->hud_w, st->hud_h);
                                    }
                                    st->hud_dragging = false;
                                    st->hud_resizing = false;
                                    st->ui_dirty = true;
                                    break;
                                }
                            }
                        }

                        // Check if user clicked a button on the EXPANDED Top-Center Session Control Bar or Options dropdown.
                        // When collapsed, clicks near the top edge pass straight through to the remote Host OS.
                        int cur_w = 1280, cur_h = 720;
                        SDL_GetWindowSize(st->window, &cur_w, &cur_h);
                        auto tb_lay = omni::common::ComputeSessionToolbarLayout(
                            cur_w, st->is_fullscreen, show_fps_hud, st->input_locked, st->options_menu_open,
                            st->frame_height > st->frame_width && st->frame_width > 0);
                        auto opt_lay = omni::common::ComputeSessionOptionsMenuLayout(
                            tb_lay, st->gamepad_enabled, st->webcam_enabled, st->clipboard_enabled,
                            st->printers_enabled, st->mic_enabled, st->audio_enabled);
                        if (!relative_mouse_mode && st->toolbar_open && st->options_menu_open &&
                            opt_lay.menu_rect.Contains(ev.button.x, ev.button.y)) {
                            if (down && ev.button.button == SDL_BUTTON_LEFT) {
                                using OptId = omni::common::SessionOptionId;
                                OptId oid = omni::common::HitTestSessionOptionsItem(
                                    opt_lay, true, ev.button.x, ev.button.y);
                                if (oid == OptId::Gamepad) {
                                    peripherals.ToggleGamepads();
                                    bool on = peripherals.IsGamepadEnabled();
                                    for (auto& s : streams) { s->gamepad_enabled = on; s->ui_dirty = true; }
                                    OMNI_LOG_ACT("GamepadToggle: %s (trigger=options stream=%d)", on ? "ON" : "OFF", stream_idx);
                                } else if (oid == OptId::Webcam) {
                                    peripherals.ToggleWebcam();
                                    bool on = peripherals.IsWebcamEnabled();
                                    for (auto& s : streams) { s->webcam_enabled = on; s->ui_dirty = true; }
                                    OMNI_LOG_ACT("WebcamToggle: %s (trigger=options stream=%d)", on ? "ON" : "OFF", stream_idx);
                                } else if (oid == OptId::Clipboard) {
                                    enable_clipboard = !enable_clipboard;
                                    clip_enabled_flag.store(enable_clipboard, std::memory_order_release);
                                    if (!enable_clipboard) {
                                        std::lock_guard<std::mutex> lk(remote_clip_mutex);
                                        pending_remote_clip.clear();
                                        has_pending_remote_clip = false;
                                    }
                                    clip_cv.notify_one();
                                    for (auto& s : streams) { s->clipboard_enabled = enable_clipboard; s->ui_dirty = true; }
                                    OMNI_LOG_ACT("ClipboardToggle: %s (trigger=options stream=%d)", enable_clipboard ? "ON" : "OFF", stream_idx);
                                } else if (oid == OptId::Printers) {
                                    enable_printers = !enable_printers;
                                    tcp_res_client.SetPrintersEnabled(enable_printers);
                                    for (auto& s : streams) { s->printers_enabled = enable_printers; s->ui_dirty = true; }
                                    OMNI_LOG_ACT("PrintersToggle: %s (trigger=options stream=%d)", enable_printers ? "ON" : "OFF", stream_idx);
                                } else if (oid == OptId::MicPassthrough) {
                                    peripherals.ToggleMic();
                                    bool on = peripherals.IsMicEnabled();
                                    for (auto& s : streams) { s->mic_enabled = on; s->ui_dirty = true; }
                                    OMNI_LOG_ACT("MicPassthroughToggle: %s (trigger=options stream=%d)", on ? "ON" : "OFF", stream_idx);
                                } else if (oid == OptId::RemoteAudio) {
                                    peripherals.ToggleHostAudio();
                                    bool on = peripherals.IsHostAudioEnabled();
                                    for (auto& s : streams) { s->audio_enabled = on; s->ui_dirty = true; }
                                    OMNI_LOG_ACT("RemoteAudioToggle: %s (trigger=options stream=%d)", on ? "ON" : "OFF", stream_idx);
                                }
                            }
                            break; // Do not forward Options dropdown clicks to remote Host
                        }
                        if (!relative_mouse_mode && st->toolbar_open &&
                            tb_lay.bar_rect.Contains(ev.button.x, ev.button.y)) {
                            if (down && ev.button.button == SDL_BUTTON_LEFT) {
                                auto hit = omni::common::HitTestSessionToolbarButton(
                                    tb_lay, st->toolbar_open, ev.button.x, ev.button.y);
                                using Act = omni::common::SessionToolbarAction;
                                if (hit == Act::DragGrip) {
                                    HWND win_hwnd = static_cast<HWND>(SDL_GetPointerProperty(
                                        SDL_GetWindowProperties(st->window),
                                        SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
                                    if (win_hwnd && !st->is_fullscreen) {
                                        ReleaseCapture();
                                        SendMessageA(win_hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
                                        st->ui_dirty = true;
                                    }
                                } else if (hit == Act::Fullscreen) {
                                    ToggleStreamFullscreen(streams[stream_idx].get(), borderless, net_engine);
                                    st->ui_dirty = true;
                                } else if (hit == Act::Border) {
                                    toggle_borderless_all();
                                    for (auto& s : streams) s->ui_dirty = true;
                                } else if (hit == Act::Rotate) {
                                    uint32_t cur_fw = (st->frame_width >= 480) ? st->frame_width : 1920u;
                                    uint32_t cur_fh = (st->frame_height >= 480) ? st->frame_height : 1080u;
                                    uint32_t req_w = cur_fh;
                                    uint32_t req_h = cur_fw;
                                    st->desired_host_w = req_w;
                                    st->desired_host_h = req_h;
                                    st->res_sync_retried = true;
                                    net_engine.SendResolutionRequest(static_cast<uint8_t>(st->stream_id), req_w, req_h);
                                    if (!st->is_fullscreen && st->window) {
                                        int work_w = GetSystemMetrics(SM_CXSCREEN);
                                        int work_h = GetSystemMetrics(SM_CYSCREEN);
                                        RECT work_rc = { 0, 0, work_w, work_h };
                                        HWND win_hwnd = static_cast<HWND>(SDL_GetPointerProperty(
                                            SDL_GetWindowProperties(st->window),
                                            SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
                                        if (win_hwnd) {
                                            HMONITOR hm = MonitorFromWindow(win_hwnd, MONITOR_DEFAULTTONEAREST);
                                            MONITORINFO mi = { sizeof(mi) };
                                            if (hm && GetMonitorInfoA(hm, &mi)) {
                                                work_rc = mi.rcWork;
                                                work_w = static_cast<int>(work_rc.right - work_rc.left);
                                                work_h = static_cast<int>(work_rc.bottom - work_rc.top);
                                            }
                                        }
                                        int new_w = cur_h;
                                        int new_h = cur_w;
                                        omni::common::ComputeRotatedWindowSize(cur_w, cur_h, work_w, work_h, new_w, new_h);
                                        SDL_SetWindowSize(st->window, new_w, new_h);
                                        int wx = 0, wy = 0;
                                        SDL_GetWindowPosition(st->window, &wx, &wy);
                                        int max_x = static_cast<int>(work_rc.right) - new_w;
                                        int max_y = static_cast<int>(work_rc.bottom) - new_h;
                                        int clamped_x = std::clamp(wx, static_cast<int>(work_rc.left), std::max(static_cast<int>(work_rc.left), max_x));
                                        int clamped_y = std::clamp(wy, static_cast<int>(work_rc.top), std::max(static_cast<int>(work_rc.top), max_y));
                                        SDL_SetWindowPosition(st->window, clamped_x, clamped_y);
                                        st->saved_w = new_w;
                                        st->saved_h = new_h;
                                        st->last_known_w = new_w;
                                        st->last_known_h = new_h;
                                        st->resize_log_pending = false;
                                    }
                                    std::printf("[Client] Stream %d Rotate Display: requested %ux%u -> %ux%u\n",
                                                stream_idx, cur_fw, cur_fh, req_w, req_h);
                                    OMNI_LOG_ACT("DisplayRotateRequest: stream=%d from=%ux%u to=%ux%u fullscreen=%d",
                                                  stream_idx, cur_fw, cur_fh, req_w, req_h, st->is_fullscreen ? 1 : 0);
                                    st->ui_dirty = true;
                                } else if (hit == Act::Stats) {
                                    show_fps_hud = !show_fps_hud;
                                    OMNI_LOG_ACT("StatsHud: %s (trigger=toolbar stream=%d)", show_fps_hud ? "ON" : "OFF", stream_idx);
                                    for (auto& s : streams) s->ui_dirty = true;
                                } else if (hit == Act::Options) {
                                    st->options_menu_open = !st->options_menu_open;
                                    st->ui_dirty = true;
                                } else if (hit == Act::InputLock) {
                                    st->input_locked = !st->input_locked;
                                    std::printf("[Client] Stream %d Input Locked: %s\n",
                                                stream_idx, st->input_locked ? "YES (LOCKED)" : "NO (ACTIVE)");
                                    OMNI_LOG_ACT("InputLock: stream=%d state=%s (trigger=toolbar)",
                                                  stream_idx, st->input_locked ? "LOCKED" : "ACTIVE");
                                    st->ui_dirty = true;
                                } else if (hit == Act::Disconnect) {
                                    std::printf("[Client] Disconnecting from Host %s...\n", host_ip.c_str());
                                    OMNI_LOG_ACT("SessionDisconnect: reason=toolbar_button host=%s", host_ip.c_str());
                                    net_engine.SendDisconnect();
                                    disconnect_to_launcher = true;
                                    running = false;
                                }
                            }
                            break; // Do not forward expanded toolbar clicks to remote Host
                        }

                        if (st->options_menu_open) {
                            st->options_menu_open = false;
                            st->hovered_option = omni::common::SessionOptionId::None;
                            st->ui_dirty = true;
                        }
                        if (!st->input_locked) {
                            int target_stream = stream_idx;
                            float target_x = ev.button.x;
                            float target_y = ev.button.y;
                            int target_w = cur_w;
                            int target_h = cur_h;
                            bool out_of_src = (ev.button.x < 0.0f || ev.button.x >= static_cast<float>(cur_w) ||
                                               ev.button.y < 0.0f || ev.button.y >= static_cast<float>(cur_h));
                            if ((!down || out_of_src) && out_of_src && streams.size() > 1) {
                                auto resolved = omni::common::ResolveClientMouseTarget(
                                    stream_idx, ev.button.x, ev.button.y, true, build_stream_window_rects());
                                target_stream = resolved.stream_id;
                                target_x = resolved.local_x;
                                target_y = resolved.local_y;
                                target_w = resolved.win_w;
                                target_h = resolved.win_h;
                            }
                            if (!down) {
                                last_drag_reroute_pair = -1;
                            }
                            if (target_stream >= 0 && static_cast<size_t>(target_stream) < streams.size() &&
                                !streams[target_stream]->input_locked) {
                                ClientInputPacket pkt = {};
                                pkt.msg_type = INPUT_MSG_MOUSE_BUTTON;
                                pkt.stream_id = static_cast<uint8_t>(target_stream);
                                pkt.button_or_state = static_cast<uint8_t>((down ? 0x80 : 0x00) | (ev.button.button & 0x7F));
                                pkt.client_time_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());
                                encode_abs_mouse_pkt(pkt, target_x, target_y, target_w, target_h);
                                net_engine.SendInputPacket(pkt);
                            }
                        }
                        break;
                    }

                    case SDL_EVENT_MOUSE_WHEEL: {
                        flush_pending_mouse_move();
                        int s_idx = find_stream_by_window_id(ev.wheel.windowID);
                        if (s_idx < 0) break;
                        if (!streams[s_idx]->input_locked) {
                            ClientInputPacket pkt = {};
                            pkt.msg_type = INPUT_MSG_MOUSE_WHEEL;
                            pkt.stream_id = static_cast<uint8_t>(s_idx);
                            pkt.wheel_delta = static_cast<int16_t>(ev.wheel.y * 120.0f);
                            pkt.client_time_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());
                            net_engine.SendInputPacket(pkt);
                        }
                        break;
                    }

                    default:
                        break;
                    }
                    in_sdl_poll_event.store(true, std::memory_order_release);
                }
                in_sdl_poll_event.store(false, std::memory_order_release);
                flush_pending_mouse_move();
            };

            int64_t pump_t0 = QpcClock::NowMicroseconds();
            pump_sdl_events();
            prev_pump_us = QpcClock::NowMicroseconds() - pump_t0;
            if (!running) break;

            // Update network bitrate & ping host (fast 50ms cadence during initial connect calibration, then 500ms)
            auto now_tp = std::chrono::steady_clock::now();
            if (!logged_clock_sync && net_engine.HasClockOffset()) {
                logged_clock_sync = true;
                OMNI_LOG_NET(LOG_LEVEL_INFO, "[ClockSync] Calibrated Host<->Client QPC offset=%lld us RTT=%.2f ms",
                              static_cast<long long>(net_engine.GetClockOffsetUs()),
                              net_engine.GetRttMs());
            }
            auto ping_elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now_tp - last_ping_time).count();
            int64_t ping_interval_ms = (!net_engine.HasClockOffset() ||
                std::chrono::duration_cast<std::chrono::milliseconds>(now_tp - start_time).count() < 1000) ? 50 : 500;
            if (ping_elapsed_ms >= ping_interval_ms) {
                net_engine.SendPing();
                last_ping_time = now_tp;
            }
            auto br_elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now_tp - last_bitrate_time).count();
            if (br_elapsed_ms >= 500) {
                uint64_t cur_bytes = net_engine.GetBytesReceived();
                uint64_t delta_bytes = (cur_bytes >= last_bytes_received) ? (cur_bytes - last_bytes_received) : 0;
                measured_bitrate_mbps = (static_cast<double>(delta_bytes) * 8.0) / (static_cast<double>(br_elapsed_ms) * 1000.0);
                last_bytes_received = cur_bytes;
                for (size_t i = 0; i < streams.size(); ++i) {
                    auto* st = streams[i].get();
                    uint64_t s_cur = net_engine.GetStreamBytesReceived(static_cast<uint8_t>(st->stream_id));
                    uint64_t s_delta = (s_cur >= st->last_stream_rx_bytes) ? (s_cur - st->last_stream_rx_bytes) : 0;
                    st->measured_stream_mbps = (static_cast<double>(s_delta) * 8.0) / (static_cast<double>(br_elapsed_ms) * 1000.0);
                    st->last_stream_rx_bytes = s_cur;
                }
                last_bitrate_time = now_tp;
            }

            // Periodically log CPU, RAM, GPU, and network utilization
            auto perf_elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now_tp - last_perf_log).count();
            int64_t perf_interval_ms = logged_first_perf ? 5000 : 3000;
            if (perf_elapsed_ms >= perf_interval_ms) {
                uint64_t cur_bytes = net_engine.GetBytesReceived();
                uint64_t cur_pkts = net_engine.GetPacketsReceived();
                uint64_t delta_bytes = (cur_bytes >= last_perf_bytes) ? (cur_bytes - last_perf_bytes) : 0;
                uint64_t delta_pkts = (cur_pkts >= last_perf_pkts) ? (cur_pkts - last_perf_pkts) : 0;
                double secs = static_cast<double>(perf_elapsed_ms) / 1000.0;
                double omni_rx_mbps = (secs > 0.0) ? ((static_cast<double>(delta_bytes) * 8.0) / (secs * 1000000.0)) : 0.0;
                double omni_pps = (secs > 0.0) ? (static_cast<double>(delta_pkts) / secs) : 0.0;

                auto snap = perf_sampler.SampleAsyncCached();
                std::string sys_summary = omni::common::SystemMetricsSampler::FormatSummary(snap);
                OMNI_LOG_SYS(LOG_LEVEL_INFO,
                              "[Resource] %s | OmniRx=%.2f Mbps (%.0f pps, FEC=%llu, IdrReq=%llu, GapReset=%llu, StaleDrop=%llu) | LoopStalls25ms=%llu MaxLoop=%.1fms ModalRen=%llu",
                              sys_summary.c_str(), omni_rx_mbps, omni_pps,
                              static_cast<unsigned long long>(net_engine.GetFecRecoveredCount()),
                              static_cast<unsigned long long>(net_engine.GetIdrRequestsSent()),
                              static_cast<unsigned long long>(net_engine.GetFrameGapResets()),
                              static_cast<unsigned long long>(net_engine.GetStalePacketDrops()),
                              static_cast<unsigned long long>(main_loop_stalls_25ms),
                              max_loop_stall_ms,
                              static_cast<unsigned long long>(modal_watch_presents.load(std::memory_order_relaxed)));
                main_loop_stalls_25ms = 0;
                max_loop_stall_ms = 0.0;

                for (size_t i = 0; i < streams.size(); ++i) {
                    auto* s = streams[i].get();
                    auto dstats = decoders[i]->ConsumePerfStats();
                    uint64_t net_missed = net_engine.ConsumeStreamMissedFrames(static_cast<uint8_t>(i));
                    s->total_network_dropped += net_missed;
                    auto pace = s->pacing_tracker.ConsumeWindow(
                        s->perf_ren_frames, dstats.dropped_queue, s->perf_overwritten_frames, net_missed);
                    s->total_decode_dropped += dstats.dropped_queue;
                    s->total_overwritten_dropped += s->perf_overwritten_frames;

                    double ren_fps = (secs > 0.0) ? (static_cast<double>(s->perf_ren_frames) / secs) : 0.0;
                    double ren_avg_ms = (s->perf_ren_frames > 0)
                        ? (static_cast<double>(s->perf_ren_us) / (static_cast<double>(s->perf_ren_frames) * 1000.0))
                        : 0.0;
                    double dec_fps = (secs > 0.0) ? (static_cast<double>(dstats.frames_decoded) / secs) : 0.0;
                    double audio_lat_ms = peripherals.GetEstimatedAudioLatencyMs();
                    OMNI_LOG_PERF(LOG_LEVEL_INFO,
                                   "[Stream %zu | %ux%u] RenFps=%.1f RenAvgMs=%.2f RenOverwritten=%llu | DecFps=%.1f DecAvgMs=%.2f DecQ=%zu DecDrop=%llu | Drop=%llu DropPct=%.2f%% P50=%.2fms P95=%.2fms P99=%.2fms Jitter=%.2fms Jank25ms=%llu Freeze50ms=%llu Smoothness=%.1f%% VideoLat=%.2fms AudioLat=%.1fms | Mode=%s (%s @ %s)",
                                   i, s->frame_width, s->frame_height,
                                   ren_fps, ren_avg_ms, static_cast<unsigned long long>(s->perf_overwritten_frames),
                                   dec_fps, dstats.avg_decode_ms, dstats.queue_depth,
                                   static_cast<unsigned long long>(dstats.dropped_queue),
                                   static_cast<unsigned long long>(pace.total_dropped), pace.drop_pct,
                                   pace.p50_ms, pace.p95_ms, pace.p99_ms, pace.jitter_ms,
                                   static_cast<unsigned long long>(pace.jank_25ms),
                                   static_cast<unsigned long long>(pace.freeze_50ms),
                                   pace.smoothness_pct, s->current_latency_ms, audio_lat_ms,
                                   dstats.hardware_accelerated ? "HW_D3D11VA" : "SW_MFT",
                                   dstats.decoder_name.c_str(),
                                   dstats.adapter_name.c_str());
                    s->perf_ren_frames = 0;
                    s->perf_ren_us = 0;
                    s->perf_overwritten_frames = 0;
                }

                last_perf_bytes = cur_bytes;
                last_perf_pkts = cur_pkts;
                last_perf_log = now_tp;
                logged_first_perf = true;
            }

            // Debounced user-resize action logger so dragging edges logs crisp final dimensions
            for (auto& s : streams) {
                if (s->resize_log_pending &&
                    std::chrono::duration_cast<std::chrono::milliseconds>(now_tp - s->last_resize_event_tp).count() >= 250) {
                    bool is_1to1 = (static_cast<uint32_t>(s->last_known_w) == s->frame_width &&
                                    static_cast<uint32_t>(s->last_known_h) == s->frame_height);
                    OMNI_LOG_ACT("WindowResized: stream=%u from=%dx%d to=%dx%d video=%ux%u scaling=%s fullscreen=%s",
                                  s->stream_id, s->resize_start_w, s->resize_start_h,
                                  s->last_known_w, s->last_known_h,
                                  s->frame_width, s->frame_height,
                                  is_1to1 ? "Native_1to1" : "Smart_Sized",
                                  s->is_fullscreen ? "ON" : "OFF");
                    s->resize_log_pending = false;
                }
            }

            // Poll & transmit peripheral streams (Gamepad state, 10ms Mic PCM audio, Webcam frames)
            int64_t periph_t0 = QpcClock::NowMicroseconds();
            peripherals.PollAndTransmit();
            prev_periph_us = QpcClock::NowMicroseconds() - periph_t0;

            // Clear wakeup flag BEFORE inspecting queues so frames arriving mid-loop never lose a wakeup
            any_new_frame_ready.store(0, std::memory_order_release);

            // Sync Host layout-settling state onto all stream windows BEFORE rendering any frames
            // so the connecting laser animation stays up seamlessly until taskbars & apps finish arranging.
            {
                bool cur_layout_settling = host_layout_settling_flag.load(std::memory_order_acquire);
                std::string cur_layout_status;
                if (cur_layout_settling) {
                    std::lock_guard<std::mutex> lock(notice_mutex);
                    cur_layout_status = host_layout_status_text;
                }
                for (auto& s : streams) {
                    if (s->host_layout_settling != cur_layout_settling) {
                        s->host_layout_settling = cur_layout_settling;
                        s->ui_dirty = true;
                    }
                    if (cur_layout_settling && s->host_layout_status != cur_layout_status) {
                        s->host_layout_status = cur_layout_status;
                        s->ui_dirty = true;
                    }
                }
            }

            // Render any newly decoded NV12 frames across all monitor windows
            int64_t pres_t0 = QpcClock::NowMicroseconds();
            bool rendered_any = false;
            for (auto& s : streams) {
                bool got_frame = present_decoded_frame(s.get());
                if (got_frame) {
                    rendered_any = true;
                    if (s->rendered_count == 1 ||
                        s->frame_width != s->last_title_fw ||
                        s->frame_height != s->last_title_fh) {
                        UpdateStreamWindowTitle(s.get(), host_node_name, streams.size());
                    }

                    if (s->rendered_count <= 5 || s->rendered_count % 300 == 0) {
                        std::printf("[Client Window %u | %ux%u] Frame #%05llu | FPS: %5.1f | Latency: %5.2f ms | Bitrate: %5.2f Mbps\n",
                                    s->stream_id,
                                    s->frame_width,
                                    s->frame_height,
                                    static_cast<unsigned long long>(s->rendered_count),
                                    s->current_fps,
                                    s->current_latency_ms,
                                    s->current_bitrate_mbps);
                        OMNI_LOG_DEC(LOG_LEVEL_INFO, "[Stream %u | %ux%u] Frame #%llu | FPS: %.1f | Latency: %.2f ms | Throughput: %.2f Mbps | FEC: %llu",
                                      s->stream_id, s->frame_width, s->frame_height,
                                      static_cast<unsigned long long>(s->rendered_count),
                                      s->current_fps, s->current_latency_ms, s->current_bitrate_mbps,
                                      static_cast<unsigned long long>(s->fec_recovered));
                    }
                } else if (s->ui_dirty) {
                    auto ui_now = std::chrono::steady_clock::now();
                    s->session_uptime_sec = std::chrono::duration_cast<std::chrono::seconds>(ui_now - start_time).count();
                    s->current_audio_latency_ms = peripherals.GetEstimatedAudioLatencyMs();
                    RenderStreamWindow(s.get(), host_display_label, show_fps_hud, session_palette, host_node_name, client_node_name);
                    s->last_present_time = std::chrono::steady_clock::now();
                    if (streams.size() > 1) {
                        pump_sdl_events();
                        if (!running) break;
                    }
                    continue;
                }

                // Drain & transmit input between multi-monitor presents so one stream never stalls mouse drags
                if (got_frame && streams.size() > 1) {
                    pump_sdl_events();
                    if (!running) break;
                }
            }

            auto now = std::chrono::steady_clock::now();
            // Drive smooth ~60 FPS laser/pulse connecting animation while connecting or Host layout settles;
            // keep already-streaming idle windows on a lightweight 250ms UI redraw budget.
            bool any_connecting = false;
            for (const auto& s : streams) {
                if (IsStreamInConnectingStage(s.get(), now)) { any_connecting = true; break; }
            }
            int64_t ui_redraw_ms = any_connecting ? 16 : 250;
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_ui_redraw).count() >= ui_redraw_ms) {
                last_ui_redraw = now;
                for (auto& s : streams) {
                    auto fps_idle_dt = std::chrono::duration_cast<std::chrono::milliseconds>(now - s->last_fps_tick).count();
                    if (fps_idle_dt >= 500) {
                        s->current_fps = (static_cast<double>(s->fps_frame_counter) * 1000.0) / static_cast<double>(fps_idle_dt);
                        s->fps_frame_counter = 0;
                        s->last_fps_tick = now;
                    }
                    uint64_t live_net_missed = net_engine.ConsumeStreamMissedFrames(static_cast<uint8_t>(s->stream_id));
                    if (live_net_missed > 0) {
                        s->total_network_dropped += live_net_missed;
                    }
                    bool conn_active = IsStreamInConnectingStage(s.get(), now);
                    int64_t per_stream_ms = conn_active ? 16 : 250;
                    if ((s->toolbar_open || conn_active || show_fps_hud || s->ui_dirty) &&
                        (s->ui_dirty || std::chrono::duration_cast<std::chrono::milliseconds>(now - s->last_present_time).count() >= per_stream_ms)) {
                        s->current_bitrate_mbps = (s->stream_id < 4) ? s->measured_stream_mbps : measured_bitrate_mbps;
                        s->current_audio_latency_ms = peripherals.GetEstimatedAudioLatencyMs();
                        s->session_uptime_sec = std::chrono::duration_cast<std::chrono::seconds>(now - start_time).count();
                        s->fec_recovered = net_engine.GetFecRecoveredCount();
                        RenderStreamWindow(s.get(), host_display_label, show_fps_hud, session_palette, host_node_name, client_node_name);
                        s->last_present_time = now;
                    }
                }
            }

            // Periodically send CLIENT_HELLO keepalive every 1s
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_hello_time).count() >= 1000) {
                net_engine.SendControlMessage(INPUT_MSG_CLIENT_HELLO, static_cast<uint8_t>(num_windows));
                last_hello_time = now;
                if (!streams.empty() && streams[0]->rendered_count == 0) {
                    for (size_t i = 0; i < streams.size(); ++i) {
                        std::string wait_title = omni::common::FormatStreamWindowTitle(
                            host_node_name, static_cast<uint32_t>(i), streams.size(),
                            OMNI_RD_VERSION_STR, 0, 0, 0, 0, true);
                        SDL_SetWindowTitle(streams[i]->window, wait_title.c_str());
                        streams[i]->last_title_fw = 0;
                    }
                }
            }

            if (duration_seconds > 0 &&
                std::chrono::duration_cast<std::chrono::seconds>(now - start_time).count() >= duration_seconds) {
                running = false;
                disconnect_to_launcher = false;
            }

            if (!rendered_any) {
                prev_present_us = QpcClock::NowMicroseconds() - pres_t0;
                int64_t wait_t0 = QpcClock::NowMicroseconds();
                if (!any_new_frame_ready.load(std::memory_order_acquire)) {
                    if (frame_ready_event) {
                        MsgWaitForMultipleObjectsEx(1, &frame_ready_event, 2, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
                    } else {
                        uint8_t zero = 0;
                        WaitOnAddress(&any_new_frame_ready, &zero, sizeof(zero), 1);
                    }
                }
                prev_wait_us = QpcClock::NowMicroseconds() - wait_t0;
            } else {
                prev_present_us = QpcClock::NowMicroseconds() - pres_t0;
            }
        }

        SDL_RemoveEventWatch(modal_event_watch, &modal_watch_state);
        if (frame_ready_event) {
            CloseHandle(frame_ready_event);
            frame_ready_event = nullptr;
        }
        clip_worker_running.store(false, std::memory_order_release);
        clip_cv.notify_all();
        if (clip_worker_thread.joinable()) {
            clip_worker_thread.join();
        }
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
        tcp_res_client.Stop();
        peripherals.Shutdown();
        net_engine.Shutdown();

        std::printf("\n====================================================================\n");
        std::printf("[Summary] Client Session Ended (Uptime=%s):\n",
                    omni::common::FormatDurationHhMmSs(
                        std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now() - start_time).count()).c_str());
        for (size_t i = 0; i < streams.size(); ++i) {
            auto dstats = decoders[i]->ConsumePerfStats();
            streams[i]->total_network_dropped += net_engine.ConsumeStreamMissedFrames(static_cast<uint8_t>(i));
            streams[i]->total_decode_dropped += dstats.dropped_queue;
            streams[i]->total_overwritten_dropped += streams[i]->perf_overwritten_frames;
            uint64_t dec_cnt = decoders[i]->GetDecodedFrames();
            uint64_t ren_cnt = streams[i]->rendered_count;
            auto sess_pace = streams[i]->pacing_tracker.GetSessionSummary(
                ren_cnt, streams[i]->total_decode_dropped, streams[i]->total_overwritten_dropped,
                streams[i]->total_network_dropped);
            double avg_vid_lat = (streams[i]->cumulative_latency_samples > 0)
                ? (streams[i]->cumulative_latency_ms / static_cast<double>(streams[i]->cumulative_latency_samples))
                : 0.0;
            double aud_lat = peripherals.GetEstimatedAudioLatencyMs();
            std::printf("  -> Window %zu: Decoded=%llu Rendered=%llu Dropped=%llu (%.2f%%) | P50=%.2fms P95=%.2fms P99=%.2fms Jitter=%.2fms Jank25ms=%llu Smooth=%.1f%% | AvgLat=%.2fms AudioLat=%.1fms\n",
                        i,
                        static_cast<unsigned long long>(dec_cnt),
                        static_cast<unsigned long long>(ren_cnt),
                        static_cast<unsigned long long>(sess_pace.total_dropped),
                        sess_pace.drop_pct,
                        sess_pace.p50_ms, sess_pace.p95_ms, sess_pace.p99_ms,
                        sess_pace.jitter_ms,
                        static_cast<unsigned long long>(sess_pace.jank_25ms),
                        sess_pace.smoothness_pct,
                        avg_vid_lat,
                        aud_lat);
            OMNI_LOG_DEC(LOG_LEVEL_INFO,
                          "[Summary] Stream %zu: Decoded=%llu | Rendered=%llu | Dropped=%llu | DropPct=%.2f%% | P50=%.2fms | P95=%.2fms | P99=%.2fms | Jitter=%.2fms | Jank25ms=%llu | Freeze50ms=%llu | Smoothness=%.1f%% | AvgLatency=%.2fms | AudioLatency=%.1fms | Mode=%s",
                          i, static_cast<unsigned long long>(dec_cnt), static_cast<unsigned long long>(ren_cnt),
                          static_cast<unsigned long long>(sess_pace.total_dropped), sess_pace.drop_pct,
                          sess_pace.p50_ms, sess_pace.p95_ms, sess_pace.p99_ms, sess_pace.jitter_ms,
                          static_cast<unsigned long long>(sess_pace.jank_25ms),
                          static_cast<unsigned long long>(sess_pace.freeze_50ms),
                          sess_pace.smoothness_pct, avg_vid_lat, aud_lat,
                          decoders[i]->IsHardwareAccelerated() ? "HW_D3D11VA" : "SW_MFT");
            if (streams[i]->nv12_texture) SDL_DestroyTexture(streams[i]->nv12_texture);
            if (streams[i]->renderer) SDL_DestroyRenderer(streams[i]->renderer);
            if (streams[i]->window) SDL_DestroyWindow(streams[i]->window);
        }
        std::printf("  -> FEC Parity Recoveries: %llu frame(s)\n",
                    static_cast<unsigned long long>(net_engine.GetFecRecoveredCount()));
        std::printf("  -> Peripherals: Gamepad=%llu pkts | Mic Sent=%llu pkts | Host Audio=%llu pkts | Webcam=%llu frames\n",
                    static_cast<unsigned long long>(peripherals.GetGamepadPacketsSent()),
                    static_cast<unsigned long long>(peripherals.GetMicPacketsSent()),
                    static_cast<unsigned long long>(peripherals.GetHostAudioPacketsReceived()),
                    static_cast<unsigned long long>(peripherals.GetWebcamFramesSent()));
        std::printf("====================================================================\n");

        FlushHeldRemoteKeysFromHook();
        if (g_winkey_ctx.hook) {
            UnhookWindowsHookEx(g_winkey_ctx.hook);
            g_winkey_ctx.hook = nullptr;
        }
        {
            std::lock_guard<std::mutex> lk(g_winkey_ctx.mtx);
            g_winkey_ctx.net = nullptr;
            g_winkey_ctx.stream_hwnds.clear();
            g_winkey_ctx.stream_is_fullscreen.clear();
            g_winkey_ctx.stream_input_locked.clear();
            g_winkey_ctx.remote_keys_down.fill(false);
        }
        if (is_interactive_gui && tray_coord.OwnsTray() && disconnect_to_launcher && show_launcher_gui) {
            app_tray.EnsureCreated(false, "Omni Remote Desktop");
        }
        tcp_res_client.Stop();
        peripherals.Shutdown();

        if (remote_disconnect_triggered.load(std::memory_order_acquire)) {
            if (remote_disconnect_rejected.load(std::memory_order_acquire)) {
                std::string ppath = omni::common::GetDefaultClientProfilesPath();
                auto store = omni::common::LoadClientProfilesFromPath(ppath);
                bool dirty = false;
                for (auto& h : store.hosts) {
                    if ((!saved_host_id.empty() && _stricmp(h.id.c_str(), saved_host_id.c_str()) == 0) ||
                        h.host_ip == host_ip) {
                        if (!h.encrypted_trust_token_hex.empty()) {
                            h.encrypted_trust_token_hex.clear();
                            dirty = true;
                        }
                    }
                }
                if (dirty) omni::common::SaveClientProfilesToPath(store, ppath);
            }
            std::string notice_copy;
            {
                std::lock_guard<std::mutex> lock(notice_mutex);
                notice_copy = remote_disconnect_notice;
            }
            if (notice_copy.empty()) {
                notice_copy = "Another user logged in to the Host session. Your remote session was disconnected.";
            }
            OMNI_LOG_NET(LOG_LEVEL_WARN, "Session ended by Host notice: %s", notice_copy.c_str());
            if (show_launcher_gui) {
                MessageBoxA(nullptr, notice_copy.c_str(), "Omni RD - Session Disconnected", MB_ICONWARNING | MB_OK);
            } else {
                std::printf("[Client] %s\n", notice_copy.c_str());
            }
        }

        if (!disconnect_to_launcher || !show_launcher_gui) {
            break;
        }
    }

    SDL_Quit();
    timeEndPeriod(1);
    return 0;
}
