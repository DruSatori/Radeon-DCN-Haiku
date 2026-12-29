/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * amdgpu_ipdisc: dump of the AMD IP discovery table on Haiku.
 * Uses /dev/misc/poke only for PCI info and physical mappings. By default
 * register access is limited to plain 32-bit MMIO reads. Fails if the
 * binary signature or checksums are bad.
 *
 * usage: amdgpu_ipdisc [-r] [-g n] [-o out.bin] [-p phys_vram_base | -m]
 *        amdgpu_ipdisc [-r] [-o out.bin] -f discovery.bin
 *   -p: physical base of the VRAM carve-out, used only when the discovery
 *       blob lies beyond the CPU-visible FB BAR.
 *   -m: opt-in: read the blob through MM_INDEX/MM_INDEX_HI/MM_DATA like
 *       Linux does (writes MM_INDEX and MM_INDEX_HI only; both are saved
 *       first and restored afterwards, also on error exits).
 *   -r: report: what the radeon_dcn driver lacks for this card. Uses the -m
 *       path by itself when BAR0 does not reach the table; writes no file
 *       unless -o is given.
 *   -g: probe the n-th AMD GPU (default 1; -r lists them).
 *   -f: read a saved table instead of the hardware; works on any system.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#if defined(__HAIKU__)
#include <OS.h>
#include <PCI.h>
#include <drivers/poke.h>
#define HAVE_HW
#elif !defined(HAVE_HW)		/* test_ipdisc.c brings its own fake hardware */
#include <stdint.h>
typedef uint8_t uint8;
typedef uint16_t uint16;
typedef uint32_t uint32;
typedef uint64_t uint64;
#endif
#ifndef MMIO_RD
#define MMIO_RD(p)			(*(p))
#define MMIO_WR(p, v)			(*(p) = (v))
#endif

#define BINARY_SIGNATURE		0x28211407
#define DISCOVERY_TABLE_SIGNATURE	0x53445049
#define GC_TABLE_ID			0x4347
#define DISCOVERY_TMR_OFFSET		(64 << 10)
#define DISCOVERY_TMR_SIZE		(10 << 10)
/* dword register offsets, identical across SOC15 parts (amdgpu_discovery.c) */
#define mmRCC_CONFIG_MEMSIZE		0xde3
#define mmMP0_SMN_C2PMSG_33		0x16061
#define mmDRIVER_SCRATCH_0		0x94
#define mmDRIVER_SCRATCH_1		0x95
#define mmDRIVER_SCRATCH_2		0x96
#define mmIP_DISCOVERY_VERSION		0x16A00
#define mmMM_INDEX			0x0
#define mmMM_DATA			0x1
#define mmMM_INDEX_HI			0x6

static uint8 sBin[DISCOVERY_TMR_OFFSET];
static int sReport;

#ifdef HAVE_HW
static int sPoke = -1;
static pci_info sPci;
static uint32 sMemsize;		/* MiB */
/* -m state: writable BAR5 mapping and the saved index registers */
static volatile uint32* sMmioW = NULL;
static uint32 sSavedIndex, sSavedIndexHi;
static sigset_t sSavedSignals;

static void
mm_restore(void)
{
	if (sMmioW == NULL)
		return;
	MMIO_WR(&sMmioW[mmMM_INDEX], sSavedIndex);
	MMIO_WR(&sMmioW[mmMM_INDEX_HI], sSavedIndexHi);
	printf("restored MM_INDEX=0x%08x MM_INDEX_HI=0x%08x (readback 0x%08x 0x%08x)\n",
		sSavedIndex, sSavedIndexHi, MMIO_RD(&sMmioW[mmMM_INDEX]),
		MMIO_RD(&sMmioW[mmMM_INDEX_HI]));
	sMmioW = NULL;
	sigprocmask(SIG_SETMASK, &sSavedSignals, NULL);
}
#endif

static void __attribute__((noreturn))
die(const char* msg)
{
#ifdef HAVE_HW
	mm_restore();
#endif
	fprintf(stderr, "FATAL: %s\n", msg);
	exit(1);
}

#ifdef HAVE_HW
/* Linux amdgpu_device_mm_access() read path, dword at a time */
static void
mm_read(uint64 pos, uint8* buf, uint32 size)
{
	uint32 hi = ~0u;
	for (uint64 last = pos + size; pos < last; pos += 4, buf += 4) {
		MMIO_WR(&sMmioW[mmMM_INDEX], (uint32)pos | 0x80000000);
		if ((uint32)(pos >> 31) != hi) {
			hi = pos >> 31;
			MMIO_WR(&sMmioW[mmMM_INDEX_HI], hi);
		}
		*(uint32*)buf = MMIO_RD(&sMmioW[mmMM_DATA]);
	}
}

/* Mapping of a physical range; returns pointer to phys. */
static const volatile uint8*
map_prot(phys_addr_t phys, size_t size, const char* name, uint32 protection)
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
	a.flags = B_ANY_ADDRESS;	/* poke maps into the calling team */
	a.protection = protection;
	/* poke returns the area id rather than B_OK on success */
	if (ioctl(sPoke, POKE_MAP_MEMORY, &a, sizeof(a)) < 0 || a.area < 0) {
		fprintf(stderr, "map 0x%llx+0x%zx: %s (area %d)\n",
			(unsigned long long)base, len, strerror(errno), (int)a.area);
		die("POKE_MAP_MEMORY failed");
	}
	return (const volatile uint8*)a.address + (phys - base);
}

static const volatile uint8*
map_ro(phys_addr_t phys, size_t size, const char* name)
{
	return map_prot(phys, size, name, B_READ_AREA);
}

static uint32
rreg(const volatile uint8* mmio, uint32 dw)
{
	return MMIO_RD((const volatile uint32*)(mmio + dw * 4));
}
#endif

static uint16
le16(const uint8* p) { return p[0] | p[1] << 8; }
static uint32
le32(const uint8* p) { return le16(p) | (uint32)le16(p + 2) << 16; }

static uint16
bytesum(const uint8* p, uint32 n)
{
	uint16 s = 0;
	while (n--)
		s += *p++;
	return s;
}

