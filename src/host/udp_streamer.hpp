#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "clipboard_sync.hpp"
#include "credprov_shared.h"
#include "peripheral_receiver.hpp"
#include "protocol.h"
#include "session_auth.hpp"
#include "startup_manager.hpp"
#include "tcp_resource_channel.hpp"
#include "time_utils.h"
#include "desktop_utils.hpp"
#include "vdd_manager.hpp"
#include "../common/connection_trust.hpp"
#include "../common/host_state.hpp"
#include "../common/input_routing.hpp"
#include "../common/logger.hpp"

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

#pragma comment(lib, "ws2_32.lib")

namespace omni::host {

// ============================================================================
// Phase 3, 5 & 6 (Host): Multiplexed UDP Video Sender & Input/Peripheral Receiver
// ============================================================================
class HostNetworkEngine {
public:
    HostNetworkEngine() = default;
    ~HostNetworkEngine() { Shutdown(); }

    void SetForceIdrCallback(std::function<void()> cb) {
        force_idr_cb_ = std::move(cb);
    }

    void SetMonitorsRequestedCallback(std::function<void(uint8_t)> cb) {
        monitors_req_cb_ = std::move(cb);
    }

    void SetHdrCapsCallback(std::function<void(bool hevc_supported, bool hdr10_display, bool hdr_requested)> cb) {
        hdr_caps_cb_ = std::move(cb);
    }

    void SetSessionModeCallback(std::function<void(bool rdp_virtual_only, uint8_t monitors, bool lock_after_virtual_ready)> cb) {
        session_mode_cb_ = std::move(cb);
    }

    void SetSessionEndedCallback(std::function<void(bool was_rdp_session, bool lock_workstation)> cb) {
        session_ended_cb_ = std::move(cb);
    }

    bool IsRdpSessionActive() const {
        return is_rdp_session_active_.load(std::memory_order_acquire);
    }

    std::string GetExpectedRdpUser() {
        std::lock_guard<std::mutex> lock(send_mutex_);
        return expected_rdp_user_;
    }

    void SendSessionNoticeTo(const std::string& client_ip,
                             uint16_t video_port,
                             SessionNoticeType notice_type,
                             const std::string& msg) {
        if (video_sock_ == INVALID_SOCKET || client_ip.empty() || client_ip == "127.0.0.1") return;
        sockaddr_in dst = {};
        dst.sin_family = AF_INET;
        dst.sin_port = (video_port > 0) ? htons(video_port) : default_video_port_;
        if (inet_pton(AF_INET, client_ip.c_str(), &dst.sin_addr) != 1) return;

        uint8_t packet[sizeof(VideoPacketHeader) + sizeof(SessionNoticePacket)] = {};
        VideoPacketHeader* hdr = reinterpret_cast<VideoPacketHeader*>(packet);
        hdr->stream_id = STREAM_ID_SESSION_NOTICE;
        hdr->flags = FLAG_END_OF_FRAME;
        hdr->total_fragments = 1;
        hdr->capture_qpc_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());

        SessionNoticePacket np = {};
        np.notice_type = static_cast<uint8_t>(notice_type);
        strncpy_s(np.message, sizeof(np.message), msg.c_str(), _TRUNCATE);
        std::memcpy(packet + sizeof(VideoPacketHeader), &np, sizeof(np));

        for (int attempt = 0; attempt < 3; ++attempt) {
            sendto(video_sock_, reinterpret_cast<const char*>(packet), sizeof(packet), 0,
                   reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
            if (attempt < 2) Sleep(5);
        }
    }

    void SendSessionNoticeToActiveClient(SessionNoticeType notice_type, const std::string& msg) {
        sockaddr_in dst = {};
        {
            std::lock_guard<std::mutex> lock(send_mutex_);
            if (video_sock_ == INVALID_SOCKET || !has_active_client_.load(std::memory_order_acquire)) {
                return;
            }
            dst = client_video_addr_;
        }
        if (dst.sin_port == 0) return;

        uint8_t packet[sizeof(VideoPacketHeader) + sizeof(SessionNoticePacket)] = {};
        VideoPacketHeader* hdr = reinterpret_cast<VideoPacketHeader*>(packet);
        hdr->stream_id = STREAM_ID_SESSION_NOTICE;
        hdr->flags = FLAG_END_OF_FRAME;
        hdr->total_fragments = 1;
        hdr->capture_qpc_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());

        SessionNoticePacket np = {};
        np.notice_type = static_cast<uint8_t>(notice_type);
        strncpy_s(np.message, sizeof(np.message), msg.c_str(), _TRUNCATE);
        std::memcpy(packet + sizeof(VideoPacketHeader), &np, sizeof(np));

        for (int attempt = 0; attempt < 2; ++attempt) {
            sendto(video_sock_, reinterpret_cast<const char*>(packet), sizeof(packet), 0,
                   reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
            if (attempt == 0) Sleep(4);
        }
    }

    static bool IsLoopbackClientIp(const std::string& ip) {
        return ip.empty() || ip == "127.0.0.1" || ip == "::1" || ip.rfind("127.", 0) == 0;
    }

    void ForceDisconnectForOtherUser(const std::string& actual_user, bool same_user_local_takeover = false) {
        std::string msg = same_user_local_takeover
            ? ("User '" + actual_user + "' logged in locally on the Host. Your remote session was disconnected.")
            : ("Another user (" + actual_user + ") logged in to the Host session. Your remote session was disconnected.");
        sockaddr_in dst = {};
        bool can_send = false;
        {
            std::lock_guard<std::mutex> lock(send_mutex_);
            if (video_sock_ != INVALID_SOCKET && !connected_client_ip_.empty()) {
                dst = client_video_addr_;
                can_send = true;
            }
            connected_client_ip_.clear();
            active_client_raw_ip_.clear();
            connected_client_id_.clear();
            expected_rdp_user_.clear();
            client_uses_symmetric_udp_ = false;
        }
        has_active_client_.store(false, std::memory_order_release);
        bool was_rdp = is_rdp_session_active_.exchange(false);
        ParsecVddManager::Instance().SetPrivacyInputBlocked(false);
        ParsecVddManager::Instance().ClearClientResolutionRequests();
        HostStartupManager::ClearActiveClientSession();
        HostSessionManager::SetLocalLockScreenCurtain(false, "");
        if (tcp_res_bridge_) {
            tcp_res_bridge_->OnClientDisconnected();
        }

        if (can_send) {
            uint8_t packet[sizeof(VideoPacketHeader) + sizeof(SessionNoticePacket)] = {};
            VideoPacketHeader* hdr = reinterpret_cast<VideoPacketHeader*>(packet);
            hdr->stream_id = STREAM_ID_SESSION_NOTICE;
            hdr->flags = FLAG_END_OF_FRAME;
            hdr->total_fragments = 1;
            hdr->capture_qpc_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());

            SessionNoticePacket np = {};
            np.notice_type = static_cast<uint8_t>(SESSION_NOTICE_DISCONNECTED_OTHER_USER);
            strncpy_s(np.message, sizeof(np.message), msg.c_str(), _TRUNCATE);
            std::memcpy(packet + sizeof(VideoPacketHeader), &np, sizeof(np));

            for (int attempt = 0; attempt < 3; ++attempt) {
                sendto(video_sock_, reinterpret_cast<const char*>(packet), sizeof(packet), 0,
                       reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
                if (attempt < 2) Sleep(5);
            }
        }

        OMNI_LOG_NET(LOG_LEVEL_WARN, "%s", msg.c_str());
        if (was_rdp && session_ended_cb_) {
            // Restore physical displays WITHOUT locking since another user is actively logged in locally
            rdp_session_started_us_.store(0, std::memory_order_release);
            session_ended_cb_(true, false);
        } else {
            rdp_session_started_us_.store(0, std::memory_order_release);
        }
    }

    void CloseActiveClientSession(const std::string& target_client_id,
                                  bool client_rejected,
                                  const std::string& reason) {
        sockaddr_in dst = {};
        bool can_send = false;
        {
            std::lock_guard<std::mutex> lock(send_mutex_);
            if (!has_active_client_.load(std::memory_order_acquire) || connected_client_ip_.empty()) {
                return;
            }
            if (!target_client_id.empty() && target_client_id != "*" &&
                _stricmp(connected_client_id_.c_str(), target_client_id.c_str()) != 0) {
                return;
            }
            if (video_sock_ != INVALID_SOCKET) {
                dst = client_video_addr_;
                can_send = true;
            }
            connected_client_ip_.clear();
            active_client_raw_ip_.clear();
            connected_client_id_.clear();
            expected_rdp_user_.clear();
            client_uses_symmetric_udp_ = false;
        }
        has_active_client_.store(false, std::memory_order_release);
        bool was_rdp = is_rdp_session_active_.exchange(false);
        rdp_session_started_us_.store(0, std::memory_order_release);
        ParsecVddManager::Instance().SetPrivacyInputBlocked(false);
        ParsecVddManager::Instance().ClearClientResolutionRequests();
        HostStartupManager::ClearActiveClientSession();
        HostSessionManager::SetLocalLockScreenCurtain(false, "");
        if (peripheral_mgr_) {
            peripheral_mgr_->ClearWebcamStream();
        }
        if (cred_unlock_srv_) {
            cred_unlock_srv_->ClearArmedCredential();
        }
        if (tcp_res_bridge_) {
            tcp_res_bridge_->OnClientDisconnected();
        }

        if (can_send) {
            uint8_t packet[sizeof(VideoPacketHeader) + sizeof(SessionNoticePacket)] = {};
            VideoPacketHeader* hdr = reinterpret_cast<VideoPacketHeader*>(packet);
            hdr->stream_id = STREAM_ID_SESSION_NOTICE;
            hdr->flags = FLAG_END_OF_FRAME;
            hdr->total_fragments = 1;
            hdr->capture_qpc_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());

            SessionNoticePacket np = {};
            np.notice_type = static_cast<uint8_t>(
                client_rejected ? SESSION_NOTICE_CLIENT_REJECTED : SESSION_NOTICE_DISCONNECTED_BY_HOST);
            strncpy_s(np.message, sizeof(np.message), reason.c_str(), _TRUNCATE);
            std::memcpy(packet + sizeof(VideoPacketHeader), &np, sizeof(np));

            for (int attempt = 0; attempt < 3; ++attempt) {
                sendto(video_sock_, reinterpret_cast<const char*>(packet), sizeof(packet), 0,
                       reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
                if (attempt < 2) Sleep(5);
            }
        }
        OMNI_LOG_ACT("HostSessionClosed: target=%s rejected=%d reason='%s'",
                      target_client_id.c_str(), client_rejected ? 1 : 0, reason.c_str());
        if (was_rdp && session_ended_cb_) {
            session_ended_cb_(true, false);
        }
    }

    void DisconnectCurrentClient(const char* reason = "Session taken over by local host console",
                                 bool lock_on_rdp = false) {
        std::printf("[Host] Disconnecting client: %s\n", reason);
        has_active_client_.store(false, std::memory_order_release);
        bool was_rdp = is_rdp_session_active_.exchange(false);
        rdp_session_started_us_.store(0, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(send_mutex_);
            connected_client_ip_.clear();
            active_client_raw_ip_.clear();
            connected_client_id_.clear();
            expected_rdp_user_.clear();
            client_uses_symmetric_udp_ = false;
        }
        ParsecVddManager::Instance().SetPrivacyInputBlocked(false);
        ParsecVddManager::Instance().ClearClientResolutionRequests();
        HostStartupManager::ClearActiveClientSession();
        HostSessionManager::SetLocalLockScreenCurtain(false, "");
        if (peripheral_mgr_) {
            peripheral_mgr_->ClearWebcamStream();
        }
        if (tcp_res_bridge_) {
            tcp_res_bridge_->OnClientDisconnected();
        }
        if (was_rdp && session_ended_cb_) {
            session_ended_cb_(true, lock_on_rdp);
        }
    }

    bool IsInRdpStartupGraceWindow(int64_t grace_us = 4'000'000) const {
        if (!is_rdp_session_active_.load(std::memory_order_acquire)) return false;
        int64_t started_us = rdp_session_started_us_.load(std::memory_order_acquire);
        if (started_us <= 0) return false;
        int64_t now_us = QpcClock::NowMicroseconds();
        return (now_us >= started_us) && ((now_us - started_us) <= grace_us);
    }

    bool HasActiveClient() const {
        return has_active_client_.load(std::memory_order_acquire);
    }

    bool IsDeferredWinlogonPending() const {
        return deferred_winlogon_pending_.load(std::memory_order_acquire);
    }

    const std::atomic<bool>* ActiveClientFlag() const {
        return &has_active_client_;
    }

    const std::atomic<int64_t>* InputActivityTimestampPtr(uint32_t stream_id = 0) const {
        return &stream_input_activity_us_[(stream_id < 4) ? stream_id : 0];
    }

    bool WasRecentRemoteWinlogonActivity(int64_t window_us = 90'000'000) const {
        int64_t last_us = last_winlogon_remote_input_us_.load(std::memory_order_acquire);
        if (last_us <= 0) return false;
        int64_t now_us = QpcClock::NowMicroseconds();
        return (now_us >= last_us) && ((now_us - last_us) <= window_us);
    }

    bool WasRecentRemoteActivity(int64_t window_us = 10'000'000) const {
        int64_t last_us = last_remote_any_input_us_.load(std::memory_order_acquire);
        if (last_us <= 0) return false;
        int64_t now_us = QpcClock::NowMicroseconds();
        return (now_us >= last_us) && ((now_us - last_us) <= window_us);
    }

    bool WasRecentAutoUnlock(int64_t window_us = 45'000'000) const {
        int64_t last_us = last_auto_unlock_armed_us_.load(std::memory_order_acquire);
        if (last_us <= 0) return false;
        int64_t now_us = QpcClock::NowMicroseconds();
        return (now_us >= last_us) && ((now_us - last_us) <= window_us);
    }

    void SetCredUnlockServer(omni::common::HostCredUnlockServer* srv) {
        cred_unlock_srv_ = srv;
    }

    void SetTcpResourceBridge(omni::common::TcpResourceHostBridge* bridge) {
        tcp_res_bridge_ = bridge;
    }

    void SetPeripheralManager(HostPeripheralManager* mgr) {
        peripheral_mgr_ = mgr;
        if (peripheral_mgr_) {
            peripheral_mgr_->SetRumbleCallback([this](const GamepadRumblePacket& rumble) {
                SendGamepadRumble(rumble);
            });
        }
    }

    bool Initialize(const std::string& target_client_ip = "127.0.0.1",
                    uint16_t video_port = DEFAULT_VIDEO_UDP_PORT,
                    uint16_t input_port = DEFAULT_INPUT_UDP_PORT) {
        WSADATA wsa_data;
        if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0) {
            std::printf("[Net] WSAStartup failed.\n");
            return false;
        }

        // 1. Create single full-duplex UDP socket bound to input_port (48011) so Host replies & video
        //    originate from the exact same port that received the Client's packets (stateful firewall / NAT safe).
        input_sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (input_sock_ == INVALID_SOCKET) {
            std::printf("[Net] Failed to create Host UDP socket.\n");
            return false;
        }

