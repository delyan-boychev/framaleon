#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Draws the frames of the test data: a moving landscape with a fixed HUD whose digits change.

    make_scene.py hud DIR        frames.rgb: 14 frames of 512x288. Frame 8 repeats frame 7, and frame 10 is a cut
    make_scene.py rife DIR       first and second .rgba of 512x288: two frames in a row
    make_scene.py detector DIR   older, old, new and generated .rgba of 768x432: three frames, and a blend of two

Needs numpy. The tests only read the results in tests/data.
"""
from pathlib import Path
import sys

import numpy as np

GLYPHS = {   # 5x7 pixels, one hex number per row
    "0": "0E11131519110E", "1": "040C040404040E", "2": "0E11010204081F", "3": "1F02040201110E", "4": "02060A121F0202",
    "5": "1F101E0101110E", "6": "0608101E11110E", "7": "1F010204080808", "8": "0E11110E11110E", "9": "0E11110F01020C",
    ":": "000C0C000C0C00", ".": "00000000000C0C", "/": "00010204081000", " ": "00000000000000", "A": "0E11111F111111",
    "K": "11121418141211", "L": "1010101010101F", "M": "111B1515111111", "P": "1E11111E101010", "H": "1111111F111111",
}


def fractal(seed, size=1024, octaves=6):
    """Smooth noise in 0..1 that repeats every `size` pixels."""
    random, out, weight = np.random.default_rng(seed), np.zeros((size, size)), 1.0
    for octave in range(octaves):
        cells = 8 << octave
        grid = random.random((cells, cells))
        at = np.arange(size) * cells / size
        low, part = at.astype(int), at % 1
        part = part * part * (3 - 2 * part)
        high = (low + 1) % cells
        rows = grid[low] * (1 - part)[:, None] + grid[high] * part[:, None]
        out += weight * (rows[:, low] * (1 - part) + rows[:, high] * part)
        weight *= 0.55
    out -= out.min()
    return out / out.max()


def text(image, x, y, words, scale, color):
    """Outlined text; x, y and scale in pixels of the enlarged picture."""
    mask = np.zeros(image.shape[:2], bool)
    for index, letter in enumerate(words):
        rows = bytes.fromhex(GLYPHS[letter])
        for row in range(7):
            for column in range(5):
                if rows[row] >> (4 - column) & 1:
                    left, top = x + (index * 6 + column) * scale, y + row * scale
                    mask[top:top + scale, left:left + scale] = True
    outline = mask.copy()
    for shift in (-2, 2):
        outline |= np.roll(mask, shift, 0) | np.roll(mask, shift, 1)
    image[outline] = 0.05
    image[mask] = color


class Scene:
    def __init__(self, width, height, seed, detail=False):
        self.width, self.height, self.unit = 2 * width, 2 * height, height / 288   # drawn at twice the size
        self.ground, self.hills, self.tint = fractal(seed), fractal(seed + 1), fractal(seed + 2)
        self.colors = np.random.default_rng(seed + 3).uniform(0.25, 0.8, (8, 3))
        self.detail = detail   # clouds, and gravel on the ground
        self.gravel = np.random.default_rng(seed + 4).random((1024, 1024))

    def world(self, time):
        w, h, u = self.width, self.height, self.unit
        x, horizon = np.arange(w), int(h * 0.42)
        image = np.empty((h, w, 3))
        image[:] = np.linspace((0.35, 0.55, 0.85), (0.75, 0.82, 0.9), h)[:, None]
        if self.detail:
            rows = (np.arange(horizon) / u * 1.5).astype(int) % 1024
            columns = (x / u + time * 6).astype(int) % 1024
            image[:horizon] *= 0.5 + 0.8 * self.tint[rows][:, columns, None]
        ridge = horizon - (self.hills[100, (x / u / 2 + time * 2).astype(int) % 1024] * 90 * u).astype(int)
        for row in range(int(h * 0.1), horizon):
            here = row > ridge
            shade = self.hills[(row * 2) % 1024, (x / u + time * 4).astype(int) % 1024][here, None]
            image[row, here] = self.colors[0] * (0.4 + 0.5 * shade)
        for row in range(horizon, h):   # nearer ground moves faster
            depth = (row - horizon) / (h - horizon)
            zoom = 0.6 + 1.6 * depth
            at = (x - w / 2) / zoom / u + time * (6 + 10 * depth) / zoom
            low, part = np.floor(at).astype(int), (at % 1)[:, None]
            line = int((row - horizon) / zoom / u * 1.5) % 1024
            value = self.ground[line, low % 1024][:, None] * (1 - part) + self.ground[line, (low + 1) % 1024][:, None] * part
            if self.detail:
                fine = self.gravel[line, low % 1024][:, None] * (1 - part) + self.gravel[line, (low + 1) % 1024][:, None] * part
                value = 0.7 * value + 0.3 * fine
            image[row] = self.colors[1] * (0.35 + 0.9 * value)
        for index in range(4):   # boxes, each with its own way
            size = int((34 + 16 * index) * u)
            left = int((90 + 230 * index + time * (-14 + 9 * index)) * u) % (w + size) - size
            top = int(horizon + (10 + 34 * index) * u + 6 * u * np.sin(time * 0.7 + index))
            x0, x1 = max(left, 0), min(left + 2 * size, w)
            if x1 > x0:
                patch = self.tint[:size, x0 - left + 100 * index:x1 - left + 100 * index, None]
                image[top:top + size, x0:x1] = self.colors[2 + index] * (0.5 + 0.7 * patch)
        for index in range(3):   # thin posts close by
            left = int((180 + 400 * index - time * 22) * u) % w
            image[int(h * 0.3):int(h * 0.8), left:left + int(5 * u)] = 0.85 - 0.3 * index
        return image

    def hud(self, image, time):
        w, h, u = self.width, self.height, self.unit
        size = lambda value: int(round(value * u))
        text(image, size(28), size(24), "LAP 2/3", size(4), (0.95, 0.95, 0.95))
        text(image, size(28), size(62), f"01:23.{(456 + 33 * time) % 1000:03d}", size(4), (1.0, 0.85, 0.25))
        text(image, w - size(200), h - size(104), f"{187 + time // 2}", size(9), (0.98, 0.98, 0.98))
        text(image, w - size(160), h - size(34), "KMH", size(3), (0.8, 0.8, 0.8))
        rows, columns = np.mgrid[:h, :w]
        radius = np.hypot(rows - (h - 90 * u), columns - 90 * u) / u
        image[radius < 62] = image[radius < 62] * 0.35
        image[(radius > 58) & (radius < 62)] = 0.9
        dot = np.hypot(rows - (h - 90 * u - 30 * u * np.sin(time * 0.1)), columns - 90 * u - 30 * u * np.cos(time * 0.1)) / u
        image[dot < 6] = (0.2, 0.75, 1.0)

    def frame(self, time, hud_time=None):
        image = self.world(time)
        self.hud(image, time if hud_time is None else hud_time)
        small = image.reshape(self.height // 2, 2, self.width // 2, 2, 3).mean((1, 3))
        return (small.clip(0, 1) * 255 + 0.5).astype(np.uint8)


def save(folder, **frames):
    for name, frame in frames.items():
        alpha = np.full((*frame.shape[:2], 1), 255, np.uint8)
        (folder / f"{name}.rgba").write_bytes(np.concatenate([frame, alpha], -1).tobytes())


def main():
    what, folder = sys.argv[1], Path(sys.argv[2])
    folder.mkdir(parents=True, exist_ok=True)
    if what == "hud":
        before, after = Scene(512, 288, 10), Scene(512, 288, 30)
        frames = [before.frame(time) for time in range(8)]
        frames += [frames[-1], before.frame(8)]
        frames += [after.frame(time, time + 9) for time in range(4)]
        (folder / "frames.rgb").write_bytes(b"".join(frame.tobytes() for frame in frames))
        return
    if what == "rife":
        # Without detail there is no motion to find, and rounding alone then changes the network's answer.
        scene = Scene(512, 288, 70, detail=True)
        save(folder, first=scene.frame(3), second=scene.frame(6))
        return
    scene = Scene(768, 432, 50)
    older, old, new = (scene.frame(time) for time in (0, 1, 2))
    blend = ((old.astype(int) + new + 1) // 2).astype(np.uint8)
    save(folder, older=older, old=old, new=new, generated=blend)


if __name__ == "__main__":
    main()
