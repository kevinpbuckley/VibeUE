# Copyright Buckley Builds LLC 2026 All Rights Reserved.
"""Offline regression test for scripts/check_video_bands.py (stdlib + ffmpeg, a few seconds).

Builds short synthetic clips with ffmpeg's lavfi sources and checks each verdict against what the
clip was built with. Negative controls (must be clean): a plain scene, a letterbox on every frame
(one line uneven), fades in and out, a dark scene. A black clip and a near-black one are inconclusive.
Positives: a band on frame 0, a band mid-clip, a band on a frame dimmed by an exposure drop, a one-sided
bar on every frame, a frame-0 band on two opposite edges and a band past a letterbox. A 1080p letterbox
whose bar edges read one line deeper on darker frames stays clean, except for one frame where only one
bar grows. A clip corrupted mid-file and an MP4 cut short after its index are refused. Fake ffmpeg and
ffprobe scripts (Python) check the stderr drain, the timeout and the frame-count rules without real
video.

    python scripts/tests/check_video_bands_regression.py
"""

import contextlib
import io
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

SCRIPTS_DIR = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPTS_DIR))

import check_video_bands as cvb  # noqa: E402

FRAMES = 30
SIZE = "640x360"   # analysis is 320x180, so source pixel counts halve
SCENE = f"testsrc2=s={SIZE}:r=30"
NEAR_BLACK = "0x0c0c0c"   # luma 12: near-black, not pure black
# Dark scene: a dim sky (luma ~26, noisy, so about half its pixels are near-black) over brighter ground.
DARK = (f"nullsrc=s={SIZE}:r=30,format=gray,"
        "geq=lum='clip(26+64*Y/H+30*(random(1)-0.5)\\,0\\,255)',format=yuv420p")


def _box(x, y, w, h, color=NEAR_BLACK, enable=None):
    box = f"drawbox=x={x}:y={y}:w={w}:h={h}:color={color}:t=fill"
    return box + (f":enable='{enable}'" if enable else "")


# name -> lavfi graph
FIXTURES = {
    "clean": SCENE,
    # Bars one analysis line apart (44 and 46 source rows), as uneven padding gives.
    "letterbox": f"{SCENE},{_box(0, 0, 'iw', 44, 'black')},{_box(0, 'ih-46', 'iw', 46, 'black')}",
    "fade": f"{SCENE},fade=t=in:s=0:n=10,fade=t=out:s=20:n=10",
    "dark_scene": DARK,
    "black": f"color=c=black:s={SIZE}:r=30",
    # A near-black screen with thin bright stripes: no edge line is 90% dark, but it is too dark to judge.
    "dim_stripes": f"nullsrc=s={SIZE}:r=30,format=gray,geq=lum='if(lt(mod(X\\,16)\\,2)\\,120\\,0)',format=yuv420p",
    # An exposure drop over the last third, with a band on one frame of it.
    "exposure_drop": f"{SCENE},eq=brightness=-0.15:enable='gte(n,20)',{_box(0, 0, 'iw', 20, enable='eq(n,25)')}",
    "frame0_top": f"{SCENE},{_box(0, 0, 'iw', 28, enable='eq(n,0)')}",
    "mid_top": f"{SCENE},{_box(0, 0, 'iw', 20, enable='between(n,12,14)')}",
    # A bar on the left edge on every frame, with a small bright overlay inside it.
    "left_bar": f"{SCENE},{_box(0, 0, 32, 'ih')},{_box(4, 100, 12, 12, 'white')}",
    "frame0_top_bottom": (f"{SCENE},{_box(0, 0, 'iw', 28, enable='eq(n,0)')},"
                          f"{_box(0, 'ih-28', 'iw', 28, enable='eq(n,0)')}"),
    "letterbox_frame0": (f"{SCENE},{_box(0, 0, 'iw', 44, 'black')},{_box(0, 'ih-44', 'iw', 44, 'black')},"
                         f"{_box(0, 0, 'iw', 72, enable='eq(n,0)')}"),
    # 1920x1080 with 65-row bars (10.83 analysis lines): the partly covered edge line reads dark over
    # grey 0x505050 (frames 10-29) but not over white (frames 0-9), so both bars read 10 or 11 lines.
    # Frame 5 (white) also has a 71-row top bar: one bar alone one line deeper, which is a band.
    "letterbox_jitter": ("color=c=0x505050:s=1920x1080:r=30,"
                         f"{_box(0, 0, 'iw', 'ih', 'white', enable='lt(n,10)')},"
                         f"{_box(0, 0, 'iw', 65, 'black')},{_box(0, 'ih-65', 'iw', 65, 'black')},"
                         f"{_box(0, 0, 'iw', 71, 'black', enable='eq(n,5)')}"),
}

