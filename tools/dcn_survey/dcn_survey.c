/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * dcn_survey: P1a.0 read-only survey of the DCN 3.1.4 display pipe on a
 * Radeon 780M (Phoenix) under Haiku, plus the P1a hard gate: the scanout
 * surface's VRAM offset equals the VRAM offset of Haiku's frame buffer (via
 * its BAR0 or carve-out alias), and the surface fits inside BAR0.
 *
 * Read-only by construction: BAR5, BAR0 and the carve-out are mapped through
 * /dev/misc/poke with B_READ_AREA only. No register, PCI config or memory
 * writes. Haiku's frame buffer is cloned from /dev/graphics/framebuffer
 * (VESA_CLONE_FRAME_BUFFER; the driver always clones read/write) and is only
 * read, to look up its physical address (POKE_GET_PHYSICAL_ADDRESS) and to
 * compare pixels.
 *
 * Register byte offsets into BAR5 = (segment base + dword offset) * 4.
 * Segment bases come from the IP discovery table of this box
 * (amdgpu-p0/discovery.bin, decoded): DMU 3.1.4 = 0x12 0xc0 0x34c0 0x9000
 * 0x2403c00; MMHUB 3.0.1 = 0x13200 0x1a000 0x2408800; MP0 13.0.4 = 0x4000
 * 0x16000 ... Dword offsets and BASE_IDX from the Linux headers
 * (drivers/gpu/drm/amd/include/asic_reg/, Linux 7.4-rc3 65e4fd94):
 *
 * register                                   header:line (inst 0/1/2/3)              byte offset (inst 0 1 2 3)
 * HUBPn_DCSURF_SURFACE_CONFIG                dcn_3_1_4_offset.h:3406/3700/3994/4288   0x0ea94 0x0ee04 0x0f174 0x0f4e4
 * HUBPn_DCSURF_TILING_CONFIG                 dcn_3_1_4_offset.h:3410/3704/3998/4292   0x0ea9c 0x0ee0c 0x0f17c 0x0f4ec
 * HUBPn_DCSURF_PRI_VIEWPORT_START            dcn_3_1_4_offset.h:3412/3706/4000/4294   0x0eaa4 0x0ee14 0x0f184 0x0f4f4
 * HUBPn_DCSURF_PRI_VIEWPORT_DIMENSION        dcn_3_1_4_offset.h:3414/3708/4002/4296   0x0eaa8 0x0ee18 0x0f188 0x0f4f8
 * HUBPn_DCHUBP_CNTL                          dcn_3_1_4_offset.h:3432/3726/4020/4314   0x0eacc 0x0ee3c 0x0f1ac 0x0f51c
 * HUBPREQn_DCSURF_SURFACE_PITCH              dcn_3_1_4_offset.h:3450/3744/4038/4332   0x0eb1c 0x0ee8c 0x0f1fc 0x0f56c
 * HUBPREQn_VMID_SETTINGS_0                   dcn_3_1_4_offset.h:3454/3748/4042/4336   0x0eb24 0x0ee94 0x0f204 0x0f574
 * HUBPREQn_DCSURF_PRIMARY_SURFACE_ADDRESS    dcn_3_1_4_offset.h:3456/3750/4044/4338   0x0eb28 0x0ee98 0x0f208 0x0f578
 * HUBPREQn_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH dcn_3_1_4_offset.h:3458/3752/4046/4340 0x0eb2c 0x0ee9c 0x0f20c 0x0f57c
 * HUBPREQn_DCSURF_SURFACE_CONTROL            dcn_3_1_4_offset.h:3488/3782/4076/4370   0x0eb68 0x0eed8 0x0f248 0x0f5b8
 * HUBPREQn_DCSURF_FLIP_CONTROL               dcn_3_1_4_offset.h:3490/3784/4078/4372   0x0eb6c 0x0eedc 0x0f24c 0x0f5bc
 * HUBPREQn_DCSURF_SURFACE_INUSE              dcn_3_1_4_offset.h:3496/3790/4084/4378   0x0eb84 0x0eef4 0x0f264 0x0f5d4
 * HUBPREQn_DCSURF_SURFACE_INUSE_HIGH         dcn_3_1_4_offset.h:3498/3792/4086/4380   0x0eb88 0x0eef8 0x0f268 0x0f5d8
 * HUBPREQn_DCSURF_SURFACE_EARLIEST_INUSE     dcn_3_1_4_offset.h:3504/3798/4092/4386   0x0eb94 0x0ef04 0x0f274 0x0f5e4
 * HUBPREQn_DCSURF_SURFACE_EARLIEST_INUSE_HIGH dcn_3_1_4_offset.h:3506/3800/4094/4388  0x0eb98 0x0ef08 0x0f278 0x0f5e8
 * DOMAINn_PG_STATUS (n = HUBPn)              dcn_3_1_4_offset.h:1718/1722/1726/1730   0x0d504 0x0d50c 0x0d514 0x0d51c
 * OTGn_OTG_CONTROL                           dcn_3_1_4_offset.h:7856/8068/8280/8492   0x14004 0x14204 0x14404 0x14604
 * OTGn_OTG_STATUS                            dcn_3_1_4_offset.h:7866/8078/8290/8502   0x14024 0x14224 0x14424 0x14624
 * OTGn_OTG_STATUS_POSITION                   dcn_3_1_4_offset.h:7868/8080/8292/8504   0x14028 0x14228 0x14428 0x14628
 * OTGn_OTG_STATUS_FRAME_COUNT                dcn_3_1_4_offset.h:7872/8084/8296/8508   0x14030 0x14230 0x14430 0x14630
 * OTGn_OTG_H_TOTAL                           dcn_3_1_4_offset.h:7812/8024/8236/8448   0x13fa8 0x141a8 0x143a8 0x145a8
 * OTGn_OTG_H_BLANK_START_END                 dcn_3_1_4_offset.h:7814/8026/8238/8450   0x13fac 0x141ac 0x143ac 0x145ac
 * OTGn_OTG_V_TOTAL                           dcn_3_1_4_offset.h:7822/8034/8246/8458   0x13fbc 0x141bc 0x143bc 0x145bc
 * OTGn_OTG_V_BLANK_START_END                 dcn_3_1_4_offset.h:7836/8048/8260/8472   0x13fd8 0x141d8 0x143d8 0x145d8
 * DCN_VM_FB_LOCATION_BASE / TOP / OFFSET     dcn_3_1_4_offset.h:2928/2930/2932        0x0e4d4 0x0e4d8 0x0e4dc
 * DCN_VM_AGP_BOT / TOP / BASE                dcn_3_1_4_offset.h:2934/2936/2938        0x0e4e0 0x0e4e4 0x0e4e8
 * MMMC_VM_FB_LOCATION_BASE / TOP             mmhub_3_0_1_offset.h:1668/1670           0x6a3b0 0x6a3b4
 * MMMC_VM_FB_OFFSET                          mmhub_3_0_1_offset.h:1626                0x6a35c
 * MMMC_VM_AGP_TOP / BOT / BASE               mmhub_3_0_1_offset.h:1672/1674/1676      0x6a3b8 0x6a3bc 0x6a3c0
 * MMMC_VM_SYSTEM_APERTURE_LOW / HIGH_ADDR    mmhub_3_0_1_offset.h:1678/1680           0x6a3c4 0x6a3c8
 * MP0_SMN_C2PMSG_33 / 35 / 64 / 81           mp_13_0_4_offset.h:33/37/95/129          0x58184 0x5818c 0x58200 0x58244
 * (all DMU registers BASE_IDX 2 = 0x34c0; MMHUB BASE_IDX 1 = 0x1a000;
 *  MP0 BASE_IDX 1 = 0x16000)
 *
 * Fields (dcn_3_1_4_sh_mask.h unless noted):
 *   DCHUBP_CNTL: HUBP_BLANK_EN bit 0 (:17297), HUBP_VTG_SEL bits 7:4 (:17301/17319)
 *   SURFACE_CONFIG: SURFACE_PIXEL_FORMAT bits 6:0 (:17198/17202); 8 = ARGB8888
 *     (display/dc/hubp/dcn20/dcn20_hubp.c:471-474)
 *   TILING_CONFIG: SW_MODE bits 4:0 (:17216/17220); 0 = linear
 *   PRI_VIEWPORT_DIMENSION: WIDTH 13:0, HEIGHT 29:16 (:17230-17233)
 *   SURFACE_PITCH: PITCH 13:0 (:17389/17391), programmed as pixels - 1
 *     (dcn20_hubp.c:350)
 *   VMID_SETTINGS_0: VMID 3:0 (:17399/17400)
 *   PRIMARY_SURFACE_ADDRESS_HIGH / SURFACE_INUSE_HIGH: 15:0 (:17406/17537)
 *   FLIP_CONTROL: SURFACE_FLIP_PENDING bit 8 (:17482/17492)
 *   DOMAINn_PG_STATUS: PGFSM_PWR_STATUS 31:30 (:9984/9986), 0 = on, 2 = off
 *     (hwss/dcn31/dcn31_hwseq.c:464, dcn10_hwseq.c:83-84)
 *   OTG_CONTROL: OTG_MASTER_EN bit 0 (:31413/31420)
 *   OTG_H_TOTAL / OTG_V_TOTAL: 14:0 (:31249/31276); H/V_BLANK_START 14:0,
 *     H/V_BLANK_END 30:16 (:31252-31255, :31319-31322); active =
 *     total - ((total - blank_start) + blank_end)
 *     (optc/dcn10/dcn10_optc.c:1317)
 *   OTG_STATUS_FRAME_COUNT: 23:0 (:31471/31472)
 *   DCN_VM_FB_*: 23:0, address >> 24 (:16056-16063; hubbub/dcn31/
 *     dcn31_hubbub.c:912-923 programs ADDR_HI24)
 *   MMMC_VM_FB_LOCATION_BASE/TOP, FB_OFFSET, AGP_*: 23:0, address >> 24
 *     (mmhub_3_0_1_sh_mask.h:7133-7232; amdgpu/mmhub_v3_0_1.c:503-517)
 *   MMMC_VM_SYSTEM_APERTURE_LOW/HIGH_ADDR: 29:0, address >> 18
 *     (mmhub_3_0_1_sh_mask.h:7234-7238; amdgpu_dm.c:370-382)
 *   C2PMSG_81 != 0: PSP sOS running (amdgpu/psp_v13_0_4.c:66-68);
 *   C2PMSG_35 bit 31: bootloader ready (psp_v13_0_4.c:80-83);
 *   C2PMSG_64 bit 31: sOS ready for ring (psp_v13_0_4.c:259-261)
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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <OS.h>
#include <PCI.h>
#include <drivers/poke.h>
#include <Drivers.h>

