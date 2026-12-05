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

#endif	/* RDCN_GPU3D_HEAP_H */
