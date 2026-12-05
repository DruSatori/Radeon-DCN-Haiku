/*
 * Copyright 2026 Druware
 * Copyright 2014 Advanced Micro Devices, Inc. (the VA manager follows libdrm's amdgpu_vamgr.c)
 * SPDX-License-Identifier: MIT
 *
 * The client's GPU VA space: libdrm's four ranges (low 32-bit, low, high 32-bit, high) over the
 * DEV_INFO limits the kernel reports, each a first-fit list of holes sorted by descending offset;
 * and the VA_OP mapping calls. GPU3D_AMDGPU_VA_OP is synchronous, so the vm timeline point of
 * bo_va_op_raw2 is signalled from here once the ioctl returns.
 */
#include <errno.h>
#include <stdlib.h>
#include <unistd.h>

#include "gpu3d_client.h"
#include "util/u_math.h"

struct hole {
   struct list_head link;
   uint64_t offset, size;
};

static void
vamgr_init(struct ac_haiku_vamgr *m, uint64_t start, uint64_t max, uint64_t alignment)
{
   m->va_max = max;
   m->va_alignment = alignment;
   list_inithead(&m->holes);
   pthread_mutex_init(&m->lock, NULL);
   struct hole *h = calloc(1, sizeof(*h));
   if (h != NULL && max > start) {	/* an allocation failure only leaves the range empty */
      h->offset = start;
      h->size = max - start;
      list_add(&h->link, &m->holes);
   } else
      free(h);
}

static void
vamgr_fini(struct ac_haiku_vamgr *m)
{
   list_for_each_entry_safe(struct hole, h, &m->holes, link)
      free(h);
   list_inithead(&m->holes);
   pthread_mutex_destroy(&m->lock);
}

void
ac_haiku_va_init(ac_drm_device *dev, bool prt_wa)
{
   const struct drm_amdgpu_info_device *d = &dev->dev_info;
   uint64_t align = MAX2(d->virtual_address_alignment, (uint64_t)getpagesize());
   uint64_t start, max;

   dev->prt_wa_control_bit = ~0u;
   start = d->virtual_address_offset;
   max = MIN2(d->virtual_address_max, 0x100000000ull);
   vamgr_init(&dev->vamgr_32, start, max, align);
   start = max;
   if (prt_wa && !d->high_va_max) {
      /* half of the range is kept for the PRT workaround: one bit selects the half */
      dev->prt_wa_control_bit = util_last_bit64(d->virtual_address_offset ^ d->virtual_address_max) - 1;
      max = d->virtual_address_max ^ (1ull << dev->prt_wa_control_bit);
   } else
      max = MAX2(d->virtual_address_max, 0x100000000ull);
   vamgr_init(&dev->vamgr_low, start, max, align);

   start = d->high_va_offset;
   max = MIN2(d->high_va_max, (start & ~0xffffffffull) + 0x100000000ull);
   vamgr_init(&dev->vamgr_high_32, start, max, align);
   start = max;
   if (prt_wa && d->high_va_max) {
      dev->prt_wa_control_bit = util_last_bit64(d->high_va_offset ^ d->high_va_max) - 1;
      max = d->high_va_max ^ (1ull << dev->prt_wa_control_bit);
   } else
      max = MAX2(d->high_va_max, (start & ~0xffffffffull) + 0x100000000ull);
   vamgr_init(&dev->vamgr_high, start, max, align);
}

void
ac_haiku_va_fini(ac_drm_device *dev)
{
   vamgr_fini(&dev->vamgr_32);
   vamgr_fini(&dev->vamgr_low);
   vamgr_fini(&dev->vamgr_high_32);
   vamgr_fini(&dev->vamgr_high);
}

