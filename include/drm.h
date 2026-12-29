/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Stand-in for Linux include/uapi/drm/drm.h, which the vendored
 * upstream/linux/include/uapi/drm/amdgpu_drm.h includes as "drm.h" (3D-KERNEL-INTERFACE D2):
 * only the fixed-width types its structs use. Its ioctl-number macros (DRM_IOW, DRM_COMMAND_BASE)
 * stay undefined; nothing here expands them.
 */
#ifndef _DRM_H_
#define _DRM_H_

typedef __UINT8_TYPE__ __u8;
typedef __UINT16_TYPE__ __u16;
typedef __UINT32_TYPE__ __u32;
typedef __UINT64_TYPE__ __u64;
typedef __INT32_TYPE__ __s32;
typedef __INT64_TYPE__ __s64;

#endif
