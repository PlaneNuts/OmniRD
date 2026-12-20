#include <cassert>
#include <cstdio>
#include <cstring>
#include <deque>
#include <iostream>
#include <string>
#include <vector>

#include "udp_receiver.hpp"
#include "client_profiles.hpp"
#include "clipboard_sync.hpp"
#include "connection_dialog.hpp"
#include "credprov_shared.h"
#include "display_migration.hpp"
#include "h264_sps_parser.hpp"
#include "dxgi_capturer.hpp"
#include "host_state.hpp"
#include "input_routing.hpp"
#include "logger.hpp"
#include "nvenc_encoder.hpp"
#include "peripheral_receiver.hpp"
#include "power_policy.hpp"
#include "protocol.h"
#include "session_auth.hpp"
#include "startup_manager.hpp"
#include "sys_metrics.hpp"
#include "theme_manager.hpp"
#include "toolbar_and_metrics.hpp"
#include "vcam_shared.h"
#include "vdd_manager.hpp"
#include "window_diag_format.hpp"
#include <credentialprovider.h>
#include <mfreadwrite.h>
#pragma comment(lib, "mfreadwrite.lib")

namespace {

int g_failures = 0;

#define OMNI_CHECK(cond, msg)                                                              \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::cerr << "[FAIL] " << __FUNCTION__ << ":" << __LINE__ << " -> " << (msg)    \
                      << std::endl;                                                         \
            ++g_failures;                                                                   \
        }                                                                                   \
    } while (0)

void TestComputeRdpConnectPolicy() {
    using omni::host::ParsecVddManager;

    // Case 1: Host runs as LocalSystem/Winlogon-capable and console desktop is currently unlocked
    // Must attach virtual-only displays & detach local physical monitors WITHOUT locking workstation or flashing curtain on connect.
    auto d1 = ParsecVddManager::ComputeRdpConnectPolicy(true, true);
    OMNI_CHECK(d1.should_lock_workstation == false, "Connect must NOT lock workstation before disconnect");
    OMNI_CHECK(d1.wait_for_winlogon_desktop == false, "Connect must NOT wait for Winlogon");
    OMNI_CHECK(d1.allow_virtual_only_now == true, "Should activate virtual-only displays and detach local monitors immediately");
    OMNI_CHECK(d1.enable_privacy_curtain == false, "Connect must NOT flash LocalPrivacyCurtain before detaching physical displays");

    // Case 2: Host has Winlogon access and is already on Winlogon (locked or boot before logon)
    // Detach physical displays immediately without extra lock or pre-detach curtain flash.
    auto d2 = ParsecVddManager::ComputeRdpConnectPolicy(true, false);
    OMNI_CHECK(d2.should_lock_workstation == false, "Already on Winlogon should not re-lock");
    OMNI_CHECK(d2.wait_for_winlogon_desktop == false, "Already on Winlogon needs no wait");
    OMNI_CHECK(d2.allow_virtual_only_now == true, "Virtual-only attaches immediately on Winlogon to detach physical monitors");
    OMNI_CHECK(d2.enable_privacy_curtain == false, "No pre-detach curtain flash on Winlogon");

    // Case 3: Standard non-SYSTEM host on unlocked desktop -> attach virtual-only directly (DetachPhysicalDisplaysLocked handles curtain fallback only if OS refuses detach)
    auto d3 = ParsecVddManager::ComputeRdpConnectPolicy(false, true);
    OMNI_CHECK(d3.should_lock_workstation == false, "Non-SYSTEM host must not lock self out of Winlogon");
    OMNI_CHECK(d3.wait_for_winlogon_desktop == false, "Non-SYSTEM host must not wait for Winlogon");
    OMNI_CHECK(d3.allow_virtual_only_now == true, "Non-SYSTEM host enables virtual-only directly");
    OMNI_CHECK(d3.enable_privacy_curtain == false, "No premature curtain flash on connect");

    // Case 4: Non-SYSTEM host when input desktop is already non-Default
    auto d4 = ParsecVddManager::ComputeRdpConnectPolicy(false, false);
    OMNI_CHECK(d4.should_lock_workstation == false, "No lock needed when desktop already non-Default");
    OMNI_CHECK(d4.allow_virtual_only_now == false, "Virtual-only deferred until input desktop is Default");
    OMNI_CHECK(d4.enable_privacy_curtain == false, "No curtain needed when desktop already non-Default");
}

void TestDoRectsIntersect() {
    using omni::host::ParsecVddManager;

    RECT r_v0{0, 0, 1920, 1080};
    RECT r_v1{1920, 0, 3840, 1080};
    RECT r_clone{0, 0, 1920, 1080};
    RECT r_partial{1024, 0, 2944, 1080};
    RECT r_disjoint{3840, 0, 4864, 768};
    RECT r_empty{0, 0, 0, 1080};

    OMNI_CHECK(ParsecVddManager::DoRectsIntersect(r_v0, r_clone), "Cloned rects must intersect");
    OMNI_CHECK(ParsecVddManager::DoRectsIntersect(r_v0, r_partial), "Partial overlap on r_v0 must intersect");
    OMNI_CHECK(ParsecVddManager::DoRectsIntersect(r_v1, r_partial), "Partial overlap on r_v1 must intersect");
    OMNI_CHECK(!ParsecVddManager::DoRectsIntersect(r_v0, r_v1), "Adjacent monitors sharing edge x=1920 must NOT intersect");
    OMNI_CHECK(!ParsecVddManager::DoRectsIntersect(r_v0, r_disjoint), "Disjoint monitor must not intersect v0");
    OMNI_CHECK(!ParsecVddManager::DoRectsIntersect(r_v1, r_disjoint), "Disjoint monitor must not intersect v1");
    OMNI_CHECK(!ParsecVddManager::DoRectsIntersect(r_v0, r_empty), "Zero-width rect must not intersect");
}

void TestFilterNonOverlappingNativeRects() {
    using omni::host::ParsecVddManager;

    std::vector<ParsecVddManager::NativeDisplayRect> native_rects = {
        {R"(\\.\DISPLAY1)", RECT{0, 0, 1920, 1080}, 60, true},
        {R"(\\.\DISPLAY2)", RECT{1024, 0, 2944, 1080}, 60, false},
        {R"(\\.\DISPLAY3)", RECT{3840, 0, 4864, 768}, 60, false},
    };
    std::vector<RECT> virtual_rects = {
        RECT{0, 0, 1920, 1080},
        RECT{1920, 0, 3840, 1080},
    };

    auto kept = ParsecVddManager::FilterNonOverlappingNativeRects(native_rects, virtual_rects);
    OMNI_CHECK(kept.size() == 1, "Only disjoint physical monitor DISPLAY3 should remain for curtain");
    if (kept.size() == 1) {
        OMNI_CHECK(kept[0].device_name == R"(\\.\DISPLAY3)", "Kept monitor must be DISPLAY3");
        OMNI_CHECK(kept[0].rect.left == 3840 && kept[0].rect.right == 4864, "DISPLAY3 bounds preserved");
    }

    auto kept_no_vdd = ParsecVddManager::FilterNonOverlappingNativeRects(native_rects, {});
    OMNI_CHECK(kept_no_vdd.size() == 3, "Without virtual rects all native rects remain");
}

void TestUsersMatchAndExtractBareUsername() {
    using omni::host::HostSessionManager;

    OMNI_CHECK(HostSessionManager::ExtractBareUsername(".\\Alice") == "alice", "Dot-backslash prefix stripped and lowercased");
    OMNI_CHECK(HostSessionManager::ExtractBareUsername("CORP\\Alice") == "alice", "Domain-backslash prefix stripped and lowercased");
    OMNI_CHECK(HostSessionManager::ExtractBareUsername("alice@corp.local") == "alice", "UPN suffix stripped");

    OMNI_CHECK(HostSessionManager::UsersMatch("CORP\\Alice", "alice@corp.local"), "Domain and UPN formats must match case-insensitively");
    OMNI_CHECK(HostSessionManager::UsersMatch(".\\Bob", "Bob"), "Local dot-backslash and bare name must match");
    OMNI_CHECK(!HostSessionManager::UsersMatch("Alice", "Bob"), "Different users must not match");
    OMNI_CHECK(!HostSessionManager::UsersMatch("", "Alice"), "Empty user must not match");
}

void TestAuthenticateWindowsUserRejectsInvalid() {
    using omni::host::HostSessionManager;

    std::string msg;
    auto st_empty = HostSessionManager::AuthenticateWindowsUser("", ".", "secret", msg);
    OMNI_CHECK(st_empty == omni::AUTH_STATUS_INVALID_CREDENTIALS, "Empty username must return AUTH_STATUS_INVALID_CREDENTIALS");

    auto st_bad = HostSessionManager::AuthenticateWindowsUser("__omni_rd_nonexistent_9999__", ".", "invalid_pw_123!", msg);
    OMNI_CHECK(st_bad == omni::AUTH_STATUS_INVALID_CREDENTIALS, "Bogus credentials must return AUTH_STATUS_INVALID_CREDENTIALS");
}

void TestStartupProcessCapabilities() {
    using omni::host::HostStartupManager;

    bool is_sys = HostStartupManager::IsRunningAsSystem();
    bool can_winlogon = HostStartupManager::CanAccessWinlogonDesktop();
    if (is_sys) {
        OMNI_CHECK(can_winlogon, "LocalSystem must always report Winlogon desktop access");
    }
    std::cout << "[INFO] IsRunningAsSystem=" << (is_sys ? 1 : 0)
              << " CanAccessWinlogonDesktop=" << (can_winlogon ? 1 : 0) << std::endl;
}

void TestProtocolPacketSizes() {
    OMNI_CHECK(sizeof(omni::VideoPacketHeader) == 16, "VideoPacketHeader wire size must be 16 bytes");
    OMNI_CHECK(sizeof(omni::SessionAuthRequestPacket) == 212, "SessionAuthRequestPacket wire size must be 212 bytes");
    OMNI_CHECK(sizeof(omni::SessionAuthResponsePacket) == 164, "SessionAuthResponsePacket wire size must be 164 bytes");
}

void TestResolveClientMouseTarget() {
    using omni::common::ClientStreamWindowRect;
    using omni::common::ResolveClientMouseTarget;

    // Case 1: Fullscreen dual 1080p monitors side by side
    std::vector<ClientStreamWindowRect> dual_fs = {
        {0, 0, 0, 1920, 1080},
        {1, 1920, 0, 1920, 1080},
    };

    auto r_inside = ResolveClientMouseTarget(0, 500.0f, 300.0f, true, dual_fs);
    OMNI_CHECK(r_inside.stream_id == 0 && !r_inside.rerouted, "Cursor inside Stream 0 must stay on Stream 0");
    OMNI_CHECK(r_inside.local_x == 500.0f && r_inside.local_y == 300.0f, "Local coords preserved inside Stream 0");

    // Dragging rightward out of Stream 0 into Stream 1 while Window 0 holds SDL mouse capture
    auto r_right = ResolveClientMouseTarget(0, 2400.0f, 400.0f, true, dual_fs);
    OMNI_CHECK(r_right.stream_id == 1 && r_right.rerouted, "Dragging past right edge of Stream 0 must reroute to Stream 1");
    OMNI_CHECK(r_right.local_x == 480.0f && r_right.local_y == 400.0f, "Rerouted Stream 1 coords must map gx=2400 -> local_x=480");
    OMNI_CHECK(r_right.win_w == 1920 && r_right.win_h == 1080, "Target window dimensions must match Stream 1");

    // Dragging leftward from Stream 1 back into Stream 0
    auto r_left = ResolveClientMouseTarget(1, -200.0f, 350.0f, true, dual_fs);
    OMNI_CHECK(r_left.stream_id == 0 && r_left.rerouted, "Dragging past left edge of Stream 1 must reroute back to Stream 0");
    OMNI_CHECK(r_left.local_x == 1720.0f && r_left.local_y == 350.0f, "Rerouted Stream 0 coords must map gx=1720 -> local_x=1720");

    // When allow_cross_window=false, stay on source stream
    auto r_no_cross = ResolveClientMouseTarget(0, 2400.0f, 400.0f, false, dual_fs);
    OMNI_CHECK(r_no_cross.stream_id == 0 && !r_no_cross.rerouted, "Must not reroute when allow_cross_window=false");

    // Verify Numpad extended-key flag routing prevents Numpad 0..9 / nav from colliding with dedicated arrows
    OMNI_CHECK(!omni::common::ShouldSetExtendedKeyFlag(VK_NUMPAD1, 0x014Fu), "Numpad 1 must not set EXTENDEDKEY");
    OMNI_CHECK(!omni::common::ShouldSetExtendedKeyFlag(VK_NUMPAD0, 0x0152u), "Numpad 0 must not set EXTENDEDKEY");
    OMNI_CHECK(!omni::common::ShouldSetExtendedKeyFlag(VK_DECIMAL, 0x0153u), "Numpad decimal must not set EXTENDEDKEY");
    OMNI_CHECK(!omni::common::ShouldSetExtendedKeyFlag(VK_END, 0x014Fu), "Un-NumLocked Numpad End uses 0x0100 non-extended scancode");
    OMNI_CHECK(omni::common::ShouldSetExtendedKeyFlag(VK_END, 0xE04Fu), "Dedicated End key sets EXTENDEDKEY");
    OMNI_CHECK(omni::common::ShouldSetExtendedKeyFlag(VK_RETURN, 0xE01Cu), "Numpad Enter sets EXTENDEDKEY");
    OMNI_CHECK(omni::common::ShouldSetExtendedKeyFlag(VK_DIVIDE, 0xE035u), "Numpad Divide sets EXTENDEDKEY");

    // Case 2: Side-by-side windowed mode with a 40px desktop gap between Stream 0 and Stream 1
    std::vector<ClientStreamWindowRect> dual_win = {
        {0, 40, 50, 1280, 720},
        {1, 1360, 50, 1280, 720},
    };
    auto r_gap_near_1 = ResolveClientMouseTarget(0, 1310.0f, 300.0f, true, dual_win);
    OMNI_CHECK(r_gap_near_1.stream_id == 1 && r_gap_near_1.rerouted, "Dragging past midpoint of gap must bridge to Stream 1");
    OMNI_CHECK(r_gap_near_1.local_x == 0.0f, "Gap bridge onto Stream 1 must enter cleanly at left edge x=0");
}

