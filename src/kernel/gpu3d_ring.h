/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Phase 3.4 step 3 (docs/3D-KERNEL-INTERFACE.md 6.4, 8): a live kernel ring (CP gfx ring 0, SDMA0
 * queue 0) after the bring-up: emit into the ring memory, the free space against the engine's
 * read pointer, the job frames of the run-time test, the 64-bit RELEASE_MEM fence and the
 * wrap-safe compare for 32-bit fences. Portable C (no clock, no register access): gfx.c kicks
 * the engines through host_run_wr32 and waits with a bound; the host self-test runs this code.
 */
#ifndef RDCN_GPU3D_RING_H
#define RDCN_GPU3D_RING_H

#include "gfx_ring.h"

struct gpu3d_ring {
	volatile uint32* buf;	/* the ring memory (CPU view) */
	uint32 dwords;		/* ring size, a power of two */
	uint64 wptr;		/* dwords, monotonic (both engines take 64-bit write pointers) */
	uint64 seq;		/* the last sequence number emitted on the ring */
};

/* dwords a commit may take with the engine at rptr (dwords, any wrap: the write-backs hold it
 * modulo the ring or monotonic); one dword always stays free, so wptr == rptr means empty */
uint32 gpu3d_ring_space(const struct gpu3d_ring* r, uint64 rptr);
/* n dwords of p at wptr, wrapping at the ring size; wptr += n */
void gpu3d_ring_emit(struct gpu3d_ring* r, const uint32* p, uint32 n);
/* a 32-bit fence (the low half of a sequence) has reached seq; valid while fewer than 2^31
 * sequence numbers are outstanding */
bool gpu3d_seq32_passed(uint32 fence, uint64 seq);
/* RELEASE_MEM with DATA_SEL 2: the whole 64-bit seq at mc (8-byte aligned); 8 dwords */
uint32 pm4_release_mem64(uint32* p, uint64 mc, uint64 seq, bool intr);
/* one gfx job for a ring at wptr: INDIRECT_BUFFER (VMID 0), RELEASE_MEM64 seq to fence_mc
 * (no interrupt), the commit pad to 256 dwords; returns the dwords (<= 256) */
uint32 gpu3d_gfx_job(uint32* p, uint64 wptr, uint64 ib_mc, uint32 ib_dw, uint64 fence_mc, uint64 seq);
/* one SDMA job: INDIRECT (VMID 0), FENCE of the low 32 bits of seq, the commit pad to 16 dwords;
 * returns the dwords (<= 32) */
uint32 gpu3d_sdma_job(uint32* p, uint64 wptr, uint64 ib_mc, uint32 ib_dw, uint64 fence_mc, uint64 seq);
/* steps 4-5, a kernel job (no SUBMIT yet): WRITE_DATA v to mc in the ring itself, RELEASE_MEM64 seq
 * to fence_mc (intr: INT_SEL 2, the CP EOP interrupt), the commit pad; returns the dwords (<= 256) */
uint32 gpu3d_gfx_kjob(uint32* p, uint64 wptr, uint64 mc, uint32 v, uint64 fence_mc, uint64 seq, bool intr);

/* step 6 (spec 6.3, 6.4; Linux's gfx_v11_0_ring_emit_vm_flush / gmc_v11_0_emit_flush_gpu_tlb,
 * gmc_v11_0.c:355-400): a job running IBs in a client VM. With pt_base (the root table's
 * PA | VALID, amdgpu_gmc_pd_addr): the pipeline sync (WAIT_REG_MEM until the 64-bit fence's low dword
 * equals prev_seq, the job before), WRITE_DATA of GCVM_CONTEXTn_PAGE_TABLE_BASE_ADDR_LO32/HI32, the
 * write-and-wait of invalidate engine 0 (REQ = 1 << vmid | the L2 PTE/PDE0-2 and L1 bits, until ACK
 * has 1 << vmid), PFP_SYNC_ME. Then ACQUIRE_MEM (the caches, as Linux's kernel IBs), per IB (step 7:
 * up to GPU3D_VMJOB_IBS) INDIRECT_BUFFER(ib_va, ib_dw | vmid << 24), RELEASE_MEM64 seq to fence_mc
 * (INT_SEL 2), the commit pad; returns the dwords (<= 256: 26 + 8 + 5 + 4 + 4 * 16 + 8 before the pad,
 * step 7 adding the RLC_SPM_MC_CNTL write and the restore IB) */
