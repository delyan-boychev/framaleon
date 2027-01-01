"""The live app, framaleon-live.

It runs on Mesa's software device, or on the GPU with FRAMALEON_TEST_GPU=1. The window tests need xvfb-run.
"""
import csv
from fractions import Fraction
import importlib.util
import os
from pathlib import Path
import random
import re
import shutil
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"
LIVE = BUILD / "framaleon-live"
WORKER = BUILD / "framaleon-worker"
FIT = BUILD / "framaleon-display-fit"
LAVAPIPE = Path("/usr/share/vulkan/icd.d/lvp_icd.json")
GPU = os.environ.get("FRAMALEON_TEST_GPU") == "1"


def load_cli():
    spec = importlib.util.spec_from_file_location("framaleon_cli", ROOT / "framaleon.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def clean_env(software):
    env = {k: v for k, v in os.environ.items() if not k.startswith("FRAMALEON_")}
    env["SDL_AUDIO_DRIVER"] = "dummy"
    if software:
        env.update(VK_DRIVER_FILES=str(LAVAPIPE), FRAMALEON_ALLOW_SOFTWARE="1")
    return env


def read_csv(path):
    with path.open(newline="") as stream:
        return list(csv.DictReader(stream))


def make_clip(path, size, rate, seconds, source="testsrc2", filters="null"):
    subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i", f"{source}=size={size}:rate={rate}",
                    "-t", str(seconds), "-vf", filters, "-c:v", "libx264", "-preset", "veryfast", "-pix_fmt", "yuv420p",
                    "-colorspace", "bt709", "-color_primaries", "bt709", "-color_trc", "bt709", "-color_range", "tv",
                    str(path)], check=True)


def decoder_command(cli, clip, width, height, seconds, fps=Fraction(60000, 1001)):
    args = SimpleNamespace(process_size=(width, height), size=(width, height), threads=4, capture=False, start=0,
                           hwdecode=False, input=clip, input_nv12=True, fps=fps, seconds=seconds)
    return cli.decoder(args)


