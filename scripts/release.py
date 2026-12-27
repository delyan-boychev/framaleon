#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Prepares a release, and writes the text of its page.

    release.py prepare 1.0.3   sets the version and the changelog's date
    release.py notes 1.0.3     prints the page: .github/release.md with this version's part of CHANGELOG.md

Both stop when the changelog says nothing about the version.
"""

import argparse
import datetime
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
HOME = "https://github.com/delyan-boychev/framaleon"
FILES = f"{HOME}/blob/main/"
OPEN = "not released yet"


def section(changelog, version):
    """What the version's heading says in brackets, and the text below it."""
    match = re.search(rf"^## {re.escape(version)} \((.+?)\)\n(.*?)(?=^## |\Z)", changelog, re.MULTILINE | re.DOTALL)
    if not match or not re.search(r"^- ", match[2], re.MULTILINE):
        raise ValueError(f"CHANGELOG.md says nothing about {version}")
    return match[1], match[2].strip()


def unwrap(text):
    """Joins the lines of each entry: a release page would keep the line breaks."""
    return re.sub(r"\n +", " ", text)


def notes(changelog, page, version):
    date, changes = section(changelog, version)
    try:
        datetime.date.fromisoformat(date)
    except ValueError:
        raise ValueError(f"CHANGELOG.md has no date for {version}, but: {date}") from None
    changes = re.sub(r"\]\((?!https?://|#)", f"]({FILES}", unwrap(changes))
    versions = re.findall(r"^## (\S+) \(", changelog, re.MULTILINE)
    before = versions[versions.index(version) + 1:]
    if before:
        changes += f"\n\n[All changes in the code]({HOME}/compare/v{before[0]}...v{version})"
    return page.replace("{changes}", changes).replace("{version}", version)


def prepare(changelog, cmake, version, today):
    date, _ = section(changelog, version)
    if date != OPEN:
        raise ValueError(f"{version} is already released: {date}")
    cmake, count = re.subn(r"(project\(Framaleon VERSION )[\d.]+", rf"\g<1>{version}", cmake)
    if count != 1:
        raise ValueError("CMakeLists.txt has no version")
    return changelog.replace(f"## {version} ({OPEN})", f"## {version} ({today})"), cmake


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("step", choices=("prepare", "notes"))
    parser.add_argument("version")
    args = parser.parse_args()
    changelog, cmake = ROOT / "CHANGELOG.md", ROOT / "CMakeLists.txt"
    try:
        if args.step == "notes":
            print(notes(changelog.read_text(), (ROOT / ".github/release.md").read_text(), args.version), end="")
            return
        today = datetime.date.today().isoformat()
        new_changelog, new_cmake = prepare(changelog.read_text(), cmake.read_text(), args.version, today)
    except ValueError as error:
        sys.exit(str(error))
    changelog.write_text(new_changelog)
    cmake.write_text(new_cmake)
    print(f"Framaleon {args.version}, {today}")


if __name__ == "__main__":
    main()
