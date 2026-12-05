/*
 * Copyright 2026 Druware
 * SPDX-License-Identifier: MIT
 *
 * Buffer objects over GPU3D_BO_* (docs/3D-KERNEL-INTERFACE.md 3.3 and 4.1). ac_drm_bo.abo points at
 * a struct amdgpu_bo holding the gpu3d handle (RADV's "kms handle") and the CPU mapping, which is
 * counted like libdrm's amdgpu_bo_cpu_map.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "gpu3d_client.h"
#include "util/u_math.h"

/* AMDGPU_GEM_CREATE_* the kernel has no use for: VRAM is always cleared and wiped, all of it is CPU
 * visible, and a contiguous placement is a request Linux does not guarantee either */
#define IGNORED_FLAGS (AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED | AMDGPU_GEM_CREATE_VRAM_CLEARED | \
                       AMDGPU_GEM_CREATE_VRAM_CONTIGUOUS | AMDGPU_GEM_CREATE_VRAM_WIPE_ON_RELEASE)

int
ac_drm_bo_alloc(ac_drm_device *dev, struct amdgpu_bo_alloc_request *req, ac_drm_bo *bo)
{
   uint32_t domains = 0, flags = 0;
   if (req->preferred_heap & AMDGPU_GEM_DOMAIN_VRAM)
      domains |= GPU3D_DOMAIN_DEVICE;
   if (req->preferred_heap & (AMDGPU_GEM_DOMAIN_GTT | AMDGPU_GEM_DOMAIN_CPU))
      domains |= GPU3D_DOMAIN_SYSTEM;
   if (!domains || (req->preferred_heap & ~(uint32_t)(AMDGPU_GEM_DOMAIN_VRAM | AMDGPU_GEM_DOMAIN_GTT |
                                                       AMDGPU_GEM_DOMAIN_CPU)))
      return gpu3d_set_errno(-EINVAL);	/* GDS, GWS, OA, doorbell */

   uint64_t f = req->flags & ~(uint64_t)IGNORED_FLAGS;
   static const struct { uint64_t amdgpu; uint32_t gpu3d; } kFlags[] = {
      { AMDGPU_GEM_CREATE_NO_CPU_ACCESS, GPU3D_BO_NO_CPU_ACCESS },
      { AMDGPU_GEM_CREATE_CPU_GTT_USWC, GPU3D_BO_CPU_WC },
      { AMDGPU_GEM_CREATE_VM_ALWAYS_VALID, GPU3D_AMDGPU_BO_VM_ALWAYS_VALID },
      { AMDGPU_GEM_CREATE_EXPLICIT_SYNC, GPU3D_AMDGPU_BO_EXPLICIT_SYNC },
      { AMDGPU_GEM_CREATE_DISCARDABLE, GPU3D_AMDGPU_BO_DISCARDABLE },
      { AMDGPU_GEM_CREATE_COHERENT | AMDGPU_GEM_CREATE_UNCACHED, GPU3D_AMDGPU_BO_COHERENT },
   };
   for (unsigned i = 0; i < sizeof(kFlags) / sizeof(kFlags[0]); i++) {
      if (f & kFlags[i].amdgpu) {
         flags |= kFlags[i].gpu3d;
         f &= ~kFlags[i].amdgpu;
      }
   }
   if (f)	/* ENCRYPTED, PREEMPTIBLE, CP_MQD_GFX9, EXT_COHERENT, GFX12_DCC, ... */
      return gpu3d_set_errno(-EINVAL);

   struct amdgpu_bo *b = calloc(1, sizeof(*b));
   if (b == NULL)
      return gpu3d_set_errno(-ENOMEM);
   struct gpu3d_bo_create a = {
      .size = req->alloc_size,
      /* gpu3d wants 0 or a power of two of at least a page */
      .alignment = req->phys_alignment > dev->info.page_size ? util_next_power_of_two64(req->phys_alignment) : 0,
      .domains = domains,
      .flags = flags,
   };
   int r = gpu3d_ioctl(dev->fd, GPU3D_BO_CREATE, &a, sizeof(a));
   if (r) {
      free(b);
      return r;
   }
   b->dev = dev;
   b->handle = a.handle;
   b->size = a.size;
   pthread_mutex_init(&b->lock, NULL);
   bo->abo = b;
   return 0;
}

int
ac_drm_bo_free(ac_drm_device *dev, ac_drm_bo bo)
{
   struct amdgpu_bo *b = bo.abo;
   if (b->cpu != NULL) {
      struct gpu3d_bo_unmap u = { b->handle, 0 };
      gpu3d_ioctl(dev->fd, GPU3D_BO_UNMAP, &u, sizeof(u));
   }
   struct gpu3d_bo_close c = { b->handle, 0 };
   int r = gpu3d_ioctl(dev->fd, GPU3D_BO_CLOSE, &c, sizeof(c));
   pthread_mutex_destroy(&b->lock);
   free(b);
   return r;
}

