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

#include "clipboard_sync.hpp"
#include "logger.hpp"
#include "protocol.h"
#include "time_utils.h"

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

#pragma comment(lib, "ws2_32.lib")

namespace omni::client {

using CompleteFrameCallback = std::function<void(
    uint8_t stream_id,
    const uint8_t* data,
    size_t size,
    uint16_t frame_id,
    uint64_t capture_qpc_us,
    uint8_t codec_flags)>;

using TopologyUpdateCallback = std::function<void(const TopologyPacket&)>;
using RumbleUpdateCallback = std::function<void(const GamepadRumblePacket&)>;
using AuthResultCallback = std::function<void(const SessionAuthResponseExtendedPacket&)>;
using SessionNoticeCallback = std::function<void(const SessionNoticePacket&)>;
using HostAudioCallback = std::function<void(const HostAudioPacket&)>;
using ClipboardTextCallback = std::function<void(const std::string&, uint8_t)>;
using WebcamControlCallback = std::function<void(bool)>;

// Per-Stream Reassembly Slot + Striped XOR FEC (1 parity packet per <=16 data fragments)
struct FrameReassemblySlot {
    static constexpr uint16_t kFecGroupSize = 16;
    static constexpr uint16_t kMaxFragments = 2048; // ~2.78 MB per frame

    bool active = false;
    bool delivered = false;
    bool is_keyframe = false;
    uint8_t codec_flags = 0;
    uint16_t frame_id = 0;
    uint16_t total_fragments = 0;
    uint16_t received_count = 0;
    uint64_t capture_qpc_us = 0;

    std::vector<uint8_t> frag_present;
    std::vector<size_t> frag_sizes;
    std::vector<uint8_t> frame_buffer;

    struct FecGroup {
        bool has_parity = false;
        size_t parity_len = 0;
        uint8_t parity[MAX_UDP_PAYLOAD_SIZE] = {};
    };
    std::vector<FecGroup> fec_groups;

    void Reset(uint16_t new_frame_id, uint16_t total_frags, uint64_t qpc_us, bool keyframe) {
        active = true;
        delivered = false;
        is_keyframe = keyframe;
        frame_id = new_frame_id;
        total_fragments = total_frags;
        received_count = 0;
        capture_qpc_us = qpc_us;

        frag_present.assign(total_frags, 0);
        frag_sizes.assign(total_frags, 0);
        size_t req_size = static_cast<size_t>(total_frags) * MAX_UDP_PAYLOAD_SIZE;
        if (frame_buffer.size() < req_size) {
            frame_buffer.resize(req_size);
        }

        uint16_t num_groups = static_cast<uint16_t>((total_frags + kFecGroupSize - 1) / kFecGroupSize);
        fec_groups.resize(num_groups);
        for (auto& g : fec_groups) {
            g.has_parity = false;
            g.parity_len = 0;
        }
    }
};

struct StreamReassembler {
    static constexpr uint16_t kSlotCount = 4;

    bool has_latest = false;
    bool has_delivered_any = false;
    bool awaiting_idr = false;
    uint16_t latest_frame_id = 0;
    uint16_t last_delivered_frame_id = 0;
    uint64_t last_idr_req_us = 0;
    FrameReassemblySlot slots[kSlotCount];

