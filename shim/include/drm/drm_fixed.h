/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * The Q4 fixed-point helpers drm_dsc_helper.c uses (bpp in 1/16 units).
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
