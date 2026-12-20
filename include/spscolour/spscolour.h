// Reading and rewriting the colour description inside coded video: the VUI fields of the
// sequence parameter sets (SPS) of H.264 (ITU-T H.264 section 7.3.2.1, annex E) and HEVC
// (ITU-T H.265 section 7.3.2.2, annex E).
//
// Why: a hardware encoder writes these fields from a few platform settings that cannot express
// every description (for example "primaries unspecified, matrix BT.2020"), and what it writes
// differs between devices. A recorder can therefore set the fields itself in the encoder's
// output, and read them back to report what a file really carries.
//
// A "stream" here is a byte stream of NAL units, each preceded by a start code (00 00 01 or
// 00 00 00 01), as hardware encoders such as Android's MediaCodec deliver codec configuration
// and frames.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace spscolour {

enum class VideoCodec { H264, HEVC };

// ITU-T H.273 code points used below.
namespace h273 {
inline constexpr int kUnspecified = 2;
inline constexpr int kPrimariesBt709 = 1;
inline constexpr int kPrimariesBt2020 = 9;
inline constexpr int kPrimariesP3D65 = 12;
inline constexpr int kTransferLinear = 8;
inline constexpr int kMatrixBt709 = 1;
inline constexpr int kMatrixBt601 = 6;  // SMPTE 170M; the same coefficients as code 5
inline constexpr int kMatrixBt2020Ncl = 9;
}  // namespace h273

// The four fields with which a video stream says how its samples are to be read.
// Values are ITU-T H.273 code points.
struct ColourDescription {
    int primaries = h273::kUnspecified;  // colour_primaries
    int transfer = h273::kUnspecified;   // transfer_characteristics
    int matrix = h273::kUnspecified;     // matrix_coefficients
    bool fullRange = false;              // video_full_range_flag

    friend bool operator==(const ColourDescription&, const ColourDescription&) = default;
};

// For a log or a report, for example "primaries 2, transfer 2, matrix 9, limited range".
std::string toString(const ColourDescription& description);

// What one sequence parameter set says about colour.
struct SpsColourInfo {
    bool hasVui = false;                // vui_parameters_present_flag
    bool hasVideoSignalType = false;    // video_signal_type_present_flag
    bool hasColourDescription = false;  // colour_description_present_flag
    // What a decoder takes from this SPS: the values written, and for every part that is
    // absent the value the standard infers (primaries, transfer and matrix 2, limited range).
    ColourDescription description;
    int videoFormat = 5;  // video_format; 5 (unspecified) when absent
};

// Reads the first SPS of `stream`. False, with the reason in `error`, when the stream holds
// no SPS or the SPS cannot be parsed.
bool readSpsColour(VideoCodec codec, std::span<const std::uint8_t> stream, SpsColourInfo& info, std::string& error);

// An SPS here is one of the base layer: H.264 NAL unit type 7, HEVC type 33 with layer id 0.
// Subset and extension parameter sets and those of other layers pass through untouched.
//
// Writes to `out` a copy of `stream` in which every SPS carries exactly `description`:
// video_signal_type_present_flag and colour_description_present_flag are 1 and the four
// fields hold the description (a VUI is added to an SPS that has none; video_format keeps
// its value, or is 5 where it was absent). Everything else is kept bit for bit: every other
// NAL unit, every other syntax element of each SPS, and each start code as it was.
// False, with the reason in `error` and `out` empty, when an SPS cannot be parsed: a stream
// is never changed on a guess. (Parsing ends with the colour fields, so an SPS damaged after
// them is not noticed; it comes out as damaged as it went in.)
bool rewriteSpsColour(VideoCodec codec, std::span<const std::uint8_t> stream, const ColourDescription& description,
                      std::vector<std::uint8_t>& out, std::string& error);

// True when the stream has an SPS before its first coded slice, or anywhere if it has no
// slice. A cheap scan of NAL headers, to decide whether a frame needs rewriteSpsColour.
bool containsSps(VideoCodec codec, std::span<const std::uint8_t> stream);

}  // namespace spscolour
