/*
 * Copyright 2026 Druware
 * Copyright Advanced Micro Devices, Inc. (ac_drm_query_gpu_info follows libdrm's amdgpu_query_gpu_info)
 * SPDX-License-Identifier: MIT
 *
 * The ac_drm_query_* functions over GPU3D_AMDGPU_INFO (docs/3D-KERNEL-INTERFACE.md 4.3). The kernel
 * answers with the AMDGPU_INFO_* structures of amdgpu_drm.h, so these are the Linux functions with
 * the ioctl swapped (ac_linux_drm.c).
 */
#include <errno.h>
#include <string.h>

#include "gpu3d_client.h"
#include "util/macros.h"

int
ac_haiku_info(ac_drm_device *dev, uint32_t query, uint32_t p0, uint32_t p1, uint32_t p2, uint32_t p3,
              void *out, uint32_t size)
{
   struct gpu3d_amdgpu_info a = {
      .return_pointer = (uintptr_t)out,
      .return_size = size,
      .query = query,
      .param = {p0, p1, p2, p3},
   };
   return gpu3d_ioctl(dev->fd, GPU3D_AMDGPU_INFO, &a, sizeof(a));
}

void
ac_haiku_heap_caps(uint64_t *vram, uint64_t *gtt)
{
   *vram = MIN2(*vram, AC_HAIKU_HEAPS_MAX * 2 / 3);
   *gtt = MIN2(*gtt, AC_HAIKU_HEAPS_MAX - *vram);
}

int
ac_drm_query_info(ac_drm_device *dev, unsigned info_id, unsigned size, void *value)
{
   int r = ac_haiku_info(dev, info_id, 0, 0, 0, 0, value, size);
   if (r)
      return r;
   /* the kernel's sizes are the whole heaps; one process maps less (AC_HAIKU_HEAPS_MAX) */
   if (info_id == AMDGPU_INFO_MEMORY && size >= sizeof(struct drm_amdgpu_memory_info)) {
      struct drm_amdgpu_memory_info *m = value;
      ac_haiku_heap_caps(&m->vram.total_heap_size, &m->gtt.total_heap_size);
      ac_haiku_heap_caps(&m->vram.usable_heap_size, &m->gtt.usable_heap_size);
      ac_haiku_heap_caps(&m->vram.max_allocation, &m->gtt.max_allocation);
      m->cpu_accessible_vram.total_heap_size = MIN2(m->cpu_accessible_vram.total_heap_size, m->vram.total_heap_size);
      m->cpu_accessible_vram.usable_heap_size = MIN2(m->cpu_accessible_vram.usable_heap_size, m->vram.usable_heap_size);
      m->cpu_accessible_vram.max_allocation = MIN2(m->cpu_accessible_vram.max_allocation, m->vram.max_allocation);
   } else if (info_id == AMDGPU_INFO_VRAM_GTT && size >= sizeof(struct drm_amdgpu_info_vram_gtt)) {
      struct drm_amdgpu_info_vram_gtt *v = value;
      ac_haiku_heap_caps(&v->vram_size, &v->gtt_size);
      v->vram_cpu_accessible_size = MIN2(v->vram_cpu_accessible_size, v->vram_size);
   }
   return 0;
}

int
ac_drm_read_mm_registers(ac_drm_device *dev, unsigned dword_offset, unsigned count, uint32_t instance,
                         uint32_t flags, uint32_t *values)
{
   return ac_haiku_info(dev, AMDGPU_INFO_READ_MMR_REG, dword_offset, count, instance, flags, values,
                        count * sizeof(uint32_t));
}

int
ac_drm_query_hw_ip_count(ac_drm_device *dev, unsigned type, uint32_t *count)
{
   return ac_haiku_info(dev, AMDGPU_INFO_HW_IP_COUNT, type, 0, 0, 0, count, sizeof(*count));
}

int
ac_drm_query_hw_ip_info(ac_drm_device *dev, unsigned type, unsigned ip_instance,
                        struct drm_amdgpu_info_hw_ip *info)
{
   return ac_haiku_info(dev, AMDGPU_INFO_HW_IP_INFO, type, ip_instance, 0, 0, info, sizeof(*info));
}

