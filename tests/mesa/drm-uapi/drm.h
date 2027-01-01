/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Stand-in for Mesa's drm-uapi/drm.h in tests/host_mesa_sync.c: the syncobj flags, same values.
 */
#ifndef RDCN_HOST_DRM_H
#define RDCN_HOST_DRM_H
#define DRM_SYNCOBJ_CREATE_SIGNALED		(1 << 0)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL		(1 << 0)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT	(1 << 1)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE	(1 << 2)
#define DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED	(1 << 0)
#endif
