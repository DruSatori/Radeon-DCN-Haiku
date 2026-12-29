# Copyright 2026 Druware. Distributed under the terms of the MIT License.
#
# Cross build of the Haiku kernel add-ons (docs/AMDGPU-P1C-PLAN.md section 3).
#   . ~/xtools/env.sh
#   meson setup B --cross-file tools/haiku-x86_64.ini -Dhaiku_sysroot=S -Dlinux_regs=R
#   ninja -C B
# Targets: radeon_dcn (P1c add-on), radeon_dcn_p1b (parity build of driver/p1b),
# radeon_dcn.accelerant (P2a.5, user add-on against the box's libroot.so).
project('radeon_dcn', 'c', version: '0.1.0', meson_version: '>=1.3',
  default_options: ['buildtype=plain', 'b_staticpic=false', 'b_pie=false'])

cc = meson.get_compiler('c')
py = find_program('python3')
sysroot = get_option('haiku_sysroot')
if sysroot == ''
  error('-Dhaiku_sysroot=DIR is required (tools/sync_haiku_sysroot.sh)')
endif
kernel_stub = sysroot / 'lib/_KERNEL_'
version_glue = sysroot / 'lib/haiku_version_glue.o'
gcc_include = run_command(cc.cmd_array(), '-print-file-name=include', check: true).stdout().strip()

# Make the Linux-targeted gcc behave like the box's x86_64-unknown-haiku gcc
# 13.3 for kernel code (box: `cc -dumpspecs`, `cc -dM -E`): PIC, frame
# pointers, no hardening defaults, Haiku predefines instead of Linux ones.
target_args = [
  '-fPIC', '-fno-omit-frame-pointer', '-Wno-multichar',
  '-fno-stack-protector', '-fcf-protection=none', '-fno-stack-clash-protection',
  '-U_FORTIFY_SOURCE',
  '-D__HAIKU__=1', '-U__linux__', '-U__linux', '-Ulinux', '-U__gnu_linux__',
  '-U__unix__', '-U__unix', '-Uunix',
  # meson drops '-isystem' of a compiler default dir; '-I' sorts first anyway
  '-nostdinc', '-I' + gcc_include,
  '-D_KERNEL_MODE=1', '-mno-red-zone',
]
# the box gcc's built-in include order (cc -v -E), kernel subset. Native: these are gcc's default
# dirs, and meson drops '-isystem' of a default dir; '-idirafter' is kept.
isys = meson.is_cross_build() ? '-isystem' : '-idirafter'
haiku_inc = []
foreach d : ['os', 'os/app', 'os/device', 'os/drivers', 'os/kernel', 'os/storage',
             'os/support', 'os/interface', 'bsd', 'glibc', 'gnu', 'posix', '']
  haiku_inc += [isys, sysroot / 'headers' / d]
endforeach
haiku_kernel_inc = [isys, sysroot / 'headers/private/kernel']

fs = import('fs')
objcopy = find_program(meson.is_cross_build() ? 'x86_64-linux-gnu-objcopy' : 'objcopy')
link_addon = files('tools/link_addon.py')

# Kernel add-ons are linked by tools/link_addon.py: like makefile-engine
# TYPE=DRIVER on the box (shared, -no-undefined, sysv hash) against the box's
# _KERNEL_ stub, so every undefined symbol must be a kernel export; it also
# makes the ELF shape match the box build (see the script's header).
link_cmd = [py, link_addon, '--cc', cc.cmd_array()[0], '--objcopy', objcopy,
  '--kernel', kernel_stub, '--glue', version_glue]

# ---- P1b parity build (plan 3.3 step 4): same source, box flags ----
p1b_args = target_args + haiku_inc + haiku_kernel_inc + [
  '-O1', '-Wall', '-mno-mmx', '-mno-sse', '-mno-sse2', '-mno-avx',
]
p1b_lib = static_library('p1b_objs', 'driver/p1b/radeon_dcn_p1b.c', c_args: p1b_args)
custom_target('radeon_dcn_p1b', input: p1b_lib, output: 'radeon_dcn_p1b',
  command: link_cmd + ['-o', '@OUTPUT@', '@INPUT@'], build_by_default: true)

# ---- radeon_dcn (P1c): DC + dm-lite + host ----
regs = get_option('linux_regs')
if regs == ''
  error('-Dlinux_regs=DIR is required (tools/fetch_regs.py DIR)')
endif
up = meson.project_source_root() / 'upstream/linux'

# common to every add-on file (plan 3.3 "all" row)
addon_args = target_args + [
  '-std=gnu11', '-O2', '-fvisibility=hidden', '-fno-strict-aliasing',
  '-fno-delete-null-pointer-checks', '-fwrapv', '-fno-common',
  '-ffunction-sections', '-fdata-sections', '-fstack-usage', '-fcallgraph-info=su',
]
# keep in sync with defines() in tools/extract_upstream.py
dc_defs = ['-D__KERNEL__', '-DCONFIG_DRM_AMD_DC_FP=1', '-DCONFIG_DRM_AMD_DC_DCE=1',
  '-DCONFIG_X86=1', '-DCONFIG_X86_64=1', '-DCONFIG_64BIT=1',
  '-DBUILD_FEATURE_TIMING_SYNC=0', '-D__LITTLE_ENDIAN=1234']
# DC world: shim first, never Haiku headers (two-world rule, plan 4.1)
dc_inc = ['-I' + meson.project_source_root() / 'shim/include',
  '-I' + meson.project_source_root() / 'overlay/include',
  '-I' + meson.project_source_root() / 'overlay/include/dce',
  '-I' + meson.project_source_root() / 'include',
  '-I' + meson.project_source_root() / 'backend/dc']
