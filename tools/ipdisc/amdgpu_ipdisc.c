/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * amdgpu_ipdisc: dump of the AMD IP discovery table on Haiku.
 * Uses /dev/misc/poke only for PCI info and physical mappings. By default
 * register access is limited to plain 32-bit MMIO reads. Fails if the
 * binary signature or checksums are bad.
 *
 * usage: amdgpu_ipdisc [-o out.bin] [-p phys_vram_base | -m]
 *   -p: physical base of the VRAM carve-out, used only when the discovery
 *       blob lies beyond the CPU-visible FB BAR.
 *   -m: opt-in: read the blob through MM_INDEX/MM_INDEX_HI/MM_DATA like
 *       Linux does (writes MM_INDEX and MM_INDEX_HI only; both are saved
 *       first and restored afterwards, also on error exits).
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

#define BINARY_SIGNATURE		0x28211407
#define DISCOVERY_TABLE_SIGNATURE	0x53445049
#define GC_TABLE_ID			0x4347
#define DISCOVERY_TMR_OFFSET		(64 << 10)
#define DISCOVERY_TMR_SIZE		(10 << 10)
/* dword register offsets, identical across SOC15 parts (amdgpu_discovery.c) */
#define mmRCC_CONFIG_MEMSIZE		0xde3
#define mmMP0_SMN_C2PMSG_33		0x16061
#define mmDRIVER_SCRATCH_2		0x96
#define mmIP_DISCOVERY_VERSION		0x16A00
#define mmMM_INDEX			0x0
#define mmMM_DATA			0x1
#define mmMM_INDEX_HI			0x6

static int sPoke = -1;
/* -m state: writable BAR5 mapping and the saved index registers */
static volatile uint32* sMmioW = NULL;
static uint32 sSavedIndex, sSavedIndexHi;

static void
mm_restore(void)
{
	if (sMmioW == NULL)
		return;
	sMmioW[mmMM_INDEX] = sSavedIndex;
	sMmioW[mmMM_INDEX_HI] = sSavedIndexHi;
	printf("restored MM_INDEX=0x%08x MM_INDEX_HI=0x%08x (readback 0x%08x 0x%08x)\n",
		sSavedIndex, sSavedIndexHi, sMmioW[mmMM_INDEX], sMmioW[mmMM_INDEX_HI]);
	sMmioW = NULL;
}

static void
die(const char* msg)
{
	mm_restore();
	fprintf(stderr, "FATAL: %s\n", msg);
	exit(1);
}

