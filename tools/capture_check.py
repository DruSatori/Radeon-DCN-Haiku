#!/usr/bin/env python3
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
"""Capture decoder (plan P2b.2): grab frames from the Kiwi HDMI capture on the
dev PC, classify each as "no signal" or "pattern", decode the test pattern.

  capture_check.py --expect 1280x720@60 [-n 5] [--size 1280x720] [--fps 30] [--skip 1]
  capture_check.py --expect nosignal
  capture_check.py --expect 1920x1080@60 --input grab.avi   # decode a file

Needs ffmpeg on PATH (winget Gyan.FFmpeg). Exit 0 PASS, 1 FAIL, 2 usage or
ffmpeg error, 3 the vendor app CytrenceKiwi holds the device (never killed).

PATTERN ASSUMPTION (the kernel's header comment is authoritative; align here).
Source W x H, black background, everything a fraction of W/H except the border:
  bars    y in [H/8, H/2): 8 vertical bars of W/8, left to right
          white yellow cyan green magenta red blue black (full intensity)
  id      y in [5H/8, 11H/16): 32 cells of W/32, white = 1, MSB at the left;
          y in [11H/16, 3H/4): the same 32 cells inverted.
          bits 31..20 h_active, 19..8 v_active, 7..0 refresh in Hz
  motion  y in [13H/16, 15H/16): one white bar on black, W/32 wide, stepped
          by the CPU thread (any step); only its position is decoded
  border  white lines 4 px wide whose outer edge is 4 px inside every edge
          (x in [4,8) and [W-8,W-4), y in [4,8) and [H-8,H-4)), drawn on top
The capture is assumed to stretch the whole source frame onto the capture
frame (no letterbox, no crop).
"""
import argparse
import re
import subprocess
import sys

DEVICE_RE = re.compile(r'"(Cytrence Kiwi \([^)"]*\))" \(video\)')
BARS = ["white", "yellow", "cyan", "green", "magenta", "red", "blue", "black"]
BAR_RGB = [(1, 1, 1), (1, 1, 0), (0, 1, 1), (0, 1, 0), (1, 0, 1), (1, 0, 0), (0, 0, 1), (0, 0, 0)]


def fail(code, msg):
    print(msg, file=sys.stderr)
    sys.exit(code)


def vendor_app_running():
    out = subprocess.run(["tasklist", "/FI", "IMAGENAME eq CytrenceKiwi.exe", "/NH"],
                         capture_output=True, text=True).stdout
    return "cytrencekiwi" in out.lower()


def find_device():
    err = subprocess.run(["ffmpeg", "-hide_banner", "-list_devices", "true", "-f", "dshow",
                          "-i", "dummy"], capture_output=True, text=True).stderr
    m = DEVICE_RE.search(err)
    if not m:
        fail(2, "no 'Cytrence Kiwi (...)' video device in the DirectShow list")
    return m.group(1)


def read_frames(args):
    """Run ffmpeg once, return [(w, h, rgb bytes)] parsed from a PPM stream."""
    if args.input:
        src = ["-i", args.input]
    else:
        src = ["-f", "dshow", "-vcodec", "mjpeg", "-video_size", args.size,
               "-framerate", str(args.fps), "-i", "video=" + (args.device or find_device())]
    cmd = ["ffmpeg", "-hide_banner", "-loglevel", "error"] + src + [
        "-frames:v", str(args.n + args.skip), "-f", "image2pipe", "-vcodec", "ppm", "-"]
    p = subprocess.run(cmd, capture_output=True)
    if p.returncode != 0 or not p.stdout:
        fail(2, "ffmpeg failed: " + p.stderr.decode(errors="replace").strip())
    data, frames, pos = p.stdout, [], 0
    while pos < len(data):
        m = re.compile(rb"P6\s+(\d+)\s+(\d+)\s+255\s").match(data, pos)
        if not m:
            fail(2, "unexpected ffmpeg PPM output at byte %d" % pos)
        w, h = int(m.group(1)), int(m.group(2))
        frames.append((w, h, data[m.end():m.end() + w * h * 3]))
        pos = m.end() + w * h * 3
    return frames


