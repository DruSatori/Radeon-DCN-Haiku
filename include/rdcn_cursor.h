/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * The hardware cursor's surface and shape rules (docs/AMDGPU-P2C-PLAN.md 2.1,
 * 2.5, decision 4): limits, the pitch, the A/B buffers in the VRAM reserve,
 * the straight-to-premultiplied ARGB converter and the test shapes. Portable
 * C on the backend types: the accelerant converts with it, the kernel checks
 * with it, the host tests run it.
 */
#ifndef RDCN_CURSOR_H
#define RDCN_CURSOR_H

#include <string.h>

#include "dcn_backend.h"

#define RDCN_CURSOR_MAX		128	/* decision 4: width and height; pitch 64 or 128 */
#define RDCN_CURSOR_HOT_MAX	255	/* HOT_SPOT is 8 bits per axis */
/* the reserve [56, 64) MiB (modeset.h RDCN_SLOT_RESERVE): A at 56 MiB, B 256 KiB above, each
 * 256 x 256 x 4 (the hardware maximum), 4 KiB aligned (decision 5) */
#define RDCN_CURSOR_VRAM	(56ull << 20)
#define RDCN_CURSOR_BUF_BYTES	(256u << 10)
#define RDCN_CURSOR_MAP_BYTES	(2 * RDCN_CURSOR_BUF_BYTES)
#define RDCN_CURSOR_BUF(i)	(RDCN_CURSOR_VRAM + (uint64)(i) * RDCN_CURSOR_BUF_BYTES)

/* Haiku's color_space codes (GraphicsDefs.h) the converter takes */
enum { RDCN_SPACE_RGB32 = 0x0008, RDCN_SPACE_RGBA32 = 0x2008 };

/* the pitch in pixels for width w: 64, 128 or 256 (the CURSOR_PITCH values); 0: too wide */
static inline uint32
rdcn_cursor_pitch(uint32 w)
{
	return w == 0 ? 0 : w <= 64 ? 64 : w <= 128 ? 128 : w <= 256 ? 256 : 0;
}

/* a shape the hardware path takes: 1..max per axis, the pitch of its width, a hotspot
 * inside the shape (DC: "hotspot must be smaller than the cursor size") and <= 255 */
static inline bool
rdcn_cursor_ok(uint32 w, uint32 h, uint32 pitch, uint32 hx, uint32 hy)
{
	return w >= 1 && h >= 1 && w <= RDCN_CURSOR_MAX && h <= RDCN_CURSOR_MAX
		&& pitch == rdcn_cursor_pitch(w) && hx < w && hy < h && hx <= RDCN_CURSOR_HOT_MAX
		&& hy <= RDCN_CURSOR_HOT_MAX;
}

/* the buffer to fill next: the one not scanned (in_use -1: none yet, A) */
static inline int
rdcn_cursor_idle(int in_use)
{
	return in_use == 0 ? 1 : 0;
}

/* straight alpha to premultiplied (CURSOR_MODE 2): each colour c * a / 255, rounded */
static inline uint32
rdcn_premul(uint32 p)
{
	uint32 a = p >> 24, r = (p >> 16 & 0xff) * a, g = (p >> 8 & 0xff) * a, b = (p & 0xff) * a;
	return a << 24 | (r + 127) / 255 << 16 | (g + 127) / 255 << 8 | (b + 127) / 255;
}

/*
 * A bitmap (space, bpr bytes per row) to out[pitch * h], the rows padded with 0. B_RGB32 forced
 * opaque; B_RGBA32 premultiplied when premul (the dev shapes are straight alpha), copied as is
 * otherwise (app_server's cursors are already premultiplied: CursorManager.cpp, and its software
 * cursor blends them so). Anything else, a bad size or a short row is B_BAD_VALUE (app_server
 * then draws the cursor in software)
 */
static inline status_t
rdcn_cursor_convert(uint32 space, const void* bits, uint32 bpr, uint32 w, uint32 h, uint32 hx,
	uint32 hy, uint32* out, bool premul)
{
	uint32 pitch = rdcn_cursor_pitch(w);
	if ((space != RDCN_SPACE_RGBA32 && space != RDCN_SPACE_RGB32) || bits == NULL
		|| !rdcn_cursor_ok(w, h, pitch, hx, hy) || bpr < w * 4)
		return B_BAD_VALUE;
	memset(out, 0, (size_t)pitch * h * 4);
	for (uint32 y = 0; y < h; y++) {
		const uint8* row = (const uint8*)bits + (size_t)y * bpr;
		for (uint32 x = 0; x < w; x++) {
			uint32 p;
			memcpy(&p, row + x * 4, 4);	/* B, G, R, A in memory: host order 0xAARRGGBB */
			p = space == RDCN_SPACE_RGB32 ? p | 0xff000000u : p;
			out[y * pitch + x] = premul ? rdcn_premul(p) : p;
		}
	}
	return B_OK;
}