    void Reset() {
        has_latest = false;
        has_delivered_any = false;
        awaiting_idr = false;
        latest_frame_id = 0;
        last_delivered_frame_id = 0;
        last_idr_req_us = 0;
        for (auto& sl : slots) {
            sl.active = false;
            sl.delivered = false;
        }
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

    void SetHostAudioCallback(HostAudioCallback cb) {
        host_audio_cb_ = std::move(cb);
    }

    void SetWebcamControlCallback(WebcamControlCallback cb) {
        webcam_ctrl_cb_ = std::move(cb);
    }

    void SetAuthResultCallback(AuthResultCallback cb) {
        auth_cb_ = std::move(cb);
    }

    void SetSessionNoticeCallback(SessionNoticeCallback cb) {
        session_notice_cb_ = std::move(cb);
    }

    using CursorShapeCallback = std::function<void(const CursorShapePacket&)>;
    void SetCursorCallback(CursorShapeCallback cb) {
        cursor_cb_ = std::move(cb);
    }

    void SetClipboardCallback(ClipboardTextCallback cb) {
        clipboard_cb_ = std::move(cb);
    }

    void SendClipboardPayload(const std::string& payload, uint8_t format = omni::CLIPBOARD_FORMAT_TEXT) {
        if (input_sock_ == INVALID_SOCKET || payload.empty()) return;
        uint32_t first_tid = clipboard_tx_id_.fetch_add(1, std::memory_order_relaxed);
        auto pkts = omni::common::BuildClipboardFragments(payload, INPUT_MSG_CLIPBOARD, first_tid, format);
        if (pkts.empty()) return;
        size_t wire_bytes = pkts.size() * CLIPBOARD_CHUNK_BYTES;
        int passes = (wire_bytes <= 65536) ? 2 : 1;

        LARGE_INTEGER qpc_freq = {}, pace_t0 = {};
        QueryPerformanceFrequency(&qpc_freq);
        for (int pass = 0; pass < passes; ++pass) {
            if (pass > 0) {
                uint32_t next_tid = clipboard_tx_id_.fetch_add(1, std::memory_order_relaxed);
                for (auto& pkt_bytes : pkts) {
                    if (pkt_bytes.size() >= CLIPBOARD_FRAGMENT_HEADER_SIZE) {
                        reinterpret_cast<ClipboardFragmentPacket*>(pkt_bytes.data())->transfer_id = next_tid;
                    }
                }
            }
            QueryPerformanceCounter(&pace_t0);
            for (size_t i = 0; i < pkts.size(); ++i) {
                SendRawPeripheralPacket(pkts[i].data(), pkts[i].size());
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
    }

    void SendClipboardText(const std::string& utf8) {
        SendClipboardPayload(utf8, omni::CLIPBOARD_FORMAT_TEXT);
    }

    bool Initialize(const std::string& host_ip = "127.0.0.1",
                    uint16_t listen_video_port = DEFAULT_VIDEO_UDP_PORT,
                    uint16_t host_input_port = DEFAULT_INPUT_UDP_PORT,
                    uint8_t initial_monitors = 1,
                    bool send_hello_immediately = true) {
        WSADATA wsa_data;
        if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0) {
            return false;
        }

        listen_port_ = listen_video_port;
        initial_monitors_ = std::max<uint8_t>(1, initial_monitors);
        clock_offset_us_.store(0, std::memory_order_relaxed);
        clock_offset_initialized_.store(false, std::memory_order_relaxed);
        last_rtt_us_.store(-1, std::memory_order_relaxed);
        pong_samples_.store(0, std::memory_order_relaxed);
        idr_requests_sent_.store(0, std::memory_order_relaxed);
        stale_packet_drops_.store(0, std::memory_order_relaxed);
        frame_gap_resets_.store(0, std::memory_order_relaxed);
        for (auto& sm : stream_missed_frames_) {
            sm.store(0, std::memory_order_relaxed);
        }

        // 1. Create single full-duplex UDP socket (symmetric UDP: send & receive on the same port
        //    so stateful firewalls, inter-VLAN ACLs, VPNs, and NATs allow Host replies on the same 5-tuple)
        video_sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (video_sock_ == INVALID_SOCKET) return false;

        // Disable Windows ICMP WSAECONNRESET (10054) errors on recvfrom after a failed sendto
        BOOL connreset_behavior = FALSE;
        DWORD connreset_bytes = 0;
        WSAIoctl(video_sock_, SIO_UDP_CONNRESET, &connreset_behavior, sizeof(connreset_behavior),
                 nullptr, 0, &connreset_bytes, nullptr, nullptr);

        // Set 8MB receive buffer & 4MB transmit buffer for multi-monitor 240 FPS + peripheral bursts
        int recv_buf_size = 8 * 1024 * 1024;
        setsockopt(video_sock_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&recv_buf_size), sizeof(recv_buf_size));
        int send_buf_size = 4 * 1024 * 1024;
        setsockopt(video_sock_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&send_buf_size), sizeof(send_buf_size));

        DWORD recv_timeout_ms = 50;
        setsockopt(video_sock_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&recv_timeout_ms), sizeof(recv_timeout_ms));

        sockaddr_in bind_addr = {};
        bind_addr.sin_family = AF_INET;
        bind_addr.sin_addr.s_addr = INADDR_ANY;
        bind_addr.sin_port = htons(listen_video_port);

