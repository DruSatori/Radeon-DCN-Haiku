/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 * Copyright Advanced Micro Devices, Inc. (the job frames follow Linux's gfx_v11_0.c, sdma_v6_0.c and nvd.h)
 *
 * gpu3d_ring.h. Packet fields from Linux nvd.h (PACKET3_RELEASE_MEM_DATA_SEL) and the frames of
 * gfx_v11_0_ring_emit_fence / sdma_v6_0_ring_emit_fence (65e4fd94, AMD MIT notice), re-expressed.
 */
#include "gpu3d_ring.h"

uint32
gpu3d_ring_space(const struct gpu3d_ring* r, uint64 rptr)
{
	return r->dwords - 1 - ((uint32)(r->wptr - rptr) & (r->dwords - 1));
}

void
gpu3d_ring_emit(struct gpu3d_ring* r, const uint32* p, uint32 n)
{
	for (uint32 i = 0; i < n; i++)
		r->buf[(r->wptr + i) & (r->dwords - 1)] = p[i];
	r->wptr += n;
}

bool
gpu3d_seq32_passed(uint32 fence, uint64 seq)
{
	return (int32)(fence - (uint32)seq) >= 0;
}

uint32
pm4_release_mem64(uint32* p, uint64 mc, uint64 seq, bool intr)
{
	uint32 n = pm4_release_mem(p, mc, (uint32)seq, intr);
	p[2] = (p[2] & ~(7u << 29)) | 2u << 29;	/* DATA_SEL(2): seq lo, hi */
	p[6] = (uint32)(seq >> 32);
	return n;
}

uint32
gpu3d_gfx_job(uint32* p, uint64 wptr, uint64 ib_mc, uint32 ib_dw, uint64 fence_mc, uint64 seq)
{
	uint32 n = pm4_ib(p, ib_mc, ib_dw);
	n += pm4_release_mem64(p + n, fence_mc, seq, false);
	return n + pm4_pad(p + n, (uint32)wptr + n);
}

uint32
gpu3d_sdma_job(uint32* p, uint64 wptr, uint64 ib_mc, uint32 ib_dw, uint64 fence_mc, uint64 seq)
{
	uint32 n = sdma_ib(p, (uint32)wptr, ib_mc, ib_dw);
	n += sdma_fence(p + n, fence_mc, (uint32)seq);
	return n + sdma_pad(p + n, (uint32)wptr + n);
}

uint32
gpu3d_gfx_kjob(uint32* p, uint64 wptr, uint64 mc, uint32 v, uint64 fence_mc, uint64 seq, bool intr)
{
	uint32 n = pm4_write_data(p, mc, v);
	n += pm4_release_mem64(p + n, fence_mc, seq, intr);
	return n + pm4_pad(p + n, (uint32)wptr + n);
}

#define PACKET3(op, n)	(0xc0000000u | (uint32)(n) << 16 | (uint32)(op) << 8)

/* WAIT_REG_MEM (0x3c), function 3 (equal), engine PFP (gfx) or ME (step 13: the compute ring, usepfp 0): mem
 * (memory, poll 4) or the write-and-wait of two registers (operation 1, poll 0x20), gfx_v11_0_wait_reg_mem */
static uint32
wait_reg_mem(uint32* p, bool mem, uint32 a0, uint32 a1, uint32 ref, uint32 mask, bool pfp)
{
	p[0] = PACKET3(0x3c, 5);
	p[1] = 3 | (mem ? 1u << 4 : 1u << 6) | (pfp ? 1u << 8 : 0);
	p[2] = a0;
	p[3] = a1;
	p[4] = ref;
	p[5] = mask;
	p[6] = mem ? 4 : 0x20;
	return 7;
}

static uint32
wreg(uint32* p, uint32 dword, uint32 v, bool pfp)	/* gfx_v11_0_ring_emit_wreg: WRITE_DATA ENGINE_SEL 1 (gfx), WR_CONFIRM */
{
	p[0] = PACKET3(0x37, 3);
	p[1] = (pfp ? 1u << 30 : 0) | 1u << 20;
	p[2] = dword;
	p[3] = 0;
	p[4] = v;
	return 5;
}

uint32
gpu3d_vmid_restore_ib(uint32* p)
{
	uint32 n = 0;
	static const uint32 kReg[2][2] = { { SH_MEM_CONFIG / 4, GFX_SH_MEM_CONFIG }, { SH_MEM_BASES / 4, GFX_SH_MEM_BASES } };
	for (int i = 0; i < 2; i++) {	/* WRITE_DATA DST_SEL 0 (register), ENGINE_SEL ME, WR_CONFIRM */
		p[n++] = PACKET3(0x37, 3);
		p[n++] = 1u << 20;
		p[n++] = kReg[i][0];
		p[n++] = 0;
		p[n++] = kReg[i][1];
	}
	return n;
}

/* step 13 C5: the MEC, like SDMA 6.0 (sdma_ib), takes an IB VA at or above 0x800000000000 only sign-extended from
 * bit 47 (amdgpu_gmc_sign_extend); the bare 48-bit form stops the HQD with CP_HQD_ERROR SUA_ERROR (haiku780: the
 * restore IB at GPU3D_RESTORE_VA). gfx takes either and is left as it was */
static uint64
cmp_va(uint64 va, bool pfp)
{
	return !pfp && (va & 1ull << 47) != 0 ? va | 0xffff000000000000ull : va;
}

/* gfx (pfp) or compute (step 13): the compute flavour as gfx_v11_0_ring_funcs_compute emits it: engine ME in
 * WAIT_REG_MEM and WRITE_DATA, no PFP_SYNC_ME, its own invalidate engine, INDIRECT_BUFFER_VALID in each IB */
static uint32
vmjob(uint32* p, uint64 wptr, const struct gpu3d_vmjob* j, uint64 fence_mc, uint64 prev_seq, uint64 seq, bool pfp)
{
	uint32 n = 0, eng = pfp ? 0 : GPU3D_CMP_INV_ENG;
	if (j == NULL) {	/* a compute dependency job: the fence only */
		n = pm4_release_mem64(p, fence_mc, seq, true);
		return n + pm4_pad(p + n, (uint32)wptr + n);
	}
	if (j->pt_base != 0) {
		n += wait_reg_mem(p + n, true, (uint32)fence_mc, (uint32)(fence_mc >> 32), (uint32)prev_seq, ~0u, pfp);
		n += wreg(p + n, GCVM_CONTEXT0_PT_BASE_LO32 / 4 + 2 * j->vmid, (uint32)j->pt_base, pfp);
		n += wreg(p + n, GCVM_CONTEXT0_PT_BASE_HI32 / 4 + 2 * j->vmid, (uint32)(j->pt_base >> 32), pfp);
		/* gfxhub_v3_0_get_invalidate_req(vmid, 0) */
		n += wait_reg_mem(p + n, false, GCVM_INVALIDATE_ENG0_REQ / 4 + eng, GCVM_INVALIDATE_ENG0_ACK / 4 + eng,
			1u << j->vmid | 0x1fu << 19, 1u << j->vmid, pfp);
		if (pfp) {
			p[n++] = PACKET3(0x42, 0);	/* PFP_SYNC_ME */
			p[n++] = 0;
		}
	}
	/* gfx_v11_0_emit_mem_sync (gfx_v11_0.c:6905-6926): ACQUIRE_MEM over everything, GCR_CNTL GL2_INV |
	 * GL2_WB | GLM_INV | GLM_WB | GL1_INV | GLV_INV | GLK_INV | GLI_INV, as Linux emits it for every
	 * kernel IB (AMDGPU_IB_FLAG_EMIT_MEM_SYNC, amdgpu_ib.c:76-78, 223-224): the IB and the data the CPU
	 * wrote are fetched through GL2 (MTYPE NC caches), never from lines of an earlier use */
	static const uint32 kAcquire[8] = { PACKET3(0x58, 6), 0, 0xffffffff, 0xffffff, 0, 0, 0xa, 0xc3b1 };
	for (uint32 i = 0; i < 8; i++)
		p[n++] = kAcquire[i];
	/* step 7: the RLC's SPM DMA follows the job's VMID (gfx_v11_0_update_spm_vmid, which Linux runs for
	 * every newly grabbed VMID, amdgpu_vm.c:879): user IBs may program the RLC_SPM ring (hostile suite),
	 * and with RLC_SPM_VMID 0 its samples would be written through VMID 0, the FB aperture */
	n += wreg(p + n, RLC_SPM_MC_CNTL / 4, j->vmid, pfp);
	uint32 valid = pfp ? 0 : 1u << 23;	/* gfx_v11_0_ring_emit_ib_compute: INDIRECT_BUFFER_VALID */
	if (j->restore_va != 0) {	/* gpu3d_vmid_restore_ib, at the job's VMID */
		n += pm4_ib(p + n, cmp_va(j->restore_va, pfp), GPU3D_RESTORE_DW);
		p[n - 1] |= j->vmid << 24 | valid;
	}
	for (uint32 i = 0; i < j->nib; i++) {
		n += pm4_ib(p + n, cmp_va(j->ib_va[i], pfp), j->ib_dw[i]);
		p[n - 1] |= j->vmid << 24 | valid;
	}
	n += pm4_release_mem64(p + n, fence_mc, seq, true);
	return n + pm4_pad(p + n, (uint32)wptr + n);
}

uint32
gpu3d_gfx_vmjob(uint32* p, uint64 wptr, const struct gpu3d_vmjob* j, uint64 fence_mc, uint64 prev_seq,
	uint64 seq)
{
	return vmjob(p, wptr, j, fence_mc, prev_seq, seq, true);
}

uint32
gpu3d_cmp_vmjob(uint32* p, uint64 wptr, const struct gpu3d_vmjob* j, uint64 fence_mc, uint64 prev_seq,
	uint64 seq)
{
	return vmjob(p, wptr, j, fence_mc, prev_seq, seq, false);
}

uint32
gpu3d_sdma_vmjob(uint32* p, uint64 wptr, const struct gpu3d_vmjob* j, uint64 fence_mc, uint64 prev_seq,
	uint64 seq)
{
	uint32 n = 0;
	if (j != NULL && j->pt_base != 0) {
		/* pipeline sync: POLL_REGMEM (8), FUNC 3 (equal), MEM_POLL; retry 0xfff, interval 4 */
		p[n++] = 8 | 3u << 28 | 1u << 31;
		p[n++] = (uint32)fence_mc & ~3u;
		p[n++] = (uint32)(fence_mc >> 32);
		p[n++] = (uint32)prev_seq;
		p[n++] = ~0u;
		p[n++] = 0xfffu << 16 | 4;
		/* SRBM_WRITE (14), BYTE_EN 0xf: the PT base of the VMID (dword register offsets) */
		static const uint32 kReg[2] = { GCVM_CONTEXT0_PT_BASE_LO32 / 4, GCVM_CONTEXT0_PT_BASE_HI32 / 4 };
		for (int i = 0; i < 2; i++) {
			p[n++] = 14 | 0xfu << 28;
			p[n++] = kReg[i] + 2 * j->vmid;
			p[n++] = i == 0 ? (uint32)j->pt_base : (uint32)(j->pt_base >> 32);
		}
		/* POLL_REGMEM SUB_OP VM_INVALIDATION (4), GFX_ENG_ID, MM_ENG_ID 0x1f (none): gfxhub_v3_0_get_invalidate_req */
		p[n++] = 8 | 4u << 8 | (uint32)GPU3D_SDMA_INV_ENG << 16 | 0x1fu << 24;
		p[n++] = 1u << j->vmid | 0x1fu << 19;
		p[n++] = ~0u;
		p[n++] = 1u << j->vmid | 0x1fu << 16;
	}
	if (j != NULL && j->nib > 0) {
		/* GCR_REQ (17): GL2_INV | GL2_WB | GLM_INV | GL1_INV | GLV_INV | GLK_INV | GLI_INV(1), whole range */
		const uint32 gcr = 1u << 14 | 1u << 15 | 1u << 5 | 1u << 9 | 1u << 8 | 1u << 7 | 1u;
		p[n++] = 17;
		p[n++] = 0;
		p[n++] = (gcr & 0xffff) << 16;
		p[n++] = gcr >> 16;
		p[n++] = 0;
		for (uint32 i = 0; i < j->nib; i++) {
			n += sdma_ib(p + n, (uint32)wptr + n, j->ib_va[i], j->ib_dw[i]);
			p[n - 6] |= (j->vmid & 0xf) << 16;	/* SDMA_PKT_INDIRECT_HEADER_VMID */
		}
	}
	n += sdma_fence(p + n, fence_mc, (uint32)seq);
	n += sdma_trap(p + n);
	return n + sdma_pad(p + n, (uint32)wptr + n);
}