/* Linux amdgpu_device_mm_access() read path, dword at a time */
static void
mm_read(uint64 pos, uint8* buf, uint32 size)
{
	uint32 hi = ~0u;
	for (uint64 last = pos + size; pos < last; pos += 4, buf += 4) {
		sMmioW[mmMM_INDEX] = (uint32)pos | 0x80000000;
		if ((uint32)(pos >> 31) != hi) {
			hi = pos >> 31;
			sMmioW[mmMM_INDEX_HI] = hi;
		}
		*(uint32*)buf = sMmioW[mmMM_DATA];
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
	return *(const volatile uint32*)(mmio + dw * 4);
}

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

int
main(int argc, char** argv)
{
	const char* out = "discovery.bin";
	phys_addr_t vramPhys = 0;
	int useMm = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-o") && i + 1 < argc)
			out = argv[++i];
		else if (!strcmp(argv[i], "-p") && i + 1 < argc)
			vramPhys = strtoull(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "-m"))
			useMm = 1;
		else
			die("usage: amdgpu_ipdisc [-o out.bin] [-p phys_vram_base | -m]");
	}

	sPoke = open(POKE_DEVICE_FULLNAME, O_RDONLY);
	if (sPoke < 0)
		die("cannot open " POKE_DEVICE_FULLNAME);

	/* find the AMD display controller */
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
	if (!mmioBase || mmioSize < (mmMP0_SMN_C2PMSG_33 + 1) * 4)
		die("unexpected BAR5");

	const volatile uint8* mmio = map_ro(mmioBase, mmioSize, "ipdisc mmio");
	uint32 memsize = rreg(mmio, mmRCC_CONFIG_MEMSIZE);
	uint32 c2p33 = rreg(mmio, mmMP0_SMN_C2PMSG_33);
	uint32 scratch2 = rreg(mmio, mmDRIVER_SCRATCH_2);
	printf("IP_DISCOVERY_VERSION=0x%08x\n", rreg(mmio, mmIP_DISCOVERY_VERSION));
	printf("RCC_CONFIG_MEMSIZE=0x%08x (%u MiB) MP0_C2PMSG_33=0x%08x "
		"DRIVER_SCRATCH_2=0x%08x\n", memsize, memsize, c2p33, scratch2);
	if (memsize == 0 || memsize == 0xffffffff)
		die("VRAM size unusable (0 => TMR in sysmem/ACPI path, not handled)");
	if (!(c2p33 & 0x80000000))
		fprintf(stderr, "warning: IFWI init bit not set in C2PMSG_33\n");

	uint64 off = ((uint64)memsize << 20) - DISCOVERY_TMR_OFFSET;
	static uint8 bin[DISCOVERY_TMR_OFFSET];
	const volatile uint8* src = NULL;
	if (useMm) {
		sMmioW = (volatile uint32*)map_prot(mmioBase, B_PAGE_SIZE,
			"ipdisc mmio rw", B_READ_AREA | B_WRITE_AREA);
		sSavedIndex = sMmioW[mmMM_INDEX];
		sSavedIndexHi = sMmioW[mmMM_INDEX_HI];
		printf("saved MM_INDEX=0x%08x MM_INDEX_HI=0x%08x; reading VRAM+0x%llx"
			" via MM_DATA\n", sSavedIndex, sSavedIndexHi,
			(unsigned long long)off);
		/* header first; stop before reading more if it isn't a discovery blob */
		mm_read(off, bin, 12);
		if (le32(bin) != BINARY_SIGNATURE) {
			fprintf(stderr, "signature 0x%08x\n", le32(bin));
			die("bad binary signature via MM_DATA");
		}
		uint32 n = le16(bin + 10);
		if (n < 12 || n > DISCOVERY_TMR_SIZE)
			die("binary size field out of range (max 10 KiB)");
		mm_read(off + 12, bin + 12, (n - 12 + 3) & ~3u);
		mm_restore();
	} else if (off + DISCOVERY_TMR_OFFSET <= fbSize) {
		printf("reading discovery at VRAM+0x%llx via BAR0\n",
			(unsigned long long)off);
		src = map_ro(fbBase + off, DISCOVERY_TMR_OFFSET, "ipdisc fb");
	} else if (vramPhys) {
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
	} else {
		die("discovery offset is beyond the FB BAR; pass -p <carve-out phys base>");
	}

	for (uint32 i = 0; src != NULL && i < sizeof(bin); i += 4)
		*(uint32*)(bin + i) = *(const volatile uint32*)(src + i);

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
	if (binSize < 12)
		die("bad binary size");
	uint16 calc = bytesum(bin + 10, binSize - 10);
	printf("binary header v%u.%u size %u checksum 0x%04x calc 0x%04x\n",
		verMajor, verMinor, binSize, csum, calc);
	if (calc != csum)
		die("binary checksum mismatch");

	FILE* f = fopen(out, "wb");
	if (!f || fwrite(bin, 1, binSize, f) != binSize || fclose(f) != 0)
		die("cannot write output file");
	printf("saved %u bytes to %s\n", binSize, out);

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
	if (le32(ih) != DISCOVERY_TABLE_SIGNATURE)
		die("bad IP discovery table signature");
	uint16 ihVer = le16(ih + 4), ihSize = le16(ih + 6);
	if (ipOff + ihSize > binSize || bytesum(ih, ihSize) != ipCsum)
		die("IP discovery table checksum mismatch");
	uint16 numDies = le16(ih + 12);
	int addr64 = ihVer == 4 && (ih[14 + 16 * 4] & 1);
	printf("IP discovery table v%u size %u dies %u (checksum ok)\n\n",
		ihVer, ihSize, numDies);
	printf("%-12s %5s %4s  %-9s %3s %3s  base addresses\n", "IP", "hw_id",
		"inst", "version", "sub", "var");
	for (int d = 0; d < numDies && d < 16; d++) {
		uint16 dieOff = le16(ih + 14 + d * 4 + 2);
		const uint8* dh = bin + dieOff;
		uint16 numIps = le16(dh + 2);
		const uint8* ip = dh + 4;
		printf("-- die %u: %u IPs\n", le16(dh), numIps);
		for (int j = 0; j < numIps; j++) {
			if (ip + 8 > bin + binSize)
				die("IP list runs past binary");
			uint16 hw = le16(ip);
			uint8 nba = ip[3];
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
	uint16 gcOff = le16(tl + 8), gcCsum = le16(tl + 10);
	if (gcOff) {
		const uint8* g = bin + gcOff;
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
	return 0;
}
