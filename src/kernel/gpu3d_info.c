/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 * Copyright Advanced Micro Devices, Inc. (the answers and table parsers follow Linux's amdgpu_kms.c, amdgpu_discovery.c and amdgpu_atomfirmware.c)
 *
 * GPU3D_AMDGPU_INFO answers (gpu3d_info.h). Linux citations: 65e4fd94, drivers/gpu/drm/amd/amdgpu/ unless
 * noted; discovery layouts from amd/include/discovery.h, VBIOS layouts from amd/include/atomfirmware.h.
 */
#include "gpu3d_info.h"

#include <string.h>

#include "gpu3d_submit.h"
#include "gpu3d_vm.h"
#include "../../upstream/linux/include/uapi/drm/amdgpu_drm.h"

#define IP(maj, min, rev)	((uint32)(maj) << 16 | (min) << 8 | (rev))

static uint32
le16(const uint8* p)
{
	return p[0] | p[1] << 8;
}

static uint32
le32(const uint8* p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32)p[3] << 24;
}

static uint32
bytesum(const uint8* p, uint32 n)	/* amdgpu_discovery_calculate_checksum (amdgpu_discovery.c:481-490) */
{
	uint32 s = 0;
	while (n-- > 0)
		s += *p++;
	return s & 0xffff;
}

static uint32
mask(uint32 bits)	/* amdgpu_gfx_create_bitmask */
{
	return bits >= 32 ? ~0u : (1u << bits) - 1;
}

uint32
g3i_disc_size(const uint8* b, uint32 len)
{
	if (len < 12 || le32(b) != 0x28211407)	/* BINARY_SIGNATURE */
		return 0;
	uint32 n = le16(b + 10);
	return n >= 12 + 6 * 8 && n <= G3I_DISC_MAX ? n : 0;
}

/* the header, checksum, IP table and single-die checks of g3i_disc_parse (below): the offset of the first
 * of *ips entries in the binary of *size bytes; 0: refused, with *why */
static uint32
disc_ip_list(const uint8* b, uint32 len, uint32* size, uint32* ips, const char** why)
{
	uint32 n = g3i_disc_size(b, len);
	if (n == 0 || n > len) {
		*why = "not an IP discovery binary";
		return 0;
	}
	if (le16(b + 4) != 1 || bytesum(b + 10, n - 10) != le16(b + 8)) {
		*why = "binary header not v1, or its checksum does not match";
		return 0;
	}
	uint32 ip = le16(b + 12), ipSize = ip + 18 <= n ? le16(b + ip + 6) : 0;
	if (ip + 18 > n || le32(b + ip) != 0x53445049 || le16(b + ip + 4) == 0 || le16(b + ip + 4) > 3
		|| ipSize < 18 || ip + ipSize > n || bytesum(b + ip, ipSize) != le16(b + 14)) {
		*why = "IP discovery table: signature, version (1-3), size or checksum";
		return 0;
	}
	uint32 die = le16(b + ip + 16);	/* die_info[0].die_offset, from the binary's start */
	if (le16(b + ip + 12) != 1 || die + 4 > n) {
		*why = "IP discovery table: not exactly one die";
		return 0;
	}
	*size = n;
	*ips = le16(b + die + 2);
	return die + 4;
}

/* the size of the IP entry at p; 0, with *why: it does not fit in the binary */
static uint32
disc_entry(const uint8* b, uint32 n, uint32 p, const char** why)
{
	if (p + 8 <= n && p + 8 + 4 * b[p + 3] <= n)
		return 8 + 4 * b[p + 3];
	*why = "IP discovery table: an entry outside the binary";
	return 0;
}

/*
 * amdgpu_discovery_init (amdgpu_discovery.c:748-800): binary_header v1 (signature, version, checksum of
 * bytes [10, binary_size), table_list[6] of { offset, checksum, size, pad } at 12: IP_DISCOVERY, GC,
 * HARVEST_INFO, VCN_INFO, MALL_INFO, NPS_INFO); the IP table (ip_discovery_header v1-v3, its checksum over
 * its size) of one die, whose entries are { hw_id u16, instance u8, num_base u8, major, minor, revision,
 * variant u8, base_address[num_base] u32 }; the GC table (gpu_info_header { table_id 'GC', version
 * major/minor u16, size u32 }, its checksum over size), read as amdgpu_discovery_get_gfx_info's v1 branch
 * (amdgpu_discovery.c:2144-2176). hw_id: GC 11, SDMA0 42, SMUIO 4 (soc15_hw_ip.h).
 */