void TestCapturePacingIntervals() {
    using omni::common::ComputeCaptureMinIntervalUs;
    using omni::common::ComputeEffectiveActivityAgeUs;
    using omni::common::ComputeIdleFloorIntervalUs;

    int64_t pace60 = ComputeCaptureMinIntervalUs(60);
    OMNI_CHECK(pace60 >= 15000 && pace60 <= 16667, "60 Hz pacing interval must prevent >65 Hz bursts");

    int64_t pace120 = ComputeCaptureMinIntervalUs(120);
    OMNI_CHECK(pace120 >= 7000 && pace120 <= 8334, "120 Hz pacing interval must support ~120 FPS");

    OMNI_CHECK(ComputeIdleFloorIntervalUs(20'000) == 250'000,
               "Active motion (<500ms) suppresses duplicate Idle encodes so real Dirty VBlanks get 100% VEnc headroom");
    OMNI_CHECK(ComputeIdleFloorIntervalUs(1'500'000) == 1'000'000,
               "Static desktop (>=500ms) relaxes to lightweight 1 FPS FLAG_IDLE_HEARTBEAT keepalive");
    OMNI_CHECK(ComputeIdleFloorIntervalUs(12'000'000) == 1'000'000,
               "Deep idle desktop maintains 1 FPS FLAG_IDLE_HEARTBEAT keepalive without contending on NVENC");

    // Remote mouse/key input keeps AcquireNextFrame responsive while avoiding duplicate encodes without dirty pixels
    int64_t no_input_age = ComputeEffectiveActivityAgeUs(15'000'000, 1'000'000, 0);
    OMNI_CHECK(no_input_age == 14'000'000 &&
               omni::common::ComputeDxgiAcquireTimeoutMs(no_input_age, 14'000'000) == 16u,
               "Without input boost, deep idle monitor relaxes AcquireNextFrame timeout to 16ms");

    int64_t input_boosted_age = ComputeEffectiveActivityAgeUs(8'000'000, 1'000'000, 7'980'000);
    OMNI_CHECK(input_boosted_age == 20'000 &&
               omni::common::ComputeDxgiAcquireTimeoutMs(input_boosted_age, 7'000'000) == 2u,
               "Fresh remote input immediately tightens AcquireNextFrame responsiveness to 2ms");
}

void TestThemeResolutionAndPersistence() {
    using namespace omni::common;

    auto sys_dark  = ResolveThemePalette(ThemePreference::System, false);
    auto sys_light = ResolveThemePalette(ThemePreference::System, true);
    OMNI_CHECK(sys_dark.is_dark == true, "System pref must follow OS Dark");
    OMNI_CHECK(sys_light.is_dark == false, "System pref must follow OS Light");
    OMNI_CHECK(ColorG(sys_dark.accent) == 255 && ColorR(sys_dark.accent) < 80, "Dark theme must use neon green accent");

    auto force_dark  = ResolveThemePalette(ThemePreference::Dark, true);
    auto force_light = ResolveThemePalette(ThemePreference::Light, false);
    OMNI_CHECK(force_dark.is_dark == true, "Explicit Dark overrides OS Light");
    OMNI_CHECK(force_light.is_dark == false, "Explicit Light overrides OS Dark");

    OMNI_CHECK(CycleThemePreference(ThemePreference::System) == ThemePreference::Dark, "Cycle System->Dark");
    OMNI_CHECK(CycleThemePreference(ThemePreference::Dark)   == ThemePreference::Light, "Cycle Dark->Light");
    OMNI_CHECK(CycleThemePreference(ThemePreference::Light)  == ThemePreference::System, "Cycle Light->System");

    char tmp_dir[MAX_PATH] = {};
    GetTempPathA(MAX_PATH, tmp_dir);
    std::string test_ini = std::string(tmp_dir) + "omni_rd_theme_test.ini";
    OMNI_CHECK(SaveThemePreferenceToPath(ThemePreference::Light, test_ini), "Theme INI write must succeed");
    OMNI_CHECK(LoadThemePreferenceFromPath(test_ini) == ThemePreference::Light, "Theme INI read must roundtrip Light");
    DeleteFileA(test_ini.c_str());
}

void TestMultiHostProfilePersistence() {
    using namespace omni::common;

    ClientProfileStore store;
    store.app_settings.theme = ThemePreference::Dark;
    store.app_settings.show_fps_hud = true;
    store.app_settings.default_monitors = 2;

    SavedHostProfile h1;
    h1.custom_name = "Workstation RTX";
    h1.host_ip = "192.168.1.101";
    h1.access_code = "123456";
    h1.num_monitors = 3;
    ApplyResPresetToProfile(h1, kResPreset1920x1080);
    h1.borderless = true;
    h1.enable_mic = true;
    h1.enable_webcam = true;
    h1.rdp_user_logon = true;
    h1.win_username = "CORP\\terrell";
    std::string id1 = UpsertHostProfile(store.hosts, h1);
    OMNI_CHECK(store.hosts.size() == 1 && store.hosts[0].is_default, "First saved host becomes default");

    SavedHostProfile h2;
    h2.custom_name = "Home Dev VM";
    h2.host_ip = "192.168.1.205";
    h2.num_monitors = 2;
    h2.enable_mic = false;
    h2.enable_webcam = false;
    std::string id2 = UpsertHostProfile(store.hosts, h2);
    OMNI_CHECK(store.hosts.size() == 2 && id1 != id2, "Multiple distinct host profiles supported");
    OMNI_CHECK(SetDefaultHostProfile(store.hosts, id2), "SetDefaultHostProfile must succeed");
    OMNI_CHECK(!store.hosts[0].is_default && store.hosts[1].is_default, "Default flag transfers cleanly");

    char tmp_dir[MAX_PATH] = {};
    GetTempPathA(MAX_PATH, tmp_dir);
    std::string test_ini = std::string(tmp_dir) + "omni_rd_profiles_test.ini";
    OMNI_CHECK(SaveClientProfilesToPath(store, test_ini), "Profile store write must succeed");

    ClientProfileStore loaded = LoadClientProfilesFromPath(test_ini);
    DeleteFileA(test_ini.c_str());

    OMNI_CHECK(loaded.app_settings.theme == ThemePreference::Dark, "Loaded app theme matches");
    OMNI_CHECK(loaded.app_settings.show_fps_hud == true, "Loaded FPS HUD setting matches");
    OMNI_CHECK(loaded.hosts.size() == 2, "Loaded host count == 2");
    if (loaded.hosts.size() == 2) {
        OMNI_CHECK(loaded.hosts[0].custom_name == "Workstation RTX", "Host 1 custom name preserved");
        OMNI_CHECK(loaded.hosts[0].num_monitors == 3 && loaded.hosts[0].win_width == 1920 && loaded.hosts[0].borderless,
                    "Host 1 custom display options preserved");
        OMNI_CHECK(loaded.hosts[0].enable_mic && loaded.hosts[0].enable_webcam && loaded.hosts[0].win_username == "CORP\\terrell",
                    "Host 1 peripheral & username options preserved");
        OMNI_CHECK(loaded.hosts[1].custom_name == "Home Dev VM" && loaded.hosts[1].is_default && !loaded.hosts[1].enable_mic,
                    "Host 2 custom name, default flag & peripheral options preserved");
    }

    OMNI_CHECK(DeleteHostProfile(loaded.hosts, id2), "Delete default host transfers default cleanly");
    OMNI_CHECK(loaded.hosts.size() == 1 && loaded.hosts[0].is_default, "Remaining host promoted to default");
}

void TestShouldBlockLocalHardwareInput() {
    using omni::host::ParsecVddManager;

    OMNI_CHECK(!ParsecVddManager::ShouldBlockLocalHardwareInput(false, false, 0, omni::OMNI_INJECTED_INPUT_TAG),
                "Physical local input must pass when Privacy Mode input lock is OFF");
    OMNI_CHECK(!ParsecVddManager::ShouldBlockLocalHardwareInput(true, false, omni::OMNI_INJECTED_INPUT_TAG, omni::OMNI_INJECTED_INPUT_TAG),
                "Omni_RD tagged SendInput event must pass when Privacy Mode input lock is ON");
    OMNI_CHECK(!ParsecVddManager::ShouldBlockLocalHardwareInput(true, true, 0, omni::OMNI_INJECTED_INPUT_TAG),
                "OS LLMHF_INJECTED / LLKHF_INJECTED synthetic input must pass");
    OMNI_CHECK(ParsecVddManager::ShouldBlockLocalHardwareInput(true, false, 0, omni::OMNI_INJECTED_INPUT_TAG),
                "Raw local physical / Hyper-V VM mouse/keyboard input must be blocked during Privacy Mode");
}

void TestToolbarLayoutStrictPillAndMetrics() {
    using namespace omni::common;

    const int kWinW = 1920;
    auto lay = ComputeSessionToolbarLayout(kWinW, false, false, false, false, false);
    OMNI_CHECK(lay.button_count == 7, "Top session toolbar must contain 7 buttons (including ROTATE and OPTIONS dropdown)");

    // Verify CMD / LOGS / CAM / PAD removed and all labels have >= 8px left/right padding
    float grip_w_text = static_cast<float>(std::strlen(lay.grip_label)) * SessionToolbarLayout::kFontCharW;
    OMNI_CHECK(lay.grip_text_x >= lay.grip_rect.x + 8.0f &&
                (lay.grip_text_x + grip_w_text) <= (lay.grip_rect.x + lay.grip_rect.w - 8.0f),
                "Grip label must have generous left/right margin");
    float prev_right = lay.grip_rect.x + lay.grip_rect.w;
    for (int i = 0; i < lay.button_count; ++i) {
        const auto& btn = lay.buttons[i];
        std::string lbl(btn.label);
        OMNI_CHECK(lbl.find("CMD") == std::string::npos && lbl.find("LOGS") == std::string::npos &&
                    lbl.find("CAM:") == std::string::npos && lbl.find("PAD:") == std::string::npos,
                    "Legacy CMD/LOGS/CAM:/PAD: labels must not appear in top toolbar");
        float text_w = static_cast<float>(lbl.size()) * SessionToolbarLayout::kFontCharW;
        OMNI_CHECK(btn.rect.x > prev_right, "Toolbar buttons must never overlap");
        OMNI_CHECK(btn.text_x >= btn.rect.x + 8.0f &&
                    (btn.text_x + text_w) <= (btn.rect.x + btn.rect.w - 8.0f),
                    "Toolbar button text must have >=8px padding inside box so text never bleeds");
        prev_right = btn.rect.x + btn.rect.w;
    }
    OMNI_CHECK(prev_right < lay.bar_rect.x + lay.bar_rect.w, "Last button fits cleanly inside bar_rect");

    // Strict pill hover gate + hover Options dropdown
    float pill_cx = lay.pill_rect.x + lay.pill_rect.w * 0.5f;
    OMNI_CHECK(!UpdateToolbarOpenState(false, false, kWinW, pill_cx, 10.0f),
                "Hovering below the small green pill (y=10) must NOT pop open the toolbar");
    OMNI_CHECK(!UpdateToolbarOpenState(false, false, kWinW, lay.pill_rect.x - 10.0f, 3.0f),
                "Hovering horizontally outside the green pill at y=3 must NOT pop open the toolbar");
    OMNI_CHECK(UpdateToolbarOpenState(false, false, kWinW, pill_cx, 4.0f),
                "Actually touching the green pill (y=4) MUST open the toolbar");
    OMNI_CHECK(UpdateToolbarOpenState(true, false, kWinW, lay.bar_rect.x + 12.0f, 24.0f),
                "Moving onto expanded toolbar buttons keeps toolbar open");
    OMNI_CHECK(!UpdateToolbarOpenState(true, false, kWinW, pill_cx, 40.0f),
                "Moving pointer below expanded toolbar collapses it immediately when Options menu is closed");
    OMNI_CHECK(HitTestSessionToolbarButton(lay, false, lay.buttons[0].rect.x + 5.0f, 12.0f) == SessionToolbarAction::None,
                "Collapsed toolbar must never intercept top-edge clicks");
    OMNI_CHECK(HitTestSessionToolbarButton(lay, true, lay.buttons[1].rect.x + 5.0f, 12.0f) == SessionToolbarAction::Border,
                "Expanded toolbar accurately hits BORDER (F11) button");
    OMNI_CHECK(HitTestSessionToolbarButton(lay, true, lay.buttons[2].rect.x + 5.0f, 12.0f) == SessionToolbarAction::Rotate,
                "Expanded toolbar accurately hits ROTATE button");
    OMNI_CHECK(std::string(lay.buttons[2].label) == "ROTATE" && !lay.buttons[2].active,
                "ROTATE button must display 'ROTATE' and stay inactive in Landscape mode");
    OMNI_CHECK(HitTestSessionToolbarButton(lay, true, lay.buttons[4].rect.x + 5.0f, 12.0f) == SessionToolbarAction::Options,
                "Expanded toolbar accurately hits OPTIONS button");
    OMNI_CHECK(std::string(lay.buttons[4].label) == "OPTIONS v",
                "Options button must display 'OPTIONS v'");

    // Portrait 1080px monitor uses full layout cleanly and highlights ROTATE active; narrow 640px uses compact layout
    auto port1080 = ComputeSessionToolbarLayout(1080, true, false, false, false, true);
    OMNI_CHECK(port1080.bar_rect.x >= 0.0f && (port1080.bar_rect.x + port1080.bar_rect.w) <= 1080.0f,
               "Full toolbar with ROTATE button must fit cleanly inside a 1080px Portrait monitor");
    OMNI_CHECK(port1080.buttons[2].action == SessionToolbarAction::Rotate && port1080.buttons[2].active,
               "ROTATE button must highlight active when stream is in Portrait mode");
    auto narrow640 = ComputeSessionToolbarLayout(640, false, false, false, false, true);
    OMNI_CHECK(narrow640.bar_rect.x >= 0.0f && (narrow640.bar_rect.x + narrow640.bar_rect.w) <= 640.0f,
               "Compact toolbar must fit cleanly inside narrow 640px windowed portrait view without clipping");
    OMNI_CHECK(HitTestSessionToolbarButton(narrow640, true, narrow640.buttons[2].rect.x + 5.0f, 12.0f) == SessionToolbarAction::Rotate,
               "Compact toolbar accurately hits ROTATE button");

    auto opt_lay = ComputeSessionOptionsMenuLayout(lay, true, false, true, false, true, true);
    OMNI_CHECK(std::string(opt_lay.items[0].label) == "Gamepad" && opt_lay.items[0].enabled, "Item 0 is Gamepad");
    OMNI_CHECK(std::string(opt_lay.items[1].label) == "Webcam" && !opt_lay.items[1].enabled, "Item 1 is Webcam");
    OMNI_CHECK(std::string(opt_lay.items[2].label) == "Clipboard" && opt_lay.items[2].enabled, "Item 2 is Clipboard");
    OMNI_CHECK(std::string(opt_lay.items[3].label) == "Printers" && !opt_lay.items[3].enabled, "Item 3 is Printers");
    OMNI_CHECK(std::string(opt_lay.items[4].label) == "Mic Passthrough" && opt_lay.items[4].enabled, "Item 4 is Mic Passthrough");
    OMNI_CHECK(std::string(opt_lay.items[5].label) == "Remote Audio" && opt_lay.items[5].enabled, "Item 5 is Remote Audio");

    bool tb_o = false, opt_o = false;
    UpdateToolbarAndOptionsOpenState(true, false, false, kWinW,
                                     lay.buttons[4].rect.x + 12.0f, 16.0f, tb_o, opt_o);
    OMNI_CHECK(tb_o && opt_o, "Hovering over OPTIONS button must open Options dropdown menu");
    UpdateToolbarAndOptionsOpenState(true, true, false, kWinW,
                                     opt_lay.items[4].rect.x + 20.0f, opt_lay.items[4].rect.y + 10.0f, tb_o, opt_o);
    OMNI_CHECK(tb_o && opt_o, "Hovering inside Options dropdown menu must keep both toolbar and dropdown open");
    OMNI_CHECK(HitTestSessionOptionsItem(opt_lay, true, opt_lay.items[4].rect.x + 20.0f, opt_lay.items[4].rect.y + 10.0f) == SessionOptionId::MicPassthrough,
                "Hit-test inside Options dropdown resolves MicPassthrough cleanly");
    UpdateToolbarAndOptionsOpenState(true, true, false, kWinW,
                                     lay.buttons[0].rect.x + 10.0f, 16.0f, tb_o, opt_o);
    OMNI_CHECK(tb_o && !opt_o, "Moving from Options onto Fullscreen closes dropdown while keeping toolbar open");
    UpdateToolbarAndOptionsOpenState(true, true, false, kWinW,
                                     lay.buttons[0].rect.x, 300.0f, tb_o, opt_o);
    OMNI_CHECK(!tb_o && !opt_o, "Moving far below dropdown collapses both toolbar and dropdown");

    // Connection uptime formatting & FramePacingTracker percentiles
    OMNI_CHECK(FormatDurationHhMmSs(0) == "00:00:00", "0s formats cleanly");
    OMNI_CHECK(FormatDurationHhMmSs(3725) == "01:02:05", "3725s formats as 01:02:05");

    FramePacingTracker tracker;
    for (int i = 0; i < 98; ++i) tracker.RecordPresentInterval(16.5);
    tracker.RecordPresentInterval(28.0); // 1 jank >25ms
    tracker.RecordPresentInterval(55.0); // 1 freeze >50ms + >25ms
    auto win_stats = tracker.ConsumeWindow(100, 1, 1); // 2 dropped
    OMNI_CHECK(win_stats.total_dropped == 2, "Total dropped = decode drop + overwritten render");
    OMNI_CHECK(win_stats.jank_25ms == 2 && win_stats.freeze_50ms == 1, "Jank/freeze counts tracked accurately");
    OMNI_CHECK(win_stats.p50_ms >= 16.4 && win_stats.p50_ms <= 16.6, "P50 frametime reflects steady 60 FPS");
    OMNI_CHECK(win_stats.p99_ms >= 28.0, "P99 captures tail spike");
    OMNI_CHECK(win_stats.drop_pct > 1.9 && win_stats.drop_pct < 2.1, "DropPct = 2 / 102 ~= 1.96%");
    OMNI_CHECK(win_stats.smoothness_pct > 95.0 && win_stats.smoothness_pct < 97.0, "Smoothness penalizes jank + drops");
}

void TestConnectingAnimRandomRange() {
    using namespace omni::common;

    OMNI_CHECK(ConnectingAnimStepToMs(-5) == 600, "Underflow step clamps to 600ms (0.6s)");
    OMNI_CHECK(ConnectingAnimStepToMs(0) == 600, "Step 0 equals 600ms (0.6s)");
    OMNI_CHECK(ConnectingAnimStepToMs(2) == 800, "Step 2 equals 800ms (0.8s)");
    OMNI_CHECK(ConnectingAnimStepToMs(4) == 1000, "Step 4 equals 1000ms (1.0s)");
    OMNI_CHECK(ConnectingAnimStepToMs(99) == 1000, "Overflow step clamps to 1000ms (1.0s)");

    int64_t first = ComputeRandomConnectingAnimMs();
    bool saw_variation = false;
    for (int i = 0; i < 64; ++i) {
        int64_t d = ComputeRandomConnectingAnimMs();
        OMNI_CHECK(d >= 600 && d <= 1000, "Randomized duration must stay within [0.6s, 1.0s] for fast connect");
        OMNI_CHECK((d % 100) == 0, "Randomized duration must be in 0.1s (100ms) steps");
        if (d != first) saw_variation = true;
    }
    OMNI_CHECK(saw_variation, "Randomized connecting durations should vary across samples");
}

void TestClipboardSyncProtocolAndLoopPrevention() {
    using namespace omni::common;

    // 1. Multi-fragment reassembly (varied non-trivial payload -> multiple fragments: out-of-order delivery)
    std::string big_text;
    big_text.reserve(4500);
    uint32_t prng = 0x13572468u;
    for (int i = 0; i < 4500; ++i) {
        prng = prng * 1664525u + 1013904223u;
        big_text.push_back(static_cast<char>(' ' + ((prng >> 16) % 95)));
    }
    auto frags = BuildClipboardFragments(big_text, omni::INPUT_MSG_CLIPBOARD, 42);
    OMNI_CHECK(frags.size() == 4, "4500B high-entropy payload splits cleanly into 4 fragments");

    ClipboardReassembler reasm;
    std::string out;
    // Out-of-order fragment delivery (3, 0, 2, 1)
    OMNI_CHECK(!reasm.AcceptFragment(frags[3].data(), frags[3].size(), out), "Wait until all 4 fragments arrive");
    OMNI_CHECK(!reasm.AcceptFragment(frags[0].data(), frags[0].size(), out), "Still missing fragments 1 and 2");
    OMNI_CHECK(!reasm.AcceptFragment(frags[2].data(), frags[2].size(), out), "Still missing fragment 1");
    OMNI_CHECK(reasm.AcceptFragment(frags[1].data(), frags[1].size(), out), "Completes on last missing fragment");
    OMNI_CHECK(out == big_text, "Reassembled UTF-8 text must match original byte-for-byte");

    // 2. Echo loop suppression state machine
    ClipboardSyncState sync;
    sync.SeedSequence(10);
    OMNI_CHECK(!sync.ShouldReadLocalOnSequence(10), "Unchanged sequence must not re-read clipboard");
    uint64_t h_remote = ComputeClipboardFnv1a64("RemoteCopiedText");
    sync.RecordRemoteApplied(h_remote, 11, 1000);
    OMNI_CHECK(!sync.ShouldReadLocalOnSequence(11), "Sequence bump from remote apply is ignored");
    uint64_t tmp_hash = 0;
    // Even if another OS agent bumps sequence immediately with same remote payload, suppress echo!
    OMNI_CHECK(!sync.ShouldSendReadText("RemoteCopiedText", 1200, tmp_hash),
                "Recent remote clipboard apply must suppress loopback echo");
    // New different local copy is sent immediately!
    OMNI_CHECK(sync.ShouldSendReadText("LocalUserCopy", 1250, tmp_hash),
                "Distinct local copy must transmit immediately");

    // 3. Reject empty or oversized payloads cleanly
    OMNI_CHECK(BuildClipboardFragments("", omni::INPUT_MSG_CLIPBOARD, 1).empty(), "Empty clipboard not sent");
    std::string oversized_text(omni::common::CLIPBOARD_TEXT_MAX_BYTES + 1, 'A');
    OMNI_CHECK(BuildClipboardFragments(oversized_text, omni::INPUT_MSG_CLIPBOARD, 1, omni::CLIPBOARD_FORMAT_TEXT).empty(),
                "Oversized clipboard text rejected");

    // 4. Multi-fragment File-Drop (CF_HDROP serialization) round-trip + path safety checks
    OMNI_CHECK(!IsSafeRelativeClipboardPath("../evil.exe"), "Reject parent traversal path");
    OMNI_CHECK(!IsSafeRelativeClipboardPath("C:\\Windows\\system.ini"), "Reject drive-rooted path");
    OMNI_CHECK(!IsSafeRelativeClipboardPath("/etc/passwd"), "Reject leading slash path");
    OMNI_CHECK(IsSafeRelativeClipboardPath("Docs/report_final.pdf"), "Accept clean relative subpath");

    std::vector<std::string> tx_roots = { "hello.txt", "SubDir" };
    std::string rand_blob_a(1800, '\0');
    std::string rand_blob_b(2400, '\0');
    uint32_t f_prng = 0x2468ACE1u;
    for (char& ch : rand_blob_a) { f_prng = f_prng * 1664525u + 1013904223u; ch = static_cast<char>(f_prng >> 24); }
    for (char& ch : rand_blob_b) { f_prng = f_prng * 1664525u + 1013904223u; ch = static_cast<char>(f_prng >> 24); }
    std::vector<ClipboardFileEntry> tx_files = {
        { "hello.txt", rand_blob_a },
        { "SubDir/nested.bin", rand_blob_b }
    };
    std::string file_blob;
    OMNI_CHECK(SerializeClipboardFiles(tx_roots, tx_files, file_blob), "Serialize files for CF_HDROP sync");
    auto ffrags = BuildClipboardFragments(file_blob, omni::INPUT_MSG_CLIPBOARD, 99, omni::CLIPBOARD_FORMAT_FILES);
    OMNI_CHECK(ffrags.size() >= 3, "Packed file payload splits cleanly into multiple fragments");

    ClipboardReassembler file_reasm;
    std::string rx_blob;
    uint8_t rx_fmt = 255;
    bool completed = false;
    for (size_t i = ffrags.size(); i > 0; --i) {
        completed = file_reasm.AcceptFragment(ffrags[i - 1].data(), ffrags[i - 1].size(), rx_blob, &rx_fmt);
    }
    OMNI_CHECK(completed, "Out-of-order file fragments reassemble completely");
    OMNI_CHECK(rx_fmt == omni::CLIPBOARD_FORMAT_FILES, "Reassembled format must equal CLIPBOARD_FORMAT_FILES");
    std::vector<std::string> rx_roots;
    std::vector<ClipboardFileEntry> rx_files;
    OMNI_CHECK(DeserializeClipboardFiles(rx_blob, rx_roots, rx_files), "Deserialize reassembled file blob");
    OMNI_CHECK(rx_roots == tx_roots && rx_files.size() == 2 && rx_files[1].content == tx_files[1].content,
                "Round-tripped file names and bytes must match byte-for-byte");
}

void TestLocalUnlockDisconnectPolicy() {
    using namespace omni::host;
    OMNI_CHECK(!HostSessionManager::ShouldDisconnectOnLocalUnlock(false, true, false),
                "Mirror session does not disconnect on local unlock");
    OMNI_CHECK(HostSessionManager::ShouldDisconnectOnLocalUnlock(true, false, true),
                "Different user at local console must always disconnect remote session");
    OMNI_CHECK(HostSessionManager::ShouldDisconnectOnLocalUnlock(true, true, false, true, false),
                "Same user unlocking locally without recent remote input must disconnect remote session");
    OMNI_CHECK(!HostSessionManager::ShouldDisconnectOnLocalUnlock(true, true, false, false, false),
                "Spurious unlock event when session was never locked must keep remote session active");
    OMNI_CHECK(!HostSessionManager::ShouldDisconnectOnLocalUnlock(true, true, true, true, false),
                "Remote user unlocking or approving UAC on Winlogon must keep remote session active");
}

void TestHostClientHistoryAndProtocol() {
    using namespace omni::common;

    OMNI_CHECK(sizeof(omni::SessionAuthRequestPacket) == 212,
                "Base SessionAuthRequestPacket must stay 212 bytes for backward compatibility");
    OMNI_CHECK(offsetof(omni::SessionAuthExtendedPacket, client_hostname) == sizeof(omni::SessionAuthRequestPacket) &&
                sizeof(omni::SessionAuthExtendedPacket) == sizeof(omni::SessionAuthRequestPacket) + 144 + 192,
                "Extended auth packet must preserve v2 offsets and append v3/v4 trust, invite, and access_request fields cleanly");

    std::vector<HostClientHistoryEntry> entries;
    HostClientHistoryEntry e1;
    e1.client_name = "Workstation-A|Dev\n";
    e1.client_ip = "192.168.1.50";
    e1.client_info = "192.168.1.50 | User: Alice | 2 Mon | v2.0.9";
    e1.connection_type = "RDP Logon";
    e1.last_connected_epoch = 1700000100;
    e1.last_connected_str = "2023-11-14 22:15:00";
    UpsertClientHistoryEntry(entries, e1);

    HostClientHistoryEntry e2;
    e2.client_name = "Laptop-B";
    e2.client_ip = "192.168.1.60";
    e2.client_info = "192.168.1.60 | 1 Mon | v2.0.9";
    e2.connection_type = "Mirror";
    e2.last_connected_epoch = 1700000200;
    e2.last_connected_str = "2023-11-14 22:16:40";
    UpsertClientHistoryEntry(entries, e2);

    OMNI_CHECK(entries.size() == 2, "Two distinct clients produce two unique entries");
    OMNI_CHECK(entries[0].client_name == "Laptop-B", "Most recent client must sort first");

    // Reconnect first client (case-insensitive key match + sanitization check)
    HostClientHistoryEntry e1_again;
    e1_again.client_name = "workstation-a|dev\n";
    e1_again.client_ip = "192.168.1.55";
    e1_again.client_info = "192.168.1.55 | User: Alice | 1 Mon | v2.0.9";
    e1_again.connection_type = "Mirror";
    e1_again.last_connected_epoch = 1700000300;
    e1_again.last_connected_str = "2023-11-14 22:18:20";
    UpsertClientHistoryEntry(entries, e1_again);

    OMNI_CHECK(entries.size() == 2, "Reconnecting same unique client must deduplicate rather than duplicate");
    OMNI_CHECK(entries[0].client_ip == "192.168.1.55", "Updated unique client sorts to top");
    OMNI_CHECK(entries[0].session_count == 2, "Session count increments for unique client");
    OMNI_CHECK(entries[0].client_name.find('|') == std::string::npos &&
                entries[0].client_name.find('\n') == std::string::npos,
                "Sanitized client name must strip delimiter and newline characters");

    char tmp_dir[MAX_PATH] = {};
    GetTempPathA(MAX_PATH, tmp_dir);
    std::string hist_path = std::string(tmp_dir) + "omni_rd_test_client_history.ini";
    OMNI_CHECK(SaveHostClientHistory(entries, hist_path), "SaveHostClientHistory succeeds");
    auto loaded = LoadHostClientHistory(hist_path);
    OMNI_CHECK(loaded.size() == 2 && loaded[0].connection_type == "Mirror" &&
                loaded[0].last_connected_str == "2023-11-14 22:18:20" &&
                loaded[1].client_name == "Laptop-B",
                "LoadHostClientHistory restores exact unique entries & timestamps");
    OMNI_CHECK(ClearHostClientHistory(hist_path), "ClearHostClientHistory succeeds");
    OMNI_CHECK(LoadHostClientHistory(hist_path).empty(), "Cleared client history loads empty");
    DeleteFileA(hist_path.c_str());

    // Self-beacon suppression for LAN auto-discovery
    std::vector<std::string> self_ips = { "192.168.1.138", "10.0.0.5" };
    OMNI_CHECK(IsSelfHostBeacon("OMNI-CLIENT", "192.168.1.138", "omni-client", self_ips),
                "Same machine hostname/IP must be filtered as self");
    OMNI_CHECK(IsSelfHostBeacon("OTHER-ALIAS", "192.168.1.138", "OMNI-CLIENT", self_ips),
                "Different hostname with same local IP must be filtered as self");
    OMNI_CHECK(IsSelfHostBeacon("OTHER-ALIAS", "127.0.0.1", "OMNI-CLIENT", self_ips),
                "Loopback beacon must be filtered as self");
    OMNI_CHECK(!IsSelfHostBeacon("OMNI-HOST", "192.168.1.101", "OMNI-CLIENT", self_ips),
                "Remote LAN host must NOT be filtered as self");
}

void TestUnifiedHostLoggerAndOverride() {
    using omni::common::Logger;

    char tmp_dir[MAX_PATH] = {};
    GetTempPathA(MAX_PATH, tmp_dir);
    std::string test_dir = std::string(tmp_dir) + "omni_rd_logger_test_" + std::to_string(GetCurrentProcessId());
    std::error_code ec;
    std::filesystem::remove_all(test_dir, ec);

    char prev_buf[MAX_PATH] = {};
    DWORD prev_len = GetEnvironmentVariableA("OMNI_RD_LOG_DIR", prev_buf, MAX_PATH);
    SetEnvironmentVariableA("OMNI_RD_LOG_DIR", test_dir.c_str());

    std::string expected_log = test_dir + "\\omni_host.log";
    Logger::Instance().Init("omni_host", /*single_log_file=*/true);
    OMNI_CHECK(Logger::Instance().GetCurrentLogPath() == expected_log,
                "OMNI_RD_LOG_DIR override must direct unified log to custom test directory");
    OMNI_LOG_INFO("Logger session #1 line");
    Logger::Instance().Shutdown();

    Logger::Instance().Init("omni_host", /*single_log_file=*/true);
    OMNI_LOG_INFO("Logger session #2 line");
    Logger::Instance().Shutdown();

    FILE* fp = nullptr;
    fopen_s(&fp, expected_log.c_str(), "rb");
    OMNI_CHECK(fp != nullptr, "Unified omni_host.log must exist and be readable");
    std::string content;
    if (fp) {
        char buf[512];
        while (size_t n = std::fread(buf, 1, sizeof(buf), fp)) {
            content.append(buf, n);
        }
        std::fclose(fp);
    }
    OMNI_CHECK(content.find("Logger session #1 line") != std::string::npos,
                "Unified log must preserve session #1 lines across restarts");
    OMNI_CHECK(content.find("Logger session #2 line") != std::string::npos,
                "Unified log must append session #2 lines into same file");

    if (prev_len > 0) {
        SetEnvironmentVariableA("OMNI_RD_LOG_DIR", prev_buf);
    } else {
        SetEnvironmentVariableA("OMNI_RD_LOG_DIR", nullptr);
    }
    std::filesystem::remove_all(test_dir, ec);
}

void TestLauncherDialogResizeLayout() {
    using Dlg = omni::client::ClientLauncherDialog;

    auto lay_small = Dlg::ComputeDialogLayout(640, 480);
    OMNI_CHECK(lay_small.cw == Dlg::kMinWinW && lay_small.ch == Dlg::kMinWinH,
                "ComputeDialogLayout must clamp sizes below kMinWinW/kMinWinH");

    auto lay_min = Dlg::ComputeDialogLayout(Dlg::kMinWinW, Dlg::kMinWinH);
    auto lay_mid = Dlg::ComputeDialogLayout(1120, 820);
    auto lay_big = Dlg::ComputeDialogLayout(1920, 1080);

    OMNI_CHECK(lay_min.h_card1l.left == lay_min.main_x && lay_min.h_card1l.right == lay_min.main_r,
                "Saved Host Profiles card must span full main panel width");
    OMNI_CHECK(lay_mid.main_w > lay_min.main_w && lay_big.main_w > lay_mid.main_w,
                "Main panel width must scale monotonically as window widens");
    OMNI_CHECK((lay_mid.h_card1l.bottom - lay_mid.h_card1l.top) >
                (lay_min.h_card1l.bottom - lay_min.h_card1l.top),
                "Saved/LAN list cards must expand vertically as height increases");
    OMNI_CHECK((lay_big.hs_card3.bottom - lay_big.hs_card3.top) >
                (lay_mid.hs_card3.bottom - lay_mid.hs_card3.top),
                "Host history card must expand vertically with window height");
    OMNI_CHECK((lay_big.s_card3.bottom - lay_big.s_card3.top) >
                (lay_mid.s_card3.bottom - lay_mid.s_card3.top),
                "Settings developer card must expand vertically with window height");
    OMNI_CHECK((lay_big.l_card1.bottom - lay_big.l_card1.top) >
                (lay_mid.l_card1.bottom - lay_mid.l_card1.top) &&
                (lay_big.l_card2.bottom - lay_big.l_card2.top) >
                (lay_mid.l_card2.bottom - lay_mid.l_card2.top) &&
                lay_mid.l_card2.top > lay_mid.l_card1.bottom,
                "Split Logs tab cards (Connection Log + Live Logs) must not overlap and must expand vertically");
    OMNI_CHECK(lay_big.side_card.bottom < lay_big.ch &&
                lay_big.footer_y < lay_big.ch &&
                lay_big.h_card3.bottom < lay_big.footer_y,
                "Sidebar, footer, and Connect bottom card must stay cleanly within client bounds");

    // Per-monitor DPI scaling (150% = 144 DPI, 200% = 192 DPI)
    OMNI_CHECK(omni::common::ScaleDpi(100, 96) == 100, "ScaleDpi at 100% DPI must be 1:1");
    OMNI_CHECK(omni::common::ScaleDpi(100, 144) == 150, "ScaleDpi at 150% DPI must scale by 1.5x");
    OMNI_CHECK(omni::common::ScaleDpi(100, 192) == 200, "ScaleDpi at 200% DPI must scale by 2.0x");
    OMNI_CHECK(omni::common::UnscaleDpi(200, 192) == 100, "UnscaleDpi must round-trip physical pixels to DIPs");

    auto lay_150 = Dlg::ComputeDialogLayout(omni::common::ScaleDpi(Dlg::kMinWinW, 144),
                                            omni::common::ScaleDpi(Dlg::kMinWinH, 144), 144);
    auto lay_200 = Dlg::ComputeDialogLayout(omni::common::ScaleDpi(Dlg::kMinWinW, 192),
                                            omni::common::ScaleDpi(Dlg::kMinWinH, 192), 192);
    OMNI_CHECK(lay_150.sidebar_w == omni::common::ScaleDpi(Dlg::kSidebarW, 144) &&
                lay_200.sidebar_w == omni::common::ScaleDpi(Dlg::kSidebarW, 192),
                "Sidebar width must scale with Windows monitor DPI");
    OMNI_CHECK(lay_150.top_bar_h == omni::common::ScaleDpi(Dlg::kTopBarH, 144) &&
                lay_200.top_bar_h == omni::common::ScaleDpi(Dlg::kTopBarH, 192),
                "Top bar height must scale with Windows monitor DPI");
    OMNI_CHECK(lay_150.h_card1l.bottom < lay_150.h_card2.top &&
                lay_200.h_card1l.bottom < lay_200.h_card2.top,
                "Scaled cards must preserve non-overlapping margins at 150% and 200% DPI");
    OMNI_CHECK(lay_200.side_card.bottom < lay_200.ch &&
                lay_200.footer_y < lay_200.ch &&
                lay_200.h_card3.bottom < lay_200.footer_y,
                "Scaled layout at 200% DPI must remain inside client bounds");
}

void TestVirtualWebcamAndProtocol() {
    using namespace omni::common;
    using namespace omni::host;

    char prev_vcam_env[MAX_PATH] = {};
    DWORD prev_vcam_len = GetEnvironmentVariableA("OMNI_RD_VCAM_TEST_FILE", prev_vcam_env, MAX_PATH);
    std::filesystem::path test_vcam_file =
        std::filesystem::temp_directory_path() / ("OmniRD_TestVCam_" + std::to_string(GetCurrentProcessId()) + ".bin");
    std::error_code vcam_ec;
    std::filesystem::remove(test_vcam_file, vcam_ec);
    SetEnvironmentVariableA("OMNI_RD_VCAM_TEST_FILE", test_vcam_file.string().c_str());

    OMNI_CHECK(kOmniVCamShmMagic == 0x4F43414Du, "VCam shared memory magic must equal OCAM");
    OMNI_CHECK(sizeof(SharedWebcamFrameBuffer) > kOmniVCamMaxWidth * kOmniVCamMaxHeight * 4,
                "SharedWebcamFrameBuffer must hold full 720p BGRA32 frame");

    // 1. Test WIC JPEG encoding + HostPeripheralManager::OnWebcamFragment reassembly (out-of-order)
    HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::vector<uint8_t> jpeg_bytes;
    {
        Microsoft::WRL::ComPtr<IWICImagingFactory> fac;
        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac));
        OMNI_CHECK(SUCCEEDED(hr) && fac, "WIC factory must initialize");
        if (SUCCEEDED(hr) && fac) {
            constexpr uint32_t w = 320, h = 240;
            std::vector<uint8_t> bgr24(w * h * 3, 0);
            for (uint32_t y = 0; y < h; ++y) {
                for (uint32_t x = 0; x < w; ++x) {
                    size_t idx = (static_cast<size_t>(y) * w + x) * 3;
                    bgr24[idx + 0] = 40;
                    bgr24[idx + 1] = 220;
                    bgr24[idx + 2] = 60;
                }
            }
            Microsoft::WRL::ComPtr<IStream> strm;
            CreateStreamOnHGlobal(nullptr, TRUE, &strm);
            Microsoft::WRL::ComPtr<IWICBitmapEncoder> enc;
            Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> frm;
            fac->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &enc);
            enc->Initialize(strm.Get(), WICBitmapEncoderNoCache);
            enc->CreateNewFrame(&frm, nullptr);
            frm->Initialize(nullptr);
            frm->SetSize(w, h);
            WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
            HRESULT hr_pf = frm->SetPixelFormat(&pf);
            OMNI_CHECK(SUCCEEDED(hr_pf) && pf == GUID_WICPixelFormat24bppBGR, "WIC JPEG encoder must accept 24bppBGR");
            HRESULT hr_wp = frm->WritePixels(h, w * 3, w * h * 3, bgr24.data());
            OMNI_CHECK(SUCCEEDED(hr_wp), "WIC JPEG WritePixels must succeed");
            frm->Commit();
            enc->Commit();
            STATSTG st = {};
            strm->Stat(&st, STATFLAG_NONAME);
            LARGE_INTEGER z = {};
            strm->Seek(z, STREAM_SEEK_SET, nullptr);
            jpeg_bytes.resize(static_cast<size_t>(st.cbSize.QuadPart));
            ULONG rd = 0;
            strm->Read(jpeg_bytes.data(), static_cast<ULONG>(jpeg_bytes.size()), &rd);
        }
    }
    OMNI_CHECK(!jpeg_bytes.empty(), "WIC JPEG test frame must encode to non-empty buffer");

    // Host peripheral manager writes shared memory sink & tests fragment reassembly + stop packet
    HostPeripheralManager mgr;
    mgr.Initialize();

    uint16_t frags = static_cast<uint16_t>((jpeg_bytes.size() + omni::MAX_UDP_PAYLOAD_SIZE - 1) / omni::MAX_UDP_PAYLOAD_SIZE);
    OMNI_CHECK(frags >= 1, "Encoded JPEG must span >= 1 UDP fragment");
    for (uint16_t f = frags; f > 0; --f) {
        uint16_t idx = f - 1;
        size_t off = static_cast<size_t>(idx) * omni::MAX_UDP_PAYLOAD_SIZE;
        size_t len = (std::min)(omni::MAX_UDP_PAYLOAD_SIZE, jpeg_bytes.size() - off);
        omni::WebcamFragmentHeader hdr = {};
        hdr.msg_type = omni::INPUT_MSG_WEBCAM_FRAGMENT;
        hdr.pixel_format = 2; // JPEG
        hdr.width = 320;
        hdr.height = 240;
        hdr.frame_id = 77;
        hdr.fragment_idx = idx;
        hdr.total_fragments = frags;
        hdr.client_time_us = 123456789ULL;
        mgr.OnWebcamFragment(hdr, jpeg_bytes.data() + off, len);
    }
    OMNI_CHECK(mgr.WaitForWebcamDecodeIdle(1500), "Background Host webcam JPEG decode worker must finish promptly");
    OMNI_CHECK(mgr.GetWebcamFrames() == 1, "Out-of-order JPEG webcam fragments must decode & publish frame");

    HANDLE hFile = INVALID_HANDLE_VALUE;
    HANDLE hMap = OpenSharedWebcamMappingForRead(&hFile);
    OMNI_CHECK(hMap != nullptr, "Virtual Webcam shared memory mapping must be openable for read");
    if (hMap) {
        const auto* view = static_cast<const SharedWebcamFrameBuffer*>(
            MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, sizeof(SharedWebcamFrameBuffer)));
        OMNI_CHECK(view != nullptr, "Must map SharedWebcamFrameBuffer view");
        if (view) {
            OMNI_CHECK(view->magic == kOmniVCamShmMagic, "Shared buffer magic must match");
            OMNI_CHECK(view->active == 1, "Shared buffer must mark active=1 after live frame");
            OMNI_CHECK(view->width == 320 && view->height == 240, "Shared buffer dimensions must equal 320x240");
            OMNI_CHECK(view->pixels[1] > 180, "Decoded BGRA pixel green channel must be preserved");
            UnmapViewOfFile(view);
        }
        CloseHandle(hMap);
    }
    if (hFile != INVALID_HANDLE_VALUE) CloseHandle(hFile);

    // Send stop packet -> active must transition to 0
    omni::WebcamFragmentHeader stop_hdr = {};
    stop_hdr.msg_type = omni::INPUT_MSG_WEBCAM_FRAGMENT;
    stop_hdr.pixel_format = 255;
    stop_hdr.total_fragments = 1;
    mgr.OnWebcamFragment(stop_hdr, nullptr, 0);
    OMNI_CHECK(!mgr.IsWebcamConsumerActive(), "Webcam consumer must be inactive when no app is streaming");

    // 2. Verify omni_vcam.dll COM Media Source & on-demand consumer signaling directly in-proc
    char exe_dir[MAX_PATH] = {};
    if (GetModuleFileNameA(nullptr, exe_dir, MAX_PATH)) {
        if (char* sl = std::strrchr(exe_dir, '\\')) *(sl + 1) = '\0';
        std::string vcam_dll = std::string(exe_dir) + "omni_vcam.dll";
        HMODULE hVCam = LoadLibraryExA(vcam_dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (hVCam) {
            using PfnDllGetClassObject = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, LPVOID*);
            auto pGetCF = reinterpret_cast<PfnDllGetClassObject>(GetProcAddress(hVCam, "DllGetClassObject"));
            OMNI_CHECK(pGetCF != nullptr, "omni_vcam.dll must export DllGetClassObject");
            if (pGetCF) {
                Microsoft::WRL::ComPtr<IClassFactory> cf;
                HRESULT hcf = pGetCF(CLSID_OmniRDVirtualCamSource, IID_IClassFactory, &cf);
                OMNI_CHECK(SUCCEEDED(hcf) && cf, "DllGetClassObject must return class factory");
                if (cf) {
                    Microsoft::WRL::ComPtr<IMFActivate> act;
                    HRESULT hact = cf->CreateInstance(nullptr, __uuidof(IMFActivate), &act);
                    OMNI_CHECK(SUCCEEDED(hact) && act, "Class factory must instantiate IMFActivate for FrameServer");
                    Microsoft::WRL::ComPtr<IMFMediaSourceEx> src;
                    HRESULT hsrc = act ? act->ActivateObject(__uuidof(IMFMediaSourceEx), &src)
                                       : cf->CreateInstance(nullptr, __uuidof(IMFMediaSourceEx), &src);
                    OMNI_CHECK(SUCCEEDED(hsrc) && src, "IMFActivate::ActivateObject must instantiate IMFMediaSourceEx");
                    // Regression check for 0xC00D3E85 (MF_E_SHUTDOWN): FrameServer releases IMFActivate right after
                    // ActivateObject() while keeping IMFMediaSourceEx alive; destroying IMFActivate MUST NOT shutdown src!
                    act.Reset();
                    if (src) {
                        Microsoft::WRL::ComPtr<IMFPresentationDescriptor> pd;
                        HRESULT hpd = src->CreatePresentationDescriptor(&pd);
                        OMNI_CHECK(SUCCEEDED(hpd) && pd, "MediaSource must create PresentationDescriptor");
                        DWORD dwChars = 0;
                        src->GetCharacteristics(&dwChars);
                        OMNI_CHECK((dwChars & MFMEDIASOURCE_IS_LIVE) != 0, "Virtual camera source must report MFMEDIASOURCE_IS_LIVE");
                        Microsoft::WRL::ComPtr<IMFSampleAllocatorControl> alloc_ctrl;
                        HRESULT ha = src->QueryInterface(__uuidof(IMFSampleAllocatorControl), &alloc_ctrl);
                        DWORD in_sid = 99;
                        MFSampleAllocatorUsage usage = MFSampleAllocatorUsage_DoesNotAllocate;
                        OMNI_CHECK(SUCCEEDED(ha) && alloc_ctrl &&
                                    SUCCEEDED(alloc_ctrl->GetAllocatorUsage(0, &in_sid, &usage)) &&
                                    usage == MFSampleAllocatorUsage_UsesProvidedAllocator,
                                    "Virtual camera source must expose IMFSampleAllocatorControl for FrameServer preview");
                        if (SUCCEEDED(hpd) && pd) {
                            BOOL sd_sel = FALSE;
                            Microsoft::WRL::ComPtr<IMFStreamDescriptor> sd;
                            Microsoft::WRL::ComPtr<IMFMediaTypeHandler> mth;
                            DWORD mt_cnt = 0;
                            bool has_1080p = false, has_720p = false, has_480p = false, has_360p = false;
                            bool has_nv12 = false, has_yuy2 = false, has_rgb32 = false;
                            Microsoft::WRL::ComPtr<IMFMediaType> yuy2_720p_mt;
                            if (SUCCEEDED(pd->GetStreamDescriptorByIndex(0, &sd_sel, &sd)) && sd &&
                                SUCCEEDED(sd->GetMediaTypeHandler(&mth)) && mth &&
                                SUCCEEDED(mth->GetMediaTypeCount(&mt_cnt))) {
                                for (DWORD mi = 0; mi < mt_cnt; ++mi) {
                                    Microsoft::WRL::ComPtr<IMFMediaType> mt;
                                    UINT32 mw = 0, mh = 0;
                                    GUID msub = GUID_NULL;
                                    if (SUCCEEDED(mth->GetMediaTypeByIndex(mi, &mt)) && mt &&
                                        SUCCEEDED(MFGetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, &mw, &mh))) {
                                        mt->GetGUID(MF_MT_SUBTYPE, &msub);
                                        if (mw == 1920 && mh == 1080) has_1080p = true;
                                        if (mw == 1280 && mh == 720)  has_720p = true;
                                        if (mw == 640  && mh == 480)  has_480p = true;
                                        if (mw == 640  && mh == 360)  has_360p = true;
                                        if (msub == MFVideoFormat_NV12)  has_nv12 = true;
                                        if (msub == MFVideoFormat_YUY2)  has_yuy2 = true;
                                        if (msub == MFVideoFormat_RGB32) has_rgb32 = true;
                                        if (msub == MFVideoFormat_YUY2 && mw == 1280 && mh == 720 && !yuy2_720p_mt) {
                                            yuy2_720p_mt = mt;
                                        }
                                    }
                                }
                            }
                            OMNI_CHECK(mt_cnt >= 21 && has_1080p && has_720p && has_480p && has_360p &&
                                        has_nv12 && has_yuy2 && has_rgb32 && yuy2_720p_mt != nullptr,
                                        "Omni RD Virtual Webcam must advertise NV12, YUY2, and RGB32 across 1080p/720p/480p/360p");

                            // pd defaults to raw_types[0] (1920x1080 NV12); verify Start delivers full 1080p NV12 sample
                            PROPVARIANT var;
                            PropVariantInit(&var);
                            HRESULT hst = src->Start(pd.Get(), nullptr, &var);
                            OMNI_CHECK(SUCCEEDED(hst), "IMFMediaSourceEx::Start must succeed at 1080p");
                            OMNI_CHECK(mgr.IsWebcamConsumerActive(), "Virtual camera Start must signal active consumer demand");
                            // Pull MENewStream + MEStreamStarted / MEMediaSample
                            Microsoft::WRL::ComPtr<IMFMediaStream> stream;
                            for (int i = 0; i < 4 && !stream; ++i) {
                                Microsoft::WRL::ComPtr<IMFMediaEvent> ev;
                                if (SUCCEEDED(src->GetEvent(0, &ev)) && ev) {
                                    MediaEventType met = MEUnknown;
                                    ev->GetType(&met);
                                    if (met == MENewStream) {
                                        PROPVARIANT ev_val;
                                        PropVariantInit(&ev_val);
                                        if (SUCCEEDED(ev->GetValue(&ev_val)) && ev_val.vt == VT_UNKNOWN && ev_val.punkVal) {
                                            ev_val.punkVal->QueryInterface(__uuidof(IMFMediaStream), &stream);
                                        }
                                        PropVariantClear(&ev_val);
                                    }
                                }
                            }
                            OMNI_CHECK(stream != nullptr, "MediaSource Start must emit MENewStream with IMFMediaStream");
                            if (stream) {
                                HRESULT hrs = stream->RequestSample(nullptr);
                                OMNI_CHECK(SUCCEEDED(hrs), "IMFMediaStream::RequestSample must succeed");
                                bool got_sample = false;
                                DWORD got_sample_len = 0;
                                for (int i = 0; i < 6 && !got_sample; ++i) {
                                    Microsoft::WRL::ComPtr<IMFMediaEvent> sev;
                                    if (SUCCEEDED(stream->GetEvent(0, &sev)) && sev) {
                                        MediaEventType smet = MEUnknown;
                                        sev->GetType(&smet);
                                        if (smet == MEMediaSample) {
                                            PROPVARIANT sval;
                                            PropVariantInit(&sval);
                                            if (SUCCEEDED(sev->GetValue(&sval)) && sval.vt == VT_UNKNOWN && sval.punkVal) {
                                                Microsoft::WRL::ComPtr<IMFSample> smp;
                                                if (SUCCEEDED(sval.punkVal->QueryInterface(__uuidof(IMFSample), &smp)) && smp) {
                                                    DWORD total_len = 0;
                                                    smp->GetTotalLength(&total_len);
                                                    got_sample_len = total_len;
                                                    got_sample = (total_len > 0);
                                                }
                                            }
                                            PropVariantClear(&sval);
                                        }
                                    }
                                }
                                OMNI_CHECK(got_sample && got_sample_len == (1920u * 1080u * 3u / 2u),
                                            "Virtual camera stream at 1080p must deliver full 1920x1080 NV12 IMFSample (not clamped to 640x480)");

                                // Verify IMFMediaSource2::SetMediaType (YUY2 720p) + IMFMediaStream2::SetStreamState
                                Microsoft::WRL::ComPtr<IMFMediaSource2> src2;
                                Microsoft::WRL::ComPtr<IMFMediaStream2> stream2;
                                OMNI_CHECK(SUCCEEDED(src.As(&src2)) && src2, "Virtual camera must implement IMFMediaSource2 for FrameServer/Teams");
                                OMNI_CHECK(SUCCEEDED(stream.As(&stream2)) && stream2, "Virtual camera stream must implement IMFMediaStream2 for FrameServer/Teams");
                                if (src2 && stream2 && yuy2_720p_mt) {
                                    MF_STREAM_STATE st_state = MF_STREAM_STATE_STOPPED;
                                    OMNI_CHECK(SUCCEEDED(stream2->GetStreamState(&st_state)) && st_state == MF_STREAM_STATE_RUNNING,
                                                "Active stream must report MF_STREAM_STATE_RUNNING");
                                    OMNI_CHECK(SUCCEEDED(src2->SetMediaType(0, yuy2_720p_mt.Get())),
                                                "IMFMediaSource2::SetMediaType must accept 1280x720 YUY2");
                                    OMNI_CHECK(SUCCEEDED(stream->RequestSample(nullptr)),
                                                "RequestSample must succeed after switching to 720p YUY2");
                                    bool got_yuy2 = false;
                                    DWORD yuy2_len = 0;
                                    for (int i = 0; i < 8 && !got_yuy2; ++i) {
                                        Microsoft::WRL::ComPtr<IMFMediaEvent> sev;
                                        if (SUCCEEDED(stream->GetEvent(0, &sev)) && sev) {
                                            MediaEventType smet = MEUnknown;
                                            sev->GetType(&smet);
                                            if (smet == MEMediaSample) {
                                                PROPVARIANT sval;
                                                PropVariantInit(&sval);
                                                if (SUCCEEDED(sev->GetValue(&sval)) && sval.vt == VT_UNKNOWN && sval.punkVal) {
                                                    Microsoft::WRL::ComPtr<IMFSample> smp;
                                                    if (SUCCEEDED(sval.punkVal->QueryInterface(__uuidof(IMFSample), &smp)) && smp) {
                                                        smp->GetTotalLength(&yuy2_len);
                                                        got_yuy2 = (yuy2_len == 1280u * 720u * 2u);
                                                    }
                                                }
                                                PropVariantClear(&sval);
                                            }
                                        }
                                    }
                                    OMNI_CHECK(got_yuy2, "Virtual camera switched to 720p YUY2 must deliver exact 1280x720x2 byte YUY2 sample");

                                    OMNI_CHECK(SUCCEEDED(stream2->SetStreamState(MF_STREAM_STATE_PAUSED)),
                                                "SetStreamState(PAUSED) must succeed");
                                    OMNI_CHECK(SUCCEEDED(stream2->GetStreamState(&st_state)) && st_state == MF_STREAM_STATE_PAUSED,
                                                "Paused stream must report MF_STREAM_STATE_PAUSED");
                                    OMNI_CHECK(SUCCEEDED(stream2->SetStreamState(MF_STREAM_STATE_RUNNING)),
                                                "SetStreamState(RUNNING) from PAUSED must succeed");
                                }
                            }
                            src->Stop();
                            OMNI_CHECK(!mgr.IsWebcamConsumerActive(), "Virtual camera Stop must clear active consumer demand");
                        }
                        src->Shutdown();
                    }

                    // Regression check for Teams probe -> Shutdown -> preview re-activation on the SAME IMFActivate:
                    // ActivateObject() must transparently create a fresh MediaSource instead of returning MF_E_SHUTDOWN!
                    {
                        Microsoft::WRL::ComPtr<IMFActivate> act2;
                        OMNI_CHECK(SUCCEEDED(cf->CreateInstance(nullptr, __uuidof(IMFActivate), &act2)) && act2,
                                    "Class factory must instantiate reusable IMFActivate");
                        if (act2) {
                            Microsoft::WRL::ComPtr<IMFMediaSourceEx> s1, s2;
                            OMNI_CHECK(SUCCEEDED(act2->ActivateObject(__uuidof(IMFMediaSourceEx), &s1)) && s1,
                                        "First ActivateObject on IMFActivate must succeed");
                            s1->Shutdown();
                            s1.Reset();
                            OMNI_CHECK(SUCCEEDED(act2->ActivateObject(__uuidof(IMFMediaSourceEx), &s2)) && s2,
                                        "Second ActivateObject after prior source Shutdown must recreate fresh source");
                            Microsoft::WRL::ComPtr<IMFPresentationDescriptor> pd2;
                            OMNI_CHECK(s2 && SUCCEEDED(s2->CreatePresentationDescriptor(&pd2)) && pd2,
                                        "Reactivated MediaSource must NOT return MF_E_SHUTDOWN (0xC00D3E85)");
                            OMNI_CHECK(SUCCEEDED(act2->ShutdownObject()),
                                        "IMFActivate::ShutdownObject must succeed");
                        }
                    }
                }
            }
            FreeLibrary(hVCam);
        }
    }

    // 3. Verify OS MFEnumDeviceSources + FrameServer SourceReader streaming against "Omni RD Virtual Webcam"
    {
        Microsoft::WRL::ComPtr<IMFAttributes> enum_attrs;
        if (SUCCEEDED(MFCreateAttributes(&enum_attrs, 1)) && enum_attrs) {
            enum_attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
            IMFActivate** devices = nullptr;
            UINT32 count = 0;
            HRESULT he = MFEnumDeviceSources(enum_attrs.Get(), &devices, &count);
            bool found_omni_vcam = false;
            IMFActivate* omni_act = nullptr;
            if (SUCCEEDED(he) && devices) {
                for (UINT32 i = 0; i < count; ++i) {
                    WCHAR* fname = nullptr;
                    UINT32 flen = 0;
                    if (SUCCEEDED(devices[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &fname, &flen)) && fname) {
                        if (wcsstr(fname, kOmniVCamFriendlyNameW) != nullptr) {
                            found_omni_vcam = true;
                            if (!omni_act) {
                                omni_act = devices[i];
                                omni_act->AddRef();
                            }
                        }
                        CoTaskMemFree(fname);
                    }
                    devices[i]->Release();
                }
                CoTaskMemFree(devices);
            }
            std::printf("[TestVCam] MFEnumDeviceSources count=%u found_omni_vcam=%d has_local_vcam=%d\n",
                        count, found_omni_vcam ? 1 : 0, mgr.HasActiveVirtualCamera() ? 1 : 0);
            if (mgr.HasActiveVirtualCamera()) {
                OMNI_CHECK(found_omni_vcam, "Windows MFEnumDeviceSources must expose 'Omni RD Virtual Webcam' when Virtual Camera is started");
            }
            if (omni_act && mgr.HasActiveVirtualCamera()) {
                Microsoft::WRL::ComPtr<IMFMediaSource> os_src;
                HRESULT hact_os = omni_act->ActivateObject(__uuidof(IMFMediaSource), &os_src);
                std::printf("[TestVCam] OS ActivateObject hr=0x%08lX\n", static_cast<unsigned long>(hact_os));
                if (SUCCEEDED(hact_os) && os_src) {
                    Microsoft::WRL::ComPtr<IMFSourceReader> reader;
                    HRESULT hr_sr = MFCreateSourceReaderFromMediaSource(os_src.Get(), nullptr, &reader);
                    std::printf("[TestVCam] MFCreateSourceReader hr=0x%08lX\n", static_cast<unsigned long>(hr_sr));
                    if (SUCCEEDED(hr_sr) && reader) {
                        bool got_os_frame = false;
                        for (int r = 0; r < 5; ++r) {
                            DWORD sidx = 0, sflags = 0;
                            LONGLONG ts = 0;
                            Microsoft::WRL::ComPtr<IMFSample> smp;
                            HRESULT hr_rd = reader->ReadSample(
                                static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, &sidx, &sflags, &ts, &smp);
                            DWORD len = 0;
                            if (smp) smp->GetTotalLength(&len);
                            std::printf("[TestVCam] FrameServer ReadSample[%d] hr=0x%08lX flags=0x%lX len=%lu\n",
                                        r, static_cast<unsigned long>(hr_rd), static_cast<unsigned long>(sflags), len);
                            if (SUCCEEDED(hr_rd) && len > 0) {
                                got_os_frame = true;
                                break;
                            }
                        }
                        OMNI_CHECK(got_os_frame, "Windows FrameServer must deliver at least one non-empty frame from Omni RD Virtual Webcam");
                    }
                    os_src->Shutdown();
                }
                omni_act->Release();
            }
        }
    }

    // Universal webcam format scoring checks (supports any webcam: raw YUV/RGB preferred over MJPG, MJPG-only still supported)
    {
        using namespace omni::common;
        int s_mjpg = ScoreWebcamCandidateSpec(WebcamRawKind::Mjpg, 640, 480, 30, 1);
        int s_nv12 = ScoreWebcamCandidateSpec(WebcamRawKind::PlanarYuv, 640, 480, 30, 1);
        int s_yuy2 = ScoreWebcamCandidateSpec(WebcamRawKind::PackedYuv, 640, 480, 30, 1);
        int s_rgb  = ScoreWebcamCandidateSpec(WebcamRawKind::PackedRgb, 640, 480, 30, 1);
        int s_1080_nv12 = ScoreWebcamCandidateSpec(WebcamRawKind::PlanarYuv, 1920, 1080, 30, 1);
        int s_small_rgb = ScoreWebcamCandidateSpec(WebcamRawKind::PackedRgb, 160, 120, 30, 1);
        OMNI_CHECK(s_rgb < s_nv12 && s_nv12 < s_yuy2 && s_yuy2 < s_mjpg,
                    "Webcam format selector must prefer raw RGB/NV12/YUY2 over MJPG so any webcam avoids broken MJPG blit");
        OMNI_CHECK(s_1080_nv12 < s_mjpg,
                    "Raw 1080p NV12 must still beat MJPG 640x480 before MJPG fallback");
        OMNI_CHECK(s_small_rgb < s_mjpg || s_small_rgb > 0,
                    "Small raw webcam modes (<320x240) remain selectable when no larger raw mode exists");
        int s_1080_mjpg = ScoreWebcamCandidateSpec(WebcamRawKind::Mjpg, 1920, 1080, 30, 1);
        int s_720_nv12  = ScoreWebcamCandidateSpec(WebcamRawKind::PlanarYuv, 1280, 720, 30, 1);
        int s_720_mjpg  = ScoreWebcamCandidateSpec(WebcamRawKind::Mjpg, 1280, 720, 30, 1);
        OMNI_CHECK(s_720_nv12 < s_1080_nv12 && s_720_nv12 < s_720_mjpg,
                    "Native 720p NV12 must beat 1080p NV12 and 720p MJPG to match Virtual Webcam default & prevent 60 Mbps saturation");
        OMNI_CHECK(s_720_mjpg < s_1080_mjpg && s_720_mjpg < s_yuy2,
                    "720p MJPG must beat 1080p MJPG and 480p YUY2");
        OMNI_CHECK(s_1080_mjpg < s_yuy2,
                    "Full-HD 1080p 30fps MJPG must beat capped 640x480 YUY2 so HD webcams use full resolution");
        OMNI_CHECK(s_1080_nv12 < s_1080_mjpg,
                    "Raw 1080p NV12 must beat 1080p MJPG when both exist at 30fps");
    }
    mgr.Shutdown();
    if (prev_vcam_len > 0) {
        SetEnvironmentVariableA("OMNI_RD_VCAM_TEST_FILE", prev_vcam_env);
    } else {
        SetEnvironmentVariableA("OMNI_RD_VCAM_TEST_FILE", nullptr);
    }
    std::filesystem::remove(test_vcam_file, vcam_ec);
    if (SUCCEEDED(hr_co)) CoUninitialize();
}

