"""RIFE on the GPU against ncnn's flow and mask for the same two frames (tests/data/rife46)."""
from array import array
import gzip
import hashlib
import json
import math
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "build/framaleon-rife"
MODEL = ROOT / "tests/data/rife-v4.6"
DATA = ROOT / "tests/data/rife46"
WIDTH, HEIGHT = 512, 288
PIXELS = WIDTH * HEIGHT


def fixture(name):
    return gzip.decompress((DATA / name).read_bytes())


def half_floats(raw):
    return struct.unpack(f"<{len(raw) // 2}e", raw)


def floats(path):
    values = array("f")
    values.frombytes(path.read_bytes())
    return values


def upscale2(rgba, width, height):
    """Nearest 2x upscale: area-downscaling the result by 2 gives back exactly `rgba`."""
    rows = []
    for y in range(height):
        row = rgba[y * width * 4:(y + 1) * width * 4]
        doubled = b"".join(row[x * 4:x * 4 + 4] * 2 for x in range(width))
        rows.append(doubled * 2)
    return b"".join(rows)


def sigmoid(x):
    return 1 / (1 + math.exp(-x))


class RifeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.first, cls.second = fixture("first.rgba.gz"), fixture("second.rgba.gz")
        flow = half_floats(fixture("flow.f16.gz"))   # [4][h][w]
        cls.reference_flow = [flow[c * PIXELS:(c + 1) * PIXELS] for c in range(4)]
        cls.reference_mask = half_floats(fixture("mask.f16.gz"))

    def interpolate(self, temp, first, second, width, height, model=MODEL):
        paths = [Path(temp) / name for name in ("first.rgba", "second.rgba")]
        for path, frame in zip(paths, (first, second)):
            path.write_bytes(frame)
        prefix = Path(temp) / "out"
        command = [str(TOOL), str(model), str(width), str(height), str(paths[0]), str(paths[1]), "0.5", str(prefix)]
        # The CPU reference below warps bilinearly (the default sharp5 is checked in SynthesisOptionTests).
        env = dict(os.environ, FRAMALEON_WARP_SAMPLER="bilinear")
        return subprocess.run(command, capture_output=True, text=True, timeout=60, env=env), prefix

    def assert_network_matches_reference(self, prefix):
        flow = floats(prefix.with_suffix(".flow"))   # [h][w][4]
        mask = floats(prefix.with_suffix(".mask"))
        self.assertEqual((len(flow), len(mask)), (PIXELS * 4, PIXELS))
        flow_errors = [abs(flow[i * 4 + c] - self.reference_flow[c][i]) for i in range(PIXELS) for c in range(4)]
        mask_errors = [abs(sigmoid(mask[i]) - sigmoid(self.reference_mask[i])) for i in range(PIXELS)]
        # FP16 activations against ncnn's FP32 CPU path; flow spans about -18..19 px on this pair.
        self.assertLess(sum(flow_errors) / len(flow_errors), 0.01)
        self.assertLess(max(flow_errors), 0.5)
        self.assertLess(sum(mask_errors) / len(mask_errors), 0.003)
        self.assertLess(max(mask_errors), 0.1)
        return flow, mask

    def test_network_matches_ncnn(self):
        with tempfile.TemporaryDirectory() as temp:
            result, prefix = self.interpolate(temp, self.first, self.second, WIDTH, HEIGHT)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assert_network_matches_reference(prefix)

    def test_network_matches_in_16_and_32_bits(self):
        flows = []
        for bits in ("16", "32"):
            with self.subTest(bits=bits), tempfile.TemporaryDirectory() as temp, \
                 mock.patch.dict(os.environ, FRAMALEON_RIFE_BITS=bits):
                result, prefix = self.interpolate(temp, self.first, self.second, WIDTH, HEIGHT)
                self.assertEqual(result.returncode, 0, result.stderr)
                flows.append(self.assert_network_matches_reference(prefix)[0])
        self.assertNotEqual(*flows)   # the choice does something

    def test_full_size_frame_is_warped_with_upscaled_motion(self):
        width, height = WIDTH * 2, HEIGHT * 2
        frames = [upscale2(frame, WIDTH, HEIGHT) for frame in (self.first, self.second)]
        with tempfile.TemporaryDirectory() as temp:
            result, prefix = self.interpolate(temp, *frames, width, height)
            self.assertEqual(result.returncode, 0, result.stderr)
            flow, mask = self.assert_network_matches_reference(prefix)
            output = prefix.with_suffix(".rgba").read_bytes()
        self.assertEqual(len(output), width * height * 4)

        def tap(d, size):
            # Network-size sample under output pixel d (half-pixel centres, clamped at the edges).
            f = (d + 0.5) / 2 - 0.5
            s = math.floor(f)
            f -= s
            if s < 0:
                return 0, 0.0
            if s >= size - 1:
                return size - 2, 1.0
            return s, f

        def warp(frame, x, y, dx, dy):
            sx, sy = x + dx, y + dy
            fx, fy = math.floor(sx), math.floor(sy)
            ax, ay = sx - fx, sy - fy
            xs = [min(max(v, 0), width - 1) for v in (fx, fx + 1)]
            ys = [min(max(v, 0), height - 1) for v in (fy, fy + 1)]
            texel = [[frame[(yy * width + xx) * 4:(yy * width + xx) * 4 + 3] for xx in xs] for yy in ys]
            return [((texel[0][0][c] * (1 - ax) + texel[0][1][c] * ax) * (1 - ay) +
                     (texel[1][0][c] * (1 - ax) + texel[1][1][c] * ax) * ay) for c in range(3)]

        errors = []
        for y in range(0, height, 7):
            for x in range(0, width, 5):
                x0, ax = tap(x, WIDTH)
                y0, ay = tap(y, HEIGHT)
                motion, blend = [0.0] * 4, 0.0
                for qy, wy in ((y0, 1 - ay), (y0 + 1, ay)):
                    for qx, wx in ((x0, 1 - ax), (x0 + 1, ax)):
                        i = min(qy, HEIGHT - 1) * WIDTH + min(qx, WIDTH - 1)
                        motion = [m + wx * wy * flow[i * 4 + c] * 2 for c, m in enumerate(motion)]
                        blend += wx * wy * sigmoid(mask[i])
                a = warp(frames[0], x, y, motion[0], motion[1])
                b = warp(frames[1], x, y, motion[2], motion[3])
                pixel = output[(y * width + x) * 4:(y * width + x) * 4 + 3]
                errors += [abs(pixel[c] - (a[c] * blend + b[c] * (1 - blend))) for c in range(3)]
        # Half a level from rounding, about as much from the GPU's filtering, and a few samples on a texel boundary.
        self.assertLess(sum(errors) / len(errors), 0.6)
        self.assertGreater(sum(e <= 1 for e in errors) / len(errors), 0.999)

    def test_missing_model_fails(self):
        with tempfile.TemporaryDirectory() as temp:
            result, _ = self.interpolate(temp, self.first, self.second, WIDTH, HEIGHT, model=Path(temp) / "none")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("framaleon-rife:", result.stderr)

    def test_short_frame_fails(self):
        with tempfile.TemporaryDirectory() as temp:
            result, _ = self.interpolate(temp, self.first[:-4], self.second, WIDTH, HEIGHT)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Cannot read", result.stderr)


