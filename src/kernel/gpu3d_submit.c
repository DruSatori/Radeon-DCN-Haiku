/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Phase 3.4 step 7: the SUBMIT validator (gpu3d_submit.h). Each check names its 7.4 row. The AMDGPU_IB_FLAG
 * values are those of Linux amdgpu_drm.h (65e4fd94, MIT).
 */
#include "gpu3d_submit.h"

#include <stdlib.h>
#include <string.h>

status_t
g3s_copy(const struct g3s_ops* o, struct g3s_req* r)
{
	const struct gpu3d_submit* s = &r->s;
	status_t st;
	/* row 1: reserved, flags, engine and ring (the context is checked in g3s_resolve) */
	if (s->reserved != 0 || (s->flags & ~GPU3D_SUBMIT_NONBLOCK) != 0 || s->ring != 0)
		return B_BAD_VALUE;
	if (s->engine != GPU3D_ENGINE_GFX && s->engine != GPU3D_ENGINE_DMA && s->engine != GPU3D_ENGINE_COMPUTE)
		return B_BAD_VALUE;	/* step 13: COMPUTE ring 0 (offered or not: g3s_resolve) */
	if (s->context < 0)	/* row 1: handles are >= 0 (whether it is live: g3s_resolve) */
		return B_BAD_VALUE;
	/* row 2: counts, then every array copied in once */
	if (s->chunk_count > G3S_MAX_CHUNKS || s->bo_count > G3S_MAX_BOS || s->wait_count > G3S_MAX_POINTS
		|| s->signal_count > G3S_MAX_POINTS)
		return B_BAD_VALUE;
	if ((st = o->copy(o->ctx, r->chunk, s->chunks, s->chunk_count * sizeof(r->chunk[0]))) != B_OK
		|| (st = o->copy(o->ctx, r->bo, s->bos, s->bo_count * sizeof(r->bo[0]))) != B_OK
		|| (st = o->copy(o->ctx, r->wait, s->waits, s->wait_count * sizeof(r->wait[0]))) != B_OK
		|| (st = o->copy(o->ctx, r->sig, s->signals, s->signal_count * sizeof(r->sig[0]))) != B_OK)
		return st;
	/* row 3: known types only (never skipped), each at most once, flags 0; rows 4-5: sizes */
	r->nib = 0;
	r->has_uf = false;
	bool seen_ib = false;
	for (uint32 i = 0; i < s->chunk_count; i++) {
		const struct gpu3d_chunk* c = &r->chunk[i];
		if (c->flags != 0)
			return B_BAD_VALUE;
		if (c->type == GPU3D_AMDGPU_CHUNK_IB) {
			if (seen_ib || c->size == 0 || c->size % sizeof(r->ib[0]) != 0
				|| c->size / sizeof(r->ib[0]) > G3S_MAX_IBS)
				return B_BAD_VALUE;
			seen_ib = true;
			r->nib = (uint32)(c->size / sizeof(r->ib[0]));
			if ((st = o->copy(o->ctx, r->ib, c->data, c->size)) != B_OK)
				return st;
		} else if (c->type == GPU3D_AMDGPU_CHUNK_USER_FENCE) {
			if (r->has_uf || c->size != sizeof(r->uf))
				return B_BAD_VALUE;
			r->has_uf = true;
			if ((st = o->copy(o->ctx, &r->uf, c->data, sizeof(r->uf))) != B_OK)
				return st;
		} else
			return B_BAD_VALUE;
	}
	/* row 4: each IB's alignment (the engine's ib_start_alignment), size and flags (its VA range in g3s_resolve) */
	uint64 align = s->engine == GPU3D_ENGINE_DMA ? G3S_DMA_IB_ALIGN : G3S_IB_ALIGN;
	for (uint32 i = 0; i < r->nib; i++) {
		const struct gpu3d_amdgpu_ib* b = &r->ib[i];
		if (b->va % align != 0 || b->size_bytes == 0 || b->size_bytes % 4 != 0
			|| b->size_bytes > G3S_IB_MAX || (b->flags & ~G3S_IB_FLAGS) != 0)
			return B_BAD_VALUE;
	}
	/* row 5: the user fence's own fields */
	if (r->has_uf && (r->uf.reserved != 0 || r->uf.offset % 8 != 0))
		return B_BAD_VALUE;
	/* rows 6-8: flags */
	for (uint32 i = 0; i < s->bo_count; i++)
		if ((r->bo[i].flags & ~(GPU3D_BO_USE_READ | GPU3D_BO_USE_WRITE)) != 0)
			return B_BAD_VALUE;
	for (uint32 i = 0; i < s->wait_count; i++)
		if ((r->wait[i].flags & ~GPU3D_SYNC_WAIT_FOR_SUBMIT) != 0)
			return B_BAD_VALUE;
	for (uint32 i = 0; i < s->signal_count; i++)
		if (r->sig[i].flags != 0)
			return B_BAD_VALUE;
	return B_OK;
}