foreach d : fs.read('tools/dc_include_dirs.txt').strip().split('\n')
  dc_inc += ['-I' + up / d, '-I' + regs / d]
endforeach
dc_inc += ['-I' + up / 'include']
dc_args = addon_args + dc_defs + dc_inc + ['-ffreestanding', '-include', 'linux/kconfig.h',
  '-include', 'hdcn_linux.h']
dc_nofpu = ['-mgeneral-regs-only']
# Linux CC_FLAGS_FPU (+ _LINUX_FPU_COMPILATION_UNIT); xmm only (Haiku xsave mask 0xe7)
dc_fpu = ['-msse', '-msse2', '-mhard-float', '-mstackrealign', '-mno-avx', '-mno-avx512f',
  '-D_LINUX_FPU_COMPILATION_UNIT']

patched = run_command(py, '-I', files('tools/single_asic.py'), '--list', check: true).stdout().strip().split('\n')
fpu_list = fs.read('tools/dc_fpu_sources.txt').strip().split('\n')
src_nofpu = []
src_fpu = []
foreach f : fs.read('tools/dc_sources.txt').strip().split('\n')
  if f not in patched
    if f in fpu_list
      src_fpu += up / f
    else
      src_nofpu += up / f
    endif
  endif
endforeach

# single-ASIC copies (tools/single_asic.py), built with -I their original directory
patched_nofpu = []
patched_fpu = []
patched_dirs = []
foreach f : patched
  t = custom_target(f.underscorify(), input: up / f, output: fs.name(f),
    command: [py, '-I', files('tools/single_asic.py'), '--src', up, '--one', f, '--to', '@OUTPUT@'])
  if f in fpu_list
    patched_fpu += t
  else
    patched_nofpu += t
  endif
  patched_dirs += '-I' + up / fs.parent(f)
endforeach

overlay = files('overlay/stubs/dead_on_dcn314.c', 'overlay/stubs/dmub_abm_cacp_stub.c')
dc_lib = static_library('dc_nofpu', src_nofpu, overlay, c_args: dc_args + dc_nofpu)
dc_fpu_lib = static_library('dc_fpu', src_fpu, c_args: dc_args + dc_fpu)
dc_patched_lib = static_library('dc_patched', patched_nofpu, c_args: dc_args + dc_nofpu + patched_dirs)
dc_patched_fpu_lib = static_library('dc_patched_fpu', patched_fpu, c_args: dc_args + dc_fpu + patched_dirs)

# our code: -Werror (plan P1c.0 gate a)
ours = ['-Wall', '-Wextra', '-Wno-unused-parameter', '-Wno-missing-field-initializers',
  '-Wno-sign-compare', '-Werror']
backend_lib = static_library('backend_dc',
  'backend/dc/dm_lite.c', 'backend/dc/dc_backend.c', 'backend/dc/fpu.c', 'backend/dc/atom_lite.c',
  'backend/dc/dmub_host.c',
  c_args: dc_args + dc_nofpu + ours)
host_lib = static_library('host',
  'src/kernel/host.c', 'src/kernel/shim_impl.c', 'src/kernel/worker.c',
  'src/kernel/trace.c', 'src/kernel/carve.c', 'src/kernel/psp.c', 'src/kernel/probe.c',
  'src/kernel/scanout.c', 'src/kernel/modeset.c', 'src/kernel/gate_modeset.c',
  'src/kernel/gate_cursor.c', 'src/kernel/gfx_fw.c', 'src/kernel/gfx_ring.c', 'src/kernel/gfx.c',
  'src/kernel/gpu3d_dev.c', 'src/kernel/gpu3d_ring.c', 'src/kernel/gpu3d_fence.c', 'src/kernel/gpu3d_heap.c',
  'src/kernel/gpu3d_vm.c', 'src/kernel/gpu3d_submit.c', 'src/kernel/gpu3d_info.c',
  c_args: addon_args + haiku_inc + haiku_kernel_inc + dc_nofpu + ours + [
    isys, sysroot / 'headers/private/graphics/common',
    # P2a: vesa_info.h (the framebuffer driver's ioctls and shared info) and its Accelerant.h
    isys, sysroot / 'headers/private/graphics/vesa',
    isys, sysroot / 'headers/os/add-ons/graphics',
    '-I' + meson.project_source_root() / 'include', '-I' + meson.project_source_root() / 'shim'])

radeon_dcn = custom_target('radeon_dcn',
  input: [host_lib, backend_lib, dc_lib, dc_fpu_lib, dc_patched_lib, dc_patched_fpu_lib],
  output: 'radeon_dcn',
  command: link_cmd + ['--roots', files('tools/dc_roots.txt'), '-o', '@OUTPUT@', '@INPUT@'],
  build_by_default: true)

# ---- radeon_dcn.accelerant (P2a.5, plan 3.1): user space, linked against the box's libroot.so ----
accel_args = ['-std=gnu11', '-O2'] + ours + haiku_inc + [
  isys, sysroot / 'headers/private/graphics/common',
  isys, sysroot / 'headers/private/graphics/vesa',
  isys, sysroot / 'headers/os/add-ons/graphics',
  '-I' + meson.project_source_root() / 'include']
foreach a : target_args
  if a not in ['-D_KERNEL_MODE=1', '-mno-red-zone']
    accel_args += a
  endif
endforeach
accel_lib = static_library('accel_objs', 'src/accelerant/accelerant.c', c_args: accel_args)
custom_target('radeon_dcn.accelerant', input: accel_lib, output: 'radeon_dcn.accelerant',
  command: [py, link_addon, '--cc', cc.cmd_array()[0], '--objcopy', objcopy,
    '--kernel', sysroot / 'lib/libroot.so', '--glue', version_glue, '--user',
    '-o', '@OUTPUT@', '@INPUT@'],
  build_by_default: true)