/*
 * The test shapes (dev commands and the host tests): an n x n arrow, tip at (0, 0), black edge,
 * white inside, with a straight-alpha red ramp right of the arrow (the alpha edges) and the rest
 * transparent. Straight-alpha B_RGBA32, n x n, bpr n * 4
 */
static inline void
rdcn_cursor_arrow(uint32 n, uint32* px)
{
	for (uint32 y = 0; y < n; y++)
		for (uint32 x = 0; x < n; x++)
			px[y * n + x] = x > y ? (y >= n / 2 ? (x * 255 / (n - 1)) << 24 | 0xff0000 : 0)
				: x == 0 || x == y || y == n - 1 ? 0xff000000u : 0xffffffffu;
}

/*
 * P2c.3 test shapes (dev commands, host tests), straight-alpha B_RGBA32, w x w, bpr w * 4, the
 * width in *w. SIZE: the arrow of n with its white fill in one colour per size, so the user can
 * name it (16 red, 32 green, 64 blue, 128 yellow); hotspot at the tip. ALPHA: 64x64 white, opaque
 * inside, the outer 16 px ramping to alpha 0 at the edge (alpha 17 per pixel inwards). CROSS:
 * 33x33, a 1-px magenta cross through (16, 16) with a 1-px gap round a black centre pixel: the
 * hotspot pixel. A and B: 64x64 opaque red and green with a black edge (a torn flip shows both)
 */
enum { RDCN_TEST_SIZE, RDCN_TEST_ALPHA, RDCN_TEST_CROSS, RDCN_TEST_A, RDCN_TEST_B };

static inline void
rdcn_cursor_test(int kind, uint32 n, uint32* px, uint32* w)
{
	static const uint32 kSize[4] = { 0xffff0000u, 0xff00ff00u, 0xff0000ffu, 0xffffff00u };
	if (kind == RDCN_TEST_SIZE) {
		rdcn_cursor_arrow(n, px);
		for (uint32 k = 0; k < n * n; k++)
			px[k] = px[k] == 0xffffffffu ? kSize[n >= 128 ? 3 : n >= 64 ? 2 : n >= 32 ? 1 : 0] : px[k];
		*w = n;
		return;
	}
	*w = kind == RDCN_TEST_CROSS ? 33 : 64;
	for (uint32 y = 0; y < *w; y++)
		for (uint32 x = 0; x < *w; x++) {
			uint32 e = x < y ? x : y, f = *w - 1 - (x > y ? x : y);	/* to the nearer edges */
			uint32 d = e < f ? e : f, c = x == 16 || y == 16, r;	/* d: to the nearest edge */
			if (kind == RDCN_TEST_ALPHA)
				r = (d >= 15 ? 255u : d * 17) << 24 | 0xffffff;
			else if (kind == RDCN_TEST_CROSS)
				r = x == 16 && y == 16 ? 0xff000000u
					: c && (x < 15 || x > 17 || y < 15 || y > 17) ? 0xffff00ffu : 0;
			else
				r = d == 0 ? 0xff000000u : kind == RDCN_TEST_A ? 0xffff0000u : 0xff00ff00u;
			px[y * *w + x] = r;
		}
}

/* a cursor at (x, y) with hotspot (hx, hy), w x h, shows on a W x H plane (DC's off-edge rules,
 * hubp2_cursor_set_position) */
static inline bool
rdcn_cursor_visible(int32 x, int32 y, uint32 hx, uint32 hy, uint32 w, uint32 h, uint32 W, uint32 H)
{
	int32 sx = x - (int32)hx, sy = y - (int32)hy;
	return sx < (int32)W && sx + (int32)w > 0 && sy < (int32)H && sy + (int32)h > 0;
}

/* P2c.3 per-move latency: 1-us buckets below RDCN_HIST_US, the rest counted over; nearest rank */
#define RDCN_HIST_US	2048
struct rdcn_hist { uint32 n, over, max, b[RDCN_HIST_US]; };

static inline void
rdcn_hist_add(struct rdcn_hist* h, uint32 us)
{
	h->n++;
	h->max = us > h->max ? us : h->max;
	if (us < RDCN_HIST_US)
		h->b[us]++;
	else
		h->over++;
}

/* the smallest us with at least pct % of the samples at or below it (0: no samples); a rank in
 * the overflow returns max, an upper bound */
static inline uint32
rdcn_hist_pct(const struct rdcn_hist* h, uint32 pct)
{
	uint64 need = ((uint64)h->n * pct + 99) / 100, c = 0;
	for (uint32 i = 0; h->n != 0 && i < RDCN_HIST_US; i++)
		if ((c += h->b[i]) >= need)
			return i;
	return h->max;
}

#endif	/* RDCN_CURSOR_H */
