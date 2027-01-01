/*
 * Copyright 2026 Druware
 * SPDX-License-Identifier: MIT
 *
 * The Haiku util_sync_provider over the gpu3d fences (docs/3D-KERNEL-INTERFACE.md 3.3 and 3.5), and the
 * ac_drm_cs_*syncobj* calls that go through it as on Linux.
 *
 * A DRM syncobj has no type: one object serves as a binary semaphore (point 0) or a timeline. A gpu3d
 * fence is created as one or the other. So a syncobj handle here is a slot in a per-client table and
 * its kernel fence is created at the first use that shows the type: point 0 -> binary, a point ->
 * timeline. A later use of the other kind is -EINVAL. Created SIGNALED means binary at once.
 * No sync_file and no fd form exist on Haiku: those four ops are NULL.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "gpu3d_client.h"
#include "drm-uapi/drm.h"
#include "util/macros.h"

#define MAX_POINTS 256	/* the kernel's per-call limit */

struct haiku_provider {
   struct util_sync_provider base;
   ac_drm_device *dev;
};

static ac_drm_device *
pdev(struct util_sync_provider *p)
{
   return ((struct haiku_provider *)p)->dev;
}

static int
fence_create(ac_drm_device *dev, uint32_t flags, int32_t *fence)
{
   struct gpu3d_fence_create c = { .flags = flags };
   int r = gpu3d_ioctl(dev->fd, GPU3D_FENCE_CREATE, &c, sizeof(c));
   if (!r)
      *fence = c.handle;
   return r;
}

/* the slot of handle, its kernel fence created for the type point implies; with create false an
 * untyped slot gives fence 0. dev->lock held. */
static int
resolve(ac_drm_device *dev, uint32_t handle, uint64_t point, bool create, int32_t *fence)
{
   if (handle == 0 || handle > dev->sync_count || !dev->sync[handle - 1].used)
      return -EINVAL;
   struct ac_haiku_syncobj *s = &dev->sync[handle - 1];
   if (s->type == SYNC_NONE && create) {
      int r = fence_create(dev, point ? GPU3D_FENCE_TIMELINE : 0, &s->fence);
      if (r)
         return r;
      s->type = point ? SYNC_TIMELINE : SYNC_BINARY;
   }
   if (s->type == SYNC_BINARY && point)
      return -EINVAL;
   *fence = s->fence;
   return 0;
}

int
ac_haiku_sync_fence(ac_drm_device *dev, uint32_t handle, uint64_t point, int32_t *fence)
{
   pthread_mutex_lock(&dev->lock);
   int r = resolve(dev, handle, point, true, fence);
   pthread_mutex_unlock(&dev->lock);
   return gpu3d_set_errno(r);
}

/* handles[i] at points[i] (NULL: all 0) as kernel fences; untyped ones stay 0 unless create */
static int
resolve_many(ac_drm_device *dev, const uint32_t *handles, const uint64_t *points, uint32_t n, bool create,
             int32_t *fences)
{
   if (n > MAX_POINTS)
      return -EINVAL;
   int r = 0;
   pthread_mutex_lock(&dev->lock);
   for (uint32_t i = 0; i < n && !r; i++)
      r = resolve(dev, handles[i], points ? points[i] : 0, create, &fences[i]);
   pthread_mutex_unlock(&dev->lock);
   return r;
}

static int
sync_create(struct util_sync_provider *p, uint32_t flags, uint32_t *handle)
{
   ac_drm_device *dev = pdev(p);
   if (flags & ~(uint32_t)DRM_SYNCOBJ_CREATE_SIGNALED)
      return gpu3d_set_errno(-EINVAL);

   int r = 0;
   pthread_mutex_lock(&dev->lock);
   uint32_t i = 0;
   while (i < dev->sync_count && dev->sync[i].used)
      i++;
   if (i == dev->sync_count) {
      uint32_t count = dev->sync_count ? dev->sync_count * 2 : 64;
      struct ac_haiku_syncobj *t = realloc(dev->sync, count * sizeof(*t));
      if (t == NULL)
         r = -ENOMEM;
      else {
         memset(t + dev->sync_count, 0, (count - dev->sync_count) * sizeof(*t));
         dev->sync = t;
         dev->sync_count = count;
      }
   }
   if (!r) {
      struct ac_haiku_syncobj *s = &dev->sync[i];
      memset(s, 0, sizeof(*s));
      if (flags & DRM_SYNCOBJ_CREATE_SIGNALED) {
         r = fence_create(dev, GPU3D_FENCE_SIGNALED, &s->fence);
         s->type = SYNC_BINARY;
      }
      if (!r) {
         s->used = true;
         *handle = i + 1;
      }
   }
   pthread_mutex_unlock(&dev->lock);
   return gpu3d_set_errno(r);
}

