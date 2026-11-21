/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Scanout surfaces (P1d plan 5.2, 7.2). The host is the single owner of
 * VRAM policy: every surface handed to the backend lies in [8 MiB, 64 MiB),
 * above the GOP surface (VRAM 0, 0x7e9000 bytes) and below the carve-out
 * (64 MiB: DC slice, PSP buffers) and the TMR (128 MiB). Buffers A and B
 * are 8 MiB each at 32 and 40 MiB (P1a used 32 MiB).
 * P1d.3: buffer A is filled through a write-combined BAR0 mapping with the
 * test image (test_image), built in RAM first and copied with an exact
 * read-back. P1d.4: B gets the same image; the flip loop then draws a grey
 * bar into the off-screen buffer before each flip (scanout_bar), restoring
 * the columns the bar leaves from the RAM image, so the bar steps 8 px per
 * frame across a static picture (plan 5.3: a moving bar, never a strobe).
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
/* P1d.4 state: the RAM image, the mapping of A/B kept for the flip loop, each bar's x */
static uint32* sImage;
static uint32 sImageW, sImageH;
static area_id sVram = -1;
static uint32* sBuf[2];
static uint32 sBufPitch;
static int32 sBarX[2] = { -1, -1 };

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

/* d <- s (w x h), then read back through d; the number of pixels that differ */
static uint32
copy_checked(uint32* d, uint32 dp, const uint32* s, uint32 sp, uint32 w, uint32 h)
{
	uint32 bad = 0;
	for (uint32 y = 0; y < h; y++)
		memcpy(d + (size_t)y * dp, s + (size_t)y * sp, w * 4);
	__asm__ __volatile__("sfence" ::: "memory");
	for (uint32 y = 0; y < h; y++)
		for (uint32 x = 0; x < w; x++)
			bad += ((const volatile uint32*)d)[(size_t)y * dp + x] != s[(size_t)y * sp + x];
	return bad;
}

/*
 * Move a buffer's bar (full height, SCANOUT_BAR_W wide, grey) from old (-1:
 * none) to x: the columns of the old bar that the new one does not cover get
 * the image back, the new bar's columns that the old one did not cover get
 * grey. Writes only columns [min(old, x), max(old, x) + SCANOUT_BAR_W).
 */
static void
bar_move(uint32* d, uint32 dp, const uint32* img, uint32 ip, uint32 h, int32 old, int32 x)
{
	for (uint32 y = 0; y < h; y++) {
		uint32* row = d + (size_t)y * dp;
		const uint32* src = img + (size_t)y * ip;
		for (int32 i = old; old >= 0 && i < old + SCANOUT_BAR_W; i++)
			if (i < x || i >= x + SCANOUT_BAR_W)
				row[i] = src[i];
		for (int32 i = x; i < x + SCANOUT_BAR_W; i++)
			if (old < 0 || i < old || i >= old + SCANOUT_BAR_W)
				row[i] = GREY;
	}
}

/* flip k's bar x: ping-pong over [0, width - SCANOUT_BAR_W] in SCANOUT_BAR_STEP steps */
uint32
scanout_bar_x(uint32 k, uint32 width)
{
	if (width < SCANOUT_BAR_W + SCANOUT_BAR_STEP)
		return 0;
	uint32 last = (width - SCANOUT_BAR_W) / SCANOUT_BAR_STEP;	/* positions 0..last */
	uint32 i = k % (2 * last);
	return (i <= last ? i : 2 * last - i) * SCANOUT_BAR_STEP;
}

/* P1d.4: buffer i (0 A, 1 B; off screen) gets its bar at x; the image elsewhere */
void
scanout_bar(int i, uint32 x)
{
	if (i < 0 || i > 1 || sBuf[i] == NULL || x + SCANOUT_BAR_W > sImageW)
		return;
	bar_move(sBuf[i], sBufPitch, sImage, sImageW, sImageH, sBarX[i], (int32)x);
	__asm__ __volatile__("sfence" ::: "memory");
	sBarX[i] = (int32)x;
}

void
scanout_release(void)
{
	if (sVram >= 0)
		delete_area(sVram);
	sVram = -1;
	sBuf[0] = sBuf[1] = NULL;
	free(sImage);
	sImage = NULL;
}

