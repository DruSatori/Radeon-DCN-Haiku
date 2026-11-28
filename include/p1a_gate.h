/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * p1a_gate.h: read-only checks shared by the radeon_dcn_p1a add-on and the
 * p1a_dryrun userland tool. Nothing in here writes to the GPU: every
 * function only calls the caller's register-read hook.
 *
 * Byte offsets into BAR5 = (segment base + dword offset) * 4. Segment bases
 * are from this box's IP discovery table (DMU 3.1.4 BASE_IDX 2 = 0x34c0,
 * MMHUB 3.0.1 BASE_IDX 1 = 0x1a000). Dword offsets and BASE_IDX are from
 * Linux drivers/gpu/drm/amd/include/asic_reg/ (7.4-rc3 65e4fd94):
 *
 * register                                    header:line                      byte
 * HUBPn_DCSURF_SURFACE_CONFIG                 dcn_3_1_4_offset.h:3406 (n=0)     0x0ea94
 * HUBPn_DCSURF_TILING_CONFIG                  dcn_3_1_4_offset.h:3410           0x0ea9c
 * HUBPn_DCSURF_PRI_VIEWPORT_DIMENSION         dcn_3_1_4_offset.h:3414           0x0eaa8
 * HUBPn_DCHUBP_CNTL                           dcn_3_1_4_offset.h:3432/3726/4020/4314  0x0eacc 0x0ee3c 0x0f1ac 0x0f51c
 * HUBPREQn_DCSURF_SURFACE_PITCH               dcn_3_1_4_offset.h:3450           0x0eb1c
 * HUBPREQn_VMID_SETTINGS_0                    dcn_3_1_4_offset.h:3454/3748/4042/4336  0x0eb24 0x0ee94 0x0f204 0x0f574
 * HUBPREQn_DCSURF_PRIMARY_SURFACE_ADDRESS     dcn_3_1_4_offset.h:3456/3750/4044/4338  0x0eb28 0x0ee98 0x0f208 0x0f578
 * HUBPREQn_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH dcn_3_1_4_offset.h:3458/3752/4046/4340 0x0eb2c 0x0ee9c 0x0f20c 0x0f57c
 * HUBPREQn_DCSURF_FLIP_CONTROL                dcn_3_1_4_offset.h:3490           0x0eb6c
 * HUBPREQn_DCSURF_SURFACE_EARLIEST_INUSE(_HIGH) dcn_3_1_4_offset.h:3504/3506    0x0eb94 0x0eb98
 * DOMAINn_PG_STATUS (n = HUBPn)               dcn_3_1_4_offset.h:1718/1722/1726/1730  0x0d504 0x0d50c 0x0d514 0x0d51c
 * OTGn_OTG_CONTROL                            dcn_3_1_4_offset.h:7856/8068/8280/8492  0x14004 0x14204 0x14404 0x14604
 * DMCUB_REGIONr_OFFSET (r=0,1,2,4,5,6,7)      dcn_3_1_4_offset.h:2100-2126 (even lines, 0x18e+2k)  0x0d938 0x0d940 0x0d948 0x0d958 0x0d960 0x0d968 0x0d970
 *   _OFFSET_HIGH = _OFFSET + 4
 * DMCUB_REGIONr_TOP_ADDRESS (r=0,1,2,4,5,6,7) dcn_3_1_4_offset.h:2128-2140 (0x19e..0x1a4)  0x0d978 .. 0x0d990
 * DMCUB_REGION3_CWw_BASE_ADDRESS (w=0..7)     dcn_3_1_4_offset.h:2142-2156 (0x1a5..0x1ac)  0x0d994 .. 0x0d9b0
 * DMCUB_REGION3_CWw_TOP_ADDRESS (w=0..7)      dcn_3_1_4_offset.h:2158-2172 (0x1ad..0x1b4)  0x0d9b4 .. 0x0d9d0
 * DMCUB_REGION3_CWw_OFFSET (w=0..7)           dcn_3_1_4_offset.h:2174-2204 (0x1b5+2w)      0x0d9d4 .. 0x0da0c (step 8)
 *   _OFFSET_HIGH = _OFFSET + 4
 * MMMC_VM_FB_LOCATION_BASE / TOP              mmhub_3_0_1_offset.h:1668/1670    0x6a3b0 0x6a3b4
 * MMMC_VM_FB_OFFSET                           mmhub_3_0_1_offset.h:1626         0x6a35c
 *
 * Fields (dcn_3_1_4_sh_mask.h unless noted): DCHUBP_CNTL HUBP_BLANK_EN bit 0,
 * HUBP_VTG_SEL 7:4 (:17297/17319); SURFACE_PIXEL_FORMAT 6:0, 8 = ARGB8888
 * (:17202, dc/hubp/dcn20/dcn20_hubp.c:471-474); SW_MODE 4:0, 0 = linear
 * (:17220); PRI_VIEWPORT_HEIGHT 29:16 (:17233); PITCH 13:0 = pixels - 1
 * (:17391, dcn20_hubp.c:350); VMID 3:0 (:17400); ADDRESS_HIGH 15:0 (:17406);
 * SURFACE_FLIP_PENDING bit 8 (:17492); PGFSM_PWR_STATUS 31:30, 0 = on
 * (:9986, hwss/dcn31/dcn31_hwseq.c:464); OTG_MASTER_EN bit 0 (:31420);
 * DMCUB_REGIONr/CWw TOP_ADDRESS 28:0 + ENABLE bit 31, BASE_ADDRESS 28:0,
 * OFFSET_HIGH 15:0 (:14071-14254); MMMC FB_BASE/TOP/OFFSET 23:0, addr >> 24
 * (mmhub_3_0_1_sh_mask.h:7133-7223, amdgpu/mmhub_v3_0_1.c:503-517).
 * DMCUB window semantics: dmub/src/dmub_dcn31.c:157-244 (CW0/1 OFFSET is the
 * translated system address, CW3-6 OFFSET the MC address, REGION5 TOP =
 * size - 1).
 *
 * The register offsets and field definitions above are derived from AMD
 * headers that carry this notice:
 *
 *   Copyright 2020-2022 Advanced Micro Devices, Inc.
 *
 *   Permission is hereby granted, free of charge, to any person obtaining a
 *   copy of this software and associated documentation files (the
 *   "Software"), to deal in the Software without restriction, including
 *   without limitation the rights to use, copy, modify, merge, publish,
 *   distribute, sublicense, and/or sell copies of the Software, and to
 *   permit persons to whom the Software is furnished to do so, subject to
 *   the following conditions:
 *
 *   The above copyright notice and this permission notice shall be included
 *   in all copies or substantial portions of the Software.
 *
 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 *   OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 *   MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 *   IN NO EVENT SHALL THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY
 *   CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 *   TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 *   SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */
#ifndef P1A_GATE_H
#define P1A_GATE_H

#ifndef P1A_HOST_TYPES	/* the host selftest brings its own (dcn_backend.h) */
#include <SupportDefs.h>
#endif

#define HUBP0_SURFACE_CONFIG		0x0ea94
#define HUBP0_TILING_CONFIG		0x0ea9c
#define HUBP0_VIEWPORT_DIMENSION	0x0eaa8
#define HUBP0_SURFACE_PITCH		0x0eb1c
#define HUBP0_ADDRESS			0x0eb28
#define HUBP0_ADDRESS_HIGH		0x0eb2c
#define HUBP0_FLIP_CONTROL		0x0eb6c
#define HUBP0_EARLIEST_INUSE		0x0eb94
#define HUBP0_EARLIEST_INUSE_HIGH	0x0eb98
#define MMMC_VM_FB_OFFSET		0x6a35c
#define MMMC_VM_FB_LOCATION_BASE	0x6a3b0
#define MMMC_VM_FB_LOCATION_TOP		0x6a3b4
#define P1A_MMIO_NEEDED			(MMMC_VM_FB_LOCATION_TOP + 4)

static const uint32 kHubpCntl[4] = { 0x0eacc, 0x0ee3c, 0x0f1ac, 0x0f51c };
static const uint32 kHubpVmid[4] = { 0x0eb24, 0x0ee94, 0x0f204, 0x0f574 };
static const uint32 kHubpAddr[4] = { 0x0eb28, 0x0ee98, 0x0f208, 0x0f578 };
static const uint32 kHubpAddrHi[4] = { 0x0eb2c, 0x0ee9c, 0x0f20c, 0x0f57c };
static const uint32 kPgStatus[4] = { 0x0d504, 0x0d50c, 0x0d514, 0x0d51c };
static const uint32 kOtgControl[4] = { 0x14004, 0x14204, 0x14404, 0x14604 };

