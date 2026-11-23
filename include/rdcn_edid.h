/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * EDID 1.3 + CTA-861 mode list (docs/AMDGPU-P2B-PLAN.md 2.1), shared by the
 * kernel dev commands, the kernel's accelerant list (P2b.9) and the host tests. Raw EDID
 * bytes in, a sorted dcn_mode list out:
 *   edid      every progressive timing the EDID endorses: base and CTA DTDs,
 *             then CTA VICs (rdcn_vic), then established and standard timings
 *             through the shared table (rdcn_dmt_find, Haiku's 1.2 % rule);
 *   standard  as edid, plus the table entry nearest 60 Hz per resolution
 *             when the EDID has no range descriptor or endorses one mode;
 *   native    the first base-block DTD only.
 * Filters: progressive, 25-165 MHz (DC's DVI-mode limits), the range
 * descriptor (rounded Hz, line rate = pixel clock / h_total in kHz, max
 * clock; stock Haiku computes the line rate as h_total x refresh, plan 1.1),
 * the HDMI VSDB max TMDS, size <= the preferred DTD, one 16 MiB slot.
 * Dedupe: same size, refresh within 0.1 %, the first added (higher priority) wins.
 */
#ifndef RDCN_EDID_H
#define RDCN_EDID_H

#include <string.h>

#include "rdcn_modes.h"

enum { RDCN_LIST_NATIVE, RDCN_LIST_EDID, RDCN_LIST_STANDARD };
/* the setting modes when absent: edid from P2b.10 (decision 24 f, plan 2.8) */
enum { RDCN_LIST_DEFAULT = RDCN_LIST_EDID };
#define RDCN_LIST_MAX	64
#define RDCN_CLOCK_MIN	25000
#define RDCN_CLOCK_MAX	165000
#define RDCN_SLOT_SIZE	(16u << 20)

/* what the EDID says about the sink besides its timings */
struct rdcn_sink {
	uint32 blocks;			/* with a good checksum, from the base block */
	bool range;			/* a range descriptor (0xfd) */
	uint32 vmin, vmax, hmin, hmax;	/* Hz, kHz */
	uint32 max_khz;			/* range max pixel clock; 0: none */
	uint32 tmds_khz;		/* HDMI VSDB max TMDS; 0: none */
	dcn_mode pref;			/* first base-block DTD; clock 0: none */
};

static inline uint32
rdcn_pitch(uint32 w)
{
	return (w * 4 + 255) & ~255u;	/* 64 px: DC linear_pitch_alignment */
}

/* an 18-byte detailed timing descriptor as a mode; false for a display descriptor */
static inline bool
rdcn_dtd(const uint8* t, dcn_mode* m)
{
	uint32 ha = t[2] | (t[4] >> 4) << 8, hb = t[3] | (t[4] & 0xf) << 8;
	uint32 va = t[5] | (t[7] >> 4) << 8, vb = t[6] | (t[7] & 0xf) << 8;
	uint32 hso = t[8] | (t[11] >> 6 & 3) << 8, hsw = t[9] | (t[11] >> 4 & 3) << 8;
	uint32 vso = (t[10] >> 4) | (t[11] >> 2 & 3) << 4, vsw = (t[10] & 0xf) | (t[11] & 3) << 4;
	memset(m, 0, sizeof(*m));
	m->clock_khz = (t[0] | t[1] << 8) * 10;
	if (m->clock_khz == 0 || ha == 0 || va == 0)
		return false;
	m->hdisplay = ha;
	m->hsync_start = ha + hso;
	m->hsync_end = ha + hso + hsw;
	m->htotal = ha + hb;
	m->vdisplay = va;
	m->vsync_start = va + vso;
	m->vsync_end = va + vso + vsw;
	m->vtotal = va + vb;
	if ((t[17] & 0x18) == 0x18)	/* digital separate sync: bit 1 H+, bit 2 V+ */
		m->flags = (t[17] & 2 ? DCN_MODE_PHSYNC : 0) | (t[17] & 4 ? DCN_MODE_PVSYNC : 0);
	if (t[17] & 0x80)
		m->flags |= DCN_MODE_INTERLACE;
	return true;
}

/* blocks with a good checksum, counting from the base; 0: no EDID header */
static inline uint32
rdcn_edid_blocks(const uint8* e, size_t len)
{
	static const uint8 kHeader[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
	if (len < 128 || memcmp(e, kHeader, 8) != 0)
		return 0;
	uint32 n = 1 + e[126];
	if (n > len / 128)
		n = (uint32)(len / 128);
	for (uint32 b = 0; b < n; b++) {
		uint8 sum = 0;
		for (int i = 0; i < 128; i++)
			sum += e[b * 128 + i];
		if (sum != 0)
			return b;
	}
	return n;
}

static inline bool
rdcn_mode_fits(const struct rdcn_sink* k, const dcn_mode* m)
{
	uint32 hz = rdcn_hz(m), khz = rdcn_line_khz(m);
	return !(m->flags & DCN_MODE_INTERLACE) && m->htotal != 0 && m->vtotal != 0
		&& m->clock_khz >= RDCN_CLOCK_MIN && m->clock_khz <= RDCN_CLOCK_MAX
		&& (!k->range || (hz >= k->vmin && hz <= k->vmax && khz >= k->hmin && khz <= k->hmax
			&& (k->max_khz == 0 || m->clock_khz <= k->max_khz)))
		&& (k->tmds_khz == 0 || m->clock_khz <= k->tmds_khz)
		&& (k->pref.clock_khz == 0
			|| (m->hdisplay <= k->pref.hdisplay && m->vdisplay <= k->pref.vdisplay))
		&& (uint64)rdcn_pitch(m->hdisplay) * m->vdisplay <= RDCN_SLOT_SIZE;
}

/*
 * GET_PIXEL_CLOCK_LIMITS for totals ht x vt (P2b.9): the clocks rdcn_mode_fits admits (refresh
 * vmin..vmax, line rate hmin..hmax kHz, the range's max clock, TMDS, 25-165 MHz), each bound
 * rounded inward so both ends fit; false: none
 */
static inline bool
rdcn_clock_limits(const struct rdcn_sink* k, uint32 ht, uint32 vt, uint32* lo, uint32* hi)
{
	uint64 f = (uint64)ht * vt, l = RDCN_CLOCK_MIN, h = RDCN_CLOCK_MAX, v;
	if (f == 0)
		return false;
	if (k->range) {
		v = (k->vmin * f + 999) / 1000;
		l = v > l ? v : l;
		v = (uint64)k->hmin * ht;
		l = v > l ? v : l;
		v = k->vmax * f / 1000;
		h = v < h ? v : h;
		v = (uint64)k->hmax * ht;
		h = v < h ? v : h;
		h = k->max_khz != 0 && k->max_khz < h ? k->max_khz : h;
	}
	h = k->tmds_khz != 0 && k->tmds_khz < h ? k->tmds_khz : h;
	*lo = (uint32)l;
	*hi = (uint32)h;
	return l <= h;
}

static inline void
rdcn_list_add(dcn_mode* out, uint32* n, uint32 max, const struct rdcn_sink* k, const dcn_mode* m)
{
	if (m == NULL || *n >= max || !rdcn_mode_fits(k, m))
		return;
	uint32 mhz = rdcn_mhz(m);
	for (uint32 i = 0; i < *n; i++) {
		uint32 o = rdcn_mhz(&out[i]), d = o > mhz ? o - mhz : mhz - o;
		if (out[i].hdisplay == m->hdisplay && out[i].vdisplay == m->vdisplay
			&& (uint64)d * 1000 <= mhz)
			return;
	}
	out[(*n)++] = *m;
}

/* the established-timing bitmap (bytes 0x23-0x25, MSB first): w, h, Hz; 0: not a progressive table mode */
static inline void
rdcn_established(const uint8* e, dcn_mode* out, uint32* n, uint32 max, const struct rdcn_sink* k)
{
	static const uint16 kEst[17][3] = {
		{ 720, 400, 70 }, { 720, 400, 88 }, { 640, 480, 60 }, { 640, 480, 67 },
		{ 640, 480, 72 }, { 640, 480, 75 }, { 800, 600, 56 }, { 800, 600, 60 },
		{ 800, 600, 72 }, { 800, 600, 75 }, { 832, 624, 75 }, { 0, 0, 0 },	/* 1024x768i87 */
		{ 1024, 768, 60 }, { 1024, 768, 70 }, { 1024, 768, 75 }, { 1280, 1024, 75 },
		{ 1152, 870, 75 },
	};
	for (int i = 0; i < 17; i++)
		if ((e[0x23 + i / 8] >> (7 - i % 8) & 1) && kEst[i][0] != 0)
			rdcn_list_add(out, n, max, k, rdcn_dmt_find(kEst[i][0], kEst[i][1], kEst[i][2]));
}

/* 2-byte standard timings at 0x26 (EDID 1.3 aspect codes); Haiku ignores h <= 256 */
static inline void
rdcn_standard(const uint8* e, dcn_mode* out, uint32* n, uint32 max, const struct rdcn_sink* k)
{
	for (int i = 0; i < 8; i++) {
		const uint8* s = e + 0x26 + 2 * i;
		uint32 w = (s[0] + 31) * 8, a = s[1] >> 6;
		if ((s[0] == 1 && s[1] == 1) || s[0] == 0 || w <= 256)
			continue;
		uint32 h = a == 0 ? w * 10 / 16 : a == 1 ? w * 3 / 4 : a == 2 ? w * 4 / 5 : w * 9 / 16;
		rdcn_list_add(out, n, max, k, rdcn_dmt_find(w, h, (s[1] & 0x3f) + 60u));
	}
}

static inline bool
rdcn_mode_less(const dcn_mode* a, const dcn_mode* b)
{
	return a->hdisplay != b->hdisplay ? a->hdisplay < b->hdisplay
		: a->vdisplay != b->vdisplay ? a->vdisplay < b->vdisplay : rdcn_mhz(a) < rdcn_mhz(b);
}

/* the list (sorted by width, height, refresh) and k; 0 for an unusable EDID */
static inline uint32
rdcn_edid_list(const uint8* e, size_t len, int policy, struct rdcn_sink* k, dcn_mode* out,
	uint32 max)
{
	uint32 n = 0;
	dcn_mode m;
	memset(k, 0, sizeof(*k));
	k->blocks = rdcn_edid_blocks(e, len);
	if (k->blocks == 0)
		return 0;
	for (int d = 54; d <= 108; d += 18) {	/* the first DTD is the preferred mode (EDID 1.3) */
		const uint8* t = e + d;
		if (rdcn_dtd(t, &m)) {
			if (k->pref.clock_khz == 0)
				k->pref = m;
		} else if (t[0] == 0 && t[1] == 0 && t[3] == 0xfd) {
			/* shortcut: EDID 1.4 range offsets (byte 4) ignored; both sinks are 1.3 */
			k->range = true;
			k->vmin = t[5];
			k->vmax = t[6];
			k->hmin = t[7];
			k->hmax = t[8];
			k->max_khz = t[9] * 10000u;
		}
	}
	for (uint32 b = 1; b < k->blocks; b++) {	/* the HDMI VSDB limit applies to every timing */
		const uint8* c = e + b * 128;
		for (uint32 i = 4; c[0] == 0x02 && i < c[2] && i < 127; i += 1 + (c[i] & 31))
			if (c[i] >> 5 == 3 && (c[i] & 31) >= 7 && i + 7 < 128 && c[i + 1] == 0x03 && c[i + 2] == 0x0c
				&& c[i + 3] == 0x00 && c[i + 7] != 0)
				k->tmds_khz = c[i + 7] * 5000u;
	}
	if (policy == RDCN_LIST_NATIVE) {
		if (k->pref.clock_khz != 0 && max > 0)
			out[n++] = k->pref;
		return n;
	}
	for (int d = 54; d <= 108; d += 18)
		if (rdcn_dtd(e + d, &m))
			rdcn_list_add(out, &n, max, k, &m);
	for (uint32 b = 1; b < k->blocks; b++) {	/* CTA DTDs, then VICs */
		const uint8* c = e + b * 128;
		if (c[0] != 0x02 || c[2] < 4)
			continue;
		for (uint32 d = c[2]; d + 18 <= 127 && rdcn_dtd(c + d, &m); d += 18)
			rdcn_list_add(out, &n, max, k, &m);
	}
	for (uint32 b = 1; b < k->blocks; b++) {
		const uint8* c = e + b * 128;
		for (uint32 i = 4; c[0] == 0x02 && i < c[2] && i < 127; i += 1 + (c[i] & 31))
			for (uint32 j = 1; c[i] >> 5 == 2 && j <= (c[i] & 31u) && i + j < 127; j++) {
				uint32 v = c[i + j];
				rdcn_list_add(out, &n, max, k, rdcn_vic(v >= 129 && v <= 192 ? v & 0x7f : v));
			}
	}
	rdcn_established(e, out, &n, max, k);
	rdcn_standard(e, out, &n, max, k);
	if (policy == RDCN_LIST_STANDARD && (!k->range || n <= 1)) {
		uint32 t;
		const dcn_mode* dmt = rdcn_dmt(&t);
		for (uint32 i = 0, j; i < t; i = j) {	/* entries of one size are adjacent */
			const dcn_mode* best = NULL;
			uint32 bd = ~0u;
			for (j = i; j < t && dmt[j].hdisplay == dmt[i].hdisplay
					&& dmt[j].vdisplay == dmt[i].vdisplay; j++) {
				uint32 mhz = rdcn_mhz(&dmt[j]), d = mhz > 60000 ? mhz - 60000 : 60000 - mhz;
				if (d < bd && rdcn_mode_fits(k, &dmt[j])) {
					bd = d;
					best = &dmt[j];
				}
			}
			rdcn_list_add(out, &n, max, k, best);
		}
	}
	for (uint32 i = 1; i < n; i++)	/* insertion sort: at most RDCN_LIST_MAX entries */
		for (uint32 j = i; j > 0 && rdcn_mode_less(&out[j], &out[j - 1]); j--) {
			m = out[j];
			out[j] = out[j - 1];
			out[j - 1] = m;
		}
	return n;
}

#endif	/* RDCN_EDID_H */