int
ac_drm_bo_cpu_map(ac_drm_device *dev, ac_drm_bo bo, void **cpu)
{
   struct amdgpu_bo *b = bo.abo;
   int r = 0;
   pthread_mutex_lock(&b->lock);
   if (b->cpu == NULL) {
      struct gpu3d_bo_map m = { .handle = b->handle };
      r = gpu3d_ioctl(dev->fd, GPU3D_BO_MAP, &m, sizeof(m));
      if (!r)
         b->cpu = (void *)(uintptr_t)m.address;
   }
   if (!r) {
      b->cpu_map_count++;
      *cpu = b->cpu;
   }
   pthread_mutex_unlock(&b->lock);
   return r;
}

int
ac_drm_bo_cpu_unmap(ac_drm_device *dev, ac_drm_bo bo)
{
   struct amdgpu_bo *b = bo.abo;
   int r = 0;
   pthread_mutex_lock(&b->lock);
   if (b->cpu_map_count == 0)
      r = gpu3d_set_errno(-EINVAL);
   else if (--b->cpu_map_count == 0) {
      struct gpu3d_bo_unmap u = { b->handle, 0 };
      r = gpu3d_ioctl(dev->fd, GPU3D_BO_UNMAP, &u, sizeof(u));
      b->cpu = NULL;
   }
   pthread_mutex_unlock(&b->lock);
   return r;
}

int
ac_drm_bo_wait_for_idle(ac_drm_device *dev, ac_drm_bo bo, uint64_t timeout_ns, bool *busy)
{
   struct amdgpu_bo *b = bo.abo;
   struct gpu3d_bo_wait_idle w = {
      .handle = b->handle,
      .flags = GPU3D_CPU_ACCESS_READ | GPU3D_CPU_ACCESS_WRITE,
      .abs_timeout_ns = gpu3d_abs_timeout(timeout_ns),
   };
   int r = gpu3d_ioctl(dev->fd, GPU3D_BO_WAIT_IDLE, &w, sizeof(w));
   if (r == -ETIME)	/* as GEM_WAIT_IDLE: a timeout is success with busy set */
      r = 0;
   if (!r)
      *busy = w.busy;
   return r;
}

int
ac_drm_bo_export(ac_drm_device *dev, ac_drm_bo bo, enum amdgpu_bo_handle_type type, uint32_t *shared_handle)
{
   switch (type) {
   case amdgpu_bo_handle_type_kms:
   case amdgpu_bo_handle_type_kms_noimport:
      *shared_handle = ((struct amdgpu_bo *)bo.abo)->handle;
      return 0;
   default:	/* no flink names and no dma-buf fds on Haiku (D5) */
      return gpu3d_set_errno(-ENOSYS);
   }
}

static int
bo_metadata(ac_drm_device *dev, struct gpu3d_amdgpu_bo_metadata *m)
{
   return gpu3d_ioctl(dev->fd, GPU3D_AMDGPU_BO_METADATA, m, sizeof(*m));
}

int
ac_drm_bo_set_metadata(ac_drm_device *dev, uint32_t bo_handle, struct amdgpu_bo_metadata *info)
{
   struct gpu3d_amdgpu_bo_metadata m = {
      .bo = (int32_t)bo_handle,
      .op = 1,
      .flags = info->flags,
      .tiling_info = info->tiling_info,
      .size_bytes = info->size_metadata,
   };
   if (info->size_metadata > sizeof(m.data))
      return gpu3d_set_errno(-EINVAL);
   memcpy(m.data, info->umd_metadata, info->size_metadata);
   return bo_metadata(dev, &m);
}

int
ac_drm_bo_query_info(ac_drm_device *dev, uint32_t bo_handle, struct amdgpu_bo_info *info)
{
   if (!bo_handle)
      return gpu3d_set_errno(-EINVAL);
   struct gpu3d_amdgpu_bo_metadata m = { .bo = (int32_t)bo_handle, .op = 2 };
   int r = bo_metadata(dev, &m);
   if (r)
      return r;
   if (m.size_bytes > sizeof(info->metadata.umd_metadata))
      return gpu3d_set_errno(-EINVAL);
   struct gpu3d_bo_query q = { .handle = (int32_t)bo_handle };
   r = gpu3d_ioctl(dev->fd, GPU3D_BO_QUERY, &q, sizeof(q));
   if (r)
      return r;

   memset(info, 0, sizeof(*info));
   info->alloc_size = q.size;
   info->preferred_heap = q.domain == GPU3D_DOMAIN_DEVICE ? AMDGPU_GEM_DOMAIN_VRAM : AMDGPU_GEM_DOMAIN_GTT;
   info->alloc_flags = (q.flags & GPU3D_BO_NO_CPU_ACCESS ? AMDGPU_GEM_CREATE_NO_CPU_ACCESS : 0) |
                       (q.flags & GPU3D_BO_CPU_WC ? AMDGPU_GEM_CREATE_CPU_GTT_USWC : 0) |
                       (q.flags & GPU3D_AMDGPU_BO_VM_ALWAYS_VALID ? AMDGPU_GEM_CREATE_VM_ALWAYS_VALID : 0) |
                       (q.flags & GPU3D_AMDGPU_BO_EXPLICIT_SYNC ? AMDGPU_GEM_CREATE_EXPLICIT_SYNC : 0);
   info->metadata.flags = m.flags;
   info->metadata.tiling_info = m.tiling_info;
   info->metadata.size_metadata = m.size_bytes;
   memcpy(info->metadata.umd_metadata, m.data, m.size_bytes);
   return 0;
}