# Larger frames, other flow sizes, the software rasterizer and per-device golden numbers.
DOCTOR = ROOT / "build/framaleon-doctor"
LAVAPIPE_ICD = Path("/usr/share/vulkan/icd.d/lvp_icd.json")
LAVAPIPE_ENV = {"VK_DRIVER_FILES": str(LAVAPIPE_ICD), "VK_ICD_FILENAMES": str(LAVAPIPE_ICD)}
GOLDEN = DATA / "golden.json"


def run_tool(arguments, env=None, stdin=None):
    import os
    environment = dict(os.environ, **(env or {}))
    return subprocess.run([str(TOOL)] + [str(a) for a in arguments], capture_output=True, env=environment,
                          input=stdin, timeout=600)


def noise(width, height, seed):
    import random
    return random.Random(seed).randbytes(width * height * 4)


def upscale(rgba, width, height, factor):
    """Nearest upscale by an integer factor: its area downscale by the same factor is exactly `rgba`."""
    rows = []
    for y in range(height):
        row = rgba[y * width * 4:(y + 1) * width * 4]
        rows.append(b"".join(row[x * 4:x * 4 + 4] * factor for x in range(width)) * factor)
    return b"".join(rows)


def box_filter(frame, width, height, flow_width, flow_height, x, y):
    """Area average of the frame under flow pixel (x, y), as downscale.comp computes it (in float64), RGB 0..1."""
    scale_x, scale_y = width / flow_width, height / flow_height
    low_x, low_y = x * scale_x, y * scale_y
    high_x, high_y = low_x + scale_x, low_y + scale_y
    total, sums = 0.0, [0.0, 0.0, 0.0]
    for sy in range(math.floor(low_y), math.ceil(high_y)):
        wy = max(0.0, min(high_y, sy + 1) - max(low_y, sy))
        row = min(sy, height - 1) * width
        for sx in range(math.floor(low_x), math.ceil(high_x)):
            w = wy * max(0.0, min(high_x, sx + 1) - max(low_x, sx))
            i = (row + min(sx, width - 1)) * 4
            for c in range(3):
                sums[c] += w * frame[i + c]
            total += w
    return [v / total / 255 for v in sums]


def samples(size, step):
    """Positions to check along an axis: a regular grid plus the edges and workgroup tile boundaries."""
    return sorted({*range(0, size, step), size - 1, 3, 4, 7, 8, 15, 16, 31, 32, 63, 64} & set(range(size)))