/* removes [start, end) from h, which contains it */
static int
subtract_hole(struct hole *h, uint64_t start, uint64_t end)
{
   if (start > h->offset && end - h->offset < h->size) {
      struct hole *n = calloc(1, sizeof(*n));
      if (n == NULL)
         return -ENOMEM;
      n->offset = h->offset;
      n->size = start - h->offset;
      list_add(&n->link, &h->link);
      h->size -= end - h->offset;
      h->offset = end;
   } else if (start > h->offset) {
      h->size = start - h->offset;
   } else if (end - h->offset < h->size) {
      h->size -= end - h->offset;
      h->offset = end;
   } else {
      list_del(&h->link);
      free(h);
   }
   return 0;
}

static int
find_va(struct ac_haiku_vamgr *m, uint64_t size, uint64_t alignment, uint64_t base_required, bool from_top,
        uint64_t *va)
{
   alignment = MAX2(alignment, m->va_alignment);
   size = align64(size, m->va_alignment);
   if (base_required % alignment)
      return -EINVAL;

   int r = -ENOMEM;
   pthread_mutex_lock(&m->lock);
   /* the list is sorted by descending offset: from the bottom walks it backwards */
   struct list_head *it = from_top ? m->holes.next : m->holes.prev;
   for (; it != &m->holes; it = from_top ? it->next : it->prev) {
      struct hole *h = list_entry(it, struct hole, link);
      uint64_t offset;
      if (base_required) {
         if (h->offset > base_required || h->offset + h->size < base_required + size)
            continue;
         offset = base_required;
      } else if (from_top) {
         if (size > h->size)
            continue;
         offset = h->offset + h->size - size;
         offset -= offset % alignment;
         if (offset < h->offset)
            continue;
      } else {
         uint64_t waste = h->offset % alignment;
         offset = h->offset + (waste ? alignment - waste : 0);
         if (offset >= h->offset + h->size || size > h->offset + h->size - offset)
            continue;
      }
      r = subtract_hole(h, offset, offset + size);
      *va = offset;
      break;
   }
   pthread_mutex_unlock(&m->lock);
   return r;
}

static void
free_va(struct ac_haiku_vamgr *m, uint64_t va, uint64_t size)
{
   size = align64(size, m->va_alignment);
   pthread_mutex_lock(&m->lock);
   /* upper: the lowest hole above va (or the head); next: the first hole below va (or the head) */
   struct list_head *upper = &m->holes, *next = m->holes.next;
   while (next != &m->holes && list_entry(next, struct hole, link)->offset >= va) {
      upper = next;
      next = next->next;
   }
   struct hole *u = upper != &m->holes ? list_entry(upper, struct hole, link) : NULL;
   struct hole *l = next != &m->holes ? list_entry(next, struct hole, link) : NULL;
   if (u != NULL && u->offset == va + size) {
      u->offset = va;
      u->size += size;
      if (l != NULL && l->offset + l->size == va) {
         l->size += u->size;
         list_del(&u->link);
         free(u);
      }
   } else if (l != NULL && l->offset + l->size == va) {
      l->size += size;
   } else {
      struct hole *n = calloc(1, sizeof(*n));
      if (n != NULL) {	/* as libdrm: on failure the range is lost, not corrupted */
         n->offset = va;
         n->size = size;
         list_add(&n->link, upper);
      }
   }
   pthread_mutex_unlock(&m->lock);
}

