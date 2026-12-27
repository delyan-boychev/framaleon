#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Checks what goes into the repository: which files are not text, whether the test pictures are drawn, and the style.

    check_repo.py                 the files
    check_repo.py --commits A..B  also these commits' messages

Needs numpy.
"""

import argparse
import gzip
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
# Every file that is not text. No recordings of games: tests and pictures use tests/make_scene.py's scenes.
BINARY = """
assets/dmg.png
assets/dmg@2x.png
assets/icon.ico
assets/icon.png
docs/settings.png
installer/side.png
models/hudmask-d1.flhm
models/rife-v4.6-16k/flownet.bin
tests/data/rife-v4.6/flownet.bin
tests/data/detector/generated.rgba.gz
tests/data/detector/new.rgba.gz
tests/data/detector/old.rgba.gz
tests/data/detector/older.rgba.gz
tests/data/hud-loop/equal-last.rgb.gz
tests/data/hud-loop/equal-weight.f16.gz
tests/data/hud-loop/flow.f16.gz
tests/data/hud-loop/frames.rgb.gz
tests/data/hud-loop/larger-last.rgb.gz
tests/data/hud-loop/larger-weight.f16.gz
tests/data/hud-loop/logit.f16.gz
tests/data/hud-loop/loose-last.rgb.gz
tests/data/hud-loop/loose-weight.f16.gz
tests/data/rife46/first.rgba.gz
tests/data/rife46/flow.f16.gz
tests/data/rife46/mask.f16.gz
tests/data/rife46/second.rgba.gz
third_party/fonts/DejaVuSans.ttf
third_party/fonts/DejaVuSansMono.ttf
""".split()
# make_scene.py's argument for each folder of drawn pictures. The other *.gz are results computed from them.
SCENES = {"tests/data/hud-loop": "hud", "tests/data/rife46": "rife", "tests/data/detector": "detector"}
LONGEST_LINE = 140
CODE = {".cpp", ".h", ".c", ".mm", ".comp", ".glsl", ".py", ".cmake", ".yml"}


def git(*args):
    return subprocess.run(["git", "-C", str(ROOT), *args], check=True, capture_output=True).stdout


def check_files():
    names = [name for name in git("ls-files", "-z").decode().split("\0") if name]
    for name in names:
        data = (ROOT / name).read_bytes()
        try:
            text = data.decode()
        except UnicodeDecodeError:
            text = "\0"
        if "\0" in text:
            if name not in BINARY:
                yield f"{name}: not a text file. If it belongs here, add it to BINARY in scripts/check_repo.py"
            continue
        if name.startswith("third_party/") or name == "LICENSE":
            continue
        if text and not text.endswith("\n"):
            yield f"{name}: no newline at the end"
        for number, line in enumerate(text.splitlines(), 1):
            if line != line.rstrip():
                yield f"{name}:{number}: spaces at the end of the line"
            if Path(name).suffix in CODE and "\t" in line:
                yield f"{name}:{number}: a tab"
            if Path(name).suffix in CODE and len(line) > LONGEST_LINE:
                yield f"{name}:{number}: longer than {LONGEST_LINE} characters"
    for name in sorted(set(BINARY) - set(names)):
        yield f"{name}: in BINARY of scripts/check_repo.py, but not in the repository"


def check_scenes():
    for folder, scene in SCENES.items():
        with tempfile.TemporaryDirectory() as temp:
            subprocess.run([sys.executable, str(ROOT / "tests/make_scene.py"), scene, temp], check=True,
                           stdout=subprocess.DEVNULL)
            for drawn in sorted(Path(temp).iterdir()):
                stored = ROOT / folder / (drawn.name + ".gz")
                if not stored.is_file() or gzip.decompress(stored.read_bytes()) != drawn.read_bytes():
                    yield f"{folder}/{stored.name}: not what tests/make_scene.py draws"


def check_commits(commits):
    for commit in git("rev-list", commits).decode().split():
        trailers = git("show", "-s", "--format=%(trailers:only,unfold)", commit).decode().lower()
        if "co-authored-by:" in trailers or "-session:" in trailers:
            yield f"commit {commit[:7]}: the message names a co-author or a session"


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--commits", metavar="A..B")
    args = parser.parse_args()
    problems = [*check_files(), *check_scenes(), *(check_commits(args.commits) if args.commits else ())]
    for problem in problems:
        print(problem)
    print(f"{len(problems)} problems" if problems else "The repository is clean.")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