/* the VM has a mapping of bo */
static bool
mapped(const struct gpu3d_vm* vm, const void* bo)
{
	for (uint32 i = 0; i < vm->n; i++)
		if (vm->map[i].bo == bo)
			return true;
	return false;
}

/* row 4: [va, va + size) canonical, inside the usable range, every byte in an executable BO mapping */
static status_t
ib_range(const struct gpu3d_vm* vm, uint64 va, uint32 size, uint64* va48)
{
	uint64 lo = va & ~0xfffull, end = va + size;
	if (end < va)
		return B_BAD_VALUE;
	status_t st = gpu3d_va_check(lo, ((end + 0xfff) & ~0xfffull) - lo, va48);
	if (st != B_OK)
		return st;
	*va48 += va - lo;
	for (uint64 a = *va48, e = *va48 + size; a < e; ) {
		const struct gpu3d_map* m = gpu3d_vm_find(vm, a);
		if (m == NULL || m->bo == NULL || (m->flags & GPU3D_AMDGPU_VM_PAGE_EXECUTABLE) == 0)
			return B_BAD_VALUE;
		a = m->va + m->size;
	}
	return B_OK;
}

status_t
g3s_resolve(const struct g3s_ops* o, const struct g3s_env* e, struct g3s_req* r)
{
	const struct gpu3d_submit* s = &r->s;
	/* row 1: the engine offered (step 10: a user SDMA IB's POLL_REGMEM VM_INVALIDATION writes
	 * GCVM_INVALIDATE_ENGn_REQ (U1, haiku780): exposure accepted as on Linux, D15; gpu3d_user_dma false turns DMA off), the 3D state, the context */
	if ((e->dma_off && s->engine == GPU3D_ENGINE_DMA) || (e->cmp_off && s->engine == GPU3D_ENGINE_COMPUTE))
		return B_UNSUPPORTED;	/* step 13: COMPUTE only with gpu3d_user_compute and its ring up (D19) */
	if (e->dead)
		return B_NOT_ALLOWED;
	if (!e->up)
		return B_UNSUPPORTED;
	if (e->no_ctx)
		return B_BAD_VALUE;
	if (e->lost)
		return B_CANCELED;
	/* row 4 */
	for (uint32 i = 0; i < r->nib; i++) {
		status_t st = ib_range(e->vm, r->ib[i].va, r->ib[i].size_bytes, &r->ib_va[i]);
		if (st != B_OK)
			return st;
	}
	/* row 5: the client's BO (every BO has a writable kernel mapping here), the slot inside it */
	r->uf_bo = NULL;
	if (r->has_uf) {
		uint64 size;
		r->uf_bo = o->bo(o->ctx, r->uf.bo, &size);
		if (r->uf_bo == NULL || r->uf.offset > size - 8 || size < 8)
			return B_BAD_VALUE;
	}
	/* row 6: handles of this client, duplicates collapsed, each mapped in the VM */
	r->nbos = 0;
	for (uint32 i = 0; i < s->bo_count; i++) {
		uint64 size;
		void* b = o->bo(o->ctx, r->bo[i].handle, &size);
		if (b == NULL || !mapped(e->vm, b))
			return B_BAD_VALUE;
		bool dup = false;
		for (uint32 k = 0; k < r->nbos && !dup; k++)
			dup = r->bos[k] == b;
		if (!dup)
			r->bos[r->nbos++] = b;
	}
	/* row 7: wait points */
	for (uint32 i = 0; i < s->wait_count; i++) {
		const struct gpu3d_sync_point* p = &r->wait[i];
		struct g3_fence* f = r->wf[i] = o->fence(o->ctx, p->fence);
		bool wfs = (p->flags & GPU3D_SYNC_WAIT_FOR_SUBMIT) != 0;
		if (f == NULL || (f->timeline ? p->point == 0 || (p->point > f->last_queued && !wfs)
				: p->point != 0 || (f->payload == NULL && !wfs)))
			return B_BAD_VALUE;
	}
	/* row 8: signal points strictly above everything queued, no fence twice; a fence both waited and
	 * signalled only with the wait below the signal (timeline; a binary one cannot satisfy that) */
	for (uint32 i = 0; i < s->signal_count; i++) {
		const struct gpu3d_sync_point* p = &r->sig[i];
		struct g3_fence* f = r->sf[i] = o->fence(o->ctx, p->fence);
		if (f == NULL || (f->timeline ? p->point <= f->last_queued : p->point != 0))
			return B_BAD_VALUE;
		for (uint32 k = 0; k < i; k++)
			if (r->sf[k] == f)
				return B_BAD_VALUE;
		for (uint32 k = 0; k < s->wait_count; k++)
			if (r->wf[k] == f && !(f->timeline && r->wait[k].point < p->point))
				return B_BAD_VALUE;
	}
	return B_OK;
}