bool
g3i_disc_parse(const uint8* b, uint32 len, struct g3i_hw* hw, const char** why)
{
	uint32 n, ips, p = disc_ip_list(b, len, &n, &ips, why);
	hw->disc = false;
	if (p == 0)
		return false;
	const uint8* t = b + 12;
	uint32 gc = le16(t + 8), mall = le16(t + 32);
	hw->gc_ip = hw->sdma_ip = hw->gc_base0 = hw->smuio_base1 = 0;
	for (uint32 i = 0; i < ips; i++) {
		uint32 size = disc_entry(b, n, p, why);
		if (size == 0)
			return false;
		uint32 nb = b[p + 3], id = le16(b + p), v = IP(b[p + 4], b[p + 5], b[p + 6]);
		if (b[p + 2] == 0 && id == 11 && nb >= 1) {
			hw->gc_ip = v;
			hw->gc_base0 = le32(b + p + 8);
		} else if (b[p + 2] == 0 && id == 42)
			hw->sdma_ip = v;
		else if (b[p + 2] == 0 && id == 4 && nb >= 2)
			hw->smuio_base1 = le32(b + p + 12);
		p += size;
	}
	if (hw->gc_ip != IP(11, 0, 1) || hw->sdma_ip == 0 || hw->gc_base0 == 0 || hw->smuio_base1 == 0) {
		*why = "IP list: no GC 11.0.1, SDMA0 or SMUIO instance 0";
		return false;
	}
	uint32 gcSize = gc + 12 <= n ? le32(b + gc + 8) : 0;
	if (gc + 12 > n || le32(b + gc) != 0x4347 || le16(b + gc + 4) != 1 || le16(b + gc + 6) < 2
		|| gcSize < 132 || gcSize > n - gc || bytesum(b + gc, gcSize) != le16(t + 10)) {
		*why = "GC table: id, version (1.2 or later 1.x), size or checksum";
		return false;
	}
	if (mall != 0) {	/* amdgpu_discovery_get_mall_info (:2254) would set mall_size: not read here */
		*why = "MALL_INFO table present (not read)";
		return false;
	}
	const uint8* g = b + gc + 12;
	uint32* const f[] = { &hw->num_se, &hw->wgp0_per_sa, &hw->wgp1_per_sa, &hw->rb_per_se, &hw->gl2c,
		&hw->gprs, &hw->max_gs_thds, &hw->gs_table_depth, &hw->gsprim_buff_depth, NULL,
		&hw->double_offchip_lds, &hw->wave_size, NULL, NULL, NULL, NULL, &hw->sa_per_se, NULL, NULL, NULL,
		NULL, NULL, NULL, &hw->tcp_l1_size, &hw->sqc_per_wgp, &hw->sqc_inst_size, &hw->sqc_data_size,
		&hw->gl1c_per_sa, &hw->gl1c_size, &hw->gl2c_size };
	_Static_assert(sizeof(f) / sizeof(f[0]) == 30, "gc_info_v1_2 has 30 fields");
	for (uint32 i = 0; i < 30; i++)
		if (f[i] != NULL)
			*f[i] = le32(g + 4 * i);
	if (hw->num_se == 0 || hw->num_se > G3I_MAX_SE || hw->sa_per_se == 0 || hw->sa_per_se > 2
		|| hw->wgp0_per_sa + hw->wgp1_per_sa == 0 || hw->wgp0_per_sa + hw->wgp1_per_sa > 16
		|| hw->rb_per_se < hw->sa_per_se || hw->rb_per_se * hw->num_se > 32) {
		*why = "GC table: SE/SA/WGP/RB counts outside what DEV_INFO describes";
		return false;
	}
	hw->disc = true;
	return true;
}

int
g3i_gpu(uint32 device)
{
	switch (device) {
		case 0x1900:	/* Hawk Point (the 780M of haiku780) */
		case 0x15bf:	/* Phoenix */
			return G3I_GPU_780M;
		case 0x15c8:	/* Phoenix2 */
		case 0x1901:	/* Hawk Point 2 */
		case 0x164f:	/* Phoenix */
			return G3I_GPU_RELATIVE;
	}
	return G3I_GPU_NONE;
}