# name -> {frame: {side: analysis lines}}, from the boxes above (source pixels / 2).
EXPECTED = {
    "clean": {},
    "letterbox": {},
    "fade": {},
    "dark_scene": {},
    "black": {},
    "dim_stripes": {},
    "exposure_drop": {25: {"top": 10}},
    "frame0_top": {0: {"top": 14}},
    "mid_top": {n: {"top": 10} for n in (12, 13, 14)},
    "left_bar": {n: {"left": 16} for n in range(FRAMES)},
    "frame0_top_bottom": {0: {"top": 14, "bottom": 14}},
    "letterbox_frame0": {0: {"top": 36}},
    "letterbox_jitter": {5: {"top": 11}},   # 71 / 6 = 11.8: line 11 is mostly white, not dark
}
INCONCLUSIVE = ("black", "dim_stripes")
LETTERBOX = {"letterbox": {"top": 22, "bottom": 23}, "letterbox_frame0": {"top": 22, "bottom": 22},
             "letterbox_jitter": {"top": 10, "bottom": 10}}

# Stands in for ffmpeg AND ffprobe (FAKE_MODE picks the behaviour); frames are 320x180, luma 200.
FAKE_TOOL = """import os, sys, time
mode = os.environ["FAKE_MODE"]
n = int(os.environ.get("FAKE_FRAMES", "3"))
if "-show_entries" in sys.argv:
    if mode == "probe_sleep":
        time.sleep(60)
    if mode == "probe_fail":
        print(n)
        sys.stderr.write("probe-failed")
        sys.exit(1)
    print(os.environ.get("FAKE_NB" if "stream=nb_frames" in sys.argv else "FAKE_PACKETS", str(n)))
    sys.exit(0)
if mode == "sleep":
    time.sleep(60)
if mode == "frames_then_sleep":
    sys.stdout.buffer.write(bytes(320 * 180))
    sys.stdout.flush()
    time.sleep(60)
if mode.startswith("flood"):
    for _ in range(8 * 1024):
        sys.stderr.buffer.write(b"x" * 1023 + b"\\n")
    sys.stderr.buffer.write(b"LAST-LINE\\n")
    sys.stderr.flush()
if mode == "flood_fail":
    sys.exit(1)
for _ in range(n):
    sys.stdout.buffer.write(bytes([200]) * (320 * 180))
if mode == "partial":
    sys.stdout.buffer.write(bytes(100))
sys.stdout.flush()
"""


def make_clip(folder, name):
    path = os.path.join(folder, name + ".mp4")
    subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i", FIXTURES[name],
                    "-frames:v", str(FRAMES), "-c:v", "mpeg4", "-q:v", "2", "-pix_fmt", "yuv420p", path],
                   check=True)
    return path


def _bands(report):
    return {b["frame"]: {x["side"]: x["rows"] for x in b["bands"]} for b in report["band_frames"]}


