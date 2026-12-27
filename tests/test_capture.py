"""The live app's capture cards and sound (src/live/capture*, sound*), without either: a fake card stands in."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "build" / ("framaleon-capture-test" + (".exe" if os.name == "nt" else ""))
CARD = ROOT / "build/libframaleon-fake-v4l2.so"   # on Windows the tool has its card built in
LIVE = ROOT / "build/framaleon-live"


@unittest.skipUnless(TOOL.is_file(), "framaleon-capture-test is not built")
class CaptureTests(unittest.TestCase):
    WIDTH, HEIGHT, FRAMES = 1280, 720, 8

    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.dir = Path(cls.temp.name)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def ffmpeg(self, *args):
        return subprocess.run([shutil.which("ffmpeg"), "-v", "error", "-threads", "2", *map(str, args)],
                              capture_output=True, check=True).stdout

    def frames(self, fourcc, matrix="bt709", span="tv"):
        """A file of moving colour bars as the card sends them, and the same frames as FFmpeg converts them."""
        path = self.dir / f"{fourcc}-{matrix}-{span}"
        pixels = {"NV12": "nv12", "YUYV": "yuyv422", "MJPG": "yuvj422p"}[fourcc]
        codec = ["-c:v", "mjpeg", "-q:v", "2", "-f", "mjpeg"] if fourcc == "MJPG" else ["-f", "rawvideo"]
        self.ffmpeg("-y", "-f", "lavfi", "-i", f"testsrc2=s={self.WIDTH}x{self.HEIGHT}:r=60", "-frames:v", self.FRAMES,
                    "-vf", f"scale=out_color_matrix={matrix}:out_range={span},format={pixels}", *codec, path)
        source = (["-f", "mjpeg"] if fourcc == "MJPG" else
                  ["-f", "rawvideo", "-pix_fmt", pixels, "-s", f"{self.WIDTH}x{self.HEIGHT}"])
        wanted = self.ffmpeg(*source, "-i", path, "-vf", f"scale=in_color_matrix={matrix}:in_range={span}:"
                             "out_color_matrix=bt709:out_range=tv,format=nv12", "-f", "rawvideo", "-")
        return path, self.shape(wanted)

    def shape(self, data, width=None, height=None):
        size = (width or self.WIDTH) * (height or self.HEIGHT) * 3 // 2
        return np.frombuffer(data, np.uint8).reshape(-1, size).astype(int)

    def read(self, fourcc, path, count, faults="", *extra, width=None, height=None):
        env = dict(os.environ, FAKE_V4L2=f"{fourcc}:{self.WIDTH}x{self.HEIGHT}:{path}", FAKE_V4L2_FAULTS=faults)
        if CARD.is_file():
            env["LD_PRELOAD"] = str(CARD)
        result = subprocess.run([str(TOOL), str(count), str(width or self.WIDTH), str(height or self.HEIGHT), *extra],
                                capture_output=True, env=env, timeout=60)
        log = result.stderr.decode()
        self.assertEqual(result.returncode, 0, log)
        stamps = [(int(s), float(t), r == "1", float(a)) for word, s, t, r, a in
                  (line.split() for line in log.splitlines() if line.startswith("frame "))]
        return self.shape(result.stdout, width, height), stamps, log

    def test_checks(self):
        result = subprocess.run([str(TOOL)], capture_output=True, text=True, timeout=120)
        failed = [line for line in result.stdout.splitlines() if line.startswith("FAIL")]
        self.assertEqual(result.returncode, 0, "\n".join(failed) or result.stderr)

    def test_formats_match_ffmpeg(self):
        for fourcc, matrix, span in (("NV12", "bt709", "tv"), ("YUYV", "bt709", "tv"), ("MJPG", "bt601", "pc")):
            with self.subTest(fourcc):
                path, wanted = self.frames(fourcc, matrix, span)
                got, stamps, _ = self.read(fourcc, path, 5)
                for frame, (sequence, *_) in zip(got, stamps):
                    difference = np.abs(frame - wanted[sequence % self.FRAMES])
                    self.assertLess(difference.mean(), 0.05 if fourcc == "NV12" else 0.6)
                    self.assertLessEqual(np.percentile(difference, 99.9), 3)

    def test_the_range_setting_wins(self):
        path, wanted = self.frames("YUYV", "bt709", "pc")
        got, stamps, _ = self.read("YUYV", path, 3, "", "full")
        self.assertLess(np.abs(got[0] - wanted[stamps[0][0] % self.FRAMES]).mean(), 0.6)
        got, stamps, _ = self.read("YUYV", path, 3)   # taken as limited, it is off
        self.assertGreater(np.abs(got[0] - wanted[stamps[0][0] % self.FRAMES]).mean(), 5)

    def test_full_range_at_the_same_size(self):
        path, wanted = self.frames("NV12", "bt709", "pc")
        got, stamps, _ = self.read("NV12", path, 3, "", "full")   # not just copied
        self.assertLess(np.abs(got[0] - wanted[stamps[0][0] % self.FRAMES]).mean(), 0.6)

    def test_other_sizes_are_fitted(self):
        path, _ = self.frames("NV12")
        got, _, _ = self.read("NV12", path, 2, width=960, height=640)
        luma = got[0][:960 * 640].reshape(640, 960)
        self.assertTrue((luma[:50] == 16).all() and (luma[-50:] == 16).all())   # 960x540 in the middle
        self.assertGreater(luma[60:580].std(), 20)

    def test_times_and_numbers(self):
        path, _ = self.frames("NV12")
        _, stamps, log = self.read("NV12", path, 30)
        self.assertTrue(stamps[0][2])
        self.assertFalse(any(restart for _, _, restart, _ in stamps[1:]))
        for (s0, t0, *_), (s1, t1, *_) in zip(stamps, stamps[1:]):
            self.assertAlmostEqual((t1 - t0) * 60, s1 - s0, delta=0.01)
        self.assertLess(np.median([arrival - time for _, time, _, arrival in stamps]), 0.012)
        self.assertRegex(log, r"Fake card \| 1280x720@60 nv12")

    def test_damaged_frames_are_skipped(self):
        path, _ = self.frames("NV12")
        for fault in ("bad", "short"):
            _, stamps, _ = self.read("NV12", path, 20, f"{fault}=5")
            numbers = [s for s, *_ in stamps]
            self.assertGreaterEqual(sum(b - a == 2 for a, b in zip(numbers, numbers[1:])), 3, numbers)

    def test_a_lost_signal_and_an_unplugged_card_come_back(self):
        path, _ = self.frames("NV12")
        for fault, message in (("silent=20", "no signal"), ("unplug=20", "unplugged")):
            with self.subTest(fault):
                _, stamps, log = self.read("NV12", path, 40, fault)
                self.assertEqual(len(stamps), 40)
                self.assertIn(message, log)
                restarts = [i for i, (_, _, restart, _) in enumerate(stamps) if restart]
                self.assertEqual(len(restarts), 2, log)
                gap = stamps[restarts[1]][1] - stamps[restarts[1] - 1][1]
                self.assertTrue(0.9 < gap < 2.5, gap)

    @unittest.skipIf(CARD.is_file(), "only Windows tells of it after the start")
    def test_a_card_that_another_program_uses(self):
        path, _ = self.frames("NV12")
        _, stamps, log = self.read("NV12", path, 5, "busy=3")
        self.assertEqual(len(stamps), 5)
        self.assertEqual(log.count("in use by another program"), 1, log)   # said once, not at every try

    @unittest.skipIf(CARD.is_file(), "only Windows has this permission")
    def test_a_card_that_windows_does_not_allow_yet(self):
        path, _ = self.frames("NV12")
        _, stamps, log = self.read("NV12", path, 5, "denied=2")
        self.assertEqual(len(stamps), 5)   # it starts by itself once allowed
        self.assertEqual(log.count("Windows does not let this app") + log.count("although Windows allows it"), 1, log)


if __name__ == "__main__":
    unittest.main()