/*
 * P1d.3: buffer A <- the test image over the GOP surface gop (built in RAM,
 * then copied through a write-combined mapping of BAR0 [0, end of the last
 * buffer) and read back exactly; BAR0 is VRAM from 0, P1a). Reads the GOP
 * surface, writes only A (and B). b NULL (plane): unmaps before returning;
 * else (P1d.4) B gets the same image and the mapping stays for scanout_bar.
 */
bool
scanout_fill(uint64 bar0, uint64 bar0Size, const dcn_surface* gop, const dcn_surface* a,
	const dcn_surface* b)
{
	uint64 end = (b != NULL ? b->carve_offset : a->carve_offset) + BUFFER_SIZE;
	uint64 gopEnd = gop->carve_offset + (uint64)gop->pitch_bytes * gop->height;
	void* virt;
	uint32 bad = 4, badA = 0, badB = 0;
	if (!scanout_valid(a) || (uint64)a->pitch_bytes * a->height > BUFFER_SIZE
		|| gop->width != a->width || gop->height != a->height || gop->pitch_bytes % 4 != 0
		|| gop->pitch_bytes < gop->width * 4 || gopEnd > a->carve_offset || bar0 == 0
		|| end > bar0Size || (b != NULL && (!scanout_valid(b) || b->width != a->width
			|| b->height != a->height || b->pitch_bytes != a->pitch_bytes
			|| b->carve_offset != a->carve_offset + BUFFER_SIZE))) {
		report("scanout: fill refused: A 0x%llx, B or the GOP surface (0x%llx, pitch %u) out of"
			" range\n", (unsigned long long)a->carve_offset,
			(unsigned long long)gop->carve_offset, gop->pitch_bytes);
		return false;
	}
	bigtime_t t0 = system_time();
	scanout_release();
	sImage = malloc((size_t)a->width * a->height * 4);
	if (sImage == NULL) {
		report("scanout: no memory for the %ux%u image\n", a->width, a->height);
		return false;
	}
	area_id area = map_physical_memory(DRIVER_NAME " vram", bar0, end,
		B_ANY_KERNEL_ADDRESS | B_WRITE_COMBINING_MEMORY,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &virt);
	if (area < 0) {
		report("scanout: map BAR0 0x%llx bytes: %s\n", (unsigned long long)end, strerror(area));
		scanout_release();
		return false;
	}
	sVram = area;
	sImageW = a->width;
	sImageH = a->height;
	sBufPitch = a->pitch_bytes / 4;
	sBarX[0] = sBarX[1] = -1;
	bool ok = test_image(sImage, a->width, (const uint32*)((uint8*)virt + gop->carve_offset),
		gop->pitch_bytes / 4, a->width, a->height, &bad);
	sBuf[0] = (uint32*)((uint8*)virt + a->carve_offset);
	if (ok)
		badA = copy_checked(sBuf[0], sBufPitch, sImage, a->width, a->width, a->height);
	if (ok && b != NULL) {
		sBuf[1] = (uint32*)((uint8*)virt + b->carve_offset);
		badB = copy_checked(sBuf[1], sBufPitch, sImage, a->width, a->width, a->height);
	}
	ok = ok && badA == 0 && badB == 0;
	report("scanout: buffer A at VRAM 0x%llx%s: GOP copy %ux%u %s, marker and patches %s;"
		" pixels differing on VRAM read-back A %u B %u, %lld us\n",
		(unsigned long long)a->carve_offset, b != NULL ? " and B (same image)" : "", a->width,
		a->height, bad & 1 ? "READ-BACK MISMATCH" : "read back ok", bad & 6 ? "WRONG" : "ok",
		badA, badB, (long long)(system_time() - t0));
	if (!ok || b == NULL)
		scanout_release();
	return ok;
}

/* P2a variant S: the surface adopt_boot found lit at load (the GOP's), accepted as is */
static dcn_surface sAdopted;
static bool sHaveAdopted;

void
scanout_adopt(const dcn_surface* s)
{
	sHaveAdopted = s != NULL;
	if (s != NULL)
		sAdopted = *s;
}

