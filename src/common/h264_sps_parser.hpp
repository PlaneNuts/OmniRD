#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

namespace omni::common {

namespace detail {

class BitReader {
public:
    BitReader(const uint8_t* data, size_t size)
        : data_(data), total_bits_(size * 8) {}

    bool ReadBits(int n, uint32_t& out) {
        if (n < 0 || n > 32 || bit_pos_ + static_cast<size_t>(n) > total_bits_) {
            return false;
        }
        uint32_t val = 0;
        for (int i = 0; i < n; ++i) {
            size_t byte_idx = bit_pos_ >> 3;
            int bit_idx = 7 - static_cast<int>(bit_pos_ & 7);
            val = (val << 1) | ((data_[byte_idx] >> bit_idx) & 1u);
            ++bit_pos_;
        }
        out = val;
        return true;
    }

    bool ReadBit(uint32_t& out) { return ReadBits(1, out); }

    bool ReadUE(uint32_t& out) {
        int zeros = 0;
        uint32_t bit = 0;
        while (true) {
            if (!ReadBit(bit)) return false;
            if (bit == 1) break;
            ++zeros;
            if (zeros > 31) return false;
        }
        if (zeros == 0) {
            out = 0;
            return true;
        }
        uint32_t suffix = 0;
        if (!ReadBits(zeros, suffix)) return false;
        out = ((1u << zeros) - 1u) + suffix;
        return true;
    }

    bool ReadSE(int32_t& out) {
        uint32_t code = 0;
        if (!ReadUE(code)) return false;
        if (code & 1u) {
            out = static_cast<int32_t>((code + 1u) >> 1);
        } else {
            out = -static_cast<int32_t>(code >> 1);
        }
        return true;
    }

    bool SkipScalingList(int size_of_list) {
        int last_scale = 8;
        int next_scale = 8;
        for (int j = 0; j < size_of_list; ++j) {
            if (next_scale != 0) {
                int32_t delta = 0;
                if (!ReadSE(delta)) return false;
                next_scale = (last_scale + delta + 256) % 256;
            }
            last_scale = (next_scale == 0) ? last_scale : next_scale;
        }
        return true;
    }

private:
    const uint8_t* data_ = nullptr;
    size_t total_bits_ = 0;
    size_t bit_pos_ = 0;
};

} // namespace detail

// Parses the coded display width & height (after frame cropping) from an H.264 Annex-B
// access unit containing an SPS NALU (nal_unit_type == 7). Returns true on success.
inline bool ParseH264SpsDimensions(const uint8_t* data, size_t size, uint32_t& out_w, uint32_t& out_h) {
    out_w = 0;
    out_h = 0;
    if (!data || size < 8) return false;

    // Locate Annex-B start code (00 00 01 or 00 00 00 01) whose NALU type is 7 (SPS).
    // SPS is always near the front of an IDR access unit; bound search to first 4 KB.
    const size_t scan_limit = (size < 4096) ? size : 4096;
    size_t sps_start = 0;
    size_t sps_end = 0;
    bool found = false;

    for (size_t i = 0; i + 4 < scan_limit; ++i) {
        size_t sc_len = 0;
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            sc_len = 3;
        } else if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && data[i + 3] == 1) {
            sc_len = 4;
        }
        if (sc_len == 0) continue;

