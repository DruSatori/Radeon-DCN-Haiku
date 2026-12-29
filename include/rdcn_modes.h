/*
 * Copyright 2007-2014, Axel Dörfler, axeld@pinc-software.de.
 * Copyright 2026 Druware.
 * Distributed under the terms of the MIT License.
 *
 * The shared mode tables (docs/AMDGPU-P2B-PLAN.md 2.1): the VESA/DMT entries
 * of Haiku's kBaseModeList (create_display_modes.cpp) that are progressive and
 * at most 165 MHz (640x350/640x400 left out), and the progressive CTA-861 VICs
 * the plan's three sinks name. Plain C on dcn_mode: kernel, accelerant and
 * host tests. Integer arithmetic only (the kernel builds without FPU).
 */
#ifndef RDCN_MODES_H
#define RDCN_MODES_H

#include "dcn_backend.h"

#define RDCN_PP	(DCN_MODE_PHSYNC | DCN_MODE_PVSYNC)

/* refresh in mHz */
static inline uint32
rdcn_mhz(const dcn_mode* m)
{
	return m->htotal == 0 || m->vtotal == 0 ? 0
		: (uint32)((uint64)m->clock_khz * 1000000 / ((uint64)m->htotal * m->vtotal));
}

/* rounded Hz and line rate in kHz, as the range-descriptor test compares them (drm_mode_vrefresh) */
static inline uint32
rdcn_hz(const dcn_mode* m)
{
	return (rdcn_mhz(m) + 500) / 1000;
}

/* a measured refresh in mHz: frames counted between two frame edges us apart */
static inline uint32
rdcn_rate_mhz(uint32 frames, uint64 us)
{
	return us == 0 ? 0 : (uint32)(((uint64)frames * 1000000000 + us / 2) / us);
}

/* a measured rate within +- 0.1 Hz of the mode's nominal */
static inline bool
rdcn_rate_close(uint32 mhz, const dcn_mode* m)
{
	uint32 n = rdcn_mhz(m);
	return (mhz > n ? mhz - n : n - mhz) <= 100;
}

static inline uint32
rdcn_line_khz(const dcn_mode* m)
{
	return m->htotal == 0 ? 0 : (m->clock_khz + m->htotal / 2) / m->htotal;
}

static inline const dcn_mode*
rdcn_dmt(uint32* count)
{
	static const dcn_mode k[] = {
		{ 25175, 640, 656, 752, 800, 480, 490, 492, 525, 0 },
		{ 31500, 640, 664, 704, 832, 480, 489, 492, 520, 0 },
		{ 31500, 640, 656, 720, 840, 480, 481, 484, 500, 0 },
		{ 36000, 640, 696, 752, 832, 480, 481, 484, 509, 0 },
		{ 29580, 800, 816, 896, 992, 480, 481, 484, 497, DCN_MODE_PVSYNC },
		{ 38100, 800, 832, 960, 1088, 600, 602, 606, 620, 0 },
		{ 40000, 800, 840, 968, 1056, 600, 601, 605, 628, RDCN_PP },
		{ 49500, 800, 816, 896, 1056, 600, 601, 604, 625, RDCN_PP },
		{ 50000, 800, 856, 976, 1040, 600, 637, 643, 666, RDCN_PP },
		{ 56250, 800, 832, 896, 1048, 600, 601, 604, 631, RDCN_PP },
		{ 65000, 1024, 1048, 1184, 1344, 768, 771, 777, 806, 0 },
		{ 75000, 1024, 1048, 1184, 1328, 768, 771, 777, 806, 0 },
		{ 78750, 1024, 1040, 1136, 1312, 768, 769, 772, 800, RDCN_PP },
		{ 94500, 1024, 1072, 1168, 1376, 768, 769, 772, 808, RDCN_PP },
		{ 81640, 1152, 1216, 1336, 1520, 864, 865, 868, 895, RDCN_PP },
		{ 94200, 1152, 1184, 1280, 1472, 864, 865, 868, 914, RDCN_PP },
		{ 108000, 1152, 1216, 1344, 1600, 864, 865, 868, 900, RDCN_PP },
		{ 121500, 1152, 1216, 1344, 1568, 864, 865, 868, 911, RDCN_PP },
		{ 74520, 1280, 1368, 1424, 1656, 720, 724, 730, 750, RDCN_PP },
		{ 83460, 1280, 1344, 1480, 1680, 800, 801, 804, 828, DCN_MODE_PVSYNC },
		{ 108000, 1280, 1328, 1440, 1688, 1024, 1025, 1028, 1066, RDCN_PP },
		{ 135000, 1280, 1296, 1440, 1688, 1024, 1025, 1028, 1066, RDCN_PP },
		{ 157500, 1280, 1344, 1504, 1728, 1024, 1025, 1028, 1072, RDCN_PP },
		{ 85500, 1360, 1424, 1536, 1792, 768, 771, 778, 795, RDCN_PP },
		{ 85765, 1366, 1494, 1624, 1798, 768, 770, 776, 795, RDCN_PP },
		{ 122600, 1400, 1488, 1640, 1880, 1050, 1051, 1054, 1087, RDCN_PP },
		{ 155800, 1400, 1464, 1784, 1912, 1050, 1052, 1064, 1090, RDCN_PP },
		{ 106500, 1440, 1520, 1672, 1904, 900, 901, 904, 932, RDCN_PP },
		{ 120420, 1600, 1632, 2088, 2120, 900, 918, 927, 946, RDCN_PP },
		{ 162000, 1600, 1664, 1856, 2160, 1200, 1201, 1204, 1250, RDCN_PP },
		{ 147100, 1680, 1784, 1968, 2256, 1050, 1051, 1054, 1087, RDCN_PP },
		{ 148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, RDCN_PP },
	};
	*count = sizeof(k) / sizeof(k[0]);
	return k;
}

