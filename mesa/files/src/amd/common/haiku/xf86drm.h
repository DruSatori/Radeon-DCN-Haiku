/*
 * Copyright 2026 Druware
 * SPDX-License-Identifier: MIT
 *
 * Haiku stand-in for libdrm's <xf86drm.h>, for the amd targets only: Mesa's no-op libdrm shim plus
 * the few calls ac_gpu_info.c and ac_surface.c make. Haiku has no DRM capabilities and no format
 * modifiers, so the caps fail and every modifier name is "unknown" (callers print and free it).
 */
#ifndef AC_HAIKU_XF86DRM_H
#define AC_HAIKU_XF86DRM_H

#include <string.h>

#include "util/libdrm.h"
#include "drm-uapi/drm.h"

static inline int
drmGetCap(int fd, uint64_t capability, uint64_t *value)
{
   return -EINVAL;
}

static inline char *
drmGetFormatModifierName(uint64_t modifier)
{
   return strdup("unknown");
}

#endif