/* the blocks whose registers this driver addresses, from tests/fixtures/ipdisc-haiku780.txt: every offset
 * and firmware name in it is for these versions at these segment bases (dwords) */
static const struct {
	const char* name;
	uint16 id;
	uint8 inst, bases;
	uint32 version, base[6];
} k780M[] = {
	{ "DMU (display)", 271, 0, 5, IP(3, 1, 4), { 0x12, 0xc0, 0x34c0, 0x9000, 0x2403c00 } },
	{ "MMHUB", 34, 0, 3, IP(3, 0, 1), { 0x13200, 0x1a000, 0x2408800 } },
	{ "MP0 (PSP)", 255, 0, 6, IP(13, 0, 4), { 0x4000, 0x16000, 0xdc0000, 0xe00000, 0xe40000, 0x243fc00 } },
	{ "MP1 (SMU)", 1, 0, 6, IP(13, 0, 4), { 0x4000, 0x16000, 0xdc0000, 0xe00000, 0xe40000, 0x243fc00 } },
	{ "NBIF", 108, 0, 6, IP(7, 7, 0), { 0, 0x14, 0xd20, 0x10400, 0x241b000, 0x4040000 } },
	/* dcn314_clk_mgr.c: CLK1 is instance 0; its CLK6 offset 0x464b from there lands in instance 5 */
	{ "CLKA 0", 6, 0, 2, IP(13, 0, 3), { 0x16c00, 0x2401800 } },
	{ "CLKA 5", 6, 5, 2, IP(13, 0, 3), { 0x1b200, 0x242dc00 } },
	{ "GC", 11, 0, 3, IP(11, 0, 1), { 0x1260, 0xa000, 0x2402c00 } },
	{ "SDMA0", 42, 0, 3, IP(6, 0, 1), { 0x1260, 0xa000, 0x2402c00 } },
	{ "OSSSYS (IH)", 40, 0, 2, IP(6, 0, 1), { 0x10a0, 0x240a000 } },
	{ "SMUIO", 4, 0, 4, IP(13, 0, 7), { 0x16800, 0x16a00, 0x440000, 0x2401000 } },
};

bool
g3i_disc_same_chip(const uint8* b, uint32 len, void (*log)(const char* fmt, ...))
{
	const char* why = "";
	uint32 n, ips, first = disc_ip_list(b, len, &n, &ips, &why);
	bool same = true;
	if (first == 0) {
		log("IP discovery: %s\n", why);
		return false;
	}
	for (uint32 k = 0; k < sizeof(k780M) / sizeof(k780M[0]); k++) {
		uint32 want = k780M[k].version, p = first, size;
		bool found = false;
		for (uint32 i = 0; i < ips; i++, p += size) {
			size = disc_entry(b, n, p, &why);
			if (size == 0) {
				log("IP discovery: %s\n", why);
				return false;
			}
			const uint8* e = b + p;
			if (le16(e) != k780M[k].id || e[2] != k780M[k].inst)
				continue;
			found = true;
			bool version = IP(e[4], e[5], e[6]) == want, bases = e[3] == k780M[k].bases;
			for (uint32 j = 0; bases && j < e[3]; j++)
				bases = le32(e + 8 + 4 * j) == k780M[k].base[j];
			if (!version)
				log("IP discovery: %s: found %u.%u.%u, needs %u.%u.%u\n", k780M[k].name, e[4], e[5], e[6],
					want >> 16, want >> 8 & 0xff, want & 0xff);
			else if (!bases)
				log("IP discovery: %s: same version, different addresses\n", k780M[k].name);
			same = same && version && bases;
		}
		if (!found) {
			log("IP discovery: %s: missing\n", k780M[k].name);
			same = false;
		}
	}
	return same;
}

/* amdgpu_atomfirmware_get_clock_info (amdgpu_atomfirmware.c:825-922): master data table (ROM header
 * 0x48 -> +0x20) entries firmwareinfo (4), smu_info (8) and gfx_info (14), atom_master_list_of_data_tables_v2_1
 * (atomfirmware.h:390-426); firmwareinfo v3.x bootup_sclk/mclk_in10khz at +8/+12 (:519-525); the reference
 * clock: smu_info v3.x/v4.0 core_refclk_10khz at +16 (:1953-1964, 2166-2171), replaced (Navi and later,
 * :902-920) by gfx_info v3.0 / v2.6 golden_tsc_count_lower_refclk or v2.2+ rlc_gpu_timer_refclk, both at +40
 * (:1795-1811, 1915-1931). haiku780: smu_info 4800 (48 MHz), gfx_info v3.0 10000: the golden TSC counts at
 * 100 MHz (amdgpu-info's TIMESTAMP check) */
