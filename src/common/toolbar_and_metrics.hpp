#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

namespace omni::common {

struct ToolbarRect {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;

    bool Contains(float px, float py, float pad_x = 0.0f, float pad_bottom = 0.0f) const {
        return (px >= x - pad_x && px <= x + w + pad_x &&
                py >= y && py <= y + h + pad_bottom);
    }
};

enum class SessionToolbarAction {
    None = 0,
    DragGrip,
    Fullscreen,
    Border,
    Rotate,
    Stats,
    Options,
    InputLock,
    Disconnect
};

enum class SessionOptionId {
    None = -1,
    Gamepad = 0,
    Webcam = 1,
    Clipboard = 2,
    Printers = 3,
    MicPassthrough = 4,
    RemoteAudio = 5
};

struct SessionToolbarButtonSpec {
    SessionToolbarAction action = SessionToolbarAction::None;
    ToolbarRect rect{};
    const char* label = "";
    float text_x = 0.0f;
    float text_y = 0.0f;
    bool active = false;
    bool danger = false;
};

struct SessionToolbarLayout {
    static constexpr float kFontCharW = 8.0f;
    static constexpr float kFontCharH = 8.0f;
    static constexpr float kBarHeight = 32.0f;
    static constexpr float kButtonHeight = 24.0f;
    static constexpr float kButtonY = 4.0f;
    static constexpr float kPillWidth = 136.0f;
    static constexpr float kPillHeight = 5.0f;
    static constexpr float kPillTriggerHeight = 6.0f;

    ToolbarRect bar_rect{};
    ToolbarRect pill_rect{};
    ToolbarRect grip_rect{};
    float grip_text_x = 0.0f;
    float grip_text_y = 0.0f;
    const char* grip_label = ":: DRAG WINDOW ::";
    SessionToolbarButtonSpec buttons[7]{};
    int button_count = 7;
};

struct SessionOptionItemSpec {
    SessionOptionId id = SessionOptionId::None;
    ToolbarRect rect{};
    ToolbarRect check_rect{};
    const char* label = "";
    float text_x = 0.0f;
    float text_y = 0.0f;
    float state_x = 0.0f;
    bool enabled = false;
};

struct SessionOptionsMenuLayout {
    static constexpr int kItemCount = 6;
    static constexpr float kMenuWidth = 224.0f;
    static constexpr float kRowHeight = 26.0f;
    static constexpr float kPadY = 4.0f;

