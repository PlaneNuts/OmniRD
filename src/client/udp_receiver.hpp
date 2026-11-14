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
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "protocol.h"
#include "time_utils.h"

#pragma comment(lib, "ws2_32.lib")

namespace sonic::client {

using CompleteFrameCallback = std::function<void(
    uint8_t stream_id,
    const uint8_t* data,
    size_t size,
    uint16_t frame_id,
    uint64_t capture_qpc_us)>;

using TopologyUpdateCallback = std::function<void(const TopologyPacket&)>;
using RumbleUpdateCallback = std::function<void(const GamepadRumblePacket&)>;
using AuthResultCallback = std::function<void(const SessionAuthResponsePacket&)>;

// Per-Stream Reassembly State with XOR FEC Single-Fragment Recovery
struct StreamReassembler {
    uint16_t current_frame_id = 0;
    uint16_t total_fragments = 0;
    uint16_t received_count = 0;
    uint64_t capture_qpc_us = 0;
    bool has_fec = false;
    bool delivered = false;
    bool is_keyframe = false;
    bool awaiting_idr = false;
    uint64_t last_idr_req_us = 0;

    std::vector<bool> frag_present;
    std::vector<size_t> frag_sizes;
    std::vector<uint8_t> frame_buffer;
    uint8_t fec_parity[MAX_UDP_PAYLOAD_SIZE] = {};

    void Reset(uint16_t new_frame_id, uint16_t total_frags, uint64_t qpc_us, bool keyframe) {
        current_frame_id = new_frame_id;
        total_fragments = total_frags;
        received_count = 0;
        capture_qpc_us = qpc_us;
        has_fec = false;
        delivered = false;
        is_keyframe = keyframe;

        frag_present.assign(total_frags, false);
        frag_sizes.assign(total_frags, 0);
        size_t req_size = static_cast<size_t>(total_frags) * MAX_UDP_PAYLOAD_SIZE;
        if (frame_buffer.size() < req_size) {
            frame_buffer.resize(req_size);
        }
        std::memset(fec_parity, 0, sizeof(fec_parity));
    }
};

// ============================================================================
// Phase 3 & 4 (Client): Multiplexed UDP Receiver, FEC Reassembler & Input Sender
// ============================================================================
class ClientNetworkEngine {
public:
    ClientNetworkEngine() = default;
    ~ClientNetworkEngine() { Shutdown(); }

    void SetFrameCallback(CompleteFrameCallback cb) {
        frame_cb_ = std::move(cb);
    }

    void SetTopologyCallback(TopologyUpdateCallback cb) {
        topo_cb_ = std::move(cb);
    }

    void SetRumbleCallback(RumbleUpdateCallback cb) {
        rumble_cb_ = std::move(cb);
    }

    void SetAuthResultCallback(AuthResultCallback cb) {
        auth_cb_ = std::move(cb);
    }

    using CursorShapeCallback = std::function<void(const CursorShapePacket&)>;
    void SetCursorCallback(CursorShapeCallback cb) {
        cursor_cb_ = std::move(cb);
    }

    bool Initialize(const std::string& host_ip = "127.0.0.1",
                    uint16_t listen_video_port = DEFAULT_VIDEO_UDP_PORT,
                    uint16_t host_input_port = DEFAULT_INPUT_UDP_PORT) {
        WSADATA wsa_data;
        if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0) {
            return false;
        }

        listen_port_ = listen_video_port;

        // 1. Create UDP Video Receive Socket
        video_sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (video_sock_ == INVALID_SOCKET) return false;

        // Set 4MB socket receive buffer: ample for multi-monitor I-frame bursts without accumulating stale backlog
        int recv_buf_size = 4 * 1024 * 1024;
        setsockopt(video_sock_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&recv_buf_size), sizeof(recv_buf_size));