/* DMCUB regions (not region 3, which is the CW block) */
static const uint8 kDmcubRegion[7] = { 0, 1, 2, 4, 5, 6, 7 };
static const uint32 kDmcubRegionOffset[7]
	= { 0x0d938, 0x0d940, 0x0d948, 0x0d958, 0x0d960, 0x0d968, 0x0d970 };
static const uint32 kDmcubRegionTop[7]
	= { 0x0d978, 0x0d97c, 0x0d980, 0x0d984, 0x0d988, 0x0d98c, 0x0d990 };
#define DMCUB_CW_BASE(w)	(0x0d994 + (w) * 4)
#define DMCUB_CW_TOP(w)		(0x0d9b4 + (w) * 4)
#define DMCUB_CW_OFFSET(w)	(0x0d9d4 + (w) * 8)

#define P1A_BUF_OFFSET		(32ull << 20)	/* VRAM offset of the test buffer */
#define P1A_TOP_RESERVED	(128ull << 20)	/* TMR/discovery at top of VRAM */
#define ARGB8888		8

typedef uint32 (*p1a_rd)(uint32 byteOffset);
typedef void (*p1a_log)(const char* fmt, ...);

struct p1a_gate {
	uint64	fbStart, fbEnd, fbOffset, vramSize;
	uint64	mc;			/* HUBP0 surface MC address */
	uint64	surfBytes;		/* pitch x height x 4 */
	uint32	width, height, pitchPx;
	uint32	addr, addrHi, flipControl;
	int	ok;
};

/*
 * VRAM offset of Haiku's frame buffer from its physical address: the BAR0
 * alias or the carve-out alias (MMHUB FB_OFFSET, FB aperture size); -1 if
 * neither or unknown (phys == 0).
 */
static inline int64
p1a_haiku_vram_offset(p1a_rd rd, p1a_log log, uint64 bar0, uint64 bar0Size,
	uint64 phys)
{
	uint64 fbOffset = (uint64)(rd(MMMC_VM_FB_OFFSET) & 0xffffff) << 24;
	uint64 vram = ((uint64)(rd(MMMC_VM_FB_LOCATION_TOP) & 0xffffff) << 24 | 0xffffff)
		- ((uint64)(rd(MMMC_VM_FB_LOCATION_BASE) & 0xffffff) << 24) + 1;
	int64 off = -1;
	const char* alias = "neither BAR0 nor carve-out";
	if (phys == 0)
		alias = "unknown";
	else if (phys >= bar0 && phys - bar0 < bar0Size) {
		off = (int64)(phys - bar0);
		alias = "BAR0 alias";
	} else if (phys >= fbOffset && phys - fbOffset < vram) {
		off = (int64)(phys - fbOffset);
		alias = "carve-out alias";
	}
	log("Haiku frame buffer phys 0x%llx: %s, VRAM offset %lld\n",
		(unsigned long long)phys, alias, (long long)off);
	return off;
}

static inline uint64
p1a_earliest(p1a_rd rd)
{
	return (uint64)(rd(HUBP0_EARLIEST_INUSE_HIGH) & 0xffff) << 32
		| rd(HUBP0_EARLIEST_INUSE);
}