void TestDisplayMigrationMapping() {
    using namespace omni::common;

    OMNI_CHECK(SelectTargetMonitorOrdinal(0, 2) == 0, "Monitor 0 stays on Monitor 0");
    OMNI_CHECK(SelectTargetMonitorOrdinal(1, 2) == 1, "Monitor 1 restores onto physical Monitor 1");
    OMNI_CHECK(SelectTargetMonitorOrdinal(2, 2) == 1, "Monitor 2 clamps cleanly to last physical monitor");
    OMNI_CHECK(SelectTargetMonitorOrdinal(1, 1) == 0, "Single physical monitor fallback maps to 0");

    // 1) Matching resolution on Monitor #1 (1920,0..3840,1032): exact 1:1 restoration
    DisplayWorkRect src_mon1{ 1920, 0, 3840, 1032 };
    DisplayWorkRect dst_mon1{ 1920, 0, 3840, 1032 };
    DisplayWorkRect win1{ 2120, 120, 3020, 820 };
    auto m1 = ComputeMigratedWindowPlacement(src_mon1, dst_mon1, win1, win1, false, true);
    OMNI_CHECK(m1.x == 2120 && m1.y == 120 && m1.w == 900 && m1.h == 700,
                "Matching resolution Monitor #1 window must restore at exact (2120,120) 900x700");

    // 2) Cross-resolution restoration from 1280x680 virtual monitor #1 to negative-left physical monitor (-1920,0..0,1032)
    DisplayWorkRect src_720p{ 1280, 0, 2560, 680 };
    DisplayWorkRect dst_left{ -1920, 0, 0, 1032 };
    DisplayWorkRect right_half{ 1920, 0, 2540, 660 };
    auto m2 = ComputeMigratedWindowPlacement(src_720p, dst_left, right_half, right_half, false, false);
    OMNI_CHECK(m2.x >= -970 && m2.x < 0 && m2.w == 620 && (m2.x + m2.w) <= 0,
                "Scaled window from 720p virtual Monitor #1 stays proportionally on negative-left physical Monitor #1");

    // 3) Maximized window uses normal_rect dimensions & remains within target physical monitor bounds
    DisplayWorkRect max_outer{ 1912, -8, 3848, 1040 };
    DisplayWorkRect normal_mon1{ 2050, 80, 3250, 880 };
    auto m3 = ComputeMigratedWindowPlacement(src_mon1, dst_mon1, max_outer, normal_mon1, true, true);
    OMNI_CHECK(m3.x == 2050 && m3.y == 80 && m3.w == 1200 && m3.h == 800,
                "Maximized window restores normal rect cleanly inside physical Monitor #1 before maximizing");

    // 4) Virtual display DPI step calculation preserves desktop taskbar size
    OMNI_CHECK(ComputeTargetDpiScaleRel(120, 96, 0, -2, 4) == 1,
                "125% physical desktop (120 DPI) promotes 100% virtual display (96 DPI) by +1 step");
    OMNI_CHECK(ComputeTargetDpiScaleRel(144, 96, 0, -2, 4) == 2,
                "150% physical desktop (144 DPI) promotes 100% virtual display (96 DPI) by +2 steps");
    OMNI_CHECK(ComputeTargetDpiScaleRel(96, 96, 0, -2, 4) == 0,
                "100% physical desktop keeps 0 step offset");
    OMNI_CHECK(sizeof(omni::WebcamEnablePacket) == 4,
                "WebcamEnablePacket must be exact 4-byte wire size");

    // 5) Minimized window migration uses normal_rect (never -32000,-32000 iconic coords)
    DisplayWorkRect iconic_rect{ -32000, -32000, -31840, -31960 };
    auto m4 = ComputeMigratedWindowPlacement(src_mon1, dst_mon1, iconic_rect, normal_mon1, false, true, true);
    OMNI_CHECK(m4.x == 2050 && m4.y == 80 && m4.w == 1200 && m4.h == 800,
                "Minimized window must preserve its normal restore rect on target monitor instead of (-32000,-32000)");

    // 6) Active-session off-stream taskbar restore detection & snapping
    DisplayWorkRect streamed[2] = {
        { 0, 0, 1920, 1080 },
        { 1920, 0, 3840, 1080 },
    };
    DisplayWorkRect on_stream{ 200, 120, 1000, 720 };
    DisplayWorkRect cross_edge{ 1880, 120, 2400, 720 };
    DisplayWorkRect stranded_right{ 3900, 100, 4900, 800 };
    DisplayWorkRect stranded_left{ -1600, 100, -200, 800 };
    OMNI_CHECK(IsWindowVisibleOnAnyStreamedMonitor(on_stream, streamed, 2),
                "Window on Stream 0 must be considered visible");
    OMNI_CHECK(IsWindowVisibleOnAnyStreamedMonitor(cross_edge, streamed, 2),
                "Window straddling Stream 0/1 boundary must not be relocated during multi-mon usage");
    OMNI_CHECK(!IsWindowVisibleOnAnyStreamedMonitor(stranded_right, streamed, 2),
                "Window restored onto unstreamed physical monitor (x>=3840) must be flagged off-stream");
    OMNI_CHECK(!IsWindowVisibleOnAnyStreamedMonitor(stranded_left, streamed, 2),
                "Window restored onto negative unstreamed monitor must be flagged off-stream");
    auto snapped = SnapOffstreamWindowToWorkRect(stranded_right, { 0, 0, 1920, 1032 });
    OMNI_CHECK(snapped.x >= 0 && (snapped.x + snapped.w) <= 1920 &&
                snapped.y >= 0 && (snapped.y + snapped.h) <= 1032 &&
                snapped.w == 1000 && snapped.h == 700,
                "Snapped off-stream window must preserve size and land centered inside Stream 0 work area");

    // 7) Per-monitor Taskbar Edge & Dimension Preservation (multi-row primary + 1-row secondary)
    {
        DisplayWorkRect mon0{ 0, 0, 1920, 1080 };
        DisplayWorkRect work0{ 0, 0, 1920, 960 };
        DisplayWorkRect tray0{ 0, 960, 1920, 1080 };
        uint32_t edge0 = 0;
        long thick0 = 0;
        DetectTaskbarEdgeAndThickness(mon0, work0, &tray0, edge0, thick0);
        OMNI_CHECK(edge0 == kTaskbarEdgeBottom && thick0 == 120,
                    "Unlocked 3-row bottom taskbar (120px) must detect Bottom edge + 120px thickness");

        DisplayWorkRect vmon0{ 0, 0, 1920, 1080 };
        auto t0_same = ComputeTargetTaskbarRect(vmon0, edge0, thick0, 1920, 1080);
        OMNI_CHECK(t0_same.left == 0 && t0_same.top == 960 && t0_same.right == 1920 && t0_same.bottom == 1080,
                    "Matching 1920x1080 virtual monitor must preserve 120px taskbar rect 1:1");

        DisplayWorkRect mon1{ 1920, 0, 4480, 1440 };
        DisplayWorkRect work1{ 1920, 0, 4480, 1400 };
        uint32_t edge1 = 0;
        long thick1 = 0;
        DetectTaskbarEdgeAndThickness(mon1, work1, nullptr, edge1, thick1);
        OMNI_CHECK(edge1 == kTaskbarEdgeBottom && thick1 == 40,
                    "Work-area inset fallback must detect 1-row secondary taskbar (40px)");

        DisplayWorkRect vmon1_scaled{ 1920, 0, 3840, 1080 };
        auto t1_scaled = ComputeTargetTaskbarRect(vmon1_scaled, edge1, thick1, 2560, 1440);
        OMNI_CHECK(t1_scaled.left == 1920 && t1_scaled.right == 3840 &&
                    (t1_scaled.bottom - t1_scaled.top) == 30,
                    "Scaled secondary monitor taskbar must scale thickness proportionally cleanly");

        DisplayWorkRect left_mon{ 0, 0, 1920, 1080 };
        DisplayWorkRect left_work{ 72, 0, 1920, 1080 };
        DisplayWorkRect left_tray{ 0, 0, 72, 1080 };
        uint32_t edge_l = 99;
        long thick_l = 0;
        DetectTaskbarEdgeAndThickness(left_mon, left_work, &left_tray, edge_l, thick_l);
        OMNI_CHECK(edge_l == kTaskbarEdgeLeft && thick_l == 72,
                    "Vertical left taskbar must detect Left edge + 72px width");
        auto tl = ComputeTargetTaskbarRect(vmon0, edge_l, thick_l, 1920, 1080);
        OMNI_CHECK(tl.left == 0 && tl.top == 0 && tl.right == 72 && tl.bottom == 1080,
                    "Vertical left taskbar rect must carry over cleanly");

        // 8) Reconcile drift guard & workspace <-> screen round-trip for minimized windows
        OMNI_CHECK(!ShouldSkipDriftedMigration(true, false),
                    "Reconcile pass MUST NOT skip a Monitor 2 window that drifted onto Monitor 1");
        OMNI_CHECK(ShouldSkipDriftedMigration(true, true),
                    "Reconcile pass skips windows already verified on their exact target monitor");
        OMNI_CHECK(!ShouldSkipDriftedMigration(false, true),
                    "Primary migration pass must never skip");

        DisplayWorkRect top_tb_work{ 0, 60, 1920, 1080 };
        DisplayWorkRect mon2_scr{ 2020, 120, 3220, 920 };
        auto mon2_ws = ConvertScreenRectToWorkspaceRect(mon2_scr, top_tb_work);
        auto mon2_rt = ConvertWorkspaceRectToScreenRect(mon2_ws, top_tb_work);
        OMNI_CHECK(mon2_rt.left == mon2_scr.left && mon2_rt.top == mon2_scr.top &&
                    mon2_rt.right == mon2_scr.right && mon2_rt.bottom == mon2_scr.bottom,
                    "Workspace <-> screen coordinate round-trip must preserve Monitor 2 coordinates exactly");
    }
}