@unittest.skipUnless(shutil.which("ffmpeg"), "needs ffmpeg on PATH")
class VideoClipTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.reports = {}
        for name in FIXTURES:
            cls.reports[name] = cvb.check_video_bands(make_clip(cls.temp.name, name))

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def test_every_frame_decoded(self):
        for name, report in self.reports.items():
            with self.subTest(name):
                self.assertEqual(report["frames"], FRAMES)
                self.assertEqual((report["expected_frames"], report["frame_count_source"]), (FRAMES, "nb_frames"))
                self.assertEqual(report["analysis_size"], list(cvb.ANALYSIS_SIZE))

    def test_bands_match_construction(self):
        for name, expected in EXPECTED.items():
            with self.subTest(name):
                report = self.reports[name]
                got = _bands(report)
                self.assertEqual(sorted(got), sorted(expected), json.dumps(report["band_frames"])[:600])
                for frame, sides in expected.items():
                    self.assertEqual(sorted(got[frame]), sorted(sides))
                    for side, rows in sides.items():
                        self.assertLessEqual(abs(got[frame][side] - rows), 1, (frame, side, got[frame][side]))
                verdict = "bands" if expected else ("inconclusive" if name in INCONCLUSIVE else "clean")
                self.assertEqual(report["verdict"], verdict)

    def test_letterbox_reported_not_flagged(self):
        for name, report in self.reports.items():
            with self.subTest(name):
                expected = LETTERBOX.get(name, {})
                self.assertEqual(sorted(report["letterbox"]), sorted(expected))
                for side, rows in expected.items():
                    self.assertLessEqual(abs(report["letterbox"][side] - rows), 1)

    def test_bright_clips_judge_every_frame(self):
        for name in ("clean", "letterbox", "dark_scene", "frame0_top", "left_bar", "letterbox_frame0",
                     "exposure_drop", "letterbox_jitter"):
            with self.subTest(name):
                self.assertEqual(self.reports[name]["dark_frames"], [])
                self.assertEqual(self.reports[name]["judged_frames"], FRAMES)

    def test_fade_skips_its_dim_frames_only(self):
        dark = self.reports["fade"]["dark_frames"]
        self.assertIn(0, dark)
        self.assertIn(FRAMES - 1, dark)
        self.assertTrue(all(n < 10 or n >= 20 for n in dark), dark)

    def test_black_clips_judge_nothing(self):
        for name in INCONCLUSIVE:
            with self.subTest(name):
                report = self.reports[name]
                self.assertEqual((report["judged_frames"], report["dark_frames"]), (0, list(range(FRAMES))))

    def test_decode_error_mid_file_refused(self):
        good = os.path.join(self.temp.name, "corrupt.mkv")
        subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i", SCENE, "-frames:v",
                        str(FRAMES), "-c:v", "mpeg4", "-q:v", "2", good], check=True)
        data = bytearray(Path(good).read_bytes())
        middle = len(data) // 2
        data[middle:middle + 4000] = bytes((i * 37) & 255 for i in range(4000))
        Path(good).write_bytes(bytes(data))
        with self.assertRaises(cvb.VideoBandCheckError) as ctx:
            cvb.check_video_bands(good)
        self.assertIn("ffmpeg exited", str(ctx.exception))

    def test_mp4_cut_short_after_its_index_refused(self):
        # An MP4 with its index first (faststart) cut at the start of packet 25: ffmpeg decodes 25 frames
        # without an error, but the index still declares 30.
        path = os.path.join(self.temp.name, "cut.mp4")
        subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i", SCENE, "-frames:v",
                        str(FRAMES), "-c:v", "mpeg4", "-q:v", "2", "-movflags", "+faststart", path], check=True)
        pos = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries", "packet=pos",
                              "-of", "csv=p=0", path], check=True, capture_output=True, text=True).stdout.split()
        data = Path(path).read_bytes()
        Path(path).write_bytes(data[:int(pos[25])])
        with self.assertRaises(cvb.VideoBandCheckError) as ctx:
            cvb.check_video_bands(path)
        self.assertIn(f"decoded 25 frames but the container declares {FRAMES} (nb_frames)", str(ctx.exception))
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(cvb.main([path]), 64)
        self.assertEqual(json.loads(out.getvalue())["verdict"], "error")

    def test_container_without_frame_count_uses_packets(self):
        path = os.path.join(self.temp.name, "plain.mkv")
        subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i", SCENE, "-frames:v",
                        str(FRAMES), "-c:v", "mpeg4", "-q:v", "2", path], check=True)
        report = cvb.check_video_bands(path)
        self.assertEqual((report["frames"], report["expected_frames"], report["frame_count_source"]),
                         (FRAMES, FRAMES, "packets"))
        self.assertEqual(report["verdict"], "clean")

    def test_dim_ratio_one_on_constant_bright_clip(self):
        path = os.path.join(self.temp.name, "constant.mp4")
        subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i", f"color=c=gray:s={SIZE}:r=30",
                        "-frames:v", "6", "-c:v", "mpeg4", "-q:v", "2", "-pix_fmt", "yuv420p", path], check=True)
        report = cvb.check_video_bands(path, dim_ratio=1)
        self.assertEqual((report["frames"], report["judged_frames"], report["dark_frames"], report["verdict"]),
                         (6, 6, [], "clean"))
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(cvb.main([path, "--dim-ratio", "1"]), 0)

    def test_cli_exit_codes_and_json(self):
        clean = os.path.join(self.temp.name, "clean.mp4")
        banded = os.path.join(self.temp.name, "frame0_top.mp4")
        black = os.path.join(self.temp.name, "black.mp4")
        for path, code, verdict in ((clean, 0, "clean"), (banded, 2, "bands"), (black, 3, "inconclusive")):
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                self.assertEqual(cvb.main([path]), code)
            self.assertEqual(json.loads(out.getvalue())["verdict"], verdict)
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(cvb.main([clean, "--timeout", "0"]), 64)
        self.assertIn("timeout must be", json.loads(out.getvalue())["error"])

    def test_file_without_video_refused(self):
        path = os.path.join(self.temp.name, "audio_only.m4a")
        subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i", "sine=d=1", "-c:a", "aac",
                        path], check=True)
        with self.assertRaises(cvb.VideoBandCheckError) as ctx:
            cvb.check_video_bands(path)
        self.assertIn("no video stream", str(ctx.exception))