        BOOL connreset_behavior = FALSE;
        DWORD connreset_bytes = 0;
        WSAIoctl(input_sock_, SIO_UDP_CONNRESET, &connreset_behavior, sizeof(connreset_behavior),
                 nullptr, 0, &connreset_bytes, nullptr, nullptr);

        BOOL reuse_opt = TRUE;
        setsockopt(input_sock_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse_opt), sizeof(reuse_opt));

        int send_buf_size = 16 * 1024 * 1024;
        setsockopt(input_sock_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&send_buf_size), sizeof(send_buf_size));

        int recv_buf_size = 4 * 1024 * 1024;
        setsockopt(input_sock_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&recv_buf_size), sizeof(recv_buf_size));

        DWORD recv_timeout_ms = 50;
        setsockopt(input_sock_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&recv_timeout_ms), sizeof(recv_timeout_ms));

        sockaddr_in bind_addr = {};
        bind_addr.sin_family = AF_INET;
        bind_addr.sin_addr.s_addr = INADDR_ANY;
        bind_addr.sin_port = htons(input_port);

        bool input_bound = false;
        for (int attempt = 0; attempt < 10; ++attempt) {
            if (bind(input_sock_, reinterpret_cast<const sockaddr*>(&bind_addr), sizeof(bind_addr)) == 0) {
                input_bound = true;
                break;
            }
            if (attempt < 9) Sleep(100);
        }
        if (!input_bound) {
            int bind_err = WSAGetLastError();
            std::printf("[Net] Error: could not bind input port %u (error %d).\n", input_port, bind_err);
            OMNI_LOG_NET(LOG_LEVEL_ERROR, "Failed to bind input UDP port %u after retries (err=%d)", input_port, bind_err);
        }

        // Alias video_sock_ to the bound input_sock_ so all Host -> Client traffic uses source port input_port
        video_sock_ = input_sock_;

        ZeroMemory(&client_video_addr_, sizeof(client_video_addr_));
        client_video_addr_.sin_family = AF_INET;
        client_video_addr_.sin_port = htons(video_port);
        inet_pton(AF_INET, target_client_ip.c_str(), &client_video_addr_.sin_addr);
        default_video_port_ = htons(video_port);

        // 3. Create UDP LAN Discovery & Beacon Socket (Port 48012)
        disc_sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (disc_sock_ != INVALID_SOCKET) {
            BOOL broadcast_opt = TRUE;
            setsockopt(disc_sock_, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&broadcast_opt), sizeof(broadcast_opt));
            setsockopt(disc_sock_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&broadcast_opt), sizeof(broadcast_opt));

            DWORD recv_timeout = 100;
            setsockopt(disc_sock_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&recv_timeout), sizeof(recv_timeout));

            sockaddr_in disc_bind = {};
            disc_bind.sin_family = AF_INET;
            disc_bind.sin_addr.s_addr = INADDR_ANY;
            disc_bind.sin_port = htons(DEFAULT_DISCOVERY_UDP_PORT);
            bind(disc_sock_, reinterpret_cast<const sockaddr*>(&disc_bind), sizeof(disc_bind));
        }

        running_.store(true);
        HostSessionManager::SetDisconnectCallback([this]() {
            DisconnectCurrentClient();
        });
        input_thread_ = std::thread([this]() {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            InputReceiveLoop();
        });
        video_tx_thread_ = std::thread([this]() {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            VideoTxLoop();
        });
        cursor_thread_ = std::thread([this]() {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            CursorPollLoop();
        });
        disc_thread_  = std::thread([this]() { DiscoveryBeaconLoop(); });
        clipboard_thread_ = std::thread([this]() { ClipboardPollLoop(); });

        std::printf("[Net] Multiplexed UDP Streamer targeting %s:%u | Input & Peripherals listening on UDP :%u\n",
                    target_client_ip.c_str(), video_port, input_port);
        return true;
    }

    void SetBeaconDetails(const std::string& hostname, const std::string& host_ip,
                          const std::string& /*access_code*/, const std::string& gpu_name,
                          uint8_t active_monitors, uint16_t input_port, uint16_t video_port) {
        std::lock_guard<std::mutex> lock(send_mutex_);
        std::memcpy(beacon_.magic, "OMDC", 4);
        beacon_.is_probe = 0;
        beacon_.active_monitors = active_monitors;
        beacon_.host_input_port = input_port;
        beacon_.default_video_port = video_port;
        strncpy_s(beacon_.hostname, sizeof(beacon_.hostname), hostname.c_str(), _TRUNCATE);
        strncpy_s(beacon_.host_ip, sizeof(beacon_.host_ip), host_ip.c_str(), _TRUNCATE);
        // Never broadcast any PIN or secret credential over LAN discovery
        beacon_.access_code[0] = '\0';
        strncpy_s(beacon_.gpu_name, sizeof(beacon_.gpu_name), gpu_name.c_str(), _TRUNCATE);
        has_beacon_ = true;
    }

    void SetLoopbackTestMode(bool allow_loopback_unauthenticated) {
        loopback_test_mode_.store(allow_loopback_unauthenticated, std::memory_order_release);
    }

    std::string GetConnectedClientIp() {
        std::lock_guard<std::mutex> lock(send_mutex_);
        return connected_client_ip_;
    }

    std::string GetConnectedClientId() {
        std::lock_guard<std::mutex> lock(send_mutex_);
        return connected_client_id_;
    }

    void RestoreActiveClient(const std::string& client_ip,
                             uint16_t video_port,
                             uint8_t session_mode = SESSION_MODE_MIRROR,
                             const std::string& session_user = "") {
        if (IsLoopbackClientIp(client_ip)) return;
        std::lock_guard<std::mutex> lock(send_mutex_);
        inet_pton(AF_INET, client_ip.c_str(), &client_video_addr_.sin_addr);
        if (video_port > 0) {
            client_video_addr_.sin_port = htons(video_port);
        }
        connected_client_ip_ = (session_mode == SESSION_MODE_RDP_LOGON && !session_user.empty())
            ? (client_ip + " (RDP User: " + session_user + ")")
            : client_ip;
        active_client_raw_ip_ = client_ip;
        bool is_rdp = (session_mode == SESSION_MODE_RDP_LOGON);
        is_rdp_session_active_.store(is_rdp, std::memory_order_release);
        rdp_session_started_us_.store(is_rdp ? QpcClock::NowMicroseconds() : 0, std::memory_order_release);
        expected_rdp_user_ = is_rdp ? session_user : "";
        has_active_client_.store(true, std::memory_order_release);
        ParsecVddManager::Instance().SetPrivacyInputBlocked(is_rdp);
    }

    void UpdateTopology(const TopologyPacket& topo) {
        std::lock_guard<std::mutex> lock(send_mutex_);
        topology_ = topo;
        has_topology_ = true;
    }

    void BroadcastTopology() {
        if (!has_active_client_.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> lock(send_mutex_);
        if (!has_topology_ || video_sock_ == INVALID_SOCKET || connected_client_ip_.empty()) return;

        uint8_t packet[sizeof(VideoPacketHeader) + sizeof(TopologyPacket)];
        VideoPacketHeader* hdr = reinterpret_cast<VideoPacketHeader*>(packet);
        hdr->stream_id = STREAM_ID_TOPOLOGY;
        hdr->flags = FLAG_END_OF_FRAME;
        hdr->frame_id = 0;
        hdr->fragment_idx = 0;
        hdr->total_fragments = 1;
        hdr->capture_qpc_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());

        std::memcpy(packet + sizeof(VideoPacketHeader), &topology_, sizeof(TopologyPacket));
        sendto(video_sock_, reinterpret_cast<const char*>(packet), sizeof(packet), 0,
               reinterpret_cast<const sockaddr*>(&client_video_addr_), sizeof(client_video_addr_));
    }

    void SendGamepadRumble(const GamepadRumblePacket& rumble) {
        if (!has_active_client_.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> lock(send_mutex_);
        if (video_sock_ == INVALID_SOCKET || connected_client_ip_.empty()) return;

        uint8_t packet[sizeof(VideoPacketHeader) + sizeof(GamepadRumblePacket)];
        VideoPacketHeader* hdr = reinterpret_cast<VideoPacketHeader*>(packet);
        hdr->stream_id = STREAM_ID_RUMBLE;
        hdr->flags = FLAG_END_OF_FRAME;
        hdr->frame_id = 0;
        hdr->fragment_idx = 0;
        hdr->total_fragments = 1;
        hdr->capture_qpc_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());

        std::memcpy(packet + sizeof(VideoPacketHeader), &rumble, sizeof(GamepadRumblePacket));
        sendto(video_sock_, reinterpret_cast<const char*>(packet), sizeof(packet), 0,
               reinterpret_cast<const sockaddr*>(&client_video_addr_), sizeof(client_video_addr_));
    }

    void SendWebcamControl(bool want_stream) {
        if (!has_active_client_.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> lock(send_mutex_);
        if (video_sock_ == INVALID_SOCKET || connected_client_ip_.empty()) return;

        uint8_t packet[sizeof(VideoPacketHeader) + sizeof(WebcamControlPacket)];
        VideoPacketHeader* hdr = reinterpret_cast<VideoPacketHeader*>(packet);
        hdr->stream_id = STREAM_ID_WEBCAM_CTRL;
        hdr->flags = FLAG_END_OF_FRAME;
        hdr->frame_id = 0;
        hdr->fragment_idx = 0;
        hdr->total_fragments = 1;
        hdr->capture_qpc_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());

        WebcamControlPacket wctrl = {};
        wctrl.want_stream = want_stream ? 1 : 0;
        std::memcpy(packet + sizeof(VideoPacketHeader), &wctrl, sizeof(WebcamControlPacket));
        sendto(video_sock_, reinterpret_cast<const char*>(packet), sizeof(packet), 0,
               reinterpret_cast<const sockaddr*>(&client_video_addr_), sizeof(client_video_addr_));
    }

    void SendHostAudioPacket(const HostAudioPacket& audio) {
        if (!has_active_client_.load(std::memory_order_acquire)) return;
        sockaddr_in dst = {};
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lock(send_mutex_);
            if (video_sock_ == INVALID_SOCKET || connected_client_ip_.empty()) return;
            dst = client_video_addr_;
            sock = video_sock_;
        }

        uint8_t packet[sizeof(VideoPacketHeader) + sizeof(HostAudioPacket)];
        VideoPacketHeader* hdr = reinterpret_cast<VideoPacketHeader*>(packet);
        hdr->stream_id = STREAM_ID_HOST_AUDIO;
        hdr->flags = FLAG_END_OF_FRAME;
        hdr->frame_id = audio.sequence;
        hdr->fragment_idx = 0;
        hdr->total_fragments = 1;
        hdr->capture_qpc_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());

        std::memcpy(packet + sizeof(VideoPacketHeader), &audio, sizeof(HostAudioPacket));
        int sent = sendto(sock, reinterpret_cast<const char*>(packet), sizeof(packet), 0,
                          reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
        if (sent > 0) {
            packets_sent_.fetch_add(1, std::memory_order_relaxed);
            bytes_sent_.fetch_add(static_cast<uint64_t>(sent), std::memory_order_relaxed);
        }
    }

    // Fragments an encoded NALU bitstream frame into MTU-sized UDP packets + striped 64-bit XOR FEC parity packets.
    // Queues encoded frame bytes for asynchronous UDP fragmentation & pacing on video_tx_thread_
    // so DXGI capture + NVENC encoding never stall waiting on socket sendto() or IDR burst pacing.
    void SendVideoFrame(uint32_t stream_id, const uint8_t* data, size_t size,
                        uint64_t /*frame_id*/, uint64_t capture_qpc_us, bool is_keyframe,
                        uint8_t extra_flags = 0) {
        if (size == 0 || !data) return;
        if (!has_active_client_.load(std::memory_order_acquire) ||
            !running_.load(std::memory_order_acquire)) return;

        QueuedVideoFrame qf;
        qf.stream_id = stream_id;
        qf.capture_qpc_us = capture_qpc_us;
        qf.is_keyframe = is_keyframe;
        qf.extra_flags = extra_flags;
        qf.data.assign(data, data + size);

        bool need_idr_recovery = false;
        uint32_t idr_stream_id = stream_id;
        size_t dropped_tx_frames = 0;
        {
            std::lock_guard<std::mutex> qlk(video_tx_mutex_);
            auto prune = omni::common::PruneVideoTxQueueDpbSafe(
                video_tx_queue_, stream_id, is_keyframe, 24);
            dropped_tx_frames = prune.dropped_count;
            need_idr_recovery = prune.requires_idr;
            idr_stream_id = prune.idr_stream_id;
            video_tx_queue_.push_back(std::move(qf));
        }
        video_tx_cv_.notify_one();
        if (dropped_tx_frames > 0) {
            uint64_t total_drops = tx_queue_drops_.fetch_add(dropped_tx_frames, std::memory_order_relaxed) + dropped_tx_frames;
            int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            int64_t prev_log = last_tx_drop_log_ms_.load(std::memory_order_relaxed);
            if ((now_ms - prev_log) >= 1000 &&
                last_tx_drop_log_ms_.compare_exchange_strong(prev_log, now_ms)) {
                OMNI_LOG_NET(LOG_LEVEL_WARN,
                              "[Net-TX] Queue congestion pruned %zu frame(s) (total=%llu, stream=%u, idr_recovery=%d)",
                              dropped_tx_frames, static_cast<unsigned long long>(total_drops),
                              idr_stream_id, need_idr_recovery ? 1 : 0);
            }
            if (need_idr_recovery && force_idr_cb_) {
                force_idr_cb_();
            }
        }
    }

    void TransmitVideoFrame(uint32_t stream_id, const uint8_t* data, size_t size,
                            uint64_t capture_qpc_us, bool is_keyframe, uint8_t extra_flags) {
        if (size == 0 || !data) return;
        if (!has_active_client_.load(std::memory_order_acquire)) return;

        SOCKET sock = INVALID_SOCKET;
        sockaddr_in dst_addr = {};
        bool send_topo = false;
        TopologyPacket topo_copy = {};
        {
            std::lock_guard<std::mutex> lock(send_mutex_);
            if (video_sock_ == INVALID_SOCKET || connected_client_ip_.empty()) return;
            sock = video_sock_;
            dst_addr = client_video_addr_;
            if (is_keyframe && has_topology_) {
                send_topo = true;
                topo_copy = topology_;
            }
        }

        uint16_t wire_fid = stream_wire_seq_[stream_id & 3].fetch_add(1, std::memory_order_relaxed);

        if (send_topo) {
            uint8_t topo_pkt[sizeof(VideoPacketHeader) + sizeof(TopologyPacket)];
            VideoPacketHeader* thdr = reinterpret_cast<VideoPacketHeader*>(topo_pkt);
            thdr->stream_id = STREAM_ID_TOPOLOGY;
            thdr->flags = FLAG_END_OF_FRAME;
            thdr->frame_id = wire_fid;
            thdr->fragment_idx = 0;
            thdr->total_fragments = 1;
            thdr->capture_qpc_us = capture_qpc_us;
            std::memcpy(topo_pkt + sizeof(VideoPacketHeader), &topo_copy, sizeof(TopologyPacket));
            sendto(sock, reinterpret_cast<const char*>(topo_pkt), sizeof(topo_pkt), 0,
                   reinterpret_cast<const sockaddr*>(&dst_addr), sizeof(dst_addr));
        }

        constexpr uint16_t kFecGroupSize = 16;
        uint16_t total_fragments = static_cast<uint16_t>((size + MAX_UDP_PAYLOAD_SIZE - 1) / MAX_UDP_PAYLOAD_SIZE);
        uint8_t datagram[sizeof(VideoPacketHeader) + MAX_UDP_PAYLOAD_SIZE];
        alignas(8) uint8_t fec_parity[MAX_UDP_PAYLOAD_SIZE] = {};
        uint16_t group_count = 0;

        LARGE_INTEGER qpc_freq = {}, burst_start = {};
        bool pace_burst = (total_fragments > 16);
        int64_t pace_gap_us = (total_fragments > 60) ? 150 : 100;
        if (pace_burst) {
            QueryPerformanceFrequency(&qpc_freq);
            QueryPerformanceCounter(&burst_start);
        }

        const uint8_t codec_flags = extra_flags & (FLAG_CODEC_HEVC | FLAG_HDR10_PQ | FLAG_IDLE_HEARTBEAT |
                                                   FLAG_COLOR_FULL_709 | FLAG_COLOR_LIMITED_709);

        for (uint16_t frag = 0; frag < total_fragments; ++frag) {
            if (group_count == 0) {
                std::memset(fec_parity, 0, sizeof(fec_parity));
            }

            size_t offset = static_cast<size_t>(frag) * MAX_UDP_PAYLOAD_SIZE;
            size_t chunk_len = std::min<size_t>(MAX_UDP_PAYLOAD_SIZE, size - offset);

            VideoPacketHeader* hdr = reinterpret_cast<VideoPacketHeader*>(datagram);
            hdr->stream_id = static_cast<uint8_t>(stream_id);
            hdr->flags = codec_flags |
                         (is_keyframe ? FLAG_KEYFRAME : FLAG_NONE) |
                         ((frag + 1 == total_fragments) ? FLAG_END_OF_FRAME : FLAG_NONE);
            hdr->frame_id = wire_fid;
            hdr->fragment_idx = frag;
            hdr->total_fragments = total_fragments;
            hdr->capture_qpc_us = capture_qpc_us;

            const uint8_t* src_ptr = data + offset;
            std::memcpy(datagram + sizeof(VideoPacketHeader), src_ptr, chunk_len);

            // 64-bit word-wide XOR FEC accumulation
            size_t b = 0;
            for (; b + 8 <= chunk_len; b += 8) {
                uint64_t p_word, s_word;
                std::memcpy(&p_word, fec_parity + b, 8);
                std::memcpy(&s_word, src_ptr + b, 8);
                p_word ^= s_word;
                std::memcpy(fec_parity + b, &p_word, 8);
            }
            for (; b < chunk_len; ++b) {
                fec_parity[b] ^= src_ptr[b];
            }
            group_count++;

            int sent = sendto(
                sock,
                reinterpret_cast<const char*>(datagram),
                static_cast<int>(sizeof(VideoPacketHeader) + chunk_len),
                0,
                reinterpret_cast<const sockaddr*>(&dst_addr),
                sizeof(dst_addr));

            if (sent > 0) {
                packets_sent_.fetch_add(1, std::memory_order_relaxed);
                bytes_sent_.fetch_add(static_cast<uint64_t>(sent), std::memory_order_relaxed);
            }

            // Striped XOR FEC: emit 1 parity packet at the end of every <=16-packet block
            bool is_group_end = (group_count == kFecGroupSize) || (frag + 1 == total_fragments);
            if (is_group_end && total_fragments > 1) {
                uint16_t group_idx = frag / kFecGroupSize;
                VideoPacketHeader* fec_hdr = reinterpret_cast<VideoPacketHeader*>(datagram);
                fec_hdr->stream_id = static_cast<uint8_t>(stream_id);
                fec_hdr->flags = codec_flags | FLAG_FEC_PARITY | (is_keyframe ? FLAG_KEYFRAME : FLAG_NONE);
                fec_hdr->frame_id = wire_fid;
                fec_hdr->fragment_idx = static_cast<uint16_t>(total_fragments + group_idx);
                fec_hdr->total_fragments = total_fragments;
                fec_hdr->capture_qpc_us = capture_qpc_us;

                size_t fec_payload_len = (group_count == 1) ? chunk_len : MAX_UDP_PAYLOAD_SIZE;
                std::memcpy(datagram + sizeof(VideoPacketHeader), fec_parity, fec_payload_len);
                int fec_sent = sendto(
                    sock,
                    reinterpret_cast<const char*>(datagram),
                    static_cast<int>(sizeof(VideoPacketHeader) + fec_payload_len),
                    0,
                    reinterpret_cast<const sockaddr*>(&dst_addr),
                    sizeof(dst_addr));
                if (fec_sent > 0) {
                    fec_packets_sent_.fetch_add(1, std::memory_order_relaxed);
                    bytes_sent_.fetch_add(static_cast<uint64_t>(fec_sent), std::memory_order_relaxed);
                }
            }
            if (is_group_end) {
                group_count = 0;
            }

            // Sub-millisecond QPC pacing on multi-packet frames (100-150 us per 8 packets, ~580-880 Mbps
            // burst cap) prevents router/VPN egress queue overflows & cascading GapReset/IdrReq storms.
            if (pace_burst && qpc_freq.QuadPart > 0 && (frag + 1 < total_fragments) && ((frag % 8) == 7)) {
                LARGE_INTEGER now_qpc = {};
                do {
                    YieldProcessor();
                    QueryPerformanceCounter(&now_qpc);
                } while (((now_qpc.QuadPart - burst_start.QuadPart) * 1'000'000LL) / qpc_freq.QuadPart < pace_gap_us);
                burst_start = now_qpc;
            }
        }
    }

    void SendAuthResultExtended(const SessionAuthResponseExtendedPacket& resp) {
        std::lock_guard<std::mutex> lock(send_mutex_);
        if (video_sock_ == INVALID_SOCKET) return;

        uint8_t packet[sizeof(VideoPacketHeader) + sizeof(SessionAuthResponseExtendedPacket)];
        VideoPacketHeader* hdr = reinterpret_cast<VideoPacketHeader*>(packet);
        hdr->stream_id = STREAM_ID_AUTH_RESULT;
        hdr->flags = FLAG_END_OF_FRAME;
        hdr->frame_id = 0;
        hdr->fragment_idx = 0;
        hdr->total_fragments = 1;
        hdr->capture_qpc_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());

        std::memcpy(packet + sizeof(VideoPacketHeader), &resp, sizeof(SessionAuthResponseExtendedPacket));
        sendto(video_sock_, reinterpret_cast<const char*>(packet), sizeof(packet), 0,
               reinterpret_cast<const sockaddr*>(&client_video_addr_), sizeof(client_video_addr_));
    }

    void SendAuthResult(const SessionAuthResponsePacket& resp) {
        SessionAuthResponseExtendedPacket ext = {};
        ext.base = resp;
        SendAuthResultExtended(ext);
    }

    void SendPong(const PingPacket& pong) {
        std::lock_guard<std::mutex> lock(send_mutex_);
        if (video_sock_ == INVALID_SOCKET || client_video_addr_.sin_family == 0) return;

        uint8_t packet[sizeof(VideoPacketHeader) + sizeof(PingPacket)];
        VideoPacketHeader* hdr = reinterpret_cast<VideoPacketHeader*>(packet);
        hdr->stream_id = STREAM_ID_PONG;
        hdr->flags = FLAG_END_OF_FRAME;
        hdr->frame_id = 0;
        hdr->fragment_idx = 0;
        hdr->total_fragments = 1;
        hdr->capture_qpc_us = pong.host_time_us;

        std::memcpy(packet + sizeof(VideoPacketHeader), &pong, sizeof(PingPacket));
        sendto(video_sock_, reinterpret_cast<const char*>(packet), sizeof(packet), 0,
               reinterpret_cast<const sockaddr*>(&client_video_addr_), sizeof(client_video_addr_));
    }

    void SendCursorShape(RemoteCursorType type, bool is_visible) {
        if (!has_active_client_.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> lock(send_mutex_);
        if (video_sock_ == INVALID_SOCKET || connected_client_ip_.empty()) return;

        uint8_t packet[sizeof(VideoPacketHeader) + sizeof(CursorShapePacket)];
        VideoPacketHeader* hdr = reinterpret_cast<VideoPacketHeader*>(packet);
        hdr->stream_id = STREAM_ID_CURSOR;
        hdr->flags = FLAG_END_OF_FRAME;
        hdr->frame_id = 0;
        hdr->fragment_idx = 0;
        hdr->total_fragments = 1;
        hdr->capture_qpc_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());

        CursorShapePacket cursor_pkt = {};
        cursor_pkt.cursor_type = static_cast<uint8_t>(type);
        cursor_pkt.is_visible = is_visible ? 1 : 0;

        std::memcpy(packet + sizeof(VideoPacketHeader), &cursor_pkt, sizeof(CursorShapePacket));
        sendto(video_sock_, reinterpret_cast<const char*>(packet), sizeof(packet), 0,
               reinterpret_cast<const sockaddr*>(&client_video_addr_), sizeof(client_video_addr_));
    }

    void CheckAndSendCursorUpdate(bool force = false) {
        if (!has_active_client_.load(std::memory_order_relaxed)) return;
        bool visible = true;
        RemoteCursorType cur = cursor_tracker_.QueryCurrentCursor(visible);
        if (force || cur != last_cursor_type_ || visible != last_cursor_visible_) {
            last_cursor_type_ = cur;
            last_cursor_visible_ = visible;
            SendCursorShape(cur, visible);
        }
    }

    void SendClipboardPayload(const std::string& payload, uint8_t format = omni::CLIPBOARD_FORMAT_TEXT) {
        if (!has_active_client_.load(std::memory_order_acquire) || payload.empty()) return;
        uint32_t first_tid = clipboard_tx_id_.fetch_add(1, std::memory_order_relaxed);
        auto pkts = omni::common::BuildClipboardFragments(payload, 0, first_tid, format);
        if (pkts.empty()) return;
        size_t frag_count = pkts.size();
        size_t wire_bytes = frag_count * CLIPBOARD_CHUNK_BYTES;
        int passes = (wire_bytes <= 65536) ? 2 : 1;

        LARGE_INTEGER qpc_freq = {}, pace_t0 = {};
        QueryPerformanceFrequency(&qpc_freq);

        for (int pass = 0; pass < passes; ++pass) {
            uint32_t tid = (pass == 0) ? first_tid : clipboard_tx_id_.fetch_add(1, std::memory_order_relaxed);

            sockaddr_in dst = {};
            SOCKET sock = INVALID_SOCKET;
            {
                std::lock_guard<std::mutex> lock(send_mutex_);
                if (video_sock_ == INVALID_SOCKET || connected_client_ip_.empty()) return;
                dst = client_video_addr_;
                sock = video_sock_;
            }

            uint8_t wire[sizeof(VideoPacketHeader) + sizeof(ClipboardFragmentPacket)] = {};
            VideoPacketHeader* hdr = reinterpret_cast<VideoPacketHeader*>(wire);
            hdr->stream_id = STREAM_ID_CLIPBOARD;
            hdr->frame_id = static_cast<uint16_t>(tid & 0xFFFFu);
            hdr->total_fragments = static_cast<uint16_t>(frag_count);
            hdr->capture_qpc_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());

            QueryPerformanceCounter(&pace_t0);
            for (size_t i = 0; i < pkts.size(); ++i) {
                if (pass > 0 && pkts[i].size() >= CLIPBOARD_FRAGMENT_HEADER_SIZE) {
                    reinterpret_cast<ClipboardFragmentPacket*>(pkts[i].data())->transfer_id = tid;
                }
                hdr->fragment_idx = static_cast<uint16_t>(i);
                hdr->flags = (i + 1 == pkts.size()) ? FLAG_END_OF_FRAME : FLAG_NONE;
                std::memcpy(wire + sizeof(VideoPacketHeader), pkts[i].data(), pkts[i].size());
                int sent = 0;
                {
                    std::lock_guard<std::mutex> lock(send_mutex_);
                    if (video_sock_ == INVALID_SOCKET || connected_client_ip_.empty()) break;
                    sent = sendto(sock, reinterpret_cast<const char*>(wire),
                                  static_cast<int>(sizeof(VideoPacketHeader) + pkts[i].size()), 0,
                                  reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
                }
                if (sent > 0) {
                    packets_sent_.fetch_add(1, std::memory_order_relaxed);
                    bytes_sent_.fetch_add(static_cast<uint64_t>(sent), std::memory_order_relaxed);
                }
                if (qpc_freq.QuadPart > 0 && ((i & 7) == 7) && (i + 1 < pkts.size())) {
                    LARGE_INTEGER now_qpc = {};
                    do {
                        YieldProcessor();
                        QueryPerformanceCounter(&now_qpc);
                    } while (((now_qpc.QuadPart - pace_t0.QuadPart) * 1'000'000LL) / qpc_freq.QuadPart < 40);
                    pace_t0 = now_qpc;
                }
            }
            if (pass + 1 < passes) {
                Sleep(3);
            }
        }
        OMNI_LOG_ACT("ClipboardSentHostToClient: fmt=%u raw_bytes=%zu frags=%zu passes=%d",
                      static_cast<unsigned>(format), payload.size(), frag_count, passes);
    }

    void SendClipboardText(const std::string& utf8) {
        SendClipboardPayload(utf8, omni::CLIPBOARD_FORMAT_TEXT);
    }

    void Shutdown(bool preserve_session_for_handoff = false) {
        if (alive_token_) alive_token_->store(false, std::memory_order_release);
        if (!running_.exchange(false)) return;
        HostSessionManager::SetLocalLockScreenCurtain(false, "");
        ParsecVddManager::Instance().SetPrivacyInputBlocked(false);
        if (!preserve_session_for_handoff) {
            if (is_rdp_session_active_.exchange(false)) {
                ParsecVddManager::Instance().RestorePhysicalDisplays(false);
                HostStartupManager::LockConsoleWorkStation();
            }
        }
        ParsecVddManager::Instance().Shutdown(preserve_session_for_handoff);

        video_tx_cv_.notify_all();
        if (video_tx_thread_.joinable()) {
            video_tx_thread_.join();
        }
        if (cursor_thread_.joinable()) {
            cursor_thread_.join();
        }
        if (input_thread_.joinable()) {
            input_thread_.join();
        }
        if (clipboard_thread_.joinable()) {
            clipboard_thread_.join();
        }
        if (disc_thread_.joinable()) {
            disc_thread_.join();
        }
        if (video_sock_ != INVALID_SOCKET && video_sock_ != input_sock_) {
            closesocket(video_sock_);
        }
        video_sock_ = INVALID_SOCKET;
        if (input_sock_ != INVALID_SOCKET) {
            closesocket(input_sock_);
            input_sock_ = INVALID_SOCKET;
        }
        if (disc_sock_ != INVALID_SOCKET) {
            closesocket(disc_sock_);
            disc_sock_ = INVALID_SOCKET;
        }
        WSACleanup();
    }

    uint64_t GetPacketsSent() const { return packets_sent_.load(); }
    uint64_t GetFecPacketsSent() const { return fec_packets_sent_.load(); }
    uint64_t GetBytesSent() const { return bytes_sent_.load(); }
    uint64_t GetTxQueueDrops() const { return tx_queue_drops_.load(std::memory_order_relaxed); }
    size_t GetTxQueueDepth() {
        std::lock_guard<std::mutex> qlk(video_tx_mutex_);
        return video_tx_queue_.size();
    }