int
ac_drm_query_firmware_version(ac_drm_device *dev, unsigned fw_type, unsigned ip_instance, unsigned index,
                              uint32_t *version, uint32_t *feature)
{
   struct drm_amdgpu_info_firmware fw = {0};
   int r = ac_haiku_info(dev, AMDGPU_INFO_FW_VERSION, fw_type, ip_instance, index, 0, &fw, sizeof(fw));
   if (r)
      return r;
   *version = fw.ver;
   *feature = fw.feature;
   return 0;
}

/* libdrm's amdgpu_query_gpu_info for GFX9+ (the pre-GFX9 tiling registers are not offered) */
int
ac_drm_query_gpu_info(ac_drm_device *dev, struct amdgpu_gpu_info *info)
{
   struct drm_amdgpu_info_device d = {0};
   int r = ac_drm_query_info(dev, AMDGPU_INFO_DEV_INFO, sizeof(d), &d);
   if (r)
      return r;
   if (d.family < AMDGPU_FAMILY_AI)
      return gpu3d_set_errno(-ENODEV);

   memset(info, 0, sizeof(*info));
   info->asic_id = d.device_id;
   info->chip_rev = d.chip_rev;
   info->chip_external_rev = d.external_rev;
   info->family_id = d.family;
   info->max_engine_clk = d.max_engine_clock;
   info->max_memory_clk = d.max_memory_clock;
   info->gpu_counter_freq = d.gpu_counter_freq;
   info->enabled_rb_pipes_mask = d.enabled_rb_pipes_mask;
   info->rb_pipes = d.num_rb_pipes;
   info->ids_flags = d.ids_flags;
   info->num_hw_gfx_contexts = d.num_hw_gfx_contexts;
   info->num_shader_engines = d.num_shader_engines;
   info->num_shader_arrays_per_engine = d.num_shader_arrays_per_engine;
   info->vram_type = d.vram_type;
   info->vram_bit_width = d.vram_bit_width;
   info->ce_ram_size = d.ce_ram_size;
   info->vce_harvest_config = d.vce_harvest_config;
   info->pci_rev_id = d.pci_rev;

   r = ac_drm_read_mm_registers(dev, 0x263e, 1, 0xffffffff, 0, &info->gb_addr_cfg);
   if (r)
      return r;

   info->cu_active_number = d.cu_active_number;
   info->cu_ao_mask = d.cu_ao_mask;
   memcpy(&info->cu_bitmap[0][0], &d.cu_bitmap[0][0], sizeof(info->cu_bitmap));
   return 0;
}

int
ac_drm_query_heap_info(ac_drm_device *dev, uint32_t heap, uint32_t flags, struct amdgpu_heap_info *info)
{
   struct drm_amdgpu_info_vram_gtt vg = {0};
   int r = ac_drm_query_info(dev, AMDGPU_INFO_VRAM_GTT, sizeof(vg), &vg);
   if (r)
      return r;

   bool visible = flags & AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED;
   unsigned usage;
   switch (heap) {
   case AMDGPU_GEM_DOMAIN_VRAM:
      info->heap_size = visible ? vg.vram_cpu_accessible_size : vg.vram_size;
      usage = visible ? AMDGPU_INFO_VIS_VRAM_USAGE : AMDGPU_INFO_VRAM_USAGE;
      break;
   case AMDGPU_GEM_DOMAIN_GTT:
      info->heap_size = vg.gtt_size;
      usage = AMDGPU_INFO_GTT_USAGE;
      break;
   default:
      return gpu3d_set_errno(-EINVAL);
   }
   info->max_allocation = vg.vram_cpu_accessible_size;	/* as libdrm, for both heaps */
   return ac_drm_query_info(dev, usage, sizeof(info->heap_usage), &info->heap_usage);
}

int
ac_drm_query_sw_info(ac_drm_device *dev, enum amdgpu_sw_info info, void *value)
{
   uint32_t *val32 = value;
   switch (info) {
   case amdgpu_sw_info_address32_hi:
      *val32 = ((dev->vamgr_high_32.va_max ? dev->vamgr_high_32.va_max : dev->vamgr_32.va_max) - 1) >> 32;
      return 0;
   case amdgpu_sw_info_address_prt_wa_control_bit:
      *val32 = dev->prt_wa_control_bit;
      return 0;
   }
   return gpu3d_set_errno(-EINVAL);
}