/*
 * CTA-861 progressive VICs (I: from the standard by memory; VIC 3, 4, 16, 18
 * and 19 match the Samsung's own DTDs byte for byte). NULL: not in the table
 * (interlaced VICs 5 and 20 are left out on purpose, filter (b)).
 */
static inline const dcn_mode*
rdcn_vic(uint32 vic)
{
	static const struct { uint8 vic; dcn_mode m; } k[] = {
		{ 1, { 25175, 640, 656, 752, 800, 480, 490, 492, 525, 0 } },
		{ 2, { 27000, 720, 736, 798, 858, 480, 489, 495, 525, 0 } },
		{ 3, { 27000, 720, 736, 798, 858, 480, 489, 495, 525, 0 } },
		{ 4, { 74250, 1280, 1390, 1430, 1650, 720, 725, 730, 750, RDCN_PP } },
		{ 16, { 148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, RDCN_PP } },
		{ 17, { 27000, 720, 732, 796, 864, 576, 581, 586, 625, 0 } },
		{ 18, { 27000, 720, 732, 796, 864, 576, 581, 586, 625, 0 } },
		{ 19, { 74250, 1280, 1720, 1760, 1980, 720, 725, 730, 750, RDCN_PP } },
		{ 31, { 148500, 1920, 2448, 2492, 2640, 1080, 1084, 1089, 1125, RDCN_PP } },
		{ 32, { 74250, 1920, 2558, 2602, 2750, 1080, 1084, 1089, 1125, RDCN_PP } },
		{ 33, { 74250, 1920, 2448, 2492, 2640, 1080, 1084, 1089, 1125, RDCN_PP } },
		{ 34, { 74250, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, RDCN_PP } },
		{ 60, { 59400, 1280, 3040, 3080, 3300, 720, 725, 730, 750, RDCN_PP } },
		{ 61, { 74250, 1280, 3700, 3740, 3960, 720, 725, 730, 750, RDCN_PP } },
		{ 62, { 74250, 1280, 3040, 3080, 3300, 720, 725, 730, 750, RDCN_PP } },
	};
	for (uint32 i = 0; i < sizeof(k) / sizeof(k[0]); i++)
		if (k[i].vic == vic)
			return &k[i].m;
	return NULL;
}

/* Haiku's _AddBaseMode rule: the first table entry of that size within 1.2 % of hz */
static inline const dcn_mode*
rdcn_dmt_find(uint32 w, uint32 h, uint32 hz)
{
	uint32 n;
	const dcn_mode* k = rdcn_dmt(&n);
	for (uint32 i = 0; i < n; i++) {
		uint32 mhz = rdcn_mhz(&k[i]);
		uint32 d = mhz > hz * 1000 ? mhz - hz * 1000 : hz * 1000 - mhz;
		if (k[i].hdisplay == w && k[i].vdisplay == h && d < hz * 12)
			return &k[i];
	}
	return NULL;
}

/*
 * P2b.9a LIST-MATCH: the entry of l[0..n) m names (same size, totals, sync, flags; clock within
 * 0.6 %, Screen preferences' own refresh tolerance), NULL: unlisted. SET runs the entry, not m
 */
static inline const dcn_mode*
rdcn_list_match(const dcn_mode* l, uint32 n, const dcn_mode* m)
{
	for (uint32 i = 0; i < n; i++) {
		const dcn_mode* e = &l[i];
		uint32 d = e->clock_khz > m->clock_khz ? e->clock_khz - m->clock_khz
			: m->clock_khz - e->clock_khz;
		if (e->hdisplay == m->hdisplay && e->vdisplay == m->vdisplay && e->htotal == m->htotal
			&& e->vtotal == m->vtotal && e->hsync_start == m->hsync_start
			&& e->hsync_end == m->hsync_end && e->vsync_start == m->vsync_start
			&& e->vsync_end == m->vsync_end && e->flags == m->flags
			&& (uint64)d * 1000 <= (uint64)e->clock_khz * 6)
			return e;
	}
	return NULL;
}