class LargeFrameTests(unittest.TestCase):
    """Native 1440p and 4K processing (frames more than 4x the flow size per axis) and padded flow sizes."""

    def interpolate(self, temp, frames, width, height, flow, env=None):
        paths = [Path(temp) / name for name in ("first.rgba", "second.rgba")]
        for path, frame in zip(paths, frames):
            path.write_bytes(frame)
        prefix = Path(temp) / "out"
        result = run_tool(["--flow", flow, MODEL, width, height, *paths, "0.5", prefix], env=env)
        self.assertEqual(result.returncode, 0, result.stderr)
        return prefix

    def test_downscale_matches_the_box_filter(self):
        # Frame, flow and padded network size, on both sides of the switch to larger downscale tiles.
        for width, height, flow, network in ((2560, 1440, (512, 288), (512, 288)), (3840, 2160, (512, 288), (512, 288)),
                                             (3840, 2160, (1024, 576), (1024, 576)),
                                             (2560, 1440, (680, 384), (704, 384))):
            with self.subTest(frame=f"{width}x{height}", flow=flow), tempfile.TemporaryDirectory() as temp:
                frame = noise(width, height, width)
                prefix = self.interpolate(temp, [frame, noise(width, height, 1)], width, height, f"{flow[0]}x{flow[1]}")
                small = prefix.with_suffix(".small").read_bytes()
                self.assertEqual(len(small), network[0] * network[1] * 8)
                self.assertEqual(prefix.with_suffix(".flow").stat().st_size, flow[0] * flow[1] * 16)

                def texel(x, y):
                    return small[(y * network[0] + x) * 8:(y * network[0] + x) * 8 + 8]

                errors = []
                for y in samples(flow[1], 13):
                    for x in samples(flow[0], 11):
                        gpu = struct.unpack("<4e", texel(x, y))[:3]
                        cpu = box_filter(frame, width, height, *flow, x, y)
                        errors += [abs(g - c) for g, c in zip(gpu, cpu)]
                # FP16 storage rounds values in 0..1 by at most 2^-12.
                self.assertLess(max(errors), 2.5e-4)
                self.assertLess(sum(errors) / len(errors), 1e-4)
                # Edge replicate: the padding repeats the last column and row.
                for y in range(network[1]):
                    for x in range(flow[0] if y < flow[1] else 0, network[0]):
                        self.assertEqual(texel(x, y), texel(min(x, flow[0] - 1), min(y, flow[1] - 1)))

    def test_1440p_frames_give_the_reference_motion(self):
        # 2560x1440 frames that are the fixture upscaled 5x: their area downscale is the fixture itself.
        frames = [upscale(fixture(name), WIDTH, HEIGHT, 5) for name in ("first.rgba.gz", "second.rgba.gz")]
        with tempfile.TemporaryDirectory() as temp:
            prefix = self.interpolate(temp, frames, WIDTH * 5, HEIGHT * 5, "low")
            errors = network_errors(prefix)
            self.assertEqual(prefix.with_suffix(".rgba").stat().st_size, WIDTH * 5 * HEIGHT * 5 * 4)
        # RifeTests' tolerances.
        self.assertLess(errors["flow_mean"], 0.01)
        self.assertLess(errors["flow_max"], 0.5)
        self.assertLess(errors["mask_mean"], 0.003)
        self.assertLess(errors["mask_max"], 0.1)

    def test_padded_network_matches_the_same_frame_padded_beforehand(self):
        # 496x280 frames are padded to 512x288 by repeating their edges, so frames padded beforehand must agree.
        # The limits for the picture were measured with keys5. sharp5 magnifies rounding a little more.
        env = {"FRAMALEON_WARP_SAMPLER": "keys5"}
        width, height = 496, 280
        crops = [b"".join(frame[y * WIDTH * 4:y * WIDTH * 4 + width * 4] for y in range(height))
                 for frame in (fixture("first.rgba.gz"), fixture("second.rgba.gz"))]

        def pad(crop):
            rows = [crop[y * width * 4:(y + 1) * width * 4] for y in range(height)]
            rows = [row + row[-4:] * (WIDTH - width) for row in rows]
            return b"".join(rows + rows[-1:] * (HEIGHT - height))

        with tempfile.TemporaryDirectory() as temp:
            padded = self.interpolate(temp, crops, width, height, f"{width}x{height}", env)
            outputs = {suffix: padded.with_suffix(suffix).read_bytes() for suffix in (".flow", ".mask", ".small", ".rgba")}
        with tempfile.TemporaryDirectory() as temp:
            whole = self.interpolate(temp, [pad(crop) for crop in crops], WIDTH, HEIGHT, "512x288", env)
            expected = {suffix: whole.with_suffix(suffix).read_bytes() for suffix in (".flow", ".mask", ".small", ".rgba")}
        self.assertEqual(outputs[".small"], expected[".small"])
        for suffix, size in ((".flow", 16), (".mask", 4)):
            cropped = b"".join(expected[suffix][y * WIDTH * size:(y * WIDTH + width) * size] for y in range(height))
            self.assertEqual(outputs[suffix], cropped, suffix)
        # The warps sample the same texels; only the normalised coordinates differ (frame height 280 vs 288).
        differences = [abs(outputs[".rgba"][(y * width + x) * 4 + c] - expected[".rgba"][(y * WIDTH + x) * 4 + c])
                       for y in range(height) for x in range(width) for c in range(3)]
        self.assertLessEqual(max(differences), 1)
        self.assertLess(sum(d > 0 for d in differences) / len(differences), 0.01)

    def test_flow_size_presets(self):
        # The presets are fixed numbers of rows, whatever the frame height.
        cases = {("low", 1920, 1080): "512x288 (network 512x288)",
                 ("medium", 1920, 1080): "680x384 (network 704x384)",
                 ("high", 1920, 1080): "768x432 (network 768x448)",
                 ("max", 1920, 1080): "1024x576 (network 1024x576)",
                 ("medium", 2560, 1440): "680x384 (network 704x384)",
                 ("high", 3840, 2160): "768x432 (network 768x448)",
                 ("max", 3840, 2160): "1024x576 (network 1024x576)",
                 ("low", 3440, 1440): "688x288 (network 704x288)",
                 ("432", 1920, 1080): "768x432 (network 768x448)",
                 ("600x340", 1920, 1080): "600x340 (network 608x352)"}
        for (spec, width, height), expected in cases.items():
            with self.subTest(spec=spec, frame=f"{width}x{height}"):
                result = run_tool(["stream", "--flow", spec, MODEL, width, height], stdin=b"")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn(f"flow {expected}", result.stderr.decode())

    def test_unusable_flow_sizes_fail(self):
        # auto is the worker's startup benchmark, not a size.
        for spec, message in (("fast", "Motion detail must be"), ("auto", "Motion detail must be"),
                              ("16x16", "outside 32..4096"), ("64x36", "at most 16x the flow size")):
            with self.subTest(spec=spec):
                result = run_tool(["stream", "--flow", spec, MODEL, 1920, 1080], stdin=b"")
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(message, result.stderr.decode())


