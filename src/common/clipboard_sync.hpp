#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "protocol.h"

namespace sonic::common {

inline uint64_t ComputeClipboardFnv1a64(const std::string& text) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : text) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

inline bool Win32GetClipboardTextUtf8(std::string& out_utf8) {
    out_utf8.clear();
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        return false;
    }

    bool opened = false;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (OpenClipboard(nullptr)) {
            opened = true;
            break;
        }
        Sleep(2);
    }
    if (!opened) return false;

    bool ok = false;
    HANDLE hdata = GetClipboardData(CF_UNICODETEXT);
    if (hdata) {
        const wchar_t* wstr = static_cast<const wchar_t*>(GlobalLock(hdata));
        if (wstr) {
            int utf8_len = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
            if (utf8_len > 1) {
                std::string raw(static_cast<size_t>(utf8_len - 1), '\0');
                WideCharToMultiByte(CP_UTF8, 0, wstr, -1, raw.data(), utf8_len - 1, nullptr, nullptr);
                if (raw.size() > CLIPBOARD_MAX_BYTES) {
                    // Trim cleanly on UTF-8 leading-byte boundary
                    size_t cut = CLIPBOARD_MAX_BYTES;
                    while (cut > 0 && (static_cast<unsigned char>(raw[cut]) & 0xC0u) == 0x80u) {
                        --cut;
                    }
                    raw.resize(cut);
                }
                out_utf8 = std::move(raw);
                ok = !out_utf8.empty();
            }
            GlobalUnlock(hdata);
        }
    }
    CloseClipboard();
    return ok;
}

inline bool Win32SetClipboardTextUtf8(const std::string& utf8) {
    if (utf8.empty() || utf8.size() > CLIPBOARD_MAX_BYTES) {
        return false;
    }

    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (wlen <= 0) return false;

    HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, static_cast<size_t>(wlen + 1) * sizeof(wchar_t));
    if (!hmem) return false;

    wchar_t* dst = static_cast<wchar_t*>(GlobalLock(hmem));
    if (!dst) {
        GlobalFree(hmem);
        return false;
    }
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), dst, wlen);
    dst[wlen] = L'\0';
    GlobalUnlock(hmem);

    bool opened = false;
    for (int attempt = 0; attempt < 4; ++attempt) {
        if (OpenClipboard(nullptr)) {
            opened = true;
            break;
        }
        Sleep(3);
    }
    if (!opened) {
        GlobalFree(hmem);
        return false;
    }

    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, hmem)) {
        CloseClipboard();
        GlobalFree(hmem);
        return false;
    }
    // Clipboard owns hmem after SetClipboardData succeeds
    CloseClipboard();
    return true;
}

inline std::vector<std::vector<uint8_t>> BuildClipboardFragments(
    const std::string& utf8,
    uint8_t msg_type,
    uint32_t transfer_id) {
    std::vector<std::vector<uint8_t>> packets;
    if (utf8.empty() || utf8.size() > CLIPBOARD_MAX_BYTES) {
        return packets;
    }

    uint16_t total_frags = static_cast<uint16_t>((utf8.size() + CLIPBOARD_CHUNK_BYTES - 1) / CLIPBOARD_CHUNK_BYTES);
    uint64_t hash = ComputeClipboardFnv1a64(utf8);
    uint32_t total_bytes = static_cast<uint32_t>(utf8.size());
    packets.reserve(total_frags);

    for (uint16_t i = 0; i < total_frags; ++i) {
        size_t offset = static_cast<size_t>(i) * CLIPBOARD_CHUNK_BYTES;
        uint16_t chunk_len = static_cast<uint16_t>(std::min<size_t>(CLIPBOARD_CHUNK_BYTES, utf8.size() - offset));

        std::vector<uint8_t> pkt_bytes(CLIPBOARD_FRAGMENT_HEADER_SIZE + chunk_len, 0);
        auto* pkt = reinterpret_cast<ClipboardFragmentPacket*>(pkt_bytes.data());
        pkt->msg_type = msg_type;
        pkt->format = 0;
        pkt->fragment_idx = i;
        pkt->total_fragments = total_frags;
        pkt->chunk_len = chunk_len;
        pkt->transfer_id = transfer_id;
        pkt->total_bytes = total_bytes;
        pkt->content_hash = hash;
        std::memcpy(pkt_bytes.data() + CLIPBOARD_FRAGMENT_HEADER_SIZE, utf8.data() + offset, chunk_len);
        packets.push_back(std::move(pkt_bytes));
    }
    return packets;
}