void
g3i_vbios(const uint8* rom, uint32 len, struct g3i_hw* hw)
{
#define U16(o)	((o) + 2 <= len ? le16(rom + (o)) : 0)
#define U32(o)	((o) + 4 <= len ? le32(rom + (o)) : 0)
	uint32 master = U16(U16(0x48) + 0x20);
	uint32 fw = master ? U16(master + 4 + 4 * 2) : 0, smu = master ? U16(master + 4 + 8 * 2) : 0;
	uint32 gfx = master ? U16(master + 4 + 14 * 2) : 0;
	bool fwOk = fw != 0 && fw + 16 <= len && rom[fw + 2] == 3;	/* format_revision */
	bool smuOk = smu != 0 && smu + 20 <= len && (rom[smu + 2] == 3 || rom[smu + 2] == 4);
	bool gfxOk = gfx != 0 && gfx + 44 <= len && (rom[gfx + 2] == 3 || (rom[gfx + 2] == 2 && rom[gfx + 3] >= 2));
	hw->sclk = fwOk ? U32(fw + 8) : 0;
	hw->mclk = fwOk ? U32(fw + 12) : 0;
	hw->refclk = gfxOk ? U32(gfx + 40) : smuOk ? U32(smu + 16) : 0;
	/* an APU's vram_type/width (amdgpu_gmc_get_vram_info, amdgpu_gmc.c:1914-1916):
	 * amdgpu_atomfirmware_get_integrated_system_info (amdgpu_atomfirmware.c:376-454), integratedsysteminfo is
	 * entry 30 (atomfirmware.h:421); memorytype, umachannelnumber at +42 in v1.11/v1.12, +26 in v2.1-v2.3
	 * (:1458-1478, 1574-1586, 1681-1693); convert_atom_mem_type_to_vram_type's APU branch (:243-270) */
	uint32 igp = master ? U16(master + 4 + 30 * 2) : 0;
	uint32 frev = igp != 0 && igp + 4 <= len ? rom[igp + 2] : 0, crev = frev != 0 ? rom[igp + 3] : 0;
	uint32 mt = frev == 1 && (crev == 11 || crev == 12) ? 42 : frev == 2 && crev >= 1 && crev <= 3 ? 26 : 0;
	hw->vram_type = hw->vram_width = 0;
	if (mt != 0 && igp + mt + 2 <= len) {
		uint32 type = rom[igp + mt], ch = rom[igp + mt + 1] != 0 ? rom[igp + mt + 1] : 1;
		hw->vram_width = ch * (type == 35 ? 32 : 64);	/* LpDdr5MemType: 32-bit channels */
		switch (type) {	/* atom_dmi_t17_mem_type_def (atomfirmware.h:1742-1776) */
			case 19: case 28: hw->vram_type = AMDGPU_VRAM_TYPE_DDR2; break;		/* DDR2, LPDDR2 */
			case 24: case 29: hw->vram_type = AMDGPU_VRAM_TYPE_DDR3; break;		/* DDR3, LPDDR3 */
			case 26: hw->vram_type = AMDGPU_VRAM_TYPE_DDR4; break;
			case 30: hw->vram_type = AMDGPU_VRAM_TYPE_LPDDR4; break;
			case 34: hw->vram_type = AMDGPU_VRAM_TYPE_DDR5; break;
			case 35: hw->vram_type = AMDGPU_VRAM_TYPE_LPDDR5; break;
			default: hw->vram_type = AMDGPU_VRAM_TYPE_UNKNOWN; break;	/* LPDDR5x too, as Linux */
		}
	}
#undef U16
#undef U32
}

/* gfx_v11_0_setup_rb, get_cu_info, get_tcc_info, constants_init (gfx_v11_0.c:2082-2246, 7365-7446) and
 * amdgpu_info_ioctl's DEV_INFO (amdgpu_kms.c:950-1101) */