def network_errors(prefix):
    """Mean and largest flow and mask errors against ncnn's reference, as RifeTests measures them."""
    reference_flow = half_floats(fixture("flow.f16.gz"))
    reference_mask = half_floats(fixture("mask.f16.gz"))
    flow, mask = floats(prefix.with_suffix(".flow")), floats(prefix.with_suffix(".mask"))
    flow_errors = [abs(flow[i * 4 + c] - reference_flow[c * PIXELS + i]) for i in range(PIXELS) for c in range(4)]
    mask_errors = [abs(sigmoid(mask[i]) - sigmoid(reference_mask[i])) for i in range(PIXELS)]
    return {"flow_mean": sum(flow_errors) / len(flow_errors), "flow_max": max(flow_errors),
            "mask_mean": sum(mask_errors) / len(mask_errors), "mask_max": max(mask_errors)}


def chosen_device(env=None):
    import os
    result = subprocess.run([str(DOCTOR)], capture_output=True, text=True, env=dict(os.environ, **(env or {})),
                            timeout=120)
    for line in result.stdout.splitlines():
        if "  <- chosen" in line:
            name = line.split("] ", 1)[1].split("  <- chosen")[0]
            for kind in ("discrete GPU", "integrated GPU", "virtual GPU", "CPU (software)", "other"):
                name = name.removesuffix(f" ({kind})")
            return name
    return None


def chosen_driver(env=None):
    """The Driver line of the chosen device's block in framaleon-doctor's report."""
    import os
    result = subprocess.run([str(DOCTOR)], capture_output=True, text=True, env=dict(os.environ, **(env or {})),
                            timeout=120)
    block = next((block for block in result.stdout.split("\nDevice ") if "<- Framaleon uses this one" in block), "")
    return next((line for line in block.splitlines() if line.strip().startswith("Driver:")), "")


