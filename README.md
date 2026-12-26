# spscolour: fix wrong color tags in H.264 and HEVC without re-encoding

Video looks washed out, too dark or slightly off because the file says the wrong thing about its colors? spscolour rewrites that label and leaves the picture alone. It reads and rewrites the colour description (primaries, transfer, matrix and full or limited range) in the sequence parameter sets (SPS) of H.264 and HEVC (H.265) streams. Every other bit stays as it was.

```sh
spscolour read hevc clip.hevc
spscolour rewrite hevc clip.hevc fixed.hevc 1 1 1 limited     # mark it as BT.709, limited range
```

It is a small C++20 library and a command-line tool with no dependencies. It works on raw Annex B streams, not on MP4 or MKV files directly.

**Have FFmpeg?** Then its `h264_metadata` and `hevc_metadata` filters do the same job. spscolour is for when you don't, such as in Android native code behind MediaCodec.

## Why

Hardware encoders, such as the ones behind Android's MediaCodec, write these fields from a handful of settings. Some descriptions can't be expressed that way at all, for example "primaries unspecified, matrix BT.2020", and different devices write different values for the same request. If you record with a hardware encoder and need the file to say exactly what you rendered, you have to patch the encoder's output yourself. This library does that on the stream as the encoder hands it over, before it goes into a container.

## What it does

- **Reads** the first SPS of a stream and reports the colour fields, filling in what a decoder assumes for absent ones (2, "unspecified", and limited range).
- **Rewrites** every base-layer SPS so it carries exactly the description you give. If an SPS has no VUI, one is added that holds only the colour fields. Everything else is copied bit for bit: other NAL units, other SPS fields, start codes, and emulation-prevention bytes are redone correctly.
- **Refuses rather than guesses.** If an SPS can't be parsed exactly, the call fails and the stream is left alone, because a damaged SPS makes a whole file unplayable.

It parses as far as the colour fields and no further. For H.264 that includes scaling lists and every POC type. For HEVC it includes profile, tier and level sub-layers, scaling lists, and short-term reference picture sets with inter prediction (Intel Quick Sync writes those; x265 doesn't).

## Use

```cpp
#include "spscolour/spscolour.h"

spscolour::ColourDescription d;
d.primaries = 2;  // unspecified
d.transfer = 2;   // unspecified
d.matrix = 9;     // BT.2020 non-constant luminance
d.fullRange = false;

std::vector<std::uint8_t> out;
std::string error;
if (!spscolour::rewriteSpsColour(spscolour::VideoCodec::HEVC, encoderOutput, d, out, error)) {
    // `out` is empty and `error` says why; pass the original through unchanged.
}
```

`containsSps()` is a cheap scan of NAL headers, so you only call the rewrite on buffers that need it.

The command-line tool works on raw elementary stream files (`.h264`, `.hevc`):

```
spscolour read <h264|hevc> <stream file>
spscolour rewrite <h264|hevc> <in file> <out file> <primaries> <transfer> <matrix> <full|limited>
```

Code points are the ones from ITU-T H.273.

## Build and test

```
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
./build/spscolour_tests
python3 -m pytest tests/integration
```

- The unit tests (6,867 checks) use parameter sets taken from real encoders: libx264 and libx265 as bundled with FFmpeg 8.0, and Intel Quick Sync (`h264_qsv`, `hevc_qsv`). The expected values come from FFmpeg's `trace_headers` filter, not from this parser. A rewrite is checked bit for bit with a separate small reader in the tests. They also cover every truncated prefix of each sample and thousands of random mutations.
- The end-to-end test (38 cases) encodes short clips with libx264 and libx265 over a range of profiles and options, rewrites them with the tool, and checks with FFmpeg that every SPS reads the requested fields and that the decoded pictures hash the same as the original's. It needs `ffmpeg` on the PATH and pytest, and skips otherwise.

## Limits

- Base layer only: H.264 NAL type 7 and HEVC type 33 with layer id 0. Subset SPS, extension parameter sets and other layers pass through untouched.
- Parsing stops at the colour fields, so damage later in an SPS isn't noticed. It comes out as damaged as it went in.
- Annex B byte streams only. For MP4 or MKV, rewrite the parameter sets in the codec configuration record yourself, or work on the stream before muxing.

## Licence

MIT. See `LICENSE`.