        if (bind(video_sock_, reinterpret_cast<const sockaddr*>(&bind_addr), sizeof(bind_addr)) == SOCKET_ERROR) {
            int bind_err = WSAGetLastError();
            // Fallback to OS-assigned ephemeral port if listen_video_port is already in use locally
            bind_addr.sin_port = 0;
            if (bind(video_sock_, reinterpret_cast<const sockaddr*>(&bind_addr), sizeof(bind_addr)) == SOCKET_ERROR) {
                std::printf("[ClientNet] Failed to bind UDP video port %u (error %d)\n", listen_video_port, bind_err);
                closesocket(video_sock_);
                video_sock_ = INVALID_SOCKET;
                return false;
            }
            sockaddr_in actual_addr = {};
            int actual_len = sizeof(actual_addr);
            if (getsockname(video_sock_, reinterpret_cast<sockaddr*>(&actual_addr), &actual_len) == 0) {
                listen_port_ = ntohs(actual_addr.sin_port);
                OMNI_LOG_NET(LOG_LEVEL_INFO, "[ClientNet] UDP port %u busy (err=%d); bound symmetric UDP socket on ephemeral port %u",
                             listen_video_port, bind_err, listen_port_);
            }
        }

        // Reuse the same bound UDP socket for all Client -> Host packets (symmetric 5-tuple)
        input_sock_ = video_sock_;
        unexpected_src_logged_.store(false, std::memory_order_relaxed);

        ZeroMemory(&host_input_addr_, sizeof(host_input_addr_));
        host_input_addr_.sin_family = AF_INET;
        host_input_addr_.sin_port = htons(host_input_port);
        inet_pton(AF_INET, host_ip.c_str(), &host_input_addr_.sin_addr);

        running_.store(true);
        recv_thread_ = std::thread([this]() {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
            ReceiveLoop();
        });

        // Send initial CLIENT_HELLO with requested monitor count unless caller defers until AUTH_STATUS_OK
        if (send_hello_immediately) {
            SendControlMessage(INPUT_MSG_CLIENT_HELLO, std::max<uint8_t>(1, initial_monitors));
        }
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

    uint16_t GetLocalVideoPort() const {
        return listen_port_;
    }

    void SendControlMessage(InputMessageType msg_type, uint8_t requested_monitors = 0) {
        ClientInputPacket pkt = {};
        pkt.msg_type = msg_type;
        pkt.stream_id = (requested_monitors > 0) ? requested_monitors : initial_monitors_;
        if (msg_type == INPUT_MSG_CLIENT_HELLO) {
            pkt.button_or_state = AUTH_TRANSPORT_SYMMETRIC_UDP;
        }
        pkt.virtual_x = static_cast<int32_t>(listen_port_);
        pkt.client_time_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());
        SendInputPacket(pkt);
    }

    void SendAuthRequest(const SessionAuthRequestPacket& req) {
        SendRawPeripheralPacket(&req, sizeof(req));
    }