/*
 * The P1a gate: exactly one active pipe, HUBP0 -> OTG0, ARGB8888 linear,
 * VMID 0, scanout at VRAM offset 0 == Haiku's GOP frame buffer, surface fits
 * in BAR0, no flip pending, EARLIEST_INUSE == the programmed address.
 * haikuOff < 0 means Haiku's frame buffer VRAM offset is unknown.
 * P2b: extra > 0 expects one more active pipe, HUBP<extra> -> enabled
 * OTG<extra> with VMID 0 at extraMc (a lit dark head); extra <= 0 is the P1a
 * gate as it was, log lines included.
 */
static inline int
p1a_check_gate_ex(p1a_rd rd, p1a_log log, uint64 bar0Size, int64 haikuOff,
	struct p1a_gate* g, int extra, uint64 extraMc)
{
	int ok = 1, active = 0;
#define P1A_FAIL(...) do { log("gate FAIL: " __VA_ARGS__); ok = 0; } while (0)

	uint32 base = rd(MMMC_VM_FB_LOCATION_BASE), top = rd(MMMC_VM_FB_LOCATION_TOP);
	uint32 off = rd(MMMC_VM_FB_OFFSET);
	g->fbStart = (uint64)(base & 0xffffff) << 24;
	g->fbEnd = (uint64)(top & 0xffffff) << 24 | 0xffffff;
	g->fbOffset = (uint64)(off & 0xffffff) << 24;
	g->vramSize = g->fbEnd - g->fbStart + 1;
	log("MMHUB FB_BASE 0x%08x FB_TOP 0x%08x FB_OFFSET 0x%08x -> MC 0x%llx-0x%llx"
		" phys 0x%llx\n", base, top, off, (unsigned long long)g->fbStart,
		(unsigned long long)g->fbEnd, (unsigned long long)g->fbOffset);
	if (base == 0xffffffff || top == 0xffffffff || off == 0xffffffff
		|| g->fbEnd <= g->fbStart)
		P1A_FAIL("MMHUB FB aperture unreadable or empty\n");

	for (int n = 0; n < 4; n++) {
		uint32 pg = rd(kPgStatus[n]);
		if (pg == 0xffffffff || (pg >> 30) != 0) {
			log("HUBP%d: PG_STATUS 0x%08x, %s\n", n, pg,
				pg == 0xffffffff ? "unreadable" : "power gated");
			continue;
		}
		uint32 cntl = rd(kHubpCntl[n]), vmid = rd(kHubpVmid[n]);
		uint64 mc = (uint64)(rd(kHubpAddrHi[n]) & 0xffff) << 32 | rd(kHubpAddr[n]);
		uint32 vtg = (cntl >> 4) & 0xf;
		uint32 otg = vtg < 4 ? rd(kOtgControl[vtg]) : 0;
		log("HUBP%d: DCHUBP_CNTL 0x%08x blank %u VTG_SEL %u (OTG master_en %u)"
			" VMID %u addr 0x%llx\n", n, cntl, cntl & 1, vtg, otg & 1, vmid & 0xf,
			(unsigned long long)mc);
		if (cntl == 0xffffffff || (cntl & 1) || mc == 0)
			continue;
		active++;
		if (extra > 0 && n == extra) {
			if (vtg != (uint32)n || !(otg & 1) || (vmid & 0xf) != 0 || mc != extraMc)
				P1A_FAIL("active HUBP%d is not on enabled OTG%d with VMID 0 at 0x%llx\n", n,
					n, (unsigned long long)extraMc);
		} else if (n != 0 || vtg != 0 || !(otg & 1) || (vmid & 0xf) != 0)
			P1A_FAIL("active HUBP%d is not HUBP0 -> enabled OTG0 with VMID 0\n", n);
	}
	if (active != 1 + (extra > 0))
		P1A_FAIL("%d active pipes (need exactly %d)\n", active, 1 + (extra > 0));

