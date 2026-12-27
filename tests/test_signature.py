# SPDX-License-Identifier: GPL-3.0-or-later
"""Whether the app knows our files from others: RFC 8032's examples, and what must be refused."""
import hashlib
import os
from pathlib import Path
import random
import subprocess
import tempfile
import unittest

from tests import ed25519

TOOL = Path(__file__).resolve().parents[1] / "build" / ("framaleon-signature-test.exe" if os.name == "nt" else "framaleon-signature-test")
# Secret key, public key, text and signature.
EXAMPLES = (
    ("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60",
     "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", "",
     "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"),
    ("4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb",
     "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c", "72",
     "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00"),
)


@unittest.skipUnless(TOOL.is_file(), "framaleon-signature-test not built")
class SignatureTests(unittest.TestCase):
    def ask(self, data, *more):
        with tempfile.TemporaryDirectory() as temp:
            file = Path(temp) / "file"
            file.write_bytes(data)
            return subprocess.run([str(TOOL), str(file), *more], capture_output=True, text=True, check=True, timeout=60).stdout.strip()

    def test_the_examples(self):
        for secret, key, text, signature in EXAMPLES:
            self.assertEqual(ed25519.sign(bytes.fromhex(secret), bytes.fromhex(text)), (key, signature))
            self.assertEqual(self.ask(bytes.fromhex(text), key, signature), "right")

    def test_every_change_is_noticed(self):
        chance = random.Random(1)
        for size in (1, 47, 48, 55, 56, 64, 3000):
            data = chance.randbytes(size)
            key, signature = ed25519.sign(chance.randbytes(32), data)
            other = bytearray.fromhex(signature)
            other[chance.randrange(64)] ^= 1 << chance.randrange(8)
            larger = (int.from_bytes(bytes.fromhex(signature[64:]), "little") + ed25519.ORDER).to_bytes(32, "little").hex()
            with self.subTest(size=size):
                self.assertEqual(self.ask(data, key, signature), "right")
                self.assertEqual(self.ask(data + b"x", key, signature), "wrong")
                self.assertEqual(self.ask(data, key, other.hex()), "wrong")
                self.assertEqual(self.ask(data, key, signature[:64] + larger), "wrong")
                self.assertEqual(self.ask(data, ed25519.sign(b"another", data)[0], signature), "wrong")
                self.assertEqual(self.ask(data, key, signature[:-1]), "wrong")
                self.assertEqual(self.ask(data, key, ""), "wrong")

    def test_sha256(self):
        for size in (0, 1, 55, 56, 63, 64, 65, 4000):
            data = random.Random(size).randbytes(size)
            self.assertEqual(self.ask(data), hashlib.sha256(data).hexdigest())


if __name__ == "__main__":
    unittest.main()
