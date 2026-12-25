"""Other graphics cards: the startup checks, the doctor's report of them, and the choice between several."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
WORKER = ROOT / "build/framaleon-worker"
DOCTOR = ROOT / "build/framaleon-doctor"
LIVE = ROOT / "build/framaleon-live"
LAVAPIPE_ICD = Path("/usr/share/vulkan/icd.d/lvp_icd.json")


def lavapipe_env(**extra):
    env = {k: v for k, v in os.environ.items() if not k.startswith("FRAMALEON_")}
    env.update(VK_DRIVER_FILES=str(LAVAPIPE_ICD), FRAMALEON_ALLOW_SOFTWARE="1", **extra)
    return env


class VersionTests(unittest.TestCase):
    def test_every_program_says_the_same_version(self):
        def output(*command):
            return subprocess.run(command, capture_output=True, text=True, timeout=60).stdout
        version = output(sys.executable, str(ROOT / "framaleon.py"), "--version").split()[-1]
        self.assertRegex(version, r"^\d+\.\d+\.\d+(-dev)?$")
        self.assertEqual(output(str(DOCTOR)).splitlines()[0], f"Framaleon {version}")
        if LIVE.is_file():
            self.assertTrue(output(str(LIVE), "--version").startswith(f"framaleon-live {version} ("))
        self.assertIn(f"## {version.removesuffix('-dev')} ", (ROOT / "CHANGELOG.md").read_text())


@unittest.skipUnless(LAVAPIPE_ICD.is_file(), "Mesa lavapipe is not installed")
class PortabilityTests(unittest.TestCase):
    def run_rife(self, **extra):
        frame = bytes((40, 80, 120, 255)) * (128 * 72)
        with tempfile.TemporaryDirectory() as temp:
            command = [str(WORKER), "128", "72", "0", "4", "35", "rife", str(Path(temp) / "cadence.csv")]
            return subprocess.run(command, input=frame * 4, capture_output=True, env=lavapipe_env(**extra), timeout=300)

    def test_worker_reports_its_memory_estimate(self):
        result = self.run_rife()
        stderr = result.stderr.decode()
        self.assertEqual(result.returncode, 0, stderr)
        self.assertIn("Framaleon VRAM estimate:", stderr)
        self.assertIn("Framaleon VRAM allocated:", stderr)

    def test_worker_stops_before_allocating_when_memory_is_short(self):
        result = self.run_rife(FRAMALEON_VRAM_FREE_MIB="1")
        stderr = result.stderr.decode()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Not enough free GPU memory", stderr)
        self.assertIn("FRAMALEON_VRAM_CHECK=0", stderr)
        self.assertNotIn("Framaleon VRAM allocated:", stderr)
        # The check can be overridden.
        result = self.run_rife(FRAMALEON_VRAM_FREE_MIB="1", FRAMALEON_VRAM_CHECK="0")
        self.assertEqual(result.returncode, 0, result.stderr.decode())

    def test_doctor_prints_the_startup_check_and_memory(self):
        result = subprocess.run([str(DOCTOR)], capture_output=True, text=True, env=lavapipe_env(), timeout=120)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("Startup check (4K, RIFE, HUD network, NV12, NIS", result.stdout)
        self.assertIn("[yes] everything Framaleon uses", result.stdout)
        self.assertIn("maxComputeWorkGroupSize[0]", result.stdout)
        self.assertIn("needs 21776: NIS upscaling", result.stdout)
        self.assertRegex(result.stdout, r"1080p +flow 288: +\d+ MiB +flow 432: +\d+ MiB +flow 576: +\d+ MiB")


class GpuChoiceTests(unittest.TestCase):
    """Which graphics card is used: the rules on made-up cards, and the real ones of this computer."""

    def test_rules(self):
        result = subprocess.run([str(ROOT / "build/framaleon-device-test")], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout)

    def cards(self):
        """(name, UUID) of a real card and of Mesa's software device."""
        self.env = {k: v for k, v in os.environ.items() if not k.startswith(("FRAMALEON_", "VK_"))}
        self.env["FRAMALEON_ALLOW_SOFTWARE"] = "1"
        report = subprocess.run([str(DOCTOR)], capture_output=True, text=True, env=self.env, timeout=120).stdout
        found = re.findall(r"^  \[\d+\] (.+) \((.+ GPU|CPU \(software\))\).*\n +UUID (\w+)", report, re.M)
        software = [(name, uuid) for name, kind, uuid in found if "software" in kind]
        real = [(name, uuid) for name, kind, uuid in found if "software" not in kind]
        if not software or len(real) != 1:
            self.skipTest("needs one graphics card and Mesa lavapipe")
        return real[0], software[0]

    def live(self, *options, config="overlay.level=2\n"):
        """Starts the live app off screen. Returns the card it used, its messages, and the settings file."""
        with tempfile.TemporaryDirectory() as temp:
            settings = Path(temp) / "live.cfg"
            settings.write_text(config)
            result = subprocess.run([str(LIVE), "--pattern", "--render-to", "none", "--render-size", "640x360",
                                     "--seconds", "0.5", "--config", str(settings), *options],
                                    capture_output=True, text=True, env=self.env, timeout=120)
            used = re.search(r"^Framaleon live: (.+), present queue", result.stderr, re.M)
            return used and used[1], result, settings.read_text()

    @unittest.skipUnless(LIVE.is_file(), "framaleon-live is not built")
    def test_live_app(self):
        (card, uuid), (software, software_uuid) = self.cards()
        self.assertEqual(self.live()[0], card)
        for options in (["--gpu", software[:6]], ["--gpu", software_uuid]):
            self.assertEqual(self.live(*options)[0], software)
        saved = f"gpu.name={software}\ngpu.uuid={software_uuid}\n"
        self.assertEqual(self.live(config=saved)[0], software)
        self.assertEqual(self.live("--gpu", card, config=saved)[0], card)
        self.assertEqual(self.live(config=f"gpu.name={software}\ngpu.uuid=00ff\n")[0], software)

    @unittest.skipUnless(LIVE.is_file(), "framaleon-live is not built")
    def test_a_card_that_is_gone(self):
        (card, _), _ = self.cards()
        gone = "gpu.name=AMD Radeon RX 7800 XT\ngpu.uuid=00ff\n"
        used, result, settings = self.live(config=gone)
        self.assertEqual((used, settings), (card, gone))   # the choice is kept for when the card is back
        self.assertIn(f"Graphics card not found: AMD Radeon RX 7800 XT. Using {card}.", result.stderr)
        used, result, _ = self.live("--gpu", "Radeon")
        self.assertIsNone(used)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(f'No graphics card fits --gpu "Radeon". The cards are:\n  {card}', result.stderr)

    def test_video_files_and_doctor(self):
        (card, _), (software, _) = self.cards()
        cli = [sys.executable, str(ROOT / "framaleon.py")]
        with tempfile.TemporaryDirectory() as temp:
            clip = Path(temp) / "in.mkv"
            subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=s=320x180:r=30:d=0.2", "-c:v", "ffv1",
                            str(clip)], check=True)
            for name in (card, software):
                result = subprocess.run([*cli, "run", str(clip), "--gpu", name[:12], "--size", "320x180", "--seconds", "0.2",
                                         "--motion-detail", "320x180",
                                         "--encoder", "libx264", "-o", str(Path(temp) / f"{name[:4]}.mp4")],
                                        capture_output=True, text=True, env=self.env, timeout=120)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn(f"Framaleon Vulkan device: {name}", result.stderr + result.stdout)
        report = subprocess.run([*cli, "doctor", "--gpu", "llvm"], capture_output=True, text=True, env=self.env, timeout=120)
        self.assertRegex(report.stdout, r"llvmpipe.*<- chosen: chosen with --gpu")


if __name__ == "__main__":
    unittest.main()