/* ---- step 13 D19: the compute IB check (gpu3d_submit.h) ---- */

#define PKT3_NOP		0x10
#define PKT3_COND_EXEC		0x22
#define PKT3_PRED_EXEC		0x23
#define PKT3_IB_PRIV		0x32	/* INDIRECT_BUFFER_PRIV (GFX6 INDIRECT_BUFFER_SI) */
#define PKT3_IB_CONST		0x33
#define PKT3_WAIT_REG_MEM	0x3c
#define PKT3_IB			0x3f
#define PKT3_COPY_DATA		0x40
#define PKT3_DMA_DATA		0x50
#define SCAN_SKIPS		16	/* COND_EXEC skips open at once in one IB */

/* a register a user IB may read: the SH, context and user-config windows (SET_SH_REG / SET_CONTEXT_REG /
 * SET_UCONFIG_REG; perf counters, GDS_STRMOUT_*, SQ_THREAD_TRACE_* are user-config on GC 11), dword offsets */
static bool
reg_readable(uint32 reg)
{
	return (reg >= 0x2c00 && reg < 0x3000) || (reg >= 0xa000 && reg < 0xb000) || (reg >= 0xc000 && reg < 0x10000);
}

static status_t
refuse(struct g3s_refusal* w, uint64 va, uint32 off, uint32 hdr, const char* why)
{
	*w = (struct g3s_refusal){ va, off, hdr, why };
	return B_NOT_ALLOWED;
}

/* n more dwords in *bp (grown), at the next 8-dword boundary when align (padding: one-dword NOPs); *at their index;
 * B_NOT_ALLOWED past G3S_SCAN_MAX_DW */
