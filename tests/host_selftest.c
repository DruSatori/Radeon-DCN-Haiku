/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Host self-checks for the P2b.0 logic (docs/AMDGPU-P2B-PLAN.md 4, P2b.0):
 * the EDID mode lists of the three fixtures, the pattern generator against a
 * reference decoder (also after a nearest-neighbour rescale to 1280x720), the
 * modeset machine and the slot allocator (rdcn_ms_selftest, the same code the
 * kernel's selftest command runs). Built and run by tools/check_build.sh:
 *   cc -Iinclude -Isrc/kernel tests/host_selftest.c src/kernel/modeset.c
 *   ./a.out docs/trace
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rdcn_edid.h"
#include "rdcn_pattern.h"
#include "modeset.h"

static int sBad;

static void
check(int ok, const char* what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	sBad += !ok;
}

static void
say(const char* fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
}

/* a docs/trace/p2b-edid-*.txt fixture: '#' lines skipped, hex bytes otherwise */
static size_t
load(const char* dir, const char* name, uint8* buf, size_t max)
{
	char path[512], line[256];
	size_t n = 0;
	snprintf(path, sizeof(path), "%s/p2b-edid-%s.txt", dir, name);
	FILE* f = fopen(path, "r");
	if (f == NULL)
		return 0;
	while (fgets(line, sizeof(line), f) != NULL) {
		unsigned v;
		if (line[0] == '#')
			continue;
		for (char* p = line; n < max && sscanf(p, "%2x", &v) == 1; p += 2)
			buf[n++] = (uint8)v;
	}
	fclose(f);
	return n;
}

/* "WxH@Hz ..." of the list; clocks of the entries named in clk ("WxH@Hz=kHz") must match */
static void
list_case(const char* dir, const char* name, int policy, const char* want, const char* clk)
{
	static uint8 e[2048];
	dcn_mode m[RDCN_LIST_MAX];
	struct rdcn_sink k;
	char got[1024] = "", what[1400], one[32];
	size_t len = load(dir, name, e, sizeof(e));
	uint32 n = rdcn_edid_list(e, len, policy, &k, m, RDCN_LIST_MAX);
	for (uint32 i = 0; i < n; i++) {
		snprintf(one, sizeof(one), "%s%ux%u@%u", i ? " " : "", m[i].hdisplay, m[i].vdisplay,
			rdcn_hz(&m[i]));
		strcat(got, one);
	}
	bool clocks = true;
	for (const char* p = clk; p != NULL && *p != '\0';) {
		unsigned w, h, hz, khz;
		int used = 0;
		if (sscanf(p, "%ux%u@%u=%u%n", &w, &h, &hz, &khz, &used) != 4)
			break;
		bool found = false;
		for (uint32 i = 0; i < n; i++)
			found |= m[i].hdisplay == w && m[i].vdisplay == h && rdcn_hz(&m[i]) == hz
				&& m[i].clock_khz == khz;
		clocks = clocks && found;
		p += used;
		while (*p == ' ')
			p++;
	}
	snprintf(what, sizeof(what), "%s %s: %u modes [%s] (blocks %u, range %d %u-%u Hz %u-%u kHz"
		" %u kHz, TMDS %u kHz)", name, policy == RDCN_LIST_EDID ? "edid" : policy
		== RDCN_LIST_STANDARD ? "standard" : "native", n, got, k.blocks, k.range, k.vmin, k.vmax,
		k.hmin, k.hmax, k.max_khz, k.tmds_khz);
	check(len == 256 && strcmp(got, want) == 0 && clocks, what);
	if (strcmp(got, want) != 0)
		printf("     want [%s]\n", want);
}

/* a reference decoder for spec v1 (centre samples, channels thresholded at 0x80) */
static bool
on(uint32 p)
{
	return (p >> 16 & 0xff) >= 0x80 && (p >> 8 & 0xff) >= 0x80 && (p & 0xff) >= 0x80;
}

static bool
decode(const uint32* d, uint32 w, uint32 h, uint32* id, uint32* bar)
{
	static const uint32 kBar[8] = { 0xffffff, 0xffff00, 0x00ffff, 0x00ff00, 0xff00ff, 0xff0000,
		0x0000ff, 0x000000 };
	uint32 y = 9 * h / 16;	/* a background row between the bars and the id strip */
	bool ok = true;
	for (int i = 0; i < 8; i++) {
		uint32 p = d[(size_t)(5 * h / 16) * w + (2 * i + 1) * w / 16], q = 0;
		for (int ch = 0; ch < 3; ch++)
			q |= ((p >> (8 * ch) & 0xff) >= 0x80 ? 0xffu : 0) << (8 * ch);
		ok = ok && q == kBar[i];
	}
	/* border: black 1 px, white 4 px, black 16 px from each edge (mid-edge samples; a 2/3
	 * rescale leaves 2.7 px of each band) */
	ok = ok && !on(d[(size_t)y * w + 1]) && on(d[(size_t)y * w + 4]) && !on(d[(size_t)y * w + 16])
		&& !on(d[(size_t)y * w + w - 2]) && on(d[(size_t)y * w + w - 5])
		&& !on(d[(size_t)1 * w + w / 2]) && on(d[(size_t)4 * w + w / 2])
		&& !on(d[(size_t)16 * w + w / 2])
		&& !on(d[(size_t)(h - 2) * w + w / 2]) && on(d[(size_t)(h - 5) * w + w / 2]);
	*id = 0;
	for (uint32 k = 0; k < 32; k++) {
		uint32 x = (2 * k + 1) * w / 64;
		bool a = on(d[(size_t)(21 * h / 32) * w + x]), b = on(d[(size_t)(23 * h / 32) * w + x]);
		ok = ok && a != b;
		*id = *id << 1 | a;
	}
	*bar = ~0u;	/* the first lit pixel of the motion band */
	for (uint32 x = 8; x < w - 8 && *bar == ~0u; x++)
		if (on(d[(size_t)(7 * h / 8) * w + x]))
			*bar = x;
	return ok;
}

static void
pattern_cases(void)
{
	enum { W = 1920, H = 1080, SW = 1280, SH = 720 };
	uint32* img = malloc((size_t)W * H * 4);
	uint32* small = malloc((size_t)SW * SH * 4);
	uint32 id = rdcn_pattern_id(W, H, 60), got, bar;
	char what[200];
	bool fill = rdcn_pattern_fill(img, W, W, H, id, 600);
	bool dec = fill && decode(img, W, H, &got, &bar);
	snprintf(what, sizeof(what), "pattern v%d %ux%u: id 0x%08x decoded 0x%08x (%ux%u@%u), bar at"
		" 600 found at %u", RDCN_PATTERN_VERSION, W, H, id, got, got >> 20, got >> 8 & 0xfff,
		got & 0xff, bar);
	check(dec && got == id && bar == 600 && id == 0x7804383c, what);
	for (uint32 y = 0; y < SH; y++)	/* the capture's 1280x720: nearest-neighbour rescale */
		for (uint32 x = 0; x < SW; x++)
			small[(size_t)y * SW + x] = img[(size_t)(y * H / SH) * W + x * W / SW];
	dec = decode(small, SW, SH, &got, &bar);
	snprintf(what, sizeof(what), "pattern rescaled to %ux%u: id decoded 0x%08x, bar at %u (600 x"
		" 2/3 = 400)", SW, SH, got, bar);
	check(dec && got == id && bar >= 399 && bar <= 401, what);
	bool flip = true;
	for (uint32 i = 0; i < 32; i++) {	/* every single-bit id, at a width not divisible by 32 */
		uint32 v = 1u << i;
		rdcn_pattern_fill(img, 1366, 1366, 768, v, 8);
		flip = flip && decode(img, 1366, 768, &got, &bar) && got == v && bar == 8;
	}
	check(flip, "pattern 1366x768: all 32 single-bit ids round-trip, bar at 8");
	check(!rdcn_pattern_fill(img, W, 200, 480, id, 0) && !rdcn_pattern_fill(img, W, W, H, id, W),
		"pattern refuses a surface below 256x240 and a bar outside the width");
	free(img);
	free(small);
}

int
main(int argc, char** argv)
{
	const char* dir = argc > 1 ? argv[1] : "docs/trace";
	list_case(dir, "samsung-c27f591", RDCN_LIST_EDID,
		"640x480@60 720x480@60 720x576@50 800x600@56 800x600@60 800x600@72 1024x768@60"
		" 1024x768@70 1280x720@50 1280x720@60 1280x800@60 1280x1024@60 1440x900@60 1600x900@60"
		" 1680x1050@60 1920x1080@50 1920x1080@60",
		"1280x720@60=74250 1920x1080@50=148500 720x480@60=27000 800x600@56=38100");
	list_case(dir, "samsung-c27f591", RDCN_LIST_STANDARD,
		"640x480@60 720x480@60 720x576@50 800x600@56 800x600@60 800x600@72 1024x768@60"
		" 1024x768@70 1280x720@50 1280x720@60 1280x800@60 1280x1024@60 1440x900@60 1600x900@60"
		" 1680x1050@60 1920x1080@50 1920x1080@60", NULL);
	list_case(dir, "samsung-c27f591", RDCN_LIST_NATIVE, "1920x1080@60", "1920x1080@60=148500");
	/* 720p24/25/30 and 1080p24/25 are below the range's 30 kHz; VICs 5/20 are interlaced */
	list_case(dir, "kiwi-default0", RDCN_LIST_EDID,
		"640x480@60 800x600@60 1024x768@60 1280x720@50 1280x720@60 1920x1080@30 1920x1080@50"
		" 1920x1080@60", "1280x720@60=74250 1920x1080@30=74250 1920x1080@60=148500");
	list_case(dir, "kiwi-1920a", RDCN_LIST_EDID, "1920x1080@60", "1920x1080@60=142380");
	/* no range descriptor: one table entry nearest 60 Hz per size, the DTD kept for 1920x1080 */
	list_case(dir, "kiwi-1920a", RDCN_LIST_STANDARD,
		"640x480@60 800x480@60 800x600@60 1024x768@60 1152x864@60 1280x720@60 1280x800@60"
		" 1280x1024@60 1360x768@60 1366x768@60 1400x1050@60 1440x900@60 1600x900@60 1680x1050@60"
		" 1920x1080@60", "1920x1080@60=142380 1280x720@60=74520");
	uint8 junk[256];
	memset(junk, 0, sizeof(junk));
	struct rdcn_sink k;
	dcn_mode m[4];
	check(rdcn_edid_list(junk, sizeof(junk), RDCN_LIST_EDID, &k, m, 4) == 0,
		"no EDID header: empty list");
	size_t len = load(dir, "samsung-c27f591", junk, sizeof(junk));
	junk[200] ^= 1;	/* bad CTA checksum: the base block alone (12 modes, no CTA DTDs or VICs) */
	check(len == 256 && rdcn_edid_list(junk, len, RDCN_LIST_EDID, &k, m, 4) == 4 && k.blocks == 1
		&& k.tmds_khz == 0, "bad CTA checksum: base block only, list capped at max");
	pattern_cases();
	check(rdcn_ms_selftest(say), "modeset machine and slots");
	printf("host selftest: %s (%d failed)\n", sBad == 0 ? "PASS" : "FAIL", sBad);
	return sBad != 0;
}
