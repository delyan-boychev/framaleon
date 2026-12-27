# SPDX-License-Identifier: GPL-3.0-or-later
"""Signs a test's update.txt, from RFC 8032. Slow, and only for tests: a release is signed with OpenSSL."""
import hashlib

P = 2**255 - 19
ORDER = 2**252 + 27742317777372353535851937790883648493
D = -121665 * pow(121666, -1, P) % P
BASE = (15112221349535400772501151409588531511454012693041857206046113283949847762202,
        46316835694926478169428394003475163141307993866256225615783033603165251855960)


def add(p, q):
    (a, b), (c, d) = p, q
    k = D * a * b * c * d % P
    return (a * d + b * c) * pow(1 + k, -1, P) % P, (b * d + a * c) * pow(1 - k, -1, P) % P


def times(number, point):
    out = (0, 1)
    while number:
        if number & 1:
            out = add(out, point)
        point, number = add(point, point), number >> 1
    return out


def packed(point):
    return (point[1] | (point[0] & 1) << 255).to_bytes(32, "little")


def number(*parts):
    return int.from_bytes(hashlib.sha512(b"".join(parts)).digest(), "little")


def sign(secret, text):
    """The public key and the signature, in hexadecimal."""
    seed = hashlib.sha512(secret).digest()
    own = int.from_bytes(seed[:32], "little") & ~7 & ~(3 << 254) | 1 << 254
    key = packed(times(own, BASE))
    once = number(seed[32:], text) % ORDER
    point = packed(times(once, BASE))
    return key.hex(), (point + ((once + number(point, key, text) * own) % ORDER).to_bytes(32, "little")).hex()
