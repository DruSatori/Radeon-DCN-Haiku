/*
 * Copyright 2026 Druware
 * SPDX-License-Identifier: MIT
 *
 * Contexts and submission: ac_drm_cs_* over GPU3D_CONTEXT_* and GPU3D_SUBMIT
 * (docs/3D-KERNEL-INTERFACE.md 3.3, 4.2). The amdgpu CS chunks are translated into one gpu3d submit:
 * IB chunks -> one GPU3D_AMDGPU_CHUNK_IB array, FENCE -> USER_FENCE, BO_HANDLES -> bos[],
 * SYNCOBJ_IN/OUT and SYNCOBJ_TIMELINE_WAIT/SIGNAL -> waits[]/signals[]; the reply's point is the
 * sequence number, on the (context, engine, ring) queue timeline that cs_query_fence_status waits on.
 *
 * Haiku extension: an IB chunk with ib_bytes 0 names the engine and ring and adds no IB, so a submit
 * whose IB chunks are all empty is a gpu3d dependency job (waits, then signals; no sync_file needed).
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpu3d_client.h"
#include "drm-uapi/drm.h"
#include "util/os_misc.h"

int
ac_drm_cs_ctx_create2(ac_drm_device *dev, uint32_t priority, uint32_t *ctx_id)
{
   const char *override = os_get_option("AMD_PRIORITY");
   if (override && sscanf(override, "%i", &priority) == 1)
      printf("amdgpu: context priority changed to %i\n", priority);

   int32_t p = (int32_t)priority;
   struct gpu3d_context_create c = {
      .priority = p >= AMDGPU_CTX_PRIORITY_VERY_HIGH ? GPU3D_PRIORITY_REALTIME
                  : p >= AMDGPU_CTX_PRIORITY_HIGH    ? GPU3D_PRIORITY_HIGH
                  : p > AMDGPU_CTX_PRIORITY_LOW      ? GPU3D_PRIORITY_NORMAL
                                                     : GPU3D_PRIORITY_LOW,
   };
   int r = gpu3d_ioctl(dev->fd, GPU3D_CONTEXT_CREATE, &c, sizeof(c));
   if (!r)
      *ctx_id = (uint32_t)c.handle;
   return r;
}

int
ac_drm_cs_ctx_free(ac_drm_device *dev, uint32_t ctx_id)
{
   /* its queue timelines go with it */
   pthread_mutex_lock(&dev->lock);
   for (unsigned i = 0; i < dev->qf_count;) {
      if (dev->qf[i].ctx == ctx_id)
         dev->qf[i] = dev->qf[--dev->qf_count];
      else
         i++;
   }
   pthread_mutex_unlock(&dev->lock);
   struct gpu3d_context_destroy d = { (int32_t)ctx_id, 0 };
   return gpu3d_ioctl(dev->fd, GPU3D_CONTEXT_DESTROY, &d, sizeof(d));
}

int
ac_drm_cs_query_reset_state2(ac_drm_device *dev, uint32_t ctx_id, uint64_t *flags)
{
   if (!ctx_id)
      return gpu3d_set_errno(-EINVAL);
   struct gpu3d_context_query_state q = { .context = (int32_t)ctx_id };
   int r = gpu3d_ioctl(dev->fd, GPU3D_CONTEXT_QUERY_STATE, &q, sizeof(q));
   if (!r)
      *flags = (q.flags & (GPU3D_CTX_LOST | GPU3D_CTX_RESET) ? AMDGPU_CTX_QUERY2_FLAGS_RESET : 0) |
               (q.flags & GPU3D_CTX_GUILTY ? AMDGPU_CTX_QUERY2_FLAGS_GUILTY : 0) |
               (q.flags & GPU3D_CTX_VRAM_LOST ? AMDGPU_CTX_QUERY2_FLAGS_VRAMLOST : 0);
   return r;
}

