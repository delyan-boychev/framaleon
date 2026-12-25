"""The clocks the live app follows (src/live/clock_model.h): build/framaleon-clock-test runs the checks."""
from pathlib import Path
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "build/framaleon-clock-test"


class ClockModelTests(unittest.TestCase):
    def test_clock_model(self):
        result = subprocess.run([str(TOOL)], capture_output=True, text=True, timeout=300)
        failed = [line for line in result.stdout.splitlines() if line.startswith("FAIL")]
        self.assertEqual(result.returncode, 0, "\n".join(failed) or result.stderr)
        self.assertIn("checks passed", result.stdout)


if __name__ == "__main__":
    unittest.main()
