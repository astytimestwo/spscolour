"""The SPS colour reader and rewriter (src/spscolour.cpp) on real encoder output.

For a matrix of libx264 and libx265 settings, a short elementary stream is encoded, its colour
description is rewritten by the command-line tool spscolour, and the result is checked with
FFmpeg rather than with this project's code: trace_headers must read the requested fields in
every sequence parameter set, and the decoded pictures must hash the same as the original's.
The tool's reading of each original stream is compared with trace_headers too.

Needs the CMake build (in build/, or the folder SPSCOLOUR_BUILD names) and ffmpeg on PATH;
skips, saying which is missing, without them.
"""
from __future__ import annotations

import os
import re
import shutil
import subprocess
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[2]
BUILD = Path(os.environ.get("SPSCOLOUR_BUILD", REPO / "build"))
TOOL_NAME = "spscolour.exe" if os.name == "nt" else "spscolour"
TOOL = BUILD / TOOL_NAME
FFMPEG = shutil.which("ffmpeg")

pytestmark = [
    pytest.mark.skipif(not TOOL.is_file(), reason=f"{TOOL} not built; build with CMake first"),
    pytest.mark.skipif(FFMPEG is None, reason="ffmpeg is not on PATH"),
]

FRAMES = 10
# A key frame every 4 frames, so each stream repeats its parameter sets and "every SPS" means
# more than one.
KEY_INTERVAL = 4


@dataclass(frozen=True)
class Case:
    name: str
    codec: str  # "h264" or "hevc", as the tool and FFmpeg's raw muxers name them
    size: str
    args: tuple[str, ...]  # encoder options


def _x264(profile: str, label: str, options: tuple[str, ...], size: str) -> Case:
    pix_fmt = "yuv420p10le" if profile == "high10" else "yuv420p"
    args = ("-pix_fmt", pix_fmt, "-c:v", "libx264", "-profile:v", profile, *options)
    return Case(f"x264-{profile}-{label}-{size}", "h264", size, args)


def _x265(profile: str, label: str, params: str | None, size: str) -> Case:
    pix_fmt = "yuv420p10le" if profile == "main10" else "yuv420p"
    all_params = "log-level=error" + (":" + params if params else "")
    args = ("-pix_fmt", pix_fmt, "-c:v", "libx265", "-profile:v", profile, "-x265-params", all_params)
    return Case(f"x265-{profile}-{label}-{size}", "hevc", size, args)


# Encoder settings by name: the default VUI, a colour description, full range, scaling matrices
# and (for x264) no B-frames, which makes it use picture order count type 2.
X264_OPTIONS = [
    ("default", ()),
    ("bt709", ("-x264-params", "colorprim=bt709:transfer=bt709:colormatrix=bt709")),
    ("bt2020-pq-full", ("-x264-params", "colorprim=bt2020:transfer=smpte2084:colormatrix=bt2020nc:fullrange=on")),
    ("full-range", ("-x264-params", "fullrange=on")),
    ("cqm-jvt", ("-x264-params", "cqm=jvt")),
    ("no-b-frames", ("-bf", "0")),
]
X265_PARAMS = [
    ("default", None),
    ("bt709", "colorprim=bt709:transfer=bt709:colormatrix=bt709"),
    ("full-range", "range=full"),
    ("scaling-list", "scaling-list=default"),
]


def _cases() -> list[Case]:
    cases = []
    for profile in ("baseline", "main", "high", "high10"):
        for label, options in X264_OPTIONS:
            # Only the High profiles allow a custom quantisation matrix.
            if label == "cqm-jvt" and profile in ("baseline", "main"):
                continue
            cases.append(_x264(profile, label, options, "320x240"))
        cases.append(_x264(profile, "default", (), "1920x1080"))
    for profile in ("main", "main10"):
        for label, params in X265_PARAMS:
            cases.append(_x265(profile, label, params, "320x240"))
        # Not a multiple of x265's 8-pixel minimum coding block, so the SPS carries a conformance
        # window (as 1920x1080 does for H.264's 16-pixel macroblocks); 1080 lines would not, and
        # take x265 many times as long.
        cases.append(_x265(profile, "default", None, "330x250"))
    return cases


