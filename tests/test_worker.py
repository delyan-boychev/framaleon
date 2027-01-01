import csv
import gzip
import io
import os
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import unittest

WORKER = Path(__file__).resolve().parents[1] / "build/framaleon-worker"
SIZE = 12 * 12 * 4
NOISE = 2        # +-levels of synthetic noise per byte in the noisy detector tests


def frame(level):
    return bytes((level, level, level, 255)) * (SIZE // 4)


class CadenceTests(unittest.TestCase):
    def run_worker(self, raw, pixel_format=None, prefetch=False, extra_env=None, size=12):
        with tempfile.TemporaryDirectory() as temp:
            report = Path(temp) / "cadence.csv"
            command = [str(WORKER), str(size), str(size), "0", "4", "35", "repeat", str(report)]
            if pixel_format:
                command.append(pixel_format)
            env = {k: v for k, v in os.environ.items() if not k.startswith("FRAMALEON_")}
            if prefetch:
                env["FRAMALEON_PREFETCH"] = "1"
            if extra_env:
                env.update(extra_env)
            result = subprocess.run(command, input=raw, capture_output=True, env=env, timeout=30)
            rows = list(csv.DictReader(io.StringIO(report.read_text())))
            return result, rows

    def test_baseline_keeps_ticks_and_reports_gaps(self):
        # Steps of 10 levels are new frames, and the step of 95 is a cut.
        flat = lambda level: bytes((level, level, level, 255)) * (128 * 128)
        raw = b"".join(flat(level) * count for level, count in [(15, 2), (25, 3), (35, 4), (45, 5), (55, 2), (150, 3)])
        result, rows = self.run_worker(raw, size=128)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, raw)
        self.assertEqual([int(row["gap_ticks"]) for row in rows], [2, 3, 4, 5, 2, 3])
        self.assertEqual([row["action"] for row in rows], [
            "repeat", "repeat", "repeat", "long_gap_hold", "cut_hold", "end",
        ])
        self.assertEqual(sum(int(row["held"]) for row in rows), 13)
        self.assertEqual([float(rows[0][k]) for k in ("local_max", "global_mean", "noise_local", "noise_global")],
                         [10, 10, 0, 0])   # tick 1 was an exact repeat: a clean stream, noise floor 0 at once


    def test_fixed_cadence_takes_every_gth_frame_as_real(self):
        # Identical real frames, repeats that differ and a cut: with a fixed cadence only the tick decides.
        levels = [15, 15, 15, 15, 15, 99, 200, 7, 7, 7]
        raw = b"".join(frame(level) for level in levels)
        result, rows = self.run_worker(raw, extra_env={"FRAMALEON_FIXED_CADENCE": "3"})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual([int(row["anchor_tick"]) for row in rows], [0, 3, 6, 9])
        self.assertEqual([row["action"] for row in rows], ["repeat", "repeat", "repeat", "end"])
        anchors = [frame(levels[t]) for t in (0, 3, 6, 9)]
        self.assertEqual(result.stdout, b"".join(a * 3 for a in anchors[:3]) + anchors[3])

    def test_fixed_cadence_must_fit_the_longest_gap(self):
        with tempfile.TemporaryDirectory() as temp:
            command = [str(WORKER), "12", "12", "0", "4", "35", "repeat", str(Path(temp) / "c.csv")]
            result = subprocess.run(command, input=frame(15) * 3, capture_output=True, timeout=5,
                                    env=dict(os.environ, FRAMALEON_FIXED_CADENCE="5"))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"FRAMALEON_FIXED_CADENCE", result.stderr)

    def test_truncated_frame_fails(self):
        result, _ = self.run_worker(frame(15) + b"\x00")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"Incomplete RGBA frame", result.stderr)

    def test_native_nv12_baseline_preserves_anchor_planes(self):
        first = bytes((60,)) * (12 * 12) + bytes((130, 120)) * (6 * 6)
        next_frame = bytes((76,)) * (12 * 12) + bytes((146, 120)) * (6 * 6)
        raw = first * 2 + next_frame
        result, rows = self.run_worker(raw, "nv12-in-out")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, raw)
        self.assertEqual([row["action"] for row in rows], ["repeat", "end"])

    def test_prefetch_preserves_order_through_ring_reuse(self):
        raw = b"".join(frame(level) * 2 for level in range(10, 110, 10))
        result, rows = self.run_worker(raw, prefetch=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, raw)
        self.assertEqual([int(row["anchor_tick"]) for row in rows], list(range(0, 20, 2)))

    def test_replay_decides_every_tick_during_a_freeze(self):
        with tempfile.TemporaryDirectory() as temp:
            report = Path(temp) / "replay.csv"
            command = [str(WORKER), "replay", "12", "12", "60", "1", "60", "4", "35", "repeat", str(report), "0"]
            result = subprocess.run(command, input=frame(15) * 12 + frame(150), capture_output=True, timeout=5)
            self.assertEqual(result.returncode, 0, result.stderr)
            rows = list(csv.DictReader(io.StringIO(report.read_text())))
            self.assertEqual([int(row["tick"]) for row in rows], list(range(13)))
            self.assertEqual([row["decision"] for row in rows], ["original"] + ["repeat"] * 11 + ["original"])
            self.assertEqual(len({row["pixel_sample"] for row in rows[:-1]}), 1)
            self.assertNotEqual(rows[0]["pixel_sample"], rows[-1]["pixel_sample"])