        size_t nal_pos = i + sc_len;
        if (nal_pos >= size) break;
        uint8_t nal_type = data[nal_pos] & 0x1Fu;
        if (nal_type == 7) {
            sps_start = nal_pos + 1;
            sps_end = size;
            for (size_t j = sps_start; j + 3 < size; ++j) {
                if (data[j] == 0 && data[j + 1] == 0 &&
                    (data[j + 2] == 1 || (j + 3 < size && data[j + 2] == 0 && data[j + 3] == 1))) {
                    sps_end = j;
                    break;
                }
            }
            found = (sps_end > sps_start + 3);
            break;
        }
        i = nal_pos;
    }
    if (!found) return false;

    // Strip H.264 emulation prevention bytes (00 00 03 -> 00 00) to obtain RBSP
    std::vector<uint8_t> rbsp;
    rbsp.reserve(sps_end - sps_start);
    for (size_t i = sps_start; i < sps_end; ++i) {
        if (i + 2 < sps_end && data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 3) {
            rbsp.push_back(0);
            rbsp.push_back(0);
            i += 2;
        } else {
            rbsp.push_back(data[i]);
        }
    }

    detail::BitReader br(rbsp.data(), rbsp.size());
    uint32_t profile_idc = 0;
    uint32_t constraint_flags = 0;
    uint32_t level_idc = 0;
    uint32_t sps_id = 0;
    if (!br.ReadBits(8, profile_idc)) return false;
    if (!br.ReadBits(8, constraint_flags)) return false;
    if (!br.ReadBits(8, level_idc)) return false;
    if (!br.ReadUE(sps_id)) return false;

    uint32_t chroma_format_idc = 1; // Default 4:2:0 for Baseline/Main/Extended
    uint32_t separate_colour_plane_flag = 0;

    if (profile_idc == 100 || profile_idc == 110 || profile_idc == 122 ||
        profile_idc == 244 || profile_idc == 44  || profile_idc == 83  ||
        profile_idc == 86  || profile_idc == 118 || profile_idc == 128 ||
        profile_idc == 138 || profile_idc == 139 || profile_idc == 134 ||
        profile_idc == 135) {
        if (!br.ReadUE(chroma_format_idc)) return false;
        if (chroma_format_idc == 3) {
            if (!br.ReadBit(separate_colour_plane_flag)) return false;
        }
        uint32_t bit_depth_luma_minus8 = 0;
        uint32_t bit_depth_chroma_minus8 = 0;
        uint32_t qpprime_y_zero_transform_bypass_flag = 0;
        uint32_t seq_scaling_matrix_present_flag = 0;
        if (!br.ReadUE(bit_depth_luma_minus8)) return false;
        if (!br.ReadUE(bit_depth_chroma_minus8)) return false;
        if (!br.ReadBit(qpprime_y_zero_transform_bypass_flag)) return false;
        if (!br.ReadBit(seq_scaling_matrix_present_flag)) return false;
        if (seq_scaling_matrix_present_flag) {
            int count = (chroma_format_idc != 3) ? 8 : 12;
            for (int i = 0; i < count; ++i) {
                uint32_t present = 0;
                if (!br.ReadBit(present)) return false;
                if (present) {
                    if (!br.SkipScalingList(i < 6 ? 16 : 64)) return false;
                }
            }
        }
    }

    uint32_t log2_max_frame_num_minus4 = 0;
    uint32_t pic_order_cnt_type = 0;
    if (!br.ReadUE(log2_max_frame_num_minus4)) return false;
    if (!br.ReadUE(pic_order_cnt_type)) return false;
    if (pic_order_cnt_type == 0) {
        uint32_t log2_max_poc_lsb_minus4 = 0;
        if (!br.ReadUE(log2_max_poc_lsb_minus4)) return false;
    } else if (pic_order_cnt_type == 1) {
        uint32_t delta_pic_order_always_zero_flag = 0;
        int32_t offset_for_non_ref_pic = 0;
        int32_t offset_for_top_to_bottom_field = 0;
        uint32_t num_ref_frames_in_poc_cycle = 0;
        if (!br.ReadBit(delta_pic_order_always_zero_flag)) return false;
        if (!br.ReadSE(offset_for_non_ref_pic)) return false;
        if (!br.ReadSE(offset_for_top_to_bottom_field)) return false;
        if (!br.ReadUE(num_ref_frames_in_poc_cycle)) return false;
        if (num_ref_frames_in_poc_cycle > 256) return false;
        for (uint32_t i = 0; i < num_ref_frames_in_poc_cycle; ++i) {
            int32_t offset = 0;
            if (!br.ReadSE(offset)) return false;
        }
    }

    uint32_t max_num_ref_frames = 0;
    uint32_t gaps_in_frame_num_allowed = 0;
    uint32_t pic_width_in_mbs_minus1 = 0;
    uint32_t pic_height_in_map_units_minus1 = 0;
    uint32_t frame_mbs_only_flag = 0;
    if (!br.ReadUE(max_num_ref_frames)) return false;
    if (!br.ReadBit(gaps_in_frame_num_allowed)) return false;
    if (!br.ReadUE(pic_width_in_mbs_minus1)) return false;
    if (!br.ReadUE(pic_height_in_map_units_minus1)) return false;
    if (!br.ReadBit(frame_mbs_only_flag)) return false;
    if (!frame_mbs_only_flag) {
        uint32_t mb_adaptive_frame_field_flag = 0;
        if (!br.ReadBit(mb_adaptive_frame_field_flag)) return false;
    }
    uint32_t direct_8x8_inference_flag = 0;
    uint32_t frame_cropping_flag = 0;
    if (!br.ReadBit(direct_8x8_inference_flag)) return false;
    if (!br.ReadBit(frame_cropping_flag)) return false;

    uint32_t crop_left = 0, crop_right = 0, crop_top = 0, crop_bottom = 0;
    if (frame_cropping_flag) {
        if (!br.ReadUE(crop_left)) return false;
        if (!br.ReadUE(crop_right)) return false;
        if (!br.ReadUE(crop_top)) return false;
        if (!br.ReadUE(crop_bottom)) return false;
    }

    uint32_t coded_w = (pic_width_in_mbs_minus1 + 1u) * 16u;
    uint32_t coded_h = (2u - frame_mbs_only_flag) * (pic_height_in_map_units_minus1 + 1u) * 16u;

    uint32_t chroma_array_type = (separate_colour_plane_flag == 0) ? chroma_format_idc : 0;
    uint32_t crop_unit_x = 1;
    uint32_t crop_unit_y = 2u - frame_mbs_only_flag;
    if (chroma_array_type == 1) {
        crop_unit_x = 2;
        crop_unit_y = 2u * (2u - frame_mbs_only_flag);
    } else if (chroma_array_type == 2) {
        crop_unit_x = 2;
        crop_unit_y = 2u - frame_mbs_only_flag;
    }

    uint32_t dx = (crop_left + crop_right) * crop_unit_x;
    uint32_t dy = (crop_top + crop_bottom) * crop_unit_y;
    if (dx >= coded_w || dy >= coded_h) return false;

    uint32_t final_w = coded_w - dx;
    uint32_t final_h = coded_h - dy;
    if (final_w < 64 || final_h < 64 || final_w > 16384 || final_h > 16384) return false;

    out_w = final_w;
    out_h = final_h;
    return true;
}