@unittest.skipUnless(LIVE.is_file(), "framaleon-live not built (needs SDL3 and FFmpeg development files)")
class LiveFramesTests(unittest.TestCase):
    """The live app's frames against the worker's."""

    @classmethod
    def setUpClass(cls):
        cls.cli = load_cli()
        cls.temp = tempfile.TemporaryDirectory()
        cls.dir = Path(cls.temp.name)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def worker_frames(self, clip, width, height, seconds, flow, software, hud=True, method="rife", max_gap=2,
                      upscale=None, sharpen=0):
        decoded = subprocess.run(decoder_command(self.cli, clip, width, height, seconds), capture_output=True,
                                 check=True).stdout
        env = clean_env(software)
        env.update(FRAMALEON_HUD=str(int(hud and method == "rife")), FRAMALEON_FLOW_SIZE=flow,
                   FRAMALEON_WARP_SAMPLER="sharp5", FRAMALEON_OUTPUT_FPS="60000/1001")
        report = self.dir / "worker.csv"
        output = [str(2 * width), str(2 * height), "0.35", upscale] if upscale else []
        result = subprocess.run([str(WORKER), str(width), str(height), str(sharpen), str(max_gap), "35", method,
                                 str(report), "nv12-in-out", *output], input=decoded, capture_output=True, env=env, timeout=1800)
        self.assertEqual(result.returncode, 0, result.stderr.decode()[-2000:])
        return decoded, result.stdout, read_csv(report)

    def live_frames(self, clip, width, height, seconds, flow, software, hud=True, method="rife", max_gap=2,
                    upscale=None, sharpen=0):
        dump, log = self.dir / "live.nv12", self.dir / "live.csv"
        command = [str(LIVE), "--input", str(clip), "--headless", "--dump", str(dump), "--processing-log", str(log),
                   "--process-size", f"{width}x{height}", "--motion-detail", flow, "--input-seconds", str(seconds),
                   "--method", method, "--max-gap", str(max_gap), "--sharpen", str(sharpen)]
        if upscale:
            command += ["--upscale", upscale, "--output-size", f"{2 * width}x{2 * height}"]
        if not hud:
            command.append("--no-hud")
        result = subprocess.run(command, capture_output=True, env=clean_env(software), timeout=1800)
        self.assertEqual(result.returncode, 0, result.stderr.decode()[-2000:])
        return dump.read_bytes(), read_csv(log)

    def assert_identical(self, clip, width, height, seconds, flow, software, **options):
        _, worker, worker_rows = self.worker_frames(clip, width, height, seconds, flow, software, **options)
        live, live_rows = self.live_frames(clip, width, height, seconds, flow, software, **options)
        frame = width * height * 3 // 2 * (4 if options.get("upscale") else 1)
        self.assertEqual(len(live) // frame, len(worker) // frame, "different frame counts")
        if live != worker:
            first = next(i for i in range(0, len(worker), frame) if live[i:i + frame] != worker[i:i + frame])
            self.fail(f"frames differ from output frame {first // frame}")
        columns = ("anchor_tick", "next_tick", "action", "generated", "held")
        self.assertEqual([tuple(r[c] for c in columns) for r in live_rows],
                         [tuple(r[c] for c in columns) for r in worker_rows])
        return worker_rows

    @unittest.skipUnless(GPU, "requires hardware Vulkan (FRAMALEON_TEST_GPU=1)")
    def test_identical_to_worker_1080p_release_defaults(self):
        # 30 fps content on the 59.94 grid (one generated frame per pair), 432 flow rows, HUD on.
        clip = self.dir / "clip1080.mp4"
        make_clip(clip, "1920x1080", 30, 3)
        rows = self.assert_identical(clip, 1920, 1080, 2.5, "high", software=False)
        self.assertGreater(sum(int(r["generated"]) for r in rows), 50)

    @unittest.skipUnless(GPU, "requires hardware Vulkan (FRAMALEON_TEST_GPU=1)")
    def test_identical_to_worker_gap_3_no_hud(self):
        clip = self.dir / "clip20.mp4"
        make_clip(clip, "1280x720", 20, 2)
        self.assert_identical(clip, 1280, 720, 1.7, "low", software=False, hud=False, max_gap=3)

    @unittest.skipUnless(GPU, "requires hardware Vulkan (FRAMALEON_TEST_GPU=1)")
    def test_identical_to_worker_gap_3(self):
        clip = self.dir / "clip20-hud.mp4"
        make_clip(clip, "1280x720", 20, 2)
        rows = self.assert_identical(clip, 1280, 720, 1.7, "low", software=False, max_gap=3)
        self.assertGreater(sum(int(r["generated"]) == 2 for r in rows), 20)

    @unittest.skipUnless(LAVAPIPE.is_file(), "needs lavapipe")
    def test_identical_to_worker_on_lavapipe(self):
        clip = self.dir / "clip320.mp4"
        make_clip(clip, "320x180", 30, 1)
        rows = self.assert_identical(clip, 320, 180, 1, "64x36", software=True)
        self.assertGreater(sum(int(r["generated"]) for r in rows), 20)

    @unittest.skipUnless(LAVAPIPE.is_file(), "needs lavapipe")
    def test_upscaled_and_sharpened_like_the_worker(self):
        clip = self.dir / "clip-up.mp4"
        make_clip(clip, "320x180", 30, 1)
        for upscale in ("lanczos", "nis"):
            with self.subTest(upscale=upscale):
                self.assert_identical(clip, 320, 180, .5, "64x36", software=True, upscale=upscale, sharpen=.5)

    @unittest.skipUnless(sys.platform == "darwin" and GPU, "needs a Mac's GPU (FRAMALEON_TEST_GPU=1)")
    def test_metalfx_shows_the_same_frames(self):
        # MetalFX's work goes in between Vulkan's. Taken too early or too late, a frame would be another one.
        import numpy as np
        clip = self.dir / "clip-metalfx.mp4"
        make_clip(clip, "640x360", 20, 1)
        shown = {}
        for upscale in ("lanczos", "metalfx"):
            shown[upscale], rows = self.live_frames(clip, 640, 360, 1, "low", software=False, max_gap=3, upscale=upscale)
        size = 1280 * 720
        frames = {name: np.frombuffer(data, np.uint8).reshape(-1, size * 3 // 2)[:, :size].astype(np.float32)
                  for name, data in shown.items()}
        self.assertEqual(frames["metalfx"].shape, frames["lanczos"].shape)
        self.assertGreater(sum(int(r["generated"]) == 2 for r in rows), 10)
        own = np.abs(frames["metalfx"] - frames["lanczos"]).mean(axis=1)
        for step in (-1, 1):   # closer to its own frame than to the ones beside it, unless those are the same
            beside = np.roll(frames["lanczos"], step, axis=0)
            moves = np.abs(frames["lanczos"] - beside).mean(axis=1) > 0
            self.assertGreater(moves.sum(), 50)
            other = np.abs(frames["metalfx"] - beside).mean(axis=1)
            self.assertTrue((own[moves] < other[moves]).all(), (own, other))
        self.assertLess(own.max(), 5)

    @unittest.skipUnless(sys.platform == "darwin" and GPU, "needs a Mac's GPU (FRAMALEON_TEST_GPU=1)")
    def test_metalfx_time_is_counted(self):
        # Vulkan's timestamps do not wait for MetalFX. It is about as fast as Lanczos, never several times faster.
        clip = self.dir / "clip-time.mp4"
        make_clip(clip, "1920x1080", 30, 1)
        ms = {}
        for upscale in ("lanczos", "metalfx"):
            result = subprocess.run([str(LIVE), "--config", "none", "--input", str(clip), "--motion-detail", "low",
                                     "--render-to", "none", "--render-size", "3840x2160", "--seconds", "1", "--upscale",
                                     upscale], capture_output=True, text=True, env=clean_env(False), timeout=60)
            self.assertEqual(result.returncode, 0, result.stderr[-2000:])
            ms[upscale] = float(re.findall(r"output 3840x2160 .*: ([\d.]+) ms per frame", result.stderr)[-1])
        self.assertGreater(ms["metalfx"], ms["lanczos"] / 2, ms)

    @unittest.skipUnless(LAVAPIPE.is_file() or GPU, "needs a Vulkan device")
    def test_decoder_matches_framaleon_decoder(self):
        # Without RIFE the dump holds the decoded frames. 1.3 s is not a whole number of them, and 30 fps is resampled.
        clip = self.dir / "clip-decode.mp4"
        make_clip(clip, "320x180", 30, 2, source="mandelbrot")
        decoded, worker, _ = self.worker_frames(clip, 320, 180, 1.3, "64x36", software=not GPU, method="repeat")
        self.assertEqual(worker, decoded)
        live, _ = self.live_frames(clip, 320, 180, 1.3, "64x36", software=not GPU, method="repeat")
        self.assertEqual(len(live), len(decoded))
        self.assertEqual(len(decoded) // (320 * 180 * 3 // 2), 78)
        self.assertEqual(live, decoded)


@unittest.skipUnless(LIVE.is_file() and (LAVAPIPE.is_file() or GPU), "needs framaleon-live and a Vulkan device")
class LongGapTests(unittest.TestCase):
    """Gaps of three frames, as when a 30 fps game in a 60 fps signal misses one."""

    def intervals(self, *options, fps=3, seconds=12, rate=None, filters="null"):
        """At 3 fps the software driver can follow. A card is never that slow, so it needs 60 fps and a GPU."""
        with tempfile.TemporaryDirectory() as temp:
            clip, log = Path(temp) / "clip.mp4", Path(temp) / "live.csv"
            make_clip(clip, "160x90", rate or fps // 3, seconds, filters=filters)
            result = subprocess.run([str(LIVE), "--config", "none", "--input", str(clip), "--fps", str(fps),
                                     "--process-size", "160x90", "--no-hud", "--motion-detail", "64x36", "--render-to",
                                     "none", "--render-size", "160x90", "--seconds", str(seconds), "--processing-log",
                                     str(log), *options], capture_output=True, text=True, env=clean_env(not GPU),
                                    timeout=300)
            self.assertEqual(result.returncode, 0, result.stderr[-2000:])
            # The last frame is only held. Whether the run gets that far is chance.
            rows = [row for row in read_csv(log) if row["gap_ticks"] == "3" and row["action"] not in ("cut_hold", "end")]
            self.assertGreater(len(rows), 3)
            return rows

    def test_the_first_frame_does_not_wait_for_the_second(self):
        # The very first interval also shows its left frame, so it is done in one go.
        for row in self.intervals("--max-gap", "3")[1:]:
            self.assertEqual(row["generated"], "2")
            self.assertGreater(float(row["ready_s"]) - float(row["first_ready_s"]), 0.1e-3 * float(row["worker_ms"]), row)

    def test_a_files_gaps_of_50_ms_are_left(self):
        self.assertEqual({row["generated"] for row in self.intervals()}, {"0"})

    @unittest.skipUnless(GPU, "requires hardware Vulkan (FRAMALEON_TEST_GPU=1)")
    def test_a_cards_gaps_of_50_ms_are_filled(self):
        for options, generated in ((), "2"), (("--max-gap", "2"), "0"):
            with self.subTest(options=options):
                rows = self.intervals("--fake-capture", "ppm=0", *options, fps=60, seconds=4)
                self.assertEqual({row["generated"] for row in rows}, {generated})

    @unittest.skipUnless(GPU, "requires hardware Vulkan (FRAMALEON_TEST_GPU=1)")
    def test_a_frame_that_cannot_be_in_time_is_left_out(self):
        """A 30 fps game that misses every 6th frame. The first of the two frames for it needs over 33 ms of delay."""
        steady = "select='not(mod(mod(n,13),2))*lt(mod(n,13),12)',fps=60"
        for delay, generated in (75, "2"), (22, "1"):
            with self.subTest(delay=delay):
                rows = self.intervals("--fake-capture", "ppm=0", "--display-delay", str(delay), "--repeats",
                                      "compressed", fps=60, seconds=4, rate=60, filters=steady)
                self.assertEqual({row["generated"] for row in rows[2:]}, {generated})
                self.assertEqual({int(row["held"]) for row in rows[2:]}, {2 - int(generated)})


@unittest.skipUnless(FIT.is_file(), "framaleon-display-fit not built")
class TimingLogTests(unittest.TestCase):
    def test_display_fit_reads_the_timing_log(self):
        rng = random.Random(3)
        period = 1001 / 60000
        rows = ["present_id,vblank,target_s,actual_s,missed,cpu_ms,gpu_ms,wait_ms,source,content_tick,timing,"
                "acquire_ms,gpu_copy_ms,gpu_ui_ms,target_vblank,latch_ms,overlay"]
        vblank, start = 0, 1000.0
        for present in range(1, 1800):
            if present == 900:
                vblank += 1   # a missed vblank
            actual = start + vblank * period + rng.gauss(0, 0.00005) + 0.0001
            rows.append(f"{present},{vblank},{actual:.6f},{actual:.6f},0,0.3,0.1,15,pattern,-1,present_wait,0,0.05,"
                        f"0.05,{vblank},0,1")
            vblank += 1
        with tempfile.TemporaryDirectory() as temp:
            log = Path(temp) / "timing.csv"
            log.write_text("\n".join(rows) + "\n")
            result = subprocess.run([str(FIT), str(log), "--nominal-hz", "60"], capture_output=True, text=True,
                                    timeout=30)
        self.assertEqual(result.returncode, 0, result.stderr)
        fields = dict(zip(result.stdout.split()[::2], result.stdout.split()[1::2]))
        self.assertAlmostEqual(float(fields["refresh_hz"]), 60000 / 1001, places=3)
        self.assertLess(float(fields["sigma_ms"]), 0.1)
        self.assertEqual(fields["resets"], "0")


@unittest.skipUnless(LIVE.is_file() and LAVAPIPE.is_file() and shutil.which("xvfb-run"),
                     "needs framaleon-live, lavapipe and xvfb-run")
class PresenterTests(unittest.TestCase):
    def run_live(self, *options, seconds=3, config="overlay.level=2\n"):
        with tempfile.TemporaryDirectory() as temp:
            log = Path(temp) / "timing.csv"
            settings = Path(temp) / "live.cfg"   # never the user's own settings file
            settings.write_text(config)
            env = clean_env(True)
            env.pop("DISPLAY", None)
            result = subprocess.run(["xvfb-run", "-a", "-s", "-screen 0 1280x720x24", str(LIVE), *options,
                                     "--config", str(settings), "--seconds", str(seconds), "--timing-log", str(log)],
                                    capture_output=True, text=True, env=env, timeout=600)
            self.assertEqual(result.returncode, 0, result.stderr[-2000:])
            # Nothing changed the settings, so the file is as written.
            self.assertEqual(settings.read_text(), config)
            return list(csv.DictReader(log.read_text().splitlines())), result.stderr

    def check_log(self, rows):
        self.assertGreater(len(rows), 30)
        self.assertEqual([int(r["present_id"]) for r in rows], list(range(1, len(rows) + 1)))
        vblanks = [int(r["vblank"]) for r in rows if r["vblank"]]
        self.assertEqual(vblanks, sorted(set(vblanks)))
        targets = [int(r["target_vblank"]) for r in rows]
        self.assertEqual(targets, sorted(set(targets)))
        for r in rows:
            self.assertIn(r["timing"], ("present_wait", "acquire"))
            self.assertGreaterEqual(float(r["cpu_ms"]), 0)

    def test_test_pattern(self):
        rows, _ = self.run_live("--pattern")
        self.check_log(rows)
        self.assertEqual({r["source"] for r in rows}, {"pattern"})

    def test_overlay_off_draws_nothing(self):
        with tempfile.TemporaryDirectory() as temp:
            clip = Path(temp) / "clip.mp4"
            make_clip(clip, "320x180", 30, 2)
            rows, _ = self.run_live("--input", str(clip), "--process-size", "320x180", "--method", "repeat",
                                    config="overlay.level=0\n")
        self.check_log(rows)
        self.assertEqual({r["overlay"] for r in rows}, {"0"})

    def test_detailed_overlay_and_settings_panel(self):
        rows, _ = self.run_live("--pattern", "--test-open-settings", config="overlay.level=3\noverlay.corner=3\n")
        self.check_log(rows)
        self.assertEqual({r["overlay"] for r in rows}, {"1"})

    def test_file_playback(self):
        with tempfile.TemporaryDirectory() as temp:
            clip = Path(temp) / "clip.mp4"
            make_clip(clip, "320x180", 30, 2)
            rows, _ = self.run_live("--input", str(clip), "--process-size", "320x180", "--method", "repeat",
                                    "--present-queue", "shared", seconds=4)
        self.check_log(rows)
        shown = [int(r["content_tick"]) for r in rows if r["source"] in ("original", "hold")]
        self.assertGreater(len(set(shown)), 20)
        self.assertEqual(shown, sorted(shown))


LAYOUT_SIZES = ("640x360", "720x1280", "1280x720", "1920x1080", "2560x1440", "3440x1440", "3840x2160")
LAYOUT_SCALES = "1.0,1.5,2.0,3.0,0"   # 0: auto
LAYOUT_STATES = 33   # LayoutCheck in src/live/live_app.cpp


@unittest.skipUnless(LIVE.is_file() and LAVAPIPE.is_file(), "needs framaleon-live and lavapipe")
class LayoutTests(unittest.TestCase):
    """Every overlay level and settings tab, at several window sizes and UI scales and with the longest values. Nothing
    may be cut off or leave the screen."""

    def test_nothing_cut_off(self):
        with tempfile.TemporaryDirectory() as temp:
            clip = Path(temp) / "clip.mp4"
            make_clip(clip, "320x180", 30, 3)
            for size in LAYOUT_SIZES:
                result = subprocess.run(
                    [str(LIVE), "--config", "none", "--input", str(clip), "--process-size", "320x180",
                     "--method", "repeat", "--loop", "--render-size", size, "--layout-check", temp,
                     "--layout-scales", LAYOUT_SCALES],
                    capture_output=True, text=True, timeout=1800,
                    env=clean_env(True) | {"FRAMALEON_REPORT_URL": "http://127.0.0.1:9"})
                violations = (Path(temp) / f"{size}-violations.txt").read_text()
                self.assertEqual(result.returncode, 0, violations + result.stderr[-2000:])
                self.assertEqual(violations, "", size)
                images = list(Path(temp).glob(f"{size}_*.png"))
                self.assertEqual(len(images), 5 * LAYOUT_STATES, size)
                for image in images:   # not kept: 4K PNGs add up
                    image.unlink()


@unittest.skipUnless(LIVE.is_file(), "framaleon-live not built (needs SDL3 and FFmpeg development files)")
class NoGraphicsCardTests(unittest.TestCase):
    """A computer without a usable graphics card: the app says so in plain words and ends."""

    def start(self, driver):
        with tempfile.TemporaryDirectory() as temp:
            clip = Path(temp) / "clip.mp4"
            make_clip(clip, "320x180", 30, 1)
            result = subprocess.run([str(LIVE), "--config", "none", "--input", str(clip), "--render-to", "none", "--seconds",
                                     "5"], capture_output=True, text=True, timeout=120,
                                    env=clean_env(False) | {"VK_DRIVER_FILES": str(driver)})
        self.assertEqual(result.returncode, 1, result.stderr[-2000:])
        self.assertIn("No usable graphics card was found", result.stderr)

    def test_no_driver(self):
        self.start("/no/such/driver.json")

    @unittest.skipUnless(LAVAPIPE.is_file(), "needs lavapipe")
    def test_only_the_processor(self):
        self.start(LAVAPIPE)


@unittest.skipUnless(LIVE.is_file(), "framaleon-live not built (needs SDL3 and FFmpeg development files)")
class DemoScriptTests(unittest.TestCase):
    """--demo-script's format, checked without running it (--demo-check)."""

    def check(self, text):
        with tempfile.TemporaryDirectory() as temp:
            script = Path(temp) / "tour.txt"
            script.write_text(text)
            result = subprocess.run([str(LIVE), "--demo-script", str(script), "--demo-check"], capture_output=True,
                                    text=True, env=clean_env(True), timeout=60)
            return result.returncode, result.stdout, result.stderr

    def test_parses_every_action(self):
        code, out, err = self.check(
            "# a comment line\n"
            "0    wait            | Caption with spaces\n"
            "1.5  key F1          | F1: compact\n"
            "2    move 0.5 0.5    # fractions of the window, default duration\n"
            "2.5  move 800 450 1  |\n"
            "3    click @Settings Input | A tab in the settings window\n"
            "4    click Top right\n"
            "5    key Escape\n")
        self.assertEqual(code, 0, err)
        self.assertEqual(out.splitlines(), [
            "0.00 wait | Caption with spaces",
            "1.50 key F1 | F1: compact",
            "2.00 move 0.5 0.5",
            "2.50 move 800 450 1 | ",
            "3.00 click @Settings Input | A tab in the settings window",
            "4.00 click Top right",
            "5.00 key Escape"])

    def test_reports_mistakes_by_line(self):
        code, out, err = self.check(
            "1 key F1\n"
            "0.5 key F2\n"           # line 2: earlier than line 1
            "2 key NoSuchKey\n"      # line 3
            "3 move 10\n"            # line 4
            "4 click @Settings\n"    # line 5: a window but no target
            "5 jump\n")              # line 6
        self.assertEqual(code, 1)
        for line in ("line 2: the time goes backwards", "line 3: unknown key NoSuchKey",
                     "line 4: move needs X Y [SECONDS]", "line 5: click needs a target", "line 6: unknown action jump"):
            self.assertIn(line, out + err)

    @unittest.skipUnless(LAVAPIPE.is_file(), "needs lavapipe")
    def test_clicks_find_tabs_and_combos(self):
        with tempfile.TemporaryDirectory() as temp:
            clip = Path(temp) / "clip.mp4"
            make_clip(clip, "320x180", 30, 3)
            script = Path(temp) / "tour.txt"
            script.write_text("0.5 key F2\n1.5 click @Settings Display\n2.5 click @Settings Overlay\n3.5 click Corner\n"
                              "4.5 click Top right\n5.5 key Escape\n6.5 wait\n")
            config = Path(temp) / "live.cfg"
            config.write_text("overlay.corner=0\n")
            result = subprocess.run(
                [str(LIVE), "--config", str(config), "--input", str(clip), "--process-size", "320x180", "--method",
                 "repeat", "--loop", "--render-size", "960x540", "--render-to", "none", "--seconds", "20",
                 "--demo-script", str(script)],
                capture_output=True, text=True, env=clean_env(True), timeout=300)
            self.assertEqual(result.returncode, 0, result.stderr[-2000:])
            self.assertNotIn("no widget", result.stderr)
            for target in ("Display", "Overlay", "Corner", "Top right"):
                self.assertIn(f'demo: "{target}" at', result.stderr)
            self.assertIn("overlay.corner=1", config.read_text())   # Top right, saved on exit


@unittest.skipUnless(LIVE.is_file() and LAVAPIPE.is_file(), "needs framaleon-live and lavapipe")
class SettingsTests(unittest.TestCase):
    def play(self, config, *options, script="0.5 key H\n1 key H\n2 wait\n"):
        """Runs the app off screen with a settings file and returns the file it saves, and its messages."""
        with tempfile.TemporaryDirectory() as temp:
            clip, settings, demo = Path(temp) / "clip.mp4", Path(temp) / "live.cfg", Path(temp) / "keys.txt"
            make_clip(clip, "320x180", 30, 2)
            settings.write_text(config)
            demo.write_text(script)
            result = subprocess.run(
                [str(LIVE), "--config", str(settings), "--input", str(clip), "--process-size", "320x180", "--method",
                 "repeat", "--loop", "--render-size", "640x360", "--render-to", "none", "--seconds", "20",
                 "--demo-script", str(demo), *options],
                capture_output=True, text=True, env=clean_env(True), timeout=300)
            self.assertEqual(result.returncode, 0, result.stderr[-2000:])
            return dict(line.split("=", 1) for line in settings.read_text().splitlines() if "=" in line), result.stderr

    def test_settings_files_from_older_versions(self):
        for old, new in (("performance", "low"), ("balanced", "medium"), ("quality", "high"), ("ultra", "max"),
                         ("600x340", "600x340")):
            saved, _ = self.play(f"pipeline.flow={old}\nlatency.lookahead_ms=45\npipeline.hud_looseness=0.5\n"
                                 "pipeline.hud_new=1\npipeline.sharpen=0.30\n")
            with self.subTest(old=old):
                self.assertEqual(saved["pipeline.flow"], new)
                self.assertEqual((saved["latency.lookahead_ms"], saved["latency.auto"]), ("48", "1"))
                self.assertEqual(saved["pipeline.hud_looseness"], "0.00")
                self.assertEqual(saved["pipeline.sharpen"], "0.30")
                self.assertEqual(saved["pipeline.upscale"], "lanczos")

    def test_a_chosen_delay_and_upscaler_are_kept(self):
        saved, log = self.play("latency.lookahead_ms=75\npipeline.upscale=nis\n")
        self.assertEqual((saved["latency.lookahead_ms"], saved["latency.auto"], saved["pipeline.upscale"]),
                         ("75", "0", "nis"))
        self.assertIn("output 640x360 (NIS", log)

    def test_soft_landing_is_kept(self):
        for given, options, kept in (("", (), "1"), ("0", (), "0"), ("0", ("--soft-landing",), "1"),
                                     ("1", ("--no-soft-landing",), "0")):
            with self.subTest(given=given, options=options):
                saved, _ = self.play(f"latency.soft_landing={given}\n" if given else "", *options)
                self.assertEqual(saved["latency.soft_landing"], kept)

    def test_automatic_motion_detail_is_kept(self):
        for given, options, kept in (("", (), "high"), ("auto", (), "auto"), ("auto", ("--motion-detail", "low"), "low"),
                                     ("low", ("--motion-detail", "auto"), "auto")):
            with self.subTest(given=given, options=options):
                saved, _ = self.play(f"pipeline.flow={given}\n" if given else "", *options)
                self.assertEqual(saved["pipeline.flow"], kept)

    def test_picture_size_is_kept(self):
        for given, kept in (("", "1080"), ("auto", "auto"), ("720", "720"), ("1440", "1440"), ("2160", "2160"),
                            ("8", "1080")):
            with self.subTest(given=given):
                saved, log = self.play(f"picture.size={given}\n" if given else "")
                self.assertEqual(saved["picture.size"], kept)
                self.assertNotIn("live: picture size", log)   # --process-size decides
        saved, log = self.play("", "--process-size", "auto")
        self.assertEqual(saved["picture.size"], "auto")
        self.assertIn("live: picture size 1280x720", log)   # nothing below it

    def test_picture_size_follows_the_setting_the_source_and_the_screen(self):
        with tempfile.TemporaryDirectory() as temp:
            clip, settings, demo = Path(temp) / "clip.mp4", Path(temp) / "live.cfg", Path(temp) / "keys.txt"
            make_clip(clip, "2560x1440", 30, 2)
            demo.write_text("0.5 key F2\n3 click 1080p\n8 wait\n")
            for given, screen, sizes in (("auto", "2560x1440", ["2560x1440", "1920x1080"]), ("auto", "1920x1080", []),
                                         ("2160", "3840x2160", ["2560x1440", "1920x1080"])):
                with self.subTest(given=given, screen=screen):
                    settings.write_text(f"picture.size={given}\n")
                    result = subprocess.run(
                        [str(LIVE), "--config", str(settings), "--input", str(clip), "--method", "repeat", "--no-hud",
                         "--loop", "--render-size", screen, "--render-to", "none", "--seconds", "40", "--demo-script",
                         str(demo)], capture_output=True, text=True, env=clean_env(True), timeout=300)
                    self.assertEqual(result.returncode, 0, result.stderr[-2000:])
                    found = [line.split()[-1] for line in result.stderr.splitlines() if "live: picture size" in line]
                    self.assertEqual(found, sizes)
                    self.assertIn("picture.size=1080\n", settings.read_text())
            make_clip(clip, "1280x720", 30, 2)
            demo.write_text("4 wait\n")
            settings.write_text("")
            result = subprocess.run(
                [str(LIVE), "--config", str(settings), "--input", str(clip), "--method", "repeat", "--no-hud", "--loop",
                 "--render-size", "1920x1080", "--render-to", "none", "--seconds", "40", "--demo-script", str(demo)],
                capture_output=True, text=True, env=clean_env(True), timeout=300)
            self.assertEqual(result.returncode, 0, result.stderr[-2000:])
            self.assertIn("live: picture size 1280x720", result.stderr)
            self.assertIn("output 1920x1080 (Lanczos", result.stderr)

    def test_rife_precision_choices(self):
        for given, kept in (("", "auto"), ("8", "auto"), ("16", "16"), ("32", "32")):
            with self.subTest(given=given):
                saved, _ = self.play(f"pipeline.rife_bits={given}\n" if given else "")
                self.assertEqual(saved["pipeline.rife_bits"], kept)
        saved, _ = self.play("pipeline.rife_bits=16\n", "--rife-bits", "32")
        self.assertEqual(saved["pipeline.rife_bits"], "32")
        _, log = self.play("", "--rife-bits", "32", "--method", "rife", "--motion-detail", "64x36", "--no-hud",
                           script="0.5 wait\n")
        self.assertIn("(32 bit)", log)

    def test_upscaling_choices(self):
        for given, kept, output in (("", "lanczos", "640x360 (Lanczos"), ("auto", "lanczos", "640x360 (Lanczos"),
                                    ("none", "none", "320x180 (not upscaled")):
            with self.subTest(given=given):
                saved, log = self.play(f"pipeline.upscale={given}\n" if given else "")
                self.assertEqual(saved["pipeline.upscale"], kept)
                self.assertIn(f"output {output}", log)

    def test_delay_choices(self):
        large = ("--render-size", "960x540")   # shows the choices without scrolling
        saved, log = self.play("", *large, script="0.5 key F2\n1.5 click @Settings Display\n2.5 click Low (30 ms)\n3.5 wait\n")
        self.assertNotIn("no widget", log)
        self.assertEqual((saved["latency.auto"], saved["latency.lookahead_ms"]), ("0", "30"))
        saved, log = self.play("latency.auto=0\nlatency.lookahead_ms=61\n", *large,
                               script="0.5 key F2\n1.5 click @Settings Display\n2.5 click Custom\n3.5 wait\n")
        self.assertNotIn("no widget", log)
        self.assertEqual((saved["latency.auto"], saved["latency.lookahead_ms"]), ("0", "61"))
        saved, _ = self.play("latency.auto=0\nlatency.lookahead_ms=75\n", script="0.5 key L\n1.5 wait\n")
        self.assertEqual(saved["latency.auto"], "1")

    def test_hud_strength_goes_to_the_nearest_step(self):
        for old, new in (("-0.8", "-1.00"), ("-0.3", "0.00"), ("0.5", "0.00"), ("0.6", "1.00"), ("2", "1.00")):
            with self.subTest(old=old):
                self.assertEqual(self.play(f"pipeline.hud_looseness={old}\n")[0]["pipeline.hud_looseness"], new)
        saved, _ = self.play("pipeline.hud_looseness=1\n", "--hud-strength", "0.3")
        self.assertEqual(saved["pipeline.hud_looseness"], "0.30")

    def test_input_settings_are_kept_and_mistakes_are_not(self):
        given = {"capture.device": "Some card", "capture.mode": "1920x1080@60 nv12", "capture.matrix": "601",
                 "capture.range": "full", "sound.input": "Some input", "sound.output": "Some output",
                 "sound.volume": "0.40", "sound.mute": "1", "sound.offset_ms": "-35", "input.repeats": "compressed",
                 "ui.scale": "3.00"}
        saved, _ = self.play("".join(f"{key}={value}\n" for key, value in given.items()))
        self.assertEqual({key: saved[key] for key in given}, given)
        saved, _ = self.play("capture.mode=junk\ncapture.matrix=2020\nsound.volume=7\nsound.offset_ms=9000\n")
        self.assertEqual((saved["capture.mode"], saved["capture.matrix"], saved["sound.volume"],
                          saved["sound.offset_ms"]), ("", "auto", "1.00", "200"))

    def test_every_tab_with_sound(self):
        """Opens each part that uses SDL or a thread of its own. The sanitizers then find what is not given back."""
        with tempfile.TemporaryDirectory() as temp:
            tone, log = Path(temp) / "tone.mp4", Path(temp) / "sound.csv"
            subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=s=320x180:r=30:d=2", "-f", "lavfi", "-i",
                            "sine=d=2", str(tone)], check=True)
            with mock.patch.dict(os.environ, SDL_AUDIO_DRIVER="dummy"):
                tabs = "".join(f"0.5 click @Settings {name}\n" for name in ("Input", "Display", "Input"))
                _, messages = self.play("", "--input", str(tone), "--sound-log", str(log), "--render-size", "960x540",
                                        script=f"1 key F2\n{tabs}2 key M\n1 key F2\n0.5 key F1\n0.5 wait\n")
            self.assertNotIn("no widget", messages)
            self.assertGreater(len(log.read_text().splitlines()), 10)

    def test_mute_key(self):
        saved, _ = self.play("", script="0.5 key M\n1 wait\n")
        self.assertEqual(saved["sound.mute"], "1")

    def test_the_command_line_wins(self):
        saved, log = self.play("pipeline.upscale=nis\nlatency.lookahead_ms=30\n", "--upscale", "lanczos",
                               "--display-delay", "75")
        self.assertEqual((saved["latency.lookahead_ms"], saved["pipeline.upscale"]), ("75", "lanczos"))
        self.assertIn("output 640x360 (Lanczos", log)

    def test_upscaling_follows_the_window(self):
        for window, output in (("320x180", "320x180 (not upscaled"), ("200x200", "320x180 (not upscaled"),
                               ("500x500", "500x281 (Lanczos"), ("1280x720", "640x360 (Lanczos")):
            with self.subTest(window=window):
                _, log = self.play("", "--upscale", "lanczos", "--render-size", window, script="0.5 wait\n")
                self.assertIn("output " + output, log)


@unittest.skipUnless(LIVE.is_file() and LAVAPIPE.is_file(), "needs framaleon-live and lavapipe")
class CaptureTests(unittest.TestCase):
    """The app with a capture card: a file played with a card's clock and faults (--fake-capture). The card's own code is
    tested in test_capture.py."""

    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.dir = Path(cls.temp.name)
        cls.clip = cls.dir / "clip.mp4"
        make_clip(cls.clip, "320x180", 30, 12)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def play(self, *options, clip=None, seconds=6, env=None, software=True):
        log = self.dir / "timing.csv"
        result = subprocess.run(
            [str(LIVE), "--config", "none", "--input", str(clip or self.clip), "--process-size", "320x180", "--method",
             "repeat", "--render-to", "none", "--render-size", "320x180", "--seconds", str(seconds), "--timing-log",
             str(log), "--no-overlay", *options],
            capture_output=True, text=True, env=dict(clean_env(software), **(env or {})), timeout=300)
        self.assertEqual(result.returncode, 0, result.stderr[-2000:])
        rows = [row for row in read_csv(log) if row["source"] not in ("", "none")]
        return rows, result.stderr

    def steps(self, rows):
        """How far the shown frame moves from one refresh to the next, after the first second."""
        clean = [(int(a["content_tick"]), int(b["content_tick"])) for a, b in zip(rows[60:], rows[61:])
                 if int(b["vblank"] or 0) - int(a["vblank"] or 0) == 1]
        self.assertGreater(len(clean), 100)
        return [b - a for a, b in clean]

    def test_the_picture_follows_the_cards_clock(self):
        for ppm in (0, 4000, -4000):
            with self.subTest(ppm=ppm):
                rows, _ = self.play("--fps", "60", "--fake-capture", f"ppm={ppm},transfer=10,jitter=3")
                steps = self.steps(rows)
                # 4000 ppm is a frame every 4 s. Each is caught up in one step, without wavering.
                slips = sum(step != 1 for step in steps)
                self.assertLessEqual(slips, 1 if ppm == 0 else 4, steps)
                self.assertTrue(set(steps) <= {0, 1, 2}, set(steps))

    @unittest.skipUnless(GPU, "requires hardware Vulkan (FRAMALEON_TEST_GPU=1)")
    def test_soft_landing(self):
        """A 30 fps game that misses its time by a refresh every 21."""
        clip = self.dir / "drops.mkv"
        subprocess.run(["ffmpeg", "-v", "error", "-y", "-f", "lavfi", "-i", "testsrc2=s=1280x720:r=60:d=12", "-vf",
                        "select='not(mod(mod(n,21),2))*lt(mod(n,21),20)',fps=60", "-c:v", "ffv1", str(clip)], check=True)
        for option, lands in (("--soft-landing", True), ("--no-soft-landing", False)):
            with self.subTest(option=option):
                cadence = self.dir / "cadence.csv"
                rows, log = self.play("--method", "rife", "--process-size", "1280x720", "--motion-detail", "high", "--fps",
                                      "60", "--fake-capture", "transfer=8", "--display-delay", "48", "--processing-log",
                                      str(cadence), option, clip=clip, seconds=10, software=False)
                landed = sum(row["action"] == "soft_landing" for row in read_csv(cadence))
                self.assertGreater(landed, 10, log) if lands else self.assertEqual(landed, 0, log)
                ticks = [int(row["content_tick"]) for row in rows]
                self.assertEqual(ticks, sorted(ticks))   # never back in time

    def test_repeated_frames(self):
        """30 game frames a second in a 60 fps recording, clean and compressed."""
        codecs = {"clean": ["-c:v", "ffv1"], "mjpeg": ["-c:v", "mjpeg", "-q:v", "5", "-pix_fmt", "yuvj420p"],
                  "h264": ["-c:v", "libx264", "-preset", "veryfast", "-b:v", "1M", "-threads", "6", "-pix_fmt",
                           "yuv420p"]}   # x264's output depends on its threads
        cadence = self.dir / "cadence.csv"
        for name, codec in codecs.items():
            clip = self.dir / f"repeats-{name}.mkv"
            subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i",
                            "testsrc2=s=640x360:r=30,crop=320:180:mod(n*7\\,300):90,fps=60,format=yuv420p", "-t", "3",
                            *codec, str(clip)], check=True)
            for rule in ("auto", "exact", "compressed"):
                self.play("--fps", "60", "--repeats", rule, "--processing-log", str(cadence), clip=clip, seconds=4)
                gaps = [int(row["gap_ticks"]) for row in read_csv(cadence) if row["action"] != "end"]
                with self.subTest(clip=name, rule=rule):
                    if (name, rule) == ("h264", "exact"):
                        self.assertGreater(gaps.count(1), 60)   # its noise counts as new frames
                    elif (name, rule) == ("h264", "auto"):
                        self.assertLess(gaps.count(1), 20)   # still blocks look clean, so a few slip through
                    else:
                        self.assertEqual(set(gaps), {2})

    def test_every_frame_of_a_60_fps_game_is_new(self):
        """Slow movement must not count as noise, and 30 fps games must still be recognised."""
        cadence = self.dir / "cadence.csv"
        for rate, gap, codec in ((60, 1, ["ffv1"]), (30, 2, ["ffv1"]), (30, 2, ["mjpeg", "-q:v", "5"])):
            clip = self.dir / "slow.mkv"
            subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i",
                            f"testsrc2=s=1280x720:r={rate},gblur=6,crop=960:540:n*3:90,scale=320:180,fps=60,"
                            f"format={'yuvj420p' if codec[0] == 'mjpeg' else 'yuv420p'}", "-t", "3", "-c:v", *codec,
                            str(clip)], check=True)
            self.play("--fps", "60", "--fake-capture", "ppm=0", "--processing-log", str(cadence), clip=clip, seconds=3)
            gaps = [int(row["gap_ticks"]) for row in read_csv(cadence) if row["action"] != "end"]
            with self.subTest(rate=rate, codec=codec[0]):
                self.assertGreater(len(gaps), 60)
                self.assertEqual(set(gaps), {gap})

    def test_an_unplugged_card_comes_back(self):
        rows, _ = self.play("--fps", "60", "--fake-capture", "transfer=10,unplug=2,back=1", seconds=7)
        steps = self.steps(rows)
        self.assertTrue(all(step >= 0 for step in steps), steps)
        self.assertEqual(set(steps[-90:]), {1})

    def test_a_120_fps_card(self):
        for fps, wanted in (("60", [0, 1]), ("120", [1])):
            with self.subTest(output=fps):
                rows, _ = self.play("--fps", "120", "--refresh", "120", "--output-fps", fps, "--fake-capture",
                                    "transfer=5")
                steps = self.steps(rows)
                self.assertGreater(sum(step in wanted for step in steps), 0.98 * len(steps))
                self.assertAlmostEqual(sum(steps) / len(steps), int(fps) / 120, delta=0.02)

    def test_without_a_card_the_app_still_runs(self):
        result = subprocess.run([str(LIVE), "--config", "none", "--device", "No such card", "--render-to", "none",
                                 "--render-size", "320x180", "--seconds", "2"],
                                capture_output=True, text=True, env=clean_env(True), timeout=120)
        self.assertEqual(result.returncode, 0, result.stderr[-2000:])
        self.assertIn("No such card not found", result.stderr)

    def test_sound_matches_the_picture(self):
        """A clip that flashes and clicks once a second. The disk driver writes the sound, but its clock is only good to
        a few percent, so the app's own record of what is heard when is compared with the picture's."""
        clip, log = self.dir / "click.mkv", self.dir / "sound.csv"
        subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i", "testsrc2=s=320x180:r=60:d=8",
                        "-f", "lavfi", "-i", "aevalsrc='sin(2*PI*1000*t)*lt(mod(t,1),0.01)':s=44100:d=8", "-c:v",
                        "libx264", "-preset", "veryfast", "-c:a", "flac", str(clip)], check=True)
        raw = self.dir / "sound.raw"
        for offset in (0, 40):
            rows, _ = self.play("--fps", "60", "--sound-log", str(log), "--sound-offset", str(offset), clip=clip, seconds=7,
                                env={"SDL_AUDIO_DRIVER": "disk", "SDL_AUDIO_DISK_OUTPUT_FILE": str(raw)})
            blocks = [(float(b["heard_s"]), int(b["frame"]), int(b["frames"])) for b in read_csv(log)]
            differences = []
            for second in range(2, 6):
                shown = next(float(row["target_s"]) for row in rows if int(row["content_tick"]) >= second * 60)
                click = second * 48000
                heard = [time + (click - frame) / 48000 for time, frame, count in blocks if frame <= click < frame + count]
                if heard:   # else skipped by a jump
                    differences.append((heard[-1] - shown) * 1e3 - offset)
            self.assertGreaterEqual(len(differences), 2)
            self.assertLess(max(map(abs, differences)), 45, differences)
            self.assertGreater(raw.stat().st_size, 48000)


    def test_sound_follows_the_display_delay(self):
        """After each change the sound aims at the new delay within a second, also in a picture that hardly moves."""
        clip, log, script = self.dir / "flash.mkv", self.dir / "delay.csv", self.dir / "delay.txt"
        subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i",
                        "color=black:s=320x180:r=60:d=9,drawbox=color=white:t=fill:enable='lt(mod(t,1),0.05)'", "-f",
                        "lavfi", "-i", "sine=1000:r=48000:d=9", "-c:v", "libx264", "-preset", "veryfast", "-c:a", "flac",
                        str(clip)], check=True)
        script.write_text("3.3 key L\n6.3 key L\n")
        rows, _ = self.play("--fps", "60", "--display-delay", "30", "--sound-log", str(log), "--demo-script",
                            str(script), clip=clip, seconds=9)
        start = float(rows[0]["target_s"]) - int(rows[0]["content_tick"]) / 60
        picture = {}
        for row in rows:
            tick = int(row["content_tick"])
            picture.setdefault(tick, float(row["target_s"]) - tick / 60)
        blocks = read_csv(log)
        for second in (2, 5, 8):
            shown = next(picture[tick] for tick in sorted(picture) if tick >= second * 60 - 1)
            near = [float(b["heard_s"]) - float(b["wanted_s"]) for b in blocks
                    if abs(float(b["wanted_s"]) - second + 0.2) < 0.1]
            self.assertAlmostEqual((near[0] - start) * 1e3, (shown - start) * 1e3, delta=6)