bool
scanout_valid(const dcn_surface* s)
{
	uint64 size = (uint64)s->pitch_bytes * s->height;
	if (sHaveAdopted && s->carve_offset == sAdopted.carve_offset
		&& s->pitch_bytes == sAdopted.pitch_bytes && s->width == sAdopted.width
		&& s->height == sAdopted.height && s->format == sAdopted.format)
		return true;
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

/*
 * P1d.4 bar in RAM: two buffers (pitch past the width, padding poisoned)
 * driven as the flip loop does for two full ping-pong sweeps; after every
 * move the buffer is exactly the image with the bar at x (so each frame
 * differs from the last only in the bar), x stays inside the width, steps
 * are SCANOUT_BAR_STEP and both ends are reached.
 */
static void
bar_selftest(void)
{
	enum { W = 800, H = 12, DP = 832 };
	uint32 last = (W - SCANOUT_BAR_W) / SCANOUT_BAR_STEP, n = 4 * last + 1;
	uint32* img = malloc((size_t)W * H * 4);
	uint32* buf[2] = { malloc((size_t)DP * H * 4), malloc((size_t)DP * H * 4) };
	int32 old[2] = { -1, -1 };
	uint32 wrong = 0, range = 0, steps = 0, ends = 0, prev = 0;
	if (img == NULL || buf[0] == NULL || buf[1] == NULL)
		wrong = 1;
	for (size_t i = 0; wrong == 0 && i < (size_t)W * H; i++)
		img[i] = 0xff000000u | (uint32)(i * 2654435761u >> 8);
	for (int b = 0; wrong == 0 && b < 2; b++) {
		memset(buf[b], 0x5a, (size_t)DP * H * 4);
		for (uint32 y = 0; y < H; y++)
			memcpy(buf[b] + (size_t)y * DP, img + (size_t)y * W, W * 4);
	}
	for (uint32 k = 0; wrong == 0 && k < n; k++) {
		int t = (k + 1) & 1;	/* the flip loop's target: B first, A on screen */
		uint32 x = scanout_bar_x(k, W);
		range += x + SCANOUT_BAR_W > W || x % SCANOUT_BAR_STEP != 0;
		steps += k > 0 && x != prev + SCANOUT_BAR_STEP && x + SCANOUT_BAR_STEP != prev;
		ends += x == 0 || x == last * SCANOUT_BAR_STEP;
		prev = x;
		if (range != 0)
			break;
		bar_move(buf[t], DP, img, W, H, old[t], (int32)x);
		old[t] = (int32)x;
		for (uint32 y = 0; y < H; y++)
			for (uint32 i = 0; i < DP; i++) {
				uint32 want = i >= W ? 0x5a5a5a5au : i >= x && i < x + SCANOUT_BAR_W ? GREY
					: img[(size_t)y * W + i];
				wrong += buf[t][(size_t)y * DP + i] != want;
			}
	}
	free(img);
	free(buf[0]);
	free(buf[1]);
	/* k = 0 .. 4 last: the ends at k = 0, last, 2 last, 3 last, 4 last */
	bool ok = wrong == 0 && range == 0 && steps == 0 && ends == 5;
	report("selftest: bar %u px grey, %u px/flip, %u positions over %u px, %u flips over 2"
		" buffers: pixels wrong %u, out of range %u, uneven steps %u, ends reached %u of 5: %s\n",
		SCANOUT_BAR_W, SCANOUT_BAR_STEP, last + 1, W, n, wrong, range, steps, ends,
		ok ? "PASS" : "FAIL");
}

void
scanout_selftest(void)
{
	dcn_surface a, b, t, keep = sAdopted;
	bool had = sHaveAdopted;
	scanout_adopt(NULL);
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
	/* P2a: the adopted surface (GOP, VRAM 0) exactly, nothing near it */
	dcn_surface g = { 0, 7680, 1920, 1080, DCN_FMT_ARGB8888 };
	scanout_adopt(&g);
	ok = ok && scanout_valid(&g) && scanout_valid(&a);
	t = g;
	t.format = DCN_FMT_XRGB8888;
	ok = ok && !scanout_valid(&t);
	t = g;
	t.height = 1081;
	ok = ok && !scanout_valid(&t);
	t = g;
	t.carve_offset = 4096;
	ok = ok && !scanout_valid(&t);
	scanout_adopt(had ? &keep : NULL);
	report("selftest: scanout surfaces A 0x%llx B 0x%llx pitch %u, range and adopted-surface"
		" checks: %s\n", (unsigned long long)a.carve_offset, (unsigned long long)b.carve_offset,
		a.pitch_bytes, ok ? "PASS" : "FAIL");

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
	bar_selftest();
}