class RefusalTest(unittest.TestCase):
    def test_only_local_recordings(self):
        with mock.patch.object(cvb.subprocess, "Popen") as start:
            for path in ("https://example.invalid/clip.mp4", "pipe:0", "//host/share/video.mp4"):
                with self.subTest(path), self.assertRaisesRegex(cvb.VideoBandCheckError, "local recording"):
                    cvb.check_video_bands(path)
            start.assert_not_called()

    def test_eof_before_exit_waits_for_status(self):
        proc = mock.Mock(stdout=io.BytesIO(), stderr=io.BytesIO())
        proc.poll.side_effect = lambda: 0 if proc.wait.called else None
        proc.wait.return_value = 0
        with mock.patch.object(cvb.subprocess, "Popen", return_value=proc):
            self.assertEqual(cvb._run_tool(["decoder"], "test", 5, bytes), (0, ""))
        proc.kill.assert_not_called()

    def test_missing_ffmpeg_is_a_clear_error(self):
        with self.assertRaises(cvb.FfmpegNotFoundError) as ctx:
            cvb.check_video_bands("clip.mp4", ffmpeg="no-such-ffmpeg-binary")
        self.assertIn("ffmpeg not found", str(ctx.exception))
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(cvb.main(["clip.mp4", "--ffmpeg", "no-such-ffmpeg-binary"]), 69)
        self.assertEqual(json.loads(out.getvalue())["verdict"], "error")

    @unittest.skipUnless(shutil.which("ffmpeg"), "needs ffmpeg on PATH")
    def test_missing_ffprobe_is_a_clear_error(self):
        with self.assertRaises(cvb.FfmpegNotFoundError) as ctx:
            cvb.check_video_bands("clip.mp4", ffprobe="no-such-ffprobe-binary")
        self.assertIn("ffprobe not found", str(ctx.exception))
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(cvb.main(["clip.mp4", "--ffprobe", "no-such-ffprobe-binary"]), 69)

    @unittest.skipUnless(shutil.which("ffmpeg"), "needs ffmpeg on PATH")
    def test_unreadable_video(self):
        with tempfile.TemporaryDirectory() as folder:
            bogus = os.path.join(folder, "not_a_video.mp4")
            Path(bogus).write_bytes(b"not a video")
            for path in (bogus, os.path.join(folder, "missing.mp4")):
                with self.subTest(path):
                    with self.assertRaises(cvb.VideoBandCheckError):
                        cvb.check_video_bands(path)
                    with contextlib.redirect_stdout(io.StringIO()):
                        self.assertEqual(cvb.main([path]), 64)

    def test_tool_that_cannot_start_is_a_clear_error(self):
        tools = (["ffmpeg-gone"], ["ffprobe-gone"])
        for exc, kind, code in ((FileNotFoundError(2, "No such file", "ffprobe-gone"), cvb.FfmpegNotFoundError, 69),
                                (PermissionError(13, "Access is denied", "ffprobe-gone"), cvb.VideoBandCheckError, 64)):
            with self.subTest(type(exc).__name__), mock.patch.object(cvb, "_resolve_tools", return_value=tools), \
                    mock.patch.object(cvb.subprocess, "Popen", side_effect=exc):
                with self.assertRaises(kind) as ctx:
                    cvb.check_video_bands("clip.mp4")
                self.assertIn("could not be started", str(ctx.exception))
                out = io.StringIO()
                with contextlib.redirect_stdout(out):
                    self.assertEqual(cvb.main(["clip.mp4"]), code)
                self.assertEqual(json.loads(out.getvalue())["verdict"], "error")

    def test_usage_error_is_not_a_band_verdict(self):
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as ctx:
            cvb.main([])
        self.assertEqual(ctx.exception.code, 64)

    def test_bad_thresholds_refused(self):
        for kwargs in ({"dark_level": 256}, {"row_dark_fraction": 0}, {"letterbox_tolerance": -1},
                       {"dim_ratio": 1.5}, {"timeout": 0}, {"timeout": -1}, {"timeout": float("inf")},
                       {"timeout": float("nan")}, {"analysis_size": (4, 4)}):
            with self.subTest(kwargs), self.assertRaises(ValueError):
                cvb.check_video_bands("clip.mp4", **kwargs)