static void
dev_info(const struct g3i_hw* h, struct drm_amdgpu_info_device* d)
{
	memset(d, 0, sizeof(*d));
	d->device_id = h->device_id;
	d->chip_rev = h->rev_id;
	d->external_rev = h->rev_id + 1;		/* soc21.c:644, GC 11.0.1 */
	d->pci_rev = h->pci_rev;
	d->family = AMDGPU_FAMILY_GC_11_0_1;		/* amdgpu_discovery.c:3756 */
	d->num_shader_engines = h->num_se;
	d->num_shader_arrays_per_engine = h->sa_per_se;
	/* soc21_get_xclk (soc21.c:258-266): an APU's 100 MHz reference counts 99.81 MHz; kHz */
	d->gpu_counter_freq = (h->refclk == 10000 ? 9981 : h->refclk) * 10;
	/* kHz. The dpm_enabled branch (amdgpu_kms.c:975-979) with smu_get_sclk/mclk (amdgpu_smu.c:198-224) over
	 * the PMFW table (gfx_max: dc_backend.c do_dpm_clocks); before that table, the !dpm_enabled branch
	 * (:980-987): the VBIOS boot clocks */
	if (h->gfx_max != 0) {
		d->max_engine_clock = (uint64)h->gfx_max * 1000;
		d->min_engine_clock = (uint64)h->gfx_min * 1000;
		d->max_memory_clock = (uint64)h->mem_max * 1000;
		d->min_memory_clock = (uint64)h->mem_min * 1000;
	} else {
		d->max_engine_clock = d->min_engine_clock = (uint64)h->sclk * 10;
		d->max_memory_clock = d->min_memory_clock = (uint64)h->mclk * 10;
	}
	uint32 nsa = h->num_se * h->sa_per_se;
	uint32 sa = mask(nsa) & ~((h->sa_disable >> 8) & 0xffff);
	uint32 rbAll = mask(h->rb_per_se * h->num_se) & ~((h->rb_disable >> 4) & 0x0fffffff);
	uint32 width = h->rb_per_se / h->sa_per_se, rb = 0;
	for (uint32 i = 0; i < nsa; i++)
		if (sa & 1u << i)
			rb |= mask(width) << (i * width);
	d->enabled_rb_pipes_mask = rb & rbAll;
	d->num_rb_pipes = h->rb_per_se * h->num_se;
	d->num_hw_gfx_contexts = 8;			/* max_hw_contexts, gfx_v11_0.c:1185 */
	d->ids_flags = AMDGPU_IDS_FLAGS_FUSION		/* AMD_IS_APU for GC 11.0.1, amdgpu_discovery.c:3799 */
		| ((h->ta_cntl2 >> 18 & 1) ? AMDGPU_IDS_FLAGS_CONFORMANT_TRUNC_COORD : 0);	/* TRUNCATE_COORD_MODE */
	/* the client VM (gpu3d_vm.h, spec 6.3): max_pfn 2^36, AMDGPU_VA_RESERVED_TOP below the top */
	uint64 vmSize = GPU3D_VM_TOP;
	d->virtual_address_offset = GPU3D_VM_BOTTOM;
	d->virtual_address_max = vmSize < GPU3D_VM_HOLE_START ? vmSize : GPU3D_VM_HOLE_START;
	if (vmSize > GPU3D_VM_HOLE_START) {
		d->high_va_offset = GPU3D_VM_HOLE_END;
		d->high_va_max = GPU3D_VM_HOLE_END | vmSize;
	}
	d->virtual_address_alignment = 4096;
	d->pte_fragment_size = 4096;	/* the page tables carry no fragment field (fragment_size 0) */
	d->gart_page_size = 4096;
	uint32 cuPerSh = 2 * (h->wgp0_per_sa + h->wgp1_per_sa), n = 0;
	for (uint32 se = 0; se < h->num_se; se++)
		for (uint32 j = 0; j < h->sa_per_se; j++) {
			if (!(sa & 1u << (se * h->sa_per_se + j)))
				continue;
			uint32 wgp = ~(h->wgp_inactive[se][j] >> 16) & mask(cuPerSh >> 1), cu = 0;
			for (uint32 w = 0; w < 16; w++)
				if (wgp & 1u << w)
					cu |= 3u << (2 * w);
			d->cu_bitmap[se % 4][j + (se / 4) * 2] = cu;
			for (uint32 k = 0; k < cuPerSh; k++)	/* no popcount: the kernel has no libgcc */
				n += cu >> k & 1;
		}
	d->cu_active_number = n;
	d->gc_double_offchip_lds_buf = h->double_offchip_lds;
	d->wave_front_size = h->wave_size;
	d->num_shader_visible_vgprs = h->gprs;
	d->num_cu_per_sh = cuPerSh;
	d->num_tcc_blocks = h->gl2c;
	d->gs_vgt_table_depth = h->gs_table_depth;
	d->gs_prim_buffer_depth = h->gsprim_buff_depth;
	d->max_gs_waves_per_vgt = h->max_gs_thds;
	d->tcc_disabled_mask = (h->tcc_disable >> 16 & 0xffff) | (uint64)(h->tcc_disable >> 8 & 0xff) << 16;
	d->tcp_cache_size = h->tcp_l1_size;
	d->num_sqc_per_wgp = h->sqc_per_wgp;
	d->sqc_data_cache_size = h->sqc_data_size;
	d->sqc_inst_cache_size = h->sqc_inst_size;
	d->gl1c_cache_size = h->gl1c_size * h->gl1c_per_sa;
	d->gl2c_cache_size = h->gl2c_size;
	d->vram_type = h->vram_type;		/* amdgpu_kms.c:1041-1042 */
	d->vram_bit_width = h->vram_width;
	/* 0 and not read: pcie_gen/lanes, mall_size (no
	 * MALL_INFO table), cu_ao_*, ce_ram_size; shadow/csa (no shadow chunk), userq_ip_mask (no user queues) */
}

