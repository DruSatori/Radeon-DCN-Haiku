/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Scanout surfaces (P1d plan 5.2, 7.2). The host is the single owner of
 * VRAM policy: every surface handed to the backend lies in [8 MiB, 64 MiB),
 * above the GOP surface (VRAM 0, 0x7e9000 bytes) and below the carve-out
 * (64 MiB: DC slice, PSP buffers) and the TMR (128 MiB). Buffers A and B
 * are 8 MiB each at 32 and 40 MiB (P1a used 32 MiB).
 * shortcut: no BAR0 mapping and no buffer fill yet; P1d.3 (first plane
 * enable) maps BAR0 write-combined and fills A with the GOP copy + marker.
 */
#include "host.h"

#include <string.h>

#define SCANOUT_FIRST	(8ull << 20)
#define SCANOUT_END	(64ull << 20)
#define BUFFER_SIZE	(8ull << 20)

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
}