/* headers/private/graphics/vesa/vesa_info.h (C++ only): VESA_GET_PRIVATE_DATA
 * = B_DEVICE_OP_CODES_END + 1, then VESA_CLONE_FRAME_BUFFER */
#define VESA_CLONE_FRAME_BUFFER	(B_DEVICE_OP_CODES_END + 2)

/* per-instance byte offsets, from the table above */
static const uint32 rSurfConfig[4]  = { 0x0ea94, 0x0ee04, 0x0f174, 0x0f4e4 };
static const uint32 rTiling[4]      = { 0x0ea9c, 0x0ee0c, 0x0f17c, 0x0f4ec };
static const uint32 rVpStart[4]     = { 0x0eaa4, 0x0ee14, 0x0f184, 0x0f4f4 };
static const uint32 rVpDim[4]       = { 0x0eaa8, 0x0ee18, 0x0f188, 0x0f4f8 };
static const uint32 rHubpCntl[4]    = { 0x0eacc, 0x0ee3c, 0x0f1ac, 0x0f51c };
static const uint32 rPitch[4]       = { 0x0eb1c, 0x0ee8c, 0x0f1fc, 0x0f56c };
static const uint32 rVmid[4]        = { 0x0eb24, 0x0ee94, 0x0f204, 0x0f574 };
static const uint32 rAddr[4]        = { 0x0eb28, 0x0ee98, 0x0f208, 0x0f578 };
static const uint32 rAddrHi[4]      = { 0x0eb2c, 0x0ee9c, 0x0f20c, 0x0f57c };
static const uint32 rSurfCtl[4]     = { 0x0eb68, 0x0eed8, 0x0f248, 0x0f5b8 };
static const uint32 rFlip[4]        = { 0x0eb6c, 0x0eedc, 0x0f24c, 0x0f5bc };
static const uint32 rInuse[4]       = { 0x0eb84, 0x0eef4, 0x0f264, 0x0f5d4 };
static const uint32 rInuseHi[4]     = { 0x0eb88, 0x0eef8, 0x0f268, 0x0f5d8 };
static const uint32 rEarliest[4]    = { 0x0eb94, 0x0ef04, 0x0f274, 0x0f5e4 };
static const uint32 rEarliestHi[4]  = { 0x0eb98, 0x0ef08, 0x0f278, 0x0f5e8 };
static const uint32 rPgStatus[4]    = { 0x0d504, 0x0d50c, 0x0d514, 0x0d51c };
static const uint32 rOtgCtl[4]      = { 0x14004, 0x14204, 0x14404, 0x14604 };
static const uint32 rOtgStatus[4]   = { 0x14024, 0x14224, 0x14424, 0x14624 };
static const uint32 rOtgPos[4]      = { 0x14028, 0x14228, 0x14428, 0x14628 };
static const uint32 rOtgFrame[4]    = { 0x14030, 0x14230, 0x14430, 0x14630 };
static const uint32 rOtgHTotal[4]   = { 0x13fa8, 0x141a8, 0x143a8, 0x145a8 };
static const uint32 rOtgHBlank[4]   = { 0x13fac, 0x141ac, 0x143ac, 0x145ac };
static const uint32 rOtgVTotal[4]   = { 0x13fbc, 0x141bc, 0x143bc, 0x145bc };
static const uint32 rOtgVBlank[4]   = { 0x13fd8, 0x141d8, 0x143d8, 0x145d8 };

