/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 * Copyright 2014 Advanced Micro Devices, Inc. (the VA_OP and IB flag values follow Linux's amdgpu_drm.h)
 *
 * gpu3d_amdgpu.h -- extension of gpu3d.h for the radeon_dcn kernel driver
 * (docs/3D-KERNEL-INTERFACE.md 4.1).
 */
#ifndef GPU3D_AMDGPU_H
#define GPU3D_AMDGPU_H
#include "gpu3d.h"

#define GPU3D_AMDGPU_API_VERSION	1	/* gpu3d_info.driver_version */

enum {
	GPU3D_AMDGPU_INFO = GPU3D_OP_AMDGPU,	/* AMDGPU_INFO_* queries (the ids of amdgpu_drm.h) */
	GPU3D_AMDGPU_VA_OP,			/* map / unmap / replace / clear in the client's VM */
	GPU3D_AMDGPU_BO_METADATA,		/* tiling flags + umd metadata, set and get */
};

/* BO flags (gpu3d_bo_create.flags, driver half). Common bits: NO_CPU_ACCESS = AMDGPU NO_CPU_ACCESS,
 * CPU_WC = AMDGPU CPU_GTT_USWC. Domain mapping: AMDGPU_GEM_DOMAIN_VRAM -> GPU3D_DOMAIN_DEVICE,
 * GTT and CPU -> GPU3D_DOMAIN_SYSTEM; GDS, GWS, OA, DOORBELL -> B_UNSUPPORTED. */
#define GPU3D_AMDGPU_BO_VM_ALWAYS_VALID	(1u << 16)	/* accepted; every mapping is always valid here */
#define GPU3D_AMDGPU_BO_EXPLICIT_SYNC	(1u << 17)	/* accepted; sync is always explicit */
#define GPU3D_AMDGPU_BO_COHERENT	(1u << 18)	/* MTYPE UC for its PTEs (Linux: COHERENT|UNCACHED) */
#define GPU3D_AMDGPU_BO_DISCARDABLE	(1u << 19)	/* hint, ignored */
/* not accepted in v1 (B_BAD_VALUE): ENCRYPTED, PREEMPTIBLE, CP_MQD, GFX12_DCC, VRAM_WIPE_ON_RELEASE
 * (always true), VRAM_CONTIGUOUS (accepted as a request, not guaranteed) */

struct gpu3d_amdgpu_info {		/* the output is the AMDGPU_INFO_<query> structure of amdgpu_drm.h */
	uint64	return_pointer;		/* user buffer */
	uint32	return_size;
	uint32	query;			/* AMDGPU_INFO_* */
	uint32	param[4];		/* HW_IP_*: type, instance;  FW_VERSION: fw_type, instance, index;
				 * READ_MMR_REG: dword_offset, count, instance, flags;  SENSOR: sensor_type */
	uint32	reserved[4];
};
_Static_assert(sizeof(struct gpu3d_amdgpu_info) == 48, "gpu3d_amdgpu_info");

#define GPU3D_AMDGPU_VA_MAP	1	/* = AMDGPU_VA_OP_MAP .. REPLACE 4 */
#define GPU3D_AMDGPU_VA_UNMAP	2
/* gpu3d_amdgpu_va_op.flags: the values of AMDGPU_VM_PAGE_* / AMDGPU_VM_MTYPE_* (amdgpu_drm.h) */
#define GPU3D_AMDGPU_VM_PAGE_READABLE	(1u << 1)
#define GPU3D_AMDGPU_VM_PAGE_WRITEABLE	(1u << 2)
#define GPU3D_AMDGPU_VM_PAGE_EXECUTABLE	(1u << 3)
#define GPU3D_AMDGPU_VM_PAGE_PRT	(1u << 4)	/* alone, with bo 0 */
#define GPU3D_AMDGPU_VM_MTYPE_MASK	(0xfu << 5)	/* DEFAULT 0, NC 1, WC 2, CC 3, UC 4, RW 5 */
#define GPU3D_AMDGPU_VM_MTYPE_NC	(1u << 5)
#define GPU3D_AMDGPU_VM_MTYPE_WC	(2u << 5)
#define GPU3D_AMDGPU_VM_MTYPE_CC	(3u << 5)
#define GPU3D_AMDGPU_VM_MTYPE_UC	(4u << 5)
#define GPU3D_AMDGPU_VM_MTYPE_RW	(5u << 5)
#define GPU3D_AMDGPU_VM_PAGE_NOALLOC	(1u << 9)
#define GPU3D_AMDGPU_VA_CLEAR	3
#define GPU3D_AMDGPU_VA_REPLACE	4
struct gpu3d_amdgpu_va_op {
	uint32	op;
	int32	bo;			/* 0 for CLEAR and PRT mappings */
	uint64	va;			/* canonical (sign-extended) 48-bit address, page aligned */
	uint64	bo_offset;		/* page aligned */
	uint64	size;			/* page aligned */
	uint32	flags;			/* AMDGPU_VM_PAGE_READABLE|WRITEABLE|EXECUTABLE|PRT|MTYPE_*|NOALLOC */
	uint32	reserved;
	uint64	reserved2[2];
};					/* Synchronous: complete on return. */
_Static_assert(sizeof(struct gpu3d_amdgpu_va_op) == 56, "gpu3d_amdgpu_va_op");

struct gpu3d_amdgpu_bo_metadata {
	int32	bo;
	uint32	op;			/* 1 set, 2 get */
	uint64	flags;
	uint64	tiling_info;
	uint32	size_bytes;		/* of data[], <= 256 */
	uint32	reserved;
	uint8	data[256];
};
_Static_assert(sizeof(struct gpu3d_amdgpu_bo_metadata) == 288, "gpu3d_amdgpu_bo_metadata");

/* payload chunk types of GPU3D_SUBMIT with engine GFX/COMPUTE/DMA */
#define GPU3D_AMDGPU_CHUNK_IB		0x100	/* data -> gpu3d_amdgpu_ib[], size = n * 16 */
#define GPU3D_AMDGPU_CHUNK_USER_FENCE	0x101	/* data -> one gpu3d_amdgpu_user_fence, size 16 */
struct gpu3d_amdgpu_ib {
	uint64	va;			/* in the client's VM; ib_start_alignment from HW_IP_INFO */
	uint32	size_bytes;		/* multiple of 4, <= the limit in section 7.4 */
	uint32	flags;			/* AMDGPU_IB_FLAG_TC_WB_NOT_INVALIDATE | EMIT_MEM_SYNC only */
};
/* gpu3d_amdgpu_ib.flags: the values of AMDGPU_IB_FLAG_* (amdgpu_drm.h); CE, PREAMBLE, PREEMPT,
 * RESET_GDS_MAX_WAVE_ID and SECURE are B_BAD_VALUE */
#define GPU3D_AMDGPU_IB_FLAG_TC_WB_NOT_INVALIDATE	(1u << 3)
#define GPU3D_AMDGPU_IB_FLAG_EMIT_MEM_SYNC		(1u << 6)
struct gpu3d_amdgpu_user_fence {
	int32	bo;			/* must be CPU-mappable by the kernel, writable */
	uint32	reserved;
	uint64	offset;			/* bytes, 8-byte aligned, inside the BO */
};
_Static_assert(sizeof(struct gpu3d_amdgpu_ib) == 16 && sizeof(struct gpu3d_amdgpu_user_fence) == 16,
	"gpu3d_amdgpu chunks");

#endif