class MeasureFrameTest(unittest.TestCase):
    """measure_frame/judge on hand-built 20x10 frames (no ffmpeg)."""

    def frame(self, dark_top=0, dark_left=0, base=200):
        return bytes(0 if y < dark_top or x < dark_left else base for y in range(10) for x in range(20))

    def test_depths_and_content_luma(self):
        m = cvb.measure_frame(self.frame(dark_top=3, dark_left=2), 20, 10)
        self.assertEqual(m["depth"], {"top": 3, "bottom": 0, "left": 2, "right": 0})
        self.assertEqual(m["content_luma"], 200)

    def test_all_dark_frame(self):
        m = cvb.measure_frame(bytes(200), 20, 10)
        self.assertEqual(m["content_luma"], 0.0)
        report = cvb.judge([m], 20, 10)
        self.assertEqual((report["dark_frames"], report["verdict"]), ([0], "inconclusive"))

    def test_wrong_size_refused(self):
        with self.assertRaises(ValueError):
            cvb.measure_frame(bytes(10), 20, 10)

    @staticmethod
    def m(luma, top=0, bottom=0, left=0, right=0):
        return {"depth": {"top": top, "bottom": bottom, "left": left, "right": right}, "content_luma": luma}

    def test_true_median_of_six_frames(self):
        # Median of (40, 40, 40, 100, 200, 200) is 70, so the floor is 35 and the 40 frames are judged:
        # frame 0's band is found. The upper middle value (100) would put the floor at 50 and hide it.
        frames = [self.m(40, top=3), self.m(40), self.m(40), self.m(100), self.m(200), self.m(200)]
        report = cvb.judge(frames, 20, 10)
        self.assertEqual((report["judged_frames"], report["dark_frames"]), (6, []))
        self.assertEqual(report["band_frames"], [{"frame": 0, "bands": [{"side": "top", "rows": 3, "fraction": 0.3}]}])
        # Median of (10, 10, 10, 60, 200, 200) is 35 (floor 17.5): frames at 10 stay dark by DARK_LEVEL.
        report = cvb.judge([self.m(10), self.m(10), self.m(10), self.m(60), self.m(200), self.m(200)], 20, 10)
        self.assertEqual(report["dark_frames"], [0, 1, 2])

    def test_relative_floor_inclusive_absolute_strict(self):
        report = cvb.judge([self.m(100)] * 3, 20, 10, dim_ratio=1)
        self.assertEqual((report["judged_frames"], report["verdict"]), (3, "clean"))
        report = cvb.judge([self.m(24), self.m(24.5)], 20, 10, dim_ratio=0)
        self.assertEqual((report["dark_frames"], report["judged_frames"]), ([0], 1))
        report = cvb.judge([self.m(24)] * 3, 20, 10, dim_ratio=1)
        self.assertEqual((report["dark_frames"], report["verdict"]), ([0, 1, 2], "inconclusive"))

    def test_letterbox_edge_growth_on_both_bars_only(self):
        bar = [self.m(200, top=10, bottom=10)] * 4
        both = cvb.judge(bar + [self.m(200, top=12, bottom=11)], 20, 10)
        self.assertEqual((both["letterbox"], both["band_frames"]), ({"top": 10, "bottom": 10}, []))
        one = cvb.judge(bar + [self.m(200, top=11, bottom=10)], 20, 10)
        self.assertEqual([b["bands"] for b in one["band_frames"]], [[{"side": "top", "rows": 11, "fraction": 1.1}]])
        far = cvb.judge(bar + [self.m(200, top=13, bottom=11)], 20, 10)
        self.assertEqual([b["bands"] for b in far["band_frames"]],
                         [[{"side": "top", "rows": 13, "fraction": 1.3},
                           {"side": "bottom", "rows": 11, "fraction": 1.1}]])
        # Not a letterbox (no bottom bar): growth on both edges of one frame is still two bands.
        loose = cvb.judge([self.m(200)] * 4 + [self.m(200, top=1, bottom=1)], 20, 10)
        self.assertEqual([(b["frame"], len(b["bands"])) for b in loose["band_frames"]], [(4, 2)])