class Frame:
    def __init__(self, w, h, rgb):
        self.w, self.h, self.rgb = w, h, rgb

    def px(self, x, y):
        x = min(max(int(x), 0), self.w - 1)
        y = min(max(int(y), 0), self.h - 1)
        i = (y * self.w + x) * 3
        return self.rgb[i], self.rgb[i + 1], self.rgb[i + 2]

    def patch(self, fx, fy, r):
        """Per-channel median of a (2r+1)^2 patch centred on fractional (fx, fy)."""
        cx, cy = fx * self.w, fy * self.h
        pts = [self.px(cx + dx, cy + dy) for dx in range(-r, r + 1) for dy in range(-r, r + 1)]
        return tuple(sorted(p[c] for p in pts)[len(pts) // 2] for c in range(3))

    def luma(self, x, y):
        r, g, b = self.px(x, y)
        return (r * 3 + g * 6 + b) // 10


BRIGHT = bytes(0 if v < 40 else 1 for v in range(256))


def no_signal(f):
    # a dark link grabs as uniform ~0x07; MJPEG noise leaves a few stray bytes
    return f.rgb.translate(BRIGHT).count(1) < len(f.rgb) // 1000


def decode(f):
    """Return a dict of decoded fields, or raise ValueError naming what failed."""
    r = max(1, min(f.w, f.h) // 160)
    bars = []
    for i in range(8):
        rgb = f.patch((i + 0.5) / 8, 5 / 16, r)
        bits = tuple(int(c >= 128) for c in rgb)
        bars.append(BARS[BAR_RGB.index(bits)])
    word = 0
    for i in range(32):
        a = sum(f.patch((i + 0.5) / 32, 21 / 32, r))
        b = sum(f.patch((i + 0.5) / 32, 23 / 32, r))
        if abs(a - b) < 3 * 64:
            raise ValueError("id strip cell %d ambiguous (%d vs %d)" % (i, a, b))
        word = word << 1 | (a > b)
    sw, sh, hz = word >> 20, (word >> 8) & 0xfff, word & 0xff
    if not (sw and sh):
        raise ValueError("id strip decodes to %dx%d" % (sw, sh))
    sx, sy = f.w / sw, f.h / sh  # capture px per source px
    border = {}
    for side, (x, y, dx, dy) in {
        "left": (6 * sx, f.h * 9 / 16, 1, 0), "right": (f.w - 1 - 6 * sx, f.h * 9 / 16, -1, 0),
        "top": (f.w / 2, 6 * sy, 0, 1), "bottom": (f.w / 2, f.h - 1 - 6 * sy, 0, -1),
    }.items():
        line = max(f.luma(x + k * abs(dx), y + k * abs(dy)) for k in range(-3, 4))
        inside = f.luma(x + dx * max(6, 16 * sx), y + dy * max(6, 16 * sy))
        border[side] = line >= 96 and inside < 64
    ly = f.h * 7 / 8
    lit = [x for x in range(f.w) if sum(f.luma(x, ly + d) for d in (-2, 0, 2)) >= 3 * 128]
    bar_x = (sum(lit) / len(lit) / f.w) if lit else None
    return {"bars": bars, "mode": "%dx%d@%d" % (sw, sh, hz), "border": border, "bar_x": bar_x}


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--expect", required=True, help="WxH@Hz of the source, or 'nosignal'")
    ap.add_argument("-n", type=int, default=5, help="frames to grab (default 5)")
    ap.add_argument("--size", default="1280x720", help="capture mode (640x480..1280x960)")
    ap.add_argument("--fps", type=int, default=30)
    ap.add_argument("--device", help="DirectShow name; default: the 'Cytrence Kiwi (...)' entry")
    ap.add_argument("--input", help="decode this image/video file instead of grabbing")
    ap.add_argument("--skip", type=int, help="leading frames to discard; the first live MJPEG "
                    "frame is a stale warm-up frame (default 1 live, 0 with --input)")
    args = ap.parse_args()
    if args.skip is None:
        args.skip = 0 if args.input else 1
    if args.expect != "nosignal" and not re.fullmatch(r"\d+x\d+@\d+", args.expect):
        fail(2, "--expect must be WxH@Hz or nosignal")
    if not args.input and vendor_app_running():
        fail(3, "CytrenceKiwi is running and holds the capture device; close it and retry")

    frames = read_frames(args)
    ok, positions = len(frames) > args.skip, []
    for i, (w, h, rgb) in enumerate(frames):
        if i < args.skip:
            print("frame %d %dx%d: discarded (warm-up)" % (i, w, h))
            continue
        f = Frame(w, h, rgb)
        if no_signal(f):
            print("frame %d %dx%d: no signal" % (i, w, h))
            ok &= args.expect == "nosignal"
            continue
        try:
            d = decode(f)
        except ValueError as e:
            print("frame %d %dx%d: signal, pattern not decoded: %s" % (i, w, h, e))
            ok = False
            continue
        good = (d["bars"] == BARS and all(d["border"].values()) and d["bar_x"] is not None
                and d["mode"] == args.expect)
        print("frame %d %dx%d: pattern mode=%s bars=%s border=%s bar_x=%s -> %s" % (
            i, w, h, d["mode"], "ok" if d["bars"] == BARS else ",".join(d["bars"]),
            ",".join(k for k, v in d["border"].items() if v) or "none",
            "-" if d["bar_x"] is None else "%.3f" % d["bar_x"], "ok" if good else "bad"))
        ok &= good
        positions.append(d["bar_x"])
    if len(positions) > 1:
        moved = len({round(p, 3) for p in positions if p is not None}) > 1
        print("motion: %s" % ("yes" if moved else "no"))
        ok &= moved
    print("PASS" if ok else "FAIL", "(expect %s)" % args.expect)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