/* the queue timeline of (ctx, ip, ring): from the cache, else CONTEXT_GET_FENCE */
static int
queue_fence(ac_drm_device *dev, uint32_t ctx, uint32_t ip, uint32_t ring, int32_t *fence)
{
   int r = 0;
   pthread_mutex_lock(&dev->lock);
   unsigned i = 0;
   while (i < dev->qf_count && (dev->qf[i].ctx != ctx || dev->qf[i].ip != ip || dev->qf[i].ring != ring))
      i++;
   if (i < dev->qf_count)
      *fence = dev->qf[i].fence;
   else {
      struct gpu3d_context_get_fence g = { .context = (int32_t)ctx, .engine = ip, .ring = ring };
      r = gpu3d_ioctl(dev->fd, GPU3D_CONTEXT_GET_FENCE, &g, sizeof(g));
      if (!r) {
         *fence = g.fence;
         if (dev->qf_count < AC_HAIKU_MAX_QUEUE_FENCES)
            dev->qf[dev->qf_count++] = (struct ac_haiku_queue_fence){ ctx, ip, ring, g.fence };
      }
   }
   pthread_mutex_unlock(&dev->lock);
   return r;
}

static void
queue_fence_remember(ac_drm_device *dev, uint32_t ctx, uint32_t ip, uint32_t ring, int32_t fence)
{
   pthread_mutex_lock(&dev->lock);
   unsigned i = 0;
   while (i < dev->qf_count && (dev->qf[i].ctx != ctx || dev->qf[i].ip != ip || dev->qf[i].ring != ring))
      i++;
   if (i < dev->qf_count)
      dev->qf[i].fence = fence;	/* the kernel re-creates a destroyed queue fence with a new handle */
   else if (dev->qf_count < AC_HAIKU_MAX_QUEUE_FENCES)
      dev->qf[dev->qf_count++] = (struct ac_haiku_queue_fence){ ctx, ip, ring, fence };
   pthread_mutex_unlock(&dev->lock);
}

int
ac_drm_cs_query_fence_status(ac_drm_device *dev, uint32_t ctx_id, uint32_t ip_type, uint32_t ip_instance,
                             uint32_t ring, uint64_t fence_seq_no, uint64_t timeout_ns, uint64_t flags,
                             uint32_t *expired)
{
   if (!fence_seq_no) {
      *expired = true;
      return 0;
   }
   *expired = false;
   if (ip_instance)
      return gpu3d_set_errno(-EINVAL);
   int32_t fence;
   int r = queue_fence(dev, ctx_id, ip_type, ring, &fence);
   if (r)
      return r;
   struct gpu3d_fence_wait w = {
      .handles = (uintptr_t)&fence,
      .points = (uintptr_t)&fence_seq_no,
      .count = 1,
      .abs_timeout_ns = flags & AMDGPU_QUERY_FENCE_TIMEOUT_IS_ABSOLUTE
                           ? (timeout_ns > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)timeout_ns)
                           : gpu3d_abs_timeout(timeout_ns),
   };
   r = gpu3d_ioctl(dev->fd, GPU3D_FENCE_WAIT, &w, sizeof(w));
   if (r == -ETIME)	/* as WAIT_CS: a timeout is success, not expired */
      return 0;
   if (!r)
      *expired = true;
   return r;
}

void
ac_drm_cs_chunk_fence_info_to_data(uint32_t bo_handle, uint64_t offset, struct drm_amdgpu_cs_chunk_data *data)
{
   data->fence_data.handle = bo_handle;
   data->fence_data.offset = offset * sizeof(uint64_t);
}

/* appends n sync points of a SYNCOBJ_* chunk; sem: drm_amdgpu_cs_chunk_sem (binary), else
 * drm_amdgpu_cs_chunk_syncobj */
