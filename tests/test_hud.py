"""The HUD network on the GPU against its Python reference (tests/data/hud-loop).

The 14 frames are drawn by make_scene.py: a moving landscape with a HUD, a repeated frame and a cut. With them come
RIFE's motion, and the reference's hold weights for every pair and its last generated frame. Three cases share the
frames: a mask at the frame's size, a frame larger than the mask, and a looser hold.
"""
import gzip
import json
import math
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "build/framaleon-hudnet"
DATA = ROOT / "tests/data/hud-loop"
META = json.loads((DATA / "meta.json").read_text())
LAVAPIPE = Path("/usr/share/vulkan/icd.d/lvp_icd.json")


def fixture(name):
    return gzip.decompress((DATA / f"{name}.gz").read_bytes())


def half_floats(raw):
    return struct.unpack(f"<{len(raw) // 2}e", raw)


def run_loop(case, path=None, env=None):
    """The weights and composed frames of one case; None when the forced path cannot run on this device."""
    settings = META["cases"][case]
    # The reference warps with keys5.
    env = dict(os.environ, FRAMALEON_HUD_LOOSENESS=str(settings["looseness"]), FRAMALEON_WARP_SAMPLER="keys5",
               **(env or {}))
    if path:
        env["FRAMALEON_HUD_PATH"] = path
    with tempfile.TemporaryDirectory() as temp:
        directory = Path(temp)
        for name in ("frames.rgb", "flow.f16", "logit.f16"):
            (directory / name).write_bytes(fixture(name))
        result = subprocess.run([str(TOOL), str(settings["lines"]),
                                 *(str(META[key]) for key in ("width", "height", "net_width", "net_height", "frames")),
                                 str(directory), str(directory / "out")], env=env, capture_output=True, text=True)
        if result.returncode and path and "path needs" in result.stderr:
            return None
        if result.returncode:
            raise AssertionError(f"framaleon-hudnet failed: {result.stderr}")
        return (directory / "out.weight.f16").read_bytes(), (directory / "out.composed.rgba").read_bytes()


class HudReferenceTests(unittest.TestCase):
    env = None

    def check(self, case):
        weight, composed = run_loop(case, env=self.env)
        mine, reference = half_floats(weight), half_floats(fixture(f"{case}-weight.f16"))
        self.assertEqual(len(mine), len(reference))
        both = sum(a > 0.5 and b > 0.5 for a, b in zip(mine, reference))
        either = sum(a > 0.5 or b > 0.5 for a, b in zip(mine, reference))
        self.assertGreater(either, 0.005 * len(reference), "the fixture holds some HUD")
        self.assertGreaterEqual(both / either, 0.98)
        self.assertLess(sum(abs(a - b) for a, b in zip(mine, reference)) / len(mine), 0.001)

        pixels = META["width"] * META["height"]
        last, expected = composed[-pixels * 4:], fixture(f"{case}-last.rgb")
        differences = [abs(a - b) for c in range(3) for a, b in zip(last[c::4], expected[c::3])]
        psnr = 10 * math.log10(255 ** 2 * len(differences) / max(sum(d * d for d in differences), 1))
        self.assertGreaterEqual(psnr, 50)
        self.assertLess(sum(d > 2 for d in differences) / len(differences), 0.001)

    def test_mask_at_the_frame_size(self):
        self.check("equal")

    def test_frame_larger_than_the_mask(self):
        self.check("larger")

    def test_looser_hold(self):
        self.check("loose")


@unittest.skipUnless(LAVAPIPE.is_file(), "Mesa lavapipe is not installed")
class LavapipeHudReferenceTests(HudReferenceTests):
    env = {"VK_ICD_FILENAMES": str(LAVAPIPE), "FRAMALEON_ALLOW_SOFTWARE": "1"}


class HudPathTests(unittest.TestCase):
    def test_paths_agree(self):
        """The subgroup and shared-memory paths give the same bits, wherever a path can run."""
        shared = run_loop("equal", "shared")
        for path in ("native", "virtual"):
            with self.subTest(path=path):
                outputs = run_loop("equal", path)
                if outputs is None:
                    continue   # not on this device
                self.assertTrue(outputs == shared, "the outputs differ")


if __name__ == "__main__":
    unittest.main()
