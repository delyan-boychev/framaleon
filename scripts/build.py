#!/usr/bin/env python3
"""Builds Framaleon with CMake and Ninja. Nothing is downloaded."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess


ROOT = Path(__file__).resolve().parents[1]
TOOLS = ("cmake", "ninja", "glslangValidator")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build")
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--build-type", default="Release", choices=("Release", "RelWithDebInfo", "Debug"))
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    missing = [tool for tool in TOOLS if not shutil.which(tool)]
    if missing:
        parser.error("Missing build tools: " + ", ".join(missing))
    build = args.build_dir.resolve()
    # CMake takes paths from PWD, which can name another directory.
    env = dict(os.environ, PWD=str(ROOT))
    try:
        subprocess.run(["cmake", "-S", str(ROOT), "-B", str(build), "-G", "Ninja",
                        f"-DCMAKE_BUILD_TYPE={args.build_type}"], check=True, cwd=ROOT, env=env)
        subprocess.run(["cmake", "--build", str(build), "--parallel", str(args.jobs)], check=True, cwd=ROOT, env=env)
    except (OSError, subprocess.SubprocessError) as error:
        parser.exit(1, f"Framaleon build: {error}\n")


if __name__ == "__main__":
    main()
