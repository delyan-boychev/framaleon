"""The kernels RIFE picks from at startup must all give the same bits (FRAMALEON_RIFE_KERNELS forces one)."""
from concurrent.futures import ThreadPoolExecutor
import gzip
from itertools import product
import os
from pathlib import Path
import random
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "build/framaleon-rife"
MODEL = ROOT / "tests/data/rife-v4.6"
DATA = ROOT / "tests/data/rife46"
WIDTH, HEIGHT = 512, 288
OPTIONS = 5   # the most any layer has; a layer with fewer uses its last one


class KernelTests(unittest.TestCase):
    def outputs(self, temp, name, flow, bits, option):
        prefix = Path(temp) / f"{name}-{flow}-{bits}-{option}"
        env = dict(os.environ, FRAMALEON_RIFE_BITS=bits)
        env.pop("FRAMALEON_RIFE_KERNELS", None)
        if option is not None:
            env["FRAMALEON_RIFE_KERNELS"] = str(option)
        result = subprocess.run([str(TOOL), "--flow", flow, str(MODEL), str(WIDTH), str(HEIGHT),
                                 str(Path(temp) / f"{name}.0"), str(Path(temp) / f"{name}.1"), "0.5", str(prefix)],
                                capture_output=True, text=True, timeout=300, env=env)
        self.assertEqual(result.returncode, 0, result.stderr)
        return [prefix.with_suffix(suffix).read_bytes() for suffix in (".flow", ".mask", ".rgba")]

    def test_all_kernels_give_the_same_bits(self):
        first, second = (gzip.decompress((DATA / f"{name}.rgba.gz").read_bytes()) for name in ("first", "second"))
        noise = random.Random(4).randbytes(WIDTH * HEIGHT * 4)
        black, white = (bytes([value] * 3 + [255]) * (WIDTH * HEIGHT) for value in (0, 255))
        pairs = {"motion": (first, second), "backwards": (second, first), "still": (first, first),
                 "cut": (first, noise), "flash": (black, white)}
        with tempfile.TemporaryDirectory() as temp, ThreadPoolExecutor(2) as pool:
            for name, frames in pairs.items():
                for index, frame in enumerate(frames):
                    (Path(temp) / f"{name}.{index}").write_bytes(frame)
            # 360x200 is padded, and its tiles do not fill the workgroups.
            for name, flow, bits in product(pairs, ("360x200", "768x432"), ("16", "32")):
                runs = list(pool.map(lambda option: self.outputs(temp, name, flow, bits, option),
                                     [None, *range(OPTIONS)]))
                case = f"{name} at {flow} in {bits} bit"
                for option, run in enumerate(runs[1:]):
                    for kind, expected, actual in zip(("flow", "mask", "picture"), runs[1], run):
                        self.assertTrue(expected == actual, f"{case}: the {kind} of option {option} differs")
                self.assertTrue(runs[0] == runs[1], f"{case}: the picked kernels differ from the default")


if __name__ == "__main__":
    unittest.main()
