/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * The firmware loading phase (plan P1c 1.3, 7): the PSP 13.0.4 loads the
 * DMCUB image into the TMR, exactly the sequence that worked on hardware in
 * P1b (driver/p1b/radeon_dcn_p1b.c S0/S1, moved here unchanged in logic):
 * amdgpu_device_fw_loading -> psp_hw_init -> psp_load_fw: ring create,
 * LOAD_TOC, SETUP_TMR, LOAD_IP_FW (DMUB). Everything after that
 * (dmub_srv_hw_init) belongs to the vendored dmub_srv on the DC side.
 *
 * Citations as in p1b (Linux 7.4-rc3 65e4fd94, drivers/gpu/drm/amd/):
 *   PSP = amdgpu/amdgpu_psp.c  P4 = amdgpu/psp_v13_0_4.c  PH = amdgpu/amdgpu_psp.h
 *   GIF = amdgpu/psp_gfx_if.h  UC = amdgpu/amdgpu_ucode.{h,c}  SH = dmub/dmub_srv.h
 * MP0 (seg1 0x16000) C2PMSG_n byte = (0x16000 + 0x40 + n) * 4 (mp_13_0_4_offset.h).
 *
 * The PSP constants, structure offsets and sequence are derived from AMD
 * sources under the MIT licence:
 *
 *   Copyright 2019-2022 Advanced Micro Devices, Inc.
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
#include "host.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../../include/p1a_gate.h"
#include "gfx_fw.h"
#include "gfx_ring.h"

/* loose install first (shadows the package, as find_paths orders them) */
static const char* const kFwDirs[] = {
	"/boot/system/non-packaged/data/firmware/amdgpu/",
	"/boot/system/data/firmware/amdgpu/",	/* radeon_dcn_firmware package */
};
#define FW_NAME		"dcn_3_1_4_dmcub.bin"
#define TOC_NAME	"psp_13_0_4_toc.bin"	/* PSP:4484-4485 */
#define FW_MAX_SIZE	(4u << 20)

/* PSP buffers in the carve-out mapping (offsets from CARVE_OFFSET), as P1b */
#define PSP_FW_PRI_OFF	0x200000	/* PSP_1_MEG size, PSP_1_MEG align (PSP:688) */
#define PSP_RING_OFF	0x300000	/* 0x1000, PAGE_SIZE align (PSP:82-88) */
#define PSP_FENCE_OFF	0x301000	/* PSP_FENCE_BUFFER_SIZE (PSP:697) */
#define PSP_CMD_OFF	0x302000	/* PSP_CMD_BUFFER_SIZE (PSP:706) */
#define PSP_FWBUF_OFF	0x303000	/* fw_buf (amdgpu_ucode.c:1190) */
#define TMR_OFFSET	(128ull << 20)	/* VRAM offset of the TMR (PH:41) */
#define TMR_MAX		(64u << 20)

#define MP0_C2PMSG_64	0x58200
#define MP0_C2PMSG_67	0x5820c
#define MP0_C2PMSG_69	0x58214
#define MP0_C2PMSG_70	0x58218
#define MP0_C2PMSG_71	0x5821c
#define MP0_C2PMSG_81	0x58244
#define CC_DC_PIPE_DIS	0x0d628
#define DC_DMCUB_ENABLE	(1u << 16)

#define PSP_HEADER_BYTES	0x100		/* SH:77 */
#define PSP_FOOTER_BYTES	0x100
#define PSP_1_MEG		0x100000
#define PSP_RING_SIZE		0x1000
#define PSP_FENCE_SIZE		0x1000
#define PSP_CMD_SIZE		0x1000
#define PSP_RB_FRAME_SIZE	64		/* GIF:664-679 */
#define MBOX_RESP_FLAG		0x80000000u	/* GIF:91 */
#define MBOX_RESP_MASK		0x8000ffffu	/* GIF:29-32 */
#define PSP_RING_TYPE_KM	2		/* PH:118 */
#define CTRL_DESTROY_RINGS	0x00030000u	/* GIF:44 */
#define GFX_CMD_SETUP_TMR	0x05		/* GIF:100 */
#define GFX_CMD_LOAD_IP_FW	0x06		/* GIF:101 */
#define GFX_CMD_LOAD_TOC	0x20		/* GIF:109 */
#define GFX_FW_TYPE_DMUB	51		/* GIF:276 */
#define CMDB_CMD_ID		8		/* struct psp_gfx_cmd_resp, GIF:631-660 */
#define CMDB_CMD		28
#define CMDB_RESP_STATUS	864
#define TMR_FLAG_VIRT_PHY	0x2		/* PSP:1014 */
#define PSP_WAIT_US		100000		/* PSP:768-781 */
#define PSP_CMD_WAIT_US		6000000		/* PSP:303, 918-929 */
#define WIN_TOP_MASK		0x1fffffffu
/* 3D S2-S4 (docs/3D-BRINGUP-SEQUENCE.md 7.4, 8, 9.1, Appendix A) */
#define GFX_CMD_AUTOLOAD_RLC	0x21		/* GIF:110 */
#define PCIE_INDEX2		0x00038		/* BIF_BX0_PCIE_INDEX2, nbio_7_7_0_offset.h dword 0xe */
#define PCIE_DATA2		0x0003c
#define SMN_MP1_FW_FLAGS	0x3b10028u	/* MP1_Public | smnMP1_V13_0_4_FIRMWARE_FLAGS */
#define MP1_C2PMSG_66		0x58a08		/* message (smu_v13_0_4_ppt.c:1134-1136) */
#define MP1_C2PMSG_82		0x58a48		/* argument */
#define MP1_C2PMSG_90		0x58a68		/* response */
#define PPSMC_ENABLE_GFX_IMU	0x16		/* smu_v13_0_4_ppsmc.h */
#define RLC_BOOTLOAD_STATUS	0x3b9f8		/* GC 11.0.1 variant, dword 0x4e7e idx 1 (gfx_v11_0.c:62-63) */
#define CP_STAT			0x08680
#define GFX_WAIT_US		2000000		/* SMU response and bootload budget (spec 8, 9.1) */

