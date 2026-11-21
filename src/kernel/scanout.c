/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Scanout surfaces (P1d plan 5.2, 7.2). The host is the single owner of
 * VRAM policy: every surface handed to the backend lies in [8 MiB, 64 MiB),
 * above the GOP surface (VRAM 0, 0x7e9000 bytes) and below the carve-out
 * (64 MiB: DC slice, PSP buffers) and the TMR (128 MiB). Buffers A and B
 * are 8 MiB each at 32 and 40 MiB (P1a used 32 MiB).
 * P1d.3: buffer A is filled through a write-combined BAR0 mapping with the
 * test image (test_image). shortcut: B (the P1d.4 bar pattern) is not filled yet.
 */
#include "host.h"

#include <stdlib.h>
#include <string.h>

#define SCANOUT_FIRST	(8ull << 20)
#define SCANOUT_END	(64ull << 20)
#define BUFFER_SIZE	(8ull << 20)

/* the static marker (P1a's box) and the colour/range patches below it (plan 6.3) */
#define BOX_W		400
#define BOX_H		200
#define BOX_BORDER	8
#define PATCH		112	/* 3 x (112 + 2 x 4) + 2 x 20 = BOX_W */
#define PATCH_FRAME	4
#define PATCH_GAP	20
#define MAGENTA		0xffff00ffu
#define WHITE		0xffffffffu
#define GREY		0xff808080u
#define BLACK		0xff000000u
static const uint32 kPatch[3] = { BLACK, GREY, WHITE };

static void
rect(uint32* d, uint32 pitchPx, uint32 x, uint32 y, uint32 w, uint32 h, uint32 c)
{
	for (uint32 j = 0; j < h; j++)
		for (uint32 i = 0; i < w; i++)
			d[(size_t)(y + j) * pitchPx + x + i] = c;
}

/* top-left of the box; the patches start BOX_H + PATCH_GAP below it */
static void
box_origin(uint32 w, uint32 h, uint32* x0, uint32* y0)
{
	*x0 = (w - BOX_W) / 2;
	*y0 = (h - BOX_H) / 2;
}

static uint32
patch_x(uint32 x0, int i)
{
	return x0 + (BOX_W - 3 * (PATCH + 2 * PATCH_FRAME) - 2 * PATCH_GAP) / 2
		+ i * (PATCH + 2 * PATCH_FRAME + PATCH_GAP);
}

/* the marker and patches read back as drawn (centre, border, frame of each) */
static bool
marker_ok(const volatile uint32* d, uint32 pitchPx, uint32 w, uint32 h)
{
	uint32 x0, y0;
	box_origin(w, h, &x0, &y0);
	uint32 py = y0 + BOX_H + PATCH_GAP;
#define PX(x, y)	d[(size_t)(y) * pitchPx + (x)]
	bool ok = PX(x0 + BOX_W / 2, y0 + BOX_H / 2) == MAGENTA && PX(x0, y0) == WHITE
		&& PX(x0 + BOX_W - 1, y0 + BOX_H - 1) == WHITE;
	for (int i = 0; i < 3; i++) {
		uint32 px = patch_x(x0, i);
		ok = ok && PX(px, py) == MAGENTA
			&& PX(px + PATCH_FRAME + PATCH / 2, py + PATCH_FRAME + PATCH / 2) == kPatch[i];
	}
#undef PX
	return ok;
}

/*
 * Plan 5.2/6.3 test image into d: a copy of the GOP picture s (so the only
 * visible change at the plane switch is the marker), checked by reading the
 * copy back, then a static magenta box with a white border at the centre and
 * black / mid-grey / white patches under it (colour and range against the
 * desktop). Nothing moves or blinks. bad: bit 0 copy, bit 1 marker mismatch.
 */
