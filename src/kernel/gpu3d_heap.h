/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Phase 3.4 step 5 (docs/3D-KERNEL-INTERFACE.md 6.1, D7): the 3D heap's page allocator, portable C
 * (gpu3d_dev.c under the gpu3d lock; the host self-test's fuzz). One bit per 4 KiB page, first fit.
 * shortcut: a run is always physically contiguous (no scatter fallback), because Haiku clones a
 * device area as one physical range (vm.cpp vm_clone_area, CACHE_TYPE_DEVICE); a fragmented heap
 * refuses a big BO that the free total would hold. Upgrade with per-run kernel areas when eviction or
 * the per-client VM (step 6) needs it.
 */
#ifndef RDCN_GPU3D_HEAP_H
#define RDCN_GPU3D_HEAP_H

#include "dcn_backend.h"

struct gpu3d_heap {
	uint64* bits;	/* 1 = used */
	uint32 pages, used;
};

/* false: no memory */
bool gpu3d_heap_init(struct gpu3d_heap* h, uint32 pages);
void gpu3d_heap_fini(struct gpu3d_heap* h);
/* n contiguous pages at the first page index that is a multiple of align (a power of two); -1 */
int64 gpu3d_heap_alloc(struct gpu3d_heap* h, uint32 n, uint32 align);
/* false (and nothing freed) unless [first, first + n) is wholly allocated */
bool gpu3d_heap_free(struct gpu3d_heap* h, uint32 first, uint32 n);

/*
 * Step 8, review K2: per-client byte caps over every reference a client keeps on a BO (handle, VM mapping,
 * unfinished job, deferred release), not over handles only: a mapping or a job keeps a BO alive after
 * BO_CLOSE. Each object carries a list of (owner, references); an owner's first reference charges size to
 * *used, its last one returns it. Under the caller's lock.
 */
struct g3_charge {
	struct g3_charge* next;
	const void* owner;
	int32 n;
};
/* one more reference of owner: a first one is refused when *used + size > cap (UINT64_MAX: no cap) or
 * without memory (false) */
bool g3_charge_get(struct g3_charge** list, const void* owner, uint64 size, uint64* used, uint64 cap);
/* one reference of owner less; the last returns the charge. An owner without a charge: no-op */
void g3_charge_put(struct g3_charge** list, const void* owner, uint64 size, uint64* used);

/* size more on top of used stays within cap; no size wraps it */
bool g3_fits(uint64 used, uint64 size, uint64 cap);

/*
 * The page-table pool's cap (gpu3d_dev.c pt_alloc): own[page] is the owner (a team, > 0) of each used page of h, 0
 * when free, so an owner's count covers all its clients, the freed ones that still hold pages included.
 */
/* one page for owner; -1: none free, or owner has max */
int64 g3_pool_get(struct gpu3d_heap* h, int32* own, int32 owner, uint32 max);
void g3_pool_put(struct gpu3d_heap* h, int32* own, uint32 page);

/*
 * A per-client handle table's slots (gpu3d_dev.c's BO and fence handles, under the caller's lock): the lowest
 * free one first, in O(1) by two levels of bits instead of a scan of the table (which slowed every new handle
 * as a client neared the limit).
 */
#define G3_SLOTS	4096	/* = 64 x 64: one summary word */
struct g3_slots {
	uint64 full;			/* bit w: used[w] is all ones */
	uint64 used[G3_SLOTS / 64];
};
/* the lowest free slot, now used; -1: all G3_SLOTS are */
int32 g3_slot_get(struct g3_slots* s);
void g3_slot_put(struct g3_slots* s, uint32 i);

#endif	/* RDCN_GPU3D_HEAP_H */
