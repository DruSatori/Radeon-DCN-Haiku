/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Host self-checks for the P2b.0 logic (docs/AMDGPU-P2B-PLAN.md 4, P2b.0):
 * the EDID mode lists of the three fixtures, the pattern generator against a
 * reference decoder (also after a nearest-neighbour rescale to 1280x720), the
 * modeset machine and the slot allocator (rdcn_ms_selftest, the same code the
 * kernel's selftest command runs), and (P2b.3b) the P2b.3 dry plans replayed
 * through GATE_MODESET with mutated writes and DMUB commands; (P2b.9) the
 * accelerant's list, SET policy, display_mode conversion and pixel-clock
 * limits on the Samsung fixture; (P2c.0a) the cursor layout, shape checks,
 * converter, A/B choice, GATE_CURSOR and the machine's quiesce/rearm; (P2c.1) the
 * box's dry cursor plans replayed through GATE_CURSOR, with mutated copies; (3D S2) the GFX
 * firmware part parser (gfx_fw.c) on the fetched firmware (argv[2] or $RDCN_FW_DIR, the
 * amdgpu/ directory of tools/fetch_firmware.sh; SKIPPED without it); (3D S5-S8) the GFX window
 * layout, ring and SDMA packets and gate lists (gfx_ring.c); (3D phase 3.4 steps 1, 3) the gpu3d
 * headers (include/, with the Haiku stand-ins of tests/haiku) and the live-ring code (gpu3d_ring.c);
 * (steps 4, 5) the fence semantics (gpu3d_fence.c) and the 3D heap allocator fuzz (gpu3d_heap.c);
 * (step 6) the VM (gpu3d_vm.c); (step 7) every row of the SUBMIT validator (gpu3d_submit.c); (step 11)
 * GPU3D_AMDGPU_INFO (gpu3d_info.c) on haiku780's IP discovery binary.
 * Built and run by tools/check_build.sh:
 *   cc -Iinclude -Isrc/kernel -Itests/haiku tests/host_selftest.c src/kernel/modeset.c
 *     src/kernel/gate_modeset.c src/kernel/gate_cursor.c src/kernel/gfx_fw.c src/kernel/gfx_ring.c
 *     src/kernel/gpu3d_ring.c src/kernel/gpu3d_fence.c src/kernel/gpu3d_heap.c src/kernel/gpu3d_vm.c
 *     src/kernel/gpu3d_submit.c src/kernel/gpu3d_info.c
 *   ./a.out tests/fixtures firmware/amdgpu
 */
#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rdcn_edid.h"
#include "rdcn_pattern.h"
#include "gate_modeset.h"
#include "gate_cursor.h"
#include "modeset.h"
#include "rdcn_cursor.h"
#include "gfx_fw.h"
#include "gfx_ring.h"
#include "gpu3d_ring.h"
#include "gpu3d_fence.h"
#include "gpu3d_heap.h"
#include "gpu3d_vm.h"
#include "gpu3d_submit.h"
#include "gpu3d_amdgpu.h"
#include "gpu3d_info.h"
#include "rdcn_ioctl.h"
#include "../upstream/linux/include/uapi/drm/amdgpu_drm.h"
#define P1A_HOST_TYPES
#include "../include/p1a_gate.h"

/* the Accelerant.h types and flags rdcn_dmode.h (the accelerant's conversion) uses */
typedef struct {
	uint32 pixel_clock;
	uint16 h_display, h_sync_start, h_sync_end, h_total, v_display, v_sync_start, v_sync_end,
		v_total;
	uint32 flags;
} display_timing;
typedef struct {
	display_timing timing;
	uint32 space;
	uint16 virtual_width, virtual_height, h_display_start, v_display_start;
	uint32 flags;
} display_mode;
enum { B_TIMING_INTERLACED = 1 << 28, B_POSITIVE_HSYNC = 1 << 29, B_POSITIVE_VSYNC = 1 << 30 };
enum { B_RGB32 = 0x0008 };
#include "rdcn_dmode.h"

static int sBad, sSkipped;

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

/* a tests/fixtures/p2b-edid-*.txt fixture: '#' lines skipped, hex bytes otherwise */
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
	uint32 id = rdcn_pattern_id(W, H, 60), got = 0, bar = 0;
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

/* writes with seq in [lo, hi] left out of the next replay (P3.1d: a message DC no longer sends) */
static uint32 sSkipLo = 1, sSkipHi;
/* P3.3c: the next replay continues r (a stacked plan: the earlier plan's writes as "old") */
static bool sStack;

/*
 * P2b.3b replay: a recorded dry plan (tests/fixtures/p2b*-head*-plan.txt) through GATE_MODESET.
 * Returns the refused writes (~0u: no fixture); with show, one line per refusal.
 */
static uint32
replay(const char* dir, const char* name, const struct gm_scope* s, bool show, struct gm_replay* r,
	uint32* dmubBad, uint32* dmubN)
{
	char path[512], line[256];
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	FILE* f = fopen(path, "r");
	if (!sStack)
		memset(r, 0, sizeof(*r));
	else {	/* a new commit: its counts and SetDppclk start again */
		memset(r->count, 0, sizeof(r->count));
		r->dppclk = 0;
	}
	sStack = false;
	*dmubBad = *dmubN = 0;
	if (f == NULL)
		return ~0u;
	while (fgets(line, sizeof(line), f) != NULL) {
		unsigned seq, b, v, o, type, sub, pay, c[5];
		if (sscanf(line, "dmub %u %u %u %x %x %x %x", &type, &sub, &pay, &c[1], &c[2], &c[3], &c[4])
			== 7) {
			c[0] = type | sub << 8 | pay << 24;
			bool ok = gm_dmub_ok(s, c);
			*dmubBad += !ok;
			(*dmubN)++;
			if (show && !ok)
				printf("     dmub %u/%u %08x %08x %08x REFUSED\n", type, sub, c[1], c[2], c[3]);
		} else if (sscanf(line, "%u g6 R 0x%x new 0x%x old 0x%x", &seq, &b, &v, &o) == 4
			&& (seq < sSkipLo || seq > sSkipHi) && gm_replay_write(r, s, b / 4, v, o) == GM_REFUSED && show)
			printf("     seq %u [0x%05x] 0x%08x -> 0x%08x REFUSED\n", seq, b, o, v);
	}
	fclose(f);
	return r->count[GM_REFUSED];
}

/* one changed write after the recorded plan (a register it wrote keeps its simulated value) */
static int
mutate(const struct gm_replay* r, const struct gm_scope* s, uint32 b, uint32 v)
{
	static struct gm_replay copy;
	uint32 old = v ^ 1;
	copy = *r;
	for (uint32 i = 0; i < copy.n; i++)
		if (copy.r[i].dword == b / 4 && copy.r[i].sim != v)
			old = copy.r[i].sim;
	return gm_replay_write(&copy, s, b / 4, v, old);
}

/* P2b.5: the scanout gate's pipe set on a fake register file (the P2b.4 run's values) */
static uint32 sRegs[P1A_MMIO_NEEDED / 4];

static uint32
fake_rd(uint32 b)
{
	return sRegs[b / 4];
}

static void
quiet(const char* fmt, ...)
{
}

static void
scanout_cases(void)
{
	static const struct { bool pipe1, otg1; uint32 addr1, cntl2; int extra; bool ok;
		const char* what; } kCase[] = {
		{ false, false, 0, 0x2b, -1, true, "pipe 0 alone, head 1 off: PASS (P2a)" },
		{ true, true, 0x02800000, 0x2b, -1, false, "pipe 1 lit, head 1 off: FAIL (run 1's line)" },
		{ true, true, 0x02800000, 0x2b, 1, true, "pipe 1 on its slot, head 1 live: PASS" },
		{ true, true, 0x03000000, 0x2b, 1, false, "pipe 1 on another address: FAIL" },
		{ true, false, 0x02800000, 0x2b, 1, false, "pipe 1 on a disabled OTG1: FAIL" },
		{ false, false, 0, 0x2b, 1, false, "head 1 live, pipe 1 blank: FAIL" },
		{ true, true, 0x02800000, 0x2a, 1, false, "head 1 live and pipe 2 active too: FAIL" },
	};
	for (size_t i = 0; i < sizeof(kCase) / sizeof(kCase[0]); i++) {
		memset(sRegs, 0, sizeof(sRegs));
		sRegs[MMMC_VM_FB_LOCATION_BASE / 4] = 0x8000;
		sRegs[MMMC_VM_FB_LOCATION_TOP / 4] = 0x80ff;
		sRegs[MMMC_VM_FB_OFFSET / 4] = 0x760;
		sRegs[kHubpCntl[0] / 4] = 0x000f0002;
		sRegs[HUBP0_ADDRESS_HIGH / 4] = sRegs[HUBP0_EARLIEST_INUSE_HIGH / 4] = 0x80;
		sRegs[kOtgControl[0] / 4] = 1;
		sRegs[HUBP0_SURFACE_CONFIG / 4] = ARGB8888;
		sRegs[HUBP0_TILING_CONFIG / 4] = 0x80;
		sRegs[HUBP0_VIEWPORT_DIMENSION / 4] = 1080 << 16 | 1920;
		sRegs[HUBP0_SURFACE_PITCH / 4] = 1919;
		sRegs[kHubpCntl[1] / 4] = kCase[i].pipe1 ? 0x000f0012 : 0x000f0013;
		sRegs[kHubpAddrHi[1] / 4] = 0x80;
		sRegs[kHubpAddr[1] / 4] = kCase[i].addr1;
		sRegs[kOtgControl[1] / 4] = kCase[i].otg1;
		sRegs[kHubpCntl[2] / 4] = 0x000f0000 | kCase[i].cntl2;
		sRegs[kHubpAddrHi[2] / 4] = 0x80;
		sRegs[kHubpAddr[2] / 4] = 0x05000000;
		sRegs[kOtgControl[2] / 4] = 1;
		sRegs[kHubpCntl[3] / 4] = 0x000f003b;
		struct p1a_gate g;
		check(p1a_check_gate_ex(fake_rd, quiet, 256u << 20, 0, &g, kCase[i].extra,
			0x8002800000ull) == kCase[i].ok, kCase[i].what);
	}
	struct p1a_gate g;
	memset(sRegs, 0xff, sizeof(sRegs));
	check(!p1a_check_gate(fake_rd, quiet, 256u << 20, 0, &g), "scanout gate: unreadable: FAIL");
}

/* P2b.5: the head-1 rate from OTG1's frame counter, edge to edge */
static void
rate_cases(void)
{
	static const dcn_mode k720 = { 74250, 1280, 1390, 1430, 1650, 720, 725, 730, 750, RDCN_PP };
	static const dcn_mode k1080 = { 148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, RDCN_PP };
	static const dcn_mode k1080a = { 142380, 1920, 1968, 2000, 2080, 1080, 1083, 1088, 1142, 0 };
	char what[160];
	static const struct { const dcn_mode* m; uint32 frames; uint64 us, mhz; bool ok; } kCase[] = {
		{ &k720, 120, 2000000, 60000, true },	/* 2 s exactly */
		{ &k720, 121, 2016667, 60000, true },	/* edge aligned: one more frame, one period more */
		{ &k720, 120, 2003300, 59901, true },	/* 3.3 ms late at the end: just inside */
		{ &k720, 120, 2004000, 59880, false },	/* 4 ms: outside +- 0.1 Hz */
		{ &k720, 100, 2000000, 50000, false },	/* a 50 Hz timing where 60 was asked */
		{ &k1080, 100, 2000000, 50000, false },
		{ &k1080a, 120, 2000000, 60000, true },	/* 59.940 nominal: 60.000 is 0.060 off */
		{ &k720, 0, 2000000, 0, false },	/* OTG1 stalled */
		{ &k720, 5, 0, 0, false },
	};
	for (size_t i = 0; i < sizeof(kCase) / sizeof(kCase[0]); i++) {
		uint32 mhz = rdcn_rate_mhz(kCase[i].frames, kCase[i].us);
		snprintf(what, sizeof(what), "head 1 rate %u frames in %llu us = %u.%03u Hz against %u.%03u:"
			" %s", kCase[i].frames, (unsigned long long)kCase[i].us, mhz / 1000, mhz % 1000,
			rdcn_mhz(kCase[i].m) / 1000, rdcn_mhz(kCase[i].m) % 1000, kCase[i].ok ? "ok" : "BAD");
		check(mhz == kCase[i].mhz && rdcn_rate_close(mhz, kCase[i].m) == kCase[i].ok, what);
	}
}

/*
 * P2b.7: the head-0 1080p50 dry plan and the stacked return to native in the reprogram scope (both
 * 148.5 MHz) pass whole: recorded on 0.1.0-10 (boot 2, slot A) and on 0.1.0-11 (boot 3, GOP
 * surface, classified exactly as the box). The 0.1.0-10 ones in 0.1.0-10's scopes (lit without the
 * off forms, native wrongly frontend) are refused as the box reported, minus the closed-inbox cascade
 */
static void
reprogram_cases(const char* dir, const struct gm_scope* lit, const struct gm_scope* fe,
	const struct gm_scope* rp)
{
	static struct gm_replay r, old;
	/* box (0.1.0-10): 1080p50 7 DMUB refused, the return 19 registers + 8 DMUB (after the first
	 * refusal the inbox is closed, so every later command is refused; the host checks each alone);
	 * box (0.1.0-11): both 441 writes, 220 registers, REFUSED 0, DMUB 9 allowed, 0 refused.
	 * old: 0.1.0-10's scope for the plan (1 lit, 2 frontend), 0 for the 0.1.0-11 recordings */
	static const struct { const char* name; const char* build; uint32 n, regs, open, shared, cmds;
		int old; uint32 oldRef, oldBad; const char* what; } kPlan[] = {
		{ "p2b7-head0-p50-plan-v10.txt", "0.1.0-10", 393, 218, 291, 72, 8, 1, 0, 2, "1080p50" },
		{ "p2b7-head0-return-plan-v10.txt", "0.1.0-10", 437, 220, 296, 110, 9, 2, 19, 5,
			"return to native" },
		{ "p2b7-head0-p50-plan.txt", "0.1.0-11", 441, 220, 296, 114, 9, 0, 0, 0, "1080p50" },
		{ "p2b7-head0-return-plan.txt", "0.1.0-11", 441, 220, 296, 114, 9, 0, 0, 0,
			"return to native" },
	};
	char what[400];
	for (size_t i = 0; i < sizeof(kPlan) / sizeof(kPlan[0]); i++) {
		uint32 bad, n, badO, nO;
		printf("     head-0 plan %s (%s) in the reprogram scope, refusals:\n", kPlan[i].what,
			kPlan[i].build);
		uint32 ref = replay(dir, kPlan[i].name, rp, true, &r, &bad, &n);
		uint32 writes = 0;
		for (int c = 0; c < GM_COUNT; c++)
			writes += r.count[c];
		snprintf(what, sizeof(what), "replay head-0 plan %s (%s) in the reprogram scope: %u"
			" writes, %u registers; open %u, same %u, trigger %u, budget %u, shared %u, SMU %u, DMUB"
			" %u, refused %u; DMUB commands %u, refused %u", kPlan[i].what, kPlan[i].build, writes,
			r.n,
			r.count[GM_OPEN], r.count[GM_SAME], r.count[GM_TRIGGER], r.count[GM_BUDGET],
			r.count[GM_SHARED], r.count[GM_SMU], r.count[GM_DMUB], ref, n, bad);
		check(ref == 0 && bad == 0 && writes == kPlan[i].n && r.n == kPlan[i].regs
			&& r.count[GM_OPEN] == kPlan[i].open && r.count[GM_SAME] == 0
			&& r.count[GM_TRIGGER] == 1 && r.count[GM_BUDGET] == 0
			&& r.count[GM_SHARED] == kPlan[i].shared && r.count[GM_SMU] == 21
			&& r.count[GM_DMUB] == n && n == kPlan[i].cmds, what);
		if (kPlan[i].old == 0)
			continue;
		ref = replay(dir, kPlan[i].name, kPlan[i].old == 1 ? lit : fe, false, &old, &badO, &nO);
		snprintf(what, sizeof(what), "replay head-0 plan %s in 0.1.0-10's %s scope: refused %u"
			" writes, DMUB %u of %u (as the box, without the closed-inbox cascade)", kPlan[i].what,
			kPlan[i].old == 1 ? "lit" : "frontend", ref, badO, nO);
		check(ref == kPlan[i].oldRef && badO == kPlan[i].oldBad && nO == kPlan[i].cmds, what);
	}
	/* P2b.9b B1 (0.1.0-15, one boot): one plan per clock class and its stacked return, each in
	 * the reprogram scope at its own clock, classified exactly as the box */
	static const struct { const char* name; uint32 khz, n, shared, smu; } k9b[] = {
		{ "p2b9b-head0-720p60-plan.txt", 74250, 445, 118, 21 },
		{ "p2b9b-head0-720p60-return-plan.txt", 148500, 444, 114, 24 },
		{ "p2b9b-head0-768p60-plan.txt", 65000, 445, 118, 21 },
		{ "p2b9b-head0-768p60-return-plan.txt", 148500, 444, 114, 24 },
		{ "p2b9b-head0-600p60-plan.txt", 40000, 449, 122, 21 },
		{ "p2b9b-head0-600p60-return-plan.txt", 148500, 444, 114, 24 },
		{ "p2b9b-head0-480p60-plan.txt", 25175, 449, 122, 21 },
		{ "p2b9b-head0-480p60-return-plan.txt", 148500, 444, 114, 24 },
		{ "p2b9b-head0-1050p60-plan.txt", 147100, 456, 126, 24 },
		{ "p2b9b-head0-1050p60-return-plan.txt", 148500, 447, 114, 27 },
		{ "p2b9b-head0-576p50-plan.txt", 27000, 449, 122, 21 },
		{ "p2b9b-head0-576p50-return-plan.txt", 148500, 444, 114, 24 },
	};
	static struct gm_replay r9;
	for (size_t i = 0; i < sizeof(k9b) / sizeof(k9b[0]); i++) {
		const struct gm_scope sc = { 0, { 0, 1 }, k9b[i].khz, 0, false, true };
		uint32 bad, n, writes = 0;
		uint32 ref = replay(dir, k9b[i].name, &sc, true, &r9, &bad, &n);
		for (int c = 0; c < GM_COUNT; c++)
			writes += r9.count[c];
		snprintf(what, sizeof(what), "replay %s at %u kHz in the reprogram scope: %u writes, %u"
			" registers; open %u, same %u, trigger %u, budget %u, shared %u, SMU %u, DMUB %u, refused"
			" %u; DMUB commands %u, refused %u", k9b[i].name, k9b[i].khz, writes, r9.n,
			r9.count[GM_OPEN], r9.count[GM_SAME], r9.count[GM_TRIGGER], r9.count[GM_BUDGET],
			r9.count[GM_SHARED], r9.count[GM_SMU], r9.count[GM_DMUB], ref, n, bad);
		check(ref == 0 && bad == 0 && writes == k9b[i].n && r9.n == 220 && r9.count[GM_OPEN] == 296
			&& r9.count[GM_SAME] == 0 && r9.count[GM_TRIGGER] == 1 && r9.count[GM_BUDGET] == 0
			&& r9.count[GM_SHARED] == k9b[i].shared && r9.count[GM_SMU] == k9b[i].smu
			&& r9.count[GM_DMUB] == 9 && n == 9, what);
		/* the same plan at another clock: its clock-bearing DMUB forms are refused */
		const struct gm_scope wrong = { 0, { 0, 1 }, k9b[i].khz == 148500 ? 74250 : 148500, 0,
			false, true };
		replay(dir, k9b[i].name, &wrong, false, &r9, &bad, &n);
		snprintf(what, sizeof(what), "replay %s in the reprogram scope at %u kHz (not its clock):"
			" DMUB refused %u of %u (the 3 clock-bearing forms)", k9b[i].name, wrong.khz, bad, n);
		check(bad == 3 && n == 9, what);
	}
	/* the reprogram scope opens head 0's own instances only; r: the 0.1.0-11 return plan's */
	static const struct { uint32 b, v; int want; const char* what; } kReg[] = {
		{ 0x13fa8, 0x00000a4f, GM_OPEN, "OTG0_OTG_H_TOTAL (own timing)" },
		{ 0x174b4, 0x00000000, GM_OPEN, "UNIPHYA_LINK_CNTL (own link)" },
		{ 0x00400, 0x00000000, GM_OPEN, "PHYPLL0_PIXCLK_RESYNC_CNTL (own PLL)" },
		{ 0x13fa8 + 0x200, 0x00000a4f, GM_REFUSED, "OTG1_OTG_H_TOTAL (head 1)" },
		{ 0x14004 + 0x200, 0x00000001, GM_REFUSED, "OTG1_OTG_CONTROL (head 1 on)" },
		{ 0x1552c + 0x400, 0x00000001, GM_REFUSED, "DIG1_DIG_FE_CNTL (link 1)" },
		{ 0x174b4 + 0x8, 0x00000001, GM_REFUSED, "UNIPHYB_LINK_CNTL (link 1)" },
		{ 0x00404, 0x00000001, GM_REFUSED, "PHYPLL1_PIXCLK_RESYNC_CNTL (PLL 1)" },
		{ 0x0eb28 + 0x370, 0x00800000, GM_REFUSED, "HUBPREQ1 surface address (pipe 1)" },
	};
	for (size_t i = 0; i < sizeof(kReg) / sizeof(kReg[0]); i++) {
		snprintf(what, sizeof(what), "reprogram scope [0x%05x] <- 0x%08x (%s): %s", kReg[i].b,
			kReg[i].v, kReg[i].what, gm_class_name[kReg[i].want]);
		check(mutate(&r, rp, kReg[i].b, kReg[i].v) == kReg[i].want, what);
	}
	/* the five recorded type-128 words (link 0, PLL 0x14) and their mutations */
	static const struct { uint32 c[5]; bool lit, rp; const char* what; } kCmd[] = {
		{ { 60u << 24 | 1 << 8 | 128, 0x00020000, 0, 0xf60c0001, 0 }, false, true,
			"TRANSMITTER disable UNIPHYA (recorded)" },
		{ { 16u << 24 | 2 << 8 | 128, 0, 0x010f0014, 0xff, 0 }, false, true,
			"SET_PIXEL_CLOCK off PLL0 (recorded)" },
		{ { 16u << 24 | 2 << 8 | 128, 0x0016a8c8, 0x00021e14, 0, 0 }, true, true,
			"SET_PIXEL_CLOCK on PLL0 148.5 MHz crtc 0 (recorded)" },
		{ { 12u << 24 | 128, 0x04020f00, 0x00003a02, 0, 0 }, true, true,
			"STREAM_SETUP DIG0 (recorded)" },
		{ { 60u << 24 | 1 << 8 | 128, 0x04020100, 0x00003a02, 0xf6000001, 0 }, true, true,
			"TRANSMITTER enable UNIPHYA (recorded)" },
		{ { 60u << 24 | 1 << 8 | 128, 0x00020001, 0, 0xf60c0002, 0 }, false, false,
			"TRANSMITTER disable UNIPHYB (other link)" },
		{ { 60u << 24 | 1 << 8 | 128, 0x00020000, 0x00003a02, 0xf60c0001, 0 }, false, false,
			"TRANSMITTER disable with a symclk" },
		{ { 60u << 24 | 1 << 8 | 128, 0x04020101, 0x00003a02, 0xf6000002, 0 }, false, false,
			"TRANSMITTER enable UNIPHYB (other link)" },
		{ { 16u << 24 | 2 << 8 | 128, 0, 0x010f0015, 0xff, 0 }, false, false,
			"SET_PIXEL_CLOCK off PLL1 (other PLL)" },
		{ { 16u << 24 | 2 << 8 | 128, 0x0016a8c8, 0x00021e15, 0, 0 }, false, false,
			"SET_PIXEL_CLOCK on PLL1 (other PLL)" },
		{ { 16u << 24 | 2 << 8 | 128, 0x0016a8c8, 0x00021e14, 1, 0 }, false, false,
			"SET_PIXEL_CLOCK on crtc 1 (wrong head id)" },
		{ { 16u << 24 | 2 << 8 | 128, 0x000b5464, 0x00021e14, 0, 0 }, false, false,
			"SET_PIXEL_CLOCK on 74.25 MHz (not the request)" },
		{ { 12u << 24 | 128, 0x04020f01, 0x00003a02, 0, 0 }, false, false, "STREAM_SETUP DIG1" },
	};
	for (size_t i = 0; i < sizeof(kCmd) / sizeof(kCmd[0]); i++) {
		snprintf(what, sizeof(what), "DMUB %u/%u %08x %08x %08x (%s): reprogram scope %s, lit"
			" scope %s, frontend refused", kCmd[i].c[0] & 0xff, kCmd[i].c[0] >> 8 & 0xff,
			kCmd[i].c[1], kCmd[i].c[2], kCmd[i].c[3], kCmd[i].what, kCmd[i].rp ? "allowed"
			: "refused", kCmd[i].lit ? "allowed" : "refused");
		check(gm_dmub_ok(rp, kCmd[i].c) == kCmd[i].rp && gm_dmub_ok(lit, kCmd[i].c) == kCmd[i].lit
			&& !gm_dmub_ok(fe, kCmd[i].c), what);
	}
	/*
	 * P2b.8: head 0 at 74.25 MHz (1080p30/25/24) in its reprogram scope. The on forms are derived
	 * from the request (link 0, PLL 0x14) like head 1's recorded ones; the off forms carry no clock
	 */
	const struct gm_scope rp74 = { 0, { 0, 1 }, 74250, 0, false, true };
	static const struct { uint32 c[5]; bool rp74, rp; const char* what; } k74[] = {
		{ { 16u << 24 | 2 << 8 | 128, 0x000b5464, 0x00021e14, 0, 0 }, true, false,
			"SET_PIXEL_CLOCK on PLL0 74.25 MHz crtc 0 (derived)" },
		{ { 12u << 24 | 128, 0x04020f00, 0x00001d01, 0, 0 }, true, false,
			"STREAM_SETUP DIG0 74.25 MHz (derived)" },
		{ { 60u << 24 | 1 << 8 | 128, 0x04020100, 0x00001d01, 0xf6000001, 0 }, true, false,
			"TRANSMITTER enable UNIPHYA 74.25 MHz (derived)" },
		{ { 60u << 24 | 1 << 8 | 128, 0x00020000, 0, 0xf60c0001, 0 }, true, true,
			"TRANSMITTER disable UNIPHYA (recorded)" },
		{ { 16u << 24 | 2 << 8 | 128, 0, 0x010f0014, 0xff, 0 }, true, true,
			"SET_PIXEL_CLOCK off PLL0 (recorded)" },
		{ { 16u << 24 | 2 << 8 | 128, 0x0016a8c8, 0x00021e14, 0, 0 }, false, true,
			"SET_PIXEL_CLOCK on PLL0 148.5 MHz (not the request)" },
		{ { 12u << 24 | 128, 0x04020f00, 0x00003a02, 0, 0 }, false, true,
			"STREAM_SETUP DIG0 148.5 MHz (not the request)" },
		{ { 60u << 24 | 1 << 8 | 128, 0x04020100, 0x00003a02, 0xf6000001, 0 }, false, true,
			"TRANSMITTER enable UNIPHYA 148.5 MHz (not the request)" },
		{ { 16u << 24 | 2 << 8 | 128, 0x000b5464, 0x00021e15, 0, 0 }, false, false,
			"SET_PIXEL_CLOCK 74.25 MHz on PLL1 (other PLL)" },
		{ { 16u << 24 | 2 << 8 | 128, 0x000b5464, 0x00021e14, 1, 0 }, false, false,
			"SET_PIXEL_CLOCK 74.25 MHz on crtc 1 (wrong head id)" },
		{ { 16u << 24 | 2 << 8 | 128, 0x000b5465, 0x00021e14, 0, 0 }, false, false,
			"SET_PIXEL_CLOCK 74.2501 MHz (off by 100 Hz)" },
		{ { 12u << 24 | 128, 0x04020f01, 0x00001d01, 0, 0 }, false, false,
			"STREAM_SETUP DIG1 74.25 MHz" },
		{ { 12u << 24 | 128, 0x04020f00, 0x00001d02, 0, 0 }, false, false,
			"STREAM_SETUP DIG0 74.26 MHz" },
		{ { 60u << 24 | 1 << 8 | 128, 0x04020101, 0x00001d01, 0xf6000002, 0 }, false, false,
			"TRANSMITTER enable UNIPHYB 74.25 MHz (other link)" },
	};
	for (size_t i = 0; i < sizeof(k74) / sizeof(k74[0]); i++) {
		snprintf(what, sizeof(what), "DMUB %u/%u %08x %08x %08x (%s): 74.25 MHz reprogram scope %s,"
			" 148.5 MHz reprogram scope %s", k74[i].c[0] & 0xff, k74[i].c[0] >> 8 & 0xff,
			k74[i].c[1], k74[i].c[2], k74[i].c[3], k74[i].what, k74[i].rp74 ? "allowed" : "refused",
			k74[i].rp ? "allowed" : "refused");
		check(gm_dmub_ok(&rp74, k74[i].c) == k74[i].rp74 && gm_dmub_ok(rp, k74[i].c) == k74[i].rp,
			what);
	}
}

static void
gate_cases(const char* dir)
{
	static struct gm_replay r, copy;
	char what[400];
	uint32 bad, n;
	/* haiku780: Samsung on link 0 (lit, 148.5 MHz), Kiwi on link 1 */
	const struct gm_scope dark = { 1, { 0, 1 }, 74250, 148500 };
	const struct gm_scope off = { 1, { 0, 1 }, 0, 148500 };
	const struct gm_scope lit = { 0, { 0, 1 }, 148500, 0 };
	const struct gm_scope fe = { 0, { 0, 1 }, 148500, 0, true };	/* P2b.6: head 0 native */
	const struct gm_scope rp = { 0, { 0, 1 }, 148500, 0, false, true };	/* P2b.7: a new timing */
	printf("     head-1 plan 1280x720@60 in the head-1 scope, refusals:\n");
	uint32 ref = replay(dir, "p2b3-head1-plan.txt", &dark, true, &r, &bad, &n);
	snprintf(what, sizeof(what), "replay head-1 plan 1280x720@60 in the head-1 scope: %u"
		" registers; writes: open %u, same %u, trigger %u, lit budget %u, shared %u, SMU %u, DMUB %u,"
		" refused %u; DMUB commands %u, refused %u", r.n, r.count[GM_OPEN], r.count[GM_SAME],
		r.count[GM_TRIGGER], r.count[GM_BUDGET], r.count[GM_SHARED], r.count[GM_SMU],
		r.count[GM_DMUB], ref, n, bad);
	check(ref == 0 && bad == 0 && n == 6 && r.n == 285, what);
	/* mutations: one write after the recorded plan, head-1 scope */
	static const struct { uint32 b, v; const char* what; } kMut[] = {
		{ 0x13fa8, 0x00000897, "OTG0_OTG_H_TOTAL (lit timing)" },
		{ 0x14004, 0x00000000, "OTG0_OTG_CONTROL (lit OTG off)" },
		{ 0x0eb28, 0x00800000, "HUBPREQ0 surface address (lit)" },
		{ 0x0eacc, 0x000f0009, "HUBP0_DCHUBP_CNTL blank (lit)" },
		{ 0x1552c, 0x00000001, "DIG0_DIG_FE_CNTL (lit)" },
		{ 0x155c8, 0x00000000, "DIG0_DIG_BE_EN_CNTL (lit)" },
		{ 0x174b4, 0x00000000, "UNIPHYA_LINK_CNTL (lit PHY)" },
		{ 0x00500, 0x00000000, "OTG0_PIXEL_RATE_CNTL (lit DCCG)" },
		{ 0x00564, 0x00ff0080, "DPPCLK0_DTO_PARAM (lit DPP clock)" },
		{ 0x005d8, 0x00000010, "DPPCLK_DTO_CTRL clearing DPPCLK0_DTO_ENABLE" },
		{ 0x24000, 0x0000000f, "MPCC0_MPCC_TOP_SEL (lit blend tree)" },
		{ 0x143a8, 0x00000671, "OTG2_OTG_H_TOTAL (wrong pipe)" },
		{ 0x0056c, 0x00ff0080, "DPPCLK2_DTO_PARAM (wrong pipe: DC's first pipe write)" },
		{ 0x15d2c, 0x00000001, "DIG2_DIG_FE_CNTL (wrong encoder)" },
		{ 0x14f70, 0x00000010, "HPD1 (reads only)" },
		{ 0x0d5ac, 0x00000001, "DOMAIN4_PG_CONFIG (not recorded)" },
		{ 0x0dae0, 0x10080002, "GPINT stream mask without the lit OTG0" },
		{ 0x0da5c, 0x00000000, "DMCUB_INBOX1_RPTR" },
	};
	for (size_t i = 0; i < sizeof(kMut) / sizeof(kMut[0]); i++) {
		snprintf(what, sizeof(what), "head-1 scope refuses [0x%05x] <- 0x%08x: %s", kMut[i].b,
			kMut[i].v, kMut[i].what);
		check(mutate(&r, &dark, kMut[i].b, kMut[i].v) == GM_REFUSED, what);
	}
	/*
	 * P2b.5 underflow clears (optc1_clear_optc_underflow: OPTC_UNDERFLOW_CLEAR bit 12,
	 * hubp2_clear_underflow: HUBP_UNDERFLOW_CLEAR bit 31) in the head-1 scope: head 1's own
	 * pipe is open; the lit OPTC0 is refused, but the lit HUBP0 clear passes as budget
	 * (blank/VTG bits unchanged), so only the host's crtc 1 keeps head 0's flags
	 */
	static const struct { uint32 b, old, v; int want; const char* what; } kClr[] = {
		{ 0x13e68, 0x00000400, 0x00001400, GM_OPEN, "OPTC1 underflow clear (trace seq 3978)" },
		{ 0x0ee3c, 0x100f001b, 0x900f001b, GM_OPEN, "HUBP1 underflow clear" },
		/* 0.1.0-9: HUBP_UNDERFLOW_CLEAR does not self-clear; do_clear_underflow releases it */
		{ 0x0ee3c, 0x800f0012, 0x000f0012, GM_OPEN, "HUBP1 underflow clear release" },
		{ 0x13e28, 0x00000400, 0x00001400, GM_REFUSED, "OPTC0 underflow clear (lit)" },
		{ 0x0eacc, 0x000f0400, 0x800f0400, GM_BUDGET, "HUBP0 underflow clear (lit)" },
		{ 0x0eacc, 0x800f0400, 0x000f0400, GM_BUDGET, "HUBP0 underflow clear release (lit)" },
	};
	for (size_t i = 0; i < sizeof(kClr) / sizeof(kClr[0]); i++) {
		snprintf(what, sizeof(what), "head-1 scope [0x%05x] 0x%08x <- 0x%08x (%s): %s",
			kClr[i].b, kClr[i].old, kClr[i].v, kClr[i].what, gm_class_name[kClr[i].want]);
		check(gm_reg_class(&dark, kClr[i].b / 4, kClr[i].old, kClr[i].v, 0) == kClr[i].want, what);
	}
	/* SMU: the message id in C2PMSG_67 with the last C2PMSG_83 as the parameter */
	static const struct { uint32 msg, param; bool ok; const char* what; } kSmuMut[] = {
		{ 0x04, 900, false, "dispclk 900 MHz" }, { 0x04, 148, false, "dispclk 148 < lit 149" },
		{ 0x08, 10, false, "deep sleep 10 < lit 11" }, { 0x07, 199, false, "dcfclk 199 < 200" },
		{ 0x15, 0x700, false, "AllowZstatesEntry 0x700" }, { 0x02, 0, false, "GetSmuVersion" },
		{ 0x08, 14, true, "deep sleep 14, as recorded" }, { 0x04, 153, true, "dispclk 153" },
	};
	for (size_t i = 0; i < sizeof(kSmuMut) / sizeof(kSmuMut[0]); i++) {
		copy = r;
		copy.param = kSmuMut[i].param;
		snprintf(what, sizeof(what), "head-1 scope SMU 0x%02x param %u (%s): %s", kSmuMut[i].msg,
			kSmuMut[i].param, kSmuMut[i].what, kSmuMut[i].ok ? "allowed" : "refused");
		check((gm_replay_write(&copy, &dark, 0x58a0c / 4, kSmuMut[i].msg, 0) == GM_SMU)
			== kSmuMut[i].ok, what);
	}
	/* DMUB: the recorded words, mutated copies, the derived stream-off forms */
	static const struct { uint32 c[5]; int s; bool ok; const char* what; } kCmd[] = {
		{ { 16u << 24 | 2 << 8 | 128, 0x000b5464, 0x00021e15, 1, 0 }, 0, true,
			"SET_PIXEL_CLOCK as recorded" },
		{ { 16u << 24 | 2 << 8 | 128, 0x001e8480, 0x00021e15, 1, 0 }, 0, false,
			"SET_PIXEL_CLOCK 200 MHz" },
		{ { 16u << 24 | 2 << 8 | 128, 0x000b5464, 0x00021e14, 1, 0 }, 0, false,
			"SET_PIXEL_CLOCK on PLL0, the lit head's" },
		{ { 16u << 24 | 2 << 8 | 128, 0x000b5464, 0x00021e15, 0, 0 }, 0, false,
			"SET_PIXEL_CLOCK for CRTC 0" },
		{ { 12u << 24 | 128, 0x04020f01, 0x00001d01, 0, 0 }, 0, true, "STREAM_SETUP as recorded" },
		{ { 12u << 24 | 128, 0x04020f01, 20000, 0, 0 }, 0, false, "STREAM_SETUP 200 MHz" },
		{ { 12u << 24 | 128, 0x04020f00, 0x00001d01, 0, 0 }, 0, false,
			"STREAM_SETUP from the wrong engine (DIG0)" },
		{ { 12u << 24 | 128, 0x04020f01, 0x00003a02, 0, 0 }, 0, false,
			"STREAM_SETUP at the lit clock, not the request" },
		{ { 60u << 24 | 1 << 8 | 128, 0x04020101, 0x00001d01, 0xf6000002, 0 }, 0, true,
			"TRANSMITTER enable as recorded" },
		{ { 60u << 24 | 1 << 8 | 128, 0x04020100, 0x00001d01, 0xf6000001, 0 }, 0, false,
			"TRANSMITTER enable on UNIPHYA, the lit PHY" },
		{ { 60u << 24 | 1 << 8 | 128, 0x00020001, 0, 0xf6000002, 0 }, 0, false,
			"TRANSMITTER disable during a modeset" },
		{ { 4u << 24 | 3 << 8 | 128, 0, 0, 0, 0 }, 0, false, "ENABLE_DISP_POWER_GATING (golden init)" },
		{ { 73, 0x0002533c, 0x000186a0, 0, 0 }, 0, false,
			"NOTIFY_CLOCKS dppclk 100 MHz, dcfclk 0: below the lit head" },
		{ { 60u << 24 | 1 << 8 | 128, 0x00020001, 0, 0xf6000002, 0 }, 1, true,
			"stream-off: TRANSMITTER disable (derived)" },
		{ { 16u << 24 | 2 << 8 | 128, 0, 0x01000015, 0xff, 0 }, 1, true,
			"stream-off: SET_PIXEL_CLOCK PLL1 off (derived)" },
		{ { 16u << 24 | 2 << 8 | 128, 0, 0x01000014, 0xff, 0 }, 1, false,
			"stream-off: SET_PIXEL_CLOCK PLL0 off, the lit head's" },
		{ { 12u << 24 | 128, 0x04020f01, 0x00001d01, 0, 0 }, 1, false, "stream-off: STREAM_SETUP" },
	};
	for (size_t i = 0; i < sizeof(kCmd) / sizeof(kCmd[0]); i++) {
		snprintf(what, sizeof(what), "DMUB %u/%u %08x %08x %08x in the head-1 %s scope (%s): %s",
			kCmd[i].c[0] & 0xff, kCmd[i].c[0] >> 8 & 0xff, kCmd[i].c[1], kCmd[i].c[2], kCmd[i].c[3],
			kCmd[i].s ? "stream-off" : "modeset", kCmd[i].what, kCmd[i].ok ? "allowed" : "refused");
		check(gm_dmub_ok(kCmd[i].s ? &off : &dark, kCmd[i].c) == kCmd[i].ok, what);
	}
	/* the head-1 plan is no head-0 one: its pipe-1 writes are refused in the head-0 scope */
	ref = replay(dir, "p2b3-head1-plan.txt", &lit, false, &r, &bad, &n);
	snprintf(what, sizeof(what), "replay head-1 plan in the head-0 scope: refused %u writes, DMUB"
		" %u of %u", ref, bad, n);
	check(ref != ~0u && ref > 100 && bad >= 3, what);
	/*
	 * head 0 native in the lit scope. The recorded fixture (0.1.0-4) still holds DC's
	 * AllowZstatesEntry 0x700 (seq 853), which the gate must keep refusing; 0.1.0-10 keeps DC
	 * from sending it (dc_backend.c set_mode), and a fresh dry plan becomes the fixture
	 */
	printf("     head-0 plan native in the head-0 scope (head 1 off), refusals:\n");
	ref = replay(dir, "p2b3-head0-plan.txt", &lit, true, &r, &bad, &n);
	snprintf(what, sizeof(what), "replay head-0 plan native in the head-0 scope: %u registers;"
		" writes: open %u, same %u, trigger %u, shared %u, SMU %u, DMUB %u, refused %u (seq 853:"
		" AllowZstatesEntry 0x700); DMUB commands %u, refused %u", r.n, r.count[GM_OPEN], r.count[GM_SAME], r.count[GM_TRIGGER],
		r.count[GM_SHARED], r.count[GM_SMU], r.count[GM_DMUB], ref, n, bad);
	check(ref == 1 && bad == 0 && n == 4 && r.n == 192, what);
	/*
	 * P2b.6 frontend: the same plan, classified the same but for one write: the same-value
	 * OTG0 0x13fb8 write is "same", not "open"; the 0x700 is still the one refusal
	 */
	static struct gm_replay rf;
	uint32 badF, nF, refF = replay(dir, "p2b3-head0-plan.txt", &fe, true, &rf, &badF, &nF);
	snprintf(what, sizeof(what), "replay head-0 plan native in the frontend scope: %u registers;"
		" writes: open %u, same %u, trigger %u, shared %u, SMU %u, DMUB %u, refused %u; DMUB"
		" commands %u, refused %u: as the head-0 scope, one open write now same", rf.n, rf.count[GM_OPEN],
		rf.count[GM_SAME], rf.count[GM_TRIGGER], rf.count[GM_SHARED], rf.count[GM_SMU],
		rf.count[GM_DMUB], refF, nF, badF);
	bool sameF = rf.count[GM_SAME] == r.count[GM_SAME] + 1
		&& rf.count[GM_OPEN] + 1 == r.count[GM_OPEN];
	for (int c = GM_TRIGGER; c < GM_COUNT; c++)
		sameF = sameF && rf.count[c] == r.count[c];
	check(refF == 1 && badF == 0 && nF == 4 && rf.n == 192 && sameF, what);
	/* P2b.6: the 0.1.0-10 dry plan (no 0x700) passes whole; box: frontend open 190, same 1 */
	static struct gm_replay r6, rf6;
	uint32 bad6, n6, ref6 = replay(dir, "p2b6-head0-plan.txt", &lit, true, &r6, &bad6, &n6);
	snprintf(what, sizeof(what), "replay head-0 plan native 0.1.0-10 in the head-0 scope: %u"
		" registers; writes: open %u, same %u, shared %u, SMU %u, DMUB %u, refused %u; DMUB"
		" commands %u, refused %u", r6.n, r6.count[GM_OPEN], r6.count[GM_SAME], r6.count[GM_SHARED],
		r6.count[GM_SMU], r6.count[GM_DMUB], ref6, n6, bad6);
	check(ref6 == 0 && bad6 == 0 && n6 == 4 && r6.n == 192 && r6.count[GM_OPEN] == 191
		&& r6.count[GM_SAME] == 0 && r6.count[GM_SHARED] == 114 && r6.count[GM_SMU] == 21
		&& r6.count[GM_DMUB] == 4, what);
	ref6 = replay(dir, "p2b6-head0-plan.txt", &fe, true, &rf6, &bad6, &n6);
	snprintf(what, sizeof(what), "replay head-0 plan native 0.1.0-10 in the frontend scope: %u"
		" registers; writes: open %u, same %u, shared %u, SMU %u, DMUB %u, refused %u; DMUB"
		" commands %u, refused %u (as the box)", rf6.n, rf6.count[GM_OPEN], rf6.count[GM_SAME],
		rf6.count[GM_SHARED], rf6.count[GM_SMU], rf6.count[GM_DMUB], ref6, n6, bad6);
	check(ref6 == 0 && bad6 == 0 && n6 == 4 && rf6.n == 192 && rf6.count[GM_OPEN] == 190
		&& rf6.count[GM_SAME] == 1 && rf6.count[GM_TRIGGER] == 0 && rf6.count[GM_BUDGET] == 0
		&& rf6.count[GM_SHARED] == 114 && rf6.count[GM_SMU] == 21 && rf6.count[GM_DMUB] == 4, what);
	/* frontend mutations: the lit link and OTG0 timing change -> refused; open without the flag */
	static const struct { uint32 b, v; int want; const char* what; } kFe[] = {
		{ 0x13fa8, 0x00000897, GM_REFUSED, "OTG0_OTG_H_TOTAL" },
		{ 0x13fd8, 0x00000000, GM_REFUSED, "OTG0_OTG_V_BLANK_START_END" },
		{ 0x14004, 0x00000000, GM_REFUSED, "OTG0_OTG_CONTROL (lit OTG off)" },
		{ 0x1552c, 0x00000001, GM_REFUSED, "DIG0_DIG_FE_CNTL" },
		{ 0x155c8, 0x00000000, GM_REFUSED, "DIG0_DIG_BE_EN_CNTL" },
		{ 0x174b4, 0x00000000, GM_REFUSED, "UNIPHYA_LINK_CNTL" },
		{ 0x00400, 0x00000000, GM_REFUSED, "PHYPLL0_PIXCLK_RESYNC_CNTL" },
		{ 0x0d448, 0x00000000, GM_REFUSED, "PHYASYMCLK_CLOCK_CNTL" },
		{ 0x14f10, 0x00000000, GM_REFUSED, "DIO_LINKA_CNTL" },
		{ 0x13fe8, 0x00000001, GM_OPEN, "OTG0 TRIGA_MANUAL_TRIG (the trigger stays open)" },
		{ 0x0eb28, 0x00800000, GM_OPEN, "HUBPREQ0 surface address (front end)" },
		{ 0x24000, 0x0000000f, GM_OPEN, "MPCC0_MPCC_TOP_SEL (front end)" },
	};
	for (size_t i = 0; i < sizeof(kFe) / sizeof(kFe[0]); i++) {
		snprintf(what, sizeof(what), "frontend scope [0x%05x] <- 0x%08x (%s): %s; head-0 scope:"
			" open", kFe[i].b, kFe[i].v, kFe[i].what, gm_class_name[kFe[i].want]);
		check(mutate(&rf, &fe, kFe[i].b, kFe[i].v) == kFe[i].want
			&& mutate(&r, &lit, kFe[i].b, kFe[i].v) == GM_OPEN, what);
	}
	check(gm_reg_class(&fe, 0x13fa8 / 4, 0x897, 0x897, 0) == GM_SAME,
		"frontend scope OTG0_OTG_H_TOTAL: the same value passes");
	/* frontend: no DMUB VBIOS (128) command at all, the clock notify still allowed */
	static const struct { uint32 c[5]; bool lit, ok; const char* what; } kFeCmd[] = {
		{ { 12u << 24 | 128, 0x04020f00, 0x00003a02, 0, 0 }, true, false, "STREAM_SETUP DIG0" },
		{ { 16u << 24 | 2 << 8 | 128, 0x0016a8c8, 0x00021e14, 0, 0 }, true, false,
			"SET_PIXEL_CLOCK PLL0 148.5 MHz" },
		{ { 60u << 24 | 1 << 8 | 128, 0x04020100, 0x00003a02, 0xf6000001, 0 }, true, false,
			"TRANSMITTER enable UNIPHYA" },
		{ { 73, 0x0002533c, 0x000247a3, 0x00030d40, 0x000029b1 }, true, true,
			"NOTIFY_CLOCKS as recorded" },
	};
	for (size_t i = 0; i < sizeof(kFeCmd) / sizeof(kFeCmd[0]); i++) {
		snprintf(what, sizeof(what), "DMUB %u/%u %08x %08x %08x (%s): head-0 scope %s, frontend"
			" scope %s", kFeCmd[i].c[0] & 0xff, kFeCmd[i].c[0] >> 8 & 0xff, kFeCmd[i].c[1],
			kFeCmd[i].c[2], kFeCmd[i].c[3], kFeCmd[i].what, kFeCmd[i].lit ? "allowed" : "refused",
			kFeCmd[i].ok ? "allowed" : "refused");
		check(gm_dmub_ok(&lit, kFeCmd[i].c) == kFeCmd[i].lit
			&& gm_dmub_ok(&fe, kFeCmd[i].c) == kFeCmd[i].ok, what);
	}
	reprogram_cases(dir, &lit, &fe, &rp);
}

/* P2b.9 steps: every call succeeds and is counted */
static uint32 sCalls;
static dcn_mode sCommitted[RDCN_HEADS];	/* each head's last commit with a mode */

static status_t
ok_step(void* c, int head, const dcn_mode* m, const dcn_surface* s)
{
	sCalls++;
	return B_OK;
}

static status_t
ok_step_f(void* c, int head, const dcn_mode* m, const dcn_surface* s, uint32 f)
{
	sCalls++;
	return B_OK;
}

static void
ok_publish(void* c, int head, const dcn_mode* m, const dcn_surface* s)
{
	sCalls++;
}

static status_t
ok_commit(void* c, int head, const dcn_mode* m, const dcn_surface* s, uint32 f)
{
	if (m != NULL)
		sCommitted[head] = *m;
	return ok_step_f(c, head, m, s, f);
}

static const struct rdcn_ms_ops kOk = { ok_step, ok_step, ok_commit, ok_step_f, ok_publish, quiet };

/* the machine on the Samsung's adopted mode (its EDID DTD), head 0 live */
static void
ms_samsung(struct rdcn_ms* ms, const dcn_mode* native, uint32 real)
{
	memset(ms, 0, sizeof(*ms));
	ms->ops = &kOk;
	ms->state = RDCN_MS_UP;
	ms->real = real;
	ms->native = *native;
	ms->gop = (dcn_surface){ 0, 7680, 1920, 1080, DCN_FMT_ARGB8888 };
	ms->head[0].live = true;
	ms->head[0].mode = ms->head[0].dc_mode = *native;
	ms->head[0].surf = ms->gop;
	sCalls = 0;
}

/*
 * P3.2a: a monitor swap on head 0 (Samsung -> Kiwi 1920a -> Kiwi default0 -> Samsung) through the
 * policy with the lists rebuilt from the fixtures: the hash tells the sinks apart, the head-0 list
 * is rebuilt (native first), the live mode is relit only where the new sink lists it, else lost
 */
static void
hotplug_cases(const char* dir)
{
	static uint8 sam[256], k1[256], k0[256];
	struct rdcn_ms ms;
	dcn_mode nat, l[RDCN_LIST_MAX];
	struct rdcn_sink k;
	size_t ns = load(dir, "samsung-c27f591", sam, sizeof(sam));
	size_t n1 = load(dir, "kiwi-1920a", k1, sizeof(k1)), n0 = load(dir, "kiwi-default0", k0,
		sizeof(k0));
	check(ns == 256 && n1 == 256 && n0 == 256 && rdcn_dtd(sam + 54, &nat), "hotplug: fixtures");
	uint32 hs = rdcn_edid_hash(sam, ns), h1 = rdcn_edid_hash(k1, n1), h0 = rdcn_edid_hash(k0, n0);
	check(hs != h1 && hs != h0 && h1 != h0 && hs == rdcn_edid_hash(sam, ns),
		"hotplug: EDID hash tells Samsung, Kiwi 1920a, Kiwi default0 apart");
	ms_samsung(&ms, &nat, 3 | RDCN_REAL_HEAD0_ANY | RDCN_REAL_HEAD0_OFF);
	/* gone: nothing run; Kiwi 1920a (1080p60 at 142.38 MHz only): the Samsung's 148.5 MHz lost */
	check(rdcn_ms_hotplug(&ms, 0, false, false, false) == B_OK && sCalls == 0 && ms.head[0].gone,
		"hotplug: head 0 gone, hardware untouched");
	bool listed = rdcn_hp_listed(&ms, 0, k1, n1, RDCN_LIST_EDID);
	check(!listed && rdcn_ms_hotplug(&ms, 0, true, true, listed) == B_OK && sCalls == 0
		&& ms.head[0].lost && ms.head[0].live, "hotplug: Kiwi 1920a lacks the mode: lost, no relight");
	uint32 n = rdcn_edid_list(k1, n1, RDCN_LIST_EDID, &k, l, RDCN_LIST_MAX);
	check(rdcn_ms_list(&ms, 0, l, &n, RDCN_LIST_MAX) == B_OK && n == 2 && l[0].clock_khz == 148500
		&& l[1].clock_khz == 142380, "hotplug: list rebuilt for Kiwi 1920a: native first, its 1080p60");
	/* Kiwi default0 lists 1080p60 at 148.5 MHz: relit (FORCE, the front end) */
	sCalls = 0;
	listed = rdcn_hp_listed(&ms, 0, k0, n0, RDCN_LIST_EDID);
	check(listed && rdcn_ms_hotplug(&ms, 0, true, true, listed) == B_OK && sCalls == 5
		&& !ms.head[0].lost, "hotplug: Kiwi default0 lists it: relit (V F C Y P)");
	n = rdcn_edid_list(k0, n0, RDCN_LIST_EDID, &k, l, RDCN_LIST_MAX);
	check(rdcn_ms_list(&ms, 0, l, &n, RDCN_LIST_MAX) == B_OK && n == 8 && l[0].clock_khz == 148500,
		"hotplug: list rebuilt for Kiwi default0: 8 modes, native first");
	sCalls = 0;
	listed = rdcn_hp_listed(&ms, 0, sam, ns, RDCN_LIST_EDID);
	check(listed && rdcn_ms_hotplug(&ms, 0, true, true, listed) == B_OK && sCalls == 5,
		"hotplug: the Samsung back: relit");
	/* two identical monitors: the hash is equal, so only "gone" tells a replug; the heads stay
	 * apart by link, on either link */
	static uint8 twin[256];
	memcpy(twin, sam, sizeof(twin));
	check(rdcn_edid_hash(twin, ns) == hs, "twins: equal EDID hashes");
	const uint32 kind[2] = { DCN_CONN_HDMI, DCN_CONN_HDMI };
	const bool sink[2] = { true, true };
	check(rdcn_head1_pick(kind, sink, 2, 0) == 1 && rdcn_head1_pick(kind, sink, 2, 1) == 0,
		"twins: head 1 is the link that is not head 0's, whichever is lit");
	for (int h = 0; h < 2; h++) {
		ms_samsung(&ms, &nat, 3 | RDCN_REAL_HEAD0_ANY | RDCN_REAL_HEAD0_OFF);
		check(rdcn_modeset(&ms, 1, &nat, 0) == B_OK && ms.head[1].live, "twins: head 1 lit at head 0's mode");
		sCalls = 0;
		bool same = rdcn_ms_hotplug(&ms, h, true, false, true) == B_OK && sCalls == 0;
		bool gone = rdcn_ms_hotplug(&ms, h, false, false, false) == B_OK && ms.head[h].gone
			&& !ms.head[!h].gone && ms.head[!h].live;
		sCalls = 0;
		check(same && gone && rdcn_ms_hotplug(&ms, h, true, false, true) == B_OK && sCalls > 0
			&& ms.head[0].live && ms.head[1].live && !ms.head[h].gone && !ms.head[h].lost,
			h ? "twins: head 1 replugged, the same EDID: relit, head 0 untouched"
				: "twins: head 0 replugged, the same EDID: relit, head 1 untouched");
	}
	/* the firmware lit both links: no head-1 call, no head-0 off, no step run */
	const uint32 all = 3 | RDCN_REAL_HEAD0_ANY | RDCN_REAL_HEAD0_OFF;
	check(rdcn_ms_real(1, 0) == all && rdcn_ms_real(2, 1) == all
		&& rdcn_ms_real(3, 0) == rdcn_ms_real(3, 1), "firmware lit one link, either: every call allowed");
	ms_samsung(&ms, &nat, rdcn_ms_real(3, 1));
	check(rdcn_modeset(&ms, 1, &nat, 0) == B_NOT_ALLOWED
		&& rdcn_ms_dpms(&ms, 0, DCN_DPMS_OFF, 0) == B_NOT_ALLOWED && sCalls == 0 && ms.head[0].live
		&& !ms.head[0].stuck, "firmware lit both links: head 1 and head-0 DPMS off refused, no step");
}

/* the Samsung's base block alone (no CTA modes), its 1080p60 DTD's vsync off lines after the picture */
static void
edid_vsync(uint8* e, const uint8* sam, uint32 off)
{
	uint8 sum = 0;
	memcpy(e, sam, 128);
	e[54 + 10] = off << 4 | 5;
	e[126] = 0;
	for (int i = 0; i < 127; i++)
		sum += e[i];
	e[127] = -sum;
}

/* the last commit on head: 1080p60 at 148.5 MHz with vsync at start */
static bool
ran_1080(int head, uint32 start)
{
	const dcn_mode* m = &sCommitted[head];
	return m->clock_khz == 148500 && m->hdisplay == 1920 && m->vtotal == 1125
		&& m->vsync_start == start && m->vsync_end == start + 5;
}

/* wide on two different monitors: head 0's DTD has vsync 1082-1087 (F156P1), head 1's 1084-1089 */
static void
wide_pair_cases(const char* dir)
{
	static uint8 sam[256], kiwi[256], f[128], g[128];
	static dcn_mode w[RDCN_LIST_MAX], l1[RDCN_LIST_MAX];
	struct rdcn_sink k, k1;
	struct rdcn_ms ms;
	dcn_mode nat;
	size_t ns = load(dir, "samsung-c27f591", sam, sizeof(sam)), nk = load(dir, "kiwi-1920a", kiwi,
		sizeof(kiwi));
	edid_vsync(f, sam, 2);
	edid_vsync(g, sam, 3);
	check(ns == 256 && nk == 256 && rdcn_dtd(f + 54, &nat) && nat.vsync_start == 1082
		&& nat.vsync_end == 1087, "wide pair: fixtures");
	uint32 n = rdcn_edid_list(f, sizeof(f), RDCN_LIST_EDID, &k, w, RDCN_LIST_MAX), wn = n, hd = 0;
	uint32 n1 = rdcn_edid_list(sam, ns, RDCN_LIST_EDID, &k1, l1, RDCN_LIST_MAX);
	rdcn_wide_list(w, &wn, RDCN_LIST_MAX, l1, n1);
	const dcn_mode* wide = NULL;
	for (uint32 i = n; i < wn; i++)
		if (w[i].clock_khz == 148500 && w[i].hdisplay == 1920 && w[i].vtotal == 1125
			&& w[i].htotal == 2200) {
			wide = &w[i];
			hd++;
		}
	check(hd == 1 && wide->vsync_start == 1082, "wide pair: vsync 1082 and 1084: one wide 1080p60,"
		" head 0's timing");
	if (wide == NULL)
		return;
	{	/* the rule itself */
		dcn_mode a[4] = { nat, nat }, b[2] = { nat, nat };
		uint32 c = 2;
		a[1].vsync_start++;
		b[0].vsync_start += 2;
		b[0].flags ^= 3;	/* both polarities */
		check(rdcn_wide_pair(b, 1, &nat) == &b[0] && rdcn_wide_pair(b, 2, &nat) == &b[1],
			"wide pair: another sync pairs, the exact entry is preferred");
		rdcn_wide_list(a, &c, 4, b, 2);
		check(c == 3, "wide pair: two head-0 entries apart only by sync: one wide mode");
		bool none = true;
		for (int i = 0; i < 6; i++) {
			b[0] = nat;
			b[0].clock_khz += i == 0;
			b[0].htotal += i == 1;
			b[0].vtotal += i == 2;
			b[0].hdisplay -= i == 3 ? 64 : 0;
			b[0].vdisplay -= i == 4;
			b[0].flags ^= i == 5 ? DCN_MODE_INTERLACE : 0;
			none = none && rdcn_wide_pair(b, 1, &nat) == NULL;
		}
		check(none, "wide pair: another clock, total, size or interlace: none");
	}
	ms_samsung(&ms, &nat, 3 | RDCN_REAL_HEAD0_ANY | RDCN_REAL_HEAD0_OFF);
	ms.l1 = l1 + n1;	/* a list without the pair */
	ms.n1 = 1;
	l1[n1] = nat;
	l1[n1].clock_khz++;
	check(rdcn_ms_set(&ms, &k, w, wn, wide) == B_BAD_VALUE && sCalls == 0 && !ms.wide,
		"wide pair: SET without head 1's entry: B_BAD_VALUE, no step");
	ms.l1 = l1;
	ms.n1 = n1;
	check(rdcn_ms_set(&ms, &k, w, wn, wide) == B_OK && ms.wide && ran_1080(0, 1082)
		&& ran_1080(1, 1084), "wide pair: SET runs head 0 at vsync 1082, head 1 at 1084");
	sCalls = 0;
	check(rdcn_ms_set(&ms, &k, w, wn, wide) == B_OK && sCalls == 0, "wide pair: SET again: a no-op");
	/* head 1 out, then: the same monitor; another one with vsync 1083; one without the mode */
	memset(sCommitted, 0, sizeof(sCommitted));
	bool out = rdcn_ms_hotplug(&ms, 1, false, false, false) == B_OK && !ms.head[1].live;
	bool in = rdcn_hp_listed(&ms, 1, sam, ns, RDCN_LIST_EDID);
	check(out && in && rdcn_ms_hotplug(&ms, 1, true, false, in) == B_OK && ms.head[1].live
		&& !ms.head[1].lost && ran_1080(1, 1084), "wide pair: head 1 replugged: relit at 1084");
	out = rdcn_ms_hotplug(&ms, 1, false, false, false) == B_OK;
	in = rdcn_hp_listed(&ms, 1, g, sizeof(g), RDCN_LIST_EDID);
	check(out && in && rdcn_ms_hotplug(&ms, 1, true, true, in) == B_OK && ms.head[1].live
		&& !ms.head[1].lost && ran_1080(1, 1083), "wide pair: another monitor: relit at its 1083");
	/* swapped while asleep: the wake runs the new monitor's timing */
	out = rdcn_ms_dpms(&ms, 0, DCN_DPMS_OFF, 0) == B_OK && ms.head[1].asleep;
	in = rdcn_hp_listed(&ms, 1, sam, ns, RDCN_LIST_EDID);
	check(out && in && rdcn_ms_hotplug(&ms, 1, true, true, in) == B_OK && !ms.head[1].live
		&& rdcn_ms_dpms(&ms, 0, DCN_DPMS_ON, 0) == B_OK && ms.head[1].live && ran_1080(0, 1082)
		&& ran_1080(1, 1084), "wide pair: swapped asleep: the wake runs 1082 and 1084");
	out = rdcn_ms_hotplug(&ms, 1, false, false, false) == B_OK;
	in = rdcn_hp_listed(&ms, 1, kiwi, nk, RDCN_LIST_EDID);
	check(out && !in && rdcn_ms_hotplug(&ms, 1, true, true, in) == B_OK && !ms.head[1].live
		&& ms.head[1].lost && ms.head[0].live, "wide pair: a monitor without the mode: dark, lost");
}

/*
 * Head 1's list on its own sink (Kiwi default0) and the wide desktop over it and the Samsung: the
 * wide entries, their display_modes and matching, a SET through the list; P3.3c: a head-0 off, on and
 * relight run with a dev head 1 left lit
 */
static void
head1_cases(const char* dir)
{
	static uint8 sam[256], k0[256];
	static dcn_mode all[RDCN_LIST_MAX], l[RDCN_LIST_MAX], w[RDCN_LIST_MAX];
	struct rdcn_sink k, ks;
	struct rdcn_ms ms;
	dcn_mode nat;
	char what[256];
	size_t ns = load(dir, "samsung-c27f591", sam, sizeof(sam));
	size_t n0 = load(dir, "kiwi-default0", k0, sizeof(k0));
	check(ns == 256 && n0 == 256 && rdcn_dtd(sam + 54, &nat), "head 1: fixtures");
	uint32 n = rdcn_edid_list(k0, n0, RDCN_LIST_EDID, &k, all, RDCN_LIST_MAX), m = n;
	/* the list: every Kiwi mode validated for head 1, the sink's order, no native inserted */
	ms_samsung(&ms, &nat, 3 | RDCN_REAL_HEAD0_ANY | RDCN_REAL_HEAD0_OFF);
	memcpy(l, all, sizeof(l));
	status_t st = rdcn_ms_list(&ms, 1, l, &m, RDCN_LIST_MAX);
	check(st == B_OK && n == 8 && m == 8 && sCalls == 8 && memcmp(l, all, sizeof(dcn_mode) * 8) == 0,
		"head 1 list: Kiwi default0's 8 modes, each validated, in the sink's order");
	m = n;
	ms.real = 1 | RDCN_REAL_HEAD0_ANY;
	check(rdcn_ms_list(&ms, 1, l, &m, RDCN_LIST_MAX) == B_OK && m == 0,
		"head 1 list: no real head-1 calls, no modes");
	m = n;
	ms.real = 3;
	ms.head[1].stuck = true;
	check(rdcn_ms_list(&ms, 1, l, &m, RDCN_LIST_MAX) == B_OK && m == 0,
		"head 1 list: head 1 stuck, no modes");
	check(rdcn_ms_list(&ms, 2, l, &m, RDCN_LIST_MAX) == B_BAD_INDEX, "head 2: B_BAD_INDEX");
	/* the wide entries: the Samsung's list as it is, then each mode the Kiwi has too */
	ms_samsung(&ms, &nat, 3 | RDCN_REAL_HEAD0_ANY | RDCN_REAL_HEAD0_OFF);
	uint32 sn = rdcn_edid_list(sam, ns, RDCN_LIST_EDID, &ks, l, RDCN_LIST_MAX);
	check(rdcn_ms_list(&ms, 0, l, &sn, RDCN_LIST_MAX) == B_OK && sn == 17, "wide list: head 0's 17");
	uint32 wn = sn, both = 0, good = 0;
	memcpy(w, l, sizeof(w));
	rdcn_wide_list(w, &wn, RDCN_LIST_MAX, all, n);
	for (uint32 i = 0; i < sn; i++)
		for (uint32 j = 0; j < n; j++)
			both += memcmp(&l[i], &all[j], sizeof(l[i])) == 0 && l[i].hdisplay % 64 == 0;
	const dcn_mode* w1080 = NULL;
	for (uint32 i = sn; i < wn; i++) {
		display_mode d = rdcn_display_mode(&w[i]);
		dcn_mode b, one = w[i];
		one.flags &= ~DCN_MODE_WIDE;
		good += d.virtual_width == 2 * w[i].hdisplay && d.virtual_height == w[i].vdisplay
			&& d.timing.h_display == w[i].hdisplay && d.flags == 0 && rdcn_from_display(&d, &b)
			&& memcmp(&b, &w[i], sizeof(b)) == 0 && rdcn_list_pick(w, wn, &b) == &w[i]
			&& rdcn_list_pick(w, wn, &one) < &w[sn] && rdcn_list_pick(l, sn, &b) == NULL;
		w1080 = i == sn ? &w[i] : w1080;
	}
	snprintf(what, sizeof(what), "wide list: %u wide modes after head 0's %u (%u in both lists), the"
		" first %ux%u; each round-trips as 2w x h and matches only itself", wn - sn, sn, both,
		w[sn].hdisplay, w[sn].vdisplay);
	check(wn > sn && wn - sn == both && good == both && memcmp(w, l, sn * sizeof(*w)) == 0
		&& w1080 != NULL && w1080->hdisplay == 1920 && rdcn_hz(w1080) == 60, what);
	{	/* one clock step apart, the width, the size limit, a full list, no head-1 sink */
		dcn_mode a[3] = { nat, nat, nat }, b = nat;
		uint32 c = 1;
		b.clock_khz++;
		rdcn_wide_list(a, &c, 3, &b, 1);
		bool no = c == 1;
		a[0].hdisplay = b.hdisplay = 1680;
		b.clock_khz--;
		rdcn_wide_list(a, &c, 3, &b, 1);
		no = no && c == 1;
		a[0].hdisplay = b.hdisplay = 2560;
		a[0].vdisplay = b.vdisplay = 1639;	/* 20480 x 1639 is over 32 MiB, x 1638 is not */
		rdcn_wide_list(a, &c, 3, &b, 1);
		no = no && c == 1;
		a[0].vdisplay = b.vdisplay = 1638;
		rdcn_wide_list(a, &c, 1, &b, 1);
		no = no && c == 1;
		rdcn_wide_list(a, &c, 3, &b, 0);
		check(no && c == 1, "wide list: another clock, 1680 wide, over 32 MiB, full, no sink: none");
		rdcn_wide_list(a, &c, 3, &b, 1);
		check(c == 2 && a[1].flags == (a[0].flags | DCN_MODE_WIDE), "wide list: 32 MiB fits");
	}
	{	/* what app_server may send besides: a page to flip to, a taller or odd virtual size */
		display_mode d = rdcn_display_mode(w1080), p = d, h = d, o = d;
		dcn_mode b;
		p.virtual_height = 2 * 1080 + 1;
		h.virtual_height = 2 * 1080;
		o.virtual_width = 3839;
		check(!rdcn_from_display(&p, &b) && !rdcn_from_display(&h, &b) && !rdcn_from_display(&o, &b),
			"wide mode with a second page, a double height or an odd width: refused");
	}
	/* the halves of every wide mode: side by side in one row, inside [24, 56) MiB */
	bool halves = true;
	ms.wide = true;
	for (uint32 i = sn; i < wn; i++) {
		dcn_surface a, b;
		halves = halves && rdcn_slot_pick(&ms, 0, &w[i], &a) && rdcn_slot_pick(&ms, 1, &w[i], &b)
			&& a.carve_offset == 24u << 20 && b.carve_offset == a.carve_offset + 4u * w[i].hdisplay
			&& b.carve_offset % 256 == 0 && a.pitch_bytes == b.pitch_bytes && a.pitch_bytes % 256 == 0
			&& a.pitch_bytes >= 8u * w[i].hdisplay && a.width == w[i].hdisplay && b.width == a.width
			&& a.carve_offset + (uint64)a.pitch_bytes * a.height <= 56u << 20;
	}
	ms.wide = false;
	check(halves, "wide surface: head 0 the left half, head 1 the right one, one pitch, in bounds");
	/* a SET through the list; unlisted wide modes and Screen's 'the same size, 60.3 Hz' as usual */
	dcn_mode off = *w1080;
	off.htotal += 8;
	sCalls = 0;
	check(rdcn_ms_set(&ms, &ks, w, wn, &off) == B_BAD_VALUE && rdcn_ms_set(&ms, &ks, l, sn, w1080)
		== B_BAD_VALUE && sCalls == 0 && !ms.wide, "SET wide, unlisted: B_BAD_VALUE, no step");
	st = rdcn_ms_set(&ms, &ks, w, wn, w1080);
	snprintf(what, sizeof(what), "SET wide 1080p60: %d after %u steps, heads at 0x%llx and 0x%llx", st,
		sCalls, (unsigned long long)ms.head[0].surf.carve_offset,
		(unsigned long long)ms.head[1].surf.carve_offset);
	check(st == B_OK && sCalls == 10 && ms.wide && ms.head[1].live && ms.head[0].surf.carve_offset
		== RDCN_SLOT && ms.head[1].surf.carve_offset == RDCN_SLOT + 7680
		&& ms.head[0].mode.flags == nat.flags && ms.head[1].mode.flags == nat.flags, what);
	check(rdcn_ms_set(&ms, &ks, w, wn, &nat) == B_OK && !ms.wide && !ms.head[1].live
		&& ms.head[0].surf.carve_offset == 0, "SET 1080p60 from wide: the GOP surface, head 1 off");
	check(rdcn_modeset(&ms, 1, &nat, 0) == B_OK && ms.head[1].surf.carve_offset == RDCN_SLOT,
		"dev modeset 1 after wide: head 1 on the slot");
	/* P3.3c (19b and decision 20 lifted): head 0 off, on and relit with head 1 left lit */
	sCalls = 0;
	st = rdcn_ms_dpms(&ms, 0, DCN_DPMS_OFF, 0);
	snprintf(what, sizeof(what), "head 0 off, head 1 live: %d after %u steps, head 1 left lit",
		st, sCalls);
	check(st == B_OK && sCalls == 2 && ms.head[0].asleep && ms.head[1].live, what);
	sCalls = 0;
	st = rdcn_ms_dpms(&ms, 0, DCN_DPMS_ON, 0);
	snprintf(what, sizeof(what), "head 0 on, head 1 live: %d after %u steps, head 1 left lit",
		st, sCalls);
	check(st == B_OK && sCalls == 5 && !ms.head[0].asleep && ms.head[0].live && ms.head[1].live
		&& memcmp(&ms.head[0].mode, &nat, sizeof(nat)) == 0, what);
	sCalls = 0;
	st = rdcn_ms_hotplug(&ms, 0, false, false, false);
	if (st == B_OK)
		st = rdcn_ms_hotplug(&ms, 0, true, true, true);
	snprintf(what, sizeof(what), "head 0 sink gone and back, head 1 live: %d after %u steps, relit,"
		" head 1 left lit", st, sCalls);
	check(st == B_OK && sCalls == 5 && ms.head[0].live && !ms.head[0].gone && ms.head[1].live, what);
	const dcn_mode* s50 = NULL;
	for (uint32 i = 0; i < sn; i++)
		s50 = l[i].hdisplay == 1920 && rdcn_hz(&l[i]) == 50 ? &l[i] : s50;
	sCalls = 0;
	check(s50 != NULL && rdcn_ms_set(&ms, &ks, l, sn, s50) == B_OK && sCalls == 5 && ms.head[1].live,
		"SET head 0 1080p50, head 1 live: runs, head 1 left lit");
	/* head 1 through DPMS (dev): off, then on at its mode */
	check(rdcn_ms_dpms(&ms, 1, DCN_DPMS_OFF, 0) == B_OK && ms.head[1].asleep
		&& rdcn_ms_dpms(&ms, 1, DCN_DPMS_ON, 0) == B_OK && !ms.head[1].asleep && ms.head[1].live
		&& memcmp(&ms.head[1].mode, &nat, sizeof(nat)) == 0,
		"head 1 DPMS off and on: asleep, then lit at its mode");
}

/* Screen preferences' get_refresh_rate (to 0.1 Hz) and an absolute value, without libm */
static double
scr_rate(const display_mode* d)
{
	double v = 10.0 * d->timing.pixel_clock * 1000.0 / ((double)d->timing.h_total * d->timing.v_total);
	return (double)(long long)(v + 0.5) / 10.0;
}

static double
dabs(double v)
{
	return v < 0 ? -v : v;
}

/* P2b.9: the accelerant's list, the SET policy, the display_mode conversion, pixel-clock limits */
static void
accel_cases(const char* dir)
{
	static uint8 e[2048];
	static dcn_mode l[RDCN_LIST_MAX], all[RDCN_LIST_MAX];
	struct rdcn_sink k;
	struct rdcn_ms ms;
	char what[512];
	size_t len = load(dir, "samsung-c27f591", e, sizeof(e));
	uint32 n = rdcn_edid_list(e, len, RDCN_LIST_EDID, &k, all, RDCN_LIST_MAX), m;
	dcn_mode nat = k.pref;
	check(n == 17 && nat.clock_khz == 148500 && nat.htotal == 2200, "Samsung: 17 modes, DTD 1080p60");
	/* the 9a lock (real 3): the native geometry only -> 1080p60 (native, first) and 1080p50 */
	memcpy(l, all, sizeof(l));
	m = n;
	ms_samsung(&ms, &nat, 3);
	status_t st = rdcn_ms_list(&ms, 0, l, &m, RDCN_LIST_MAX);
	snprintf(what, sizeof(what), "list under the 9a lock: %u modes, [0] %ux%u@%u, [1] %ux%u@%u,"
		" DC validated %u", m, l[0].hdisplay, l[0].vdisplay, rdcn_hz(&l[0]), l[1].hdisplay,
		l[1].vdisplay, rdcn_hz(&l[1]), sCalls);
	check(st == B_OK && m == 2 && memcmp(&l[0], &nat, sizeof(nat)) == 0 && l[1].hdisplay == 1920
		&& l[1].vdisplay == 1080 && rdcn_hz(&l[1]) == 50 && sCalls == 1 && ms.busy == 0, what);
	/* the lock lifted (9b): all 17, native first, then the sorted rest */
	memcpy(l, all, sizeof(l));
	m = n;
	ms_samsung(&ms, &nat, 3 | RDCN_REAL_HEAD0_ANY);
	st = rdcn_ms_list(&ms, 0, l, &m, RDCN_LIST_MAX);
	check(st == B_OK && m == 17 && memcmp(&l[0], &nat, sizeof(nat)) == 0 && l[1].hdisplay == 640
		&& l[16].hdisplay == 1920 && rdcn_hz(&l[16]) == 50 && sCalls == 16,
		"list, lock lifted: 17, native first, 16 validated");
	/* P2b.9b D1: every listed geometry on the GOP surface (VRAM 0, pitch 7680, the mode's size) */
	uint32 gop = 0, ran = 0;
	for (uint32 i = 0; i < n; i++) {
		dcn_surface s;
		gop += rdcn_slot_pick(&ms, 0, &all[i], &s) && s.carve_offset == 0 && s.pitch_bytes == 7680
			&& s.width == all[i].hdisplay && s.height == all[i].vdisplay
			&& s.format == DCN_FMT_ARGB8888;
	}
	check(gop == n, "slot_pick head 0: all 17 listed modes on the GOP surface at their own size");
	/* P2b.9b, lock lifted: SET of each listed mode from native runs (validate only for native) on
	 * the GOP surface and the head ends on that listed entry */
	for (uint32 i = 0; i < n; i++) {
		bool nm = memcmp(&all[i], &nat, sizeof(nat)) == 0;
		ms_samsung(&ms, &nat, 3 | RDCN_REAL_HEAD0_ANY);
		ran += rdcn_ms_set(&ms, &k, all, n, &all[i]) == B_OK && sCalls == (nm ? 1u : 5u)
			&& memcmp(&ms.head[0].mode, &all[i], sizeof(nat)) == 0
			&& ms.head[0].surf.carve_offset == 0 && ms.head[0].surf.width == all[i].hdisplay
			&& !ms.head[0].stuck;
	}
	snprintf(what, sizeof(what), "SET, lock lifted: %u of %u listed modes run from native on the GOP"
		" surface", ran, n);
	check(ran == n, what);
	/*
	 * P2b.9b: the derived DMUB VBIOS forms for every listed clock in head 0's reprogram scope
	 * (link 0, PLL 0x14): the on forms and the recorded off forms allowed; 100 Hz or 10 kHz off,
	 * the other PLL, crtc 1, DIG1, UNIPHYB, the native 148.5 MHz forms (another clock) and the
	 * frontend scope refused
	 */
	for (uint32 i = 0; i < n; i++) {
		uint32 f = all[i].clock_khz, ok = 0, no = 0;
		const struct gm_scope sc = { 0, { 0, 1 }, f, 0, false, true };
		const struct gm_scope scf = { 0, { 0, 1 }, f, 0, true };
		const uint32 kOn[5][5] = {
			{ 16u << 24 | 2 << 8 | 128, f * 10, 0x00021e14, 0, 0 },
			{ 12u << 24 | 128, 0x04020f00, f / 10, 0, 0 },
			{ 60u << 24 | 1 << 8 | 128, 0x04020100, f / 10, 0xf6000001, 0 },
			{ 60u << 24 | 1 << 8 | 128, 0x00020000, 0, 0xf60c0001, 0 },
			{ 16u << 24 | 2 << 8 | 128, 0, 0x010f0014, 0xff, 0 },
		};
		const uint32 kNo[8][5] = {
			{ 16u << 24 | 2 << 8 | 128, f * 10 + 1, 0x00021e14, 0, 0 },
			{ 16u << 24 | 2 << 8 | 128, f * 10, 0x00021e15, 0, 0 },
			{ 16u << 24 | 2 << 8 | 128, f * 10, 0x00021e14, 1, 0 },
			{ 12u << 24 | 128, 0x04020f01, f / 10, 0, 0 },
			{ 12u << 24 | 128, 0x04020f00, f / 10 + 1, 0, 0 },
			{ 60u << 24 | 1 << 8 | 128, 0x04020101, f / 10, 0xf6000002, 0 },
			{ 16u << 24 | 2 << 8 | 128, 1485000, 0x00021e14, 0, 0 },
			{ 12u << 24 | 128, 0x04020f00, 14850, 0, 0 },
		};
		uint32 nNo = f == 148500 ? 6 : 8;	/* the 148.5 MHz forms are this clock's own */
		for (int j = 0; j < 5; j++)
			ok += gm_dmub_ok(&sc, kOn[j]) && !gm_dmub_ok(&scf, kOn[j]);
		for (uint32 j = 0; j < nNo; j++)
			no += !gm_dmub_ok(&sc, kNo[j]);
		snprintf(what, sizeof(what), "DMUB %ux%u@%u %u kHz in the reprogram scope: on/off forms"
			" allowed %u of 5 (frontend refused), mutations refused %u of %u", all[i].hdisplay,
			all[i].vdisplay, rdcn_hz(&all[i]), f, ok, no, nNo);
		check(ok == 5 && no == nNo, what);
	}
	/* head 0 stuck: native only; machine busy: B_BUSY, list untouched */
	memcpy(l, all, sizeof(l));
	m = n;
	ms.head[0].stuck = true;
	check(rdcn_ms_list(&ms, 0, l, &m, RDCN_LIST_MAX) == B_OK && m == 1, "list, head 0 stuck: native only");
	ms.busy = 1;
	m = n;
	check(rdcn_ms_list(&ms, 0, l, &m, RDCN_LIST_MAX) == B_BUSY && m == n, "list, machine busy: B_BUSY");
	/* native missing from a full list: inserted at 0, the last entry dropped */
	for (uint32 i = 0; i < RDCN_LIST_MAX; i++)
		l[i] = all[0];
	m = RDCN_LIST_MAX;
	ms_samsung(&ms, &nat, 3 | RDCN_REAL_HEAD0_ANY);
	check(rdcn_ms_list(&ms, 0, l, &m, RDCN_LIST_MAX) == B_OK && m == RDCN_LIST_MAX
		&& memcmp(&l[0], &nat, sizeof(nat)) == 0 && l[1].hdisplay == 640,
		"list without native (full): native inserted first");
	/* the default policy (no modes line, P2b.10) is edid: all 17 */
	m = rdcn_edid_list(e, len, RDCN_LIST_DEFAULT, &k, l, RDCN_LIST_MAX);
	check((int)RDCN_LIST_DEFAULT == (int)RDCN_LIST_EDID && m == 17,
		"modes default: edid, 17 Samsung modes");
	/* modes native: one mode */
	m = rdcn_edid_list(e, len, RDCN_LIST_NATIVE, &k, l, RDCN_LIST_MAX);
	ms_samsung(&ms, &nat, 3);
	check(rdcn_ms_list(&ms, 0, l, &m, RDCN_LIST_MAX) == B_OK && m == 1
		&& memcmp(&l[0], &nat, sizeof(nat)) == 0, "list, modes native: 1");
	/* SET (9a LIST-MATCH) against the 9a list (1080p60 native, 1080p50); 1080p30 (VIC 34) is
	 * unlisted -> B_BAD_VALUE, no step, not stuck; without a list (n 0) the range still refuses
	 * it (under vmin); 1080p50 runs, a second SET of it is a no-op (validate only) */
	static dcn_mode l9[RDCN_LIST_MAX];
	uint32 n9 = n;
	memcpy(l9, all, sizeof(l9));
	ms_samsung(&ms, &nat, 3);
	rdcn_ms_list(&ms, 0, l9, &n9, RDCN_LIST_MAX);
	const dcn_mode* p30 = rdcn_vic(34);
	ms_samsung(&ms, &nat, 3);
	check(n9 == 2 && p30 != NULL && rdcn_hz(p30) == 30
		&& rdcn_ms_set(&ms, &k, l9, n9, p30) == B_BAD_VALUE && sCalls == 0 && !ms.head[0].stuck,
		"SET 1080p30: unlisted, B_BAD_VALUE, no step");
	ms.real |= RDCN_REAL_HEAD0_ANY;
	check(rdcn_ms_set(&ms, &k, all, n, p30) == B_BAD_VALUE
		&& rdcn_ms_set(&ms, &k, NULL, 0, p30) == B_BAD_VALUE && sCalls == 0,
		"SET 1080p30, lock lifted: unlisted in all 17, and outside the range without a list");
	ms.real = 3;
	const dcn_mode* p50 = &l9[1];
	st = rdcn_ms_set(&ms, &k, l9, n9, p50);
	uint32 c1 = sCalls;
	status_t st2 = rdcn_ms_set(&ms, &k, l9, n9, p50);
	snprintf(what, sizeof(what), "SET 1080p50: %d after %u steps; again: %d after %u (validate only)",
		st, c1, st2, sCalls - c1);
	check(rdcn_hz(p50) == 50 && st == B_OK && c1 == 5 && st2 == B_OK && sCalls - c1 == 1
		&& memcmp(&ms.head[0].mode, p50, sizeof(*p50)) == 0, what);
	/* listed 60 back from 50: runs, the head on the listed entry */
	c1 = sCalls;
	check(rdcn_ms_set(&ms, &k, l9, n9, &nat) == B_OK && sCalls - c1 == 5
		&& memcmp(&ms.head[0].mode, &nat, sizeof(nat)) == 0, "SET listed 1080p60 after 50: runs");
	/* a clock 0.5 % off the listed 1080p50 matches; the listed entry runs, not the request;
	 * 0.7 % off is unlisted */
	dcn_mode off = *p50;
	off.clock_khz = 148500 + 742;
	ms_samsung(&ms, &nat, 3);
	st = rdcn_ms_set(&ms, &k, l9, n9, &off);
	check(st == B_OK && sCalls == 5 && memcmp(&ms.head[0].mode, p50, sizeof(*p50)) == 0,
		"SET 1080p50 at 149242 kHz (+0.5 %): runs the listed 148500 kHz entry");
	off.clock_khz = 148500 + 1040;
	ms_samsung(&ms, &nat, 3);
	check(rdcn_ms_set(&ms, &k, l9, n9, &off) == B_BAD_VALUE && sCalls == 0,
		"SET 1080p50 at +0.7 %: unlisted, B_BAD_VALUE, no step");
	/* A1's Screen GTF modes (55 and 57 Hz): in the range (they ran on 0.1.0-13), unlisted now ->
	 * B_BAD_VALUE, no step, head 0 not stuck and still on its mode */
	static const dcn_mode kGtf[2] = {
		{ 156991, 1920, 2040, 2248, 2560, 1080, 1081, 1084, 1115, DCN_MODE_PVSYNC },
		{ 163864, 1920, 2040, 2248, 2576, 1080, 1081, 1084, 1116, DCN_MODE_PVSYNC },
	};
	for (int i = 0; i < 2; i++) {
		ms_samsung(&ms, &nat, 3);
		st = rdcn_ms_set(&ms, &k, l9, n9, &kGtf[i]);
		snprintf(what, sizeof(what), "SET GTF %ux%u@%u.%03u %u kHz total %ux%u: in range %d, %d"
			" after %u steps, stuck %d", kGtf[i].hdisplay, kGtf[i].vdisplay, rdcn_mhz(&kGtf[i]) / 1000,
			rdcn_mhz(&kGtf[i]) % 1000, kGtf[i].clock_khz, kGtf[i].htotal, kGtf[i].vtotal,
			rdcn_mode_fits(&k, &kGtf[i]), st, sCalls, ms.head[0].stuck);
		check(rdcn_mode_fits(&k, &kGtf[i]) && st == B_BAD_VALUE && sCalls == 0 && !ms.head[0].stuck
			&& memcmp(&ms.head[0].mode, &nat, sizeof(nat)) == 0, what);
	}
	/*
	 * P2b.9b fix A, the accelerant's pick (rdcn_list_pick): an exact entry picks itself; a GTF
	 * timing (other totals) of a listed size within 1 Hz of that size's nearest listed refresh
	 * picks the entry; else NULL. B3: 640x480 and 720x480 at Screen's carried-over 60.3 Hz
	 */
	uint32 self = 0;
	for (uint32 i = 0; i < n; i++)
		self += rdcn_list_pick(all, n, &all[i]) == &all[i];
	check(self == n, "pick: every listed entry picks itself");
	static const struct { uint32 w, h, mhz, want_khz; const char* what; } kPick[] = {
		{ 640, 480, 60300, 25175, "640x480 GTF at 60.3 Hz -> listed 59.94" },
		{ 720, 480, 60300, 27000, "720x480 GTF at 60.3 Hz -> listed 59.94" },
		{ 720, 576, 50400, 27000, "720x576 GTF at 50.4 Hz -> listed 50" },
		{ 720, 576, 60000, 0, "720x576 GTF at 60 Hz: refused" },
		{ 1920, 1080, 55000, 0, "1920x1080 GTF at 55 Hz: refused (9a)" },
		{ 1920, 1080, 57000, 0, "1920x1080 GTF at 57 Hz: refused (9a)" },
		{ 1920, 1080, 59100, 148500, "1920x1080 GTF at 59.1 Hz -> listed 60" },
		{ 1920, 1080, 58900, 0, "1920x1080 GTF at 58.9 Hz: refused (1.1 Hz off)" },
		{ 1024, 600, 60000, 0, "1024x600 (unlisted size): refused" },
	};
	for (size_t i = 0; i < sizeof(kPick) / sizeof(kPick[0]); i++) {
		/* a GTF-shaped request: totals and sync no entry has, clock for the refresh */
		dcn_mode g = { 0, (uint16)kPick[i].w, (uint16)(kPick[i].w + 16), (uint16)(kPick[i].w + 80),
			(uint16)(kPick[i].w * 5 / 4 + 8), (uint16)kPick[i].h, (uint16)(kPick[i].h + 1),
			(uint16)(kPick[i].h + 4), (uint16)(kPick[i].h * 21 / 20 + 3), DCN_MODE_PVSYNC };
		g.clock_khz = (uint32)((uint64)g.htotal * g.vtotal * kPick[i].mhz / 1000000);
		const dcn_mode* e = rdcn_list_pick(all, n, &g);
		snprintf(what, sizeof(what), "pick %s: %u kHz total %ux%u -> %s %u kHz", kPick[i].what,
			g.clock_khz, g.htotal, g.vtotal, e != NULL ? "entry" : "NULL", e != NULL ? e->clock_khz : 0);
		check(kPick[i].want_khz == 0 ? e == NULL : e != NULL && e->clock_khz == kPick[i].want_khz
			&& e->hdisplay == kPick[i].w && e->vdisplay == kPick[i].h && rdcn_list_match(all, n, e) == e,
			what);
	}
	/* the kernel stays strict: the same 640x480 GTF request is unlisted to rdcn_ms_set */
	{
		dcn_mode g = all[0].hdisplay == 640 ? all[0] : all[1];
		g.htotal += 16;
		g.clock_khz = (uint32)((uint64)g.htotal * g.vtotal * 60300 / 1000000);
		ms_samsung(&ms, &nat, 3 | RDCN_REAL_HEAD0_ANY);
		check(g.hdisplay == 640 && rdcn_ms_set(&ms, &k, all, n, &g) == B_BAD_VALUE && sCalls == 0,
			"kernel SET of a 640x480 GTF timing: B_BAD_VALUE (list-match strict)");
	}
	/*
	 * Screen preferences' request flow (ScreenMode::_GetDisplayMode): the entry of the size within
	 * 0.6 % of the selected refresh R with its clock recomputed for R, else a GTF timing of the
	 * size at R. For every listed mode at its own rounded refresh, and B3's carried-over rates
	 * 60.0 / 60.3 / 59.9: the accelerant's pick is a listed entry of that size, whose refresh is
	 * within 1 Hz of R; 720x576 (50 Hz only) is refused at 60.x by design
	 */
	uint32 flows = 0, setn = 0, want = 0;
	static const float kR[] = { 0, 60.0f, 60.3f, 59.9f };
	for (uint32 i = 0; i < n; i++)
		for (int r = 0; r < 4; r++) {
			display_mode d0 = rdcn_display_mode(&all[i]);
			float rr = (float)scr_rate(&d0);
			float R = r == 0 ? rr : kR[r];
			display_mode q;
			bool listed = false;
			for (uint32 j = 0; j < n && !listed; j++) {
				display_mode x = rdcn_display_mode(&all[j]);
				float xr = (float)scr_rate(&x);
				if (x.virtual_width != all[i].hdisplay || x.virtual_height != all[i].vdisplay
					|| dabs(xr - R) >= 0.006f * R)
					continue;
				q = x;
				q.timing.pixel_clock = (uint32)((q.timing.h_total * q.timing.v_total * R) / 1000.0
					+ 0.5);
				listed = true;
			}
			if (!listed) {	/* GTF-shaped: totals no entry has */
				q = d0;
				q.timing.h_total += 16;
				q.timing.pixel_clock = (uint32)(q.timing.h_total * q.timing.v_total * R / 1000.0);
			}
			dcn_mode m;
			const dcn_mode* e = rdcn_from_display(&q, &m) ? rdcn_list_pick(all, n, &m) : NULL;
			bool near = false;	/* some entry of the size within 1 Hz of R */
			for (uint32 j = 0; j < n; j++)
				near |= all[j].hdisplay == all[i].hdisplay && all[j].vdisplay == all[i].vdisplay
					&& dabs(rdcn_mhz(&all[j]) / 1000.0 - R) <= 1.0;
			flows++;
			want += near;
			setn += e != NULL;
			if ((e != NULL) != near || (e != NULL && (e->hdisplay != all[i].hdisplay
				|| e->vdisplay != all[i].vdisplay || dabs(rdcn_mhz(e) / 1000.0 - R) > 1.0)))
				printf("     flow %ux%u@%.1f R %.1f: %s\n", all[i].hdisplay, all[i].vdisplay, rr, R,
					e != NULL ? "picked off-size or off-rate" : "refused");
			else
				continue;
			flows += 1000;	/* mark the failure */
		}
	snprintf(what, sizeof(what), "Screen flow: %u of %u requests SET (%u expected: an entry of the"
		" size within 1 Hz of R), every own-refresh request of the 17 among them", setn, flows % 1000,
		want);
	check(flows < 1000 && setn == want, what);
	{	/* each listed mode at its own rounded refresh (Screen's menu or 'Other...') is SET */
		uint32 own = 0;
		for (uint32 i = 0; i < n; i++) {
			display_mode q = rdcn_display_mode(&all[i]);
			float R = (float)scr_rate(&q);
			q.timing.pixel_clock = (uint32)((q.timing.h_total * q.timing.v_total * R) / 1000.0 + 0.5);
			dcn_mode m;
			const dcn_mode* e = rdcn_from_display(&q, &m) ? rdcn_list_pick(all, n, &m) : NULL;
			own += e == &all[i];
		}
		snprintf(what, sizeof(what), "Screen flow: %u of %u listed modes at their own refresh SET as"
			" that entry", own, n);
		check(own == n, what);
	}
	ms_samsung(&ms, &nat, 3);
	check(rdcn_hz(&all[9]) == 60 && all[9].hdisplay == 1280
		&& rdcn_ms_set(&ms, &k, all, n, &all[9]) == B_NOT_ALLOWED && !ms.head[0].stuck,
		"SET 1280x720@60 (listed in all 17) under the 9a lock: B_NOT_ALLOWED, not stuck");
	/* 9a pixel-clock limits from the list: 50..60 Hz at every totals Screen sends (2200x1125 60,
	 * 2640x1125 50, 2560x1115 GTF 55), lo < hi; one listed rate widened; unlisted size refused */
	static const uint32 kTot[3][2] = { { 2200, 1125 }, { 2640, 1125 }, { 2560, 1115 } };
	for (int i = 0; i < 3; i++) {
		uint32 lo9 = 0, hi9 = 0;
		uint64 f = (uint64)kTot[i][0] * kTot[i][1];
		bool ok = rdcn_list_limits(l9, n9, 1920, 1080, kTot[i][0], kTot[i][1], &lo9, &hi9);
		snprintf(what, sizeof(what), "list limits 1920x1080 at %ux%u: %u-%u kHz = %u-%u mHz, cover 50-60"
			" Hz", kTot[i][0], kTot[i][1], lo9, hi9, (uint32)(lo9 * 1000000ull / f),
			(uint32)(hi9 * 1000000ull / f));
		check(ok && lo9 < hi9 && lo9 * 1000000ull <= 50000 * f && hi9 * 1000000ull >= 60000 * f
			&& lo9 * 1000000ull > 49000 * f && hi9 * 1000000ull < 61000 * f, what);
	}
	uint32 lo1, hi1;
	check(rdcn_list_limits(&nat, 1, 1920, 1080, 2640, 1125, &lo1, &hi1) && lo1 < hi1
		&& lo1 * 1000000ull <= 60000ull * 2970000 && hi1 * 1000000ull >= 60000ull * 2970000
		&& !rdcn_list_limits(l9, n9, 1280, 720, 1650, 750, &lo1, &hi1)
		&& !rdcn_list_limits(l9, n9, 1920, 1080, 0, 1125, &lo1, &hi1),
		"list limits: one rate widened (lo < hi), unlisted size and zero totals refused");
	/* display_mode round trip for every listed mode; refusals */
	bool rt = true;
	for (uint32 i = 0; i < n; i++) {
		display_mode d = rdcn_display_mode(&all[i]);
		dcn_mode b;
		rt = rt && rdcn_from_display(&d, &b) && memcmp(&b, &all[i], sizeof(b)) == 0
			&& d.space == B_RGB32 && d.virtual_width == all[i].hdisplay && d.flags == 0;
	}
	display_mode d = rdcn_display_mode(&nat), v = d, sp = d, pn = d;
	dcn_mode b;
	v.virtual_width = 3000;
	sp.space = 0x0005;	/* B_RGB16 */
	pn.h_display_start = 8;
	check(rt && d.timing.flags == (B_POSITIVE_HSYNC | B_POSITIVE_VSYNC) && !rdcn_from_display(&v, &b)
		&& !rdcn_from_display(&sp, &b) && !rdcn_from_display(&pn, &b),
		"display_mode round trip (17 modes, polarity); virtual desktop, 16 bit, panning refused");
	/* pixel-clock limits for the 1080p60 porches: the clocks the range admits, both ends fit */
	uint32 lo, hi;
	bool lim = rdcn_clock_limits(&k, 2200, 1125, &lo, &hi);
	dcn_mode a = nat, z = nat;
	a.clock_khz = lo;
	z.clock_khz = hi;
	snprintf(what, sizeof(what), "pixel-clock limits 2200x1125 (range %u-%u Hz %u-%u kHz max %u kHz,"
		" TMDS %u): %u-%u kHz = %u.%03u-%u.%03u Hz, both ends fit", k.vmin, k.vmax, k.hmin, k.hmax,
		k.max_khz, k.tmds_khz, lo, hi, rdcn_mhz(&a) / 1000, rdcn_mhz(&a) % 1000, rdcn_mhz(&z) / 1000,
		rdcn_mhz(&z) % 1000);
	check(lim && lo == (k.vmin * 2475000u + 999) / 1000 && hi <= 165000 && rdcn_mode_fits(&k, &a)
		&& rdcn_mode_fits(&k, &z) && lo > p30->clock_khz && lo <= 148500 && hi >= 148500, what);
	struct rdcn_sink none;
	memset(&none, 0, sizeof(none));
	check(rdcn_clock_limits(&none, 2200, 1125, &lo, &hi) && lo == 25000 && hi == 165000
		&& !rdcn_clock_limits(&none, 0, 1125, &lo, &hi), "pixel-clock limits without a range: 25-165 MHz");
	/* F5: Screen preferences' clock for 1080p50 (h_total x v_total x Hz / 1000 + 0.5) fits */
	a = *p50;
	a.clock_khz = (uint32)((uint64)a.htotal * a.vtotal * 50 / 1000.0 + 0.5);
	check(a.clock_khz == 148500 && rdcn_mode_fits(&k, &a), "Screen preferences' 1080p50 clock fits");
}

/* P2b.9b fix B: the bring-up's choice for the GOP surface it finds (rdcn_gop_plan) */
static void
gop_cases(void)
{
	static const dcn_mode nat = { 148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 3 };
	static const struct { dcn_surface g; uint32 w, h, bpr; int want; const char* what; } k[] = {
		{ { 0, 7680, 1920, 1080, DCN_FMT_ARGB8888 }, 1920, 1080, 7680, RDCN_GOP_ADOPT,
			"native GOP (1920x1080 pitch 7680): plain adopt" },
		{ { 0, 3328, 1920, 1080, DCN_FMT_ARGB8888 }, 800, 600, 3328, RDCN_GOP_REBUILD,
			"800x600 GOP pitch 3328 on 1080p (B3 reboot): rebuild" },
		{ { 0, 2560, 1920, 1080, DCN_FMT_ARGB8888 }, 640, 480, 2560, RDCN_GOP_REBUILD,
			"640x480 GOP pitch 2560 on 1080p: rebuild" },
		{ { 0, 3328, 1920, 1080, 0 }, 800, 600, 3328, RDCN_GOP_FAIL, "800x600 GOP, not 32 bit: fail" },
		{ { 1 << 20, 3328, 1920, 1080, DCN_FMT_ARGB8888 }, 800, 600, 3328, RDCN_GOP_FAIL,
			"800x600 GOP at offset 1 MiB: fail" },
		{ { 0, 3328, 1920, 1080, DCN_FMT_ARGB8888 }, 800, 600, 3200, RDCN_GOP_FAIL,
			"boot info pitch differs from HUBP0: fail" },
		{ { 0, 3328, 1920, 1080, DCN_FMT_ARGB8888 }, 2560, 600, 3328, RDCN_GOP_FAIL,
			"buffer wider than the timing: fail" },
		{ { 0, 3328, 1920, 1080, DCN_FMT_ARGB8888 }, 800, 1200, 3328, RDCN_GOP_FAIL,
			"buffer taller than the timing: fail" },
		{ { 0, 3328, 1920, 1080, DCN_FMT_ARGB8888 }, 0, 0, 0, RDCN_GOP_FAIL,
			"no boot frame buffer info: fail" },
		{ { 0, 3328, 1920, 1080, DCN_FMT_ARGB8888 }, 1000, 600, 3328, RDCN_GOP_FAIL,
			"pitch below the buffer width: fail" },
	};
	for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
		dcn_surface o;
		int r = rdcn_gop_plan(&nat, &k[i].g, k[i].w, k[i].h, k[i].bpr, &o);
		bool surf = r == RDCN_GOP_REBUILD ? o.carve_offset == 0 && o.pitch_bytes == 7680
			&& o.width == 1920 && o.height == 1080 && o.format == DCN_FMT_ARGB8888
			: memcmp(&o, &k[i].g, sizeof(o)) == 0;
		char what[256];
		snprintf(what, sizeof(what), "gop plan %s (got %d, surface %ux%u pitch %u)", k[i].what, r,
			o.width, o.height, o.pitch_bytes);
		check(r == k[i].want && surf, what);
	}
}

/*
 * P2c.0a (docs/AMDGPU-P2C-PLAN.md 2.1, 2.3, 2.5): the cursor surface layout, the shape checks,
 * the converter, the A/B choice and GATE_CURSOR on the write sequences DC's cursor code makes
 * (by the code read: the dry plans of P2c.1 replace them), with the mutations of 2.3
 */
static uint32
gc_run(struct gc_call* c, const uint32 (*w)[2], uint32 n)
{
	uint32 refused = 0;
	gc_begin(c);
	for (uint32 i = 0; i < n; i++)
		refused += gc_reg_class(c, w[i][0] / 4, w[i][1]) == GC_REFUSED;
	return refused;
}

/* one write after a clean attribute call (the address programmed) */
static int
gc_one(const struct gc_call* base, uint32 b, uint32 v)
{
	struct gc_call c = *base;
	gc_begin(&c);
	return gc_reg_class(&c, b / 4, v);
}

/* the P2b dry plans: every write to HUBP0's cursor block or CNVC_CUR0 keeps the value (so the
 * optional same-value hardening of decision 3 would replay at 0 refused); -1: no fixture */
static int
fixture_cursor_changes(const char* dir, const char* name)
{
	char path[512], line[256];
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	FILE* f = fopen(path, "r");
	int n = 0;
	if (f == NULL)
		return -1;
	while (fgets(line, sizeof(line), f) != NULL) {
		unsigned seq, b, v, o;
		if (sscanf(line, "%u g6 R 0x%x new 0x%x old 0x%x", &seq, &b, &v, &o) == 4 && v != o
			&& ((b >= 0x0ece0 && b <= 0x0ed20) || (b >= 0x106c4 && b <= 0x106d0)))
			n++;
	}
	fclose(f);
	return n;
}

static void
cursor_cases(const char* dir)
{
	static uint32 in[RDCN_CURSOR_MAX * RDCN_CURSOR_MAX], out[RDCN_CURSOR_MAX * RDCN_CURSOR_MAX];
	char what[160];
	/* 2.1 layout */
	check(RDCN_CURSOR_BUF(0) == RDCN_SLOT_RESERVE && RDCN_CURSOR_BUF(1) == RDCN_SLOT_RESERVE + (256 << 10)
		&& RDCN_CURSOR_BUF_BYTES == 256 * 256 * 4 && RDCN_CURSOR_MAP_BYTES == 512 << 10
		&& RDCN_CURSOR_BUF(0) % 4096 == 0 && RDCN_CURSOR_BUF(1) % 4096 == 0
		&& RDCN_CURSOR_BUF(1) + RDCN_CURSOR_BUF_BYTES <= (64ull << 20),
		"cursor: A at 56 MiB, B at 56.25 MiB, 256 KiB each (256x256x4), 4 KiB aligned, in the reserve");
	/* the A/B choice: the first shape A, then each new one the buffer not scanned */
	int buf = -1, seq[4];
	for (int i = 0; i < 4; i++)
		seq[i] = buf = rdcn_cursor_idle(buf);
	check(seq[0] == 0 && seq[1] == 1 && seq[2] == 0 && seq[3] == 1,
		"cursor: A/B buffer choice A B A B (the idle one each time)");
	/* pitch and the shape checks (size <= 128, pitch 64/128/256, hotspot) */
	check(rdcn_cursor_pitch(0) == 0 && rdcn_cursor_pitch(1) == 64 && rdcn_cursor_pitch(64) == 64
		&& rdcn_cursor_pitch(65) == 128 && rdcn_cursor_pitch(128) == 128
		&& rdcn_cursor_pitch(129) == 256 && rdcn_cursor_pitch(256) == 256
		&& rdcn_cursor_pitch(257) == 0, "cursor: pitch 64/128/256 by width, 0 above 256");
	check(rdcn_cursor_ok(16, 16, 64, 0, 0) && rdcn_cursor_ok(128, 128, 128, 127, 127)
		&& rdcn_cursor_ok(1, 128, 64, 0, 127) && rdcn_cursor_ok(65, 1, 128, 64, 0),
		"cursor: shapes 16x16 hot 0,0, 128x128 hot 127,127, 1x128, 65x1 accepted");
	check(!rdcn_cursor_ok(129, 16, 256, 0, 0) && !rdcn_cursor_ok(16, 129, 64, 0, 0)
		&& !rdcn_cursor_ok(0, 16, 0, 0, 0) && !rdcn_cursor_ok(16, 0, 64, 0, 0)
		&& !rdcn_cursor_ok(256, 256, 256, 0, 0) && !rdcn_cursor_ok(64, 64, 96, 0, 0)
		&& !rdcn_cursor_ok(64, 64, 128, 0, 0) && !rdcn_cursor_ok(65, 16, 64, 0, 0)
		&& !rdcn_cursor_ok(16, 16, 64, 16, 0) && !rdcn_cursor_ok(16, 16, 64, 0, 16)
		&& !rdcn_cursor_ok(128, 128, 128, 128, 0),
		"cursor: refused: 129 wide or high, 0, 256x256 (decision 4), pitch 96 or not the width's,"
		" hotspot outside the shape");
	/* straight to premultiplied: rounding at alpha 0, 1, 127, 254, 255 */
	check(rdcn_premul(0x00ffffff) == 0 && rdcn_premul(0x01ff807f) == 0x01010100
		&& rdcn_premul(0x7fff8001) == 0x7f7f4000 && rdcn_premul(0xfeff8001) == 0xfefe7f01
		&& rdcn_premul(0xff123456) == 0xff123456,
		"cursor: premultiplied rounding at alpha 0, 1, 127, 254, 255");
	/* B_RGB32 forced opaque, B_RGBA32 premultiplied, rows padded to the pitch with 0 */
	for (uint32 i = 0; i < 16 * 16; i++)
		in[i] = 0x00102030 + i;
	memset(out, 0xee, sizeof(out));
	bool pad = rdcn_cursor_convert(RDCN_SPACE_RGB32, in, 64, 16, 16, 0, 0, out, true) == B_OK;
	for (uint32 y = 0; pad && y < 16; y++)
		for (uint32 x = 0; x < 64; x++)
			pad = pad && out[y * 64 + x] == (x < 16 ? (0xff102030 + y * 16 + x) : 0);
	check(pad && out[16 * 64] == 0xeeeeeeee, "cursor: B_RGB32 16x16 opaque, rows padded to pitch 64,"
		" nothing past pitch x height");
	in[0] = 0x80ff0000;	/* half-transparent red, a wider source row (bpr 80) */
	check(rdcn_cursor_convert(RDCN_SPACE_RGBA32, in, 80, 16, 2, 0, 0, out, true) == B_OK
		&& out[0] == 0x80800000 && out[64] == rdcn_premul(in[20]),
		"cursor: B_RGBA32 premultiplied, rows read at bytes-per-row 80");
	/* P2c.5: app_server's cursors are premultiplied already: copied as is, RGB32 still opaque */
	check(rdcn_cursor_convert(RDCN_SPACE_RGBA32, in, 80, 16, 2, 0, 0, out, false) == B_OK
		&& out[0] == 0x80ff0000 && out[64] == in[20] && out[16] == 0
		&& rdcn_cursor_convert(RDCN_SPACE_RGB32, in, 80, 16, 2, 0, 0, out, false) == B_OK
		&& out[0] == 0xffff0000,
		"cursor: B_RGBA32 not premultiplied again for app_server (premul false), RGB32 opaque");
	check(rdcn_cursor_convert(0x0005, in, 64, 16, 16, 0, 0, out, true) == B_BAD_VALUE
		&& rdcn_cursor_convert(0x0004, in, 64, 16, 16, 0, 0, out, true) == B_BAD_VALUE
		&& rdcn_cursor_convert(RDCN_SPACE_RGBA32, NULL, 64, 16, 16, 0, 0, out, true) == B_BAD_VALUE
		&& rdcn_cursor_convert(RDCN_SPACE_RGBA32, in, 60, 16, 16, 0, 0, out, true) == B_BAD_VALUE
		&& rdcn_cursor_convert(RDCN_SPACE_RGBA32, in, 1024, 256, 16, 0, 0, out, true) == B_BAD_VALUE
		&& rdcn_cursor_convert(RDCN_SPACE_RGBA32, in, 64, 16, 16, 16, 0, out, true) == B_BAD_VALUE,
		"cursor: converter refuses other spaces (RGB16, CMAP8), no bits, a short row, 256 wide,"
		" a hotspot outside");
	/* the fixtures: the test arrows with hotspots at the tip, near it, the centre and the corner */
	static const uint32 kShape[][3] = { { 16, 0, 0 }, { 32, 1, 1 }, { 64, 31, 31 }, { 128, 127, 127 } };
	for (uint32 k = 0; k < 4; k++) {
		uint32 n = kShape[k][0], p = rdcn_cursor_pitch(n);
		rdcn_cursor_arrow(n, in);
		bool ok = rdcn_cursor_convert(RDCN_SPACE_RGBA32, in, n * 4, n, n, kShape[k][1], kShape[k][2],
			out, true) == B_OK && out[0] == 0xff000000 && out[(n - 1) * p + 1] == 0xff000000
			&& out[(n / 2 + 1) * p + 1] == 0xffffffff && out[1] == 0 && (p == n || out[n] == 0);
		/* the alpha edge: right of the arrow, bottom half, straight red ramp x * 255 / (n - 1) */
		uint32 x = 3 * n / 4, y = n / 2, a = x * 255 / (n - 1);
		ok = ok && out[y * p + n - 1] == 0xffff0000 && out[y * p + x] == rdcn_premul(a << 24 | 0xff0000)
			&& (out[y * p + x] >> 16 & 0xff) == (255 * a + 127) / 255;
		snprintf(what, sizeof(what), "cursor: fixture arrow %ux%u hot %u,%u: edge, fill, alpha ramp,"
			" padding", n, n, kShape[k][1], kShape[k][2]);
		check(ok, what);
	}

	/* P2c.3 test shapes: the size arrows in their own colours, the alpha square, the cross, A/B */
	static const uint32 kSizeCol[4] = { 0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffff00 };
	uint32 w = 0;
	for (uint32 k = 0, n = 16; k < 4; k++, n *= 2) {
		rdcn_cursor_test(RDCN_TEST_SIZE, n, in, &w);
		bool ok = w == n && in[0] == 0xff000000 && in[(n / 2 + 1) * n + 1] == kSizeCol[k]
			&& in[(n - 1) * n + 1] == 0xff000000 && in[1] == 0 && in[(n / 2) * n + n - 1] == 0xffff0000
			&& rdcn_cursor_convert(RDCN_SPACE_RGBA32, in, n * 4, n, n, 0, 0, out, true) == B_OK;
		for (uint32 i = 0; ok && i < n * n; i++)
			ok = in[i] != 0xffffffff;	/* no white fill left: the colour names the size */
		snprintf(what, sizeof(what), "cursor: test shape size %u: the arrow filled 0x%08x, edge black,"
			" ramp kept", n, kSizeCol[k]);
		check(ok, what);
	}
	rdcn_cursor_test(RDCN_TEST_ALPHA, 0, in, &w);
	check(w == 64 && in[0] == 0x00ffffff && in[63] == 0x00ffffff && in[64 * 64 - 1] == 0x00ffffff
		&& in[64 + 1] == 0x11ffffff && in[64 * 7 + 30] == 0x77ffffff && in[64 * 15 + 30] == 0xffffffff
		&& in[64 * 32 + 32] == 0xffffffff && in[64 * 32 + 62] == 0x11ffffff
		&& rdcn_cursor_convert(RDCN_SPACE_RGBA32, in, 256, 64, 64, 0, 0, out, true) == B_OK && out[0] == 0
		&& out[65] == 0x11111111 && out[64 * 32 + 32] == 0xffffffff,
		"cursor: test shape alpha: 64x64 white, alpha 0 at the edge, +17 per pixel, opaque from 15 in;"
		" premultiplied 0 at the edge");
	rdcn_cursor_test(RDCN_TEST_CROSS, 0, in, &w);
	uint32 set = 0;
	for (uint32 i = 0; i < 33 * 33; i++)
		set += in[i] != 0;
	check(w == 33 && in[16 * 33 + 16] == 0xff000000 && in[16] == 0xffff00ff && in[16 * 33] == 0xffff00ff
		&& in[16 * 33 + 32] == 0xffff00ff && in[32 * 33 + 16] == 0xffff00ff && in[15 * 33 + 16] == 0
		&& in[16 * 33 + 17] == 0 && in[17 * 33 + 17] == 0 && in[0] == 0 && set == 4 * 15 + 1
		&& rdcn_cursor_convert(RDCN_SPACE_RGBA32, in, 33 * 4, 33, 33, 16, 16, out, true) == B_OK
		&& out[16 * 64 + 16] == 0xff000000 && out[16 * 64 + 33] == 0,
		"cursor: test shape cross: 33x33, the black hotspot pixel at 16,16 alone in a 1-px gap, four"
		" 15-px magenta arms, pitch 64 with hotspot 16,16");
	rdcn_cursor_test(RDCN_TEST_A, 0, in, &w);
	rdcn_cursor_test(RDCN_TEST_B, 0, out, &w);
	check(w == 64 && in[0] == 0xff000000 && out[0] == 0xff000000 && in[63 * 64 + 63] == 0xff000000
		&& in[32 * 64 + 32] == 0xffff0000 && out[32 * 64 + 32] == 0xff00ff00 && in[64 + 1] == 0xffff0000
		&& out[62 * 64 + 62] == 0xff00ff00,
		"cursor: test shapes A and B: 64x64 opaque red and green, black edge");
	/* DC's off-plane rule (hubp2_cursor_set_position) at 1920x1080 */
	check(rdcn_cursor_visible(1919, 1079, 0, 0, 64, 64, 1920, 1080)
		&& rdcn_cursor_visible(0, 0, 63, 63, 64, 64, 1920, 1080)
		&& rdcn_cursor_visible(-63, 540, 0, 0, 64, 64, 1920, 1080)
		&& rdcn_cursor_visible(960, -63, 0, 0, 64, 64, 1920, 1080)
		&& rdcn_cursor_visible(1950, 540, 32, 0, 64, 64, 1920, 1080)
		&& !rdcn_cursor_visible(1920, 540, 0, 0, 64, 64, 1920, 1080)
		&& !rdcn_cursor_visible(960, 1080, 0, 0, 64, 64, 1920, 1080)
		&& !rdcn_cursor_visible(-64, 540, 0, 0, 64, 64, 1920, 1080)
		&& !rdcn_cursor_visible(960, -64, 0, 0, 64, 64, 1920, 1080)
		&& !rdcn_cursor_visible(-1, 540, 63, 0, 64, 64, 1920, 1080)
		&& !rdcn_cursor_visible(1983, 540, 63, 0, 64, 64, 1920, 1080),
		"cursor: visibility: the corner pixels and 1-px slivers shown; wholly off at each edge hidden");
	/* the latency histogram: nearest rank, 1-us buckets, the overflow */
	static struct rdcn_hist hg;
	memset(&hg, 0, sizeof(hg));
	bool h0 = rdcn_hist_pct(&hg, 50) == 0 && rdcn_hist_pct(&hg, 99) == 0 && hg.max == 0;
	for (uint32 i = 1; i <= 100; i++)
		rdcn_hist_add(&hg, i);
	check(h0 && hg.n == 100 && rdcn_hist_pct(&hg, 50) == 50 && rdcn_hist_pct(&hg, 90) == 90
		&& rdcn_hist_pct(&hg, 99) == 99 && rdcn_hist_pct(&hg, 100) == 100 && hg.max == 100
		&& hg.over == 0, "cursor: histogram: empty 0; 1..100 us gives p50 50, p90 90, p99 99, max 100");
	memset(&hg, 0, sizeof(hg));
	rdcn_hist_add(&hg, 7);
	bool h1 = rdcn_hist_pct(&hg, 50) == 7 && rdcn_hist_pct(&hg, 99) == 7;
	memset(&hg, 0, sizeof(hg));
	for (uint32 i = 0; i < 99; i++)
		rdcn_hist_add(&hg, 10);
	rdcn_hist_add(&hg, 5000);
	bool h2 = rdcn_hist_pct(&hg, 99) == 10 && rdcn_hist_pct(&hg, 100) == 5000 && hg.over == 1
		&& hg.max == 5000;
	rdcn_hist_add(&hg, RDCN_HIST_US - 1);
	rdcn_hist_add(&hg, 3000);	/* 102 samples: p99 is rank 101, in the overflow: max */
	check(h1 && h2 && rdcn_hist_pct(&hg, 99) == 5000 && hg.b[RDCN_HIST_US - 1] == 1 && hg.over == 2,
		"cursor: histogram: one sample; 99 x 10 us + 5000 us gives p99 10, p100 5000 (over 1); a rank"
		" in the overflow reports max");

	/* GATE_CURSOR: an attribute call (program_cursor_attributes: lock, HUBP, CNVC, white level,
	 * unlock) and a position call (lock, POSITION, HOT_SPOT, DST_OFFSET, the enables, unlock) */
	struct gc_call c = { 0x0000008000000000ull, RDCN_CURSOR_MAX, 0, 0, false };
	uint32 lo = (uint32)(c.mc_base + RDCN_CURSOR_BUF(1)), hi = (uint32)(c.mc_base >> 32);
	const uint32 attr[][2] = { { GC_CURSOR_LOCK, 1 }, { 0x0ece8, hi }, { 0x0ece4, lo },
		{ 0x0ecec, 64 << 16 | 64 }, { GC_CURSOR_CONTROL, 0x01000204 }, { 0x0ec70, 0x300 },
		{ GC_CNVC_CONTROL, 0x00000024 }, { 0x106d0, 0x3c000000 }, { GC_CURSOR_LOCK, 0 } };
	const uint32 pos[][2] = { { GC_CURSOR_LOCK, 1 }, { 0x0ecf0, 960 << 16 | 540 },
		{ 0x0ecf4, 0 }, { 0x0ecfc, 0 }, { GC_CURSOR_CONTROL, 0x01000205 },
		{ GC_CNVC_CONTROL, 0x00000025 }, { GC_CURSOR_LOCK, 0 } };
	check(gc_run(&c, pos, 7) == 2 && c.addr == 0, "gate cursor: both enables before any address"
		" refused");
	check(gc_run(&c, attr, 9) == 0 && c.addr == lo && !c.locked && gc_run(&c, pos, 7) == 0
		&& !c.locked, "gate cursor: attribute call (9 writes) then position call (7): 0 refused");
	struct gc_call cA = c;	/* buffer A too */
	check(gc_one(&cA, 0x0ece4, (uint32)(c.mc_base + RDCN_CURSOR_BUF(0))) == GC_OK,
		"gate cursor: buffer A's address accepted");
	static const struct { uint32 b, v; const char* what; } kMut[] = {
		{ GC_CURSOR_CONTROL + 0x370, 0x01000205, "another pipe's CURSOR_CONTROL" },
		{ 0x0ece4, (uint32)(0x0000008000000000ull + (40u << 20)), "an address outside [56, 64) MiB" },
		{ 0x0ece4, (uint32)(0x0000008000000000ull + RDCN_CURSOR_BUF(0) + 4096), "an address inside"
			" A but not its start" },
		{ 0x0ece8, 0x81, "SURFACE_ADDRESS_HIGH != the MC base" },
		{ GC_CURSOR_CONTROL, 0x01000305, "CURSOR_MODE 3 (un-premultiplied)" },
		{ GC_CURSOR_CONTROL, 0x01000005, "CURSOR_MODE 0 (mono)" },
		{ GC_CURSOR_CONTROL, 0x01030205, "pitch field 3 (no such pitch, as 96)" },
		{ GC_CURSOR_CONTROL, 0x01000215, "2x magnify" },
		{ GC_CURSOR_CONTROL, 0x01100205, "rotation/mirroring bypass" },
		{ GC_CNVC_CONTROL, 0x00000035, "CNVC CUR0_MODE 3" },
		{ 0x0ecec, 129 << 16 | 64, "SIZE 129 wide" },
		{ 0x0ecec, 64 << 16, "SIZE 0 high" },
		{ 0x0ecf0, 0x4000, "POSITION outside 14 bits" },
		{ 0x0ecf4, 0x100, "HOT_SPOT 256" },
		{ 0x0ecfc, 0x2000, "DST_OFFSET outside its field" },
		{ GC_CURSOR_LOCK + 0x14, 1, "the lock of OPP1" },
		{ GC_CURSOR_LOCK, 2, "the lock register with 2" },
		{ 0x0ed00, 0, "CURSOR_MEM_PWR_CTRL" },
		{ 0x0da58, 0x300, "DMCUB_INBOX1_WPTR" },
		{ 0x0da54, 0, "a DMCUB inbox register" },
		{ 0x58a0c, 0x04, "the SMU message C2PMSG_67" },
		{ 0x14004, 0, "OTG0_OTG_CONTROL" },
	};
	uint32 caught = 0;
	for (uint32 i = 0; i < sizeof(kMut) / sizeof(kMut[0]); i++) {
		bool r = gc_one(&c, kMut[i].b, kMut[i].v) == GC_REFUSED;
		caught += r;
		if (!r)
			printf("     not refused: %s\n", kMut[i].what);
	}
	snprintf(what, sizeof(what), "gate cursor: %u mutations refused (another pipe, address, HIGH,"
		" mode, pitch, magnify, bypass, size, fields, OPP1 lock, MEM_PWR, DMUB, SMU, OTG)", caught);
	check(caught == sizeof(kMut) / sizeof(kMut[0]), what);
	struct gc_call c0 = c;
	c0.addr = 0;	/* forgotten (reset, lost) */
	check(gc_one(&c0, GC_CURSOR_CONTROL, 0x01000205) == GC_REFUSED
		&& gc_one(&c0, GC_CNVC_CONTROL, 0x25) == GC_REFUSED
		&& gc_one(&c0, GC_CURSOR_CONTROL, 0x01000204) == GC_OK,
		"gate cursor: enable with address 0 refused (HUBP and CNVC), disable allowed");
	uint32 many[17][2];
	for (int i = 0; i < 17; i++) {
		many[i][0] = 0x0ecf0;
		many[i][1] = i;
	}
	struct gc_call cb = c;
	check(gc_run(&cb, many, 16) == 0 && gc_run(&cb, many, 17) == 1
		&& gc_reg_class(&cb, 0x0ecf0 / 4, 0) == GC_REFUSED,
		"gate cursor: 16 writes per call allowed, the 17th refused");
	/* an MC base whose buffers would cross a 4 GiB line: no address is accepted */
	struct gc_call cx = { 0x00000080ffc00000ull, RDCN_CURSOR_MAX, 0, 0, false };
	check(gc_one(&cx, 0x0ece4, (uint32)(cx.mc_base + RDCN_CURSOR_BUF(0))) == GC_REFUSED,
		"gate cursor: buffers across a 4 GiB line refused");
	/* decision 3 hardening precondition, the tables unchanged: the P2b dry plans never change the
	 * HUBP0 cursor block or CNVC_CUR0 */
	static const char* const kPlans[] = { "p2b3-head0-plan.txt", "p2b3-head1-plan.txt",
		"p2b6-head0-plan.txt", "p2b7-head0-p50-plan.txt", "p2b7-head0-return-plan.txt",
		"p2b7-head0-p50-plan-v10.txt", "p2b7-head0-return-plan-v10.txt",
		"p2b9b-head0-1050p60-plan.txt", "p2b9b-head0-1050p60-return-plan.txt",
		"p2b9b-head0-480p60-plan.txt", "p2b9b-head0-480p60-return-plan.txt",
		"p2b9b-head0-576p50-plan.txt", "p2b9b-head0-576p50-return-plan.txt",
		"p2b9b-head0-600p60-plan.txt", "p2b9b-head0-600p60-return-plan.txt",
		"p2b9b-head0-720p60-plan.txt", "p2b9b-head0-720p60-return-plan.txt",
		"p2b9b-head0-768p60-plan.txt", "p2b9b-head0-768p60-return-plan.txt" };
	int changed = 0, files = 0;
	for (uint32 i = 0; i < sizeof(kPlans) / sizeof(kPlans[0]); i++) {
		int k = fixture_cursor_changes(dir, kPlans[i]);
		files += k >= 0;
		changed += k > 0 ? k : 0;
	}
	snprintf(what, sizeof(what), "cursor: %d P2b dry plans write the HUBP0 cursor block and CNVC_CUR0"
		" only with the same value (%d changes)", files, changed);
	check(files == (int)(sizeof(kPlans) / sizeof(kPlans[0])) && changed == 0, what);
}

/*
 * P2c.1: the dry cursor plans of the box (tests/fixtures/p2c1-native-plans.txt) through GATE_CURSOR,
 * one gc_call per "call" line, the programmed address kept across calls as in the kernel
 */
enum { CP_MAX = 512 };
struct cp_w { uint32 b, v; char call; };	/* call: 'a'ttr, 's'how, 'h'ide starts a call; 0 */
static struct cp_w sCpW[CP_MAX];
static uint32 sCpN;
static uint64 sCpMc;

static bool
cp_load(const char* dir, const char* name)
{
	char path[512], line[256], k[8];
	char call = 0;
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	FILE* f = fopen(path, "r");
	if (f == NULL)
		return false;
	sCpN = 0;
	while (fgets(line, sizeof(line), f) != NULL) {
		unsigned long long mc;
		unsigned seq, b, v, o;
		if (sscanf(line, "mc_base 0x%llx", &mc) == 1)
			sCpMc = mc;
		else if (sscanf(line, "call %7s", k) == 1)
			call = k[0];
		else if (sscanf(line, "%u g6 R 0x%x new 0x%x old 0x%x", &seq, &b, &v, &o) == 4
			&& sCpN < CP_MAX) {
			sCpW[sCpN].b = b;
			sCpW[sCpN].v = v;
			sCpW[sCpN++].call = call;
			call = 0;
		}
	}
	fclose(f);
	return sCpN > 0;
}

/* w[from, n) as GATE_CURSOR: the refused writes; the calls and the most writes in one */
static uint32
cp_replay(const struct cp_w* w, uint32 from, uint32 n, uint32* calls, uint32* most)
{
	struct gc_call c = { sCpMc, RDCN_CURSOR_MAX, 0, 0, false };
	uint32 refused = 0;
	*calls = *most = 0;
	for (uint32 i = from; i < n; i++) {
		if (w[i].call != 0 || i == from) {
			gc_begin(&c);
			(*calls)++;
		}
		refused += gc_reg_class(&c, w[i].b / 4, w[i].v) == GC_REFUSED;
		*most = c.writes > *most ? c.writes : *most;
	}
	return refused;
}

/* the fixture with write `at` changed to (b, v), or with `insert` copies of (b, v) before it */
static uint32
cp_mut(uint32 at, uint32 b, uint32 v, uint32 insert)
{
	static struct cp_w w[CP_MAX + 32];
	uint32 n = sCpN, calls, most;
	memcpy(w, sCpW, n * sizeof(w[0]));
	if (insert > 0) {
		memmove(&w[at + insert], &w[at], (n - at) * sizeof(w[0]));
		for (uint32 i = 0; i < insert; i++)
			w[at + i] = (struct cp_w){ b, v, 0 };
		n += insert;
	} else {
		w[at].b = b;
		w[at].v = v;
	}
	return cp_replay(w, 0, n, &calls, &most);
}

static uint32
cp_find(uint32 b)
{
	uint32 i = 0;
	while (i < sCpN && sCpW[i].b != b)
		i++;
	return i;
}

static void
cursor_plan_cases(const char* dir)
{
	char what[320];
	if (!cp_load(dir, "p2c1-native-plans.txt")) {
		check(0, "cursor plan: tests/fixtures/p2c1-native-plans.txt missing");
		return;
	}
	uint32 calls, most, ref = cp_replay(sCpW, 0, sCpN, &calls, &most);
	snprintf(what, sizeof(what), "cursor plan: %u writes in %u DC calls through GATE_CURSOR:"
		" %u refused, at most %u writes per call (budget %u)", sCpN, calls, ref, most,
		GC_WRITE_BUDGET);
	check(ref == 0 && calls == 24 && most <= GC_WRITE_BUDGET, what);
	/* every write named in the class; each call opens and closes the MPC lock of OPP0 (0x2544c);
	 * attributes 10 writes, a position 5 (enable unchanged) or 7 (HUBP and CNVC enable) */
	uint32 unnamed = 0, lockBad = 0, attrBad = 0, posBad = 0, pos5 = 0;
	for (uint32 i = 0; i < sCpN; i++) {
		unnamed += gc_reg_name(sCpW[i].b) == NULL;
		if (sCpW[i].call == 0)
			continue;
		uint32 e = i + 1;
		while (e < sCpN && sCpW[e].call == 0)
			e++;
		lockBad += sCpW[i].b != GC_CURSOR_LOCK || sCpW[i].v != 1 || sCpW[e - 1].b != GC_CURSOR_LOCK
			|| sCpW[e - 1].v != 0;
		attrBad += sCpW[i].call == 'a' && e - i != 10;
		posBad += sCpW[i].call != 'a' && e - i != 5 && e - i != 7;
		pos5 += sCpW[i].call != 'a' && e - i == 5;
	}
	snprintf(what, sizeof(what), "cursor plan: every write a GATE_CURSOR register (%u not), the lock"
		" 0x2544c set first and cleared last in every call (%u not), attributes 10 writes (%u not),"
		" positions 5 or 7 (%u not; %u of 5: enable unchanged)", unnamed, lockBad, attrBad, posBad,
		pos5);
	check(unnamed == 0 && lockBad == 0 && attrBad == 0 && posBad == 0 && pos5 == 4, what);
	/* plan 2.3's mutations of the recorded plan, each refused */
	uint32 ctl = cp_find(GC_CURSOR_CONTROL), sur = cp_find(0x0ece4), hi = cp_find(0x0ece8), show = 0;
	while (show < sCpN && sCpW[show].call != 's')
		show++;
	uint32 cv = sCpW[ctl].v;
	const struct { uint32 r; const char* what; } kMut[] = {
		{ cp_mut(ctl, GC_CURSOR_CONTROL + 0x370, cv, 0), "HUBP1's CURSOR_CONTROL" },
		{ cp_mut(sur, 0x0ece4, (uint32)(sCpMc + (40u << 20)), 0), "an address outside [56, 64) MiB" },
		{ cp_mut(hi, 0x0ece8, 0x81, 0), "SURFACE_ADDRESS_HIGH != the MC base" },
		{ cp_mut(ctl, GC_CURSOR_CONTROL, (cv & ~0x700u) | 0x300, 0), "CURSOR_MODE 3" },
		{ cp_mut(ctl, GC_CURSOR_CONTROL, cv | 0x30000, 0), "pitch field 3 (as 96)" },
		{ cp_mut(0, GC_CURSOR_LOCK + 0x14, 1, 0), "the lock of OPP1" },
		{ cp_mut(1, 0x0da58, 0x300, 1), "DMCUB_INBOX1_WPTR" },
		{ cp_mut(1, 0x58a0c, 0x04, 1), "the SMU message C2PMSG_67" },
		{ cp_replay(sCpW, show, sCpN, &calls, &most), "CURSOR_CONTROL enable with address 0 (no"
			" attribute call first)" },
		{ cp_mut(show + 1, 0x0ecf0, 0, 10), "the 17th write of a call" },
	};
	uint32 caught = 0;
	for (uint32 i = 0; i < sizeof(kMut) / sizeof(kMut[0]); i++) {
		caught += kMut[i].r > 0;
		if (kMut[i].r == 0)
			printf("     not refused: %s\n", kMut[i].what);
	}
	snprintf(what, sizeof(what), "cursor plan: %u of %u mutated copies refused (another pipe,"
		" address, HIGH, mode 3, pitch 96, OPP1 lock, DMUB WPTR, C2PMSG, enable without address, 17th"
		" write)", caught, (uint32)(sizeof(kMut) / sizeof(kMut[0])));
	check(caught == sizeof(kMut) / sizeof(kMut[0]), what);
	/* P2c.2: the same 8 plans at 1280x720@60 and 640x480@60, taken in a real head-0 modeset's hold */
	static const char* const kAt[] = { "p2c1-720p-plans.txt", "p2c1-480p-plans.txt" };
	for (int i = 0; i < 2; i++) {
		bool ok = cp_load(dir, kAt[i]);
		ref = ok ? cp_replay(sCpW, 0, sCpN, &calls, &most) : 1;
		snprintf(what, sizeof(what), "cursor plan: %s: %u writes in %u DC calls through GATE_CURSOR:"
			" %u refused, at most %u writes per call", kAt[i], ok ? sCpN : 0, ok ? calls : 0, ref,
			ok ? most : 0);
		check(ok && ref == 0 && calls == 24 && most <= GC_WRITE_BUDGET, what);
	}
}

/*
 * 3D S2: the GFX firmware part parser (gfx_fw.c). The fetched 20261019 files (tools/fetch_firmware.sh
 * DESTDIR: DESTDIR/amdgpu, given as argv[2] or $RDCN_FW_DIR; no AMD bytes are kept in the repo) must
 * give docs/3D-BRINGUP-SEQUENCE.md 7.3's parts, order, types, sizes and 4 KiB slots (0x197000 in
 * all); headers mutated in memory must be refused (RS64, unknown RLC version, wrong size, a part
 * outside its file, 32-bit wrap) or change the list as Linux would (an RLC sub-image of size 0
 * skipped, one of non-zero size added). Without the files the cases are reported SKIPPED.
 */
static const struct { const char* name; uint32 type, off, size; } kGfxParts[] = {
	{ "SDMA_UCODE_TH0", 71, 256, 17408 }, { "SDMA_UCODE_TH1", 72, 17664, 16896 },
	{ "CP_PFP", 2, 256, 263168 }, { "CP_ME", 1, 256, 263168 }, { "CP_MEC1", 4, 256, 267008 },
	{ "CP_MES", 33, 256, 135648 }, { "CP_MES_DATA", 34, 135904, 131072 },
	{ "CP_MES1", 81, 256, 104272 }, { "CP_MES1_DATA", 82, 104528, 131072 },
	{ "IMU_I", 68, 256, 66048 }, { "IMU_D", 69, 66304, 66048 },
	{ "RLC_RESTORE_LIST_GPM_MEM", 20, 25344, 2560 }, { "RLC_RESTORE_LIST_SRM_MEM", 21, 27904, 21104 },
	{ "RLC_IRAM", 26, 49008, 66048 }, { "RLC_DRAM", 48, 115056, 33280 },
	{ "RLC_P", 25, 148336, 8704 }, { "RLC_G", 8, 256, 25088 },
};
static uint8* sGfxImg[GFX_FW_FILES];

static void
put32(uint8* p, uint32 v)
{
	p[0] = v;
	p[1] = v >> 8;
	p[2] = v >> 16;
	p[3] = v >> 24;
}

/* the real files into sGfxImg (writable: the mutations patch them in memory and restore) */
static bool
gfx_images(const char* fwdir, struct gfx_fw_file f[GFX_FW_FILES])
{
	bool read = fwdir != NULL;
	for (int i = 0; read && i < GFX_FW_FILES; i++) {
		char path[512];
		snprintf(path, sizeof(path), "%s/%s", fwdir, gfx_fw_names[i]);
		FILE* fp = fopen(path, "rb");
		long len = 0;
		if (fp != NULL && fseek(fp, 0, SEEK_END) == 0 && (len = ftell(fp)) > 0) {
			rewind(fp);
			sGfxImg[i] = malloc(len);
			read = fread(sGfxImg[i], 1, len, fp) == (size_t)len;
		} else {
			printf("     %s: %s\n", path, fp == NULL ? strerror(errno) : "empty");
			read = false;
		}
		if (fp != NULL)
			fclose(fp);
		f[i] = (struct gfx_fw_file){ sGfxImg[i], (uint32)len };
	}
	return read;
}

/* the parts match 7.3 exactly: order, type, offset, size, contiguous aligned slots */
static bool
gfx_parts_ok(const struct gfx_fw_file f[GFX_FW_FILES])
{
	struct gfx_fw_part p[GFX_FW_MAX_PARTS];
	uint32 total, slot = 0;
	const char* why = NULL;
	int n = gfx_fw_parts(f, p, &total, &why);
	bool ok = n == (int)(sizeof(kGfxParts) / sizeof(kGfxParts[0])) && total == 0x197000;
	for (int i = 0; ok && i < n; i++) {
		ok = strcmp(p[i].name, kGfxParts[i].name) == 0 && p[i].fw_type == kGfxParts[i].type
			&& p[i].offset == kGfxParts[i].off && p[i].size == kGfxParts[i].size && p[i].slot == slot
			&& p[i].slot % GFX_FW_SLOT_ALIGN == 0;
		slot += (p[i].size + 4095) & ~4095u;
	}
	if (!ok)
		printf("     want 17 parts of 7.3, total 0x197000; got %d (%s), total 0x%x\n", n,
			n < 0 ? why : "list differs", n < 0 ? 0 : total);
	return ok;
}

/* one mutation of file i's header dword at byte off: the parse result, then restored */
static int
gfx_mutated(struct gfx_fw_file f[GFX_FW_FILES], int i, uint32 off, uint32 v, struct gfx_fw_part* p,
	const char** why)
{
	uint8* b = (uint8*)f[i].data;
	uint32 old = b[off] | b[off + 1] << 8 | b[off + 2] << 16 | (uint32)b[off + 3] << 24, total;
	put32(b + off, v);
	int n = gfx_fw_parts(f, p, &total, why);
	put32(b + off, old);
	return n;
}

static void
gfx_cases(const char* fwdir)
{
	struct gfx_fw_file f[GFX_FW_FILES];
	struct gfx_fw_part p[GFX_FW_MAX_PARTS];
	const char* why = "";
	memset(f, 0, sizeof(f));
	if (!gfx_images(fwdir, f)) {
		sSkipped++;
		printf("SKIPPED gfx firmware parser cases: no firmware files (%s); run tools/fetch_firmware.sh"
			" DESTDIR and pass DESTDIR/amdgpu as argv[2] or RDCN_FW_DIR\n",
			fwdir != NULL ? fwdir : "no directory given");
		return;
	}
	check(gfx_parts_ok(f), "gfx firmware: the 20261019 files give the 17 parts of 7.3 in order,"
		" slots 4 KiB aligned, 0x197000 bytes");
	static const struct { int file; uint32 off, v; const char* what; } kBad[] = {
		{ GFX_FW_PFP, 8, 2, "PFP header v2.0 (RS64)" },
		{ GFX_FW_MEC, 8, 0x00010002, "MEC header v2.1" },
		{ GFX_FW_RLC, 8, 0x00040002, "RLC header v2.4 (tap delays)" },
		{ GFX_FW_SDMA, 8, 0x00000003, "SDMA header v3.0 (RS64)" },
		{ GFX_FW_ME, 0, 0x00040504, "ME size_bytes != file size" },
		{ GFX_FW_IMU, 4, 0x10000000, "IMU header_size_bytes past the file" },
		{ GFX_FW_RLC, 4, 0x00000030, "RLC header too short for v2.3" },
		{ GFX_FW_SDMA, 48, 0x00008600, "SDMA TH1 offset: part past the file" },
		{ GFX_FW_SDMA, 36, 0, "SDMA TH0 size 0" },
		{ GFX_FW_MEC, 40, 0x40000000, "MEC jt_size * 4 wraps" },
		{ GFX_FW_MEC, 40, 0x00010600, "MEC jump table larger than the ucode" },
		{ GFX_FW_IMU, 32, 0xffffff00, "IMU iram size wraps the IMU_D offset" },
		{ GFX_FW_MES, 52, 0xfffffff0, "MES data offset wraps" },
		{ GFX_FW_MES1, 36, 0x00039751, "MES1 ucode size past the file" },
		{ GFX_FW_RLC, 164, 0x00020000, "RLC DRAM size past the file" },
		{ GFX_FW_PFP, 24, 0x00040600, "PFP array offset past the file" },
	};
	uint32 bad = 0;
	for (size_t i = 0; i < sizeof(kBad) / sizeof(kBad[0]); i++)
		if (gfx_mutated(f, kBad[i].file, kBad[i].off, kBad[i].v, p, &why) >= 0) {
			printf("     not refused: %s\n", kBad[i].what);
			bad++;
		}
	check(bad == 0, "gfx firmware: 16 mutated headers refused");
	bool rs64 = gfx_mutated(f, GFX_FW_PFP, 8, 2, p, &why) < 0 && strstr(why, "RS64") != NULL;
	check(rs64, "gfx firmware: RS64 CP firmware refused with a clear reason");
	struct gfx_fw_file miss[GFX_FW_FILES];
	memcpy(miss, f, sizeof(miss));
	miss[GFX_FW_MES1].data = NULL;
	uint32 total;
	check(gfx_fw_parts(miss, p, &total, &why) < 0, "gfx firmware: a missing file refused");
	/* an RLC_RESTORE_LIST_CNTL of 100 bytes at 25344 is sent (type 22) before GPM; RLC_G last */
	int n = gfx_mutated(f, GFX_FW_RLC, 116, 100, p, &why);
	check(n == 18 && p[11].fw_type == 22 && p[11].size == 100 && p[11].offset == 25344
		&& p[12].fw_type == 20 && p[17].fw_type == 8, "gfx firmware: a non-zero RLC CNTL image"
		" added in Linux order");
	n = gfx_mutated(f, GFX_FW_RLC, 156, 0, p, &why);
	check(n == 16 && p[13].fw_type == 48 && p[15].fw_type == 8, "gfx firmware: an RLC IRAM of"
		" size 0 skipped");
	check(gfx_parts_ok(f), "gfx firmware: the files unchanged after the mutations");
	/* step 11 FW_VERSION: ucode_version / ucode_feature_version of the 20261019 files (read with
	 * od at +16/+32); IMU and MES feature 0 */
	uint32 ver[GFX_FW_FILES][2];
	gfx_fw_versions(f, ver);
	check(ver[GFX_FW_PFP][0] == 111 && ver[GFX_FW_PFP][1] == 35 && ver[GFX_FW_ME][0] == 103
		&& ver[GFX_FW_ME][1] == 35 && ver[GFX_FW_MEC][0] == 70 && ver[GFX_FW_MEC][1] == 35
		&& ver[GFX_FW_RLC][0] == 140 && ver[GFX_FW_RLC][1] == 1 && ver[GFX_FW_SDMA][0] == 24
		&& ver[GFX_FW_SDMA][1] == 60 && ver[GFX_FW_IMU][0] == 184626432 && ver[GFX_FW_IMU][1] == 0
		&& ver[GFX_FW_MES][1] == 0, "gfx firmware: versions PFP 111/35 ME 103/35 MEC 70/35 RLC 140/1"
		" SDMA 24/60 IMU 0x0b012000/0");
	for (int i = 0; i < GFX_FW_FILES; i++)
		free(sGfxImg[i]);
}

/*
 * 3D S5-S8 (gfx_ring.c): the GFX window layout and its placement check, the ring register values
 * (spec 9.6, 10 examples), the PM4 and SDMA packets of the ring and IB tests (spec 12), the
 * commit pads, and the gate allow-lists (GC only: no display, MMHUB, PSP or SMU register).
 */
static void
gfx_ring_cases(void)
{
	const char* why;
	uint32 p[300], n;
	check(gfx_layout_ok(0x197000, 4u << 20, &why), "gfx window: the 20261019 parts, page table,"
		" pages, write-back, rings and IBs fit 4 MiB in order and aligned");
	check(!gfx_layout_ok(0x200001, 4u << 20, &why) && !gfx_layout_ok(0x197000, 2u << 20, &why),
		"gfx window: firmware larger than its slot, or a 2 MiB window, refused");
	bool al = gfx_layout[GFX_SLOT_GFX_RING].off % 256 == 0 && gfx_layout[GFX_SLOT_SDMA_RING].off % 256 == 0
		&& gfx_layout[GFX_SLOT_SDMA_IB].off % 32 == 0 && gfx_layout[GFX_SLOT_PT].off % 4096 == 0;
	al &= gfx_layout[GFX_SLOT_GFX_RING1].off % 256 == 0;
	check(al, "gfx window: ring bases 256-byte, SDMA IB 32-byte, page table 4 KiB aligned");
	check(strcmp(gfx_fault_client(0xd33), "CPG") == 0 && strcmp(gfx_fault_client(13u << 9), "SDMA0") == 0
		&& strcmp(gfx_fault_client(0xffu << 9), "unknown") == 0,
		"GCVM fault decode: 0xd33 is client 6 CPG, 13 SDMA0, out of table unknown");
	check(gfx_rb_cntl(0x2000) == 0x2000080a && gfx_rb_cntl(0x1000) == 0x20000709,
		"CP_RB0_CNTL 8 KiB 0x2000080a, 4 KiB 0x20000709 (spec 9.6)");
	check(sdma_rb_cntl(0x00040800, 0x2000, false, false) == 0x00840816
		&& sdma_rb_cntl(0x00040800, 0x2000, true, true) == 0x00841817
		&& sdma_rb_cntl(0x00040900, 0x2000, true, false) == 0x00841816,
		"SDMA0_QUEUE0_RB_CNTL 8 KiB 0x00841817 enabled (spec 10), WPTR_POLL_ENABLE cleared");
	n = pm4_set_uconfig(p, SCRATCH_REG0, 0xdeadbeef);
	check(n == 3 && p[0] == 0xc0017900 && p[1] == 0x40 && p[2] == 0xdeadbeef,
		"PM4 SET_UCONFIG_REG SCRATCH_REG0: 0xc0017900 0x40 0xdeadbeef (spec 12)");
	n = pm4_write_data(p, 0x8004a03010ull, 0xdeadbeef);
	check(n == 5 && p[0] == 0xc0033700 && p[1] == 0x00100500 && p[2] == 0x04a03010 && p[3] == 0x80,
		"PM4 WRITE_DATA: 0xc0033700, DST_SEL 5 | WR_CONFIRM 0x00100500, address lo/hi");
	n = pm4_ib(p, 0x8004a08000ull, 5);
	check(n == 4 && p[0] == 0xc0023f00 && p[1] == 0x04a08000 && p[2] == 0x80 && p[3] == 5,
		"PM4 INDIRECT_BUFFER: 0xc0023f00, address, length 5 on VMID 0");
	n = pm4_release_mem(p, 0x8004a03018ull, 1, false);
	check(n == 8 && p[0] == 0xc0064900 && p[1] == 0x06603514 && p[2] == 0x20000000 && p[3] == 0x04a03018
		&& p[5] == 1, "PM4 RELEASE_MEM: 0xc0064900, CACHE_FLUSH_AND_INV_TS_EVENT + GCR 0x06603514,"
		" DATA_SEL 1 INT_SEL 0, seq");
	n = pm4_release_mem(p, 0x8004a03018ull, 1, true);
	check(n == 8 && p[1] == 0x06603514 && p[2] == 0x22000000 && p[5] == 1,
		"PM4 RELEASE_MEM with the EOP interrupt: DATA_SEL 1 | INT_SEL 2 = 0x22000000");
	bool pad = true;
	for (uint32 w = 0; w < 512; w++) {
		n = pm4_pad(p, w);
		pad &= (w + n) % 256 == 0 && n < 256;
		if (n == 1)
			pad &= p[0] == PM4_NOP_1DW;
		else if (n > 1)
			pad &= p[0] == (0xc0001000u | (n - 2) << 16) && p[n - 1] == PM4_NOP_1DW;
	}
	check(pad && pm4_pad(p, 3) == 253 && p[0] == 0xc0fb1000, "PM4 commit pad: to 256 dwords, one"
		" NOP header (count n - 2) or the 1-dword NOP 0xffff1000");
	static uint32 cs[GFX_CSB_DWORDS + 8];
	n = pm4_clear_state(cs);
	uint32 nz = 0;
	for (uint32 i = 0; i < n; i++)
		nz += cs[i] != 0 && (cs[i] >> 30) != 3;	/* 78 values (4 are 0xffffffff), 2 + 2 control words, 7 offsets */
	check(n == GFX_CSB_DWORDS && cs[0] == 0xc0004a00 && cs[1] == 0x20000000 && cs[2] == 0xc0012800
		&& cs[5] == 0xc0d76900 && cs[6] == 0 && cs[7 + 0xd] == 0x40004000 && cs[n - 4] == 0xc0004a00
		&& cs[n - 3] == 0x30000000 && cs[n - 2] == 0xc0001200 && cs[n - 7] == 0xc0016900
		&& cs[n - 6] == 0xd7 && nz == 78 - 4 + 2 + 2 + 7,
		"PM4 clear state: 960 dwords (gfx_v11_0_get_csb_size), PREAMBLE/CONTEXT_CONTROL, 7 extents,"
		" 78 non-zero registers, TILE_STEERING_OVERRIDE, PREAMBLE end, CLEAR_STATE");
	n = sdma_write_linear(p, 0x8004a03030ull, 0xdeadbeef);
	check(n == 5 && p[0] == 2 && p[1] == 0x04a03030 && p[2] == 0x80 && p[3] == 0 && p[4] == 0xdeadbeef,
		"SDMA WRITE_LINEAR: header 2, address, COUNT(0), data (spec 12)");
	n = sdma_fence(p, 0x8004a03040ull, 1);
	check(n == 4 && p[0] == 0x00030005 && p[3] == 1, "SDMA FENCE: 0x00030005 (MTYPE UC), seq");
	n = sdma_trap(p);
	check(n == 2 && p[0] == 6 && p[1] == 0, "SDMA TRAP: header 6, INT_CONTEXT 0");
	bool ib = true;
	for (uint32 w = 0; w < 64; w++) {
		n = sdma_ib(p, w, 0x8004a09000ull, 8);
		ib &= (w + n) % 8 == 0 && n >= 6 && n <= 13 && p[n - 6] == 4 && p[n - 5] == 0x04a09000
			&& p[n - 3] == 8 && p[n - 2] == 0 && p[n - 1] == 0;
	}
	n = sdma_ib(p, 2, 0x800100001000ull, 16);	/* a high client VA, 48-bit as ib_range gives it */
	ib &= n == 6 && p[1] == 0x00001000 && p[2] == 0xffff8001;
	check(ib, "SDMA INDIRECT: NOPs so the 6-dword packet ends on 8 dwords, base 32-byte and sign-extended from"
		" bit 47, length");
	pad = true;
	for (uint32 w = 0; w < 64; w++) {
		n = sdma_pad(p, w);
		pad &= (w + n) % 16 == 0 && n < 16;
	}
	check(pad, "SDMA commit pad: NOP 0 to 16 dwords");
	/* gates: lists non-empty, GC only (DCN 0x300-0x5ff and 0xd300-0x1b7ff, MP0/MP1 0x58000-0x5bfff,
	 * MMHUB 0x68000-0x6ffff, NBIO below 0x4000 except none used), stage-exact */
	bool gc = true;
	uint32 total = 0;
	for (int st = 0; st < GFX_GATES; st++) {
		const uint32* l = gfx_gate_list(st, &n);
		gc &= l != NULL && n > 0;
		total += n;
		for (uint32 i = 0; gc && i < n; i++) {
			uint32 b = l[i];
			gc &= b % 4 == 0 && b < 0x80000 && b >= 0x4000 && !(b >= 0xd300 && b < 0x1b800)
				&& !(b >= 0x58000 && b < 0x5c000) && !(b >= 0x68000 && b < 0x70000)
				&& gfx_gate_allows(st, b);
		}
	}
	gc &= !gfx_gate_allows(GFX_GATE_HUB, 0x0d628) && !gfx_gate_allows(GFX_GATE_RING, 0x5820c)
		&& !gfx_gate_allows(GFX_GATE_SDMA, 0x69c00) && !gfx_gate_allows(GFX_GATE_GC, 0x58a08)
		&& !gfx_gate_allows(GFX_GATE_HUB, CP_ME_CNTL) && gfx_gate_allows(GFX_GATE_RING, CP_ME_CNTL)
		&& !gfx_gate_allows(GFX_GATE_RING, SDMA0_F32_CNTL) && gfx_gate_allows(GFX_GATE_SDMA, SDMA0_F32_CNTL)
		&& !gfx_gate_allows(GFX_GATES, CP_ME_CNTL) && !gfx_gate_allows(-1, CP_ME_CNTL);
	gc &= gfx_gate_allows(GFX_GATE_RING, CP_INT_CNTL_RING0) && !gfx_gate_allows(GFX_GATE_IH, CP_INT_CNTL_RING0)
		&& gfx_gate_allows(GFX_GATE_IH, IH_RB_CNTL) && !gfx_gate_allows(GFX_GATE_SDMA, IH_RB_CNTL)
		&& !gfx_gate_allows(GFX_GATE_IH, IH_CHICKEN) && !gfx_gate_allows(GFX_GATE_IH, SDMA0_CNTL);
	/* step 13 C3: the compute ring's EOP enable in the S7 list (so RUN_RESET too), nowhere else */
	gc &= gfx_gate_allows(GFX_GATE_RING, CP_ME1_PIPE0_INT_CNTL) && !gfx_gate_allows(GFX_GATE_HUB, CP_ME1_PIPE0_INT_CNTL)
		&& !gfx_gate_allows(GFX_GATE_IH, CP_ME1_PIPE0_INT_CNTL) && gfx_reset_runtime_allows(CP_ME1_PIPE0_INT_CNTL, 1u << 26)
		&& CP_ME1_PIPE0_INT_CNTL == (0x1260 + 0x1e25) * 4 && CP_ME1_INT_EOP == 1u << 26;
	check(gc && total == 34 + 77 + 19 + 34 + 21 + 13 + 2 + 3, "gfx gates: 203 GC/OSSSYS registers in five stage"
		" lists (step 13: invalidate engine 2's range, CP_ME1_PIPE0_INT_CNTL); display, PSP, SMU, MMHUB, IH_CHICKEN"
		" and the other stages' registers refused");
	/* step 6: VMIDs 1-15 CNTL/START/END (header offsets, U16) and engine 0's range in GATE_GC_HUB,
	 * never a PT base (the ring writes those) nor the next register after each run; SH_MEM_BASES in
	 * GATE_GC; RUN_VM only GCVM_L2_PROTECTION_FAULT_CNTL */
	gc = gfx_gate_allows(GFX_GATE_HUB, 0x0a3a4) && gfx_gate_allows(GFX_GATE_HUB, 0x0a3dc)
		&& !gfx_gate_allows(GFX_GATE_HUB, 0x0a3e0) && gfx_gate_allows(GFX_GATE_HUB, 0x0a5d4)
		&& gfx_gate_allows(GFX_GATE_HUB, 0x0a5d4 + 14 * 8 + 4)
		&& gfx_gate_allows(GFX_GATE_HUB, 0x0a654) && gfx_gate_allows(GFX_GATE_HUB, 0x0a6c8)
		&& !gfx_gate_allows(GFX_GATE_HUB, 0x0a6cc) && !gfx_gate_allows(GFX_GATE_HUB, 0x0a554)
		&& !gfx_gate_allows(GFX_GATE_HUB, 0x0a554 + 14 * 8 + 4) && !gfx_gate_allows(GFX_GATE_HUB, GCVM_INVALIDATE_ENG0_REQ)
		&& gfx_gate_allows(GFX_GATE_HUB, 0x0a4bc) && gfx_gate_allows(GFX_GATE_HUB, 0x0a4c0)
		&& gfx_gate_allows(GFX_GATE_HUB, 0x0a4c4) && gfx_gate_allows(GFX_GATE_HUB, 0x0a4c8)	/* step 10: engine 1 */
		&& gfx_gate_allows(GFX_GATE_HUB, 0x0a4cc) && gfx_gate_allows(GFX_GATE_HUB, 0x0a4d0)	/* step 13: engine 2 */
		&& !gfx_gate_allows(GFX_GATE_HUB, 0x0a4d4) && gfx_gate_allows(GFX_GATE_GC, SH_MEM_BASES)
		&& GCVM_INVALIDATE_ENG0_ADDR_RANGE_LO32 + 8 * GPU3D_CMP_INV_ENG == GCVM_INVALIDATE_ENG2_ADDR_RANGE_LO32
		&& GCVM_INVALIDATE_ENG2_ADDR_RANGE_HI32 == GCVM_INVALIDATE_ENG2_ADDR_RANGE_LO32 + 4
		&& GCVM_INVALIDATE_ENG0_ADDR_RANGE_LO32 + 8 * GPU3D_SDMA_INV_ENG == GCVM_INVALIDATE_ENG1_ADDR_RANGE_LO32
		&& GCVM_INVALIDATE_ENG1_ADDR_RANGE_LO32 == (0x1260 + 0x16d1) * 4
		&& !gfx_gate_allows(GFX_GATE_HUB, SH_MEM_BASES) && GCVM_CONTEXT1_CNTL == GCVM_CONTEXT0_CNTL + 4
		&& GCVM_INVALIDATE_ENG0_REQ + 17 * 4 == GCVM_INVALIDATE_ENG17_REQ
		&& GCVM_INVALIDATE_ENG0_ACK + 17 * 4 == GCVM_INVALIDATE_ENG17_ACK
		&& GCVM_INVALIDATE_ENG0_ADDR_RANGE_LO32 + 17 * 8 == GCVM_INVALIDATE_ENG17_ADDR_RANGE_LO32
		&& GCVM_CONTEXT1_PT_START_LO32 == GCVM_CONTEXT0_PT_START_LO32 + 8
		&& GCVM_CONTEXT1_PT_END_LO32 == GCVM_CONTEXT0_PT_END_LO32 + 8;
	uint32 vmHits = 0, bankHits = 0;
	for (uint32 b = 0; b < 0x80000; b += 4) {
		vmHits += gfx_vm_runtime_allows(b);
		bankHits += gfx_bank_runtime_allows(b, 0xf0);
	}
	/* step 7: RUN_BANK = GRBM_GFX_CNTL with a VMID only (no pipe, ME, queue or context select) */
	gc &= bankHits == 1 && gfx_bank_runtime_allows(GRBM_GFX_CNTL, 0) && gfx_bank_runtime_allows(GRBM_GFX_CNTL, 0xf0)
		&& !gfx_bank_runtime_allows(GRBM_GFX_CNTL, 1) && !gfx_bank_runtime_allows(GRBM_GFX_CNTL, 0x100)
		&& !gfx_bank_runtime_allows(SH_MEM_CONFIG, 0) && SPI_GDBG_PER_VMID_CNTL == (0x1260 + 0x1f72) * 4
		&& GDS_VMID0_BASE == (0x1260 + 0x20a0) * 4 && GDS_GWS_VMID0 == (0x1260 + 0x20c0) * 4
		&& GDS_OA_VMID0 == (0x1260 + 0x20d0) * 4 && SH_MEM_CONFIG == (0xa000 + 0x9e4) * 4;
	check(gc && vmHits == 1 && gfx_vm_runtime_allows(GCVM_L2_PROTECTION_FAULT_CNTL),
		"step 6 gates: GCVM_CONTEXT1-15 CNTL/START/END and engine 0's range in GATE_GC_HUB (offsets from"
		" gc_11_0_0_offset.h agree with context 0 / engine 17), no PT base, SH_MEM_BASES in GATE_GC, RUN_VM"
		" = GCVM_L2_PROTECTION_FAULT_CNTL only; RUN_BANK (step 7) = GRBM_GFX_CNTL with a VMID select only; the"
		" per-VMID register offsets of the U1 read-back");
	/* step 13 C0/C1: RUN_HQD = ME1 pipe/queue (or ME3 pipe 0/1) bank reads; writes only in ME1.0.0 to the
	 * hqd_load_v11 block and the poll registers, never a dequeue request */
	uint32 hqdHits = 0;
	for (uint32 b = 0; b < 0x80000; b += 4)
		hqdHits += gfx_hqd_runtime_allows(GFX_HQD_SEL, b, 0, true);
	check(hqdHits == (CP_HQD_PQ_WPTR_HI - CP_MQD_BASE_ADDR) / 4 + 1 + 2 && gfx_hqd_runtime_allows(0x304, SH_MEM_CONFIG, 0, false)
		&& gfx_hqd_runtime_allows(0xd, CP_MES_GP3_LO, 0, false) && !gfx_hqd_runtime_allows(0xe, 0, 0, false)
		&& !gfx_hqd_runtime_allows(0x14, 0, 0, false) && !gfx_hqd_runtime_allows(0x0, 0, 0, false)
		&& !gfx_hqd_runtime_allows(0x404, 0, 0, false) && !gfx_hqd_runtime_allows(0x5, CP_HQD_ACTIVE, 0, true)
		&& !gfx_hqd_runtime_allows(GFX_HQD_SEL, CP_HQD_DEQUEUE_REQUEST, 1, true)
		&& gfx_hqd_runtime_allows(GFX_HQD_SEL, CP_HQD_DEQUEUE_REQUEST, 0, true)
		&& !gfx_hqd_runtime_allows(GFX_HQD_SEL, RLC_CP_SCHEDULERS, 0, true)
		&& CP_MQD_BASE_ADDR == (0x1260 + 0x1fa9) * 4 && CP_HQD_PQ_WPTR_LO == (0x1260 + 0x1fdf) * 4
		&& CP_HQD_ACTIVE == (0x1260 + 0x1fab) * 4 && CP_MQD_CONTROL == (0x1260 + 0x1fcb) * 4
		&& CP_HQD_EOP_RPTR == (0x1260 + 0x1fd1) * 4 && CP_PQ_WPTR_POLL_CNTL1 == (0x1260 + 0x1e24) * 4
		&& CP_MES_GP3_LO == (0xa000 + 0x2849) * 4 && RLC_CP_SCHEDULERS == (0xa000 + 0x98a) * 4
		&& gfx_layout[GFX_SLOT_CMP_RING].off % 256 == 0 && gfx_layout[GFX_SLOT_CMP_EOP].off % 256 == 0
		&& WB_CMP_FENCE % 8 == 0 && WB_CMP_DST + 4 <= WB_USED,
		"step 13 RUN_HQD: ME1/ME3 bank reads, ME1 pipe 0 queue 0 writes only to CP_MQD_BASE_ADDR..CP_HQD_PQ_WPTR_HI"
		" (dequeue request only 0) and CP_PQ_WPTR_POLL_CNTL(1); HQD offsets from gc_11_0_0_offset.h; compute slots");
	/* step 9: RUN_RESET = GATE_GC_RING's list + GRBM_SOFT_RESET (only the CP/GFX/CPF/CPC/CPG bits),
	 * CP_SOFT_RESET_CNTL, RLC_SAFE_MODE, CP_DEBUG (offsets: gc_11_0_0_offset.h, BASE_IDX 0 / 1); not
	 * CP_VMID_RESET (0x1e53) or CP_GFX_INDEX_MUTEX (0x1e78), Linux's handshake the reset leaves out */
	uint32 resetHits = 0, ringN;
	gfx_gate_list(GFX_GATE_RING, &ringN);
	for (uint32 b = 0; b < 0x80000; b += 4)
		resetHits += gfx_reset_runtime_allows(b, 0);
	gc = resetHits == ringN + 4 && gfx_reset_runtime_allows(CP_RB0_BASE, 0x12345678)
		&& gfx_reset_runtime_allows(GRBM_SOFT_RESET, GRBM_SOFT_RESET_CP_GFX)
		&& !gfx_reset_runtime_allows(GRBM_SOFT_RESET, GRBM_SOFT_RESET_CP_GFX | 1u << 2)	/* SOFT_RESET_RLC */
		&& !gfx_reset_runtime_allows(GRBM_SOFT_RESET, 1u << 20) && GRBM_SOFT_RESET_CP_GFX == (1u | 0xfu << 16)
		&& gfx_reset_runtime_allows(CP_DEBUG, 1u << 15) && gfx_reset_runtime_allows(RLC_SAFE_MODE, 3)
		&& !gfx_reset_runtime_allows((0x1260 + 0x1e53) * 4, 0) && !gfx_reset_runtime_allows((0x1260 + 0x1e78) * 4, 0)
		&& !gfx_reset_runtime_allows(SH_MEM_CONFIG, 0) && !gfx_reset_runtime_allows(GCVM_CONTEXT1_CNTL, 0)
		&& !gfx_reset_runtime_allows(SDMA0_F32_CNTL, 0) && !gfx_reset_runtime_allows(IH_RB_CNTL, 0)
		&& !gfx_reset_runtime_allows(0x0d6d4, 0) && !gfx_reset_runtime_allows(0x69fa4, 0)	/* DCN, MMHUB */
		&& GRBM_SOFT_RESET == (0x1260 + 0x0da8) * 4 && CP_GFX_HQD_ACTIVE == (0x1260 + 0x1e80) * 4
		&& CP_HQD_ACTIVE == (0x1260 + 0x1fab) * 4 && CP_SOFT_RESET_CNTL == (0x1260 + 0x1f59) * 4
		&& RLC_SAFE_MODE == (0xa000 + 0x0980) * 4 && RLC_CNTL == (0xa000 + 0x4c00) * 4
		&& CP_ME_CNTL == (0xa000 + 0x0803) * 4;
	check(gc, "step 9 RUN_RESET: the S7 ring registers + GRBM_SOFT_RESET (CP|GFX|CPF|CPC|CPG only),"
		" CP_SOFT_RESET_CNTL, RLC_SAFE_MODE, CP_DEBUG; not CP_VMID_RESET / CP_GFX_INDEX_MUTEX; no VM, SH_MEM,"
		" SDMA, IH, display or MMHUB register; offsets from gc_11_0_0_offset.h");
	/* step 10: RUN_SDMA_RESET = GATE_SDMA's list + SDMA0_FREEZE + SDMA0_QUEUE0_PREEMPT + GRBM_SOFT_RESET with the
	 * value 0 or SOFT_RESET_SDMA0 only */
	uint32 sdmaHits = 0, sdmaN;
	gfx_gate_list(GFX_GATE_SDMA, &sdmaN);
	for (uint32 b = 0; b < 0x80000; b += 4)
		sdmaHits += gfx_sdma_reset_runtime_allows(b, 0);
	gc = sdmaHits == sdmaN + 3 && gfx_sdma_reset_runtime_allows(SDMA0_F32_CNTL, 0x2001)
		&& gfx_sdma_reset_runtime_allows(GRBM_SOFT_RESET, GRBM_SOFT_RESET_SDMA0)
		&& !gfx_sdma_reset_runtime_allows(GRBM_SOFT_RESET, GRBM_SOFT_RESET_CP_GFX)
		&& !gfx_sdma_reset_runtime_allows(GRBM_SOFT_RESET, GRBM_SOFT_RESET_SDMA0 | 1u << 2)
		&& !gfx_sdma_reset_runtime_allows(GRBM_SOFT_RESET, 1u << 24)	/* SDMA1 */
		&& !gfx_sdma_reset_runtime_allows(CP_ME_CNTL, 0) && !gfx_sdma_reset_runtime_allows(RLC_SAFE_MODE, 0)
		&& !gfx_sdma_reset_runtime_allows(RLC_CNTL, 0) && !gfx_sdma_reset_runtime_allows(CP_RB0_BASE, 0)
		&& !gfx_sdma_reset_runtime_allows(GCVM_CONTEXT1_CNTL, 0) && !gfx_sdma_reset_runtime_allows(IH_RB_CNTL, 0)
		&& !gfx_sdma_reset_runtime_allows(0x0d6d4, 0) && !gfx_sdma_reset_runtime_allows(0x69fa4, 0)
		&& !gfx_reset_runtime_allows(SDMA0_FREEZE, 0) && !gfx_reset_runtime_allows(GRBM_SOFT_RESET, GRBM_SOFT_RESET_SDMA0)
		&& SDMA0_FREEZE == (0x1260 + 0x002b) * 4 && SDMA0_QUEUE0_PREEMPT == (0x1260 + 0x00b0) * 4
		&& GRBM_SOFT_RESET_SDMA0 == 1u << 23;
	check(gc, "step 10 RUN_SDMA_RESET: the S8 SDMA registers + SDMA0_FREEZE + SDMA0_QUEUE0_PREEMPT + GRBM_SOFT_RESET"
		" (0 or SOFT_RESET_SDMA0 only); no CP, RLC, VM, IH, display or MMHUB register; RUN_RESET takes no SDMA one");
	/* GATE_IH's SMN pair: the index only to the three NBIO IH registers, the data only behind them */
	check(gfx_ih_nbio_allows(PCIE_INDEX2_REG, SMN_BIF_BX1_INTERRUPT_CNTL, 0)
		&& gfx_ih_nbio_allows(PCIE_INDEX2_REG, SMN_BIF_BX1_INTERRUPT_CNTL2, 0)
		&& gfx_ih_nbio_allows(PCIE_INDEX2_REG, SMN_GDC0_BIF_IH_DOORBELL_RANGE, 0)
		&& !gfx_ih_nbio_allows(PCIE_INDEX2_REG, 0x3b10028, 0)
		&& gfx_ih_nbio_allows(PCIE_DATA2_REG, 0x1234, SMN_BIF_BX1_INTERRUPT_CNTL2)
		&& !gfx_ih_nbio_allows(PCIE_DATA2_REG, 0x1234, 0x3b10028)
		&& !gfx_ih_nbio_allows(0x40, SMN_BIF_BX1_INTERRUPT_CNTL, SMN_BIF_BX1_INTERRUPT_CNTL)
		&& gfx_ih_runtime_allows(IH_RB_RPTR) && gfx_ih_runtime_allows(IH_RB_CNTL)
		&& !gfx_ih_runtime_allows(IH_RB_WPTR) && !gfx_ih_runtime_allows(IH_RB_BASE),
		"GATE_IH: PCIE_INDEX2 only to the 3 NBIO IH SMN registers, PCIE_DATA2 only behind them;"
		" run time: IH_RB_RPTR and IH_RB_CNTL only");
}

/*
 * 3.2 IH v6 (gfx_ring.c): IH_RB_CNTL and the enable sequence (spec 6 item 5), the IV decoder
 * (amdgpu_ih_decode_iv_helper), and the ring arithmetic: wptr parse with the overflow bit, the
 * overflow resume point, and pending counts across the wrap.
 */
static void
ih_cases(void)
{
	uint32 c = ih_rb_cntl(0x40610000, IH_RING_BYTES, true);
	uint32 e = c | IH_RB_ENABLE;
	check(c == 0xc0310120 && ih_rb_cntl(0x40610000, IH_RING_BYTES, false) == 0xc0110120
		&& (e & ~IH_OVERFLOW_CLEAR) == 0x40310121 && (e | IH_OVERFLOW_CLEAR) == 0xc0310121
		&& ((e & ~IH_OVERFLOW_CLEAR) | IH_ENABLE_INTR) == 0x40330121
		&& ih_rb_cntl(0x40330121, IH_RING_BYTES, true) == 0xc0310120,
		"IH_RB_CNTL 256 KiB from the reset value: 0xc0310120 (MSI) / 0xc0110120 (INTx); enable"
		" 0x40310121, 0xc0310121, 0x40330121 (spec 6); an enabled value recomputes to the setup one");
	const uint32 eop[8] = { 0x0000b514, 0x89abcdef, 0x80001234, 0x00050007, 1, 2, 3, 4 };
	const uint32 trap[8] = { 0x8f2a310a, 0, 0x7fffffff, 0xffff, 0, 0, 0, 0xffffffff };
	struct ih_entry a, b;
	ih_decode(eop, &a);
	ih_decode(trap, &b);
	check(a.client == IH_CLIENT_GRBM_CP && a.src == IH_SRC_CP_EOP && a.ring == 0 && a.vmid == 0
		&& !a.vmid_src && a.ts == 0x123489abcdefull && a.ts_src && a.pasid == 7 && a.node == 5
		&& a.data[0] == 1 && a.data[3] == 4 && b.client == IH_CLIENT_GFX && b.src == IH_SRC_SDMA_TRAP
		&& b.ring == 0x2a && b.vmid == 0xf && b.vmid_src && b.ts == 0xffff00000000ull && !b.ts_src
		&& b.pasid == 0xffff && b.node == 0 && b.data[3] == 0xffffffff,
		"IV decode: client/src/ring/vmid/vmid_src from dw0, 48-bit timestamp + src bit, pasid, node,"
		" src_data[4]");
	bool of;
	uint32 w0 = ih_wptr(0x3ffe1, IH_RING_BYTES, &of);
	bool of0 = of;
	uint32 w1 = ih_wptr(0x40020, IH_RING_BYTES, &of);
	bool of1 = of;
	uint32 w2 = ih_wptr(0x80040, IH_RING_BYTES, &of);
	check(w0 == 0x3ffe0 && of0 && w1 == 0x20 && !of1 && w2 == 0x40 && !of,
		"IH wptr: RB_OVERFLOW (bit 0) split off; RB_LEFT_NONE / RB_MAY_OVERFLOW masked by the ring size");
	check(ih_overflow_rptr(0x3ffe0, IH_RING_BYTES) == 0 && ih_overflow_rptr(0x100, IH_RING_BYTES) == 0x120,
		"IH overflow: resume at wptr + 32, wrapping at 256 KiB");
	check(ih_pending(0x3ffe0, 0x20, IH_RING_BYTES) == 2 && ih_pending(0x40, 0x40, IH_RING_BYTES) == 0
		&& ih_pending(0x20, 0, IH_RING_BYTES) == IH_RING_BYTES / 32 - 1
		&& ih_pending(0, 0x3ffe0, IH_RING_BYTES) == IH_RING_BYTES / 32 - 1,
		"IH pending: across the wrap, empty, and a full ring (one slot short)");
	const char* why;
	check(gfx_layout[GFX_SLOT_IH_RING].off % 256 == 0 && gfx_layout[GFX_SLOT_IH_RING].size == IH_RING_BYTES
		&& WB_IH_WPTR % 4 == 0 && WB_IH_WPTR + 4 <= WB_USED && gfx_layout_ok(0x197000, 4u << 20, &why),
		"IH ring 256 KiB, base 256-byte aligned, wptr write-back slot in the write-back page");
}

/*
 * Phase 3.4 step 1 (docs/3D-KERNEL-INTERFACE.md 3.2, 4.1, 8): the gpu3d headers compile on the host
 * (their _Static_asserts hold the stated sizes), every opcode is distinct and inside its range, and
 * none is a radeon_dcn graphics-node op (rdcn_ioctl.h, the VESA ops END + 1..3).
 */
static void
gpu3d_header_cases(void)
{
	static const uint32 kOps[] = { GPU3D_GET_INFO, GPU3D_CLIENT_INIT, GPU3D_CONTEXT_CREATE,
		GPU3D_CONTEXT_DESTROY, GPU3D_CONTEXT_QUERY_STATE, GPU3D_CONTEXT_GET_FENCE, GPU3D_BO_CREATE,
		GPU3D_BO_CLOSE, GPU3D_BO_MAP, GPU3D_BO_UNMAP, GPU3D_BO_IMPORT_AREA, GPU3D_BO_EXPORT,
		GPU3D_BO_IMPORT, GPU3D_BO_QUERY, GPU3D_BO_CPU_ACCESS, GPU3D_BO_WAIT_IDLE, GPU3D_FENCE_CREATE,
		GPU3D_FENCE_DESTROY, GPU3D_FENCE_SIGNAL, GPU3D_FENCE_WAIT, GPU3D_FENCE_QUERY, GPU3D_FENCE_RESET,
		GPU3D_FENCE_TRANSFER, GPU3D_FENCE_EXPORT, GPU3D_FENCE_IMPORT, GPU3D_SUBMIT,
		GPU3D_AMDGPU_INFO, GPU3D_AMDGPU_VA_OP, GPU3D_AMDGPU_BO_METADATA };
	static const uint32 kRdcn[] = { B_DEVICE_OP_CODES_END + 1, B_DEVICE_OP_CODES_END + 2,
		B_DEVICE_OP_CODES_END + 3, RDCN_GET_RETRACE_SEM, RDCN_GET_MODES, RDCN_SET_MODE,
		RDCN_CURSOR_SET, RDCN_CURSOR_MOVE, RDCN_CURSOR_RESET };
	const uint32 n = sizeof(kOps) / sizeof(kOps[0]);
	bool ok = GPU3D_OP_BASE == 34575 && GPU3D_SUBMIT == GPU3D_OP_BASE + 25 && n == 29;
	for (uint32 i = 0; i < n; i++) {
		ok &= i < 26 ? kOps[i] >= GPU3D_OP_BASE && kOps[i] < GPU3D_OP_AMDGPU
			: kOps[i] >= GPU3D_OP_AMDGPU && kOps[i] < GPU3D_OP_VIRTGPU;
		for (uint32 k = 0; k < i; k++)
			ok &= kOps[k] != kOps[i];
		for (size_t k = 0; k < sizeof(kRdcn) / sizeof(kRdcn[0]); k++)
			ok &= kRdcn[k] != kOps[i];
	}
	check(ok, "gpu3d opcodes: 26 common in [END + 0x6000, + 0x100), 3 amdgpu in [+ 0x100, + 0x200),"
		" all distinct, none a graphics-node (rdcn_ioctl.h / VESA) op");
	check(sizeof(struct gpu3d_info) == 128 && sizeof(struct gpu3d_client_init) == 48
		&& sizeof(struct gpu3d_submit) == 80 && sizeof(struct gpu3d_bo_create) == 40
		&& sizeof(struct gpu3d_fence_wait) == 40 && sizeof(struct gpu3d_amdgpu_info) == 48
		&& sizeof(struct gpu3d_amdgpu_va_op) == 56 && sizeof(struct gpu3d_amdgpu_bo_metadata) == 288
		&& offsetof(struct gpu3d_info, features) == 16 && offsetof(struct gpu3d_info, reserved) == 96
		&& offsetof(struct gpu3d_submit, point) == 64 && offsetof(struct gpu3d_bo_create, address) == 32,
		"gpu3d struct sizes as stated (spec 3.2, 4.1; every size also a _Static_assert in the headers)");
}

/*
 * Phase 3.4 step 3 (gpu3d_ring.c, gfx_ring.c): ring space against the engine's read pointer in
 * both write-back forms, emit across the end of the ring, the wrap-safe 32-bit fence compare,
 * RELEASE_MEM with the 64-bit seq, the two job frames, and the run-time allow-lists.
 */
static void
gpu3d_ring_cases(void)
{
	static uint32 mem[64];
	struct gpu3d_ring r = { .buf = mem, .dwords = 64, .wptr = 0x1000000038ull, .seq = 0 };
	bool ok = gpu3d_ring_space(&r, 0x38) == 63 && gpu3d_ring_space(&r, 0x1000000038ull) == 63
		&& gpu3d_ring_space(&r, 0x38 + 1) == 0 && gpu3d_ring_space(&r, 0x18) == 31
		&& gpu3d_ring_space(&r, 0x1000000018ull) == 31;
	uint32 p[300], q[300];
	for (uint32 i = 0; i < 16; i++)
		p[i] = 0x100 + i;
	gpu3d_ring_emit(&r, p, 16);
	ok &= r.wptr == 0x1000000048ull && mem[0x38] == 0x100 && mem[0x3f] == 0x107 && mem[0] == 0x108
		&& mem[7] == 0x10f && gpu3d_ring_space(&r, 0x38) == 47;
	check(ok, "gpu3d ring: space with rptr modulo the ring (CP) or monotonic (SDMA), one dword kept"
		" free, emit wraps at the ring end, 64-bit wptr");
	check(gpu3d_seq32_passed(5, 5) && gpu3d_seq32_passed(6, 5) && !gpu3d_seq32_passed(4, 5)
		&& gpu3d_seq32_passed(2, 0xfffffffeull) && gpu3d_seq32_passed(0, 0x1ffffffffull)
		&& !gpu3d_seq32_passed(0xffffffff, 0x100000000ull) && gpu3d_seq32_passed(0x10, 0x100000005ull)
		&& !gpu3d_seq32_passed(0x80000005, 5),
		"gpu3d seq32: equal and later pass, earlier not, across the 2^32 wrap both ways");
	uint32 n = pm4_release_mem64(p, 0x8004a03018ull, 0x123456789ull, false);
	ok = n == 8 && p[0] == 0xc0064900 && p[1] == 0x06603514 && p[2] == 0x40000000 && p[3] == 0x04a03018
		&& p[4] == 0x80 && p[5] == 0x23456789 && p[6] == 1 && p[7] == 0;
	n = pm4_release_mem64(p, 0x8004a03018ull, 0xffffffffull, true);
	ok &= p[2] == 0x42000000 && p[5] == 0xffffffff && p[6] == 0;
	check(ok, "PM4 RELEASE_MEM64: DATA_SEL 2 (0x40000000, | INT_SEL 2 0x42000000), seq lo, seq hi");
	ok = true;
	for (uint64 w = 0x900; w < 0x900 + 512; w += 37) {
		n = gpu3d_gfx_job(p, w, 0x8004a08020ull, 5, 0x8004a03018ull, 0x100000001ull);
		ok &= (w + n) % 256 == 0 && n <= 256 && n >= 12 && p[0] == 0xc0023f00 && p[1] == 0x04a08020
			&& p[3] == 5 && p[4] == 0xc0064900 && p[6] == 0x40000000 && p[9] == 1 && p[10] == 1;
		n = gpu3d_sdma_job(q, w, 0x8004a09020ull, 8, 0x8004a03040ull, 0x100000007ull);
		ok &= (w + n) % 16 == 0 && n <= 32;
		uint32 f = 0;
		while (f < n && q[f] != 0x00030005)
			f++;
		ok &= f + 3 < n && q[f + 1] == 0x04a03040 && q[f + 3] == 7 && q[f - 6] == 4
			&& (w + f) % 8 == 0;
	}
	check(ok, "gpu3d jobs: gfx INDIRECT_BUFFER + RELEASE_MEM64 padded to 256 dwords; SDMA INDIRECT"
		" ending on 8 dwords + FENCE (low 32 bits) padded to 16");
	ok = gfx_run_allows(CP_RB0_WPTR) && gfx_run_allows(CP_RB0_WPTR_HI) && gfx_run_allows(SDMA0_QUEUE0_RB_WPTR)
		&& gfx_run_allows(SDMA0_QUEUE0_RB_WPTR_HI);
	uint32 hits = 0;
	for (uint32 b = 0; b < 0x80000; b += 4)
		hits += gfx_run_allows(b) + gfx_ih_runtime_allows(b);
	ok &= hits == 6 && !gfx_run_allows(IH_RB_RPTR) && !gfx_ih_runtime_allows(CP_RB0_WPTR)
		&& !gfx_run_allows(CP_RB0_BASE) && !gfx_run_allows(CP_ME_CNTL) && !gfx_run_allows(SDMA0_QUEUE0_RB_CNTL);
	check(ok, "run-time allow-lists: RUN_GFX CP_RB0_WPTR/HI + SDMA0 queue 0 RB_WPTR/HI, RUN_IH"
		" IH_RB_RPTR/CNTL; 6 of the 128 Ki BAR5 dwords, the classes disjoint");
}

/*
 * Phase 3.4 step 4 (gpu3d_fence.c): the semantics table of docs/3D-KERNEL-INTERFACE.md 3.3 and the
 * step-4 exit test: out-of-order completion exposes the contiguous prefix, binary replace/capture,
 * transfer, wait-before-submit, monotonic signal rejection; and no object outlives its references.
 */
static void
fence_fn(struct g3_node* n)
{
	(*(int*)n->arg)++;
}

static void
gpu3d_fence_cases(void)
{
	int32 live0 = g3_live;
	struct g3_sp *a = NULL, *b = NULL, *c = NULL;
	struct g3_node n1, n2, n3;
	int w1 = 0, w2 = 0, w3 = 0;
	struct g3_fence* t = g3_fence_new(true, false, 0);
	bool ok = g3_sp_queue(t, 1, &a) == B_OK && g3_sp_queue(t, 2, &b) == B_OK && g3_sp_queue(t, 3, &c) == B_OK
		&& g3_query(t, true) == 3 && g3_query(t, false) == 0
		&& g3_node_add(&n1, t, 1, false, fence_fn, &w1) == B_OK && g3_node_add(&n2, t, 3, false, fence_fn, &w2) == B_OK
		&& !n1.ready && !n2.ready;
	g3_sp_complete(c);
	ok &= g3_query(t, false) == 0 && w1 == 0 && w2 == 0;
	g3_sp_complete(a);
	ok &= g3_query(t, false) == 1 && w1 == 1 && w2 == 0;
	g3_sp_complete(b);
	ok &= g3_query(t, false) == 3 && w1 == 1 && w2 == 1 && n2.ready;
	g3_node_del(&n1);
	g3_node_del(&n2);
	g3_sp_put(a);
	g3_sp_put(b);
	g3_sp_put(c);
	check(ok, "gpu3d fence timeline: points 1, 2, 3 queued and completed 3, 1, 2 expose 0, 1, 3 (the contiguous"
		" prefix); the waiters on 1 and 3 wake exactly then, once each");

	ok = g3_signal(t, 3) == B_BAD_VALUE && g3_signal(t, 2) == B_BAD_VALUE && g3_signal(t, 5) == B_OK
		&& g3_query(t, false) == 5 && g3_query(t, true) == 5 && g3_sp_queue(t, 5, &a) == B_BAD_VALUE
		&& g3_reset(t) == B_BAD_VALUE;
	ok &= g3_sp_queue(t, 6, &a) == B_OK && g3_signal(t, 8) == B_OK && g3_query(t, false) == 5
		&& g3_query(t, true) == 8;
	g3_sp_complete(a);
	g3_sp_put(a);
	ok &= g3_query(t, false) == 8;
	check(ok, "gpu3d fence monotonic: a signal or queue at or below the last queued point is B_BAD_VALUE; a CPU"
		" signal above a pending point shows only once that point completes; no reset of a timeline");

	w1 = w2 = 0;
	ok = g3_node_add(&n1, t, 9, false, fence_fn, &w1) == B_BAD_VALUE
		&& g3_node_add(&n1, t, 9, true, fence_fn, &w1) == B_OK && !n1.ready
		&& g3_node_add(&n3, t, 8, false, fence_fn, &w3) == B_OK && n3.ready && w3 == 0;
	ok &= g3_sp_queue(t, 9, &a) == B_OK && w1 == 0;
	g3_sp_complete(a);
	ok &= w1 == 1 && n1.ready && w3 == 0;
	g3_sp_put(a);
	g3_node_del(&n1);
	g3_node_del(&n3);
	struct g3_fence* bn = g3_fence_new(false, false, 0);
	ok &= g3_query(bn, false) == 0 && g3_query(bn, true) == 0
		&& g3_node_add(&n2, bn, 0, false, fence_fn, &w2) == B_BAD_VALUE
		&& g3_node_add(&n2, bn, 0, true, fence_fn, &w2) == B_OK && !n2.ready && n2.cap == NULL
		&& g3_node_add(&n3, bn, 1, true, fence_fn, &w3) == B_BAD_VALUE;
	ok &= g3_sp_queue(bn, 0, &a) == B_OK && n2.cap == a && !n2.ready && g3_query(bn, true) == 1
		&& g3_query(bn, false) == 0;
	g3_sp_complete(a);
	ok &= n2.ready && w2 == 1 && g3_query(bn, false) == 1;
	g3_sp_put(a);
	g3_node_del(&n2);
	check(ok, "gpu3d fence wait-before-submit: a point above the last queued (or a binary without payload) is"
		" B_BAD_VALUE unless WAIT_FOR_SUBMIT, which waits for the point / captures the next payload; a binary"
		" point other than 0 is B_BAD_VALUE; a satisfied wait is ready at once without a callback");

	w1 = w2 = w3 = 0;
	ok = g3_reset(bn) == B_OK && g3_query(bn, true) == 0 && g3_sp_queue(bn, 0, &a) == B_OK
		&& g3_node_add(&n1, bn, 0, false, fence_fn, &w1) == B_OK && n1.cap == a
		&& g3_sp_queue(bn, 0, &b) == B_OK && g3_node_add(&n2, bn, 0, false, fence_fn, &w2) == B_OK && n2.cap == b;
	g3_sp_complete(b);
	ok &= n2.ready && w2 == 1 && !n1.ready && w1 == 0 && g3_query(bn, false) == 1;
	ok &= g3_reset(bn) == B_OK && g3_query(bn, false) == 0;
	g3_sp_complete(a);	/* the replaced and reset payload still wakes the wait that captured it */
	ok &= n1.ready && w1 == 1;
	g3_node_del(&n1);
	g3_node_del(&n2);
	g3_sp_put(a);
	g3_sp_put(b);
	struct g3_fence* sg = g3_fence_new(false, true, 0);
	ok &= g3_query(sg, false) == 1 && g3_node_add(&n3, sg, 0, false, fence_fn, &w3) == B_OK && n3.ready;
	g3_node_del(&n3);
	check(ok, "gpu3d fence binary: a queued signal replaces the payload, a wait captures the payload present"
		" when it registers (A then B: B completes -> only B's waiter; reset; A completes -> A's waiter);"
		" SIGNALED creates a signaled payload");

	struct g3_fence* d1 = g3_fence_new(false, false, 0);
	struct g3_fence* d2 = g3_fence_new(true, false, 2);
	ok = g3_transfer(NULL, d1, 0, t, 7) == B_OK && g3_query(d1, false) == 1	/* src already past 7 */
		&& g3_transfer(NULL, d1, 0, t, 10) == B_BAD_VALUE && g3_transfer(NULL, d2, 2, t, 1) == B_BAD_VALUE
		&& g3_transfer(NULL, d1, 1, t, 1) == B_BAD_VALUE;
	ok &= g3_sp_queue(t, 12, &a) == B_OK && g3_transfer(NULL, d2, 4, t, 11) == B_OK
		&& g3_query(d2, true) == 4 && g3_query(d2, false) == 2;
	g3_sp_complete(a);
	ok &= g3_query(d2, false) == 4;
	g3_sp_put(a);
	ok &= g3_reset(bn) == B_OK && g3_sp_queue(bn, 0, &b) == B_OK && g3_transfer(NULL, bn, 0, bn, 0) == B_OK
		&& g3_query(bn, false) == 0 && bn->payload != b;
	g3_sp_complete(b);	/* the self-transfer waited on the old payload, not on itself */
	ok &= g3_query(bn, false) == 1;
	g3_sp_put(b);
	ok &= g3_sp_queue(bn, 0, &b) == B_OK && g3_transfer(NULL, d2, 6, bn, 0) == B_OK && g3_query(d2, false) == 4;
	g3_sp_complete(b);
	ok &= g3_query(d2, false) == 6;
	g3_sp_put(b);
	check(ok, "gpu3d fence transfer: dst takes src's payload at src_point (done: at once; pending: when it"
		" completes; binary to itself waits on the old payload); unqueued src point, binary point != 0 and a"
		" non-monotone dst point are B_BAD_VALUE");

	/* a handle dropped while a waiter is registered: the waiter's reference keeps it */
	struct g3_fence* dw = g3_fence_new(true, false, 0);
	ok = g3_node_add(&n1, dw, 1, true, fence_fn, &w1) == B_OK;
	int32 live1 = g3_live;
	g3_fence_put(dw);
	ok &= g3_live == live1;
	g3_node_del(&n1);
	ok &= g3_live == live1 - 1;
	g3_fence_put(t);
	g3_fence_put(bn);
	g3_fence_put(sg);
	g3_fence_put(d1);
	g3_fence_put(d2);
	ok &= g3_live == live0;
	check(ok, "gpu3d fence lifetime: destroying the handle under a waiter frees the fence only when the waiter"
		" leaves; every fence, point and transfer node freed at the end");
}

/* the per-client limit on sync points (struct g3_acct): what GPU3D_FENCE_TRANSFER and _SIGNAL run, and SUBMIT's charge */
static void
gpu3d_fence_limit_cases(void)
{
	int32 live0 = g3_live;
	struct g3_acct *ac = calloc(1, sizeof(*ac)), *other = calloc(1, sizeof(*other));
	struct g3_fence* src = g3_fence_new(true, false, 0);
	struct g3_fence* dst = g3_fence_new(true, false, 0);
	struct g3_fence* bin = g3_fence_new(false, false, 0);
	struct g3_sp* p = NULL;
	bool ok = g3_sp_queue(src, 1, &p) == B_OK && ac->n == 0;	/* the pending source: a kernel job's, uncharged */
	uint32 k = 0;
	while (k < G3_CLIENT_POINTS - 1 && g3_transfer(ac, dst, k + 1, src, 1) == B_OK)
		k++;
	ok &= k == G3_CLIENT_POINTS - 1 && ac->n == (int32)k;
	/* room for one: two signals change nothing, one fits (done, but it stays behind the pending points) */
	struct g3_fence* two[2] = { bin, dst };
	uint64 pt[2] = { 0, k + 1 };
	int32 live1 = g3_live;
	ok &= g3_signal_all(ac, two, pt, 2) == B_NO_MEMORY && bin->payload == NULL && dst->last_queued == k
		&& g3_live == live1 && ac->n == (int32)k;
	ok &= g3_signal_all(ac, &two[1], &pt[1], 1) == B_OK && ac->n == G3_CLIENT_POINTS && g3_query(dst, false) == 0;
	live1 = g3_live;
	ok &= g3_transfer(ac, dst, k + 2, src, 1) == B_NO_MEMORY && g3_signal_all(ac, two, pt, 1) == B_NO_MEMORY
		&& !g3_room(ac, 1) && dst->last_queued == k + 1 && bin->payload == NULL && g3_live == live1;
	check(ok, "gpu3d fence limit: a client's transfers from a pending source, and its signals behind them, stop at"
		" G3_CLIENT_POINTS with B_NO_MEMORY and nothing changed; a FENCE_SIGNAL of two with room for one signals none;"
		" a kernel point is not charged");

	ok = g3_signal_all(other, two, pt, 1) == B_OK && other->n == 1;	/* another client is not affected */
	ok &= g3_reset(bin) == B_OK && other->n == 0;	/* a done binary payload counts until it goes */
	g3_fence_put(dst);	/* FENCE_DESTROY releases nothing: the points are still pending */
	ok &= ac->n == G3_CLIENT_POINTS;
	g3_sp_complete(p);
	g3_sp_put(p);
	ok &= ac->n == 0 && g3_transfer(ac, bin, 0, src, 1) == B_OK && ac->n == 1 && g3_query(bin, false) == 1
		&& g3_reset(bin) == B_OK && ac->n == 0;
	check(ok, "gpu3d fence limit: another client's points are its own; destroying the handle releases none; the source's"
		" completion releases all, and the client can create points again");

	/* the client closes first: its account lives until the last of its points is freed */
	ok = g3_sp_queue(src, 2, &p) == B_OK && g3_transfer(ac, bin, 0, src, 2) == B_OK && g3_orphans == 0;
	g3_acct_close(ac);
	g3_acct_close(other);	/* no point left: freed at once */
	ok &= g3_orphans == 1;
	g3_sp_complete(p);
	g3_sp_put(p);
	ok &= g3_query(bin, false) == 1 && g3_orphans == 1;	/* bin's payload is still the closed client's */
	g3_fence_put(bin);
	ok &= g3_orphans == 0;
	g3_fence_put(src);
	ok &= g3_live == live0;
	check(ok, "gpu3d fence limit: a client gone before its points: they complete and free its account with the last one;"
		" nothing left");
}

/* a waiter that notes how deep the stack is when it is called, then unregisters itself and the node in also */
struct deep_w {
	struct g3_node n;
	struct g3_node* also;
	uintptr_t sp;
	int calls;
};

static __attribute__((noinline)) void
deep_fn(struct g3_node* n)
{
	struct deep_w* w = (struct deep_w*)n;
	w->sp = (uintptr_t)__builtin_frame_address(0);
	w->calls++;
	g3_node_del(n);
	if (w->also != NULL)
		g3_node_del(w->also);
}

/* the longest chain of transfers one client can build, timelines and binaries in turn, every handle destroyed as it goes;
 * gone: the client and the source's handle go too, before the source completes (g3_free, then job_end). True: each end's
 * waiter called once, at the same stack depth, nothing left */
static bool
fence_chain(bool gone, bool first_binary)
{
	int32 live0 = g3_live;
	struct g3_acct* ac = calloc(1, sizeof(*ac));
	struct deep_w w[2] = { 0 };
	struct g3_sp* p = NULL;
	bool bin = first_binary, ok = true;
	struct g3_fence* src = g3_fence_new(!bin, false, 0);
	struct g3_fence* f = src;
	ok &= g3_sp_queue(src, bin ? 0 : 1, &p) == B_OK;
	for (uint32 i = 0; i < G3_CLIENT_POINTS && ok; i++) {
		struct g3_fence* d = g3_fence_new(bin, false, 0);
		ok &= g3_transfer(ac, d, bin ? 1 : 0, f, bin ? 0 : 1) == B_OK;
		if (f != src)
			g3_fence_put(f);
		f = d;
		bin = !bin;
		if (i == 0)
			ok &= g3_node_add(&w[0].n, f, bin ? 0 : 1, false, deep_fn, NULL) == B_OK;
	}
	ok &= g3_node_add(&w[1].n, f, bin ? 0 : 1, false, deep_fn, NULL) == B_OK && ac->n == G3_CLIENT_POINTS;
	g3_fence_put(f);
	if (gone) {
		if (first_binary)
			g3_reset(src);
		g3_fence_put(src);
		g3_acct_close(ac);
	}
	g3_sp_complete(p);
	ok &= w[0].calls == 1 && w[1].calls == 1 && w[0].sp - w[1].sp + 512 < 1024 && g3_orphans == 0;
	g3_sp_put(p);
	if (!gone) {
		ok &= ac->n == 0;
		g3_acct_close(ac);
		g3_fence_put(src);
	}
	return ok && g3_live == live0;
}

static void
gpu3d_fence_chain_cases(void)
{
	check(fence_chain(false, false) && fence_chain(false, true), "gpu3d fence chain: G3_CLIENT_POINTS transfers in a row,"
		" timeline and binary in turn, complete from the source at one stack depth, each end's waiter called once before"
		" the call returns");
	check(fence_chain(true, false) && fence_chain(true, true), "gpu3d fence chain: the same with every handle and the client"
		" gone before the source completes; nothing left");

	/* a fan-out whose callbacks unregister themselves and the next node; a chain back into the fence being notified */
	int32 live0 = g3_live;
	struct g3_fence* a = g3_fence_new(true, false, 0);
	struct g3_fence* b = g3_fence_new(true, false, 0);
	struct g3_sp* p = NULL;
	struct deep_w w[5] = { 0 };
	bool ok = g3_sp_queue(a, 1, &p) == B_OK && g3_transfer(NULL, b, 1, a, 1) == B_OK
		&& g3_transfer(NULL, a, 2, b, 1) == B_OK;	/* a 1 -> b 1 -> a 2 */
	for (int i = 0; i < 5; i++)	/* called in this order, but 1 waits for a 2 */
		ok &= g3_node_add(&w[i].n, a, i == 1 ? 2 : 1, false, deep_fn, NULL) == B_OK;
	w[2].also = &w[3].n;	/* the next one */
	g3_sp_complete(p);
	g3_sp_put(p);
	ok &= w[4].calls == 1 && w[3].calls == 0 && w[2].calls == 1 && w[1].calls == 1 && w[0].calls == 1
		&& g3_query(a, false) == 2 && a->ref == 1;
	/* the last reference of a pending point (a binary payload no wait captured, reset): it completes and is freed */
	struct g3_fence* c = g3_fence_new(false, false, 0);
	ok &= g3_sp_queue(c, 0, &p) == B_OK && g3_reset(c) == B_OK && c->ref == 2;
	g3_sp_put(p);
	ok &= c->ref == 1;
	g3_fence_put(a);
	g3_fence_put(b);
	g3_fence_put(c);
	check(ok && g3_live == live0, "gpu3d fence notify: a callback may unregister itself and the next node; a transfer chain"
		" back into the same fence wakes its later point too; a dropped pending point completes");
}

/* a waiter that stays registered (a job's wait), notes when it was called and unregisters the nodes in kill */
struct stay_w {
	struct g3_node n;
	struct g3_node* kill[3];
	int calls, at;
};
static int sStayCalls;

static void
stay_fn(struct g3_node* n)
{
	struct stay_w* w = (struct stay_w*)n;
	w->calls++;
	w->at = ++sStayCalls;
	for (int i = 0; i < 3; i++)
		if (w->kill[i] != NULL)
			g3_node_del(w->kill[i]);
}

/* the shapes of waiters and points whose completion must cost their number, not its square */
enum { W_ONE, W_TWO, W_SELF, W_HOSTILE, W_STAY, W_PAYLOADS, W_N };

/* builds shape k from one pending source, completes it, tears it down. True: all signalled, each waiter called once, no
 * leak; *items: the points completed and waiters woken, *visits: what completing them took (g3_visits) */
static bool
fence_work(int k, uint64* items, uint64* visits)
{
	enum { L = G3_CLIENT_POINTS / 4, J = 16384 };	/* J: 64 jobs x 256 waits */
	int32 live0 = g3_live;
	struct g3_fence* s = g3_fence_new(true, false, 0);
	struct g3_fence* t = g3_fence_new(k != W_SELF && k != W_PAYLOADS, false, 0);
	struct g3_fence* u = g3_fence_new(true, false, 0);
	struct stay_w* w = calloc(J, sizeof(*w));
	struct g3_sp *p = NULL, *q = NULL;
	uint32 links = k == W_HOSTILE || k == W_STAY || k == W_PAYLOADS ? L : G3_CLIENT_POINTS - 1, nw = 0;
	bool ok = w != NULL && g3_sp_queue(s, 1, &p) == B_OK;
	if (k == W_ONE || k == W_STAY || k == W_SELF) {	/* t 1 <- s 1, t i + 1 <- t i; or a binary t <- t */
		ok &= g3_transfer(NULL, t, k == W_SELF ? 0 : 1, s, 1) == B_OK;
		for (uint32 i = 1; ok && i < links; i++)
			ok &= g3_transfer(NULL, t, k == W_SELF ? 0 : i + 1, t, k == W_SELF ? 0 : i) == B_OK;
		*items = 2 * (uint64)links;
	} else if (k == W_TWO) {	/* t 1 <- s 1, u 1 <- t 1, t 2 <- u 1, .. */
		ok &= g3_transfer(NULL, t, 1, s, 1) == B_OK;
		for (uint32 i = 1; ok && i < links; i++)
			ok &= g3_transfer(NULL, i % 2 ? u : t, i / 2 + 1, i % 2 ? t : u, (i + 1) / 2) == B_OK;
		*items = 2 * (uint64)links;
	} else if (k == W_HOSTILE) {	/* a chain of fences, each also signalling t's next point; the rest waits for t's last */
		struct g3_fence* f = s;
		g3_fence_get(f);
		for (uint32 i = 0; ok && i < links; i++) {
			struct g3_fence* d = g3_fence_new(true, false, 0);
			ok &= g3_transfer(NULL, d, 1, f, 1) == B_OK && g3_transfer(NULL, t, i + 1, d, 1) == B_OK;
			g3_fence_put(f);
			f = d;
		}
		g3_fence_put(f);
		ok &= g3_sp_queue(t, links + 1, &q) == B_OK;
		for (uint32 i = 0; ok && i < G3_CLIENT_POINTS - 2 * L; i++)
			ok &= g3_transfer(NULL, u, i + 1, t, links + 1) == B_OK;
		*items = 4 * (uint64)links;	/* completing p wakes none of them */
	} else {	/* payloads of one binary fence, each replaced while a waiter has it and transferred on from s */
		for (uint32 i = 0; ok && i < links; i++)
			ok &= g3_transfer(NULL, t, 0, s, 1) == B_OK
				&& g3_node_add(&w[nw++].n, t, 0, false, stay_fn, NULL) == B_OK;
		*items = 3 * (uint64)links;
	}
	for (uint32 i = 0; ok && i < J && (k == W_HOSTILE || k == W_STAY); i++)	/* W_STAY: ready at the first link, and stay */
		ok &= g3_node_add(&w[nw++].n, t, k == W_STAY ? 1 : links + 1, false, stay_fn, NULL) == B_OK;
	*items += k == W_STAY ? nw : 0;
	uint64 v = g3_visits;
	g3_sp_complete(p);
	*visits = g3_visits - v;
	for (uint32 i = 0; i < nw; i++)
		ok &= w[i].calls == (k == W_HOSTILE ? 0 : 1);
	if (q != NULL) {
		g3_sp_complete(q);
		g3_sp_put(q);
		ok &= g3_query(u, false) == G3_CLIENT_POINTS - 2 * L;
	}
	for (uint32 i = 0; i < nw; i++) {
		ok &= w[i].calls == 1;
		g3_node_del(&w[i].n);
	}
	ok &= g3_query(t, false) == (!t->timeline ? 1 : k == W_TWO ? (links + 1) / 2 : k == W_HOSTILE ? links + 1 : links);
	ok &= t->ref == 1;
	g3_sp_put(p);
	g3_fence_put(s);
	g3_fence_put(t);
	g3_fence_put(u);
	free(w);
	return ok && g3_live == live0;
}

static void
gpu3d_fence_work_cases(void)
{
	static const char* const kShape[W_N] = {
		"G3_CLIENT_POINTS - 1 transfers in a row on one timeline",
		"the same between two timelines in turn",
		"the same on one binary fence (self-transfers)",
		"8192 links, each signalling a timeline 32768 others wait on",
		"8192 links on a timeline with 16384 ready job waits still on it",
		"8192 replaced payloads of one binary fence, a waiter on each"
	};
	bool linear = true;
	for (int k = 0; k < W_N; k++) {
		uint64 items = 0, visits = 0;
		bool ok = fence_work(k, &items, &visits) && visits <= 2 * items;
		say("     %s: %llu nodes looked at for %llu points and waiters%s\n", kShape[k], (unsigned long long)visits,
			(unsigned long long)items, ok ? "" : " (WRONG)");
		linear &= ok;
	}
	check(linear, "gpu3d fence work: completing points costs what is completed and woken, not times what still waits; every"
		" waiter called once, nothing left");

	/* registered out of order, woken in point order; callbacks unregister ready and unready nodes, themselves too */
	int32 live0 = g3_live;
	static const uint64 kPt[8] = { 5, 1, 3, 9, 3, 2, 4, 7 };	/* w[i] waits for kPt[i] */
	struct stay_w w[8] = { 0 }, x[5] = { 0 };
	struct g3_fence* t = g3_fence_new(true, false, 0);
	struct g3_sp *p = NULL, *q = NULL, *r = NULL;
	bool ok = true;
	for (int i = 0; i < 8; i++)
		ok &= g3_node_add(&w[i].n, t, kPt[i], true, stay_fn, NULL) == B_OK && !w[i].n.ready;
	sStayCalls = 0;
	ok &= g3_signal(t, 2) == B_OK && w[1].at == 1 && w[5].at == 2 && sStayCalls == 2;
	w[2].kill[0] = &w[1].n;	/* called at 2 */
	w[2].kill[1] = &w[6].n;	/* due, not called yet */
	w[2].kill[2] = &w[7].n;	/* not ready: 7 */
	w[4].kill[0] = &w[4].n;	/* itself */
	ok &= g3_signal(t, 6) == B_OK && w[2].at == 3 && w[4].at == 4 && w[0].at == 5 && sStayCalls == 5 && w[6].calls == 0;
	ok &= g3_signal(t, 9) == B_OK && w[3].at == 6 && sStayCalls == 6 && w[7].calls == 0;
	g3_node_del(&w[0].n);
	g3_node_del(&w[2].n);
	g3_node_del(&w[3].n);
	g3_node_del(&w[5].n);
	ok &= t->ref == 1;
	g3_fence_put(t);
	/* binary: 0, 1 and 2 wait for the first payload, 3 for the second, 4 (WAIT_FOR_SUBMIT after a reset) for the third */
	struct g3_fence* b = g3_fence_new(false, false, 0);
	ok &= g3_sp_queue(b, 0, &p) == B_OK;
	for (int i = 0; i < 3; i++)
		ok &= g3_node_add(&x[i].n, b, 0, false, stay_fn, NULL) == B_OK;
	ok &= g3_sp_queue(b, 0, &q) == B_OK && g3_node_add(&x[3].n, b, 0, false, stay_fn, NULL) == B_OK && g3_reset(b) == B_OK
		&& g3_node_add(&x[4].n, b, 0, true, stay_fn, NULL) == B_OK && g3_node_add(&w[0].n, b, 0, true, stay_fn, NULL) == B_OK;
	x[0].kill[0] = &x[1].n;	/* due */
	x[0].kill[1] = &x[3].n;	/* not ready: its payload is pending */
	x[0].kill[2] = &x[4].n;	/* no payload yet */
	g3_sp_complete(p);
	ok &= x[0].calls == 1 && x[1].calls == 0 && x[2].calls == 1 && x[3].calls == 0;
	g3_sp_complete(q);
	ok &= g3_sp_queue(b, 0, &r) == B_OK && w[0].n.cap == r;
	g3_sp_complete(r);
	ok &= x[3].calls == 0 && x[4].calls == 0 && w[0].calls == 2;
	g3_node_del(&x[0].n);
	g3_node_del(&x[2].n);
	g3_node_del(&w[0].n);
	g3_sp_put(p);
	g3_sp_put(q);
	g3_sp_put(r);
	ok &= b->ref == 1;
	g3_fence_put(b);
	check(ok && g3_live == live0, "gpu3d fence order: waiters registered out of point order wake in point order, each at its"
		" point; a callback may unregister called, due and unready nodes and itself, on a timeline and on a binary");
}

/* the brute-force first fit: the lowest page index, a multiple of align, starting n free pages */
static int64
heap_ref(const uint8* own, uint32 pages, uint32 n, uint32 align)
{
	for (uint32 i = 0; i + n <= pages; i += align) {
		uint32 k = 0;
		while (k < n && own[i + k] == 0)
			k++;
		if (k == n)
			return i;
	}
	return -1;
}

/* Phase 3.4 step 5 (gpu3d_heap.c): the allocator fuzz of the step-5 exit test */
static void
gpu3d_heap_cases(void)
{
	enum { P = 2048, MAXA = 400 };
	static uint8 own[P];
	static struct { uint32 first, n; } al[MAXA];
	struct gpu3d_heap h;
	uint32 na = 0, used = 0, fails = 0, allocs = 0, rng = 0x1234567;
	bool ok = gpu3d_heap_init(&h, P);
	memset(own, 0, sizeof(own));
	for (int it = 0; it < 40000 && ok; it++) {
		rng = rng * 1103515245u + 12345u;
		uint32 r = rng >> 4;
		if (na < MAXA && (na == 0 || r % 5 < 3)) {
			uint32 n = r % 13 == 0 ? 1 + (r >> 8) % 600 : 1 + (r >> 8) % 20, align = 1u << (r >> 16) % 6;
			int64 f = gpu3d_heap_alloc(&h, n, align);
			ok &= f == heap_ref(own, P, n, align);	/* first fit, and -1 only when no run exists */
			if (f < 0) {
				fails++;
				continue;
			}
			for (uint32 k = 0; k < n; k++)
				own[f + k] = 1;
			al[na].first = (uint32)f;
			al[na++].n = n;
			used += n;
			allocs++;
		} else {
			uint32 i = r % na;
			ok &= gpu3d_heap_free(&h, al[i].first, al[i].n) && !gpu3d_heap_free(&h, al[i].first, al[i].n);
			for (uint32 k = 0; k < al[i].n; k++)
				own[al[i].first + k] = 0;
			used -= al[i].n;
			al[i] = al[--na];
		}
		ok &= h.used == used;
	}
	while (ok && na > 0) {
		na--;
		ok &= gpu3d_heap_free(&h, al[na].first, al[na].n);
	}
	ok &= h.used == 0 && gpu3d_heap_alloc(&h, P, 1) == 0 && gpu3d_heap_alloc(&h, 1, 1) == -1
		&& gpu3d_heap_free(&h, 0, P) && !gpu3d_heap_free(&h, 0, 1) && !gpu3d_heap_free(&h, P - 1, 2);
	gpu3d_heap_fini(&h);
	check(ok && allocs > 10000 && fails > 50, "gpu3d heap fuzz: 40000 random alloc/free (1-600 pages,"
		" alignment 1-32) against a brute-force first fit: same run every time, -1 only without a free run, no"
		" overlap, used count exact, double free refused; all freed: the whole heap is one run again");
	ok = gpu3d_heap_init(&h, 100);
	int64 x = gpu3d_heap_alloc(&h, 10, 1), y = gpu3d_heap_alloc(&h, 10, 1), z = gpu3d_heap_alloc(&h, 10, 1);
	ok &= x == 0 && y == 10 && z == 20 && gpu3d_heap_free(&h, 10, 10) && gpu3d_heap_alloc(&h, 11, 1) == 30
		&& gpu3d_heap_alloc(&h, 10, 1) == 10 && gpu3d_heap_alloc(&h, 8, 16) == 48
		&& gpu3d_heap_alloc(&h, 60, 1) == -1 && gpu3d_heap_alloc(&h, 0, 1) == -1
		&& gpu3d_heap_alloc(&h, 1, 3) == -1;
	gpu3d_heap_fini(&h);
	check(ok, "gpu3d heap: contiguous first fit (a freed hole is reused by a run that fits, a bigger run goes"
		" past it), alignment honoured, no run -> -1, size 0 and a non-power-of-two alignment refused");
	ok = g3_fits(4096, 4096, 8192) && !g3_fits(4096, 8192, 8192) && g3_fits(0, 0, 0) && !g3_fits(8192, 0, 4096)
		&& !g3_fits(4096, ~4095ull, 8192) && !g3_fits(8192, ~4095ull, 1ull << 40);	/* these two sums wrap to 0, 4096 */
	check(ok, "gpu3d caps: used + size against a cap; a size near 2^64 does not wrap under it");
	{	/* the page-table pool, 4 tables per team: two clients of team 7, one of team 9 */
		int32 own[16] = { 0 };
		int64 t[4];
		gpu3d_heap_init(&h, 16);
		ok = true;
		for (int i = 0; i < 4; i++)
			ok &= (t[i] = g3_pool_get(&h, own, 7, 4)) == i;
		ok &= g3_pool_get(&h, own, 7, 4) == -1 && h.used == 4 && g3_pool_get(&h, own, 9, 4) == 4;
		g3_pool_put(&h, own, (uint32)t[1]);	/* whichever client gave it back */
		ok &= g3_pool_get(&h, own, 7, 4) == 1 && g3_pool_get(&h, own, 7, 4) == -1 && h.used == 5;
		for (int i = 0; i < 5; i++)
			g3_pool_put(&h, own, i);
		ok &= h.used == 0 && g3_pool_get(&h, own, 7, 4) == 0;
		gpu3d_heap_fini(&h);
		check(ok, "gpu3d page-table pool: the cap is a team's over all its clients, another team still gets tables, a"
			" freed table comes back to the team");
	}
	/* K2: the client cap counts every BO the client keeps alive. Cap 10 pages, 4-page BOs: map-then-close
	 * (the handle goes, the mapping stays) must not free the charge; the third BO is refused */
	{
		struct g3_charge* bo[3] = { NULL, NULL, NULL };
		int cl = 0, other = 0;
		uint64 used = 0, used2 = 0, cap = 10;
		bool k = g3_charge_get(&bo[0], &cl, 4, &used, cap)	/* handle */
			&& g3_charge_get(&bo[0], &cl, 4, &used, UINT64_MAX) && used == 4;	/* VM mapping: no new charge */
		g3_charge_put(&bo[0], &cl, 4, &used);	/* BO_CLOSE: the mapping keeps it */
		k &= used == 4 && g3_charge_get(&bo[1], &cl, 4, &used, cap) && g3_charge_get(&bo[1], &cl, 4, &used,
			UINT64_MAX);
		g3_charge_put(&bo[1], &cl, 4, &used);
		k &= used == 8 && !g3_charge_get(&bo[2], &cl, 4, &used, cap) && bo[2] == NULL && used == 8;
		k &= g3_charge_get(&bo[0], &other, 4, &used2, cap) && used2 == 4;	/* an importer pays too */
		g3_charge_put(&bo[0], &other, 4, &used2);
		g3_charge_put(&bo[0], &cl, 4, &used);	/* the mapping goes: the charge returns */
		g3_charge_put(&bo[0], &cl, 4, &used);	/* no charge left: no-op */
		k &= used == 4 && used2 == 0 && bo[0] == NULL && g3_charge_get(&bo[2], &cl, 4, &used, cap) && used == 8;
		g3_charge_put(&bo[1], &cl, 4, &used);
		g3_charge_put(&bo[2], &cl, 4, &used);
		k &= used == 0 && bo[1] == NULL && bo[2] == NULL;
		check(k, "gpu3d client caps (K2): a mapped BO stays charged after its handle closed, map-then-close"
			" past the cap is refused, the charge returns with the last reference, an importer is charged too");
	}
	/* handle slots: always the lowest free one (the old table scan's handle values), against a brute-force model */
	{
		static struct g3_slots s;
		static bool m[G3_SLOTS];
		bool k = true;
		for (int i = 0; i < G3_SLOTS; i++)
			k &= g3_slot_get(&s) == i && (m[i] = true);
		k &= g3_slot_get(&s) == -1;
		g3_slot_put(&s, 4095);
		g3_slot_put(&s, 100);
		g3_slot_put(&s, 4);
		k &= g3_slot_get(&s) == 4 && g3_slot_get(&s) == 100 && g3_slot_get(&s) == 4095 && g3_slot_get(&s) == -1;
		srand(7);
		for (int r = 0; r < 200000 && k; r++) {
			int i = rand() % G3_SLOTS;
			if (m[i] && rand() % 2) {
				g3_slot_put(&s, (uint32)i);
				m[i] = false;
			} else {
				int lo = 0;
				while (lo < G3_SLOTS && m[lo])
					lo++;
				int32 g = g3_slot_get(&s);
				k &= g == (lo < G3_SLOTS ? lo : -1);
				if (g >= 0)
					m[g] = true;
			}
		}
		check(k, "gpu3d handle slots: 4096 in order, the 4097th refused, freed slots come back lowest first,"
			" 200000 random get/put against a scan");
	}
	uint32 p[256];
	ok = true;
	for (uint64 w = 0x900; w < 0x900 + 512; w += 37) {
		uint32 n = gpu3d_gfx_kjob(p, w, 0x8010000000ull, 0xdeadbeef, 0x8004a03018ull, 0x100000002ull, true);
		ok &= (w + n) % 256 == 0 && n <= 256 && p[0] == 0xc0033700 && p[2] == 0x10000000 && p[3] == 0x80
			&& p[4] == 0xdeadbeef && p[5] == 0xc0064900 && p[7] == 0x42000000 && p[10] == 2 && p[11] == 1;
		gpu3d_gfx_kjob(p, w, 0x8010000000ull, 1, 0x8004a03018ull, 3, false);
		ok &= p[7] == 0x40000000;
	}
	check(ok, "gpu3d kernel job: WRITE_DATA in the ring + RELEASE_MEM64 (INT_SEL 2 on request, else 0)"
		" padded to 256 dwords");
}

/*
 * Phase 3.4 step 6 (gpu3d_vm.c): the PTE/PDE encoder against hand-computed vectors (gmc_v11_0.c:418-447
 * bit layout), the VA range rules, the 4-level table build checked entry by entry and by the walker,
 * map / overlap / replace (split) / unmap / clear with the BO references, failure without side
 * effects, teardown; the VMID manager; the ring frame of a VM job.
 */
#define VM_PAGES	32
#define VM_BASE		0x770000000ull	/* table PAs: the pool alias */
static uint64 sVmMem[VM_PAGES][512];
static bool sVmUsed[VM_PAGES];
static int sVmAllocs, sVmFrees, sVmCap;
struct tbo { uint64 pa; bool system; int ref; };

static uint64*
t_table(void* ctx, uint64 pa)
{
	return sVmMem[(pa - VM_BASE) / 4096];
}

static uint64
t_alloc(void* ctx)
{
	for (int i = 0; i < VM_PAGES && sVmAllocs - sVmFrees < sVmCap; i++)
		if (!sVmUsed[i]) {
			sVmUsed[i] = true;
			memset(sVmMem[i], 0, 4096);
			sVmAllocs++;
			return VM_BASE + (uint64)i * 4096;
		}
	return 0;
}

static void
t_free(void* ctx, uint64 pa)
{
	sVmUsed[(pa - VM_BASE) / 4096] = false;
	sVmFrees++;
}

static uint64
t_pte(void* ctx, void* bo, uint64 off, uint32 flags)
{
	struct tbo* b = bo;	/* system pages scattered (3 pages apart), device pages contiguous */
	return gpu3d_pte(b->pa + (b->system ? off * 3 : off), flags, b->system, false);
}

static void
t_ref(void* ctx, void* bo, int d)
{
	((struct tbo*)bo)->ref += d;
}

static void
gpu3d_vm_cases(void)
{
	const uint32 R = GPU3D_AMDGPU_VM_PAGE_READABLE, W = GPU3D_AMDGPU_VM_PAGE_WRITEABLE,
		X = GPU3D_AMDGPU_VM_PAGE_EXECUTABLE;
	bool ok = gpu3d_pte(0x770003000ull, R | W | X, false, false) == 0x0000000770003071ull
		&& gpu3d_pte(0x12345000ull, R | W, true, false) == 0x0000000012345067ull
		&& gpu3d_pte(0x12345000ull, R | W, true, true) == 0x0003000012345067ull
		&& gpu3d_pte(0x770003000ull, R | GPU3D_AMDGPU_VM_MTYPE_WC, false, false) == 0x0001000770003021ull
		&& gpu3d_pte(0x770003000ull, R | GPU3D_AMDGPU_VM_MTYPE_CC, false, false) == 0x0002000770003021ull
		&& gpu3d_pte(0x770003000ull, R | GPU3D_AMDGPU_VM_MTYPE_UC, false, false) == 0x0003000770003021ull
		&& gpu3d_pte(0x770003000ull, R | GPU3D_AMDGPU_VM_MTYPE_RW, false, false) == 0x0000000770003021ull
		&& gpu3d_pte(0x770003000ull, R | GPU3D_AMDGPU_VM_MTYPE_NC, false, false) == 0x0000000770003021ull
		&& gpu3d_pte(0xabcdef123456fffull, GPU3D_AMDGPU_VM_PAGE_NOALLOC, false, false) == 0x0400def123456001ull
		&& gpu3d_pte_prt() == 0x0088000000000006ull && gpu3d_pde(0x770001000ull) == 0x770001001ull
		&& gpu3d_pde(0x123400770001fffull) == 0x400770001fc1ull;
	check(ok, "gpu3d VM encoder: PTE valid|exec|read|write 0x770003071, system|snooped 0x12345067, coherent"
		" MTYPE UC (3 << 48), WC 1, CC 2, RW and NC 0, NOALLOC bit 58, address 47:12; PRT 0x0088000000000006;"
		" PDE address 47:6 | valid");
	uint64 v48 = 0;
	ok = gpu3d_va_check(0x10000, 4096, &v48) == B_OK && v48 == 0x10000
		&& gpu3d_va_check(0xf000, 4096, &v48) == B_NOT_ALLOWED && gpu3d_va_check(0x10800, 4096, &v48) == B_BAD_VALUE
		&& gpu3d_va_check(0x10000, 0, &v48) == B_BAD_VALUE && gpu3d_va_check(0x10000, 100, &v48) == B_BAD_VALUE
		&& gpu3d_va_check(0x800000000000ull, 4096, &v48) == B_BAD_VALUE
		&& gpu3d_va_check(0xffff7ffffffff000ull, 4096, &v48) == B_BAD_VALUE
		&& gpu3d_va_check(0xffff800000100000ull, 4096, &v48) == B_OK && v48 == 0x800000100000ull
		&& gpu3d_va_check(0xffffffffffbef000ull, 4096, &v48) == B_OK && v48 == 0xffffffbef000ull
		&& gpu3d_va_check(0xffffffffffbf0000ull, 4096, &v48) == B_NOT_ALLOWED
		&& gpu3d_va_check(0xffffffffffbef000ull, 8192, &v48) == B_NOT_ALLOWED
		&& gpu3d_va_check(0x10000, ~0xfffull, &v48) == B_NOT_ALLOWED
		&& gpu3d_va_check(0x7ffffffff000ull, 8192, &v48) == B_OK;
	check(ok, "gpu3d VA check: page alignment and size, the 48-bit hole (B_BAD_VALUE), canonical high VAs"
		" masked to 48 bits, the reserved 64 KiB bottom and 0x410000-byte top (B_NOT_ALLOWED)");

	struct gpu3d_vm_ops o = { t_table, t_alloc, t_free, t_pte, t_ref, NULL };
	struct gpu3d_vm vm = { .max = 64 };
	struct tbo A = { 0x790000000ull, false, 0 }, B = { 0x20000000ull, true, 0 };
	sVmCap = VM_PAGES;
	/* MAP A [0x2000, 0x5000) at 0x123456789000: indexes 0x24 / 0xd1 / 0xb3 / 0x189 (hand-split) */
	ok = gpu3d_vm_map(&o, &vm, &A, 0x10000, 0x123456789000ull, 0x2000, 0x3000, R | W | X, false) == B_OK;
	uint64* t0 = sVmMem[0];
	uint64* t1 = sVmMem[1];
	uint64* t2 = sVmMem[2];
	uint64* t3 = sVmMem[3];
	ok &= vm.root == VM_BASE && t0[0x24] == 0x770001001ull && t1[0xd1] == 0x770002001ull
		&& t2[0xb3] == 0x770003001ull && t3[0x188] == 0 && t3[0x189] == 0x790002071ull
		&& t3[0x18a] == 0x790003071ull && t3[0x18b] == 0x790004071ull && t3[0x18c] == 0 && vm.tables == 4
		&& A.ref == 1 && vm.n == 1 && vm.tlb_seq == 1;
	uint64 pte = 0, pa = 0;
	ok &= gpu3d_pt_walk(&o, vm.root, 0x12345678a123ull, &pte, &pa) && pa == 0x790003123ull
		&& pte == 0x790003071ull && !gpu3d_pt_walk(&o, vm.root, 0x12345678c000ull, &pte, &pa) && pte == 0
		&& !gpu3d_pt_walk(&o, vm.root, 0x400000000000ull, &pte, &pa);
	check(ok, "gpu3d VM map: 4 tables (root, PDB1, PDB0, PTB), PDEs = table PA | valid at the hand-computed"
		" indexes, three PTEs = the BO's pages at offset 0x2000 | 0x71, the neighbours 0; the walker"
		" translates 0x12345678a123 -> 0x790003123 and finds 0x12345678c000 and 0x400000000000 unmapped");
	/* an overlap is refused with nothing changed; B in the high half (canonical 0xffff800000100000) */
	ok = gpu3d_vm_map(&o, &vm, &B, 0x4000, 0x12345678b000ull, 0, 0x2000, R, false) == B_BAD_VALUE
		&& vm.n == 1 && B.ref == 0 && vm.tlb_seq == 1
		&& gpu3d_vm_map(&o, &vm, &A, 0x10000, 0x200000ull, 0x1000, 0x10000, R, false) == B_BAD_VALUE
		&& gpu3d_vm_map(&o, &vm, &A, 0x10000, 0x200000ull, 0x800, 0x1000, R, false) == B_BAD_VALUE;
	ok &= gpu3d_vm_map(&o, &vm, &B, 0x4000, 0x800000100000ull, 0, 0x2000, R | W, false) == B_OK
		&& vm.tables == 7 && t0[0x100] == 0x770004001ull && sVmMem[4][0] == 0x770005001ull
		&& sVmMem[5][0] == 0x770006001ull && sVmMem[6][0x100] == 0x20000067ull
		&& sVmMem[6][0x101] == 0x20003067ull && B.ref == 1;
	check(ok, "gpu3d VM map: overlapping MAP, offset + size past the BO and an unaligned offset refused"
		" without side effects; a system BO at 0x800000100000 gets root entry 0x100, three new tables and"
		" per-page SYSTEM|SNOOPED PTEs (0x20000067, 0x20003067)");
	/* REPLACE the middle page of A's mapping with B's page 1 read-only: A splits in two */
	ok = gpu3d_vm_map(&o, &vm, &B, 0x4000, 0x12345678a000ull, 0x1000, 0x1000, R, true) == B_OK
		&& vm.n == 4 && A.ref == 2 && B.ref == 2 && t3[0x189] == 0x790002071ull
		&& t3[0x18a] == 0x20003027ull && t3[0x18b] == 0x790004071ull
		&& gpu3d_pt_walk(&o, vm.root, 0x12345678b010ull, &pte, &pa) && pa == 0x790004010ull
		&& gpu3d_vm_find(&vm, 0x12345678b000ull) != NULL && gpu3d_vm_find(&vm, 0x12345678b000ull)->off == 0x4000
		&& gpu3d_vm_find(&vm, 0x12345678b000ull)->va == 0x12345678b000ull
		&& gpu3d_vm_find(&vm, 0x123456789000ull)->size == 0x1000;
	/* UNMAP: exact start and BO only */
	ok &= gpu3d_vm_unmap(&o, &vm, &A, 0x12345678a000ull) == B_BAD_VALUE
		&& gpu3d_vm_unmap(&o, &vm, &A, 0x123456780000ull) == B_BAD_VALUE
		&& gpu3d_vm_unmap(&o, &vm, &A, 0x123456789000ull) == B_OK && A.ref == 1 && t3[0x189] == 0
		&& gpu3d_vm_unmap(&o, &vm, &A, 0x123456789000ull) == B_BAD_VALUE && vm.n == 3;
	/* CLEAR across B's page and A's tail; then a hole in the middle of B's high mapping */
	ok &= gpu3d_vm_clear(&o, &vm, 0x123456789000ull, 0x3000) == B_OK && A.ref == 0 && B.ref == 1
		&& t3[0x18a] == 0 && t3[0x18b] == 0 && vm.n == 1
		&& gpu3d_vm_map(&o, &vm, &B, 0x4000, 0x800000102000ull, 0x2000, 0x2000, R, false) == B_OK
		&& B.ref == 2 && gpu3d_vm_clear(&o, &vm, 0x800000101000ull, 0x2000) == B_OK && B.ref == 2
		&& vm.n == 2 && sVmMem[6][0x100] == 0x20000067ull && sVmMem[6][0x101] == 0
		&& sVmMem[6][0x102] == 0 && sVmMem[6][0x103] == 0x20009027ull
		&& gpu3d_vm_find(&vm, 0x800000103000ull)->off == 0x3000;
	check(ok, "gpu3d VM replace/unmap/clear: REPLACE of a middle page splits the mapping (A twice, the"
		" tail at offset 0x4000), UNMAP needs the exact start and the BO, CLEAR removes and trims pieces"
		" (references and PTEs follow), a CLEAR across two mappings keeps their outer pages");
	/* failures change nothing: no table (cap), no mapping slot (max) */
	uint64 seq = vm.tlb_seq;
	uint32 nt = vm.tables;
	sVmCap = sVmAllocs - sVmFrees + 1;	/* one more table: the new range needs three */
	ok = gpu3d_vm_map(&o, &vm, &A, 0x10000, 0x400000000000ull, 0, 0x1000, R, false) == B_NO_MEMORY
		&& vm.n == 2 && A.ref == 0 && vm.tlb_seq == seq && vm.tables == nt + 1;
	sVmCap = VM_PAGES;
	vm.max = 2;
	ok &= gpu3d_vm_map(&o, &vm, &A, 0x10000, 0x500000000000ull, 0, 0x1000, R, false) == B_NO_MEMORY
		&& gpu3d_vm_clear(&o, &vm, 0x800000100000ull, 0x1000) == B_OK && vm.n == 1 && B.ref == 1;
	vm.max = 64;
	/* a PRT range: no BO, invalid PTEs */
	ok &= gpu3d_vm_map(&o, &vm, NULL, ~0ull, 0x10000, 0, 0x2000, GPU3D_AMDGPU_VM_PAGE_PRT, false) == B_OK
		&& !gpu3d_pt_walk(&o, vm.root, 0x11000, &pte, &pa) && pte == 0x0088000000000006ull
		&& gpu3d_vm_unmap(&o, &vm, NULL, 0x10000) == B_OK;
	gpu3d_vm_fini(&o, &vm);
	ok &= A.ref == 0 && B.ref == 0 && sVmAllocs == sVmFrees && vm.root == 0 && vm.n == 0;
	check(ok, "gpu3d VM failures and teardown: a map without a table or a mapping slot returns B_NO_MEMORY"
		" with mappings, references and PTEs unchanged; PRT pages are invalid PTE 0x0088000000000006;"
		" fini drops every reference and frees every table");

	struct gpu3d_vmids m;
	memset(&m, 0, sizeof(m));
	int own[17];
	bool bind;
	ok = true;
	for (int i = 1; i <= 15; i++)
		ok &= gpu3d_vmid_get(&m, &own[i], 0, &bind) == (uint32)i && bind;
	ok &= gpu3d_vmid_get(&m, &own[1], 1, &bind) == 1 && !bind;	/* 1 is now the newest */
	ok &= gpu3d_vmid_get(&m, &own[16], 0, &bind) == 2 && bind && m.owner[2] == &own[16];
	ok &= gpu3d_vmid_get(&m, &own[2], 2, &bind) == 3 && bind;	/* lost its VMID: the next LRU */
	gpu3d_vmid_put(&m, &own[5], 5);
	gpu3d_vmid_put(&m, &own[6], 5);	/* not its VMID: no effect */
	ok &= m.owner[5] == NULL && gpu3d_vmid_get(&m, &own[3], 3, &bind) == 5 && bind
		&& gpu3d_vmid_get(&m, &own[3], 5, &bind) == 5 && !bind;
	check(ok, "gpu3d VMIDs: 1-15 handed out once each, a holder keeps its VMID, a 16th owner takes the least"
		" recently used one and its old owner rebinds, a freed VMID is reused, VMID 0 never");
	/* step 7: a stuck VMID (a hung job's) is never handed out, stolen or put */
	memset(&m, 0, sizeof(m));
	ok = gpu3d_vmid_get(&m, &own[1], 0, &bind) == 1 && bind;
	m.stuck = 1u << 1;
	gpu3d_vmid_put(&m, &own[1], 1);
	ok &= m.owner[1] == &own[1];
	for (int i = 2; i <= 15; i++)
		ok &= gpu3d_vmid_get(&m, &own[i], 0, &bind) == (uint32)i;
	uint32 v16 = gpu3d_vmid_get(&m, &own[16], 0, &bind);	/* LRU among 2-15: 2, never 1 */
	ok &= v16 == 2 && m.owner[1] == &own[1];
	m.stuck = 0xfffe;	/* every VMID stuck: none */
	ok &= gpu3d_vmid_get(&m, &own[0], 0, &bind) == 0 && gpu3d_vmid_get(&m, &own[3], 3, &bind) == 3 && !bind;
	/* a free VMID is taken before any owned one, however recently it was used */
	memset(&m, 0, sizeof(m));
	for (int i = 1; i <= 15; i++)
		gpu3d_vmid_get(&m, &own[i], 0, &bind);
	gpu3d_vmid_get(&m, &own[2], 2, &bind);	/* VMID 2 the most recently used */
	gpu3d_vmid_put(&m, &own[2], 2);
	ok &= gpu3d_vmid_get(&m, &own[16], 0, &bind) == 2 && m.owner[3] == &own[3];
	check(ok, "gpu3d VMIDs (step 7): a stuck VMID keeps its owner through a put, is skipped by the free scan"
		" and by the LRU steal; with all 15 stuck get returns 0; a holder keeps its own stuck VMID; a free VMID"
		" is taken before the least recently used owned one");

	uint32 p[300];
	struct gpu3d_vmjob j = { .vmid = 3, .pt_base = 0x770000001ull, .nib = 1, .ib_va = { 0x123456789000ull },
		.ib_dw = { 6 } };
	ok = true;
	for (uint64 w = 0x900; w < 0x900 + 512; w += 37) {
		uint32 n = gpu3d_gfx_vmjob(p, w, &j, 0x8004a03018ull, 0x1ffffffffull, 0x200000000ull);
		ok &= (w + n) % 256 == 0 && n < 46 + 256 && p[0] == 0xc0053c00 && p[1] == 0x113 && p[2] == 0x04a03018
			&& p[3] == 0x80 && p[4] == 0xffffffff && p[5] == ~0u && p[6] == 4
			&& p[7] == 0xc0033700 && p[8] == 0x40100000 && p[9] == 0x2953 + 6 && p[10] == 0 && p[11] == 0x70000001
			&& p[12] == 0xc0033700 && p[14] == 0x2954 + 6 && p[16] == 7
			&& p[17] == 0xc0053c00 && p[18] == 0x143 && p[19] == 0x290b && p[20] == 0x291d
			&& p[21] == 0x00f80008 && p[22] == 8 && p[23] == 0x20 && p[24] == 0xc0004200 && p[25] == 0
			&& p[26] == 0xc0065800 && p[27] == 0 && p[28] == ~0u && p[29] == 0xffffff && p[32] == 0xa
			&& p[33] == 0xc3b1
			&& p[34] == 0xc0033700 && p[35] == 0x40100000 && p[36] == 0xa982 && p[37] == 0 && p[38] == 3
			&& p[39] == 0xc0023f00 && p[40] == 0x56789000 && p[41] == 0x1234 && p[42] == (6 | 3u << 24)
			&& p[43] == 0xc0064900 && p[45] == 0x42000000 && p[48] == 0 && p[49] == 2;
	}
	j.pt_base = 0;
	uint32 n = gpu3d_gfx_vmjob(p, 0, &j, 0x8004a03018ull, 1, 2);
	ok &= p[0] == 0xc0065800 && p[7] == 0xc3b1 && p[8] == 0xc0033700 && p[10] == 0xa982 && p[12] == 3
		&& p[13] == 0xc0023f00 && p[16] == (6 | 3u << 24) && p[17] == 0xc0064900 && n == 256;
	/* step 7 (U1): with the restore IB, it runs first at the job's VMID; its content */
	j.restore_va = GPU3D_RESTORE_VA;
	n = gpu3d_gfx_vmjob(p, 0, &j, 0x8004a03018ull, 1, 2);
	ok &= p[13] == 0xc0023f00 && p[14] == 0xffbf0000u && p[15] == 0xffff && p[16] == (10 | 3u << 24)
		&& p[17] == 0xc0023f00 && p[20] == (6 | 3u << 24) && p[21] == 0xc0064900 && n == 256;
	j.restore_va = 0;
	uint32 rib[GPU3D_RESTORE_DW + 1];
	ok &= gpu3d_vmid_restore_ib(rib) == 10 && GPU3D_RESTORE_DW == 10 && rib[0] == 0xc0033700 && rib[1] == 1u << 20
		&& rib[2] == 0xa9e4 && rib[3] == 0 && rib[4] == 0xc00c && rib[5] == 0xc0033700 && rib[6] == 1u << 20
		&& rib[7] == 0xa9e3 && rib[9] == 0x20001000 && GPU3D_RESTORE_VA == 0xffffffbf0000ull
		&& gpu3d_va_check(0xffffffffffbf0000ull, 4096, &v48) == B_NOT_ALLOWED;
	/* step 7: 16 IBs in one frame, each with the VMID, the whole frame within one 256-dword commit */
	j.pt_base = 0x770000001ull;
	j.nib = GPU3D_VMJOB_IBS;
	for (uint32 i = 0; i < GPU3D_VMJOB_IBS; i++) {
		j.ib_va[i] = 0x100000000ull + i * 0x100;
		j.ib_dw[i] = 8 + i;
	}
	n = gpu3d_gfx_vmjob(p, 0x400, &j, 0x8004a03018ull, 1, 2);
	for (uint32 i = 0; i < GPU3D_VMJOB_IBS; i++)
		ok &= p[39 + 4 * i] == 0xc0023f00 && p[40 + 4 * i] == i * 0x100 && p[41 + 4 * i] == 1
			&& p[42 + 4 * i] == ((8 + i) | 3u << 24);
	ok &= p[39 + 64] == 0xc0064900 && n == 256;
	j.restore_va = GPU3D_RESTORE_VA;	/* the largest frame: bind, SPM, restore IB, 16 IBs */
	ok &= gpu3d_gfx_vmjob(p, 0x400, &j, 0x8004a03018ull, 1, 2) == 256 && p[43 + 64] == 0xc0064900;
	check(ok, "gpu3d VM job frame: pipeline sync on the fence's low dword, WRITE_DATA (ENGINE_SEL PFP) of"
		" GCVM_CONTEXT3_PAGE_TABLE_BASE_ADDR_LO32/HI32 (dwords 0x2959/0x295a), write-and-wait of invalidate"
		" engine 0 (0x290b/0x291d, req 0xf80008, ack mask 8), PFP_SYNC_ME, ACQUIRE_MEM GCR 0xc3b1, RLC_SPM_MC_CNTL"
		" (dword 0xa982) = the VMID (step 7), IB with VMID 3 << 24, RELEASE_MEM64 INT_SEL 2, padded to 256; without"
		" a PT base only ACQUIRE_MEM, the SPM VMID, the IB and the fence; the VMID-restore IB (step 7: WRITE_DATA"
		" SH_MEM_CONFIG 0xc00c and SH_MEM_BASES 0x20001000, 10 dwords at 0xffffffbf0000, a VA no VA_OP reaches)"
		" first at the job's VMID; 16 IBs (step 7) in order, each with the VMID, in one 256-dword frame");

	/* step 13 C2: the compute frame (gfx_v11_0_ring_funcs_compute): engine ME (no PFP bit) in WAIT_REG_MEM and
	 * WRITE_DATA, invalidate engine 2, no PFP_SYNC_ME, INDIRECT_BUFFER_VALID in every IB; a dependency job */
	j = (struct gpu3d_vmjob){ .vmid = 3, .pt_base = 0x770000001ull, .nib = 1, .ib_va = { 0x123456789000ull },
		.ib_dw = { 6 } };
	ok = true;
	for (uint64 w = 0x900; w < 0x900 + 512; w += 37) {
		n = gpu3d_cmp_vmjob(p, w, &j, 0x8004a03070ull, 0x1ffffffffull, 0x200000000ull);
		ok &= (w + n) % 256 == 0 && n < 50 + 256 && p[0] == 0xc0053c00 && p[1] == 0x13 && p[2] == 0x04a03070
			&& p[3] == 0x80 && p[4] == 0xffffffff && p[6] == 4
			&& p[7] == 0xc0033700 && p[8] == 0x00100000 && p[9] == 0x2953 + 6 && p[11] == 0x70000001
			&& p[12] == 0xc0033700 && p[13] == 0x00100000 && p[14] == 0x2954 + 6 && p[16] == 7
			&& p[17] == 0xc0053c00 && p[18] == 0x43 && p[19] == 0x290b + 2 && p[20] == 0x291d + 2
			&& p[21] == 0x00f80008 && p[22] == 8 && p[23] == 0x20
			&& p[24] == 0xc0065800 && p[31] == 0xc3b1
			&& p[32] == 0xc0033700 && p[33] == 0x00100000 && p[34] == 0xa982 && p[36] == 3
			&& p[37] == 0xc0023f00 && p[38] == 0x56789000 && p[39] == 0x1234 && p[40] == (6 | 3u << 24 | 1u << 23)
			&& p[41] == 0xc0064900 && p[43] == 0x42000000 && p[46] == 0 && p[47] == 2;
	}
	j.restore_va = GPU3D_RESTORE_VA;	/* the restore IB at the VMID, valid bit too */
	j.pt_base = 0;
	n = gpu3d_cmp_vmjob(p, 0, &j, 0x8004a03070ull, 1, 2);
	ok &= p[0] == 0xc0065800 && p[8] == 0xc0033700 && p[9] == 0x00100000 && p[13] == 0xc0023f00
		&& p[14] == 0xffbf0000 && p[15] == 0xffffffff	/* step 13 C5: sign-extended from bit 47 */
		&& p[16] == (10 | 3u << 24 | 1u << 23) && p[17] == 0xc0023f00 && p[19] == 0x1234
		&& p[20] == (6 | 3u << 24 | 1u << 23) && p[21] == 0xc0064900 && n == 256;
	j.ib_va[0] = 0x800000001000ull;	/* a user IB in the high half: 0xffff800000001000 */
	n = gpu3d_cmp_vmjob(p, 0, &j, 0x8004a03070ull, 1, 2);
	ok &= p[18] == 0x00001000 && p[19] == 0xffff8000;
	j.ib_va[0] = 0x123456789000ull;
	n = gpu3d_cmp_vmjob(p, 0x10, NULL, 0x8004a03070ull, 1, 0x100000002ull);	/* a dependency job */
	ok &= n == 256 - 0x10 && p[0] == 0xc0064900 && p[5] == 2 && p[6] == 1;
	j.pt_base = 0x770000001ull;	/* the largest: bind, SPM, restore IB, 16 IBs: one 256-dword frame */
	j.nib = GPU3D_VMJOB_IBS;
	for (uint32 i = 0; i < GPU3D_VMJOB_IBS; i++) {
		j.ib_va[i] = 0x100000000ull + i * 0x100;
		j.ib_dw[i] = 8 + i;
	}
	ok &= gpu3d_cmp_vmjob(p, 0x400, &j, 0x8004a03070ull, 1, 2) == 256 && p[41 + 64] == 0xc0064900
		&& p[44 + 4 * 15] == ((8 + 15) | 3u << 24 | 1u << 23);
	check(ok, "gpu3d compute job frame (step 13 C2): WAIT_REG_MEM engine ME on the compute fence, WRITE_DATA ENGINE_SEL"
		" ME of the PT base, write-and-wait of invalidate engine 2 (0x290d/0x291f), no PFP_SYNC_ME, ACQUIRE_MEM, the"
		" SPM VMID, IBs with VMID << 24 | INDIRECT_BUFFER_VALID, RELEASE_MEM64 INT_SEL 2, padded to 256; the restore"
		" IB at the VMID; IB VAs at or above bit 47 sign-extended (step 13 C5); a dependency job: the fence only; the"
		" largest frame in 256 dwords");

	/* step 10: the SDMA frame (sdma_v6_0.c emit_pipeline_sync / vm_flush / mem_sync / ib / fence) */
	j = (struct gpu3d_vmjob){ .vmid = 3, .pt_base = 0x770000001ull, .nib = 1, .ib_va = { 0x123456789000ull },
		.ib_dw = { 6 } };
	ok = true;
	for (uint64 w = 0x900; w < 0x900 + 64; w += 3) {
		n = gpu3d_sdma_vmjob(p, w, &j, 0x8004a03040ull, 0x1ffffffffull, 0x200000000ull);
		uint32 k = 16 + 5, nop = (uint32)((2 - (w + k)) & 7);
		ok &= (w + n) % 16 == 0 && n <= 256 && p[0] == (8 | 3u << 28 | 1u << 31) && p[1] == 0x04a03040 && p[2] == 0x80
			&& p[3] == 0xffffffff && p[4] == ~0u && p[5] == (0xfffu << 16 | 4)
			&& p[6] == (14 | 0xfu << 28) && p[7] == 0x2953 + 6 && p[8] == 0x70000001
			&& p[9] == (14 | 0xfu << 28) && p[10] == 0x2954 + 6 && p[11] == 7
			&& p[12] == (8 | 4u << 8 | 1u << 16 | 0x1fu << 24) && p[13] == (8 | 0x1fu << 19) && p[14] == ~0u
			&& p[15] == (8 | 0x1fu << 16)
			&& p[16] == 17 && p[18] == 0xc3a10000u && p[19] == 0 && p[20] == 0
			&& p[k + nop] == (4 | 3u << 16) && p[k + nop + 1] == 0x56789000 && p[k + nop + 2] == 0x1234
			&& p[k + nop + 3] == 6 && (w + k + nop + 6) % 8 == 0
			&& p[k + nop + 6] == (5 | 3u << 16) && p[k + nop + 7] == 0x04a03040 && p[k + nop + 9] == 0
			&& p[k + nop + 10] == 6 && p[k + nop + 11] == 0;
	}
	j.pt_base = 0;	/* no bind: GCR, IB, fence */
	n = gpu3d_sdma_vmjob(p, 0x10, &j, 0x8004a03040ull, 1, 2);
	ok &= p[0] == 17 && p[5 + (uint32)((2 - (0x10 + 5)) & 7)] == (4 | 3u << 16) && n == 32;
	n = gpu3d_sdma_vmjob(p, 0x10, NULL, 0x8004a03040ull, 1, 0x100000002ull);	/* a dependency job */
	ok &= n == 16 && p[0] == (5 | 3u << 16) && p[3] == 2 && p[4] == 6 && p[6] == 0;
	j.pt_base = 0x770000001ull;	/* the largest: bind, 16 IBs */
	j.nib = GPU3D_VMJOB_IBS;
	for (uint32 i = 0; i < GPU3D_VMJOB_IBS; i++) {
		j.ib_va[i] = 0x100000000ull + i * 0x100;
		j.ib_dw[i] = 8 + i;
	}
	for (uint64 w = 0; w < 16; w++)
		ok &= gpu3d_sdma_vmjob(p, w, &j, 0x8004a03040ull, 1, 2) <= 256;
	check(ok, "gpu3d SDMA job frame (step 10): POLL_REGMEM on the fence until the previous seq, SRBM_WRITE of"
		" GCVM_CONTEXT3_PAGE_TABLE_BASE_ADDR_LO32/HI32 (dwords 0x2959/0x295a), VM_INVALIDATION on invalidate engine"
		" 1 (req 0xf80008, ack 8), GCR_REQ 0x0c3a1, INDIRECT with VMID 3 << 16 (PRIV 0) ending on an 8-dword"
		" boundary, FENCE + TRAP, padded to 16; without a PT base GCR, IB, fence; a dependency job fence + trap"
		" only; the largest (bind, 16 IBs) <= 256 dwords");
}

/*
 * Phase 3.4 step 7 (gpu3d_submit.c): every row of docs/3D-KERNEL-INTERFACE.md 7.4 through the validator,
 * with user memory, BO handles and fences faked: each bad case alone, against one good request.
 */
#define SU_USER	0x1000000ull	/* fake user addresses: offsets into sSu */
static uint8 sSu[4096];
struct sbo { uint64 size; };
static struct sbo sSuBo[4] = { { 0 }, { 4096 }, { 65536 }, { 8192 } };	/* handles 1-3 */
static struct g3_fence* sSuF[5];	/* handles 1-4 */

static status_t
su_copy(void* ctx, void* dst, uint64 u, size_t n)
{
	if (n == 0)
		return B_OK;
	if (u < SU_USER || u + n > SU_USER + sizeof(sSu))
		return B_BAD_ADDRESS;
	memcpy(dst, sSu + (u - SU_USER), n);
	return B_OK;
}

static void*
su_bo(void* ctx, int32 h, uint64* size)
{
	if (h < 1 || h > 3)
		return NULL;
	*size = sSuBo[h].size;
	return &sSuBo[h];
}

static struct g3_fence*
su_fence(void* ctx, int32 h)
{
	return h >= 1 && h <= 4 ? sSuF[h] : NULL;
}

/* the good request: one IB chunk (2 IBs), a user fence (BO 3, offset 8), BOs 1, 2, 1 (a duplicate),
 * a wait on timeline 1 at 5 (queued), a signal of timeline 2 at 4 and of binary 3 */
struct su {
	struct gpu3d_submit s;
	struct gpu3d_chunk ch[3];
	struct gpu3d_amdgpu_ib ib[17];
	struct gpu3d_amdgpu_user_fence uf;
	struct gpu3d_bo_ref bo[3];
	struct gpu3d_sync_point w[2], g[2];
};
#define SU_AT(f)	(SU_USER + offsetof(struct su, f))

static struct su*
su_good(void)
{
	struct su* u = (struct su*)sSu;
	memset(u, 0, sizeof(*u));
	u->s.engine = GPU3D_ENGINE_GFX;
	u->s.chunk_count = 2;
	u->s.chunks = SU_AT(ch);
	u->ch[0] = (struct gpu3d_chunk){ GPU3D_AMDGPU_CHUNK_IB, 0, SU_AT(ib), 2 * sizeof(struct gpu3d_amdgpu_ib) };
	u->ch[1] = (struct gpu3d_chunk){ GPU3D_AMDGPU_CHUNK_USER_FENCE, 0, SU_AT(uf), sizeof(u->uf) };
	u->ib[0] = (struct gpu3d_amdgpu_ib){ 0x100000000ull, 64, 0 };
	u->ib[1] = (struct gpu3d_amdgpu_ib){ 0x100000020ull, 0x1fe0, GPU3D_AMDGPU_IB_FLAG_EMIT_MEM_SYNC };
	u->uf = (struct gpu3d_amdgpu_user_fence){ 3, 0, 8 };
	u->s.bo_count = 3;
	u->s.bos = SU_AT(bo);
	u->bo[0] = (struct gpu3d_bo_ref){ 1, GPU3D_BO_USE_READ };
	u->bo[1] = (struct gpu3d_bo_ref){ 2, GPU3D_BO_USE_WRITE };
	u->bo[2] = (struct gpu3d_bo_ref){ 1, 0 };
	u->s.wait_count = 1;
	u->s.waits = SU_AT(w);
	u->w[0] = (struct gpu3d_sync_point){ 1, 0, 5 };
	u->s.signal_count = 2;
	u->s.signals = SU_AT(g);
	u->g[0] = (struct gpu3d_sync_point){ 2, 0, 4 };
	u->g[1] = (struct gpu3d_sync_point){ 3, 0, 0 };
	return u;
}

static struct g3s_req sSuReq;

/* both phases on sSu's request with env e */
static status_t
su_run(const struct g3s_env* e)
{
	struct g3s_ops o = { su_copy, su_bo, su_fence, NULL };
	memcpy(&sSuReq.s, sSu, sizeof(sSuReq.s));
	status_t st = g3s_copy(&o, &sSuReq);
	return st != B_OK ? st : g3s_resolve(&o, e, &sSuReq);
}

/*
 * Phase 3.4 step 11 (gpu3d_info.c): the IP discovery parser on haiku780's binary (and mutations), then
 * every GPU3D_AMDGPU_INFO query against a source made of that binary, haiku780's GC registers (gfx_survey,
 * 2026-12-05: SA_UNIT_DISABLE 0x00fffc01|0x00fffc00, RB 0x1, TCC 0x1, TA_CNTL2 0x40000, SHADER_ARRAY_CONFIG
 * 0xfff80001) and a fake MMIO; DEV_INFO compared with Mesa's recorded Linux answer for Phoenix
 * (amdgpu_devices.c:2317-2445) where the two must agree.
 */
static uint32 sInfoRd;
static uint32
info_rd(uint32 dword)
{
	sInfoRd++;
	return dword == 0x263e ? 0x242 : dword == 0x16a2d ? 0x14 : dword == 0x16a2e ? 0x89abcdef : 0xdead0000 | dword;
}

static char sChipLog[2048];
static void
chip_log(const char* fmt, ...)
{
	size_t n = strlen(sChipLog);
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(sChipLog + n, sizeof(sChipLog) - n, fmt, ap);
	va_end(ap);
}

/* g3i_disc_same_chip on a copy of exactly len bytes, so ASan sees any read past it; fix: the IP table's
 * and the binary's checksums made right first (their 1212 byte layout), so the comparison decides */
static bool
same_chip(const uint8* bin, uint32 len, bool fix)
{
	uint8* b = malloc(len + !len);
	memcpy(b, bin, len);
	if (fix) {
		uint32 sum = 0;
		for (uint32 i = 0x3c; i < 0x3c + 884; i++)
			sum += b[i];
		b[14] = sum;
		b[15] = sum >> 8;
		sum = 0;
		for (uint32 i = 10; i < len; i++)
			sum += b[i];
		b[8] = sum;
		b[9] = sum >> 8;
	}
	sChipLog[0] = '\0';
	bool same = g3i_disc_same_chip(b, len, chip_log);
	free(b);
	return same;
}

/* a refusal whose log is exactly this line */
static bool
refused(const uint8* bin, const char* line)
{
	char want[160];
	snprintf(want, sizeof(want), "IP discovery: %s\n", line);
	if (!same_chip(bin, 1212, true) && strcmp(sChipLog, want) == 0)
		return true;
	printf("     want %s     got  %s", want, sChipLog);
	return false;
}

/* the 780M relatives' load check (host.c init_driver) on haiku780's binary (1212 bytes) and mutations */
static void
same_chip_cases(const uint8* bin)
{
	static const struct { uint16 id; uint8 inst; const char* name; const char* version; } kBlock[] = {
		{ 271, 0, "DMU (display)", "3.1.4" }, { 34, 0, "MMHUB", "3.0.1" }, { 255, 0, "MP0 (PSP)", "13.0.4" },
		{ 1, 0, "MP1 (SMU)", "13.0.4" }, { 108, 0, "NBIF", "7.7.0" }, { 6, 0, "CLKA 0", "13.0.3" },
		{ 6, 5, "CLKA 5", "13.0.3" }, { 11, 0, "GC", "11.0.1" }, { 42, 0, "SDMA0", "6.0.1" },
		{ 40, 0, "OSSSYS (IH)", "6.0.1" }, { 4, 0, "SMUIO", "13.0.7" },
	};
	const uint32 ipEnd = 0x3c + 884;
	uint8 m[1212];
	char line[128];
	uint32 bad = 0;
	check(same_chip(bin, 1212, false) && sChipLog[0] == '\0' && same_chip(bin, 1212, true),
		"780M relatives: haiku780's own discovery binary matches, nothing logged");
	for (size_t k = 0; k < sizeof(kBlock) / sizeof(kBlock[0]); k++) {
		uint32 p = (bin[0x3c + 16] | bin[0x3c + 17] << 8) + 4;
		while (p < ipEnd && ((bin[p] | bin[p + 1] << 8) != kBlock[k].id || bin[p + 2] != kBlock[k].inst))
			p += 8 + 4 * bin[p + 3];
		if (p >= ipEnd) {
			printf("     %s: not in the fixture\n", kBlock[k].name);
			bad++;
			continue;
		}
		const char* name = kBlock[k].name;
		uint32 nb = bin[p + 3], end = p + 8 + 4 * nb;
		for (uint32 i = 4; i < 7; i++) {	/* major, minor, revision */
			memcpy(m, bin, sizeof(m));
			m[p + i] += 7;
			snprintf(line, sizeof(line), "%s: found %u.%u.%u, needs %s", name, m[p + 4], m[p + 5], m[p + 6],
				kBlock[k].version);
			bad += !refused(m, line);
		}
		snprintf(line, sizeof(line), "%s: same version, different addresses", name);
		for (uint32 i = p + 8; i < end; i++) {	/* each byte of each base */
			memcpy(m, bin, sizeof(m));
			m[i] ^= 1;
			bad += !refused(m, line);
		}
		memcpy(m, bin, sizeof(m));	/* one base fewer */
		m[p + 3]--;
		memmove(m + end - 4, m + end, ipEnd - end);
		bad += !refused(m, line);
		memcpy(m, bin, sizeof(m));
		m[p + 1] = 0x7f;	/* an unknown hw_id */
		snprintf(line, sizeof(line), "%s: missing", name);
		bad += !refused(m, line);
		if (kBlock[k].id == 255 || kBlock[k].id == 11) {	/* Linux's other Phoenix: PSP 13.0.11, GC 11.0.4 */
			memcpy(m, bin, sizeof(m));
			m[p + 6] = kBlock[k].id == 255 ? 11 : 4;
			bad += !refused(m, kBlock[k].id == 255 ? "MP0 (PSP): found 13.0.11, needs 13.0.4"
				: "GC: found 11.0.4, needs 11.0.1");
		}
	}
	check(bad == 0, "780M relatives: each of 11 blocks with another version, another base, a base fewer, or"
		" missing is refused and named; PSP 13.0.11 and GC 11.0.4 too");
	bad = 0;
	for (uint32 len = 0; len < 1212; len++)
		bad += same_chip(bin, len, false) || sChipLog[0] == '\0';
	for (uint32 i = 0; i < 1212; i++) {
		memcpy(m, bin, sizeof(m));
		m[i] ^= 0xff;
		if (i != 6 && i != 7)	/* the minor version: neither checked nor in the checksum */
			bad += same_chip(m, 1212, false) || sChipLog[0] == '\0';
		same_chip(m, 1212, true);	/* past the checksums: only for ASan */
	}
	memcpy(m, bin, sizeof(m));
	m[(bin[0x3c + 16] | bin[0x3c + 17] << 8) + 3] = 0xff;	/* more entries than the binary holds */
	bad += !refused(m, "IP discovery table: an entry outside the binary");
	check(bad == 0, "780M relatives: every truncation, every corrupted byte and an entry past the end refused");
	bad = 0;
	for (uint32 id = 0; id < 0x10000; id++)
		bad += g3i_gpu(id) != (id == 0x1900 || id == 0x15bf ? G3I_GPU_780M
			: id == 0x15c8 || id == 0x1901 || id == 0x164f ? G3I_GPU_RELATIVE : G3I_GPU_NONE);
	check(bad == 0, "780M relatives: ids 1900 and 15bf as before, 15c8 1901 164f with the check, no other");
}

static void
gpu3d_info_cases(const char* dir)
{
	static uint8 bin[G3I_DISC_MAX];
	char path[512], line[256];
	uint32 n = 0;
	snprintf(path, sizeof(path), "%s/ipdisc-haiku780-bin.txt", dir);
	FILE* fp = fopen(path, "r");
	while (fp != NULL && fgets(line, sizeof(line), fp) != NULL) {
		unsigned v;
		for (char* c = line; line[0] != '#' && n < sizeof(bin) && sscanf(c, "%2x", &v) == 1; c += 2)
			bin[n++] = (uint8)v;
	}
	if (fp != NULL)
		fclose(fp);
	struct g3i_hw hw;
	const char* why = "";
	memset(&hw, 0, sizeof(hw));
	check(n == 1212 && g3i_disc_size(bin, n) == 1212 && g3i_disc_parse(bin, n, &hw, &why) && hw.disc
		&& hw.gc_ip == 0xb0001 && hw.sdma_ip == 0x60001 && hw.gc_base0 == 0x1260 && hw.smuio_base1 == 0x16a00
		&& hw.num_se == 1 && hw.sa_per_se == 2 && hw.wgp0_per_sa == 3 && hw.wgp1_per_sa == 0
		&& hw.rb_per_se == 4 && hw.gl2c == 4 && hw.gprs == 1024 && hw.gsprim_buff_depth == 1792
		&& hw.tcp_l1_size == 32 && hw.gl1c_per_sa == 4 && hw.gl1c_size == 64 && hw.gl2c_size == 2048,
		"gpu3d info: haiku780's discovery binary: GC 11.0.1 at 0x1260, SDMA0 6.0.1, SMUIO seg1 0x16a00,"
		" gc_info v1.2 SE 1 SA 2 WGP 3 RB 4 GL2C 4");
	if (n != 1212) {
		printf("     %s: %u bytes\n", path, n);
		return;
	}
	same_chip_cases(bin);
	static const struct { uint32 off; uint8 x; const char* what; } kMut[] = {
		{ 0, 1, "signature" }, { 4, 1, "header version 2" }, { 8, 1, "binary checksum" },
		{ 0x200, 1, "a byte of the IP table (its checksum)" }, { 0x3f0, 1, "a byte of the GC table" },
		{ 0x3b4, 3, "GC table version 2.2" }, { 0x3b6, 2, "GC table version 1.0" },
		{ 0x3c, 0x20, "IP table signature" }, { 0x48, 1, "no die" },
		{ 0x1b8, 7, "GC 12.0.1 (hw_id 11's major)" }, { 0x2c, 0x10, "a MALL_INFO table offset" },
	};
	uint32 bad = 0;
	for (size_t i = 0; i < sizeof(kMut) / sizeof(kMut[0]); i++) {
		struct g3i_hw m;
		bin[kMut[i].off] ^= kMut[i].x;
		/* keep the binary checksum right, so the inner checks are the ones refusing */
		uint32 sum = 0;
		for (uint32 k = 10; k < n; k++)
			sum += bin[k];
		uint8 c0 = bin[8], c1 = bin[9];
		if (kMut[i].off != 8 && kMut[i].off != 0) {
			bin[8] = sum & 0xff;
			bin[9] = sum >> 8 & 0xff;
		}
		if (g3i_disc_parse(bin, n, &m, &why) || m.disc) {
			printf("     not refused: %s\n", kMut[i].what);
			bad++;
		}
		bin[8] = c0;
		bin[9] = c1;
		bin[kMut[i].off] ^= kMut[i].x;
	}
	check(bad == 0 && g3i_disc_parse(bin, n, &hw, &why) && !g3i_disc_parse(bin, 1000, &hw, &why)
		&& g3i_disc_size(bin, 11) == 0, "gpu3d info: 11 mutated discovery binaries and a short one refused");
	g3i_disc_parse(bin, n, &hw, &why);
	/* VBIOS: a synthetic image with the master data table, firmwareinfo v3.4 and smu_info v4.0 */
	static uint8 rom[0x400];
	memset(rom, 0, sizeof(rom));
	put32(rom + 0x48, 0x100);
	put32(rom + 0x120, 0x200);
	rom[0x200 + 4 + 8] = 0x80; rom[0x200 + 4 + 9] = 0x02;	/* firmwareinfo at 0x280 */
	rom[0x200 + 4 + 16] = 0x00; rom[0x200 + 4 + 17] = 0x03;	/* smu_info at 0x300 */
	rom[0x282] = 3; rom[0x283] = 4;
	put32(rom + 0x288, 270000);
	put32(rom + 0x28c, 93700);
	rom[0x302] = 4;
	put32(rom + 0x310, 10000);
	g3i_vbios(rom, sizeof(rom), &hw);
	bool vb = hw.sclk == 270000 && hw.mclk == 93700 && hw.refclk == 10000;
	/* haiku780's tables: smu_info v3.1 4800, gfx_info v3.0 (entry 14) 10000 at +40: gfx_info wins */
	put32(rom + 0x310, 4800);
	rom[0x302] = 3;
	rom[0x200 + 4 + 28] = 0x80; rom[0x200 + 4 + 29] = 0x03;	/* gfx_info at 0x380 */
	rom[0x382] = 3;
	put32(rom + 0x380 + 40, 10000);
	g3i_vbios(rom, sizeof(rom), &hw);
	vb = vb && hw.refclk == 10000;
	rom[0x382] = 2; rom[0x383] = 1;	/* gfx_info v2.1: no refclk field, smu_info's */
	g3i_vbios(rom, sizeof(rom), &hw);
	vb = vb && hw.refclk == 4800;
	rom[0x382] = 3;
	rom[0x282] = 2;
	struct g3i_hw h2 = hw;
	g3i_vbios(rom, 0x300, &h2);
	check(vb && h2.sclk == 0 && h2.refclk == 0, "gpu3d info: VBIOS clocks; firmwareinfo v2 and a truncated"
		" image give 0");
	rom[0x282] = 3;
	g3i_vbios(rom, sizeof(rom), &hw);
	check(hw.refclk == 10000, "gpu3d info: VBIOS gfx_info refclk restored");
	/* integratedsysteminfo v2.3 (entry 30) at 0x3c0: LpDdr5MemType (35), 4 channels -> LPDDR5, 128 bits */
	rom[0x200 + 4 + 60] = 0xc0; rom[0x200 + 4 + 61] = 0x03;
	rom[0x3c2] = 2; rom[0x3c3] = 3;
	rom[0x3c0 + 26] = 35; rom[0x3c0 + 27] = 4;
	g3i_vbios(rom, sizeof(rom), &hw);
	bool vr = hw.vram_type == AMDGPU_VRAM_TYPE_LPDDR5 && hw.vram_width == 128;
	rom[0x3c0 + 26] = 34; rom[0x3c0 + 27] = 0;	/* DDR5, 0 channels: Linux counts 1 of 64 bits */
	g3i_vbios(rom, sizeof(rom), &hw);
	vr = vr && hw.vram_type == AMDGPU_VRAM_TYPE_DDR5 && hw.vram_width == 64;
	rom[0x3c3] = 4;	/* v2.4: Linux refuses it, 0 */
	g3i_vbios(rom, sizeof(rom), &hw);
	vr = vr && hw.vram_type == 0 && hw.vram_width == 0;
	rom[0x3c2] = 1; rom[0x3c3] = 12; rom[0x3c0 + 42] = 36; rom[0x3c0 + 43] = 2;	/* v1.12 LPDDR5x: UNKNOWN */
	g3i_vbios(rom, sizeof(rom), &hw);
	vr = vr && hw.vram_type == AMDGPU_VRAM_TYPE_UNKNOWN && hw.vram_width == 128;
	rom[0x3c2] = 2; rom[0x3c3] = 3; rom[0x3c0 + 26] = 35; rom[0x3c0 + 27] = 4;
	g3i_vbios(rom, 0x3c0 + 27, &hw);	/* the channel byte past the image */
	vr = vr && hw.vram_width == 0;
	g3i_vbios(rom, sizeof(rom), &hw);
	check(vr, "gpu3d info: integratedsysteminfo vram_type/width (v2.3 LPDDR5, DDR5 no channels, v2.4, v1.12"
		" LPDDR5x, truncated)");
	hw.sa_disable = 0x00fffc01 | 0x00fffc00;
	hw.rb_disable = 0x1;
	hw.tcc_disable = 0x1;
	hw.ta_cntl2 = 0x40000;
	hw.wgp_inactive[0][0] = hw.wgp_inactive[0][1] = 0xfff80001;
	hw.device_id = 0x1900;
	hw.pci_rev = 0xc4;
	hw.rev_id = 0xc;
	hw.fw[GFX_FW_ME][0] = 103;
	hw.fw[GFX_FW_ME][1] = 35;
	hw.fw[GFX_FW_SDMA][0] = 24;
	hw.dmcub = 0x08004d00;
	struct g3i_src src = { .hw = &hw, .heap = 3712ull << 20, .heap_used = 9ull << 20, .heap_kernel = 8ull << 20,
		.gtt = 8ull << 30, .gtt_used = 1 << 20, .dma = false, .fault_addr = 0x1234000, .fault_status = 0x5,
		.rd = info_rd };
	uint64 out[G3I_OUT_MAX / 8];
	uint32 p0[4] = { 0 }, len = 0;
	check(g3i_answer(&src, AMDGPU_INFO_DEV_INFO, p0, out, &len) == B_NO_INIT, "gpu3d info: DEV_INFO before the"
		" GC registers: B_NO_INIT");
	hw.regs = true;
	struct drm_amdgpu_info_device* d = (void*)out;
	bool di = g3i_answer(&src, AMDGPU_INFO_DEV_INFO, p0, out, &len) == B_OK && len == sizeof(*d);
	/* the fields Mesa's Phoenix record has and haiku780 must match */
	di = di && d->family == AMDGPU_FAMILY_GC_11_0_1 && d->num_shader_engines == 1
		&& d->num_shader_arrays_per_engine == 2 && d->gpu_counter_freq == 99810 && d->cu_active_number == 12
		&& d->cu_bitmap[0][0] == 0x3f && d->cu_bitmap[0][1] == 0x3f && d->cu_bitmap[1][0] == 0
		&& d->enabled_rb_pipes_mask == 0xf && d->num_rb_pipes == 4 && d->num_hw_gfx_contexts == 8
		&& d->virtual_address_offset == 0x10000 && d->virtual_address_max == 0x800000000000ull
		&& d->virtual_address_alignment == 4096 && d->gart_page_size == 4096 && d->wave_front_size == 32
		&& d->num_shader_visible_vgprs == 1024 && d->num_cu_per_sh == 6 && d->num_tcc_blocks == 4
		&& d->gs_vgt_table_depth == 32 && d->gs_prim_buffer_depth == 1792 && d->max_gs_waves_per_vgt == 32
		&& d->high_va_offset == 0xffff800000000000ull && d->tcc_disabled_mask == 0 && d->tcp_cache_size == 32
		&& d->num_sqc_per_wgp == 1 && d->sqc_data_cache_size == 16 && d->sqc_inst_cache_size == 32
		&& d->gl1c_cache_size == 256 && d->gl2c_cache_size == 2048 && d->mall_size == 0;
	/* haiku780's own: ids, VA top (2^48 - AMDGPU_VA_RESERVED_TOP), boot clocks, flags without GANG/TMZ */
	di = di && d->device_id == 0x1900 && d->chip_rev == 0xc && d->external_rev == 0xd && d->pci_rev == 0xc4
		&& d->high_va_max == 0xffffffffffbf0000ull && d->ids_flags == 0x9 && d->max_engine_clock == 2700000
		&& d->min_engine_clock == 2700000 && d->max_memory_clock == 937000 && d->pte_fragment_size == 4096
		&& d->vram_type == AMDGPU_VRAM_TYPE_LPDDR5 && d->vram_bit_width == 128;
	if (!di)
		printf("     dev %x rev %x/%x/%x fam %u se %u sa %u xclk %u cu %u bm %x %x rb %x/%u ctx %u va %llx %llx %llx %llx"
			" al %u frag %u gart %u wave %u vgpr %u cush %u tcc %u gs %u %u %u tccdis %llx caches %u %u %u %u %u %u"
			" mall %llx flags %llx clk %llu %llu %llu\n", d->device_id, d->chip_rev, d->external_rev, d->pci_rev,
			d->family, d->num_shader_engines, d->num_shader_arrays_per_engine, d->gpu_counter_freq,
			d->cu_active_number, d->cu_bitmap[0][0], d->cu_bitmap[0][1], d->enabled_rb_pipes_mask, d->num_rb_pipes,
			d->num_hw_gfx_contexts, (unsigned long long)d->virtual_address_offset,
			(unsigned long long)d->virtual_address_max, (unsigned long long)d->high_va_offset,
			(unsigned long long)d->high_va_max, d->virtual_address_alignment, d->pte_fragment_size,
			d->gart_page_size, d->wave_front_size, d->num_shader_visible_vgprs, d->num_cu_per_sh,
			d->num_tcc_blocks, d->gs_vgt_table_depth, d->gs_prim_buffer_depth, d->max_gs_waves_per_vgt,
			(unsigned long long)d->tcc_disabled_mask, d->tcp_cache_size, d->num_sqc_per_wgp, d->sqc_data_cache_size,
			d->sqc_inst_cache_size, d->gl1c_cache_size, d->gl2c_cache_size, (unsigned long long)d->mall_size,
			(unsigned long long)d->ids_flags, (unsigned long long)d->max_engine_clock,
			(unsigned long long)d->min_engine_clock, (unsigned long long)d->max_memory_clock);
	check(di, "gpu3d info: DEV_INFO matches Mesa's Phoenix record (CU, RB, caches, VA bottom/low max) and"
		" haiku780's ids, VA top, flags FUSION|TRUNC_COORD");
	hw.gfx_min = 800; hw.gfx_max = 2700; hw.mem_min = 400; hw.mem_max = 937;	/* the PMFW DPM table */
	g3i_answer(&src, AMDGPU_INFO_DEV_INFO, p0, out, &len);
	check(d->max_engine_clock == 2700000 && d->min_engine_clock == 800000 && d->max_memory_clock == 937000
		&& d->min_memory_clock == 400000, "gpu3d info: DEV_INFO clocks from the PMFW DPM table (MHz -> kHz)");
	hw.gfx_max = 0;
	hw.wgp_inactive[0][1] = 0xfffc0001;	/* SA1: WGP 2 off */
	hw.sa_disable = 0x00fffe00;		/* SA1 disabled */
	g3i_answer(&src, AMDGPU_INFO_DEV_INFO, p0, out, &len);
	check(d->cu_active_number == 6 && d->cu_bitmap[0][1] == 0 && d->enabled_rb_pipes_mask == 0x3,
		"gpu3d info: a disabled SA drops its CUs and RBs");
	hw.sa_disable = 0x00fffc01;
	g3i_answer(&src, AMDGPU_INFO_DEV_INFO, p0, out, &len);
	check(d->cu_active_number == 10 && d->cu_bitmap[0][1] == 0xf, "gpu3d info: an inactive WGP drops 2 CUs");
	hw.wgp_inactive[0][1] = 0xfff80001;
	/* HW_IP_INFO / COUNT */
	struct drm_amdgpu_info_hw_ip* ip = (void*)out;
	uint32 pg[4] = { AMDGPU_HW_IP_GFX, 0, 0, 0 }, pc[4] = { AMDGPU_HW_IP_COMPUTE }, pd[4] = { AMDGPU_HW_IP_DMA };
	bool hi = g3i_answer(&src, AMDGPU_INFO_HW_IP_INFO, pg, out, &len) == B_OK && len == sizeof(*ip)
		&& ip->hw_ip_version_major == 11 && ip->hw_ip_version_minor == 0 && ip->ip_discovery_version == 0xb0001
		&& ip->available_rings == 1 && ip->ib_start_alignment == 32 && ip->ib_size_alignment == 32
		&& ip->capabilities_flags == 0;
	hi = hi && g3i_answer(&src, AMDGPU_INFO_HW_IP_INFO, pc, out, &len) == B_OK && ip->available_rings == 0
		&& ip->ip_discovery_version == 0xb0001;
	hi = hi && g3i_answer(&src, AMDGPU_INFO_HW_IP_INFO, pd, out, &len) == B_OK && ip->available_rings == 0
		&& ip->ip_discovery_version == 0x60001 && ip->ib_start_alignment == 256 && ip->ib_size_alignment == 4;
	src.dma = true;
	hi = hi && g3i_answer(&src, AMDGPU_INFO_HW_IP_INFO, pd, out, &len) == B_OK && ip->available_rings == 1;
	uint32 pv[4] = { AMDGPU_HW_IP_VCN_DEC }, pn[4] = { AMDGPU_HW_IP_NUM }, pi[4] = { 0, 1 }, pr[4] = { 0, 0, 1 };
	hi = hi && g3i_answer(&src, AMDGPU_INFO_HW_IP_INFO, pv, out, &len) == B_OK && ip->available_rings == 0
		&& ip->hw_ip_version_major == 0 && g3i_answer(&src, AMDGPU_INFO_HW_IP_INFO, pn, out, &len) == B_BAD_VALUE
		&& g3i_answer(&src, AMDGPU_INFO_HW_IP_INFO, pi, out, &len) == B_BAD_VALUE
		&& g3i_answer(&src, AMDGPU_INFO_HW_IP_INFO, pr, out, &len) == B_BAD_VALUE;
	uint32* u = (uint32*)out;
	hi = hi && g3i_answer(&src, AMDGPU_INFO_HW_IP_COUNT, pg, out, &len) == B_OK && len == 4 && u[0] == 1
		&& g3i_answer(&src, AMDGPU_INFO_HW_IP_COUNT, pd, out, &len) == B_OK && u[0] == 1
		&& g3i_answer(&src, AMDGPU_INFO_HW_IP_COUNT, pv, out, &len) == B_BAD_VALUE;
	hi = hi && g3i_answer(&src, AMDGPU_INFO_MAX_IBS, p0, out, &len) == B_OK && len == 40 && u[0] == 16
		&& u[1] == 0 && u[2] == 16;
	src.dma = false;
	hi = hi && g3i_answer(&src, AMDGPU_INFO_MAX_IBS, p0, out, &len) == B_OK && u[2] == 0;
	src.cmp = true;	/* step 13 C4: gpu3d_user_compute and the compute ring up */
	hi = hi && g3i_answer(&src, AMDGPU_INFO_HW_IP_INFO, pc, out, &len) == B_OK && ip->available_rings == 1
		&& ip->hw_ip_version_major == 11 && ip->ib_start_alignment == 32 && ip->ib_size_alignment == 32
		&& g3i_answer(&src, AMDGPU_INFO_HW_IP_COUNT, pc, out, &len) == B_OK && u[0] == 1
		&& g3i_answer(&src, AMDGPU_INFO_MAX_IBS, p0, out, &len) == B_OK && u[1] == 16 && u[0] == 16;
	src.cmp = false;
	hi = hi && g3i_answer(&src, AMDGPU_INFO_MAX_IBS, p0, out, &len) == B_OK && u[1] == 0;
	check(hi, "gpu3d info: HW_IP_INFO GFX 1 ring 32/32 v0xb0001, COMPUTE 0 rings (1 ring 32/32 when offered, step"
		" 13), DMA 0 or 1 ring 256/4, VCN zeros, bad type/instance/param refused; HW_IP_COUNT; MAX_IBS 16 per offered"
		" engine");
	/* FW_VERSION */
	struct drm_amdgpu_info_firmware* fw = (void*)out;
	uint32 pme[4] = { AMDGPU_INFO_FW_GFX_ME }, pm2[4] = { AMDGPU_INFO_FW_GFX_MEC, 0, 1 },
		pm3[4] = { AMDGPU_INFO_FW_GFX_MEC, 0, 2 }, ps1[4] = { AMDGPU_INFO_FW_SDMA, 0, 1 },
		pin[4] = { AMDGPU_INFO_FW_GFX_ME, 1 }, pdm[4] = { AMDGPU_INFO_FW_DMCUB },
		pvc[4] = { AMDGPU_INFO_FW_VCN }, psd[4] = { AMDGPU_INFO_FW_SDMA }, ppd[4] = { AMDGPU_INFO_FW_GFX_ME, 0, 0, 1 };
	bool fv = g3i_answer(&src, AMDGPU_INFO_FW_VERSION, pme, out, &len) == B_OK && len == 8 && fw->ver == 103
		&& fw->feature == 35 && g3i_answer(&src, AMDGPU_INFO_FW_VERSION, psd, out, &len) == B_OK && fw->ver == 24
		&& g3i_answer(&src, AMDGPU_INFO_FW_VERSION, pm2, out, &len) == B_OK && fw->ver == 0 && fw->feature == 0
		&& g3i_answer(&src, AMDGPU_INFO_FW_VERSION, pdm, out, &len) == B_OK && fw->ver == 0x08004d00
		&& g3i_answer(&src, AMDGPU_INFO_FW_VERSION, pm3, out, &len) == B_BAD_VALUE
		&& g3i_answer(&src, AMDGPU_INFO_FW_VERSION, ps1, out, &len) == B_BAD_VALUE
		&& g3i_answer(&src, AMDGPU_INFO_FW_VERSION, pin, out, &len) == B_BAD_VALUE
		&& g3i_answer(&src, AMDGPU_INFO_FW_VERSION, ppd, out, &len) == B_BAD_VALUE
		&& g3i_answer(&src, AMDGPU_INFO_FW_VERSION, pvc, out, &len) == B_UNSUPPORTED;
	check(fv, "gpu3d info: FW_VERSION ME/SDMA/DMCUB from the headers, MEC2 0, bad index/instance/pad"
		" B_BAD_VALUE, VCN B_UNSUPPORTED");
	/* READ_MMR_REG: Mesa's GB_ADDR_CONFIG read, the status dump, refusals */
	uint32 pgb[4] = { 0x263e, 1, 0xffffffff, 0 }, prb[4] = { 0x263d, 1, 0xffffffff, 0 },
		pspan[4] = { 0x263e, 2, 0xffffffff, 0 }, pcp[4] = { 0x1260 + 0xe24, 6, 0xffffffff, 0 },
		pse[4] = { 0x263e, 1, 0x04, 0 }, psh[4] = { 0x263e, 1, 0x0200, 0 }, pcn[4] = { 0x263e, 129, ~0u, 0 },
		pfl[4] = { 0x263e, 1, ~0u, 1 }, p0c[4] = { 0x263e, 0, ~0u, 0 }, ps0[4] = { 0x263e, 1, 0x0103, 0 };
	sInfoRd = 0;
	bool mm = g3i_answer(&src, AMDGPU_INFO_READ_MMR_REG, pgb, out, &len) == B_OK && len == 4 && u[0] == 0x242
		&& g3i_answer(&src, AMDGPU_INFO_READ_MMR_REG, pcp, out, &len) == B_OK && len == 24
		&& u[0] == (0xdead0000 | 0x2084) && u[5] == (0xdead0000 | 0x2089)
		&& g3i_answer(&src, AMDGPU_INFO_READ_MMR_REG, ps0, out, &len) == B_OK
		&& g3i_answer(&src, AMDGPU_INFO_READ_MMR_REG, p0c, out, &len) == B_OK && len == 0;
	uint32 reads = sInfoRd;
	mm = mm && g3i_answer(&src, AMDGPU_INFO_READ_MMR_REG, prb, out, &len) == B_NOT_ALLOWED
		&& g3i_answer(&src, AMDGPU_INFO_READ_MMR_REG, pspan, out, &len) == B_NOT_ALLOWED
		&& g3i_answer(&src, AMDGPU_INFO_READ_MMR_REG, pse, out, &len) == B_BAD_VALUE
		&& g3i_answer(&src, AMDGPU_INFO_READ_MMR_REG, psh, out, &len) == B_BAD_VALUE
		&& g3i_answer(&src, AMDGPU_INFO_READ_MMR_REG, pcn, out, &len) == B_BAD_VALUE
		&& g3i_answer(&src, AMDGPU_INFO_READ_MMR_REG, pfl, out, &len) == B_BAD_VALUE && sInfoRd == reads;
	uint32 allowed = 0;
	for (uint32 r = 0; r < 0x40000; r++) {
		uint32 pa[4] = { r, 1, ~0u, 0 };
		allowed += g3i_answer(&src, AMDGPU_INFO_READ_MMR_REG, pa, out, &len) == B_OK;
	}
	check(mm && allowed == 18, "gpu3d info: READ_MMR_REG GB_ADDR_CONFIG 0x242 and the CP status block; 18"
		" registers allowed in 2^18, CC_RB_BACKEND_DISABLE and a span past the list B_NOT_ALLOWED with no read,"
		" SE/SH/count/flags checked");
	/* TIMESTAMP, memory, statistics, GPUVM_FAULT, unknown */
	struct drm_amdgpu_memory_info* mi = (void*)out;
	struct drm_amdgpu_info_vram_gtt* vg = (void*)out;
	struct drm_amdgpu_info_gpuvm_fault* vf = (void*)out;
	uint32 p1[4] = { 1 };
	bool me = g3i_answer(&src, AMDGPU_INFO_TIMESTAMP, p0, out, &len) == B_OK && len == 8
		&& out[0] == 0x1489abcdefull && g3i_answer(&src, AMDGPU_INFO_TIMESTAMP, p1, out, &len) == B_BAD_VALUE;
	me = me && g3i_answer(&src, AMDGPU_INFO_MEMORY, p0, out, &len) == B_OK && len == sizeof(*mi)
		&& mi->vram.total_heap_size == 3712ull << 20 && mi->vram.usable_heap_size == 3704ull << 20
		&& mi->vram.heap_usage == 9ull << 20 && mi->vram.max_allocation == (3704ull << 20) * 3 / 4
		&& mi->cpu_accessible_vram.total_heap_size == 3712ull << 20 && mi->gtt.total_heap_size == 8ull << 30
		&& mi->gtt.heap_usage == 1 << 20 && mi->gtt.max_allocation == 6ull << 30;
	me = me && g3i_answer(&src, AMDGPU_INFO_VRAM_GTT, p0, out, &len) == B_OK && len == sizeof(*vg)
		&& vg->vram_size == 3704ull << 20 && vg->vram_cpu_accessible_size == 3704ull << 20
		&& vg->gtt_size == 8ull << 30;
	me = me && g3i_answer(&src, AMDGPU_INFO_VRAM_USAGE, p0, out, &len) == B_OK && out[0] == 9ull << 20
		&& g3i_answer(&src, AMDGPU_INFO_VIS_VRAM_USAGE, p0, out, &len) == B_OK && out[0] == 9ull << 20
		&& g3i_answer(&src, AMDGPU_INFO_GTT_USAGE, p0, out, &len) == B_OK && out[0] == 1 << 20
		&& g3i_answer(&src, AMDGPU_INFO_NUM_EVICTIONS, p0, out, &len) == B_OK && out[0] == 0 && len == 8
		&& g3i_answer(&src, AMDGPU_INFO_VRAM_LOST_COUNTER, p0, out, &len) == B_OK && len == 4 && u[0] == 0
		&& g3i_answer(&src, AMDGPU_INFO_NUM_BYTES_MOVED, p1, out, &len) == B_BAD_VALUE;
	me = me && g3i_answer(&src, AMDGPU_INFO_GPUVM_FAULT, p0, out, &len) == B_OK && len == 16
		&& vf->addr == 0x1234000 && vf->status == 5 && vf->vmhub == 0;
	me = me && g3i_answer(&src, AMDGPU_INFO_ACCEL_WORKING, p0, out, &len) == B_UNSUPPORTED
		&& g3i_answer(&src, AMDGPU_INFO_SENSOR, p1, out, &len) == B_UNSUPPORTED
		&& g3i_answer(&src, AMDGPU_INFO_VIDEO_CAPS, p0, out, &len) == B_UNSUPPORTED
		&& g3i_answer(&src, AMDGPU_INFO_UQ_FW_AREAS, p0, out, &len) == B_UNSUPPORTED
		&& g3i_answer(&src, 0x7fffffff, p0, out, &len) == B_UNSUPPORTED;
	check(me, "gpu3d info: TIMESTAMP hi/lo, MEMORY/VRAM_GTT/usage over the heap and GTT cap, zero statistics,"
		" GPUVM_FAULT, the rest B_UNSUPPORTED");
	/* layout: the offsets ac_gpu_info.c reads, as in Mesa 26.3's copy (pad moved, same layout on x86_64) */
	/* Mesa's copy: device_info 448 (a trailing pad), hw_ip 32 (no userq_num_slots); every field Mesa reads at
	 * the same offset, and a shorter return_size gets the prefix (amdgpu_kms.c's min()) */
	check(sizeof(struct drm_amdgpu_info_device) == 440 && offsetof(struct drm_amdgpu_info_device, high_va_max) == 344
		&& offsetof(struct drm_amdgpu_info_device, tcc_disabled_mask) == 360
		&& offsetof(struct drm_amdgpu_info_device, userq_ip_mask) == 436
		&& sizeof(struct drm_amdgpu_memory_info) == 96 && sizeof(struct drm_amdgpu_info_hw_ip) == 40,
		"gpu3d info: amdgpu_drm.h structure sizes and offsets (Linux 65e4fd94's copy)");
}

static void
gpu3d_submit_cases(void)
{
	/* the client's VM: BO 2 (64 KiB) RWX at 0x100000000, BO 1 read-only at 0x200000000, a PRT range
	 * at 0x300000000 marked executable, BO 3 nowhere */
	struct gpu3d_map maps[3] = {
		{ 0x100000000ull, 0x2000, 0, &sSuBo[2], GPU3D_AMDGPU_VM_PAGE_READABLE | GPU3D_AMDGPU_VM_PAGE_EXECUTABLE },
		{ 0x200000000ull, 0x1000, 0, &sSuBo[1], GPU3D_AMDGPU_VM_PAGE_READABLE },
		{ 0x300000000ull, 0x1000, 0, NULL, GPU3D_AMDGPU_VM_PAGE_EXECUTABLE },
	};
	struct gpu3d_vm vm = { .map = maps, .n = 3, .cap = 3, .max = 3 };
	struct g3s_env e = { false, true, false, &vm };
	sSuF[1] = g3_fence_new(true, false, 5);
	sSuF[2] = g3_fence_new(true, false, 3);
	sSuF[3] = g3_fence_new(false, false, 0);	/* binary, no payload */
	sSuF[4] = g3_fence_new(false, true, 0);		/* binary, signalled */
	struct su* u = su_good();
	/* BO 3 is the user fence BO; it must also be mapped only when listed: it is not listed */
	status_t st = su_run(&e);
	bool ok = st == B_OK && sSuReq.nib == 2 && sSuReq.ib_va[1] == 0x100000020ull && sSuReq.has_uf
		&& sSuReq.uf_bo == &sSuBo[3] && sSuReq.nbos == 2 && sSuReq.bos[0] == &sSuBo[1] && sSuReq.bos[1] == &sSuBo[2]
		&& sSuReq.wf[0] == sSuF[1] && sSuReq.sf[0] == sSuF[2] && sSuReq.sf[1] == sSuF[3];
	check(ok, "SUBMIT validator: the good request (2 IBs, user fence, BOs 1 2 1, a wait and two signals) passes:"
		" 2 IBs, 2 distinct BOs, the fences resolved");
	int bad = 0, n = 0;
	char fails[512] = "";
#define SU_CASE(row, what, mutate, want) do { u = su_good(); mutate; st = su_run(&e); n++; \
	if (st != (want)) { bad++; snprintf(fails + strlen(fails), sizeof(fails) - strlen(fails), " [row %d %s: 0x%x]", \
		row, what, (unsigned)st); } } while (0)
	/* row 1 */
	SU_CASE(1, "reserved", u->s.reserved = 1, B_BAD_VALUE);
	SU_CASE(1, "flag 2", u->s.flags = 2, B_BAD_VALUE);
	SU_CASE(1, "NONBLOCK accepted", u->s.flags = GPU3D_SUBMIT_NONBLOCK, B_OK);
	SU_CASE(1, "ring 1", u->s.ring = 1, B_BAD_VALUE);
	/* step 13 C4: COMPUTE ring 0 with GFX's 32-byte IB alignment, refused while not offered (cmp_off) */
	SU_CASE(1, "engine COMPUTE (offered)", u->s.engine = GPU3D_ENGINE_COMPUTE, B_OK);
	SU_CASE(1, "engine COMPUTE ring 1", (u->s.engine = GPU3D_ENGINE_COMPUTE, u->s.ring = 1), B_BAD_VALUE);
	SU_CASE(4, "engine COMPUTE, IB at +4", (u->s.engine = GPU3D_ENGINE_COMPUTE, u->ib[0].va += 4), B_BAD_VALUE);
	SU_CASE(2, "engine COMPUTE, chunk_count 0 (a dependency job)", (u->s.engine = GPU3D_ENGINE_COMPUTE,
		u->s.chunk_count = 0, u->s.bo_count = 0), B_OK);
	e.cmp_off = true;	/* gpu3d_user_compute false (the default, D19) or the ring not up */
	SU_CASE(1, "engine COMPUTE with user compute off", u->s.engine = GPU3D_ENGINE_COMPUTE, B_UNSUPPORTED);
	SU_CASE(1, "engine GFX with user compute off", (void)0, B_OK);
	SU_CASE(1, "engine DMA with user compute off", (u->s.engine = GPU3D_ENGINE_DMA, u->ch[0].size = 16), B_OK);
	e.cmp_off = false;
	/* step 10: DMA ring 0 is up; its IBs 256-byte aligned (ib[0] at 0x100000000 is, ib[1] at +0x20 is not) */
	SU_CASE(1, "engine DMA (one 256-byte aligned IB)", (u->s.engine = GPU3D_ENGINE_DMA, u->ch[0].size = 16), B_OK);
	SU_CASE(1, "engine DMA ring 1", (u->s.engine = GPU3D_ENGINE_DMA, u->ch[0].size = 16, u->s.ring = 1), B_BAD_VALUE);
	SU_CASE(4, "engine DMA, IB 32-byte but not 256-byte aligned", u->s.engine = GPU3D_ENGINE_DMA, B_BAD_VALUE);
	SU_CASE(4, "engine DMA, IB at +0x80", (u->s.engine = GPU3D_ENGINE_DMA, u->ch[0].size = 16, u->ib[0].va += 0x80),
		B_BAD_VALUE);
	SU_CASE(4, "engine DMA, IB size 6", (u->s.engine = GPU3D_ENGINE_DMA, u->ch[0].size = 16, u->ib[0].size_bytes = 6),
		B_BAD_VALUE);
	SU_CASE(2, "engine DMA, chunk_count 0 (a dependency job)", (u->s.engine = GPU3D_ENGINE_DMA, u->s.chunk_count = 0,
		u->s.bo_count = 0), B_OK);
	SU_CASE(1, "engine 7", u->s.engine = 7, B_BAD_VALUE);
	e.no_ctx = true;
	SU_CASE(1, "context 1 (not a live context of the client)", u->s.context = 1, B_BAD_VALUE);
	e.no_ctx = false;
	SU_CASE(1, "context 3 (a live context of the client)", u->s.context = 3, B_OK);
	e.dead = true;
	SU_CASE(1, "3D dead / ring hung", (void)0, B_NOT_ALLOWED);
	e.dead = false;
	e.dma_off = true;	/* step 10: gpu3d_user_dma false (default true, D15) */
	SU_CASE(1, "engine DMA with user DMA off", (u->s.engine = GPU3D_ENGINE_DMA, u->ch[0].size = 16), B_UNSUPPORTED);
	SU_CASE(1, "engine GFX with user DMA off", (void)0, B_OK);
	e.dma_off = false;
	e.up = false;
	SU_CASE(1, "engine not up", (void)0, B_UNSUPPORTED);
	e.up = true;
	e.lost = true;
	SU_CASE(1, "context lost", (void)0, B_CANCELED);
	e.lost = false;
	/* row 2 */
	SU_CASE(2, "chunk_count 9", u->s.chunk_count = 9, B_BAD_VALUE);
	SU_CASE(2, "bo_count 257", u->s.bo_count = 257, B_BAD_VALUE);
	SU_CASE(2, "wait_count 257", u->s.wait_count = 257, B_BAD_VALUE);
	SU_CASE(2, "signal_count 257", u->s.signal_count = 257, B_BAD_VALUE);
	SU_CASE(2, "chunks pointer not user", u->s.chunks = 16, B_BAD_ADDRESS);
	SU_CASE(2, "bos array past the user range", u->s.bos = SU_USER + sizeof(sSu) - 8, B_BAD_ADDRESS);
	SU_CASE(2, "chunk_count 0 (a dependency job)", (u->s.chunk_count = 0, u->s.bo_count = 0), B_OK);
	/* row 3 */
	SU_CASE(3, "unknown chunk type 0x102", u->ch[1].type = 0x102, B_BAD_VALUE);
	SU_CASE(3, "reserved chunk type 1", u->ch[1].type = 1, B_BAD_VALUE);
	SU_CASE(3, "chunk flags", u->ch[0].flags = 1, B_BAD_VALUE);
	SU_CASE(3, "two IB chunks", (u->s.chunk_count = 3, u->ch[2] = u->ch[0]), B_BAD_VALUE);
	SU_CASE(3, "two user fence chunks", (u->s.chunk_count = 3, u->ch[2] = u->ch[1]), B_BAD_VALUE);
	SU_CASE(3, "user fence size 8", u->ch[1].size = 8, B_BAD_VALUE);
	SU_CASE(3, "chunk data not user", u->ch[1].data = 64, B_BAD_ADDRESS);
	/* row 4 */
	SU_CASE(4, "IB chunk size 0", u->ch[0].size = 0, B_BAD_VALUE);
	SU_CASE(4, "IB chunk size 24", u->ch[0].size = 24, B_BAD_VALUE);
	SU_CASE(4, "17 IBs", u->ch[0].size = 17 * 16, B_BAD_VALUE);
	SU_CASE(4, "IB va not 32-byte aligned", u->ib[0].va += 4, B_BAD_VALUE);
	SU_CASE(4, "IB size 0", u->ib[0].size_bytes = 0, B_BAD_VALUE);
	SU_CASE(4, "IB size 6", u->ib[0].size_bytes = 6, B_BAD_VALUE);
	SU_CASE(4, "IB size 4 MiB", u->ib[0].size_bytes = 4u << 20, B_BAD_VALUE);
	SU_CASE(4, "IB flag CE", u->ib[0].flags = 1, B_BAD_VALUE);
	SU_CASE(4, "IB flag PREAMBLE", u->ib[0].flags = 2, B_BAD_VALUE);
	SU_CASE(4, "IB flag PREEMPT", u->ib[0].flags = 4, B_BAD_VALUE);
	SU_CASE(4, "IB flag RESET_GDS_MAX_WAVE_ID", u->ib[0].flags = 16, B_BAD_VALUE);
	SU_CASE(4, "IB flag SECURE", u->ib[0].flags = 32, B_BAD_VALUE);
	SU_CASE(4, "IB flag TC_WB_NOT_INVALIDATE accepted", u->ib[0].flags = 8, B_OK);
	SU_CASE(4, "IB in the 48-bit hole", u->ib[0].va = 0x800000000000ull, B_BAD_VALUE);
	SU_CASE(4, "IB in the reserved bottom", u->ib[0].va = 0x8000, B_NOT_ALLOWED);
	SU_CASE(4, "IB in the reserved top", u->ib[0].va = 0xffffffffffbf0000ull, B_NOT_ALLOWED);
	SU_CASE(4, "IB unmapped", u->ib[0].va = 0x400000000ull, B_BAD_VALUE);
	SU_CASE(4, "IB in a mapping without EXECUTABLE", u->ib[0].va = 0x200000000ull, B_BAD_VALUE);
	SU_CASE(4, "IB in an executable PRT range", u->ib[0].va = 0x300000000ull, B_BAD_VALUE);
	SU_CASE(4, "IB running past its mapping", u->ib[1].size_bytes = 0x2000, B_BAD_VALUE);
	/* row 5 */
	SU_CASE(5, "user fence reserved", u->uf.reserved = 1, B_BAD_VALUE);
	SU_CASE(5, "user fence offset 4", u->uf.offset = 4, B_BAD_VALUE);
	SU_CASE(5, "user fence offset size - 8 accepted", u->uf.offset = 8192 - 8, B_OK);
	SU_CASE(5, "user fence offset size", u->uf.offset = 8192, B_BAD_VALUE);
	SU_CASE(5, "user fence offset 2^64 - 8", u->uf.offset = ~7ull, B_BAD_VALUE);
	SU_CASE(5, "user fence unknown BO", u->uf.bo = 9, B_BAD_VALUE);
	/* row 6 */
	SU_CASE(6, "unknown BO handle", u->bo[1].handle = 9, B_BAD_VALUE);
	SU_CASE(6, "BO flag 4", u->bo[0].flags = 4, B_BAD_VALUE);
	SU_CASE(6, "BO without a mapping in the VM", u->bo[1].handle = 3, B_BAD_VALUE);
	/* row 7 */
	SU_CASE(7, "unknown wait fence", u->w[0].fence = 9, B_BAD_VALUE);
	SU_CASE(7, "wait flag 2", u->w[0].flags = 2, B_BAD_VALUE);
	SU_CASE(7, "timeline wait at point 0", u->w[0].point = 0, B_BAD_VALUE);
	SU_CASE(7, "timeline wait above last_queued", u->w[0].point = 6, B_BAD_VALUE);
	SU_CASE(7, "timeline wait above last_queued with WAIT_FOR_SUBMIT",
		(u->w[0].point = 6, u->w[0].flags = GPU3D_SYNC_WAIT_FOR_SUBMIT), B_OK);
	SU_CASE(7, "binary wait at point 1", (u->w[0].fence = 4, u->w[0].point = 1), B_BAD_VALUE);
	SU_CASE(7, "binary wait on a signalled payload", (u->w[0].fence = 4, u->w[0].point = 0), B_OK);
	SU_CASE(7, "binary wait without a payload", (u->w[0].fence = 3, u->w[0].point = 0, u->s.signal_count = 1),
		B_BAD_VALUE);
	SU_CASE(7, "binary wait without a payload, WAIT_FOR_SUBMIT", (u->w[0].fence = 3, u->w[0].point = 0,
		u->w[0].flags = GPU3D_SYNC_WAIT_FOR_SUBMIT, u->s.signal_count = 1), B_OK);
	/* row 8 */
	SU_CASE(8, "unknown signal fence", u->g[0].fence = 9, B_BAD_VALUE);
	SU_CASE(8, "signal flags", u->g[0].flags = 1, B_BAD_VALUE);
	SU_CASE(8, "timeline signal not above last_queued", u->g[0].point = 3, B_BAD_VALUE);
	SU_CASE(8, "binary signal at point 1", u->g[1].point = 1, B_BAD_VALUE);
	SU_CASE(8, "one fence signalled twice", u->g[1] = u->g[0], B_BAD_VALUE);
	SU_CASE(8, "timeline waited at 5 and signalled at 6", (u->g[0].fence = 1, u->g[0].point = 6), B_OK);
	SU_CASE(8, "timeline waited at 6 (WAIT_FOR_SUBMIT) and signalled at 6", (u->g[0].fence = 1, u->g[0].point = 6,
		u->w[0].point = 6, u->w[0].flags = GPU3D_SYNC_WAIT_FOR_SUBMIT), B_BAD_VALUE);
	SU_CASE(8, "binary waited and signalled", (u->w[0].fence = 4, u->w[0].point = 0, u->g[1].fence = 4),
		B_BAD_VALUE);
	/* row 9 / row 1: a context handle the client does not have (step 8: no_ctx from the driver), a
	 * negative one (refused by g3s_copy, whatever the driver says) */
	e.no_ctx = true;
	SU_CASE(9, "context 5 (destroyed)", u->s.context = 5, B_BAD_VALUE);
	e.no_ctx = false;
	SU_CASE(9, "context -1", u->s.context = -1, B_BAD_VALUE);
#undef SU_CASE
	char what[700];
	snprintf(what, sizeof(what), "SUBMIT validator: %d cases over rows 1-9 of 7.4 (row 10, the job limits, is the"
		" driver's queue: box test submit-neg) each give their status%s", n, fails);
	check(bad == 0, what);
	for (int i = 1; i <= 4; i++)
		g3_fence_put(sSuF[i]);
}

/* ---- step 13 D19: the compute IB check (g3s_scan) over a fake client memory ---- */
#define SC_PKT3(op, cnt)	(3u << 30 | (uint32)(cnt) << 16 | (uint32)(op) << 8)
#define SC_IB(va, ctl)		SC_PKT3(0x3f, 2), (uint32)(va), (uint32)((uint64)(va) >> 32), (ctl)
#define SC_CHAIN		(1u << 20 | 1u << 23)	/* CHAIN | VALID, as RADV */
static uint32 sScTop[80], sScIb2[16], sScTail[8], sScBig[0x11000];
static const struct { uint64 va; uint32* p; uint32 n; } sScMem[] = {
	{ 0x10000000, sScTop, 80 }, { 0x20000000, sScIb2, 16 }, { 0x30000000, sScTail, 8 }, { 0x40000000, sScBig, 0x11000 },
};

static const uint32*
sc_fetch(void* ctx, uint64 va, uint32 n)
{
	for (unsigned i = 0; i < sizeof(sScMem) / sizeof(sScMem[0]); i++)
		if (va >= sScMem[i].va && va + n * 4ull <= sScMem[i].va + sScMem[i].n * 4ull)
			return sScMem[i].p + (va - sScMem[i].va) / 4;
	return NULL;
}

/* the good stream: every allowed form, then a chain (last) to an IB that chains on to a third */
static uint32
sc_good(void)
{
	static const uint32 top[] = {
		0xffff1000, 0x80000000,					/* a one-dword NOP, a type-2 filler */
		SC_PKT3(0x37, 3), 1u << 20, 0x40000000, 0, 0x1234,	/* WRITE_DATA to memory */
		SC_PKT3(0x40, 4), 0 | 5u << 8, 0xc422, 0, 0x40000000, 0,	/* COPY_DATA GDS_STRMOUT register -> memory */
		SC_PKT3(0x40, 4), 4 | 5u << 8, 0xd000, 0, 0x40000000, 0,	/* COPY_DATA a perf counter -> memory */
		SC_PKT3(0x40, 4), 5 | 0u << 8, 7, 0, 0x2a790 / 4, 0,	/* COPY_DATA immediate -> a register (the CP filters) */
		SC_PKT3(0x3c, 5), 3 | 1u << 4, 0x40000000, 0, 1, ~0u, 4,	/* WAIT_REG_MEM memory */
		SC_PKT3(0x3c, 5), 3, 0xc000, 0, 1, ~0u, 4,		/* WAIT_REG_MEM a user-config register */
		SC_PKT3(0x50, 5), 3u << 20 | 3u << 29, 0x40000000, 0, 0x40001000, 0, 64,	/* DMA_DATA memory -> memory */
		SC_PKT3(0x22, 3), 0x40000000, 0, 0, 7,			/* COND_EXEC over the next packet, to the chain */
		SC_PKT3(0x76, 5), 0x240, 1, 2, 3, 4, 5,			/* SET_SH_REG */
		SC_IB(0x20000000, 8 | SC_CHAIN),			/* the chain, last (dword 58) */
	};
	static const uint32 ib2[] = { 0xffff1000, 0xffff1000, 0xffff1000, 0xffff1000, SC_IB(0x30000000, 4 | SC_CHAIN) };
	memset(sScTop, 0, sizeof(sScTop));
	memcpy(sScTop, top, sizeof(top));
	memcpy(sScIb2, ib2, sizeof(ib2));
	for (int i = 0; i < 4; i++)
		sScTail[i] = i % 2 != 0 ? 0x80000000 : 0xffff1000;	/* NOP, type-2, NOP, type-2 */
	return sizeof(top) / 4;
}

static struct g3s_req sScReq;

static status_t
sc_run(uint32 n, struct g3s_blob** b, struct g3s_refusal* w)
{
	sScReq.nib = 1;
	sScReq.ib[0] = (struct gpu3d_amdgpu_ib){ 0x10000000, n * 4, 0 };
	*w = (struct g3s_refusal){ 0 };
	return g3s_scan(sc_fetch, NULL, &sScReq, b, w);
}

static void
gpu3d_scan_cases(void)
{
	struct g3s_blob* b;
	struct g3s_refusal w;
	const uint32 nop4[4] = { SC_PKT3(0x10, 2), 0, 0, 0 };
	uint32 n = sc_good();
	status_t st = sc_run(n, &b, &w);
	bool ok = st == B_OK && b != NULL && b->top[0] == 0 && b->len[0] == n + 12 && b->ndw == n + 12
		&& memcmp(b->dw, sScTop, (n - 4) * 4) == 0 && memcmp(b->dw + n - 4, nop4, 16) == 0
		&& memcmp(b->dw + n, sScIb2, 4 * 4) == 0 && memcmp(b->dw + n + 4, nop4, 16) == 0
		&& memcmp(b->dw + n + 8, sScTail, 4 * 4) == 0;
	free(b);
	/* two top-level IBs: the second flattened copy at the next 32-byte boundary, the gap one-dword NOPs */
	sScReq.nib = 2;
	sScReq.ib[0] = (struct gpu3d_amdgpu_ib){ 0x10000000, n * 4, 0 };
	sScReq.ib[1] = (struct gpu3d_amdgpu_ib){ 0x30000000, 16, 0 };
	st = g3s_scan(sc_fetch, NULL, &sScReq, &b, &w);
	ok &= st == B_OK && b != NULL && b->top[1] == ((n + 12 + 7) & ~7u) && b->len[1] == 4 && b->ndw == b->top[1] + 4
		&& b->dw[n + 12] == 0xffff1000 && memcmp(b->dw + b->top[1], sScTail, 16) == 0;
	free(b);
	check(ok, "gpu3d compute IB check (D19): the good stream (NOPs, type-2, WRITE_DATA, COPY_DATA from user-config and"
		" perf registers, WAIT_REG_MEM memory and user-config, DMA_DATA memory, COND_EXEC to the chain, SET_SH_REG, a chain"
		" to an IB that chains on) is copied flattened: each chain a 4-dword NOP followed by the chained IB; a second"
		" top-level IB at the next 32-byte boundary");
	int bad = 0, cases = 0;
	char fails[600] = "";
#define SC_CASE(what, mutate, want) do { n = sc_good(); mutate; st = sc_run(n, &b, &w); cases++; \
	if (st != (want) || (st == B_NOT_ALLOWED) != (w.why != NULL) || (st != B_OK) != (b == NULL)) { bad++; \
		snprintf(fails + strlen(fails), sizeof(fails) - strlen(fails), " [%s: 0x%x]", what, (unsigned)st); } \
	free(b); } while (0)
	SC_CASE("type-0 packet", sScTop[1] = 0x00001234, B_NOT_ALLOWED);
	SC_CASE("type-1 packet", sScTop[1] = 0x40000000, B_NOT_ALLOWED);
	SC_CASE("packet past the IB end", (sScTop[0] = SC_PKT3(0x37, 3), n = 3), B_NOT_ALLOWED);
	SC_CASE("NOP with count 0x3ffe past the end", sScTop[0] = SC_PKT3(0x10, 0x3ffe), B_NOT_ALLOWED);
	SC_CASE("a nested IB2 (not chained)", sScTop[61] &= ~(1u << 20), B_NOT_ALLOWED);
	SC_CASE("chain with PRIV", sScTop[61] |= 1u << 31, B_NOT_ALLOWED);
	SC_CASE("chain with VMID 3", sScTop[61] |= 3u << 24, B_NOT_ALLOWED);
	SC_CASE("chain of size 0", sScTop[61] &= ~0xfffffu, B_NOT_ALLOWED);
	SC_CASE("chain not dword aligned", sScTop[59] |= 2, B_NOT_ALLOWED);
	SC_CASE("chain unmapped", sScTop[59] = 0x50000000, B_NOT_ALLOWED);
	SC_CASE("chain running past its mapping", sScTop[61] += 9, B_NOT_ALLOWED);
	SC_CASE("chain in the second IB with PRIV", sScIb2[7] |= 1u << 31, B_NOT_ALLOWED);
	SC_CASE("chain not last in its IB", (sScTop[62] = 0x80000000, n = 63), B_NOT_ALLOWED);
	SC_CASE("INDIRECT_BUFFER count 3 (COND_INDIRECT_BUFFER)", (sScTop[58] = SC_PKT3(0x3f, 3), sScTop[62] = 0, n = 63),
		B_NOT_ALLOWED);
	SC_CASE("INDIRECT_BUFFER_CONST", sScTop[58] = SC_PKT3(0x33, 2), B_NOT_ALLOWED);
	SC_CASE("INDIRECT_BUFFER_PRIV", sScTop[58] = SC_PKT3(0x32, 2), B_NOT_ALLOWED);
	SC_CASE("PRED_EXEC", sScTop[0] = SC_PKT3(0x23, 0), B_NOT_ALLOWED);
	SC_CASE("an IB chained to itself (never ends)", (sScTop[0] = SC_PKT3(0x3f, 2), sScTop[1] = 0x10000000, sScTop[2] = 0,
		sScTop[3] = 4 | SC_CHAIN, n = 4), B_NOT_ALLOWED);
	SC_CASE("a chain to 0x11000 dwords", (sScTop[59] = 0x40000000, sScTop[61] = 0x11000 | SC_CHAIN), B_NOT_ALLOWED);
	SC_CASE("DMA_DATA DAS (register destination)", sScTop[45] |= 1u << 27, B_NOT_ALLOWED);
	SC_CASE("DMA_DATA SAS (register source)", sScTop[45] |= 1u << 26, B_NOT_ALLOWED);
	SC_CASE("DMA_DATA count 4", sScTop[39] = SC_PKT3(0x50, 4), B_NOT_ALLOWED);
	SC_CASE("COPY_DATA from GCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32", sScTop[9] = 0x0a54c / 4, B_NOT_ALLOWED);
	SC_CASE("COPY_DATA perf from 0x2953", sScTop[15] = 0x0a54c / 4, B_NOT_ALLOWED);
	SC_CASE("COPY_DATA from a register with high bits", sScTop[9] = 0x1c422, B_NOT_ALLOWED);
	SC_CASE("COPY_DATA count 5", sScTop[7] = SC_PKT3(0x40, 5), B_NOT_ALLOWED);
	SC_CASE("WAIT_REG_MEM on GCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32", sScTop[34] = 0x0a54c / 4, B_NOT_ALLOWED);
	SC_CASE("WAIT_REG_MEM MEM_SPACE 2 on 0x2953", (sScTop[26] = 3 | 2u << 4, sScTop[27] = 0x2953), B_NOT_ALLOWED);
	SC_CASE("COND_EXEC skip into a packet", sScTop[50] = 6, B_NOT_ALLOWED);
	SC_CASE("COND_EXEC skip across the chain", sScTop[50] = 8, B_NOT_ALLOWED);
	SC_CASE("COND_EXEC skip to the end of an IB without a chain", (sScTop[50] = 7, n = 58), B_OK);
	SC_CASE("COND_EXEC skip past the end", (sScTop[50] = 8, n = 58), B_NOT_ALLOWED);
	SC_CASE("COND_EXEC count 2", (sScTop[46] = SC_PKT3(0x22, 2), sScTop[50] = 0x80000000), B_NOT_ALLOWED);
	SC_CASE("COND_EXEC with EXEC_COUNT above 14 bits", sScTop[50] = 0x4007, B_NOT_ALLOWED);
#undef SC_CASE
	/* INDIRECT_BUFFER of count 1 and 0, its dword 3 past the end of an IB that fills the blob's first 1024 dwords: refused
	 * without reading it (-fsanitize=address sees the read) */
	for (uint32 cnt = 0; cnt < 2; cnt++) {
		for (int i = 0; i < 1024; i++)
			sScBig[i] = 0xffff1000;
		sScBig[1024 - (cnt + 2)] = SC_PKT3(0x3f, cnt);
		sScReq.nib = 1;
		sScReq.ib[0] = (struct gpu3d_amdgpu_ib){ 0x40000000, 4096, 0 };
		st = g3s_scan(sc_fetch, NULL, &sScReq, &b, &w);
		cases++;
		if (st != B_NOT_ALLOWED || w.off != 1024 - (cnt + 2) || b != NULL)
			bad++;
	}
	/* the refusal names the IB, the dword and the header; a top-level IB outside every mapping is B_BAD_VALUE */
	n = sc_good();
	sScTop[61] |= 1u << 31;
	st = sc_run(n, &b, &w);
	ok = st == B_NOT_ALLOWED && w.va == 0x10000000 && w.off == 58 && w.hdr == SC_PKT3(0x3f, 2) && b == NULL;
	sScReq.nib = 1;
	sScReq.ib[0] = (struct gpu3d_amdgpu_ib){ 0x60000000, 16, 0 };
	ok &= g3s_scan(sc_fetch, NULL, &sScReq, &b, &w) == B_BAD_VALUE && b == NULL;
	char what[800];
	snprintf(what, sizeof(what), "gpu3d compute IB check (D19): %d refused/accepted streams give their status%s; the"
		" refusal names IB, dword and header; an unmapped top-level IB is B_BAD_VALUE", cases, fails);
	check(bad == 0 && ok, what);
}

/*
 * P3.2b: the dry plan-detect of each HDMI link, head 1 dark and lit (0.4.0~p32a-2, one boot each,
 * tests/fixtures/p32b-detect-*.txt): every write inside GATE_DDC; the classifier refuses a write
 * outside it (OTG, HPD, DIG, another DIO_MEM_PWR_CTRL bit)
 */
static void
detect_plan_cases(const char* dir)
{
	static const char* const kPlan[] = { "p32b-detect-dark-link0.txt", "p32b-detect-dark-link1.txt",
		"p32b-detect-lit-link0.txt", "p32b-detect-lit-link1.txt" };
	char what[200], path[512], line[256];
	for (size_t i = 0; i < sizeof(kPlan) / sizeof(kPlan[0]); i++) {
		uint32 n = 0, out = 0;
		snprintf(path, sizeof(path), "%s/%s", dir, kPlan[i]);
		FILE* f = fopen(path, "r");
		while (f != NULL && fgets(line, sizeof(line), f) != NULL) {
			unsigned seq, b, v, o;
			if (sscanf(line, "%u g6 R 0x%x new 0x%x old 0x%x", &seq, &b, &v, &o) == 4) {
				n++;
				out += !rdcn_ddc_allowed(b / 4, v);
			}
		}
		if (f != NULL)
			fclose(f);
		snprintf(what, sizeof(what), "replay %s through GATE_DDC: %u writes, %u outside", kPlan[i], n,
			out);
		check(n == 11 && out == 0, what);
	}
	check(!rdcn_ddc_allowed(0x14004 / 4, 0) && !rdcn_ddc_allowed(0x14f70 / 4, 0)
		&& !rdcn_ddc_allowed(0x1552c / 4, 0) && !rdcn_ddc_allowed(0x14e78 / 4, 3)
		&& !rdcn_ddc_allowed(0x14de0 / 4, 0) && !rdcn_ddc_allowed(0x1763c / 4, 0)
		&& rdcn_ddc_allowed(0x14ddc / 4, 0) && rdcn_ddc_allowed(0x14e78 / 4, 1),
		"GATE_DDC refuses OTG0, HPD, DIG0 FE, DIO_MEM_PWR_CTRL bit 1 and the range edges");
}

/*
 * P3.1b the poweroff scope (head 0 DPMS off: khz 0, neither frontend nor reprogram), frozen from
 * the dry plans of 0.4.0~p31a-1 (tests/fixtures/p3-dpms-*-plan.txt): each plan in its scope,
 * classified as counted. The head-0 ON with head 1 lit at its timing refuses DC's 7 timing-sync
 * writes to head 1 (so the machine refuses a head-0 off while head 1 is live). Mutations of the
 * head-0 off with head 1 lit: another pipe, an on form, a lower SMU bound, head 1 outside its budget
 */
static void
poweroff_cases(const char* dir)
{
	static struct gm_replay r, lit;
	char what[400];
	static const struct { const char* name; struct gm_scope s; uint32 n, regs, open, same, trig,
		bud, shared, smu, ref, cmds; } kPlan[] = {
		{ "p3-dpms-head0-off-plan.txt", { 0, { 0, 1 }, 0, 0 }, 98, 83, 44, 0, 0, 0, 46, 3, 0, 4 },
		{ "p3-dpms-head0-on-plan.txt", { 0, { 0, 1 }, 148500, 0, false, true }, 394, 215, 252, 0, 1, 0,
			112, 21, 0, 7 },
		{ "p3-dpms-head0-off-lit-plan.txt", { 0, { 0, 1 }, 0, 148500 }, 186, 163, 44, 67, 4, 9, 54, 3,
			0, 4 },
		{ "p3-dpms-head0-on-lit-plan.txt", { 0, { 0, 1 }, 148500, 148500, false, true }, 496, 292, 253,
			77, 5, 0, 140, 6, 7, 7 },
		{ "p3-dpms-head1-off-plan.txt", { 1, { 0, 1 }, 0, 148500 }, 186, 163, 44, 68, 4, 8, 54, 3, 0, 4 },
		{ "p3-dpms-head1-on-plan.txt", { 1, { 0, 1 }, 74250, 148500 }, 483, 287, 250, 69, 5, 8, 140, 3,
			0, 7 },
	};
	for (size_t i = 0; i < sizeof(kPlan) / sizeof(kPlan[0]); i++) {
		uint32 bad, n, writes = 0;
		printf("     %s, refusals:\n", kPlan[i].name);
		uint32 ref = replay(dir, kPlan[i].name, &kPlan[i].s, true, i == 2 ? &lit : &r, &bad, &n);
		const struct gm_replay* q = i == 2 ? &lit : &r;
		for (int c = 0; c < GM_COUNT; c++)
			writes += q->count[c];
		snprintf(what, sizeof(what), "replay %s (head %d, %u kHz, other %u kHz%s): %u writes, %u"
			" registers; open %u, same %u, trigger %u, budget %u, shared %u, SMU %u, DMUB %u, refused"
			" %u; DMUB commands %u, refused %u", kPlan[i].name, kPlan[i].s.head, kPlan[i].s.khz,
			kPlan[i].s.other_khz, kPlan[i].s.reprogram ? ", reprogram" : "", writes, q->n,
			q->count[GM_OPEN], q->count[GM_SAME], q->count[GM_TRIGGER], q->count[GM_BUDGET],
			q->count[GM_SHARED], q->count[GM_SMU], q->count[GM_DMUB], ref, n, bad);
		check(ref == kPlan[i].ref && bad == 0 && writes == kPlan[i].n && q->n == kPlan[i].regs
			&& q->count[GM_OPEN] == kPlan[i].open && q->count[GM_SAME] == kPlan[i].same
			&& q->count[GM_TRIGGER] == kPlan[i].trig && q->count[GM_BUDGET] == kPlan[i].bud
			&& q->count[GM_SHARED] == kPlan[i].shared && q->count[GM_SMU] == kPlan[i].smu
			&& q->count[GM_DMUB] == n + 1 && n == kPlan[i].cmds, what);	/* + the GPINT notify */
	}
	/* the head-0 off with head 1 lit: its own instances open, head 1 inside its budget only */
	const struct gm_scope* po = &kPlan[2].s;
	static const struct { uint32 b, v; int want; const char* what; } kReg[] = {
		{ 0x14004, 0x00010300, GM_OPEN, "OTG0_OTG_CONTROL off (own)" },
		{ 0x174b4, 0x00000000, GM_OPEN, "UNIPHYA_LINK_CNTL (own link)" },
		{ 0x14328, 0x00000001, GM_TRIGGER, "OTG1 lock (recorded)" },
		{ 0x0ef90, 0x0d092492, GM_BUDGET, "HUBPREQ1 DLG (another budget)" },
		{ 0x14404, 0x00000001, GM_REFUSED, "OTG2_OTG_CONTROL on (another pipe)" },
		{ 0x0f1ac, 0x000f0020, GM_REFUSED, "HUBP2_DCHUBP_CNTL unblank (another pipe)" },
		{ 0x14204, 0x00000000, GM_REFUSED, "OTG1_OTG_CONTROL off (head 1)" },
		{ 0x141a8, 0x00000a4f, GM_REFUSED, "OTG1_OTG_H_TOTAL (head 1 timing)" },
		{ 0x141e4, 0x00010014, GM_REFUSED, "OTG1 TRIGA (the ON's timing sync)" },
		{ 0x0ee3c, 0x000f0013, GM_REFUSED, "HUBP1_DCHUBP_CNTL blank (head 1)" },
		{ 0x1552c + 0x400, 0x00000000, GM_REFUSED, "DIG1_DIG_FE_CNTL (link 1)" },
		{ 0x174b4 + 0x8, 0x00000000, GM_REFUSED, "UNIPHYB_LINK_CNTL (link 1)" },
		{ 0x00404, 0x00000001, GM_REFUSED, "PHYPLL1_PIXCLK_RESYNC_CNTL (PLL 1)" },
	};
	for (size_t i = 0; i < sizeof(kReg) / sizeof(kReg[0]); i++) {
		snprintf(what, sizeof(what), "poweroff scope, head 1 lit [0x%05x] <- 0x%08x (%s): %s",
			kReg[i].b, kReg[i].v, kReg[i].what, gm_class_name[kReg[i].want]);
		check(mutate(&lit, po, kReg[i].b, kReg[i].v) == kReg[i].want, what);
	}
	/* SMU: head 1's pixel clock bounds dispclk, dppclk, dcfclk and deep sleep (recorded: 0x08 = 11) */
	static const struct { uint32 msg, param; bool ok; } kSmu[] = {
		{ 0x08, 11, true }, { 0x08, 10, false }, { 0x04, 149, true }, { 0x04, 148, false },
		{ 0x06, 100, false }, { 0x07, 200, true }, { 0x07, 199, false },
	};
	for (size_t i = 0; i < sizeof(kSmu) / sizeof(kSmu[0]); i++) {
		snprintf(what, sizeof(what), "poweroff scope, head 1 lit at 148.5 MHz: SMU 0x%02x = %u MHz: %s",
			kSmu[i].msg, kSmu[i].param, kSmu[i].ok ? "allowed" : "REFUSED");
		check(gm_smu_ok(kSmu[i].msg, kSmu[i].param, po->other_khz) == kSmu[i].ok, what);
	}
	/* DMUB: link 0's off forms only (recorded), no on form, nothing of link 1, clocks bounded */
	static const struct { uint32 c[5]; bool ok; const char* what; } kCmd[] = {
		{ { 60u << 24 | 1 << 8 | 128, 0x00020000, 0, 0xf60c0001 }, true,
			"TRANSMITTER disable UNIPHYA (recorded)" },
		{ { 16u << 24 | 2 << 8 | 128, 0, 0x010f0014, 0xff }, true, "SET_PIXEL_CLOCK off PLL0 (recorded)" },
		{ { 73, 0x0002533c, 0x000247a3, 0x00030d40, 0x000029b1 }, true, "NOTIFY_CLOCKS (recorded)" },
		{ { 16u << 24 | 2 << 8 | 128, 0x0016a8c8, 0x00021e14, 0, 0 }, false,
			"SET_PIXEL_CLOCK on PLL0 (an on form)" },
		{ { 12u << 24 | 128, 0x04020f00, 0x00003a02, 0 }, false, "STREAM_SETUP DIG0 (an on form)" },
		{ { 60u << 24 | 1 << 8 | 128, 0x04020100, 0x00003a02, 0xf6000001 }, false,
			"TRANSMITTER enable UNIPHYA (an on form)" },
		{ { 60u << 24 | 1 << 8 | 128, 0x00020001, 0, 0xf60c0002 }, false,
			"TRANSMITTER disable UNIPHYB (head 1's)" },
		{ { 16u << 24 | 2 << 8 | 128, 0, 0x010f0015, 0xff }, false, "SET_PIXEL_CLOCK off PLL1 (head 1's)" },
		{ { 73, 0x000186a0, 0x000247a3, 0x00030d40, 0x000029b1 }, false,
			"NOTIFY_CLOCKS dispclk 100 MHz (under head 1's)" },
	};
	for (size_t i = 0; i < sizeof(kCmd) / sizeof(kCmd[0]); i++) {
		snprintf(what, sizeof(what), "poweroff scope, head 1 lit: DMUB %08x %08x %08x %08x (%s): %s",
			kCmd[i].c[0], kCmd[i].c[1], kCmd[i].c[2], kCmd[i].c[3], kCmd[i].what,
			kCmd[i].ok ? "allowed" : "REFUSED");
		check(gm_dmub_ok(po, kCmd[i].c) == kCmd[i].ok, what);
	}
	/*
	 * P3.1d: the real head-0 off of 0.4.0~p31b-1 (head 1 dark) refused exactly SMU 0x12 = 7
	 * (SetDisplayIdleOptimizations: no display left), which its dry plan did not record; without
	 * that message (the backend's update_clocks hook, dc_backend.c w_clocks) it replays clean,
	 * the later SMU 0x07 = 1, DPPCLK_DTO_CTRL x4, NOTIFY_CLOCKS and GPINT notify included
	 */
	const struct gm_scope* dark = &kPlan[0].s;
	uint32 bad, n, ref = replay(dir, "p3-dpms-head0-off-p31d-real.txt", dark, true, &r, &bad, &n);
	snprintf(what, sizeof(what), "replay p3-dpms-head0-off-p31d-real.txt (the P3.1d failure): %u"
		" refused (want 1: SMU 0x12 = 7), SMU %u, DMUB commands %u, refused %u", ref,
		r.count[GM_SMU], n, bad);
	check(ref == 1 && r.count[GM_SMU] == 5 && n == 4 && bad == 0, what);
	sSkipLo = 851;	/* C2PMSG_91, _83 = 7, _67 = 0x12 (853 is the host's put-back, not recorded) */
	sSkipHi = 854;
	ref = replay(dir, "p3-dpms-head0-off-p31d-real.txt", dark, true, &r, &bad, &n);
	sSkipLo = 1;
	sSkipHi = 0;
	snprintf(what, sizeof(what), "replay the P3.1d failure without the 0x12 message (the fix):"
		" %u refused, SMU %u, DMUB commands %u, refused %u", ref, r.count[GM_SMU], n, bad);
	check(ref == 0 && r.count[GM_SMU] == 3 && n == 4 && bad == 0, what);
	/* the gate's 0x12 rule after the dry plan: 0 only (idle optimisations off); 7 aborts */
	replay(dir, kPlan[0].name, dark, false, &r, &bad, &n);
	static const struct { uint32 param; int want; } kIdle[] = { { 7, GM_REFUSED }, { 0, GM_SMU } };
	for (size_t i = 0; i < sizeof(kIdle) / sizeof(kIdle[0]); i++) {
		static struct gm_replay q;
		q = r;
		gm_replay_write(&q, dark, 0x58a4c / 4, kIdle[i].param, 0);
		int c = gm_replay_write(&q, dark, 0x58a0c / 4, 0x12, 0x06);
		snprintf(what, sizeof(what), "poweroff scope, head 1 dark: SMU 0x12 = %u after the dry plan:"
			" %s", kIdle[i].param, gm_class_name[kIdle[i].want]);
		check(c == kIdle[i].want, what);
	}
}

/*
 * Head 0 on link 1 (its monitor on the second HDMI port), head 1 none or on link 0: the scopes
 * follow the link. shortcut: rules only, no recorded head-0 plan on link 1 to replay; add one
 * (plan-dpms 0 off|on on that wiring) to the poweroff cases once recorded
 */
static void
swapped_link_cases(void)
{
	static const struct { uint32 b; bool link1; const char* what; } kReg[] = {
		{ 0x1592c, true, "DIG1_DIG_FE_CNTL" }, { 0x1552c, false, "DIG0_DIG_FE_CNTL" },
		{ 0x174bc, true, "UNIPHYB_LINK_CNTL" }, { 0x174b4, false, "UNIPHYA_LINK_CNTL" },
		{ 0x00404, true, "PHYPLL1_PIXCLK_RESYNC_CNTL" }, { 0x00400, false, "PHYPLL0_PIXCLK_RESYNC_CNTL" },
	};
	static const struct { uint32 c[4]; bool link1, on; const char* what; } kCmd[] = {
		{ { 60u << 24 | 1 << 8 | 128, 0x00020001, 0, 0xf60c0002 }, true, false, "TRANSMITTER disable UNIPHYB" },
		{ { 60u << 24 | 1 << 8 | 128, 0x00020000, 0, 0xf60c0001 }, false, false, "TRANSMITTER disable UNIPHYA" },
		{ { 16u << 24 | 2 << 8 | 128, 0, 0x010f0015, 0xff }, true, false, "SET_PIXEL_CLOCK off PLL1" },
		{ { 16u << 24 | 2 << 8 | 128, 0, 0x010f0014, 0xff }, false, false, "SET_PIXEL_CLOCK off PLL0" },
		{ { 60u << 24 | 1 << 8 | 128, 0x04020101, 14850, 0xf6000002 }, true, true, "TRANSMITTER enable UNIPHYB" },
		{ { 60u << 24 | 1 << 8 | 128, 0x04020100, 14850, 0xf6000001 }, false, true, "TRANSMITTER enable UNIPHYA" },
		{ { 16u << 24 | 2 << 8 | 128, 1485000, 0x00021e15, 0 }, true, true, "SET_PIXEL_CLOCK on PLL1, OTG0" },
		{ { 16u << 24 | 2 << 8 | 128, 1485000, 0x00021e14, 0 }, false, true, "SET_PIXEL_CLOCK on PLL0, OTG0" },
		{ { 12u << 24 | 128, 0x04020f01, 14850, 0 }, true, true, "STREAM_SETUP DIG1" },
		{ { 12u << 24 | 128, 0x04020f00, 14850, 0 }, false, true, "STREAM_SETUP DIG0" },
	};
	char what[200];
	for (int two = 0; two < 2; two++) {
		const struct gm_scope off = { 0, { 1, two ? 0 : ~0u }, 0, two ? 74250 : 0 };
		const struct gm_scope on = { 0, { 1, two ? 0 : ~0u }, 148500, two ? 74250 : 0, false, true };
		const struct gm_scope h1 = { 1, { 1, 0 }, 0, 148500 };
		for (size_t i = 0; i < sizeof(kReg) / sizeof(kReg[0]); i++) {
			int want = kReg[i].link1 ? GM_OPEN : GM_REFUSED;
			snprintf(what, sizeof(what), "head 0 on link 1, head 1 %s, off and on: %s %s",
				two ? "on link 0" : "none", kReg[i].what, gm_class_name[want]);
			check(gm_reg_class(&off, kReg[i].b / 4, 1, 0, 0) == want
				&& gm_reg_class(&on, kReg[i].b / 4, 1, 0, 0) == want
				&& (!two || gm_reg_class(&h1, kReg[i].b / 4, 1, 0, 0)
					== (kReg[i].link1 ? GM_REFUSED : GM_OPEN)), what);
		}
		for (size_t i = 0; i < sizeof(kCmd) / sizeof(kCmd[0]); i++) {
			snprintf(what, sizeof(what), "head 0 on link 1, head 1 %s: DMUB %s %s", two ? "on link 0"
				: "none", kCmd[i].what, kCmd[i].link1 ? "allowed" : "REFUSED");
			check(gm_dmub_ok(&on, kCmd[i].c) == kCmd[i].link1
				&& gm_dmub_ok(&off, kCmd[i].c) == (kCmd[i].link1 && !kCmd[i].on)
				&& (!two || kCmd[i].on || gm_dmub_ok(&h1, kCmd[i].c) == !kCmd[i].link1), what);
		}
	}
	uint32 kind[2] = { DCN_CONN_HDMI, DCN_CONN_HDMI };
	bool one[2] = { false, true }, both[2] = { true, true };
	check(rdcn_head1_pick(kind, one, 2, 1) == ~0u && rdcn_head1_pick(kind, both, 2, 1) == 0,
		"head 0 on link 1: head 1 none while link 0 is empty, link 0 once it has a sink");
}

/*
 * P3.3c both heads live: the head-0 dry plans of 0.4.0~p33a-3 with head 1 lit at 720p60 and 1080p60
 * (tests/fixtures/p33c-*.txt: the P2c.4 six modes, each with its stacked return to native, and DPMS
 * off / on). Refused: only DC's timing sync of head 1 (OPP1 DPG_DIMENSIONS, OTG1 TRIGA,
 * FORCE_COUNT_NOW, VERT_SYNC: 7 writes) when head 0 goes to head 1's timing; the backend now sets
 * disable_timing_sync, so with those writes left out every plan is clean. Head 1's DPP DTO, which
 * DC re-ratios when head 0 moves the global dppclk (refused before P3.3c), is budget; the stacked
 * replay carries the forward plan's writes, so the return's DTO drop is classified as on hardware
 */
static void
both_heads_cases(const char* dir)
{
	static struct gm_replay r;
	char name[64], what[300];
	static const struct { const char* m; uint32 khz; } kMode[] = { { "m1280", 74250 },
		{ "m1024", 65000 }, { "m800", 40000 }, { "m640", 25175 }, { "m1680", 147100 },
		{ "m720", 27000 } };
	/* the timing-sync writes (seq) per fixture; 0: none */
	static const struct { const char* name; uint32 lo; } kSync[] = {
		{ "p33c-h720-m1280.txt", 1848 }, { "p33c-h1080-m1280-return.txt", 2334 },
		{ "p33c-h1080-m1024-return.txt", 2334 }, { "p33c-h1080-m800-return.txt", 2338 },
		{ "p33c-h1080-m640-return.txt", 2338 }, { "p33c-h1080-m1680-return.txt", 2317 },
		{ "p33c-h1080-m720-return.txt", 2338 },
	};
	for (int h = 0; h < 2; h++) {
		uint32 other = h ? 148500 : 74250;
		const char* hn = h ? "h1080" : "h720";
		for (size_t i = 0; i < 2 * (sizeof(kMode) / sizeof(kMode[0])) + 2; i++) {
			size_t mi = i / 2;
			bool dpms = mi == sizeof(kMode) / sizeof(kMode[0]), back = i & 1;
			struct gm_scope s = { 0, { 0, 1 }, dpms && !back ? 0 : back ? 148500 : kMode[mi].khz, other,
				false, !dpms || back };
			if (dpms)
				snprintf(name, sizeof(name), "p33c-%s-dpms-%s.txt", hn, back ? "on" : "off");
			else
				snprintf(name, sizeof(name), "p33c-%s-%s%s.txt", hn, kMode[mi].m, back ? "-return" : "");
			uint32 lo = 0;
			for (size_t k = 0; k < sizeof(kSync) / sizeof(kSync[0]); k++)
				if (strcmp(kSync[k].name, name) == 0)
					lo = kSync[k].lo;
			uint32 bad, n, ref = replay(dir, name, &s, true, &r, &bad, &n), bud = r.count[GM_BUDGET];
			sSkipLo = lo != 0 ? lo : 1;
			sSkipHi = lo != 0 ? lo + 6 : 0;
			uint32 bad2, n2, ref2 = replay(dir, name, &s, false, &r, &bad2, &n2);
			sSkipLo = 1;
			sSkipHi = 0;
			snprintf(what, sizeof(what), "replay %s (head 0, %u kHz, other %u kHz): refused %u (want %u:"
				" the timing sync), budget %u, DMUB commands %u refused %u; without the sync: refused %u",
				name, s.khz, other, ref, lo ? 7 : 0, bud, n, bad, ref2);
			check(ref == (lo ? 7u : 0u) && bad == 0 && bad2 == 0 && n > 0 && ref2 == 0, what);
			if (back || dpms)
				continue;
			/* the return on top of the forward plan's writes (the real sequence) */
			replay(dir, name, &s, false, &r, &bad, &n);
			snprintf(name + strlen(name) - 4, sizeof(name) - strlen(name) + 4, "-return.txt");
			struct gm_scope b = s;
			b.khz = 148500;
			sStack = true;
			ref = replay(dir, name, &b, false, &r, &bad, &n);
			bud = r.count[GM_BUDGET];
			snprintf(what, sizeof(what), "stacked %s after the forward plan: refused %u (want %u),"
				" budget %u", name, ref, h ? 7 : 0, bud);
			check(ref == (h ? 7u : 0u) && bad == 0, what);
		}
	}
	/* the DTO rule, after the 1024x768 plan under head 1 at 720p (head 1's DTO 0xbf, SetDppclk 100 MHz) */
	const struct gm_scope s = { 0, { 0, 1 }, 65000, 74250, false, true };
	uint32 bad, n;
	replay(dir, "p33c-h720-m1024.txt", &s, false, &r, &bad, &n);
	static const struct { uint32 b, v; int want; const char* what; } kDto[] = {
		{ 0x00568, 0x00ff00c0, GM_BUDGET, "head 1's DTO raised" },
		{ 0x00568, 0x00ff00be, GM_BUDGET, "dropped to 74.5 MHz at 100 MHz (over 74.25)" },
		{ 0x00568, 0x00ff00bd, GM_REFUSED, "dropped to 74.1 MHz (under head 1's clock)" },
		{ 0x00568, 0x00fe00c0, GM_REFUSED, "modulo 0xfe" },
		{ 0x0056c, 0x00ff00c0, GM_REFUSED, "DPPCLK2 (another pipe)" },
		{ 0x00564, 0x00ff0010, GM_OPEN, "DPPCLK0 (head 0's own)" },
	};
	for (size_t i = 0; i < sizeof(kDto) / sizeof(kDto[0]); i++) {
		snprintf(what, sizeof(what), "both heads, DTO [0x%05x] <- 0x%08x (%s): %s", kDto[i].b,
			kDto[i].v, kDto[i].what, gm_class_name[kDto[i].want]);
		check(mutate(&r, &s, kDto[i].b, kDto[i].v) == kDto[i].want, what);
	}
	/* the wide desktop's set: head 0's surface moves in the front-end scope with head 1 lit at the same
	 * timing: its own HUBP's address, pitch and viewport are open as before, head 1's stay refused */
	const struct gm_scope fe = { 0, { 0, 1 }, 148500, 148500, true, false };
	check(mutate(&r, &fe, HUBP0_ADDRESS, 0x800000) == GM_OPEN
		&& mutate(&r, &fe, HUBP0_SURFACE_PITCH, 3839) == GM_OPEN
		&& mutate(&r, &fe, HUBP0_ADDRESS + 0x370, 0x800000) == GM_REFUSED
		&& mutate(&r, &fe, HUBP0_SURFACE_PITCH + 0x370, 3839) == GM_REFUSED,
		"both heads, front end: HUBP0's surface open, HUBP1's refused");
	const struct gm_scope dark = { 0, { 0, 1 }, 65000, 0, false, true };
	check(mutate(&r, &dark, 0x00568, 0x00ff00c0) == GM_REFUSED,
		"both heads, DTO: head 1 dark (no pixel clock) keeps DPPCLK1 same-value only");
	/* no SetDppclk yet in the commit: a drop is refused, a raise allowed */
	static struct gm_replay z;
	memset(&z, 0, sizeof(z));
	check(gm_replay_write(&z, &s, 0x00568 / 4, 0x00ff0080, 0x00ff00bf) == GM_REFUSED
		&& gm_replay_write(&z, &s, 0x00568 / 4, 0x00ff00bf, 0x00ff0080) == GM_BUDGET,
		"both heads, DTO before any SetDppclk: drop REFUSED, raise budget");
}

int
main(int argc, char** argv)
{
	const char* dir = argc > 1 ? argv[1] : "tests/fixtures";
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
	gate_cases(dir);
	poweroff_cases(dir);
	swapped_link_cases();
	both_heads_cases(dir);
	detect_plan_cases(dir);
	scanout_cases();
	rate_cases();
	check(rdcn_ms_selftest(say), "modeset machine and slots");
	accel_cases(dir);
	hotplug_cases(dir);
	head1_cases(dir);
	wide_pair_cases(dir);
	gop_cases();
	cursor_cases(dir);
	cursor_plan_cases(dir);
	gfx_cases(argc > 2 ? argv[2] : getenv("RDCN_FW_DIR"));
	gfx_ring_cases();
	ih_cases();
	gpu3d_header_cases();
	gpu3d_ring_cases();
	gpu3d_fence_cases();
	gpu3d_fence_limit_cases();
	gpu3d_fence_chain_cases();
	gpu3d_fence_work_cases();
	gpu3d_heap_cases();
	gpu3d_vm_cases();
	gpu3d_submit_cases();
	gpu3d_scan_cases();
	gpu3d_info_cases(dir);
	printf("host selftest: %s (%d failed, %d skipped)\n", sBad == 0 ? "PASS" : "FAIL", sBad,
		sSkipped);
	return sBad != 0;
}
