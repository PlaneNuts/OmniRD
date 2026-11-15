#include <cassert>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "client_profiles.hpp"
#include "input_routing.hpp"
#include "protocol.h"
#include "session_auth.hpp"
#include "startup_manager.hpp"
#include "theme_manager.hpp"
#include "vdd_manager.hpp"

namespace {

int g_failures = 0;

#define SONIC_CHECK(cond, msg)                                                              \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::cerr << "[FAIL] " << __FUNCTION__ << ":" << __LINE__ << " -> " << (msg)    \
                      << std::endl;                                                         \
            ++g_failures;                                                                   \
        }                                                                                   \
    } while (0)

void TestComputeRdpConnectPolicy() {
    using sonic::host::ParsecVddManager;

    // Case 1: Host runs as LocalSystem/Winlogon-capable and console desktop is currently unlocked
    // Must attach virtual-only displays + raise privacy curtain BEFORE locking so the physical monitor never flashes unlocked.
    auto d1 = ParsecVddManager::ComputeRdpConnectPolicy(true, true);
    SONIC_CHECK(d1.should_lock_workstation == true, "SYSTEM on unlocked desktop must lock workstation");
    SONIC_CHECK(d1.wait_for_winlogon_desktop == true, "SYSTEM on unlocked desktop must wait for Winlogon");
    SONIC_CHECK(d1.allow_virtual_only_now == true, "Should activate virtual-only displays before locking workstation");
    SONIC_CHECK(d1.enable_privacy_curtain == true, "Pre-unlock privacy curtain shields desktop on console fallback");

    // Case 2: Host has Winlogon access and is already on Winlogon (locked or boot before logon)
    // Detach physical displays immediately so unlocking remotely does not reveal the session on local monitors.
    auto d2 = ParsecVddManager::ComputeRdpConnectPolicy(true, false);
    SONIC_CHECK(d2.should_lock_workstation == false, "Already on Winlogon should not re-lock");
    SONIC_CHECK(d2.wait_for_winlogon_desktop == false, "Already on Winlogon needs no wait");
    SONIC_CHECK(d2.allow_virtual_only_now == true, "Virtual-only attaches immediately on Winlogon to detach physical monitors before unlock");
    SONIC_CHECK(d2.enable_privacy_curtain == true, "Privacy curtain arms immediately on Winlogon before user signs in");

    // Case 3: Standard non-SYSTEM host on unlocked desktop -> fall back to virtual-only + privacy curtain
    auto d3 = ParsecVddManager::ComputeRdpConnectPolicy(false, true);
    SONIC_CHECK(d3.should_lock_workstation == false, "Non-SYSTEM host must not lock self out of Winlogon");
    SONIC_CHECK(d3.wait_for_winlogon_desktop == false, "Non-SYSTEM host must not wait for Winlogon");
    SONIC_CHECK(d3.allow_virtual_only_now == true, "Non-SYSTEM host enables virtual-only with privacy curtain");
    SONIC_CHECK(d3.enable_privacy_curtain == true, "Non-SYSTEM host must raise capture-excluded privacy curtain");

    // Case 4: Non-SYSTEM host when input desktop is already non-Default
    auto d4 = ParsecVddManager::ComputeRdpConnectPolicy(false, false);
    SONIC_CHECK(d4.should_lock_workstation == false, "No lock needed when desktop already non-Default");
    SONIC_CHECK(d4.allow_virtual_only_now == false, "Virtual-only deferred until input desktop is Default");
    SONIC_CHECK(d4.enable_privacy_curtain == false, "No curtain needed when desktop already non-Default");
}

void TestDoRectsIntersect() {
    using sonic::host::ParsecVddManager;

    RECT r_v0{0, 0, 1920, 1080};
    RECT r_v1{1920, 0, 3840, 1080};
    RECT r_clone{0, 0, 1920, 1080};
    RECT r_partial{1024, 0, 2944, 1080};
    RECT r_disjoint{3840, 0, 4864, 768};
    RECT r_empty{0, 0, 0, 1080};

    SONIC_CHECK(ParsecVddManager::DoRectsIntersect(r_v0, r_clone), "Cloned rects must intersect");
    SONIC_CHECK(ParsecVddManager::DoRectsIntersect(r_v0, r_partial), "Partial overlap on r_v0 must intersect");
    SONIC_CHECK(ParsecVddManager::DoRectsIntersect(r_v1, r_partial), "Partial overlap on r_v1 must intersect");
    SONIC_CHECK(!ParsecVddManager::DoRectsIntersect(r_v0, r_v1), "Adjacent monitors sharing edge x=1920 must NOT intersect");
    SONIC_CHECK(!ParsecVddManager::DoRectsIntersect(r_v0, r_disjoint), "Disjoint monitor must not intersect v0");
    SONIC_CHECK(!ParsecVddManager::DoRectsIntersect(r_v1, r_disjoint), "Disjoint monitor must not intersect v1");
    SONIC_CHECK(!ParsecVddManager::DoRectsIntersect(r_v0, r_empty), "Zero-width rect must not intersect");
}

