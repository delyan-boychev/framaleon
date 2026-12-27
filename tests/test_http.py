# SPDX-License-Identifier: GPL-3.0-or-later
"""How reports are sent on Windows, macOS and Linux. A server on this computer receives them."""
import http.server
import json
import os
from pathlib import Path
import socketserver
import subprocess
import threading
import time
import unittest

POST = Path(__file__).resolve().parents[1] / "build" / ("framaleon-http-test.exe" if os.name == "nt" else "framaleon-http-test")


class LocalServer(http.server.ThreadingHTTPServer):
    daemon_threads = True

    def server_bind(self):
        socketserver.TCPServer.server_bind(self)   # HTTPServer also asks for this computer's name, slow on a Mac


class Server:
    """Keeps what it receives, as (path, JSON). With `status` it can refuse, or only the first `refuse` times."""

    def __init__(self, status=204, delay=0, refuse=None):
        self.got, self.headers, outer = [], [], self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_POST(self):
                body = self.rfile.read(int(self.headers["Content-Length"]))
                outer.got.append((self.path, json.loads(body)))
                outer.headers.append(dict(self.headers))
                time.sleep(delay)
                try:
                    self.send_response(status if refuse is None or len(outer.got) <= refuse else 204)
                    self.end_headers()
                except OSError:
                    pass   # the app has given up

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
class PostTests(unittest.TestCase):
    def post(self, url, body="{}"):
        """Returns the status and how long it took."""
        started = time.monotonic()
        result = subprocess.run([str(POST), url, body], capture_output=True, text=True, timeout=60, check=True)
        return int(result.stdout), time.monotonic() - started

    def test_the_server_gets_the_whole_text(self):
        report = {"code": "a" * 32, "problem": "it \\ broke 100 % \u00e9", "long": "x" * 12000}
        with Server() as server:
            self.assertEqual(self.post(server.url + "/v1/report", json.dumps(report))[0], 204)
            self.assertEqual(server.got, [("/v1/report", report)])
            headers = {name.lower(): value for name, value in server.headers[0].items()}
            self.assertEqual(headers["content-type"], "application/json")
            self.assertNotIn("cookie", headers)

    def test_a_refusal(self):
        for status in (400, 429, 500):
            with self.subTest(status=status), Server(status=status) as server:
                self.assertEqual(self.post(server.url)[0], status)

    def test_no_answer(self):
        with Server(delay=30) as server:
            for url in (server.url, "http://127.0.0.1:9"):
                with self.subTest(url=url):
                    status, seconds = self.post(url)
                    self.assertEqual(status, 0)
                    self.assertLess(seconds, 10)


if __name__ == "__main__":
    unittest.main()