static const char*
hw_name(uint16 id)
{
	switch (id) {
		case 1: return "MP1(SMU)"; case 2: return "MP2"; case 3: return "THM";
		case 4: return "SMUIO"; case 5: return "FUSE"; case 6: return "CLKA";
		case 10: return "PWR"; case 11: return "GC"; case 12: return "VCN/UVD";
		case 13: return "AUDIO_AZ"; case 14: return "ACP"; case 15: return "DCI";
		case 16: return "DCO"; case 17: return "XDMA"; case 18: return "DCEAZ";
		case 19: return "SDPMUX"; case 20: return "NTB"; case 21: return "VPE";
		case 22: return "UMSCH"; case 24: return "IOHC"; case 28: return "L2IMU";
		case 32: return "VCE"; case 34: return "MMHUB"; case 35: return "ATHUB";
		case 36: return "DBGU_NBIO"; case 37: return "DFX"; case 38: return "DBGU0";
		case 39: return "DBGU1"; case 40: return "OSSSYS(IH)"; case 41: return "HDP";
		case 42: return "SDMA0"; case 43: return "SDMA1"; case 44: return "ISP";
		case 45: return "DBGU_IO"; case 46: return "DF"; case 47: return "CLKB";
		case 48: return "FCH"; case 49: return "DFX_DAP"; case 50: return "L1IMU_PCIE";
		case 51: return "L1IMU_NBIF"; case 52: return "L1IMU_IOAGR";
		case 66: return "WAFLC"; case 67: return "FCH_USB_PD"; case 68: return "SDMA2";
		case 69: return "SDMA3"; case 70: return "PCIE"; case 80: return "PCS";
		case 89: return "DDCL"; case 90: return "SST"; case 91: return "LSDMA";
		case 100: return "IOAGR"; case 108: return "NBIF(NBIO)"; case 124: return "IOAPIC";
		case 128: return "SYSTEMHUB"; case 144: return "NTBCCP"; case 150: return "UMC";
		case 168: return "SATA"; case 170: return "USB"; case 176: return "CCXSEC";
		case 200: return "XGMI"; case 216: return "XGBE"; case 255: return "MP0(PSP)";
		case 271: return "DMU(DCN)"; case 272: return "DIO"; case 274: return "DAZ";
		case 294: return "ATU";
		default: return "?";
	}
}

/*
 * The report (-r). Every row below is from Linux commit
 * 65e4fd942f72a9dba0e4e257290c4fa1aa756854, drivers/gpu/drm/amd; what this
 * repo has is as of 2026-12-29.
 */
#define VER(a, b, c)	((uint32)(a) << 16 | (b) << 8 | (c))
#define VER_FMT		"%u.%u.%u"
#define VER_ARG(v)	(v) >> 16, (v) >> 8 & 0xff, (v) & 0xff
#define COUNT(a)	(sizeof(a) / sizeof((a)[0]))

/* the validated IP entries; more than fit cannot come from a real table */
static const uint8* sIps[1024];
static uint32 sNumIps;
static int sAddr64;

/* The blocks whose registers the driver addresses, as on the 780M
 * (tests/fixtures/ipdisc-haiku780.txt). Keep in step with k780M in
 * src/kernel/gpu3d_info.c. */
static const struct {
	const char* name;
	uint16 id;
	uint8 inst, nba;
	uint32 ver, base[6];
} kBlocks[] = {
	{ "DMU (display)", 271, 0, 5, VER(3, 1, 4), { 0x12, 0xc0, 0x34c0, 0x9000, 0x2403c00 } },
	{ "MMHUB", 34, 0, 3, VER(3, 0, 1), { 0x13200, 0x1a000, 0x2408800 } },
	{ "MP0 (PSP)", 255, 0, 6, VER(13, 0, 4), { 0x4000, 0x16000, 0xdc0000, 0xe00000, 0xe40000, 0x243fc00 } },
	{ "MP1 (SMU)", 1, 0, 6, VER(13, 0, 4), { 0x4000, 0x16000, 0xdc0000, 0xe00000, 0xe40000, 0x243fc00 } },
	{ "NBIF (NBIO)", 108, 0, 6, VER(7, 7, 0), { 0, 0x14, 0xd20, 0x10400, 0x241b000, 0x4040000 } },
	{ "CLKA 0", 6, 0, 2, VER(13, 0, 3), { 0x16c00, 0x2401800 } },
	{ "CLKA 5", 6, 5, 2, VER(13, 0, 3), { 0x1b200, 0x242dc00 } },
	{ "SMUIO", 4, 0, 4, VER(13, 0, 7), { 0x16800, 0x16a00, 0x440000, 0x2401000 } },
	{ "GC", 11, 0, 3, VER(11, 0, 1), { 0x1260, 0xa000, 0x2402c00 } },
	{ "SDMA0", 42, 0, 3, VER(6, 0, 1), { 0x1260, 0xa000, 0x2402c00 } },
	{ "OSSSYS (IH)", 40, 0, 2, VER(6, 0, 1), { 0x10a0, 0x240a000 } },
};

/* Firmware: amdgpu_dm_dmub.c dm_init_microcode. DC family: its
 * dm_dmub_sw_init, dc_resource.c and clk_mgr.c. Headers: the include lines of
 * the resource file. In this repo: upstream/linux, tools/MANIFEST.regs.sha256
 * (it has the headers of exactly the resource files that are vendored). */