void TestFilterNonOverlappingNativeRects() {
    using sonic::host::ParsecVddManager;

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
    SONIC_CHECK(kept.size() == 1, "Only disjoint physical monitor DISPLAY3 should remain for curtain");
    if (kept.size() == 1) {
        SONIC_CHECK(kept[0].device_name == R"(\\.\DISPLAY3)", "Kept monitor must be DISPLAY3");
        SONIC_CHECK(kept[0].rect.left == 3840 && kept[0].rect.right == 4864, "DISPLAY3 bounds preserved");
    }

    auto kept_no_vdd = ParsecVddManager::FilterNonOverlappingNativeRects(native_rects, {});
    SONIC_CHECK(kept_no_vdd.size() == 3, "Without virtual rects all native rects remain");
}

void TestUsersMatchAndExtractBareUsername() {
    using sonic::host::HostSessionManager;

    SONIC_CHECK(HostSessionManager::ExtractBareUsername(".\\Alice") == "alice", "Dot-backslash prefix stripped and lowercased");
    SONIC_CHECK(HostSessionManager::ExtractBareUsername("CORP\\Alice") == "alice", "Domain-backslash prefix stripped and lowercased");
    SONIC_CHECK(HostSessionManager::ExtractBareUsername("alice@corp.local") == "alice", "UPN suffix stripped");

    SONIC_CHECK(HostSessionManager::UsersMatch("CORP\\Alice", "alice@corp.local"), "Domain and UPN formats must match case-insensitively");
    SONIC_CHECK(HostSessionManager::UsersMatch(".\\Bob", "Bob"), "Local dot-backslash and bare name must match");
    SONIC_CHECK(!HostSessionManager::UsersMatch("Alice", "Bob"), "Different users must not match");
    SONIC_CHECK(!HostSessionManager::UsersMatch("", "Alice"), "Empty user must not match");
}

void TestAuthenticateWindowsUserRejectsInvalid() {
    using sonic::host::HostSessionManager;

    std::string msg;
    auto st_empty = HostSessionManager::AuthenticateWindowsUser("", ".", "secret", msg);
    SONIC_CHECK(st_empty == sonic::AUTH_STATUS_INVALID_CREDENTIALS, "Empty username must return AUTH_STATUS_INVALID_CREDENTIALS");

    auto st_bad = HostSessionManager::AuthenticateWindowsUser("__sonic_vd_nonexistent_9999__", ".", "invalid_pw_123!", msg);
    SONIC_CHECK(st_bad == sonic::AUTH_STATUS_INVALID_CREDENTIALS, "Bogus credentials must return AUTH_STATUS_INVALID_CREDENTIALS");
}

void TestStartupProcessCapabilities() {
    using sonic::host::HostStartupManager;

    bool is_sys = HostStartupManager::IsRunningAsSystem();
    bool can_winlogon = HostStartupManager::CanAccessWinlogonDesktop();
    if (is_sys) {
        SONIC_CHECK(can_winlogon, "LocalSystem must always report Winlogon desktop access");
    }
    std::cout << "[INFO] IsRunningAsSystem=" << (is_sys ? 1 : 0)
              << " CanAccessWinlogonDesktop=" << (can_winlogon ? 1 : 0) << std::endl;
}

void TestProtocolPacketSizes() {
    SONIC_CHECK(sizeof(sonic::VideoPacketHeader) == 16, "VideoPacketHeader wire size must be 16 bytes");
    SONIC_CHECK(sizeof(sonic::SessionAuthRequestPacket) == 212, "SessionAuthRequestPacket wire size must be 212 bytes");
    SONIC_CHECK(sizeof(sonic::SessionAuthResponsePacket) == 164, "SessionAuthResponsePacket wire size must be 164 bytes");
}

