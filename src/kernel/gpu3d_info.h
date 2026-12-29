/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Phase 3.4 step 11 (docs/3D-KERNEL-INTERFACE.md 4.3, D2): the answers of GPU3D_AMDGPU_INFO, portable C
 * (gpu3d_dev.c; the host self-test drives every query through g3i_answer). The output structures are
 * Linux's, from the vendored upstream/linux/include/uapi/drm/amdgpu_drm.h, filled as amdgpu_info_ioctl
 * (amdgpu_kms.c:659-1460, 65e4fd94) fills them, from what bring-up read once (struct g3i_hw): the IP
 * discovery binary (gfx.c, through MM_INDEX/MM_DATA), the GC configuration registers (gfx.c S6), the
 * VBIOS clock tables, the GFX firmware headers (psp.c) and PCI; plus the live state of struct g3i_src.
 */
#ifndef RDCN_GPU3D_INFO_H
#define RDCN_GPU3D_INFO_H

#include "gfx_fw.h"
#include "gpu3d_amdgpu.h"

#define G3I_MAX_SE	4		/* AMDGPU_GFX_MAX_SE (amdgpu_gfx.h:180): DEV_INFO's cu_bitmap rows */
#define G3I_DISC_MAX	(10u << 10)	/* DISCOVERY_TMR_SIZE (amdgpu_discovery.h:30) */
#define G3I_DISC_OFFSET	(64u << 10)	/* DISCOVERY_TMR_OFFSET: the binary is at VRAM size - this (:342) */
#define G3I_OUT_MAX	512		/* the largest answer: READ_MMR_REG's 128 registers */

struct g3i_hw {
	bool disc;		/* the IP discovery binary was read and accepted (g3i_disc_parse) */
	bool regs;		/* the GC configuration registers below were read */
	/* IP discovery: GC and SDMA0 (IP_VERSION_MAJ_MIN_REV: major << 16 | minor << 8 | revision), the GC
	 * register segment 0 and the SMUIO segment 1 (dwords) */
	uint32 gc_ip, sdma_ip, gc_base0, smuio_base1;
	/* the GC table, gc_info v1.2 (discovery.h:246-278) */
	uint32 num_se, wgp0_per_sa, wgp1_per_sa, rb_per_se, gl2c, gprs, max_gs_thds, gs_table_depth,
		gsprim_buff_depth, double_offchip_lds, wave_size, sa_per_se, tcp_l1_size, sqc_per_wgp,
		sqc_inst_size, sqc_data_size, gl1c_per_sa, gl1c_size, gl2c_size;
	/* GC registers, each CC_* | GC_USER_* (raw, as gfx_v11_0 ORs them): SA_UNIT_DISABLE,
	 * RB_BACKEND_DISABLE, CGTS_TCC_DISABLE, TA_CNTL2, and SHADER_ARRAY_CONFIG of every [SE][SA] */
	uint32 sa_disable, rb_disable, tcc_disable, ta_cntl2;
	uint32 wgp_inactive[G3I_MAX_SE][2];
	/* VBIOS (atomfirmware.h firmwareinfo v3, smu_info v3/v4), 10 kHz units, 0: absent */
	uint32 sclk, mclk, refclk;
	/* VBIOS integratedsysteminfo: AMDGPU_VRAM_TYPE_* and bits, as amdgpu_atomfirmware_get_integrated_system_info;
	 * 0: absent */
	uint32 vram_type, vram_width;
	/* the PMFW DPM clock table (host.c dpm_clocks, after dc_create), MHz; gfx_max 0: not read */
	uint32 gfx_min, gfx_max, mem_min, mem_max;
	/* firmware headers: gfx_fw_versions (index GFX_FW_*: ucode_version, feature) and the DMCUB's */
	uint32 fw[GFX_FW_FILES][2], dmcub;
	/* PCI device id and revision, the NBIO strap ATI_REV_ID (soc21 adev->rev_id) */
	uint32 device_id, pci_rev, rev_id;
};

/* the live state of one answer (gpu3d_dev.c fills it under its lock) */
struct g3i_src {
	const struct g3i_hw* hw;
	uint64 heap, heap_used, heap_kernel;	/* the 3D heap: bytes, in use, kernel-owned (page tables) */
	uint64 gtt, gtt_used;			/* the system-BO cap (GET_INFO domain_size[0]) and its use */
	bool dma;				/* SUBMIT on engine DMA offered (gpu3d_user_dma, not DEAD) */
	bool cmp;				/* step 13: SUBMIT on engine COMPUTE offered (gpu3d_user_compute, ring up) */
	uint64 fault_addr;			/* the client's latched VM fault (0: none) */
	uint32 fault_status;
	uint32 (*rd)(uint32 dword);		/* one MMIO read (READ_MMR_REG, TIMESTAMP) */
};

/* the binary's size from its header (len >= 12): 0 when it is not an IP discovery binary or is larger
 * than G3I_DISC_MAX */
uint32 g3i_disc_size(const uint8* bin, uint32 len);
/* checks the binary (header v1, checksums of the binary, the IP table and the GC table, one die, GC
 * 11.0.1, at most G3I_MAX_SE SEs of 2 SAs, no MALL_INFO table) and fills hw's discovery fields and
 * hw->disc; false with *why */
bool g3i_disc_parse(const uint8* bin, uint32 len, struct g3i_hw* hw, const char** why);
/* a PCI device id of vendor 1002: the 780M's own, or a relative that loads only when g3i_disc_same_chip
 * says so */
enum { G3I_GPU_NONE, G3I_GPU_780M, G3I_GPU_RELATIVE };
int g3i_gpu(uint32 device);
/* the binary (untrusted) passes g3i_disc_parse's header, checksum and IP list checks and lists every block
 * the driver addresses with the 780M's version and segment bases; false: each difference logged, a line
 * each */
bool g3i_disc_same_chip(const uint8* bin, uint32 len, void (*log)(const char* fmt, ...));
/* hw->sclk, mclk, refclk, vram_type, vram_width from the VBIOS image (0 for a table that is absent or out
 * of bounds) */
void g3i_vbios(const uint8* rom, uint32 len, struct g3i_hw* hw);
/*
 * AMDGPU_INFO_<query> with its param (gpu3d_amdgpu_info.param) into out (G3I_OUT_MAX bytes, 8-byte
 * aligned): B_OK with *len = the structure's size (the caller copies min(return_size, *len), as Linux);
 * B_BAD_VALUE: a parameter Linux refuses (-EINVAL) or an unused one not 0; B_NOT_ALLOWED: READ_MMR_REG of
 * a register outside the allow-list; B_NO_INIT: DEV_INFO before the discovery and GC registers were
 * read; B_UNSUPPORTED: a query (or firmware type) this driver does not answer
 */
status_t g3i_answer(const struct g3i_src* s, uint32 query, const uint32 p[4], void* out, uint32* len);

#endif	/* RDCN_GPU3D_INFO_H */