static int
sync_destroy(struct util_sync_provider *p, uint32_t handle)
{
   ac_drm_device *dev = pdev(p);
   int r = 0;
   pthread_mutex_lock(&dev->lock);
   if (handle == 0 || handle > dev->sync_count || !dev->sync[handle - 1].used)
      r = -EINVAL;
   else {
      struct ac_haiku_syncobj *s = &dev->sync[handle - 1];
      if (s->fence) {
         struct gpu3d_fence_destroy d = { s->fence, 0 };
         r = gpu3d_ioctl(dev->fd, GPU3D_FENCE_DESTROY, &d, sizeof(d));
      }
      memset(s, 0, sizeof(*s));
   }
   pthread_mutex_unlock(&dev->lock);
   return gpu3d_set_errno(r);
}

static uint32_t
wait_flags(unsigned flags)
{
   return (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL ? GPU3D_WAIT_ALL : 0) |
          (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT ? GPU3D_WAIT_FOR_SUBMIT : 0);
}

/* WAIT_AVAILABLE (a point queued, not necessarily signalled) has no kernel form: poll the last
 * queued points. shortcut: 1 ms polling; a kernel wait flag if this ever shows up in a profile. */
static int
wait_available(ac_drm_device *dev, int32_t *fences, const uint64_t *points, uint32_t n, int64_t abs_ns,
               bool all, uint32_t *first)
{
   uint64_t q[MAX_POINTS];
   for (;;) {
      struct gpu3d_fence_query a = { (uintptr_t)fences, (uintptr_t)q, n, GPU3D_QUERY_LAST_QUEUED };
      int r = gpu3d_ioctl(dev->fd, GPU3D_FENCE_QUERY, &a, sizeof(a));
      if (r)
         return r;
      uint32_t ready = 0, any = n;
      for (uint32_t i = 0; i < n; i++) {
         /* timeline: last queued >= point; binary: 1 when a payload exists */
         if (q[i] >= (points[i] ? points[i] : 1)) {
            ready++;
            any = MIN2(any, i);
         }
      }
      if (all ? ready == n : ready > 0) {
         if (first)
            *first = all ? 0 : any;
         return 0;
      }
      if (system_time() * 1000 >= abs_ns)
         return gpu3d_set_errno(-ETIME);
      snooze(1000);
   }
}

static int
sync_timeline_wait(struct util_sync_provider *p, uint32_t *handles, uint64_t *points, unsigned num_handles,
                   int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled)
{
   ac_drm_device *dev = pdev(p);
   int32_t fences[MAX_POINTS];
   uint64_t pts[MAX_POINTS];
   if (num_handles == 0)
      return 0;
   int r = resolve_many(dev, handles, points, num_handles, true, fences);
   if (r)
      return gpu3d_set_errno(r);
   for (unsigned i = 0; i < num_handles; i++)
      pts[i] = points ? points[i] : 0;

   if (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE)
      return wait_available(dev, fences, pts, num_handles, timeout_nsec,
                            flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, first_signaled);

   struct gpu3d_fence_wait w = {
      .handles = (uintptr_t)fences,
      .points = (uintptr_t)pts,
      .count = num_handles,
      .flags = wait_flags(flags),
      .abs_timeout_ns = timeout_nsec < 0 ? 0 : timeout_nsec,
   };
   r = gpu3d_ioctl(dev->fd, GPU3D_FENCE_WAIT, &w, sizeof(w));
   if (!r && first_signaled)
      *first_signaled = w.first_signaled;
   return r;
}