static const struct {
	uint32 ver;
	const char *resource, *clk, *header, *dmub;
	uint8 haveResource, haveClk;
} kDcn[] = {
	{ VER(1, 0, 0), "dcn10/dcn10", "dcn10/rv1", "1_0", NULL, 1, 0 },
	{ VER(1, 0, 1), "dcn10/dcn10", "dcn10/rv2", "1_0", NULL, 1, 0 },
	{ VER(2, 0, 0), "dcn20/dcn20", "dcn20/dcn20", "2_0_0", NULL, 1, 1 },
	{ VER(2, 0, 2), "dcn20/dcn20", "dcn20/dcn20", "2_0_0", NULL, 1, 1 },
	{ VER(2, 0, 3), "dcn201/dcn201", "dcn201/dcn201", "2_0_1", NULL, 0, 0 },
	{ VER(2, 1, 0), "dcn21/dcn21", "dcn21/rn", "2_1_0", "renoir_dmcub.bin or green_sardine_dmcub.bin", 0, 0 },
	{ VER(3, 0, 0), "dcn30/dcn30", "dcn30/dcn30", "3_0_0", "sienna_cichlid_dmcub.bin (GC 10.3.0) or navy_flounder_dmcub.bin", 1, 0 },
	{ VER(3, 0, 1), "dcn301/dcn301", "dcn301/vg", "3_0_1", "vangogh_dmcub.bin", 0, 0 },
	{ VER(3, 0, 2), "dcn302/dcn302", "dcn30/dcn30", "3_0_2", "dimgrey_cavefish_dmcub.bin", 0, 0 },
	{ VER(3, 0, 3), "dcn303/dcn303", "dcn30/dcn30", "3_0_3", "beige_goby_dmcub.bin", 0, 0 },
	{ VER(3, 1, 2), "dcn31/dcn31", "dcn31/dcn31", "3_1_2", "yellow_carp_dmcub.bin", 1, 1 },
	{ VER(3, 1, 3), "dcn31/dcn31", "dcn31/dcn31", "3_1_2", "yellow_carp_dmcub.bin", 1, 1 },
	{ VER(3, 1, 4), "dcn314/dcn314", "dcn314/dcn314", "3_1_4", "dcn_3_1_4_dmcub.bin", 1, 1 },
	{ VER(3, 1, 5), "dcn315/dcn315", "dcn315/dcn315", "3_1_5", "dcn_3_1_5_dmcub.bin", 0, 0 },
	{ VER(3, 1, 6), "dcn316/dcn316", "dcn316/dcn316", "3_1_6", "dcn_3_1_6_dmcub.bin", 0, 0 },
	{ VER(3, 2, 0), "dcn32/dcn32", "dcn32/dcn32", "3_2_0", "dcn_3_2_0_dmcub.bin", 0, 0 },
	{ VER(3, 2, 1), "dcn321/dcn321", "dcn32/dcn32", "3_2_1", "dcn_3_2_1_dmcub.bin", 0, 0 },
	{ VER(3, 5, 0), "dcn35/dcn35", "dcn35/dcn35", "3_5_0", "dcn_3_5_dmcub.bin", 0, 0 },
	{ VER(3, 5, 1), "dcn351/dcn351", "dcn35/dcn351", "3_5_1", "dcn_3_5_1_dmcub.bin", 0, 0 },
	{ VER(3, 6, 0), "dcn36/dcn36", "dcn35/dcn35", "3_6_0", "dcn_3_6_dmcub.bin", 0, 0 },
	/* the table says 4.1.0, Linux calls it 4.0.1 (amdgpu_discovery_set_display_ip_blocks) */
	{ VER(4, 1, 0), "dcn401/dcn401", "dcn401/dcn401", "4_1_0", "dcn_4_0_1_dmcub.bin", 0, 0 },
	{ VER(4, 2, 0), "dcn42/dcn42", "dcn42/dcn42", "4_2_0", "dcn_4_2_dmcub.bin", 0, 0 },
	{ VER(4, 2, 1), "dcn42b/dcn42b", "dcn42b/dcn42b", "4_2_1", "dcn_4_2_1_dmcub.bin", 0, 0 },
	{ VER(6, 0, 0), "dcn60/dcn60", "dcn60/dcn60", "6_0_0", "dcn_6_0_0_dmcub.bin", 0, 0 },
};

/* Source: amdgpu_discovery_set_psp_ip_blocks. Firmware: the init_microcode
 * and MODULE_FIRMWARE lines of that source, with the names of amdgpu_ucode.c.
 * Parts without a display are left out. */
static const struct {
	uint32 ver;
	const char *source, *prefix, *parts;
} kPsp[] = {
	{ VER(11, 0, 0), "psp_v11_0.c", "navi10", "sos asd ta" },
	{ VER(11, 0, 3), "psp_v12_0.c", "renoir", "asd ta" },
	{ VER(11, 0, 5), "psp_v11_0.c", "navi14", "sos asd ta" },
	{ VER(11, 0, 7), "psp_v11_0.c", "sienna_cichlid", "sos ta" },
	{ VER(11, 0, 8), "psp_v11_0_8.c", NULL, NULL },
	{ VER(11, 0, 9), "psp_v11_0.c", "navi12", "sos asd ta" },
	{ VER(11, 0, 11), "psp_v11_0.c", "navy_flounder", "sos ta" },
	{ VER(11, 0, 12), "psp_v11_0.c", "dimgrey_cavefish", "sos ta" },
	{ VER(11, 0, 13), "psp_v11_0.c", "beige_goby", "sos ta" },
	{ VER(11, 5, 0), "psp_v11_0.c", "vangogh", "toc asd" },
	{ VER(11, 5, 2), "psp_v11_0.c", "vangogh", "toc asd" },
	{ VER(12, 0, 1), "psp_v12_0.c", "green_sardine", "asd ta" },
	{ VER(13, 0, 0), "psp_v13_0.c", "psp_13_0_0", "sos ta" },
	{ VER(13, 0, 1), "psp_v13_0.c", "yellow_carp", "toc ta" },
	{ VER(13, 0, 3), "psp_v13_0.c", "yellow_carp", "toc ta" },
	{ VER(13, 0, 4), "psp_v13_0_4.c", "psp_13_0_4", "toc ta" },
	{ VER(13, 0, 5), "psp_v13_0.c", "psp_13_0_5", "toc ta" },
	{ VER(13, 0, 7), "psp_v13_0.c", "psp_13_0_7", "sos ta" },
	{ VER(13, 0, 8), "psp_v13_0.c", "psp_13_0_8", "toc ta" },
	{ VER(13, 0, 10), "psp_v13_0.c", "psp_13_0_10", "sos ta" },
	{ VER(13, 0, 11), "psp_v13_0.c", "psp_13_0_11", "toc ta" },
	{ VER(14, 0, 0), "psp_v13_0.c", "psp_14_0_0", "toc ta" },
	{ VER(14, 0, 1), "psp_v13_0.c", "psp_14_0_1", "toc ta" },
	{ VER(14, 0, 2), "psp_v14_0.c", "psp_14_0_2", "sos ta" },
	{ VER(14, 0, 3), "psp_v14_0.c", "psp_14_0_3", "sos ta" },
	{ VER(14, 0, 4), "psp_v13_0.c", "psp_14_0_4", "toc ta" },
	{ VER(14, 0, 5), "psp_v14_0.c", "psp_14_0_5", "toc ta" },
	{ VER(15, 0, 0), "psp_v15_0.c", "psp_15_0_0", "toc ta" },
	{ VER(15, 0, 5), "psp_v15_0.c", "psp_15_0_5", "toc ta" },
	{ VER(15, 0, 9), "psp_v15_0.c", "psp_15_0_9", "toc ta" },
};