static uint8* sFw;
static size_t sFwSize;
static uint32 sFwArrayOff, sFwInstBytes;
static uint8* sToc;
static uint32 sTocSize, sTocOff;
static uint32 sFence, sTmrSize;
static bool sRingCreated, sWriteFault;
static int sWrites;
/* 3D (setting gfx_bringup): the GFX firmware files and their parts (gfx_fw.c) */
static uint8* sGfxFile[GFX_FW_FILES];
static struct gfx_fw_part sGfxPart[GFX_FW_MAX_PARTS];
static int sGfxN;
static uint32 sGfxTotal;
static void gfx_prepare(void);
static bool windows_clear(const struct p1a_gate* g, const char* what, uint64 off, uint64 len);

static uint32
rd(uint32 off)
{
	return host_rd32(&gHost, off / 4);
}

static uint32
le32(const uint8* p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32)p[3] << 24;
}

static uint64
carve_mc(uint32 boOff)
{
	return gHost.fb_mc_base + CARVE_OFFSET + boOff;
}

static volatile uint32*
carve(uint32 boOff)
{
	return (volatile uint32*)(gHost.carve + boOff);
}

/* the write path of p1b wr(): through the host gate, then read back */
static void
wr(const char* s, const char* name, uint32 off, uint32 val, bool verify, const char* cite)
{
	uint32 old = rd(off);
	host_wr32(&gHost, off / 4, val, "psp");
	sWrites++;
	uint32 now = rd(off);
	bool ok = !verify || now == val;
	report("%s W%02d %s [0x%05x] 0x%08x -> 0x%08x, reads 0x%08x%s (%s)\n", s, sWrites,
		name, off, old, val, now, !verify ? " (not verified)" : ok ? "" : " DID NOT STICK",
		cite);
	if (!ok)
		sWriteFault = true;
}
/* C2PMSG_64 is the mailbox: the sOS replaces the command by its response */
#define WR(s, reg, val, cite)	wr(s, #reg, reg, val, reg != MP0_C2PMSG_64, cite)

static bool
poll_reg(uint32 off, uint32 mask, uint32 want, bigtime_t timeout, uint32* last,
	bigtime_t* dt)
{
	bigtime_t t0 = system_time();
	for (;;) {
		uint32 v = rd(off);
		*dt = system_time() - t0;
		*last = v;
		if ((v & mask) == want)
			return true;
		if (*dt > timeout || v == 0xffffffff)
			return false;
		snooze(10);
	}
}

static void
report_poll(const char* s, const char* what, bool ok, bigtime_t dt, uint32 v,
	const char* cite)
{
	report("%s: %s: %s after %lld us, last 0x%08x (%s)\n", s, what,
		ok ? "ok" : "TIMEOUT", (long long)dt, v, cite);
}

static bool
fill_ptr(const char* s, const char* name, volatile uint32* dst, uint64 vram, const uint8* src,
	uint32 len)
{
	uint32 n = (len + 3) / 4, bad = 0, v;
	for (uint32 i = 0; i < n; i++) {
		v = 0;
		if (src != NULL)
			memcpy(&v, src + i * 4, i * 4 + 4 <= len ? 4 : len - i * 4);
		dst[i] = v;
	}
	for (uint32 i = 0; i < n; i++) {
		v = 0;
		if (src != NULL)
			memcpy(&v, src + i * 4, i * 4 + 4 <= len ? 4 : len - i * 4);
		bad += dst[i] != v;
	}
	report("%s: %s %s 0x%x bytes at VRAM 0x%llx, read back %s\n", s,
		src != NULL ? "copied" : "zeroed", name, len, (unsigned long long)vram,
		bad ? "MISMATCH" : "ok");
	return bad == 0;
}

static bool
fill_at(const char* s, const char* name, uint32 boOff, const uint8* src, uint32 len)
{
	return fill_ptr(s, name, carve(boOff), CARVE_OFFSET + boOff, src, len);
}

static bool
read_file(const char* name, uint8** out, size_t* size, size_t max)
{
	struct stat st;
	char path[B_PATH_NAME_LENGTH];
	int fd = -1;
	for (size_t i = 0; i < B_COUNT_OF(kFwDirs) && fd < 0; i++) {
		snprintf(path, sizeof(path), "%s%s", kFwDirs[i], name);
		fd = open(path, O_RDONLY);
	}
	if (fd < 0 || fstat(fd, &st) != 0 || st.st_size < 0x30 || (size_t)st.st_size > max) {
		report("fw: %s: %s\n", path, fd < 0 ? strerror(errno) : "bad size");
		if (fd >= 0)
			close(fd);
		return false;
	}
	*out = malloc(st.st_size);
	ssize_t n = *out != NULL ? read_pos(fd, 0, *out, st.st_size) : -1;
	close(fd);
	*size = st.st_size;
	if (n != st.st_size || le32(*out) != (uint32)st.st_size) {	/* UC.c:541-550 */
		report("fw: %s: read/size mismatch\n", path);
		return false;
	}
	report("fw: loaded %s\n", path);
	return true;
}