static int
add_syncobjs(ac_drm_device *dev, const struct drm_amdgpu_cs_chunk *c, bool sem, bool wait,
             struct gpu3d_sync_point *out, uint32_t *count, uint32_t max)
{
   unsigned size = sem ? sizeof(struct drm_amdgpu_cs_chunk_sem) : sizeof(struct drm_amdgpu_cs_chunk_syncobj);
   unsigned n = c->length_dw * 4 / size;
   for (unsigned i = 0; i < n; i++) {
      uint32_t handle;
      uint64_t point = 0;
      uint32_t flags = 0;
      if (sem) {
         handle = ((const struct drm_amdgpu_cs_chunk_sem *)(uintptr_t)c->chunk_data)[i].handle;
      } else {
         const struct drm_amdgpu_cs_chunk_syncobj *s =
            &((const struct drm_amdgpu_cs_chunk_syncobj *)(uintptr_t)c->chunk_data)[i];
         handle = s->handle;
         point = s->point;
         if (wait && (s->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT))
            flags = GPU3D_SYNC_WAIT_FOR_SUBMIT;
      }
      int32_t fence;
      int r = ac_haiku_sync_fence(dev, handle, point, &fence);
      if (r)
         return r;
      /* one timeline signalled at several points in one submit (Linux takes it, the kernel refuses a fence
       * twice): the highest point stands for all, as a timeline wait is for "at least" */
      uint32_t k = 0;
      while (!wait && k < *count && out[k].fence != fence)
         k++;
      if (!wait && k < *count) {
         out[k].point = MAX2(out[k].point, point);
         continue;
      }
      if (*count == max)
         return -EINVAL;
      out[(*count)++] = (struct gpu3d_sync_point){ fence, flags, point };
   }
   return 0;
}

int
ac_drm_cs_submit_raw2(ac_drm_device *dev, uint32_t ctx_id, uint32_t bo_list_handle, int num_chunks,
                      struct drm_amdgpu_cs_chunk *chunks, uint64_t *seq_no)
{
   const uint32_t max_sync = dev->info.max_sync_points;
   struct gpu3d_amdgpu_ib ibs[16];
   struct gpu3d_amdgpu_user_fence uf;
   struct gpu3d_bo_ref *bos = NULL;
   struct gpu3d_sync_point *waits = calloc(max_sync, sizeof(*waits));
   struct gpu3d_sync_point *signals = calloc(max_sync, sizeof(*signals));
   struct gpu3d_submit s = { .context = (int32_t)ctx_id };
   uint32_t n_ib = 0, n_ib_chunks = 0;
   bool have_fence = false;
   int r = 0;

   if (waits == NULL || signals == NULL) {
      r = -ENOMEM;
      goto out;
   }
   if (bo_list_handle) {	/* kernel BO lists are not offered; BO_HANDLES chunks are */
      r = -EINVAL;
      goto out;
   }

