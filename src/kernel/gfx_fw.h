/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * 3D stage S2 (docs/3D-BRINGUP-SEQUENCE.md 7.2-7.5): the GC 11.0.1 and SDMA
 * 6.0.1 firmware files cut into the parts the PSP loads with LOAD_IP_FW, in
 * Linux's AMDGPU_UCODE_ID order, each with its PSP fw_type and a 4 KiB
 * aligned slot in the staging window. Portable C on the backend types, so the
 * kernel (psp.c) and the host self-test (tests/host_selftest.c) run the same
 * parser. Every offset and size is checked against its file.
 */
#ifndef RDCN_GFX_FW_H
#define RDCN_GFX_FW_H

#include "dcn_backend.h"

/* the files, in the order gfx_fw_names lists them */
enum { GFX_FW_PFP, GFX_FW_ME, GFX_FW_MEC, GFX_FW_RLC, GFX_FW_IMU, GFX_FW_MES, GFX_FW_MES1,
	GFX_FW_SDMA, GFX_FW_FILES };
/* SDMA x2, PFP, ME, MEC, MES x4, IMU x2, RLC CNTL/GPM/SRM/IRAM/DRAM/P/V/G */
#define GFX_FW_MAX_PARTS	19
#define GFX_FW_SLOT_ALIGN	4096u

struct gfx_fw_file {
	const uint8* data;
	uint32 size;
};

struct gfx_fw_part {
	const char* name;	/* the AMDGPU_UCODE_ID suffix */
	uint32 fw_type;		/* GFX_FW_TYPE_* (psp_gfx_if.h) */
	uint32 file;		/* GFX_FW_* */
	uint32 offset, size;	/* the bytes in the file; size is the LOAD_IP_FW fw_size */
	uint32 slot;		/* staging window offset, GFX_FW_SLOT_ALIGN aligned */
};

/* the file names (index GFX_FW_*); gfx_fw_mes_fallback is tried when the MES one is missing */
extern const char* const gfx_fw_names[GFX_FW_FILES];
extern const char* const gfx_fw_mes_fallback;

/*
 * Parts in load order (AUTOLOAD_RLC follows the last, RLC_G). Returns the count and the
 * aligned total in *total, or -1 with *why set (a header version this code does not know,
 * RS64 CP firmware, or the name of a part that is empty or outside its file)
 */
int gfx_fw_parts(const struct gfx_fw_file f[GFX_FW_FILES], struct gfx_fw_part p[GFX_FW_MAX_PARTS],
	uint32* total, const char** why);

/*
 * Phase 3.4 step 11 (GPU3D_AMDGPU_INFO FW_VERSION): each file's ucode_version (common header +16) and
 * ucode_feature_version (+32 in gfx v1.0, rlc v2.x and sdma v2.0), as Linux reads them
 * (amdgpu_gfx.c:1490-1560, amdgpu_rlc.c:291-292, amdgpu_sdma.c:149-150); IMU and MES: feature 0
 * (imu_v11_0.c:69,83; MES is not answered). Only after gfx_fw_parts accepted f (headers checked).
 */
void gfx_fw_versions(const struct gfx_fw_file f[GFX_FW_FILES], uint32 ver[GFX_FW_FILES][2]);

#endif	/* RDCN_GFX_FW_H */
