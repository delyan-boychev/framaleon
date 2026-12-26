# SPDX-License-Identifier: GPL-3.0-or-later
"""Reports: nothing leaves the app without a yes, and nothing private ever does. A server on this computer receives them."""
import json
import os
import re
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

from tests.test_live import LAVAPIPE, LIVE, clean_env, make_clip
from tests.test_report_post import Server

ROOT = Path(__file__).resolve().parents[1]
YES = "reports.answered=1\n"
CLIP = "Annas private clip.mp4"


@unittest.skipUnless(LIVE.is_file(), "framaleon-live not built (needs SDL3 and FFmpeg development files)")
class ReportTests(unittest.TestCase):
    def play(self, url, config="", script="4 wait\n", after=1, marker=None, options=(), clip=True, env=None):
        """Runs the app off screen. Returns its saved settings, its messages, its exit code and the marker left."""
        with tempfile.TemporaryDirectory() as temp:
            video, settings, demo = Path(temp) / CLIP, Path(temp) / "live.cfg", Path(temp) / "keys.txt"
            running = Path(temp) / "live.cfg.running"
            if clip:
                make_clip(video, "320x180", 30, 2)
            settings.write_text(config)
            demo.write_text(script)
            if marker is not None:
                running.write_text(marker)
            result = subprocess.run(
                [str(LIVE), "--config", str(settings), "--input", str(video), "--process-size", "320x180", "--method",
                 "repeat", "--loop", "--render-size", "1280x720", "--render-to", "none", "--seconds", "20",
                 "--demo-script", str(demo), *options],
                capture_output=True, text=True, timeout=300,
                env=clean_env(LAVAPIPE.is_file()) | {"FRAMALEON_REPORT_URL": url, "FRAMALEON_REPORT_AFTER": str(after)} | (env or {}))
            saved = dict(line.split("=", 1) for line in settings.read_text().splitlines() if "=" in line)
            return saved, result.stderr, result.returncode, running.read_text() if running.exists() else None

    def test_nothing_is_sent_before_an_answer(self):
        with Server() as server:
            saved, _, code, _ = self.play(server.url, marker="999999999\nit broke\n")
            self.assertEqual((code, server.got), (0, []))
            self.assertNotEqual(saved.get("reports.answered"), "1")

    def test_send_nothing(self):
        for script in ("1 click Send nothing (Esc)\n4 wait\n", "1 key Escape\n4 wait\n",
                       "1 click Speed\n2 click Send nothing (Esc)\n4 wait\n"):
            with self.subTest(script=script), Server() as server:
                saved, log, code, _ = self.play(server.url, script=script)
                self.assertNotIn("no widget", log)
                self.assertEqual((code, server.got), (0, []))
                self.assertEqual([saved["reports." + key] for key in ("answered", "problems", "speed", "computer")],
                                 ["1", "0", "0", "0"])

    def test_only_the_ticked_parts_are_sent(self):
        for box, parts in (("Speed", {"settings", "speed"}), ("My computer", {"computer"})):
            with self.subTest(box=box), Server() as server:
                saved, log, _, _ = self.play(server.url, script=f"1 click {box}\n2 click Share what I ticked\n5 wait\n")
                self.assertNotIn("no widget", log)
                self.assertEqual([path for path, _ in server.got], ["/v1/report"])
                report = server.got[0][1]
                self.assertEqual(set(report), {"code", "version", "system"} | parts)
                self.assertRegex(report["code"], "^[0-9a-f]{32}$")
                self.assertTrue(saved["reports.codes"].startswith(report["code"]))

    def test_share_all_three(self):
        with Server() as server:
            saved, log, *_ = self.play(server.url, script="1 click Share all three\n4 wait\n")
            self.assertNotIn("no widget", log)
            self.assertEqual([saved["reports." + key] for key in ("answered", "problems", "speed", "computer")], ["1"] * 4)
            self.assertEqual(set(server.got[0][1]), {"code", "version", "system", "settings", "speed", "computer"})

    def test_nothing_private_is_sent(self):
        config = YES + "reports.problems=1\nreports.speed=1\nreports.computer=1\n"
        with Server() as server:
            self.play(server.url, config, marker=f"999999999\n/home/anna/My Videos/{CLIP}: moov atom not found\n",
                      env={"USER": "annasmith", "HOME": "/home/annasmith"})
            self.assertEqual(len(server.got), 2)
            text = json.dumps(server.got).lower()
            for word in ("anna", "private", ".mp4", "/home", "/tmp"):
                self.assertNotIn(word, text)
            self.assertIn("moov atom", text)

    def test_every_field_is_in_the_privacy_text_and_known_to_the_server(self):
        with Server() as server:
            self.play(server.url, YES + "reports.speed=1\nreports.computer=1\n")
            report = server.got[0][1]
        worker = (ROOT / "server/worker.js").read_text()
        privacy = (ROOT / "PRIVACY.md").read_text()
        for part in ("settings", "speed", "computer"):
            for name in report[part]:
                self.assertRegex(worker, rf"\b{name}\b")
                self.assertIn(f"`{name}`", privacy)

    def test_once_a_day(self):
        config = YES + "reports.speed=1\nreports.problems=1\n"
        marker = "999999999\nit broke\n"
        with Server() as server:
            saved, *_ = self.play(server.url, config, marker=marker)
            self.assertEqual(len(server.got), 2)
            kept = "".join(f"{key}={value}\n" for key, value in saved.items())
            self.play(server.url, kept, marker=marker)
            self.assertEqual(len(server.got), 2)
            self.play(server.url, re.sub(r"reports\.day=\d+", "reports.day=1", kept), marker=marker)
            self.assertEqual(len(server.got), 4)

    def test_a_crash_is_reported_at_the_next_start(self):
        config = YES + "reports.problems=1\n"
        with Server() as server:
            *_, code, marker = self.play(server.url, config, clip=False)
            self.assertNotIn("private", marker)
            self.assertNotEqual(code, 0)
            self.assertEqual(server.got, [])
            self.play(server.url, config, marker=re.sub(r"^\d+", "999999999", marker))
            self.assertEqual([report["problem"].split(":")[0] for _, report in server.got], ["The app stopped"])
        with Server() as server:
            *_, marker = self.play(server.url, config, marker="999999999\n")
            self.assertEqual([report["problem"] for _, report in server.got], ["The app did not close normally"])
            self.assertIsNone(marker)
        with Server() as server:   # a second window is no crash
            *_, marker = self.play(server.url, config, marker=f"{os.getpid()}\n")
            self.assertEqual((server.got, marker), ([], f"{os.getpid()}\n"))

    def test_the_question_after_a_crash(self):
        marker = "999999999\nit broke\n"
        for script, sent, problems, ask in (
                ("5 wait\n", 0, "0", "1"), ("3 key Escape\n5 wait\n", 0, "0", "1"),
                ("3 click Send this report\n6 wait\n", 1, "0", "1"),
                ("3 click Always send problems\n6 wait\n", 1, "1", "1"),
                ("3 click Don't ask again\n4 click No (Esc)\n5 wait\n", 0, "0", "0")):
            with self.subTest(script=script), Server() as server:
                saved, log, code, _ = self.play(server.url, YES, script=script, marker=marker)
                self.assertNotIn("no widget", log)
                self.assertEqual((code, len(server.got)), (0, sent))
                self.assertEqual((saved["reports.problems"], saved["reports.ask"]), (problems, ask))
                self.assertIn("asked", saved["reports.today"])
                if sent:
                    self.assertEqual(set(server.got[0][1]), {"code", "version", "system", "problem", "settings"})
                    self.assertEqual(server.got[0][1]["problem"], "The app stopped: it broke")

    def test_the_settings_turn_the_question_on_and_off(self):
        script = "0.5 key F2\n1.5 click @Settings Reports\n2.5 click Ask me after a crash\n4 wait\n"
        for before, after in ("0", "1"), ("1", "0"):
            with self.subTest(before=before), Server() as server:
                saved, log, *_ = self.play(server.url, YES + f"reports.ask={before}\n", script=script,
                                           options=("--ui-scale", "1"))
                self.assertNotIn("no widget", log)
                self.assertEqual((saved["reports.ask"], server.got), (after, []))

    def test_no_question_after_a_crash(self):
        """Not twice a day, not when it is unwanted, not after a normal end and not right after the first question."""
        today, crash = int(time.time() // 86400), "999999999\n"
        click = "3 click Send this report\n5 wait\n"
        for config, script, marker in (
                (YES + f"reports.day={today}\nreports.today=asked\n", click, crash), (YES + "reports.ask=0\n", click, crash),
                (YES, click, None), ("", "1 click Send nothing (Esc)\n4 click Send this report\n6 wait\n", crash)):
            with self.subTest(config=config, marker=marker), Server() as server:
                _, log, code, _ = self.play(server.url, config, script=script, marker=marker)
                self.assertEqual((code, server.got), (0, []))
                self.assertIn("no widget", log)

    def test_deleting(self):
        codes = {"a" * 32: int(time.time() // 86400), "b" * 32: int(time.time() // 86400) - 3}
        config = (YES + "reports.codes=" + ",".join(f"{code}:{day}" for code, day in codes.items()) +
                  ",cccccccc:1\n")
        script = "0.5 key F2\n1.5 click @Settings Reports\n2.5 click Delete my reports\n5 wait\n"
        with Server() as server:
            saved, log, *_ = self.play(server.url, config, script=script, options=("--ui-scale", "1"))
            self.assertNotIn("no widget", log)
            self.assertEqual([path for path, _ in server.got], ["/v1/delete"])
            self.assertEqual(set(server.got[0][1]["codes"]), set(codes))
            self.assertEqual(saved["reports.codes"], "")
        with Server(status=500) as server:
            saved, *_ = self.play(server.url, config, script=script, options=("--ui-scale", "1"))
            self.assertEqual(len(server.got), 1)
            self.assertIn("a" * 32, saved["reports.codes"])

    def test_without_an_answer_from_the_server(self):
        config = YES + "reports.speed=1\n"
        for case in ("nothing there", "slow"):
            with self.subTest(case=case), Server(delay=30 if case == "slow" else 0) as server:
                started = time.monotonic()
                _, log, code, _ = self.play("http://127.0.0.1:9" if case == "nothing there" else server.url, config)
                self.assertEqual(code, 0)
                self.assertIn("report not sent", log)
                self.assertLess(time.monotonic() - started, 20)

    def test_a_build_without_a_server_asks_nothing(self):
        saved, log, code, marker = self.play("https://example.com", script="1 click Share all three\n3 wait\n")
        self.assertEqual((code, marker), (0, None))
        self.assertIn("no widget", log)
        self.assertEqual(saved.get("reports.answered", "0"), "0")


if __name__ == "__main__":
    unittest.main()