private:
    void InputReceiveLoop() {
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        uint8_t buf[2048];
        sockaddr_in sender_addr = {};
        int sender_len = sizeof(sender_addr);
        auto last_webcam_ctrl_poll = std::chrono::steady_clock::now();
        auto last_client_activity = std::chrono::steady_clock::now();
        bool last_webcam_want_ = false;
        auto last_webcam_ctrl_sent = std::chrono::steady_clock::time_point{};

        bool has_pending_abs_move = false;
        ClientInputPacket pending_abs_pkt = {};
        bool has_pending_rel_move = false;
        int32_t pending_rel_dx = 0;
        int32_t pending_rel_dy = 0;
        uint8_t mouse_buttons_held_mask = 0;
        uint8_t last_hover_stream = 0;
        auto flush_pending_moves = [&]() {
            if (has_pending_abs_move) {
                InjectHostInput(pending_abs_pkt);
                has_pending_abs_move = false;
            }
            if (has_pending_rel_move) {
                ClientInputPacket rel_pkt = {};
                rel_pkt.msg_type = INPUT_MSG_MOUSE_MOVE;
                rel_pkt.is_relative = 1;
                rel_pkt.rel_dx = static_cast<int16_t>(std::clamp<int32_t>(pending_rel_dx, -32767, 32767));
                rel_pkt.rel_dy = static_cast<int16_t>(std::clamp<int32_t>(pending_rel_dy, -32767, 32767));
                InjectHostInput(rel_pkt);
                has_pending_rel_move = false;
                pending_rel_dx = 0;
                pending_rel_dy = 0;
            }
        };

        while (running_.load(std::memory_order_relaxed)) {
            auto now = std::chrono::steady_clock::now();
            bool clip_active_now = has_active_client_.load(std::memory_order_relaxed);
            if (!clip_active_now) {
                last_webcam_want_ = false;
                last_webcam_ctrl_sent = std::chrono::steady_clock::time_point{};
            } else {
                if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_webcam_ctrl_poll).count() >= 100) {
                    last_webcam_ctrl_poll = now;
                    bool want_cam = (peripheral_mgr_ != nullptr) && peripheral_mgr_->IsWebcamConsumerActive();
                    bool keepalive_due = (last_webcam_ctrl_sent.time_since_epoch().count() == 0) ||
                        (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_webcam_ctrl_sent).count() >= 500);
                    if (want_cam != last_webcam_want_ || (want_cam && keepalive_due)) {
                        last_webcam_want_ = want_cam;
                        last_webcam_ctrl_sent = now;
                        SendWebcamControl(want_cam);
                    }
                }
            }
            // Clipboard polling runs on ClipboardPollLoop so OpenClipboard/compression never stalls input.

            // Fallback trigger if CredProv auto-unlock stayed on Winlogon >= 2.2s (e.g. bad password),
            // or transitioned to Default desktop inside this process without a separate process handoff.
            if (has_active_client_.load(std::memory_order_acquire) &&
                deferred_winlogon_pending_.load(std::memory_order_acquire)) {
                int64_t arm_us = deferred_winlogon_arm_us_.load(std::memory_order_acquire);
                int64_t elapsed_us = QpcClock::NowMicroseconds() - arm_us;
                bool now_default = IsInputDesktopDefault();
                if ((now_default || elapsed_us >= 2'200'000) &&
                    deferred_winlogon_pending_.exchange(false, std::memory_order_acq_rel)) {
                    uint8_t mons = deferred_winlogon_mons_.load(std::memory_order_acquire);
                    bool allow_vonly = now_default
                        ? deferred_winlogon_allow_vonly_.load(std::memory_order_acquire)
                        : false;
                    bool lock_after = deferred_winlogon_lock_after_.load(std::memory_order_acquire);
                    OMNI_LOG_ACT("HostSessionDeferredWinlogonFallback: elapsed_ms=%lld default_desk=%d allow_vonly=%d mons=%u",
                                  static_cast<long long>(elapsed_us / 1000),
                                  now_default ? 1 : 0, allow_vonly ? 1 : 0, static_cast<unsigned>(mons));
                    if (session_mode_cb_) {
                        session_mode_cb_(allow_vonly, mons, lock_after);
                    }
                    BroadcastTopology();
                    CheckAndSendCursorUpdate(true);
                    if (force_idr_cb_) force_idr_cb_();
                }
            }

            // Inactivity watchdog: if client drops without clean disconnect, pause streaming (restore displays & lock if RDP)
            if (has_active_client_.load(std::memory_order_relaxed) &&
                std::chrono::duration_cast<std::chrono::seconds>(now - last_client_activity).count() >= 20) {
                has_active_client_.store(false, std::memory_order_release);
                deferred_winlogon_pending_.store(false, std::memory_order_release);
                last_paired_invite_id_.clear();
                last_paired_client_id_.clear();
                last_paired_trust_token_.clear();
                {
                    std::lock_guard<std::mutex> lock(send_mutex_);
                    connected_client_ip_.clear();
                    active_client_raw_ip_.clear();
                    connected_client_id_.clear();
                    expected_rdp_user_.clear();
                    client_uses_symmetric_udp_ = false;
                }
                HostStartupManager::ClearActiveClientSession();
                ParsecVddManager::Instance().SetPrivacyInputBlocked(false);
                ParsecVddManager::Instance().ClearClientResolutionRequests();
                if (peripheral_mgr_) {
                    peripheral_mgr_->ClearWebcamStream();
                    peripheral_mgr_->SetMicrophoneEnabled(false);
                }
                if (cred_unlock_srv_) {
                    cred_unlock_srv_->ClearArmedCredential();
                }
                if (tcp_res_bridge_) {
                    tcp_res_bridge_->OnClientDisconnected();
                }
                if (is_rdp_session_active_.exchange(false)) {
                    rdp_session_started_us_.store(0, std::memory_order_release);
                    HostSessionManager::SetLocalLockScreenCurtain(false, "");
                    if (session_ended_cb_) {
                        session_ended_cb_(true, true);
                    } else {
                        HostStartupManager::LockConsoleWorkStation();
                        ParsecVddManager::Instance().RestorePhysicalDisplays(true);
                    }
                    std::printf("[Host] Remote client inactive/disconnected; Windows workstation locked & physical display restored.\n");
                } else {
                    std::printf("[Host] Remote client timed out after 20s inactivity; stream paused.\n");
                }
                OMNI_LOG_NET(LOG_LEVEL_INFO, "Client timed out after 20s inactivity; paused capture & streaming.");
            }

            sender_len = sizeof(sender_addr);
            int recvd = recvfrom(
                input_sock_,
                reinterpret_cast<char*>(buf),
                sizeof(buf),
                0,
                reinterpret_cast<sockaddr*>(&sender_addr),
                &sender_len);

            if (recvd < 1) continue;

            uint8_t msg_type = buf[0];
            char sender_ip_str[INET_ADDRSTRLEN] = "127.0.0.1";
            inet_ntop(AF_INET, &sender_addr.sin_addr, sender_ip_str, sizeof(sender_ip_str));
            const bool is_loopback_test_pkt = loopback_test_mode_.load(std::memory_order_acquire) &&
                                              IsLoopbackClientIp(sender_ip_str);

            // Dispatch Session Authentication & Mode Request (Mirror vs RDP-Style Windows User Logon)
            if (msg_type == INPUT_MSG_AUTH_LOGON) {
                if (recvd >= static_cast<int>(sizeof(SessionAuthRequestPacket))) {
                    const auto& req = *reinterpret_cast<const SessionAuthRequestPacket*>(buf);
                    std::string client_hostname;
                    std::string client_user;
                    std::string client_version;
                    std::string client_id;
                    std::string auth_token;
                    std::string invite_id;
                    std::string invite_secret;
                    uint8_t request_access = 0;
                    uint8_t transport_flags = 0;
                    if (recvd >= static_cast<int>(offsetof(SessionAuthExtendedPacket, request_access))) {
                        const auto& ext = *reinterpret_cast<const SessionAuthExtendedPacket*>(buf);
                        auto copy_z = [](const char* src, size_t max_len) -> std::string {
                            size_t n = 0;
                            while (n < max_len && src[n] != '\0') ++n;
                            return std::string(src, n);
                        };
                        client_hostname = copy_z(ext.client_hostname, 64);
                        client_user     = copy_z(ext.client_user, 64);
                        client_version  = copy_z(ext.client_version, 16);
                        client_id       = omni::common::SanitizeClientId(copy_z(ext.client_id, 40));
                        auth_token      = copy_z(ext.auth_token, 80);
                        invite_id       = copy_z(ext.invite_id, 20);
                        invite_secret   = copy_z(ext.invite_secret, 48);
                        if (recvd >= static_cast<int>(sizeof(SessionAuthExtendedPacket))) {
                            request_access = ext.request_access;
                            transport_flags = ext.reserved_v4[0];
                        }
                    }
                    const uint16_t sender_port = ntohs(sender_addr.sin_port);
                    const bool client_advertised_sym = ((transport_flags & AUTH_TRANSPORT_SYMMETRIC_UDP) != 0);
                    const uint16_t reply_port = omni::common::ResolveHostReplyUdpPort(
                        sender_port, req.client_video_port, ntohs(default_video_port_), client_advertised_sym);
                    OMNI_LOG_NET(LOG_LEVEL_INFO, "Connection request from %s:%u (%s, Mode: %s, User: '%s', ReplyPort: %u, Sym: %d, ClientId: '%s')",
                                  sender_ip_str, sender_port, client_hostname.empty() ? "unknown" : client_hostname.c_str(),
                                  (req.session_mode == SESSION_MODE_RDP_LOGON) ? "RDP_LOGON" : "MIRROR",
                                  req.username, reply_port, client_advertised_sym ? 1 : 0,
                                  client_id.empty() ? "none" : client_id.c_str());

                    sockaddr_in reply_video_addr = {};
                    reply_video_addr.sin_family = AF_INET;
                    reply_video_addr.sin_addr = sender_addr.sin_addr;
                    reply_video_addr.sin_port = htons(reply_port);

                    auto send_auth_reply_direct = [&](const SessionAuthResponseExtendedPacket& ext_resp) {
                        std::lock_guard<std::mutex> lock(send_mutex_);
                        if (video_sock_ == INVALID_SOCKET) return;
                        uint8_t pkt_out[sizeof(VideoPacketHeader) + sizeof(SessionAuthResponseExtendedPacket)];
                        VideoPacketHeader* hdr = reinterpret_cast<VideoPacketHeader*>(pkt_out);
                        hdr->stream_id = STREAM_ID_AUTH_RESULT;
                        hdr->flags = FLAG_END_OF_FRAME;
                        hdr->frame_id = 0;
                        hdr->fragment_idx = 0;
                        hdr->total_fragments = 1;
                        hdr->capture_qpc_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());
                        std::memcpy(pkt_out + sizeof(VideoPacketHeader), &ext_resp, sizeof(SessionAuthResponseExtendedPacket));
                        int sent = sendto(video_sock_, reinterpret_cast<const char*>(pkt_out), sizeof(pkt_out), 0,
                                          reinterpret_cast<const sockaddr*>(&reply_video_addr), sizeof(reply_video_addr));
                        if (sent == SOCKET_ERROR) {
                            OMNI_LOG_NET(LOG_LEVEL_WARN, "Failed sending auth response to %s:%u (WSA err=%d)",
                                         sender_ip_str, reply_port, WSAGetLastError());
                        }
                    };

                    uint8_t req_mons = std::clamp<uint8_t>(req.requested_monitors >= 1 ? req.requested_monitors : 1, 1, 3);
                    SessionAuthResponseExtendedPacket resp_ext = {};
                    resp_ext.base.session_mode = req.session_mode;
                    resp_ext.base.active_monitors = has_topology_ ? topology_.num_monitors : req_mons;

                    // v3.0.0 Trust & Connection String Verification (skipped strictly for CLI local loopback benchmarks)
                    bool is_retry_pair = false;
                    bool used_invite = false;
                    if (!is_loopback_test_pkt) {
                        auto retry_age = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now() - last_paired_tp_).count();
                        if (has_active_client_.load(std::memory_order_acquire) &&
                            !invite_id.empty() && !client_id.empty() &&
                            !last_paired_invite_id_.empty() &&
                            retry_age >= 0 && retry_age <= 10 &&
                            _stricmp(invite_id.c_str(), last_paired_invite_id_.c_str()) == 0 &&
                            _stricmp(client_id.c_str(), last_paired_client_id_.c_str()) == 0) {
                            is_retry_pair = true;
                            used_invite = true;
                        } else {
                            auto trust_res = omni::common::AuthorizeClientAttempt(
                                omni::common::GetDefaultHostTrustPath(),
                                client_id, auth_token, invite_id, invite_secret);
                            if (!trust_res.authorized) {
                                resp_ext.base.status = AUTH_STATUS_ACCESS_DENIED_GROUP;
                                resp_ext.client_rejected = trust_res.client_was_rejected ? 1 : 0;
                                strncpy_s(resp_ext.base.message, sizeof(resp_ext.base.message),
                                          trust_res.reason.c_str(), _TRUNCATE);
                                send_auth_reply_direct(resp_ext);
                                OMNI_LOG_NET(LOG_LEVEL_WARN, "[Security] Rejected untrusted connection from %s (%s): %s",
                                              sender_ip_str, client_id.empty() ? "unknown" : client_id.c_str(),
                                              trust_res.reason.c_str());
                                continue;
                            }
                            used_invite = trust_res.used_invite;
                        }
                    }

                    // Validate Windows / AD user credentials if RDP User Logon mode
                    std::string auth_msg;
                    ActiveSessionConflict sess_conflict;
                    bool takeover_approved = false;

                    // Returns true if auth should proceed immediately; false if a response was already sent and caller must continue.
                    auto resolve_session_conflict = [&](const std::string& req_user_label) -> bool {
                        std::string req_key = std::string(sender_ip_str) + "|" + client_id + "|" + req_user_label;
                        int64_t now_ms_check = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
                        if (access_coordinator_.IsRecentlyApproved(req_key, now_ms_check)) {
                            takeover_approved = true;
                            return true;
                        }
                        auto sess_snap = HostStartupManager::InspectActiveHostSessions();
                        bool is_mirror_mode = (req.session_mode != SESSION_MODE_RDP_LOGON);
                        bool omni_rd_active = is_rdp_session_active_.load(std::memory_order_acquire) ||
                                              has_active_client_.load(std::memory_order_acquire);
                        sess_conflict = EvaluateActiveSessionConflict(
                            req.session_mode, req_user_label,
                            sess_snap.console_sid, sess_snap.console_user, sess_snap.console_locked,
                            sess_snap.active_rdp_sid, sess_snap.active_rdp_user,
                            omni_rd_active);
                        if (sess_conflict.no_active_session) {
                            resp_ext.base.status = AUTH_STATUS_NO_ACTIVE_SESSION;
                            strncpy_s(resp_ext.base.message, sizeof(resp_ext.base.message),
                                      "No active session to mirror", _TRUNCATE);
                            send_auth_reply_direct(resp_ext);
                            OMNI_LOG_ACT("MirrorRejectedNoActiveSession: client='%s' console_sid=%lu locked=%d rdp_sid=%lu",
                                          sender_ip_str,
                                          static_cast<unsigned long>(sess_snap.console_sid),
                                          sess_snap.console_locked ? 1 : 0,
                                          static_cast<unsigned long>(sess_snap.active_rdp_sid));
                            return false;
                        }
                        if (!sess_conflict.has_conflict) {
                            return true;
                        }
                        if (!is_mirror_mode && request_access == 0) {
                            resp_ext.base.status = AUTH_STATUS_OTHER_USER_ACTIVE;
                            resp_ext.base.conflict_flags = sess_conflict.is_rdp_session ? 0x01 : 0x00;
                            resp_ext.conflict_flags = resp_ext.base.conflict_flags;
                            char conflict_buf[160];
                            if (sess_conflict.is_rdp_session) {
                                std::snprintf(conflict_buf, sizeof(conflict_buf),
                                              "User (%s) is currently signed in via Windows RDP.",
                                              sess_conflict.active_username.c_str());
                            } else {
                                std::snprintf(conflict_buf, sizeof(conflict_buf),
                                              "Another user (%s) is currently signed in on this Host.",
                                              sess_conflict.active_username.c_str());
                            }
                            strncpy_s(resp_ext.base.message, sizeof(resp_ext.base.message), conflict_buf, _TRUNCATE);
                            send_auth_reply_direct(resp_ext);
                            OMNI_LOG_ACT("ActiveSessionConflict: incoming='%s' active='%s' is_rdp=%d same_user=%d (prompted client to request access)",
                                          req_user_label.c_str(), sess_conflict.active_username.c_str(),
                                          sess_conflict.is_rdp_session ? 1 : 0,
                                          sess_conflict.same_user_rdp_active ? 1 : 0);
                            return false;
                        }

                        int64_t timeout_ms = is_mirror_mode
                            ? HostAccessRequestCoordinator::kMirrorApproveTimeoutMs
                            : HostAccessRequestCoordinator::kAutoApproveTimeoutMs;
                        bool auto_approve_timeout = !is_mirror_mode;
                        int prompt_timeout_sec = is_mirror_mode ? 60 : 30;

                        int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
                        auto poll = access_coordinator_.BeginOrPollRequest(
                            req_key, now_ms, timeout_ms, auto_approve_timeout);
                        if (poll.spawned_new_prompt) {
                            DWORD prompt_sid = sess_conflict.target_session_id;
                            uint64_t seq = poll.request_seq;
                            std::string cli_lbl = client_hostname.empty()
                                ? std::string(sender_ip_str)
                                : (client_hostname + " (" + sender_ip_str + ")");
                            std::string ruser = req_user_label.empty() ? std::string("Mirror Session") : req_user_label;
                            OMNI_LOG_ACT("AccessRequestStarted: mode=%s client='%s' req_user='%s' active_user='%s' sid=%lu timeout=%ds auto_approve=%d",
                                          is_mirror_mode ? "Mirror" : "ADLogon",
                                          cli_lbl.c_str(), ruser.c_str(), sess_conflict.active_username.c_str(),
                                          static_cast<unsigned long>(prompt_sid),
                                          prompt_timeout_sec,
                                          auto_approve_timeout ? 1 : 0);

                            auto alive_ref = alive_token_;
                            std::thread([this, alive_ref, prompt_sid, seq, cli_lbl, ruser, prompt_timeout_sec, auto_approve_timeout]() {
                                uint8_t rand_bytes[16] = {};
                                BCryptGenRandom(nullptr, rand_bytes, sizeof(rand_bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
                                char rand_hex[33] = {};
                                for (size_t ri = 0; ri < sizeof(rand_bytes); ++ri) {
                                    std::snprintf(rand_hex + ri * 2, 3, "%02x", rand_bytes[ri]);
                                }
                                std::string pipe_name = "\\\\.\\pipe\\OmniRD_AccessReq_" + std::string(rand_hex);
                                SECURITY_ATTRIBUTES sa = {};
                                sa.nLength = sizeof(sa);
                                sa.bInheritHandle = FALSE;
                                PSECURITY_DESCRIPTOR psd = nullptr;
                                if (ConvertStringSecurityDescriptorToSecurityDescriptorA(
                                        "D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;IU)",
                                        SDDL_REVISION_1, &psd, nullptr) && psd) {
                                    sa.lpSecurityDescriptor = psd;
                                }
                                HANDLE hPipe = CreateNamedPipeA(
                                    pipe_name.c_str(),
                                    PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED,
                                    PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
                                    1, 256, 256, 0, psd ? &sa : nullptr);
                                if (psd) LocalFree(psd);

                                HANDLE hProc = HostStartupManager::LaunchAccessPromptInSession(
                                    prompt_sid, pipe_name, cli_lbl, ruser, prompt_timeout_sec, auto_approve_timeout);

                                bool decided = false;
                                bool approved = auto_approve_timeout;
                                bool timed_out = false;
                                if (hPipe != INVALID_HANDLE_VALUE) {
                                    OVERLAPPED ov{};
                                    ov.hEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
                                    BOOL conn = ConnectNamedPipe(hPipe, &ov);
                                    if (!conn && GetLastError() == ERROR_IO_PENDING) {
                                        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(prompt_timeout_sec + 2);
                                        while (std::chrono::steady_clock::now() < deadline && alive_ref->load(std::memory_order_acquire)) {
                                            int64_t tnow = std::chrono::duration_cast<std::chrono::milliseconds>(
                                                std::chrono::steady_clock::now().time_since_epoch()).count();
                                            DWORD w = WaitForSingleObject(ov.hEvent, 200);
                                            if (w == WAIT_OBJECT_0) { conn = TRUE; break; }
                                            if (hProc && WaitForSingleObject(hProc, 0) == WAIT_OBJECT_0) {
                                                if (WaitForSingleObject(ov.hEvent, 250) == WAIT_OBJECT_0) {
                                                    conn = TRUE;
                                                }
                                                break;
                                            }
                                            if (!alive_ref->load(std::memory_order_acquire) ||
                                                !access_coordinator_.IsPromptStillPending(seq, tnow)) {
                                                if (hProc) TerminateProcess(hProc, 1);
                                                break;
                                            }
                                        }
                                    } else if (!conn && GetLastError() == ERROR_PIPE_CONNECTED) {
                                        conn = TRUE;
                                    }
                                    if (conn) {
                                        char rbuf[64] = {};
                                        DWORD read_bytes = 0;
                                        OVERLAPPED rov{};
                                        rov.hEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
                                        if (ReadFile(hPipe, rbuf, sizeof(rbuf) - 1, &read_bytes, &rov) ||
                                            (GetLastError() == ERROR_IO_PENDING &&
                                             WaitForSingleObject(rov.hEvent, 2000) == WAIT_OBJECT_0 &&
                                             GetOverlappedResult(hPipe, &rov, &read_bytes, FALSE))) {
                                            if (_strnicmp(rbuf, "TIMEOUT", 7) == 0) {
                                                timed_out = true;
                                                decided = true;
                                                approved = false;
                                            } else if (_strnicmp(rbuf, "DENY", 4) == 0) {
                                                approved = false;
                                                decided = true;
                                            } else if (_strnicmp(rbuf, "APPROVE", 7) == 0) {
                                                approved = true;
                                                decided = true;
                                            }
                                        }
                                        if (rov.hEvent) CloseHandle(rov.hEvent);
                                    }
                                    if (ov.hEvent) CloseHandle(ov.hEvent);
                                    DisconnectNamedPipe(hPipe);
                                    CloseHandle(hPipe);
                                }
                                if (hProc) CloseHandle(hProc);
                                if (!alive_ref->load(std::memory_order_acquire)) return;
                                if (timed_out) {
                                    access_coordinator_.SubmitTimeoutDecision(seq);
                                    OMNI_LOG_ACT("AccessRequestDecision: seq=%llu verdict=TIMEOUT",
                                                  static_cast<unsigned long long>(seq));
                                } else if (decided) {
                                    access_coordinator_.SubmitDecision(seq, approved);
                                    OMNI_LOG_ACT("AccessRequestDecision: seq=%llu verdict=%s",
                                                  static_cast<unsigned long long>(seq),
                                                  approved ? "APPROVED" : "DENIED");
                                }
                            }).detach();
                        }

                        if (poll.outcome == HostAccessRequestCoordinator::PollOutcome::Pending) {
                            resp_ext.base.status = AUTH_STATUS_ACCESS_PENDING;
                            resp_ext.base.conflict_flags =
                                (sess_conflict.is_rdp_session ? 0x01 : 0x00) |
                                (is_mirror_mode ? 0x02 : 0x00);
                            resp_ext.conflict_flags = resp_ext.base.conflict_flags;
                            resp_ext.retry_after_sec = poll.remaining_sec;
                            if (is_mirror_mode) {
                                std::snprintf(resp_ext.base.message, sizeof(resp_ext.base.message),
                                              "Waiting for %s on the Host to accept Mirror connection (%us left)...",
                                              sess_conflict.active_username.c_str(),
                                              static_cast<unsigned>(poll.remaining_sec));
                            } else {
                                std::snprintf(resp_ext.base.message, sizeof(resp_ext.base.message),
                                              "Waiting for %s to approve access (auto-approves in %us)...",
                                              sess_conflict.active_username.c_str(),
                                              static_cast<unsigned>(poll.remaining_sec));
                            }
                            send_auth_reply_direct(resp_ext);
                            return false;
                        }
                        if (poll.outcome == HostAccessRequestCoordinator::PollOutcome::TimedOut) {
                            resp_ext.base.status = AUTH_STATUS_REQUEST_TIMEOUT;
                            strncpy_s(resp_ext.base.message, sizeof(resp_ext.base.message),
                                      "The connection was not accepted in the given amount of time.", _TRUNCATE);
                            send_auth_reply_direct(resp_ext);
                            OMNI_LOG_ACT("AccessRequestTimedOutReply: incoming='%s' active='%s'",
                                          req_user_label.c_str(), sess_conflict.active_username.c_str());
                            return false;
                        }
                        if (poll.outcome == HostAccessRequestCoordinator::PollOutcome::Denied) {
                            resp_ext.base.status = AUTH_STATUS_REQUEST_DENIED;
                            std::snprintf(resp_ext.base.message, sizeof(resp_ext.base.message),
                                          "Access request was denied by %s on the Host.",
                                          sess_conflict.active_username.c_str());
                            send_auth_reply_direct(resp_ext);
                            OMNI_LOG_ACT("AccessRequestDeniedReply: incoming='%s' active='%s'",
                                          req_user_label.c_str(), sess_conflict.active_username.c_str());
                            return false;
                        }
                        takeover_approved = true;
                        OMNI_LOG_ACT("AccessRequestApproved: incoming='%s' taking over session %lu (user='%s', same_user=%d)",
                                      req_user_label.c_str(), static_cast<unsigned long>(sess_conflict.target_session_id),
                                      sess_conflict.active_username.c_str(),
                                      sess_conflict.same_user_rdp_active ? 1 : 0);
                        return true;
                    };

                    if (req.session_mode == SESSION_MODE_RDP_LOGON) {
                        resp_ext.base.status = HostSessionManager::AuthenticateWindowsUser(
                            req.username, req.domain, req.password, auth_msg);

                        if (resp_ext.base.status == AUTH_STATUS_OK && !resolve_session_conflict(req.username)) {
                            continue;
                        }

                        if (resp_ext.base.status != AUTH_STATUS_OK) {
                            strncpy_s(resp_ext.base.message, sizeof(resp_ext.base.message), auth_msg.c_str(), _TRUNCATE);
                            send_auth_reply_direct(resp_ext);
                            std::printf("[Auth] Rejected remote logon from %s: %s\n", req.username, auth_msg.c_str());
                            OMNI_LOG_NET(LOG_LEVEL_WARN, "Authentication failed for %s: %s", req.username, auth_msg.c_str());
                            continue;
                        }
                    } else {
                        if (!is_loopback_test_pkt && !resolve_session_conflict("Mirror")) {
                            continue;
                        }
                        resp_ext.base.status = AUTH_STATUS_OK;
                        auth_msg = "Direct Mirror Session Connected.";
                    }

                    // Persist & issue pairing trust token + record client in Host's Saved Clients list
                    if (!is_loopback_test_pkt && !client_id.empty()) {
                        std::string conn_label = (req.session_mode == SESSION_MODE_RDP_LOGON)
                            ? (std::string("Windows/AD Logon (") + req.username + ")")
                            : std::string("Mirror Session");
                        std::string info_str = std::string(sender_ip_str);
                        if (!client_user.empty()) info_str += " | User: " + client_user;
                        info_str += " | " + std::to_string(std::max<uint8_t>(1, req_mons)) + " Mon";
                        if (!client_version.empty()) info_str += " | v" + client_version;

                        if (is_retry_pair) {
                            if (!last_paired_trust_token_.empty()) {
                                resp_ext.trust_issued = 1;
                                strncpy_s(resp_ext.issued_client_id, sizeof(resp_ext.issued_client_id),
                                          last_paired_client_id_.c_str(), _TRUNCATE);
                                strncpy_s(resp_ext.issued_trust_token, sizeof(resp_ext.issued_trust_token),
                                          last_paired_trust_token_.c_str(), _TRUNCATE);
                            }
                        } else {
                            std::string issued_tok;
                            omni::common::CommitClientPairingAndSession(
                                omni::common::GetDefaultHostTrustPath(),
                                client_id,
                                client_hostname.empty() ? std::string(sender_ip_str) : client_hostname,
                                sender_ip_str,
                                info_str,
                                conn_label,
                                used_invite ? invite_id : "",
                                used_invite,
                                issued_tok);
                            if (used_invite) {
                                last_paired_invite_id_ = invite_id;
                                last_paired_client_id_ = client_id;
                                last_paired_trust_token_ = issued_tok;
                                last_paired_tp_ = std::chrono::steady_clock::now();
                                if (!issued_tok.empty()) {
                                    resp_ext.trust_issued = 1;
                                    strncpy_s(resp_ext.issued_client_id, sizeof(resp_ext.issued_client_id),
                                              client_id.c_str(), _TRUNCATE);
                                    strncpy_s(resp_ext.issued_trust_token, sizeof(resp_ext.issued_trust_token),
                                              issued_tok.c_str(), _TRUNCATE);
                                }
                            }
                        }
                    }

                    uint16_t vport = reply_port;
                    {
                        std::lock_guard<std::mutex> lock(send_mutex_);
                        client_video_addr_ = reply_video_addr;
                        client_uses_symmetric_udp_ = client_advertised_sym || (sender_port == reply_port);
                        active_client_raw_ip_ = sender_ip_str;
                        connected_client_id_ = client_id;
                        if (req.session_mode == SESSION_MODE_RDP_LOGON) {
                            connected_client_ip_ = std::string(sender_ip_str) + " (RDP User: " + req.username + ")";
                            expected_rdp_user_ = req.username;
                        } else {
                            connected_client_ip_ = sender_ip_str;
                            expected_rdp_user_.clear();
                        }
                    }
                    last_client_activity = std::chrono::steady_clock::now();
                    has_active_client_.store(true, std::memory_order_release);
                    if (tcp_res_bridge_) {
                        tcp_res_bridge_->SetAuthorizedClientIp(sender_ip_str);
                    }
                    HostStartupManager::SaveActiveClientSession(
                        sender_ip_str, vport, req_mons, req.session_mode,
                        (req.session_mode == SESSION_MODE_RDP_LOGON) ? req.username : "");
                    omni::common::RecordClientConnectionToHistory(
                        client_hostname, sender_ip_str, client_user, client_version, req_mons,
                        (req.session_mode == SESSION_MODE_RDP_LOGON)
                            ? (std::string("RDP User Logon (") + req.username + ")")
                            : "Direct Mirror");

                    strncpy_s(resp_ext.base.message, sizeof(resp_ext.base.message), auth_msg.c_str(), _TRUNCATE);
                    send_auth_reply_direct(resp_ext);

                    if (req.session_mode == SESSION_MODE_RDP_LOGON) {
                        std::printf("[Auth] %s\n", auth_msg.c_str());
                        OMNI_LOG_NET(LOG_LEVEL_INFO, "Authentication succeeded for %s: %s (requested_monitors=%u)",
                                      req.username, auth_msg.c_str(), req_mons);

                        int64_t auth_now_us = QpcClock::NowMicroseconds();
                        ParsecVddManager::Instance().ClearClientResolutionRequests();
                        is_rdp_session_active_.store(true, std::memory_order_release);
                        rdp_session_started_us_.store(auth_now_us, std::memory_order_release);
                        last_winlogon_remote_input_us_.store(auth_now_us, std::memory_order_release);
                        HostSessionManager::SetLocalLockScreenCurtain(false, req.username);
                        ParsecVddManager::Instance().SetPrivacyInputBlocked(!IsLoopbackClientIp(sender_ip_str));

                        bool can_winlogon = HostStartupManager::CanAccessWinlogonDesktop();
                        bool is_default_desk = IsInputDesktopDefault();
                        DWORD cur_sid = HostStartupManager::GetCurrentSessionId();
                        bool session_locked = HostStartupManager::IsSessionLocked(cur_sid) || IsInputDesktopWinlogon();
                        bool need_rdp_handover = (sess_conflict.is_rdp_session && sess_conflict.target_session_id != 0xFFFFFFFF);
                        bool need_user_switch_lock = (takeover_approved && !sess_conflict.same_user_rdp_active);
                        bool need_unlock_arm = ((session_locked || need_user_switch_lock) && cred_unlock_srv_);

                        if (need_unlock_arm) {
                            cred_unlock_srv_->ArmUnlock(req.username, req.domain, req.password);
                            last_auto_unlock_armed_us_.store(auth_now_us, std::memory_order_release);
                            OMNI_LOG_ACT("CredProvAutoUnlockArmed: user='%s' session=%lu winlogon=%d user_switch=%d",
                                          req.username, static_cast<unsigned long>(cur_sid),
                                          IsInputDesktopWinlogon() ? 1 : 0, need_user_switch_lock ? 1 : 0);
                        }

                        if (need_rdp_handover || takeover_approved) {
                            DWORD target_sid = sess_conflict.target_session_id;
                            bool was_rdp = sess_conflict.is_rdp_session;
                            bool do_lock_switch = need_user_switch_lock;
                            auto mode_cb = session_mode_cb_;
                            auto idr_cb = force_idr_cb_;
                            std::thread([this, target_sid, was_rdp, do_lock_switch, req_mons, mode_cb, idr_cb]() {
                                if (was_rdp && target_sid != 0xFFFFFFFF) {
                                    // Snapshot open apps & taskbar heights BEFORE tscon disconnects the RDP monitors
                                    ParsecVddManager::Instance().CapturePreHandoverSnapshot();
                                    bool ok_tscon = HostStartupManager::HandoverRdpSessionToConsole(target_sid);
                                    OMNI_LOG_ACT("RdpSessionHandoverToConsole: sid=%lu ok=%d lock_switch=%d",
                                                  static_cast<unsigned long>(target_sid), ok_tscon ? 1 : 0, do_lock_switch ? 1 : 0);
                                    Sleep(650);
                                    if (peripheral_mgr_) {
                                        peripheral_mgr_->OnSessionTopologyOrAudioReset();
                                    }
                                }
                                if (do_lock_switch) {
                                    HostStartupManager::LockConsoleWorkStation(target_sid);
                                    Sleep(220);
                                    HMODULE hSas = LoadLibraryA("sas.dll");
                                    if (hSas) {
                                        using PfnSendSAS = VOID(WINAPI*)(BOOL);
                                        auto pSendSAS = reinterpret_cast<PfnSendSAS>(GetProcAddress(hSas, "SendSAS"));
                                        if (pSendSAS) pSendSAS(FALSE);
                                        FreeLibrary(hSas);
                                    }
                                    Sleep(220);
                                }
                                if (!running_.load(std::memory_order_acquire)) return;
                                if (mode_cb) {
                                    mode_cb(true, req_mons, false);
                                }
                                BroadcastTopology();
                                CheckAndSendCursorUpdate(true);
                                if (idr_cb) idr_cb();
                            }).detach();
                        } else {
                            if (session_locked && cred_unlock_srv_) {
                                std::thread([]() {
                                    HMODULE hSas = LoadLibraryA("sas.dll");
                                    if (hSas) {
                                        using PfnSendSAS = VOID(WINAPI*)(BOOL);
                                        auto pSendSAS = reinterpret_cast<PfnSendSAS>(GetProcAddress(hSas, "SendSAS"));
                                        if (pSendSAS) pSendSAS(FALSE);
                                        FreeLibrary(hSas);
                                    }
                                    Sleep(220);
                                    if (IsInputDesktopWinlogon()) {
                                        SwitchThreadToInputDesktop();
                                        INPUT space[2] = {};
                                        space[0].type = INPUT_KEYBOARD;
                                        space[0].ki.wVk = VK_SPACE;
                                        space[0].ki.dwExtraInfo = OMNI_INJECTED_INPUT_TAG;
                                        space[1] = space[0];
                                        space[1].ki.dwFlags = KEYEVENTF_KEYUP;
                                        SendInput(2, space, sizeof(INPUT));
                                    }
                                }).detach();
                            }
                            auto lock_policy = ParsecVddManager::ComputeRdpConnectPolicy(can_winlogon, is_default_desk);
                            if (lock_policy.enable_privacy_curtain) {
                                ParsecVddManager::Instance().ArmPreUnlockPrivacyCurtain();
                            }
                            // If CredProv auto-unlock was just armed in Winlogon, defer both MttVDD restart
                            // and Winlogon video TX for ~2.2s so the unlocked desktop host starts cleanly once
                            // without double-restarting MttVDD or sending conflicting frame_id=0..3 packets.
                            bool defer_winlogon_capture = (session_locked && need_unlock_arm &&
                                                           !is_default_desk && !need_rdp_handover);
                            if (defer_winlogon_capture) {
                                deferred_winlogon_mons_.store(req_mons, std::memory_order_release);
                                deferred_winlogon_allow_vonly_.store(lock_policy.allow_virtual_only_now, std::memory_order_release);
                                deferred_winlogon_lock_after_.store(lock_policy.should_lock_workstation, std::memory_order_release);
                                deferred_winlogon_arm_us_.store(QpcClock::NowMicroseconds(), std::memory_order_release);
                                deferred_winlogon_pending_.store(true, std::memory_order_release);
                                OMNI_LOG_ACT("HostSessionConnectDisplayIsolation: user='%s' deferred_winlogon_capture=1 (waiting up to 2.2s for unlocked desktop handoff) can_winlogon=%d",
                                              req.username, can_winlogon ? 1 : 0);
                            } else {
                                deferred_winlogon_pending_.store(false, std::memory_order_release);
                                if (session_mode_cb_) {
                                    session_mode_cb_(lock_policy.allow_virtual_only_now,
                                                     req_mons,
                                                     lock_policy.should_lock_workstation);
                                }
                                OMNI_LOG_ACT("HostSessionConnectDisplayIsolation: user='%s' allow_vonly=%d lock_on_connect=%d can_winlogon=%d default_desk=%d",
                                              req.username,
                                              lock_policy.allow_virtual_only_now ? 1 : 0,
                                              lock_policy.should_lock_workstation ? 1 : 0,
                                              can_winlogon ? 1 : 0,
                                              is_default_desk ? 1 : 0);

                                BroadcastTopology();
                                CheckAndSendCursorUpdate(true);
                                if (force_idr_cb_) force_idr_cb_();
                            }
                        }
                    } else {
                        bool was_rdp = is_rdp_session_active_.exchange(false);
                        rdp_session_started_us_.store(0, std::memory_order_release);
                        HostSessionManager::SetLocalLockScreenCurtain(false, "");
                        ParsecVddManager::Instance().SetPrivacyInputBlocked(false);
                        if (was_rdp && session_mode_cb_) {
                            session_mode_cb_(false, req_mons, false);
                        }
                        BroadcastTopology();
                        CheckAndSendCursorUpdate(true);
                        OMNI_LOG_NET(LOG_LEVEL_INFO, "Mirror session connected from %s (Monitors: %u)", sender_ip_str, resp_ext.base.active_monitors);
                        if (force_idr_cb_) force_idr_cb_();
                    }
                }
                continue;
            }

            // Gate all non-auth packets: must come from the currently authenticated session peer
            if (!is_loopback_test_pkt) {
                bool authorized_peer = has_active_client_.load(std::memory_order_acquire);
                if (authorized_peer) {
                    std::lock_guard<std::mutex> lock(send_mutex_);
                    authorized_peer = !active_client_raw_ip_.empty() &&
                                      (_stricmp(active_client_raw_ip_.c_str(), sender_ip_str) == 0);
                }
                if (!authorized_peer) {
                    continue;
                }
            }
            last_client_activity = std::chrono::steady_clock::now();

            // Dispatch Client HDR & HEVC Main10 Capability Advertisement
            if (msg_type == INPUT_MSG_HDR_CAPS) {
                if (recvd >= static_cast<int>(sizeof(HdrCapsPacket))) {
                    const auto& hc = *reinterpret_cast<const HdrCapsPacket*>(buf);
                    OMNI_LOG_ACT("ClientHdrCaps: hevc=%u hdr10_disp=%u hdr_req=%u max_nits=%u",
                                  hc.hevc_decode_supported, hc.hdr10_display_enabled,
                                  hc.hdr_requested, hc.max_luminance_nits);
                    if (hdr_caps_cb_) {
                        hdr_caps_cb_(hc.hevc_decode_supported != 0,
                                     hc.hdr10_display_enabled != 0,
                                     hc.hdr_requested != 0);
                    }
                }
                continue;
            }

            // Dispatch Dynamic Host Native Resolution Matching Request asynchronously off InputReceiveLoop
            if (msg_type == INPUT_MSG_SET_RESOLUTION) {
                if (recvd >= static_cast<int>(sizeof(ResolutionChangePacket))) {
                    const ResolutionChangePacket res_pkt = *reinterpret_cast<const ResolutionChangePacket*>(buf);
                    ParsecVddManager::Instance().RecordClientResolutionRequest(
                        res_pkt.stream_id, res_pkt.width, res_pkt.height);
                    if (ParsecVddManager::Instance().ShouldDeferResolutionApply(
                            is_rdp_session_active_.load(std::memory_order_acquire))) {
                        OMNI_LOG_ACT("ClientResolutionRequest: stream=%u requested=%ux%u (deferred until virtual display setup finishes)",
                                      res_pkt.stream_id, res_pkt.width, res_pkt.height);
                        continue;
                    }
                    OMNI_LOG_ACT("ClientResolutionRequest: stream=%u requested=%ux%u",
                                  res_pkt.stream_id, res_pkt.width, res_pkt.height);
                    auto alive = alive_token_;
                    auto idr_cb = force_idr_cb_;
                    std::thread([alive, idr_cb, res_pkt]() {
                        if (!alive || !alive->load(std::memory_order_acquire)) return;
                        if (!ParsecVddManager::Instance().SetDisplayResolution(res_pkt.stream_id, res_pkt.width, res_pkt.height)) {
                            HostSessionManager::TryMatchClientResolution(res_pkt.width, res_pkt.height, res_pkt.stream_id);
                        }
                        if (alive->load(std::memory_order_acquire) && idr_cb) idr_cb();
                    }).detach();
                }
                continue;
            }

            // High-precision clock calibration ping response
            if (msg_type == INPUT_MSG_PING && recvd >= static_cast<int>(sizeof(PingPacket))) {
                PingPacket pong = *reinterpret_cast<const PingPacket*>(buf);
                pong.msg_type = INPUT_MSG_PONG;
                pong.host_time_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());
                SendPong(pong);
                continue;
            }

            // Dispatch Clean Client Disconnect (Restore physical displays & Lock Workstation natively if RDP session)
            if (msg_type == INPUT_MSG_CLIENT_DISCONNECT) {
                if (!has_active_client_.load(std::memory_order_acquire)) {
                    continue; // Ignore duplicate UDP disconnect retries
                }
                OMNI_LOG_NET(LOG_LEVEL_INFO, "Client disconnected cleanly; pausing stream & restoring host state");
                OMNI_LOG_ACT("ClientDisconnected: clean_disconnect=1");
                has_active_client_.store(false, std::memory_order_release);
                deferred_winlogon_pending_.store(false, std::memory_order_release);
                last_paired_invite_id_.clear();
                last_paired_client_id_.clear();
                last_paired_trust_token_.clear();
                HostSessionManager::SetLocalLockScreenCurtain(false, "");
                {
                    std::lock_guard<std::mutex> lock(send_mutex_);
                    connected_client_ip_.clear();
                    active_client_raw_ip_.clear();
                    connected_client_id_.clear();
                    expected_rdp_user_.clear();
                    client_uses_symmetric_udp_ = false;
                }
                HostStartupManager::ClearActiveClientSession();
                ParsecVddManager::Instance().SetPrivacyInputBlocked(false);
                ParsecVddManager::Instance().ClearClientResolutionRequests();
                if (peripheral_mgr_) {
                    peripheral_mgr_->ClearWebcamStream();
                    peripheral_mgr_->SetMicrophoneEnabled(false);
                }
                if (cred_unlock_srv_) {
                    cred_unlock_srv_->ClearArmedCredential();
                }
                if (tcp_res_bridge_) {
                    tcp_res_bridge_->OnClientDisconnected();
                }
                if (is_rdp_session_active_.exchange(false)) {
                    rdp_session_started_us_.store(0, std::memory_order_release);
                    if (session_ended_cb_) {
                        session_ended_cb_(true, true);
                    } else {
                        HostStartupManager::LockConsoleWorkStation();
                        ParsecVddManager::Instance().RestorePhysicalDisplays(true);
                    }
                    std::printf("[Host] Remote user disconnected; Windows workstation locked & physical display restored.\n");
                } else {
                    std::printf("[Host] Client disconnected cleanly.\n");
                }
                continue;
            }

            // Dispatch Phase 6 Peripheral Packets
            if (msg_type == INPUT_MSG_GAMEPAD_XUSB) {
                if (recvd >= static_cast<int>(sizeof(GamepadStatePacket)) && peripheral_mgr_) {
                    peripheral_mgr_->OnGamepadPacket(*reinterpret_cast<const GamepadStatePacket*>(buf));
                }
                continue;
            }
            if (msg_type == INPUT_MSG_MIC_PCM) {
                if (recvd >= static_cast<int>(sizeof(MicrophoneAudioPacket)) && peripheral_mgr_) {
                    peripheral_mgr_->OnMicrophonePacket(*reinterpret_cast<const MicrophoneAudioPacket*>(buf));
                }
                continue;
            }
            if (msg_type == INPUT_MSG_WEBCAM_FRAGMENT) {
                if (recvd >= static_cast<int>(sizeof(WebcamFragmentHeader)) && peripheral_mgr_) {
                    const auto* hdr = reinterpret_cast<const WebcamFragmentHeader*>(buf);
                    const uint8_t* payload = buf + sizeof(WebcamFragmentHeader);
                    size_t payload_len = static_cast<size_t>(recvd) - sizeof(WebcamFragmentHeader);
                    peripheral_mgr_->OnWebcamFragment(*hdr, payload, payload_len);
                }
                continue;
            }
            if (msg_type == INPUT_MSG_WEBCAM_ENABLE) {
                if (recvd >= static_cast<int>(sizeof(WebcamEnablePacket)) && peripheral_mgr_) {
                    bool en = reinterpret_cast<const WebcamEnablePacket*>(buf)->enabled != 0;
                    auto alive = alive_token_;
                    auto* pm = peripheral_mgr_;
                    std::thread([alive, pm, en]() {
                        if (!alive || !alive->load(std::memory_order_acquire)) return;
                        pm->SetVirtualCameraEnabled(en);
                    }).detach();
                }
                continue;
            }
            if (msg_type == INPUT_MSG_MIC_ENABLE) {
                if (recvd >= static_cast<int>(sizeof(MicEnablePacket)) && peripheral_mgr_) {
                    bool en = reinterpret_cast<const MicEnablePacket*>(buf)->enabled != 0;
                    auto alive = alive_token_;
                    auto* pm = peripheral_mgr_;
                    std::thread([alive, pm, en]() {
                        if (!alive || !alive->load(std::memory_order_acquire)) return;
                        pm->SetMicrophoneEnabled(en);
                    }).detach();
                }
                continue;
            }
            if (msg_type == INPUT_MSG_USBIP_ATTACH) {
                if (recvd >= static_cast<int>(sizeof(UsbIpControlPacket)) && peripheral_mgr_) {
                    char ip_str[INET_ADDRSTRLEN] = "127.0.0.1";
                    inet_ntop(AF_INET, &sender_addr.sin_addr, ip_str, sizeof(ip_str));
                    peripheral_mgr_->OnUsbIpControl(ip_str, *reinterpret_cast<const UsbIpControlPacket*>(buf));
                }
                continue;
            }
            if (msg_type == INPUT_MSG_CLIPBOARD) {
                std::string clip_payload;
                uint8_t clip_fmt = omni::CLIPBOARD_FORMAT_TEXT;
                if (clipboard_reassembler_.AcceptFragment(buf, static_cast<size_t>(recvd), clip_payload, &clip_fmt)) {
                    if (IsInputDesktopDefault()) {
                        SwitchThreadToInputDesktop();
                        int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
                        bool applied = false;
                        {
                            std::lock_guard<std::mutex> clk(clipboard_sync_mutex_);
                            applied = clipboard_sync_.ApplyRemotePayload(clip_payload, clip_fmt, now_ms);
                        }
                        if (applied) {
                            OMNI_LOG_ACT("ClipboardAppliedHostFromClient: fmt=%u bytes=%zu",
                                          static_cast<unsigned>(clip_fmt), clip_payload.size());
                        } else {
                            OMNI_LOG_WARN("[Clipboard] Failed to apply clipboard payload on Host (fmt=%u bytes=%zu err=%lu)",
                                           static_cast<unsigned>(clip_fmt), clip_payload.size(), GetLastError());
                        }
                    }
                }
                continue;
            }

            // Standard Mouse / Keyboard / Control Packets
            if (recvd < static_cast<int>(sizeof(ClientInputPacket))) continue;
            const auto& pkt = *reinterpret_cast<const ClientInputPacket*>(buf);

            if (pkt.msg_type == INPUT_MSG_CLIENT_HELLO || pkt.msg_type == INPUT_MSG_REQUEST_IDR) {
                // Only update monitor count when explicitly carried (CLIENT_HELLO or non-zero stream_id),
                // so a decoder Force-IDR request (stream_id=0) never shrinks a multi-monitor session down to 1!
                uint8_t req_monitors = (pkt.msg_type == INPUT_MSG_CLIENT_HELLO || pkt.stream_id >= 1)
                    ? std::max<uint8_t>(1, pkt.stream_id)
                    : 0;
                bool was_new_client = false;
                char ip_buf[INET_ADDRSTRLEN] = "127.0.0.1";
                inet_ntop(AF_INET, &sender_addr.sin_addr, ip_buf, sizeof(ip_buf));
                uint16_t vport = ntohs(default_video_port_);
                {
                    std::lock_guard<std::mutex> lock(send_mutex_);
                    was_new_client = connected_client_ip_.empty();
                    client_video_addr_.sin_addr = sender_addr.sin_addr;
                    if (connected_client_ip_.empty()) {
                        connected_client_ip_ = ip_buf;
                    }

                    uint16_t declared_vport = (pkt.virtual_x > 0 && pkt.virtual_x < 65536)
                        ? static_cast<uint16_t>(pkt.virtual_x) : 0;
                    bool hello_sym = (pkt.msg_type == INPUT_MSG_CLIENT_HELLO) &&
                                     ((pkt.button_or_state & AUTH_TRANSPORT_SYMMETRIC_UDP) != 0);
                    if (hello_sym) {
                        client_uses_symmetric_udp_ = true;
                    }
                    vport = omni::common::ResolveHostReplyUdpPort(
                        ntohs(sender_addr.sin_port), declared_vport, ntohs(default_video_port_),
                        client_uses_symmetric_udp_);
                    client_video_addr_.sin_port = htons(vport);
                }
                // Arm active streaming, topology, cursor & IDR immediately (<1ms) so Monitor 0 starts rendering without waiting for VDD hot-plug!
                has_active_client_.store(true, std::memory_order_release);
                if (tcp_res_bridge_) {
                    tcp_res_bridge_->SetAuthorizedClientIp(ip_buf);
                }
                if (req_monitors >= 1) {
                    HostStartupManager::SaveActiveClientSession(
                        ip_buf,
                        vport,
                        req_monitors,
                        is_rdp_session_active_.load(std::memory_order_acquire) ? SESSION_MODE_RDP_LOGON : 0xFF);
                }
                BroadcastTopology();
                CheckAndSendCursorUpdate(true);
                if (pkt.msg_type == INPUT_MSG_REQUEST_IDR) {
                    auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count();
                    int64_t prev_ms = last_idr_trigger_ms_.load(std::memory_order_relaxed);
                    if ((now_ms - prev_ms >= 300) && last_idr_trigger_ms_.compare_exchange_strong(prev_ms, now_ms)) {
                        if (force_idr_cb_) force_idr_cb_();
                    }
                } else if (was_new_client || packets_sent_.load(std::memory_order_relaxed) < 5) {
                    if (force_idr_cb_) force_idr_cb_();
                }

                // Trigger non-blocking monitor provisioning (e.g., Monitors 1..N) after Monitor 0 IDR is armed
                if (req_monitors >= 1 && monitors_req_cb_) {
                    monitors_req_cb_(req_monitors);
                }
                continue;
            }

            // If an already-connected Client (in loopback test mode) sends mouse/keyboard input right after a session switch,
            // immediately adopt its IP address so video frames flow without waiting for the next keepalive!
            if (is_loopback_test_pkt) {
                std::lock_guard<std::mutex> lock(send_mutex_);
                if (connected_client_ip_.empty()) {
                    client_video_addr_.sin_addr = sender_addr.sin_addr;
                    connected_client_ip_ = sender_ip_str;
                    active_client_raw_ip_ = sender_ip_str;
                    has_active_client_.store(true, std::memory_order_release);
                }
            }

            if (pkt.msg_type == INPUT_MSG_MOUSE_BUTTON) {
                bool down = (pkt.button_or_state & 0x80) != 0;
                uint8_t btn = pkt.button_or_state & 0x7F;
                if (btn >= 1 && btn <= 5) {
                    uint8_t bit = static_cast<uint8_t>(1u << (btn - 1));
                    if (down) mouse_buttons_held_mask |= bit;
                    else mouse_buttons_held_mask &= static_cast<uint8_t>(~bit);
                }
            }
            if (pkt.msg_type == INPUT_MSG_MOUSE_MOVE ||
                pkt.msg_type == INPUT_MSG_MOUSE_BUTTON ||
                pkt.msg_type == INPUT_MSG_MOUSE_WHEEL ||
                pkt.msg_type == INPUT_MSG_KEY) {
                int64_t in_now_us = QpcClock::NowMicroseconds();
                last_remote_any_input_us_.store(in_now_us, std::memory_order_release);
                if (!IsInputDesktopDefault()) {
                    last_winlogon_remote_input_us_.store(in_now_us, std::memory_order_release);
                }
                // Wake all active streams ONLY on discrete input (button press/release, wheel, key) or relative
                // gaming mode; pointer/drag motion wakes only the targeted stream (plus prior stream on cross-monitor
                // boundary crossing) so static monitors never steal single-NVENC budget during drags.
                uint8_t act_sid = (pkt.stream_id < 4) ? pkt.stream_id : 0;
                bool wake_all = (pkt.msg_type != INPUT_MSG_MOUSE_MOVE) ||
                                (pkt.is_relative != 0);
                if (wake_all) {
                    for (uint32_t s = 0; s < 4; ++s) {
                        stream_input_activity_us_[s].store(in_now_us, std::memory_order_relaxed);
                    }
                } else {
                    stream_input_activity_us_[act_sid].store(in_now_us, std::memory_order_relaxed);
                    if (last_hover_stream < 4 && last_hover_stream != act_sid) {
                        stream_input_activity_us_[last_hover_stream].store(in_now_us, std::memory_order_relaxed);
                    }
                }
                if (pkt.msg_type == INPUT_MSG_MOUSE_MOVE) {
                    last_hover_stream = act_sid;
                }
            }

            // Coalesce consecutive mouse move packets queued in the UDP socket buffer
            // so rapid mouse sweeps jump straight to the latest cursor position with zero backlog lag!
            if (pkt.msg_type == INPUT_MSG_MOUSE_MOVE) {
                if (pkt.is_relative) {
                    pending_rel_dx += pkt.rel_dx;
                    pending_rel_dy += pkt.rel_dy;
                    has_pending_rel_move = true;
                } else {
                    pending_abs_pkt = pkt;
                    ResolveNormalizedMouseCoords(pending_abs_pkt);
                    has_pending_abs_move = true;
                }
                u_long queued_bytes = 0;
                if (ioctlsocket(input_sock_, FIONREAD, &queued_bytes) == 0 &&
                    queued_bytes >= sizeof(ClientInputPacket)) {
                    continue;
                }
                flush_pending_moves();
                continue;
            }

            flush_pending_moves();
            ClientInputPacket resolved_pkt = pkt;
            if (resolved_pkt.msg_type == INPUT_MSG_MOUSE_BUTTON) {
                ResolveNormalizedMouseCoords(resolved_pkt);
            }
            InjectHostInput(resolved_pkt);
            if (pkt.msg_type == INPUT_MSG_MOUSE_BUTTON) {
                CheckAndSendCursorUpdate();
            }
        }
    }

    void ResolveNormalizedMouseCoords(ClientInputPacket& pkt) {
        if (pkt.is_relative || pkt.scan_code != 0x534E4D32u) return;
        MonitorDescriptor target_mon = {};
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(send_mutex_);
            if (has_topology_) {
                for (uint8_t i = 0; i < topology_.num_monitors && i < 4; ++i) {
                    if (topology_.monitors[i].stream_id == pkt.stream_id) {
                        target_mon = topology_.monitors[i];
                        found = (target_mon.width > 0 && target_mon.height > 0);
                        break;
                    }
                }
            }
        }
        if (found) {
            double nx = static_cast<double>((pkt.vk_code >> 16) & 0xFFFFu) / 65535.0;
            double ny = static_cast<double>(pkt.vk_code & 0xFFFFu) / 65535.0;
            pkt.virtual_x = target_mon.desktop_left +
                            static_cast<int32_t>(std::lround(nx * static_cast<double>(std::max<int32_t>(0, target_mon.width - 1))));
            pkt.virtual_y = target_mon.desktop_top +
                            static_cast<int32_t>(std::lround(ny * static_cast<double>(std::max<int32_t>(0, target_mon.height - 1))));
        }
    }

    static void InjectHostInput(const ClientInputPacket& pkt) {
        // Attach promptly to the active input desktop (Winlogon <-> Default <-> UAC)
        static thread_local uint64_t last_input_desktop_switch_us = 0;
        uint64_t now_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());
        bool is_discrete_event = (pkt.msg_type == INPUT_MSG_MOUSE_BUTTON || pkt.msg_type == INPUT_MSG_KEY);
        if ((now_us - last_input_desktop_switch_us >= 150'000) ||
            (is_discrete_event && (now_us - last_input_desktop_switch_us >= 40'000))) {
            SwitchThreadToInputDesktop();
            last_input_desktop_switch_us = now_us;
        }

        static thread_local uint64_t input_count = 0;
        static thread_local uint64_t last_input_err_us = 0;
        input_count++;
        if (input_count <= 5 || input_count % 300 == 0) {
            OMNI_LOG_INPUT(LOG_LEVEL_INFO, "Input #%llu: type=%u stream=%u pos=(%d,%d) vscreen=(%d,%d %dx%d) vk=%u btn=0x%02X",
                            static_cast<unsigned long long>(input_count), pkt.msg_type, pkt.stream_id,
                            pkt.virtual_x, pkt.virtual_y,
                            GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
                            GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN),
                            pkt.vk_code, pkt.button_or_state);
        }

        auto send_input_with_retry = [&](INPUT& in) -> UINT {
            if (in.type == INPUT_MOUSE) {
                in.mi.dwExtraInfo = OMNI_INJECTED_INPUT_TAG;
            } else if (in.type == INPUT_KEYBOARD) {
                in.ki.dwExtraInfo = OMNI_INJECTED_INPUT_TAG;
            }
            UINT s = SendInput(1, &in, sizeof(INPUT));
            if (s == 0) {
                SwitchThreadToInputDesktop();
                last_input_desktop_switch_us = now_us;
                s = SendInput(1, &in, sizeof(INPUT));
                if (s == 0 && (now_us - last_input_err_us >= 2'000'000)) {
                    last_input_err_us = now_us;
                    char desk_name[64] = {};
                    GetDesktopName(GetThreadDesktop(GetCurrentThreadId()), desk_name, sizeof(desk_name));
                    OMNI_LOG_INPUT(LOG_LEVEL_WARN, "SendInput(type=%lu) failed err=%lu on desktop '%s'",
                                    in.type, GetLastError(), desk_name);
                }
            }
            return s;
        };

        INPUT input = {};

        auto make_abs_move_input = [](int32_t vx, int32_t vy) -> INPUT {
            int vx_left  = GetSystemMetrics(SM_XVIRTUALSCREEN);
            int vy_top   = GetSystemMetrics(SM_YVIRTUALSCREEN);
            int v_width  = std::max(1, GetSystemMetrics(SM_CXVIRTUALSCREEN));
            int v_height = std::max(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));
            double nx = (static_cast<double>(vx - vx_left) + 0.5) * (65536.0 / static_cast<double>(v_width));
            double ny = (static_cast<double>(vy - vy_top) + 0.5) * (65536.0 / static_cast<double>(v_height));

            INPUT mi = {};
            mi.type = INPUT_MOUSE;
            mi.mi.dx = std::clamp(static_cast<LONG>(nx), 0L, 65535L);
            mi.mi.dy = std::clamp(static_cast<LONG>(ny), 0L, 65535L);
            mi.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
            mi.mi.dwExtraInfo = OMNI_INJECTED_INPUT_TAG;
            return mi;
        };

        auto move_cursor_abs = [&](int32_t vx, int32_t vy) {
            INPUT mi = make_abs_move_input(vx, vy);
            if (send_input_with_retry(mi) == 0) {
                if (now_us - last_input_err_us >= 5'000'000) {
                    last_input_err_us = now_us;
                    OMNI_LOG_INPUT(LOG_LEVEL_WARN, "SendInput abs (%d,%d -> %ld,%ld) failed (err=%lu); trying SetCursorPos",
                                    vx, vy, mi.mi.dx, mi.mi.dy, GetLastError());
                }
                SetCursorPos(vx, vy);
            }
        };

        switch (pkt.msg_type) {
            case INPUT_MSG_MOUSE_MOVE: {
                if (pkt.is_relative) {
                    input.type = INPUT_MOUSE;
                    input.mi.dx = pkt.rel_dx;
                    input.mi.dy = pkt.rel_dy;
                    input.mi.dwFlags = MOUSEEVENTF_MOVE;
                    send_input_with_retry(input);
                } else {
                    move_cursor_abs(pkt.virtual_x, pkt.virtual_y);
                }
                break;
            }
            case INPUT_MSG_MOUSE_BUTTON: {
                input.type = INPUT_MOUSE;
                bool down = (pkt.button_or_state & 0x80) != 0;
                uint8_t btn = pkt.button_or_state & 0x7F;
                if (btn == 1) input.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
                else if (btn == 2) input.mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
                else if (btn == 3) input.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
                input.mi.dwExtraInfo = OMNI_INJECTED_INPUT_TAG;

                if (!pkt.is_relative && input.mi.dwFlags != 0) {
                    // Dispatch cursor reposition + button transition in one atomic SendInput batch
                    // so cross-display click-through never lands at stale cursor coordinates.
                    INPUT batch[2] = { make_abs_move_input(pkt.virtual_x, pkt.virtual_y), input };
                    UINT sent = SendInput(2, batch, sizeof(INPUT));
                    if (sent != 2) {
                        SwitchThreadToInputDesktop();
                        last_input_desktop_switch_us = now_us;
                        sent = SendInput(2, batch, sizeof(INPUT));
                        if (sent != 2) {
                            move_cursor_abs(pkt.virtual_x, pkt.virtual_y);
                            send_input_with_retry(input);
                        }
                    }
                } else {
                    if (!pkt.is_relative) {
                        move_cursor_abs(pkt.virtual_x, pkt.virtual_y);
                    }
                    if (input.mi.dwFlags != 0) {
                        send_input_with_retry(input);
                    }
                }
                break;
            }
            case INPUT_MSG_MOUSE_WHEEL: {
                input.type = INPUT_MOUSE;
                input.mi.dwFlags = MOUSEEVENTF_WHEEL;
                input.mi.mouseData = static_cast<DWORD>(pkt.wheel_delta);
                send_input_with_retry(input);
                break;
            }
            case INPUT_MSG_KEY: {
                input.type = INPUT_KEYBOARD;
                input.ki.wVk = static_cast<WORD>(pkt.vk_code);
                WORD raw_low = static_cast<WORD>(pkt.scan_code & 0xFFu);
                WORD vsc = (raw_low != 0) ? raw_low
                                          : static_cast<WORD>(MapVirtualKeyA(pkt.vk_code, MAPVK_VK_TO_VSC) & 0xFFu);
                input.ki.wScan = vsc;
                input.ki.dwFlags = (pkt.button_or_state == 0) ? KEYEVENTF_KEYUP : 0;
                if (omni::common::ShouldSetExtendedKeyFlag(pkt.vk_code, pkt.scan_code)) {
                    input.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
                }
                send_input_with_retry(input);
                break;
            }
            default:
                break;
        }
    }

    void ClipboardPollLoop() {
        bool was_client_active_for_clip = false;
        int64_t last_desktop_check_ms = 0;
        bool cached_default_desktop = false;
        while (running_.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            if (!running_.load(std::memory_order_relaxed)) break;
            if (!has_active_client_.load(std::memory_order_relaxed)) {
                was_client_active_for_clip = false;
                last_desktop_check_ms = 0;
                continue;
            }
            int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            // Throttle OpenInputDesktop / SetThreadDesktop transitions to every 2s instead of 16x/sec
            if (!was_client_active_for_clip || (now_ms - last_desktop_check_ms) >= 2000) {
                last_desktop_check_ms = now_ms;
                cached_default_desktop = IsInputDesktopDefault();
                if (cached_default_desktop) {
                    SwitchThreadToInputDesktop();
                }
            }
            if (!cached_default_desktop) continue;

            std::string local_clip;
            uint8_t local_fmt = omni::CLIPBOARD_FORMAT_TEXT;
            bool should_send = false;
            {
                std::lock_guard<std::mutex> clk(clipboard_sync_mutex_);
                if (!was_client_active_for_clip) {
                    was_client_active_for_clip = true;
                    clipboard_sync_.SeedSequence(GetClipboardSequenceNumber());
                } else {
                    should_send = clipboard_sync_.PollLocalPayload(local_clip, local_fmt, now_ms);
                }
            }
            if (should_send) {
                SendClipboardPayload(local_clip, local_fmt);
            }
        }
    }

    void DiscoveryBeaconLoop() {
        auto last_bcast = std::chrono::steady_clock::now();
        sockaddr_in bcast_addr = {};
        bcast_addr.sin_family = AF_INET;
        bcast_addr.sin_port = htons(DEFAULT_DISCOVERY_UDP_PORT);
        bcast_addr.sin_addr.s_addr = INADDR_BROADCAST;

        while (running_.load(std::memory_order_relaxed)) {
            if (disc_sock_ != INVALID_SOCKET) {
                HostDiscoveryBeacon incoming = {};
                sockaddr_in sender = {};
                int sender_len = sizeof(sender);
                int r = recvfrom(disc_sock_, reinterpret_cast<char*>(&incoming), sizeof(incoming),
                                 0, reinterpret_cast<sockaddr*>(&sender), &sender_len);
                if (r >= static_cast<int>(sizeof(HostDiscoveryBeacon)) &&
                    std::memcmp(incoming.magic, "OMDC", 4) == 0 && incoming.is_probe == 1) {
                    std::lock_guard<std::mutex> lock(send_mutex_);
                    if (has_beacon_) {
                        sendto(disc_sock_, reinterpret_cast<const char*>(&beacon_), sizeof(beacon_),
                               0, reinterpret_cast<const sockaddr*>(&sender), sender_len);
                    }
                }

                auto now = std::chrono::steady_clock::now();
                if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_bcast).count() >= 1000) {
                    std::lock_guard<std::mutex> lock(send_mutex_);
                    if (has_beacon_) {
                        sendto(disc_sock_, reinterpret_cast<const char*>(&beacon_), sizeof(beacon_),
                               0, reinterpret_cast<const sockaddr*>(&bcast_addr), sizeof(bcast_addr));
                    }
                    last_bcast = now;
                }
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
        }
    }

    SOCKET video_sock_ = INVALID_SOCKET;
    SOCKET input_sock_ = INVALID_SOCKET;
    SOCKET disc_sock_  = INVALID_SOCKET;
    sockaddr_in client_video_addr_{};
    bool client_uses_symmetric_udp_ = false;
    uint16_t default_video_port_ = 0;

    std::mutex send_mutex_;
    TopologyPacket topology_{};
    bool has_topology_ = false;
    HostDiscoveryBeacon beacon_{};
    bool has_beacon_ = false;
    std::string connected_client_ip_;
    std::string active_client_raw_ip_;
    std::string connected_client_id_;
    std::atomic<bool> has_active_client_{false};
    std::atomic<bool> loopback_test_mode_{false};
    std::string last_paired_invite_id_;
    std::string last_paired_client_id_;
    std::string last_paired_trust_token_;
    std::chrono::steady_clock::time_point last_paired_tp_{};

    struct QueuedVideoFrame {
        uint32_t stream_id = 0;
        uint64_t capture_qpc_us = 0;
        bool is_keyframe = false;
        uint8_t extra_flags = 0;
        std::vector<uint8_t> data;
    };

    void VideoTxLoop() {
        int consec_large_deferrals = 0;
        while (running_.load(std::memory_order_relaxed)) {
            QueuedVideoFrame qf;
            {
                std::unique_lock<std::mutex> qlk(video_tx_mutex_);
                video_tx_cv_.wait(qlk, [this]() {
                    return !running_.load(std::memory_order_relaxed) || !video_tx_queue_.empty();
                });
                if (!running_.load(std::memory_order_relaxed) && video_tx_queue_.empty()) break;
                if (video_tx_queue_.empty()) continue;

                // Prevent a large IDR keyframe on one monitor from head-of-line stalling small active
                // P-frames on another monitor, while strictly preserving per-stream FIFO order.
                size_t pick_idx = 0;
                if (video_tx_queue_.size() > 1 &&
                    video_tx_queue_.front().data.size() > 48 * 1024 &&
                    consec_large_deferrals < 2) {
                    uint32_t seen_mask = (1u << (video_tx_queue_.front().stream_id & 3u));
                    for (size_t i = 1; i < video_tx_queue_.size(); ++i) {
                        uint32_t sid_bit = (1u << (video_tx_queue_[i].stream_id & 3u));
                        if ((seen_mask & sid_bit) == 0) {
                            seen_mask |= sid_bit;
                            if (video_tx_queue_[i].data.size() <= 48 * 1024) {
                                pick_idx = i;
                                break;
                            }
                        }
                    }
                }
                if (pick_idx > 0) {
                    ++consec_large_deferrals;
                    qf = std::move(video_tx_queue_[pick_idx]);
                    video_tx_queue_.erase(video_tx_queue_.begin() + static_cast<std::ptrdiff_t>(pick_idx));
                } else {
                    consec_large_deferrals = 0;
                    qf = std::move(video_tx_queue_.front());
                    video_tx_queue_.pop_front();
                }
            }
            TransmitVideoFrame(qf.stream_id, qf.data.data(), qf.data.size(),
                               qf.capture_qpc_us, qf.is_keyframe, qf.extra_flags);
        }
    }

    void CursorPollLoop() {
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        while (running_.load(std::memory_order_relaxed)) {
            if (has_active_client_.load(std::memory_order_relaxed)) {
                CheckAndSendCursorUpdate();
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }
    }

    std::atomic<bool> running_{false};
    std::mutex video_tx_mutex_;
    std::condition_variable video_tx_cv_;
    std::deque<QueuedVideoFrame> video_tx_queue_;
    std::thread video_tx_thread_;
    std::thread cursor_thread_;
    std::thread input_thread_;
    std::thread clipboard_thread_;
    std::thread disc_thread_;
    std::function<void()> force_idr_cb_;
    std::atomic<int64_t> last_idr_trigger_ms_{0};
    std::atomic<uint16_t> stream_wire_seq_[4] = {};
    std::function<void(uint8_t)> monitors_req_cb_;
    std::function<void(bool, bool, bool)> hdr_caps_cb_;
    std::function<void(bool, uint8_t, bool)> session_mode_cb_;
    std::function<void(bool, bool)> session_ended_cb_;
    std::shared_ptr<std::atomic<bool>> alive_token_ = std::make_shared<std::atomic<bool>>(true);
    HostPeripheralManager* peripheral_mgr_ = nullptr;
    omni::common::HostCredUnlockServer* cred_unlock_srv_ = nullptr;
    omni::common::TcpResourceHostBridge* tcp_res_bridge_ = nullptr;

    std::atomic<bool> is_rdp_session_active_{false};
    std::atomic<int64_t> rdp_session_started_us_{0};
    std::atomic<int64_t> last_auto_unlock_armed_us_{0};
    std::atomic<bool> deferred_winlogon_pending_{false};
    std::atomic<int64_t> deferred_winlogon_arm_us_{0};
    std::atomic<uint8_t> deferred_winlogon_mons_{1};
    std::atomic<bool> deferred_winlogon_allow_vonly_{false};
    std::atomic<bool> deferred_winlogon_lock_after_{false};
    std::string expected_rdp_user_;
    HostAccessRequestCoordinator access_coordinator_;
    HostCursorTracker cursor_tracker_;
    RemoteCursorType last_cursor_type_ = CURSOR_TYPE_ARROW;
    bool last_cursor_visible_ = true;

    std::atomic<uint64_t> packets_sent_{0};
    std::atomic<uint64_t> fec_packets_sent_{0};
    std::atomic<uint64_t> bytes_sent_{0};
    std::atomic<uint64_t> tx_queue_drops_{0};
    std::atomic<int64_t> last_tx_drop_log_ms_{0};
    std::atomic<int64_t> stream_input_activity_us_[4] = {};
    std::atomic<int64_t> last_winlogon_remote_input_us_{0};
    std::atomic<int64_t> last_remote_any_input_us_{0};

    std::atomic<uint32_t> clipboard_tx_id_{1};
    omni::common::ClipboardReassembler clipboard_reassembler_;
    std::mutex clipboard_sync_mutex_;
    omni::common::ClipboardSyncState clipboard_sync_;
};

} // namespace omni::host