/* amdgpu_smu.c smu_set_funcs */
static const struct { uint32 ver; const char* source; } kSmu[] = {
	{ VER(11, 0, 0), "smu11/navi10_ppt.c" }, { VER(11, 0, 5), "smu11/navi10_ppt.c" },
	{ VER(11, 0, 9), "smu11/navi10_ppt.c" }, { VER(11, 0, 7), "smu11/sienna_cichlid_ppt.c" },
	{ VER(11, 0, 11), "smu11/sienna_cichlid_ppt.c" }, { VER(11, 0, 12), "smu11/sienna_cichlid_ppt.c" },
	{ VER(11, 0, 13), "smu11/sienna_cichlid_ppt.c" }, { VER(11, 0, 8), "smu11/cyan_skillfish_ppt.c" },
	{ VER(11, 5, 0), "smu11/vangogh_ppt.c" }, { VER(11, 5, 2), "smu11/vangogh_ppt.c" },
	{ VER(12, 0, 0), "smu12/renoir_ppt.c" }, { VER(12, 0, 1), "smu12/renoir_ppt.c" },
	{ VER(13, 0, 1), "smu13/yellow_carp_ppt.c" }, { VER(13, 0, 3), "smu13/yellow_carp_ppt.c" },
	{ VER(13, 0, 8), "smu13/yellow_carp_ppt.c" }, { VER(13, 0, 4), "smu13/smu_v13_0_4_ppt.c" },
	{ VER(13, 0, 11), "smu13/smu_v13_0_4_ppt.c" }, { VER(13, 0, 5), "smu13/smu_v13_0_5_ppt.c" },
	{ VER(13, 0, 0), "smu13/smu_v13_0_0_ppt.c" }, { VER(13, 0, 10), "smu13/smu_v13_0_0_ppt.c" },
	{ VER(13, 0, 7), "smu13/smu_v13_0_7_ppt.c" }, { VER(14, 0, 0), "smu14/smu_v14_0_0_ppt.c" },
	{ VER(14, 0, 1), "smu14/smu_v14_0_0_ppt.c" }, { VER(14, 0, 4), "smu14/smu_v14_0_0_ppt.c" },
	{ VER(14, 0, 5), "smu14/smu_v14_0_0_ppt.c" }, { VER(14, 0, 2), "smu14/smu_v14_0_2_ppt.c" },
	{ VER(14, 0, 3), "smu14/smu_v14_0_2_ppt.c" }, { VER(15, 0, 0), "smu15/smu_v15_0_0_ppt.c" },
	{ VER(15, 0, 5), "smu15/smu_v15_0_0_ppt.c" }, { VER(15, 0, 9), "smu15/smu_v15_0_0_ppt.c" },
};

/* GC versions amdgpu_discovery_set_ip_blocks marks AMD_IS_APU, and the
 * desktop and laptop cards it lists without that mark */
static const uint32 kApu[] = { VER(9, 1, 0), VER(9, 2, 2), VER(9, 3, 0), VER(10, 1, 3),
	VER(10, 1, 4), VER(10, 3, 1), VER(10, 3, 3), VER(10, 3, 6), VER(10, 3, 7), VER(11, 0, 1),
	VER(11, 0, 4), VER(11, 5, 0), VER(11, 5, 1), VER(11, 5, 2), VER(11, 5, 3), VER(11, 5, 4),
	VER(11, 5, 6), VER(11, 7, 0), VER(11, 7, 1) };
static const uint32 kDedicated[] = { VER(10, 1, 10), VER(10, 1, 1), VER(10, 1, 2),
	VER(10, 3, 0), VER(10, 3, 2), VER(10, 3, 4), VER(10, 3, 5), VER(11, 0, 0), VER(11, 0, 2),
	VER(11, 0, 3), VER(12, 0, 0), VER(12, 0, 1) };

static int
in_list(const uint32* list, uint32 n, uint32 ver)
{
	while (n > 0 && list[n - 1] != ver)
		n--;
	return n > 0;
}

/* The last one wins, as in amdgpu_discovery_reg_base_init. */
static const uint8*
find_ip(uint16 id, uint8 inst)
{
	for (uint32 i = sNumIps; i-- > 0;) {
		if (le16(sIps[i]) == id && sIps[i][2] == inst)
			return sIps[i];
	}
	return NULL;
}

/* 0 if the block is missing */
static uint32
ip_ver(uint16 id)
{
	const uint8* ip = find_ip(id, 0);
	return ip != NULL ? VER(ip[4], ip[5], ip[6]) : 0;
}

static void
need_display(uint32 ver)
{
	printf("Display engine, DCN " VER_FMT ":\n", VER_ARG(ver));
	for (uint32 i = 0; i < COUNT(kDcn); i++) {
		if (kDcn[i].ver != ver)
			continue;
		printf("  resources      display/dc/resource/%s_resource.c: %s\n",
			kDcn[i].resource, kDcn[i].haveResource ? "in upstream/linux" : "not in upstream/linux");
		printf("  clock manager  display/dc/clk_mgr/%s_clk_mgr.c: %s\n",
			kDcn[i].clk, kDcn[i].haveClk ? "in upstream/linux" : "not in upstream/linux");
		printf("  registers      include/asic_reg/dcn/dcn_%s_offset.h and _sh_mask.h: %s\n",
			kDcn[i].header, kDcn[i].haveResource ? "in tools/MANIFEST.regs.sha256"
				: "not in tools/MANIFEST.regs.sha256");
		if (kDcn[i].dmub == NULL)
			printf("  DMUB firmware  none in Linux: the driver starts the display through DMUB"
				" and would need another way\n");
		else
			printf("  DMUB firmware  amdgpu/%s: %s\n", kDcn[i].dmub, ver == kBlocks[0].ver
				? "in tools/fetch_firmware.sh" : "not in tools/fetch_firmware.sh");
		if (!kDcn[i].haveResource || !kDcn[i].haveClk)
			printf("  (and the other display/dc files that resource file uses)\n");
		return;
	}
	printf("  unconfirmed: this tool's table (Linux 65e4fd942f72) has no such version\n");
}