void TestCredProvAndMicSink() {
    using namespace omni;
    using namespace omni::common;
    using namespace omni::host;

    // 1. Account / Domain parsing (DOMAIN\user, user@domain.com UPN, .\user, plain user)
    std::wstring dom, usr;
    ParseCredAccountAndDomain("GAMELOFT\\terrell.eaton", "", dom, usr);
    OMNI_CHECK(dom == L"GAMELOFT" && usr == L"terrell.eaton",
                "DOMAIN\\user must split cleanly into domain='GAMELOFT' and user='terrell.eaton'");
    ParseCredAccountAndDomain("gameloft/terrell.eaton", "", dom, usr);
    OMNI_CHECK(dom == L"gameloft" && usr == L"terrell.eaton",
                "DOMAIN/user forward slash syntax must split cleanly");
    ParseCredAccountAndDomain("terrell.eaton@gameloft.com", "FALLBACK", dom, usr);
    OMNI_CHECK(dom.empty() && usr == L"terrell.eaton@gameloft.com",
                "UPN user@domain.com must clear LogonDomainName for LSA Kerberos");

    // 2. KERB_INTERACTIVE_UNLOCK_LOGON relative offset packing verification
    BYTE* raw_pack = nullptr;
    DWORD raw_sz = 0;
    HRESULT hp = PackKerbInteractiveUnlockLogon(L"GAMELOFT", L"terrell.eaton", L"S3cr3t!Pass", true, &raw_pack, &raw_sz);
    OMNI_CHECK(SUCCEEDED(hp) && raw_pack && raw_sz > sizeof(KERB_INTERACTIVE_UNLOCK_LOGON),
                "PackKerbInteractiveUnlockLogon must allocate contiguous packed buffer");
    if (SUCCEEDED(hp) && raw_pack) {
        const auto* pUnlock = reinterpret_cast<const KERB_INTERACTIVE_UNLOCK_LOGON*>(raw_pack);
        OMNI_CHECK(pUnlock->Logon.MessageType == KerbWorkstationUnlockLogon,
                    "Unlock mode must serialize KerbWorkstationUnlockLogon MessageType");
        const ULONG_PTR dom_off = reinterpret_cast<ULONG_PTR>(pUnlock->Logon.LogonDomainName.Buffer);
        const ULONG_PTR usr_off = reinterpret_cast<ULONG_PTR>(pUnlock->Logon.UserName.Buffer);
        const ULONG_PTR pwd_off = reinterpret_cast<ULONG_PTR>(pUnlock->Logon.Password.Buffer);
        OMNI_CHECK(dom_off == sizeof(KERB_INTERACTIVE_UNLOCK_LOGON),
                    "Domain string buffer must be encoded as relative offset immediately after struct");
        OMNI_CHECK(std::memcmp(raw_pack + usr_off, L"terrell.eaton", pUnlock->Logon.UserName.Length) == 0 &&
                    std::memcmp(raw_pack + pwd_off, L"S3cr3t!Pass", pUnlock->Logon.Password.Length) == 0,
                    "Packed relative offsets must match serialized username & password bytes");
        CoTaskMemFree(raw_pack);
    }

    // 3. Anti-false-kick-out unlock guard checks (UAC return & AD auto-unlock must NEVER kick same user!)
    OMNI_CHECK(!HostSessionManager::ShouldDisconnectOnLocalUnlock(true, true, false, false, false),
                "UAC Winlogon->Default return (!was_session_locked) must NOT disconnect same user");
    OMNI_CHECK(!HostSessionManager::ShouldDisconnectOnLocalUnlock(true, true, false, true, true),
                "Active AD Credential Provider auto-unlock must NOT disconnect same user");
    OMNI_CHECK(HostSessionManager::ShouldDisconnectOnLocalUnlock(true, false, true, true, true),
                "Different Windows user logging into Host console must ALWAYS disconnect");

    // 4. Verify compiled omni_credprov.dll exports COM Credential Provider and returns 0 when unarmed
    HMODULE hCp = LoadLibraryA("omni_credprov.dll");
    if (!hCp) hCp = LoadLibraryA("Release\\omni_credprov.dll");
    if (!hCp) hCp = LoadLibraryA("build\\Release\\omni_credprov.dll");
    OMNI_CHECK(hCp != nullptr, "omni_credprov.dll must load cleanly");
    if (hCp) {
        using PfnGetClass = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, void**);
        auto pGetClass = reinterpret_cast<PfnGetClass>(GetProcAddress(hCp, "DllGetClassObject"));
        OMNI_CHECK(pGetClass != nullptr, "omni_credprov.dll must export DllGetClassObject");
        if (pGetClass) {
            CLSID cp_clsid = {};
            CLSIDFromString(kOmniCredProvClsidStrW, &cp_clsid);
            Microsoft::WRL::ComPtr<IClassFactory> cf;
            HRESULT hcf = pGetClass(cp_clsid, IID_PPV_ARGS(&cf));
            OMNI_CHECK(SUCCEEDED(hcf) && cf, "DllGetClassObject must return factory for OmniRDCredProvider CLSID");
            if (SUCCEEDED(hcf) && cf) {
                Microsoft::WRL::ComPtr<ICredentialProvider> prov;
                HRESULT hpr = cf->CreateInstance(nullptr, IID_PPV_ARGS(&prov));
                OMNI_CHECK(SUCCEEDED(hpr) && prov, "CreateInstance must return ICredentialProvider");
                if (SUCCEEDED(hpr) && prov) {
                    Microsoft::WRL::ComPtr<ICredentialProviderSetUserArray> set_ua;
                    OMNI_CHECK(SUCCEEDED(prov.As(&set_ua)) && set_ua,
                                "OmniCredProvider must implement V2 ICredentialProviderSetUserArray for Win11 auto-unlock");
                    OMNI_CHECK(SUCCEEDED(prov->SetUsageScenario(CPUS_UNLOCK_WORKSTATION, 0)),
                                "OmniCredProvider must accept CPUS_UNLOCK_WORKSTATION");
                    OMNI_CHECK(prov->SetUsageScenario(CPUS_CREDUI, 0) == E_NOTIMPL,
                                "OmniCredProvider must leave CPUS_CREDUI untouched");
                    DWORD cnt = 99, def_idx = 99;
                    BOOL auto_logon = TRUE;
                    OMNI_CHECK(SUCCEEDED(prov->GetCredentialCount(&cnt, &def_idx, &auto_logon)) &&
                                cnt == 0 && !auto_logon,
                                "Unarmed OmniCredProvider must expose 0 tiles locally");
                }
            }
        }
        FreeLibrary(hCp);
    }

    // 5. Verify Host WASAPI Virtual Mic sink initializes cleanly and pumps real PCM frames through CABLE Input -> CABLE Output
    HostPeripheralManager mic_mgr;
    mic_mgr.Initialize();
    MicrophoneAudioPacket tone = {};
    tone.msg_type = INPUT_MSG_MIC_PCM;
    tone.channels = 1;
    tone.sample_rate = MIC_SAMPLE_RATE;
    tone.sample_count = MIC_SAMPLES_PER_PACKET;
    for (uint16_t i = 0; i < MIC_SAMPLES_PER_PACKET; ++i) {
        double phase = 2.0 * 3.14159265358979323846 * 440.0 * static_cast<double>(i) / static_cast<double>(MIC_SAMPLE_RATE);
        tone.pcm_samples[i] = static_cast<int16_t>(std::sin(phase) * 16000.0);
    }

    // Open WASAPI capture on "CABLE Output" if present on this machine to prove real end-to-end audio flow
    HRESULT hr_mic_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> mic_enum;
    Microsoft::WRL::ComPtr<IMMDeviceCollection> mic_caps;
    Microsoft::WRL::ComPtr<IAudioClient> cap_client;
    Microsoft::WRL::ComPtr<IAudioCaptureClient> cap_reader;
    WAVEFORMATEX* cap_fmt = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&mic_enum))) &&
        mic_enum &&
        SUCCEEDED(mic_enum->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &mic_caps)) &&
        mic_caps) {
        UINT ccnt = 0;
        mic_caps->GetCount(&ccnt);
        for (UINT ci = 0; ci < ccnt; ++ci) {
            Microsoft::WRL::ComPtr<IMMDevice> dev;
            if (SUCCEEDED(mic_caps->Item(ci, &dev)) && dev) {
                Microsoft::WRL::ComPtr<IPropertyStore> props;
                PROPVARIANT pv{};
                PropVariantInit(&pv);
                if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)) && props &&
                    SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &pv)) &&
                    pv.vt == VT_LPWSTR && pv.pwszVal &&
                    wcsstr(pv.pwszVal, L"CABLE Output") != nullptr) {
                    if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                                reinterpret_cast<void**>(cap_client.GetAddressOf()))) && cap_client &&
                        SUCCEEDED(cap_client->GetMixFormat(&cap_fmt)) && cap_fmt &&
                        SUCCEEDED(cap_client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 500000, 0, cap_fmt, nullptr)) &&
                        SUCCEEDED(cap_client->GetService(IID_PPV_ARGS(&cap_reader))) && cap_reader) {
                        cap_client->Start();
                    }
                }
                PropVariantClear(&pv);
            }
            if (cap_reader) break;
        }
    }

    for (int p = 0; p < 15; ++p) {
        mic_mgr.OnMicrophonePacket(tone);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    OMNI_CHECK(mic_mgr.GetMicPackets() == 15, "HostPeripheralManager must ingest incoming 48kHz Mono PCM packets");

    if (cap_reader && cap_fmt) {
        double peak_abs = 0.0;
        for (int wait_i = 0; wait_i < 20; ++wait_i) {
            UINT32 pkt_len = 0;
            while (SUCCEEDED(cap_reader->GetNextPacketSize(&pkt_len)) && pkt_len > 0) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                if (SUCCEEDED(cap_reader->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) {
                    if (data && !(flags & AUDCLNT_BUFFERFLAGS_SILENT) && frames > 0) {
                        if (cap_fmt->wBitsPerSample == 32) {
                            const float* f = reinterpret_cast<const float*>(data);
                            for (UINT32 k = 0; k < frames * cap_fmt->nChannels; ++k) {
                                peak_abs = std::max(peak_abs, std::abs(static_cast<double>(f[k])));
                            }
                        } else if (cap_fmt->wBitsPerSample == 16) {
                            const int16_t* s = reinterpret_cast<const int16_t*>(data);
                            for (UINT32 k = 0; k < frames * cap_fmt->nChannels; ++k) {
                                peak_abs = std::max(peak_abs, std::abs(static_cast<double>(s[k]) / 32768.0));
                            }
                        }
                    }
                    cap_reader->ReleaseBuffer(frames);
                } else {
                    break;
                }
            }
            if (peak_abs > 0.05) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        std::cout << "[TestMic] Real CABLE Input -> CABLE Output loopback peak amplitude=" << peak_abs << std::endl;
        OMNI_CHECK(peak_abs > 0.05, "WASAPI CABLE Output must capture non-silent 440Hz loopback audio fed into CABLE Input");
        cap_client->Stop();
        CoTaskMemFree(cap_fmt);
    }
    cap_reader.Reset();
    cap_client.Reset();
    if (SUCCEEDED(hr_mic_co)) CoUninitialize();
    mic_mgr.Shutdown();
}

void TestDpapiAndWebcamDefaults() {
    using namespace omni::common;

    // 1. Webcam defaults ON across AppSettings & new Host profiles
    ClientAppSettings def_set;
    OMNI_CHECK(def_set.default_enable_webcam, "ClientAppSettings must default enable_webcam=true");
    SavedHostProfile def_host = MakeDefaultProfileFromSettings(def_set);
    OMNI_CHECK(def_host.enable_webcam, "New SavedHostProfile must default enable_webcam=true");

    // 2. DPAPI AD password encryption/decryption roundtrip (never stores plaintext in INI)
    const std::string secret = "AdP@ssword!2026#Omni";
    std::string hex_enc = DpapiEncryptSecretToHex(secret);
    OMNI_CHECK(!hex_enc.empty() && hex_enc.find(secret) == std::string::npos,
                "DPAPI encrypted hex must be non-empty and never contain plaintext");
    std::string decrypted;
    OMNI_CHECK(DpapiDecryptSecretFromHex(hex_enc, decrypted) && decrypted == secret,
                "DPAPI decryption must recover exact original AD password");

    ClientProfileStore store;
    SavedHostProfile h;
    h.custom_name = "AD Host";
    h.host_ip = "10.54.12.202";
    h.rdp_user_logon = true;
    h.win_username = "CORP\\terrell";
    h.encrypted_password_hex = hex_enc;
    UpsertHostProfile(store.hosts, h);

    char tmp_dir[MAX_PATH] = {};
    GetTempPathA(MAX_PATH, tmp_dir);
    std::string ini_path = std::string(tmp_dir) + "omni_rd_dpapi_test.ini";
    OMNI_CHECK(SaveClientProfilesToPath(store, ini_path), "DPAPI profile save must succeed");

    std::ifstream raw_in(ini_path);
    std::string raw_text((std::istreambuf_iterator<char>(raw_in)), std::istreambuf_iterator<char>());
    raw_in.close();
    OMNI_CHECK(raw_text.find(secret) == std::string::npos && raw_text.find("ad_pass_dpapi=") != std::string::npos,
                "INI file must contain ad_pass_dpapi= ciphertext and never plaintext password");

    ClientProfileStore reloaded = LoadClientProfilesFromPath(ini_path);
    DeleteFileA(ini_path.c_str());
    OMNI_CHECK(reloaded.hosts.size() == 1 && reloaded.hosts[0].encrypted_password_hex == hex_enc,
                "Reloaded profile must preserve DPAPI encrypted password blob");
    std::string reloaded_plain;
    OMNI_CHECK(DpapiDecryptSecretFromHex(reloaded.hosts[0].encrypted_password_hex, reloaded_plain) &&
                reloaded_plain == secret,
                "Reloaded DPAPI blob must decrypt back to original password");
}

void TestRdpResourcesParityAndSingleInstance() {
    using namespace omni;
    using namespace omni::common;

    // 1. Wire protocol constants & WinKeyRedirectMode rules
    OMNI_CHECK(DEFAULT_TCP_RESOURCE_PORT == 48013, "TCP resource bridge must default to port 48013");
    OMNI_CHECK(INPUT_MSG_MIC_ENABLE == 18, "INPUT_MSG_MIC_ENABLE enum ID must equal 18");
    OMNI_CHECK(CLIPBOARD_FORMAT_IMAGE == 2, "CLIPBOARD_FORMAT_IMAGE enum ID must equal 2");

    OMNI_CHECK(!ShouldForwardSystemKeyCombo(static_cast<int>(WinKeyRedirectMode::FullscreenOnly), true, false, false),
                "FullscreenOnly must keep Win key local while windowed");
    OMNI_CHECK(ShouldForwardSystemKeyCombo(static_cast<int>(WinKeyRedirectMode::FullscreenOnly), true, true, false),
                "FullscreenOnly must forward Win key while fullscreen");
    OMNI_CHECK(IsSystemKeyComboVk(VK_TAB, true, false) && IsSystemKeyComboVk(VK_ESCAPE, false, true) &&
                !IsSystemKeyComboVk('A', false, false),
                "IsSystemKeyComboVk must match Alt+Tab / Ctrl+Esc / Win and ignore regular keys");
    OMNI_CHECK(ShouldForwardSystemKeyCombo(static_cast<int>(WinKeyRedirectMode::AlwaysRemote), true, false, false),
                "AlwaysRemote must forward Win key when Omni window focused (even windowed)");
    OMNI_CHECK(!ShouldForwardSystemKeyCombo(static_cast<int>(WinKeyRedirectMode::AlwaysRemote), true, true, true),
                "Locked input must never forward system keys");
    OMNI_CHECK(!ShouldForwardSystemKeyCombo(static_cast<int>(WinKeyRedirectMode::AlwaysLocal), true, true, false),
                "AlwaysLocal must keep Win key local even in fullscreen");
    OMNI_CHECK(!ShouldForwardSystemKeyCombo(static_cast<int>(WinKeyRedirectMode::AlwaysRemote), false, true, false),
                "Unfocused Omni window must never intercept system keys");

    // 1b. Full remote keyboard capture (PrintScreen, special/media keys, and function keys F1-F24)
    OMNI_CHECK(IsSystemKeyComboVk(VK_SNAPSHOT, false, false),
                "Print Screen (VK_SNAPSHOT) must be recognized as a system key");
    OMNI_CHECK(IsSystemKeyComboVk(VK_F4, true, false),
                "Alt+F4 must be recognized as a system key combo");
    OMNI_CHECK(ShouldCaptureAllKeysForRemote(static_cast<int>(WinKeyRedirectMode::FullscreenOnly), true, true, false),
                "FullscreenOnly in fullscreen must capture all keys for remote");
    OMNI_CHECK(!ShouldCaptureAllKeysForRemote(static_cast<int>(WinKeyRedirectMode::FullscreenOnly), true, false, false),
                "FullscreenOnly in windowed mode must not capture all keys");
    OMNI_CHECK(ShouldCaptureAllKeysForRemote(static_cast<int>(WinKeyRedirectMode::AlwaysRemote), true, false, false),
                "AlwaysRemote must capture all keys even in windowed mode");
    OMNI_CHECK(!ShouldCaptureAllKeysForRemote(static_cast<int>(WinKeyRedirectMode::AlwaysLocal), true, true, false),
                "AlwaysLocal must never capture system/special keys");
    OMNI_CHECK(ShouldLowLevelHookInterceptKey(VK_SNAPSHOT, true, false, false, false),
                "WH_KEYBOARD_LL must intercept Print Screen in remote full-key capture mode");
    OMNI_CHECK(ShouldLowLevelHookInterceptKey(VK_F5, true, false, false, false) &&
                ShouldLowLevelHookInterceptKey(VK_F6, true, false, false, false) &&
                ShouldLowLevelHookInterceptKey(VK_F8, true, false, false, false) &&
                ShouldLowLevelHookInterceptKey(VK_F11, true, false, false, false) &&
                ShouldLowLevelHookInterceptKey(VK_F12, true, false, false, false) &&
                ShouldLowLevelHookInterceptKey(VK_F24, true, false, false, false),
                "WH_KEYBOARD_LL must intercept all function keys (F1-F24) in remote full-key capture mode");
    OMNI_CHECK(ShouldLowLevelHookInterceptKey(VK_MEDIA_PLAY_PAUSE, true, false, false, false) &&
                ShouldLowLevelHookInterceptKey(VK_APPS, true, false, false, false) &&
                ShouldLowLevelHookInterceptKey(VK_PAUSE, true, false, false, false),
                "WH_KEYBOARD_LL must intercept special/media keys in remote full-key capture mode");
    OMNI_CHECK(!ShouldLowLevelHookInterceptKey(VK_VOLUME_MUTE, true, false, false, false) &&
                !ShouldLowLevelHookInterceptKey(VK_VOLUME_DOWN, true, false, false, false) &&
                !ShouldLowLevelHookInterceptKey(VK_VOLUME_UP, true, false, false, false),
                "Hardware volume keys (Mute/Down/Up) must stay local so headset/keyboard volume always works");
    OMNI_CHECK(ComputeEndpointVolumeGain(true, 1.0f, true, 0.0f, -65.25f, 0.0f) == 0.0f &&
                ComputeEndpointVolumeGain(false, 0.0f, true, -65.25f, -65.25f, 0.0f) == 0.0f,
                "Muted or 0% Host endpoint must produce 0.0 loopback audio gain");
    OMNI_CHECK(std::fabs(ComputeEndpointVolumeGain(false, 1.0f, true, 0.0f, -65.25f, 0.0f) - 1.0f) < 0.001f,
                "100% unmuted Host endpoint must produce unity (1.0) loopback audio gain");
    {
        float g50 = ComputeEndpointVolumeGain(false, 0.5f, true, -10.3f, -65.25f, 0.0f);
        float g10 = ComputeEndpointVolumeGain(false, 0.1f, true, -34.0f, -65.25f, 0.0f);
        float g_posmax = ComputeEndpointVolumeGain(false, 0.5f, true, -4.3f, -40.0f, 6.0f);
        float g_nodbrange = ComputeEndpointVolumeGain(false, 0.5f, true, 0.0f, 0.0f, 0.0f);
        OMNI_CHECK(g50 > 0.25f && g50 < 0.35f && g10 > 0.01f && g10 < 0.03f,
                   "Host loopback gain must follow real dB attenuation so 50% and 10% sound genuinely quieter");
        OMNI_CHECK(std::fabs(g_posmax - g50) < 0.005f,
                   "Endpoints with positive max_db must normalize attenuation relative to max_db without clipping");
        OMNI_CHECK(std::fabs(g_nodbrange - 0.25f) < 0.005f,
                   "Degenerate dB range endpoints must fall back to smooth perceptual scalar^2 attenuation");
    }
    OMNI_CHECK(!ShouldLowLevelHookInterceptKey(VK_F8, true, false, false, true),
                "F8 must stay local when Relative Mouse Mode is active so user can release cursor");
    OMNI_CHECK(!ShouldLowLevelHookInterceptKey(VK_SNAPSHOT, false, false, false, false),
                "WH_KEYBOARD_LL must not intercept keys when full-key capture is inactive");
    OMNI_CHECK(!ShouldLowLevelHookInterceptKey(VK_PACKET, true, false, false, false) &&
                !ShouldLowLevelHookInterceptKey(0, true, false, false, false),
                "WH_KEYBOARD_LL must ignore invalid/VK_PACKET keycodes");
    const uint32_t prtsc_wire = EncodeLowLevelWireScanCode(VK_SNAPSHOT, 0x37u, true);
    OMNI_CHECK(prtsc_wire == 0xE037u && ShouldSetExtendedKeyFlag(VK_SNAPSHOT, prtsc_wire),
                "Print Screen must encode extended 0xE037 so Host sets KEYEVENTF_EXTENDEDKEY");
    const uint32_t alt_prtsc_wire = EncodeLowLevelWireScanCode(VK_SNAPSHOT, 0x54u, false);
    OMNI_CHECK(alt_prtsc_wire == 0x0154u && !ShouldSetExtendedKeyFlag(VK_SNAPSHOT, alt_prtsc_wire),
                "Alt+PrintScreen SysRq must preserve non-extended 0x0154 scan code");
    const uint32_t f12_wire = EncodeLowLevelWireScanCode(VK_F12, 0x58u, false);
    OMNI_CHECK(f12_wire == 0x0158u && !ShouldSetExtendedKeyFlag(VK_F12, f12_wire),
                "Function key F12 must preserve non-extended wire scan code");

    // 1c. Symmetric single-port UDP reply resolution (stateful firewalls / VPN / NAT + legacy fallback)
    OMNI_CHECK(ResolveHostReplyUdpPort(48010, 48010, 48010, true) == 48010,
                "Direct symmetric UDP client must receive replies on its bound port");
    OMNI_CHECK(ResolveHostReplyUdpPort(52341, 48010, 48010, true) == 52341,
                "NAT-translated symmetric UDP client must receive replies on observed NAT source port");
    OMNI_CHECK(ResolveHostReplyUdpPort(54321, 48010, 48010, false) == 48010,
                "Legacy asymmetric client must still receive replies on declared client_video_port");
    OMNI_CHECK(ResolveHostReplyUdpPort(48130, 48130, 48010, false) == 48130,
                "Raw symmetric probe (sender_port == declared) must receive replies on sender_port");
    OMNI_CHECK(ResolveHostReplyUdpPort(0, 0, 48010, false) == 48010,
                "Fallback must use default_video_port when both sender and declared ports are 0");

    // 2. Drive Path Sandboxing (anti-traversal & strict allowlist)
    std::string mapped;
    bool is_root = false;
    OMNI_CHECK(SanitizeClientDrivePath("/DavWWWRoot", "*", mapped, &is_root) && is_root,
                "/DavWWWRoot must map cleanly to root drive enumeration");
    OMNI_CHECK(!SanitizeClientDrivePath("/DavWWWRoot/Drive_C/../../Windows/System32", "*", mapped, &is_root),
                "Directory traversal '..' must be rejected");
    OMNI_CHECK(!SanitizeClientDrivePath("/DavWWWRoot/Drive_C/test.txt:stream", "*", mapped, &is_root),
                "Alternate data stream colon syntax must be rejected");
    OMNI_CHECK(!SanitizeClientDrivePath("/Drive_Z/secret.txt", "C", mapped, &is_root),
                "Drive outside user allowlist must be rejected");
    auto fixed_drives = ParseAllowedDrivesSpec("*");
    if (!fixed_drives.empty()) {
        std::string sample_uri = std::string("/DavWWWRoot/Drive_") + fixed_drives[0] + "/OmniTestDir/file.txt";
        std::string expected_win = std::string(1, fixed_drives[0]) + ":\\OmniTestDir\\file.txt";
        OMNI_CHECK(SanitizeClientDrivePath(sample_uri, "*", mapped, &is_root) && !is_root && mapped == expected_win,
                    "SanitizeClientDrivePath must resolve allowlisted fixed drive URI accurately");
    }

    // 3. Clipboard Image Fragmenter + PNG<->DIB Roundtrip
    {
        // Valid 1x1 RGBA PNG header + IHDR + IDAT + IEND
        HRESULT hr_com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        std::string png_out;
        // Build a 4x4 32-bit DIB and test WIC encode via Win32 clipboard if clipboard is free
        if (OpenClipboard(nullptr)) {
            EmptyClipboard();
            BITMAPINFO bi{};
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = 4;
            bi.bmiHeader.biHeight = 4;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            size_t dib_sz = sizeof(BITMAPINFOHEADER) + 4 * 4 * 4;
            HGLOBAL hDib = GlobalAlloc(GMEM_MOVEABLE, dib_sz);
            if (hDib) {
                uint8_t* ptr = static_cast<uint8_t*>(GlobalLock(hDib));
                std::memset(ptr, 0, dib_sz);
                std::memcpy(ptr, &bi.bmiHeader, sizeof(BITMAPINFOHEADER));
                for (size_t i = sizeof(BITMAPINFOHEADER); i < dib_sz; i += 4) {
                    ptr[i] = 0x10; ptr[i + 1] = 0xD0; ptr[i + 2] = 0x40; ptr[i + 3] = 0xFF;
                }
                GlobalUnlock(hDib);
                SetClipboardData(CF_DIB, hDib);
            }
            CloseClipboard();

            OMNI_CHECK(Win32GetClipboardImagePng(png_out) && png_out.size() > 24 &&
                        static_cast<uint8_t>(png_out[0]) == 0x89 && png_out[1] == 'P' && png_out[2] == 'N' && png_out[3] == 'G',
                        "Win32GetClipboardImagePng must encode CF_DIB to valid PNG bytes via WIC");
            std::string png_str = png_out;
            auto frags = BuildClipboardFragments(png_str, INPUT_MSG_CLIPBOARD, 42, CLIPBOARD_FORMAT_IMAGE);
            ClipboardReassembler reasm;
            std::string reasm_out;
            uint8_t reasm_fmt = 0;
            bool got_clip = false;
            for (const auto& f : frags) {
                if (reasm.AcceptFragment(f.data(), f.size(), reasm_out, &reasm_fmt)) got_clip = true;
            }
            OMNI_CHECK(got_clip && reasm_fmt == CLIPBOARD_FORMAT_IMAGE && reasm_out == png_str,
                        "ClipboardReassembler must preserve CLIPBOARD_FORMAT_IMAGE PNG payload end-to-end");
            OMNI_CHECK(Win32SetClipboardImagePng(png_str),
                        "Win32SetClipboardImagePng must decode PNG bytes back into CF_DIB cleanly");
        }
        if (SUCCEEDED(hr_com)) CoUninitialize();
    }

    // 4. Live Loopback Multiplexed TCP Resource Channel (WebDAV Drives + Print Spool + Location)
    {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);

        TcpResourceHostBridge host_bridge;
        host_bridge.SetAutoProvisionOsResources(false); // keep test strictly non-elevated & side-effect free
        OMNI_CHECK(host_bridge.Start(48913, 48985, 48990),
                    "TcpResourceHostBridge must bind loopback test ports cleanly");

        std::mutex prt_mtx;
        std::condition_variable prt_cv;
        bool got_print = false;
        std::vector<uint8_t> printed_pdf;

        TcpResourceClientBridge client_bridge;
        client_bridge.SetPrintJobCallback([&](const std::string& /*name*/, const std::vector<uint8_t>& bytes) {
            std::lock_guard<std::mutex> lk(prt_mtx);
            printed_pdf = bytes;
            got_print = true;
            prt_cv.notify_all();
        });
        OMNI_CHECK(client_bridge.Start("127.0.0.1", 48913, true, "*", true, "", false, true),
                    "TcpResourceClientBridge must connect to loopback TcpResourceHostBridge");
        OMNI_CHECK(host_bridge.WaitForClientConnection(3000),
                    "Host bridge must accept authenticated Client TCP resource channel");

        // Verify Print Spool TCP -> SRDP Ch 2 -> Client Callback
        SOCKET psock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (psock != INVALID_SOCKET) {
            sockaddr_in sa{};
            sa.sin_family = AF_INET;
            sa.sin_port = htons(48990);
            inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
            if (connect(psock, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) == 0) {
                const char* kFakePdf = "%PDF-1.4\n%OmniRDTestPrint\n%%EOF\n";
                SendAllSocket(psock, kFakePdf, strlen(kFakePdf));
            }
            closesocket(psock);
        }
        {
            std::unique_lock<std::mutex> lk(prt_mtx);
            prt_cv.wait_for(lk, std::chrono::milliseconds(3000), [&]() { return got_print; });
        }
        OMNI_CHECK(got_print && printed_pdf.size() >= 10 &&
                    std::memcmp(printed_pdf.data(), "%PDF-1.4", 8) == 0,
                    "Spooled PDF print job must stream cleanly over TCP resource channel to Client");

        // Verify WebDAV HTTP Loopback OPTIONS + PROPFIND + PUT + GET + DELETE against temp file
        char tmp_dir[MAX_PATH] = {};
        GetTempPathA(MAX_PATH, tmp_dir);
        std::string tmp_file = std::string(tmp_dir) + "omni_webdav_roundtrip_" + std::to_string(GetCurrentProcessId()) + ".txt";
        if (tmp_file.size() >= 3 && tmp_file[1] == ':') {
            std::string dav_rel = "/Drive_" + std::string(1, static_cast<char>(std::toupper(tmp_file[0]))) + "/";
            for (size_t i = 3; i < tmp_file.size(); ++i) {
                dav_rel.push_back(tmp_file[i] == '\\' ? '/' : tmp_file[i]);
            }
            auto send_http = [](const std::string& req) -> std::string {
                SOCKET ws = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                if (ws == INVALID_SOCKET) return "";
                sockaddr_in wa{};
                wa.sin_family = AF_INET;
                wa.sin_port = htons(48985);
                inet_pton(AF_INET, "127.0.0.1", &wa.sin_addr);
                std::string out;
                if (connect(ws, reinterpret_cast<sockaddr*>(&wa), sizeof(wa)) == 0) {
                    DWORD tv = 3000;
                    setsockopt(ws, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
                    SendAllSocket(ws, req.data(), req.size());
                    char buf[4096];
                    int n = 0;
                    while ((n = recv(ws, buf, sizeof(buf), 0)) > 0) {
                        out.append(buf, static_cast<size_t>(n));
                    }
                }
                closesocket(ws);
                return out;
            };

            std::string put_body = "OmniRD_WebDAV_Test_OK";
            std::string put_req = "PUT " + dav_rel + " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: " +
                                  std::to_string(put_body.size()) + "\r\nConnection: close\r\n\r\n" + put_body;
            std::string put_resp = send_http(put_req);
            OMNI_CHECK(put_resp.find("201 Created") != std::string::npos,
                        "WebDAV PUT must write sandboxed client file via SRDP channel");

            std::string pf_req = "PROPFIND / HTTP/1.1\r\nHost: 127.0.0.1\r\nDepth: 1\r\nConnection: close\r\n\r\n";
            std::string pf_resp = send_http(pf_req);
            OMNI_CHECK(pf_resp.find("207 Multi-Status") != std::string::npos && pf_resp.find("Drive_") != std::string::npos,
                        "WebDAV PROPFIND / must return 207 Multi-Status listing client Drive_<X>");

            std::string get_req = "GET " + dav_rel + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
            std::string get_resp = send_http(get_req);
            OMNI_CHECK(get_resp.find("200 OK") != std::string::npos && get_resp.find(put_body) != std::string::npos,
                        "WebDAV GET must read exact written bytes back across TCP bridge");

            std::string del_req = "DELETE " + dav_rel + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
            std::string del_resp = send_http(del_req);
            OMNI_CHECK(del_resp.find("204 No Content") != std::string::npos,
                        "WebDAV DELETE must remove temp test file cleanly");
            DeleteFileA(tmp_file.c_str());
        }

        // Wait briefly for Location async push
        for (int i = 0; i < 20 && host_bridge.GetLastClientLocation().empty(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        OMNI_CHECK(host_bridge.GetLastClientLocation().find("ClientTZ=") != std::string::npos,
                    "Client Location metadata must propagate cleanly over SRDP Ch 4");

        client_bridge.Stop();
        host_bridge.Stop();
    }

    // 5. INI v3 Full Local Resources & Minimize-to-Tray Roundtrip
    {
        char tmp_dir[MAX_PATH] = {};
        GetTempPathA(MAX_PATH, tmp_dir);
        std::string ini_path = std::string(tmp_dir) + "omni_rd_v3_resources.ini";

        ClientProfileStore st;
        st.app_settings.minimize_to_tray = true;
        st.app_settings.default_win_key_mode = 1;
        SavedHostProfile p;
        p.custom_name = "Workstation";
        p.host_ip = "10.54.12.202";
        p.enable_host_audio = false;
        p.win_key_mode = 1;
        p.enable_clipboard = true;
        p.enable_printers = true;
        p.enable_drives = true;
        p.shared_drives = "C,D";
        p.preferred_webcam = "Logi C615";
        p.enable_gamepad = false;
        p.enable_ports = true;
        p.enable_smart_card_webauthn = true;
        p.usbip_bus_ids = "1-3";
        p.enable_location = true;
        UpsertHostProfile(st.hosts, p);

        OMNI_CHECK(SaveClientProfilesToPath(st, ini_path), "INI v3 save must succeed");
        ClientProfileStore loaded = LoadClientProfilesFromPath(ini_path);
        DeleteFileA(ini_path.c_str());

        OMNI_CHECK(loaded.app_settings.ini_version == 3 &&
                    loaded.app_settings.minimize_to_tray &&
                    loaded.app_settings.default_win_key_mode == 1 &&
                    loaded.hosts.size() == 1,
                    "App settings minimize_to_tray & defaults must survive INI v3 save/load");
        if (!loaded.hosts.empty()) {
            const auto& lh = loaded.hosts[0];
            OMNI_CHECK(!lh.enable_host_audio && lh.win_key_mode == 1 &&
                        lh.enable_clipboard && lh.enable_printers &&
                        lh.enable_drives && lh.shared_drives == "C,D" &&
                        lh.preferred_webcam == "Logi C615" && !lh.enable_gamepad &&
                        lh.enable_ports && lh.enable_smart_card_webauthn &&
                        lh.usbip_bus_ids == "1-3" && lh.enable_location,
                        "All RDP Local Resources fields must roundtrip cleanly through INI v3");
        }
    }

    // 6. Single-Instance Mutex & Restore Event Signaling
    {
        std::string mtx_name = "Local\\OmniRDTestMtx_" + std::to_string(GetCurrentProcessId());
        std::string ev_name  = "Local\\OmniRDTestEv_" + std::to_string(GetCurrentProcessId());
        ClientSingleInstanceGuard primary;
        ClientSingleInstanceGuard secondary;
        OMNI_CHECK(primary.AcquireOrSignalExisting(mtx_name.c_str(), ev_name.c_str()),
                    "First instance must acquire single-instance mutex");
        OMNI_CHECK(!primary.PollRestoreRequested(),
                    "Restore event must not be signaled before second instance launches");
        OMNI_CHECK(!secondary.AcquireOrSignalExisting(mtx_name.c_str(), ev_name.c_str()),
                    "Second interactive instance must detect existing instance and exit cleanly");
        OMNI_CHECK(primary.PollRestoreRequested(),
                    "Second launch attempt must signal primary instance to restore & focus");
        OMNI_CHECK(!secondary.AcquireOrSignalExisting(mtx_name.c_str(), ev_name.c_str(), false),
                    "Quiet tray launch must detect existing instance without stealing focus");
        OMNI_CHECK(!primary.PollRestoreRequested(),
                    "Quiet tray launch with signal_existing=false must not set restore event");
        primary.Release();
    }

    // 6b. Multi-Instance Single-Tray Coordinator (Exclusive Tray Ownership, Failover & Broadcast Signaling)
    {
        std::string tray_mtx = "Local\\OmniRDTestTrayOwner_" + std::to_string(GetCurrentProcessId());
        std::string tray_shm = "Local\\OmniRDTestTrayShm_" + std::to_string(GetCurrentProcessId());

        ClientTrayCoordinator primary;
        OMNI_CHECK(primary.Initialize(tray_mtx.c_str(), tray_shm.c_str()),
                   "Primary tray coordinator must initialize");
        OMNI_CHECK(primary.TryAcquireTrayOwnership() && primary.OwnsTray(),
                   "Primary instance must acquire exclusive single-tray icon ownership");

        // Second concurrent instance on another thread/process must NOT acquire a second tray icon
        bool secondary_acquired_while_held = true;
        bool secondary_saw_restore = false;
        bool secondary_saw_restore_twice = true;
        bool secondary_saw_close = false;
        bool secondary_woke_hidden = false;
        bool secondary_woke_visible = true;
        bool secondary_woke_stale = true;
        bool secondary_failover_ok = false;

        std::atomic<bool> phase1_done{false};
        std::atomic<bool> signals_sent{false};
        std::atomic<bool> signals_checked{false};
        std::atomic<bool> primary_released{false};

        std::thread sec_thread([&]() {
            ClientTrayCoordinator secondary;
            secondary.Initialize(tray_mtx.c_str(), tray_shm.c_str());
            secondary_acquired_while_held = secondary.TryAcquireTrayOwnership();
            phase1_done.store(true, std::memory_order_release);

            while (!signals_sent.load(std::memory_order_acquire)) Sleep(1);
            secondary_saw_restore = secondary.PollRestoreAllRequested();
            secondary_saw_restore_twice = secondary.PollRestoreAllRequested();
            secondary_saw_close = secondary.PollCloseAllRequested();

            // Primary marked itself as hidden idle launcher -> waking must succeed
            secondary_woke_hidden = secondary.TryWakeHiddenIdleLauncher(GetCurrentProcessId() + 999);
            signals_checked.store(true, std::memory_order_release);

            while (!primary_released.load(std::memory_order_acquire)) Sleep(1);
            // Primary cleared hidden flag and released tray ownership -> failover must succeed
            secondary_woke_visible = secondary.TryWakeHiddenIdleLauncher(GetCurrentProcessId() + 999);
            secondary.SetHiddenIdleLauncher(true, 0x7FFFFFF0u); // non-existent stale PID
            secondary_woke_stale = secondary.TryWakeHiddenIdleLauncher(GetCurrentProcessId() + 999);
            secondary_failover_ok = secondary.TryAcquireTrayOwnership() && secondary.OwnsTray();
            secondary.Release();
        });

        while (!phase1_done.load(std::memory_order_acquire)) Sleep(1);
        primary.SignalRestoreAll();
        primary.SignalCloseAll();
        primary.SetHiddenIdleLauncher(true);
        OMNI_CHECK(!primary.PollRestoreAllRequested() && !primary.PollCloseAllRequested(),
                   "SignalRestoreAll/SignalCloseAll must not spuriously re-trigger on signaling instance");
        signals_sent.store(true, std::memory_order_release);

        while (!signals_checked.load(std::memory_order_acquire)) Sleep(1);
        OMNI_CHECK(primary.PollRestoreAllRequested(),
                   "Hidden idle launcher must receive restore wake from secondary launch");
        primary.SetHiddenIdleLauncher(false);
        primary.Release();
        primary_released.store(true, std::memory_order_release);
        sec_thread.join();

        OMNI_CHECK(!secondary_acquired_while_held,
                   "Second concurrent client instance must NOT create a duplicate system tray icon");
        OMNI_CHECK(secondary_saw_restore && !secondary_saw_restore_twice,
                   "Secondary instance must receive broadcast Restore signal once");
        OMNI_CHECK(secondary_saw_close,
                   "Secondary instance must receive broadcast Close-All signal");
        OMNI_CHECK(secondary_woke_hidden,
                   "Launching client while an idle tray-hidden launcher exists must wake it");
        OMNI_CHECK(!secondary_woke_visible,
                   "Launching client when no idle tray-hidden launcher exists must open a new window");
        OMNI_CHECK(!secondary_woke_stale,
                   "Stale dead PID in hidden idle launcher slot must be ignored and cleared");
        OMNI_CHECK(secondary_failover_ok,
                   "Secondary instance must seamlessly take over single tray icon when primary exits");

        // Crash / abandoned mutex failover test: thread acquires tray mutex and exits without ReleaseMutex
        {
            std::thread crash_thread([&]() {
                HANDLE h = CreateMutexA(nullptr, FALSE, tray_mtx.c_str());
                if (h) {
                    WaitForSingleObject(h, 0);
                    // Intentionally exit thread without ReleaseMutex to simulate process crash
                    CloseHandle(h);
                }
            });
            crash_thread.join();

            ClientTrayCoordinator survivor;
            OMNI_CHECK(survivor.Initialize(tray_mtx.c_str(), tray_shm.c_str()) &&
                       survivor.TryAcquireTrayOwnership() && survivor.OwnsTray(),
                       "Surviving client instance must recover tray ownership after WAIT_ABANDONED crash");
            survivor.Release();
        }
    }

    // 7. Passthrough Defaults (Everything enabled except Drives)
    {
        ClientAppSettings def_app;
        SavedHostProfile def_p = MakeDefaultProfileFromSettings(def_app);
        omni::client::ClientConnectionConfig def_cfg;
        OMNI_CHECK(def_app.default_enable_host_audio && def_app.default_enable_mic &&
                    def_app.default_enable_webcam && def_app.default_enable_clipboard &&
                    def_app.default_enable_printers && !def_app.default_enable_drives,
                    "ClientAppSettings must enable all active passthrough options by default except Drives");
        OMNI_CHECK(def_p.enable_host_audio && def_p.enable_mic && def_p.enable_webcam &&
                    def_p.enable_gamepad && def_p.enable_clipboard && def_p.enable_printers &&
                    !def_p.enable_drives && !def_p.enable_ports &&
                    !def_p.enable_smart_card_webauthn && !def_p.enable_location,
                    "Default SavedHostProfile must enable all active passthrough options except Drives");
        OMNI_CHECK(def_cfg.enable_host_audio && def_cfg.enable_mic && def_cfg.enable_webcam &&
                    def_cfg.enable_gamepad && def_cfg.enable_clipboard && def_cfg.enable_printers &&
                    !def_cfg.enable_drives && !def_cfg.enable_ports &&
                    !def_cfg.enable_smart_card_webauthn && !def_cfg.enable_location,
                    "Default ClientConnectionConfig must enable all active passthrough options except Drives");
    }
}

void TestHostPowerPolicyRespectsWindowsDisplayOff() {
    using namespace omni::common;

    HostPowerState st;
    OMNI_CHECK(!st.ShouldSuppressDisplayWork(), "Initial HostPowerState must be awake");

    auto make_pbs = [](const GUID& g, DWORD val, std::vector<uint8_t>& buf) -> LPARAM {
        buf.resize(sizeof(POWERBROADCAST_SETTING) + sizeof(DWORD));
        auto* pbs = reinterpret_cast<POWERBROADCAST_SETTING*>(buf.data());
        pbs->PowerSetting = g;
        pbs->DataLength = sizeof(DWORD);
        std::memcpy(pbs->Data, &val, sizeof(DWORD));
        return reinterpret_cast<LPARAM>(pbs);
    };

    std::vector<uint8_t> buf;
    // Dimmed (2) stays awake briefly until OS turns off displays (0)
    bool ch_dim = st.HandlePowerBroadcast(PBT_POWERSETTINGCHANGE, make_pbs(kGuidConsoleDisplayState, 2, buf));
    OMNI_CHECK(!ch_dim && !st.ShouldSuppressDisplayWork() && st.dimmed,
                "Display dimmed state must keep capture available without suppressing");

    // Idle timeout -> Display Off (0) must suppress capture/display reconfiguration
    bool ch_off = st.HandlePowerBroadcast(PBT_POWERSETTINGCHANGE, make_pbs(kGuidConsoleDisplayState, 0, buf));
    OMNI_CHECK(ch_off && st.ShouldSuppressDisplayWork() && st.display_off,
                "GUID_CONSOLE_DISPLAY_STATE=0 must suppress Host capture & display relayout");

    // Display On (1) resumes cleanly
    bool ch_on = st.HandlePowerBroadcast(PBT_POWERSETTINGCHANGE, make_pbs(kGuidConsoleDisplayState, 1, buf));
    OMNI_CHECK(ch_on && !st.ShouldSuppressDisplayWork() && !st.display_off,
                "GUID_CONSOLE_DISPLAY_STATE=1 must resume Host capture & display sync");

    // Session display status off (0) -> suppress
    bool ch_sess_off = st.HandlePowerBroadcast(PBT_POWERSETTINGCHANGE, make_pbs(kGuidSessionDisplayStatus, 0, buf));
    OMNI_CHECK(ch_sess_off && st.ShouldSuppressDisplayWork(),
                "GUID_SESSION_DISPLAY_STATUS=0 must also honor display power-off");
    st.HandlePowerBroadcast(PBT_POWERSETTINGCHANGE, make_pbs(kGuidSessionDisplayStatus, 1, buf));
    OMNI_CHECK(!st.ShouldSuppressDisplayWork(), "Session display status=1 resumes display work");

    // System suspend -> suppress, resume -> wake
    st.HandlePowerBroadcast(PBT_APMSUSPEND, 0);
    OMNI_CHECK(st.ShouldSuppressDisplayWork() && st.suspended, "PBT_APMSUSPEND must suppress capture & timers");
    st.HandlePowerBroadcast(PBT_APMRESUMESUSPEND, 0);
    OMNI_CHECK(!st.ShouldSuppressDisplayWork() && !st.suspended, "PBT_APMRESUMESUSPEND restores awake state");
}

void TestConnectionStringAndHostTrustWorkflow() {
    using namespace omni::common;

    std::filesystem::path tmp_trust =
        std::filesystem::temp_directory_path() / ("OmniRD_TrustTest_" + std::to_string(GetCurrentProcessId()) + ".ini");
    std::filesystem::path tmp_id =
        std::filesystem::temp_directory_path() / ("OmniRD_ClientIdTest_" + std::to_string(GetCurrentProcessId()) + ".ini");
    std::filesystem::path tmp_prof =
        std::filesystem::temp_directory_path() / ("OmniRD_ProfilesTrustTest_" + std::to_string(GetCurrentProcessId()) + ".ini");
    std::error_code ec;
    std::filesystem::remove(tmp_trust, ec);
    std::filesystem::remove(tmp_id, ec);
    std::filesystem::remove(tmp_prof, ec);

    std::string trust_path = tmp_trust.string();
    std::string cid1 = GetOrCreateClientId(tmp_id.string());
    std::string cid2 = GetOrCreateClientId(tmp_id.string());
    OMNI_CHECK(!cid1.empty() && cid1 == cid2, "Persistent ClientId must survive repeat reads cleanly");

    // 1. Untrusted client with no token or invite must be rejected
    const int64_t t0 = 1795300000LL;
    {
        auto r = AuthorizeClientAttempt(trust_path, cid1, "", "", "", t0);
        OMNI_CHECK(!r.authorized, "Untrusted client with no invite or token must be rejected");
    }

    // 2. Unprotected one-time time-limited connection string
    {
        ConnectionStringOptions opts;
        opts.host_name = "HOST-WORKSTATION";
        opts.host_ip = "10.54.12.202";
        opts.input_port = 48011;
        opts.video_port = 48010;
        opts.one_time = true;
        opts.ttl_seconds = 600;

        std::string cstr, sum, err;
        OMNI_CHECK(CreateAndStoreHostInvite(opts, cstr, sum, err, trust_path, t0),
                    "CreateAndStoreHostInvite (one-time) must succeed");

        bool req_pass = true;
        OMNI_CHECK(InspectConnectionString(cstr, req_pass, err) && !req_pass,
                    "Unprotected Connection String must report passcode not required");

        DecodedConnectionString dec;
        OMNI_CHECK(!DecodeConnectionString(cstr, "", dec, err, t0 + 700),
                    "Expired Connection String must fail decode");
        OMNI_CHECK(DecodeConnectionString(cstr, "", dec, err, t0 + 100),
                    "Valid unexpired Connection String must decode cleanly");
        OMNI_CHECK(dec.host_name == "HOST-WORKSTATION" && dec.host_ip == "10.54.12.202" &&
                    dec.input_port == 48011 && dec.video_port == 48010 && dec.one_time,
                    "Decoded payload must preserve Host name, IP, ports & one-time flag");

        auto expired_host_chk = AuthorizeClientAttempt(trust_path, cid1, "", dec.invite_id, dec.invite_secret, t0 + 700);
        OMNI_CHECK(!expired_host_chk.authorized, "Host must reject expired Connection String");

        auto ok_chk = AuthorizeClientAttempt(trust_path, cid1, "", dec.invite_id, dec.invite_secret, t0 + 100);
        OMNI_CHECK(ok_chk.authorized && ok_chk.used_invite, "Host must accept valid unused Connection String");

        std::string issued_tok;
        OMNI_CHECK(CommitClientPairingAndSession(trust_path, cid1, "CLIENT-PC", "10.54.12.88",
                                                "10.54.12.88 | User: alice | 2 Mon", "Mirror Session",
                                                dec.invite_id, true, issued_tok, t0 + 100) &&
                    issued_tok.empty(),
                    "One-time Connection String must NOT issue a reusable trust token");

        // Reusing one-time invite must now fail
        auto reuse_chk = AuthorizeClientAttempt(trust_path, cid1, "", dec.invite_id, dec.invite_secret, t0 + 105);
        OMNI_CHECK(!reuse_chk.authorized, "One-time Connection String must fail on second use");

        // Attempting to reconnect without a new string using any token must also fail for a one-time client
        auto tok_chk = AuthorizeClientAttempt(trust_path, cid1, "stale_or_previous_token", "", "", t0 + 200);
        OMNI_CHECK(!tok_chk.authorized && tok_chk.client_was_rejected,
                    "One-time client must not reconnect using a trust token without a new Connection String");

        // Verify saved client list contains the client
        auto store_check = LoadHostTrustStore(trust_path);
        OMNI_CHECK(store_check.clients.size() == 1 && store_check.clients[0].client_name == "CLIENT-PC" &&
                    store_check.clients[0].token_max_uses == 1 && store_check.clients[0].token_uses_count == 1,
                    "Host trust store must record one-time client with consumed use count");

        // 2b. Time-limited reusable Connection String bounds BOTH invite string and issued token lifetime
        ConnectionStringOptions timed_opts = opts;
        timed_opts.one_time = false;
        timed_opts.ttl_seconds = 300; // expires at t0 + 500 when created at t0 + 200
        std::string timed_cstr, timed_sum;
        OMNI_CHECK(CreateAndStoreHostInvite(timed_opts, timed_cstr, timed_sum, err, trust_path, t0 + 200),
                    "CreateAndStoreHostInvite (time-limited reusable) must succeed");
        DecodedConnectionString timed_dec;
        OMNI_CHECK(DecodeConnectionString(timed_cstr, "", timed_dec, err, t0 + 210),
                    "Time-limited Connection String must decode while active");
        auto timed_inv_ok = AuthorizeClientAttempt(trust_path, cid1, "", timed_dec.invite_id, timed_dec.invite_secret, t0 + 210);
        OMNI_CHECK(timed_inv_ok.authorized && timed_inv_ok.used_invite,
                    "Time-limited Connection String must authorize before expiry");
        OMNI_CHECK(CommitClientPairingAndSession(trust_path, cid1, "CLIENT-PC", "10.54.12.88",
                                                "10.54.12.88 | User: alice | 2 Mon", "Windows/AD Logon",
                                                timed_dec.invite_id, true, issued_tok, t0 + 210) &&
                    !issued_tok.empty(),
                    "Time-limited reusable Connection String must issue bounded trust token");

        // Within time limit -> both token and string work
        auto tok_within = AuthorizeClientAttempt(trust_path, cid1, issued_tok, "", "", t0 + 400);
        OMNI_CHECK(tok_within.authorized && !tok_within.used_invite,
                    "Time-limited trust token must work while within time limit");
        auto inv_within = AuthorizeClientAttempt(trust_path, cid1, "", timed_dec.invite_id, timed_dec.invite_secret, t0 + 400);
        OMNI_CHECK(inv_within.authorized && inv_within.used_invite,
                    "Time-limited reusable Connection String must allow repeat connects within time limit");

        // After time limit expires (t0 + 600 > t0 + 500) -> BOTH token and string must expire
        auto tok_exp = AuthorizeClientAttempt(trust_path, cid1, issued_tok, "", "", t0 + 600);
        OMNI_CHECK(!tok_exp.authorized && tok_exp.client_was_rejected,
                    "Time-limited trust token must expire when the Time Limit elapses");
        auto inv_exp = AuthorizeClientAttempt(trust_path, cid1, "", timed_dec.invite_id, timed_dec.invite_secret, t0 + 600);
        OMNI_CHECK(!inv_exp.authorized,
                    "Time-limited Connection String must expire when the Time Limit elapses");

        // Re-pair cleanly for permanent DPAPI + revocation test below
        timed_opts.ttl_seconds = 0; // permanent
        std::string perm_cstr, perm_sum;
        OMNI_CHECK(CreateAndStoreHostInvite(timed_opts, perm_cstr, perm_sum, err, trust_path, t0 + 220),
                    "CreateAndStoreHostInvite (permanent) must succeed");
        DecodedConnectionString perm_dec;
        OMNI_CHECK(DecodeConnectionString(perm_cstr, "", perm_dec, err, t0 + 220), "Permanent invite decode");
        OMNI_CHECK(CommitClientPairingAndSession(trust_path, cid1, "CLIENT-PC", "10.54.12.88",
                                                "10.54.12.88 | User: alice | 2 Mon", "Mirror Session",
                                                perm_dec.invite_id, true, issued_tok, t0 + 220) &&
                    !issued_tok.empty(),
                    "Permanent invite must issue persistent trust token");
        auto perm_chk = AuthorizeClientAttempt(trust_path, cid1, issued_tok, "", "", t0 + 20000);
        OMNI_CHECK(perm_chk.authorized && !perm_chk.used_invite, "Permanent trust token remains valid indefinitely until revoked");

        ClientProfileStore cp_store;
        SavedHostProfile hp;
        hp.custom_name = dec.host_name;
        hp.host_ip = dec.host_ip;
        hp.encrypted_trust_token_hex = DpapiEncryptSecretToHex(issued_tok);
        UpsertHostProfile(cp_store.hosts, hp);
        OMNI_CHECK(SaveClientProfilesToPath(cp_store, tmp_prof.string()), "Client profile with DPAPI token must save");
        auto cp_loaded = LoadClientProfilesFromPath(tmp_prof.string());
        std::string dec_tok;
        OMNI_CHECK(cp_loaded.hosts.size() == 1 &&
                    DpapiDecryptSecretFromHex(cp_loaded.hosts[0].encrypted_trust_token_hex, dec_tok) &&
                    dec_tok == issued_tok,
                    "Client DPAPI trust token must roundtrip cleanly");

        // Pre-create a reusable Connection String BEFORE removing client
        ConnectionStringOptions reuse_opts = opts;
        reuse_opts.one_time = false;
        reuse_opts.ttl_seconds = 3600;
        reuse_opts.passcode = "Pass#2026!";
        std::string pass_cstr, pass_sum;
        OMNI_CHECK(CreateAndStoreHostInvite(reuse_opts, pass_cstr, pass_sum, err, trust_path, t0 + 250),
                    "CreateAndStoreHostInvite with passcode must succeed");
        bool pass_req = false;
        OMNI_CHECK(InspectConnectionString(pass_cstr, pass_req, err) && pass_req,
                    "Passcode-protected Connection String must signal passcode required");
        DecodedConnectionString wrong_dec, right_dec;
        OMNI_CHECK(!DecodeConnectionString(pass_cstr, "WrongPass", wrong_dec, err, t0 + 260),
                    "Wrong passcode must fail AES-256-GCM decryption");
        OMNI_CHECK(DecodeConnectionString(pass_cstr, "Pass#2026!", right_dec, err, t0 + 260),
                    "Correct passcode must unlock Connection String");

        // Now Host rejects / removes client
        OMNI_CHECK(RejectAndRemoveTrustedClient(trust_path, cid1),
                    "RejectAndRemoveTrustedClient must remove client and record revocation seq");
        auto after_rm = LoadHostTrustStore(trust_path);
        OMNI_CHECK(after_rm.clients.empty(), "Removed client must disappear from saved Host clients list");

        // Old trust token must be rejected
        auto rej_tok = AuthorizeClientAttempt(trust_path, cid1, issued_tok, "", "", t0 + 300);
        OMNI_CHECK(!rej_tok.authorized && rej_tok.client_was_rejected,
                    "Removed client's old trust token must be rejected altogether");

        // Even pre-removal reusable Connection String must require generating a NEW string after removal
        auto pre_inv = AuthorizeClientAttempt(trust_path, cid1, "", right_dec.invite_id, right_dec.invite_secret, t0 + 305);
        OMNI_CHECK(!pre_inv.authorized && pre_inv.client_was_rejected,
                    "Pre-removal Connection String must not bypass Host client removal");

        // Brand-new Connection String generated AFTER removal must allow re-pairing
        std::string fresh_cstr, fresh_sum;
        OMNI_CHECK(CreateAndStoreHostInvite(reuse_opts, fresh_cstr, fresh_sum, err, trust_path, t0 + 310),
                    "New post-removal Connection String must generate cleanly");
        DecodedConnectionString fresh_dec;
        OMNI_CHECK(DecodeConnectionString(fresh_cstr, "Pass#2026!", fresh_dec, err, t0 + 315),
                    "New post-removal Connection String must decode cleanly");
        auto re_pair = AuthorizeClientAttempt(trust_path, cid1, "", fresh_dec.invite_id, fresh_dec.invite_secret, t0 + 315);
        OMNI_CHECK(re_pair.authorized && re_pair.used_invite,
                    "New post-removal Connection String must re-authorize removed client cleanly");
    }

    // Wire size checks preserve existing SessionAuthRequestPacket (212) / SessionAuthResponsePacket (164) offsets
    OMNI_CHECK(sizeof(omni::SessionAuthExtendedPacket) >= sizeof(omni::SessionAuthRequestPacket),
                "SessionAuthExtendedPacket must start with full SessionAuthRequestPacket");
    OMNI_CHECK(sizeof(omni::SessionAuthResponseExtendedPacket) > sizeof(omni::SessionAuthResponsePacket),
                "SessionAuthResponseExtendedPacket must extend SessionAuthResponsePacket cleanly");

    std::filesystem::remove(tmp_trust, ec);
    std::filesystem::remove(tmp_id, ec);
    std::filesystem::remove(tmp_prof, ec);
}

void TestOffstreamWindowRetryTracker() {
    using namespace omni::common;

    OffstreamWindowRetryTracker tracker;
    const uint64_t hwnd_id = 0x123456;
    OMNI_CHECK(tracker.TryAcquire(hwnd_id, 1000), "First relocation allowed immediately");
    OMNI_CHECK(!tracker.TryAcquire(hwnd_id, 2000), "Cooldown blocks immediate retry within 2500ms");
    OMNI_CHECK(tracker.TryAcquire(hwnd_id, 4000), "Second relocation allowed after cooldown");
    OMNI_CHECK(tracker.TryAcquire(hwnd_id, 7000), "Third relocation allowed after cooldown");
    OMNI_CHECK(!tracker.TryAcquire(hwnd_id, 15000), "Max burst cap suppresses further retries for 60s");
    OMNI_CHECK(tracker.TryAcquire(hwnd_id, 68000), "Tracker permits retry cleanly after suppression window expires");
}

void TestActiveSessionConflictAndAccessRequest() {
    using namespace omni;
    using namespace omni::host;

    // 1. Different user actively signed into a Windows RDP session -> triggers warning + request access
    auto c1 = EvaluateActiveSessionConflict(
        SESSION_MODE_RDP_LOGON, "alice@domain.com",
        1, "bob", false,
        2, "bob@domain.com");
    OMNI_CHECK(c1.has_conflict && c1.is_rdp_session && c1.target_session_id == 2,
                "Different user on active Windows RDP must trigger conflict on RDP session");

    // 2. Different user actively signed into unlocked local console -> triggers conflict
    auto c2 = EvaluateActiveSessionConflict(
        SESSION_MODE_RDP_LOGON, "alice",
        1, "bob", false,
        0xFFFFFFFF, "");
    OMNI_CHECK(c2.has_conflict && !c2.is_rdp_session && c2.target_session_id == 1,
                "Different user on unlocked console must trigger conflict");

    // 3. Different user on locked console with no active RDP -> no blocking conflict
    auto c3 = EvaluateActiveSessionConflict(
        SESSION_MODE_RDP_LOGON, "alice",
        1, "bob", true,
        0xFFFFFFFF, "");
    OMNI_CHECK(!c3.has_conflict, "Locked console session allows switching user without waiting 30s");

    // 4. Same user already in active Windows RDP session -> triggers warning + 30s approval before tscon handover
    auto c4 = EvaluateActiveSessionConflict(
        SESSION_MODE_RDP_LOGON, "terrell.eaton@gameloft.com",
        1, "", true,
        2, "terrell.eaton");
    OMNI_CHECK(c4.has_conflict && c4.is_rdp_session && c4.same_user_rdp_active && c4.target_session_id == 2,
                "Same user with active Windows RDP session must warn + request access before disconnecting RDP");

    // 4b. Mirror mode with active Windows RDP session -> triggers Host acceptance prompt on RDP session
    auto c4b = EvaluateActiveSessionConflict(
        SESSION_MODE_MIRROR, "",
        1, "", true,
        2, "terrell.eaton");
    OMNI_CHECK(c4b.has_conflict && !c4b.no_active_session && c4b.is_rdp_session && !c4b.same_user_rdp_active && c4b.target_session_id == 2,
                "Mirror connect with active Windows RDP session must require Host acceptance");

    // 4b2. Mirror mode gating: no active session (locked/logged-off) vs active Console vs active Omni RD
    auto m_none_logged_off = EvaluateActiveSessionConflict(
        SESSION_MODE_MIRROR, "",
        0xFFFFFFFF, "", true,
        0xFFFFFFFF, "", false);
    OMNI_CHECK(m_none_logged_off.no_active_session && !m_none_logged_off.has_conflict,
                "Mirror mode with no logged-in session must reject with no_active_session");

    auto m_none_locked = EvaluateActiveSessionConflict(
        SESSION_MODE_MIRROR, "",
        1, "terrell.eaton", true,
        0xFFFFFFFF, "", false);
    OMNI_CHECK(m_none_locked.no_active_session && !m_none_locked.has_conflict,
                "Mirror mode with locked console and no RDP/Omni session must reject with no_active_session");

    auto m_console = EvaluateActiveSessionConflict(
        SESSION_MODE_MIRROR, "",
        1, "terrell.eaton", false,
        0xFFFFFFFF, "", false);
    OMNI_CHECK(m_console.has_conflict && !m_console.no_active_session && !m_console.is_rdp_session && m_console.target_session_id == 1,
                "Mirror mode with unlocked physical console session must trigger Host acceptance prompt");

    auto m_omni_rd = EvaluateActiveSessionConflict(
        SESSION_MODE_MIRROR, "",
        1, "", false,
        0xFFFFFFFF, "", true);
    OMNI_CHECK(m_omni_rd.has_conflict && !m_omni_rd.no_active_session && m_omni_rd.target_session_id == 1,
                "Mirror mode with active Omni RD session must allow and trigger Host acceptance prompt");

    // 4c. Tray monitor rect matching fallback preserves Monitor 1 secondary taskbar association
    omni::common::DisplayWorkRect mons[2] = {
        { 0, 0, 1920, 1080 },
        { 1920, 0, 3840, 1080 }
    };
    omni::common::DisplayWorkRect tray_mon1{ 1920, 1000, 3840, 1080 };
    OMNI_CHECK(omni::common::FindBestMonitorIndexForTrayRect(tray_mon1, mons, 2) == 1,
                "Secondary tray rect must match Monitor 1 by coordinates");

    // 5. Coordinator: 30s auto-approve, manual Approve, and manual Deny
    HostAccessRequestCoordinator coord;
    auto p0 = coord.BeginOrPollRequest("10.0.0.5|cid1|alice", 1000);
    OMNI_CHECK(p0.spawned_new_prompt && p0.outcome == HostAccessRequestCoordinator::PollOutcome::Pending && p0.remaining_sec == 30,
                "Initial request spawns prompt with 30s countdown");
    auto p1 = coord.BeginOrPollRequest("10.0.0.5|cid1|alice", 16000);
    OMNI_CHECK(!p1.spawned_new_prompt && p1.outcome == HostAccessRequestCoordinator::PollOutcome::Pending && p1.remaining_sec == 15,
                "Polling at 15s updates remaining seconds cleanly without respawning prompt");
    auto p2 = coord.BeginOrPollRequest("10.0.0.5|cid1|alice", 31000);
    OMNI_CHECK(p2.outcome == HostAccessRequestCoordinator::PollOutcome::Approved,
                "Request must automatically approve after 30 seconds");
    OMNI_CHECK(coord.IsRecentlyApproved("10.0.0.5|cid1|alice", 35000),
                "Approved request remains honored across UDP retry grace window (<=10s)");
    OMNI_CHECK(!coord.IsRecentlyApproved("10.0.0.5|cid1|alice", 45000),
                "Approval grace expires cleanly after 10s");

    auto d0 = coord.BeginOrPollRequest("10.0.0.5|cid1|alice", 45000);
    OMNI_CHECK(d0.spawned_new_prompt && d0.outcome == HostAccessRequestCoordinator::PollOutcome::Pending,
                "Subsequent request after grace expiry starts cleanly");
    coord.SubmitDecision(d0.request_seq, false);
    auto d1 = coord.BeginOrPollRequest("10.0.0.5|cid1|alice", 46000);
    OMNI_CHECK(d1.outcome == HostAccessRequestCoordinator::PollOutcome::Denied,
                "Explicit Deny verdict on Host rejects request immediately");

    auto a0 = coord.BeginOrPollRequest("10.0.0.5|cid1|alice", 50000);
    coord.SubmitDecision(a0.request_seq, true);
    auto a1 = coord.BeginOrPollRequest("10.0.0.5|cid1|alice", 50500);
    OMNI_CHECK(a1.outcome == HostAccessRequestCoordinator::PollOutcome::Approved,
                "Explicit Approve verdict on Host grants access immediately");

    // 6. Coordinator Mirror mode: 60s wait, NO auto-approve on timeout (PollOutcome::TimedOut)
    auto m0 = coord.BeginOrPollRequest(
        "10.0.0.9|cid2|Mirror", 100000,
        HostAccessRequestCoordinator::kMirrorApproveTimeoutMs, false);
    OMNI_CHECK(m0.spawned_new_prompt && m0.outcome == HostAccessRequestCoordinator::PollOutcome::Pending && m0.remaining_sec == 60,
                "Mirror request starts with 60s non-auto-approving countdown");
    auto m1 = coord.BeginOrPollRequest(
        "10.0.0.9|cid2|Mirror", 130000,
        HostAccessRequestCoordinator::kMirrorApproveTimeoutMs, false);
    OMNI_CHECK(m1.outcome == HostAccessRequestCoordinator::PollOutcome::Pending && m1.remaining_sec == 30,
                "Mirror request does NOT auto-approve at 30s");
    auto m2 = coord.BeginOrPollRequest(
        "10.0.0.9|cid2|Mirror", 160000,
        HostAccessRequestCoordinator::kMirrorApproveTimeoutMs, false);
    OMNI_CHECK(m2.outcome == HostAccessRequestCoordinator::PollOutcome::TimedOut,
                "Mirror request expires as TimedOut at 60s instead of auto-approving");
    OMNI_CHECK(!coord.IsRecentlyApproved("10.0.0.9|cid2|Mirror", 161000),
                "Timed-out Mirror request must NOT grant approval grace");

    auto m3 = coord.BeginOrPollRequest(
        "10.0.0.9|cid3|Mirror", 200000,
        HostAccessRequestCoordinator::kMirrorApproveTimeoutMs, false);
    coord.SubmitTimeoutDecision(m3.request_seq);
    auto m4 = coord.BeginOrPollRequest(
        "10.0.0.9|cid3|Mirror", 201000,
        HostAccessRequestCoordinator::kMirrorApproveTimeoutMs, false);
    OMNI_CHECK(m4.outcome == HostAccessRequestCoordinator::PollOutcome::TimedOut,
                "Explicit TIMEOUT verdict from Host prompt transitions Mirror request to TimedOut");
}

void TestOffstreamMonitor2Placement() {
    using namespace omni::common;

    DisplayWorkRect streamed[2] = {
        { 0, 0, 1920, 1080 },       // Monitor 1
        { 1920, 0, 3840, 1080 }     // Monitor 2
    };

    // 1. Clicking a minimized app on Monitor 2's taskbar restores it to stale Monitor 1 / un-detached coords (0,0),
    //    but because it is foreground and cursor is on Monitor 2, it MUST stay on Monitor 2 (index 1).
    DisplayWorkRect restored_from_old_primary = { -1920, 100, -1000, 700 };
    size_t idx_taskbar = SelectBestStreamedMonitorIndexForOffstreamWindow(
        restored_from_old_primary, streamed, 2, true, 1, true);
    OMNI_CHECK(idx_taskbar == 1, "Foreground window restored while cursor is on Monitor 2 must snap to Monitor 2");

    // 2. App saved on former physical Monitor 2 (e.g. x=4000..4800) with cursor elsewhere must snap to nearest (Monitor 2).
    DisplayWorkRect former_mon2_win = { 4000, 100, 4800, 700 };
    size_t idx_nearest = SelectBestStreamedMonitorIndexForOffstreamWindow(
        former_mon2_win, streamed, 2, false, 0, false);
    OMNI_CHECK(idx_nearest == 1, "Off-stream window near Monitor 2 coordinates must snap to Monitor 2, not Monitor 1");

    // 3. Workspace coordinate conversion for minimized SetWindowPlacement with top taskbar (work.top = 48)
    DisplayWorkRect pri_work = { 0, 48, 1920, 1080 };
    DisplayWorkRect mon2_screen = { 2000, 100, 2800, 700 };
    auto ws = ConvertScreenRectToWorkspaceRect(mon2_screen, pri_work);
    OMNI_CHECK(ws.left == 2000 && ws.top == 52 && ws.right == 2800 && ws.bottom == 652,
                "ConvertScreenRectToWorkspaceRect must offset by primary work area origin");
}

void TestWindowLayoutLedgerAndMultiMonitorContinuity() {
    using namespace omni::common;

    WindowLayoutLedger ledger;
    DisplayWorkRect phys_mon2 = { 2560, 0, 5120, 1392 }; // 2560x1440 Monitor 2 with 48px taskbar
    DisplayWorkRect app_rect  = { 2816, 140, 4352, 1114 }; // Centered-ish window on Monitor 2
    std::string app_key = WindowLayoutLedger::BuildAppKey("Code.exe", "Chrome_WidgetWin_1");
    OMNI_CHECK(app_key == "code.exe|chrome_widgetwin_1", "BuildAppKey must normalize case cleanly");

    auto rec = WindowLayoutLedger::MakeRecordFromRects(1, phys_mon2, app_rect, false, false, 1000);
    ledger.RecordWindow(0x123456, app_key, rec);
    ledger.RecordTaskbarSpecs({
        { 0, kTaskbarEdgeBottom, 92, 1920, 1080 },
        { 1, kTaskbarEdgeBottom, 48, 2560, 1440 }
    });

    // 1. Even if Windows collapses the window to Monitor 0 during Physical -> Virtual or RDP handover,
    //    ResolveTargetMonitorOrdinal must recover Monitor 1 (index 1) from the ledger!
    size_t recovered_ord = ledger.ResolveTargetMonitorOrdinal(0x123456, app_key, 0, 2, true);
    OMNI_CHECK(recovered_ord == 1, "Collapsed Monitor 2 window must recover Monitor 2 from WindowLayoutLedger");

    // 2. Proportional scaling across different resolutions (2560x1440 physical -> 1920x1080 virtual)
    DisplayWorkRect virt_mon2 = { 1920, 0, 3840, 1040 };
    auto mapped = WindowLayoutLedger::ResolveRectForTargetMonitor(rec, virt_mon2);
    OMNI_CHECK(mapped.x >= virt_mon2.left && mapped.x + mapped.w <= virt_mon2.right,
                "Mapped virtual Monitor 2 window must stay cleanly inside Monitor 2 horizontal bounds");
    OMNI_CHECK(mapped.y >= virt_mon2.top && mapped.y + mapped.h <= virt_mon2.bottom,
                "Mapped virtual Monitor 2 window must stay cleanly inside Monitor 2 vertical bounds");

    // 3. Minimized taskbar restore on Monitor 2: cursor is on Monitor 2 (index 1)
    size_t restore_ord = ledger.ResolveTargetMonitorOrdinal(0x999999, "teams.exe|widget", 0, 2, true, true, 1, true);
    OMNI_CHECK(restore_ord == 1, "Taskbar restore while cursor is on Monitor 2 must keep app on Monitor 2");

    // 4. Persist to disk and reload in a fresh ledger (survives Host restart & Physical <-> Virtual <-> RDP)
    char tmp_dir[MAX_PATH] = {};
    GetTempPathA(MAX_PATH, tmp_dir);
    std::string ledger_file = std::string(tmp_dir) + "omni_rd_test_window_layout.ini";
    OMNI_CHECK(ledger.SaveToFile(ledger_file), "WindowLayoutLedger::SaveToFile must succeed");

    WindowLayoutLedger reloaded;
    OMNI_CHECK(reloaded.LoadFromFile(ledger_file), "WindowLayoutLedger::LoadFromFile must succeed");
    WindowPlacementRecord loaded_rec{};
    OMNI_CHECK(reloaded.LookupByAppKey(app_key, loaded_rec) && loaded_rec.monitor_ordinal == 1,
                "Reloaded ledger must preserve app's Monitor 2 assignment across restarts");
    auto loaded_tb = reloaded.GetTaskbarSpecs();
    OMNI_CHECK(loaded_tb.size() == 2 && loaded_tb[0].thickness == 92 && loaded_tb[1].thickness == 48,
                "Reloaded ledger must preserve per-monitor taskbar dimensions");
    DeleteFileA(ledger_file.c_str());
}

void TestMttVddConfigAndAllResolutions() {
    using omni::host::ParsecVddManager;

    std::vector<std::pair<int, int>> custom_res = { { 1720, 1440 }, { 2560, 1080 } };
    std::string sig_a = ParsecVddManager::BuildMttConfigSignature(2, false, custom_res);
    std::string sig_b = ParsecVddManager::BuildMttConfigSignature(3, false, custom_res);
    std::string sig_c = ParsecVddManager::BuildMttConfigSignature(2, true, custom_res);
    OMNI_CHECK(sig_a != sig_b, "Different monitor counts must produce distinct MttVDD config signatures");
    OMNI_CHECK(sig_a != sig_c, "HDR state change must produce distinct MttVDD config signature");
    OMNI_CHECK(sig_a.find("hwc1") != std::string::npos, "MttVDD config signature must assert HardwareCursor=true");

    // Verify WriteMttSettingsXml includes HardwareCursor=true, exact count, and standard + ultrawide + 5K + custom sizes
    char tmp_dir[MAX_PATH] = {};
    GetTempPathA(MAX_PATH, tmp_dir);
    std::string test_vdd_dir = std::string(tmp_dir) + "omni_rd_test_mttvdd";
    CreateDirectoryA(test_vdd_dir.c_str(), nullptr);
    OMNI_CHECK(ParsecVddManager::WriteMttSettingsXml(2, false, custom_res, test_vdd_dir),
                "WriteMttSettingsXml must write valid MttVDD XML config");
    std::string xml_path = test_vdd_dir + "\\vdd_settings.xml";
    std::ifstream in(xml_path, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    DeleteFileA(xml_path.c_str());
    RemoveDirectoryA(test_vdd_dir.c_str());
    OMNI_CHECK(content.find("<count>2</count>") != std::string::npos, "XML must match exact requested monitor count");
    OMNI_CHECK(content.find("<cursor>") != std::string::npos && content.find("<colour>") != std::string::npos &&
               content.find("<iddcx>") != std::string::npos,
               "XML must emit MttVDD 26.12.3 <cursor>, <colour>, and <iddcx> sections");
    OMNI_CHECK(content.find("<SendLogsThroughPipe>false</SendLogsThroughPipe>") != std::string::npos,
               "XML must disable MttVDD pipe logging to keep hot frame path overhead zero");
    OMNI_CHECK(content.find("<HardwareCursor>true</HardwareCursor>") != std::string::npos,
               "XML must enable HardwareCursor so the Host cursor never trails behind the local Client cursor");
    OMNI_CHECK(content.find("<SDR10bit>false</SDR10bit>") != std::string::npos, "SDR10bit must stay false to avoid HDRPlus conflict");
    OMNI_CHECK(content.find("<D3D12SwapChain>true</D3D12SwapChain>") != std::string::npos,
               "XML must enable D3D12SwapChain on IddCx 1.11 (with automatic D3D11 fallback)");
    OMNI_CHECK(content.find("<StaticDesktopReencodeFrameCount>2</StaticDesktopReencodeFrameCount>") != std::string::npos,
               "XML must request 2 static desktop reencode frames so minimize/maximize tails settle cleanly");
    OMNI_CHECK(content.find("<width>1920</width>") != std::string::npos, "XML must support 1080p");
    OMNI_CHECK(content.find("<width>3440</width>") != std::string::npos, "XML must support 21:9 ultrawide 3440x1440");
    OMNI_CHECK(content.find("<width>5120</width>") != std::string::npos, "XML must support 32:9 super-ultrawide 5120x1440");
    OMNI_CHECK(content.find("<width>1720</width>") != std::string::npos, "XML must inject custom client resolutions");
    OMNI_CHECK(content.find("<g_refresh_rate>240</g_refresh_rate>") == std::string::npos,
               "Refresh rates must stay <= 144Hz so pixelRate stays safe across all GPUs");

    // Verify MttVDD driver version comparison catches legacy 24.12.24 (11.30.4.434) for auto-upgrade to 26.12.3
    OMNI_CHECK(!ParsecVddManager::IsDriverVersionAtLeast("11.30.4.434", 26, 12),
               "Legacy MttVDD 24.12.24 (11.30.4.434) must be flagged as older than 26.12");
    OMNI_CHECK(ParsecVddManager::IsDriverVersionAtLeast("26.12.3.103", 26, 12),
               "MttVDD 26.12.3.103 must satisfy minimum 26.12 requirement");
    OMNI_CHECK(!ParsecVddManager::IsDriverVersionAtLeast("", 26, 12),
               "Empty driver version string must return false");

    // Verify runtime stream_tuning.ini parsing & WGC-on-VDD Auto backend selection policy
    {
        using namespace omni::common;
        HostStreamTuning def_t = ParseHostStreamTuningIni("# comment\n; empty\n");
        OMNI_CHECK(def_t.capture == CaptureBackendPreference::Auto, "Default capture tuning must be Auto");
        OMNI_CHECK(def_t.encoder == EncoderBackendPreference::Auto, "Default encoder tuning must be Auto");
        OMNI_CHECK(ShouldPreferWgcCapture(CaptureBackendPreference::Auto, true, false),
                    "Auto capture must prefer WGC on virtual displays (MttVDD) in interactive sessions");
        OMNI_CHECK(!ShouldPreferWgcCapture(CaptureBackendPreference::Auto, false, false),
                    "Auto capture must keep DXGI_DD on physical displays");
        OMNI_CHECK(!ShouldPreferWgcCapture(CaptureBackendPreference::Auto, true, true),
                    "Auto capture must disable WGC inside SM_REMOTESESSION");

        HostStreamTuning ov_t = ParseHostStreamTuningIni("capture = dxgi\nencoder = sw # test\n");
        OMNI_CHECK(ov_t.capture == CaptureBackendPreference::Dxgi, "INI capture=dxgi must parse as Dxgi");
        OMNI_CHECK(ov_t.encoder == EncoderBackendPreference::Software, "INI encoder=sw must parse as Software");
        OMNI_CHECK(!ShouldPreferWgcCapture(ov_t.capture, true, false), "Explicit dxgi override must disable WGC on VDD");
        OMNI_CHECK(ShouldPreferWgcCapture(ParseCaptureBackendPreference("wgc"), false, false),
                    "Explicit wgc override must enable WGC even on physical displays");
    }
}

void TestTaskbarMergeAndTrayMonitorMapping() {
    using namespace omni::common;

    // 1. Multi-monitor taskbar specs (Mon 0 = 92px 3-row, Mon 1 = 61px 2-row) MUST survive
    //    a subsequent 1-monitor physical capture (e.g. after terminating Windows RDP)!
    WindowLayoutLedger ledger;
    ledger.RecordTaskbarSpecs({
        { 0, kTaskbarEdgeBottom, 92, 1920, 1080 },
        { 1, kTaskbarEdgeBottom, 61, 1920, 1080 }
    });
    // Simulate 1-monitor physical fallback capture:
    ledger.RecordTaskbarSpecs({
        { 0, kTaskbarEdgeBottom, 92, 1920, 1080 }
    });
    auto tb_after = ledger.GetTaskbarSpecs();
    OMNI_CHECK(tb_after.size() == 2 && tb_after[0].thickness == 92 && tb_after[1].thickness == 61,
                "1-monitor physical capture must NEVER erase Monitor 1's persisted 61px taskbar height");

    // 2. ResolveMergedTaskbarSpec recovers Monitor 0 (92px) AND Monitor 1 (61px) even when
    //    only 1 live physical monitor spec was captured at connect time.
    PersistedTaskbarSpec live_one[1] = { { 0, kTaskbarEdgeBottom, 92, 1920, 1080 } };
    PersistedTaskbarSpec out0{}, out1{};
    OMNI_CHECK(ledger.ResolveMergedTaskbarSpec(0, live_one, 1, out0) && out0.thickness == 92,
                "Merged Monitor 0 taskbar spec must resolve to 92px");
    OMNI_CHECK(ledger.ResolveMergedTaskbarSpec(1, live_one, 1, out1) && out1.thickness == 61,
                "Merged Monitor 1 taskbar spec must recover persisted 61px height after 1-monitor gap");

    // 2b. If Monitor 1 has NO persisted spec yet, NEVER copy Monitor 0's 3-row (92px) height onto Monitor 1!
    WindowLayoutLedger single_mon_ledger;
    single_mon_ledger.RecordTaskbarSpecs({ { 0, kTaskbarEdgeBottom, 92, 1920, 1080 } });
    PersistedTaskbarSpec out_missing{};
    OMNI_CHECK(!single_mon_ledger.ResolveMergedTaskbarSpec(1, live_one, 1, out_missing),
                "Unknown Monitor 1 taskbar height must NEVER inherit Monitor 0's 3-row 92px height");

    // 2c. A collapsed 1-monitor fallback taskbar (e.g. 40px after MttVDD disconnect) must NEVER
    //     override Monitor 0's persisted multi-monitor 92px taskbar height!
    PersistedTaskbarSpec live_one_shrunk[1] = { { 0, kTaskbarEdgeBottom, 40, 1920, 1080 } };
    PersistedTaskbarSpec out0_persisted{};
    OMNI_CHECK(ledger.ResolveMergedTaskbarSpec(0, live_one_shrunk, 1, out0_persisted) && out0_persisted.thickness == 92,
                "1-monitor shrunk fallback height must NEVER override persisted 92px Monitor 0 height");

    // 2d. Cursor resting on Monitor 1 desktop (cursor_in_taskbar=false) must NEVER drag a remembered
    //     Monitor 0 window onto Monitor 1 during MinimizeEnd / unlock!
    WindowLayoutLedger cur_ledger;
    std::string putty_key = WindowLayoutLedger::BuildAppKey("putty.exe", "PuTTY");
    cur_ledger.RecordWindow(0x333300ULL, putty_key,
                            WindowLayoutLedger::MakeRecordFromRects(0, {0,0,1920,988}, {100,100,900,700}, false, false, 1000));
    OMNI_CHECK(cur_ledger.ResolveTargetMonitorOrdinal(0x333300ULL, putty_key, 0, 2, true, true, 1, true, false) == 0,
                "Cursor sitting on Monitor 1 outside taskbar must NEVER move Monitor 0 window to Monitor 1");
    OMNI_CHECK(cur_ledger.ResolveTargetMonitorOrdinal(0x333300ULL, putty_key, 0, 2, true, true, 1, true, true) == 0,
                "Remembered Monitor 0 HWND must stay on Monitor 0 unless live_detected collapsed without match");

    // 3. Per-HWND persistence in window_layout.ini distinguishes two separate Edge windows
    //    (one on Monitor 0, one on Monitor 1) even across Host agent restarts!
    DisplayWorkRect mon0_work = { 0, 0, 1920, 988 };
    DisplayWorkRect mon1_work = { 1920, 0, 3840, 1019 };
    std::string edge_key = WindowLayoutLedger::BuildAppKey("msedge.exe", "Chrome_WidgetWin_1");
    auto edge_m0 = WindowLayoutLedger::MakeRecordFromRects(0, mon0_work, { 100, 100, 1200, 800 }, false, false, 1000);
    auto edge_m1 = WindowLayoutLedger::MakeRecordFromRects(1, mon1_work, { 2020, 100, 3600, 900 }, true, false, 1001);
    ledger.RecordWindow(0x111100ULL, edge_key, edge_m0);
    ledger.RecordWindow(0x222200ULL, edge_key, edge_m1);

    char tmp_dir[MAX_PATH] = {};
    GetTempPathA(MAX_PATH, tmp_dir);
    std::string ini_path = std::string(tmp_dir) + "omni_rd_test_hwnd_layout.ini";
    OMNI_CHECK(ledger.SaveToFile(ini_path), "SaveToFile with [Hwnds] must succeed");

    WindowLayoutLedger reloaded;
    OMNI_CHECK(reloaded.LoadFromFile(ini_path), "LoadFromFile with [Hwnds] must succeed");
    DeleteFileA(ini_path.c_str());

    WindowPlacementRecord r0{}, r1{};
    OMNI_CHECK(reloaded.LookupBest(0x111100ULL, edge_key, r0) && r0.monitor_ordinal == 0,
                "Reloaded [Hwnds] must keep Edge window #1 on Monitor 0");
    OMNI_CHECK(reloaded.LookupBest(0x222200ULL, edge_key, r1) && r1.monitor_ordinal == 1,
                "Reloaded [Hwnds] must keep Edge window #2 on Monitor 1");

    // 4. SelectTrayTargetMonitorIndex must NEVER yank Shell_TrayWnd onto a non-primary virtual monitor
    //    (curtain fallback mode), which previously collided with Monitor 1's Shell_SecondaryTrayWnd!
    const bool curtain_mode_pri[2] = { false, false };
    OMNI_CHECK(SelectTrayTargetMonitorIndex(true, SIZE_MAX, curtain_mode_pri, 2) == SIZE_MAX,
                "Shell_TrayWnd on un-detached physical primary must NOT be forced onto non-primary Virtual 0");
    OMNI_CHECK(SelectTrayTargetMonitorIndex(false, 0, curtain_mode_pri, 2) == 0,
                "Shell_SecondaryTrayWnd on Virtual 0 must map to Virtual 0");
    OMNI_CHECK(SelectTrayTargetMonitorIndex(false, 1, curtain_mode_pri, 2) == 1,
                "Shell_SecondaryTrayWnd on Virtual 1 must map to Virtual 1");

    const bool pure_virtual_pri[2] = { true, false };
    OMNI_CHECK(SelectTrayTargetMonitorIndex(true, SIZE_MAX, pure_virtual_pri, 2) == 0,
                "Shell_TrayWnd must map to Primary Virtual 0 when Virtual 0 is Windows Primary");
    OMNI_CHECK(SelectTrayTargetMonitorIndex(false, 1, pure_virtual_pri, 2) == 1,
                "Shell_SecondaryTrayWnd on Virtual 1 must map to Virtual 1 in pure virtual mode");

    // 5. Verify layout-settling session notice wire constants stay distinct and backward-compatible
    OMNI_CHECK(omni::SESSION_NOTICE_LAYOUT_SETTLING == 5 && omni::SESSION_NOTICE_LAYOUT_READY == 6,
                "Layout settling/ready SessionNoticeType wire IDs must match protocol contract");
}

void TestLargeClipboardAndMultiLaunchContinuity() {
    using namespace omni::common;

    // 1. Large UTF-8 clipboard text (> 64 KB) must NOT be truncated and must compress & reassemble cleanly
    OMNI_CHECK(CLIPBOARD_TEXT_MAX_BYTES >= 1024 * 1024,
                "CLIPBOARD_TEXT_MAX_BYTES must allow multi-megabyte text pastes (>= 1 MB)");

    std::string large_text;
    large_text.reserve(520000);
    for (int i = 0; i < 8000; ++i) {
        large_text += "Line " + std::to_string(i) + ": Omni RD seamless multi-monitor clipboard transfer test payload.\n";
    }
    OMNI_CHECK(large_text.size() > 65536 && large_text.size() <= CLIPBOARD_TEXT_MAX_BYTES,
                "Test text exceeds legacy 64 KB limit cleanly");

    std::string comp_blob;
    OMNI_CHECK(CompressClipboardPayload(large_text, comp_blob) && comp_blob.size() * 2 < large_text.size(),
                "Structured large text must compress >2x via LZ77");
    std::string decomp_blob;
    OMNI_CHECK(DecompressClipboardPayload(comp_blob, decomp_blob) && decomp_blob == large_text,
                "DecompressClipboardPayload must recover >500 KB text byte-for-byte");

    auto large_frags = BuildClipboardFragments(large_text, omni::INPUT_MSG_CLIPBOARD, 777, omni::CLIPBOARD_FORMAT_TEXT);
    OMNI_CHECK(!large_frags.empty() && large_frags.size() < 200,
                ">500 KB text must compactly fragment via wire compression");

    ClipboardReassembler large_reasm;
    std::string reasm_large;
    uint8_t reasm_fmt = 255;
    bool done_large = false;
    // Reverse order delivery tests out-of-order + compressed flag stripping
    for (size_t i = large_frags.size(); i > 0; --i) {
        done_large = large_reasm.AcceptFragment(large_frags[i - 1].data(), large_frags[i - 1].size(), reasm_large, &reasm_fmt);
    }
    OMNI_CHECK(done_large && reasm_fmt == omni::CLIPBOARD_FORMAT_TEXT && reasm_large == large_text,
                "Reassembled >500 KB text must match byte-for-byte with clean TEXT format ID");

    // 2. High-entropy >64 KB incompressible text must fall back cleanly to raw wire without truncation
    std::string rand_large(260000, '\0');
    uint32_t rng = 0x9E3779B9u;
    for (size_t i = 0; i < rand_large.size(); ++i) {
        rng = rng * 1664525u + 1013904223u;
        rand_large[i] = static_cast<char>('A' + ((rng >> 20) % 26));
    }
    auto rand_frags = BuildClipboardFragments(rand_large, omni::INPUT_MSG_CLIPBOARD, 778, omni::CLIPBOARD_FORMAT_TEXT);
    OMNI_CHECK(rand_frags.size() > 180, "Incompressible 260 KB text stays within UDP fragment protocol bounds");
    ClipboardReassembler rand_reasm;
    std::string rx_rand;
    uint8_t rx_rand_fmt = 255;
    bool done_rand = false;
    for (size_t i = 0; i < rand_frags.size(); ++i) {
        done_rand = rand_reasm.AcceptFragment(rand_frags[i].data(), rand_frags[i].size(), rx_rand, &rx_rand_fmt);
    }
    OMNI_CHECK(done_rand && rx_rand_fmt == omni::CLIPBOARD_FORMAT_TEXT && rx_rand == rand_large,
                "Incompressible >250 KB text must round-trip cleanly");

    // 3. Multi-launch window placement continuity: simulate Launch 1 recording 25+ Monitor 2 windows,
    //    then Launch 2/3/4 enumerating live windows after unlock and resolving back to Monitor 2.
    WindowLayoutLedger ledger;
    const DisplayWorkRect mon0{ 0, 0, 1920, 1019 };
    const DisplayWorkRect mon1{ 1920, 0, 3840, 1019 };
    for (uint64_t i = 1; i <= 30; ++i) {
        size_t mon_ord = (i % 2 == 0) ? 1 : 0;
        const DisplayWorkRect& mr = (mon_ord == 1) ? mon1 : mon0;
        std::string key = WindowLayoutLedger::BuildAppKey("app" + std::to_string(i) + ".exe", "WinClass");
        auto rec = WindowLayoutLedger::MakeRecordFromRects(
            mon_ord, mr, DisplayWorkRect{ mr.left + 80, mr.top + 60, mr.left + 900, mr.top + 700 },
            (i % 3 == 0), false, 1000 + static_cast<int64_t>(i));
        ledger.RecordWindow(0xABC000ULL + i, key, rec);
    }
    // Even if Launch 2->3->4 momentarily starts collapsed on Monitor 0 (live src_ordinal=0),
    // every single HWND resolves back to its original Launch 1 monitor ordinal without scrambling.
    int m0_cnt = 0, m1_cnt = 0;
    for (uint64_t i = 1; i <= 30; ++i) {
        std::string key = WindowLayoutLedger::BuildAppKey("app" + std::to_string(i) + ".exe", "WinClass");
        size_t resolved = ledger.ResolveTargetMonitorOrdinal(0xABC000ULL + i, key, 0, 2, true);
        if (resolved == 0) ++m0_cnt;
        else if (resolved == 1) ++m1_cnt;
    }
    OMNI_CHECK(m0_cnt == 15 && m1_cnt == 15,
                "All 30 windows across Launches 2..4 must resolve deterministically back to original monitors");

    // 4. Verify deep static idle relaxes cleanly to 1 FPS (1000ms) FLAG_IDLE_HEARTBEAT keepalive
    OMNI_CHECK(ComputeIdleFloorIntervalUs(60'000'000) == 1'000'000,
                "After 60s static idle, stream emits lightweight 1 FPS FLAG_IDLE_HEARTBEAT keepalive without wasting GPU/LAN");

    // 5. Verify persisted multi-row taskbars are protected against collapsed Windows RDP startups
    //    and mid-session Explorer 1-row snapbacks, while allowing intentional user multi-row tweaks.
    ledger.Clear();
    ledger.RecordTaskbarSpecs({
        PersistedTaskbarSpec{ 0, kTaskbarEdgeBottom, 92, 1920, 1080 },
        PersistedTaskbarSpec{ 1, kTaskbarEdgeBottom, 61, 1920, 1080 },
    });
    PersistedTaskbarSpec collapsed_rdp_startup[2] = {
        PersistedTaskbarSpec{ 0, kTaskbarEdgeBottom, 61, 1920, 1080 },
        PersistedTaskbarSpec{ 1, kTaskbarEdgeBottom, 61, 1920, 1080 },
    };
    OMNI_CHECK(ledger.ShouldRestorePersistedTaskbars(collapsed_rdp_startup, 2, false),
               "Startup after collapsed RDP (tb_0 92->61) must restore ledger instead of overwriting it");
    OMNI_CHECK(!ledger.ShouldRestorePersistedTaskbars(collapsed_rdp_startup, 2, true),
               "Steady session 92->61 adjustment must not trip unexpected 1-row collapse guard");
    PersistedTaskbarSpec explorer_1row_snap[2] = {
        PersistedTaskbarSpec{ 0, kTaskbarEdgeBottom, 92, 1920, 1080 },
        PersistedTaskbarSpec{ 1, kTaskbarEdgeBottom, 40, 1920, 1080 },
    };
    OMNI_CHECK(ledger.ShouldRestorePersistedTaskbars(explorer_1row_snap, 2, true),
               "Explorer snapping secondary 2-row 61px taskbar down to 1-row 40px must trigger restore");
    PersistedTaskbarSpec matching_live[2] = {
        PersistedTaskbarSpec{ 0, kTaskbarEdgeBottom, 92, 1920, 1080 },
        PersistedTaskbarSpec{ 1, kTaskbarEdgeBottom, 61, 1920, 1080 },
    };
    OMNI_CHECK(!ledger.ShouldRestorePersistedTaskbars(matching_live, 2, false),
               "Matching 92px/61px live taskbars must not unnecessarily trigger startup restore");

    // 6. Verify 60 Hz outputs avoid post-AcquireNextFrame capture sleep stalls while >max_capture_fps throttles cleanly
    OMNI_CHECK(ComputeDxgiBurstThrottleIntervalUs(60, 120) == 0 &&
               ComputeDxgiBurstThrottleIntervalUs(60, 60) == 0,
               "60Hz displays must not sleep after AcquireNextFrame delivers a new frame");
    OMNI_CHECK(ComputeDxgiBurstThrottleIntervalUs(144, 120) == ComputeCaptureMinIntervalUs(120) &&
               ComputeDxgiBurstThrottleIntervalUs(144, 120) > 0,
               "144Hz output capped at 120fps must still pace bursts cleanly");

    // 7. Verify non-blocking SystemMetricsSampler::SampleAsyncCached returns cleanly in sub-millisecond time
    omni::common::SystemMetricsSampler async_sampler;
    auto t0 = std::chrono::steady_clock::now();
    (void)async_sampler.SampleAsyncCached();
    auto dt_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    OMNI_CHECK(dt_ms < 25, "SampleAsyncCached must return without blocking main input/render loop");
}

void TestLowLatencyMotionAndConnectRecovery() {
    using namespace omni::common;
    using namespace omni::client;

    // 1. Verify DPB-safe Host TX queue pruning
    struct FakeTxFrame {
        uint32_t stream_id = 0;
        bool is_keyframe = false;
        uint32_t tag = 0;
    };

    // Case A: Incoming IDR on congested stream 0 drops stale P-frames on stream 0 cleanly with requires_idr=false
    std::deque<FakeTxFrame> q1;
    for (uint32_t i = 0; i < 12; ++i) {
        q1.push_back({0, i == 0, i});
        q1.push_back({1, i == 0, 100 + i});
    }
    auto res_idr = PruneVideoTxQueueDpbSafe(q1, 0, true, 24);
    OMNI_CHECK(res_idr.dropped_count == 12 && !res_idr.requires_idr,
               "Incoming keyframe must purge prior frames of its own stream without broken DPB or touching stream 1");
    OMNI_CHECK(q1.size() == 12 && q1.front().stream_id == 1,
               "Stream 1 queued frames must remain intact when Stream 0 keyframe supersedes Stream 0 backlog");

    // Case B: P-frame overflow with no queued IDR purges victim stream and arms IDR recovery (never silent middle-P drop!)
    std::deque<FakeTxFrame> q2;
    for (uint32_t i = 0; i < 20; ++i) {
        q2.push_back({0, false, i});
    }
    for (uint32_t i = 0; i < 4; ++i) {
        q2.push_back({1, false, 200 + i});
    }
    auto res_p = PruneVideoTxQueueDpbSafe(q2, 0, false, 24);
    OMNI_CHECK(res_p.dropped_count == 20 && res_p.requires_idr && res_p.idr_stream_id == 0,
               "Congestion dropping P-frames without a newer IDR must purge victim stream and request recovery IDR");
    OMNI_CHECK(q2.size() == 4, "Non-congested Stream 1 frames must survive Stream 0 congestion purge");

    // 2. Verify 4-slot StreamReassembler tolerates UDP burst reordering across 3 frames without IDR stall
    StreamReassembler sr;
    std::vector<uint16_t> delivered_fids;
    std::atomic<uint64_t> idr_reqs{0};
    std::atomic<uint64_t> fec_cnt{0};
    std::atomic<uint64_t> gap_cnt{0};

    auto feed = [&](uint16_t fid, uint16_t frag, uint16_t total, bool kf, uint8_t fill_byte) {
        omni::VideoPacketHeader hdr{};
        hdr.stream_id = 0;
        hdr.frame_id = fid;
        hdr.fragment_idx = frag;
        hdr.total_fragments = total;
        hdr.flags = kf ? omni::FLAG_KEYFRAME : omni::FLAG_NONE;
        if (frag + 1 == total) hdr.flags |= omni::FLAG_END_OF_FRAME;
        hdr.capture_qpc_us = 1000ULL + fid * 16667ULL;
        uint8_t payload[omni::MAX_UDP_PAYLOAD_SIZE];
        std::memset(payload, fill_byte, sizeof(payload));
        ClientNetworkEngine::ProcessStreamPacket(
            sr, &hdr, payload, (frag + 1 == total) ? 512u : omni::MAX_UDP_PAYLOAD_SIZE,
            2'000'000ULL + fid * 16667ULL,
            [&]() { idr_reqs.fetch_add(1); },
            [&](FrameReassemblySlot& sl) { delivered_fids.push_back(sl.frame_id); },
            &fec_cnt, &gap_cnt, nullptr);
    };

    // Frame 10 (IDR, 2 frags), Frame 11 (2 frags), Frame 12 (2 frags), Frame 13 (1 frag) with interleaving:
    // Notice Frame 12 & 13 start BEFORE Frame 11's final fragment arrives (1-2 frame UDP reordering!).
    feed(10, 0, 2, true, 0xAA);
    feed(10, 1, 2, true, 0xAA);
    feed(11, 0, 2, false, 0xBB);
    feed(12, 0, 2, false, 0xCC);
    feed(12, 1, 2, false, 0xCC);
    feed(13, 0, 1, false, 0xDD);
    feed(11, 1, 2, false, 0xBB); // Late tail of Frame 11 completes the whole chain in order!

    OMNI_CHECK(idr_reqs.load() == 0 && gap_cnt.load() == 0,
               "4-slot reassembler must absorb 2-frame UDP reordering without spurious awaiting_idr stall");
    OMNI_CHECK(delivered_fids.size() == 4 &&
               delivered_fids[0] == 10 && delivered_fids[1] == 11 &&
               delivered_fids[2] == 12 && delivered_fids[3] == 13,
               "Frames reordered inside 4-slot window must deliver in strict ascending frame_id order");

    // 3. Verify genuine >=4 frame packet loss enters awaiting_idr and cleanly recovers on next IDR
    feed(20, 0, 1, false, 0x11); // Jumped 13 -> 20 (>=4 frames skipped)
    OMNI_CHECK(sr.awaiting_idr && idr_reqs.load() == 1 && delivered_fids.size() == 4,
               "Skipping >=4 frames must arm awaiting_idr, ignore P-frames, and request IDR");
    feed(21, 0, 1, false, 0x22); // Still P-frame while awaiting_idr -> dropped
    OMNI_CHECK(delivered_fids.size() == 4, "Orphan P-frame while awaiting_idr must not be delivered");
    feed(22, 0, 1, true, 0x33); // Recovery IDR
    OMNI_CHECK(!sr.awaiting_idr && delivered_fids.size() == 5 && delivered_fids.back() == 22,
               "Recovery IDR must clear awaiting_idr and immediately resume delivery");

    // 4. Verify Host stream restart at wire frame_id=0 (e.g. Winlogon PID -> Desktop PID handoff)
    // does NOT stall behind prior frame_id=0..3 or awaiting_idr state
    StreamReassembler sr_restart;
    sr_restart.Reset();
    std::vector<uint16_t> restart_fids;
    std::atomic<uint64_t> restart_idr_reqs{0};
    auto feed_restart = [&](uint16_t fid, bool kf) {
        omni::VideoPacketHeader hdr{};
        hdr.stream_id = 0;
        hdr.frame_id = fid;
        hdr.fragment_idx = 0;
        hdr.total_fragments = 1;
        hdr.flags = (kf ? omni::FLAG_KEYFRAME : omni::FLAG_NONE) | omni::FLAG_END_OF_FRAME;
        hdr.capture_qpc_us = 1000ULL + fid * 16667ULL;
        uint8_t payload[256] = {};
        ClientNetworkEngine::ProcessStreamPacket(
            sr_restart, &hdr, payload, sizeof(payload), 2'000'000ULL + fid * 16667ULL,
            [&]() { restart_idr_reqs.fetch_add(1); },
            [&](FrameReassemblySlot& sl) { restart_fids.push_back(sl.frame_id); },
            nullptr, nullptr, nullptr);
    };
    feed_restart(0, true);
    feed_restart(1, false);
    feed_restart(2, false);
    feed_restart(3, false);
    // Simulate new Host PID restarting Stream 0 from wire frame_id=0..2 (IDR on 0):
    feed_restart(0, true);
    feed_restart(1, false);
    feed_restart(2, false);
    OMNI_CHECK(restart_fids.size() == 7 &&
               restart_fids[4] == 0 && restart_fids[5] == 1 && restart_fids[6] == 2 &&
               restart_idr_reqs.load() == 0,
               "Host stream restart at frame_id=0 IDR must immediately deliver restarted frames 0..2 cleanly");

    // 5. Verify idle heartbeat floor holds off duplicate encodes for 250ms so 100% of GPU VEnc
    // serves real DWM Dirty frames and any 25-250ms mid-drag VSync stall is truthfully measured on the HUD
    OMNI_CHECK(omni::common::ComputeRefreshAwareIdleFloorIntervalUs(16'000, 16'000, 60) == 250'000,
               "Active motion (<250ms since last Dirty) must hold 250ms floor so duplicate Idle encodes never steal VBlanks");
    OMNI_CHECK(omni::common::ComputeRefreshAwareIdleFloorIntervalUs(100'000, 100'000, 60) == 250'000,
               "Mid-animation window (<250ms) must not inject fake keepalive frames that mask stalls");
    OMNI_CHECK(omni::common::ComputeRefreshAwareIdleFloorIntervalUs(100'000, 16'000, 120) == 250'000,
               "120 Hz active motion must also suppress duplicate keepalive encodes");

    // 6. Verify smart idle bandwidth relaxation + DXGI acquire timeout scaling
    OMNI_CHECK(omni::common::ComputeRefreshAwareIdleFloorIntervalUs(500'000, 500'000, 60) == 1'000'000,
               "Static desktop (>=500ms) emits lightweight 1 FPS FLAG_IDLE_HEARTBEAT keepalive");
    OMNI_CHECK(omni::common::ComputeRefreshAwareIdleFloorIntervalUs(5'000'000, 5'000'000, 60) == 1'000'000,
               "Deep static monitor maintains 1 FPS keepalive");
    OMNI_CHECK(omni::common::ComputeRefreshAwareIdleFloorIntervalUs(20'000, 5'000'000, 60) == 1'000'000,
               "Hover/drag input on a static monitor must not trigger duplicate encodes without dirty pixels");

    OMNI_CHECK(omni::common::ComputeDxgiAcquireTimeoutMs(200'000, 200'000) == 2u,
               "Active capture polls event-driven AcquireNextFrame with 2ms timeout");
    OMNI_CHECK(omni::common::ComputeDxgiAcquireTimeoutMs(2'500'000, 2'500'000) == 8u,
               "Settle phase uses 8ms AcquireNextFrame timeout");
    OMNI_CHECK(omni::common::ComputeDxgiAcquireTimeoutMs(6'000'000, 6'000'000) == 16u,
               "Deep idle monitor uses 16ms event-driven AcquireNextFrame timeout to cut syscall wakeups");

    // 7. Verify FLAG_IDLE_HEARTBEAT propagates through UDP frame reassembler without colliding with other flags
    omni::client::StreamReassembler idle_reasm{};
    uint8_t dummy_nal[8] = { 0, 0, 0, 1, 0x41, 0x9A, 0x24, 0x6C };
    uint8_t got_flags = 0;
    bool delivered_idle = false;
    // Seed initial IDR keyframe first (StreamReassembler starts awaiting_idr = true)
    omni::VideoPacketHeader idr_hdr{};
    idr_hdr.stream_id = 1;
    idr_hdr.frame_id = 0;
    idr_hdr.fragment_idx = 0;
    idr_hdr.total_fragments = 1;
    idr_hdr.capture_qpc_us = 1'990'000;
    idr_hdr.flags = omni::FLAG_KEYFRAME | omni::FLAG_END_OF_FRAME;
    omni::client::ClientNetworkEngine::ProcessStreamPacket(
        idle_reasm, &idr_hdr, dummy_nal, sizeof(dummy_nal),
        2'000'000ULL, []() {}, [&](omni::client::FrameReassemblySlot&) {},
        nullptr, nullptr, nullptr);

    omni::VideoPacketHeader idle_hdr{};
    idle_hdr.stream_id = 1;
    idle_hdr.frame_id = 1;
    idle_hdr.fragment_idx = 0;
    idle_hdr.total_fragments = 1;
    idle_hdr.capture_qpc_us = 2'000'000;
    idle_hdr.flags = omni::FLAG_END_OF_FRAME | omni::FLAG_IDLE_HEARTBEAT;
    omni::client::ClientNetworkEngine::ProcessStreamPacket(
        idle_reasm, &idle_hdr, dummy_nal, sizeof(dummy_nal),
        2'200'000ULL,
        []() {},
        [&](omni::client::FrameReassemblySlot& slot) {
            delivered_idle = true;
            got_flags = slot.codec_flags;
        },
        nullptr, nullptr, nullptr);
    OMNI_CHECK(delivered_idle && (got_flags & omni::FLAG_IDLE_HEARTBEAT) != 0 &&
               (got_flags & (omni::FLAG_CODEC_HEVC | omni::FLAG_HDR10_PQ)) == 0,
               "FLAG_IDLE_HEARTBEAT must survive UDP reassembly cleanly on Stream 1");

    // 8. Verify ComputeBurstAwareDirtyAgeUs isolates lone taskbar ticks vs multi-frame animations
    OMNI_CHECK(omni::common::ComputeBurstAwareDirtyAgeUs(1'100'000, 1'000'000, 0) == 100'000,
               "Single dirty tick holds active responsiveness for 250ms so 2nd animation frame never stalls");
    OMNI_CHECK(omni::common::ComputeBurstAwareDirtyAgeUs(1'350'000, 1'000'000, 0) >= 1'500'000,
               "Isolated single background tick (>250ms) decays quickly without locking monitor in active poll");
    OMNI_CHECK(omni::common::ComputeBurstAwareDirtyAgeUs(1'800'000, 1'050'000, 1'050'000) < 1'500'000,
               "Multi-frame animation burst preserves full 1.5s responsiveness window");

    // 9. Verify ComputeBurstAwareActivityAgeUs decays lone clock ticks while keeping AcquireNextFrame responsive on input
    int64_t lone_tick_act = omni::common::ComputeBurstAwareActivityAgeUs(1'350'000, 1'000'000, 0, 0);
    int64_t lone_tick_dirty = omni::common::ComputeBurstAwareDirtyAgeUs(1'350'000, 1'000'000, 0);
    OMNI_CHECK(omni::common::ComputeDxgiAcquireTimeoutMs(lone_tick_act, lone_tick_dirty) == 8u,
               "Lone 1 Hz background tick without input must relax AcquireNextFrame timeout after 250ms");
    int64_t active_in_act = omni::common::ComputeBurstAwareActivityAgeUs(1'350'000, 1'000'000, 0, 1'250'000);
    OMNI_CHECK(omni::common::ComputeDxgiAcquireTimeoutMs(active_in_act, lone_tick_dirty) == 2u,
               "Recent remote input (<1.5s) keeps AcquireNextFrame at 2ms responsiveness");

    // 10. Verify mouse motion coalescing ceiling (immediate in relative mode, 4ms / 250 Hz in desktop drag mode)
    OMNI_CHECK(omni::common::ComputeMouseMotionFlushIntervalUs(true) == 0,
               "Relative gaming mouse mode flushes motion immediately");
    OMNI_CHECK(omni::common::ComputeMouseMotionFlushIntervalUs(false) == 4'000,
               "Desktop pointer mode caps mid-pump motion bursts at 250 Hz (4000 us)");

    // 11. Verify accurate Stats HUD accounting: per-stream wire frame drops + Jank25ms stalls + Smoothness%
    omni::client::StreamReassembler loss_reasm{};
    std::atomic<uint64_t> missed_wire{0};
    auto feed_loss = [&](uint16_t fid, bool kf) {
        omni::VideoPacketHeader h{};
        h.stream_id = 1;
        h.frame_id = fid;
        h.fragment_idx = 0;
        h.total_fragments = 1;
        h.capture_qpc_us = 10'000ULL + fid * 16'667ULL;
        h.flags = (kf ? omni::FLAG_KEYFRAME : omni::FLAG_NONE) | omni::FLAG_END_OF_FRAME;
        omni::client::ClientNetworkEngine::ProcessStreamPacket(
            loss_reasm, &h, dummy_nal, sizeof(dummy_nal),
            5'000'000ULL + fid * 16'667ULL,
            []() {}, [&](omni::client::FrameReassemblySlot&) {},
            nullptr, nullptr, nullptr, &missed_wire);
    };
    feed_loss(0, true);
    feed_loss(1, false);
    // Frames 2, 3, 4, 5, 6 (5 frames) lost on network; Frame 7 arrives as recovery IDR:
    feed_loss(7, true);
    OMNI_CHECK(missed_wire.load() == 5,
               "StreamReassembler must count exact number of dropped wire frames (5) across network loss + IDR recovery");
    // Host stream restart at frame_id=0 IDR must NOT add bogus missed frames:
    feed_loss(0, true);
    feed_loss(1, false);
    OMNI_CHECK(missed_wire.load() == 5,
               "Clean Host stream restart at wire frame_id=0 must not inflate network drop counter");

    omni::common::FramePacingTracker hud_tracker;
    for (int i = 0; i < 8; ++i) hud_tracker.RecordPresentInterval(16.67);
    hud_tracker.RecordPresentInterval(33.40); // 1 missed VSync stall
    hud_tracker.RecordPresentInterval(52.10); // 1 freeze (>50ms, also >25ms)
    auto hud_win = hud_tracker.ConsumeWindow(10, 1, 2, 5); // 1 dec + 2 overwrite + 5 net = 8 dropped
    OMNI_CHECK(hud_win.total_dropped == 8 && hud_win.dropped_network == 5,
               "SmoothnessSummary must include network wire drops alongside decode and overwrite drops");
    OMNI_CHECK(hud_tracker.GetSessionJank25ms() == 2 && hud_tracker.GetSessionFreeze50ms() == 1,
               "FramePacingTracker must accurately accumulate session >25ms stalls and >50ms freezes for HUD display");
    OMNI_CHECK(hud_win.smoothness_pct < 50.0,
               "Smoothness percentage must drop honestly when frames are dropped or stalled past 25ms");

    // 12. Verify content-rate-aware FramePacingTracker: steady 24 FPS video (41.7ms host+client) has 0 jank,
    // while a 60 Hz drag missing VSyncs (16.7ms -> 33.4ms) or a pipeline stall (16.7ms host -> 45ms client) flags jank!
    omni::common::FramePacingTracker content_tracker;
    for (int i = 0; i < 10; ++i) {
        content_tracker.RecordPresentInterval(41.7, 41.7); // Steady 24 FPS video, 0ms delivery stretch
    }
    auto vid24 = content_tracker.ConsumeWindow(10, 0, 0, 0);
    OMNI_CHECK(vid24.jank_25ms == 0 && vid24.smoothness_pct == 100.0,
               "Steady 24 FPS content delivered with 0ms stretch must report 0 stalls and 100% smoothness");

    content_tracker.ResetCadence();
    content_tracker.RecordPresentInterval(16.67, 16.67);
    content_tracker.RecordPresentInterval(33.40, 33.40); // Host missed a 60 Hz VSync mid-drag!
    content_tracker.RecordPresentInterval(16.67, 16.67);
    content_tracker.RecordPresentInterval(42.00, 16.67); // Network/decode delayed a 16.67ms frame to 42ms!
    auto drag_stutter = content_tracker.ConsumeWindow(4, 0, 0, 0);
    OMNI_CHECK(drag_stutter.jank_25ms == 2 && drag_stutter.smoothness_pct == 50.0,
               "Both Host 60 Hz VSync drops and Client delivery stalls must be counted accurately on Stats HUD");

    // 12b. Verify 260-600ms mid-video freezes on both 60fps and 24-30fps streams are counted as stalls/freezes (not treated as idle!)
    content_tracker.ResetCadence();
    content_tracker.RecordPresentInterval(16.67, 16.67);
    content_tracker.RecordPresentInterval(280.0, 280.0); // 280ms Host capture freeze mid-60fps playback
    content_tracker.RecordPresentInterval(33.33, 33.33);
    content_tracker.RecordPresentInterval(33.33, 33.33);
    content_tracker.RecordPresentInterval(560.0, 560.0); // 560ms Host capture freeze mid-30fps YouTube video
    auto vid_freeze = content_tracker.ConsumeWindow(5, 0, 0, 0);
    OMNI_CHECK(vid_freeze.jank_25ms == 2 && vid_freeze.freeze_50ms == 2 && vid_freeze.smoothness_pct < 70.0,
               "Mid-video 280ms and 560ms Host freezes must be reported truthfully on Stats HUD");

    // 13. Persistent ClientTrayController stays active across tooltip/mode updates until Destroy()
    {
        omni::common::ClientTrayController tray;
        OMNI_CHECK(!tray.IsIconActive(), "Fresh ClientTrayController starts inactive");
        bool created = tray.EnsureCreated(false, "Omni Remote Desktop");
        if (created) {
            OMNI_CHECK(tray.IsIconActive(), "Tray icon must remain active after creation");
            bool updated = tray.EnsureCreated(true, "Omni RD - Connected to 127.0.0.1");
            OMNI_CHECK(updated && tray.IsIconActive(),
                       "Updating tray tooltip/menu for active session must keep tray icon alive");
            tray.Destroy();
            OMNI_CHECK(!tray.IsIconActive(), "Destroy() must cleanly remove tray icon");
        }
    }

    // 14. Verify HostStartupManager privilege summary, PrivacyCurtain click-through style,
    //     watchdog sweep cadence (no lcm(4,7)=42s bug), and CollectAndZipAllLogs (including live open log files)
    {
        DWORD curtain_ex = omni::host::ParsecVddManager::GetPrivacyCurtainExStyle();
        OMNI_CHECK((curtain_ex & WS_EX_TRANSPARENT) != 0 && (curtain_ex & WS_EX_LAYERED) != 0 &&
                   (curtain_ex & WS_EX_TOPMOST) != 0 && (curtain_ex & WS_EX_NOACTIVATE) != 0,
                   "LocalPrivacyCurtain must include WS_EX_TRANSPARENT so it never swallows remote clicks on Monitor 1");
        OMNI_CHECK(omni::host::ParsecVddManager::ShouldRunWatchdogLedgerSweep(8, true) &&
                   !omni::host::ParsecVddManager::ShouldRunWatchdogLedgerSweep(4, true),
                   "Virtual watchdog ledger sweep must align with 4-tick cadence (every 8 ticks = 12s, not lcm(4,7)=42s)");
        OMNI_CHECK(omni::host::ParsecVddManager::ShouldRunWatchdogLedgerSweep(7, false),
                   "Native watchdog ledger sweep must run every 7 ticks (10.5s)");

        auto priv = omni::host::HostStartupManager::QueryCurrentProcessPrivileges();
        OMNI_CHECK(!priv.integrity.empty() && priv.integrity != "Unknown",
                   "QueryCurrentProcessPrivileges must report valid Windows process integrity level");

        std::string dl_dir = omni::common::GetUserDownloadsDirectory();
        OMNI_CHECK(!dl_dir.empty() && GetFileAttributesA(dl_dir.c_str()) != INVALID_FILE_ATTRIBUTES,
                   "GetUserDownloadsDirectory must resolve an existing initial folder");

        char tmp_dir[MAX_PATH] = {};
        GetTempPathA(MAX_PATH, tmp_dir);
        std::filesystem::path src_dir = std::filesystem::path(tmp_dir) / "omni_rd_test_collect_src";
        std::filesystem::path dst_dir = std::filesystem::path(tmp_dir) / "omni_rd_test_collect_dst";
        std::error_code ec;
        std::filesystem::remove_all(src_dir, ec);
        std::filesystem::remove_all(dst_dir, ec);
        std::filesystem::create_directories(src_dir, ec);
        std::filesystem::create_directories(dst_dir, ec);

        // Create two logs, keeping one actively open for write (simulating live omni_host.log)
        {
            std::ofstream f1((src_dir / "omni_client_test.log").string());
            f1 << "client log line 1\n";
        }
        HANDLE hLive = CreateFileA((src_dir / "omni_host.log").string().c_str(),
                                   GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hLive != INVALID_HANDLE_VALUE) {
            const char* line = "live open host log line\n";
            DWORD wr = 0;
            WriteFile(hLive, line, static_cast<DWORD>(std::strlen(line)), &wr, nullptr);
            FlushFileBuffers(hLive);
        }

        std::string zip_path, err;
        size_t collected = 0;
        bool zipped = omni::common::CollectAndZipAllLogs(dst_dir.string(), zip_path, collected, err, src_dir.string());
        if (hLive != INVALID_HANDLE_VALUE) CloseHandle(hLive);

        OMNI_CHECK(zipped && collected == 2 && !zip_path.empty(),
                   "CollectAndZipAllLogs must zip both closed and actively open log files into destination folder");
        if (zipped) {
            std::ifstream zin(zip_path, std::ios::binary);
            char sig[4] = {};
            zin.read(sig, 4);
            OMNI_CHECK(sig[0] == 'P' && sig[1] == 'K' && sig[2] == 3 && sig[3] == 4,
                       "CollectAndZipAllLogs output must be a valid PK ZIP archive");
        }
        std::filesystem::remove_all(src_dir, ec);
        std::filesystem::remove_all(dst_dir, ec);
    }
}

} // namespace

void TestSavedHostKeyBadgeAndTrustedFilter() {
    using namespace omni::common;
    const int64_t now_ep = 1796600000;

    SavedHostProfile h;
    OMNI_CHECK(FormatSavedHostKeyBadge(h, now_ep) == " [PAIR]",
               "Unpaired host without key metadata must show [PAIR]");

    h.encrypted_trust_token_hex = "AABBCC";
    h.key_one_time = false;
    h.key_expires_epoch = 0;
    OMNI_CHECK(FormatSavedHostKeyBadge(h, now_ep) == " [PAIRED | Perpetual]",
               "Perpetual paired host must show [PAIRED | Perpetual]");

    h.key_expires_epoch = now_ep + 3600;
    OMNI_CHECK(FormatSavedHostKeyBadge(h, now_ep).rfind(" [PAIRED | Exp ", 0) == 0,
               "Timed paired host must show [PAIRED | Exp YYYY-MM-DD HH:MM]");

    h.key_expires_epoch = now_ep - 60;
    OMNI_CHECK(FormatSavedHostKeyBadge(h, now_ep) == " [EXPIRED]",
               "Expired paired host must show [EXPIRED]");

    h.encrypted_trust_token_hex.clear();
    h.key_one_time = true;
    h.key_expires_epoch = 0;
    OMNI_CHECK(FormatSavedHostKeyBadge(h, now_ep) == " [ONE-TIME]",
               "One-time host without expiry must show [ONE-TIME]");

    h.key_expires_epoch = now_ep + 900;
    OMNI_CHECK(FormatSavedHostKeyBadge(h, now_ep).rfind(" [ONE-TIME | Exp ", 0) == 0,
               "Timed one-time host must show [ONE-TIME | Exp ...]");

    h.key_expires_epoch = now_ep - 10;
    OMNI_CHECK(FormatSavedHostKeyBadge(h, now_ep) == " [ONE-TIME | EXPIRED]",
               "Expired one-time host must show [ONE-TIME | EXPIRED]");

    // Verify Host Trusted Clients list excludes disconnected One-Time/expired records while keeping active or valid trusted ones
    TrustedClientRecord rec;
    rec.client_id = "test_cli_1";
    rec.token_hash.clear(); // One-Time Use session (no persistent trust token)
    OMNI_CHECK(IsTrustedClientRecordActiveOrValid(rec, true, now_ep),
               "Online One-Time session must remain visible in Host tab while active");
    OMNI_CHECK(!IsTrustedClientRecordActiveOrValid(rec, false, now_ep),
               "Disconnected One-Time session must not appear as Trusted in Host tab (belongs in Connection Log)");

    rec.token_hash = "deadbeef";
    rec.token_expires_epoch = 0;
    OMNI_CHECK(IsTrustedClientRecordActiveOrValid(rec, false, now_ep),
               "Perpetual trusted client must appear in Host tab");

    rec.token_expires_epoch = now_ep - 5;
    OMNI_CHECK(!IsTrustedClientRecordActiveOrValid(rec, false, now_ep),
               "Expired trusted client must not appear in Host tab when offline");

    rec.token_expires_epoch = now_ep + 3600;
    OMNI_CHECK(IsTrustedClientRecordActiveOrValid(rec, false, now_ep),
               "Unexpired timed trusted client must appear in Host tab");

    // Verify granular Host Connection String expiry presets are strictly ascending from 5m to 30d
    OMNI_CHECK(kHostExpiryPresetCount >= 12, "Host Time Limit dropdown must offer granular presets (5m to 30d)");
    OMNI_CHECK(kHostExpiryPresets[0].ttl_seconds == 300 &&
               kHostExpiryPresets[kHostExpiryPresetCount - 1].ttl_seconds == 2592000,
               "Host Time Limit presets must span 5 min (300s) to 30 days (2592000s)");
    for (size_t i = 1; i < kHostExpiryPresetCount; ++i) {
        OMNI_CHECK(kHostExpiryPresets[i].ttl_seconds > kHostExpiryPresets[i - 1].ttl_seconds,
                   "Host Time Limit presets must be strictly ascending");
    }
}

void TestBt709FullRangeBgraToNv12Accuracy() {
    using omni::host::NvencD3D11Encoder;
    // 10x2 surface exercises BOTH the 8-pixel SSE2 fast path (x=0..7) AND the 2-pixel scalar tail (x=8..9)
    constexpr uint32_t W = 10, H = 2;
    auto test_solid = [&](uint8_t r, uint8_t g, uint8_t b, uint8_t& y0, uint8_t& u0, uint8_t& v0,
                          uint8_t& y_tail, uint8_t& u_tail, uint8_t& v_tail) {
        std::vector<uint8_t> bgra(W * H * 4, 0);
        for (uint32_t i = 0; i < W * H; ++i) {
            bgra[i * 4 + 0] = b;
            bgra[i * 4 + 1] = g;
            bgra[i * 4 + 2] = r;
            bgra[i * 4 + 3] = 255;
        }
        std::vector<uint8_t> nv12(W * H * 3 / 2, 0);
        NvencD3D11Encoder::ConvertBgraToNv12Sse2(bgra.data(), W * 4, nv12.data(), W, H);
        y0 = nv12[0];
        y_tail = nv12[8];
        u0 = nv12[W * H + 0];
        v0 = nv12[W * H + 1];
        u_tail = nv12[W * H + 8];
        v_tail = nv12[W * H + 9];
    };

    uint8_t y = 0, u = 0, v = 0, yt = 0, ut = 0, vt = 0;
    // Pure white (255,255,255) -> full-range Y=255, neutral UV=(128,128)
    test_solid(255, 255, 255, y, u, v, yt, ut, vt);
    OMNI_CHECK(y == 255 && u == 128 && v == 128 && yt == 255 && ut == 128 && vt == 128,
               "BT.709 Full-Range white (255,255,255) must produce exact Y=255, U=128, V=128");

    // Pure black (0,0,0) -> full-range Y=0, neutral UV=(128,128)
    test_solid(0, 0, 0, y, u, v, yt, ut, vt);
    OMNI_CHECK(y == 0 && u == 128 && v == 128 && yt == 0 && ut == 128 && vt == 128,
               "BT.709 Full-Range black (0,0,0) must produce exact Y=0, U=128, V=128");

    // Subtle GLPI/Bootstrap light-grey input border #DEE2E6 (222,226,230) must stay distinct from white
    test_solid(222, 226, 230, y, u, v, yt, ut, vt);
    OMNI_CHECK(y >= 224 && y <= 228 && y == yt && u == ut && v == vt,
               "Light-grey UI border #DEE2E6 must map cleanly to ~226 without highlight clipping");

    // Pale-blue section header #E9EFF5 (233,239,245) must stay distinct from pure white
    test_solid(233, 239, 245, y, u, v, yt, ut, vt);
    OMNI_CHECK(y >= 237 && y <= 240 && u > 128 && v < 128 && y == yt && u == ut && v == vt,
               "Pale-blue UI banner #E9EFF5 must retain subtle luma (~238) and cool tint");

    // Saturated blue (0,0,255) and red (255,0,0) must clamp U/V cleanly to [0,255] without SSE2 bleed
    test_solid(0, 0, 255, y, u, v, yt, ut, vt);
    OMNI_CHECK(u == 255 && v >= 114 && v <= 118 && y == yt && u == ut && v == vt,
               "Pure blue (0,0,255) must clamp U=255 cleanly without overflowing into V");
    test_solid(255, 0, 0, y, u, v, yt, ut, vt);
    OMNI_CHECK(v == 255 && u >= 97 && u <= 101 && y == yt && u == ut && v == vt,
               "Pure red (255,0,0) must clamp V=255 cleanly without overflowing into U");

    // Regression test: DXGI DuplicateOutput1({B8G8R8A8}) / DuplicateOutput v1 must ALWAYS allocate
    // B8G8R8A8_UNORM even if dupl_desc.ModeDesc.Format reports R16G16B16A16_FLOAT on HDR-capable MttVDD.
    OMNI_CHECK(omni::common::ResolveDxgiCaptureFormat(false, DXGI_FORMAT_R16G16B16A16_FLOAT) == DXGI_FORMAT_B8G8R8A8_UNORM,
               "SDR DuplicateOutput1 / v1 fallback must never allocate FP16 target texture (prevents black CopyResource)");
    OMNI_CHECK(omni::common::ResolveDxgiCaptureFormat(true, DXGI_FORMAT_R16G16B16A16_FLOAT) == DXGI_FORMAT_R16G16B16A16_FLOAT,
               "HDR DuplicateOutput1 with FP16 mode must allocate FP16 target texture");
    OMNI_CHECK(omni::common::ResolveDxgiCaptureFormat(true, DXGI_FORMAT_B8G8R8A8_UNORM) == DXGI_FORMAT_B8G8R8A8_UNORM,
               "HDR DuplicateOutput1 with BGRA8 mode must allocate BGRA8 target texture");

    // Regression test: FP16 HDR surface -> SDR tone-map shader init (d3dcompiler_47.dll must NOT be
    // FreeLibrary'd before ID3DBlob::GetBufferSize/Release, which caused 0xC0000005 on MttVDD FP16 hosts).
    {
        Microsoft::WRL::ComPtr<ID3D11Device> dev;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                       D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1,
                                       D3D11_SDK_VERSION, dev.GetAddressOf(), nullptr, ctx.GetAddressOf());
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1,
                                   D3D11_SDK_VERSION, dev.GetAddressOf(), nullptr, ctx.GetAddressOf());
        }
        if (SUCCEEDED(hr) && dev) {
            D3D11_TEXTURE2D_DESC td = {};
            td.Width = 640; td.Height = 360; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            Microsoft::WRL::ComPtr<ID3D11Texture2D> fp16_tex;
            if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, fp16_tex.GetAddressOf())) && fp16_tex) {
                NvencD3D11Encoder enc(0);
                enc.SetEncoderBackendPreference(omni::common::EncoderBackendPreference::Software);
                bool init_ok = enc.Initialize(dev.Get(), fp16_tex.Get(), 640, 360, 60, 10'000'000, false);
                OMNI_CHECK(init_ok, "NvencD3D11Encoder must initialize FP16->SDR tone-map pipeline cleanly without crashing");
                enc.Shutdown();
            }
        }
    }
}

