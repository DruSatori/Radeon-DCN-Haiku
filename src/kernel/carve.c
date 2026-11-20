/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Carve-out sub-allocator for dm_helpers_allocate_gpu_mem (PMFW watermark
 * and DPM tables, dcn314_clk_mgr.c) and later DC buffers. 4 KiB pages,
 * first fit, one bitmap; the region is a fixed slice of the carve-out
 * mapping that P1b already checks against every DMCUB window.
 */
#include "host.h"

#include <string.h>

#define PAGE		4096
#define MAX_PAGES	512	/* 2 MiB max region */

static uint8* sBase;
static uint64 sMc;
static uint32 sPages;
static uint8 sUsed[MAX_PAGES];		/* 0 free, 1 used, 2 used + first page */
static uint32 sRunLen[MAX_PAGES];
static spinlock sLock = B_SPINLOCK_INITIALIZER;

void
carve_init(uint8* base, uint64 mc, size_t size)
{
	sBase = base;
	sMc = mc;
	sPages = size / PAGE < MAX_PAGES ? size / PAGE : MAX_PAGES;
	memset(sUsed, 0, sizeof(sUsed));
}

void*
host_carve_alloc(void* h, size_t size, size_t align, uint64* mc)
{
	uint32 n = (size + PAGE - 1) / PAGE;
	uint32 step = align > PAGE ? align / PAGE : 1;
	if (sBase == NULL || n == 0)
		return NULL;
	cpu_status cs = disable_interrupts();
	acquire_spinlock(&sLock);
	for (uint32 i = 0; i + n <= sPages; i += step) {
		uint32 j = 0;
		while (j < n && sUsed[i + j] == 0)
			j++;
		if (j == n) {
			memset(sUsed + i, 1, n);
			sUsed[i] = 2;
			sRunLen[i] = n;
			release_spinlock(&sLock);
			restore_interrupts(cs);
			*mc = sMc + (uint64)i * PAGE;
			return sBase + (size_t)i * PAGE;
		}
	}
	release_spinlock(&sLock);
	restore_interrupts(cs);
	return NULL;
}

void
host_carve_free(void* h, void* p)
{
	size_t off = (uint8*)p - sBase;
	uint32 i = off / PAGE;
	if (sBase == NULL || (uint8*)p < sBase || off % PAGE != 0 || i >= sPages
		|| sUsed[i] != 2) {
		report("carve: free of %p that was not allocated here\n", p);
		return;
	}
	cpu_status cs = disable_interrupts();
	acquire_spinlock(&sLock);
	memset(sUsed + i, 0, sRunLen[i]);
	release_spinlock(&sLock);
	restore_interrupts(cs);
}