/* S0 (read only): firmware + TOC files (p1b load_firmware/load_toc header checks) */
bool
psp_prepare(void)
{
	size_t tocFile;
	if (!read_file(FW_NAME, &sFw, &sFwSize, FW_MAX_SIZE))
		return false;
	/* dmcub_firmware_header_v1_0, UC.h:30-41, 425-429 */
	uint32 hdrSize = le32(sFw + 4), ver = sFw[8] | sFw[9] << 8;
	sFwArrayOff = le32(sFw + 24);
	sFwInstBytes = le32(sFw + 32);
	uint32 bss = le32(sFw + 36);
	if (ver != 1 || hdrSize < 40 || (uint64)sFwArrayOff + sFwInstBytes + bss > sFwSize
		|| sFwInstBytes <= PSP_HEADER_BYTES + 2 * PSP_FOOTER_BYTES) {
		report("fw FAIL: not a dmcub_firmware_header_v1_0 / out of bounds\n");
		return false;
	}
	gHost.fw.image = sFw;
	gHost.fw.image_size = sFwSize;
	gHost.fw.ucode_version = le32(sFw + 16);
	report("fw: %s 0x%lx bytes, ucode_version 0x%08x, array_offset 0x%x,"
		" inst_const_bytes 0x%x, bss 0x%x\n", FW_NAME, (unsigned long)sFwSize,
		gHost.fw.ucode_version, sFwArrayOff, sFwInstBytes, bss);

	if (!read_file(TOC_NAME, &sToc, &tocFile, PSP_1_MEG))
		return false;
	sTocSize = le32(sToc + 20);	/* parse_psp_v1_bin_descriptor, PSP:4439-4452 */
	sTocOff = le32(sToc + 24);
	if (sTocSize == 0 || sTocSize > PSP_1_MEG || (uint64)sTocOff + sTocSize > tocFile) {
		report("toc FAIL: size out of bounds (PSP:5161-5165)\n");
		return false;
	}
	report("toc: %s 0x%lx bytes, ucode_size 0x%x array_offset 0x%x\n", TOC_NAME,
		(unsigned long)tocFile, sTocSize, sTocOff);
	if (gHost.gfx)
		gfx_prepare();
	return true;
}

/* 3D: stop the path (log why); the 2D bring-up goes on */
static void
gfx_stop(const char* why)
{
	report("gfx: %s; 3D path stopped\n", why);
	gHost.gfx = false;
	for (int i = 0; i < GFX_FW_FILES; i++) {
		free(sGfxFile[i]);
		sGfxFile[i] = NULL;
	}
}

/* 3D S0 (read only): the GFX firmware files and their parts (gfx_fw.c) */
static void
gfx_prepare(void)
{
	struct gfx_fw_file f[GFX_FW_FILES];
	const char* why;
	for (int i = 0; i < GFX_FW_FILES; i++) {
		size_t size = 0;
		bool ok = read_file(gfx_fw_names[i], &sGfxFile[i], &size, FW_MAX_SIZE);
		if (!ok && i == GFX_FW_MES) {	/* the scheduler pipe's fallback (spec 7.2) */
			free(sGfxFile[i]);
			sGfxFile[i] = NULL;
			ok = read_file(gfx_fw_mes_fallback, &sGfxFile[i], &size, FW_MAX_SIZE);
		}
		if (!ok) {
			gfx_stop("a GFX firmware file is missing or unreadable");
			return;
		}
		f[i] = (struct gfx_fw_file){ sGfxFile[i], (uint32)size };
	}
	sGfxN = gfx_fw_parts(f, sGfxPart, &sGfxTotal, &why);
	if (sGfxN < 0) {
		report("gfx: firmware parts: %s\n", why);
		gfx_stop("firmware headers refused");
		return;
	}
	gfx_fw_versions(f, gHost.g3.fw);	/* step 11: FW_VERSION (the files are freed after S2) */
	for (int i = 0; i < sGfxN; i++)
		report("gfx: part %2d %-24s fw_type %2u %s +0x%05x size 0x%05x slot 0x%06x\n", i + 1,
			sGfxPart[i].name, sGfxPart[i].fw_type, gfx_fw_names[sGfxPart[i].file],
			sGfxPart[i].offset, sGfxPart[i].size, sGfxPart[i].slot);
	report("gfx: %d parts, staging 0x%x bytes (window 0x%llx at VRAM 0x%llx), CP F32 (header"
		" v1.0)\n", sGfxN, sGfxTotal, (unsigned long long)GFX_CARVE_MAP,
		(unsigned long long)GFX_CARVE_OFFSET);
}

/* 3D S1 checks: the GFX window clear of the first mapping, the TMR, the reserved top and every
 * enabled DMCUB window; parts fit, every slot page aligned; the S5-S8 slots (gfx_layout) aligned,
 * in order, after the parts and inside the window */
