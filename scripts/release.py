#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Prepares a release, and writes the text of its page.

    release.py prepare 1.0.3   sets the version and the changelog's date
    release.py notes 1.0.3     prints the page: .github/release.md with this version's part of CHANGELOG.md
    release.py update 1.0.3    prints update.txt, which tells the installed apps about the files in dist (src/live/update.h)
    release.py sign FILE       signs update.txt with the secret key in FRAMALEON_UPDATE_KEY

The first three stop when the changelog says nothing about the version.
"""

import argparse
import datetime
import hashlib
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HOME = "https://github.com/delyan-boychev/framaleon"
FILES = f"{HOME}/blob/main/"
OPEN = "not released yet"
VERSIONS_IN_UPDATE = 8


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


def update(changelog, version, folder):
    section(changelog, version)
    lines = ["framaleon-update 1", f"version {version}"]
    for system, name in (("windows-x64", f"Framaleon-{version}-windows-x64-setup.exe"),
                         ("macos-arm64", f"Framaleon-{version}-macos-arm64.dmg"),
                         ("debian-amd64", f"framaleon_{version}_amd64.deb")):
        data = (folder / name).read_bytes()
        lines.append(f"file {system} {len(data)} {hashlib.sha256(data).hexdigest()} {name}")
    # The first sentence of each entry, without links: the app shows them in a small window. Also of the versions before, for
    # who skipped them.
    versions = re.findall(r"^## (\S+) \(", changelog, re.MULTILINE)
    for each in versions[versions.index(version):][:VERSIONS_IN_UPDATE]:
        group = ""
        for heading, entry in re.findall(r"^(?:### (.+)|- (.+))$", unwrap(section(changelog, each)[1]), re.MULTILINE):
            group = heading or group
            if entry:
                plain = re.sub(r"\[(.+?)\]\(.+?\)|`", lambda match: match[1] or "", entry)
                lines.append(f"news {each} " + ("Fixed: " if group == "Fixed" else "") + re.split(r"(?<=\.) ", plain)[0])
    return "\n".join(lines) + "\n"


def sign(text, secret, public):
    """The text with its signature as the last line. Stops when the app's public key does not belong to the secret one."""
    with tempfile.TemporaryDirectory() as temp:
        def openssl(*more):
            done = subprocess.run(["openssl", "pkeyutl", "-rawin", "-in", "text", *more], cwd=temp, capture_output=True, check=False)
            if done.returncode:
                raise ValueError("The signature failed: is FRAMALEON_UPDATE_KEY the key of src/live/update.h?")

        folder = Path(temp)
        (folder / "text").write_text(text)
        (folder / "secret").touch(0o600)
        (folder / "secret").write_text(secret)
        (folder / "public").write_bytes(bytes.fromhex("302a300506032b6570032100" + public))
        openssl("-sign", "-inkey", "secret", "-out", "signature")
        openssl("-verify", "-pubin", "-keyform", "DER", "-inkey", "public", "-sigfile", "signature")
        return text + f"signature {(folder / 'signature').read_bytes().hex()}\n"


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
    parser.add_argument("step", choices=("prepare", "notes", "update", "sign"))
    parser.add_argument("version", metavar="version or file")
    args = parser.parse_args()
    changelog, cmake = ROOT / "CHANGELOG.md", ROOT / "CMakeLists.txt"
    try:
        if args.step == "notes":
            print(notes(changelog.read_text(), (ROOT / ".github/release.md").read_text(), args.version), end="")
            return
        if args.step == "update":
            print(update(changelog.read_text(), args.version, ROOT / "dist"), end="")
            return
        if args.step == "sign":
            public = re.search(r'kUpdateKey = "(\w+)"', (ROOT / "src/live/update.h").read_text())[1]
            file = Path(args.version)
            file.write_text(sign(file.read_text(), os.environ.get("FRAMALEON_UPDATE_KEY", ""), public))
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
