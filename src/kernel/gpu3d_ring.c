/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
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