static status_t
reserve(struct g3s_blob** bp, uint32 n, bool align, uint32* at)
{
	struct g3s_blob* b = *bp;
	uint32 a = align ? (b->ndw + 7) & ~7u : b->ndw;
	if (n > G3S_SCAN_MAX_DW || a > G3S_SCAN_MAX_DW - n)
		return B_NOT_ALLOWED;
	if (a + n > b->cap) {
		uint32 c = b->cap * 2 > a + n ? b->cap * 2 : a + n;
		c = c < G3S_SCAN_MAX_DW ? c : G3S_SCAN_MAX_DW;
		b = realloc(b, sizeof(*b) + c * sizeof(uint32));
		if (b == NULL)
			return B_NO_MEMORY;
		b->cap = c;
		*bp = b;
	}
	for (uint32 i = b->ndw; i < a; i++)
		b->dw[i] = 0xffff1000;
	b->ndw = a + n;
	*at = a;
	return B_OK;
}

/* one IB's n dwords, copied to b->dw[at]: checked; *next the VA and dwords of the IB its last packet chains to (0:
 * none), that packet now a NOP */
static status_t
scan_one(struct g3s_blob* b, uint32 at, uint64 va, uint32 n, uint64* next, uint32* nextn, struct g3s_refusal* w)
{
	uint32* d = b->dw + at;
	uint32 skip[SCAN_SKIPS], ns = 0;
	*next = 0;
	*nextn = 0;
	for (uint32 p = 0; p < n; ) {
		for (uint32 s = 0; s < ns; )
			if (skip[s] == p)
				skip[s] = skip[--ns];
			else if (skip[s] < p)
				return refuse(w, va, p, d[p], "a COND_EXEC skip ends inside a packet");
			else
				s++;
		uint32 h = d[p], op = h >> 8 & 0xff, cnt = h >> 16 & 0x3fff;
		if (h >> 30 == 2) {	/* type-2: one filler dword */
			p++;
			continue;
		}
		if (h >> 30 != 3)
			return refuse(w, va, p, h, "a type-0/1 packet (direct register write)");
		uint32 len = op == PKT3_NOP && cnt == 0x3fff ? 1 : cnt + 2;	/* 0xffff1000: a one-dword NOP */
		if (len > n - p)
			return refuse(w, va, p, h, "a packet running past the end of its IB");
		switch (op) {
			case PKT3_IB: {
				if (cnt != 2)	/* before dword 3 is read: a shorter packet may end the copy */
					return refuse(w, va, p, h, "INDIRECT_BUFFER with a count other than 2 (COND_INDIRECT_BUFFER)");
				uint32 ctl = d[p + 3];
				if ((ctl & 1u << 20) == 0)
					return refuse(w, va, p, h, "a nested INDIRECT_BUFFER (IB2; compute takes chains only)");
				if ((ctl & 1u << 31) != 0 || (ctl >> 24 & 0xf) != 0)
					return refuse(w, va, p, h, "a chained INDIRECT_BUFFER with PRIV or a VMID");
				if ((ctl & 0xfffff) == 0 || (d[p + 1] & 3) != 0)
					return refuse(w, va, p, h, "a chained INDIRECT_BUFFER of size 0 or not dword aligned");
				if (p + 4 != n)
					return refuse(w, va, p, h, "a chained INDIRECT_BUFFER not last in its IB");
				for (uint32 s = 0; s < ns; s++)
					if (skip[s] > p)
						return refuse(w, va, p, h, "a COND_EXEC skip across a chain");
				*next = (uint64)(d[p + 2] & 0xffff) << 32 | d[p + 1];
				*nextn = ctl & 0xfffff;
				d[p] = PKT3_NOP << 8 | 3u << 30 | 2u << 16;	/* the chained IB follows in the copy */
				d[p + 1] = d[p + 2] = d[p + 3] = 0;
				return B_OK;
			}
			case PKT3_IB_CONST:
			case PKT3_IB_PRIV:
				return refuse(w, va, p, h, "INDIRECT_BUFFER_CONST or INDIRECT_BUFFER_PRIV");
			case PKT3_PRED_EXEC:
				return refuse(w, va, p, h, "PRED_EXEC (its skip is not checked)");
			case PKT3_COND_EXEC:	/* GFX7+: addr lo, hi, 0, EXEC_COUNT (dwords after the packet) */
				if (cnt != 3 || d[p + 4] > 0x3fff)
					return refuse(w, va, p, h, "COND_EXEC not in its GFX7+ form");
				if (ns == SCAN_SKIPS)
					return refuse(w, va, p, h, "more than 16 COND_EXEC skips open");
				skip[ns++] = p + len + d[p + 4];
				break;
			case PKT3_DMA_DATA:	/* COMMAND (dword 6): SAS bit 26, DAS bit 27 */
				if (cnt != 5 || (d[p + 6] & 3u << 26) != 0)
					return refuse(w, va, p, h, "DMA_DATA not of 7 dwords, or with a register source or destination"
						" (SAS/DAS)");
				break;
			case PKT3_COPY_DATA:	/* SRC_SEL 0 (register) or 4 (perf counter): the register in dword 2 */
				if (cnt != 4 || (((d[p + 1] & 0xf) == 0 || (d[p + 1] & 0xf) == 4) && !reg_readable(d[p + 2])))
					return refuse(w, va, p, h, "COPY_DATA not of 6 dwords, or from a register outside the"
						" SH/context/user-config windows");
				break;
			case PKT3_WAIT_REG_MEM:	/* MEM_SPACE (bits 5:4) other than 1: the register in dword 2 */
				if (cnt != 5 || ((d[p + 1] >> 4 & 3) != 1 && !reg_readable(d[p + 2])))
					return refuse(w, va, p, h, "WAIT_REG_MEM not of 7 dwords, or on a register outside the"
						" SH/context/user-config windows");
				break;
		}
		p += len;
	}
	for (uint32 s = 0; s < ns; s++)
		if (skip[s] != n)
			return refuse(w, va, n, 0, "a COND_EXEC skip past the end of its IB");
	return B_OK;
}

