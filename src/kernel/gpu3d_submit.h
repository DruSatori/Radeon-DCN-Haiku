/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Phase 3.4 step 7 (docs/3D-KERNEL-INTERFACE.md 3.3 "Submit", 4.1, 7.4): the GPU3D_SUBMIT validator for
 * engine GFX ring 0 (step 10: and DMA ring 0, its IBs 256-byte aligned; step 13: COMPUTE ring 0, as GFX), portable C (gpu3d_dev.c; the host self-test drives every 7.4 row through it).
 * Two phases, all before any job exists, no side effect on failure:
 *   g3s_copy     the header's static fields and the copy-in of the four arrays and the chunk payloads
 *                (rows 1-5 as far as they need no object, row 6-8 flags); no lock needed
 *   g3s_resolve  rows 1 and 4-8 against the client's objects: the 3D state and the context, the IBs
 *                against the VM's executable mappings, the user-fence BO, the BO list (deduplicated),
 *                the wait and signal points; called with the client's bo_lock and the gpu3d lock held
 * Row 1's context: a negative handle is refused here, whether the handle names a live context of the
 * client is the caller's (step 8: g3s_env.no_ctx). Row 9 (priority): CONTEXT_CREATE grants LOW or
 * NORMAL only, so no job can ask for more. Row 10 (job limits) is the caller's (the queue lives there).
 */
#ifndef RDCN_GPU3D_SUBMIT_H
#define RDCN_GPU3D_SUBMIT_H

#include "gpu3d_amdgpu.h"
#include "gpu3d_fence.h"
#include "gpu3d_vm.h"

#define G3S_MAX_CHUNKS	8		/* gpu3d_info.max_chunks */
#define G3S_MAX_IBS	16		/* Linux's frame budget (247 dwords at 16 IBs) */
#define G3S_MAX_BOS	256		/* gpu3d_info.max_bos */
#define G3S_MAX_POINTS	256		/* waits, and signals, per SUBMIT (gpu3d_info.max_sync_points) */
#define G3S_IB_ALIGN	32		/* HW_IP_INFO ib_start_alignment of GFX (amdgpu_kms.c) */
#define G3S_DMA_IB_ALIGN 256		/* step 10: of DMA (amdgpu_kms.c:497); IB_SIZE is 20 bits there too */
#define G3S_IB_MAX	(0xfffffu * 4)	/* INDIRECT_BUFFER IB_SIZE: 20 bits of dwords */
#define G3S_IB_FLAGS	(GPU3D_AMDGPU_IB_FLAG_TC_WB_NOT_INVALIDATE | GPU3D_AMDGPU_IB_FLAG_EMIT_MEM_SYNC)

struct g3s_ops {
	/* n bytes from the user pointer u: B_BAD_ADDRESS when not a user range or the copy faults */
	status_t (*copy)(void* ctx, void* dst, uint64 u, size_t n);
	void* (*bo)(void* ctx, int32 handle, uint64* size);	/* the client's BO, NULL: no such handle */
	struct g3_fence* (*fence)(void* ctx, int32 handle);	/* the client's fence, NULL: none */
	void* ctx;
};

struct g3s_env {
	bool dead;		/* 3D disabled, or the request's engine dead: B_NOT_ALLOWED */
	bool up;		/* the request's engine's ring is live (else B_UNSUPPORTED) */
	bool lost;		/* the context is lost: B_CANCELED */
	const struct gpu3d_vm* vm;
	bool no_ctx;		/* the context handle names no live context of the client: B_BAD_VALUE */
	bool dma_off;		/* step 10: engine DMA not offered to clients (setting gpu3d_user_dma false) */
	bool cmp_off;		/* step 13: engine COMPUTE not offered (gpu3d_user_compute false, or its ring not up) */
};

struct g3s_req {
	struct gpu3d_submit s;			/* the header (copied in by the caller) */
	struct gpu3d_chunk chunk[G3S_MAX_CHUNKS];
	struct gpu3d_amdgpu_ib ib[G3S_MAX_IBS];
	uint32 nib;
	bool has_uf;
	struct gpu3d_amdgpu_user_fence uf;
	struct gpu3d_bo_ref bo[G3S_MAX_BOS];
	struct gpu3d_sync_point wait[G3S_MAX_POINTS], sig[G3S_MAX_POINTS];
	/* g3s_resolve's output */
	uint64 ib_va[G3S_MAX_IBS];		/* 48-bit */
	void* uf_bo;
	void* bos[G3S_MAX_BOS];			/* distinct */
	uint32 nbos;
	struct g3_fence* wf[G3S_MAX_POINTS];
	struct g3_fence* sf[G3S_MAX_POINTS];
};

status_t g3s_copy(const struct g3s_ops* o, struct g3s_req* r);
status_t g3s_resolve(const struct g3s_ops* o, const struct g3s_env* e, struct g3s_req* r);

#endif	/* RDCN_GPU3D_SUBMIT_H */