    ToolbarRect trigger_rect{};
    ToolbarRect menu_rect{};
    SessionOptionItemSpec items[kItemCount]{};
};

inline float CenteredTextX(const ToolbarRect& r, const char* label) {
    float text_w = static_cast<float>(std::strlen(label)) * SessionToolbarLayout::kFontCharW;
    return r.x + (r.w - text_w) * 0.5f;
}

inline float CenteredTextY(const ToolbarRect& r) {
    return r.y + (r.h - SessionToolbarLayout::kFontCharH) * 0.5f;
}

// Single source of truth for top session bar geometry, hit-testing, and label margins.
// Widths include >=10 px padding on both sides of 8px/char SDL debug text so labels never clip.
inline SessionToolbarLayout ComputeSessionToolbarLayout(
    int win_w,
    bool is_fullscreen,
    bool show_fps_hud,
    bool input_locked,
    bool options_open = false,
    bool is_portrait = false) {
    SessionToolbarLayout lay;

    constexpr float kFullOuterPad = 6.0f;
    constexpr float kFullGap = 6.0f;
    constexpr float kFullGripW = 156.0f;      // ":: DRAG WINDOW ::" (17*8 = 136px + 20px)
    constexpr float kFullFullscreenW = 104.0f;// "FULLSCREEN" / "EXIT FULL" (80px + 24px)
    constexpr float kFullBorderW = 120.0f;    // "BORDER (F11)" (12*8 = 96px + 24px)
    constexpr float kFullRotateW = 84.0f;     // "ROTATE" (6*8 = 48px + 36px)
    constexpr float kFullStatsW = 104.0f;     // "STATS (F7)" (10*8 = 80px + 24px)
    constexpr float kFullOptionsW = 104.0f;   // "OPTIONS v" (9*8 = 72px + 32px)
    constexpr float kFullInputW = 128.0f;     // "INPUT: ACTIVE"/"INPUT: LOCKED" (13*8 = 104px + 24px)
    constexpr float kFullDisconnectW = 108.0f;// "DISCONNECT" (10*8 = 80px + 28px)

    constexpr float kFullTotalBarW =
        kFullOuterPad + kFullGripW + kFullGap +
        kFullFullscreenW + kFullGap +
        kFullBorderW + kFullGap +
        kFullRotateW + kFullGap +
        kFullStatsW + kFullGap +
        kFullOptionsW + kFullGap +
        kFullInputW + kFullGap +
        kFullDisconnectW + kFullOuterPad;

    float fw = static_cast<float>((win_w > 0) ? win_w : 1280);
    const bool compact = (fw < kFullTotalBarW + 2.0f);

    const float outer_pad = compact ? 4.0f : kFullOuterPad;
    const float gap       = compact ? 4.0f : kFullGap;
    const float grip_w    = compact ? 56.0f : kFullGripW;
    const float full_w    = compact ? 56.0f : kFullFullscreenW;
    const float border_w  = compact ? 68.0f : kFullBorderW;
    const float rotate_w  = compact ? 68.0f : kFullRotateW;
    const float stats_w   = compact ? 60.0f : kFullStatsW;
    const float options_w = compact ? 64.0f : kFullOptionsW;
    const float input_w   = compact ? 68.0f : kFullInputW;
    const float disc_w    = compact ? 56.0f : kFullDisconnectW;

    const float total_bar_w =
        outer_pad + grip_w + gap +
        full_w + gap +
        border_w + gap +
        rotate_w + gap +
        stats_w + gap +
        options_w + gap +
        input_w + gap +
        disc_w + outer_pad;

    float bar_x = std::max(0.0f, (fw - total_bar_w) * 0.5f);

    lay.bar_rect = { bar_x, 0.0f, total_bar_w, SessionToolbarLayout::kBarHeight };
    lay.pill_rect = {
        std::max(0.0f, (fw - SessionToolbarLayout::kPillWidth) * 0.5f),
        0.0f,
        SessionToolbarLayout::kPillWidth,
        SessionToolbarLayout::kPillHeight
    };

    lay.grip_label = compact ? "DRAG" : ":: DRAG WINDOW ::";
    float cx = bar_x + outer_pad;
    lay.grip_rect = { cx, SessionToolbarLayout::kButtonY, grip_w, SessionToolbarLayout::kButtonHeight };
    lay.grip_text_x = CenteredTextX(lay.grip_rect, lay.grip_label);
    lay.grip_text_y = CenteredTextY(lay.grip_rect);
    cx += grip_w + gap;

    auto make_btn = [&](int idx, SessionToolbarAction act, float w, const char* lbl, bool active, bool danger) {
        ToolbarRect r{ cx, SessionToolbarLayout::kButtonY, w, SessionToolbarLayout::kButtonHeight };
        lay.buttons[idx] = {
            act,
            r,
            lbl,
            CenteredTextX(r, lbl),
            CenteredTextY(r),
            active,
            danger
        };
        cx += w + gap;
    };

    make_btn(0, SessionToolbarAction::Fullscreen, full_w,
             compact ? (is_fullscreen ? "EXIT" : "FULL") : (is_fullscreen ? "EXIT FULL" : "FULLSCREEN"),
             is_fullscreen, false);
    make_btn(1, SessionToolbarAction::Border, border_w,
             compact ? "BORDER" : "BORDER (F11)", false, false);
    make_btn(2, SessionToolbarAction::Rotate, rotate_w,
             "ROTATE", is_portrait, false);
    make_btn(3, SessionToolbarAction::Stats, stats_w,
             compact ? "STATS" : "STATS (F7)", show_fps_hud, false);
    make_btn(4, SessionToolbarAction::Options, options_w,
             compact ? "OPT v" : "OPTIONS v", options_open, false);
    make_btn(5, SessionToolbarAction::InputLock, input_w,
             compact ? (input_locked ? "LOCKED" : "IN:ON") : (input_locked ? "INPUT: LOCKED" : "INPUT: ACTIVE"),
             !input_locked, input_locked);
    make_btn(6, SessionToolbarAction::Disconnect, disc_w,
             compact ? "END" : "DISCONNECT", false, true);

    return lay;
}

inline SessionOptionsMenuLayout ComputeSessionOptionsMenuLayout(
    const SessionToolbarLayout& tb_lay,
    bool gamepad_enabled,
    bool webcam_enabled,
    bool clipboard_enabled,
    bool printers_enabled,
    bool mic_enabled,
    bool audio_enabled) {
    SessionOptionsMenuLayout out;
    ToolbarRect trigger = tb_lay.buttons[4].rect;
    for (int i = 0; i < tb_lay.button_count; ++i) {
        if (tb_lay.buttons[i].action == SessionToolbarAction::Options) {
            trigger = tb_lay.buttons[i].rect;
            break;
        }
    }
    out.trigger_rect = trigger;
    float menu_h = SessionOptionsMenuLayout::kPadY * 2.0f +
                   static_cast<float>(SessionOptionsMenuLayout::kItemCount) * SessionOptionsMenuLayout::kRowHeight;
    float max_right = tb_lay.bar_rect.x + tb_lay.bar_rect.w;
    float max_menu_x = std::max(4.0f, max_right - SessionOptionsMenuLayout::kMenuWidth);
    float menu_x = std::clamp(trigger.x, 4.0f, max_menu_x);
    out.menu_rect = { menu_x, SessionToolbarLayout::kBarHeight, SessionOptionsMenuLayout::kMenuWidth, menu_h };

    struct ItemDef {
        SessionOptionId id;
        const char* label;
        bool enabled;
    };
    const ItemDef defs[SessionOptionsMenuLayout::kItemCount] = {
        { SessionOptionId::Gamepad,        "Gamepad",         gamepad_enabled },
        { SessionOptionId::Webcam,         "Webcam",          webcam_enabled },
        { SessionOptionId::Clipboard,      "Clipboard",       clipboard_enabled },
        { SessionOptionId::Printers,       "Printers",        printers_enabled },
        { SessionOptionId::MicPassthrough, "Mic Passthrough", mic_enabled },
        { SessionOptionId::RemoteAudio,    "Remote Audio",    audio_enabled },
    };

    for (int i = 0; i < SessionOptionsMenuLayout::kItemCount; ++i) {
        float ry = out.menu_rect.y + SessionOptionsMenuLayout::kPadY +
                   static_cast<float>(i) * SessionOptionsMenuLayout::kRowHeight;
        ToolbarRect rr{ out.menu_rect.x + 4.0f, ry, out.menu_rect.w - 8.0f, SessionOptionsMenuLayout::kRowHeight - 2.0f };
        ToolbarRect ck{ rr.x + 8.0f, rr.y + (rr.h - 12.0f) * 0.5f, 12.0f, 12.0f };
        out.items[i] = {
            defs[i].id,
            rr,
            ck,
            defs[i].label,
            ck.x + ck.w + 8.0f,
            CenteredTextY(rr),
            rr.x + rr.w - 30.0f,
            defs[i].enabled
        };
    }
    return out;
}

inline SessionOptionId HitTestSessionOptionsItem(
    const SessionOptionsMenuLayout& opt_lay,
    bool options_open,
    float px,
    float py) {
    if (!options_open) return SessionOptionId::None;
    for (int i = 0; i < SessionOptionsMenuLayout::kItemCount; ++i) {
        if (opt_lay.items[i].rect.Contains(px, py)) {
            return opt_lay.items[i].id;
        }
    }
    return SessionOptionId::None;
}

inline void UpdateToolbarAndOptionsOpenState(
    bool currently_toolbar_open,
    bool currently_options_open,
    bool relative_mouse_mode,
    int win_w,
    float mouse_x,
    float mouse_y,
    bool& out_toolbar_open,
    bool& out_options_open) {
    if (relative_mouse_mode) {
        out_toolbar_open = false;
        out_options_open = false;
        return;
    }
    auto lay = ComputeSessionToolbarLayout(win_w, false, false, false, currently_options_open);
    if (!currently_toolbar_open) {
        out_toolbar_open = lay.pill_rect.Contains(
            mouse_x, mouse_y, 0.0f,
            SessionToolbarLayout::kPillTriggerHeight - SessionToolbarLayout::kPillHeight);
        out_options_open = false;
        return;
    }

    auto opt_lay = ComputeSessionOptionsMenuLayout(lay, true, true, true, true, true, true);
    bool on_options_btn = opt_lay.trigger_rect.Contains(mouse_x, mouse_y, 2.0f, 8.0f);
    bool on_options_menu = currently_options_open && opt_lay.menu_rect.Contains(mouse_x, mouse_y, 4.0f, 4.0f);
    out_options_open = on_options_btn || on_options_menu;
    out_toolbar_open = lay.bar_rect.Contains(mouse_x, mouse_y, 4.0f, 6.0f) || out_options_open;
}

// Strict pill hover gate: only opens when cursor actually touches the small green top pill.
inline bool UpdateToolbarOpenState(
    bool currently_open,
    bool relative_mouse_mode,
    int win_w,
    float mouse_x,
    float mouse_y) {
    bool tb = false, opt = false;
    UpdateToolbarAndOptionsOpenState(currently_open, false, relative_mouse_mode, win_w, mouse_x, mouse_y, tb, opt);
    return tb;
}

inline SessionToolbarAction HitTestSessionToolbarButton(
    const SessionToolbarLayout& lay,
    bool toolbar_open,
    float px,
    float py) {
    if (!toolbar_open) return SessionToolbarAction::None;
    if (lay.grip_rect.Contains(px, py)) return SessionToolbarAction::DragGrip;
    for (int i = 0; i < lay.button_count; ++i) {
        if (lay.buttons[i].rect.Contains(px, py)) {
            return lay.buttons[i].action;
        }
    }
    return SessionToolbarAction::None;
}

inline void ComputeRotatedWindowSize(
    int cur_w,
    int cur_h,
    int work_w,
    int work_h,
    int& out_w,
    int& out_h) {
    int target_w = std::max(480, cur_h);
    int target_h = std::max(480, cur_w);
    if (work_w > 0 && work_h > 0 && (target_w > work_w || target_h > work_h)) {
        double sx = static_cast<double>(work_w) / static_cast<double>(target_w);
        double sy = static_cast<double>(work_h) / static_cast<double>(target_h);
        double sc = std::min(sx, sy);
        target_w = std::max(360, static_cast<int>(std::lround(static_cast<double>(target_w) * sc)));
        target_h = std::max(360, static_cast<int>(std::lround(static_cast<double>(target_h) * sc)));
    }
    out_w = target_w;
    out_h = target_h;
}

// Formats active connection window titles with the remote Hostname FIRST so Windows taskbar
// buttons immediately identify which computer each tab belongs to (even when truncated).
inline std::string FormatStreamWindowTitle(
    const std::string& host_name,
    uint32_t stream_id,
    size_t total_monitors,
    const char* version_str,
    uint32_t frame_w = 0,
    uint32_t frame_h = 0,
    int cur_w = 0,
    int cur_h = 0,
    bool connecting = false) {
    const std::string label = host_name.empty() ? "Host" : host_name;
    const char* ver = (version_str && version_str[0]) ? version_str : "4.0";
    char mon_tag[24] = {};
    if (total_monitors > 1) {
        std::snprintf(mon_tag, sizeof(mon_tag), " (M%u)", static_cast<unsigned>(stream_id + 1));
    }
    char buf[224] = {};
    if (connecting || frame_w == 0 || frame_h == 0) {
        std::snprintf(buf, sizeof(buf), "%s%s - Connecting... | Omni RD v%s",
                      label.c_str(), mon_tag, ver);
    } else {
        bool is_1to1 = (static_cast<uint32_t>(cur_w) == frame_w &&
                        static_cast<uint32_t>(cur_h) == frame_h);
        std::snprintf(buf, sizeof(buf), "%s%s - Omni RD v%s (%ux%u -> %s %dx%d)",
                      label.c_str(), mon_tag, ver,
                      frame_w, frame_h,
                      is_1to1 ? "Native 1:1" : "Smart-Sized",
                      cur_w, cur_h);
    }
    return std::string(buf);
}

inline std::string FormatDurationHhMmSs(int64_t total_seconds) {
    if (total_seconds < 0) total_seconds = 0;
    int64_t hours = total_seconds / 3600;
    int64_t mins = (total_seconds % 3600) / 60;
    int64_t secs = total_seconds % 60;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02lld:%02lld:%02lld",
                  static_cast<long long>(hours),
                  static_cast<long long>(mins),
                  static_cast<long long>(secs));
    return std::string(buf);
}