class GoldenTests(unittest.TestCase):
    """The errors against ncnn may not grow by more than 5 % on the devices recorded in golden.json, in 16 and 32 bit."""

    def check(self, env=None):
        golden = json.loads(GOLDEN.read_text())
        device = chosen_device(env)
        device = device if device in golden else (device or "").split(" (")[0]
        if device not in golden:
            self.assertTrue(device, "the doctor names no chosen device")
            self.skipTest(f"no golden numbers for {device}")
        same_driver = golden[device]["driver"].split()[1] in chosen_driver(env)
        for bits in ("32", "16"):
            with self.subTest(bits=bits):
                errors, hashes = self.measure(dict(env or {}, FRAMALEON_RIFE_BITS=bits))
                for key, value in errors.items():
                    self.assertLessEqual(value, golden[device][bits][key] * 1.05 + 1e-6, f"{device} {key}")
                # With the driver they were recorded on, the outputs are the same bits: the kernels are unchanged.
                if same_driver:
                    for key, value in hashes.items():
                        self.assertEqual(value, golden[device][bits][key], f"{device} {key}")

    def measure(self, env):
        with tempfile.TemporaryDirectory() as temp:
            paths = [Path(temp) / name for name in ("first.rgba", "second.rgba")]
            for path, name in zip(paths, ("first.rgba.gz", "second.rgba.gz")):
                path.write_bytes(fixture(name))
            prefix = Path(temp) / "out"
            result = run_tool([MODEL, WIDTH, HEIGHT, *paths, "0.5", prefix], env=env)
            self.assertEqual(result.returncode, 0, result.stderr)
            errors = network_errors(prefix)
            hashes = {key: hashlib.sha256(prefix.with_suffix(suffix).read_bytes()).hexdigest()
                      for key, suffix in (("flow_sha256", ".flow"), ("rgba_sha256", ".rgba"))}
            # The bilinear warp has its own recorded output.
            bilinear = Path(temp) / "bilinear"
            result = run_tool([MODEL, WIDTH, HEIGHT, *paths, "0.5", bilinear],
                              env=dict(env, FRAMALEON_WARP_SAMPLER="bilinear"))
            self.assertEqual(result.returncode, 0, result.stderr)
            hashes["rgba_bilinear_sha256"] = hashlib.sha256(bilinear.with_suffix(".rgba").read_bytes()).hexdigest()
        return errors, hashes

    def test_default_device(self):
        self.check()

    @unittest.skipUnless(LAVAPIPE_ICD.is_file(), "Mesa lavapipe is not installed")
    def test_lavapipe(self):
        self.check(LAVAPIPE_ENV)


@unittest.skipUnless(LAVAPIPE_ICD.is_file(), "Mesa lavapipe is not installed")
class LavapipeRifeTests(RifeTests):
    """The same on Mesa's software device, which rounds and filters in its own way."""

    def interpolate(self, temp, first, second, width, height, model=MODEL):
        paths = [Path(temp) / name for name in ("first.rgba", "second.rgba")]
        for path, frame in zip(paths, (first, second)):
            path.write_bytes(frame)
        prefix = Path(temp) / "out"
        result = run_tool([model, width, height, *paths, "0.5", prefix],
                          env=dict(LAVAPIPE_ENV, FRAMALEON_WARP_SAMPLER="bilinear"))
        result.stdout, result.stderr = result.stdout.decode(), result.stderr.decode()
        return result, prefix


class DoctorTests(unittest.TestCase):
    def test_reports_the_chosen_device(self):
        result = subprocess.run([str(DOCTOR)], capture_output=True, text=True, timeout=120)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("<- chosen", result.stdout)
        self.assertIn("<- Framaleon uses this one", result.stdout)
        self.assertIn("Framaleon Vulkan context on the chosen device: created", result.stdout)

    @unittest.skipUnless(LAVAPIPE_ICD.is_file(), "Mesa lavapipe is not installed")
    def test_software_device_is_marked(self):
        result = subprocess.run([str(DOCTOR)], capture_output=True, text=True, timeout=120,
                                env=dict(os.environ, **LAVAPIPE_ENV))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("llvmpipe", result.stdout)
        self.assertIn("software device: framaleon.py run refuses it", result.stdout)
        # lavapipe's subgroups of 8: the HUD network runs on its shared-memory path.
        self.assertIn("[yes] HUD protection (--hud): shared path", result.stdout)


WORKER = ROOT / "build/framaleon-worker"