static void
need_psp(uint32 ver)
{
	printf("Security processor, PSP " VER_FMT ":\n", VER_ARG(ver));
	for (uint32 i = 0; i < COUNT(kPsp); i++) {
		if (kPsp[i].ver != ver)
			continue;
		printf("  source         amdgpu/%s: %s\n", kPsp[i].source, ver == VER(13, 0, 4)
			? "src/kernel/psp.c follows it"
			: "not in upstream/linux, src/kernel/psp.c follows psp_v13_0_4.c");
		if (kPsp[i].prefix == NULL) {
			printf("  firmware       none named in that source\n");
			return;
		}
		printf("  firmware      ");
		for (const char* p = kPsp[i].parts; *p != '\0'; p += strspn(p, " ")) {
			int n = strcspn(p, " ");
			printf(" amdgpu/%s_%.*s.bin", kPsp[i].prefix, n, p);
			p += n;
		}
		printf(": %s\n", ver == VER(13, 0, 4) ? "in tools/fetch_firmware.sh"
			: "not in tools/fetch_firmware.sh");
		if (!strncmp(kPsp[i].parts, "sos", 3))
			printf("  start-up       Linux may have to start the PSP's own system (the sos file)"
				" first; the driver has no code for that\n");
		return;
	}
	printf("  unconfirmed: this tool's table (Linux 65e4fd942f72) has no such version\n");
}

static void
need_smu(uint32 ver)
{
	const char* source = NULL;
	for (uint32 i = 0; i < COUNT(kSmu); i++) {
		if (kSmu[i].ver == ver)
			source = kSmu[i].source;
	}
	printf("Power management, SMU " VER_FMT ":\n", VER_ARG(ver));
	if (source == NULL)
		printf("  unconfirmed: this tool's table (Linux 65e4fd942f72) has no such version\n");
	else
		printf("  source         pm/swsmu/%s: %s\n", source, ver == VER(13, 0, 4)
			? "not in upstream/linux; the driver needs only the clock manager's messages"
			: "not in upstream/linux");
}

/* APU or dedicated memory, from the GC version alone: that is Linux's rule */
static const char*
memory_kind(uint32 gc)
{
	return in_list(kApu, COUNT(kApu), gc) ? "APU, part of the system memory"
		: in_list(kDedicated, COUNT(kDedicated), gc) ? "dedicated memory on the card" : "unknown";
}

static void
report(const uint8* bin, uint32 size)
{
	printf("\nThe table as hex (to read it again: BUILD.txt)");
	for (uint32 i = 0; i < size; i++)
		printf("%s%02x", i % 32 == 0 ? "\nhex: " : "", bin[i]);

	uint32 gc = ip_ver(11), dcn = ip_ver(271);
	printf("\n\n== Card ==\n");
#ifdef HAVE_HW
	if (sPci.vendor_id != 0) {
		printf("PCI ID %04x:%04x revision %02x, subsystem %04x:%04x, class %02x%02x%02x\n",
			sPci.vendor_id, sPci.device_id, sPci.revision, sPci.u.h0.subsystem_vendor_id,
			sPci.u.h0.subsystem_id, sPci.class_base, sPci.class_sub, sPci.class_api);
		const uint32* s = sPci.u.h0.base_register_sizes;
		printf("BAR sizes: BAR0 (memory) 0x%llx, BAR2 (doorbells) 0x%x, BAR5 (registers) 0x%x\n",
			(unsigned long long)((uint64)s[1] << 32 | s[0]), s[2], s[5]);
		printf("Video memory: %u MiB (RCC_CONFIG_MEMSIZE)\n", sMemsize);
	} else
#endif
		printf("PCI ID, BAR sizes, video memory: unknown, the table was read from a file\n");
	printf("Memory type: %s", memory_kind(gc));
	if (gc != 0)
		printf(" (from Linux's list of GC versions, GC " VER_FMT ")", VER_ARG(gc));

	printf("\n\n== Compared with the 780M, the only chip the driver supports ==\n"
		"%-14s %-9s %-9s result\n", "block", "found", "driver");
	int allSame = 1;
	for (uint32 i = 0; i < COUNT(kBlocks); i++) {
		const uint8* ip = find_ip(kBlocks[i].id, kBlocks[i].inst);
		char found[16] = "-", want[16];
		const char* result = "missing";
		snprintf(want, sizeof(want), VER_FMT, VER_ARG(kBlocks[i].ver));
		if (ip != NULL) {
			snprintf(found, sizeof(found), "%u.%u.%u", ip[4], ip[5], ip[6]);
			int same = ip[3] == kBlocks[i].nba;
			/* 64-bit entries: Linux keeps the low 30 bits */
			for (int k = 0; same && k < ip[3]; k++)
				same = (sAddr64 ? le32(ip + 8 + k * 8) & 0x3fffffff : le32(ip + 8 + k * 4))
					== kBlocks[i].base[k];
			result = VER(ip[4], ip[5], ip[6]) != kBlocks[i].ver ? "different"
				: same ? "same" : "same version, other addresses";
		}
		allSame = allSame && !strcmp(result, "same");
		printf("%-14s %-9s %-9s %s\n", kBlocks[i].name, found, want, result);
	}

	printf("\n== What support would need ==\n"
		"Files are in Linux's drivers/gpu/drm/amd at commit 65e4fd942f72; \"in\" and \"not in\""
		" are this repository on 2026-12-29.\n");
	if (allSame)
		printf("Nothing new: the parts below are what the driver uses today.\n");
	if (dcn != 0)
		need_display(dcn);
	else
		printf("Display engine: the table has no DCN block\n");
	if (ip_ver(255) != 0)
		need_psp(ip_ver(255));
	if (ip_ver(1) != 0)
		need_smu(ip_ver(1));
	if (in_list(kDedicated, COUNT(kDedicated), gc))
		printf("Dedicated memory:\n"
			"  source         amdgpu/gmc_v%u_0.c: not in upstream/linux; the driver knows only"
			" an APU's reserved memory\n"
			"  video BIOS     amdgpu/amdgpu_bios.c: not in upstream/linux; the driver reads the"
			" VBIOS from ACPI only, a card has it in its own ROM\n", gc >> 16);
	else if (!in_list(kApu, COUNT(kApu), gc))
		printf("Memory: unconfirmed, whether this is an APU is not known\n");
	if (gc != VER(11, 0, 1) && gc >> 16 >= 10 && gc >> 16 <= 12)
		printf("3D (off by default in the driver), GC " VER_FMT ":\n"
			"  source         amdgpu/gfx_v%u_0.c: not in upstream/linux\n", VER_ARG(gc), gc >> 16);
	if (!allSame)
		printf("Register offsets: check every block above that is not \"same\" in src/kernel and"
			" backend/dc\n");

	printf("\nVERDICT: %s\n", allSame ? "same hardware as the 780M"
		: dcn == VER(3, 1, 4) ? "same display engine, other firmware or addresses"
		: dcn >> 8 == VER(3, 1, 0) >> 8 ? "close relative (DCN 3.1.x)" : "needs a new port");
}