status_t
g3s_scan(g3s_fetch f, void* ctx, const struct g3s_req* r, struct g3s_blob** out, struct g3s_refusal* w)
{
	struct g3s_blob* b = malloc(sizeof(*b) + 1024 * sizeof(uint32));
	status_t st = b != NULL ? B_OK : B_NO_MEMORY;
	if (b != NULL)
		*b = (struct g3s_blob){ .cap = 1024 };
	for (uint32 i = 0, chains = 0; i < r->nib && st == B_OK; i++) {	/* g3s_copy checked the sizes */
		uint64 va = r->ib[i].va & 0xffffffffffffull;
		uint32 n = r->ib[i].size_bytes / 4, at;
		b->len[i] = 0;
		for (bool first = true; n != 0; first = false) {	/* n: 0 once an IB does not chain */
			if (!first && ++chains > G3S_SCAN_MAX_IBS) {
				st = refuse(w, va, 0, 0, "more than 256 chained IBs");
				break;
			}
			const uint32* src = f(ctx, va, n);
			if (src == NULL) {
				st = first ? B_BAD_VALUE : refuse(w, va, 0, 0, "a chained IB outside an executable BO mapping");
				break;
			}
			if ((st = reserve(&b, n, first, &at)) != B_OK) {
				if (st == B_NOT_ALLOWED)
					st = refuse(w, va, 0, 0, "the job's IBs exceed 64 Ki dwords");
				break;
			}
			if (first)
				b->top[i] = at;
			b->len[i] += n;
			memcpy(b->dw + at, src, n * sizeof(uint32));	/* the one read of the client's memory */
			uint64 next;
			uint32 nn = 0;
			if ((st = scan_one(b, at, va, n, &next, &nn, w)) != B_OK)
				break;
			va = next;
			n = nn;
		}
	}
	if (st != B_OK) {
		free(b);
		b = NULL;
	}
	*out = b;
	return st;
}