struct SmoothnessSummary {
    uint64_t samples = 0;
    uint64_t rendered = 0;
    uint64_t dropped_network = 0;
    uint64_t dropped_decode = 0;
    uint64_t overwritten = 0;
    uint64_t total_dropped = 0;
    double drop_pct = 0.0;
    double mean_ms = 0.0;
    double p50_ms = 0.0;
    double p95_ms = 0.0;
    double p99_ms = 0.0;
    double max_ms = 0.0;
    double jitter_ms = 0.0;
    uint64_t jank_25ms = 0;
    uint64_t freeze_50ms = 0;
    double smoothness_pct = 100.0;
};

class FramePacingTracker {
public:
    void ResetCadence() {
        prev_host_cap_dt_ms_ = 0.0;
    }

    void RecordPresentInterval(double interval_ms, double host_cap_dt_ms = -1.0) {
        if (interval_ms <= 0.1 || interval_ms > 2000.0) {
            prev_host_cap_dt_ms_ = 0.0;
            return;
        }
        window_intervals_.push_back(interval_ms);
        session_intervals_.push_back(interval_ms);

        bool is_jank = false;
        bool is_freeze = false;
        if (host_cap_dt_ms <= 0.0 || host_cap_dt_ms > 2000.0) {
            is_jank = (interval_ms > 25.0);
            is_freeze = (interval_ms > 50.0);
        } else {
            // 1. Pipeline / network / decoder / render delivery stall: Client interval stretched >10ms beyond Host capture spacing
            bool delivery_stall = (interval_ms > 25.0) && ((interval_ms - host_cap_dt_ms) > 10.0);
            // 2a. Host VSync / capture drop mid-60+Hz burst: active <=21.5ms cadence suddenly stalled >26.5ms (up to 1500ms freeze)
            bool host_vsync_drop_60 = (prev_host_cap_dt_ms_ > 0.1 && prev_host_cap_dt_ms_ <= 21.5) &&
                                      (host_cap_dt_ms > 26.5 && host_cap_dt_ms < 1500.0);
            // 2b. Host capture freeze mid-24/30fps video: active 21.5..46ms cadence suddenly stalled >60ms (up to 1500ms freeze)
            bool host_vsync_drop_video = (prev_host_cap_dt_ms_ > 21.5 && prev_host_cap_dt_ms_ <= 46.0) &&
                                         (host_cap_dt_ms > 60.0 && host_cap_dt_ms < 1500.0);
            bool host_vsync_drop = host_vsync_drop_60 || host_vsync_drop_video;
            is_jank = delivery_stall || host_vsync_drop;
            is_freeze = (interval_ms > 50.0) &&
                        (((interval_ms - host_cap_dt_ms) > 25.0) || (host_vsync_drop && host_cap_dt_ms > 50.0));
            prev_host_cap_dt_ms_ = host_cap_dt_ms;
        }

        if (is_jank) {
            window_jank_25ms_++;
            session_jank_25ms_++;
        }
        if (is_freeze) {
            window_freeze_50ms_++;
            session_freeze_50ms_++;
        }
        if (session_intervals_.size() > 36000) {
            session_intervals_.erase(session_intervals_.begin(), session_intervals_.begin() + 18000);
        }
    }