static bool
test_image(uint32* d, uint32 dp, const uint32* s, uint32 sp, uint32 w, uint32 h, uint32* bad)
{
	uint32 x0, y0;
	*bad = 4;
	if (w < BOX_W || h < 2 * (BOX_H + PATCH_GAP + PATCH + 2 * PATCH_FRAME))
		return false;
	uint64 sum = 0, back = 0;
	for (uint32 y = 0; y < h; y++)
		for (uint32 x = 0; x < w; x++) {
			uint32 v = s[(size_t)y * sp + x];
			d[(size_t)y * dp + x] = v;
			sum += v ^ (x * 0x9e3779b1u + y);	/* position-keyed: a shifted copy differs */
		}
	__asm__ __volatile__("sfence" ::: "memory");
	for (uint32 y = 0; y < h; y++)
		for (uint32 x = 0; x < w; x++)
			back += ((const volatile uint32*)d)[(size_t)y * dp + x] ^ (x * 0x9e3779b1u + y);
	*bad = sum != back;
	box_origin(w, h, &x0, &y0);
	rect(d, dp, x0, y0, BOX_W, BOX_H, WHITE);
	rect(d, dp, x0 + BOX_BORDER, y0 + BOX_BORDER, BOX_W - 2 * BOX_BORDER, BOX_H - 2 * BOX_BORDER,
		MAGENTA);
	uint32 py = y0 + BOX_H + PATCH_GAP;
	for (int i = 0; i < 3; i++) {
		uint32 px = patch_x(x0, i);
		rect(d, dp, px, py, PATCH + 2 * PATCH_FRAME, PATCH + 2 * PATCH_FRAME, MAGENTA);
		rect(d, dp, px + PATCH_FRAME, py + PATCH_FRAME, PATCH, PATCH, kPatch[i]);
	}
	__asm__ __volatile__("sfence" ::: "memory");
	*bad |= (uint32)!marker_ok(d, dp, w, h) << 1;
	return *bad == 0;
}

/*
 * P1d.3: buffer A <- the test image over the GOP surface gop, through a
 * write-combined mapping of BAR0 [0, end of A) (BAR0 is VRAM from 0, P1a).
 * Reads the GOP surface, writes only A, and unmaps again before returning.
 */
bool
scanout_fill(uint64 bar0, uint64 bar0Size, const dcn_surface* gop, const dcn_surface* a)
{
	uint64 end = a->carve_offset + BUFFER_SIZE;
	uint64 gopEnd = gop->carve_offset + (uint64)gop->pitch_bytes * gop->height;
	void* virt;
	uint32 bad;
	if (!scanout_valid(a) || (uint64)a->pitch_bytes * a->height > BUFFER_SIZE
		|| gop->width != a->width || gop->height != a->height || gop->pitch_bytes % 4 != 0
		|| gop->pitch_bytes < gop->width * 4 || gopEnd > a->carve_offset || bar0 == 0
		|| end > bar0Size) {
		report("scanout: fill refused: A 0x%llx or the GOP surface (0x%llx, pitch %u) out of"
			" range\n", (unsigned long long)a->carve_offset,
			(unsigned long long)gop->carve_offset, gop->pitch_bytes);
		return false;
	}
	bigtime_t t0 = system_time();
	area_id area = map_physical_memory(DRIVER_NAME " vram", bar0, end,
		B_ANY_KERNEL_ADDRESS | B_WRITE_COMBINING_MEMORY,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &virt);
	if (area < 0) {
		report("scanout: map BAR0 0x%llx bytes: %s\n", (unsigned long long)end, strerror(area));
		return false;
	}
	bool ok = test_image((uint32*)((uint8*)virt + a->carve_offset), a->pitch_bytes / 4,
		(const uint32*)((uint8*)virt + gop->carve_offset), gop->pitch_bytes / 4, a->width,
		a->height, &bad);
	delete_area(area);
	report("scanout: buffer A at VRAM 0x%llx: GOP copy %ux%u %s, marker and patches %s,"
		" %lld us\n", (unsigned long long)a->carve_offset, a->width, a->height,
		bad & 1 ? "READ-BACK MISMATCH" : "read back ok", bad & 6 ? "WRONG" : "ok",
		(long long)(system_time() - t0));
	return ok;
}

bool
scanout_valid(const dcn_surface* s)
{
	uint64 size = (uint64)s->pitch_bytes * s->height;
	return (s->format == DCN_FMT_XRGB8888 || s->format == DCN_FMT_ARGB8888)
		&& s->width >= 1 && s->width <= 16384 && s->height >= 1 && s->height <= 16384
		&& s->pitch_bytes >= (uint64)s->width * 4
		&& s->pitch_bytes % 256 == 0		/* 64 px: DC linear_pitch_alignment */
		&& s->carve_offset % 4096 == 0
		&& s->carve_offset >= SCANOUT_FIRST && s->carve_offset < SCANOUT_END
		&& size <= SCANOUT_END - s->carve_offset;
}