#ifdef HAVE_HW
/* Chips whose versions Linux hard-codes by PCI ID (amdgpu_drv.c,
 * amdgpu_discovery_set_ip_blocks): it never reads a table from their memory,
 * so neither does -r. Ends the program if dev is one of them. */
static void
report_old_chip(uint16 dev)
{
	static const uint16 kVega[] = { 0x6860, 0x6861, 0x6862, 0x6863, 0x6864, 0x6867, 0x6868,
		0x6869, 0x686a, 0x686b, 0x686c, 0x686d, 0x686e, 0x686f, 0x687f, 0x69a0, 0x69a1, 0x69a2,
		0x69a3, 0x69af, 0x66a0, 0x66a1, 0x66a2, 0x66a3, 0x66a4, 0x66a7, 0x66af };
	int vega = 0;
	for (uint32 i = 0; i < COUNT(kVega); i++)
		vega |= kVega[i] == dev;
	if (!vega && dev != 0x15dd && dev != 0x15d8)
		return;
	printf("\nThis chip has no IP discovery table in its memory. Linux knows it by its PCI ID.\n");
	if (vega) {
		printf("It is a Vega card with the older display engine DCE 12, not DCN.\n");
	} else {
		printf("It is a Raven, Picasso or Raven2 APU: DCN 1.0.0, or 1.0.1 if it is a Raven2"
			" (the PCI ID does not tell which).\n\n== What support would need ==\n");
		need_display(VER(1, 0, 0));
		need_display(VER(1, 0, 1));
	}
	printf("\nVERDICT: needs a new port\n");
	exit(0);
}

static void
no_table(const char* why)
{
	if (sReport) {
		mm_restore();
		printf("\nNo IP discovery table could be read from this card, so its parts are not"
			" known.\nVega and older chips have none; a card that is switched off cannot"
			" be read either.\n\nVERDICT: unknown, no IP discovery table\n");
	}
	die(why);
}

/* The -m read of the binary at VRAM offset off into sBin; 0 if there is none.
 * Signals wait so that Ctrl-C cannot leave MM_INDEX changed. */
static int
mm_fetch(phys_addr_t mmioBase, uint64 off, uint32 limit)
{
	sigset_t all;
	volatile uint32* w = (volatile uint32*)map_prot(mmioBase, B_PAGE_SIZE,
		"ipdisc mmio rw", B_READ_AREA | B_WRITE_AREA);
	sigfillset(&all);
	sigprocmask(SIG_BLOCK, &all, &sSavedSignals);
	sSavedIndex = MMIO_RD(&w[mmMM_INDEX]);
	sSavedIndexHi = MMIO_RD(&w[mmMM_INDEX_HI]);
	sMmioW = w;
	printf("saved MM_INDEX=0x%08x MM_INDEX_HI=0x%08x; reading VRAM+0x%llx"
		" via MM_DATA\n", sSavedIndex, sSavedIndexHi,
		(unsigned long long)off);
	/* header first; stop before reading more if it isn't a discovery blob */
	mm_read(off, sBin, 12);
	if (le32(sBin) != BINARY_SIGNATURE) {
		fprintf(stderr, "signature 0x%08x\n", le32(sBin));
		mm_restore();
		return 0;
	}
	uint32 n = le16(sBin + 10);
	if (n < 12 || n > limit)
		die("binary size field out of range");
	mm_read(off + 12, sBin + 12, (n - 12 + 3) & ~3u);
	mm_restore();
	return 1;
}