/* the registers Mesa reads (ac_linux_drm.c:730 GB_ADDR_CONFIG; radv_debug_hang.c:257-284 the status dump),
 * which are soc21_allowed_read_registers (soc21.c:288-308) without SDMA1 (no instance here); dwords in GC
 * segment 0 (gc_11_0_0_offset.h; SDMA0 is in the GC block on soc21). None is GRBM-indexed. */
static const uint16 kMmr[] = {
	0x13de,	/* GB_ADDR_CONFIG */
	0x0da4, 0x0da2, 0x0da5, 0x0da6, 0x0dae, 0x0daf,	/* GRBM_STATUS, STATUS2, STATUS_SE0-3 */
	0x0025,	/* SDMA0_STATUS_REG */
	0x0f40, 0x0f3d, 0x0f3e, 0x0f3c,	/* CP_STAT, CP_STALLED_STAT1-3 */
	0x0e28, 0x0e29, 0x0e27,	/* CP_CPF_BUSY_STAT, CP_CPF_STALLED_STAT1, CP_CPF_STATUS */
	0x0e25, 0x0e26, 0x0e24,	/* CP_CPC_BUSY_STAT, CP_CPC_STALLED_STAT1, CP_CPC_STATUS */
};

static bool
mmr_allowed(uint32 base, uint32 dword)
{
	for (uint32 i = 0; i < sizeof(kMmr) / sizeof(kMmr[0]); i++)
		if (dword == base + kMmr[i])
			return true;
	return false;
}

/* params beyond the first k must be 0 */
static bool
unused0(const uint32 p[4], int k)
{
	for (int i = k; i < 4; i++)
		if (p[i] != 0)
			return false;
	return true;
}