CASES = _cases()

# What each case is rewritten to (primaries, transfer, matrix, range). Every case gets two,
# taken in turn from this list, so every target meets both codecs and many settings.
TARGETS = [
    (2, 2, 9, "limited"),
    (1, 2, 1, "limited"),
    (9, 2, 9, "full"),
    (12, 8, 6, "full"),
    (1, 1, 1, "limited"),
    (0, 0, 0, "limited"),
    (255, 255, 255, "full"),
]
TARGETS_PER_CASE = 2


def _targets(index: int) -> list[tuple[int, int, int, str]]:
    return [TARGETS[(index * TARGETS_PER_CASE + k) % len(TARGETS)] for k in range(TARGETS_PER_CASE)]


# --- FFmpeg -------------------------------------------------------------------------------

def _run(args: list[str]) -> subprocess.CompletedProcess:
    # FFmpeg reads the console for commands unless told not to, and then several at once wait
    # on it; it gets no input at all.
    if args[0] == FFMPEG:
        args = [args[0], "-nostdin", *args[1:]]
    return subprocess.run(
        args, stdin=subprocess.DEVNULL, capture_output=True, text=True, errors="replace", timeout=120
    )


def _encode(case: Case, path: Path) -> None:
    result = _run([
        FFMPEG, "-hide_banner", "-loglevel", "error", "-y",
        "-f", "lavfi", "-i", f"testsrc2=size={case.size}:rate=25",
        "-frames:v", str(FRAMES), "-g", str(KEY_INTERVAL),
        *case.args, "-f", case.codec, str(path),
    ])
    assert result.returncode == 0, f"{case.name}: encoding failed: {result.stderr}"


_FIELD = re.compile(r"^\[trace_headers @ [^\]]+\] (\d+)\s+(\S+)\s+[01]+ = (-?\d+)$")
_SECTION = re.compile(r"^\[trace_headers @ [^\]]+\] ([A-Za-z].*)$")


def _traced_sps(path: Path, codec: str) -> list[list[tuple[str, int]]]:
    """Every SPS of the stream as FFmpeg's trace_headers reads it: its fields in order."""
    result = _run([
        FFMPEG, "-hide_banner", "-f", codec, "-i", str(path),
        "-c:v", "copy", "-bsf:v", "trace_headers", "-f", "null", "-",
    ])
    assert result.returncode == 0, f"trace_headers failed on {path.name}: {result.stderr[-2000:]}"
    sps_list: list[list[tuple[str, int]]] = []
    current: list[tuple[str, int]] | None = None
    for line in result.stderr.splitlines():
        field = _FIELD.match(line)
        if field:
            if current is not None:
                current.append((field.group(2), int(field.group(3))))
            continue
        section = _SECTION.match(line)
        if section:
            current = [] if section.group(1).strip() == "Sequence Parameter Set" else None
            if current is not None:
                sps_list.append(current)
    return sps_list


# The fields a rewrite may change, from the head of vui_parameters() up to the colour
# description (FFmpeg prints the same names for both codecs), and the trailing bits, whose
# count follows the alignment.
_REWRITTEN_FIELDS = {
    "vui_parameters_present_flag", "aspect_ratio_info_present_flag", "aspect_ratio_idc", "sar_width",
    "sar_height", "overscan_info_present_flag", "overscan_appropriate_flag", "video_signal_type_present_flag",
    "video_format", "video_full_range_flag", "colour_description_present_flag", "colour_primaries",
    "transfer_characteristics", "matrix_coefficients", "matrix_coeffs",
    "rbsp_stop_one_bit", "rbsp_alignment_zero_bit",
}


