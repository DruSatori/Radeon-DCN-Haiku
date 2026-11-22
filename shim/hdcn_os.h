/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * hdcn_os.h: the only interface between the Linux-shaped world (DC, the
 * shim headers, dm-lite) and Haiku (plan P1c 4.1, "two-world rule").
 * Plain C with <stddef.h>/<stdint.h>/<stdarg.h> types only, so it can be
 * included from both sides. Implemented in src/kernel/shim_impl.c (Haiku
 * side), except hdcn_fpu_depth() (backend/dc/fpu.c).
 */
#ifndef HDCN_OS_H
#define HDCN_OS_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { HDCN_ERR = 0, HDCN_WARN = 1, HDCN_INFO = 2, HDCN_DEBUG = 3 };

/* allocations above 64 KiB are backed by their own area (plan 3.3 size note) */
void* hdcn_alloc(size_t size, int zero);
void* hdcn_realloc(void* p, size_t size);
void hdcn_free(void* p);

void hdcn_udelay(uint32_t us);			/* busy wait */
void hdcn_sleep_us(uint64_t us);		/* may block; logs if in an FPU section */
uint64_t hdcn_now_ns(void);

void hdcn_vlog(int level, const char* fmt, va_list ap);
void hdcn_log(int level, const char* fmt, ...)
	__attribute__((format(printf, 2, 3)));
/* WARN_ON/ASSERT/BUG_ON that fired: logged and counted, never silent */
void hdcn_warn(const char* file, int line, const char* what);
uint32_t hdcn_warn_count(void);
/* live hdcn_alloc blocks, and those backed by their own area (leak check per cycle) */
void hdcn_alloc_counts(uint32_t* blocks, uint32_t* areas);

int hdcn_fpu_depth(void);
/* nonzero when called on the DC worker thread (src/kernel/worker.c) */
int hdcn_on_dc_worker(void);

#ifdef __cplusplus
}
#endif

#endif