// Tracks client-requested per-stream resolutions across the Host connect-time VDD transition.
// Prevents a connect-time ClientResolutionRequest (e.g. 3840x2160) that arrives while MttVDD is
// still starting up from failing against a 1080p physical monitor and being permanently lost.
class PendingClientResolutionTracker {
public:
    static constexpr size_t kMaxStreams = 4;

    void Record(uint8_t stream_id, uint32_t width, uint32_t height) {
        if (stream_id >= kMaxStreams || width < 480 || height < 480 || width > 8192 || height > 8192) {
            return;
        }
        std::lock_guard<std::mutex> lk(mu_);
        reqs_[stream_id] = { width, height };
    }

    void Clear() {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& r : reqs_) r = { 0u, 0u };
    }

    std::pair<uint32_t, uint32_t> Get(uint8_t stream_id) const {
        if (stream_id >= kMaxStreams) return { 0u, 0u };
        std::lock_guard<std::mutex> lk(mu_);
        return reqs_[stream_id];
    }

    std::vector<std::pair<uint8_t, std::pair<uint32_t, uint32_t>>> SnapshotAll() const {
        std::lock_guard<std::mutex> lk(mu_);
        std::vector<std::pair<uint8_t, std::pair<uint32_t, uint32_t>>> out;
        for (size_t i = 0; i < kMaxStreams; ++i) {
            if (reqs_[i].first >= 480 && reqs_[i].second >= 480) {
                out.push_back({ static_cast<uint8_t>(i), reqs_[i] });
            }
        }
        return out;
    }

    void SetVirtualSetupInProgress(bool active) {
        virtual_setup_in_progress_.store(active, std::memory_order_release);
    }

    bool IsVirtualSetupInProgress() const {
        return virtual_setup_in_progress_.load(std::memory_order_acquire);
    }

    // Returns true if applying a ClientResolutionRequest immediately would target physical monitors
    // instead of the virtual displays currently being provisioned for an RDP_LOGON session.
    bool ShouldDeferImmediateApply(bool is_rdp_session_active, bool virtual_only_detached) const {
        if (virtual_setup_in_progress_.load(std::memory_order_acquire)) {
            return true;
        }
        if (is_rdp_session_active && !virtual_only_detached) {
            return true;
        }
        return false;
    }

private:
    mutable std::mutex mu_;
    std::array<std::pair<uint32_t, uint32_t>, kMaxStreams> reqs_{};
    std::atomic<bool> virtual_setup_in_progress_{false};
};

} // namespace omni::common
