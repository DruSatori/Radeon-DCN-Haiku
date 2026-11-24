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
 * app_server's bitmap (space, bpr bytes per row) to out[pitch * h], the rows padded with 0.
 * B_RGBA32 straight alpha, B_RGB32 forced opaque; anything else, a bad size or a short row is
 * B_BAD_VALUE (app_server then draws the cursor in software)
 */
static inline status_t
rdcn_cursor_convert(uint32 space, const void* bits, uint32 bpr, uint32 w, uint32 h, uint32 hx,
	uint32 hy, uint32* out)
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
			out[y * pitch + x] = rdcn_premul(space == RDCN_SPACE_RGB32 ? p | 0xff000000u : p);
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

#endif	/* RDCN_CURSOR_H */