static void
gfx_checks(struct p1a_gate* g)
{
	const char* why;
	if (!gfx_layout_ok(sGfxTotal, GFX_CARVE_MAP, &why)) {
		report("gfx: window layout: %s\n", why);
		gfx_stop("the GFX window layout does not hold the firmware, rings and write-back");
		return;
	}
	bool ok = gHost.gfx_carve != NULL && sGfxN > 0 && sGfxTotal <= GFX_CARVE_MAP
		&& GFX_CARVE_OFFSET >= CARVE_OFFSET + CARVE_MAP
		&& GFX_CARVE_OFFSET + GFX_CARVE_MAP <= TMR_OFFSET
		&& TMR_OFFSET + TMR_MAX <= g->vramSize - P1A_TOP_RESERVED;
	for (int i = 0; ok && i < sGfxN; i++)
		ok = sGfxPart[i].slot % GFX_FW_SLOT_ALIGN == 0
			&& sGfxPart[i].slot + sGfxPart[i].size <= sGfxTotal;
	if (!ok) {
		gfx_stop("staging window unmapped, parts do not fit, or it overlaps the 2D buffers/TMR");
		return;
	}
	if (!windows_clear(g, "GFX staging", GFX_CARVE_OFFSET, GFX_CARVE_MAP)) {
		gfx_stop("the staging window overlaps a DMCUB window");
		return;
	}
	/* phase 3.4 D7: the 3D heap above every 2D/PSP/GFX user (GOP surface and scanout slots below
	 * CARVE_OFFSET, the DC/PSP and GFX windows, the TMR up to 192 MiB) and clear of the DMCUB */
	if (TMR_OFFSET + TMR_MAX > GPU3D_HEAP_OFFSET
		|| GPU3D_HEAP_OFFSET + GPU3D_HEAP_TOP_RESERVED >= g->vramSize
		|| GPU3D_HEAP_TOP_RESERVED < P1A_TOP_RESERVED
		|| !windows_clear(g, "3D heap", GPU3D_HEAP_OFFSET,
			g->vramSize - GPU3D_HEAP_TOP_RESERVED - GPU3D_HEAP_OFFSET))
		gfx_stop("the 3D heap overlaps the TMR, the reserved top or a DMCUB window");
}

/* enabled DMCUB windows vs [off, off + len) (p1b windows_clear) */
static bool
windows_clear(const struct p1a_gate* g, const char* what, uint64 off, uint64 len)
{
	bool ok = true;
	report("DMCUB windows now (enabled only) vs %s VRAM 0x%llx+0x%llx:\n", what,
		(unsigned long long)off, (unsigned long long)len);
	for (int i = 0; i < 7; i++) {
		uint32 o = rd(kDmcubRegionOffset[i]), oh = rd(kDmcubRegionOffset[i] + 4);
		uint32 t = rd(kDmcubRegionTop[i]);
		char name[8] = "REGx";
		name[3] = '0' + kDmcubRegion[i];
		if (o == 0xffffffff || oh == 0xffffffff || t == 0xffffffff)
			ok = false;
		else if (t >> 31)
			ok &= p1a_window_ok(g, report, name, (uint64)(oh & 0xffff) << 32 | o,
				(uint64)(t & WIN_TOP_MASK) + 1, t, off, len);
	}
	for (int w = 0; w < 8; w++) {
		uint32 b = rd(DMCUB_CW_BASE(w)), t = rd(DMCUB_CW_TOP(w));
		uint32 o = rd(DMCUB_CW_OFFSET(w)), oh = rd(DMCUB_CW_OFFSET(w) + 4);
		char name[8] = "CWx";
		name[2] = '0' + w;
		if (b == 0xffffffff || t == 0xffffffff || o == 0xffffffff || oh == 0xffffffff)
			ok = false;
		else if (t >> 31) {
			uint32 tt = t & WIN_TOP_MASK, bb = b & WIN_TOP_MASK;
			if (tt < bb) {
				ok = false;
				continue;
			}
			ok &= p1a_window_ok(g, report, name, (uint64)(oh & 0xffff) << 32 | o,
				(uint64)(tt - bb) + 1, t, off, len);
		}
	}
	return ok;
}

/* S0 checks right before the first write (p1b run_checks minus the regions) */
bool
psp_checks(struct p1a_gate* g)
{
	bool ok = true;
	if (gHost.carve == NULL || sFw == NULL || sToc == NULL || gHost.vbios == NULL) {
		report("psp: carve-out, firmware, TOC or VBIOS missing\n");
		return false;
	}
	if (TMR_OFFSET < CARVE_OFFSET + CARVE_MAP
		|| TMR_OFFSET + TMR_MAX > g->vramSize - P1A_TOP_RESERVED
		|| PSP_FWBUF_OFF + ((sFwInstBytes + 0xfff) & ~0xfffu) > CARVE_MAP
		|| CARVE_OFFSET < ((g->surfBytes + 0x1fffff) & ~0x1fffffull)) {
		report("psp FAIL: buffers / TMR overlap the GOP surface, the mapping or the"
			" reserved top of VRAM\n");
		ok = false;
	}
	ok &= windows_clear(g, "our buffers", CARVE_OFFSET, CARVE_MAP);
	ok &= windows_clear(g, "TMR (max)", TMR_OFFSET, TMR_MAX);
	/* psp_v13_0_4_is_sos_alive (P4:61-69), ring-ready (P4:258-265) */
	uint32 sol = rd(MP0_C2PMSG_81), m64 = rd(MP0_C2PMSG_64);
	report("psp: C2PMSG_81 0x%08x (sOS %s), C2PMSG_64 0x%08x (ring-ready %s)\n", sol,
		sol != 0 && sol != 0xffffffff ? "alive" : "NOT alive", m64,
		(m64 & MBOX_RESP_MASK) == MBOX_RESP_FLAG ? "yes" : "NO");
	if (sol == 0 || sol == 0xffffffff || (m64 & MBOX_RESP_MASK) != MBOX_RESP_FLAG)
		ok = false;
	uint32 pipeDis = rd(CC_DC_PIPE_DIS);	/* dmub_dcn31_is_supported */
	if (pipeDis == 0xffffffff || !(pipeDis & DC_DMCUB_ENABLE))
		ok = false;
	if (ok && gHost.gfx)
		gfx_checks(g);
	return ok;
}