	uint32 cfg = rd(HUBP0_SURFACE_CONFIG), til = rd(HUBP0_TILING_CONFIG);
	uint32 vpd = rd(HUBP0_VIEWPORT_DIMENSION), pit = rd(HUBP0_SURFACE_PITCH);
	g->addr = rd(HUBP0_ADDRESS);
	g->addrHi = rd(HUBP0_ADDRESS_HIGH);
	g->flipControl = rd(HUBP0_FLIP_CONTROL);
	g->mc = (uint64)(g->addrHi & 0xffff) << 32 | g->addr;
	uint64 earliest = p1a_earliest(rd);
	uint32 height = (vpd >> 16) & 0x3fff, pitchPx = (pit & 0x3fff) + 1;
	g->surfBytes = (uint64)pitchPx * height * 4;
	g->width = vpd & 0x3fff;
	g->height = height;
	g->pitchPx = pitchPx;
	log("HUBP0: format %u tiling 0x%x viewport %ux%u pitch %u px -> 0x%llx bytes;"
		" ADDRESS_HIGH 0x%08x ADDRESS 0x%08x FLIP_CONTROL 0x%08x EARLIEST_INUSE"
		" 0x%llx\n", cfg & 0x7f, til, vpd & 0x3fff, height, pitchPx,
		(unsigned long long)g->surfBytes, g->addrHi, g->addr, g->flipControl,
		(unsigned long long)earliest);
	if ((cfg & 0x7f) != ARGB8888)
		P1A_FAIL("pixel format %u is not ARGB8888\n", cfg & 0x7f);
	if ((til & 0x1f) != 0)
		P1A_FAIL("SW_MODE %u is not linear\n", til & 0x1f);
	if (g->flipControl == 0xffffffff || (g->flipControl >> 8) & 1)
		P1A_FAIL("FLIP_CONTROL 0x%08x: flip pending or unreadable\n",
			g->flipControl);
	if (earliest != g->mc)
		P1A_FAIL("EARLIEST_INUSE 0x%llx != ADDRESS 0x%llx\n",
			(unsigned long long)earliest, (unsigned long long)g->mc);

	if (g->mc < g->fbStart || g->mc > g->fbEnd)
		P1A_FAIL("surface MC 0x%llx outside the FB aperture\n",
			(unsigned long long)g->mc);
	else if (g->mc != g->fbStart)
		P1A_FAIL("scanout VRAM offset 0x%llx != 0\n",
			(unsigned long long)(g->mc - g->fbStart));
	if (haikuOff < 0)
		P1A_FAIL("Haiku frame buffer VRAM offset unknown\n");
	else if (haikuOff != 0)
		P1A_FAIL("Haiku frame buffer VRAM offset 0x%llx != scanout 0\n",
			(unsigned long long)haikuOff);
	if (g->surfBytes == 0 || g->surfBytes > bar0Size)
		P1A_FAIL("surface 0x%llx bytes does not fit in BAR0 (0x%llx)\n",
			(unsigned long long)g->surfBytes, (unsigned long long)bar0Size);
#undef P1A_FAIL
	g->ok = ok;
	log("gate %s\n", ok ? "PASS" : "FAIL");
	return ok;
}

static inline int
p1a_check_gate(p1a_rd rd, p1a_log log, uint64 bar0Size, int64 haikuOff,
	struct p1a_gate* g)
{
	return p1a_check_gate_ex(rd, log, bar0Size, haikuOff, g, -1, 0);
}

/* VRAM offset of a DMCUB window start, or -1 if the address is not in VRAM */
static inline int64
p1a_vram_offset(const struct p1a_gate* g, uint64 a)
{
	if (a >= g->fbStart && a <= g->fbEnd)
		return (int64)(a - g->fbStart);
	if (a >= g->fbOffset && a - g->fbOffset < g->vramSize)
		return (int64)(a - g->fbOffset);
	return -1;
}