#define DCN_VM_FB_LOCATION_BASE		0x0e4d4
#define DCN_VM_FB_LOCATION_TOP		0x0e4d8
#define DCN_VM_FB_OFFSET		0x0e4dc
#define DCN_VM_AGP_BOT			0x0e4e0
#define DCN_VM_AGP_TOP			0x0e4e4
#define DCN_VM_AGP_BASE			0x0e4e8
#define MMMC_VM_FB_OFFSET		0x6a35c
#define MMMC_VM_FB_LOCATION_BASE	0x6a3b0
#define MMMC_VM_FB_LOCATION_TOP		0x6a3b4
#define MMMC_VM_AGP_TOP			0x6a3b8
#define MMMC_VM_AGP_BOT			0x6a3bc
#define MMMC_VM_AGP_BASE		0x6a3c0
#define MMMC_VM_SYSTEM_APERTURE_LOW	0x6a3c4
#define MMMC_VM_SYSTEM_APERTURE_HIGH	0x6a3c8
#define MP0_C2PMSG_33			0x58184
#define MP0_C2PMSG_35			0x5818c
#define MP0_C2PMSG_64			0x58200
#define MP0_C2PMSG_81			0x58244
#define MMIO_NEEDED			(MMMC_VM_SYSTEM_APERTURE_HIGH + 4)

