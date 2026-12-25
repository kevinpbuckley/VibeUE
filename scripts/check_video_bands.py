# Copyright Buckley Builds LLC 2026 All Rights Reserved.
"""Find unintended near-black bands at the edges of a recorded video.

Post-recording check for clips from SceneCaptureToolset's RecordViewport (or any video): some
frames, often frame 0, can come out with near-black rows along an edge while the rest of the
frame shows the scene, and the recorder still reports success. This reads every frame through
ffmpeg and reports, per frame, the near-black edge bands it finds.

Frames are scaled to ANALYSIS_SIZE (320x180) before measuring, so a band is found only when it
covers at least one whole analysis line: about height/180 source rows at the top or bottom (6 at
1080p) and width/320 source columns at the left or right (6 at 1920 wide). Thinner bands can be
missed. `rows` and `fraction` are approximate (about one analysis line either way).

Not reported as bands (both rules look at judged frames only):
  * a letterbox or pillarbox: near-black bars on two OPPOSITE edges, of the same size (within
    LETTERBOX_TOLERANCE lines), on every judged frame. A frame where BOTH bars reach up to
    LETTERBOX_TOLERANCE lines past their usual size is still a letterbox (the bar's edge line
    reads dark or not depending on the scene's brightness); a band past one bar alone, or
    further than that, is reported;
  * dim frames: a frame whose area outside its edge bands is near-black on average (at or below
    DARK_LEVEL), or under DIM_RATIO of the clip's median brightness (black frames, the dim part
    of a fade to or from black). They are listed in `dark_frames` and not judged. A clip with
    no frame left to judge gets the verdict "inconclusive".

Limits: a shot whose edge is genuinely near-black (night sky, a black wall filling the edge) on
some frames reads as a band, and so can the brighter part of a fade of such a shot; check the
listed frames. A one-sided bar on every frame is reported.

Completeness: a decode error anywhere in the file is an error (ffmpeg -xerror), and so is a
decoded frame count that differs from the count the container declares (ffprobe `nb_frames`,
e.g. MP4/MOV). That catches a file cut short after its index was written. Containers that
declare no count (MKV, WebM) are compared with their readable packet count instead, which
catches dropped or undecodable packets but not a file cut short at a packet boundary.
Each ffprobe/ffmpeg run is killed after `timeout` seconds and the check fails.

Stdlib only; needs `ffmpeg` and `ffprobe` on PATH (or pass `ffmpeg=` / `ffprobe=`). Exit codes:
0 clean, 2 bands found, 3 inconclusive, 64 usage or unreadable, incomplete or timed-out video,
69 ffmpeg or ffprobe not found.

    python scripts/check_video_bands.py Saved/VideoCaptures/clip.mp4

    import check_video_bands
    report = check_video_bands.check_video_bands("clip.mp4")   # dict, see check_video_bands()
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import statistics
import subprocess
import sys
import threading
from typing import Any, Callable

DARK_LEVEL = 24             # luma 0-255 (full range) at or below which a pixel is near-black
ROW_DARK_FRACTION = 0.9     # an edge line is dark when at least this share of its pixels is
DIM_RATIO = 0.5             # a frame is judged only when the rest of it is at least this share
                            # of the clip's median brightness (and brighter than DARK_LEVEL)
LETTERBOX_TOLERANCE = 2     # lines two opposite bars may differ by and still count as a letterbox
ANALYSIS_SIZE = (320, 180)  # frames are scaled to this before measuring
TIMEOUT = 600.0             # seconds each ffprobe/ffmpeg run may take before it is killed
STDERR_TAIL = 64 * 1024     # bytes of a tool's stderr kept for error messages

SIDES = ("top", "bottom", "left", "right")
PAIRS = (("top", "bottom"), ("left", "right"))


class VideoBandCheckError(RuntimeError):
    """The video could not be checked (unreadable, decode error, incomplete, timed out)."""


class FfmpegNotFoundError(VideoBandCheckError):
    """ffmpeg or ffprobe is not on PATH and no usable path was given."""


def _edge_depth(dark_rows: list[bool]) -> int:
    depth = 0
    for dark in dark_rows:
        if not dark:
            break
        depth += 1
    return depth


def measure_frame(pixels: bytes, width: int, height: int, dark_level: int = DARK_LEVEL,
                  row_dark_fraction: float = ROW_DARK_FRACTION) -> dict[str, Any]:
    """Measure one 8-bit grey frame: dark depth per side (lines) and mean luma of the rest."""
    if len(pixels) != width * height:
        raise ValueError(f"expected {width * height} bytes, got {len(pixels)}")
    dark = bytes(pixels).translate(bytes(1 if v <= dark_level else 0 for v in range(256)))
    row_counts = [sum(dark[y * width:(y + 1) * width]) for y in range(height)]
    col_counts = [sum(dark[x::width]) for x in range(width)]
    row_dark = [c >= row_dark_fraction * width for c in row_counts]
    col_dark = [c >= row_dark_fraction * height for c in col_counts]
    depth = {
        "top": _edge_depth(row_dark),
        "bottom": _edge_depth(row_dark[::-1]),
        "left": _edge_depth(col_dark),
        "right": _edge_depth(col_dark[::-1]),
    }
    y0, y1 = depth["top"], height - depth["bottom"]
    x0, x1 = depth["left"], width - depth["right"]
    if y0 >= y1 or x0 >= x1:
        return {"depth": depth, "content_luma": 0.0}
    total = sum(sum(pixels[y * width + x0:y * width + x1]) for y in range(y0, y1))
    return {"depth": depth, "content_luma": total / ((y1 - y0) * (x1 - x0))}


def judge(frames: list[dict[str, Any]], width: int, height: int, dark_level: int = DARK_LEVEL,
          dim_ratio: float = DIM_RATIO,
          letterbox_tolerance: int = LETTERBOX_TOLERANCE) -> dict[str, Any]:
    """Turn per-frame measurements (from measure_frame) into the report (see check_video_bands)."""
    if not frames:
        raise ValueError("no frames to judge")
    floor = dim_ratio * statistics.median(f["content_luma"] for f in frames)
    # Judged: brighter than near-black (strict) and at least dim_ratio of the median (inclusive).
    judged = [i for i, f in enumerate(frames)
              if f["content_luma"] > dark_level and f["content_luma"] >= floor]
    judged_set = set(judged)
    dark_frames = [i for i in range(len(frames)) if i not in judged_set]
    # A bar present on every judged frame, matched by one on the opposite edge, is a letterbox.
    steady = {s: min((frames[i]["depth"][s] for i in judged), default=0) for s in SIDES}
    exempt = dict.fromkeys(SIDES, 0)
    for a, b in PAIRS:
        if steady[a] > 0 and steady[b] > 0 and abs(steady[a] - steady[b]) <= letterbox_tolerance:
            exempt[a], exempt[b] = steady[a], steady[b]
    span = {"top": height, "bottom": height, "left": width, "right": width}
    band_frames = []
    for i in judged:
        depth = frames[i]["depth"]
        allowed = dict(exempt)
        for a, b in PAIRS:
            # Both bars of a letterbox a little deeper on the same frame: the bar edge, not a band.
            grow = (depth[a] - exempt[a], depth[b] - exempt[b])
            if exempt[a] and 0 < min(grow) and max(grow) <= letterbox_tolerance:
                allowed[a], allowed[b] = depth[a], depth[b]
        bands = []
        for s in SIDES:
            rows = depth[s]
            if rows > allowed[s]:
                bands.append({"side": s, "rows": rows, "fraction": round(rows / span[s], 4)})
        if bands:
            band_frames.append({"frame": i, "bands": bands})
    letterbox = {s: exempt[s] for s in SIDES if exempt[s]}
    return {
        "frames": len(frames),
        "judged_frames": len(judged),
        "dark_frames": dark_frames,
        "letterbox": letterbox,
        "band_frames": band_frames,
        "verdict": "bands" if band_frames else ("clean" if judged else "inconclusive"),
    }


def _resolve_tools(ffmpeg: str | None, ffprobe: str | None) -> tuple[list[str], list[str]]:
    """Command prefixes for ffmpeg and ffprobe (ffprobe defaults to the one beside ffmpeg)."""
    found = shutil.which(ffmpeg or "ffmpeg")
    if not found:
        raise FfmpegNotFoundError(
            f"ffmpeg not found ({ffmpeg or 'ffmpeg'!r}); install it and put it on PATH, or pass ffmpeg=<path>")
    probe = shutil.which(ffprobe) if ffprobe else None
    if not ffprobe:
        folder, name = os.path.split(found)
        sibling = os.path.join(folder, name.lower().replace("ffmpeg", "ffprobe", 1))
        probe = sibling if os.path.isfile(sibling) and sibling != found else shutil.which("ffprobe")
    if not probe:
        raise FfmpegNotFoundError(
            f"ffprobe not found ({ffprobe or 'ffprobe'!r}); it ships with ffmpeg: put it on PATH, "
            "or pass ffprobe=<path>")
    return [found], [probe]


def _run_tool(cmd: list[str], label: str, timeout: float, on_stdout: Callable[[bytes], None],
              read_size: int = 65536) -> tuple[int, str]:
    """Run `cmd`, feeding stdout to `on_stdout` in chunks; return (exit code, stderr tail).

    stderr is drained on a thread and only its last STDERR_TAIL bytes are kept; the process is
    killed after `timeout` seconds (VideoBandCheckError) and always reaped before returning. A tool that
    cannot be started raises FfmpegNotFoundError when it is gone, VideoBandCheckError otherwise.
    """
    try:
        proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE)
    except FileNotFoundError as exc:
        raise FfmpegNotFoundError(f"{label}: {cmd[0]!r} could not be started, it is gone ({exc})") from exc
    except OSError as exc:
        raise VideoBandCheckError(f"{label}: {cmd[0]!r} could not be started ({exc})") from exc
    tail = bytearray()
    timed_out = threading.Event()

    def drain() -> None:
        while True:
            chunk = proc.stderr.read(8192)
            if not chunk:
                return
            tail.extend(chunk)
            del tail[:-STDERR_TAIL]

    def expire() -> None:
        timed_out.set()
        proc.kill()

    reader = threading.Thread(target=drain, daemon=True)
    reader.start()
    timer = threading.Timer(timeout, expire)
    timer.daemon = True
    timer.start()
    try:
        while True:
            chunk = proc.stdout.read1(read_size)
            if not chunk:
                break
            on_stdout(chunk)
        # EOF can precede process exit. Keep the timeout armed while the tool
        # flushes diagnostics and returns its real status.
        proc.wait()
    finally:
        timer.cancel()
        if proc.poll() is None:
            proc.kill()
        code = proc.wait()
        reader.join()
        proc.stdout.close()
        proc.stderr.close()
    if timed_out.is_set():
        raise VideoBandCheckError(f"{label}: timed out after {timeout:g} s (process killed)")
    return code, tail.decode("utf-8", "replace").strip()


def _probe_count(probe: list[str], path: str, timeout: float) -> tuple[int, str]:
    """Frames the container declares for the first video stream: (count, "nb_frames"|"packets")."""
    for source, args in (("nb_frames", ["-show_entries", "stream=nb_frames"]),
                         ("packets", ["-count_packets", "-show_entries", "stream=nb_read_packets"])):
        out = bytearray()
        code, err = _run_tool([*probe, "-v", "error", "-select_streams", "v:0", *args,
                               "-of", "default=noprint_wrappers=1:nokey=1",
                               "-protocol_whitelist", "file", os.path.abspath(path)],
                              f"{path}: ffprobe", timeout,
                              lambda b: out.extend(b[:4096 - len(out)]))
        if code != 0:
            raise VideoBandCheckError(f"{path}: ffprobe exited {code}: {err[-500:]}")
        value = out.decode("ascii", "replace").split()
        if not value:
            raise VideoBandCheckError(f"{path}: no video stream")
        if value[0].isdigit() and int(value[0]) > 0:
            return int(value[0]), source
    raise VideoBandCheckError(f"{path}: ffprobe reports no frame count for the video stream")


def check_video_bands(path: str, *, ffmpeg: str | None = None, ffprobe: str | None = None,
                      dark_level: int = DARK_LEVEL,
                      row_dark_fraction: float = ROW_DARK_FRACTION,
                      dim_ratio: float = DIM_RATIO,
                      letterbox_tolerance: int = LETTERBOX_TOLERANCE,
                      analysis_size: tuple[int, int] = ANALYSIS_SIZE,
                      timeout: float = TIMEOUT) -> dict[str, Any]:
    """Check every frame of a local recording for near-black edge bands. Reads the file; writes nothing.

    Returns a JSON-ready dict:
      frames         frames decoded (every frame, in order; frame numbers below are 0-based)
      expected_frames  the container's frame count the decoded count was checked against
      frame_count_source  "nb_frames" (declared by the container) or "packets" (readable packets)
      judged_frames  frames bright enough to judge
      dark_frames    frame numbers not judged (black or dimmed, e.g. by a fade)
      letterbox      {side: lines} of steady opposite bars not reported, {} when none
      band_frames    [{"frame": n, "bands": [{"side", "rows", "fraction"}]}]: `rows` is the band's
                     depth in analysis lines (columns for left/right), `fraction` its approximate
                     share of the frame height (width for left/right)
      verdict        "bands", "clean", or "inconclusive" when no frame could be judged
    plus `video`, `analysis_size` and the thresholds used.
    Raises FfmpegNotFoundError without ffmpeg/ffprobe (also when one is gone by the time it is
    started), VideoBandCheckError when one cannot be started otherwise or for a video that is
    unreadable, fails to decode, decodes fewer or more frames than its container declares, or
    takes longer than `timeout` seconds in one ffprobe/ffmpeg run.
    """
    width, height = (int(v) for v in analysis_size)
    if width < 8 or height < 8:
        raise ValueError("analysis_size must be at least 8x8")
    if not 0 <= int(dark_level) <= 255:
        raise ValueError("dark_level must be 0..255")
    if not 0 < float(row_dark_fraction) <= 1:
        raise ValueError("row_dark_fraction must be in (0, 1]")
    if not 0 <= float(dim_ratio) <= 1:
        raise ValueError("dim_ratio must be in [0, 1]")
    if int(letterbox_tolerance) < 0:
        raise ValueError("letterbox_tolerance must be >= 0")
    if not 0 < float(timeout) < float("inf"):
        raise ValueError("timeout must be a positive number of seconds")
    # The input is a recording, never a URL or a tool option. Restrict nested
    # protocols too, since demuxers can otherwise follow network references.
    path = os.fspath(path)
    if path.replace("\\", "/").startswith("//") or ":" in os.path.splitdrive(path)[1]:
        raise VideoBandCheckError("expected a local recording file")
    exe, probe = _resolve_tools(ffmpeg, ffprobe)
    expected, source = _probe_count(probe, path, float(timeout))
    cmd = [*exe, "-nostdin", "-hide_banner", "-loglevel", "error", "-xerror",
           "-protocol_whitelist", "file", "-i", os.path.abspath(path),
           "-map", "0:v:0", "-vf", f"scale={width}:{height}:flags=area:out_range=full,format=gray",
           "-fps_mode", "passthrough", "-f", "rawvideo", "pipe:1"]
    frame_bytes = width * height
    frames: list[dict[str, Any]] = []
    pending = bytearray()

    def take(chunk: bytes) -> None:
        pending.extend(chunk)
        while len(pending) >= frame_bytes:
            frames.append(measure_frame(bytes(pending[:frame_bytes]), width, height, dark_level,
                                        row_dark_fraction))
            del pending[:frame_bytes]

    code, err = _run_tool(cmd, f"{path}: ffmpeg", float(timeout), take, frame_bytes)
    if code != 0:
        raise VideoBandCheckError(f"{path}: ffmpeg exited {code}: {err[-500:]}")
    if pending:
        raise VideoBandCheckError(f"{path}: truncated frame {len(frames)} from ffmpeg")
    if not frames:
        raise VideoBandCheckError(f"{path}: no video frames decoded")
    if len(frames) != expected:
        raise VideoBandCheckError(
            f"{path}: decoded {len(frames)} frames but the container declares {expected} "
            f"({source}); the file is incomplete or damaged")
    report = judge(frames, width, height, dark_level, dim_ratio, letterbox_tolerance)
    report.update({
        "video": path,
        "expected_frames": expected,
        "frame_count_source": source,
        "analysis_size": [width, height],
        "thresholds": {"dark_level": int(dark_level), "row_dark_fraction": float(row_dark_fraction),
                       "dim_ratio": float(dim_ratio),
                       "letterbox_tolerance": int(letterbox_tolerance),
                       "timeout": float(timeout)},
    })
    return report


class _Parser(argparse.ArgumentParser):
    def error(self, message: str) -> None:  # usage errors exit 64, not argparse's 2 (= bands)
        self.print_usage(sys.stderr)
        self.exit(64, f"{self.prog}: error: {message}\n")


def main(argv: list[str] | None = None) -> int:
    parser = _Parser(description=__doc__.split("\n\n")[0])
    parser.add_argument("video")
    parser.add_argument("--ffmpeg", help="path to ffmpeg (default: ffmpeg on PATH)")
    parser.add_argument("--ffprobe", help="path to ffprobe (default: beside ffmpeg, else on PATH)")
    parser.add_argument("--dark-level", type=int, default=DARK_LEVEL)
    parser.add_argument("--row-dark-fraction", type=float, default=ROW_DARK_FRACTION)
    parser.add_argument("--dim-ratio", type=float, default=DIM_RATIO)
    parser.add_argument("--letterbox-tolerance", type=int, default=LETTERBOX_TOLERANCE)
    parser.add_argument("--timeout", type=float, default=TIMEOUT,
                        help=f"seconds per ffprobe/ffmpeg run (default {TIMEOUT:g})")
    args = parser.parse_args(argv)
    try:
        report = check_video_bands(args.video, ffmpeg=args.ffmpeg, ffprobe=args.ffprobe,
                                   dark_level=args.dark_level,
                                   row_dark_fraction=args.row_dark_fraction,
                                   dim_ratio=args.dim_ratio,
                                   letterbox_tolerance=args.letterbox_tolerance,
                                   timeout=args.timeout)
    except FfmpegNotFoundError as exc:
        print(json.dumps({"verdict": "error", "error": str(exc)}))
        return 69
    except (VideoBandCheckError, ValueError) as exc:
        print(json.dumps({"verdict": "error", "error": str(exc)}))
        return 64
    print(json.dumps(report, indent=2))
    return {"clean": 0, "bands": 2}.get(report["verdict"], 3)


if __name__ == "__main__":
    sys.exit(main())
