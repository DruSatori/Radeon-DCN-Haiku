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

/*
 * Step 13 D19: the compute IB check. On the MEC a nested (not chained) INDIRECT_BUFFER of a user IB runs with the
 * packet's PRIV and VMID: VMID 0 wrote the FB, PRIV wrote GCVM_CONTEXT15_PAGE_TABLE_BASE (haiku780, cmp-hostile 12
 * and 40), and a non-zero VMID stalls the MEC on RCIU_PRIV_VIOLATION, which L1 does not recover (0.3.0-22 bring-up);
 * the gfx PFP/ME refuse both (cmp-hostile-gfx 12, 40). So no user INDIRECT_BUFFER reaches the MEC: g3s_scan copies
 * each top-level IB once from the client's BOs into a kernel blob and follows its CHAINs (RADV's only use of the
 * packet on compute), appending each chained IB to the copy with the chain packet turned into a 4-dword NOP; the ring
 * then runs every flattened copy at the job's VMID, from kernel pages the client's VM maps read/exec only. Only the
 * copy is checked, so a client rewriting its IBs after SUBMIT changes nothing (no TOCTOU). Refused: type-0/1
 * packets, a packet past its IB's end, a non-chained INDIRECT_BUFFER (IB2: RADV uses it on gfx only),
 * INDIRECT_BUFFER_CONST and _PRIV, a chain with PRIV, a VMID, size 0, another count (COND_INDIRECT_BUFFER) or not
 * last in its IB, PRED_EXEC, a COND_EXEC whose skip does not end on a packet boundary or crosses a chain, DMA_DATA
 * with a register source or destination, COPY_DATA / WAIT_REG_MEM reading a register outside the SH, context and
 * user-config windows. Register writes are left to the CP's own filter (C5: it refuses the privileged ones).
 */
#define G3S_SCAN_MAX_DW		(64u * 1024)	/* dwords copied per compute job (256 KiB) */
#define G3S_SCAN_MAX_IBS	256		/* chained IBs per job */

struct g3s_blob {
	uint32 ndw;			/* dwords in dw; each flattened top-level IB at an 8-dword (32-byte) boundary */
	uint32 cap;			/* dwords allocated */
	uint32 top[G3S_MAX_IBS];	/* each top-level IB's flattened copy: its index in dw, */
	uint32 len[G3S_MAX_IBS];	/* its dwords */
	uint32 dw[];
};

struct g3s_refusal {
	uint64 va;			/* the IB holding the packet (48-bit) */
	uint32 off, hdr;		/* the packet's dword offset in it, its header */
	const char* why;
};

/* the client's dwords [va48, va48 + 4 ndw) inside one executable BO mapping (the BO's kernel view), NULL: not */
typedef const uint32* (*g3s_fetch)(void* ctx, uint64 va48, uint32 ndw);

/* r's IBs (copied in by g3s_copy) into *out (malloc'd; the caller frees it). B_NOT_ALLOWED: refused, *why says
 * where; B_BAD_VALUE: a top-level IB not fetchable; B_NO_MEMORY */
status_t g3s_scan(g3s_fetch f, void* ctx, const struct g3s_req* r, struct g3s_blob** out, struct g3s_refusal* why);

#endif	/* RDCN_GPU3D_SUBMIT_H */