void TestDisplayRotationGpuShaderAndTaskbarTitles() {
    using namespace omni::common;

    // 1. Hostname-first taskbar / window titles
    std::string t_single = FormatStreamWindowTitle("PARWKS0011", 0, 1, "4.0.58", 1920, 1080, 1920, 1080, false);
    OMNI_CHECK(t_single.rfind("PARWKS0011 - Omni RD v4.0.58", 0) == 0,
               "Single-monitor active title must begin with the connected hostname for taskbar visibility");
    std::string t_multi = FormatStreamWindowTitle("SOF-W-WKS-0028", 1, 2, "4.0.58", 1080, 1920, 1080, 1920, false);
    OMNI_CHECK(t_multi.rfind("SOF-W-WKS-0028 (M2) - Omni RD v4.0.58 (1080x1920 -> Native 1:1 1080x1920)", 0) == 0,
               "Multi-monitor active title must begin with hostname and 1-based monitor tag (M2)");
    std::string t_conn = FormatStreamWindowTitle("PARWKS0011", 0, 2, "4.0.58", 0, 0, 0, 0, true);
    OMNI_CHECK(t_conn.rfind("PARWKS0011 (M1) - Connecting...", 0) == 0,
               "Connecting window title must also show hostname first in the taskbar");

    // 2. Rotated window sizing helper (swaps aspect ratio and clamps cleanly into monitor work area)
    int rw = 0, rh = 0;
    ComputeRotatedWindowSize(1280, 720, 1920, 1040, rw, rh);
    OMNI_CHECK(rw < rh && rh <= 1040 && rw >= 360,
               "Rotating 1280x720 landscape window must produce a portrait window fitting within 1040px work height");
    ComputeRotatedWindowSize(720, 1280, 1920, 1040, rw, rh);
    OMNI_CHECK(rw == 1280 && rh == 720,
               "Rotating portrait window back to landscape restores exact 1280x720 size");

    // 3. DXGI Rotation Plan logic
    auto p_id = ComputeDxgiRotationPlan(1920, 1080, 1920, 1080, DXGI_MODE_ROTATION_IDENTITY);
    OMNI_CHECK(p_id.upright_w == 1920 && p_id.upright_h == 1080 && !p_id.needs_gpu_unrotate,
               "IDENTITY output must use zero-overhead direct CopyResource");
    auto p_90 = ComputeDxgiRotationPlan(1920, 1080, 1080, 1920, DXGI_MODE_ROTATION_ROTATE90);
    OMNI_CHECK(p_90.upright_w == 1080 && p_90.upright_h == 1920 && p_90.needs_gpu_unrotate,
               "ROTATE90 landscape scanout on 1080x1920 desktop must un-rotate on GPU to 1080x1920");
    auto p_already_up = ComputeDxgiRotationPlan(1080, 1920, 1080, 1920, DXGI_MODE_ROTATION_ROTATE90);
    OMNI_CHECK(p_already_up.upright_w == 1080 && p_already_up.upright_h == 1920 && !p_already_up.needs_gpu_unrotate,
               "Driver already delivering upright 1080x1920 surface must NOT double-rotate");
    auto p_180 = ComputeDxgiRotationPlan(1920, 1080, 1920, 1080, DXGI_MODE_ROTATION_ROTATE180);
    OMNI_CHECK(p_180.upright_w == 1920 && p_180.upright_h == 1080 && p_180.needs_gpu_unrotate,
               "ROTATE180 must un-rotate on GPU at 1920x1080");

    // 4. Live D3D11 GPU Un-Rotation Shader Pixel Verification (ROTATE90, ROTATE180, ROTATE270)
    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl{};
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                   nullptr, 0, D3D11_SDK_VERSION,
                                   dev.GetAddressOf(), &fl, ctx.GetAddressOf());
    if (FAILED(hr) || !dev) {
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
                               nullptr, 0, D3D11_SDK_VERSION,
                               dev.GetAddressOf(), &fl, ctx.GetAddressOf());
    }
    OMNI_CHECK(SUCCEEDED(hr) && dev && ctx, "D3D11 device must initialize for live GPU un-rotation test");
    if (SUCCEEDED(hr) && dev && ctx) {
        constexpr UINT SW = 64, SH = 32;
        constexpr uint32_t kTL = 0xFFFF0000u; // Red   at src (0, 0)
        constexpr uint32_t kTR = 0xFF00FF00u; // Green at src (SW-1, 0)
        constexpr uint32_t kBL = 0xFF0000FFu; // Blue  at src (0, SH-1)
        constexpr uint32_t kBR = 0xFFFFFFFFu; // White at src (SW-1, SH-1)
        std::vector<uint32_t> src_px(SW * SH, 0xFF202020u);
        src_px[0 * SW + 0]          = kTL;
        src_px[0 * SW + (SW - 1)]   = kTR;
        src_px[(SH - 1) * SW + 0]   = kBL;
        src_px[(SH - 1) * SW + (SW - 1)] = kBR;

        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = SW; sd.Height = SH; sd.MipLevels = 1; sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_DEFAULT; sd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init_d{ src_px.data(), SW * 4u, 0u };
        Microsoft::WRL::ComPtr<ID3D11Texture2D> src_tex;
        OMNI_CHECK(SUCCEEDED(dev->CreateTexture2D(&sd, &init_d, src_tex.GetAddressOf())) && src_tex,
                   "Create 64x32 source texture for GPU un-rotation test");

        auto run_rot_check = [&](DXGI_MODE_ROTATION rot, UINT dw, UINT dh,
                                 uint32_t exp_tl, uint32_t exp_tr, uint32_t exp_bl, uint32_t exp_br,
                                 const char* label) {
            D3D11_TEXTURE2D_DESC dd = sd;
            dd.Width = dw; dd.Height = dh;
            dd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            Microsoft::WRL::ComPtr<ID3D11Texture2D> dst_tex;
            OMNI_CHECK(SUCCEEDED(dev->CreateTexture2D(&dd, nullptr, dst_tex.GetAddressOf())) && dst_tex, label);
            omni::host::DisplayTargetInfo di{};
            omni::host::DxgiDisplayCapturer cap(di);
            bool ok = cap.TestUnrotateTextureOnDevice(dev.Get(), ctx.Get(), src_tex.Get(), dst_tex.Get(), rot);
            OMNI_CHECK(ok, label);

            D3D11_TEXTURE2D_DESC stg_d = dd;
            stg_d.Usage = D3D11_USAGE_STAGING;
            stg_d.BindFlags = 0;
            stg_d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            Microsoft::WRL::ComPtr<ID3D11Texture2D> stg;
            if (SUCCEEDED(dev->CreateTexture2D(&stg_d, nullptr, stg.GetAddressOf())) && stg) {
                ctx->CopyResource(stg.Get(), dst_tex.Get());
                D3D11_MAPPED_SUBRESOURCE mr{};
                if (SUCCEEDED(ctx->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &mr))) {
                    auto px_at = [&](UINT x, UINT y) -> uint32_t {
                        return *reinterpret_cast<const uint32_t*>(
                            static_cast<const uint8_t*>(mr.pData) + y * mr.RowPitch + x * 4u);
                    };
                    OMNI_CHECK(px_at(0, 0) == exp_tl &&
                               px_at(dw - 1, 0) == exp_tr &&
                               px_at(0, dh - 1) == exp_bl &&
                               px_at(dw - 1, dh - 1) == exp_br,
                               label);
                    ctx->Unmap(stg.Get(), 0);
                }
            }
        };

        // ROTATE90 (90 deg CW to upright 32x64): BL->TL, TL->TR, BR->BL, TR->BR
        run_rot_check(DXGI_MODE_ROTATION_ROTATE90, SH, SW, kBL, kTL, kBR, kTR,
                      "GPU un-rotate shader must accurately map all 4 corners for DXGI_MODE_ROTATION_ROTATE90");
        // ROTATE180 (180 deg to upright 64x32): BR->TL, BL->TR, TR->BL, TL->BR
        run_rot_check(DXGI_MODE_ROTATION_ROTATE180, SW, SH, kBR, kBL, kTR, kTL,
                      "GPU un-rotate shader must accurately map all 4 corners for DXGI_MODE_ROTATION_ROTATE180");
        // ROTATE270 (90 deg CCW to upright 32x64): TR->TL, BR->TR, TL->BL, BL->BR
        run_rot_check(DXGI_MODE_ROTATION_ROTATE270, SH, SW, kTR, kBR, kTL, kBL,
                      "GPU un-rotate shader must accurately map all 4 corners for DXGI_MODE_ROTATION_ROTATE270");
    }
}