def _kept_fields(sps: list[tuple[str, int]]) -> list[tuple[str, int]]:
    """The fields a rewrite must keep: all before the VUI, and all of it after the colour description."""
    return [(name, value) for name, value in sps if name not in _REWRITTEN_FIELDS]


def _colour(fields: list[tuple[str, int]]) -> dict[str, int | str]:
    """The colour fields of a traced SPS, with the values the standards infer when absent."""
    sps = dict(fields)
    vui = sps.get("vui_parameters_present_flag", 0)
    signal = vui and sps.get("video_signal_type_present_flag", 0)
    description = signal and sps.get("colour_description_present_flag", 0)
    # FFmpeg 8 prints matrix_coefficients for both codecs; older versions print matrix_coeffs
    # for HEVC.
    matrix = sps.get("matrix_coefficients", sps.get("matrix_coeffs"))
    return {
        "vui": int(vui),
        "signal": int(signal),
        "description": int(description),
        "format": sps["video_format"] if signal else 5,
        "primaries": sps["colour_primaries"] if description else 2,
        "transfer": sps["transfer_characteristics"] if description else 2,
        "matrix": matrix if description else 2,
        "range": ("full" if sps["video_full_range_flag"] else "limited") if signal else "limited",
    }


def _frame_hashes(path: Path, codec: str) -> list[str]:
    """Per-frame hashes of the decoded pictures."""
    result = _run([FFMPEG, "-v", "error", "-f", codec, "-i", str(path), "-f", "framemd5", "-"])
    assert result.returncode == 0, f"decoding {path.name} failed: {result.stderr}"
    return [line for line in result.stdout.splitlines() if line and not line.startswith("#")]


def _decoding_errors(path: Path, codec: str) -> str:
    """What the decoder reports about the stream; with -v error, anything at all is an error."""
    result = _run([FFMPEG, "-v", "error", "-f", codec, "-i", str(path), "-f", "null", "-"])
    return result.stderr if result.returncode == 0 else f"exit code {result.returncode}: {result.stderr}"


# --- The tool -----------------------------------------------------------------------------

_TOOL_READ = re.compile(
    r"^vui=(\d) signal=(\d) description=(\d) format=(\d+) primaries=(\d+) transfer=(\d+) "
    r"matrix=(\d+) range=(full|limited)$"
)


def _tool_read(path: Path, codec: str) -> dict[str, int | str]:
    result = _run([str(TOOL), "read", codec, str(path)])
    assert result.returncode == 0, f"{TOOL_NAME} read failed on {path.name}: {result.stderr}"
    match = _TOOL_READ.match(result.stdout.strip())
    assert match, f"unexpected output from {TOOL_NAME} read: {result.stdout!r}"
    keys = ["vui", "signal", "description", "format", "primaries", "transfer", "matrix"]
    read: dict[str, int | str] = {key: int(value) for key, value in zip(keys, match.groups()[:7])}
    read["range"] = match.group(8)
    return read


def _tool_rewrite(source: Path, target: Path, codec: str, description: tuple[int, int, int, str]) -> None:
    primaries, transfer, matrix, colour_range = description
    result = _run([
        str(TOOL), "rewrite", codec, str(source), str(target),
        str(primaries), str(transfer), str(matrix), colour_range,
    ])
    assert result.returncode == 0, f"{TOOL_NAME} rewrite failed on {source.name}: {result.stderr}"


# --- The checks ---------------------------------------------------------------------------

def _check_case(index: int, case: Case, directory: Path) -> list[str]:
    """Runs one case; returns what went wrong, or nothing."""
    try:
        return _run_case(index, case, directory)
    except AssertionError as failure:
        # A helper gave up (a tool or FFmpeg failed): that is this case's failure alone.
        return [f"{case.name}: {failure}"]