SIDE = 128   # detector test frames: 128x128 RGBA (a 16x16 window is 1/64 of the picture)


def picture(seed=0, side=SIDE):
    """A textured RGBA picture (alpha 255): gradients with 8x8 blocks of varying brightness, levels 30..230."""
    rng = random.Random(seed)
    blocks = [rng.randrange(0, 40) for _ in range((side // 8) ** 2)]
    out = bytearray(side * side * 4)
    for y in range(side):
        for x in range(side):
            b = blocks[(y // 8) * (side // 8) + x // 8]
            out[4 * (y * side + x):4 * (y * side + x) + 4] = bytes((
                30 + (x * 150) // side + b, 30 + (y * 150) // side + b, 30 + ((x + y) * 75) // side + b, 255))
    return bytes(out)


def changed(pixels, x0, y0, width, height, value, side=SIDE):
    """The picture with the RGB of a rectangle set by value(x, y, old level) (alpha kept)."""
    out = bytearray(pixels)
    for y in range(y0, y0 + height):
        for x in range(x0, x0 + width):
            i = 4 * (y * side + x)
            out[i:i + 3] = bytes(max(0, min(255, value(x, y, v))) for v in out[i:i + 3])
    return bytes(out)


def glyph(pixels, x0, y0, phase):
    """A 16x16 glyph: 4x4 checks, dark and light, the pattern shifted by phase (a flip changes every pixel)."""
    return changed(pixels, x0, y0, 16, 16, lambda x, y, v: 220 if ((x - x0) // 4 + (y - y0) // 4 + phase) % 2 else 40)


def noisy(pixels, rng, amplitude):
    """Each RGB byte plus uniform integer noise in -amplitude..amplitude (a fresh draw per call)."""
    noise = rng.choices(range(-amplitude, amplitude + 1), k=len(pixels))
    return bytes(255 if i % 4 == 3 else max(0, min(255, v + d)) for i, (v, d) in enumerate(zip(pixels, noise)))


def jpeg(pixels, quality, side=SIDE):
    """A JPEG encode and decode of an RGBA picture (Pillow), back to RGBA."""
    from PIL import Image
    stream = io.BytesIO()
    Image.frombytes("RGBA", (side, side), pixels).convert("RGB").save(stream, "JPEG", quality=quality)
    return Image.open(io.BytesIO(stream.getvalue())).convert("RGBA").tobytes()


try:
    import PIL  # noqa: F401
    HAVE_PILLOW = True
except ModuleNotFoundError:
    HAVE_PILLOW = False


class DetectorTests(unittest.TestCase):
    """Which frames count as new and which as repeats, with noise, compression and small menu changes."""

    def decide(self, frames, pixel_format=None):
        """The ticks the worker takes as new frames, and its cadence rows."""
        with tempfile.TemporaryDirectory() as temp:
            report = Path(temp) / "cadence.csv"
            command = [str(WORKER), str(SIDE), str(SIDE), "0", "4", "35", "repeat", str(report)]
            if pixel_format:
                command.append(pixel_format)
            env = {k: v for k, v in os.environ.items() if not k.startswith("FRAMALEON_")}
            result = subprocess.run(command, input=b"".join(frames), stdout=subprocess.DEVNULL,
                                    stderr=subprocess.PIPE, env=env, timeout=60)
            self.assertEqual(result.returncode, 0, result.stderr)
            rows = list(csv.DictReader(io.StringIO(report.read_text())))
        return [int(row["next_tick"]) for row in rows if row["action"] != "end"], rows

    @staticmethod
    def longest_hold(new_ticks, count):
        return max(b - a for a, b in zip([0] + new_ticks, new_ticks + [count]))

    def test_clean_repeats_detect_a_single_byte_and_a_small_patch(self):
        base = picture()
        one_byte = bytearray(base)
        one_byte[4 * (37 * SIDE + 81) + 1] += 1             # one green byte, one level
        one_byte = bytes(one_byte)
        patch = changed(one_byte, 61, 22, 4, 4, lambda x, y, v: v + 30)   # 4x4 pixels across a cell boundary
        alpha = bytearray(patch)
        alpha[4 * (5 * SIDE + 5) + 3] = 0                   # alpha is not picture content
        frames = [base] * 40 + [one_byte] * 2 + [patch] * 3 + [bytes(alpha)] * 3
        new, _ = self.decide(frames)
        self.assertEqual(new, [40, 42])

    def noisy_repeats_with_a_glyph_flip(self, source):
        """A paused picture whose every tick is a fresh noisy copy (source(pixels, tick)); a glyph flips at tick 50."""
        before, after = glyph(picture(), 64, 40, 0), glyph(picture(), 64, 40, 1)
        frames = [source(before if t < 50 else after, t) for t in range(72)]
        new, _ = self.decide(frames)
        self.assertEqual([t for t in new if t >= 32], [50])

    def test_noisy_repeats(self):
        rng = random.Random(1)
        self.noisy_repeats_with_a_glyph_flip(lambda pixels, tick: noisy(pixels, rng, NOISE))

    @unittest.skipUnless(HAVE_PILLOW, "Pillow is not installed")
    def test_jpeg_reencoded_repeats(self):
        rng = random.Random(2)
        self.noisy_repeats_with_a_glyph_flip(lambda pixels, tick: jpeg(pixels, rng.randint(70, 95)))

    def test_key_frames_of_a_compressed_stream(self):
        # A bar moves every second tick. The repeats are almost clean, but every 31st tick is a key frame: every byte is
        # off by one level.
        rng = random.Random(6)
        frames = []
        for t in range(160):
            pixels = changed(picture(), 40, 8 * ((t // 2) % 14), 24, 8, lambda x, y, v: v + 60)
            pixels = bytearray(noisy(pixels, rng, 1) if t % 31 == 0 else pixels)
            pixels[4 * rng.randrange(SIDE * SIDE)] ^= 1
            frames.append(bytes(pixels))
        new, _ = self.decide(frames)
        self.assertEqual([t for t in new if t >= 32], list(range(32, 160, 2)))

    def menu(self, source):
        """A paused background with a highlight bar (24x8, +60 levels) moving down 8 rows every second tick."""
        base = picture()
        frames = []
        for t in range(80):
            y = 8 * ((t // 2) % 14)
            frames.append(source(changed(base, 40, y, 24, 8, lambda x, yy, v: v + 60), t))
        new, _ = self.decide(frames)
        self.assertLessEqual(self.longest_hold(new, len(frames)), 2)
        return new

    def test_menu_clean(self):
        self.assertEqual(self.menu(lambda pixels, tick: pixels), list(range(2, 80, 2)))

    def test_menu_noisy(self):
        rng = random.Random(3)
        new = self.menu(lambda pixels, tick: noisy(pixels, rng, NOISE))
        self.assertEqual([t for t in new if t >= 32], list(range(32, 80, 2)))

    def test_fade_on_a_noisy_stream(self):
        # From tick 40 every real frame (each second tick) is 2 levels brighter: caught on the first or second.
        rng = random.Random(4)
        base = picture()
        frames = []
        for t in range(80):
            level = 2 * max(0, (t - 38) // 2)
            frames.append(noisy(changed(base, 0, 0, SIDE, SIDE, lambda x, y, v: v + level), rng, NOISE))
        new, _ = self.decide(frames)
        self.assertEqual([t for t in new if 32 <= t < 40], [])
        later = [t for t in new if t >= 40]
        self.assertIn(later[0], (40, 42))
        self.assertLessEqual(max(b - a for a, b in zip(later, later[1:] + [80])), 4)

    def test_cut_is_held(self):
        for pixel_format in (None, "nv12-in-out"):
            with self.subTest(pixel_format=pixel_format):
                if pixel_format:
                    a = bytes((60,)) * (SIDE * SIDE) + bytes((130, 120)) * (SIDE * SIDE // 4)
                    near = bytes((75,)) * (SIDE * SIDE) + bytes((130, 120)) * (SIDE * SIDE // 4)
                    far = bytes((180,)) * (SIDE * SIDE) + bytes((100, 150)) * (SIDE * SIDE // 4)
                else:
                    a, near, far = picture(), picture(5), changed(picture(), 0, 0, SIDE, SIDE, lambda x, y, v: 255 - v)
                frames = [a] * 40 + [near] * 3 + [far] * 3
                _, rows = self.decide(frames, pixel_format)
                self.assertEqual([(row["next_tick"], row["action"]) for row in rows],
                                 [("40", "long_gap_hold"), ("43", "cut_hold"), ("46", "end")])

    def test_60fps_content_is_new_on_every_tick(self):
        # A 16x16 square, at least 128 levels from the background, moving 6 pixels every tick: no repeats at all.
        base = picture()
        frames = [changed(base, (6 * t) % (SIDE - 16), 50, 16, 16, lambda x, y, v: 0 if v >= 128 else 255)
                  for t in range(80)]
        new, _ = self.decide(frames)
        self.assertEqual(new, list(range(1, 80)))

    def test_noisy_start_up(self):
        # A noisy stream with a change every second tick. Early on noise may count as new, but nothing is missed.
        rng = random.Random(5)
        new = self.menu(lambda pixels, tick: noisy(pixels, rng, NOISE))
        self.assertTrue(set(range(2, 80, 2)) <= set(new))
        self.assertEqual([t for t in new if t >= 32 and t % 2], [])


class DetectorKernelTests(unittest.TestCase):
    """Every kernel of the detector against a simple reference, on random frames and on tests/data/detector."""

    def test_matches_reference(self):
        tool = WORKER.with_name("framaleon-detector-test")
        if not tool.is_file():
            self.skipTest("framaleon-detector-test is not built")
        data = Path(__file__).resolve().parent / "data/detector"
        with tempfile.TemporaryDirectory() as temp:
            command = [str(tool)]
            for name in ("older", "old", "new", "generated"):
                path = Path(temp) / f"{name}.rgba"
                path.write_bytes(gzip.decompress((data / f"{name}.rgba.gz").read_bytes()))
                command += [str(path), "768", "432"]
            result = subprocess.run(command, capture_output=True, text=True, timeout=300)
        self.assertEqual(result.returncode, 0, result.stdout[-2000:] + result.stderr[-2000:])
        self.assertRegex(result.stdout, r"\d+ checks, 0 mismatches \(4 given frames\)")


ROOT = Path(__file__).resolve().parents[1]
LAVAPIPE_ICD = Path("/usr/share/vulkan/icd.d/lvp_icd.json")


def load_cli():
    import importlib.util
    spec = importlib.util.spec_from_file_location("framaleon_cli", ROOT / "framaleon.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class PlanTests(unittest.TestCase):
    """Sizes and encoder are checked together before anything runs."""

    @classmethod
    def setUpClass(cls):
        cls.cli = load_cli()

    def plan(self, *options):
        args = self.cli.build_parser().parse_args(["doctor", *options])
        return self.cli.resolve_plan(args), args

    def test_sharpen_levels(self):
        parser = self.cli.build_parser()
        level = lambda *extra: parser.parse_args(["run", "source.mp4", "-o", "output.mp4", *extra]).sharpen
        self.assertEqual(level(), 0.0)
        self.assertEqual([level("--sharpen", name) for name in ("off", "low", "medium", "high", "HIGH")],
                         [0.0, 0.3, 0.6, 1.0, 1.0])
        self.assertEqual(level("--sharpen", "0.45"), 0.45)
        for bad in ("max", "1.5", "-0.1"):
            with self.assertRaises(SystemExit):
                level("--sharpen", bad)

    def test_replay_defaults_match_release_rendering(self):
        parser = self.cli.build_parser()
        render = parser.parse_args(["run", "source.mp4", "-o", "output.mp4"])
        replay = parser.parse_args(["replay", "source.mp4", "--report", "replay.csv"])
        settings = ("max_gap", "sharpen", "hud", "motion_detail", "warp_sampler", "cut_mean")
        for setting in settings:
            with self.subTest(setting=setting):
                self.assertEqual(getattr(replay, setting), getattr(render, setting))

    @unittest.skipUnless(os.environ.get("FRAMALEON_TEST_GPU") == "1", "requires hardware Vulkan")
    def test_hud_history_survives_passthrough_and_resets_on_adjacent_cut(self):
        levels = (20, 20, 30, 40, 50, 50, 60, 180, 180, 190, 190, 200)
        raw = b"".join(bytes((level, level, level, 255)) * (128 * 72) for level in levels)
        env = dict(os.environ, FRAMALEON_PROFILE="1", FRAMALEON_HUD="1", FRAMALEON_FLOW_SIZE="64x36")
        with tempfile.TemporaryDirectory() as temp:
            report = Path(temp) / "hud-history.csv"
            command = [str(WORKER), "128", "72", "0", "4", "35", "rife", str(report)]
            result = subprocess.run(command, input=raw, stdout=subprocess.DEVNULL,
                                    stderr=subprocess.PIPE, env=env, timeout=60)
            self.assertEqual(result.returncode, 0, result.stderr.decode())
            with report.open() as stream:
                decisions = [(int(row["anchor_tick"]), int(row["hud_applied"]))
                             for row in csv.DictReader(stream) if int(row["generated"])]
        self.assertEqual(decisions, [(0, 0), (4, 1), (7, 0), (9, 1)])

    def test_old_option_names_still_work(self):
        args = self.cli.build_parser().parse_args(["run", "in.mp4", "-o", "out.mp4", "--flow-size", "balanced",
                                                   "--no-hud-net"])
        self.assertEqual((args.motion_detail, args.hud), ("medium", False))

    def test_sizes_resolve_independently_of_the_motion_detail(self):
        plan, args = self.plan("--size", "3840x2160", "--process-size", "1920x1080", "--upscale", "nis",
                               "--motion-detail", "high")
        self.assertEqual((plan.output, plan.processing, plan.upscale), ((3840, 2160), (1920, 1080), True))
        self.assertEqual((plan.flow, plan.padded), ((768, 432), (768, 448)))
        text = self.cli.describe_plan(plan, args)
        self.assertIn("Motion:      high: 768x432 (network 768x448)", text)
        self.assertIn("Upscaling:   NIS 2x, strength 0.35", text)
        plan, _ = self.plan("--size", "2560x1440", "--process-size", "2560x1440", "--motion-detail", "medium")
        self.assertEqual((plan.upscale, plan.flow), (False, (680, 384)))
        plan, args = self.plan("--capture", "--capture-size", "3840x2160", "--process-size", "1920x1080",
                               "--size", "3840x2160", "--motion-detail", "auto", "--sharpen", "medium")
        self.assertEqual((plan.input_size, plan.flow), ((3840, 2160), None))
        text = self.cli.describe_plan(plan, args)
        self.assertIn("scaled to 1920x1080", text)
        self.assertIn("upscaling and sharpening of both output frames included", text)
        plan, _ = self.plan("--capture", "--size", "3840x2160", "--process-size", "1920x1080")
        self.assertEqual(plan.input_size, (1920, 1080))   # capture defaults to the processing size

    def test_a_video_larger_than_the_default_output_is_pointed_out(self):
        with tempfile.TemporaryDirectory() as temp:
            for video, options, hint in (("2560x1440", (), "--size 2560x1440 keeps"), ("1920x1080", (), None),
                                         ("1280x720", (), None), ("2560x1440", ("--size", "2560x1440"), None),
                                         ("2560x1440", ("--size", "1280x720"), None)):
                with self.subTest(video=video, options=options):
                    clip = Path(temp) / f"{video}.mp4"
                    subprocess.run(["ffmpeg", "-v", "error", "-y", "-f", "lavfi", "-i", f"color=s={video}:d=0.1",
                                    "-c:v", "libx264", str(clip)], check=True)
                    plan, args = self.plan("--input", str(clip), *options)
                    text = self.cli.describe_plan(plan, args)
                    self.assertEqual("keeps its size" in text, bool(hint), text)
                    self.assertIn(hint or "", text)

    def test_unworkable_combinations_fail_before_anything_runs(self):
        cases = [
            (["--size", "3840x2160", "--process-size", "1280x720"], "more than 2x the processing size"),
            (["--size", "1920x1080", "--process-size", "2560x1440"], "smaller than the processing size"),
            (["--size", "3840x1600", "--process-size", "1920x1080"], "different aspect ratios"),
            (["--size", "4096x2160"], "larger than 3840x2160"),
            (["--size", "3840x2160", "--process-size", "3840x2400"], "larger than 3840x2160"),
            (["--upscale", "nis"], "--upscale applies when the output"),
            (["--size", "3840x2160", "--motion-detail", "64x36"], "more than 16x --motion-detail 64x36 per axis"),
            (["--size", "1280x720", "--process-size", "640x360", "--motion-detail", "high"],
             "--motion-detail high (768x432) is larger than the processing size 640x360"),
            (["--capture-size", "1920x1080"], "--capture-size applies to --capture"),
            (["--rate-control", "vbr"], "--rate-control vbr needs --bitrate"),
            (["--bitrate", "20"], "--bitrate applies to --rate-control vbr or cbr"),
            (["--rate-control", "cbr", "--bitrate", "20", "--qp", "20"], "--qp applies to --rate-control constqp"),
            (["--gpu-encode", "--encoder", "libx264"], "--gpu-encode needs an NVENC encoder"),
            (["--gpu-encode", "--fps", "30"], "--gpu-encode needs --fps 60 or 60000/1001"),
        ]
        with tempfile.TemporaryDirectory() as temp:
            source = Path(temp) / "in.mp4"
            source.write_bytes(b"")
            for options, message in cases:
                with self.subTest(options=options):
                    with self.assertRaises(RuntimeError) as raised:
                        self.plan(*options)
                    self.assertIn(message, str(raised.exception))
                    # The same through run: it stops before starting the decoder.
                    result = subprocess.run([sys.executable, str(ROOT / "framaleon.py"), "run", str(source), "-o",
                                             str(Path(temp) / "out.mp4"), *options], capture_output=True, text=True,
                                            timeout=60)
                    self.assertEqual(result.returncode, 1, result.stderr)
                    self.assertIn(message, result.stderr)
                    self.assertFalse((Path(temp) / "out.mp4").exists())

    @unittest.skipUnless(LAVAPIPE_ICD.is_file(), "Mesa lavapipe is not installed")
    def test_flow_sizes_match_the_rife_library(self):
        # Python's resolve_flow (for the plan) against rife::chooseFlowSize, which the worker uses.
        env = dict(os.environ, VK_DRIVER_FILES=str(LAVAPIPE_ICD), VK_ICD_FILENAMES=str(LAVAPIPE_ICD))
        for spec, width, height in [("low", 1920, 1080), ("medium", 1920, 1080), ("high", 2560, 1440),
                                    ("max", 3840, 2160), ("low", 3440, 1440), ("medium", 1280, 1024),
                                    ("high", 1366, 768), ("400", 1920, 1080), ("600x340", 1920, 1080)]:
            with self.subTest(spec=spec, frame=f"{width}x{height}"):
                (flow, padded) = self.cli.resolve_flow(spec, width, height)
                result = subprocess.run([str(ROOT / "build/framaleon-rife"), "stream", "--flow", spec,
                                         str(ROOT / "tests/data/rife-v4.6"), str(width), str(height)], input=b"",
                                        capture_output=True, env=env, timeout=120)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn(f"flow {flow[0]}x{flow[1]} (network {padded[0]}x{padded[1]})", result.stderr.decode())

    def test_worker_rejects_an_unknown_frame_format(self):
        with tempfile.TemporaryDirectory() as temp:
            command = [str(WORKER), "12", "12", "0", "4", "35", "repeat", str(Path(temp) / "r.csv"),
                       "yuv444", "24", "24", ".35", "nis"]
            result = subprocess.run(command, input=frame(15), capture_output=True, timeout=5)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"Unknown frame format", result.stderr)


class PathTests(unittest.TestCase):
    """Hardware decoding, NV12 input and direct encoding are on where they work, unless the user chose."""

    H264 = {"h264_nvenc": (4096, 4096, {"constqp", "vbr", "cbr"})}

    @classmethod
    def setUpClass(cls):
        cls.cli = load_cli()
        cls.temp = tempfile.TemporaryDirectory()
        cls.source = Path(cls.temp.name) / "in.mp4"
        cls.source.write_bytes(b"")

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def resolve(self, *options, decode=(True, ""), direct=(True, H264, None), nvidia=True):
        calls = []
        saved = self.cli.probe_cuda_decode, self.cli.probe_direct_nvenc, self.cli.try_encoder
        self.cli.try_encoder = lambda name, node: (nvidia, "")
        self.cli.probe_cuda_decode = lambda path, start=0: calls.append("decode") or decode
        self.cli.probe_direct_nvenc = lambda worker: calls.append("direct") or direct
        try:
            args = self.cli.build_parser().parse_args(["run", str(self.source), "-o", "out.mp4", *options])
            plan = self.cli.resolve_paths(args, self.cli.resolve_plan(args))
        finally:
            self.cli.probe_cuda_decode, self.cli.probe_direct_nvenc, self.cli.try_encoder = saved
        return args, plan, calls

    def test_all_on_when_supported(self):
        args, plan, calls = self.resolve()
        self.assertEqual((args.hwdecode, args.input_nv12, args.gpu_encode), (True, True, True))
        self.assertEqual(sorted(calls), ["decode", "direct"])
        text = self.cli.describe_plan(plan, args)
        self.assertIn("Decoding:    GPU (CUDA, --hwdecode)", text)
        self.assertIn("Transfer:    NV12 (--input-nv12) to the worker", text)
        self.assertIn("Encoder:     direct NVENC H.264 from GPU surfaces (--gpu-encode)", text)

    def test_fallbacks_say_why(self):
        H264 = self.H264
        cases = [
            ({"options": ("--fps", "30")}, "direct NVENC needs --fps 60 or 60000/1001"),
            ({"options": ("--encoder", "libx264")}, "libx264 is not an NVENC encoder"),
            ({"direct": (False, H264, None)}, "the Vulkan device cannot share memory with CUDA"),
            ({"direct": (True, {}, None)}, "this GPU's NVENC has no H264"),
            ({"direct": (False, {}, "no libnvidia-encode (NVIDIA driver)")}, "no libnvidia-encode"),
            ({"options": ("--rate-control", "cbr", "--bitrate", "9"),
              "direct": (True, {"h264_nvenc": (4096, 4096, {"constqp"})}, None)}, "NVENC has no cbr rate control"),
            ({"options": ("--size", "3840x2160"), "direct": (True, {"h264_nvenc": (2048, 2048, {"constqp"})}, None)},
             "NVENC encodes up to 2048x2048"),
        ]
        for case, reason in cases:
            with self.subTest(reason=reason):
                args, plan, _ = self.resolve(*case.get("options", ()), direct=case.get("direct", (True, H264, None)))
                self.assertEqual((args.gpu_encode, args.input_nv12), (False, True))
                self.assertIn(f"(auto: {reason}", self.cli.describe_plan(plan, args))
        args, plan, _ = self.resolve(decode=(False, "the GPU cannot decode this file (Hardware is lacking ...)"))
        self.assertFalse(args.hwdecode)
        self.assertIn("Decoding:    CPU (FFmpeg) (auto: the GPU cannot decode this file", self.cli.describe_plan(plan, args))

    def test_the_encoder_works_on_every_computer(self):
        none = (False, {}, "no CUDA driver")
        self.assertEqual(self.resolve()[0].encoder, "h264_nvenc")
        self.assertEqual(self.resolve(direct=none)[0].encoder, "h264_nvenc")   # FFmpeg's, as on Windows
        args, plan, _ = self.resolve(direct=none, nvidia=False)
        self.assertEqual(args.encoder, "libx264")
        self.assertIn("Encoder:     ffmpeg libx264, CRF 16 (auto: no CUDA driver)", self.cli.describe_plan(plan, args))
        self.assertEqual(self.resolve("--encoder", "hevc_nvenc", direct=none, nvidia=False)[0].encoder, "hevc_nvenc")

    def test_opt_outs_skip_the_probes(self):
        args, plan, calls = self.resolve("--no-hwdecode", "--no-gpu-encode", "--input-rgba")
        self.assertEqual((args.hwdecode, args.input_nv12, args.gpu_encode, calls), (False, False, False, []))
        self.assertIn("Transfer:    RGBA (--input-rgba)", self.cli.describe_plan(plan, args))
        args, _, calls = self.resolve("--input-rgba")
        self.assertEqual((args.gpu_encode, calls), (False, ["decode"]))   # direct NVENC needs NV12
        args, _, calls = self.resolve("--gpu-encode", "--hwdecode")
        self.assertEqual((args.hwdecode, args.input_nv12, args.gpu_encode, calls), (True, True, True, []))
        with self.assertRaises(RuntimeError) as raised:
            self.resolve("--gpu-encode", "--input-rgba")
        self.assertIn("--gpu-encode needs NV12 input", str(raised.exception))

    def test_capture_is_not_trial_decoded(self):
        args = self.cli.build_parser().parse_args(["doctor", "--capture", "--no-gpu-encode"])
        plan = self.cli.resolve_paths(args, self.cli.resolve_plan(args))
        self.assertEqual((args.hwdecode, args.input_nv12), (False, True))
        self.assertIn("(auto: capture input)", self.cli.describe_plan(plan, args))


class EncoderTests(unittest.TestCase):
    """Codec and rate control: FFmpeg's command for the pipe path, and the direct encoder's settings."""

    @classmethod
    def setUpClass(cls):
        cls.cli = load_cli()

    def args(self, *options):
        args = self.cli.build_parser().parse_args(["run", "in.mp4", "-o", "out.mp4", *options])
        self.cli.resolve_plan(args)
        return args

    def test_nvidia_command_is_unchanged(self):
        command = self.cli.encoder(self.args("--encoder", "h264_nvenc"), Path("out.mp4"), True)
        self.assertIn("-preset p4 -tune ll -rc constqp -qp 16 -movflags", " ".join(command))
        command = self.cli.encoder(self.args("--encoder", "libx264"), Path("out.mp4"), True)
        self.assertIn("-preset veryfast -crf 16 -threads 4 -movflags", " ".join(command))

    def test_rate_control_reaches_ffmpeg(self):
        command = " ".join(self.cli.encoder(self.args("--encoder", "hevc_nvenc", "--rate-control", "vbr",
                                                      "--bitrate", "40"), Path("out.mp4"), True))
        self.assertIn("-c:v hevc_nvenc", command)
        self.assertIn("-rc vbr -b:v 40000000 -maxrate 80000000 -bufsize 80000000", command)
        self.assertIn("-tag:v hvc1", command)
        command = " ".join(self.cli.encoder(self.args("--encoder", "h264_nvenc", "--rate-control", "cbr",
                                                      "--bitrate", "12.5"), Path("out.mp4"), True))
        self.assertIn("-rc cbr -b:v 12500000 -maxrate 12500000 -bufsize 12500000", command)
        command = " ".join(self.cli.encoder(self.args("--encoder", "libx264", "--qp", "20"), Path("out.mp4"), True))
        self.assertIn("-crf 20", command)

    def test_the_macs_encoder(self):
        command = " ".join(self.cli.encoder(self.args("--encoder", "h264_videotoolbox"), Path("out.mp4"), True))
        self.assertIn("-c:v h264_videotoolbox", command)
        self.assertIn("-bf 0 -q:v 69 -movflags", command)
        command = " ".join(self.cli.encoder(self.args("--encoder", "hevc_videotoolbox", "--rate-control", "vbr",
                                                      "--bitrate", "20"), Path("out.mp4"), True))
        self.assertIn("-b:v 20000000 -maxrate 40000000 -tag:v hvc1", command)
        command = " ".join(self.cli.encoder(self.args("--encoder", "h264_videotoolbox", "--rate-control", "cbr",
                                                      "--bitrate", "20"), Path("out.mp4"), True))
        self.assertIn("-b:v 20000000 -constant_bit_rate 1", command)
        self.assertEqual([self.cli.videotoolbox_quality(qp) for qp in (0, 16, 51)], [100, 69, 1])

    def test_direct_encoder_settings(self):
        args = self.args("--gpu-encode", "--encoder", "hevc_nvenc", "--rate-control", "cbr", "--bitrate", "30",
                         "--fps", "60")
        self.assertEqual(self.cli.rate_spec(args), "cbr:30000000")
        self.assertIn("-f hevc", " ".join(self.cli.direct_muxer(args, Path("out.mp4"))))
        args = self.args("--gpu-encode", "--encoder", "av1_nvenc", "--qp", "30", "--fps", "60")
        self.assertEqual(self.cli.rate_spec(args), "constqp:30")
        self.assertIn("-f obu", " ".join(self.cli.direct_muxer(args, Path("out.mp4"))))
        self.assertEqual(self.cli.rate_spec(self.args("--gpu-encode", "--fps", "60")), "constqp:16")

    def test_worker_rejects_bad_nvenc_settings(self):
        for codec, rate, message in (("vp9", None, b"Unknown NVENC codec vp9"),
                                     ("hevc", "vbr:12", b"Invalid NVENC rate control vbr:12"),
                                     ("h264", "constqp:60", b"Invalid NVENC rate control constqp:60")):
            with self.subTest(codec=codec, rate=rate), tempfile.TemporaryDirectory() as temp:
                env = dict(os.environ, FRAMALEON_DIRECT_NVENC="60/1", FRAMALEON_NVENC_CODEC=codec)
                if rate:
                    env["FRAMALEON_NVENC_RATE"] = rate
                command = [str(WORKER), "12", "12", "0", "4", "35", "repeat", str(Path(temp) / "r.csv"),
                           "nv12-in-out"]
                result = subprocess.run(command, input=b"", capture_output=True, env=env, timeout=5)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(message, result.stderr)


def nvenc_codecs():
    """The direct encoder's codecs on this machine (framaleon-worker nvenc-caps), or an empty set."""
    if not Path("/dev/nvidiactl").exists():
        return set()
    result = subprocess.run([str(WORKER), "nvenc-caps"], capture_output=True, text=True, timeout=60)
    return {line.split(":")[0].strip() for line in result.stdout.splitlines()[1:]
            if ": yes" in line and not line.strip().startswith("interop")}


class DirectEncodeTests(unittest.TestCase):
    """Direct NVENC end to end: RIFE frames encoded from GPU surfaces, also after upscaling."""

    @classmethod
    def setUpClass(cls):
        cls.codecs = nvenc_codecs()
        if not cls.codecs:
            raise unittest.SkipTest("no direct NVENC on this machine")
        cls.temp = tempfile.TemporaryDirectory()
        cls.source = Path(cls.temp.name) / "source.mp4"
        subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=1280x720:rate=30",
                        "-t", "1", "-c:v", "libx264", "-pix_fmt", "yuv420p", str(cls.source)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def render(self, name, *options):
        output = Path(self.temp.name) / f"{name}.mp4"
        result = subprocess.run([sys.executable, str(ROOT / "framaleon.py"), "run", str(self.source), "-o",
                                 str(output), "--seconds", "1", "--fps", "60", "--gpu-encode", "--sharpen", "0",
                                 *options], capture_output=True, text=True, timeout=300)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        probe = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-count_frames", "-show_entries",
                                "stream=codec_name,width,height,r_frame_rate,nb_read_frames,bit_rate",
                                "-of", "default=noprint_wrappers=1", str(output)], capture_output=True, text=True)
        return dict(line.split("=", 1) for line in probe.stdout.split())

    def test_hevc_vbr_after_nis_upscaling(self):
        if "HEVC" not in self.codecs:
            self.skipTest("no NVENC HEVC")
        stream = self.render("hevc", "--size", "2560x1440", "--process-size", "1280x720", "--upscale", "nis",
                             "--encoder", "hevc_nvenc", "--rate-control", "vbr", "--bitrate", "8")
        self.assertEqual((stream["codec_name"], stream["width"], stream["height"]), ("hevc", "2560", "1440"))
        self.assertEqual((stream["r_frame_rate"], stream["nb_read_frames"]), ("60/1", "60"))
        self.assertLess(int(stream["bit_rate"]), 16_000_000)

    def test_h264_cbr_native(self):
        stream = self.render("h264", "--size", "1280x720", "--rate-control", "cbr", "--bitrate", "6")
        self.assertEqual((stream["codec_name"], stream["width"], stream["height"]), ("h264", "1280", "720"))
        self.assertEqual(stream["nb_read_frames"], "60")
        self.assertLess(abs(int(stream["bit_rate"]) - 6_000_000), 1_500_000)

    def test_unsupported_codec_fails_clearly(self):
        if "AV1" in self.codecs:
            self.skipTest("this GPU's NVENC has AV1")
        output = Path(self.temp.name) / "av1.mp4"
        result = subprocess.run([sys.executable, str(ROOT / "framaleon.py"), "run", str(self.source), "-o",
                                 str(output), "--seconds", "1", "--fps", "60", "--gpu-encode", "--encoder",
                                 "av1_nvenc", "--size", "1280x720"], capture_output=True, text=True, timeout=300)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("NVENC cannot encode AV1", result.stderr)
        self.assertFalse(output.exists())


if __name__ == "__main__":
    unittest.main()