static void
read_hw(int gpu, phys_addr_t vramPhys, int useMm)
{
	sPoke = open(POKE_DEVICE_FULLNAME, O_RDONLY);
	if (sPoke < 0)
		die("cannot open " POKE_DEVICE_FULLNAME);

	/* find the AMD display controllers */
	pci_info pi;
	int found = 0;
	for (uint8 idx = 0; idx < 255; idx++) {
		pci_info_args a = { POKE_SIGNATURE, idx, &pi, B_ERROR };
		if (ioctl(sPoke, POKE_GET_NTH_PCI_INFO, &a, sizeof(a)) != 0
			|| a.status != B_OK)
			break;
		if (pi.vendor_id != 0x1002 || pi.class_base != 0x03)
			continue;
		if (++found == gpu)
			sPci = pi;
		if (sReport)
			printf("AMD GPU %d: %04x:%04x at %d:%d:%d%s\n", found, pi.vendor_id,
				pi.device_id, pi.bus, pi.device, pi.function,
				found == gpu ? " (probed)" : "");
	}
	if (!found)
		die("no AMD display controller found");
	if (gpu > found)
		die("-g: there are fewer AMD GPUs than that");
	pi = sPci;
	printf("GPU %04x:%04x rev %02x at %d:%d:%d\n", pi.vendor_id, pi.device_id,
		pi.revision, pi.bus, pi.device, pi.function);

	/* BAR0 = FB aperture (64-bit), BAR5 = register MMIO (32-bit) */
	phys_addr_t fbBase = ((phys_addr_t)pi.u.h0.base_registers[1] << 32)
		| (pi.u.h0.base_registers[0] & ~0xfu);
	uint64 fbSize = ((uint64)pi.u.h0.base_register_sizes[1] << 32)
		| pi.u.h0.base_register_sizes[0];
	phys_addr_t mmioBase = pi.u.h0.base_registers[5] & ~0xfu;
	uint32 mmioSize = pi.u.h0.base_register_sizes[5];
	printf("BAR0 FB   0x%llx size 0x%llx\nBAR5 MMIO 0x%llx size 0x%x\n",
		(unsigned long long)fbBase, (unsigned long long)fbSize,
		(unsigned long long)mmioBase, mmioSize);
	if (sReport)
		report_old_chip(pi.device_id);
	if (!mmioBase || mmioSize < (mmMP0_SMN_C2PMSG_33 + 1) * 4)
		no_table("unexpected BAR5 (no register window, or one smaller than on the"
			" chips Linux reads the table from)");

	const volatile uint8* mmio = map_ro(mmioBase, mmioSize, "ipdisc mmio");
	uint32 memsize = rreg(mmio, mmRCC_CONFIG_MEMSIZE);
	uint32 c2p33 = rreg(mmio, mmMP0_SMN_C2PMSG_33);
	uint32 scratch2 = rreg(mmio, mmDRIVER_SCRATCH_2);
	printf("IP_DISCOVERY_VERSION=0x%08x\n", rreg(mmio, mmIP_DISCOVERY_VERSION));
	printf("RCC_CONFIG_MEMSIZE=0x%08x (%u MiB) MP0_C2PMSG_33=0x%08x "
		"DRIVER_SCRATCH_2=0x%08x\n", memsize, memsize, c2p33, scratch2);
	sMemsize = memsize;
	if (memsize == 0 || memsize == 0xffffffff)
		no_table("VRAM size unusable (0 => TMR in sysmem/ACPI path, not handled)");
	if (!(c2p33 & 0x80000000))
		fprintf(stderr, "warning: IFWI init bit not set in C2PMSG_33\n");

	uint64 off = ((uint64)memsize << 20) - DISCOVERY_TMR_OFFSET;
	uint8* bin = sBin;
	const volatile uint8* src = NULL;
	if (!useMm && fbBase != 0 && off + DISCOVERY_TMR_OFFSET <= fbSize) {
		printf("reading discovery at VRAM+0x%llx via BAR0\n",
			(unsigned long long)off);
		src = map_ro(fbBase + off, DISCOVERY_TMR_OFFSET, "ipdisc fb");
	} else if (!useMm && vramPhys) {
		/* sanity: -p base must alias BAR0 (BAR0 shows the start of VRAM) */
		const volatile uint32* a = (const volatile uint32*)map_ro(fbBase,
			B_PAGE_SIZE, "ipdisc fb0");
		const volatile uint32* b = (const volatile uint32*)map_ro(vramPhys,
			B_PAGE_SIZE, "ipdisc sys0");
		int same = 0;
		for (int i = 0; i < B_PAGE_SIZE / 4; i++)
			same += a[i] == b[i];
		printf("BAR0 vs -p base: %d/%d dwords equal (first 0x%08x/0x%08x)\n",
			same, B_PAGE_SIZE / 4, a[0], b[0]);
		if (same < B_PAGE_SIZE / 4 * 9 / 10)
			die("-p base does not alias BAR0");
		printf("reading discovery at phys 0x%llx (-p base + 0x%llx)\n",
			(unsigned long long)(vramPhys + off), (unsigned long long)off);
		src = map_ro(vramPhys + off, DISCOVERY_TMR_OFFSET, "ipdisc sysmem");
	} else if (!useMm && !sReport) {
		die("discovery offset is beyond the FB BAR; pass -p <carve-out phys base>");
	}

	for (uint32 i = 0; src != NULL && i < sizeof(sBin); i += 4)
		*(uint32*)(bin + i) = *(const volatile uint32*)(src + i);

	/* as Linux: the default place, then the one the firmware left in DRIVER_SCRATCH */
	if ((useMm || (sReport && le32(bin) != BINARY_SIGNATURE))
		&& !mm_fetch(mmioBase, off, DISCOVERY_TMR_SIZE)) {
		if (scratch2 == 0)
			no_table("bad binary signature via MM_DATA");
		off = (uint64)rreg(mmio, mmDRIVER_SCRATCH_1) << 32
			| rreg(mmio, mmDRIVER_SCRATCH_0);
		uint32 limit = scratch2 < sizeof(sBin) ? scratch2 : sizeof(sBin);
		uint64 vram = (uint64)memsize << 20;
		if ((off & 3) != 0 || limit < 12 || off > vram || limit > vram - off)
			no_table("bad binary signature, and DRIVER_SCRATCH points outside VRAM");
		if (!mm_fetch(mmioBase, off, limit))
			no_table("bad binary signature at the DRIVER_SCRATCH location");
	}
}
#endif

