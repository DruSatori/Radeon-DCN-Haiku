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

#endif	/* RDCN_GPU3D_RING_H */