/* psp_v13_0_4_ring_stop (P4:192-221) */
void
psp_ring_stop(const char* s)
{
	uint32 v;
	bigtime_t dt;
	if (!sRingCreated)
		return;
	WR(s, MP0_C2PMSG_64, CTRL_DESTROY_RINGS, "P4:209-211 GFX_CTRL_CMD_ID_DESTROY_RINGS");
	snooze(20000);
	bool ok = poll_reg(MP0_C2PMSG_64, MBOX_RESP_MASK, MBOX_RESP_FLAG, PSP_WAIT_US, &v, &dt);
	report_poll(s, "ring destroy response", ok, dt, v, "P4:214-217");
	sRingCreated = false;
}

/* psp_v13_0_4_ring_create (P4:223-291) */
static bool
ring_create(const char* s)
{
	uint32 v;
	bigtime_t dt;
	bool ok = poll_reg(MP0_C2PMSG_64, MBOX_RESP_MASK, MBOX_RESP_FLAG, PSP_WAIT_US, &v, &dt);
	report_poll(s, "sOS ready for ring creation", ok, dt, v, "P4:258-265");
	if (!ok)
		return false;
	uint64 ring = carve_mc(PSP_RING_OFF);
	WR(s, MP0_C2PMSG_69, (uint32)ring, "P4:267-269");
	WR(s, MP0_C2PMSG_70, (uint32)(ring >> 32), "P4:270-272");
	WR(s, MP0_C2PMSG_71, PSP_RING_SIZE, "P4:273-275");
	if (sWriteFault)
		return false;
	WR(s, MP0_C2PMSG_64, PSP_RING_TYPE_KM << 16, "P4:276-279");
	sRingCreated = true;
	snooze(20000);
	ok = poll_reg(MP0_C2PMSG_64, MBOX_RESP_MASK, MBOX_RESP_FLAG, PSP_WAIT_US, &v, &dt);
	report_poll(s, "ring create response", ok, dt, v, "P4:284-287");
	return ok && !sWriteFault;
}

/* psp_cmd_submit_buf (PSP:892-967) + psp_ring_cmd_submit (PSP:4383-4433) */
static bool
submit(const char* s, const uint32 cmd[256], uint32 resp[8])
{
	volatile uint32* cb = carve(PSP_CMD_OFF);
	uint32 bad = 0;
	for (uint32 i = 0; i < PSP_CMD_SIZE / 4; i++)
		cb[i] = 0;
	for (int i = 0; i < 256; i++)
		cb[i] = cmd[i];
	for (int i = 0; i < 256; i++)
		bad += cb[i] != cmd[i];
	uint32 index = ++sFence;
	uint32 wptr = rd(MP0_C2PMSG_67);
	uint32 ringDw = PSP_RING_SIZE / 4, frameDw = PSP_RB_FRAME_SIZE / 4;
	uint32 frame = wptr % ringDw == 0 ? 0 : wptr / frameDw;
	if (bad || frame >= PSP_RING_SIZE / PSP_RB_FRAME_SIZE) {
		report("%s: cmd read back %u bad / frame %u out of bounds\n", s, bad, frame);
		return false;
	}
	volatile uint32* f = carve(PSP_RING_OFF + frame * PSP_RB_FRAME_SIZE);
	uint64 cmdMc = carve_mc(PSP_CMD_OFF), fenceMc = carve_mc(PSP_FENCE_OFF);
	uint32 fr[16] = { (uint32)cmdMc, (uint32)(cmdMc >> 32), 0, (uint32)fenceMc,
		(uint32)(fenceMc >> 32), index };
	for (int i = 0; i < 16; i++)
		f[i] = fr[i];
	for (int i = 0; i < 16; i++)
		bad += f[i] != fr[i];
	report("%s: cmd_id 0x%x frame %u fence value %u%s\n", s, cmd[CMDB_CMD_ID / 4], frame,
		index, bad ? " FRAME READ BACK MISMATCH" : "");
	if (bad)
		return false;
	WR(s, MP0_C2PMSG_67, (wptr + frameDw) % ringDw, "PSP:4430-4431 set wptr");
	if (sWriteFault)
		return false;
	volatile uint32* fence = carve(PSP_FENCE_OFF);
	bigtime_t t0 = system_time();
	while (fence[0] != index && system_time() - t0 < PSP_CMD_WAIT_US)
		snooze(200);
	for (int i = 0; i < 8; i++)
		resp[i] = cb[CMDB_RESP_STATUS / 4 + i];
	bool done = fence[0] == index;
	report("%s: fence %s after %lld us; resp status 0x%08x fw_addr 0x%08x_%08x"
		" tmr_size 0x%x\n", s, done ? "ok" : "TIMEOUT", (long long)(system_time() - t0),
		resp[0], resp[3], resp[2], resp[4]);
	if (done && resp[0] != 0)
		report("%s: WARNING: response status != 0 (Linux warns, PSP:925-948)\n", s);
	return done;
}