        DWORD recv_timeout_ms = 50;
        setsockopt(video_sock_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&recv_timeout_ms), sizeof(recv_timeout_ms));

        sockaddr_in bind_addr = {};
        bind_addr.sin_family = AF_INET;
        bind_addr.sin_addr.s_addr = INADDR_ANY;
        bind_addr.sin_port = htons(listen_video_port);

        if (bind(video_sock_, reinterpret_cast<const sockaddr*>(&bind_addr), sizeof(bind_addr)) == SOCKET_ERROR) {
            std::printf("[ClientNet] Failed to bind UDP video port %u (error %d)\n", listen_video_port, WSAGetLastError());
            return false;
        }

        // 2. Create UDP Input / Control Transmit Socket
        input_sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (input_sock_ == INVALID_SOCKET) return false;

        ZeroMemory(&host_input_addr_, sizeof(host_input_addr_));
        host_input_addr_.sin_family = AF_INET;
        host_input_addr_.sin_port = htons(host_input_port);
        inet_pton(AF_INET, host_ip.c_str(), &host_input_addr_.sin_addr);

        running_.store(true);
        recv_thread_ = std::thread([this]() {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
            ReceiveLoop();
        });

        // Send initial CLIENT_HELLO so the Host starts streaming to us and forces an IDR keyframe
        SendControlMessage(INPUT_MSG_CLIENT_HELLO);
        return true;
    }

    void SendInputPacket(const ClientInputPacket& pkt) {
        SendRawPeripheralPacket(&pkt, sizeof(pkt));
    }

    void SendRawPeripheralPacket(const void* data, size_t len) {
        if (input_sock_ == INVALID_SOCKET || !data || len == 0) return;
        sendto(input_sock_,
               reinterpret_cast<const char*>(data),
               static_cast<int>(len),
               0,
               reinterpret_cast<const sockaddr*>(&host_input_addr_),
               sizeof(host_input_addr_));
    }

    void SendControlMessage(InputMessageType msg_type, uint8_t requested_monitors = 1) {
        ClientInputPacket pkt = {};
        pkt.msg_type = msg_type;
        pkt.stream_id = requested_monitors;
        pkt.virtual_x = static_cast<int32_t>(listen_port_);
        pkt.client_time_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());
        SendInputPacket(pkt);
    }

    void SendAuthRequest(const SessionAuthRequestPacket& req) {
        SendRawPeripheralPacket(&req, sizeof(req));
    }

    void SendPing() {
        PingPacket ping = {};
        ping.msg_type = INPUT_MSG_PING;
        ping.client_time_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());
        SendRawPeripheralPacket(&ping, sizeof(ping));
    }

    int64_t GetClockOffsetUs() const {
        return clock_offset_us_.load(std::memory_order_relaxed);
    }

    bool HasClockOffset() const {
        return clock_offset_initialized_.load(std::memory_order_relaxed);
    }

    void SendResolutionRequest(uint8_t stream_id, uint32_t width, uint32_t height) {
        ResolutionChangePacket req = {};
        req.msg_type = INPUT_MSG_SET_RESOLUTION;
        req.stream_id = stream_id;
        req.width = width;
        req.height = height;
        SendRawPeripheralPacket(&req, sizeof(req));
    }

    void SendDisconnect() {
        SendControlMessage(INPUT_MSG_CLIENT_DISCONNECT);
    }

    void Shutdown() {
        if (!running_.exchange(false)) return;
        if (recv_thread_.joinable()) {
            recv_thread_.join();
        }
        if (video_sock_ != INVALID_SOCKET) {
            closesocket(video_sock_);
            video_sock_ = INVALID_SOCKET;
        }
        if (input_sock_ != INVALID_SOCKET) {
            closesocket(input_sock_);
            input_sock_ = INVALID_SOCKET;
        }
        WSACleanup();
    }

    uint64_t GetFecRecoveredCount() const { return fec_recovered_.load(); }
    uint64_t GetBytesReceived() const { return bytes_received_.load(std::memory_order_relaxed); }

