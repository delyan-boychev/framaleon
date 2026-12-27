#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Makes the ready-made download for this system from a finished build:

    Linux    dist/framaleon_VERSION_ARCH.deb        needs dpkg-dev
    macOS    dist/Framaleon-VERSION-macos-ARCH.dmg  needs Homebrew's dylibbundler and molten-vk, and dmgbuild
    Windows  dist/Framaleon-VERSION-windows-x64-setup.exe  needs Inno Setup 6.7
"""

import argparse
import hashlib
import io
import os
from pathlib import Path
import platform
import plistlib
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
PROGRAMS = ("framaleon-live", "framaleon-worker", "framaleon-doctor")
SUMMARY = "Real-time frame generation for consoles and gameplay videos"
HOMEPAGE = "https://github.com/delyan-boychev/framaleon"

# For framaleon.py on Windows and macOS, so nobody has to install it: https://github.com/astral-sh/python-build-standalone
PYTHON = "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.14.11+20261215-"
PYTHON_BUILDS = {
    "Darwin": ("aarch64-apple-darwin", "31560ea435133f1f81691492e56a84471e618ce242a835eb87e24c79c57c993c"),
    "Windows": ("x86_64-pc-windows-msvc", "2f672c11688b2da2978d8cdad544ae6b8260e015a913f0890b57855da0d7a69d"),
}
# What a program without windows, tests, databases and packages of its own does not need. python itself has libpython inside.
PYTHON_EXTRAS = re.compile(r"python/(include|libs|share|tcl|Scripts|lib/(lib|tcl|tk|itcl|thread|pkgconfig)[^/]*)(/|$)|"
                           r"/(test|idlelib|tkinter|sqlite3|pydoc_data|turtledemo|turtle\.py|ensurepip|site-packages|config-[^/]*)(/|$)|"
                           r"/(_tkinter|_test|_sqlite|sqlite|tcl|tk)[^/]*\.(pyd|so|dll)$|python/bin/(?!python3\.\d+$)")

DESKTOP = f"""[Desktop Entry]
Type=Application
Name=Framaleon
Comment={SUMMARY}
Exec=framaleon-live
Icon=framaleon
Categories=AudioVideo;Video;Game;
Terminal=false
"""


def run(*command, **options):
    return subprocess.run([str(part) for part in command], check=True, text=True, **options)


def install(build, folder):
    """Everything a computer without the source needs, in one folder. Returns the version."""
    run("cmake", "--install", build, "--prefix", folder)
    if not list(folder.glob("framaleon-live*")):
        sys.exit("The live app was not built: SDL 3 or FFmpeg's development files are missing")
    return (folder / "VERSION").read_text().strip()


def add_python(folder):
    """A small Python in folder/python."""
    system, checksum = PYTHON_BUILDS[platform.system()]
    with urllib.request.urlopen(f"{PYTHON}{system}-install_only_stripped.tar.gz", timeout=120) as answer:
        archive = answer.read()
    if hashlib.sha256(archive).hexdigest() != checksum:
        sys.exit("This is not the Python we expect")
    with tarfile.open(fileobj=io.BytesIO(archive)) as files:
        wanted = [file for file in files if not PYTHON_EXTRAS.search(file.name)]
        files.extractall(folder, wanted, filter="data")


def debian(build, temp, dist):
    root = temp / "root"
    program = root / "usr/lib/framaleon"
    version = install(build, program).replace("-", "~")
    arch = run("dpkg", "--print-architecture", stdout=subprocess.PIPE).stdout.strip()

    for link, target in (("framaleon-live", "framaleon-live"), ("framaleon", "framaleon.py")):
        (root / "usr/bin").mkdir(parents=True, exist_ok=True)
        (root / "usr/bin" / link).symlink_to(f"../lib/framaleon/{target}")
    (program / "framaleon.py").chmod(0o755)
    for name in PROGRAMS:
        run("strip", program / name)

    files = {"usr/share/applications/framaleon.desktop": DESKTOP,
             "usr/share/doc/framaleon/copyright": (ROOT / "THIRD_PARTY_NOTICES.md").read_text()}
    for name, text in files.items():
        (root / name).parent.mkdir(parents=True, exist_ok=True)
        (root / name).write_text(text)
    icon = root / "usr/share/icons/hicolor/256x256/apps/framaleon.png"
    icon.parent.mkdir(parents=True)
    shutil.copy(ROOT / "assets/icon.png", icon)

    # dpkg-shlibdeps wants a source package's control file.
    (temp / "debian").mkdir()
    (temp / "debian/control").write_text("Source: framaleon\n\nPackage: framaleon\nArchitecture: any\n")
    needs = run("dpkg-shlibdeps", "-O", *(program / name for name in PROGRAMS), cwd=temp, stdout=subprocess.PIPE).stdout
    depends = re.search(r"shlibs:Depends=(.*)", needs)[1]
    size = sum(file.stat().st_size for file in root.rglob("*") if file.is_file()) // 1024
    (root / "DEBIAN").mkdir()
    (root / "DEBIAN/control").write_text(
        f"Package: framaleon\nVersion: {version}\nArchitecture: {arch}\nMaintainer: Framaleon <{HOMEPAGE}>\n"
        f"Installed-Size: {size}\nDepends: {depends}, python3\nRecommends: ffmpeg, "
        "mesa-vulkan-drivers | vulkan-icd, libcurl4t64 | libcurl3t64-gnutls\n"
        f"Section: video\nPriority: optional\nHomepage: {HOMEPAGE}\nDescription: {SUMMARY}\n"
        " Takes the picture from a capture card or a video file and generates new frames\n"
        " between the real ones, so games look smoother. Keeps text and HUD steady.\n")
    for path in (root, *root.rglob("*")):
        if not path.is_symlink():
            path.chmod(0o755 if path.is_dir() or os.access(path, os.X_OK) else 0o644)
    package = dist / f"framaleon_{version}_{arch}.deb"
    run("dpkg-deb", "--root-owner-group", "-Zxz", "--build", root, package)
    return (package,)


def macos(build, temp, dist):
    contents = temp / "Framaleon.app/Contents"
    resources = contents / "Resources"
    version = install(build, resources)
    program = contents / "MacOS/framaleon-live"
    program.parent.mkdir()
    (resources / "framaleon-live").rename(program)
    prefix = Path(run("brew", "--prefix", stdout=subprocess.PIPE).stdout.strip())

    # For video files: framaleon.py and what it starts.
    tools = [program.with_name(name) for name in (*PROGRAMS[1:], "ffmpeg", "ffprobe")]
    for tool in tools:
        if tool.name in PROGRAMS:
            (resources / tool.name).rename(tool)
        else:
            shutil.copy(prefix / "opt/ffmpeg/bin" / tool.name, tool)
            tool.chmod(0o755)
    add_python(resources)
    command = resources / "framaleon"
    command.write_text('#!/bin/sh\nhere=$(dirname "$(readlink -f "$0")")\n'
                       'exec "$here"/python/bin/python3.* -BI "$here/framaleon.py" "$@"\n')
    command.chmod(0o755)

    frameworks = contents / "Frameworks"
    frameworks.mkdir()
    molten = frameworks / "libMoltenVK.dylib"
    shutil.copy(prefix / "opt/molten-vk/lib/libMoltenVK.dylib", molten)
    molten.chmod(0o755)
    run("install_name_tool", "-id", f"@executable_path/../Frameworks/{molten.name}", molten)
    # The Vulkan loader looks for drivers here, inside the app.
    icd = resources / "vulkan/icd.d/MoltenVK_icd.json"
    icd.parent.mkdir(parents=True)
    source = next(prefix.glob("opt/molten-vk/**/MoltenVK_icd.json")).read_text()
    icd.write_text(re.sub(r'("library_path"\s*:\s*)"[^"]*"', r'\1"../../../Frameworks/libMoltenVK.dylib"', source))
    run("dylibbundler", "--overwrite-files", "--bundle-deps",
        *(part for file in (program, *tools, molten) for part in ("--fix-file", file)),
        "--dest-dir", frameworks, "--install-path", "@executable_path/../Frameworks/",
        "--search-path", prefix / "lib", stdin=subprocess.DEVNULL)

    # The licences of everything that came along.
    formulas = ("ffmpeg", "sdl3", "vulkan-loader", "molten-vk")
    needed = run("brew", "deps", "--union", *formulas, stdout=subprocess.PIPE).stdout.split()
    for formula in sorted({*formulas, *needed}):
        for pattern in ("LICEN[CS]E*", "COPYING*"):
            for text in (prefix / "opt" / formula).glob(pattern):
                target = resources / "third_party" / formula / text.name
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copytree(text, target) if text.is_dir() else shutil.copy(text, target)

    icons = temp / "icon.iconset"
    icons.mkdir()
    for size in (16, 32, 128, 256):
        run("sips", "-z", size, size, ROOT / "assets/icon.png", "--out", icons / f"icon_{size}x{size}.png",
            stdout=subprocess.DEVNULL)
    run("iconutil", "--convert", "icns", "--output", resources / "Framaleon.icns", icons)

    with (ROOT / "cmake/Info.plist").open("rb") as file:
        info = plistlib.load(file)
    number = version.split("-")[0]
    info.update(CFBundleExecutable=program.name, CFBundlePackageType="APPL", CFBundleIconFile="Framaleon",
                CFBundleShortVersionString=number, CFBundleVersion=number,
                LSApplicationCategoryType="public.app-category.video",
                LSMinimumSystemVersion=platform.mac_ver()[0].split(".")[0] + ".0")
    with (contents / "Info.plist").open("wb") as file:
        plistlib.dump(info, file)

    for file in (program, *tools, *frameworks.iterdir()):
        linked = run("otool", "-L", file, stdout=subprocess.PIPE).stdout.splitlines()[1:]
        outside = [line.strip() for line in linked if not re.match(r"\s*(@executable_path|/usr/lib|/System)", line)]
        if outside:
            sys.exit(f"{file.name} still needs {outside}")
        run("codesign", "--force", "--sign", "-", file)
    run("codesign", "--force", "--sign", "-", contents.parent)
    run("codesign", "--verify", "--deep", "--strict", contents.parent)
    # Opens as a window with the app, an arrow and a link to Applications.
    settings = temp / "dmg.py"
    settings.write_text(
        f"files = [{str(contents.parent)!r}]\nsymlinks = {{'Applications': '/Applications'}}\n"
        f"icon = {str(resources / 'Framaleon.icns')!r}\nbackground = {str(ROOT / 'assets/dmg.png')!r}\n"
        "window_rect = ((300, 300), (640, 400))\ndefault_view = 'icon-view'\nicon_size = 112\ntext_size = 13\n"
        "icon_locations = {'Framaleon.app': (160, 232), 'Applications': (480, 232)}\n")
    package = dist / f"Framaleon-{version}-macos-{platform.machine()}.dmg"
    run("dmgbuild", "--settings", settings, "Framaleon", package)
    return (package,)


def windows(build, temp, dist):
    folder = temp / "Framaleon"
    version = install(build, folder)
    add_python(folder)
    (folder / "framaleon.cmd").write_text('@"%~dp0python\\python.exe" -BI "%~dp0framaleon.py" %*\n')
    inno = shutil.which("iscc") or Path(os.environ["PROGRAMFILES(X86)"]) / "Inno Setup 6/ISCC.exe"
    run(inno, "/Q", f"/DVersion={version}", f"/DFolder={folder}", f"/O{dist}", ROOT / "installer/framaleon.iss")
    return (dist / f"Framaleon-{version}-windows-x64-setup.exe",)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build")
    parser.add_argument("--dist", type=Path, default=ROOT / "dist", help="the folder for the result")
    args = parser.parse_args()
    dist = args.dist.resolve()
    dist.mkdir(parents=True, exist_ok=True)
    make = {"Linux": debian, "Darwin": macos, "Windows": windows}[platform.system()]
    with tempfile.TemporaryDirectory() as temp:
        packages = make(args.build_dir.resolve(), Path(temp).resolve(), dist)
    for package in packages:
        print(f"{package} ({package.stat().st_size / 1e6:.0f} MB)")


if __name__ == "__main__":
    main()
