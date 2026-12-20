// The SPS is parsed exactly as far as the colour fields of its VUI (H.264 7.3.2.1.1 and
// E.1.1; H.265 7.3.2.2.1 and E.2.1) and no further. Both standards put aspect ratio, overscan
// and the video signal type at the head of vui_parameters() with the same syntax, so one
// routine serves both codecs once the codec-specific part of the SPS has been walked.
//
// A rewrite replaces one run of bits, the "owned" fields, and copies every other bit of the
// RBSP as it was: the bits before, then the bits after up to rbsp_stop_one_bit, then a fresh
// stop bit and alignment. The owned run is the video signal type when the SPS has a VUI, and
// vui_parameters_present_flag when it has none (it becomes 1 followed by a VUI that holds only
// the signal type). Strict parsing is the safety net: an SPS that cannot be walked exactly is
// refused rather than patched, because a damaged SPS makes the whole file unplayable.
#include "spscolour/spscolour.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <utility>

namespace spscolour {

namespace {

// Short-term reference picture sets refer to pictures in the decoded picture buffer, which
// holds at most 16 (MaxDpbSize, H.265 A.4.2); more delta POCs than that cannot be valid.
constexpr std::uint32_t kMaxDeltaPocs = 16;

// --- NAL units in a byte stream -------------------------------------------------------------

// A NAL unit's bytes, without its start code and without any zero bytes that follow it.
struct NalRange {
    std::size_t begin = 0;
    std::size_t end = 0;
};

// Walks a byte stream (H.264 / H.265 annex B). A NAL unit runs from just after 00 00 01 to the
// next 00 00 00 or 00 00 01, neither of which may occur inside one; everything else (leading
// zeros, start codes, trailing zeros) lies between units and is the caller's to copy.
class NalScanner {
public:
    explicit NalScanner(std::span<const std::uint8_t> stream) : s_(stream) { pos_ = findStartCode(0); }

    bool next(NalRange& nal) {
        if (pos_ >= s_.size()) return false;
        const std::size_t begin = pos_ + 3;
        std::size_t end = begin;
        while (end < s_.size() && !(end + 2 < s_.size() && s_[end] == 0 && s_[end + 1] == 0 && s_[end + 2] <= 1)) {
            ++end;
        }
        std::size_t last = end;
        // Only at the end of the stream can a unit appear to end in zero bytes; they are
        // trailing_zero_8bits, not part of it.
        while (last > begin && s_[last - 1] == 0) --last;
        nal = {begin, last};
        pos_ = findStartCode(end);
        return true;
    }

private:
    // The index of the next 00 00 01 at or after `from`, or the stream size.
    std::size_t findStartCode(std::size_t from) const {
        for (std::size_t i = from; i + 2 < s_.size(); ++i) {
            if (s_[i] == 0 && s_[i + 1] == 0 && s_[i + 2] == 1) return i;
        }
        return s_.size();
    }

    std::span<const std::uint8_t> s_;
    std::size_t pos_ = 0;
};

int nalType(VideoCodec codec, std::span<const std::uint8_t> nal) {
    if (nal.empty()) return -1;
    return codec == VideoCodec::H264 ? (nal[0] & 0x1F) : ((nal[0] >> 1) & 0x3F);
}

bool isSps(VideoCodec codec, std::span<const std::uint8_t> nal) {
    const int type = nalType(codec, nal);
    if (codec == VideoCodec::H264) return type == 7;
    // A unit too short to hold nuh_layer_id is still taken as an SPS, so that it is refused
    // as truncated instead of being passed over.
    if (type != 33) return false;
    return nal.size() < 2 || (((nal[0] & 1) << 5) | (nal[1] >> 3)) == 0;
}

bool isVcl(VideoCodec codec, std::span<const std::uint8_t> nal) {
    const int type = nalType(codec, nal);
    if (codec == VideoCodec::H264) return type >= 1 && type <= 5;
    return type >= 0 && type <= 31;
}

// --- Bits ---------------------------------------------------------------------------------

// Reads an RBSP up to `limitBits` (the position of rbsp_stop_one_bit). The first error is
// kept; after it every read returns 0, so a parse can run on and be checked once at the end
// (every loop it drives is bounded by values checked against the standard's limits).
class BitReader {
public:
    BitReader(std::span<const std::uint8_t> bytes, std::size_t limitBits) : bytes_(bytes), limit_(limitBits) {}

