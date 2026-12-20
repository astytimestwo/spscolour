// Tests of the SPS colour reader and rewriter on parameter sets taken from real encoders.
//
// Nothing a test expects of a sample comes from this project's parser. The colour fields of
// each SPS, and the bit positions of the fields a rewrite owns, are what FFmpeg's
// trace_headers bitstream filter printed for it; a rewrite is then checked bit for bit with
// the small independent reader below. Where an encoder could not be made to write a syntax
// branch, the sample was built from a real SPS by changing only that branch, and FFmpeg read
// the result with every other field unchanged.
#include <algorithm>
#include <array>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "spscolour/spscolour.h"
#include "test_harness.h"

// Like CHECK, with a message built at run time, so that a failure names the sample.
#define CHECK_THAT(cond, what) ctx.check(static_cast<bool>(cond), (what), __FILE__, __LINE__)

namespace spscolour::test {

namespace {

using Bytes = std::vector<std::uint8_t>;
using ByteSpan = std::span<const std::uint8_t>;

// The samples are written in hex so that they read the same as FFmpeg's and a hex dump's output.
Bytes hexBytes(std::string_view hex) {
    const auto nibble = [](char c) {
        return static_cast<std::uint8_t>(c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10);
    };
    Bytes bytes;
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
        bytes.push_back(static_cast<std::uint8_t>(nibble(hex[i]) << 4 | nibble(hex[i + 1])));
    }
    return bytes;
}

Bytes concat(std::initializer_list<ByteSpan> parts) {
    Bytes out;
    for (ByteSpan part : parts) out.insert(out.end(), part.begin(), part.end());
    return out;
}

const Bytes kStartCode4 = {0, 0, 0, 1};
const Bytes kStartCode3 = {0, 0, 1};

// --- The samples ------------------------------------------------------------------------

struct Sample {
    const char* name;
    VideoCodec codec;
    // The parameter sets at the head of the encoder's output (H.264: SPS and PPS; HEVC: VPS,
    // SPS and PPS), byte for byte with the encoder's start codes.
    Bytes stream;
    // What FFmpeg reads in the SPS, with the values a decoder infers for absent fields.
    SpsColourInfo expected;
    // Bit positions as FFmpeg prints them: counted from the first bit of the NAL unit header,
    // after emulation prevention bytes are removed. The owned run [ownedBegin, ownedEnd) is
    // the video signal type (from video_signal_type_present_flag to the last field present),
    // or vui_parameters_present_flag alone when there is no VUI.
    std::size_t ownedBegin;
    std::size_t ownedEnd;
    std::size_t stopBit;  // rbsp_stop_one_bit
};

// Each real sample was cut from the elementary stream that the command above it wrote, with
// FFmpeg 8.0 (libx264 and libx265 as bundled; h264_qsv and hevc_qsv on an Intel GPU).
//
// hevc_scaling_custom uses a scaling list file in x265's format in which every matrix entry at
// row r and column c is 16 + ((r + c) * s) % 9, with s = 1 for intra luma, 2 for intra chroma
// and inter luma, and 3 for inter chroma, and every DC value is 20. Chroma V repeating chroma U
// makes x265 code those lists by reference (scaling_list_pred_mode_flag 0).
const std::vector<Sample>& samples() {
    static const std::vector<Sample> list = {
        // ffmpeg -f lavfi -i testsrc2=size=64x64:rate=25 -frames:v 1 -c:v libx264 -profile:v baseline -f h264 out.h264
        {"avc_baseline", VideoCodec::H264,
         hexBytes("000000016742c00ad90426c044000003000400000300c83c4899200000000168cb83cb20"),
         {true, false, false, {2, 2, 2, false}, 5}, 67, 68, 162},
        // ffmpeg -f lavfi -i testsrc2=size=64x64:rate=25 -frames:v 1 -c:v libx264 -profile:v main -f h264 out.h264
        {"avc_main", VideoCodec::H264,
         hexBytes("00000001674d400aeca2136022000003000200000300641e244b2c0000000168ebe3cb20"),
         {true, false, false, {2, 2, 2, false}, 5}, 68, 69, 165},
        // ffmpeg -f lavfi -i testsrc2=size=64x64:rate=25 -frames:v 1 -c:v libx264 -profile:v main -bf 0 -f h264
        // out.h264
        {"avc_main_bf0", VideoCodec::H264,
         hexBytes("00000001674d400ad90426c044000003000400000300c83c4899200000000168ebc3cb20"),
         {true, false, false, {2, 2, 2, false}, 5}, 67, 68, 162},
        // ffmpeg -f lavfi -i testsrc2=size=64x64:rate=25 -frames:v 1 -c:v libx264 -profile:v high -f h264 out.h264
        {"avc_high", VideoCodec::H264,
         hexBytes("000000016764000aacd94426c044000003000400000300c83c4896580000000168ebe3cb22c0"),
         {true, false, false, {2, 2, 2, false}, 5}, 75, 76, 172},
        // ffmpeg -f lavfi -i testsrc2=size=64x64:rate=25 -frames:v 1 -pix_fmt yuv420p10le -c:v libx264 -profile:v
        // high10 -f h264 out.h264
        {"avc_high10", VideoCodec::H264,
         hexBytes("00000001676e000aa6cd94426c0440000003004000000c83c48965800000000168ebe3cb22c0"),
         {true, false, false, {2, 2, 2, false}, 5}, 79, 80, 176},
        // ffmpeg -f lavfi -i testsrc2=size=64x64:rate=25 -frames:v 1 -pix_fmt yuv444p -c:v libx264 -profile:v high444
        // -f h264 out.h264
        {"avc_high444", VideoCodec::H264,
         hexBytes("0000000167f4000a919b2884d808800000030080000019078912cb0000000168ebe3c44844"),
         {true, false, false, {2, 2, 2, false}, 5}, 78, 79, 175},
        // ffmpeg -f lavfi -i testsrc2=size=1920x1080:rate=25 -frames:v 1 -c:v libx264 -profile:v high -f h264 out.h264
        {"avc_1080", VideoCodec::H264,
         hexBytes("0000000167640028acd940780227e5c044000003000400000300c83c60c6580000000168ebe3cb22c0"),
         {true, false, false, {2, 2, 2, false}, 5}, 99, 100, 196},
        // ffmpeg -f lavfi -i testsrc2=size=64x64:rate=25 -frames:v 1 -c:v libx264 -x264-params
        // colorprim=bt709:transfer=bt709:colormatrix=bt709 -f h264 out.h264
        {"avc_desc", VideoCodec::H264,
         hexBytes("000000016764000aacd94426c05a808080a0000003002000000641e244b2c00000000168ebe3cb22c0"),
         {true, true, true, {1, 1, 1, false}, 5}, 75, 105, 201},
        // ffmpeg -f lavfi -i testsrc2=size=64x64:rate=25 -frames:v 1 -c:v libx264 -x264-params fullrange=on -f h264
        // out.h264
        {"avc_fullrange", VideoCodec::H264,
         hexBytes("000000016764000aacd94426c05b20000003002000000641e244b2c00000000168ebe3cb22c0"),
         {true, true, false, {2, 2, 2, true}, 5}, 75, 81, 177},
        // ffmpeg -f lavfi -i testsrc2=size=64x64:rate=25 -frames:v 1 -vf setsar=7/5 -c:v libx264 -x264-params
        // overscan=show -f h264 out.h264
        {"avc_sar_overscan", VideoCodec::H264,
         hexBytes("000000016764000aacd94426ffc001c00162000003000200000300641e244b2c0000000168ebe3cb22c0"),
         {true, false, false, {2, 2, 2, false}, 5}, 108, 109, 205},
        // ffmpeg -f lavfi -i testsrc2=size=64x64:rate=25 -frames:v 1 -c:v libx264 -x264-params interlaced=1 -f h264
        // out.h264
        {"avc_interlaced", VideoCodec::H264,
         hexBytes("0000000167640015acd9444d808800000300080000030190f8a14cb00000000168fba3cb22c0"),
         {true, false, false, {2, 2, 2, false}, 5}, 74, 75, 171},
        // ffmpeg -f lavfi -i testsrc2=size=320x240:rate=25 -frames:v 10 -pix_fmt nv12 -c:v h264_qsv -f h264 out.h264
        {"avc_qsv", VideoCodec::H264,
         hexBytes("000000012764000dac2ec141fb011000000300100000030329da1c29380000000128eebcb0"),
         {true, false, false, {2, 2, 2, false}, 5}, 81, 82, 180},
        // ffmpeg -f lavfi -i testsrc2=size=64x64:rate=25 -frames:v 1 -c:v libx265 -profile:v main -f hevc out.hevc
        {"hevc_main", VideoCodec::HEVC,
         hexBytes("0000000140010c01ffff01600000030090000003000003001e9598090000000142010101600000030090000003000003"
                 "001ea020810596566924caf0168080000003008000000c84000000014401c172b42240"),
         {true, true, false, {2, 2, 2, false}, 5}, 205, 211, 285},
        // ffmpeg -f lavfi -i testsrc2=size=64x64:rate=25 -frames:v 1 -pix_fmt yuv420p10le -c:v libx265 -profile:v
        // main10 -f hevc out.hevc
        {"hevc_main10", VideoCodec::HEVC,
         hexBytes("0000000140010c01ffff02200000030090000003000003001e9598090000000142010102200000030090000003000003"
                 "001ea0208104d96566924caf016808000003000800000300c840000000014401c172b42240"),
         {true, true, false, {2, 2, 2, false}, 5}, 209, 215, 289},
        // ffmpeg -f lavfi -i testsrc2=size=64x64:rate=25 -frames:v 1 -c:v libx265 -x265-params
        // colorprim=bt2020:transfer=smpte2084:colormatrix=bt2020nc:range=full -f hevc out.hevc
        {"hevc_desc_full", VideoCodec::HEVC,
         hexBytes("0000000140010c01ffff01600000030090000003000003001e9598090000000142010101600000030090000003000003"
                 "001ea020810596566924caf016e122012080000003008000000c84000000014401c172b42240"),
         {true, true, true, {9, 16, 9, true}, 5}, 205, 235, 309},
        // ffmpeg -f lavfi -i testsrc2=size=64x64:rate=25 -frames:v 1 -c:v libx265 -x265-params scaling-list=default -f
        // hevc out.hevc
        {"hevc_scaling_default", VideoCodec::HEVC,
         hexBytes("0000000140010c01ffff01600000030090000003000003001e9598090000000142010101600000030090000003000003"
                 "001ea020810596566924e5780b4040000003004000000642000000014401c172b42240"),
         {true, true, false, {2, 2, 2, false}, 5}, 206, 212, 286},
        // ffmpeg -f lavfi -i testsrc2=size=100x60:rate=25 -frames:v 1 -c:v libx265 -x265-params
        // scaling-list=sl_custom.txt -f hevc out.hevc
        {"hevc_scaling_custom", VideoCodec::HEVC,
         hexBytes("0000000140010c01ffff01600000030090000003000003001e9598090000000142010101600000030090000003000003"
                 "001ea03481077796566b93e1055aeb5508124c9c98f908a1034d8de6cd1a5082ad75ebebf5fd7e11faf5d6aa10249939"
                 "3c7fc9f93f93f1ff2793932479142069b1bcde6f8dfcdfcdf8df9bcdc6e698a1812ab5d7afafd7f5f847ebd75aa86049"
                 "24c9c9e3fe4fc9fc9f8ff93c9c9923c8a181269b1bcde6f8dfcdfcdf8df9bcdc6e698a1812ab5d7afafd7f5f847ebd75"
                 "aa25780b4040000003004000000642000000014401c173d189"),
         {true, true, false, {2, 2, 2, false}, 5}, 1286, 1292, 1366},
        // ffmpeg -f lavfi -i testsrc2=size=64x64:rate=25 -frames:v 1 -c:v libx265 -x265-params temporal-layers=3 -f
        // hevc out.hevc
        {"hevc_temporal_layers", VideoCodec::HEVC,
         hexBytes("0000000140010c04ffff01600000030090000003000003001e00009594aca56502400000000142010401600000030090"
                 "000003000003001e0000a0208105965652b295964932bc05a02000000300200000030321000000014401c172b42240"),
         {true, true, false, {2, 2, 2, false}, 5}, 247, 253, 327},
        // ffmpeg -f lavfi -i testsrc2=size=64x64:rate=25 -frames:v 1 -vf setsar=7/5 -c:v libx265 -x265-params
        // overscan=show -f hevc out.hevc
        {"hevc_sar_overscan", VideoCodec::HEVC,
         hexBytes("0000000140010c01ffff01600000030090000003000003001e9598090000000142010101600000030090000003000003"
                 "001ea020810596566924cafff00070005b4040000003004000000642000000014401c172b42240"),
         {true, true, false, {2, 2, 2, false}, 5}, 238, 244, 318},
        // ffmpeg -f lavfi -i testsrc2=size=320x240:rate=25 -frames:v 10 -pix_fmt nv12 -c:v hevc_qsv -f hevc out.hevc
        {"hevc_qsv", VideoCodec::HEVC,
         hexBytes("0000000140010c01ffff01400000030090000003000003003c1490300000030010000003019500000001420101014000"
                 "00030090000003000003003ca00a080f1641499246d84a27a11ae9bf2e3d7989d9139963ec0500a00000030020000003"
                 "0321000000014401c038e581db20"),
         {true, true, false, {2, 2, 2, false}, 0}, 327, 333, 407},
        // Built from avc_high: vui_parameters_present_flag set to 0 and the VUI removed. FFmpeg trace_headers reads
        // every other field as in avc_high.
        {"avc_no_vui", VideoCodec::H264,
         hexBytes("000000016764000aacd94426400000000168ebe3cb22c0"),
         {false, false, false, {2, 2, 2, false}, 5}, 64, 65, 65},
        // Built from avc_high: seq_scaling_matrix_present_flag set to 1, followed by 8 lists. FFmpeg trace_headers
        // reads every other field as in avc_high.
        {"avc_high_scaling", VideoCodec::H264,
         hexBytes("000000016764000aad891c3870e1c3870e1c3870e1c3872118a1c3870e029c203870e1c3870e1c3870e1c3870e85870e"
                 "1c3870e1c3870e1c3870e01c70e0e1c3870e1c3870e1c3870e1c038c70e1c3870e1c3870e1c3870e1c380718e1c3870e"
                 "1c3870e1c3870e1c38700e31c3870e1c3870e1c3870e1c39b2884d80880000030008000003019078912cb00000000168"
                 "ebe3cb22c0"),
         {true, false, false, {2, 2, 2, false}, 5}, 962, 963, 1059},
        // Built from avc_high444: seq_scaling_matrix_present_flag set to 1, followed by 12 lists. FFmpeg trace_headers
        // reads every other field as in avc_high444.
        {"avc_high444_scaling", VideoCodec::H264,
         hexBytes("0000000167f4000a91b123870e1c3870e1c3870e1c3870e423143870e1c05384070e1c3870e1c3870e1c3870e1d0b0e1"
                 "c3870e1c3870e1c3870e1c038e1c1c3870e1c3870e1c3870e1c380718e1c3870e1c3870e1c3870e1c38700e31c3870e1"
                 "c3870e1c3870e1c3870e01c63870e1c3870e1c3870e1c38720a070e1c3870e1c3870e1c38700e31c3870e1c3870e1c38"
                 "70e1c3870e01c63870e1c3870e1c3870e1c3870e1c038c70e1c3870e1c3870e1c3870e1d05c3870e1c3870e1c3870e1c"
                 "380718e1c3870e1c3870e1c3870e1c38700e31c3870e1c3870e1c3870e1c3870e01c63870e1c3870e1c3870e1c3870e8"
                 "341c3870e1c3870e1c3870e01c63870e1c3870e1c3870e1c3870e1c038c70e1c3870e1c3870e1c3870e1c38700e31c38"
                 "70e1c3870e1c3870e1c38741d0e1c3870e1c3870e1c38700e31c3870e1c3870e1c3870e1c3870e01c63870e1c3870e1c"
                 "3870e1c3870e1c038c70e1c3870e1c3870e1c3870e1c3b65109b011000000300100000030320f12259600000000168eb"
                 "e3c44844"),
         {true, false, false, {2, 2, 2, false}, 5}, 2873, 2874, 2970},
        // Built from avc_main: pic_order_cnt_type 0 replaced by type 1 with a cycle of 3 offsets. FFmpeg trace_headers
        // reads every other field as in avc_main.
        {"avc_poc1", VideoCodec::H264,
         hexBytes("00000001674d400ad0e28841e00960a2136022000003000200000300641e244b2c0000000168ebe3cb20"),
         {true, false, false, {2, 2, 2, false}, 5}, 116, 117, 213},
        // Built from hevc_main: vui_parameters_present_flag set to 0 and the VUI removed. FFmpeg trace_headers reads
        // every other field as in hevc_main.
        {"hevc_no_vui", VideoCodec::HEVC,
         hexBytes("0000000140010c01ffff01600000030090000003000003001e9598090000000142010101600000030090000003000003"
                 "001ea020810596566924cac8000000014401c172b42240"),
         {false, false, false, {2, 2, 2, false}, 5}, 194, 195, 196},
        // Built from hevc_main: video_signal_type_present_flag set to 0. FFmpeg trace_headers reads every other field
        // as in hevc_main.
        {"hevc_no_signal", VideoCodec::HEVC,
         hexBytes("0000000140010c01ffff01600000030090000003000003001e9598090000000142010101600000030090000003000003"
                 "001ea020810596566924caf010100000030010000003019080000000014401c172b42240"),
         {true, false, false, {2, 2, 2, false}, 5}, 205, 206, 280},
        // Built from hevc_qsv: num_long_term_ref_pics_sps 0 replaced by 2 entries. FFmpeg trace_headers reads every
        // other field as in hevc_qsv.
        {"hevc_long_term", VideoCodec::HEVC,
         hexBytes("0000000140010c01ffff01400000030090000003000003003c1490300000030010000003019500000001420101014000"
                 "00030090000003000003003ca00a080f1641499246d84a27a11ae9bf2e3d7989d9139963b0bfab014028000003000800"
                 "000300c840000000014401c038e581db20"),
         {true, true, false, {2, 2, 2, false}, 0}, 345, 351, 425},
        // Built from hevc_main: six short-term reference picture sets, five of them predicted, in place of none. FFmpeg
        // trace_headers reads every other field as in hevc_main. The sets (x265 writes none in the SPS, and every
        // delta of QSV's is used) are S0 -1 -3, S1 1 2; then predicted with deltaRps -3, 1, 4, 1, -1, with
        // use_delta_flag 0 and a delta POC of 0 where they decide how many delta POCs the next set refers to.
        {"hevc_rps", VideoCodec::HEVC,
         hexBytes("0000000140010c01ffff01600000030090000003000003001e9598090000000142010101600000030090000003000003"
                 "001ea020810596566924c8edebfbc1bf139bfff780b4040000030004000003006420000000014401c172b42240"),
         {true, true, false, {2, 2, 2, false}, 5}, 274, 280, 354},
        // Built from hevc_main: pcm_enabled_flag set to 1 with its parameters. FFmpeg trace_headers reads every other
        // field as in hevc_main.
        {"hevc_pcm", VideoCodec::HEVC,
         hexBytes("0000000140010c01ffff01600000030090000003000003001e9598090000000142010101600000030090000003000003"
                 "001ea020810596566924cddef780b4040000030004000003006420000000014401c172b42240"),
         {true, true, false, {2, 2, 2, false}, 5}, 218, 224, 298},
        // Built from hevc_temporal_layers: sub_layer_profile_present_flag[0] and sub_layer_level_present_flag[1] set,
        // with their fields. FFmpeg trace_headers reads every other field as in hevc_temporal_layers.
        {"hevc_sub_layer_ptl", VideoCodec::HEVC,
         hexBytes("0000000140010c04ffff01600000030090000003000003001e00009594aca56502400000000142010401600000030090"
                 "000003000003001e900001600000030090000003000003003ca0208105965652b295964932bc05a02000000300200000"
                 "030321000000014401c172b42240"),
         {true, true, false, {2, 2, 2, false}, 5}, 343, 349, 423},
        // Built from hevc_temporal_layers: sps_sub_layer_ordering_info_present_flag set to 0, keeping the values of
        // sub-layer 2 only. FFmpeg trace_headers reads every other field as in hevc_temporal_layers.
        {"hevc_one_ordering", VideoCodec::HEVC,
         hexBytes("0000000140010c04ffff01600000030090000003000003001e00009594aca56502400000000142010401600000030090"
                 "000003000003001e0000a020810594565924caf0168080000003008000000c84000000014401c172b42240"),
         {true, true, false, {2, 2, 2, false}, 5}, 221, 227, 301},
    };
    return list;
}

const Sample& sample(std::string_view name) {
    for (const Sample& s : samples()) {
        if (name == s.name) return s;
    }
    throw std::out_of_range("no sample named " + std::string(name));
}

// Descriptions a rewrite is asked for: the brief's four, then both ends of the code range.
const std::array<ColourDescription, 6> kTargets = {{
    {2, 2, 9, false},
    {1, 2, 1, false},
    {9, 2, 9, true},
    {12, 8, 6, true},
    {0, 0, 0, false},
    {255, 255, 255, true},
}};

// --- An independent view of the byte stream ------------------------------------------------

struct Unit {
    std::size_t begin;  // first byte of the NAL unit header
    std::size_t end;    // one past the last byte of the unit
};

// The NAL units of an annex B byte stream (H.264 B.2, H.265 B.2): each starts after 00 00 01
// and ends before the next 00 00 00 or 00 00 01; zero bytes ending the stream are
// trailing_zero_8bits.
std::vector<Unit> unitsOf(ByteSpan s) {
    std::vector<Unit> units;
    std::size_t i = 0;
    while (i + 3 <= s.size()) {
        if (s[i] != 0 || s[i + 1] != 0 || s[i + 2] != 1) {
            ++i;
            continue;
        }
        const std::size_t begin = i + 3;
        std::size_t end = begin;
        while (end < s.size() && !(end + 3 <= s.size() && s[end] == 0 && s[end + 1] == 0 && s[end + 2] <= 1)) ++end;
        std::size_t last = end;
        while (last > begin && s[last - 1] == 0) --last;
        units.push_back({begin, last});
        i = end;
    }
    return units;
}

ByteSpan unitBytes(ByteSpan stream, const Unit& unit) { return stream.subspan(unit.begin, unit.end - unit.begin); }

bool isSpsUnit(VideoCodec codec, ByteSpan nal) {
    if (nal.empty()) return false;
    if (codec == VideoCodec::H264) return (nal[0] & 0x1F) == 7;
    return nal.size() >= 2 && ((nal[0] >> 1) & 0x3F) == 33 && (((nal[0] & 1) << 5) | (nal[1] >> 3)) == 0;
}

ByteSpan firstSps(VideoCodec codec, ByteSpan stream) {
    for (const Unit& unit : unitsOf(stream)) {
        if (isSpsUnit(codec, unitBytes(stream, unit))) return unitBytes(stream, unit);
    }
    return {};
}

// The NAL unit with its emulation prevention bytes removed (H.264 7.4.1, H.265 7.4.2).
Bytes withoutEmulationPrevention(ByteSpan nal) {
    Bytes raw;
    int zeros = 0;
    for (std::uint8_t byte : nal) {
        if (zeros == 2 && byte == 3) {
            zeros = 0;
            continue;
        }
        raw.push_back(byte);
        zeros = byte == 0 ? std::min(zeros + 1, 2) : 0;
    }
    return raw;
}

// Whether a NAL unit holds only what the standards allow after emulation prevention: never
// 00 00 00, 00 00 01 or 00 00 02, and 00 00 03 only before a byte of at most 3 or at the end.
bool escapedCorrectly(ByteSpan nal) {
    for (std::size_t i = 0; i + 2 < nal.size(); ++i) {
        if (nal[i] != 0 || nal[i + 1] != 0) continue;
        if (nal[i + 2] < 3) return false;
        if (nal[i + 2] == 3 && i + 3 < nal.size() && nal[i + 3] > 3) return false;
    }
    return true;
}

int bitAt(const Bytes& raw, std::size_t position) { return (raw[position >> 3] >> (7 - (position & 7))) & 1; }

// The bits a rewrite must write in place of the owned run, put together field by field from
// the standards' syntax tables rather than taken from the implementation.
std::vector<int> expectedOwnedRun(const Sample& s, const ColourDescription& d) {
    std::vector<int> bits;
    const auto put = [&bits](int value, int count) {
        for (int i = count - 1; i >= 0; --i) bits.push_back((value >> i) & 1);
    };
    if (!s.expected.hasVui) {
        put(1, 1);  // vui_parameters_present_flag
        put(0, 2);  // aspect_ratio_info_present_flag, overscan_info_present_flag
    }
    put(1, 1);  // video_signal_type_present_flag
    put(s.expected.videoFormat, 3);
    put(d.fullRange ? 1 : 0, 1);
    put(1, 1);  // colour_description_present_flag
    put(d.primaries, 8);
    put(d.transfer, 8);
    put(d.matrix, 8);
    // Every flag that ends an otherwise empty VUI: six in H.264 (E.1.1), seven in H.265 (E.2.1).
    if (!s.expected.hasVui) put(0, s.codec == VideoCodec::H264 ? 6 : 7);
    return bits;
}

// --- Calling the code under test -----------------------------------------------------------

struct ReadResult {
    bool ok = false;
    SpsColourInfo info;
    std::string error;
};

ReadResult readSps(VideoCodec codec, ByteSpan stream) {
    ReadResult r;
    r.ok = readSpsColour(codec, stream, r.info, r.error);
    return r;
}

struct RewriteResult {
    bool ok = false;
    Bytes out;
    std::string error;
};

RewriteResult rewriteSps(VideoCodec codec, ByteSpan stream, const ColourDescription& d) {
    RewriteResult r;
    // Not empty beforehand, so that a failure is seen to empty it.
    r.out = {0xEE, 0xEE};
    r.ok = rewriteSpsColour(codec, stream, d, r.out, r.error);
    return r;
}

bool sameInfo(const SpsColourInfo& a, const SpsColourInfo& b) {
    return a.hasVui == b.hasVui && a.hasVideoSignalType == b.hasVideoSignalType &&
           a.hasColourDescription == b.hasColourDescription && a.description == b.description &&
           a.videoFormat == b.videoFormat;
}

// What an SPS reads as after a rewrite to `d`, keeping `videoFormat`.
bool carries(const SpsColourInfo& info, const ColourDescription& d, int videoFormat) {
    return info.hasVui && info.hasVideoSignalType && info.hasColourDescription && info.description == d &&
           info.videoFormat == videoFormat;
}

std::string text(const SpsColourInfo& info) {
    return "vui=" + std::to_string(info.hasVui) + " signal=" + std::to_string(info.hasVideoSignalType) +
           " description=" + std::to_string(info.hasColourDescription) +
           " format=" + std::to_string(info.videoFormat) + " " + toString(info.description);
}

std::string label(const Sample& s, const ColourDescription& d) { return std::string(s.name) + " to " + toString(d); }

// Compares a rewrite's output with its input unit by unit: the bytes between units (start
// codes, leading and trailing zeros) and every unit that is not an SPS must be unchanged and in
// place, and every SPS must carry `d` with its own video_format. Empty when they are.
std::string onlySpsChanged(VideoCodec codec, ByteSpan in, ByteSpan out, const ColourDescription& d) {
    const std::vector<Unit> a = unitsOf(in);
    const std::vector<Unit> b = unitsOf(out);
    if (a.size() != b.size()) return "unit count " + std::to_string(a.size()) + " became " + std::to_string(b.size());
    std::size_t gapA = 0;
    std::size_t gapB = 0;
    for (std::size_t k = 0; k <= a.size(); ++k) {
        const std::size_t nextA = k < a.size() ? a[k].begin : in.size();
        const std::size_t nextB = k < b.size() ? b[k].begin : out.size();
        if (!std::ranges::equal(in.subspan(gapA, nextA - gapA), out.subspan(gapB, nextB - gapB))) {
            return "the bytes before unit " + std::to_string(k) + " changed";
        }
        if (k == a.size()) break;
        const ByteSpan nalA = unitBytes(in, a[k]);
        const ByteSpan nalB = unitBytes(out, b[k]);
        if (isSpsUnit(codec, nalA)) {
            const ReadResult before = readSps(codec, concat({kStartCode3, nalA}));
            const ReadResult after = readSps(codec, concat({kStartCode3, nalB}));
            if (!after.ok || !carries(after.info, d, before.info.videoFormat)) {
                return "SPS " + std::to_string(k) + " reads " + (after.ok ? text(after.info) : after.error);
            }
            if (!escapedCorrectly(nalB)) return "SPS " + std::to_string(k) + " is not escaped correctly";
        } else if (!std::ranges::equal(nalA, nalB)) {
            return "unit " + std::to_string(k) + " changed";
        }
        gapA = a[k].end;
        gapB = b[k].end;
    }
    return {};
}

// --- Units other than SPS, for building streams --------------------------------------------

// The other parameter sets of a sample (PPS; VPS and PPS), each with a 4-byte start code.
Bytes otherParameterSets(const Sample& s) {
    Bytes out;
    for (const Unit& unit : unitsOf(s.stream)) {
        const ByteSpan nal = unitBytes(s.stream, unit);
        if (!isSpsUnit(s.codec, nal)) out = concat({out, kStartCode4, nal});
    }
    return out;
}

Bytes spsUnit(const Sample& s) {
    const ByteSpan sps = firstSps(s.codec, s.stream);
    return Bytes(sps.begin(), sps.end());
}

// Units whose payload is made up, but whose headers say what they are; two hold emulation
// prevention bytes, which must survive as they are.
Bytes accessUnitDelimiter(VideoCodec codec) {
    return codec == VideoCodec::H264 ? hexBytes("09f0") : hexBytes("460150");
}
Bytes seiUnit(VideoCodec codec) {
    return codec == VideoCodec::H264 ? hexBytes("0605080000030112345680") : hexBytes("4e01050800000301123456780080");
}
Bytes sliceUnit(VideoCodec codec) {
    return codec == VideoCodec::H264 ? hexBytes("65888400000300219e5bff80") : hexBytes("2601af1c0000030220ff80");
}

// A sample's parameter sets followed by an IDR slice, as the first frame of a stream.
Bytes withSlice(const Sample& s) { return concat({s.stream, kStartCode3, sliceUnit(s.codec)}); }

// --- Tests -----------------------------------------------------------------------------

void readsWhatFfmpegReads(Context& ctx) {
    for (const Sample& s : samples()) {
        const ReadResult r = readSps(s.codec, s.stream);
        if (!CHECK_THAT(r.ok, std::string(s.name) + ": " + r.error)) continue;
        CHECK_THAT(sameInfo(r.info, s.expected),
                   std::string(s.name) + " reads " + text(r.info) + ", FFmpeg reads " + text(s.expected));
        // With a slice after it, the reader still stops at the first SPS.
        const ReadResult framed = readSps(s.codec, withSlice(s));
        CHECK_THAT(framed.ok && sameInfo(framed.info, s.expected), std::string(s.name) + " followed by a slice");
    }
}

void rewriteSetsDescription(Context& ctx) {
    for (const Sample& s : samples()) {
        for (const ColourDescription& d : kTargets) {
            const std::string what = label(s, d);
            const RewriteResult once = rewriteSps(s.codec, s.stream, d);
            if (!CHECK_THAT(once.ok && once.error.empty(), what + ": " + once.error)) continue;
            const ReadResult r = readSps(s.codec, once.out);
            CHECK_THAT(r.ok && carries(r.info, d, s.expected.videoFormat),
                       what + " reads back as " + (r.ok ? text(r.info) : r.error));
            const std::string change = onlySpsChanged(s.codec, s.stream, once.out, d);
            CHECK_THAT(change.empty(), what + ": " + change);
            const RewriteResult twice = rewriteSps(s.codec, once.out, d);
            CHECK_THAT(twice.ok && twice.out == once.out, what + ": rewriting twice differs from once");
        }
    }
}

void presentDescriptionKept(Context& ctx) {
    int samplesWithDescription = 0;
    for (const Sample& s : samples()) {
        if (!s.expected.hasColourDescription) continue;
        ++samplesWithDescription;
        const RewriteResult r = rewriteSps(s.codec, s.stream, s.expected.description);
        CHECK_THAT(r.ok && r.out == s.stream, std::string(s.name) + " to its own description changed");
    }
    CHECK(samplesWithDescription >= 2);
}

// Every bit the rewrite does not own is copied: the RBSP bits before the colour fields and
// after them up to rbsp_stop_one_bit, at the positions FFmpeg reports for the input.
void bitsOutsideTheOwnedRunKept(Context& ctx) {
    for (const Sample& s : samples()) {
        const Bytes in = withoutEmulationPrevention(firstSps(s.codec, s.stream));
        if (!CHECK_THAT(s.stopBit < in.size() * 8 && bitAt(in, s.stopBit) == 1,
                        std::string(s.name) + ": FFmpeg's stop bit position is not a 1 bit")) {
            continue;
        }
        for (const ColourDescription& d : kTargets) {
            const std::string what = label(s, d);
            const RewriteResult r = rewriteSps(s.codec, s.stream, d);
            if (!CHECK_THAT(r.ok, what + ": " + r.error)) continue;
            const ByteSpan nal = firstSps(s.codec, r.out);
            CHECK_THAT(escapedCorrectly(nal), what + ": not escaped correctly");
            const Bytes out = withoutEmulationPrevention(nal);
            const std::vector<int> run = expectedOwnedRun(s, d);
            const std::size_t tail = s.stopBit - s.ownedEnd;
            const std::size_t outStop = s.ownedBegin + run.size() + tail;
            if (!CHECK_THAT(out.size() == outStop / 8 + 1, what + ": " + std::to_string(out.size()) + " bytes")) {
                continue;
            }
            bool before = true;
            for (std::size_t p = 0; p < s.ownedBegin; ++p) before = before && bitAt(in, p) == bitAt(out, p);
            CHECK_THAT(before, what + ": a bit before the colour fields changed");
            bool owned = true;
            for (std::size_t i = 0; i < run.size(); ++i) owned = owned && bitAt(out, s.ownedBegin + i) == run[i];
            CHECK_THAT(owned, what + ": the colour fields are not as the syntax tables give them");
            bool after = true;
            for (std::size_t i = 0; i < tail; ++i) {
                after = after && bitAt(in, s.ownedEnd + i) == bitAt(out, s.ownedBegin + run.size() + i);
            }
            CHECK_THAT(after, what + ": a bit after the colour fields changed");
            bool trailing = bitAt(out, outStop) == 1;
            for (std::size_t p = outStop + 1; p < out.size() * 8; ++p) trailing = trailing && bitAt(out, p) == 0;
            CHECK_THAT(trailing, what + ": rbsp_trailing_bits are wrong");
        }
    }
}

// The output bytes of a few rewrites in full. Each was read by FFmpeg's trace_headers with the
// requested fields, and the stream it came from decoded with it to the same framemd5.
void emulationPrevention(Context& ctx) {
    struct Case {
        const char* sample;
        ColourDescription target;
        const char* why;
        Bytes sps;
    };
    const std::vector<Case> cases = {
        // The input has 00 00 03 twice after the colour fields (in its timing info); shifted by
        // 29 bits, that run needs one.
        {"avc_high", {2, 2, 9, false}, "emulation prevention after the colour fields recomputed",
         hexBytes("6764000aacd94426c05a810104a0000003002000000641e244b2c0")},
        // Where the input has 00 00 0c and needs nothing, the shifted bits give 00 00 00 and
        // need an emulation prevention byte.
        {"avc_high10", {2, 2, 9, false}, "emulation prevention byte where the input had none",
         hexBytes("676e000aa6cd94426c05a810104a000003000200000300641e244b2c")},
        // Code points 0 make the colour fields themselves a run of zeros.
        {"hevc_main", {0, 0, 0, false}, "emulation prevention inside the colour fields",
         hexBytes("42010101600000030090000003000003001ea020810596566924caf016a00000030080000003008000000c84")},
        // A VUI added where there was none: flags, the signal type, then the closing flags.
        {"avc_no_vui", {9, 2, 9, true}, "VUI added to an H.264 SPS", hexBytes("6764000aacd944269b84810481")},
        {"hevc_no_vui", {12, 8, 6, true}, "VUI added to an HEVC SPS",
         hexBytes("42010101600000030090000003000003001ea020810596566924cae6e18100c010")},
        // Nothing to do: the bytes, emulation prevention included, are kept as they are.
        {"avc_desc", {1, 1, 1, false}, "unchanged SPS kept with its emulation prevention",
         hexBytes("6764000aacd94426c05a808080a0000003002000000641e244b2c0")},
    };
    for (const Case& c : cases) {
        const Sample& s = sample(c.sample);
        const RewriteResult r = rewriteSps(s.codec, s.stream, c.target);
        if (!CHECK_THAT(r.ok, std::string(c.why) + ": " + r.error)) continue;
        const ByteSpan sps = firstSps(s.codec, r.out);
        CHECK_THAT(std::ranges::equal(sps, c.sps), std::string(c.why) + ": the SPS bytes differ");
        const std::string change = onlySpsChanged(s.codec, s.stream, r.out, c.target);
        CHECK_THAT(change.empty(), std::string(c.why) + ": " + change);
    }
    // The inputs are what the cases say they are.
    const auto epbCount = [](ByteSpan nal) {
        return static_cast<int>(nal.size() - withoutEmulationPrevention(nal).size());
    };
    CHECK_EQ(epbCount(firstSps(VideoCodec::H264, sample("avc_high").stream)), 2);
    CHECK_EQ(epbCount(firstSps(VideoCodec::H264, sample("avc_high10").stream)), 1);
}

void startCodesKept(Context& ctx) {
    for (const char* name : {"avc_high", "hevc_main"}) {
        const Sample& s = sample(name);
        const Bytes sps = spsUnit(s);
        const Bytes others = otherParameterSets(s);
        const Bytes aud = accessUnitDelimiter(s.codec);
        const Bytes sei = seiUnit(s.codec);
        const Bytes slice = sliceUnit(s.codec);
        const Bytes leadingZeros = {0, 0, 0, 0, 0, 1};  // leading_zero_8bits, then zero_byte and 00 00 01
        // trailing_zero_8bits after the last unit: three or more end a unit as a start code
        // would, one or two only by being at the end of the stream.
        const Bytes trailingZeros = {0, 0, 0};
        const Bytes oneZero = {0};
        const Bytes twoZeros = {0, 0};
        const std::vector<Bytes> streams = {
            concat({kStartCode3, sps, others}),
            concat({kStartCode4, sps, kStartCode3, slice}),
            concat({leadingZeros, aud, kStartCode3, sps, kStartCode4, sei, others, kStartCode3, slice, trailingZeros}),
            concat({kStartCode4, aud, kStartCode4, sps, trailingZeros}),
            concat({kStartCode4, sps, oneZero}),
            concat({kStartCode3, sps, twoZeros}),
        };
        for (std::size_t i = 0; i < streams.size(); ++i) {
            for (const ColourDescription& d : kTargets) {
                const std::string what = std::string(name) + " stream " + std::to_string(i) + " to " + toString(d);
                const RewriteResult r = rewriteSps(s.codec, streams[i], d);
                if (!CHECK_THAT(r.ok, what + ": " + r.error)) continue;
                const std::string change = onlySpsChanged(s.codec, streams[i], r.out, d);
                CHECK_THAT(change.empty(), what + ": " + change);
            }
        }
        // The first bytes of the output, spelled out: the SPS's own start code.
        const RewriteResult three = rewriteSps(s.codec, streams[0], kTargets[0]);
        CHECK_THAT(three.ok && three.out.size() > 3 && three.out[0] == 0 && three.out[1] == 0 && three.out[2] == 1,
                   std::string(name) + ": the 3-byte start code changed");
        const RewriteResult four = rewriteSps(s.codec, streams[1], kTargets[0]);
        CHECK_THAT(four.ok && four.out.size() > 4 && four.out[0] == 0 && four.out[1] == 0 && four.out[2] == 0 &&
                       four.out[3] == 1,
                   std::string(name) + ": the 4-byte start code changed");
    }
}

void everySpsRewritten(Context& ctx) {
    const std::vector<std::pair<const char*, const char*>> pairs = {
        {"avc_high", "avc_1080"},
        {"avc_baseline", "avc_no_vui"},
        {"hevc_main", "hevc_qsv"},
        {"hevc_no_vui", "hevc_desc_full"},
    };
    for (const auto& [first, second] : pairs) {
        const Sample& a = sample(first);
        const Sample& b = sample(second);
        const Bytes stream = concat({a.stream, kStartCode3, sliceUnit(a.codec), b.stream, kStartCode3,
                                     sliceUnit(b.codec)});
        for (const ColourDescription& d : kTargets) {
            const std::string what = std::string(first) + " and " + second + " to " + toString(d);
            const RewriteResult r = rewriteSps(a.codec, stream, d);
            if (!CHECK_THAT(r.ok, what + ": " + r.error)) continue;
            const std::string change = onlySpsChanged(a.codec, stream, r.out, d);
            CHECK_THAT(change.empty(), what + ": " + change);
            int spsCount = 0;
            for (const Unit& unit : unitsOf(r.out)) spsCount += isSpsUnit(a.codec, unitBytes(r.out, unit)) ? 1 : 0;
            CHECK_THAT(spsCount == 2, what + ": " + std::to_string(spsCount) + " SPS");
        }
    }
}

void streamWithoutSps(Context& ctx) {
    for (const char* name : {"avc_high", "hevc_main"}) {
        const Sample& s = sample(name);
        const Bytes noSps = concat({kStartCode4, accessUnitDelimiter(s.codec), otherParameterSets(s), kStartCode3,
                                    seiUnit(s.codec), kStartCode3, sliceUnit(s.codec)});
        for (const Bytes& stream : {noSps, Bytes{}, Bytes{0, 0, 0, 1}, Bytes{0, 0}}) {
            const RewriteResult r = rewriteSps(s.codec, stream, kTargets[3]);
            CHECK_THAT(r.ok && r.error.empty(), std::string(name) + ": a stream without SPS was refused: " + r.error);
            CHECK_THAT(r.out == stream, std::string(name) + ": a stream without SPS was changed");
            const ReadResult read = readSps(s.codec, stream);
            CHECK_THAT(!read.ok, std::string(name) + ": a stream without SPS was read");
            CHECK_THAT(read.error.find("no ") != std::string::npos &&
                           read.error.find("sequence parameter set") != std::string::npos,
                       std::string(name) + ": the reason given is \"" + read.error + "\"");
        }
    }
}

void containsSpsFindsTheSps(Context& ctx) {
    for (const char* name : {"avc_high", "avc_no_vui", "hevc_main", "hevc_qsv"}) {
        const Sample& s = sample(name);
        const Bytes slice = concat({kStartCode3, sliceUnit(s.codec)});
        const Bytes sei = concat({kStartCode3, seiUnit(s.codec)});
        const std::string n = name;
        CHECK_THAT(containsSps(s.codec, s.stream), n + ": parameter sets alone");
        CHECK_THAT(containsSps(s.codec, concat({s.stream, slice})), n + ": parameter sets, then a slice");
        CHECK_THAT(containsSps(s.codec, concat({sei, s.stream, slice})), n + ": SEI, parameter sets, then a slice");
        CHECK_THAT(!containsSps(s.codec, slice), n + ": a slice alone");
        CHECK_THAT(!containsSps(s.codec, Bytes{}), n + ": an empty stream");
        CHECK_THAT(!containsSps(s.codec, concat({slice, s.stream})), n + ": a slice, then parameter sets");
        CHECK_THAT(!containsSps(s.codec, concat({sei, otherParameterSets(s)})), n + ": SEI and other parameter sets");
    }
}

// An SPS cut short anywhere before the end of its colour fields cannot be read or rewritten;
// cut later, it reads as before (the parser stops at the colour fields), so a rewrite of it
// must then carry the description.
void truncatedSpsRefused(Context& ctx) {
    for (const Sample& s : samples()) {
        const Bytes sps = spsUnit(s);
        for (std::size_t length = 1; length < sps.size(); ++length) {
            const Bytes stream = concat({kStartCode4, ByteSpan(sps).first(length)});
            const std::string what = std::string(s.name) + " cut to " + std::to_string(length) + " bytes";
            const ReadResult read = readSps(s.codec, stream);
            const RewriteResult r = rewriteSps(s.codec, stream, kTargets[0]);
            if (!r.ok) {
                CHECK_THAT(r.out.empty() && !r.error.empty(), what + ": the refusal left output or gave no reason");
            }
            if (length * 8 <= s.ownedEnd) {
                CHECK_THAT(!read.ok && read.error.find("SPS") != std::string::npos, what + ": read");
                CHECK_THAT(!r.ok, what + ": rewritten");
                continue;
            }
            if (read.ok) CHECK_THAT(sameInfo(read.info, s.expected), what + " reads " + text(read.info));
            if (r.ok) {
                const ReadResult back = readSps(s.codec, r.out);
                CHECK_THAT(back.ok && carries(back.info, kTargets[0], s.expected.videoFormat), what + ": read back");
            }
        }
    }
}

void codePointsOutsideTheRangeRefused(Context& ctx) {
    const std::vector<ColourDescription> bad = {
        {-1, 2, 2, false}, {256, 2, 2, false}, {2, -1, 2, false}, {2, 256, 2, false},
        {2, 2, -1, false}, {2, 2, 256, true},  {INT_MIN, 2, 2, false}, {2, 2, INT_MAX, false},
    };
    for (const char* name : {"avc_high", "hevc_no_vui"}) {
        const Sample& s = sample(name);
        for (const Bytes& stream : {s.stream, Bytes{}}) {
            for (const ColourDescription& d : bad) {
                const RewriteResult r = rewriteSps(s.codec, stream, d);
                const std::string what = std::string(name) + " to " + toString(d);
                CHECK_THAT(!r.ok && r.out.empty(), what + " was not refused");
                CHECK_THAT(r.error.find("0..255") != std::string::npos, what + ": \"" + r.error + "\"");
            }
        }
    }
}

// SPS damaged in ways a reader must notice before it touches anything.
void malformedSpsRefused(Context& ctx) {
    struct Case {
        const char* sample;
        const char* why;
        std::size_t at;  // byte of the SPS NAL unit to change
        std::uint8_t value;
    };
    const std::vector<Case> cases = {
        {"avc_high", "forbidden_zero_bit set", 0, 0xE7},
        {"hevc_main", "forbidden_zero_bit set", 0, 0xC2},
        {"hevc_main", "nuh_temporal_id_plus1 0", 1, 0x00},
        // Byte 12 is an emulation prevention byte; 00 00 03 before a byte above 3 cannot occur.
        {"avc_high", "an emulation prevention byte before a byte above 3", 13, 0x07},
        // 00 00 02 cannot occur in a NAL unit.
        {"avc_high", "the byte sequence 00 00 02", 12, 0x02},
        // Byte 18 holds sps_seq_parameter_set_id and chroma_format_idc (1, 010); 1 00101 00
        // makes chroma_format_idc 4.
        {"hevc_main", "chroma_format_idc 4", 18, 0x94},
        // Byte 4 starts with seq_parameter_set_id (ue "1", 0); 0000 0100 and the bits after it
        // make it 37, above the 31 the standard allows.
        {"avc_high", "seq_parameter_set_id above 31", 4, 0x04},
    };
    for (const Case& c : cases) {
        const Sample& s = sample(c.sample);
        Bytes sps = spsUnit(s);
        sps[c.at] = c.value;
        const Bytes stream = concat({kStartCode4, sps, otherParameterSets(s)});
        const ReadResult read = readSps(s.codec, stream);
        CHECK_THAT(!read.ok && !read.error.empty(), std::string(c.sample) + ", " + c.why + ": read");
        const RewriteResult r = rewriteSps(s.codec, stream, kTargets[0]);
        CHECK_THAT(!r.ok && r.out.empty() && !r.error.empty(), std::string(c.sample) + ", " + c.why + ": rewritten");
    }
    // A stream whose first SPS is good and whose second is not is refused as a whole.
    const Sample& s = sample("avc_high");
    Bytes broken = spsUnit(s);
    broken[0] = 0xE7;
    const Bytes stream = concat({s.stream, kStartCode4, broken});
    const RewriteResult r = rewriteSps(s.codec, stream, kTargets[0]);
    CHECK(!r.ok && r.out.empty() && !r.error.empty());
}

// splitmix64: a small generator whose sequence depends only on the seed, so every run of the
// tests sees the same inputs.
class Random {
public:
    explicit Random(std::uint64_t seed) : state_(seed) {}