private:
    void ReceiveLoop() {
        uint8_t buffer[2048];
        StreamReassembler streams[4];

        while (running_.load(std::memory_order_relaxed)) {
            int bytes = recvfrom(video_sock_, reinterpret_cast<char*>(buffer), sizeof(buffer), 0, nullptr, nullptr);
            if (bytes < static_cast<int>(sizeof(VideoPacketHeader))) {
                continue;
            }
            bytes_received_.fetch_add(static_cast<uint64_t>(bytes), std::memory_order_relaxed);

            const VideoPacketHeader* hdr = reinterpret_cast<const VideoPacketHeader*>(buffer);
            const uint8_t* payload = buffer + sizeof(VideoPacketHeader);
            size_t payload_len = static_cast<size_t>(bytes) - sizeof(VideoPacketHeader);

            // Handle Topology Broadcast Packet
            if (hdr->stream_id == STREAM_ID_TOPOLOGY) {
                if (payload_len >= sizeof(TopologyPacket) && topo_cb_) {
                    TopologyPacket topo = {};
                    std::memcpy(&topo, payload, sizeof(TopologyPacket));
                    topo_cb_(topo);
                }
                continue;
            }

            // Handle Host -> Client Auth Result Packet
            if (hdr->stream_id == STREAM_ID_AUTH_RESULT) {
                if (payload_len >= sizeof(SessionAuthResponsePacket) && auth_cb_) {
                    SessionAuthResponsePacket resp = {};
                    std::memcpy(&resp, payload, sizeof(SessionAuthResponsePacket));
                    auth_cb_(resp);
                }
                continue;
            }

            // Handle Host -> Client Gamepad Force-Feedback Rumble Packet
            if (hdr->stream_id == STREAM_ID_RUMBLE) {
                if (payload_len >= sizeof(GamepadRumblePacket) && rumble_cb_) {
                    GamepadRumblePacket rumble = {};
                    std::memcpy(&rumble, payload, sizeof(GamepadRumblePacket));
                    rumble_cb_(rumble);
                }
                continue;
            }

            // Handle Host -> Client Dynamic Cursor Shape Packet
            if (hdr->stream_id == STREAM_ID_CURSOR) {
                if (payload_len >= sizeof(CursorShapePacket) && cursor_cb_) {
                    CursorShapePacket cur = {};
                    std::memcpy(&cur, payload, sizeof(CursorShapePacket));
                    cursor_cb_(cur);
                }
                continue;
            }

            // Handle Host -> Client Latency Synchronization Pong Packet
            if (hdr->stream_id == STREAM_ID_PONG) {
                if (payload_len >= sizeof(PingPacket)) {
                    PingPacket pong = {};
                    std::memcpy(&pong, payload, sizeof(PingPacket));
                    int64_t client_now_us = QpcClock::NowMicroseconds();
                    int64_t rtt_us = client_now_us - static_cast<int64_t>(pong.client_time_us);
                    if (rtt_us >= 0 && rtt_us < 2'000'000) {
                        int64_t estimated_client_at_host = static_cast<int64_t>(pong.client_time_us) + (rtt_us / 2);
                        int64_t offset_us = static_cast<int64_t>(pong.host_time_us) - estimated_client_at_host;
                        if (clock_offset_initialized_.load(std::memory_order_relaxed)) {
                            int64_t prev = clock_offset_us_.load(std::memory_order_relaxed);
                            clock_offset_us_.store(static_cast<int64_t>(prev * 0.75 + offset_us * 0.25), std::memory_order_relaxed);
                        } else {
                            clock_offset_us_.store(offset_us, std::memory_order_relaxed);
                            clock_offset_initialized_.store(true, std::memory_order_relaxed);
                        }
                    }
                }
                continue;
            }

            if (hdr->stream_id >= 4 || hdr->total_fragments == 0 || hdr->total_fragments > 512) {
                continue;
            }

            StreamReassembler& s = streams[hdr->stream_id];
            bool pkt_is_keyframe = (hdr->flags & FLAG_KEYFRAME) != 0;

            if (s.total_fragments > 0 && static_cast<int16_t>(hdr->frame_id - s.current_frame_id) < 0) {
                continue; // Ignore stale out-of-order fragment from an earlier frame
            }

            if (s.total_fragments == 0 || s.current_frame_id != hdr->frame_id) {
                uint64_t now_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());
                if (s.total_fragments > 0 && !s.delivered) {
                    // Previous frame missed >1 UDP fragment; drop subsequent P-frames until a clean IDR arrives
                    s.awaiting_idr = true;
                    if (now_us - s.last_idr_req_us > 100'000) {
                        s.last_idr_req_us = now_us;
                        SendControlMessage(INPUT_MSG_REQUEST_IDR);
                    }
                }
                if (s.awaiting_idr && !pkt_is_keyframe) {
                    if (now_us - s.last_idr_req_us > 150'000) {
                        s.last_idr_req_us = now_us;
                        SendControlMessage(INPUT_MSG_REQUEST_IDR);
                    }
                    continue;
                }
                s.Reset(hdr->frame_id, hdr->total_fragments, hdr->capture_qpc_us, pkt_is_keyframe);
            }

            if (s.delivered) continue;
            if (s.awaiting_idr && !s.is_keyframe) continue;

            // Check if this is an XOR FEC Parity Packet
            if ((hdr->flags & FLAG_FEC_PARITY) || hdr->fragment_idx == hdr->total_fragments) {
                if (payload_len == MAX_UDP_PAYLOAD_SIZE) {
                    std::memcpy(s.fec_parity, payload, MAX_UDP_PAYLOAD_SIZE);
                    s.has_fec = true;
                }
            } else if (hdr->fragment_idx < s.total_fragments) {
                uint16_t idx = hdr->fragment_idx;
                if (!s.frag_present[idx]) {
                    s.frag_present[idx] = true;
                    s.frag_sizes[idx] = std::min<size_t>(payload_len, MAX_UDP_PAYLOAD_SIZE);
                    std::memcpy(s.frame_buffer.data() + static_cast<size_t>(idx) * MAX_UDP_PAYLOAD_SIZE,
                                payload, s.frag_sizes[idx]);
                    s.received_count++;
                }
            }

            // Deliver immediately if all data fragments arrived
            if (s.received_count == s.total_fragments) {
                DeliverFrame(hdr->stream_id, s);
            }
            // Or reconstruct immediately via XOR FEC if exactly 1 non-final fragment is missing and FEC arrived
            else if (s.has_fec && s.received_count + 1 == s.total_fragments && s.frag_present[s.total_fragments - 1]) {
                int missing_idx = -1;
                for (uint16_t i = 0; i < s.total_fragments; ++i) {
                    if (!s.frag_present[i]) {
                        missing_idx = static_cast<int>(i);
                        break;
                    }
                }
                if (missing_idx >= 0 && missing_idx < static_cast<int>(s.total_fragments) - 1) {
                    uint8_t* dst = s.frame_buffer.data() + static_cast<size_t>(missing_idx) * MAX_UDP_PAYLOAD_SIZE;
                    std::memcpy(dst, s.fec_parity, MAX_UDP_PAYLOAD_SIZE);

                    for (uint16_t i = 0; i < s.total_fragments; ++i) {
                        if (i == missing_idx) continue;
                        const uint8_t* src = s.frame_buffer.data() + static_cast<size_t>(i) * MAX_UDP_PAYLOAD_SIZE;
                        size_t len = s.frag_sizes[i];
                        for (size_t b = 0; b < len; ++b) {
                            dst[b] ^= src[b];
                        }
                    }

                    s.frag_present[missing_idx] = true;
                    s.frag_sizes[missing_idx] = MAX_UDP_PAYLOAD_SIZE;
                    s.received_count++;
                    fec_recovered_.fetch_add(1, std::memory_order_relaxed);
                    DeliverFrame(hdr->stream_id, s);
                }
            }
        }
    }

    void DeliverFrame(uint8_t stream_id, StreamReassembler& s) {
        s.delivered = true;
        if (s.is_keyframe) {
            s.awaiting_idr = false;
        }
        if (!frame_cb_ || s.total_fragments == 0) return;

        size_t total_bytes = static_cast<size_t>(s.total_fragments - 1) * MAX_UDP_PAYLOAD_SIZE +
                             s.frag_sizes[s.total_fragments - 1];
        frame_cb_(stream_id, s.frame_buffer.data(), total_bytes, s.current_frame_id, s.capture_qpc_us);
    }

    SOCKET video_sock_ = INVALID_SOCKET;
    SOCKET input_sock_ = INVALID_SOCKET;
    sockaddr_in host_input_addr_{};
    uint16_t listen_port_ = DEFAULT_VIDEO_UDP_PORT;

    std::atomic<bool> running_{false};
    std::thread recv_thread_;
    std::atomic<uint64_t> fec_recovered_{0};
    std::atomic<uint64_t> bytes_received_{0};

    std::atomic<int64_t> clock_offset_us_{0};
    std::atomic<bool> clock_offset_initialized_{false};

    CompleteFrameCallback frame_cb_;
    TopologyUpdateCallback topo_cb_;
    RumbleUpdateCallback rumble_cb_;
    AuthResultCallback auth_cb_;
    CursorShapeCallback cursor_cb_;
};

} // namespace sonic::client