/*
 * 3D S1 + S2 (docs/3D-BRINGUP-SEQUENCE.md 7.3-7.5), in the DMCUB's PSP session after SETUP_TMR
 * (no second LOAD_TOC/SETUP_TMR): the staging window zeroed, each part copied to its slot and
 * read back, LOAD_IP_FW per part in AMDGPU_UCODE_ID order, then AUTOLOAD_RLC
 * (psp_load_non_psp_fw, PSP:3978-4057), after the DMCUB (psp_load_dmcub). A non-zero
 * resp.status is logged and counted and the load goes on, as Linux on bare metal (PSP:933-960).
 * false: a fence timeout or write fault, the ring state unknown (fatal, as for the DMCUB)
 */
static __attribute__((noinline)) bool
gfx_load_parts(void)
{
	const char* s = "S2.gfx";
	uint32 cmd[256], resp[8], nonzero = 0;
	volatile uint32* w = (volatile uint32*)gHost.gfx_carve;
	bool filled = fill_ptr("S1.gfx", "GFX staging window", w, GFX_CARVE_OFFSET, NULL, GFX_CARVE_MAP);
	for (int i = 0; filled && i < sGfxN; i++) {
		const struct gfx_fw_part* p = &sGfxPart[i];
		filled = fill_ptr("S1.gfx", p->name, w + p->slot / 4, GFX_CARVE_OFFSET + p->slot,
			sGfxFile[p->file] + p->offset, p->size);
	}
	for (int i = 0; i < GFX_FW_FILES; i++) {	/* copied: the VRAM slots are the source now */
		free(sGfxFile[i]);
		sGfxFile[i] = NULL;
	}
	if (!filled) {
		gfx_stop("the staging window did not read back");
		return true;
	}
	gHost.gate = GATE_PSP_FW;
	bool ok = true;
	for (int i = 0; i <= sGfxN; i++) {
		const char* what = i < sGfxN ? sGfxPart[i].name : "AUTOLOAD_RLC";
		memset(cmd, 0, sizeof(cmd));
		if (i < sGfxN) {
			uint64 mc = gHost.fb_mc_base + GFX_CARVE_OFFSET + sGfxPart[i].slot;
			cmd[CMDB_CMD_ID / 4] = GFX_CMD_LOAD_IP_FW;
			cmd[CMDB_CMD / 4 + 0] = (uint32)mc;
			cmd[CMDB_CMD / 4 + 1] = (uint32)(mc >> 32);
			cmd[CMDB_CMD / 4 + 2] = sGfxPart[i].size;
			cmd[CMDB_CMD / 4 + 3] = sGfxPart[i].fw_type;
		} else
			cmd[CMDB_CMD_ID / 4] = GFX_CMD_AUTOLOAD_RLC;	/* PSP:4368-4381, no payload */
		ok = submit(s, cmd, resp);
		report("%s: %2d %-24s fw_type %2u -> %s, resp.status 0x%08x\n", s, i + 1, what,
			i < sGfxN ? sGfxPart[i].fw_type : 0, ok ? "fence ok" : "FENCE TIMEOUT", resp[0]);
		if (!ok)
			break;
		nonzero += resp[0] != 0;
	}
	gHost.gate = GATE_DMUB;
	if (!ok) {
		gfx_stop("PSP fence timeout on a GFX command");
		return false;
	}
	report("%s: %d LOAD_IP_FW + AUTOLOAD_RLC sent, %u with resp.status != 0\n", s, sGfxN, nonzero);
	return true;
}

/*
 * 3D S3 + S4 (spec 8, 9.1), after the DMCUB load, before dc_create (Linux: SMU hw_init before
 * DM and GFX hw_init). S3: MP1 firmware flags INTERRUPTS_ENABLED through PCIE_INDEX2/DATA2
 * (smu_v13_0_check_fw_status, smu_v13_0.c:237-259), then EnableGfxImu(1) on the 13.0.4 driver
 * mailbox 66/82/90 (smu_cmn.c:485-627: clear the response, argument, message; poll the response
 * up to 2 s), once, no retry. S4 (read only): RLC_RLCS_BOOTLOAD_STATUS bit 31 and CP_STAT == 0
 * within 2 s (gfx_v11_0.c:3149-3232, budget 100 ms there), then the Appendix B checkpoints.
 * Nothing else: no AllowGfxOff, no gating. A failure stops the 3D path only.
 */
