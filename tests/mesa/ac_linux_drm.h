/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Stand-in for Mesa's ac_linux_drm.h in tests/host_mesa_sync.c: what gpu3d_client.h and ac_haiku_sync.c use of it
 * and of Haiku's <OS.h>.
 */
#ifndef RDCN_HOST_AC_LINUX_DRM_H
#define RDCN_HOST_AC_LINUX_DRM_H
#include "dcn_backend.h"	/* status_t, bigtime_t */
typedef struct ac_drm_device ac_drm_device;
struct drm_amdgpu_info_device {
	uint32_t unused;
};
bigtime_t system_time(void);
status_t snooze(bigtime_t us);
#endif