/* returns 1 if the window is safe w.r.t. [bufOff, bufOff + len) */
static inline int
p1a_window_ok(const struct p1a_gate* g, p1a_log log, const char* name,
	uint64 start, uint64 size, uint32 topReg, uint64 bufOff, uint64 len)
{
	int64 v = p1a_vram_offset(g, start);
	log("  %-6s TOP 0x%08x start 0x%llx size 0x%llx -> %s 0x%llx\n", name,
		topReg, (unsigned long long)start, (unsigned long long)size,
		v < 0 ? "not VRAM" : "VRAM offset", (unsigned long long)(v < 0 ? 0 : v));
	if (v < 0)
		return 1;
	if ((uint64)v < bufOff + len && (uint64)v + size > bufOff) {
		log("  %s overlaps the test buffer\n", name);
		return 0;
	}
	return 1;
}

/*
 * Test buffer at VRAM offset P1A_BUF_OFFSET, len = surface size: must be
 * page aligned, past the GOP surface, inside BAR0, below the reserved top of
 * VRAM, and outside every enabled DMCUB window.
 */
static inline int
p1a_check_buffer(p1a_rd rd, p1a_log log, const struct p1a_gate* g,
	uint64 bar0Size, uint64* _bufOff)
{
	uint64 bufOff = P1A_BUF_OFFSET, len = g->surfBytes;
	int ok = 1;
	*_bufOff = bufOff;
	log("buffer: VRAM offset 0x%llx len 0x%llx\n", (unsigned long long)bufOff,
		(unsigned long long)len);
	if ((bufOff & 0xfff) || bufOff < ((g->surfBytes + 0x1fffff) & ~0x1fffffull)
		|| bufOff + len > bar0Size || bufOff + len > g->vramSize - P1A_TOP_RESERVED) {
		log("buffer FAIL: not aligned, overlaps the GOP surface, past BAR0 or"
			" in the reserved top of VRAM\n");
		ok = 0;
	}

	log("DMCUB windows (enabled only):\n");
	for (int i = 0; i < 7; i++) {
		uint32 o = rd(kDmcubRegionOffset[i]), oh = rd(kDmcubRegionOffset[i] + 4);
		uint32 t = rd(kDmcubRegionTop[i]);
		char name[8] = "REGx";
		name[3] = '0' + kDmcubRegion[i];
		if (o == 0xffffffff || oh == 0xffffffff || t == 0xffffffff) {
			log("  %s unreadable\n", name);
			ok = 0;
			continue;
		}
		if (!(t >> 31))
			continue;
		uint64 start = (uint64)(oh & 0xffff) << 32 | o;
		ok &= p1a_window_ok(g, log, name, start, (uint64)(t & 0x1fffffff) + 1,
			t, bufOff, len);
	}
	for (int w = 0; w < 8; w++) {
		uint32 b = rd(DMCUB_CW_BASE(w)), t = rd(DMCUB_CW_TOP(w));
		uint32 o = rd(DMCUB_CW_OFFSET(w)), oh = rd(DMCUB_CW_OFFSET(w) + 4);
		char name[8] = "CWx";
		name[2] = '0' + w;
		if (b == 0xffffffff || t == 0xffffffff || o == 0xffffffff
			|| oh == 0xffffffff) {
			log("  %s unreadable\n", name);
			ok = 0;
			continue;
		}
		if (!(t >> 31))
			continue;
		uint32 tt = t & 0x1fffffff, bb = b & 0x1fffffff;
		if (tt < bb) {
			log("  %s enabled with TOP 0x%x < BASE 0x%x: suspicious\n", name,
				tt, bb);
			ok = 0;
			continue;
		}
		uint64 start = (uint64)(oh & 0xffff) << 32 | o;
		/* conservative: TOP treated as inclusive */
		ok &= p1a_window_ok(g, log, name, start, (uint64)(tt - bb) + 1, t,
			bufOff, len);
	}
	log("buffer check %s\n", ok ? "PASS" : "FAIL");
	return ok;
}

#endif
