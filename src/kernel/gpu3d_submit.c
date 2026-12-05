/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Phase 3.4 step 7: the SUBMIT validator (gpu3d_submit.h). Each check names its 7.4 row. The AMDGPU_IB_FLAG
 * values are those of Linux amdgpu_drm.h (65e4fd94, MIT).
 */
#include "gpu3d_submit.h"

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