status_t
g3i_answer(const struct g3i_src* s, uint32 q, const uint32 p[4], void* out, uint32* len)
{
	const struct g3i_hw* h = s->hw;
	uint64* u64 = out;
	uint32* u32 = out;
	memset(out, 0, G3I_OUT_MAX);
	switch (q) {
		case AMDGPU_INFO_DEV_INFO:
			if (!unused0(p, 0))
				return B_BAD_VALUE;
			if (!h->disc || !h->regs)
				return B_NO_INIT;
			_Static_assert(sizeof(struct drm_amdgpu_info_device) <= G3I_OUT_MAX, "out");
			dev_info(h, out);
			*len = sizeof(struct drm_amdgpu_info_device);
			return B_OK;
		case AMDGPU_INFO_HW_IP_INFO: {	/* amdgpu_hw_ip_info (amdgpu_kms.c:440-637) */
			if (p[0] >= AMDGPU_HW_IP_NUM || p[1] >= AMDGPU_HW_IP_INSTANCE_MAX_COUNT || !unused0(p, 2))
				return B_BAD_VALUE;
			struct drm_amdgpu_info_hw_ip* r = out;
			*len = sizeof(*r);
			if (p[0] == AMDGPU_HW_IP_GFX || p[0] == AMDGPU_HW_IP_COMPUTE) {
				r->hw_ip_version_major = 11;	/* gfx_v11_0_ip_block, gfx_v11_0.c:7459-7465 */
				r->ip_discovery_version = h->gc_ip;
				r->available_rings = p[0] == AMDGPU_HW_IP_GFX || s->cmp;	/* step 13: COMPUTE ring 0 when offered */
				r->ib_start_alignment = r->ib_size_alignment = G3S_IB_ALIGN;
			} else if (p[0] == AMDGPU_HW_IP_DMA) {
				r->hw_ip_version_major = 6;	/* sdma_v6_0_ip_block, sdma_v6_0.c:1866-1872 */
				r->ip_discovery_version = h->sdma_ip;
				r->available_rings = s->dma;
				r->ib_start_alignment = G3S_DMA_IB_ALIGN;
				r->ib_size_alignment = 4;
			}	/* UVD .. VPE: no block driven here, a zeroed answer (amdgpu_kms.c:592-593) */
			return B_OK;
		}
		case AMDGPU_INFO_HW_IP_COUNT:	/* amdgpu_kms.c:710-782: GFX (COMPUTE's block) 1, SDMA instances 1 */
			if (!unused0(p, 1))
				return B_BAD_VALUE;
			if (p[0] != AMDGPU_HW_IP_GFX && p[0] != AMDGPU_HW_IP_COMPUTE && p[0] != AMDGPU_HW_IP_DMA)
				return B_BAD_VALUE;	/* no such IP block: -EINVAL */
			u32[0] = 1;
			*len = 4;
			return B_OK;
		case AMDGPU_INFO_FW_VERSION: {	/* amdgpu_kms.c:793-806, amdgpu_firmware_info :217-380 */
			struct drm_amdgpu_info_firmware* f = out;
			uint32 i = p[2];
			if (p[1] != 0 || p[3] != 0)
				return B_BAD_VALUE;
			*len = sizeof(*f);
			switch (p[0]) {
				case AMDGPU_INFO_FW_GFX_ME:	i = i == 0 ? GFX_FW_ME : ~0u; break;
				case AMDGPU_INFO_FW_GFX_PFP:	i = i == 0 ? GFX_FW_PFP : ~0u; break;
				case AMDGPU_INFO_FW_GFX_RLC:	i = i == 0 ? GFX_FW_RLC : ~0u; break;
				case AMDGPU_INFO_FW_GFX_MEC:	/* index 1: MEC2, which GC 11 does not load (0, 0) */
					if (i == 1)
						return B_OK;
					i = i == 0 ? GFX_FW_MEC : ~0u;
					break;
				case AMDGPU_INFO_FW_SDMA:	i = i == 0 ? GFX_FW_SDMA : ~0u; break;	/* one instance */
				case AMDGPU_INFO_FW_IMU:	i = i == 0 ? GFX_FW_IMU : ~0u; break;
				case AMDGPU_INFO_FW_DMCUB:
					if (i != 0)
						return B_BAD_VALUE;
					f->ver = h->dmcub;
					return B_OK;
				default:
					return B_UNSUPPORTED;
			}
			if (i == ~0u)
				return B_BAD_VALUE;
			f->ver = h->fw[i][0];
			f->feature = h->fw[i][1];
			return B_OK;
		}
		case AMDGPU_INFO_READ_MMR_REG: {	/* amdgpu_kms.c:889-948 */
			uint32 se = p[2] & AMDGPU_INFO_MMR_SE_INDEX_MASK, sh = p[2] >> 8 & AMDGPU_INFO_MMR_SH_INDEX_MASK;
			if ((se != AMDGPU_INFO_MMR_SE_INDEX_MASK && se >= G3I_MAX_SE)
				|| (sh != AMDGPU_INFO_MMR_SH_INDEX_MASK && sh >= 2) || p[1] > 128 || p[3] != 0)
				return B_BAD_VALUE;
			if (!h->disc)
				return B_NO_INIT;
			for (uint32 i = 0; i < p[1]; i++)
				if (!mmr_allowed(h->gc_base0, p[0] + i))
					return B_NOT_ALLOWED;
			for (uint32 i = 0; i < p[1]; i++)
				u32[i] = s->rd(p[0] + i);
			*len = p[1] * 4;
			return B_OK;
		}
		case AMDGPU_INFO_TIMESTAMP: {	/* gfx_v11_0_get_gpu_clock_counter (gfx_v11_0.c:5337-5380): SMUIO */
			if (!unused0(p, 0))	/* GOLDEN_TSC_COUNT_UPPER/LOWER (smuio_13_0_6_offset.h:44-47, seg 1) */
				return B_BAD_VALUE;
			if (!h->disc)
				return B_NO_INIT;
			uint32 hi = s->rd(h->smuio_base1 + 0x2d), lo = s->rd(h->smuio_base1 + 0x2e);
			uint32 hi2 = s->rd(h->smuio_base1 + 0x2d);
			if (hi != hi2)
				lo = s->rd(h->smuio_base1 + 0x2e);
			u64[0] = lo | (uint64)hi2 << 32;
			*len = 8;
			return B_OK;
		}
		case AMDGPU_INFO_VRAM_GTT: {	/* amdgpu_kms.c:837-850 */
			struct drm_amdgpu_info_vram_gtt* v = out;
			if (!unused0(p, 0))
				return B_BAD_VALUE;
			v->vram_size = v->vram_cpu_accessible_size = s->heap - s->heap_kernel;
			v->gtt_size = s->gtt;
			*len = sizeof(*v);
			return B_OK;
		}
		case AMDGPU_INFO_MEMORY: {	/* amdgpu_kms.c:852-887; the whole heap is CPU-visible (R9) */
			struct drm_amdgpu_memory_info* m = out;
			if (!unused0(p, 0))
				return B_BAD_VALUE;
			m->vram.total_heap_size = s->heap;
			m->vram.usable_heap_size = s->heap - s->heap_kernel;
			m->vram.heap_usage = s->heap_used;
			m->vram.max_allocation = m->vram.usable_heap_size * 3 / 4;
			m->cpu_accessible_vram = m->vram;
			m->gtt.total_heap_size = m->gtt.usable_heap_size = s->gtt;
			m->gtt.heap_usage = s->gtt_used;
			m->gtt.max_allocation = s->gtt * 3 / 4;
			*len = sizeof(*m);
			return B_OK;
		}
		case AMDGPU_INFO_VRAM_USAGE:
		case AMDGPU_INFO_VIS_VRAM_USAGE:
		case AMDGPU_INFO_GTT_USAGE:
		case AMDGPU_INFO_NUM_BYTES_MOVED:		/* nothing moves, evicts or faults in VRAM: 0 */
		case AMDGPU_INFO_NUM_EVICTIONS:
		case AMDGPU_INFO_NUM_VRAM_CPU_PAGE_FAULTS:
			if (!unused0(p, 0))
				return B_BAD_VALUE;
			u64[0] = q == AMDGPU_INFO_GTT_USAGE ? s->gtt_used
				: q == AMDGPU_INFO_VRAM_USAGE || q == AMDGPU_INFO_VIS_VRAM_USAGE ? s->heap_used : 0;
			*len = 8;
			return B_OK;
		case AMDGPU_INFO_VRAM_LOST_COUNTER:	/* L1 resets keep VRAM: 0 */
			if (!unused0(p, 0))
				return B_BAD_VALUE;
			*len = 4;
			return B_OK;
		case AMDGPU_INFO_MAX_IBS:	/* amdgpu_kms.c:1394-1402: the SUBMIT IB chunk limit per engine */
			if (!unused0(p, 0))
				return B_BAD_VALUE;
			u32[AMDGPU_HW_IP_GFX] = G3S_MAX_IBS;
			u32[AMDGPU_HW_IP_DMA] = s->dma ? G3S_MAX_IBS : 0;
			u32[AMDGPU_HW_IP_COMPUTE] = s->cmp ? G3S_MAX_IBS : 0;
			*len = AMDGPU_HW_IP_NUM * 4;
			return B_OK;
		case AMDGPU_INFO_GPUVM_FAULT: {	/* amdgpu_kms.c:1403-1421: vmhub AMDGPU_VMHUB_TYPE_GFX, index 0 */
			struct drm_amdgpu_info_gpuvm_fault* f = out;
			if (!unused0(p, 0))
				return B_BAD_VALUE;
			f->addr = s->fault_addr;
			f->status = s->fault_status;
			*len = sizeof(*f);
			return B_OK;
		}
	}
	return B_UNSUPPORTED;	/* ACCEL_WORKING, SENSOR, VIDEO_CAPS, UQ_FW_AREAS and the rest (spec 4.3) */
}