class ClipboardReassembler {
public:
    bool AcceptFragment(const uint8_t* raw, size_t raw_len, std::string& out_complete_utf8) {
        out_complete_utf8.clear();
        if (!raw || raw_len < CLIPBOARD_FRAGMENT_HEADER_SIZE) return false;

        ClipboardFragmentPacket hdr = {};
        std::memcpy(&hdr, raw, CLIPBOARD_FRAGMENT_HEADER_SIZE);

        if (hdr.format != 0 || hdr.total_fragments == 0 ||
            hdr.fragment_idx >= hdr.total_fragments ||
            hdr.total_bytes == 0 || hdr.total_bytes > CLIPBOARD_MAX_BYTES ||
            hdr.chunk_len == 0 || hdr.chunk_len > CLIPBOARD_CHUNK_BYTES) {
            return false;
        }
        if (raw_len < CLIPBOARD_FRAGMENT_HEADER_SIZE + hdr.chunk_len) {
            return false;
        }
        size_t expected_offset = static_cast<size_t>(hdr.fragment_idx) * CLIPBOARD_CHUNK_BYTES;
        if (expected_offset + hdr.chunk_len > hdr.total_bytes) {
            return false;
        }

        if (!active_ || active_transfer_id_ != hdr.transfer_id ||
            total_bytes_ != hdr.total_bytes || total_fragments_ != hdr.total_fragments ||
            expected_hash_ != hdr.content_hash) {
            active_ = true;
            active_transfer_id_ = hdr.transfer_id;
            total_bytes_ = hdr.total_bytes;
            total_fragments_ = hdr.total_fragments;
            expected_hash_ = hdr.content_hash;
            buffer_.assign(hdr.total_bytes, '\0');
            received_frags_.assign(hdr.total_fragments, 0);
            received_count_ = 0;
        }

        if (!received_frags_[hdr.fragment_idx]) {
            const char* payload = reinterpret_cast<const char*>(raw + CLIPBOARD_FRAGMENT_HEADER_SIZE);
            std::memcpy(buffer_.data() + expected_offset, payload, hdr.chunk_len);
            received_frags_[hdr.fragment_idx] = 1;
            received_count_++;
        }

        if (received_count_ < total_fragments_) {
            return false;
        }

        active_ = false;
        if (ComputeClipboardFnv1a64(buffer_) != expected_hash_) {
            return false;
        }
        out_complete_utf8.swap(buffer_);
        return true;
    }

    void Reset() {
        active_ = false;
        buffer_.clear();
        received_frags_.clear();
        received_count_ = 0;
    }

private:
    bool active_ = false;
    uint32_t active_transfer_id_ = 0;
    uint32_t total_bytes_ = 0;
    uint16_t total_fragments_ = 0;
    uint16_t received_count_ = 0;
    uint64_t expected_hash_ = 0;
    std::string buffer_;
    std::vector<uint8_t> received_frags_;
};

// Pure-state loop/echo suppression + Win32 sequence tracker for bidirectional clipboard sync.
class ClipboardSyncState {
public:
    void SeedSequence(DWORD current_seq) {
        has_seq_ = true;
        last_seq_ = current_seq;
    }

    void RecordRemoteApplied(uint64_t remote_hash, DWORD post_set_seq, int64_t now_ms) {
        has_seq_ = true;
        last_seq_ = post_set_seq;
        has_suppressed_remote_ = true;
        suppressed_remote_hash_ = remote_hash;
        suppressed_until_ms_ = now_ms + 1200;
    }

    // Returns true if a local clipboard change should be evaluated & sent to peer
    bool ShouldReadLocalOnSequence(DWORD current_seq) {
        if (!has_seq_) {
            has_seq_ = true;
            last_seq_ = current_seq;
            return false; // Seed initial baseline on first poll without clobbering peer
        }
        if (current_seq == last_seq_) {
            return false;
        }
        last_seq_ = current_seq;
        return true;
    }

    // Filters out echoes triggered by recently applied remote content
    bool ShouldSendReadText(const std::string& utf8, int64_t now_ms, uint64_t& out_hash) {
        if (utf8.empty() || utf8.size() > CLIPBOARD_MAX_BYTES) return false;
        out_hash = ComputeClipboardFnv1a64(utf8);
        if (has_suppressed_remote_ && now_ms <= suppressed_until_ms_ && out_hash == suppressed_remote_hash_) {
            return false;
        }
        has_suppressed_remote_ = false;
        if (has_sent_hash_ && out_hash == last_sent_hash_ && (now_ms - last_sent_ms_) < 250) {
            return false;
        }
        has_sent_hash_ = true;
        last_sent_hash_ = out_hash;
        last_sent_ms_ = now_ms;
        return true;
    }

    // Apply incoming peer text safely and suppress echo back to peer
    bool ApplyRemoteText(const std::string& utf8, int64_t now_ms) {
        if (utf8.empty() || utf8.size() > CLIPBOARD_MAX_BYTES) return false;
        uint64_t h = ComputeClipboardFnv1a64(utf8);
        if (has_suppressed_remote_ && h == suppressed_remote_hash_ && now_ms <= suppressed_until_ms_) {
            return true; // Duplicate/retransmit already applied
        }
        if (!Win32SetClipboardTextUtf8(utf8)) {
            return false;
        }
        RecordRemoteApplied(h, GetClipboardSequenceNumber(), now_ms);
        return true;
    }

    // Poll Win32 clipboard sequence; if local user copied new text, emit out_utf8 for transmission
    bool PollLocalCopy(std::string& out_utf8, int64_t now_ms) {
        out_utf8.clear();
        DWORD seq = GetClipboardSequenceNumber();
        if (!ShouldReadLocalOnSequence(seq)) {
            return false;
        }
        std::string txt;
        if (!Win32GetClipboardTextUtf8(txt)) {
            return false;
        }
        uint64_t h = 0;
        if (!ShouldSendReadText(txt, now_ms, h)) {
            return false;
        }
        out_utf8 = std::move(txt);
        return true;
    }

private:
    bool has_seq_ = false;
    DWORD last_seq_ = 0;
    bool has_suppressed_remote_ = false;
    uint64_t suppressed_remote_hash_ = 0;
    int64_t suppressed_until_ms_ = 0;
    bool has_sent_hash_ = false;
    uint64_t last_sent_hash_ = 0;
    int64_t last_sent_ms_ = 0;
};

} // namespace sonic::common
