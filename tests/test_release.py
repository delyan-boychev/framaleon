"""The release page comes from the changelog. A version without a date or without an entry stops the release."""

import importlib.util
from pathlib import Path
import re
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
