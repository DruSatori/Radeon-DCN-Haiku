/*
 * Copyright 2026 Druware
 * Copyright 2014 Advanced Micro Devices, Inc. (struct ac_haiku_vamgr follows libdrm's amdgpu_vamgr.c)
 * SPDX-License-Identifier: MIT
 *
 * Private header of the Haiku ac_drm_* backend (docs/3D-MESA-BACKEND-PLAN.md 2.1): the gpu3d client
 * helpers (gpu3d_client.c) and the objects behind the libdrm handle types of amdgpu.h.
 */
#ifndef GPU3D_CLIENT_H
#define GPU3D_CLIENT_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

#include "gpu3d_amdgpu.h"
#include "ac_linux_drm.h"
#include "util/list.h"
#include "util/u_sync_provider.h"

/* The DRM interface version Mesa is told (ac_gpu_info.c needs 3.x with x >= AC_AMDGPU_DRM_MINOR),
 * per GPU3D_AMDGPU_API_VERSION. A kernel version not in the table is refused. */
#define AC_HAIKU_DRM_MAJOR 3

/* gpu3d_client.c */
int gpu3d_errno(status_t st);
int gpu3d_errno_last(void);
int gpu3d_ioctl(int fd, uint32_t op, void *arg, size_t len);
int gpu3d_open_node(int user_fd, int *fd, dev_t *dev, ino_t *ino);
int64_t gpu3d_abs_timeout(uint64_t rel_ns);
int gpu3d_set_errno(int r);

/* ac_haiku_va.c: libdrm's amdgpu_vamgr, a first-fit hole list per range */
struct ac_haiku_vamgr {
   uint64_t va_max;
   uint64_t va_alignment;
   struct list_head holes;
   pthread_mutex_t lock;
};

struct amdgpu_va {
   uint64_t address;
   uint64_t size;
   struct ac_haiku_vamgr *mgr;
};

void ac_haiku_va_init(ac_drm_device *dev, bool prt_wa);
void ac_haiku_va_fini(ac_drm_device *dev);

/* ac_haiku_bo.c */
struct amdgpu_bo {
   ac_drm_device *dev;
   int32_t handle;
   uint64_t size;
   pthread_mutex_t lock;
   void *cpu;
   unsigned cpu_map_count;
};

/* ac_haiku_sync.c: DRM syncobjs are typeless (a binary or a timeline by use), gpu3d fences are
 * typed at FENCE_CREATE. A syncobj handle is a slot here; its kernel fence is created at the
 * first use that tells the type. */
enum ac_haiku_sync_type { SYNC_NONE, SYNC_BINARY, SYNC_TIMELINE };

struct ac_haiku_syncobj {
   int32_t fence;      /* kernel handle, 0 until typed */
   uint8_t type;       /* enum ac_haiku_sync_type */
   bool used;
};

struct util_sync_provider *ac_haiku_sync_provider_create(ac_drm_device *dev);
int ac_haiku_sync_fence(ac_drm_device *dev, uint32_t handle, uint64_t point, int32_t *fence);
void ac_haiku_sync_fini(ac_drm_device *dev);

/* the per (context, engine, ring) queue timeline, for cs_query_fence_status */
struct ac_haiku_queue_fence {
   uint32_t ctx, ip, ring;
   int32_t fence;
};

#define AC_HAIKU_MAX_QUEUE_FENCES 64

struct ac_drm_device {
   ac_drm_device *next;
   int refcount;              /* ac_drm_device_initialize calls on this node, plus provider clones */
   dev_t node_dev;
   ino_t node_ino;
   int fd;                    /* our own open file: the gpu3d client */
   uint32_t client_id;
   struct gpu3d_info info;
   struct drm_amdgpu_info_device dev_info;
   struct util_sync_provider *p;

   struct ac_haiku_vamgr vamgr_32, vamgr_low, vamgr_high_32, vamgr_high;
   uint32_t prt_wa_control_bit;

   pthread_mutex_t lock;      /* the syncobj table and the queue fence cache */
   struct ac_haiku_syncobj *sync;
   uint32_t sync_count;
   struct ac_haiku_queue_fence qf[AC_HAIKU_MAX_QUEUE_FENCES];
   unsigned qf_count;
};

void ac_haiku_device_ref(ac_drm_device *dev);
void ac_haiku_device_unref(ac_drm_device *dev);
int ac_haiku_info(ac_drm_device *dev, uint32_t query, uint32_t p0, uint32_t p1, uint32_t p2, uint32_t p3,
                  void *out, uint32_t size);

/* ac_haiku_query.c: the heaps Mesa is told add up to what one process can map. A kernel client gets at most
 * PT_CLIENT_MAX (512) GPU page tables (src/kernel/gpu3d_dev.c); gpu3d_vm.c writes 4 KiB PTEs only (no 2 MiB
 * PDE-as-PTE), so one last-level table maps 512 x 4 KiB = 2 MiB and a client maps less than 512 x 2 MiB = 1 GiB
 * (its root and directory tables count too). The heaps get 3/4 of it, VRAM 2/3 of that (512 MiB VRAM, 256 MiB
 * GTT); the other 256 MiB (128 tables) is for RADV's own BOs, the directories and partly filled tables. */
#define AC_HAIKU_HEAPS_MAX (512ull * 512 * 4096 * 3 / 4)
void ac_haiku_heap_caps(uint64_t *vram, uint64_t *gtt);

#endif
