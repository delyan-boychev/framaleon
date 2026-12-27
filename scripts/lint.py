#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Looks for bad practices and for includes and imports that are unused or out of order.

    lint.py                Python and C++
    lint.py --fix          also sorts them, and fixes what is safe to fix
    lint.py --only python  one of them

Needs ruff and clang-tidy, and for C++ a finished build: clang-tidy reads how each file is compiled.
"""

import argparse
from concurrent.futures import ThreadPoolExecutor
from itertools import groupby
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
INCLUDE = re.compile(r"#include [<\"](.+?)[>\"]")
COME_FIRST = ("windows.h", "initguid.h")   # the headers after them need them
FINDING = re.compile(r"^(/.+?):(\d+):\d+: (?:warning|error): (.*)$")
# misc-include-cleaner also wants an include for every name that comes through another header. We only want the unused ones.
MISSING_INCLUDE = re.compile(r"no header providing .* is directly included")


def run(*command):
    return subprocess.run(command, cwd=ROOT, capture_output=True, text=True)


def lint_python(fix):
    result = run("ruff", "check", "--output-format", "concise", *(["--fix"] if fix else []), ".")
    if result.returncode:
        yield from (result.stdout + result.stderr).splitlines()


def sort_includes(name, fix):
    """Sorts each block of includes by name, and leaves everything else as it is."""
    path = ROOT / name
    before = path.read_text().splitlines(keepends=True)
    after = []
    for included, lines in groupby(before, lambda line: bool(INCLUDE.match(line))):
        block = list(lines)
        if included:
            block.sort(key=lambda line: (INCLUDE.match(line)[1] not in COME_FIRST, line))
        after += block
    if after == before:
        return
    if fix:
        path.write_text("".join(after))
    else:
        first = next(number for number, lines in enumerate(zip(before, after), 1) if lines[0] != lines[1])
        yield f"{name}:{first}: includes out of order"


def tidy(build, name):
    result = run("clang-tidy", "--quiet", "-p", str(build), name)
    found = False
    for line in result.stdout.splitlines():
        match = FINDING.match(line)
        if not match or MISSING_INCLUDE.search(line):
            continue
        file = Path(match[1]).resolve()
        if not file.is_relative_to(ROOT) or "third_party" in file.parts or file.is_relative_to(build):
            continue
        found = True
        yield f"{file.relative_to(ROOT)}:{match[2]}: {match[3]}"
    if result.returncode and not found and "error:" in result.stdout + result.stderr:
        yield f"{name}: clang-tidy failed\n{(result.stdout + result.stderr)[-2000:]}"


def lint_cpp(build, jobs, fix):
    names = run("git", "ls-files", "src/*.cpp", "src/*.h", "src/*.mm", "tests/*.cpp", "tests/*.h", "tests/*.c").stdout.split()
    for name in names:
        yield from sort_includes(name, fix)
    commands = build / "compile_commands.json"
    if not commands.is_file():
        yield f"{commands} is missing: build first"
        return
    # Files for other systems are not in the build. The tests on those systems compile them.
    built = {Path(entry["file"]).resolve() for entry in json.loads(commands.read_text())}
    sources = [name for name in names if (ROOT / name).resolve() in built and name.startswith("src/")]
    with ThreadPoolExecutor(jobs) as pool:
        for findings in pool.map(lambda name: list(tidy(build, name)), sources):
            yield from findings


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--fix", action="store_true")
    parser.add_argument("--only", choices=("python", "cpp"))
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build")
    parser.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2))
    args = parser.parse_args()
    tools = {"python": ["ruff"], "cpp": ["clang-tidy"]}
    missing = [tool for part, names in tools.items() if args.only in (None, part) for tool in names if not shutil.which(tool)]
    if missing:
        parser.error("Missing: " + ", ".join(missing))
    problems = []
    if args.only != "cpp":
        problems += lint_python(args.fix)
    if args.only != "python":
        problems += dict.fromkeys(lint_cpp(args.build_dir.resolve(), args.jobs, args.fix))   # a header's come up many times
    for problem in problems:
        print(problem)
    print(f"{len(problems)} problems" if problems else "Nothing found.")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