/*
 * P2b.9b fix A (amends decision 25's matching, not its boundary): the entry of m's size, interlace
 * and wide flag whose refresh is nearest m's, if within 1 Hz; NULL otherwise. Screen preferences
 * keeps the last refresh (60.3 after 800x600@60.316) and sends a GTF timing when no entry is
 * within its 0.6 %; the caller runs the entry's timing, never m's
 */
static inline const dcn_mode*
rdcn_list_nearest(const dcn_mode* l, uint32 n, const dcn_mode* m)
{
	const dcn_mode* best = NULL;
	uint32 r = rdcn_mhz(m), bd = 0;
	if (r == 0)
		return NULL;
	for (uint32 i = 0; i < n; i++) {
		const dcn_mode* e = &l[i];
		uint32 x = rdcn_mhz(e), d = x > r ? x - r : r - x;
		if (e->hdisplay == m->hdisplay && e->vdisplay == m->vdisplay
			&& ((e->flags ^ m->flags) & (DCN_MODE_INTERLACE | DCN_MODE_WIDE)) == 0
			&& (best == NULL || d < bd)) {
			best = e;
			bd = d;
		}
	}
	return best != NULL && bd <= 1000 ? best : NULL;
}

/* the accelerant's SET decision (9a list-match, then fix A); the kernel stays list-match */
static inline const dcn_mode*
rdcn_list_pick(const dcn_mode* l, uint32 n, const dcn_mode* m)
{
	const dcn_mode* e = rdcn_list_match(l, n, m);
	return e != NULL ? e : rdcn_list_nearest(l, n, m);
}

/*
 * GET_PIXEL_CLOCK_LIMITS for a w x h of l at totals ht x vt (P2b.9a): the lowest listed refresh
 * rounded down to the highest rounded up, so every listed rate of the size fits (the SET match
 * is the gate, not this); false: the size is unlisted or ht x vt is 0
 */
static inline bool
rdcn_list_limits(const dcn_mode* l, uint32 n, uint32 w, uint32 h, uint32 ht, uint32 vt,
	uint32* lo, uint32* hi)
{
	const dcn_mode *a = NULL, *b = NULL;
	uint64 f = (uint64)ht * vt;
	for (uint32 i = 0; i < n; i++)
		if (l[i].hdisplay == w && l[i].vdisplay == h && l[i].htotal != 0 && l[i].vtotal != 0) {
			if (a == NULL || rdcn_mhz(&l[i]) < rdcn_mhz(a))
				a = &l[i];
			if (b == NULL || rdcn_mhz(&l[i]) > rdcn_mhz(b))
				b = &l[i];
		}
	if (a == NULL || f == 0)
		return false;
	uint64 fa = (uint64)a->htotal * a->vtotal, fb = (uint64)b->htotal * b->vtotal;
	*lo = (uint32)(a->clock_khz * f / fa);
	*hi = (uint32)((b->clock_khz * f + fb - 1) / fb);
	if (*lo == *hi) {	/* one listed rate: Screen takes lo == hi as fixed-rate (VESA); widen +-0.5 % */
		*lo -= *lo / 200;
		*hi += *hi / 200 + 1;
	}
	return true;
}

/* the validate negatives of P2b.3: refused by DC, DML or the list filters */
static inline const dcn_mode*
rdcn_neg(uint32* count)
{
	static const dcn_mode k[] = {
		{ 241500, 2560, 2608, 2640, 2720, 1440, 1443, 1448, 1481, DCN_MODE_PHSYNC },	/* CVT-RB */
		{ 154000, 1920, 1968, 2000, 2080, 1200, 1203, 1209, 1235, DCN_MODE_PHSYNC },	/* CVT-RB */
		{ 185625, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, RDCN_PP },	/* 75 Hz */
		{ 170000, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, RDCN_PP },	/* 69 Hz */
	};
	*count = sizeof(k) / sizeof(k[0]);
	return k;
}

/* a negative "modeset 1" may name: only those above the machine's 165 MHz (sane()), so it is
 * refused before any write; 1920x1200@60 (154 MHz, only the list filter drops it) is left out */
static inline const dcn_mode*
rdcn_neg_find(uint32 w, uint32 h, uint32 hz)
{
	uint32 n;
	const dcn_mode* k = rdcn_neg(&n);
	for (uint32 i = 0; i < n; i++)
		if (k[i].clock_khz > 165000 && k[i].hdisplay == w && k[i].vdisplay == h
			&& rdcn_hz(&k[i]) == hz)
			return &k[i];
	return NULL;
}

#endif	/* RDCN_MODES_H */