static __attribute__((noinline)) void
gfx_start(void)
{
	const char* s = "S3.smu";
	bigtime_t t0;
	uint32 r = 0;
	sWriteFault = false;
	gHost.gate = GATE_SMU_GFX;
	WR(s, PCIE_INDEX2, SMN_MP1_FW_FLAGS, "smu_v13_0.c:245-246 MP1 FIRMWARE_FLAGS index");
	uint32 flags = rd(PCIE_DATA2);
	report("%s: MP1 FIRMWARE_FLAGS (SMN 0x%x) 0x%08x: INTERRUPTS_ENABLED %u; C2PMSG_90 before"
		" 0x%08x\n", s, SMN_MP1_FW_FLAGS, flags, flags & 1, rd(MP1_C2PMSG_90));
	if (sWriteFault || flags == 0xffffffff || !(flags & 1)) {
		gfx_stop("MP1 firmware flags: PMFW not ready (EnableGfxImu not sent)");
		goto out;
	}
	WR(s, MP1_C2PMSG_90, 0, "smu_cmn.c clear the response");
	WR(s, MP1_C2PMSG_82, 1, "ENABLE_IMU_ARG_GFXOFF_ENABLE (smu_v13_0.c:86)");
	if (sWriteFault) {
		gfx_stop("an SMU mailbox write did not stick (EnableGfxImu not sent)");
		goto out;
	}
	/* the PMFW may consume the message register: not verified */
	wr(s, "MP1_C2PMSG_66", MP1_C2PMSG_66, PPSMC_ENABLE_GFX_IMU, false,
		"EnableGfxImu 0x16 (smu_v13_0_4_ppsmc.h)");
	t0 = system_time();
	while ((r = rd(MP1_C2PMSG_90)) == 0 && system_time() - t0 < GFX_WAIT_US)
		snooze(10);
	report("%s: EnableGfxImu(1) response 0x%08x after %lld us (%s)\n", s, r,
		(long long)(system_time() - t0), r == 1 ? "OK" : r == 0 ? "TIMEOUT" : r == 0xff ? "failed"
		: r == 0xfe ? "unknown command" : r == 0xfd ? "prerequisite not met" : r == 0xfc ? "busy"
		: "unexpected");
	if (r != 1) {
		gfx_stop("EnableGfxImu not acknowledged with 0x1");
		goto out;
	}

	s = "S4.bootload";
	uint32 boot, cp;
	t0 = system_time();
	for (;;) {
		boot = rd(RLC_BOOTLOAD_STATUS);
		cp = rd(CP_STAT);
		if ((boot >> 31) == 1 && boot != 0xffffffff && cp == 0)
			break;
		if (system_time() - t0 > GFX_WAIT_US)
			break;
		snooze(100);
	}
	bool done = (boot >> 31) == 1 && boot != 0xffffffff && cp == 0;
	report("%s: RLC_RLCS_BOOTLOAD_STATUS [0x%05x] 0x%08x, CP_STAT [0x%05x] 0x%08x: %s after %lld"
		" us\n", s, RLC_BOOTLOAD_STATUS, boot, CP_STAT, cp, done ? "BOOTLOAD_COMPLETE" : "TIMEOUT",
		(long long)(system_time() - t0));
	static const struct { const char* name; uint32 off; } kRead[] = {
		{ "GB_ADDR_CONFIG", 0x098f8 }, { "GFX_IMU_CORE_CTRL", 0x382d8 },
		{ "CP_ME_CNTL", 0x2a00c }, { "CP_MEC_CNTL", 0x2a008 }, { "GFX_IMU_CORE_STATUS", 0x382dc },
		{ "GFX_IMU_GFX_RESET_CTRL", 0x382f0 }, { "GFX_IMU_STATUS", 0x38154 },
		{ "GFX_IMU_SCRATCH_0", 0x381a0 }, { "RLC_CNTL", 0x3b000 }, { "RLC_STAT", 0x3b010 },
		{ "RLC_GPM_STAT", 0x3b9ac }, { "GRBM_STATUS", 0x08010 }, { "CP_MES_CNTL", 0x3201c },
		{ "SDMA0_F32_CNTL", 0x3e268 }, { "GCMC_VM_FB_LOCATION_BASE", 0x0a360 },
		{ "GCMC_VM_FB_LOCATION_TOP", 0x0a364 }, { "GCMC_VM_FB_OFFSET", 0x0a01c },
		{ "MP1_C2PMSG_90", MP1_C2PMSG_90 },
	};
	uint32 v[sizeof(kRead) / sizeof(kRead[0])];
	for (size_t i = 0; i < sizeof(kRead) / sizeof(kRead[0]); i++) {
		v[i] = rd(kRead[i].off);
		report("%s: %-24s [0x%05x] 0x%08x\n", s, kRead[i].name, kRead[i].off, v[i]);
	}
	/* Appendix B, S4 rows: bootload bit 31 and CP_STAT 0, GB_ADDR_CONFIG != 0, CRESET clear,
	 * CP_ME_CNTL 0x15000000 (halted) */
	bool gb = v[0] != 0 && v[0] != 0xffffffff, imu = v[1] != 0xffffffff && !(v[1] & 1);
	bool me = v[2] == 0x15000000;
	report("%s: Appendix B: BOOTLOAD_COMPLETE %s, CP_STAT 0 %s, GB_ADDR_CONFIG != 0 %s,"
		" IMU CRESET clear %s, CP_ME_CNTL 0x15000000 %s: %s\n", s, (boot >> 31) == 1 ? "yes" : "NO",
		cp == 0 ? "yes" : "NO", gb ? "yes" : "NO", imu ? "yes" : "NO", me ? "yes" : "NO",
		done && gb && imu && me ? "S4 PASS" : "S4 FAIL");
	const char* why;
	if (!(done && gb && imu && me))
		gfx_stop("S4 checkpoints not met");
	else if (!gfx_rings(&why))
		gfx_stop(why);
out:
	gHost.gate = GATE_DMUB;
}

