/*
 * Copyright 2026 Druware
 * Copyright Advanced Micro Devices, Inc. (the marketing-name table follows libdrm's amdgpu.ids)
 * SPDX-License-Identifier: MIT
 *
 * ac_drm_device on the gpu3d interface: one gpu3d client per /dev/gpu node per process, shared by
 * every ac_drm_device_initialize on that node as libdrm shares one amdgpu_device (RADV initialises,
 * deinitialises and initialises again on one fd; CLIENT_INIT runs once per open file, so the backend
 * opens its own file and closes it with the last reference).
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "gpu3d_client.h"
#include "ac_gpu_info.h"

static pthread_mutex_t sDevicesLock = PTHREAD_MUTEX_INITIALIZER;
static ac_drm_device *sDevices;

/* GPU3D_AMDGPU_API_VERSION -> the DRM minor of the Linux amdgpu whose interface it matches */
static const struct { uint32_t api, drm_minor; } kDrmVersion[] = {
   { 1, 59 },
};

static int
device_create(int user_fd, ac_drm_device **out)
{
   ac_drm_device *dev = calloc(1, sizeof(*dev));
   if (dev == NULL)
      return gpu3d_set_errno(-ENOMEM);
   dev->refcount = 1;
   dev->fd = -1;
   pthread_mutex_init(&dev->lock, NULL);

   int r = gpu3d_open_node(user_fd, &dev->fd, &dev->node_dev, &dev->node_ino);
   if (r)
      goto fail;
   r = gpu3d_ioctl(dev->fd, GPU3D_GET_INFO, &dev->info, sizeof(dev->info));
   if (r)
      goto fail;
   if (dev->info.api_version != GPU3D_API_VERSION || dev->info.driver_id != GPU3D_DRIVER_AMDGPU) {
      r = -ENODEV;
      goto fail;
   }

   struct gpu3d_client_init ci = {
      .api_version = GPU3D_API_VERSION,
      .features_requested = GPU3D_FEAT_BO_SHARE | GPU3D_FEAT_FENCE_SHARE | GPU3D_FEAT_CPU_COHERENT |
                            GPU3D_FEAT_CLIENT_VM | GPU3D_FEAT_USER_FENCE,
   };
   r = gpu3d_ioctl(dev->fd, GPU3D_CLIENT_INIT, &ci, sizeof(ci));
   if (r)
      goto fail;
   if ((ci.features_granted & (GPU3D_FEAT_CLIENT_VM | GPU3D_FEAT_USER_FENCE)) !=
       (GPU3D_FEAT_CLIENT_VM | GPU3D_FEAT_USER_FENCE)) {
      r = -ENODEV;
      goto fail;
   }
   dev->client_id = ci.client_id;

   r = ac_haiku_info(dev, AMDGPU_INFO_DEV_INFO, 0, 0, 0, 0, &dev->dev_info, sizeof(dev->dev_info));
   if (r)
      goto fail;

   /* libdrm reserves half the VA for the SMEM NULL PRT workaround on GFX6-12 except GFX9 and
    * GFX11.5.6 (amdgpu_needs_smem_prt_wa); the GC version is the GFX HW_IP's discovery version */
   struct drm_amdgpu_info_hw_ip gfx = {0};
   r = ac_drm_query_hw_ip_info(dev, AMDGPU_HW_IP_GFX, 0, &gfx);
   if (r)
      goto fail;
   unsigned maj = gfx.ip_discovery_version >> 16 & 0xff;
   bool prt_wa = maj >= 6 && maj <= 12 && maj != 9 && gfx.ip_discovery_version != 0xb0506;
   ac_haiku_va_init(dev, prt_wa);

   dev->p = ac_haiku_sync_provider_create(dev);
   if (dev->p == NULL) {
      ac_haiku_va_fini(dev);
      r = -ENOMEM;
      goto fail;
   }
   *out = dev;
   return 0;

fail:
   if (dev->fd >= 0)
      close(dev->fd);
   pthread_mutex_destroy(&dev->lock);
   free(dev);
   return gpu3d_set_errno(r);
}