int
main(int argc, char** argv)
{
	const char* out = NULL;
	const char* file = NULL;
	uint64 vramPhys = 0;
	int useMm = 0, gpu = 1;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-o") && i + 1 < argc)
			out = argv[++i];
		else if (!strcmp(argv[i], "-p") && i + 1 < argc)
			vramPhys = strtoull(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "-m"))
			useMm = 1;
		else if (!strcmp(argv[i], "-r"))
			sReport = 1;
		else if (!strcmp(argv[i], "-f") && i + 1 < argc)
			file = argv[++i];
		else if (!strcmp(argv[i], "-g") && i + 1 < argc && atoi(argv[i + 1]) > 0)
			gpu = atoi(argv[++i]);
		else
			die("usage: amdgpu_ipdisc [-r] [-g n] [-o out.bin]"
				" [-p phys_vram_base | -m | -f discovery.bin]");
	}
	if (out == NULL && !sReport && file == NULL)
		out = "discovery.bin";
	if (sReport)
		setvbuf(stdout, NULL, _IOLBF, 0);	/* keeps errors in place in "> file 2>&1" */

	uint8* bin = sBin;
	size_t have = sizeof(sBin);
	if (file != NULL) {
		FILE* in = fopen(file, "rb");
		if (in == NULL || (have = fread(bin, 1, sizeof(sBin), in)) < 12)
			die("cannot read the -f file");
		fclose(in);
	} else {
#ifdef HAVE_HW
		read_hw(gpu, vramPhys, useMm);
#else
		(void)vramPhys, (void)useMm, (void)gpu;
		die("no hardware access on this system, use -f");
#endif
	}

	/* binary_header: sig u32, ver_major u16, ver_minor u16, csum u16, size u16 */
	if (le32(bin) != BINARY_SIGNATURE) {
		fprintf(stderr, "signature 0x%08x\n", le32(bin));
		if (le32(bin) == 0xffffffff)
			fprintf(stderr, "all-ones: region is CPU-firewalled (PSP TMR); Linux"
				" reads it through MM_INDEX/MM_DATA, which needs register writes\n");
		die("bad binary signature");
	}
	uint16 verMajor = le16(bin + 4), verMinor = le16(bin + 6);
	uint16 csum = le16(bin + 8), binSize = le16(bin + 10);
	if (binSize < 12 || binSize > have)
		die("bad binary size");
	uint16 calc = bytesum(bin + 10, binSize - 10);
	printf("binary header v%u.%u size %u checksum 0x%04x calc 0x%04x\n",
		verMajor, verMinor, binSize, csum, calc);
	if (calc != csum)
		die("binary checksum mismatch");

	if (out != NULL) {
		FILE* f = fopen(out, "wb");
		if (!f || fwrite(bin, 1, binSize, f) != binSize || fclose(f) != 0)
			die("cannot write output file");
		printf("saved %u bytes to %s\n", binSize, out);
	}

	/* table_list starts at 12 (v0/v1) or 16 (v2, after num_tables+pad) */
	const uint8* tl;
	if (verMajor == 2)
		tl = bin + 16;
	else if (verMajor <= 1)
		tl = bin + 12;
	else
		die("unknown binary header version");

	/* IP_DISCOVERY table */
	uint16 ipOff = le16(tl), ipCsum = le16(tl + 2);
	const uint8* ih = bin + ipOff;
	if (tl + 16 > bin + binSize || ipOff + 80 > binSize)
		die("IP discovery table lies outside the binary");
	if (le32(ih) != DISCOVERY_TABLE_SIGNATURE)
		die("bad IP discovery table signature");
	uint16 ihVer = le16(ih + 4), ihSize = le16(ih + 6);
	if (ipOff + ihSize > binSize || bytesum(ih, ihSize) != ipCsum)
		die("IP discovery table checksum mismatch");
	uint16 numDies = le16(ih + 12);
	int addr64 = sAddr64 = ihVer == 4 && (ih[14 + 16 * 4] & 1);
	printf("IP discovery table v%u size %u dies %u (checksum ok)\n\n",
		ihVer, ihSize, numDies);
	printf("%-12s %5s %4s  %-9s %3s %3s  base addresses\n", "IP", "hw_id",
		"inst", "version", "sub", "var");
	for (int d = 0; d < numDies && d < 16; d++) {
		uint16 dieOff = le16(ih + 14 + d * 4 + 2);
		const uint8* dh = bin + dieOff;
		if (dieOff + 4 > binSize)
			die("die header lies outside the binary");
		uint16 numIps = le16(dh + 2);
		const uint8* ip = dh + 4;
		printf("-- die %u: %u IPs\n", le16(dh), numIps);
		for (int j = 0; j < numIps; j++) {
			if (ip + 8 > bin + binSize)
				die("IP list runs past binary");
			uint16 hw = le16(ip);
			uint8 nba = ip[3];
			if (ip + 8 + nba * (addr64 ? 8 : 4) > bin + binSize)
				die("IP list runs past binary");
			if (sNumIps < sizeof(sIps) / sizeof(sIps[0]))
				sIps[sNumIps++] = ip;
			printf("%-12s %5u %4u  %3u.%u.%-3u %3u %3u ", hw_name(hw), hw,
				ip[2], ip[4], ip[5], ip[6], ip[7] & 0xf, ip[7] >> 4);
			for (int k = 0; k < nba; k++) {
				if (addr64)
					printf(" 0x%llx", (unsigned long long)
						((uint64)le32(ip + 8 + k * 8 + 4) << 32
							| le32(ip + 8 + k * 8)));
				else
					printf(" 0x%x", le32(ip + 8 + k * 4));
			}
			printf("\n");
			ip += 8 + nba * (addr64 ? 8 : 4);
		}
	}

	/* GC table */
	uint16 gcOff = verMajor == 2 && le16(bin + 12) < 2 ? 0 : le16(tl + 8), gcCsum = le16(tl + 10);
	if (gcOff) {
		const uint8* g = bin + gcOff;
		if (gcOff + 12 > binSize)
			die("GC table lies outside the binary");
		if (le32(g) != GC_TABLE_ID)
			die("bad GC table id");
		uint16 gSize = le16(g + 8);
		if (gcOff + gSize > binSize || bytesum(g, gSize) != gcCsum)
			die("GC table checksum mismatch");
		static const char* names[] = { "num_se", "num_wgp0_per_sa",
			"num_wgp1_per_sa", "num_rb_per_se", "num_gl2c", "num_gprs",
			"num_max_gs_thds", "gs_table_depth", "gsprim_buff_depth",
			"parameter_cache_depth", "double_offchip_lds_buffer", "wave_size",
			"max_waves_per_simd", "max_scratch_slots_per_cu", "lds_size",
			"num_sc_per_se", "num_sa_per_se", "num_packer_per_sc", "num_gl2a",
			"num_tcp_per_sa", "num_sdp_interface", "num_tcps",
			"num_tcp_per_wpg", "tcp_l1_size", "num_sqc_per_wgp",
			"l1_instruction_cache_size_per_sqc", "l1_data_cache_size_per_sqc",
			"gl1c_per_sa", "gl1c_size_per_instance", "gl2c_per_gpu" };
		printf("\nGC info table v%u.%u size %u (checksum ok)\n", le16(g + 4),
			le16(g + 6), gSize);
		/* v1.x fields are u32s after a 12-byte header, in this order */
		for (unsigned k = 0; le16(g + 4) == 1
				&& k < sizeof(names) / sizeof(names[0])
				&& 12 + k * 4 + 4 <= gSize; k++)
			printf("  %-34s %u\n", names[k], le32(g + 12 + k * 4));
	}
	if (sReport)
		report(bin, binSize);
	return 0;
}