#define HI24(r)		((uint64)((r) & 0x00ffffff) << 24)

static int sPoke = -1;
static const volatile uint8* sMmio;

static void
die(const char* msg)
{
	fprintf(stderr, "FATAL: %s\n", msg);
	exit(1);
}

static const volatile uint8*
map_ro(phys_addr_t phys, size_t size, const char* name)
{
	phys_addr_t base = phys & ~(phys_addr_t)(B_PAGE_SIZE - 1);
	size_t len = (size + (phys - base) + B_PAGE_SIZE - 1)
		& ~(size_t)(B_PAGE_SIZE - 1);
	mem_map_args a;
	memset(&a, 0, sizeof(a));
	a.signature = POKE_SIGNATURE;
	a.name = name;
	a.physical_address = base;
	a.size = len;
	a.flags = B_ANY_ADDRESS;
	a.protection = B_READ_AREA;
	if (ioctl(sPoke, POKE_MAP_MEMORY, &a, sizeof(a)) < 0 || a.area < 0) {
		fprintf(stderr, "map 0x%llx+0x%zx: %s\n", (unsigned long long)base,
			len, strerror(errno));
		return NULL;
	}
	return (const volatile uint8*)a.address + (phys - base);
}

static uint32
rd(uint32 byteOff)
{
	return *(const volatile uint32*)(sMmio + byteOff);
}

/* prints and returns a register */
static uint32
dump(const char* name, uint32 off)
{
	uint32 v = rd(off);
	printf("  %-40s [0x%05x] = 0x%08x\n", name, off, v);
	return v;
}

/* fraction (0..1000) of equal dwords over n bytes */
static int
same_permille(const volatile uint8* a, const volatile uint8* b, size_t n)
{
	size_t eq = 0;
	for (size_t i = 0; i < n; i += 4)
		eq += *(const volatile uint32*)(a + i) == *(const volatile uint32*)(b + i);
	return (int)(eq * 1000 / (n / 4));
}