#define GPU3D_VMJOB_IBS	16
struct gpu3d_vmjob {
	uint32 vmid;		/* 1-15 */
	uint64 pt_base;		/* 0: no bind/flush */
	uint64 restore_va;	/* step 7: the VMID-restore IB (GPU3D_RESTORE_DW) in the client's VM, before the
				 * IBs at the VMID; 0: none */
	uint32 nib;		/* 1..GPU3D_VMJOB_IBS */
	uint64 ib_va[GPU3D_VMJOB_IBS];	/* 48-bit, dword aligned */
	uint32 ib_dw[GPU3D_VMJOB_IBS];
};
uint32 gpu3d_gfx_vmjob(uint32* p, uint64 wptr, const struct gpu3d_vmjob* j, uint64 fence_mc, uint64 prev_seq,
	uint64 seq);
/* step 13 C2: the same job on the MEC compute ring (ME1 pipe 0 queue 0) as gfx_v11_0_ring_funcs_compute emits it:
 * WAIT_REG_MEM and WRITE_DATA on engine ME (no PFP), no PFP_SYNC_ME, the flush on invalidate engine
 * GPU3D_CMP_INV_ENG, INDIRECT_BUFFER_VALID (bit 23) in every IB (gfx_v11_0_ring_emit_ib_compute), IB VAs at or
 * above bit 47 sign-extended (step 13 C5: the MEC needs the canonical form); j NULL: a dependency job (the fence
 * only). Returns the dwords (<= 256) */
uint32 gpu3d_cmp_vmjob(uint32* p, uint64 wptr, const struct gpu3d_vmjob* j, uint64 fence_mc, uint64 prev_seq,
	uint64 seq);
/* step 10 (Linux's sdma_v6_0_ring_emit_pipeline_sync / _vm_flush / _mem_sync / _ib / _fence, sdma_v6_0.c:
 * 270-394, 1130-1215): a job of j on SDMA0 queue 0 at ring position wptr. With pt_base: POLL_REGMEM until the
 * 32-bit fence at fence_mc equals prev_seq (the job before), SRBM_WRITE of GCVM_CONTEXTn_PAGE_TABLE_BASE_ADDR_LO32/
 * HI32, the VM_INVALIDATION packet on invalidate engine GPU3D_SDMA_INV_ENG (REQ = 1 << vmid | the L2/L1 bits,
 * wait for ACK 1 << vmid). With IBs: GCR_REQ (GL2/GLM/GL1/GLV/GLK/GLI invalidate, GL2 write-back), each IB an
 * INDIRECT with the VMID (PRIV 0: a user IB). Always FENCE of the low 32 bits of seq and TRAP. j NULL or nib 0:
 * no IB (a dependency job). restore_va is ignored (no CP bank on this engine). Returns the dwords (<= 256). */
uint32 gpu3d_sdma_vmjob(uint32* p, uint64 wptr, const struct gpu3d_vmjob* j, uint64 fence_mc, uint64 prev_seq,
	uint64 seq);
/* step 7 (U1): the per-VMID registers a user IB can change for its own VMID (the hostile suite: WRITE_DATA
 * to SH_MEM_CONFIG retires and lands in the bank of the IB's VMID; a write from the ring lands in VMID
 * 0's, and a GRBM_GFX_CNTL select from the ring does not redirect it). So the driver's values, as
 * gfx_v11_0_constants_init programs every VMID (gfx_v11_0.c:2258-2271), are written by an IB that runs
 * at the job's VMID before the client's IBs: WRITE_DATA SH_MEM_CONFIG, WRITE_DATA SH_MEM_BASES. The IB
 * sits in a kernel page mapped read/exec in every submitting client's VM at GPU3D_RESTORE_VA, inside the
 * reserved top no VA_OP can reach. Returns GPU3D_RESTORE_DW. */
#define GPU3D_RESTORE_DW	10
uint32 gpu3d_vmid_restore_ib(uint32* p);

#endif	/* RDCN_GPU3D_RING_H */