int
ac_drm_device_initialize(int fd, bool is_virtio, uint32_t *major_version, uint32_t *minor_version,
                         ac_drm_device **device_handle)
{
   if (is_virtio)
      return gpu3d_set_errno(-ENODEV);

   struct stat st;
   if (fstat(fd, &st) != 0)
      return gpu3d_set_errno(gpu3d_errno_last());

   pthread_mutex_lock(&sDevicesLock);
   ac_drm_device *dev = sDevices;
   while (dev != NULL && (dev->node_dev != st.st_dev || dev->node_ino != st.st_ino))
      dev = dev->next;
   int r = 0;
   if (dev != NULL)
      dev->refcount++;
   else if ((r = device_create(fd, &dev)) == 0) {
      dev->next = sDevices;
      sDevices = dev;
   }
   pthread_mutex_unlock(&sDevicesLock);
   if (r)
      return r;

   for (unsigned i = 0; i < sizeof(kDrmVersion) / sizeof(kDrmVersion[0]); i++) {
      if (kDrmVersion[i].api == dev->info.driver_version) {
         *major_version = AC_HAIKU_DRM_MAJOR;
         *minor_version = kDrmVersion[i].drm_minor;
         *device_handle = dev;
         return 0;
      }
   }
   ac_haiku_device_unref(dev);
   return gpu3d_set_errno(-ENODEV);
}

void
ac_haiku_device_ref(ac_drm_device *dev)
{
   pthread_mutex_lock(&sDevicesLock);
   dev->refcount++;
   pthread_mutex_unlock(&sDevicesLock);
}

void
ac_haiku_device_unref(ac_drm_device *dev)
{
   pthread_mutex_lock(&sDevicesLock);
   bool last = --dev->refcount == 0;
   if (last) {
      ac_drm_device **pp = &sDevices;
      while (*pp != dev)
         pp = &(*pp)->next;
      *pp = dev->next;
   }
   pthread_mutex_unlock(&sDevicesLock);
   if (!last)
      return;

   /* closing the file frees the client and everything it holds in the kernel (BOs, fences, VM) */
   free(dev->p);
   ac_haiku_sync_fini(dev);
   ac_haiku_va_fini(dev);
   close(dev->fd);
   pthread_mutex_destroy(&dev->lock);
   free(dev);
}

struct util_sync_provider *
ac_drm_device_get_sync_provider(ac_drm_device *dev)
{
   return dev->p;
}

uintptr_t
ac_drm_device_get_cookie(ac_drm_device *dev)
{
   return (uintptr_t)dev;
}

void
ac_drm_device_deinitialize(ac_drm_device *dev)
{
   ac_haiku_device_unref(dev);
}

int
ac_drm_device_get_fd(ac_drm_device *dev)
{
   return dev->fd;
}

int
ac_drm_query_pci_bus_info(ac_drm_device *dev, struct radeon_info *info)
{
   info->pci.domain = 0;
   info->pci.bus = dev->info.pci_location >> 16 & 0xff;
   info->pci.dev = dev->info.pci_location >> 8 & 0x1f;
   info->pci.func = dev->info.pci_location & 0x7;
   info->pci.valid = true;
   return 0;
}

void
ac_drm_query_has_vm_always_valid(ac_drm_device *dev, struct radeon_info *info)
{
   info->has_vm_always_valid = true;
}

/* libdrm's amdgpu.ids rows for the Phoenix / Hawk Point dies this driver runs on (device, revision) */
static const char *const kNames[] = { "AMD Radeon 780M Graphics", "AMD Radeon 760M Graphics",
                                      "AMD Radeon 740M Graphics" };
