// spscolour: the SPS colour reader and rewriter on files, so that real
// encoder output can be checked against FFmpeg (tests/integration/test_sps_colour.py).
//
//   spscolour read <h264|hevc> <stream file>
//   spscolour rewrite <h264|hevc> <in file> <out file> <primaries> <transfer> <matrix> <full|limited>
//
// Exit code 0 on success; 1 with the reason on stderr otherwise, and then nothing is written.
#include <charconv>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "spscolour/spscolour.h"

namespace {

int usage() {
    std::cerr << "usage: spscolour read <h264|hevc> <stream file>\n"
                 "       spscolour rewrite <h264|hevc> <in file> <out file> <primaries> <transfer> "
                 "<matrix> <full|limited>\n";
    return 1;
}

bool parseCodec(std::string_view text, spscolour::VideoCodec& codec) {
    if (text == "h264") {
        codec = spscolour::VideoCodec::H264;
        return true;
    }
    if (text == "hevc") {
        codec = spscolour::VideoCodec::HEVC;
        return true;
    }
    return false;
}

bool parseInt(std::string_view text, int& value) {
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    return ec == std::errc() && ptr == text.data() + text.size();
}

bool readFile(const char* path, std::vector<std::uint8_t>& bytes) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return !in.bad();
}

int read(spscolour::VideoCodec codec, const char* path) {
    std::vector<std::uint8_t> stream;
    if (!readFile(path, stream)) {
        std::cerr << "cannot read " << path << "\n";
        return 1;
    }
    spscolour::SpsColourInfo info;
    std::string error;
    if (!spscolour::readSpsColour(codec, stream, info, error)) {
        std::cerr << error << "\n";
        return 1;
    }
    std::cout << "vui=" << info.hasVui << " signal=" << info.hasVideoSignalType
              << " description=" << info.hasColourDescription << " format=" << info.videoFormat
              << " primaries=" << info.description.primaries << " transfer=" << info.description.transfer
              << " matrix=" << info.description.matrix
              << " range=" << (info.description.fullRange ? "full" : "limited") << "\n";
    return 0;
}

int rewrite(spscolour::VideoCodec codec, char** args) {
    spscolour::ColourDescription description;
    const std::string_view range = args[6];
    if (!parseInt(args[3], description.primaries) || !parseInt(args[4], description.transfer) ||
        !parseInt(args[5], description.matrix) || (range != "full" && range != "limited")) {
        return usage();
    }
    description.fullRange = range == "full";

    std::vector<std::uint8_t> stream;
    if (!readFile(args[1], stream)) {
        std::cerr << "cannot read " << args[1] << "\n";
        return 1;
    }
    std::vector<std::uint8_t> rewritten;
    std::string error;
    if (!spscolour::rewriteSpsColour(codec, stream, description, rewritten, error)) {
        std::cerr << error << "\n";
        return 1;
    }
    std::ofstream out(args[2], std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(rewritten.data()), static_cast<std::streamsize>(rewritten.size()));
    out.close();
    if (!out) {
        std::cerr << "cannot write " << args[2] << "\n";
        return 1;
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    spscolour::VideoCodec codec{};
    if (argc < 3 || !parseCodec(argv[2], codec)) return usage();
    const std::string_view command = argv[1];
    if (command == "read" && argc == 4) return read(codec, argv[3]);
    // args: codec, in, out, primaries, transfer, matrix, range
    if (command == "rewrite" && argc == 9) return rewrite(codec, argv + 2);
    return usage();
}
