/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * hdcn_os.h on Haiku: the only place the shim's names meet Haiku (plan P1c
 * 4.1). Allocations above 64 KiB get their own area (struct dc is 3 MB,
 * dc_state 405 KB), smaller ones come from the kernel heap.
 */
#include "host.h"
#include "hdcn_os.h"

#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BIG_ALLOC	(64 * 1024)
#define HDR		64		/* keeps 64-byte alignment for the caller */
#define MAGIC_HEAP	0x68656170u
#define MAGIC_AREA	0x61726561u

struct alloc_hdr {
	uint32 magic;
	area_id area;
	size_t size;
};

static int32 sWarnCount, sAllocCount, sAreaCount, sRegWaitTimeouts;
static int sDebugLog;			/* HDCN_DEBUG messages off by default */

void*
hdcn_alloc(size_t size, int zero)
{
	struct alloc_hdr* h;
	if (size > ((size_t)1 << 30))
		return NULL;
	if (size + HDR > BIG_ALLOC) {
		void* addr;
		size_t n = (size + HDR + B_PAGE_SIZE - 1) & ~(size_t)(B_PAGE_SIZE - 1);
		area_id a = create_area("radeon_dcn dc", &addr, B_ANY_KERNEL_ADDRESS, n,
			B_FULL_LOCK, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
		if (a < 0)
			return NULL;
		h = addr;
		h->magic = MAGIC_AREA;
		h->area = a;
		atomic_add(&sAreaCount, 1);
	} else {
		h = memalign(HDR, size + HDR);
		if (h == NULL)
			return NULL;
		h->magic = MAGIC_HEAP;
		h->area = -1;
	}
	h->size = size;
	atomic_add(&sAllocCount, 1);
	if (zero)
		memset((uint8*)h + HDR, 0, size);
	return (uint8*)h + HDR;
}

void
hdcn_free(void* p)
{
	if (p == NULL)
		return;
	struct alloc_hdr* h = (struct alloc_hdr*)((uint8*)p - HDR);
	atomic_add(&sAllocCount, -1);
	if (h->magic == MAGIC_AREA) {
		h->magic = 0;
		atomic_add(&sAreaCount, -1);
		delete_area(h->area);
	} else if (h->magic == MAGIC_HEAP) {
		h->magic = 0;
		free(h);
	} else
		hdcn_warn(__FILE__, __LINE__, "hdcn_free of a pointer not from hdcn_alloc");
}

void*
hdcn_realloc(void* p, size_t size)
{
	if (p == NULL)
		return hdcn_alloc(size, 0);
	struct alloc_hdr* h = (struct alloc_hdr*)((uint8*)p - HDR);
	void* n = hdcn_alloc(size, 0);
	if (n == NULL)
		return NULL;
	memcpy(n, p, h->size < size ? h->size : size);
	hdcn_free(p);
	return n;
}

void
hdcn_udelay(uint32_t us)
{
	spin(us);
}

void
hdcn_sleep_us(uint64_t us)
{
	if (hdcn_fpu_depth() > 0)
		hdcn_warn(__FILE__, __LINE__, "sleep inside a DC_FP_START section");
	snooze(us);
}

uint64_t
hdcn_now_ns(void)
{
	return (uint64_t)system_time() * 1000;
}

void
hdcn_vlog(int level, const char* fmt, va_list ap)
{
	static const char* const kLevel[] = { "E", "W", "I", "D" };
	char line[256];
	if (level >= HDCN_DEBUG && !sDebugLog)
		return;
	vsnprintf(line, sizeof(line), fmt, ap);
	if (strncmp(line, "REG_WAIT timeout", 16) == 0)	/* generic_reg_wait, dc_helper.c */
		atomic_add(&sRegWaitTimeouts, 1);
	size_t n = strlen(line);
	report("dc[%s] %s%s", kLevel[level & 3], line, n == 0 || line[n - 1] != '\n' ? "\n" : "");
}

void
hdcn_log(int level, const char* fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	hdcn_vlog(level, fmt, ap);
	va_end(ap);
}

void
hdcn_warn(const char* file, int line, const char* what)
{
	int32 n = atomic_add(&sWarnCount, 1);
	if (n < 200)
		report("dc WARN #%d %s:%d %s\n", (int)n + 1, file, line, what);
}

uint32_t
hdcn_warn_count(void)
{
	return (uint32_t)atomic_get(&sWarnCount);
}

void
hdcn_alloc_counts(uint32_t* blocks, uint32_t* areas)
{
	*blocks = (uint32_t)atomic_get(&sAllocCount);
	*areas = (uint32_t)atomic_get(&sAreaCount);
}

uint32
hdcn_regwait_timeouts(void)
{
	return (uint32)atomic_get(&sRegWaitTimeouts);
}