void TestWindowDiagnosticLoggingHelpers() {
    using namespace omni::common;

    // 1. Title sanitization: strips newlines/non-ASCII, converts double quotes to single, clamps length
    std::string clean = SanitizeDiagTitle("  \"Teams\"\tMeeting\r\nChat \xE2\x80\x94 Active   ", 24);
    OMNI_CHECK(clean == "'Teams' Meeting Chat Act", "SanitizeDiagTitle must strip control/non-ASCII and normalize quotes");

    // 2. Off-screen detection for visible non-minimized windows vs minimized/cloaked windows
    DisplayWorkRect mons[2] = {
        { 0, 0, 1920, 1080 },
        { 1920, 0, 3840, 1080 }
    };
    OMNI_CHECK(!IsWindowOffscreenFromMonitors({ 1950, 50, 3000, 800 }, true, false, false, mons, 2),
               "Window inside Monitor 2 must not be flagged off-screen");
    OMNI_CHECK(IsWindowOffscreenFromMonitors({ 4200, 100, 5000, 700 }, true, false, false, mons, 2),
               "Visible window completely beyond Monitor 2 must be flagged off-screen");
    OMNI_CHECK(!IsWindowOffscreenFromMonitors({ -32000, -32000, -31840, -31972 }, true, true, false, mons, 2),
               "Minimized window at (-32000,-32000) must not be flagged off-screen");
    OMNI_CHECK(!IsWindowOffscreenFromMonitors({ 4200, 100, 5000, 700 }, true, false, true, mons, 2),
               "Cloaked window must not trigger visible off-screen alarm");

    // 3. Fingerprint diffing: tiny <=4px jitter ignored, monitor or state change detected immediately
    WindowDiagEntry e1;
    e1.hwnd = 0x123456;
    e1.pid = 999;
    e1.app_key = "msedge.exe|chrome_widgetwin_1";
    e1.title = "GLPI - Edge";
    e1.visible = true;
    e1.live_mon = 1;
    e1.rect = { 1924, 4, 3836, 1036 };
    e1.normal_rect = { 1960, 40, 3600, 960 };
    e1.ledger_hwnd_mon = 1;
    e1.ledger_app_mon = 1;

    WindowDiagEntry e2 = e1;
    e2.rect = { 1926, 6, 3838, 1038 };
    OMNI_CHECK(ComputeWindowDiagFingerprint(e1) == ComputeWindowDiagFingerprint(e2),
               "Sub-16px jitter should keep diagnostic fingerprint stable to avoid log spam");

    e2.live_mon = 0;
    OMNI_CHECK(ComputeWindowDiagFingerprint(e1) != ComputeWindowDiagFingerprint(e2),
               "Monitor switch must change diagnostic fingerprint immediately");

    // 4. Structured formatting lines for monitor, eligible/excluded windows, and migration audit
    std::string mline = FormatMonitorInventoryLine(
        "WIN-SNAP:PreHandover", 1, "\\\\.\\DISPLAY2", false, true,
        { 1920, 0, 3840, 1080 }, { 1920, 0, 3840, 1040 }, kTaskbarEdgeBottom, 40, 96);
    OMNI_CHECK(mline.find("[WIN-SNAP:PreHandover] mon=1") != std::string::npos &&
               mline.find("tb=(edge:3,thick:40)") != std::string::npos,
               "FormatMonitorInventoryLine must include tag, ordinal, and taskbar geometry");

    std::string wline = FormatWindowDiagLine("WIN-SNAP:PreHandover", e1);
    OMNI_CHECK(wline.find("hwnd=0x123456") != std::string::npos &&
               wline.find("mon=1") != std::string::npos &&
               wline.find("ledger=(h:1,a:1)") != std::string::npos,
               "FormatWindowDiagLine must include hwnd, live monitor, and ledger hints");

    e2.excluded = true;
    e2.exclude_reason = "cloaked";
    std::string xline = FormatWindowDiagLine("WIN-SNAP:PreHandover", e2);
    OMNI_CHECK(xline.find("EXCLUDED(cloaked)") != std::string::npos,
               "FormatWindowDiagLine must explicitly mark excluded windows and their reason");

    std::string mig = FormatWindowMigrationLine(
        "SettlePass1", 0x123456, e1.app_key, e1.title, 0, 0, 1, 1, 1,
        "MIN+BOUNCE", "moved", { 1960, 40, 1600, 900 },
        1, { -32000, -32000, -31840, -31972 }, { 1960, 40, 3560, 940 },
        true, false, false, true);
    OMNI_CHECK(mig.find("[WIN-MIG:SettlePass1]") != std::string::npos &&
               mig.find("-> dst_mon=1") != std::string::npos &&
               mig.find("post_mon=1") != std::string::npos &&
               mig.find("ok=1") != std::string::npos,
               "FormatWindowMigrationLine must log source, destination, post-move monitor, and verification status");

    // 5. WindowLayoutLedger::GetCounts accuracy
    WindowLayoutLedger ledger;
    ledger.RecordWindow(101, "app1|cls", WindowPlacementRecord{ 1, 0.1, 0.1, 0.5, 0.5, false, false, 100 });
    ledger.RecordTaskbarSpecs({ PersistedTaskbarSpec{ 0, kTaskbarEdgeBottom, 40, 1920, 1080 } });
    size_t ch = 0, ca = 0, ct = 0;
    ledger.GetCounts(ch, ca, ct);
    OMNI_CHECK(ch == 1 && ca == 1 && ct == 1, "WindowLayoutLedger::GetCounts must report exact hwnd/app/taskbar counts");

    // 6. Collapse-overwrite guard (exact RDP->Winlogon->Omni RD handoff regression):
    //    8 live windows all collapsed onto Monitor 0 while ledger remembers 3 live HWNDs on Monitor 1 -> MUST BLOCK overwrite!
    OMNI_CHECK(ShouldBlockCollapsedLedgerOverwrite(0, 3, 8),
               "Must block ledger overwrite when 0/8 live windows are on Monitor 1+ while ledger remembers 3 live HWNDs on Monitor 1+");
    //    When >=1 live window is genuinely on Monitor 1+, normal multi-monitor tracking is active -> allow update
    OMNI_CHECK(!ShouldBlockCollapsedLedgerOverwrite(1, 3, 8),
               "Must allow ledger update when at least one live window is actively on Monitor 1+");
    //    When user genuinely dragged all windows back to Monitor 0 via MoveEnd, remembered_hwnd_on_secondary == 0 -> allow update
    OMNI_CHECK(!ShouldBlockCollapsedLedgerOverwrite(0, 0, 8),
               "Must allow ledger update when user intentionally moved all windows to Monitor 0");
    //    Empty window set -> do not falsely trigger
    OMNI_CHECK(!ShouldBlockCollapsedLedgerOverwrite(0, 0, 0),
               "Empty window capture must not trigger collapse overwrite guard");
    //    Partial-collapse regression (exact 15:56:45 HostStartup incident):
    //    6 of 8 remembered Monitor 2 windows collapsed onto Monitor 0 while 1 minimized (WinSCP)
    //    and 1 visible (Outlook) stayed on Monitor 1 -> MUST BLOCK overwrite!
    OMNI_CHECK(ShouldBlockCollapsedLedgerOverwrite(1, 8, 16, 6),
               "Must block ledger overwrite on partial collapse (6/8 Monitor 1+ windows dropped to Monitor 0)");
    //    Only a minimized window left on Monitor 1 (live_non_min=0), 1 visible window collapsed -> MUST BLOCK!
    OMNI_CHECK(ShouldBlockCollapsedLedgerOverwrite(0, 2, 10, 1),
               "Must block ledger overwrite when 0 non-minimized windows remain on Monitor 1+ and >=1 dropped");
    //    Single Win+Shift+Left move while other visible windows remain on Monitor 1 -> allow update
    OMNI_CHECK(!ShouldBlockCollapsedLedgerOverwrite(3, 4, 10, 1),
               "Must allow single-window move when other non-minimized windows remain on Monitor 1+");
    //    Normal steady state (0 dropped from Monitor 1+) -> allow update
    OMNI_CHECK(!ShouldBlockCollapsedLedgerOverwrite(0, 2, 10, 0),
               "Must allow update when 0 remembered Monitor 1+ windows dropped to Monitor 0");
}

