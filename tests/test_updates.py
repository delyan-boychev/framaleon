# SPDX-License-Identifier: GPL-3.0-or-later
"""The update check: it asks nobody before a yes, offers only newer versions, and is quiet about everything else."""
import contextlib
import hashlib
import http.server
import os
from pathlib import Path
import plistlib
import subprocess
import sys
import tempfile
import threading
import time
import unittest

from tests import ed25519
from tests.test_http import POST, LocalServer
from tests.test_live import LAVAPIPE, LIVE, clean_env, make_clip

SCRIPT = Path(__file__).resolve().parents[1] / "installer/update_macos.sh"
HASH = "0123456789abcdef" * 4


SECRET = b"only for these tests"


def signed(text, secret=SECRET):
    return text + f"signature {ed25519.sign(secret, text.encode())[1]}\n"


# This system's name in update.txt, and its download.
SYSTEM, FILE = {"darwin": ("macos-arm64", "Framaleon-9.9.9-macos-arm64.dmg"),
                "win32": ("windows-x64", "Framaleon-9.9.9-windows-x64-setup.exe")}.get(
                    sys.platform, ("debian-amd64", "framaleon_9.9.9_amd64.deb"))


def release(version, system=SYSTEM, name=FILE):
    return (f"framaleon-update 1\nversion {version}\nlater something new\nfile {system} 72800000 {HASH} {name}\n"
            "news 9.9.9 Sound starts faster.\n")


class Pages:
    """Answers each path with (status, headers, text). None: no answer for a long time."""

    def __init__(self, pages):
        self.asked, outer = [], self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                outer.asked.append((self.path, {name.lower(): value for name, value in self.headers.items()}))
                page = pages.get(self.path)
                if page is None:
                    time.sleep(20)
                    return
                status, headers, text = page
                self.send_response(status)
                for name, value in headers.items():
                    self.send_header(name, value)
                self.end_headers()
                with contextlib.suppress(OSError):   # the app wanted no more
                    self.wfile.write(text if isinstance(text, bytes) else text.encode())

            def log_message(self, *_):
                pass

        self.http = LocalServer(("127.0.0.1", 0), Handler)
        self.url = f"http://127.0.0.1:{self.http.server_address[1]}"
        threading.Thread(target=self.http.serve_forever, daemon=True).start()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.http.shutdown()
        self.http.server_close()


@unittest.skipUnless(POST.is_file(), "framaleon-http-test not built")
class ReadTests(unittest.TestCase):
    def read(self, url):
        result = subprocess.run([str(POST), url], capture_output=True, text=True, timeout=60)
        return result.stdout if result.returncode == 0 else None

    def test_a_file_behind_a_redirect(self):
        with Pages({"/latest": (302, {"Location": "/v1"}, ""), "/v1": (200, {}, "hello\n")}) as server:
            self.assertEqual(self.read(server.url + "/latest"), "hello\n")
            self.assertEqual([path for path, _ in server.asked], ["/latest", "/v1"])
            for _, headers in server.asked:
                self.assertEqual(headers["user-agent"], "Framaleon")
                self.assertNotIn("cookie", headers)

    def test_what_is_refused(self):
        pages = {"/missing": (404, {}, "no"), "/huge": (200, {}, "x" * 70000), "/circle": (302, {"Location": "/circle"}, "")}
        with Pages(pages) as server:
            for path in pages:
                with self.subTest(path=path):
                    self.assertIsNone(self.read(server.url + path))
        self.assertIsNone(self.read("http://127.0.0.1:9/"))

    def test_no_answer(self):
        with Pages({}) as server:
            started = time.monotonic()
            self.assertIsNone(self.read(server.url + "/"))
            self.assertLess(time.monotonic() - started, 15)