PACING, STATS = BUILD / "framaleon-pacing-test", BUILD / "framaleon-stats-test"


@unittest.skipUnless(PACING.is_file(), "framaleon-pacing-test not built")
class PacingTests(unittest.TestCase):
    def test_pacing(self):
        result = subprocess.run([str(PACING)], capture_output=True, text=True, timeout=120)
        self.assertEqual(result.returncode, 0, result.stdout[-4000:])
        self.assertIn(", 0 failed", result.stdout)


@unittest.skipUnless(STATS.is_file(), "framaleon-stats-test not built")
class StatsTests(unittest.TestCase):
    def test_statistics(self):
        result = subprocess.run([str(STATS)], capture_output=True, text=True, timeout=120)
        self.assertEqual(result.returncode, 0, result.stdout[-4000:])


def frame_runs(rows, skip_seconds=1.0):
    """(content tick, refreshes on screen, clean) for each frame in a timing log, without the first second and the last
    frame. Clean means that no refresh in that time went without a present."""
    timed = [r for r in rows if r["vblank"] and r["target_s"]]
    start = float(timed[0]["target_s"]) + skip_seconds
    runs = []
    previous_late = False
    for r, after in zip(timed, timed[1:]):
        tick, span = int(r["content_tick"]), int(after["vblank"]) - int(r["vblank"])
        late = span != 1 or r["missed"] not in ("", "0")
        if float(r["target_s"]) >= start:
            if runs and runs[-1][0] == tick:
                runs[-1][1] += span
                runs[-1][2] = runs[-1][2] and not late
            else:
                # The frame after a late present lost a refresh to it.
                runs.append([tick, span, not late and not previous_late])
        previous_late = late
    return [tuple(run) for run in runs[1:-1]]