    static SmoothnessSummary ComputeStats(
        const std::vector<double>& intervals,
        uint64_t rendered,
        uint64_t dropped_decode,
        uint64_t overwritten,
        uint64_t jank_25,
        uint64_t freeze_50,
        uint64_t dropped_network = 0) {
        SmoothnessSummary out;
        out.rendered = rendered;
        out.dropped_network = dropped_network;
        out.dropped_decode = dropped_decode;
        out.overwritten = overwritten;
        out.total_dropped = dropped_network + dropped_decode + overwritten;
        uint64_t denom_drop = rendered + out.total_dropped;
        out.drop_pct = (denom_drop > 0)
            ? (100.0 * static_cast<double>(out.total_dropped) / static_cast<double>(denom_drop))
            : 0.0;
        out.jank_25ms = jank_25;
        out.freeze_50ms = freeze_50;
        out.samples = intervals.size();

        if (!intervals.empty()) {
            std::vector<double> sorted = intervals;
            std::sort(sorted.begin(), sorted.end());
            auto pct_at = [&](double p) -> double {
                size_t idx = static_cast<size_t>(std::clamp(p, 0.0, 1.0) * static_cast<double>(sorted.size() - 1));
                return sorted[idx];
            };
            double sum = 0.0;
            for (double v : sorted) sum += v;
            out.mean_ms = sum / static_cast<double>(sorted.size());
            out.p50_ms = pct_at(0.50);
            out.p95_ms = pct_at(0.95);
            out.p99_ms = pct_at(0.99);
            out.max_ms = sorted.back();

            double var = 0.0;
            for (double v : sorted) {
                double d = v - out.mean_ms;
                var += d * d;
            }
            out.jitter_ms = std::sqrt(var / static_cast<double>(sorted.size()));

            double good = static_cast<double>(std::max<int64_t>(
                0, static_cast<int64_t>(sorted.size()) - static_cast<int64_t>(jank_25)));
            double total_events = static_cast<double>(sorted.size() + out.total_dropped);
            out.smoothness_pct = (total_events > 0.0) ? (100.0 * good / total_events) : 100.0;
        } else if (out.total_dropped > 0) {
            out.smoothness_pct = 0.0;
        }
        return out;
    }