bool
scanout_buffer(int i, uint32 width, uint32 height, dcn_surface* s)
{
	memset(s, 0, sizeof(*s));
	if (i < 0 || i > 1)
		return false;
	s->carve_offset = (32ull << 20) + i * BUFFER_SIZE;
	s->pitch_bytes = (width * 4 + 255) & ~255u;
	s->width = width;
	s->height = height;
	s->format = DCN_FMT_XRGB8888;
	return scanout_valid(s) && (uint64)s->pitch_bytes * height <= BUFFER_SIZE;
}

void
scanout_selftest(void)
{
	dcn_surface a, b, t;
	bool ok = scanout_buffer(0, 1920, 1080, &a) && scanout_buffer(1, 1920, 1080, &b)
		&& a.carve_offset == 32ull << 20 && b.carve_offset == 40ull << 20
		&& a.pitch_bytes == 7680 && !scanout_buffer(2, 1920, 1080, &t)
		&& !scanout_buffer(0, 4096, 2160, &t);		/* 35 MB does not fit 8 MiB */
	t = a;
	t.carve_offset = 0;				/* the GOP surface */
	ok = ok && !scanout_valid(&t);
	t.carve_offset = 64ull << 20;			/* the carve-out */
	ok = ok && !scanout_valid(&t);
	t.carve_offset = (64ull << 20) - 4096;		/* runs into the carve-out */
	ok = ok && !scanout_valid(&t);
	t = a;
	t.pitch_bytes = 7680 + 4;
	ok = ok && !scanout_valid(&t);
	t = a;
	t.carve_offset += 256;
	ok = ok && !scanout_valid(&t);
	report("selftest: scanout surfaces A 0x%llx B 0x%llx pitch %u, range checks: %s\n",
		(unsigned long long)a.carve_offset, (unsigned long long)b.carve_offset, a.pitch_bytes,
		ok ? "PASS" : "FAIL");

	/* the test image in RAM (no GPU): copy checked, marker drawn, a corrupt pixel caught */
	enum { W = 800, H = 720, SP = 800, DP = 832 };
	uint32* src = malloc((size_t)SP * H * 4);
	uint32* dst = malloc((size_t)DP * H * 4);
	uint32 bad = 0, x0, y0;
	bool img = false, small = false, caught = false, outside = true;
	if (src != NULL && dst != NULL) {
		for (size_t i = 0; i < (size_t)SP * H; i++)
			src[i] = 0xff000000u | (uint32)(i * 2654435761u >> 8);
		memset(dst, 0x5a, (size_t)DP * H * 4);
		img = test_image(dst, DP, src, SP, W, H, &bad);
		for (uint32 y = 0; y < H; y++)		/* nothing past the width in each row */
			for (uint32 x = W; x < DP; x++)
				outside = outside && dst[(size_t)y * DP + x] == 0x5a5a5a5au;
		box_origin(W, H, &x0, &y0);
		outside = outside && dst[0] == src[0] && dst[(size_t)(H - 1) * DP + W - 1]
			== src[(size_t)(H - 1) * SP + W - 1];
		dst[(size_t)(y0 + BOX_H + PATCH_GAP + PATCH_FRAME + PATCH / 2) * DP
			+ patch_x(x0, 1) + PATCH_FRAME + PATCH / 2] = BLACK;	/* grey patch centre */
		caught = !marker_ok(dst, DP, W, H);
		small = !test_image(dst, DP, src, SP, W, 600, &bad);	/* too small for the marker */
	}
	free(src);
	free(dst);
	report("selftest: test image %ux%u (pitch %u -> %u px): copy and marker %s, rows not"
		" overrun %s, corrupt patch caught %s, too-small surface refused %s: %s\n", W, H, SP, DP,
		img ? "ok" : "FAIL", outside ? "yes" : "NO", caught ? "yes" : "NO", small ? "yes" : "NO",
		img && outside && caught && small ? "PASS" : "FAIL");
}