class AutoFlowTests(unittest.TestCase):
    """--flow-size auto times the presets and takes the largest that uses at most 75 % of the time there is."""

    def auto(self, width, height, fps, *extra, env=None):
        result = subprocess.run([str(WORKER), "auto-flow", str(width), str(height), str(fps), *extra],
                                capture_output=True, text=True, env=dict(os.environ, **(env or {})), timeout=600)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result.stdout

    @unittest.skipUnless(LAVAPIPE_ICD.is_file(), "Mesa lavapipe is not installed")
    def test_nothing_fits_falls_back_to_low(self):
        # 240 fps leaves 6.25 ms per pair: far less than RIFE takes on the CPU, so only low is measured.
        report = self.auto(1024, 576, 240, env=LAVAPIPE_ENV)
        self.assertIn("budget 8.33 ms per frame pair, limit 6.25 ms (75 %); measured low 512x288", report)
        self.assertIn("(nothing fits: the smallest preset)", report)
        self.assertIn("Chosen: low 512x288", report)
        self.assertNotIn("medium", report)

    def test_a_long_budget_picks_max(self):
        if "CPU (software)" in subprocess.run([str(DOCTOR)], capture_output=True, text=True).stdout.split("<- chosen")[0]:
            self.skipTest("the default device is a software rasterizer")
        # 1 fps: 2 s per pair, so every preset fits; each is measured, smallest first.
        report = self.auto(1920, 1080, 1)
        measured = next(line for line in report.splitlines() if line.startswith("budget"))
        positions = [measured.index(f"{name} {size}") for name, size in (
            ("low", "512x288"), ("medium", "680x384"), ("high", "768x432"), ("max", "1024x576"))]
        self.assertEqual(positions, sorted(positions))
        self.assertIn("Chosen: max 1024x576", report)

    def test_presets_larger_than_the_frame_are_left_out(self):
        if "CPU (software)" in subprocess.run([str(DOCTOR)], capture_output=True, text=True).stdout.split("<- chosen")[0]:
            self.skipTest("the default device is a software rasterizer")
        report = self.auto(640, 400, 1)
        self.assertIn("measured low 464x288", report)
        self.assertIn("medium 616x384", report)
        self.assertNotIn("high", report)
        self.assertIn("Chosen: medium 616x384", report)

    @unittest.skipUnless(LAVAPIPE_ICD.is_file(), "Mesa lavapipe is not installed")
    def test_upscaling_and_sharpening_are_timed(self):
        report = self.auto(640, 360, 240, "upscale=1280x720:nis:0.35", "sharpen=0.35", env=LAVAPIPE_ENV)
        self.assertIn("Frames: 640x360 at 240 fps, upscaled to 1280x720, sharpened", report)
        self.assertIn("Chosen: low 512x288", report)

    def test_invalid_option_fails(self):
        for option in ("upscale=1280x720:bicubic:1", "upscale=1280x720", "sharpen=2", "hud"):
            result = subprocess.run([str(WORKER), "auto-flow", "640", "360", "60", option], capture_output=True,
                                    text=True)
            self.assertNotEqual(result.returncode, 0, option)
            self.assertIn("usage: framaleon-worker auto-flow", result.stderr, option)

    def test_invalid_rate_fails(self):
        result = subprocess.run([str(WORKER), "auto-flow", "1920", "1080", "0"], capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Invalid frame rate", result.stderr)


def keys_kernel(x, a):
    """Keys' cubic convolution kernel (a = -0.5: Catmull-Rom)."""
    x = abs(x)
    if x <= 1:
        return (a + 2) * x ** 3 - (a + 3) * x ** 2 + 1
    return a * x ** 3 - 5 * a * x ** 2 + 8 * a * x - 4 * a if x < 2 else 0.0


class SynthesisOptionTests(unittest.TestCase):
    """The ways to sample the warped frames against the same maths on the CPU, with the flow and mask of the GPU.
    The frames show a textured box that moves against its background."""
    WIDTH, HEIGHT, FLOW_WIDTH, FLOW_HEIGHT = 544, 304, 136, 76

    @classmethod
    def setUpClass(cls):
        def scene(shift_bg, box_x, box_y):
            pixels = bytearray(cls.WIDTH * cls.HEIGHT * 4)
            for y in range(cls.HEIGHT):
                for x in range(cls.WIDTH):
                    u = x - box_x
                    v = y - box_y
                    if 0 <= u < 150 and 0 <= v < 90:
                        rgb = (200 + 45 * math.sin(0.31 * u) * math.cos(0.27 * v), 170 + 60 * math.sin(0.19 * v),
                               40 + 30 * math.cos(0.23 * u + 0.11 * v))
                    else:
                        bx = x + shift_bg
                        rgb = (90 + 50 * math.sin(0.11 * bx + 0.07 * y) + 30 * math.sin(0.23 * y - 0.05 * bx),
                               80 + 45 * math.cos(0.09 * bx - 0.13 * y), 120 + 60 * math.sin(0.17 * bx) * math.cos(0.05 * y))
                    i = (y * cls.WIDTH + x) * 4
                    pixels[i:i + 4] = bytes([max(0, min(255, round(c))) for c in rgb] + [255])
            return bytes(pixels)

        # Background moves 12 px left, the box 16 px right and 8 px down.
        cls.frames = [scene(6, 190, 100), scene(-6, 206, 108)]
        cls.temp = tempfile.TemporaryDirectory()
        cls.paths = [Path(cls.temp.name) / name for name in ("first.rgba", "second.rgba")]
        for path, frame in zip(cls.paths, cls.frames):
            path.write_bytes(frame)
        cls.outputs = {}

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def output(self, sampler, time="0.5"):
        """The GPU frame, flow and mask logits with this sampler (one tool run per sampler and time)."""
        if (sampler, time) not in self.outputs:
            prefix = Path(self.temp.name) / f"{sampler}-{time.replace('.', '_')}"
            result = run_tool(["--flow", f"{self.FLOW_WIDTH}x{self.FLOW_HEIGHT}", MODEL, self.WIDTH, self.HEIGHT,
                               *self.paths, time, prefix], env={"FRAMALEON_WARP_SAMPLER": sampler})
            self.assertEqual(result.returncode, 0, result.stderr.decode())
            self.outputs[sampler, time] = (prefix.with_suffix(".rgba").read_bytes(), floats(prefix.with_suffix(".flow")),
                                     floats(prefix.with_suffix(".mask")))
        return self.outputs[sampler, time]

    def texel(self, frame, x, y):
        x, y = min(max(x, 0), self.WIDTH - 1), min(max(y, 0), self.HEIGHT - 1)
        i = (y * self.WIDTH + x) * 4
        return [frame[i + c] / 255 for c in range(3)]

    def bilinear(self, frame, x, y):
        fx, fy = math.floor(x), math.floor(y)
        ax, ay = x - fx, y - fy
        t = [[self.texel(frame, fx + i, fy + j) for i in (0, 1)] for j in (0, 1)]
        return [(t[0][0][c] * (1 - ax) + t[0][1][c] * ax) * (1 - ay) + (t[1][0][c] * (1 - ax) + t[1][1][c] * ax) * ay
                for c in range(3)]

    def cubic(self, frame, x, y, a, clamp):
        fx, fy = math.floor(x), math.floor(y)
        result, low, high = [0.0] * 3, [1.0] * 3, [0.0] * 3
        for j in range(-1, 3):
            for i in range(-1, 3):
                w = keys_kernel(x - (fx + i), a) * keys_kernel(y - (fy + j), a)
                t = self.texel(frame, fx + i, fy + j)
                result = [r + w * v for r, v in zip(result, t)]
                if i in (0, 1) and j in (0, 1):
                    low, high = [min(l, v) for l, v in zip(low, t)], [max(h, v) for h, v in zip(high, t)]
        return [min(max(r, l), h) for r, l, h in zip(result, low, high)] if clamp else result

    def cubic5(self, frame, x, y, a):
        """The 5-fetch approximation: the 9-tap bilinear form of the cubic without its corner taps, renormalised,
        clamped to the 2x2 nearest texels."""
        fx, fy = math.floor(x), math.floor(y)
        wx = [keys_kernel(x - (fx + i), a) for i in range(-1, 3)]
        wy = [keys_kernel(y - (fy + j), a) for j in range(-1, 3)]
        w12x, w12y = wx[1] + wx[2], wy[1] + wy[2]
        m12x, m12y = fx + wx[2] / w12x, fy + wy[2] / w12y
        taps = [((m12x, fy - 1), w12x * wy[0]), ((fx - 1, m12y), wx[0] * w12y), ((m12x, m12y), w12x * w12y),
                ((fx + 2, m12y), wx[3] * w12y), ((m12x, fy + 2), w12x * wy[3])]
        total = sum(w for _, w in taps)
        result = [sum(w * self.bilinear(frame, *at)[c] for at, w in taps) / total for c in range(3)]
        near = [self.texel(frame, fx + i, fy + j) for i in (0, 1) for j in (0, 1)]
        return [min(max(r, min(t[c] for t in near)), max(t[c] for t in near)) for c, r in enumerate(result)]

    def warp(self, sampler, frame, x, y):
        if sampler == "bilinear":
            return self.bilinear(frame, x, y)
        a = {"keys": -0.75, "keys5": -0.75, "sharp5": -1.5}.get(sampler, -0.5)
        if sampler.endswith("5"):
            return self.cubic5(frame, x, y, a)
        return self.cubic(frame, x, y, a, sampler != "catmull-noclamp")

    def reference(self, sampler, flow, mask, x, y, moved=(1, 1)):
        """synthesize.comp for output pixel (x, y), RGB 0..1, without overlay or hold. moved: scale0 and scale1."""
        scale = (self.FLOW_WIDTH / self.WIDTH, self.FLOW_HEIGHT / self.HEIGHT)

        def tap(d, ratio, size):
            f = (d + 0.5) * ratio - 0.5
            s = math.floor(f)
            f -= s
            if s < 0:
                return 0, 0.0
            if s >= size - 1:
                return size - 2, 1.0
            return s, f

        x0, ax = tap(x, scale[0], self.FLOW_WIDTH)
        y0, ay = tap(y, scale[1], self.FLOW_HEIGHT)
        taps = []
        for j in range(4):
            qx, qy = min(x0 + (j & 1), self.FLOW_WIDTH - 1), min(y0 + (j >> 1), self.FLOW_HEIGHT - 1)
            i = qy * self.FLOW_WIDTH + qx
            vector = [flow[i * 4 + c] / scale[c % 2] for c in range(4)]
            weight = (ax if j & 1 else 1 - ax) * (ay if j >> 1 else 1 - ay)
            taps.append((vector, sigmoid(mask[i]), weight, qx, qy))
        weights = [t[2] for t in taps]
        total = sum(weights)
        motion = [sum(w * t[0][c] for w, t in zip(weights, taps)) / total * moved[c // 2] for c in range(4)]
        blend = sum(w * t[1] for w, t in zip(weights, taps)) / total
        a = self.warp(sampler, self.frames[0], x + motion[0], y + motion[1])
        b = self.warp(sampler, self.frames[1], x + motion[2], y + motion[3])
        return [min(max(p * blend + q * (1 - blend), 0.0), 1.0) for p, q in zip(a, b)]   # the RGBA8 store clamps

    def positions(self):
        """Every 4th pixel around the box's edges (its path from frame to frame plus a margin), every 9th elsewhere."""
        near = [(x, y) for y in range(84, 216, 2) for x in range(176, 384, 3)
                if not (206 < x < 350 and 116 < y < 192)]
        return near + [(x, y) for y in range(0, self.HEIGHT, 9) for x in range(0, self.WIDTH, 9)]

    def errors(self, sampler, against=None, time="0.5", moved=(1, 1)):
        frame, flow, mask = self.output(sampler, time)
        result = []
        for x, y in self.positions():
            reference = self.reference(against or sampler, flow, mask, x, y, moved)
            i = (y * self.WIDTH + x) * 4
            result += [abs(frame[i + c] - reference[c] * 255) for c in range(3)]
        return result

    def test_cubic_warp_samplers_match_the_reference(self):
        for sampler in ("catmull", "keys", "catmull-noclamp"):
            with self.subTest(sampler=sampler):
                errors = self.errors(sampler)
                # Exact taps in float32: only the 8-bit output rounding (half a level) and float noise.
                self.assertLess(max(errors), 0.75)
                self.assertLess(sum(errors) / len(errors), 0.3)

    def test_five_fetch_samplers_match_the_reference(self):
        # The software driver rounds every fetch to 8 bits.
        level = 2 if (chosen_device() or "").startswith("llvmpipe") else 1
        for sampler in ("catmull5", "keys5", "sharp5"):
            with self.subTest(sampler=sampler):
                errors = self.errors(sampler)
                # Bilinear fetches with 8-bit sub-texel weights, as in the bilinear warp test.
                self.assertLess(sum(errors) / len(errors), 0.6)
                self.assertGreater(sum(e <= level for e in errors) / len(errors), 0.995)
                if sampler == "sharp5":
                    continue   # its corner taps are not that small
                # Against the exact cubic: the corner taps it leaves out are small.
                exact = self.errors(sampler, against=sampler[:-1])
                self.assertLess(sum(exact) / len(exact), 0.6)

    def test_frames_that_share_an_estimate_move_by_their_own_time(self):
        self.assertEqual(self.output("sharp5", "0.5@0.5")[0], self.output("sharp5")[0])
        for time, moved in (("0.333333@0.5", (2 / 3, 4 / 3)), ("0.666667@0.5", (4 / 3, 2 / 3))):
            with self.subTest(time=time):
                self.assertEqual(self.output("catmull", time)[1:], self.output("catmull")[1:])   # the same motion
                errors = self.errors("catmull", time=time, moved=moved)
                self.assertLess(max(errors), 0.75)
                self.assertLess(sum(errors) / len(errors), 0.3)

    def test_clamp_and_sampler_change_the_output(self):
        # These frames need the clamp: without it the reference no longer matches.
        _, flow, mask = self.output("catmull")
        ringing = sum(max(abs(p - q) for p, q in zip(self.reference("catmull", flow, mask, x, y),
                                                      self.reference("catmull-noclamp", flow, mask, x, y)))
                      > 2 / 255 for x, y in self.positions())
        self.assertGreater(ringing, 20)
        self.assertGreater(max(self.errors("catmull", against="catmull-noclamp")), 2)
        self.assertNotEqual(self.output("catmull")[0], self.output("bilinear")[0])
        self.assertNotEqual(self.output("keys")[0], self.output("catmull")[0])

    def test_sharp5_keeps_more_of_fine_stripes(self):
        """Stripes of 3 pixels moved by half a pixel: what is left of their contrast. More than all would be ringing."""
        stripes = bytes(round(128 + 100 * math.cos(2 * math.pi * x / 3)) if c < 3 else 255
                        for _ in range(self.HEIGHT) for x in range(self.WIDTH) for c in range(4))

        def contrast(sampler, shift):
            row = [self.warp(sampler, stripes, x + shift, 8)[0] for x in range(30, 60)]
            return max(row) - min(row)

        whole = contrast("bilinear", 0)
        kept = [contrast(sampler, 0.5) / whole for sampler in ("bilinear", "keys5", "sharp5")]
        self.assertLess(kept[0], kept[1])
        self.assertLess(kept[1], kept[2])
        self.assertLessEqual(kept[2], 1)

    def test_default_is_sharp5(self):
        prefix = Path(self.temp.name) / "default"
        result = run_tool(["--flow", f"{self.FLOW_WIDTH}x{self.FLOW_HEIGHT}", MODEL, self.WIDTH, self.HEIGHT,
                           *self.paths, "0.5", prefix])
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(prefix.with_suffix(".rgba").read_bytes(), self.output("sharp5")[0])
        self.assertNotEqual(self.output("keys5")[0], self.output("sharp5")[0])

    def test_invalid_name_fails(self):
        with tempfile.TemporaryDirectory() as temp:
            result = run_tool([MODEL, self.WIDTH, self.HEIGHT, *self.paths, "0.5", Path(temp) / "out"],
                              env={"FRAMALEON_WARP_SAMPLER": "lanczos"})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("lanczos", result.stderr.decode())

if __name__ == "__main__":
    unittest.main()
