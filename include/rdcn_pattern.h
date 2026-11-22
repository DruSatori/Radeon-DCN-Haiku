/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * The head test pattern (docs/AMDGPU-P2B-PLAN.md 2.10), drawn into a scanout
 * slot before a dev modeset and read by the capture decoder
 * (tools/capture_check.py, P2b.2).
 *
 * PATTERN SPEC v1 (the decoder's contract; bump the version on any change)
 *   Surface W x H (W >= 256, H >= 240), 32 bpp XRGB8888 (bytes B, G, R, X in
 *   memory), X = 0xff. All divisions below are integer: "k H / n" is
 *   floor(k * H / n). Colours are full range (channels 0x00 or 0xff).
 *   background  black 000000
 *   bars        y in [H/8, H/2): 8 vertical bars, bar i is the x with
 *               8 x / W = i, left to right: white ffffff,
 *               yellow ffff00, cyan 00ffff, green 00ff00, magenta ff00ff,
 *               red ff0000, blue 0000ff, black 000000
 *   id          y in [5H/8, 11H/16): 32 cells, cell k is the x with
 *               32 x / W = k, white when bit 31 - k of the id
 *               is 1 (MSB at the left), else black;
 *               y in [11H/16, 3H/4): the same cells inverted
 *               id = h_active << 20 | v_active << 8 | (refresh rounded to Hz & 0xff)
 *   motion      y in [13H/16, 15H/16): one white bar x in [bar, bar + W/32)
 *               on black; bar is the caller's (0 <= bar <= W - W/32) and a
 *               stepping thread moves it between frames (P2b.4)
 *   border      on top of everything: white where 4 <= d < 8, with
 *               d = min(x, y, W - 1 - x, H - 1 - y) (a 4 px box whose outer
 *               edge is 4 px inside every edge; d < 4 stays background)
 *   Every other pixel is static.
 */
#ifndef RDCN_PATTERN_H
#define RDCN_PATTERN_H

#include "dcn_backend.h"

#define RDCN_PATTERN_VERSION	1

static inline uint32
rdcn_pattern_id(uint32 w, uint32 h, uint32 hz)
{
	return (w & 0xfff) << 20 | (h & 0xfff) << 8 | (hz & 0xff);
}

static inline uint32
rdcn_pattern_px(uint32 x, uint32 y, uint32 w, uint32 h, uint32 id, uint32 bar)
{
	static const uint32 kBar[8] = { 0xffffffff, 0xffffff00, 0xff00ffff, 0xff00ff00,
		0xffff00ff, 0xffff0000, 0xff0000ff, 0xff000000 };
	uint32 d = x < y ? x : y;
	d = w - 1 - x < d ? w - 1 - x : d;
	d = h - 1 - y < d ? h - 1 - y : d;
	if (d >= 4 && d < 8)
		return 0xffffffff;
	if (y >= h / 8 && y < h / 2)
		return kBar[x * 8 / w];
	if (y >= 5 * h / 8 && y < 3 * h / 4) {
		bool one = (id >> (31 - x * 32 / w) & 1) != 0;
		return one != (y >= 11 * h / 16) ? 0xffffffff : 0xff000000;
	}
	if (y >= 13 * h / 16 && y < 15 * h / 16 && x >= bar && x < bar + w / 32)
		return 0xffffffff;
	return 0xff000000;
}

/* d (pitch in pixels) <- the pattern; false below the spec's minimum or a bar outside */
static inline bool
rdcn_pattern_fill(uint32* d, uint32 pitchPx, uint32 w, uint32 h, uint32 id, uint32 bar)
{
	if (w < 256 || h < 240 || pitchPx < w || bar + w / 32 > w)
		return false;
	for (uint32 y = 0; y < h; y++)
		for (uint32 x = 0; x < w; x++)
			d[(size_t)y * pitchPx + x] = rdcn_pattern_px(x, y, w, h, id, bar);
	return true;
}

#endif	/* RDCN_PATTERN_H */
