/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * DC_FP_START/END for Haiku (plan P1c 5.2). Haiku saves the full FPU state
 * on every kernel-mode interrupt and xmm registers are caller-saved, so a
 * kernel thread may use SSE between these calls without disabling
 * preemption. What Haiku does not do is reset MXCSR/x87 CW on entry, so the
 * outermost begin loads the default control words and the outermost end
 * restores the caller's. Only the DC worker thread calls DC, so the depth
 * is a plain counter. Every misuse is logged and counted (hdcn_warn).
 * Built with -mgeneral-regs-only like the rest of the backend: the control
 * words are moved by inline asm through memory only.
 */
#include <hdcn_linux.h>
#include "amdgpu_dm/dc_fpu.h"

#define MXCSR_DEFAULT	0x1f80u	/* all exceptions masked, round to nearest */
#define X87_CW_DEFAULT	0x037fu	/* fninit value */

static int sDepth;
static uint32_t sSavedMxcsr;
static uint16_t sSavedCw;
static uint32_t sSites;		/* outermost begins, for the P1c.1c site report */

int hdcn_fpu_depth(void)
{
	return sDepth;
}

void dc_fpu_begin(const char *function_name, const int line)
{
	if (!hdcn_on_dc_worker())
		hdcn_warn(function_name, line, "dc_fpu_begin off the DC worker thread");
	if (sDepth++ == 0) {
		uint32_t mx = MXCSR_DEFAULT;
		uint16_t cw = X87_CW_DEFAULT;

		__asm__ __volatile__("stmxcsr %0" : "=m"(sSavedMxcsr));
		__asm__ __volatile__("fnstcw %0" : "=m"(sSavedCw));
		__asm__ __volatile__("ldmxcsr %0" : : "m"(mx));
		__asm__ __volatile__("fldcw %0" : : "m"(cw));
		sSites++;
	}
}

void dc_fpu_end(const char *function_name, const int line)
{
	if (sDepth <= 0) {
		hdcn_warn(function_name, line, "dc_fpu_end without dc_fpu_begin");
		sDepth = 0;
		return;
	}
	if (--sDepth == 0) {
		__asm__ __volatile__("ldmxcsr %0" : : "m"(sSavedMxcsr));
		__asm__ __volatile__("fldcw %0" : : "m"(sSavedCw));
	}
}

bool dc_is_fp_enabled(void)
{
	return sDepth > 0;
}

void dc_assert_fp_enabled(void)
{
	if (sDepth <= 0 || !hdcn_on_dc_worker())
		hdcn_warn(__FILE__, __LINE__, "dc_assert_fp_enabled: not in an FPU section on the worker");
}
