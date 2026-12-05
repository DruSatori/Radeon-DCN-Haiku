# Copyright 2026 Druware
# SPDX-License-Identifier: MIT
#
# ac_info_probe: the stage A exit test of docs/3D-MESA-BACKEND-PLAN.md section 5, run on the box.

executable(
  'ac_info_probe',
  'ac_info_probe.c',
  link_with : [libamd_common, libamdgpu_addrlib],
  include_directories : [inc_amd, inc_amd_common, inc_include, inc_src],
  dependencies : [dep_thread, idep_amd_generated_headers, idep_mesautil, idep_nir],
  install : false,
)

# radv_icd_smoke: stage B0, dlopen()s libvulkan_radeon.so and lists the physical devices
executable(
  'radv_icd_smoke',
  'radv_icd_smoke.c',
  include_directories : [inc_include],
  dependencies : [dep_dl],
  install : false,
)

# radv_submit_test: stages B1 and B2, through the system Vulkan loader (built when libvulkan is found)
dep_vulkan_loader = cc.find_library('vulkan', required : false)
if dep_vulkan_loader.found()
  executable(
    'radv_submit_test',
    'radv_submit_test.c',
    include_directories : [inc_include],
    dependencies : [dep_vulkan_loader],
    install : false,
  )
endif

# radv_draw_test: stage B3, vkCmdClearColorImage and one triangle offscreen, checked on the CPU
if dep_vulkan_loader.found()
  executable(
    'radv_draw_test',
    'radv_draw_test.c',
    include_directories : [inc_include],
    dependencies : [dep_vulkan_loader, dep_m],
    install : false,
  )
endif

# radv_present_test: stage B4, a rotating triangle in a BWindow through VK_RENKU_surface (RenkuOS patches 6
# and 7); dlopen()s libvulkan_radeon.so, since Haiku's own loader does not know VK_RENKU_surface
executable(
  'radv_present_test',
  'radv_present_test.cpp',
  include_directories : [inc_include],
  cpp_args : ['-DVK_USE_PLATFORM_RENKU'],
  dependencies : [dep_dl, cpp.find_library('be')],
  install : false,
)

# radv_compute_test: step 13 C6, compute shaders on the compute-only queue family (gpu3d_user_compute true)
if dep_vulkan_loader.found()
  executable(
    'radv_compute_test',
    'radv_compute_test.c',
    include_directories : [inc_include],
    dependencies : [dep_vulkan_loader],
    install : false,
  )
endif