/* S1: psp_hw_init -> psp_load_fw (PSP:4151-4166, 4060-4082), DMCUB only */
status_t
psp_load_dmcub(void)
{
	uint32 cmd[256], resp[8];
	const char* s = "S1.fw_buf";
	sWriteFault = false;
	if (!fill_at(s, "DMCUB fw_buf", PSP_FWBUF_OFF, sFw + sFwArrayOff, sFwInstBytes)
		|| !fill_at(s, "fence", PSP_FENCE_OFF, NULL, PSP_FENCE_SIZE)
		|| !fill_at(s, "ring", PSP_RING_OFF, NULL, PSP_RING_SIZE))
		return B_IO_ERROR;
	if (!ring_create("S1.ring"))
		goto fail;

	s = "S1.toc";
	if (!fill_at(s, "fw_pri (clear)", PSP_FW_PRI_OFF, NULL, PSP_1_MEG)
		|| !fill_at(s, "TOC -> fw_pri", PSP_FW_PRI_OFF, sToc + sTocOff, sTocSize))
		goto fail;
	uint64 fwPri = carve_mc(PSP_FW_PRI_OFF);
	memset(cmd, 0, sizeof(cmd));
	cmd[CMDB_CMD_ID / 4] = GFX_CMD_LOAD_TOC;
	cmd[CMDB_CMD / 4 + 0] = (uint32)fwPri;
	cmd[CMDB_CMD / 4 + 1] = (uint32)(fwPri >> 32);
	cmd[CMDB_CMD / 4 + 2] = sTocSize;
	if (!submit(s, cmd, resp))
		goto fail;
	sTmrSize = (resp[4] + 0xfff) & ~0xfffu;
	if (resp[4] == 0 || sTmrSize > TMR_MAX) {
		report("%s: TMR size 0x%x out of range\n", s, resp[4]);
		goto fail;
	}

	s = "S1.tmr";
	uint64 tmrMc = gHost.fb_mc_base + TMR_OFFSET;
	uint64 tmrPa = gHost.carve_phys - CARVE_OFFSET + TMR_OFFSET;	/* amdgpu_gmc_vram_mc2pa */
	memset(cmd, 0, sizeof(cmd));
	cmd[CMDB_CMD_ID / 4] = GFX_CMD_SETUP_TMR;
	cmd[CMDB_CMD / 4 + 0] = (uint32)tmrMc;
	cmd[CMDB_CMD / 4 + 1] = (uint32)(tmrMc >> 32);
	cmd[CMDB_CMD / 4 + 2] = sTmrSize;
	cmd[CMDB_CMD / 4 + 3] = TMR_FLAG_VIRT_PHY;
	cmd[CMDB_CMD / 4 + 4] = (uint32)tmrPa;
	cmd[CMDB_CMD / 4 + 5] = (uint32)(tmrPa >> 32);
	if (!submit(s, cmd, resp))
		goto fail;

	s = "S1.load_ip_fw";
	uint64 fwMc = carve_mc(PSP_FWBUF_OFF);
	memset(cmd, 0, sizeof(cmd));
	cmd[CMDB_CMD_ID / 4] = GFX_CMD_LOAD_IP_FW;
	cmd[CMDB_CMD / 4 + 0] = (uint32)fwMc;
	cmd[CMDB_CMD / 4 + 1] = (uint32)(fwMc >> 32);
	cmd[CMDB_CMD / 4 + 2] = sFwInstBytes;
	cmd[CMDB_CMD / 4 + 3] = GFX_FW_TYPE_DMUB;
	if (!submit(s, cmd, resp))
		goto fail;
	gHost.fw.psp_loaded = true;
	gHost.fw.tmr_mc_addr = tmrMc;
	report("%s: DMCUB loaded by the PSP at TMR 0x%08x_%08x; %d PSP register writes\n", s,
		resp[3], resp[2], sWrites);
	/*
	 * 3D after the DMCUB, so no GFX failure can cost the display its firmware. Linux's only order
	 * rule here is AUTOLOAD_RLC after the last GFX part ("Start rlc autoload after psp received
	 * all the gfx firmware", amdgpu_psp.c:4046-4054); the DMCUB is not a GFX part (it follows
	 * RLC_G in AMDGPU_UCODE_ID only by enum order, amdgpu_ucode.h:534,547), and under SR-IOV the
	 * autoload trigger moves to another ucode id, so the DMCUB's place is not a constraint. A GFX
	 * fence timeout leaves the PSP ring in an unknown state; the display no longer needs it.
	 */
	if (gHost.gfx && gfx_load_parts() && gHost.gfx)	/* false/stopped: staging or a fence */
		gfx_start();
	if (gHost.gfx) {
		report("gfx: 3D S0-S9 PASS: firmware autoloaded, GFXHUB, IH ring 0 and its interrupt, CP gfx"
			" ring and SDMA0 ring and IB tests with their EOP / trap IVs; CP gfx ring 0 and SDMA0"
			" queue 0 left live, IH left enabled\n");
		gpu3d_publish();
	}
	return B_OK;

fail:
	report("%s: FAILED (no retry)\n", s);
	psp_ring_stop(s);
	return B_IO_ERROR;
}

void
psp_free(void)
{
	free(sFw);
	free(sToc);
	sFw = sToc = NULL;
	for (int i = 0; i < GFX_FW_FILES; i++) {
		free(sGfxFile[i]);
		sGfxFile[i] = NULL;
	}
	gHost.fw.image = NULL;
}