void TestHostDeadlockAndRdpTakeoverGuards() {
    using omni::common::ShouldSkipWindowForDiagAndMigration;
    using omni::host::ParsecVddManager;

    // 1. Own-process window skip guard (prevents AB-BA deadlock when EnumWindows calls
    //    GetWindowTextLengthA/GetWindowTextA on OmniRDHostDashboardV2 while GUI thread waits on pipeline)
    OMNI_CHECK(ShouldSkipWindowForDiagAndMigration(43588, 43588, "CabinetWClass"),
               "Must always skip any window owned by the current omni_host process");
    OMNI_CHECK(ShouldSkipWindowForDiagAndMigration(1234, 43588, "OmniRDHostDashboardV2"),
               "Must skip OmniRDHostDashboardV2 window class regardless of PID");
    OMNI_CHECK(ShouldSkipWindowForDiagAndMigration(1234, 43588, "OmniRDLocalPrivacyCurtainWnd"),
               "Must skip OmniRDLocalPrivacyCurtainWnd class");
    OMNI_CHECK(ShouldSkipWindowForDiagAndMigration(1234, 43588, "omnirdhostpowermonitor"),
               "Class match must be case-insensitive");
    OMNI_CHECK(!ShouldSkipWindowForDiagAndMigration(20336, 43588, "Chrome_WidgetWin_1"),
               "External user application windows must NOT be skipped");
    OMNI_CHECK(!ShouldSkipWindowForDiagAndMigration(39696, 43588, nullptr),
               "External window with null class must NOT be skipped");

    // 2. Saved RDP_LOGON session must abort cleanly when Windows RDP (mstsc) took over a non-console session
    //    so LocalPrivacyCurtain never locks out the user's own Windows RDP session.
    OMNI_CHECK(ParsecVddManager::ShouldAbortSavedRdpSessionOnRdpTakeover(
                   true, omni::SESSION_MODE_RDP_LOGON, true, 2, 7),
               "Must abort stale saved RDP_LOGON session when host boots under Windows RDP (proc_sid=2 != console_sid=7)");
    OMNI_CHECK(!ParsecVddManager::ShouldAbortSavedRdpSessionOnRdpTakeover(
                   true, omni::SESSION_MODE_RDP_LOGON, false, 2, 2),
               "Normal console Winlogon->User handoff must NOT be aborted");
    OMNI_CHECK(!ParsecVddManager::ShouldAbortSavedRdpSessionOnRdpTakeover(
                   true, omni::SESSION_MODE_MIRROR, true, 2, 7),
               "Mirror mode sessions must NOT be aborted by RDP_LOGON takeover guard");
    OMNI_CHECK(!ParsecVddManager::ShouldAbortSavedRdpSessionOnRdpTakeover(
                   false, omni::SESSION_MODE_RDP_LOGON, true, 2, 7),
               "No saved session -> false");
}