class FakeToolTest(unittest.TestCase):
    """The ffprobe/ffmpeg plumbing against a Python stand-in (no real video, a few seconds)."""

    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.fake = os.path.join(cls.temp.name, "fake_tool.py")
        Path(cls.fake).write_text(FAKE_TOOL)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def run_fake(self, mode, timeout=20.0, **env):
        """check_video_bands on the fake; returns (report or exception, seconds, Popen objects)."""
        procs, real_popen = [], subprocess.Popen

        def popen(*args, **kwargs):
            procs.append(real_popen(*args, **kwargs))
            return procs[-1]

        tool = [sys.executable, self.fake]
        env = {"FAKE_MODE": mode, **{k: str(v) for k, v in env.items()}}
        start = time.monotonic()
        with mock.patch.dict(os.environ, env), mock.patch.object(cvb, "_resolve_tools", return_value=(tool, tool)), \
                mock.patch.object(cvb.subprocess, "Popen", side_effect=popen):
            try:
                result = cvb.check_video_bands("fake.mp4", timeout=timeout)
            except cvb.VideoBandCheckError as exc:
                result = exc
        return result, time.monotonic() - start, procs

    def assert_reaped(self, procs):
        self.assertTrue(procs)
        self.assertEqual([p.returncode is None for p in procs], [False] * len(procs))

    def test_probe_and_decoder_use_absolute_file_inputs(self):
        report, _, procs = self.run_fake("ok")
        self.assertIsInstance(report, dict, report)
        self.assertEqual(len(procs), 2)
        for proc in procs:
            self.assertEqual(proc.args[proc.args.index("-protocol_whitelist") + 1], "file")
            self.assertIn(os.path.abspath("fake.mp4"), proc.args)

    def test_stderr_flood_does_not_block_decoding(self):
        report, seconds, procs = self.run_fake("flood")
        self.assertIsInstance(report, dict, report)
        self.assertEqual((report["frames"], report["verdict"]), (3, "clean"))
        self.assert_reaped(procs)

    def test_stderr_flood_keeps_only_the_tail(self):
        err, _, procs = self.run_fake("flood_fail")
        self.assertIsInstance(err, cvb.VideoBandCheckError)
        self.assertIn("ffmpeg exited 1", str(err))
        self.assertTrue(str(err).endswith("LAST-LINE"), str(err)[-80:])
        self.assert_reaped(procs)
        with mock.patch.dict(os.environ, {"FAKE_MODE": "flood_fail"}):
            code, tail = cvb._run_tool([sys.executable, self.fake], "fake", 20.0, lambda b: None)
        self.assertEqual(code, 1)
        self.assertTrue(tail.endswith("LAST-LINE"))
        self.assertLessEqual(len(tail), cvb.STDERR_TAIL)
        self.assertGreater(len(tail), cvb.STDERR_TAIL - 1100)

    def test_silent_ffmpeg_is_killed_and_reaped(self):
        for mode, tool in (("sleep", "ffmpeg"), ("probe_sleep", "ffprobe")):
            with self.subTest(mode):
                err, seconds, procs = self.run_fake(mode, timeout=1.0)
                self.assertIsInstance(err, cvb.VideoBandCheckError)
                self.assertIn(f"fake.mp4: {tool}: timed out after 1 s", str(err))
                self.assertLess(seconds, 15)
                self.assert_reaped(procs)

    def test_frame_count_must_match_the_container(self):
        for env, source, declared in (({"FAKE_NB": 5}, "nb_frames", 5),
                                      ({"FAKE_NB": "N/A", "FAKE_PACKETS": 4}, "packets", 4)):
            with self.subTest(source):
                err, _, procs = self.run_fake("ok", **env)
                self.assertIsInstance(err, cvb.VideoBandCheckError)
                self.assertIn(f"decoded 3 frames but the container declares {declared} ({source})", str(err))
                self.assert_reaped(procs)
        report, _, _ = self.run_fake("ok", FAKE_NB="N/A", FAKE_PACKETS=3)
        self.assertEqual((report["frames"], report["frame_count_source"], report["verdict"]), (3, "packets", "clean"))
        report, _, _ = self.run_fake("ok", FAKE_NB=0, FAKE_PACKETS=3)
        self.assertEqual((report["frames"], report["frame_count_source"]), (3, "packets"))
        err, _, _ = self.run_fake("ok", FAKE_NB="N/A", FAKE_PACKETS="N/A")
        self.assertIn("no frame count", str(err))

    def test_reader_error_kills_and_reaps(self):
        procs, real_popen = [], subprocess.Popen

        def popen(*args, **kwargs):
            procs.append(real_popen(*args, **kwargs))
            return procs[-1]

        def boom(chunk):
            raise ValueError("reader failed")

        start = time.monotonic()
        with mock.patch.dict(os.environ, {"FAKE_MODE": "frames_then_sleep"}), \
                mock.patch.object(cvb.subprocess, "Popen", side_effect=popen), self.assertRaises(ValueError):
            cvb._run_tool([sys.executable, self.fake], "fake", 30.0, boom)
        self.assertLess(time.monotonic() - start, 15)
        self.assert_reaped(procs)

    def test_ffprobe_defaults_to_the_one_beside_ffmpeg(self):
        folder = os.path.join(self.temp.name, "bin")
        os.makedirs(folder, exist_ok=True)
        ext = ".exe" if os.name == "nt" else ""
        for name in ("ffmpeg", "ffprobe"):
            Path(folder, name + ext).write_bytes(b"")
            os.chmod(os.path.join(folder, name + ext), 0o755)
        exe, probe = cvb._resolve_tools(os.path.join(folder, "ffmpeg" + ext), None)
        self.assertEqual([os.path.normcase(p) for p in (exe[0], probe[0])],
                         [os.path.normcase(os.path.join(folder, n + ext)) for n in ("ffmpeg", "ffprobe")])

    def test_ffprobe_failure_refused(self):
        err, _, procs = self.run_fake("probe_fail")
        self.assertIsInstance(err, cvb.VideoBandCheckError)
        self.assertIn("fake.mp4: ffprobe exited 1: probe-failed", str(err))
        self.assertEqual(len(procs), 1)

    def test_partial_frame_refused(self):
        err, _, procs = self.run_fake("partial")
        self.assertIsInstance(err, cvb.VideoBandCheckError)
        self.assertIn("truncated frame 3", str(err))
        self.assert_reaped(procs)


if __name__ == "__main__":
    unittest.main(verbosity=2)