static const struct { uint16_t device; uint8_t rev, name; } kIds[] = {
   {0x15bf, 0x00, 0}, {0x15bf, 0x01, 1}, {0x15bf, 0x02, 0}, {0x15bf, 0x03, 1}, {0x15bf, 0x05, 1},
   {0x15bf, 0x06, 0}, {0x15bf, 0x07, 2}, {0x15bf, 0x08, 2}, {0x15bf, 0xc1, 0}, {0x15bf, 0xc2, 0},
   {0x15bf, 0xc3, 1}, {0x15bf, 0xc4, 0}, {0x15bf, 0xc5, 2}, {0x15bf, 0xc6, 0}, {0x15bf, 0xc7, 0},
   {0x15bf, 0xc8, 1}, {0x15bf, 0xc9, 0}, {0x15bf, 0xca, 2}, {0x15bf, 0xcb, 1}, {0x15bf, 0xcc, 2},
   {0x15bf, 0xcd, 1}, {0x15bf, 0xce, 2}, {0x15bf, 0xcf, 0}, {0x15bf, 0xd0, 0}, {0x15bf, 0xd1, 0},
   {0x15bf, 0xd2, 0}, {0x15bf, 0xd3, 0}, {0x15bf, 0xd4, 0}, {0x15bf, 0xd5, 1}, {0x15bf, 0xd6, 1},
   {0x15bf, 0xd7, 0}, {0x15bf, 0xd8, 2}, {0x15bf, 0xd9, 0}, {0x15bf, 0xda, 0}, {0x15bf, 0xdb, 1},
   {0x15bf, 0xdc, 1}, {0x15bf, 0xdd, 0}, {0x15bf, 0xde, 2}, {0x15bf, 0xdf, 1}, {0x15bf, 0xf0, 1},
   {0x15c8, 0xc1, 2}, {0x15c8, 0xc2, 2}, {0x15c8, 0xc3, 2}, {0x15c8, 0xc4, 2}, {0x15c8, 0xc5, 2},
   {0x15c8, 0xc6, 2}, {0x15c8, 0xc7, 2}, {0x15c8, 0xc8, 2}, {0x15c8, 0xd1, 2}, {0x15c8, 0xd2, 2},
   {0x15c8, 0xd3, 2}, {0x15c8, 0xd4, 2}, {0x15c8, 0xd5, 2}, {0x15c8, 0xd6, 2}, {0x15c8, 0xd7, 2},
   {0x15c8, 0xd8, 2}, {0x1900, 0x01, 0}, {0x1900, 0x02, 1}, {0x1900, 0x03, 0}, {0x1900, 0x04, 1},
   {0x1900, 0x05, 0}, {0x1900, 0x06, 0}, {0x1900, 0x07, 1}, {0x1900, 0xb0, 0}, {0x1900, 0xb1, 0},
   {0x1900, 0xb2, 0}, {0x1900, 0xb3, 0}, {0x1900, 0xb4, 0}, {0x1900, 0xb5, 0}, {0x1900, 0xb6, 0},
   {0x1900, 0xb7, 1}, {0x1900, 0xb8, 1}, {0x1900, 0xb9, 0}, {0x1900, 0xba, 0}, {0x1900, 0xbb, 0},
   {0x1900, 0xc0, 0}, {0x1900, 0xc1, 1}, {0x1900, 0xc2, 0}, {0x1900, 0xc3, 1}, {0x1900, 0xc4, 0},
   {0x1900, 0xc5, 0}, {0x1900, 0xc6, 1}, {0x1900, 0xc7, 0}, {0x1900, 0xc8, 1}, {0x1900, 0xc9, 0},
   {0x1900, 0xca, 1}, {0x1900, 0xcb, 0}, {0x1900, 0xcc, 0}, {0x1900, 0xcd, 1}, {0x1900, 0xce, 0},
   {0x1900, 0xcf, 1}, {0x1900, 0xd0, 0}, {0x1900, 0xd1, 1}, {0x1900, 0xd2, 0}, {0x1900, 0xd3, 1},
   {0x1900, 0xd4, 0}, {0x1900, 0xd5, 0}, {0x1900, 0xd6, 1}, {0x1900, 0xd7, 0}, {0x1900, 0xd8, 1},
   {0x1900, 0xd9, 0}, {0x1900, 0xda, 1}, {0x1900, 0xdb, 0}, {0x1900, 0xdc, 0}, {0x1900, 0xdd, 1},
   {0x1900, 0xde, 0}, {0x1900, 0xdf, 1}, {0x1900, 0xf0, 0}, {0x1900, 0xf1, 0}, {0x1900, 0xf2, 0},
   {0x1901, 0xc1, 2}, {0x1901, 0xc2, 2}, {0x1901, 0xc3, 2}, {0x1901, 0xc6, 2}, {0x1901, 0xc7, 2},
   {0x1901, 0xc8, 2}, {0x1901, 0xc9, 2}, {0x1901, 0xca, 2}, {0x1901, 0xd1, 2}, {0x1901, 0xd2, 2},
   {0x1901, 0xd3, 2}, {0x1901, 0xd4, 2}, {0x1901, 0xd5, 2}, {0x1901, 0xd6, 2}, {0x1901, 0xd7, 2},
   {0x1901, 0xd8, 2},
};

/* NULL for an id not in the table: ac_gpu_info.c then names the chip itself */
const char *
ac_drm_get_marketing_name(ac_drm_device *dev)
{
   for (unsigned i = 0; i < sizeof(kIds) / sizeof(kIds[0]); i++) {
      if (kIds[i].device == dev->info.pci_device && kIds[i].rev == dev->info.pci_revision)
         return kNames[kIds[i].name];
   }
   return NULL;
}