@unittest.skipUnless(LIVE.is_file(), "framaleon-live not built (needs SDL3 and FFmpeg development files)")
class UpdateTests(unittest.TestCase):
    def play(self, server, config="updates.check=1\n", script="3 wait\n", every=None, more=None, result_file=None):
        """Runs the app off screen. Returns its saved settings, its messages and how long it took."""
        with tempfile.TemporaryDirectory() as temp:
            settings, demo, video = Path(temp) / "live.cfg", Path(temp) / "keys.txt", Path(temp) / "clip.mp4"
            make_clip(video, "320x180", 30, 1)
            settings.write_text(config)
            demo.write_text(script)
            env = clean_env(LAVAPIPE.is_file()) | {"FRAMALEON_UPDATE_URL": server.url + "/update.txt",
                                                             "FRAMALEON_UPDATE_KEY": ed25519.sign(SECRET, b"")[0]}
            env |= more or {}
            if every:
                env["FRAMALEON_UPDATE_EVERY"] = str(every)
            started = time.monotonic()
            result = subprocess.run(
                [str(LIVE), "--config", str(settings), "--input", str(video), "--loop", "--process-size", "320x180", "--method", "repeat",
                 "--render-size", "1280x720", "--render-to", "none", "--seconds", "20", "--demo-script", str(demo)],
                capture_output=True, text=True, timeout=120, env=env)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertNotIn("no widget", result.stderr)
            saved = dict(line.split("=", 1) for line in settings.read_text().splitlines() if "=" in line)
            until = time.monotonic() + 10   # the installer needs the downloaded file, which is in this folder
            while result_file and "updates.installing" in saved and not result_file.exists() and time.monotonic() < until:
                time.sleep(0.05)
            return saved, result.stderr, time.monotonic() - started

    def test_nobody_is_asked_before_a_yes(self):
        for config, script, answer in (("", "3 wait\n", None), ("", "1 click No (Esc)\n3 wait\n", "0"),
                                       ("", "1 key Escape\n3 wait\n", "0"), ("updates.check=0\n", "3 wait\n", "0")):
            with self.subTest(config=config, script=script), Pages({"/update.txt": (200, {}, signed(release("9.9.9")))}) as server:
                saved, log, _ = self.play(server, config, script)
                self.assertEqual(server.asked, [])
                self.assertNotIn("is available", log)
                self.assertEqual(saved.get("updates.check"), answer)

    def test_a_newer_version(self):
        with Pages({"/update.txt": (200, {}, signed(release("9.9.9")))}) as server:
            saved, log, _ = self.play(server, "", "1 click Yes, check\n4 key F2\n5 click Skip this version\n6 wait\n")
            self.assertEqual(len(server.asked), 1)
            self.assertIn("Framaleon 9.9.9 is available: " + server.url + "/" + FILE, log)
            self.assertEqual((saved["updates.check"], saved["updates.skip"]), ("1", "9.9.9"))

    def install(self, buttons, data=b"the new version" * 9000, sent=None):
        """Offers a download, clicks through the installation. Returns what a stand-in for the installer was given."""
        text = signed(release("9.9.9").replace("72800000", str(len(data))).replace(HASH, hashlib.sha256(data).hexdigest()))
        with tempfile.TemporaryDirectory() as temp:
            stand_in, given = Path(temp) / "installer", Path(temp) / "given.txt"
            stand_in.write_text(f'#!/bin/sh\nsha256sum "$1" 2> /dev/null > "{given}.part" || shasum -a 256 "$1" > "{given}.part"\n'
                                f'echo "$2 $3" >> "{given}.part"\nmv "{given}.part" "{given}"\n')
            stand_in.chmod(0o755)
            with Pages({"/update.txt": (200, {}, text), "/" + FILE: (200, {}, data if sent is None else sent)}) as server:
                saved, log, _ = self.play(server, script=buttons, more={"FRAMALEON_UPDATE_INSTALLER": str(stand_in)}, result_file=given)
            return saved, log, given.read_text().split() if given.exists() else [], hashlib.sha256(data).hexdigest()

    @unittest.skipIf(sys.platform == "win32", "the stand-in is a shell script")
    def test_it_installs(self):
        for button, then in (("Restart now", "start"), ("When I close Framaleon", "close")):
            with self.subTest(button):
                saved, _, given, sha = self.install(f"1 key F2\n2 click Update (0 MB)\n4 click {button}\n6 wait\n")
                self.assertEqual((given[0], given[-2:]), (sha, ["9.9.9", then]))
                self.assertEqual(saved["updates.installing"], "9.9.9")

    @unittest.skipIf(sys.platform == "win32", "the stand-in is a shell script")
    def test_a_broken_download_is_not_installed(self):
        data = b"the new version" * 9000
        for name, sent in (("changed", b"X" + data[1:]), ("cut", data[:-1]), ("longer", data + b"X")):
            with self.subTest(name):
                saved, _, given, _ = self.install("1 key F2\n2 click Update (0 MB)\n4 click Try again\n5 wait\n", data, sent)
                self.assertEqual(given, [])
                self.assertNotIn("updates.installing", saved)

    def test_after_an_installation(self):
        with Pages({"/update.txt": (200, {}, signed(release("9.9.9")))}) as server:
            saved, _, _ = self.play(server, "updates.check=1\nupdates.installing=9.9.9\n", "2 key F2\n3 click Try again\n4 wait\n",
                                    more={"FRAMALEON_UPDATE_INSTALLER": "unused"})
            self.assertEqual(saved["updates.check"], "1")

    @unittest.skipIf(sys.platform == "win32", "there the installer shows itself")
    def test_it_does_not_start_during_an_installation(self):
        with tempfile.TemporaryDirectory() as temp:
            settings, folder = Path(temp) / "live.cfg", Path(temp) / "live.cfg.update"
            folder.mkdir()
            (folder / FILE).write_bytes(b"the new version")
            (folder / "installing").write_text(f"{os.getpid()}\n")
            result = subprocess.run([str(LIVE), "--config", str(settings), "--render-to", "none", "--seconds", "20"],
                                    capture_output=True, text=True, timeout=10, env=clean_env(LAVAPIPE.is_file()))
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("still being installed", result.stderr)
            self.assertTrue((folder / FILE).exists())

    def test_the_version_as_the_mac_script_reads_it(self):
        version = subprocess.run([str(LIVE), "--version"], capture_output=True, text=True, check=True).stdout
        self.assertRegex(version, r"^framaleon-live \d+\.\d+\.\d+\S* \(")

    def test_what_is_not_offered(self):
        texts = {"older": release("0.9.9"), "a login page": "<html>Welcome to the hotel</html>", "empty": "",
                 "no version": release(""), "a strange version": release("9.9.9;reboot"), "another system": release("9.9.9", "amiga"),
                 "a strange name": release("9.9.9", name="../../bin/sh"), "a strange size": release("9.9.9").replace("72800000", "-5"),
                 "a cut hash": release("9.9.9").replace(HASH, HASH[:20])}
        texts = {name: signed(text) for name, text in texts.items()} | {
            "not signed": release("9.9.9"), "signed by others": signed(release("9.9.9"), b"others"),
            "changed later": signed(release("9.9.8")).replace("9.9.8", "9.9.9"),
            "longer later": signed(release("9.9.9")) + "version 9.9.10\n"}
        for name, text in texts.items():
            with self.subTest(name), Pages({"/update.txt": (200, {}, text)}) as server:
                _, log, _ = self.play(server, script="2 wait\n")
                self.assertEqual(len(server.asked), 1)
                self.assertNotIn("is available", log)

    def test_it_checks_again(self):
        with Pages({"/update.txt": (200, {}, signed(release("0.0.1")))}) as server:
            self.play(server, every=400)
            self.assertGreater(len(server.asked), 3)

    def test_the_app_closes_while_a_server_is_silent(self):
        with Pages({}) as server:
            self.assertLess(self.play(server, script="1 wait\n")[2], 9)
            self.assertEqual(len(server.asked), 1)