int
ac_drm_va_range_alloc(ac_drm_device *dev, enum amdgpu_gpu_va_range va_range_type, uint64_t size,
                      uint64_t va_base_alignment, uint64_t va_base_required, uint64_t *va_base_allocated,
                      amdgpu_va_handle *va_range_handle, uint64_t flags)
{
   if (va_range_type != amdgpu_gpu_va_range_general)
      return gpu3d_set_errno(-EINVAL);
   if ((flags & AMDGPU_VA_RANGE_HIGH) && !dev->vamgr_high_32.va_max)
      flags &= ~AMDGPU_VA_RANGE_HIGH;
   bool high = flags & AMDGPU_VA_RANGE_HIGH;
   struct ac_haiku_vamgr *m = flags & AMDGPU_VA_RANGE_32_BIT ? (high ? &dev->vamgr_high_32 : &dev->vamgr_32)
                                                              : (high ? &dev->vamgr_high : &dev->vamgr_low);
   bool from_top = flags & AMDGPU_VA_RANGE_REPLAYABLE;

   va_base_alignment = MAX2(va_base_alignment, m->va_alignment);
   size = align64(size, m->va_alignment);
   int r = find_va(m, size, va_base_alignment, va_base_required, from_top, va_base_allocated);
   if (r && !(flags & AMDGPU_VA_RANGE_32_BIT)) {
      m = high ? &dev->vamgr_high_32 : &dev->vamgr_32;	/* libdrm falls back to the 32-bit range */
      r = find_va(m, size, va_base_alignment, va_base_required, from_top, va_base_allocated);
   }
   if (r)
      return gpu3d_set_errno(r);

   struct amdgpu_va *va = calloc(1, sizeof(*va));
   if (va == NULL) {
      free_va(m, *va_base_allocated, size);
      return gpu3d_set_errno(-ENOMEM);
   }
   va->address = *va_base_allocated;
   va->size = size;
   va->mgr = m;
   *va_range_handle = va;
   return 0;
}

int
ac_drm_va_range_free(amdgpu_va_handle va)
{
   if (va == NULL || va->address == 0)
      return 0;
   free_va(va->mgr, va->address, va->size);
   free(va);
   return 0;
}

#define VA_FLAGS (AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE | AMDGPU_VM_PAGE_EXECUTABLE | \
                  AMDGPU_VM_PAGE_PRT | AMDGPU_VM_MTYPE_MASK | AMDGPU_VM_PAGE_NOALLOC)

int
ac_drm_bo_va_op_raw(ac_drm_device *dev, uint32_t bo_handle, uint64_t offset, uint64_t size, uint64_t addr,
                    uint64_t flags, uint32_t ops)
{
   if (ops != AMDGPU_VA_OP_MAP && ops != AMDGPU_VA_OP_UNMAP && ops != AMDGPU_VA_OP_REPLACE &&
       ops != AMDGPU_VA_OP_CLEAR)
      return gpu3d_set_errno(-EINVAL);
   /* the kernel updates the page tables before it returns: DELAY_UPDATE is moot */
   flags &= ~(uint64_t)AMDGPU_VM_DELAY_UPDATE;
   if (flags & ~(uint64_t)VA_FLAGS)
      return gpu3d_set_errno(-EINVAL);

   struct gpu3d_amdgpu_va_op a = {
      .op = ops,	/* AMDGPU_VA_OP_* = GPU3D_AMDGPU_VA_* */
      .bo = (int32_t)bo_handle,
      .va = addr,
      .bo_offset = offset,
      .size = size,
      .flags = (uint32_t)flags,
   };
   return gpu3d_ioctl(dev->fd, GPU3D_AMDGPU_VA_OP, &a, sizeof(a));
}

int
ac_drm_bo_va_op_raw2(ac_drm_device *dev, uint32_t bo_handle, uint64_t offset, uint64_t size, uint64_t addr,
                     uint64_t flags, uint32_t ops, uint32_t vm_timeline_syncobj_out, uint64_t vm_timeline_point,
                     uint64_t input_fence_syncobj_handles, uint32_t num_syncobj_handles)
{
   if (num_syncobj_handles)	/* RADV passes none (radv_amdgpu_bo.c) */
      return gpu3d_set_errno(-EINVAL);
   int r = ac_drm_bo_va_op_raw(dev, bo_handle, offset, size, addr, flags, ops);
   if (r || !vm_timeline_syncobj_out)
      return r;
   return dev->p->timeline_signal(dev->p, &vm_timeline_syncobj_out, &vm_timeline_point, 1);
}
