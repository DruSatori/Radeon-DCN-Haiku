/*
 * Copyright 2026 Druware
 * SPDX-License-Identifier: MIT
 *
 * The ac_drm_* functions the Haiku backend does not offer (docs/3D-MESA-BACKEND-PLAN.md 2.3): no
 * external memory or sync_file (D5), no user queues, no SQTT VMID reservation, no sensors or video.
 * RADV does not reach them on the first-triangle path; each fails with -ENOSYS and errno ENOSYS.
 */
#include <errno.h>

#include "gpu3d_client.h"

#define NOSYS return gpu3d_set_errno(-ENOSYS)

int ac_drm_bo_import(ac_drm_device *dev, enum amdgpu_bo_handle_type type, uint32_t shared_handle,
                     struct ac_drm_bo_import_result *output) { NOSYS; }
int ac_drm_create_bo_from_user_mem(ac_drm_device *dev, void *cpu, uint64_t size, ac_drm_bo *bo) { NOSYS; }
int ac_drm_bo_va_op(ac_drm_device *dev, uint32_t bo_handle, uint64_t offset, uint64_t size, uint64_t addr,
                    uint64_t flags, uint32_t ops) { NOSYS; }
int ac_drm_va_range_query(ac_drm_device *dev, enum amdgpu_gpu_va_range type, uint64_t *start,
                          uint64_t *end) { NOSYS; }
int ac_drm_cs_ctx_stable_pstate(ac_drm_device *dev, uint32_t ctx_id, uint32_t op, uint32_t flags,
                                uint32_t *out_flags) { NOSYS; }
int ac_drm_cs_import_syncobj(ac_drm_device *dev, int shared_fd, uint32_t *handle) { NOSYS; }
int ac_drm_cs_syncobj_export_sync_file(ac_drm_device *dev, uint32_t syncobj, int *sync_file_fd) { NOSYS; }
int ac_drm_cs_syncobj_import_sync_file(ac_drm_device *dev, uint32_t syncobj, int sync_file_fd) { NOSYS; }
int ac_drm_cs_syncobj_export_sync_file2(ac_drm_device *dev, uint32_t syncobj, uint64_t point, uint32_t flags,
                                        int *sync_file_fd) { NOSYS; }
int ac_drm_query_sensor_info(ac_drm_device *dev, unsigned sensor_type, unsigned size, void *value) { NOSYS; }
int ac_drm_query_video_caps_info(ac_drm_device *dev, unsigned cap_type, unsigned size, void *value) { NOSYS; }
int ac_drm_query_gpuvm_fault_info(ac_drm_device *dev, unsigned size, void *value) { NOSYS; }
int ac_drm_vm_reserve_vmid(ac_drm_device *dev, uint32_t flags) { NOSYS; }
int ac_drm_vm_unreserve_vmid(ac_drm_device *dev, uint32_t flags) { NOSYS; }
int ac_drm_query_uq_fw_area_info(ac_drm_device *dev, unsigned type, unsigned ip_instance,
                                 struct drm_amdgpu_info_uq_metadata *info) { NOSYS; }
int ac_drm_create_userqueue(ac_drm_device *dev, uint32_t ip_type, uint32_t doorbell_handle,
                            uint32_t doorbell_offset, uint64_t queue_va, uint64_t queue_size, uint64_t wptr_va,
                            uint64_t rptr_va, void *mqd_in, uint32_t flags, uint32_t *queue_id) { NOSYS; }
int ac_drm_free_userqueue(ac_drm_device *dev, uint32_t queue_id) { NOSYS; }
int ac_drm_userq_signal(ac_drm_device *dev, struct drm_amdgpu_userq_signal *signal_data) { NOSYS; }
int ac_drm_userq_wait(ac_drm_device *dev, struct drm_amdgpu_userq_wait *wait_data) { NOSYS; }