static int
sync_wait(struct util_sync_provider *p, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec,
          unsigned flags, uint32_t *first_signaled)
{
   return sync_timeline_wait(p, handles, NULL, num_handles, timeout_nsec, flags, first_signaled);
}

static int
sync_timeline_signal(struct util_sync_provider *p, const uint32_t *handles, uint64_t *points,
                     uint32_t handle_count)
{
   ac_drm_device *dev = pdev(p);
   int32_t fences[MAX_POINTS];
   uint64_t pts[MAX_POINTS];
   if (handle_count == 0)
      return 0;
   int r = resolve_many(dev, handles, points, handle_count, true, fences);
   if (r)
      return gpu3d_set_errno(r);
   for (uint32_t i = 0; i < handle_count; i++)
      pts[i] = points ? points[i] : 0;
   struct gpu3d_fence_signal s = { (uintptr_t)fences, (uintptr_t)pts, handle_count, 0 };
   return gpu3d_ioctl(dev->fd, GPU3D_FENCE_SIGNAL, &s, sizeof(s));
}

static int
sync_signal(struct util_sync_provider *p, const uint32_t *handles, uint32_t handle_count)
{
   return sync_timeline_signal(p, handles, NULL, handle_count);
}

static int
sync_reset(struct util_sync_provider *p, const uint32_t *handles, uint32_t handle_count)
{
   ac_drm_device *dev = pdev(p);
   int32_t fences[MAX_POINTS];
   int r = resolve_many(dev, handles, NULL, handle_count, false, fences);
   if (r)
      return gpu3d_set_errno(r);
   uint32_t n = 0;	/* an untyped syncobj is unsignalled already */
   for (uint32_t i = 0; i < handle_count; i++) {
      if (fences[i])
         fences[n++] = fences[i];
   }
   if (n == 0)
      return 0;
   struct gpu3d_fence_reset a = { (uintptr_t)fences, n, 0 };
   return gpu3d_ioctl(dev->fd, GPU3D_FENCE_RESET, &a, sizeof(a));
}

static int
sync_query(struct util_sync_provider *p, uint32_t *handles, uint64_t *points, uint32_t handle_count,
           uint32_t flags)
{
   ac_drm_device *dev = pdev(p);
   int32_t fences[MAX_POINTS], typed[MAX_POINTS];
   uint64_t q[MAX_POINTS];
   if (flags & ~(uint32_t)DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED)
      return gpu3d_set_errno(-EINVAL);
   int r = resolve_many(dev, handles, NULL, handle_count, false, fences);
   if (r)
      return gpu3d_set_errno(r);
   uint32_t n = 0;
   for (uint32_t i = 0; i < handle_count; i++) {
      if (fences[i])
         typed[n++] = fences[i];
   }
   if (n) {
      struct gpu3d_fence_query a = { (uintptr_t)typed, (uintptr_t)q, n,
                                     flags ? GPU3D_QUERY_LAST_QUEUED : 0 };
      r = gpu3d_ioctl(dev->fd, GPU3D_FENCE_QUERY, &a, sizeof(a));
      if (r)
         return r;
   }
   for (uint32_t i = 0, k = 0; i < handle_count; i++)
      points[i] = fences[i] ? q[k++] : 0;
   return 0;
}