    SmoothnessSummary ConsumeWindow(uint64_t rendered,
                                    uint64_t dropped_decode,
                                    uint64_t overwritten,
                                    uint64_t dropped_network = 0) {
        SmoothnessSummary s = ComputeStats(
            window_intervals_, rendered, dropped_decode, overwritten,
            window_jank_25ms_, window_freeze_50ms_, dropped_network);
        window_intervals_.clear();
        window_jank_25ms_ = 0;
        window_freeze_50ms_ = 0;
        last_window_summary_ = s;
        return s;
    }

    SmoothnessSummary GetSessionSummary(uint64_t total_rendered,
                                        uint64_t total_dropped_decode,
                                        uint64_t total_overwritten,
                                        uint64_t total_dropped_network = 0) const {
        return ComputeStats(
            session_intervals_, total_rendered, total_dropped_decode, total_overwritten,
            session_jank_25ms_, session_freeze_50ms_, total_dropped_network);
    }

    uint64_t GetSessionJank25ms() const { return session_jank_25ms_; }
    uint64_t GetSessionFreeze50ms() const { return session_freeze_50ms_; }
    const SmoothnessSummary& GetLastWindowSummary() const { return last_window_summary_; }

private:
    std::vector<double> window_intervals_;
    std::vector<double> session_intervals_;
    uint64_t window_jank_25ms_ = 0;
    uint64_t window_freeze_50ms_ = 0;
    uint64_t session_jank_25ms_ = 0;
    uint64_t session_freeze_50ms_ = 0;
    double prev_host_cap_dt_ms_ = 0.0;
    SmoothnessSummary last_window_summary_{};
};

// Connecting laser animation minimum hold: crisp [0.6s, 1.0s] showcase while frames warm up,
// never artificially stalling a ready stream for 5-7 seconds.
constexpr int64_t kConnectAnimMinMs = 600;
constexpr int64_t kConnectAnimMaxMs = 1000;
constexpr int64_t kConnectAnimStepMs = 100;
constexpr int kConnectAnimStepCount = 5; // 0.6, 0.7, 0.8, 0.9, 1.0

inline int64_t ConnectingAnimStepToMs(int step) {
    int clamped = std::clamp(step, 0, kConnectAnimStepCount - 1);
    return kConnectAnimMinMs + static_cast<int64_t>(clamped) * kConnectAnimStepMs;
}

inline int64_t ComputeRandomConnectingAnimMs() {
    std::random_device rd;
    std::mt19937_64 rng(
        (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd()));
    std::uniform_int_distribution<int> dist(0, kConnectAnimStepCount - 1);
    return ConnectingAnimStepToMs(dist(rng));
}

} // namespace omni::common