@unittest.skipUnless(sys.platform == "darwin", "needs a Mac")
class MacInstallTests(unittest.TestCase):
    """installer/update_macos.sh with small stand-ins for the app."""

    def app(self, folder, version, runs=True):
        app = folder / "Framaleon.app"
        program = app / "Contents/MacOS/framaleon-live"
        program.parent.mkdir(parents=True)
        program.write_text(f'#!/bin/sh\n[ "$1" = --version ] || touch "{folder.parent}/started-{version}"\n'
                           + (f"echo 'framaleon-live {version} (SDL 3.4.0, FFmpeg 8.0)'\n" if runs else "exit 1\n"))
        program.chmod(0o755)
        (app / "Contents/Info.plist").write_bytes(plistlib.dumps(
            {"CFBundleExecutable": program.name, "CFBundleIdentifier": f"test.framaleon.v{version}", "CFBundlePackageType": "APPL"}))
        subprocess.run(["codesign", "--force", "--sign", "-", str(app)], check=True, capture_output=True)
        return app

    def update(self, runs=True, wanted="2.0.0", damaged=False, then="close", closes=1):
        """Returns the installed app's version, what is in its folder, and whether the new one was started."""
        with tempfile.TemporaryDirectory() as temp:
            here, source, image = Path(temp) / "Programs (мои)", Path(temp) / "source", Path(temp) / "new.dmg"
            app = self.app(here, "1.0.0")
            self.app(source, "2.0.0", runs)
            subprocess.run(["hdiutil", "create", "-quiet", "-srcfolder", str(source), "-volname", "Framaleon", str(image)], check=True)
            if damaged:
                image.write_bytes(image.read_bytes()[:2000])
            with subprocess.Popen(["sleep", str(closes)]) as closing:   # the app, which is about to close
                threading.Thread(target=closing.wait, daemon=True).start()
                subprocess.run(["/bin/sh", str(SCRIPT), str(closing.pid), str(image), str(app), wanted, then, "3"], timeout=90, check=False)
            version = subprocess.run([str(app / "Contents/MacOS/framaleon-live"), "--version"], capture_output=True, text=True, check=True)
            started = Path(temp) / "started-2.0.0"
            until = time.monotonic() + (10 if then == "start" else 0)
            while not started.exists() and time.monotonic() < until:
                time.sleep(0.1)
            return version.stdout.split()[1], sorted(file.name for file in here.iterdir()), started.exists()

    def test_the_new_app_takes_its_place(self):
        self.assertEqual(self.update(), ("2.0.0", ["Framaleon.app"], False))
        self.assertEqual(self.update(then="start"), ("2.0.0", ["Framaleon.app"], True))

    def test_an_app_that_does_not_close(self):
        self.assertEqual(self.update(then="start", closes=300), ("2.0.0", ["Framaleon.app"], True))

    def test_the_old_app_stays(self):
        for name, wrong in (("does not run", {"runs": False}), ("another version", {"wanted": "3.0.0"}), ("damaged", {"damaged": True})):
            with self.subTest(name):
                self.assertEqual(self.update(**wrong), ("1.0.0", ["Framaleon.app"], False))


if __name__ == "__main__":
    unittest.main()