    std::uint32_t u(int bits, const char* what) {
        if (failed()) return 0;
        if (limit_ - pos_ < static_cast<std::size_t>(bits)) {
            fail(std::string("ends early, in ") + what);
            return 0;
        }
        std::uint32_t value = 0;
        for (int i = 0; i < bits; ++i) {
            value = (value << 1) | ((bytes_[pos_ >> 3] >> (7 - (pos_ & 7))) & 1u);
            ++pos_;
        }
        return value;
    }

    bool flag(const char* what) { return u(1, what) != 0; }

    void skip(std::size_t bits, const char* what) {
        if (failed()) return;
        if (limit_ - pos_ < bits) {
            fail(std::string("ends early, in ") + what);
            return;
        }
        pos_ += bits;
    }

    // ue(v), H.264 / H.265 9.1/9.2. Values are at most 2^32 - 2, so a code has at most 31
    // leading zeros.
    std::uint32_t ue(const char* what) {
        int zeros = 0;
        while (!failed() && u(1, what) == 0) {
            if (failed()) return 0;
            if (++zeros > 31) {
                fail(std::string("exp-Golomb code longer than 32 bits, in ") + what);
                return 0;
            }
        }
        if (failed()) return 0;
        const std::uint64_t rest = zeros == 0 ? 0 : u(zeros, what);
        return static_cast<std::uint32_t>((std::uint64_t{1} << zeros) - 1 + rest);
    }

    std::uint32_t ue(const char* what, std::uint32_t max) {
        const std::uint32_t value = ue(what);
        if (!failed() && value > max) outOfRange(what, value, max);
        return value;
    }

    std::int64_t se(const char* what) {
        const std::uint32_t k = ue(what);
        return (k & 1) != 0 ? static_cast<std::int64_t>(k / 2) + 1 : -static_cast<std::int64_t>(k / 2);
    }

    std::int64_t se(const char* what, std::int64_t min, std::int64_t max) {
        const std::int64_t value = se(what);
        if (!failed() && (value < min || value > max)) {
            fail(std::string(what) + " is " + std::to_string(value) + ", outside " + std::to_string(min) + ".." +
                 std::to_string(max));
        }
        return value;
    }

    void outOfRange(const char* what, std::uint64_t value, std::uint64_t max) {
        fail(std::string(what) + " is " + std::to_string(value) + ", more than the " + std::to_string(max) +
             " the standard allows");
    }

    void fail(std::string message) {
        if (!failed()) error_ = std::move(message);
    }

    bool failed() const { return !error_.empty(); }
    const std::string& error() const { return error_; }
    std::size_t position() const { return pos_; }

private:
    std::span<const std::uint8_t> bytes_;
    std::size_t limit_;
    std::size_t pos_ = 0;
    std::string error_;
};

class BitWriter {
public:
    void put(std::uint32_t value, int bits) {
        for (int i = bits - 1; i >= 0; --i) putBit(((value >> i) & 1u) != 0);
    }

    // Copies bits [from, to) of `bytes`.
    void copy(std::span<const std::uint8_t> bytes, std::size_t from, std::size_t to) {
        for (std::size_t p = from; p < to; ++p) putBit(((bytes[p >> 3] >> (7 - (p & 7))) & 1u) != 0);
    }

    // rbsp_trailing_bits(): the stop bit, then zero bits to the byte boundary.
    void trailingBits() {
        putBit(true);
        while (bits_ % 8 != 0) putBit(false);
    }

    const std::vector<std::uint8_t>& bytes() const { return bytes_; }

private:
    void putBit(bool bit) {
        if (bits_ % 8 == 0) bytes_.push_back(0);
        if (bit) bytes_.back() = static_cast<std::uint8_t>(bytes_.back() | (0x80u >> (bits_ % 8)));
        ++bits_;
    }