    std::uint64_t next() {
        std::uint64_t z = state_ += 0x9E3779B97F4A7C15ull;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }

    std::size_t below(std::size_t n) { return static_cast<std::size_t>(next() % n); }

private:
    std::uint64_t state_;
};

// Properties every input must keep, however damaged. Failures are counted rather than
// reported one by one, so that a defect shows as one line with the first input it broke.
struct Robustness {
    int inputs = 0;
    int rewritten = 0;
    int refused = 0;
    int withoutSps = 0;
    int violations = 0;
    std::string first;

    void violation(const std::string& what) {
        if (violations++ == 0) first = what;
    }

    void exercise(VideoCodec codec, ByteSpan input, const ColourDescription& d, const std::string& name) {
        ++inputs;
        // Must return, whatever it says.
        static_cast<void>(containsSps(codec, input));
        const ReadResult before = readSps(codec, input);
        const RewriteResult once = rewriteSps(codec, input, d);
        if (!once.ok) {
            ++refused;
            if (!once.out.empty() || once.error.empty()) violation(name + ": a refusal left output or gave no reason");
            if (before.ok && unitsOf(input).size() == 1) violation(name + ": a readable lone SPS was refused");
            return;
        }
        if (!before.ok) {
            // A first SPS that cannot be read would have been refused, so there is no SPS.
            ++withoutSps;
            if (once.out != Bytes(input.begin(), input.end())) violation(name + ": a stream without SPS changed");
            if (before.error.find("no ") == std::string::npos) violation(name + ": read says \"" + before.error + "\"");
            return;
        }
        ++rewritten;
        const ReadResult after = readSps(codec, once.out);
        if (!after.ok || !carries(after.info, d, before.info.videoFormat)) {
            violation(name + ": reads back as " + (after.ok ? text(after.info) : after.error));
        }
        const RewriteResult twice = rewriteSps(codec, once.out, d);
        if (!twice.ok || twice.out != once.out) violation(name + ": rewriting twice differs from once");
    }
};

void everyPrefixHandled(Context& ctx) {
    Robustness r;
    for (const Sample& s : samples()) {
        const Bytes stream = concat({kStartCode4, accessUnitDelimiter(s.codec), withSlice(s)});
        for (std::size_t length = 0; length <= stream.size(); ++length) {
            const ColourDescription& d = kTargets[length % kTargets.size()];
            const std::string name = std::string(s.name) + " prefix " + std::to_string(length);
            r.exercise(s.codec, ByteSpan(stream).first(length), d, name);
        }
    }
    CHECK_THAT(r.violations == 0, std::to_string(r.violations) + " violations, the first: " + r.first);
    CHECK(r.rewritten > 0 && r.refused > 0 && r.withoutSps > 0);
}

void mutationsHandled(Context& ctx) {
    constexpr int kMutations = 24000;
    Random random(0x1215'C010'0B5Eull);
    Robustness r;
    const std::vector<Sample>& all = samples();
    for (int i = 0; i < kMutations; ++i) {
        const Sample& s = all[static_cast<std::size_t>(i) % all.size()];
        Bytes stream = withSlice(s);
        const ByteSpan sps = firstSps(s.codec, stream);
        const auto spsBegin = static_cast<std::size_t>(sps.data() - stream.data());
        const std::size_t edits = 1 + random.below(4);
        for (std::size_t e = 0; e < edits; ++e) {
            // Mostly inside the SPS, where the parser has work to do.
            const std::size_t at =
                random.below(4) != 0 ? spsBegin + random.below(sps.size()) : random.below(stream.size());
            switch (random.below(6)) {
                case 0: stream[at] = static_cast<std::uint8_t>(stream[at] ^ (1u << random.below(8))); break;
                case 1: stream[at] = static_cast<std::uint8_t>(random.next()); break;
                case 2: stream[at] = 0x00; break;
                case 3: stream[at] = 0x03; break;
                case 4: stream[at] = 0x01; break;
                default: stream[at] = 0xFF; break;
            }
        }
        const ColourDescription& d = kTargets[static_cast<std::size_t>(i) % kTargets.size()];
        r.exercise(s.codec, stream, d, std::string(s.name) + " mutation " + std::to_string(i));
    }
    CHECK_THAT(r.violations == 0, std::to_string(r.violations) + " violations, the first: " + r.first);
    CHECK_EQ(r.inputs, kMutations);
    // Both outcomes are common, so the properties were tried on both.
    CHECK_THAT(r.rewritten > kMutations / 10, std::to_string(r.rewritten) + " rewritten");
    CHECK_THAT(r.refused > kMutations / 10, std::to_string(r.refused) + " refused");
}

}  // namespace

std::vector<TestCase> bitstreamTests() {
    return {
        {"bitstream: reads what FFmpeg reads", readsWhatFfmpegReads},
        {"bitstream: rewrite sets the description", rewriteSetsDescription},
        {"bitstream: a present description is kept byte for byte", presentDescriptionKept},
        {"bitstream: bits outside the colour fields kept", bitsOutsideTheOwnedRunKept},
        {"bitstream: emulation prevention", emulationPrevention},
        {"bitstream: start codes kept", startCodesKept},
        {"bitstream: every SPS rewritten", everySpsRewritten},
        {"bitstream: stream without SPS", streamWithoutSps},
        {"bitstream: containsSps", containsSpsFindsTheSps},
        {"bitstream: truncated SPS refused", truncatedSpsRefused},
        {"bitstream: code points outside 0..255 refused", codePointsOutsideTheRangeRefused},
        {"bitstream: malformed SPS refused", malformedSpsRefused},
        {"bitstream: every prefix handled", everyPrefixHandled},
        {"bitstream: mutations handled", mutationsHandled},
    };
}

}  // namespace spscolour::test