static int
sync_transfer(struct util_sync_provider *p, uint32_t dst_handle, uint64_t dst_point, uint32_t src_handle,
              uint64_t src_point, uint32_t flags)
{
   ac_drm_device *dev = pdev(p);
   int32_t dst, src;
   if (flags)	/* the kernel transfers what src has now; WAIT_FOR_SUBMIT has no form */
      return gpu3d_set_errno(-EINVAL);
   pthread_mutex_lock(&dev->lock);
   int r = resolve(dev, dst_handle, dst_point, true, &dst);
   if (!r)
      r = resolve(dev, src_handle, src_point, true, &src);
   if (!r && src_point == 0 && dev->sync[src_handle - 1].type == SYNC_TIMELINE) {
      /* DRM reads a timeline at point 0 as all that is queued on it, and Mesa merges several waits that
       * way (vk_drm_syncobj_transfer_payloads); to the kernel point 0 is signalled already */
      struct gpu3d_fence_query q = { (uintptr_t)&src, (uintptr_t)&src_point, 1, GPU3D_QUERY_LAST_QUEUED };
      r = gpu3d_ioctl(dev->fd, GPU3D_FENCE_QUERY, &q, sizeof(q));
      if (!r && src_point == 0)
         r = -EINVAL;	/* nothing queued: no payload to take, as in DRM */
   }
   pthread_mutex_unlock(&dev->lock);
   if (r)
      return gpu3d_set_errno(r);
   struct gpu3d_fence_transfer t = { dst, src, dst_point, src_point, 0, 0 };
   return gpu3d_ioctl(dev->fd, GPU3D_FENCE_TRANSFER, &t, sizeof(t));
}

static struct util_sync_provider *provider_new(ac_drm_device *dev, bool clone);

/* the device's own provider is freed with the device; a clone holds a device reference */
static void
clone_finalize(struct util_sync_provider *p)
{
   ac_drm_device *dev = pdev(p);
   free(p);
   ac_haiku_device_unref(dev);
}

static void
base_finalize(struct util_sync_provider *p)
{
}

static struct util_sync_provider *
sync_clone(struct util_sync_provider *p)
{
   return provider_new(pdev(p), true);
}

static struct util_sync_provider *
provider_new(ac_drm_device *dev, bool clone)
{
   struct haiku_provider *hp = calloc(1, sizeof(*hp));
   if (hp == NULL)
      return NULL;
   hp->dev = dev;
   hp->base = (struct util_sync_provider){
      .create = sync_create,
      .destroy = sync_destroy,
      .wait = sync_wait,
      .reset = sync_reset,
      .signal = sync_signal,
      .timeline_signal = sync_timeline_signal,
      .timeline_wait = sync_timeline_wait,
      .query = sync_query,
      .transfer = sync_transfer,
      .finalize = clone ? clone_finalize : base_finalize,
      .clone = sync_clone,
   };
   if (clone)
      ac_haiku_device_ref(dev);
   return &hp->base;
}

struct util_sync_provider *
ac_haiku_sync_provider_create(ac_drm_device *dev)
{
   return provider_new(dev, false);
}

/* the kernel destroys the client's fences when the file closes */
void
ac_haiku_sync_fini(ac_drm_device *dev)
{
   free(dev->sync);
   dev->sync = NULL;
   dev->sync_count = 0;
}

int
ac_drm_cs_create_syncobj2(ac_drm_device *dev, uint32_t flags, uint32_t *handle)
{
   return dev->p->create(dev->p, flags, handle);
}

int
ac_drm_cs_destroy_syncobj(ac_drm_device *dev, uint32_t handle)
{
   return dev->p->destroy(dev->p, handle);
}

int
ac_drm_cs_syncobj_wait(ac_drm_device *dev, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec,
                       unsigned flags, uint32_t *first_signaled)
{
   return dev->p->wait(dev->p, handles, num_handles, timeout_nsec, flags, first_signaled);
}

int
ac_drm_cs_syncobj_query2(ac_drm_device *dev, uint32_t *handles, uint64_t *points, unsigned num_handles,
                         uint32_t flags)
{
   return dev->p->query(dev->p, handles, points, num_handles, flags);
}

int
ac_drm_cs_syncobj_transfer(ac_drm_device *dev, uint32_t dst_handle, uint64_t dst_point, uint32_t src_handle,
                           uint64_t src_point, uint32_t flags)
{
   return dev->p->transfer(dev->p, dst_handle, dst_point, src_handle, src_point, flags);
}

int
ac_drm_cs_syncobj_timeline_wait(ac_drm_device *dev, uint32_t *handles, uint64_t *points, unsigned num_handles,
                                int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled)
{
   return dev->p->timeline_wait(dev->p, handles, points, num_handles, timeout_nsec, flags, first_signaled);
}