void Test4KResolutionPresetsAndSpsParser() {
    using namespace omni::common;

    // 1. Resolution presets include QHD (2560x1440) and 4K (3840x2160) and survive INI persistence
    SavedHostProfile p_qhd{};
    p_qhd.id = "qhd_host";
    p_qhd.custom_name = "QHD Host";
    p_qhd.host_ip = "192.168.1.50";
    ApplyResPresetToProfile(p_qhd, kResPreset2560x1440);
    OMNI_CHECK(p_qhd.res_preset == kResPreset2560x1440 && p_qhd.win_width == 2560 && p_qhd.win_height == 1440 &&
               !p_qhd.start_fullscreen && !p_qhd.match_host_native,
               "kResPreset2560x1440 must map cleanly to 2560x1440");

    SavedHostProfile p_4k{};
    p_4k.id = "4k_host";
    p_4k.custom_name = "4K Host";
    p_4k.host_ip = "192.168.1.51";
    ApplyResPresetToProfile(p_4k, kResPreset3840x2160);
    OMNI_CHECK(p_4k.res_preset == kResPreset3840x2160 && p_4k.win_width == 3840 && p_4k.win_height == 2160 &&
               !p_4k.start_fullscreen && !p_4k.match_host_native,
               "kResPreset3840x2160 must map cleanly to 3840x2160");

    char tmp_dir[MAX_PATH] = {};
    GetTempPathA(MAX_PATH, tmp_dir);
    std::string ini_path = std::string(tmp_dir) + "omni_rd_test_4k_presets.ini";
    ClientProfileStore st{};
    st.app_settings.default_res_preset = kResPreset3840x2160;
    st.hosts.push_back(p_qhd);
    st.hosts.push_back(p_4k);
    OMNI_CHECK(SaveClientProfilesToPath(st, ini_path), "Saving 4K/QHD profile presets must succeed");
    ClientProfileStore loaded = LoadClientProfilesFromPath(ini_path);
    DeleteFileA(ini_path.c_str());
    OMNI_CHECK(loaded.app_settings.default_res_preset == kResPreset3840x2160,
               "Default 4K preset must survive INI round-trip without clamping to 1080p");
    OMNI_CHECK(loaded.hosts.size() == 2 &&
               loaded.hosts[0].res_preset == kResPreset2560x1440 && loaded.hosts[0].win_width == 2560 &&
               loaded.hosts[1].res_preset == kResPreset3840x2160 && loaded.hosts[1].win_width == 3840 &&
               loaded.hosts[1].win_height == 2160,
               "Saved QHD & 4K host presets must survive INI round-trip cleanly");

    // 2. PendingClientResolutionTracker defers connect-time 4K requests until MttVDD finishes setup
    PendingClientResolutionTracker tracker;
    tracker.Record(0, 3840, 2160);
    OMNI_CHECK(tracker.ShouldDeferImmediateApply(/*is_rdp=*/true, /*vonly_detached=*/false),
               "Must defer 4K resolution request while RDP_LOGON physical monitors are still attached");
    tracker.SetVirtualSetupInProgress(true);
    OMNI_CHECK(tracker.ShouldDeferImmediateApply(/*is_rdp=*/false, /*vonly_detached=*/true),
               "Must defer resolution request whenever EnsureDisplays virtual setup is actively running");
    tracker.SetVirtualSetupInProgress(false);
    OMNI_CHECK(!tracker.ShouldDeferImmediateApply(/*is_rdp=*/true, /*vonly_detached=*/true),
               "Must allow immediate resolution apply once MttVDD virtual-only mode is active");
    auto snap = tracker.SnapshotAll();
    OMNI_CHECK(snap.size() == 1 && snap[0].first == 0 && snap[0].second.first == 3840 && snap[0].second.second == 2160,
               "Deferred 3840x2160 request must be preserved for post-VDD replay");
    tracker.Clear();
    OMNI_CHECK(tracker.SnapshotAll().empty(), "Clear() on client disconnect must discard prior session requests");

    // 3. H.264 Annex-B SPS parser: construct synthetic High-profile SPS bitstreams (1920x1080 cropped, 3840x2160, 1080x1920)
    auto build_sps_au = [](uint32_t w, uint32_t h) -> std::vector<uint8_t> {
        std::vector<uint8_t> bits;
        auto push_bits = [&](uint32_t v, int n) {
            for (int i = n - 1; i >= 0; --i) bits.push_back(static_cast<uint8_t>((v >> i) & 1u));
        };
        auto push_ue = [&](uint32_t v) {
            uint32_t code = v + 1u;
            int len = 0;
            for (uint32_t t = code; t > 0; t >>= 1) ++len;
            for (int i = 0; i < len - 1; ++i) bits.push_back(0);
            push_bits(code, len);
        };
        uint32_t mb_w = (w + 15u) / 16u;
        uint32_t mb_h = (h + 15u) / 16u;
        uint32_t crop_r = (mb_w * 16u - w) / 2u;
        uint32_t crop_b = (mb_h * 16u - h) / 2u;

        push_bits(100, 8); // High profile
        push_bits(0, 8);   // constraints
        push_bits(52, 8);  // level 5.2
        push_ue(0);        // sps_id
        push_ue(1);        // chroma_format_idc = 4:2:0
        push_ue(0);        // bit_depth_luma_minus8
        push_ue(0);        // bit_depth_chroma_minus8
        push_bits(0, 1);   // qpprime_y_zero_transform_bypass
        push_bits(0, 1);   // seq_scaling_matrix_present
        push_ue(0);        // log2_max_frame_num_minus4
        push_ue(0);        // pic_order_cnt_type
        push_ue(0);        // log2_max_poc_lsb_minus4
        push_ue(1);        // max_num_ref_frames
        push_bits(0, 1);   // gaps_in_frame_num_allowed
        push_ue(mb_w - 1u);
        push_ue(mb_h - 1u);
        push_bits(1, 1);   // frame_mbs_only_flag
        push_bits(1, 1);   // direct_8x8_inference_flag
        bool has_crop = (crop_r > 0 || crop_b > 0);
        push_bits(has_crop ? 1u : 0u, 1);
        if (has_crop) {
            push_ue(0);
            push_ue(crop_r);
            push_ue(0);
            push_ue(crop_b);
        }
        push_bits(0, 1);   // vui_parameters_present_flag
        push_bits(1, 1);   // rbsp stop bit
        while (bits.size() % 8 != 0) bits.push_back(0);

        std::vector<uint8_t> rbsp(bits.size() / 8, 0);
        for (size_t i = 0; i < bits.size(); ++i) {
            rbsp[i / 8] |= static_cast<uint8_t>(bits[i] << (7 - (i % 8)));
        }
        std::vector<uint8_t> au = { 0x00, 0x00, 0x00, 0x01, 0x67 };
        int zero_run = 0;
        for (uint8_t b : rbsp) {
            if (zero_run == 2 && b <= 3) {
                au.push_back(0x03); // Emulation prevention byte
                zero_run = 0;
            }
            au.push_back(b);
            zero_run = (b == 0) ? (zero_run + 1) : 0;
        }
        // Append dummy PPS + IDR
        au.insert(au.end(), { 0x00, 0x00, 0x00, 0x01, 0x68, 0xEE, 0x3C, 0x80,
                              0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84 });
        return au;
    };

    uint32_t pw = 0, ph = 0;
    auto sps_1080 = build_sps_au(1920, 1080);
    OMNI_CHECK(ParseH264SpsDimensions(sps_1080.data(), sps_1080.size(), pw, ph) && pw == 1920 && ph == 1080,
               "ParseH264SpsDimensions must decode cropped 1920x1080 SPS accurately");

    auto sps_4k = build_sps_au(3840, 2160);
    OMNI_CHECK(ParseH264SpsDimensions(sps_4k.data(), sps_4k.size(), pw, ph) && pw == 3840 && ph == 2160,
               "ParseH264SpsDimensions must decode 3840x2160 4K SPS accurately");

    auto sps_port = build_sps_au(1080, 1920);
    OMNI_CHECK(ParseH264SpsDimensions(sps_port.data(), sps_port.size(), pw, ph) && pw == 1080 && ph == 1920,
               "ParseH264SpsDimensions must decode rotated 1080x1920 portrait SPS accurately");

    const uint8_t non_sps[] = { 0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x24, 0x00 };
    OMNI_CHECK(!ParseH264SpsDimensions(non_sps, sizeof(non_sps), pw, ph),
               "ParseH264SpsDimensions must return false on non-SPS P-frame NALU");
    OMNI_CHECK(!ParseH264SpsDimensions(nullptr, 0, pw, ph),
               "ParseH264SpsDimensions must handle null/empty input safely");
}

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    TestComputeRdpConnectPolicy();
    TestDoRectsIntersect();
    TestFilterNonOverlappingNativeRects();
    TestUsersMatchAndExtractBareUsername();
    TestAuthenticateWindowsUserRejectsInvalid();
    TestStartupProcessCapabilities();
    TestProtocolPacketSizes();
    TestResolveClientMouseTarget();
    TestCapturePacingIntervals();
    TestThemeResolutionAndPersistence();
    TestMultiHostProfilePersistence();
    TestShouldBlockLocalHardwareInput();
    TestToolbarLayoutStrictPillAndMetrics();
    TestConnectingAnimRandomRange();
    TestClipboardSyncProtocolAndLoopPrevention();
    TestLocalUnlockDisconnectPolicy();
    TestHostClientHistoryAndProtocol();
    TestUnifiedHostLoggerAndOverride();
    TestLauncherDialogResizeLayout();
    TestVirtualWebcamAndProtocol();
    TestDisplayMigrationMapping();
    TestDpapiAndWebcamDefaults();
    TestCredProvAndMicSink();
    TestRdpResourcesParityAndSingleInstance();
    TestHostPowerPolicyRespectsWindowsDisplayOff();
    TestConnectionStringAndHostTrustWorkflow();
    TestOffstreamWindowRetryTracker();
    TestActiveSessionConflictAndAccessRequest();
    TestOffstreamMonitor2Placement();
    TestWindowLayoutLedgerAndMultiMonitorContinuity();
    TestMttVddConfigAndAllResolutions();
    TestTaskbarMergeAndTrayMonitorMapping();
    TestLargeClipboardAndMultiLaunchContinuity();
    TestLowLatencyMotionAndConnectRecovery();
    TestSavedHostKeyBadgeAndTrustedFilter();
    TestBt709FullRangeBgraToNv12Accuracy();
    TestDisplayRotationGpuShaderAndTaskbarTitles();
    TestWindowDiagnosticLoggingHelpers();
    TestHostDeadlockAndRdpTakeoverGuards();
    Test4KResolutionPresetsAndSpsParser();

    if (g_failures > 0) {
        std::cerr << "[RESULT] FAILED with " << g_failures << " assertion failure(s)." << std::endl;
        return 1;
    }
    std::cout << "[RESULT] ALL C++ RDP-Lock, Theme, Multi-Host & Routing unit tests PASSED!" << std::endl;
    return 0;
}