def _run_case(index: int, case: Case, directory: Path) -> list[str]:
    problems: list[str] = []
    original = directory / f"{case.name}.{case.codec}"
    _encode(case, original)

    traced = _traced_sps(original, case.codec)
    if len(traced) < 2:
        return [f"{case.name}: expected the parameter sets to repeat, FFmpeg found {len(traced)} SPS"]
    first = _colour(traced[0])
    tool = _tool_read(original, case.codec)
    if tool != first:
        problems.append(f"{case.name}: the tool reads {tool}, trace_headers reads {first}")
    hashes = _frame_hashes(original, case.codec)
    errors = _decoding_errors(original, case.codec)
    if errors or len(hashes) != FRAMES:
        problems.append(f"{case.name}: the original decodes to {len(hashes)} frames with errors {errors!r}")

    for description in _targets(index):
        primaries, transfer, matrix, colour_range = description
        rewritten = directory / f"{case.name}-{primaries}-{transfer}-{matrix}-{colour_range}.{case.codec}"
        _tool_rewrite(original, rewritten, case.codec, description)
        label = f"{case.name} to {description}"

        after = _traced_sps(rewritten, case.codec)
        if len(after) != len(traced):
            problems.append(f"{label}: {len(traced)} SPS became {len(after)}")
        for number, (before_sps, after_sps) in enumerate(zip(traced, after)):
            got = _colour(after_sps)
            wanted = {
                "vui": 1, "signal": 1, "description": 1, "format": _colour(before_sps)["format"],
                "primaries": primaries, "transfer": transfer, "matrix": matrix, "range": colour_range,
            }
            if got != wanted:
                problems.append(f"{label}: SPS {number} reads {got}, wanted {wanted}")
            if _kept_fields(after_sps) != _kept_fields(before_sps):
                problems.append(f"{label}: SPS {number} changed outside the colour fields")

        if after and _tool_read(rewritten, case.codec) != _colour(after[0]):
            problems.append(f"{label}: the tool and trace_headers disagree on the rewritten stream")

        rewritten_errors = _decoding_errors(rewritten, case.codec)
        if rewritten_errors:
            problems.append(f"{label}: decoding reports {rewritten_errors!r}")
        if _frame_hashes(rewritten, case.codec) != hashes:
            problems.append(f"{label}: the decoded pictures differ from the original's")
    return problems


@pytest.fixture(scope="module")
def results(tmp_path_factory: pytest.TempPathFactory) -> dict[str, list[str]]:
    """Runs every case at once: each is a handful of FFmpeg calls, and they are independent."""
    directory = tmp_path_factory.mktemp("sps_colour")
    # Both encoders use several threads each; more workers than this only make them queue.
    workers = min(8, os.cpu_count() or 1)
    with ThreadPoolExecutor(max_workers=workers) as pool:
        futures = {case.name: pool.submit(_check_case, i, case, directory) for i, case in enumerate(CASES)}
        return {name: future.result() for name, future in futures.items()}


@pytest.mark.parametrize("case", CASES, ids=[case.name for case in CASES])
def test_rewrite_checked_by_ffmpeg(case: Case, results: dict[str, list[str]]) -> None:
    problems = results[case.name]
    assert not problems, "\n".join(problems)


def test_cases_are_distinct_and_cover_every_target() -> None:
    assert len({case.name for case in CASES}) == len(CASES)
    assert len({(case.codec, case.size, case.args) for case in CASES}) == len(CASES)
    used = {target for i in range(len(CASES)) for target in _targets(i)}
    assert used == set(TARGETS)
    assert {case.codec for case in CASES} == {"h264", "hevc"}


def test_tool_refuses_a_stream_it_cannot_parse(tmp_path: Path) -> None:
    # An H.264 SPS whose forbidden_zero_bit is set, followed by nothing.
    damaged = tmp_path / "damaged.h264"
    damaged.write_bytes(bytes.fromhex("00000001e764000aacd94426c044000003000400000300c83c489658"))
    out = tmp_path / "out.h264"
    result = _run([str(TOOL), "rewrite", "h264", str(damaged), str(out), "1", "1", "1", "limited"])
    assert result.returncode == 1
    assert "forbidden_zero_bit" in result.stderr
    assert not out.exists()