   for (int i = 0; i < num_chunks && !r; i++) {
      const struct drm_amdgpu_cs_chunk *c = &chunks[i];
      switch (c->chunk_id) {
      case AMDGPU_CHUNK_ID_IB: {
         const struct drm_amdgpu_cs_chunk_ib *ib = (const void *)(uintptr_t)c->chunk_data;
         if (n_ib_chunks++ == 0) {
            s.engine = ib->ip_type;
            s.ring = ib->ring;
         } else if (ib->ip_type != s.engine || ib->ring != s.ring) {
            r = -EINVAL;
            break;
         }
         if (ib->ip_instance) {
            r = -EINVAL;
            break;
         }
         if (ib->ib_bytes == 0)
            break;
         if (n_ib == sizeof(ibs) / sizeof(ibs[0])) {
            r = -EINVAL;
            break;
         }
         ibs[n_ib++] = (struct gpu3d_amdgpu_ib){ ib->va_start, ib->ib_bytes, ib->flags };
         break;
      }
      case AMDGPU_CHUNK_ID_FENCE: {
         const struct drm_amdgpu_cs_chunk_fence *f = (const void *)(uintptr_t)c->chunk_data;
         uf = (struct gpu3d_amdgpu_user_fence){ (int32_t)f->handle, 0, f->offset };
         have_fence = true;
         break;
      }
      case AMDGPU_CHUNK_ID_BO_HANDLES: {
         const struct drm_amdgpu_bo_list_in *l = (const void *)(uintptr_t)c->chunk_data;
         if (bos != NULL || l->bo_info_size < sizeof(struct drm_amdgpu_bo_list_entry)) {
            r = -EINVAL;
            break;
         }
         bos = calloc(l->bo_number ? l->bo_number : 1, sizeof(*bos));
         if (bos == NULL) {
            r = -ENOMEM;
            break;
         }
         const uint8_t *e = (const uint8_t *)(uintptr_t)l->bo_info_ptr;
         for (uint32_t k = 0; k < l->bo_number; k++, e += l->bo_info_size) {
            const struct drm_amdgpu_bo_list_entry *be = (const void *)e;
            bos[k] = (struct gpu3d_bo_ref){ (int32_t)be->bo_handle, GPU3D_BO_USE_READ | GPU3D_BO_USE_WRITE };
         }
         s.bo_count = l->bo_number;
         break;
      }
      case AMDGPU_CHUNK_ID_SYNCOBJ_IN:
         r = add_syncobjs(dev, c, true, true, waits, &s.wait_count, max_sync);
         break;
      case AMDGPU_CHUNK_ID_SYNCOBJ_OUT:
         r = add_syncobjs(dev, c, true, false, signals, &s.signal_count, max_sync);
         break;
      case AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_WAIT:
         r = add_syncobjs(dev, c, false, true, waits, &s.wait_count, max_sync);
         break;
      case AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL:
         r = add_syncobjs(dev, c, false, false, signals, &s.signal_count, max_sync);
         break;
      default:	/* DEPENDENCIES, CP_GFX_SHADOW, ...: not offered */
         r = -EINVAL;
         break;
      }
   }
   if (!r && n_ib_chunks == 0)
      r = -EINVAL;
   if (r)
      goto out;

   struct gpu3d_chunk gc[2];
   if (n_ib) {
      gc[s.chunk_count++] = (struct gpu3d_chunk){ GPU3D_AMDGPU_CHUNK_IB, 0, (uintptr_t)ibs, n_ib * sizeof(ibs[0]) };
      if (have_fence)
         gc[s.chunk_count++] = (struct gpu3d_chunk){ GPU3D_AMDGPU_CHUNK_USER_FENCE, 0, (uintptr_t)&uf, sizeof(uf) };
   }
   s.chunks = (uintptr_t)gc;
   s.bos = (uintptr_t)bos;
   s.waits = (uintptr_t)waits;
   s.signals = (uintptr_t)signals;

   /* a binary semaphore waited and signalled in one submit (Vulkan allows it, the kernel refuses a binary
    * fence as both, 3D-KERNEL-INTERFACE 7.4 row 8): the waits go first in a dependency job on the same
    * in-order (context, engine, ring) queue, and the job keeps only its signals */
   bool split = false;
   for (uint32_t i = 0; i < s.signal_count && !split; i++)
      for (uint32_t k = 0; k < s.wait_count && !split; k++)
         split = signals[i].point == 0 && signals[i].fence == waits[k].fence;
   if (split) {
      struct gpu3d_submit d = { .context = s.context, .engine = s.engine, .ring = s.ring,
                                .waits = s.waits, .wait_count = s.wait_count };
      r = gpu3d_ioctl(dev->fd, GPU3D_SUBMIT, &d, sizeof(d));
      if (r)
         goto out;
      s.wait_count = 0;
   }
   r = gpu3d_ioctl(dev->fd, GPU3D_SUBMIT, &s, sizeof(s));
   if (!r) {
      queue_fence_remember(dev, ctx_id, s.engine, s.ring, s.queue_fence);
      if (seq_no)
         *seq_no = s.point;
   }

out:
   free(bos);
   free(waits);
   free(signals);
   return gpu3d_set_errno(r);
}