    void SendAuthRequest(const SessionAuthExtendedPacket& req) {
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

    double GetRttMs() const {
        int64_t rtt = last_rtt_us_.load(std::memory_order_relaxed);
        return (rtt >= 0) ? (static_cast<double>(rtt) / 1000.0) : -1.0;
    }

    double GetOneWayLatencyMs() const {
        int64_t rtt = last_rtt_us_.load(std::memory_order_relaxed);
        return (rtt >= 0) ? (static_cast<double>(rtt) / 2000.0) : 0.0;
    }

    void SendResolutionRequest(uint8_t stream_id, uint32_t width, uint32_t height) {
        ResolutionChangePacket req = {};
        req.msg_type = INPUT_MSG_SET_RESOLUTION;
        req.stream_id = stream_id;
        req.width = width;
        req.height = height;
        SendRawPeripheralPacket(&req, sizeof(req));
    }

    void SendHdrCaps(bool hevc_supported, bool hdr10_display, bool hdr_requested,
                     uint16_t max_nits = 1000, uint16_t sdr_white_nits = 240) {
        HdrCapsPacket pkt = {};
        pkt.msg_type = INPUT_MSG_HDR_CAPS;
        pkt.hevc_decode_supported = hevc_supported ? 1 : 0;
        pkt.hdr10_display_enabled = hdr10_display ? 1 : 0;
        pkt.hdr_requested = hdr_requested ? 1 : 0;
        pkt.max_luminance_nits = max_nits;
        pkt.sdr_white_nits = sdr_white_nits;
        SendRawPeripheralPacket(&pkt, sizeof(pkt));
    }

    void SendDisconnect() {
        SendControlMessage(INPUT_MSG_CLIENT_DISCONNECT);
    }

    void Shutdown() {
        if (!running_.exchange(false)) return;
        SendDisconnect();
        if (recv_thread_.joinable()) {
            recv_thread_.join();
        }
        if (input_sock_ != INVALID_SOCKET && input_sock_ != video_sock_) {
            closesocket(input_sock_);
        }
        input_sock_ = INVALID_SOCKET;
        if (video_sock_ != INVALID_SOCKET) {
            closesocket(video_sock_);
            video_sock_ = INVALID_SOCKET;
        }
        WSACleanup();
    }

    uint64_t GetFecRecoveredCount() const { return fec_recovered_.load(); }
    uint64_t GetBytesReceived() const { return bytes_received_.load(std::memory_order_relaxed); }
    uint64_t GetStreamBytesReceived(uint8_t stream_id) const {
        return (stream_id < 4) ? stream_bytes_received_[stream_id].load(std::memory_order_relaxed) : 0;
    }
    uint64_t GetPacketsReceived() const { return packets_received_.load(std::memory_order_relaxed); }
    uint64_t GetIdrRequestsSent() const { return idr_requests_sent_.load(std::memory_order_relaxed); }
    uint64_t GetFrameGapResets() const { return frame_gap_resets_.load(std::memory_order_relaxed); }
    uint64_t GetStalePacketDrops() const { return stale_packet_drops_.load(std::memory_order_relaxed); }
    uint64_t ConsumeStreamMissedFrames(uint8_t stream_id) {
        return (stream_id < 4) ? stream_missed_frames_[stream_id].exchange(0, std::memory_order_relaxed) : 0;
    }
    uint64_t GetStreamMissedFrames(uint8_t stream_id) const {
        return (stream_id < 4) ? stream_missed_frames_[stream_id].load(std::memory_order_relaxed) : 0;
    }

    // Pure reusable 4-slot frame reassembler step (shared by ReceiveLoop and unit tests)
    template <typename RequestIdrFn, typename DeliverFn>
    static void ProcessStreamPacket(StreamReassembler& s,
                                    const VideoPacketHeader* hdr,
                                    const uint8_t* payload,
                                    size_t payload_len,
                                    uint64_t now_us,
                                    RequestIdrFn&& on_request_idr,
                                    DeliverFn&& on_deliver,
                                    std::atomic<uint64_t>* fec_counter = nullptr,
                                    std::atomic<uint64_t>* gap_counter = nullptr,
                                    std::atomic<uint64_t>* stale_counter = nullptr,
                                    std::atomic<uint64_t>* missed_frames_counter = nullptr) {
        if (!hdr || hdr->total_fragments == 0) return;

        bool pkt_is_keyframe = (hdr->flags & FLAG_KEYFRAME) != 0;
        auto request_idr_throttled = [&]() {
            s.awaiting_idr = true;
            if (now_us - s.last_idr_req_us > 150'000) {
                s.last_idr_req_us = now_us;
                on_request_idr();
            }
        };

        if (hdr->total_fragments > FrameReassemblySlot::kMaxFragments) {
            request_idr_throttled();
            return;
        }

        constexpr int16_t kMaxInFlight = static_cast<int16_t>(StreamReassembler::kSlotCount);
        constexpr uint16_t kSlotMask = StreamReassembler::kSlotCount - 1;

        // Detect Host stream restart (e.g. Winlogon PID -> Desktop PID handoff or ReconfigureStreams),
        // where wire frame_id resets to 0 on an IDR keyframe instead of wrapping near 65535.
        if (s.has_latest && pkt_is_keyframe) {
            int16_t restart_delta = static_cast<int16_t>(hdr->frame_id - s.latest_frame_id);
            bool restarted_at_zero = (hdr->frame_id == 0 && restart_delta <= 0 &&
                (s.latest_frame_id != 0 || (s.slots[0].active && s.slots[0].delivered)));
            bool restarted_early_idr = (hdr->frame_id < 8 && restart_delta <= -(kMaxInFlight));
            if (restarted_at_zero || restarted_early_idr) {
                s.Reset();
            }
        }

        if (!s.has_latest) {
            s.has_latest = true;
            s.latest_frame_id = hdr->frame_id;
        } else {
            int16_t delta = static_cast<int16_t>(hdr->frame_id - s.latest_frame_id);
            if (delta <= -(kMaxInFlight)) {
                if (stale_counter) stale_counter->fetch_add(1, std::memory_order_relaxed);
                return; // Stale packet behind 4-frame reassembly window
            }
            if (delta >= 1 && delta < kMaxInFlight) {
                // Advance sliding 4-slot window, only requesting IDR if an uncompleted older slot is evicted
                for (uint16_t step = 1; step <= static_cast<uint16_t>(delta); ++step) {
                    uint16_t adv_fid = static_cast<uint16_t>(s.latest_frame_id + step);
                    FrameReassemblySlot& evict = s.slots[adv_fid & kSlotMask];
                    if (evict.active && evict.frame_id != adv_fid && !evict.delivered) {
                        if (gap_counter) gap_counter->fetch_add(1, std::memory_order_relaxed);
                        request_idr_throttled();
                    }
                    evict.active = false;
                }
                s.latest_frame_id = hdr->frame_id;
            } else if (delta >= kMaxInFlight) {
                // Jumped ahead >=4 frames -> unrecoverable missing frame gap
                for (auto& sl : s.slots) {
                    sl.active = false;
                }
                if (gap_counter) gap_counter->fetch_add(1, std::memory_order_relaxed);
                request_idr_throttled();
                s.latest_frame_id = hdr->frame_id;
            }
        }

        if (s.awaiting_idr && !pkt_is_keyframe) {
            if (now_us - s.last_idr_req_us > 150'000) {
                s.last_idr_req_us = now_us;
                on_request_idr();
            }
            return;
        }

        FrameReassemblySlot& slot = s.slots[hdr->frame_id & kSlotMask];
        if (!slot.active || slot.frame_id != hdr->frame_id) {
            slot.Reset(hdr->frame_id, hdr->total_fragments, hdr->capture_qpc_us, pkt_is_keyframe);
            slot.codec_flags = hdr->flags & (FLAG_CODEC_HEVC | FLAG_HDR10_PQ | FLAG_IDLE_HEARTBEAT |
                                             FLAG_COLOR_FULL_709 | FLAG_COLOR_LIMITED_709);
        } else {
            slot.codec_flags |= (hdr->flags & (FLAG_CODEC_HEVC | FLAG_HDR10_PQ | FLAG_IDLE_HEARTBEAT |
                                               FLAG_COLOR_FULL_709 | FLAG_COLOR_LIMITED_709));
            if (pkt_is_keyframe) slot.is_keyframe = true;
        }

        if (slot.delivered || slot.total_fragments != hdr->total_fragments) {
            return;
        }

        auto try_recover_group = [&](uint16_t g_idx) {
            if (g_idx >= slot.fec_groups.size()) return;
            auto& g = slot.fec_groups[g_idx];
            if (!g.has_parity) return;

            uint16_t start = static_cast<uint16_t>(g_idx * FrameReassemblySlot::kFecGroupSize);
            uint16_t end = std::min<uint16_t>(static_cast<uint16_t>(start + FrameReassemblySlot::kFecGroupSize),
                                              slot.total_fragments);
            int missing_cnt = 0;
            int missing_idx = -1;
            for (uint16_t i = start; i < end; ++i) {
                if (!slot.frag_present[i]) {
                    missing_cnt++;
                    missing_idx = static_cast<int>(i);
                }
            }
            if (missing_cnt != 1 || missing_idx < 0) return;

            uint8_t* dst = slot.frame_buffer.data() + static_cast<size_t>(missing_idx) * MAX_UDP_PAYLOAD_SIZE;
            if ((end - start) == 1) {
                std::memcpy(dst, g.parity, g.parity_len);
                slot.frag_sizes[missing_idx] = g.parity_len;
            } else {
                if (missing_idx >= static_cast<int>(slot.total_fragments) - 1) {
                    return; // Non-tail packets have deterministic MAX_UDP_PAYLOAD_SIZE length
                }
                std::memcpy(dst, g.parity, MAX_UDP_PAYLOAD_SIZE);
                for (uint16_t i = start; i < end; ++i) {
                    if (static_cast<int>(i) == missing_idx) continue;
                    const uint8_t* src = slot.frame_buffer.data() + static_cast<size_t>(i) * MAX_UDP_PAYLOAD_SIZE;
                    size_t len = slot.frag_sizes[i];
                    size_t b = 0;
                    for (; b + 8 <= len; b += 8) {
                        uint64_t d_word, s_word;
                        std::memcpy(&d_word, dst + b, 8);
                        std::memcpy(&s_word, src + b, 8);
                        d_word ^= s_word;
                        std::memcpy(dst + b, &d_word, 8);
                    }
                    for (; b < len; ++b) {
                        dst[b] ^= src[b];
                    }
                }
                slot.frag_sizes[missing_idx] = MAX_UDP_PAYLOAD_SIZE;
            }
            slot.frag_present[missing_idx] = 1;
            slot.received_count++;
            if (fec_counter) fec_counter->fetch_add(1, std::memory_order_relaxed);
        };

        if ((hdr->flags & FLAG_FEC_PARITY) || hdr->fragment_idx >= slot.total_fragments) {
            uint16_t g_idx = (hdr->fragment_idx >= slot.total_fragments)
                ? static_cast<uint16_t>(hdr->fragment_idx - slot.total_fragments)
                : 0;
            if (g_idx < slot.fec_groups.size() && payload_len <= MAX_UDP_PAYLOAD_SIZE) {
                auto& g = slot.fec_groups[g_idx];
                if (!g.has_parity) {
                    std::memcpy(g.parity, payload, payload_len);
                    g.parity_len = payload_len;
                    g.has_parity = true;
                    try_recover_group(g_idx);
                }
            }
        } else {
            uint16_t idx = hdr->fragment_idx;
            if (!slot.frag_present[idx]) {
                slot.frag_present[idx] = 1;
                slot.frag_sizes[idx] = std::min<size_t>(payload_len, MAX_UDP_PAYLOAD_SIZE);
                std::memcpy(slot.frame_buffer.data() + static_cast<size_t>(idx) * MAX_UDP_PAYLOAD_SIZE,
                            payload, slot.frag_sizes[idx]);
                slot.received_count++;
                uint16_t g_idx = static_cast<uint16_t>(idx / FrameReassemblySlot::kFecGroupSize);
                try_recover_group(g_idx);
            }
        }

        // Deliver completed slots in strict frame_id order across the 4-slot window
        for (int pass = 0; pass < static_cast<int>(StreamReassembler::kSlotCount); ++pass) {
            FrameReassemblySlot* candidate = nullptr;
            if (!s.has_delivered_any) {
                if (slot.received_count == slot.total_fragments && !slot.delivered && slot.is_keyframe) {
                    candidate = &slot;
                }
            } else {
                uint16_t next_fid = static_cast<uint16_t>(s.last_delivered_frame_id + 1);
                FrameReassemblySlot& next_sl = s.slots[next_fid & kSlotMask];
                if (next_sl.active && next_sl.frame_id == next_fid &&
                    next_sl.received_count == next_sl.total_fragments && !next_sl.delivered) {
                    candidate = &next_sl;
                } else if (slot.received_count == slot.total_fragments && !slot.delivered) {
                    if (slot.is_keyframe && static_cast<int16_t>(slot.frame_id - s.last_delivered_frame_id) > 0) {
                        candidate = &slot;
                    } else if (static_cast<int16_t>(slot.frame_id - next_fid) > 0) {
                        // Only request IDR if next_fid isn't actively assembling inside the 4-frame window
                        if (!next_sl.active || next_sl.frame_id != next_fid) {
                            request_idr_throttled();
                        }
                    }
                }
            }

            if (!candidate) break;
            if (s.has_delivered_any && missed_frames_counter) {
                uint16_t expected_next = static_cast<uint16_t>(s.last_delivered_frame_id + 1);
                if (candidate->frame_id != expected_next) {
                    int16_t gap_frames = static_cast<int16_t>(candidate->frame_id - expected_next);
                    if (gap_frames > 0 && gap_frames < 1000) {
                        missed_frames_counter->fetch_add(static_cast<uint64_t>(gap_frames), std::memory_order_relaxed);
                    }
                }
            }
            candidate->delivered = true;
            s.has_delivered_any = true;
            s.last_delivered_frame_id = candidate->frame_id;
            if (candidate->is_keyframe) {
                s.awaiting_idr = false;
            }
            on_deliver(*candidate);
        }
    }

private:
    void ReceiveLoop() {
        uint8_t buffer[2048];
        StreamReassembler streams[4];

        while (running_.load(std::memory_order_relaxed)) {
            sockaddr_in from_addr{};
            int from_len = sizeof(from_addr);
            int bytes = recvfrom(video_sock_, reinterpret_cast<char*>(buffer), sizeof(buffer), 0,
                                 reinterpret_cast<sockaddr*>(&from_addr), &from_len);
            if (bytes < static_cast<int>(sizeof(VideoPacketHeader))) {
                continue;
            }
            // Security: reject spoofed LAN UDP packets not originating from the connected Host IP
            if (host_input_addr_.sin_addr.s_addr != 0 &&
                from_addr.sin_addr.s_addr != host_input_addr_.sin_addr.s_addr) {
                if (!unexpected_src_logged_.exchange(true, std::memory_order_relaxed)) {
                    char got_ip[INET_ADDRSTRLEN] = {};
                    char exp_ip[INET_ADDRSTRLEN] = {};
                    inet_ntop(AF_INET, &from_addr.sin_addr, got_ip, sizeof(got_ip));
                    inet_ntop(AF_INET, &host_input_addr_.sin_addr, exp_ip, sizeof(exp_ip));
                    OMNI_LOG_NET(LOG_LEVEL_WARN, "[ClientNet] Dropped UDP packet from unexpected IP %s:%u (expected Host %s)",
                                 got_ip, ntohs(from_addr.sin_port), exp_ip);
                }
                continue;
            }
            bytes_received_.fetch_add(static_cast<uint64_t>(bytes), std::memory_order_relaxed);
            packets_received_.fetch_add(1, std::memory_order_relaxed);

            const VideoPacketHeader* hdr = reinterpret_cast<const VideoPacketHeader*>(buffer);
            if (hdr->stream_id < 4) {
                stream_bytes_received_[hdr->stream_id].fetch_add(static_cast<uint64_t>(bytes), std::memory_order_relaxed);
            }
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
                    SessionAuthResponseExtendedPacket resp = {};
                    size_t copy_len = std::min(payload_len, sizeof(SessionAuthResponseExtendedPacket));
                    std::memcpy(&resp, payload, copy_len);
                    auth_cb_(resp);
                }
                continue;
            }

            // Handle Host -> Client Session Disconnect / Alert Notice Packet
            if (hdr->stream_id == STREAM_ID_SESSION_NOTICE) {
                if (payload_len >= sizeof(SessionNoticePacket) && session_notice_cb_) {
                    SessionNoticePacket notice = {};
                    std::memcpy(&notice, payload, sizeof(SessionNoticePacket));
                    session_notice_cb_(notice);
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

            // Handle Host -> Client System Audio Loopback Packet
            if (hdr->stream_id == STREAM_ID_HOST_AUDIO) {
                if (payload_len >= sizeof(HostAudioPacket) && host_audio_cb_) {
                    HostAudioPacket audio = {};
                    std::memcpy(&audio, payload, sizeof(HostAudioPacket));
                    host_audio_cb_(audio);
                }
                continue;
            }

            // Handle Host -> Client On-Demand Webcam Demand Control Packet
            if (hdr->stream_id == STREAM_ID_WEBCAM_CTRL) {
                if (payload_len >= sizeof(WebcamControlPacket) && webcam_ctrl_cb_) {
                    WebcamControlPacket wctrl = {};
                    std::memcpy(&wctrl, payload, sizeof(WebcamControlPacket));
                    webcam_ctrl_cb_(wctrl.want_stream != 0);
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

            // Handle Host -> Client Clipboard Text/File Sync Fragment
            if (hdr->stream_id == STREAM_ID_CLIPBOARD) {
                std::string clip_payload;
                uint8_t clip_fmt = omni::CLIPBOARD_FORMAT_TEXT;
                if (clipboard_reassembler_.AcceptFragment(payload, payload_len, clip_payload, &clip_fmt) && clipboard_cb_) {
                    clipboard_cb_(clip_payload, clip_fmt);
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
                        int64_t prev_rtt = last_rtt_us_.load(std::memory_order_relaxed);
                        uint32_t sample_n = pong_samples_.fetch_add(1, std::memory_order_relaxed);
                        int64_t smoothed_rtt = (prev_rtt >= 0)
                            ? static_cast<int64_t>(prev_rtt * 0.75 + rtt_us * 0.25)
                            : rtt_us;
                        last_rtt_us_.store(smoothed_rtt, std::memory_order_relaxed);
                        int64_t estimated_client_at_host = static_cast<int64_t>(pong.client_time_us) + (rtt_us / 2);
                        int64_t offset_us = static_cast<int64_t>(pong.host_time_us) - estimated_client_at_host;
                        // During initial 5 warmup pings, accept lower-RTT samples directly so startup connect jitter never lingers
                        if (!clock_offset_initialized_.load(std::memory_order_relaxed) ||
                            (sample_n < 5 && (prev_rtt < 0 || rtt_us <= prev_rtt))) {
                            clock_offset_us_.store(offset_us, std::memory_order_relaxed);
                            clock_offset_initialized_.store(true, std::memory_order_relaxed);
                        } else if (prev_rtt < 0 || rtt_us <= prev_rtt * 4 + 20'000) {
                            int64_t prev = clock_offset_us_.load(std::memory_order_relaxed);
                            clock_offset_us_.store(static_cast<int64_t>(prev * 0.75 + offset_us * 0.25), std::memory_order_relaxed);
                        }
                    }
                }
                continue;
            }

            if (hdr->stream_id >= 4 || hdr->total_fragments == 0) {
                continue;
            }

            uint64_t now_us = static_cast<uint64_t>(QpcClock::NowMicroseconds());
            ProcessStreamPacket(
                streams[hdr->stream_id],
                hdr,
                payload,
                payload_len,
                now_us,
                [&]() {
                    idr_requests_sent_.fetch_add(1, std::memory_order_relaxed);
                    SendControlMessage(INPUT_MSG_REQUEST_IDR, initial_monitors_);
                },
                [&](FrameReassemblySlot& ready_slot) {
                    DeliverFrame(hdr->stream_id, ready_slot);
                },
                &fec_recovered_,
                &frame_gap_resets_,
                &stale_packet_drops_,
                &stream_missed_frames_[hdr->stream_id]);
        }
    }

    void DeliverFrame(uint8_t stream_id, FrameReassemblySlot& slot) {
        if (!frame_cb_ || slot.total_fragments == 0) return;

        size_t total_bytes = static_cast<size_t>(slot.total_fragments - 1) * MAX_UDP_PAYLOAD_SIZE +
                             slot.frag_sizes[slot.total_fragments - 1];
        frame_cb_(stream_id, slot.frame_buffer.data(), total_bytes, slot.frame_id, slot.capture_qpc_us, slot.codec_flags);
    }

    std::atomic<bool> unexpected_src_logged_{false};
    SOCKET video_sock_ = INVALID_SOCKET;
    SOCKET input_sock_ = INVALID_SOCKET;
    sockaddr_in host_input_addr_{};
    uint16_t listen_port_ = DEFAULT_VIDEO_UDP_PORT;
    uint8_t initial_monitors_ = 1;

    std::atomic<bool> running_{false};
    std::thread recv_thread_;
    std::atomic<uint64_t> fec_recovered_{0};
    std::atomic<uint64_t> bytes_received_{0};
    std::atomic<uint64_t> stream_bytes_received_[4]{};
    std::atomic<uint64_t> packets_received_{0};
    std::atomic<uint64_t> idr_requests_sent_{0};
    std::atomic<uint64_t> frame_gap_resets_{0};
    std::atomic<uint64_t> stale_packet_drops_{0};
    std::atomic<uint64_t> stream_missed_frames_[4]{};

    std::atomic<int64_t> clock_offset_us_{0};
    std::atomic<bool> clock_offset_initialized_{false};
    std::atomic<int64_t> last_rtt_us_{-1};
    std::atomic<uint32_t> pong_samples_{0};

    CompleteFrameCallback frame_cb_;
    TopologyUpdateCallback topo_cb_;
    RumbleUpdateCallback rumble_cb_;
    AuthResultCallback auth_cb_;
    SessionNoticeCallback session_notice_cb_;
    CursorShapeCallback cursor_cb_;
    HostAudioCallback host_audio_cb_;
    WebcamControlCallback webcam_ctrl_cb_;
    ClipboardTextCallback clipboard_cb_;
    std::atomic<uint32_t> clipboard_tx_id_{1};
    omni::common::ClipboardReassembler clipboard_reassembler_;
};

} // namespace omni::client