void TestResolveClientMouseTarget() {
    using sonic::common::ClientStreamWindowRect;
    using sonic::common::ResolveClientMouseTarget;

    // Case 1: Fullscreen dual 1080p monitors side by side
    std::vector<ClientStreamWindowRect> dual_fs = {
        {0, 0, 0, 1920, 1080},
        {1, 1920, 0, 1920, 1080},
    };

    auto r_inside = ResolveClientMouseTarget(0, 500.0f, 300.0f, true, dual_fs);
    SONIC_CHECK(r_inside.stream_id == 0 && !r_inside.rerouted, "Cursor inside Stream 0 must stay on Stream 0");
    SONIC_CHECK(r_inside.local_x == 500.0f && r_inside.local_y == 300.0f, "Local coords preserved inside Stream 0");

    // Dragging rightward out of Stream 0 into Stream 1 while Window 0 holds SDL mouse capture
    auto r_right = ResolveClientMouseTarget(0, 2400.0f, 400.0f, true, dual_fs);
    SONIC_CHECK(r_right.stream_id == 1 && r_right.rerouted, "Dragging past right edge of Stream 0 must reroute to Stream 1");
    SONIC_CHECK(r_right.local_x == 480.0f && r_right.local_y == 400.0f, "Rerouted Stream 1 coords must map gx=2400 -> local_x=480");
    SONIC_CHECK(r_right.win_w == 1920 && r_right.win_h == 1080, "Target window dimensions must match Stream 1");

    // Dragging leftward from Stream 1 back into Stream 0
    auto r_left = ResolveClientMouseTarget(1, -200.0f, 350.0f, true, dual_fs);
    SONIC_CHECK(r_left.stream_id == 0 && r_left.rerouted, "Dragging past left edge of Stream 1 must reroute back to Stream 0");
    SONIC_CHECK(r_left.local_x == 1720.0f && r_left.local_y == 350.0f, "Rerouted Stream 0 coords must map gx=1720 -> local_x=1720");

    // When allow_cross_window=false, stay on source stream
    auto r_no_cross = ResolveClientMouseTarget(0, 2400.0f, 400.0f, false, dual_fs);
    SONIC_CHECK(r_no_cross.stream_id == 0 && !r_no_cross.rerouted, "Must not reroute when allow_cross_window=false");

    // Case 2: Side-by-side windowed mode with a 40px desktop gap between Stream 0 and Stream 1
    std::vector<ClientStreamWindowRect> dual_win = {
        {0, 40, 50, 1280, 720},
        {1, 1360, 50, 1280, 720},
    };
    auto r_gap_near_1 = ResolveClientMouseTarget(0, 1310.0f, 300.0f, true, dual_win);
    SONIC_CHECK(r_gap_near_1.stream_id == 1 && r_gap_near_1.rerouted, "Dragging past midpoint of gap must bridge to Stream 1");
    SONIC_CHECK(r_gap_near_1.local_x == 0.0f, "Gap bridge onto Stream 1 must enter cleanly at left edge x=0");
}

