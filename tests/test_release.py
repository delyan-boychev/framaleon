"""The release page comes from the changelog. A version without a date or without an entry stops the release."""

import functools
import importlib.util
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("release", ROOT / "scripts/release.py")
release = importlib.util.module_from_spec(spec)
spec.loader.exec_module(release)

CHANGELOG = """# Changelog

## 1.1.0 (not released yet)

### New

- One entry over
  two lines. [PRIVACY.md](PRIVACY.md) and [a page](https://example.org).

## 1.0.10 (2026-01-02)

- Older.

## 1.0.1 (2026-01-01)
"""
CMAKE = "cmake_minimum_required(VERSION 3.22)\nproject(Framaleon VERSION 1.0.10 LANGUAGES CXX)\n"


class ReleaseTests(unittest.TestCase):
    def test_prepare_and_notes(self):
        changelog, cmake = release.prepare(CHANGELOG, CMAKE, "1.1.0", "2026-02-03")
        self.assertIn("## 1.1.0 (2026-02-03)\n", changelog)
        self.assertEqual(cmake, CMAKE.replace("1.0.10", "1.1.0"))
        self.assertEqual(release.notes(changelog, "{version}\n{changes}\nend", "1.1.0"),
                         "1.1.0\n### New\n\n- One entry over two lines. "
                         f"[PRIVACY.md]({release.FILES}PRIVACY.md) and [a page](https://example.org).\n\n"
                         f"[All changes in the code]({release.HOME}/compare/v1.0.10...v1.1.0)\nend")

    def test_what_stops_a_release(self):
        for version, problem in (("1.1.0", "no date"), ("1.0.1", "nothing about"), ("1.0", "nothing about"),
                                 ("2.0.0", "nothing about")):
            with self.subTest(version=version), self.assertRaisesRegex(ValueError, problem):
                release.notes(CHANGELOG, "", version)
        with self.assertRaisesRegex(ValueError, "already released"):
            release.prepare(CHANGELOG, CMAKE, "1.0.10", "2026-02-03")

    def test_the_file_for_installed_apps(self):
        with tempfile.TemporaryDirectory() as temp:
            for name in ("Framaleon-1.2.0-windows-x64-setup.exe", "Framaleon-1.2.0-macos-arm64.dmg", "framaleon_1.2.0_amd64.deb"):
                (Path(temp) / name).write_bytes(b"abc")
            text = release.update(
                "## 1.2.0 (2026-02-03)\n\n### New\n\n- Faster [sound](X.md) with `--now`. More\n  words.\n- One more\n\n"
                "### Fixed\n\n- A leak: small\n\n## 1.1.0 (2026-01-03)\n\n- Older\n", "1.2.0", Path(temp))
        sha = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
        self.assertEqual(text.splitlines(), [
            "framaleon-update 1", "version 1.2.0", f"file windows-x64 3 {sha} Framaleon-1.2.0-windows-x64-setup.exe",
            f"file macos-arm64 3 {sha} Framaleon-1.2.0-macos-arm64.dmg", f"file debian-amd64 3 {sha} framaleon_1.2.0_amd64.deb",
            "news 1.2.0 Faster sound with --now.", "news 1.2.0 One more",
            "news 1.2.0 Fixed: A leak: small", "news 1.1.0 Older"])

    @unittest.skipUnless(shutil.which("openssl"), "needs OpenSSL")
    def test_the_signature(self):
        with tempfile.TemporaryDirectory() as temp:
            run = functools.partial(subprocess.run, cwd=temp, capture_output=True, check=True)
            run(["openssl", "genpkey", "-algorithm", "ed25519", "-out", "key"])
            public = run(["openssl", "pkey", "-in", "key", "-pubout", "-outform", "DER"]).stdout[-32:].hex()
            secret = (Path(temp) / "key").read_text()
        self.assertRegex(release.sign("text\n", secret, public), r"^text\nsignature [0-9a-f]{128}\n$")
        for wrong in ((secret, "00" * 32), ("", public)):
            with self.assertRaises(ValueError):
                release.sign("text\n", *wrong)

    def test_the_real_files(self):
        changelog, page = (ROOT / "CHANGELOG.md").read_text(), (ROOT / ".github/release.md").read_text()
        versions = re.findall(r"^## (\S+) \((.+)\)$", changelog, re.MULTILINE)
        self.assertGreater(len(versions), 3)
        for version, date in versions:
            text = release.notes(changelog.replace(f"({date})", "(2026-01-01)"), page, version)
            self.assertIn(f"Framaleon-{version}-windows-x64-setup.exe", text)
            self.assertNotRegex(text, r"\{\w+\}|\]\((?!https://)")


if __name__ == "__main__":
    unittest.main()
