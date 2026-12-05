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