    std::vector<std::uint8_t> bytes_;
    std::size_t bits_ = 0;
};

// --- The SPS ------------------------------------------------------------------------------

struct SpsLayout {
    std::size_t headerBytes = 0;
    std::vector<std::uint8_t> rbsp;  // emulation prevention bytes removed
    std::size_t payloadBits = 0;     // bits before rbsp_stop_one_bit
    // Bits [ownedBegin, ownedEnd) of the RBSP are what a rewrite replaces (see the top).
    std::size_t ownedBegin = 0;
    std::size_t ownedEnd = 0;
    SpsColourInfo info;
};

// Removes emulation prevention bytes (H.264 7.4.1, H.265 7.4.2), refusing what a conforming
// NAL unit cannot hold, so that putting them back gives the original bytes.
bool unescape(std::span<const std::uint8_t> payload, std::vector<std::uint8_t>& rbsp, std::string& error) {
    rbsp.clear();
    rbsp.reserve(payload.size());
    int zeros = 0;
    for (std::size_t i = 0; i < payload.size(); ++i) {
        const std::uint8_t byte = payload[i];
        if (zeros >= 2 && byte <= 3) {
            if (byte != 3) {
                error = "holds the forbidden byte sequence 00 00 0" + std::to_string(byte);
                return false;
            }
            if (i + 1 < payload.size() && payload[i + 1] > 3) {
                error = "holds an emulation prevention byte followed by a byte above 3";
                return false;
            }
            zeros = 0;
            continue;
        }
        rbsp.push_back(byte);
        zeros = byte == 0 ? zeros + 1 : 0;
    }
    return true;
}

// The fields both codecs share at the head of vui_parameters(), from
// vui_parameters_present_flag up to and including the colour description.
void parseVuiColour(VideoCodec codec, BitReader& r, SpsLayout& layout) {
    const std::size_t vuiFlagAt = r.position();
    layout.info.hasVui = r.flag("vui_parameters_present_flag");
    if (!layout.info.hasVui) {
        layout.ownedBegin = vuiFlagAt;
        layout.ownedEnd = r.position();
        return;
    }
    if (r.flag("aspect_ratio_info_present_flag")) {
        constexpr std::uint32_t kExtendedSar = 255;
        if (r.u(8, "aspect_ratio_idc") == kExtendedSar) {
            r.u(16, "sar_width");
            r.u(16, "sar_height");
        }
    }
    if (r.flag("overscan_info_present_flag")) r.u(1, "overscan_appropriate_flag");
    layout.ownedBegin = r.position();
    layout.info.hasVideoSignalType = r.flag("video_signal_type_present_flag");
    if (layout.info.hasVideoSignalType) {
        layout.info.videoFormat = static_cast<int>(r.u(3, "video_format"));
        layout.info.description.fullRange = r.flag("video_full_range_flag");
        layout.info.hasColourDescription = r.flag("colour_description_present_flag");
        if (layout.info.hasColourDescription) {
            layout.info.description.primaries = static_cast<int>(r.u(8, "colour_primaries"));
            layout.info.description.transfer = static_cast<int>(r.u(8, "transfer_characteristics"));
            layout.info.description.matrix =
                static_cast<int>(r.u(8, codec == VideoCodec::H264 ? "matrix_coefficients" : "matrix_coeffs"));
        }
    }
    layout.ownedEnd = r.position();
}

// scaling_list(), H.264 7.3.2.1.1.1. Only delta_scale is coded; its count depends on the
// values, which is why the list has to be decoded at all.
void skipAvcScalingList(BitReader& r, int size) {
    int lastScale = 8;
    int nextScale = 8;
    for (int j = 0; j < size && !r.failed(); ++j) {
        if (nextScale != 0) {
            const auto delta = static_cast<int>(r.se("delta_scale", -128, 127));
            nextScale = (lastScale + delta + 256) % 256;
        }
        lastScale = nextScale == 0 ? lastScale : nextScale;
    }
}

bool avcProfileHasChromaInfo(std::uint32_t profile) {
    constexpr std::array<std::uint32_t, 13> kProfiles = {100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135};
    for (std::uint32_t p : kProfiles) {
        if (p == profile) return true;
    }
    return false;
}

// seq_parameter_set_data(), H.264 7.3.2.1.1, up to the colour description.
void parseAvcSps(BitReader& r, SpsLayout& layout) {
    const std::uint32_t profile = r.u(8, "profile_idc");
    r.skip(8, "constraint_set flags");
    r.u(8, "level_idc");
    r.ue("seq_parameter_set_id", 31);
    if (avcProfileHasChromaInfo(profile)) {
        const std::uint32_t chromaFormat = r.ue("chroma_format_idc", 3);
        if (chromaFormat == 3) r.flag("separate_colour_plane_flag");
        r.ue("bit_depth_luma_minus8", 6);
        r.ue("bit_depth_chroma_minus8", 6);
        r.flag("qpprime_y_zero_transform_bypass_flag");
        if (r.flag("seq_scaling_matrix_present_flag")) {
            const int lists = chromaFormat != 3 ? 8 : 12;
            for (int i = 0; i < lists && !r.failed(); ++i) {
                if (r.flag("seq_scaling_list_present_flag")) skipAvcScalingList(r, i < 6 ? 16 : 64);
            }
        }
    }
    r.ue("log2_max_frame_num_minus4", 12);
    const std::uint32_t pocType = r.ue("pic_order_cnt_type", 2);
    if (pocType == 0) {
        r.ue("log2_max_pic_order_cnt_lsb_minus4", 12);
    } else if (pocType == 1) {
        r.flag("delta_pic_order_always_zero_flag");
        r.se("offset_for_non_ref_pic");
        r.se("offset_for_top_to_bottom_field");
        const std::uint32_t cycle = r.ue("num_ref_frames_in_pic_order_cnt_cycle", 255);
        for (std::uint32_t i = 0; i < cycle && !r.failed(); ++i) r.se("offset_for_ref_frame");
    }
    r.ue("max_num_ref_frames");
    r.flag("gaps_in_frame_num_value_allowed_flag");
    r.ue("pic_width_in_mbs_minus1");
    r.ue("pic_height_in_map_units_minus1");
    if (!r.flag("frame_mbs_only_flag")) r.flag("mb_adaptive_frame_field_flag");
    r.flag("direct_8x8_inference_flag");
    if (r.flag("frame_cropping_flag")) {
        r.ue("frame_crop_left_offset");
        r.ue("frame_crop_right_offset");
        r.ue("frame_crop_top_offset");
        r.ue("frame_crop_bottom_offset");
    }
    parseVuiColour(VideoCodec::H264, r, layout);
}

// profile_tier_level(1, maxNumSubLayersMinus1), H.265 7.3.3. Nothing in it is needed, but
// the sub-layer flags decide its length.
void skipHevcProfileTierLevel(BitReader& r, std::uint32_t maxSubLayersMinus1) {
    // general_profile_space .. general_level_idc: 2 + 1 + 5 + 32 + 4 + 43 + 1 + 8 bits.
    r.skip(96, "general profile, tier and level");
    std::array<bool, 8> profilePresent{};
    std::array<bool, 8> levelPresent{};
    for (std::uint32_t i = 0; i < maxSubLayersMinus1; ++i) {
        profilePresent[i] = r.flag("sub_layer_profile_present_flag");
        levelPresent[i] = r.flag("sub_layer_level_present_flag");
    }
    if (maxSubLayersMinus1 > 0) r.skip(2 * (8 - maxSubLayersMinus1), "reserved_zero_2bits");
    for (std::uint32_t i = 0; i < maxSubLayersMinus1; ++i) {
        // sub_layer_profile_space .. sub_layer_inbld_flag: 2 + 1 + 5 + 32 + 4 + 43 + 1 bits.
        if (profilePresent[i]) r.skip(88, "sub-layer profile");
        if (levelPresent[i]) r.skip(8, "sub_layer_level_idc");
    }
}

// scaling_list_data(), H.265 7.3.4.
void skipHevcScalingListData(BitReader& r) {
    for (int sizeId = 0; sizeId < 4; ++sizeId) {
        for (int matrixId = 0; matrixId < 6 && !r.failed(); matrixId += sizeId == 3 ? 3 : 1) {
            if (!r.flag("scaling_list_pred_mode_flag")) {
                r.ue("scaling_list_pred_matrix_id_delta",
                     static_cast<std::uint32_t>(sizeId == 3 ? matrixId / 3 : matrixId));
                continue;
            }
            const int coefficients = std::min(64, 1 << (4 + (sizeId << 1)));
            if (sizeId > 1) r.se("scaling_list_dc_coef_minus8", -7, 247);
            for (int i = 0; i < coefficients && !r.failed(); ++i) r.se("scaling_list_delta_coef", -128, 127);
        }
    }
}

// The delta POCs of one short-term reference picture set: S0 (before the current picture,
// negative) and S1 (after, positive), in the order of H.265 7.4.8.
struct ShortTermRps {
    std::vector<std::int32_t> s0;
    std::vector<std::int32_t> s1;
};

// st_ref_pic_set(stRpsIdx), H.265 7.3.7, as it appears in the SPS (so RefRpsIdx is always
// stRpsIdx - 1). An inter-predicted set codes one flag pair per delta POC of the set it is
// predicted from, so the delta POCs of every set have to be derived (equations 7-61, 7-62).
ShortTermRps parseHevcShortTermRps(BitReader& r, const std::vector<ShortTermRps>& earlier) {
    ShortTermRps set;
    const bool interPrediction = !earlier.empty() && r.flag("inter_ref_pic_set_prediction_flag");
    if (!interPrediction) {
        const std::uint32_t negatives = r.ue("num_negative_pics", kMaxDeltaPocs);
        const std::uint32_t positives =
            r.ue("num_positive_pics", kMaxDeltaPocs - std::min(negatives, kMaxDeltaPocs));
        std::int32_t poc = 0;
        for (std::uint32_t i = 0; i < negatives && !r.failed(); ++i) {
            poc -= static_cast<std::int32_t>(r.ue("delta_poc_s0_minus1", 32767)) + 1;
            r.flag("used_by_curr_pic_s0_flag");
            set.s0.push_back(poc);
        }
        poc = 0;
        for (std::uint32_t i = 0; i < positives && !r.failed(); ++i) {
            poc += static_cast<std::int32_t>(r.ue("delta_poc_s1_minus1", 32767)) + 1;
            r.flag("used_by_curr_pic_s1_flag");
            set.s1.push_back(poc);
        }
        return set;
    }

    const ShortTermRps& ref = earlier.back();
    const bool negative = r.flag("delta_rps_sign");
    const std::int32_t magnitude = static_cast<std::int32_t>(r.ue("abs_delta_rps_minus1", 32767)) + 1;
    const std::int32_t deltaRps = negative ? -magnitude : magnitude;
    const std::size_t refCount = ref.s0.size() + ref.s1.size();
    // useDelta[j] for j in 0..NumDeltaPocs[RefRpsIdx]; the last entry stands for the
    // reference picture itself.
    std::vector<bool> useDelta(refCount + 1, true);
    for (std::size_t j = 0; j <= refCount && !r.failed(); ++j) {
        if (!r.flag("used_by_curr_pic_flag")) useDelta[j] = r.flag("use_delta_flag");
    }
    if (r.failed()) return set;

    const std::size_t refNegatives = ref.s0.size();
    for (std::size_t k = ref.s1.size(); k-- > 0;) {
        const std::int32_t dPoc = ref.s1[k] + deltaRps;
        if (dPoc < 0 && useDelta[refNegatives + k]) set.s0.push_back(dPoc);
    }
    if (deltaRps < 0 && useDelta[refCount]) set.s0.push_back(deltaRps);
    for (std::size_t k = 0; k < ref.s0.size(); ++k) {
        const std::int32_t dPoc = ref.s0[k] + deltaRps;
        if (dPoc < 0 && useDelta[k]) set.s0.push_back(dPoc);
    }
    for (std::size_t k = ref.s0.size(); k-- > 0;) {
        const std::int32_t dPoc = ref.s0[k] + deltaRps;
        if (dPoc > 0 && useDelta[k]) set.s1.push_back(dPoc);
    }
    if (deltaRps > 0 && useDelta[refCount]) set.s1.push_back(deltaRps);
    for (std::size_t k = 0; k < ref.s1.size(); ++k) {
        const std::int32_t dPoc = ref.s1[k] + deltaRps;
        if (dPoc > 0 && useDelta[refNegatives + k]) set.s1.push_back(dPoc);
    }
    if (set.s0.size() + set.s1.size() > kMaxDeltaPocs) {
        r.outOfRange("the number of delta POCs of a predicted short-term reference picture set",
                     set.s0.size() + set.s1.size(), kMaxDeltaPocs);
    }
    return set;
}

// seq_parameter_set_rbsp(), H.265 7.3.2.2.1, up to the colour description.
void parseHevcSps(BitReader& r, SpsLayout& layout) {
    r.u(4, "sps_video_parameter_set_id");
    const std::uint32_t maxSubLayersMinus1 = r.u(3, "sps_max_sub_layers_minus1");
    if (maxSubLayersMinus1 > 6) r.outOfRange("sps_max_sub_layers_minus1", maxSubLayersMinus1, 6);
    r.flag("sps_temporal_id_nesting_flag");
    if (r.failed()) return;
    skipHevcProfileTierLevel(r, maxSubLayersMinus1);
    r.ue("sps_seq_parameter_set_id", 15);
    if (r.ue("chroma_format_idc", 3) == 3) r.flag("separate_colour_plane_flag");
    r.ue("pic_width_in_luma_samples");
    r.ue("pic_height_in_luma_samples");
    if (r.flag("conformance_window_flag")) {
        r.ue("conf_win_left_offset");
        r.ue("conf_win_right_offset");
        r.ue("conf_win_top_offset");
        r.ue("conf_win_bottom_offset");
    }
    r.ue("bit_depth_luma_minus8", 8);
    r.ue("bit_depth_chroma_minus8", 8);
    const std::uint32_t pocLsbBits = r.ue("log2_max_pic_order_cnt_lsb_minus4", 12) + 4;
    const bool orderingForEachLayer = r.flag("sps_sub_layer_ordering_info_present_flag");
    for (std::uint32_t i = orderingForEachLayer ? 0 : maxSubLayersMinus1; i <= maxSubLayersMinus1 && !r.failed();
         ++i) {
        r.ue("sps_max_dec_pic_buffering_minus1");
        r.ue("sps_max_num_reorder_pics");
        r.ue("sps_max_latency_increase_plus1");
    }
    r.ue("log2_min_luma_coding_block_size_minus3");
    r.ue("log2_diff_max_min_luma_coding_block_size");
    r.ue("log2_min_luma_transform_block_size_minus2");
    r.ue("log2_diff_max_min_luma_transform_block_size");
    r.ue("max_transform_hierarchy_depth_inter");
    r.ue("max_transform_hierarchy_depth_intra");
    if (r.flag("scaling_list_enabled_flag") && r.flag("sps_scaling_list_data_present_flag")) {
        skipHevcScalingListData(r);
    }
    r.flag("amp_enabled_flag");
    r.flag("sample_adaptive_offset_enabled_flag");
    if (r.flag("pcm_enabled_flag")) {
        r.u(4, "pcm_sample_bit_depth_luma_minus1");
        r.u(4, "pcm_sample_bit_depth_chroma_minus1");
        r.ue("log2_min_pcm_luma_coding_block_size_minus3");
        r.ue("log2_diff_max_min_pcm_luma_coding_block_size");
        r.flag("pcm_loop_filter_disabled_flag");
    }
    constexpr std::uint32_t kMaxShortTermSets = 64;
    const std::uint32_t shortTermSets = r.ue("num_short_term_ref_pic_sets", kMaxShortTermSets);
    std::vector<ShortTermRps> sets;
    for (std::uint32_t i = 0; i < shortTermSets && !r.failed(); ++i) sets.push_back(parseHevcShortTermRps(r, sets));
    if (r.flag("long_term_ref_pics_present_flag")) {
        constexpr std::uint32_t kMaxLongTermPics = 32;
        const std::uint32_t longTerm = r.ue("num_long_term_ref_pics_sps", kMaxLongTermPics);
        for (std::uint32_t i = 0; i < longTerm && !r.failed(); ++i) {
            r.u(static_cast<int>(pocLsbBits), "lt_ref_pic_poc_lsb_sps");
            r.flag("used_by_curr_pic_lt_sps_flag");
        }
    }
    r.flag("sps_temporal_mvp_enabled_flag");
    r.flag("strong_intra_smoothing_enabled_flag");
    parseVuiColour(VideoCodec::HEVC, r, layout);
}

// Parses one SPS NAL unit (header included) far enough to know where its colour fields are.
bool parseSps(VideoCodec codec, std::span<const std::uint8_t> nal, SpsLayout& layout, std::string& error) {
    layout = SpsLayout{};
    layout.headerBytes = codec == VideoCodec::H264 ? 1 : 2;
    if (nal.size() <= layout.headerBytes) {
        error = "ends early, in the NAL unit header";
        return false;
    }
    if ((nal[0] & 0x80) != 0) {
        error = "has forbidden_zero_bit set";
        return false;
    }
    // A zero nuh_temporal_id_plus1 is forbidden, and would also let the header end in a
    // zero byte, which the emulation prevention of the payload does not account for.
    if (codec == VideoCodec::HEVC && (nal[1] & 0x07) == 0) {
        error = "has nuh_temporal_id_plus1 0";
        return false;
    }
    if (!unescape(nal.subspan(layout.headerBytes), layout.rbsp, error)) return false;

    // rbsp_stop_one_bit is the last 1 bit, and only alignment zeros may follow it.
    if (layout.rbsp.empty() || layout.rbsp.back() == 0) {
        error = "has no rbsp_trailing_bits in its last byte";
        return false;
    }
    int zerosAfterStop = 0;
    while (((layout.rbsp.back() >> zerosAfterStop) & 1) == 0) ++zerosAfterStop;
    layout.payloadBits = layout.rbsp.size() * 8 - static_cast<std::size_t>(zerosAfterStop) - 1;

    BitReader r(layout.rbsp, layout.payloadBits);
    if (codec == VideoCodec::H264) {
        parseAvcSps(r, layout);
    } else {
        parseHevcSps(r, layout);
    }
    if (r.failed()) {
        error = r.error();
        return false;
    }
    return true;
}

// The video signal type with both presence flags set.
void writeSignalType(BitWriter& w, int videoFormat, const ColourDescription& d) {
    w.put(1, 1);  // video_signal_type_present_flag
    w.put(static_cast<std::uint32_t>(videoFormat), 3);
    w.put(d.fullRange ? 1 : 0, 1);
    w.put(1, 1);  // colour_description_present_flag
    w.put(static_cast<std::uint32_t>(d.primaries), 8);
    w.put(static_cast<std::uint32_t>(d.transfer), 8);
    w.put(static_cast<std::uint32_t>(d.matrix), 8);
}

// Appends the NAL unit `nal`, whose SPS is described by `layout`, carrying `d`.
void appendRewrittenSps(VideoCodec codec, std::span<const std::uint8_t> nal, const SpsLayout& layout,
                        const ColourDescription& d, std::vector<std::uint8_t>& out) {
    const SpsColourInfo& info = layout.info;
    if (info.hasVideoSignalType && info.hasColourDescription && info.description == d) {
        out.insert(out.end(), nal.begin(), nal.end());
        return;
    }

    BitWriter w;
    w.copy(layout.rbsp, 0, layout.ownedBegin);
    if (info.hasVui) {
        writeSignalType(w, info.videoFormat, d);
    } else {
        w.put(1, 1);  // vui_parameters_present_flag
        w.put(0, 1);  // aspect_ratio_info_present_flag
        w.put(0, 1);  // overscan_info_present_flag
        writeSignalType(w, info.videoFormat, d);
        if (codec == VideoCodec::H264) {
            // chroma_loc_info_present_flag, timing_info_present_flag,
            // nal_hrd_parameters_present_flag, vcl_hrd_parameters_present_flag,
            // pic_struct_present_flag, bitstream_restriction_flag
            w.put(0, 6);
        } else {
            // chroma_loc_info_present_flag, neutral_chroma_indication_flag, field_seq_flag,
            // frame_field_info_present_flag, default_display_window_flag,
            // vui_timing_info_present_flag, bitstream_restriction_flag
            w.put(0, 7);
        }
    }
    w.copy(layout.rbsp, layout.ownedEnd, layout.payloadBits);
    w.trailingBits();

    out.insert(out.end(), nal.begin(), nal.begin() + static_cast<std::ptrdiff_t>(layout.headerBytes));
    int zeros = 0;
    for (std::uint8_t byte : w.bytes()) {
        if (zeros >= 2 && byte <= 3) {
            out.push_back(3);  // emulation_prevention_three_byte
            zeros = 0;
        }
        out.push_back(byte);
        zeros = byte == 0 ? zeros + 1 : 0;
    }
}

const char* codecName(VideoCodec codec) { return codec == VideoCodec::H264 ? "H.264" : "HEVC"; }

std::string spsError(VideoCodec codec, std::size_t offset, const std::string& reason) {
    return std::string(codecName(codec)) + " SPS at byte " + std::to_string(offset) + " " + reason;
}

bool isCodePoint(int value) { return value >= 0 && value <= 255; }

}  // namespace

bool readSpsColour(VideoCodec codec, std::span<const std::uint8_t> stream, SpsColourInfo& info, std::string& error) {
    error.clear();
    NalScanner scanner(stream);
    NalRange range;
    while (scanner.next(range)) {
        const auto nal = stream.subspan(range.begin, range.end - range.begin);
        if (!isSps(codec, nal)) continue;
        SpsLayout layout;
        std::string reason;
        if (!parseSps(codec, nal, layout, reason)) {
            error = spsError(codec, range.begin, reason);
            return false;
        }
        info = layout.info;
        return true;
    }
    error = std::string("no ") + codecName(codec) + " sequence parameter set in the stream";
    return false;
}

bool rewriteSpsColour(VideoCodec codec, std::span<const std::uint8_t> stream, const ColourDescription& description,
                      std::vector<std::uint8_t>& out, std::string& error) {
    error.clear();
    if (!isCodePoint(description.primaries) || !isCodePoint(description.transfer) ||
        !isCodePoint(description.matrix)) {
        out.clear();
        error = "colour description " + toString(description) + " has a code point outside 0..255";
        return false;
    }
    // Built aside, so that `stream` may point into `out`.
    std::vector<std::uint8_t> result;
    result.reserve(stream.size() + 64);
    std::size_t copied = 0;
    NalScanner scanner(stream);
    NalRange range;
    while (scanner.next(range)) {
        const auto nal = stream.subspan(range.begin, range.end - range.begin);
        if (!isSps(codec, nal)) continue;
        SpsLayout layout;
        std::string reason;
        if (!parseSps(codec, nal, layout, reason)) {
            out.clear();
            error = spsError(codec, range.begin, reason);
            return false;
        }
        result.insert(result.end(), stream.begin() + static_cast<std::ptrdiff_t>(copied),
                      stream.begin() + static_cast<std::ptrdiff_t>(range.begin));
        appendRewrittenSps(codec, nal, layout, description, result);
        copied = range.end;
    }
    result.insert(result.end(), stream.begin() + static_cast<std::ptrdiff_t>(copied), stream.end());
    out = std::move(result);
    return true;
}

bool containsSps(VideoCodec codec, std::span<const std::uint8_t> stream) {
    NalScanner scanner(stream);
    NalRange range;
    while (scanner.next(range)) {
        const auto nal = stream.subspan(range.begin, range.end - range.begin);
        if (isSps(codec, nal)) return true;
        if (isVcl(codec, nal)) return false;
    }
    return false;
}

}  // namespace spscolour

namespace spscolour {

std::string toString(const ColourDescription& description) {
    return "primaries " + std::to_string(description.primaries) + ", transfer " +
           std::to_string(description.transfer) + ", matrix " + std::to_string(description.matrix) + ", " +
           (description.fullRange ? "full" : "limited") + " range";
}

}  // namespace spscolour
