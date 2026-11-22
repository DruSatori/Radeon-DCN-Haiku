#!/usr/bin/env python3
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
"""Synthetic test for capture_check.py: render the assumed pattern (see the
script's docstring), rescale to 1280x720 and MJPEG-encode it with ffmpeg,
then decode it through the CLI.  Run: python -I tools/test_capture_check.py
"""
import os
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPT = os.path.join(HERE, "capture_check.py")
BAR_RGB = [(255, 255, 255), (255, 255, 0), (0, 255, 255), (0, 255, 0),
           (255, 0, 255), (255, 0, 0), (0, 0, 255), (0, 0, 0)]


def pattern(w, h, hz, step):
    img = bytearray(w * h * 3)

    def fill(x0, x1, y0, y1, rgb):
        row = bytes(rgb) * (x1 - x0)
        for y in range(y0, y1):
            img[(y * w + x0) * 3:(y * w + x1) * 3] = row

    for i, c in enumerate(BAR_RGB):
        fill(i * w // 8, (i + 1) * w // 8, h // 8, h // 2, c)
    word = w << 20 | h << 8 | hz
    for i in range(32):
        bit = word >> (31 - i) & 1
        x0, x1 = i * w // 32, (i + 1) * w // 32
        fill(x0, x1, 5 * h // 8, 11 * h // 16, (255,) * 3 if bit else (0,) * 3)
        fill(x0, x1, 11 * h // 16, 3 * h // 4, (0,) * 3 if bit else (255,) * 3)
    bx = step * 8 % (w - w // 32)
    fill(bx, bx + w // 32, 13 * h // 16, 15 * h // 16, (255,) * 3)
    for x0, x1, y0, y1 in ((4, 8, 4, h - 4), (w - 8, w - 4, 4, h - 4),
                           (4, w - 4, 4, 8), (4, w - 4, h - 8, h - 4)):
        fill(x0, x1, y0, y1, (255,) * 3)
    return b"P6 %d %d 255\n" % (w, h) + bytes(img)


def ffmpeg(*a):
    subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-y"] + list(a), check=True)


def check(*a):
    p = subprocess.run([sys.executable, "-I", SCRIPT] + list(a), capture_output=True, text=True)
    print(p.stdout + p.stderr, end="")
    return p.returncode


class CaptureCheck(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.d = self.tmp.name

    def tearDown(self):
        self.tmp.cleanup()

    def mjpeg(self, w, h, hz, steps, q):
        """Frames as PPM -> scaled to 1280x720 -> MJPEG .avi, like the Kiwi delivers."""
        for i, s in enumerate(steps):
            with open(os.path.join(self.d, "f%d.ppm" % i), "wb") as f:
                # None: a corrupt grey frame like the Kiwi's stale first grab
                f.write(pattern(w, h, hz, s) if s is not None
                        else b"P6 %d %d 255\n" % (w, h) + b"\x80" * (w * h * 3))
        out = os.path.join(self.d, "%dx%d.avi" % (w, h))
        ffmpeg("-framerate", "30", "-i", os.path.join(self.d, "f%d.ppm"),
               "-vf", "scale=1280:720", "-c:v", "mjpeg", "-q:v", str(q), out)
        return out

    def test_1080p_rescaled_mjpeg(self):
        avi = self.mjpeg(1920, 1080, 60, [0, 40, 80], q=10)
        self.assertEqual(check("--expect", "1920x1080@60", "-n", "3", "--input", avi), 0)
        self.assertEqual(check("--expect", "1280x720@60", "-n", "3", "--input", avi), 1)

    def test_640x480_upscaled_heavy_mjpeg(self):
        avi = self.mjpeg(640, 480, 60, [3, 9], q=25)
        self.assertEqual(check("--expect", "640x480@60", "-n", "2", "--input", avi), 0)

    def test_skip_discards_corrupt_first_frame(self):
        avi = self.mjpeg(1280, 720, 60, [None, 0, 40, 80], q=10)
        self.assertEqual(check("--expect", "1280x720@60", "-n", "3", "--skip", "1",
                               "--input", avi), 0)
        self.assertEqual(check("--expect", "1280x720@60", "-n", "4", "--input", avi), 1)

    def test_static_pattern_fails_motion(self):
        avi = self.mjpeg(1280, 720, 60, [5, 5], q=10)
        self.assertEqual(check("--expect", "1280x720@60", "-n", "2", "--input", avi), 1)

    def test_dark_frame_is_no_signal(self):
        ppm = os.path.join(self.d, "dark.ppm")
        with open(ppm, "wb") as f:
            f.write(b"P6 1280 720 255\n" + b"\x07" * (1280 * 720 * 3))
        jpg = os.path.join(self.d, "dark.jpg")
        ffmpeg("-i", ppm, "-c:v", "mjpeg", "-q:v", "10", jpg)
        self.assertEqual(check("--expect", "nosignal", "-n", "1", "--input", jpg), 0)
        self.assertEqual(check("--expect", "1280x720@60", "-n", "1", "--input", jpg), 1)


if __name__ == "__main__":
    unittest.main(verbosity=2)