int
main(void)
{
	sPoke = open(POKE_DEVICE_FULLNAME, O_RDONLY);
	if (sPoke < 0)
		die("cannot open " POKE_DEVICE_FULLNAME);

	pci_info pi;
	int found = 0;
	for (uint8 idx = 0; idx < 255; idx++) {
		pci_info_args a = { POKE_SIGNATURE, idx, &pi, B_ERROR };
		if (ioctl(sPoke, POKE_GET_NTH_PCI_INFO, &a, sizeof(a)) != 0
			|| a.status != B_OK)
			break;
		if (pi.vendor_id == 0x1002 && pi.class_base == 0x03) {
			found = 1;
			break;
		}
	}
	if (!found)
		die("no AMD display controller found");
	printf("GPU %04x:%04x rev %02x at %d:%d:%d\n", pi.vendor_id, pi.device_id,
		pi.revision, pi.bus, pi.device, pi.function);
	if (pi.device_id != 0x15bf && pi.device_id != 0x1900)
		die("not a Phoenix (1002:15bf / 1002:1900); offsets are DCN 3.1.4 only");

	phys_addr_t bar0 = ((phys_addr_t)pi.u.h0.base_registers[1] << 32)
		| (pi.u.h0.base_registers[0] & ~0xfu);
	uint64 bar0Size = ((uint64)pi.u.h0.base_register_sizes[1] << 32)
		| pi.u.h0.base_register_sizes[0];
	phys_addr_t bar5 = pi.u.h0.base_registers[5] & ~0xfu;
	uint32 bar5Size = pi.u.h0.base_register_sizes[5];
	printf("BAR0 FB   0x%llx size 0x%llx\nBAR5 MMIO 0x%llx size 0x%x\n",
		(unsigned long long)bar0, (unsigned long long)bar0Size,
		(unsigned long long)bar5, bar5Size);
	if (!bar5 || bar5Size < MMIO_NEEDED)
		die("BAR5 missing or too small");
	sMmio = map_ro(bar5, bar5Size, "dcn_survey mmio");
	if (sMmio == NULL)
		die("cannot map BAR5");

	/* ---- PSP ---- */
	printf("\n[MP0 / PSP]\n");
	dump("MP0_SMN_C2PMSG_33", MP0_C2PMSG_33);
	uint32 c35 = dump("MP0_SMN_C2PMSG_35", MP0_C2PMSG_35);
	uint32 c64 = dump("MP0_SMN_C2PMSG_64", MP0_C2PMSG_64);
	uint32 c81 = dump("MP0_SMN_C2PMSG_81", MP0_C2PMSG_81);
	int psp_ok = c81 != 0 && c81 != 0xffffffff;
	printf("  PSP sOS: %s (C2PMSG_81 %s 0); bootloader ready bit: %s; "
		"sOS ring-ready bit: %s\n", c81 == 0xffffffff ? "UNKNOWN (all-ones)"
		: psp_ok ? "ALIVE" : "NOT RUNNING", psp_ok ? "!=" : "==",
		c35 == 0xffffffff ? "UNKNOWN (all-ones)" : c35 >> 31 ? "1" : "0",
		c64 == 0xffffffff ? "UNKNOWN (all-ones)" : c64 >> 31 ? "1" : "0");

	/* ---- memory controller apertures ---- */
	printf("\n[MMHUB 3.0.1]\n");
	uint32 mmBase = dump("MMMC_VM_FB_LOCATION_BASE", MMMC_VM_FB_LOCATION_BASE);
	uint32 mmTop = dump("MMMC_VM_FB_LOCATION_TOP", MMMC_VM_FB_LOCATION_TOP);
	uint32 mmOff = dump("MMMC_VM_FB_OFFSET", MMMC_VM_FB_OFFSET);
	uint32 mmAgpBase = dump("MMMC_VM_AGP_BASE", MMMC_VM_AGP_BASE);
	uint32 mmAgpBot = dump("MMMC_VM_AGP_BOT", MMMC_VM_AGP_BOT);
	uint32 mmAgpTop = dump("MMMC_VM_AGP_TOP", MMMC_VM_AGP_TOP);
	uint32 sysLo = dump("MMMC_VM_SYSTEM_APERTURE_LOW_ADDR",
		MMMC_VM_SYSTEM_APERTURE_LOW);
	uint32 sysHi = dump("MMMC_VM_SYSTEM_APERTURE_HIGH_ADDR",
		MMMC_VM_SYSTEM_APERTURE_HIGH);
	uint64 fbStart = HI24(mmBase), fbEnd = HI24(mmTop) | 0xffffff;
	uint64 fbOffset = HI24(mmOff);
	printf("  FB aperture MC 0x%llx-0x%llx -> phys 0x%llx; AGP MC 0x%llx-0x%llx"
		" base 0x%llx%s; system aperture 0x%llx-0x%llx\n",
		(unsigned long long)fbStart, (unsigned long long)fbEnd,
		(unsigned long long)fbOffset, (unsigned long long)HI24(mmAgpBot),
		(unsigned long long)(HI24(mmAgpTop) | 0xffffff),
		(unsigned long long)HI24(mmAgpBase),
		(mmAgpBot & 0xffffff) > (mmAgpTop & 0xffffff) ? " (disabled)" : "",
		(unsigned long long)((uint64)(sysLo & 0x3fffffff) << 18),
		(unsigned long long)((uint64)(sysHi & 0x3fffffff) << 18));

	printf("\n[DCHUBBUB DCN_VM]\n");
	uint32 dBase = dump("DCN_VM_FB_LOCATION_BASE", DCN_VM_FB_LOCATION_BASE);
	uint32 dTop = dump("DCN_VM_FB_LOCATION_TOP", DCN_VM_FB_LOCATION_TOP);
	uint32 dOff = dump("DCN_VM_FB_OFFSET", DCN_VM_FB_OFFSET);
	dump("DCN_VM_AGP_BOT", DCN_VM_AGP_BOT);
	dump("DCN_VM_AGP_TOP", DCN_VM_AGP_TOP);
	dump("DCN_VM_AGP_BASE", DCN_VM_AGP_BASE);
	int dcnVmSame = dBase == mmBase && dTop == mmTop && dOff == mmOff;
	printf("  DCN_VM FB base/top/offset %s MMHUB\n",
		dcnVmSame ? "equal" : "DIFFER FROM");

	/* ---- pipes ---- */
	int active = -1, nActive = 0;
	uint64 mcAddr[4] = { 0 }, surfBytes[4] = { 0 };
	for (int n = 0; n < 4; n++) {
		printf("\n[HUBP%d]\n", n);
		uint32 pg = dump("DOMAIN_PG_STATUS", rPgStatus[n]);
		uint32 pwr = pg >> 30;
		if (pg == 0xffffffff || pwr != 0) {
			printf("  power domain %s: HUBP%d registers not read\n",
				pg == 0xffffffff ? "UNKNOWN (all-ones)" : "gated", n);
			continue;
		}
		uint32 cntl = dump("DCHUBP_CNTL", rHubpCntl[n]);
		uint32 cfg = dump("DCSURF_SURFACE_CONFIG", rSurfConfig[n]);
		uint32 til = dump("DCSURF_TILING_CONFIG", rTiling[n]);
		uint32 vps = dump("DCSURF_PRI_VIEWPORT_START", rVpStart[n]);
		uint32 vpd = dump("DCSURF_PRI_VIEWPORT_DIMENSION", rVpDim[n]);
		uint32 pit = dump("DCSURF_SURFACE_PITCH", rPitch[n]);
		uint32 vmid = dump("VMID_SETTINGS_0", rVmid[n]);
		uint32 lo = dump("DCSURF_PRIMARY_SURFACE_ADDRESS", rAddr[n]);
		uint32 hi = dump("DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH", rAddrHi[n]);
		dump("DCSURF_SURFACE_CONTROL", rSurfCtl[n]);
		uint32 flip = dump("DCSURF_FLIP_CONTROL", rFlip[n]);
		uint32 iu = dump("DCSURF_SURFACE_INUSE", rInuse[n]);
		uint32 iuh = dump("DCSURF_SURFACE_INUSE_HIGH", rInuseHi[n]);
		uint32 ei = dump("DCSURF_SURFACE_EARLIEST_INUSE", rEarliest[n]);
		uint32 eih = dump("DCSURF_SURFACE_EARLIEST_INUSE_HIGH", rEarliestHi[n]);
		uint64 mc = (uint64)(hi & 0xffff) << 32 | lo;
		uint64 inuse = (uint64)(iuh & 0xffff) << 32 | iu;
		uint64 earliest = (uint64)(eih & 0xffff) << 32 | ei;
		uint32 vtg = (cntl >> 4) & 0xf;
		int blank = cntl & 1;
		printf("  => addr MC 0x%llx, inuse 0x%llx, earliest 0x%llx, flip pending %u\n"
			"     blank %d, VTG_SEL (OTG) %u, VMID %u, pixel format %u%s, "
			"SW_MODE %u%s\n     viewport %ux%u at (%u,%u), pitch %u px\n",
			(unsigned long long)mc, (unsigned long long)inuse,
			(unsigned long long)earliest, (flip >> 8) & 1, blank, vtg,
			vmid & 0xf, cfg & 0x7f, (cfg & 0x7f) == 8 ? " (ARGB8888)" : "",
			til & 0x1f, (til & 0x1f) == 0 ? " (linear)" : "",
			vpd & 0x3fff, (vpd >> 16) & 0x3fff, vps & 0x3fff,
			(vps >> 16) & 0x3fff, (pit & 0x3fff) + 1);
		if (!blank && mc != 0 && (vmid & 0xf) == 0 && vtg < 4
			&& (rd(rOtgCtl[vtg]) & 1)) {
			mcAddr[n] = mc;
			/* gate sizes the surface as pitch x height x 4 (ARGB8888) */
			surfBytes[n] = (uint64)((pit & 0x3fff) + 1) * ((vpd >> 16) & 0x3fff) * 4;
			active = n;
			nActive++;
		}
	}

	uint32 frame0[4];
	for (int n = 0; n < 4; n++)
		frame0[n] = rd(rOtgFrame[n]) & 0xffffff;
	bigtime_t t0 = system_time();
	snooze(1000000);
	bigtime_t dt = system_time() - t0;
	for (int n = 0; n < 4; n++) {
		printf("\n[OTG%d]\n", n);
		uint32 ctl = dump("OTG_CONTROL", rOtgCtl[n]);
		dump("OTG_STATUS", rOtgStatus[n]);
		dump("OTG_STATUS_POSITION", rOtgPos[n]);
		uint32 fc = dump("OTG_STATUS_FRAME_COUNT", rOtgFrame[n]) & 0xffffff;
		uint32 ht = dump("OTG_H_TOTAL", rOtgHTotal[n]) & 0x7fff;
		uint32 hb = dump("OTG_H_BLANK_START_END", rOtgHBlank[n]);
		uint32 vt = dump("OTG_V_TOTAL", rOtgVTotal[n]) & 0x7fff;
		uint32 vb = dump("OTG_V_BLANK_START_END", rOtgVBlank[n]);
		uint32 hbs = hb & 0x7fff, hbe = (hb >> 16) & 0x7fff;
		uint32 vbs = vb & 0x7fff, vbe = (vb >> 16) & 0x7fff;
		/* dcn10_optc.c:1317 */
		int hAct = (int)ht - (int)((ht - hbs) + hbe);
		int vAct = (int)vt - (int)((vt - vbs) + vbe);
		double hz = (double)((fc - frame0[n]) & 0xffffff) * 1e6 / (double)dt;
		printf("  => master_en %u, total %ux%u, active %dx%d, %.2f frames/s\n",
			ctl & 1, ht + 1, vt + 1, hAct, vAct, hz);
	}

	/* ---- Haiku's frame buffer: clone it and ask poke for its physical page ---- */
	printf("\n[Haiku frame buffer]\n");
	phys_addr_t haikuPhys = 0;
	const volatile uint8* haikuFb = NULL;
	size_t haikuSize = 0;
	int fbfd = open("/dev/graphics/framebuffer", O_RDONLY);
	area_info ai;
	if (fbfd < 0)
		printf("  open /dev/graphics/framebuffer: %s\n", strerror(errno));
	else if (ioctl(fbfd, VESA_CLONE_FRAME_BUFFER, &ai, sizeof(ai)) != 0)
		printf("  VESA_CLONE_FRAME_BUFFER: %s\n", strerror(errno));
	else {
		haikuFb = (const volatile uint8*)ai.address;
		haikuSize = ai.size;
		mem_map_args q;
		memset(&q, 0, sizeof(q));
		q.signature = POKE_SIGNATURE;
		q.address = ai.address;
		q.size = B_PAGE_SIZE;
		if (ioctl(sPoke, POKE_GET_PHYSICAL_ADDRESS, &q, sizeof(q)) != 0)
			printf("  POKE_GET_PHYSICAL_ADDRESS: %s\n", strerror(errno));
		else if (q.size == 0 || (q.physical_address & (B_PAGE_SIZE - 1)))
			printf("  POKE_GET_PHYSICAL_ADDRESS gave implausible 0x%llx/0x%zx\n",
				(unsigned long long)q.physical_address, q.size);
		else
			haikuPhys = q.physical_address;
		printf("  clone area %d at %p size 0x%zx; phys of first page: ",
			(int)ai.area, ai.address, haikuSize);
		if (haikuPhys)
			printf("0x%llx (source: /dev/graphics/framebuffer "
				"VESA_CLONE_FRAME_BUFFER + poke POKE_GET_PHYSICAL_ADDRESS)\n",
				(unsigned long long)haikuPhys);
		else
			printf("UNKNOWN\n");
	}

	/* ---- the gate ---- */
	printf("\n[P1a gate]\n");
	int pass = 1;
	if (nActive != 1) {
		printf("  active pipe: %s (%d candidates)\n",
			nActive ? "AMBIGUOUS" : "UNKNOWN", nActive);
		pass = 0;
	} else
		printf("  active pipe: HUBP%d -> OTG%u\n", active,
			(rd(rHubpCntl[active]) >> 4) & 0xf);
	uint64 mc = nActive == 1 ? mcAddr[active] : 0;
	phys_addr_t phys = 0;
	if (mc == 0) {
		printf("  surface MC address: UNKNOWN\n");
		pass = 0;
	} else if (mc < fbStart || mc > fbEnd) {
		printf("  surface MC 0x%llx outside MMHUB FB aperture: UNKNOWN translation\n",
			(unsigned long long)mc);
		pass = 0;
	} else {
		phys = mc - fbStart + fbOffset;
		printf("  phys = mc 0x%llx - FB_BASE(0x%06x<<24) 0x%llx + FB_OFFSET"
			"(0x%06x<<24) 0x%llx = 0x%llx\n", (unsigned long long)mc,
			mmBase & 0xffffff, (unsigned long long)fbStart, mmOff & 0xffffff,
			(unsigned long long)fbOffset, (unsigned long long)phys);
		if (!dcnVmSame) {
			uint64 dS = HI24(dBase), dE = HI24(dTop) | 0xffffff;
			if (mc >= dS && mc <= dE)
				printf("  DCN_VM translation would give 0x%llx\n",
					(unsigned long long)(mc - dS + HI24(dOff)));
			else
				printf("  DCN_VM aperture does not contain mc\n");
		}
	}
	/*
	 * Compare VRAM offsets, not physical addresses: Haiku's GOP buffer may be
	 * the BAR0 alias or the carve-out alias of the same VRAM.
	 */
	uint64 vramSize = fbEnd - fbStart + 1;
	int scanKnown = phys != 0, haikuKnown = 0;
	uint64 scanOff = scanKnown ? mc - fbStart : 0, haikuOff = 0;
	if (haikuPhys == 0)
		printf("  Haiku frame buffer phys: UNKNOWN\n");
	else if (haikuPhys >= bar0 && haikuPhys < bar0 + bar0Size) {
		haikuOff = haikuPhys - bar0;
		haikuKnown = 1;
		printf("  Haiku frame buffer phys 0x%llx: BAR0 alias, VRAM offset 0x%llx\n",
			(unsigned long long)haikuPhys, (unsigned long long)haikuOff);
	} else if (haikuPhys >= fbOffset && haikuPhys - fbOffset < vramSize) {
		haikuOff = haikuPhys - fbOffset;
		haikuKnown = 1;
		printf("  Haiku frame buffer phys 0x%llx: carve-out alias, VRAM offset"
			" 0x%llx\n", (unsigned long long)haikuPhys,
			(unsigned long long)haikuOff);
	} else
		printf("  Haiku frame buffer phys 0x%llx: neither BAR0 nor carve-out, "
			"VRAM offset UNKNOWN\n", (unsigned long long)haikuPhys);
	if (scanKnown)
		printf("  scanout VRAM offset: mc 0x%llx - FB_BASE 0x%llx = 0x%llx, "
			"surface 0x%llx bytes\n", (unsigned long long)mc,
			(unsigned long long)fbStart, (unsigned long long)scanOff,
			(unsigned long long)surfBytes[active]);
	else
		printf("  scanout VRAM offset: UNKNOWN\n");
	if (!scanKnown || !haikuKnown) {
		printf("  FAIL reason: %s VRAM offset unknown\n",
			!scanKnown ? "scanout" : "Haiku frame buffer");
		pass = 0;
	} else if (scanOff != haikuOff) {
		printf("  FAIL reason: VRAM offsets differ (scanout 0x%llx, Haiku 0x%llx)\n",
			(unsigned long long)scanOff, (unsigned long long)haikuOff);
		pass = 0;
	} else if (surfBytes[active] == 0
		|| scanOff + surfBytes[active] > bar0Size) {
		printf("  FAIL reason: surface 0x%llx+0x%llx does not fit in BAR0 "
			"(0x%llx bytes)\n", (unsigned long long)scanOff,
			(unsigned long long)surfBytes[active],
			(unsigned long long)bar0Size);
		pass = 0;
	} else
		printf("  offsets equal (0x%llx); surface ends at 0x%llx, inside BAR0 "
			"(0x%llx bytes)\n", (unsigned long long)scanOff,
			(unsigned long long)(scanOff + surfBytes[active]),
			(unsigned long long)bar0Size);

	/* pixel cross-check (informational): does the HUBP surface hold Haiku's pixels? */
	if (phys && haikuFb) {
		const volatile uint8* s = map_ro(phys, haikuSize, "dcn_survey surf");
		if (s) {
			int pm = same_permille(s, haikuFb, haikuSize);
			/* a uniform region would match by accident; count non-background */
			uint32 bg = *(const volatile uint32*)haikuFb, other = 0;
			for (size_t i = 0; i < haikuSize; i += 4)
				other += *(const volatile uint32*)(haikuFb + i) != bg;
			printf("  pixels: 0x%zx bytes at phys 0x%llx vs Haiku fb: %d.%d%% "
				"dwords equal (%u of %zu differ from the first pixel)\n",
				haikuSize, (unsigned long long)phys, pm / 10, pm % 10, other,
				haikuSize / 4);
		}
	}
	printf("  GATE %s\n", pass ? "PASS" : "FAIL");
	return pass ? 0 : 2;
}