void TestCapturePacingIntervals() {
    using sonic::common::ComputeCaptureMinIntervalUs;
    using sonic::common::ComputeIdleFloorIntervalUs;

    int64_t pace60 = ComputeCaptureMinIntervalUs(60);
    SONIC_CHECK(pace60 >= 15000 && pace60 <= 16667, "60 Hz pacing interval must prevent >65 Hz bursts");

    int64_t pace120 = ComputeCaptureMinIntervalUs(120);
    SONIC_CHECK(pace120 >= 7000 && pace120 <= 8334, "120 Hz pacing interval must support ~120 FPS");

    SONIC_CHECK(ComputeIdleFloorIntervalUs(20'000) == 16'000, "Recent activity (<100ms) keeps 60 Hz floor");
    SONIC_CHECK(ComputeIdleFloorIntervalUs(150'000) == 250'000, "Idle desktop (>=100ms) relaxes to 4 FPS (250ms)");
}

void TestThemeResolutionAndPersistence() {
    using namespace sonic::common;

    auto sys_dark  = ResolveThemePalette(ThemePreference::System, false);
    auto sys_light = ResolveThemePalette(ThemePreference::System, true);
    SONIC_CHECK(sys_dark.is_dark == true, "System pref must follow OS Dark");
    SONIC_CHECK(sys_light.is_dark == false, "System pref must follow OS Light");
    SONIC_CHECK(ColorG(sys_dark.accent) == 255 && ColorR(sys_dark.accent) < 80, "Dark theme must use neon green accent");

    auto force_dark  = ResolveThemePalette(ThemePreference::Dark, true);
    auto force_light = ResolveThemePalette(ThemePreference::Light, false);
    SONIC_CHECK(force_dark.is_dark == true, "Explicit Dark overrides OS Light");
    SONIC_CHECK(force_light.is_dark == false, "Explicit Light overrides OS Dark");

    SONIC_CHECK(CycleThemePreference(ThemePreference::System) == ThemePreference::Dark, "Cycle System->Dark");
    SONIC_CHECK(CycleThemePreference(ThemePreference::Dark)   == ThemePreference::Light, "Cycle Dark->Light");
    SONIC_CHECK(CycleThemePreference(ThemePreference::Light)  == ThemePreference::System, "Cycle Light->System");

    char tmp_dir[MAX_PATH] = {};
    GetTempPathA(MAX_PATH, tmp_dir);
    std::string test_ini = std::string(tmp_dir) + "sonic_vd_theme_test.ini";
    SONIC_CHECK(SaveThemePreferenceToPath(ThemePreference::Light, test_ini), "Theme INI write must succeed");
    SONIC_CHECK(LoadThemePreferenceFromPath(test_ini) == ThemePreference::Light, "Theme INI read must roundtrip Light");
    DeleteFileA(test_ini.c_str());
}

void TestMultiHostProfilePersistence() {
    using namespace sonic::common;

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
    SONIC_CHECK(store.hosts.size() == 1 && store.hosts[0].is_default, "First saved host becomes default");

    SavedHostProfile h2;
    h2.custom_name = "Home Dev VM";
    h2.host_ip = "192.168.1.205";
    h2.num_monitors = 2;
    h2.enable_mic = false;
    h2.enable_webcam = false;
    std::string id2 = UpsertHostProfile(store.hosts, h2);
    SONIC_CHECK(store.hosts.size() == 2 && id1 != id2, "Multiple distinct host profiles supported");
    SONIC_CHECK(SetDefaultHostProfile(store.hosts, id2), "SetDefaultHostProfile must succeed");
    SONIC_CHECK(!store.hosts[0].is_default && store.hosts[1].is_default, "Default flag transfers cleanly");

    char tmp_dir[MAX_PATH] = {};
    GetTempPathA(MAX_PATH, tmp_dir);
    std::string test_ini = std::string(tmp_dir) + "sonic_vd_profiles_test.ini";
    SONIC_CHECK(SaveClientProfilesToPath(store, test_ini), "Profile store write must succeed");

    ClientProfileStore loaded = LoadClientProfilesFromPath(test_ini);
    DeleteFileA(test_ini.c_str());

    SONIC_CHECK(loaded.app_settings.theme == ThemePreference::Dark, "Loaded app theme matches");
    SONIC_CHECK(loaded.app_settings.show_fps_hud == true, "Loaded FPS HUD setting matches");
    SONIC_CHECK(loaded.hosts.size() == 2, "Loaded host count == 2");
    if (loaded.hosts.size() == 2) {
        SONIC_CHECK(loaded.hosts[0].custom_name == "Workstation RTX", "Host 1 custom name preserved");
        SONIC_CHECK(loaded.hosts[0].num_monitors == 3 && loaded.hosts[0].win_width == 1920 && loaded.hosts[0].borderless,
                    "Host 1 custom display options preserved");
        SONIC_CHECK(loaded.hosts[0].enable_mic && loaded.hosts[0].enable_webcam && loaded.hosts[0].win_username == "CORP\\terrell",
                    "Host 1 peripheral & username options preserved");
        SONIC_CHECK(loaded.hosts[1].custom_name == "Home Dev VM" && loaded.hosts[1].is_default && !loaded.hosts[1].enable_mic,
                    "Host 2 custom name, default flag & peripheral options preserved");
    }

    SONIC_CHECK(DeleteHostProfile(loaded.hosts, id2), "Delete default host transfers default cleanly");
    SONIC_CHECK(loaded.hosts.size() == 1 && loaded.hosts[0].is_default, "Remaining host promoted to default");
}

void TestShouldBlockLocalHardwareInput() {
    using sonic::host::ParsecVddManager;

    SONIC_CHECK(!ParsecVddManager::ShouldBlockLocalHardwareInput(false, false, 0, sonic::SONIC_INJECTED_INPUT_TAG),
                "Physical local input must pass when Privacy Mode input lock is OFF");
    SONIC_CHECK(!ParsecVddManager::ShouldBlockLocalHardwareInput(true, false, sonic::SONIC_INJECTED_INPUT_TAG, sonic::SONIC_INJECTED_INPUT_TAG),
                "Sonic_VD tagged SendInput event must pass when Privacy Mode input lock is ON");
    SONIC_CHECK(!ParsecVddManager::ShouldBlockLocalHardwareInput(true, true, 0, sonic::SONIC_INJECTED_INPUT_TAG),
                "OS LLMHF_INJECTED / LLKHF_INJECTED synthetic input must pass");
    SONIC_CHECK(ParsecVddManager::ShouldBlockLocalHardwareInput(true, false, 0, sonic::SONIC_INJECTED_INPUT_TAG),
                "Raw local physical / Hyper-V VM mouse/keyboard input must be blocked during Privacy Mode");
}

} // namespace

int main() {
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

    if (g_failures > 0) {
        std::cerr << "[RESULT] FAILED with " << g_failures << " assertion failure(s)." << std::endl;
        return 1;
    }
    std::cout << "[RESULT] ALL C++ RDP-Lock, Theme, Multi-Host & Routing unit tests PASSED!" << std::endl;
    return 0;
}