@unittest.skipUnless(LIVE.is_file() and LAVAPIPE.is_file(), "needs framaleon-live and lavapipe")
class OutputRateTests(unittest.TestCase):
    """60 and 120 fps output on simulated 120 and 144 Hz displays. RIFE is too slow for this on the software device, so
    frames repeat instead."""

    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.clip = Path(cls.temp.name) / "clip30.mp4"
        make_clip(cls.clip, "320x180", 30, 8)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def run_offscreen(self, output_fps, refresh, seconds=5, pattern=False):
        log, processing = Path(self.temp.name) / "timing.csv", Path(self.temp.name) / "processing.csv"
        source = ["--pattern"] if pattern else ["--input", str(self.clip), "--process-size", "320x180", "--method",
                                                "repeat", "--processing-log", str(processing)]
        result = subprocess.run([str(LIVE), "--config", "none", *source, "--render-to", "none", "--render-size",
                                 "320x180", "--refresh", str(refresh), "--output-fps", str(output_fps), "--seconds",
                                 str(seconds), "--timing-log", str(log), "--no-overlay"],
                                capture_output=True, text=True, env=clean_env(True), timeout=300)
        self.assertEqual(result.returncode, 0, result.stderr[-2000:])
        rows = list(csv.DictReader(log.read_text().splitlines()))
        plan = [] if pattern else list(csv.DictReader(processing.read_text().splitlines()))
        return rows, plan, result.stderr

    def assert_cadence(self, runs, allowed, at_least):
        """Checks the refreshes per frame. A busy CPU misses some, so only clean ones count."""
        ticks = [t for t, _, _ in runs]
        self.assertEqual(ticks, sorted(set(ticks)), "content ticks out of order or repeated")
        clean = [n for _, n, ok in runs if ok]
        self.assertGreater(len(clean), at_least)
        self.assertGreater(len(clean), 0.8 * len(runs), "too many missed vblanks to judge")
        self.assertLessEqual(set(clean), set(allowed), clean)
        return clean

    def test_60_fps_on_120_hz_two_refreshes_per_frame(self):
        rows, plan, _ = self.run_offscreen(60, 120)
        counts = self.assert_cadence(frame_runs(rows), {2, 3}, 100)
        # 59.94 fps on 120 Hz: one frame in 500 gets a third refresh.
        self.assertLessEqual(counts.count(3), 1, counts)
        self.assertEqual(sorted({r["gap_ticks"] for r in plan if r["action"] != "end"}), ["2"])

    def test_120_fps_on_120_hz_one_refresh_per_tick(self):
        rows, plan, _ = self.run_offscreen(120, 120)
        runs = frame_runs(rows)
        counts = self.assert_cadence(runs, {1, 2}, 200)
        self.assertLessEqual(counts.count(2), 1, counts)
        steps = {b[0] - a[0] for a, b in zip(runs, runs[1:]) if a[2] and b[2]}
        self.assertEqual(steps, {1})
        # Between two 30 fps frames there are 4 output ticks: the real frame and 3 repeats.
        self.assertEqual({(r["gap_ticks"], r["held"]) for r in plan if r["action"] == "repeat"}, {("2", "3")})

    def test_60_fps_on_144_hz_two_or_three(self):
        rows, _, _ = self.run_offscreen(60, 144)
        counts = self.assert_cadence(frame_runs(rows), {2, 3}, 100)
        self.assertAlmostEqual(sum(counts) / len(counts), 2.4, delta=0.05)

    def test_pattern_at_60_fps_on_120_hz(self):
        rows, _, _ = self.run_offscreen(60, 120, pattern=True, seconds=3)
        counts = self.assert_cadence(frame_runs(rows), {2}, 100)
        self.assertEqual(set(counts), {2})

    def run_vrr(self, vrr, sync="auto", output_fps=60):
        """A 144 Hz screen with VRR ("on") or without, and the output rate from the settings file."""
        log, config = Path(self.temp.name) / "vrr.csv", Path(self.temp.name) / "vrr.cfg"
        config.write_text(f"output.fps={output_fps}\ndisplay.sync={sync}\n")
        result = subprocess.run([str(LIVE), "--config", str(config), "--input", str(self.clip), "--loop", "--process-size",
                                 "320x180", "--method", "repeat", "--render-to", "none", "--render-size", "320x180",
                                 "--refresh", "144", "--render-vrr", vrr, "--seconds", "8", "--timing-log", str(log)],
                                capture_output=True, text=True, env=clean_env(True), timeout=300)
        self.assertEqual(result.returncode, 0, result.stderr[-2000:])
        rows = [r for r in csv.DictReader(log.read_text().splitlines()) if r["actual_s"]]
        end = float(rows[-1]["actual_s"])
        return sum(float(r["actual_s"]) > end - 2 for r in rows) / 2, result.stderr

    def test_vrr_that_is_not_there(self):
        rate, log = self.run_vrr("off", sync="vrr")
        self.assertIn("VRR not active", log)
        self.assertGreater(rate, 120, "still timed by the frames")   # else every refresh

    def test_120_fps_with_vrr(self):
        _, log = self.run_vrr("on", output_fps=120)
        self.assertIn("VRR active", log)
        self.assertNotIn("needs VRR", log)

    def test_120_fps_without_vrr(self):
        _, log = self.run_vrr("off", output_fps=120)
        self.assertIn("Output back to 60 fps: 120 fps needs VRR in fullscreen, or the screen set to 120 Hz", log)

    def test_dump_refuses_120(self):
        result = subprocess.run([str(LIVE), "--input", str(self.clip), "--headless", "--dump", "x", "--output-fps",
                                 "120"], capture_output=True, text=True, env=clean_env(True), timeout=60)
        self.assertEqual(result.returncode, 2)


class BuildTests(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cmake") and shutil.which("ninja"), "needs cmake and ninja")
    def test_live_app_is_optional(self):
        with tempfile.TemporaryDirectory() as temp:
            result = subprocess.run(["cmake", "-S", str(ROOT), "-B", temp, "-G", "Ninja",
                                     "-DCMAKE_DISABLE_FIND_PACKAGE_SDL3=ON"], capture_output=True, text=True,
                                    timeout=300)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("framaleon-live: skipped", result.stdout)
            ninja = (Path(temp) / "build.ninja").read_text()
            self.assertIn("framaleon-worker", ninja)
            self.assertNotIn("build framaleon-live", ninja)


if __name__ == "__main__":
    unittest.main()
