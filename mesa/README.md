# mesa/: RADV on Haiku over the gpu3d interface

The Mesa side of build-order steps 11 and 12 ([docs/3D-MESA-BACKEND-PLAN.md](../docs/3D-MESA-BACKEND-PLAN.md)).
This directory is the source of truth; a Mesa tree is always rebuilt from it with `apply.sh`.

## Layout

| Path | What |
|---|---|
| `PINS` | Mesa version, tarball URL and sha256; the RenkuOSPorts commit whose patches 6 and 7 stage B carries (patches 0001/0002) |
| `files/` | new files, at their paths in the Mesa tree |
| `files/src/amd/common/haiku/` | the `ac_drm_*` backend over `/dev/gpu/radeon_dcn_*` (`ac_haiku_*.c`, `gpu3d_client.[ch]`), the `amdgpu.h`, `xf86drm.h` and `sys/ioccom.h` stand-ins, `meson.build` |
| `files/src/amd/common/haiku/tests/` | `ac_info_probe` (stage A exit test, plan section 5), `radv_icd_smoke`, `radv_submit_test`, `radv_draw_test`, `radv_present_test` (stage B), `radv_compute_test` (step 13 C6) |
| `patches/` | `git format-patch` series of changes to existing Mesa files, applied in order: 0001-0012 (0001/0002 RenkuOS surface, 0003-0007 build, physical devices, winsys, RGP/SQTT, 0008 offer the renku surface, 0009 initialise the command-buffer lists before anything can fail, 0010 no task shaders and no DGC with a compute queue, 0011 headless swapchains use CPU images without libdrm, found by the Vulkan CTS, 0012 no transform feedback, primitives-generated or performance queries (no GDS/OA, no stable pstate) and maxMemoryAllocationCount 4096) |
| `apply.sh` | tarball + `patches/` + `files/` + `../include/gpu3d*.h` -> a git tree |
| `make_patchset.sh` | the same tree as one `mesa-<version>.patchset` (HaikuPorts / RenkuOSPorts form) |

`gpu3d.h` and `gpu3d_amdgpu.h` are not copied into `files/`: `apply.sh` takes them from this repository's
`include/`, so the kernel interface and its Mesa consumer cannot drift apart.

## Licence of the patches

Each patch in `patches/` follows the licence of the Mesa files it changes (MIT). The new files they add carry their own notice: `vulkan_renku.h` (0001) is "Apache-2.0 OR MIT", `wsi_common_renku.cpp` (0002) is MIT.

## Build (natively on Haiku)

Needs gcc/g++ 13, meson, ninja, `expat_devel` (without it meson downloads expat 2.5.0 as a subproject), python3 with mako, pyyaml and packaging, glslang (for RADV's BVH shaders) and
zlib/zstd headers. On hrev59866 (R1/beta6): `pkgman install mako_python3.14 pyyaml_python3.14
packaging_python3.14 glslang`.

```
sh mesa/apply.sh mesa-26.3.1.tar.xz ~/mesa-haiku     # checks the sha256 in PINS
cd ~/mesa-haiku
meson setup build -Dplatforms=haiku -Dvulkan-drivers=amd -Dgallium-drivers= \
  -Damd-use-llvm=false -Dllvm=disabled -Dglx=disabled -Degl=disabled -Dgbm=disabled \
  -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dbuild-tests=false --buildtype=debugoptimized
ninja -C build src/amd/common/haiku/tests/ac_info_probe
build/src/amd/common/haiku/tests/ac_info_probe            # [node] [cycles]
ninja -C build -j4                                         # all of it, libvulkan_radeon.so included (not more than -j4)
build/src/amd/common/haiku/tests/radv_icd_smoke build/src/amd/vulkan/libvulkan_radeon.so
build/src/amd/common/haiku/tests/radv_submit_test [device]   # needs vulkan_loader_devel and the ICD json below
build/src/amd/common/haiku/tests/radv_draw_test [iterations] [ppm]  # stage B3: pixel-exact triangle, offscreen
build/src/amd/common/haiku/tests/radv_present_test 60 fifo build/src/amd/vulkan/libvulkan_radeon.so
build/src/amd/common/haiku/tests/radv_compute_test [loop <s> | submit <k>]  # step 13 C6: the compute queue family
```

`ac_info_probe` needs the radeon_dcn driver with `gfx_bringup true`; it exits 0 when every check passed.
`radv_icd_smoke` (stage B0) dlopen()s the ICD, creates an instance and lists the physical devices.
`radv_submit_test` (stages B1, B2) goes through the system loader (`pkgman install vulkan_loader_devel`), which
reads ICD manifests from `add-ons/vulkan/icd.d` (e.g. `~/config/non-packaged/add-ons/vulkan/icd.d/`; or set
`VK_DRIVER_FILES`): copy `build/src/amd/vulkan/radeon_icd.x86_64.json` there with `library_path` set to the built
`libvulkan_radeon.so`. `device` stops after vkCreateDevice/vkGetDeviceQueue; without it, fill/copy, semaphores,
an empty submit and the idle waits are checked on the CPU. `radv_buffer_meta_path=-1` forces CP DMA for fill/copy
(the GFX11 default is a compute shader).
`radv_present_test` (stage B4) opens a BWindow, presents a rotating triangle through `VK_RENKU_surface` (patches 0001,
0002) for the given seconds and prints fps and CPU cost; run it from the desktop session or over ssh. It dlopen()s the
ICD, since Haiku's own loader does not know `VK_RENKU_surface`. The WSI blit runs on SDMA (radeon_dcn 0.3.0-17 or
later; earlier drivers hung SDMA on the high-VA IB, `RADV_DEBUG=nodma` kept it on GFX). Every 10 s it prints the team's
CPU per frame and area count (stage B5: a 10-minute run with no growth in either).
`radv_compute_test` (step 13 C6, needs the driver setting `gpu3d_user_compute true`) creates a device with the
graphics and the compute-only family (1) and checks on the CPU: dispatches by gid, a prefix sum and reduction, copy +
transform, push constants with four bindings, 64 dispatches with barriers, indirect dispatch (host- and GPU-written),
a timeline semaphore between the two queues both ways, fill/copy/update on the compute queue, and a headless
present that waits for two semaphores; then the SUBMIT cost
on each queue and the throughput of both. Its shaders are GLSL in comments, compiled offline to SPIR-V with
glslangValidator. `loop <s>` repeats the checks; `submit <k>` times one command buffer of k dispatches (the kernel's
compute IB check refuses a job over 64 Ki dwords, about 2,840 dispatch + barrier pairs).
`radv_draw_test` (stage B3) draws a triangle offscreen and checks every pixel off the edges on the CPU; it is also the
concurrent load of the B5 IMMEDIATE soak.

Last verified on RenkuOS hrev60072+1986 (haiku780, 2026-12-05).

The Khronos Vulkan CTS (deqp-vk) against this RADV: [cts/README.md](../cts/README.md).

## Changing the series

Work in the `apply.sh` tree: commit changes to existing files there, then
`git format-patch mesa-26.3.1..HEAD~1 -o <repo>/mesa/patches` (the last commit is `files/`), and copy
changed new files back into `files/`. Run `sh tools/license_gate.sh mesa` (also part of
`tools/check_build.sh`): every new file carries an MIT notice.
