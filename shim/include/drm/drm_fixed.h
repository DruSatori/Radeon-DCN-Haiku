/*
 * Copyright 2009 Red Hat Inc.
 * Copyright 2026 Druware.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * The Q4 fixed-point helpers drm_dsc_helper.c uses (bpp in 1/16 units),
 * from Linux include/drm/drm_fixed.h.
 */
#ifndef HDCN_DRM_FIXED_H
#define HDCN_DRM_FIXED_H
#include <hdcn_linux.h>
static inline int fxp_q4_to_int(int v) { return v >> 4; }
static inline int fxp_q4_to_int_roundup(int v) { return (v + 0xf) >> 4; }
static inline int fxp_q4_to_frac(int v) { return v & 0xf; }
static inline int fxp_q4_from_int(int v) { return v << 4; }
#define FXP_Q4_FMT		"%d.%04d"
#define FXP_Q4_ARGS(v)		fxp_q4_to_int(v), (fxp_q4_to_frac(v) * 625)
#endif
