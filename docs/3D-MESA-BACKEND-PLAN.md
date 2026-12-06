# 3D Mesa backend plan: RADV on the gpu3d interface (build-order steps 11 and 12)

Status: research note, 2026-12-05 (written before any Mesa code; stage A and stage B have since landed, see the two paragraphs after the title). Nothing in Mesa or in `src/` was changed by the research itself. Answers U6 and D10 of [3D-KERNEL-INTERFACE.md](3D-KERNEL-INTERFACE.md), and gives the stage A / stage B work plan.

Conventions. **FACT** = read from source or produced by a command run for this note (file:line or command given). **JUDGEMENT** = this note's conclusion. **UNVERIFIED** = not checked.

Inputs. Mesa **26.3.0 pristine tarball tree** at `~/src/mesa-26.3.0` (WSL; not a git repo). All `file:line` below are in that tree. The kernel note's lines cite Mesa `fa5a7cc1` and are off by a few lines in places. Toolchain `~/xtools/env.sh`, sysroot `~/haiku-sysroot-60072` (VERSION: hrev60072+1188). RenkuOS reference: RenkuOS/RenkuOSPorts `f9764475` (2026-11-26, "mesa: Vulkan presentation on RenkuOS"), read through `gh api`, read only. Probe work dir: `~/build/mesa-probe` (cross file, scratch copy `src/` of the Mesa tree with throw-away hacks, build dirs `b1`..`b3`, logs `ninja-b*.log`). The pristine tree was never modified.

**Stage A built (`8bcc119`, 2026-12-05).** The backend is in `mesa/files/src/amd/common/haiku/`; `ac_info_probe` passes on haiku780 (with `bbfccec` and `620ed6c`: DEV_INFO clocks and vram type from the kernel, SDMA 1). B0 `libvulkan_radeon.so` compiles except three objects, rows 20, 27 and 28 of the table in 1.2 (stage B). The `DEV_INFO` row of 2.2 is a starting point; the values that differ from the recording are listed in kernel note 4.3 and U8: `chip_rev` 0xc, `external_rev` 0xd (this box, as Linux computes them at the pinned commit; the recording is a 0x15bf rev 0x04 chip), `high_va_max` 0xffffffffffbf0000 (the recording's `0xffffffffffbfe000` is from an older kernel with a smaller `AMDGPU_VA_RESERVED_TOP`), `vram_type` DDR5 (not LPDDR5), clocks from the PMFW DPM table. Known gaps: Haiku returns negative errno (decided 2026-12-05: build Mesa with `B_USE_POSITIVE_POSIX_ERRORS`, not yet done), `-ENOMEM` equals `INT_MIN` and overflows, `BO_METADATA` unsupported in the kernel, 256 BOs per `SUBMIT`, syncobjs typed on first use, `has_userptr` advertised while `create_bo_from_user_mem` is `ENOSYS`, `ac_drm_bo_va_op` stubbed. Native builds on haiku780 use `ninja -j4`.

**Stage B built (`297ddec`..`614e4d6`, 2026-12-05; step 12 B0-B5 done).** RADV runs on the 780M through the backend: the series is RenkuOS patches 6 and 7 verbatim (0001/0002, RenkuOSPorts `f9764475`), our 0003-0007, 0008 (RADV offers the renku surface), 0009 (`radv_create_cmd_buffer` initialises the lists its destroy walks before anything can fail, `9574ce2`), 0010 (no task shaders and no DGC with a compute queue on Haiku, `122594b`) and 0011 (headless swapchains use CPU images without libdrm, found by the Vulkan CTS, `a94679d`); the series is 0001-0011. The errno decision was implemented (`B_USE_POSITIVE_POSIX_ERRORS` plus `libposix_error_mapper`); on Haiku the fd/dma-buf external memory, semaphore and fence, `map_memory_placed`, `physical_device_drm` and `external_memory_host` (`has_userptr` false) are off, sparse is left on (PRT untested in the kernel), and RGP/SQTT finish only when initialised. B2: fill/copy are ACO compute shaders on GFX11, the first real shaders on this GPU (CP DMA also passes). B3: pixel-exact triangle, 150,000 iterations. B4: a rotating triangle in a BWindow, 60.0 fps; the app dlopen()s the ICD because no packaged loader has `VK_RENKU_surface` (HaikuPorts `vulkan_loader` 1.4.367 lacks it; RenkuOSPorts has a 1.4.369 loader patchset, not packaged). B5: 10-minute FIFO and IMMEDIATE soaks pass on RenkuOS (hrev60072+1986), 0.3.0-17. RADV's SDMA WSI blit hang was the kernel's SDMA IB address (not sign-extended above `0x800000000000`, `0a89989`); `RADV_DEBUG=nodma` is no longer needed. Details, results and open items: kernel note section 8, step 12. Open items: the `radv_create_cmd_buffer` crash and the handle-lookup slowdown are fixed (0009, `9574ce2`); the compute queue family is verified by `radv_compute_test` (step 13 C6, `122594b`) behind the driver setting `gpu3d_user_compute` (off by default); multiple queues, depth, blend, MSAA, vertex buffers and descriptors untested.

## 0. Summary

1. **U6 answered: the DRM assumption outside `ac_drm_*` is small and mostly mechanical.** About 30 places in 16 files, plus 8 meson lines (table, 1.2). The Vulkan runtime and the WSI need **no** DRM change on Haiku, because `util/libdrm.h` is a ready no-op shim, `HAVE_LIBDRM` is undefined when the host system is `haiku` (`meson.build:160`), and the runtime already has a `physical_devices.enumerate` hook (`vk_instance.c:445-453`). The real work is `ac_haiku_*.c` (the 59 functions), an `amdgpu.h` shim, a Haiku enumerator in RADV, the zero-IB submit path, and one `mmap` branch. Estimate: **about 300-350 changed lines in existing Mesa files**, plus **about 2,400 lines of new files** (section 1.6).
2. **37 of the 59 are real; 22 are stubs** that RADV never reaches on the first-triangle path (section 2.3). Stage A's harness needs only 16 real ones.
3. **LLVM is not needed.** `-Dllvm=disabled -Damd-use-llvm=false` configures (command output, section 3.3), ACO is the only compiler, and `AMD_LLVM_AVAILABLE=0` is on the compile line.
4. **The blocking toolchain finding: the cross toolchain is C only.** `~/xtools` has `cc1` but no `cc1plus`; neither it nor the sysroot has C++ headers, libstdc++, libgcc_s, libnetwork, libbe or zlib. A RADV-only build still has 65 C++ objects (45 ACO, 16 addrlib, 4 util). Stage A's harness links `libamd_common`, which contains addrlib (C++). **JUDGEMENT:** build stages A and B natively on the Haiku box (gcc 13.3, g++, meson, ninja, python3 exist there) or add a C++ cross compiler plus Haiku's `libstdc++.so`/`libgcc_s.so.1`; decide before step 11 starts (section 3.1).
5. **Base on the RenkuOS patchset, but only patches 6 and 7** (`VK_RENKU_surface`, platform + WSI back end). `git apply --check` of all eight against pristine 26.3.0: patches 1,2,3,5,6,7,8 apply; 4 needs 3 first (it is a sequence, expected). Take 6 and 7 verbatim; they are independent of the amdgpu files. The RenkuOS recipe is 26.3.1; move to 26.3.1 before stage B.
6. **Where the code lives: option (c), new files vendored in this repo plus a small patch series, developed on a WSL git branch (a) and exported.** Section 4.
7. **A kernel gap for stage A that nobody has listed:** `GPU3D_AMDGPU_INFO` answers only `GPUVM_FAULT` and `GPU3D_AMDGPU_BO_METADATA` returns `B_UNSUPPORTED` (`src/kernel/gpu3d_dev.c:2805-2824,2877`, "step 11"). The kernel side of step 11 is therefore not done. **Mesa ships a recorded Linux `drm_amdgpu_info_device` for this exact chip** (`amdgpu_devices.c:2317-2445`, `"phoenix"`, device id `0x15bf`), which answers U8 and gives the exit test its reference values (section 5).

## 1. U6: every DRM / libdrm / dma-buf / sync_file assumption for a RADV-only build

### 1.1 How the probe was run (FACT)

`meson setup` with a cross file for `x86_64-linux-gnu-gcc-13` (host machine `haiku`/x86_64), `-Dvulkan-drivers=amd -Dgallium-drivers= -Dplatforms=haiku -Damd-use-llvm=false -Dllvm=disabled -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dbuild-tests=false`, then `ninja -k 0`. The classification below combines grep (every location) with the compiler's first errors (what actually breaks). 776 ninja targets, 620 C objects, 65 C++ objects.

### 1.2 Classification

Legend: **SEAM** = inside `ac_drm_*` (replaced by `ac_haiku_*.c`), **WINSYS** = `src/amd/vulkan/winsys/amdgpu`, **RADV** = RADV proper, **VKRT** = `src/vulkan/runtime`, **WSI**, **UTIL** = `src/util`, **BUILD** = meson. "Compile result" is from the probe (b2 = no shims, b3 = with header shims).

| # | Where (26.3.0) | What it assumes | Class | Remedy | Compile result |
|---|---|---|---|---|---|
| 1 | `meson.build:781-784` (`_libdrm_checks['amdgpu']['enabled']`), `:826-838` | `libdrm_amdgpu` pkg-config dependency is required when `with_amd_vk and not with_platform_windows` | BUILD | add `and not with_platform_haiku` (the Windows precedent is the same condition) | **configure fails** at `meson.build:831` without it |
| 2 | `meson.build:1944-1946` | `cc.find_library('network')` for `with_platform_haiku` | BUILD | none needed on a real Haiku; sysroot lacks `libnetwork.so` | configure fails on the cross sysroot (stub lib used in the probe) |
| 3 | `meson.build:160` | `system_has_kms_drm` is false for `haiku`, so `dep_libdrm = null_dep`, no `HAVE_LIBDRM` | BUILD | none (this is what makes UTIL/VKRT/WSI clean) | good |
| 4 | `src/amd/vulkan/meson.build:221-229,291`; `src/amd/common/meson.build:208,244,285,302` | winsys files unless Windows; `ac_linux_drm.c` unless Windows; `dep_libdrm_amdgpu` on libs | BUILD | Haiku branch: add `ac_haiku_*.c` instead of `ac_linux_drm.c`; `dep_libdrm_amdgpu` is `null_dep` anyway | n/a |
| 5 | `src/vulkan/runtime/meson.build:58-60` | `vk_drm_syncobj.c` built only if `dep_libdrm.found()` | BUILD/VKRT | build it for Haiku too (RADV's winsys calls `vk_drm_syncobj_get_type`, `vk_drm_syncobj_copy_payloads`) | would be an undefined symbol at link |
| 6 | `vk_drm_syncobj.c:27-31` | `<xf86drm.h>`, `drm-uapi/drm.h`, `util/libsync.h` | VKRT | `util/libdrm.h` instead of `xf86drm.h`; `drm.h` needs `sys/ioccom.h` (row 12) | not built in the probe |
| 7 | `vk_drm_syncobj.c:659-706` (`_from_provider`), `:711-714` (`vk_drm_syncobj_get_type(fd)`) | provider path is fd-free and works with a Haiku provider; the fd variant calls `util_sync_provider_drm` which returns `NULL` without `HAVE_LIBDRM` (`u_sync_provider.h:38-46`) | VKRT/WINSYS | RADV must call `_from_provider` (row 18) | n/a |
| 8 | `vk_instance.c:26` `util/libdrm.h`; `:413-441` `drmGetDevices2` loop; `:445-460` | DRM enumeration | VKRT | **no change**: `libdrm.h` is the no-op shim, and the loop is skipped when the driver sets `physical_devices.enumerate` (`vk_instance.h:140-155`) | compiled fine in b2/b3 |
| 9 | `src/vulkan/wsi/meson.build:4-6`; `wsi_common.c:327,411,461,575,914,1030,2229,2259,2879` | `wsi_common_drm.c` and all dma-buf / syncobj paths are `#ifdef HAVE_LIBDRM` | WSI | **no change**; RADV passes `wsi_master_fd = -1` (`radv_wsi.c:100`) and `wsi_device_setup_syncobj_fd(.., -1)` (`:112`) | compiled fine |
| 10 | `src/util/os_drm.h:19,31-48` | unconditional `<xf86drm.h>`, `DRM_IOC*`, 3-argument `ioctl()` | UTIL | `#if !defined(__HAIKU__)` or the shim (row 12). Note Haiku's `ioctl` is `(fd, op, buf, len)` and a 3-argument call passes `len = 0` (`headers/posix/unistd.h:380-390`), which the gpu3d driver would see | **error**: `xf86drm.h` not found |
| 11 | `src/util/libsync.h` (`_IOWR` at `:116`, `SYNC_IOC_MERGE` at `:160`) | defines `sync_file` ioctls itself but needs `_IOWR` | UTIL | pulled in by `vk_drm_syncobj.c:31` and `radv_amdgpu_cs.c:9`; header shim gives `_IOWR`; RADV zero-IB patch removes the only real use | **error** without `_IOWR` |
| 12 | `include/drm-uapi/drm.h:36-51` | non-Linux branch includes `<sys/ioccom.h>` (BSD) which Haiku lacks; reached by `amdgpu_drm.h:35` and `drm_fourcc.h:27` | UTIL/include | a `sys/ioccom.h` shim giving `_IOC/_IO/_IOR/_IOW/_IOWR` (about 25 lines), or a three-line `drm.h` condition | **98 of the 99 failures in b2** |
| 13 | `src/util/log.c:155` | `mkstemps()` | UTIL | **UNVERIFIED on a real Haiku**: not declared in sysroot-60072 `stdlib.h` (`grep` empty), so Mesa's own `log.c` fails with `-Werror=implicit-function-declaration`; RenkuOS builds the same file, so the box's real header may differ | **error** in b2 |
| 14 | `src/util/compress.c:34`, `crc32.c:37`, `perf/u_trace.c:42` | `<zlib.h>` | UTIL | environment: zlib devel package missing from the sysroot (`-Dshader-cache=disabled -Dzlib=disabled` makes configure pass; shader cache then requires zlib or zstd, `meson.build:1886`) | **error** in b2 |
| 15 | `src/amd/common/ac_linux_drm.h:11-14` | `#if !defined(_WIN32)` includes `drm-uapi/amdgpu_drm.h` and libdrm's `amdgpu.h`; `#else` (`:16-321`) re-declares the needed constants and structs; `:329-331` makes every function a `static inline` stub for Windows through `util/u_stub.h` | SEAM | Haiku takes the non-Windows branch (RADV's winsys includes `amdgpu_drm.h` itself, so the structs must be the real ones) and gets an `amdgpu.h` shim declaring what libdrm's header declares (list in 2.5) | **error**: `amdgpu.h` not found (8 files) |
| 16 | `src/amd/common/ac_linux_drm.c` (1,129 lines): `:7` `os_drm.h`; about 30 `drm_ioctl_write[_read]`/`amdgpu_*` calls; `:1095-1120` `drmFreeDevice`/`drmGetDevice2` in `ac_drm_query_pci_bus_info` | the whole libdrm_amdgpu + ioctl implementation | SEAM | **replaced** by `ac_haiku_*.c` (not patched) | compile errors are moot |
| 17 | `src/amd/common/ac_gpu_info.c:35-57` (`#ifdef _WIN32` stubs for `drmGetCap`, `drmGetDevice2`, `drmFreeDevice`, `drmGetFormatModifierName`, else `<xf86drm.h>`); `:62-66`, `:1640` (`has_modifiers(fd)`) | libdrm DRM caps | SEAM | extend the `#ifdef _WIN32` to `|| defined(__HAIKU__)` (3 lines); modifiers stay false | **error** (include) |
| 18 | `ac_surface.c:5308`, `ac_video.c` | `drmGetFormatModifierName`; `ac_video.c` includes `ac_linux_drm.h` | SEAM | same shim/guard as 17 | **error** (shim missing) |
| 19 | `src/amd/vulkan/radv_physical_device.h:33,160-164` | `<xf86drm.h>`; `drmPciBusInfo bus_info`, `dev_t primary_devid/render_devid`, `available_nodes` | RADV | `util/libdrm.h` (already has `drmPciBusInfo`); keep the fields | **87 of the RADV failures in b2** |
| 20 | `radv_physical_device.c:17` `<sys/sysmacros.h>` (absent on Haiku); `:2478-2490` `VkPhysicalDeviceDrmPropertiesEXT` with `major()/minor()` | DRM node numbers | RADV | `#ifndef __HAIKU__` and do not advertise `VK_EXT_physical_device_drm` | **error**: `major`/`minor` undeclared (b3) |
| 21 | `radv_physical_device.c:2597-2650` (`radv_physical_device_try_create`: `open(nodes[RENDER])`, `drmGetVersion().name` must be `amdgpu`/`virtio_gpu`) and `:2860-2890` (`stat` of both nodes, `st_rdev`) | DRM node discovery | RADV | Haiku variant: open `/dev/gpu/...`, `GET_INFO.driver_id == GPU3D_DRIVER_AMDGPU`, no stat | not reached in probe |
| 22 | `radv_physical_device.c:2708-2726` | `KHR_display`: `open(nodes[PRIMARY])`, `DRM_AMDGPU_INFO` ioctl, `os_dupfd_cloexec(fd)` | RADV | not enabled on Haiku (`instance->vk.enabled_extensions.KHR_display` stays false) | same |
| 23 | `radv_physical_device.c:2958-2985` (`create_drm_physical_device`) and `radv_instance.c:324` (`try_create_for_drm = create_drm_physical_device`) | DRM enumeration entry point | RADV | set `instance->vk.physical_devices.enumerate = radv_haiku_enumerate` (new function, scans `/dev/gpu`) and leave `try_create_for_drm` NULL | n/a |
| 24 | `radv_physical_device.c:3225-3260` (`radv_create_drm_device_locked`) and `radv_device.c:1338-1366` (`radv_create_winsys`) | both call `drmGetDeviceFromDevId(pdev->render_devid)` then `open()` | RADV | store the node path in `radv_physical_device` at enumeration; `open(path)` | `drmFreeDevice` undeclared error (b3) |
| 25 | `radv_device.c:17` `<sys/inotify.h>` and `:393-480` (shader-replace file notifier) | Linux inotify | RADV | `#ifndef __HAIKU__` around the notifier (about 8 lines); this one grep of `drm` words would **not** find | not reached (hidden behind the first error of the file); `sys/inotify.h` is absent from the sysroot (`find headers -name 'inotify*'` empty), so it **will** fail |
| 26 | `radv_amdgpu_winsys.c:14,23` `amdgpu_drm.h`, `vk_drm_syncobj.h`; `:195` `get_fd`; `:244` `ws->fd`; **`:360` `vk_drm_syncobj_get_type(fd)`**; `:322-371` (`radv_amdgpu_winsys_query_info(fd,...)` calls `ac_query_gpu_info(fd, dev, ...)`) | fd based sync type | WINSYS | `:360` -> `vk_drm_syncobj_get_type_from_provider(ac_drm_device_get_sync_provider(dev))` (the function exists, `vk_drm_syncobj.c:659`); the `fd` argument stays an int (the node fd) | n/a |
| 27 | `radv_amdgpu_bo.c:20,25` `xf86drm.h`, `os_drm.h`; **`:743-748`** `drm_ioctl_write_read(fd, DRM_AMDGPU_GEM_MMAP)` + `mmap(fd, addr_ptr)`; `:725-739` virtio branch shows the shape; `:763-770` unmap with `mmap(PROT_NONE, MAP_FIXED)` | raw GEM mmap | WINSYS | Haiku branch calls `ac_drm_bo_cpu_map` / `ac_drm_bo_cpu_unmap` (the virtio branch does exactly this); `use_fixed_addr` needs `GPU3D_MAP_FIXED` (exists) or must be refused | **error** (headers) |
| 28 | `radv_amdgpu_cs.c:9` `<libsync.h>`; **`:1182-1262`** `radv_amdgpu_cs_submit_zero`: `ac_drm_cs_syncobj_export_sync_file[2]`, `sync_accumulate`, `ac_drm_cs_syncobj_import_sync_file`; only caller `:1334` | sync_file merging for submits with no IB | WINSYS | Haiku path: one `gpu3d` dependency job (`SUBMIT` with `chunk_count = 0`, waits = queue timeline + semaphores, signals = semaphores + next queue point). The kernel built this at step 8. About 50 lines | **error** (`libsync.h` not on include path) |
| 29 | `radv_amdgpu_cs.c:1602,1717`, `radv_amdgpu_bo.c:74` | `DRM_SYNCOBJ_CREATE_SIGNALED`, `DRM_SYNCOBJ_WAIT_FLAGS_*` values from `drm.h` | WINSYS | keep (constants only; needs row 12) | n/a |
| 30 | `radv_amdgpu_*.c`, `radv_physical_device.c:40`: `drm-uapi/amdgpu_drm.h` | used as the **struct vocabulary** (`drm_amdgpu_cs_chunk*`, `drm_amdgpu_info_*`, `AMDGPU_*` ids) | WINSYS/SEAM | keep; D2 already decided to vendor this header (`upstream/linux/include/uapi/drm/amdgpu_drm.h` exists in the repo) | needs row 12 |
| 31 | `radv_android.c`, `vk_android.c`, `dma_buf` words in `radv_device.c:1884` (`buffer_get_fd`), `radv_device_memory.c:127,244` | dma-buf import/export for external memory | RADV/WINSYS | `ac_drm_bo_export/import` return `-ENOSYS`; do not advertise `VK_KHR_external_memory_fd`/`VK_EXT_external_memory_dma_buf` (D5) | android files are not built |

Not an assumption (grep false positives): `radv_formats.c`, `radv_image.c` (`drmFormatModifier*` are Vulkan struct fields), `vk_image.c:27` (`drm_fourcc.h`, header only, compiled fine).

### 1.3 What the probe proves about the rest (FACT)

* With the three shim headers of 1.4 and `-Dshader-cache=disabled`, 767 of 776 targets built in b3 (first run) and the remaining 9 were all one cause: missing `amdgpu.h` / `os_drm.h` (rows 10,15). Everything else, including `src/amd/compiler` (ACO), NIR, the Vulkan runtime and WSI, produced no Haiku-specific compile error. **Caveat:** the 65 C++ objects were compiled by the **native aarch64 g++** against Linux headers (the fake `cpp` of the probe), so they prove only "ACO and addrlib are valid C++ in this tree", not "they build for Haiku".
* `libvulkan_radeon.so` was **not** linked (not attempted; the C++ objects are aarch64).

### 1.4 Line-count estimate (JUDGEMENT, from the rows)

| Part | Existing-file lines changed (added + removed) | New lines |
|---|---|---|
| meson (rows 1,4,5, new test dir) | about 30 | 0 |
| header/include fixes (rows 6,10,17,18,19) | about 25 | 0 |
| `ac_linux_drm.h` Haiku branch (row 15) | about 12 | 0 |
| RADV proper (rows 20-25) | about 150 (try_create is the bulk) | about 130 (`radv_haiku_device.c`: scan, open, store path) |
| WINSYS (rows 26-28) | about 90 (zero-IB path is the bulk) | 0 |
| **Existing files total** | **about 300-350** | |
| `ac_haiku_*.c` + shims + provider (section 2) | | about 2,400 |
| RenkuOS patches 6+7, carried unchanged | | about 1,300 added (`wsi_common_renku.cpp` 710, headers 61, vk.xml 33, ...) |

Calibration: `ac_linux_drm.c` is 1,129 lines and the virtio seam backend (`src/amd/common/virtio/`) is 1,606 lines (`wc -l`).

### 1.5 Corrections to the kernel note's section 4.4

* Add row 25 (inotify) and row 20 (`sys/sysmacros.h`): both are compile errors that the earlier grep for DRM names could not find.
* Add rows 5-6: `vk_drm_syncobj.c` is not built without libdrm (`runtime/meson.build:58`), which the note did not say.
* `radv_physical_device.c` already has a `#ifdef _WIN32 typedef void *drmDevicePtr` (`:37-44`). The `enumerate` hook means the Haiku enumerator does not need `try_create(drm_device)` to keep its signature at all.
* The kernel note's "about 70 vs 59 functions" correction is right (`grep -c ^MESAPROC ac_linux_drm.h` = 59).

### 1.6 The shim headers (stage A deliverable, list from compiler errors)

Needed by files other than `ac_linux_drm.c` (FACT, from b3 errors), all of which a Haiku `amdgpu.h` + `xf86drm.h`-shim must define:

* `struct amdgpu_heap_info` (`radv_amdgpu_winsys.c`: `struct amdgpu_heap_info heap = {...}`; `ac_linux_drm.h:313-318` only forward declares it), `struct amdgpu_cs_fence` (`radv_amdgpu_cs.h`: field `fence`), `struct amdgpu_bo_info` and `struct amdgpu_bo_metadata` (used by value, `radv_amdgpu_bo.c:890,1004,1165`), `struct amdgpu_gpu_info` with its full member list (`ac_linux_drm.c` fills it; the Windows branch has it at `ac_linux_drm.h:287-318`), `AMDGPU_VA_RANGE_{HIGH,32_BIT,REPLAYABLE}`, `AMDGPU_TIMEOUT_INFINITE`, `AMDGPU_QUERY_FENCE_TIMEOUT_IS_ABSOLUTE`, handle typedefs (`amdgpu_device_handle`, `amdgpu_bo_handle`, `amdgpu_context_handle`, `amdgpu_va_handle`), enums `amdgpu_bo_handle_type`, `amdgpu_gpu_va_range`, `amdgpu_sw_info`.
* `major()`/`minor()` (sysmacros), `drmGetCap`, `drmFreeDevice`, `drmGetDevice2`, `drmGetFormatModifierName` only if the guards of rows 17/18/24 are not applied.
* Where it lives: a directory `src/amd/common/haiku/` added to the include path of the amd targets only (not the global path), so a future real libdrm on Haiku would not collide.

## 2. Stage A: exact file list (step 11)

All new files MIT, `SPDX-License-Identifier: MIT`, `Copyright 2026 Druware`. Paths are in the Mesa tree; the repo copies are in `mesa/files/` (section 4).

### 2.1 Files

| File (Mesa tree) | Lines (est.) | Responsibility | gpu3d ops |
|---|---|---|---|
| `src/amd/common/haiku/gpu3d_client.c`, `gpu3d_client.h` | 400 | The "small client library" of kernel note 3.5: node scan (`/dev/gpu/**`), `open`, `GET_INFO`, `CLIENT_INIT` (request `BO_SHARE|FENCE_SHARE|CPU_COHERENT|CLIENT_VM|USER_FENCE`), `ioctl(fd, op, buf, len)` wrapper, `status_t -> errno` map (`B_TIMED_OUT -> -ETIME`, `B_NO_MEMORY -> -ENOMEM`, `B_CANCELED -> -ECANCELED`, `B_NOT_ALLOWED -> -EACCES`, `B_DEV_INVALID_IOCTL`/ENOTTY -> `-ENOSYS`), the only file that includes `gpu3d.h` | `GET_INFO`, `CLIENT_INIT` |
| `src/amd/common/haiku/ac_haiku_device.c` | 250 | `ac_drm_device` struct, `ac_drm_device_initialize` (**reports major 3, minor >= `AC_AMDGPU_DRM_MINOR` = 59**: `ac_gpu_info.c:1503-1506` asserts major == 3 and fails below 59, so the kernel note's "major/minor = `GPU3D_API_VERSION`" cannot be used), `_get_sync_provider`, `_get_cookie`, `_get_fd`, `_deinitialize`, `ac_drm_get_marketing_name` (table keyed by PCI ids `1002:15bf` -> `"AMD Radeon 780M Graphics"`; `amdgpu_devices.c:2327-2358` has the id), `ac_drm_query_pci_bus_info` (from `GET_INFO.pci_location`) | `GET_INFO` |
| `src/amd/common/haiku/ac_haiku_query.c` | 450 | `ac_drm_query_info`, `_read_mm_registers`, `_query_hw_ip_count/_info`, `_query_firmware_version`, `_query_gpu_info` (composes `struct amdgpu_gpu_info` from `DEV_INFO` + `GB_ADDR_CONFIG` as libdrm's `amdgpu_query_gpu_info` does, `ac_linux_drm.c:681-760` area), `_query_heap_info`, `_query_sw_info` (`address32_hi`: from `DEV_INFO.high_va_offset`; libdrm behaviour U9), `_query_has_vm_always_valid` (true), `_query_uq_fw_area_info` (stub) | `GPU3D_AMDGPU_INFO` (ids of 4.3) |
| `src/amd/common/haiku/ac_haiku_bo.c` | 400 | `ac_drm_bo_alloc` (preferred_heap -> `GPU3D_DOMAIN_*`, `AMDGPU_GEM_CREATE_*` -> common + driver flags; **no `GPU3D_BO_CPU_MAP`**), `_bo_free`, `_bo_cpu_map/_unmap` (per-BO cache of address, `BO_MAP`/`BO_UNMAP`; must `BO_UNMAP` before `fork`, K1), `_bo_wait_for_idle`, `_bo_set_metadata`, `_bo_query_info`, the BO handle table (`ac_drm_bo.abo` = pointer to it), `bo_export/import/create_bo_from_user_mem` stubs | `BO_CREATE/CLOSE/MAP/UNMAP/WAIT_IDLE/QUERY`, `GPU3D_AMDGPU_BO_METADATA` |
| `src/amd/common/haiku/ac_haiku_va.c` | 250 | VA manager: port of libdrm `amdgpu_vamgr` (first-fit with alignment and required base over `[va_start, va_end]`, high range only, 32-bit and replayable ranges per `DEV_INFO`), `ac_drm_va_range_alloc/free/query`, `ac_drm_bo_va_op[_raw][2]` (`VA_OP`, synchronous, then `FENCE_SIGNAL(vm_timeline_syncobj, point)` in userland; `in_syncobjs` must be 0, `radv_amdgpu_bo.c:64-65`). Host-testable (no ioctl in the allocator). Note `va_end` in `GET_INFO` is `0xffffffffffbeffff` (kernel note 3.3 (c)) but Linux reports `high_va_max = 0xffffffffffbfe000` (`amdgpu_devices.c:2396`): the manager must clamp to the kernel's value | `GPU3D_AMDGPU_VA_OP` |
| `src/amd/common/haiku/ac_haiku_cs.c` | 450 | `ac_drm_cs_ctx_create2/free` (priority map), `_cs_submit_raw2` (chunk translation: `AMDGPU_CHUNK_ID_IB` -> one `GPU3D_AMDGPU_CHUNK_IB` array, `FENCE` -> `USER_FENCE`, `BO_HANDLES` -> `bos[]`, `SYNCOBJ_TIMELINE_WAIT/SIGNAL` and `SYNCOBJ_IN/OUT` -> `waits[]/signals[]`; `*seq_no` = reply `point`; the `-ENOMEM` retry contract and `-ECANCELED`/`-ETIME`), `_cs_query_fence_status` (queue fence cache from `CONTEXT_GET_FENCE`, `FENCE_WAIT`), `_cs_chunk_fence_info_to_data`, `_cs_query_reset_state2` | `CONTEXT_CREATE/DESTROY/GET_FENCE/QUERY_STATE`, `SUBMIT`, `FENCE_WAIT` |
| `src/amd/common/haiku/ac_haiku_sync.c` | 350 | The 14-op `struct util_sync_provider` (kernel note 3.5) over `FENCE_*`: `create`, `destroy`, `wait`, `timeline_wait`, `timeline_signal`, `signal`, `reset`, `query`, `transfer`, `finalize`, `clone` (dup of the fd, `CLIENT_INIT` again is **not** allowed on the same file, so `clone` must share the client; JUDGEMENT: refcount the device), `handle_to_fd`, `fd_to_handle`, `import_sync_file`, `export_sync_file` = NULL/`-ENOSYS`; plus the `ac_drm_cs_create_syncobj2`, `_destroy_syncobj`, `_syncobj_timeline_wait`, `_syncobj_query2`, `_syncobj_transfer`, `_syncobj_wait`, `_syncobj_*_sync_file*` wrappers (`ac_linux_drm.c:455-521` shape). `provider->timeline_wait != NULL` makes `info.has_timeline_syncobj` true (`ac_gpu_info.c:1631`) | `FENCE_CREATE/DESTROY/SIGNAL/WAIT/QUERY/RESET/TRANSFER` |
| `src/amd/common/haiku/ac_haiku_stubs.c` | 80 | the 22 stubs of 2.3, each `return -ENOSYS` (or the u_stub `-1`), so link never fails | none |
| `src/amd/common/haiku/amdgpu.h`, `sys/ioccom.h`, `xf86drm.h` (shims) | 200 | section 1.6; `xf86drm.h` is `util/libdrm.h` plus the few `drm*` stubs | none |
| `src/amd/common/haiku/meson.build` + edits in `src/amd/common/meson.build` | 20 | `if with_platform_haiku: files += haiku/*.c else ac_linux_drm.c`; include dir; test executable (2.4) | none |
| `src/amd/common/haiku/tests/ac_info_probe.c` | 300 | stage A harness (section 5) | all of the above |
| `ac_linux_drm.h` Haiku branch (edit) | 12 | `#elif defined(__HAIKU__)` includes `amdgpu_drm.h` and the shim `amdgpu.h` | none |

New total: about 2,400 lines of which about 1,100 (VA manager, provider table, chunk translation, errno map) are host-testable without a kernel.

### 2.2 Dependencies on kernel work not yet done

| Needed by | Kernel state (FACT, `src/kernel/gpu3d_dev.c`) |
|---|---|
| every `query_*` | `GPU3D_AMDGPU_INFO` implements only `GPUVM_FAULT` (`:2805-2824`); `DEV_INFO`, `MEMORY`, `VRAM_GTT`, `*_USAGE`, `HW_IP_INFO/COUNT`, `FW_VERSION`, `READ_MMR_REG`, `MAX_IBS`, `TIMESTAMP` and the zero counters are `B_UNSUPPORTED` ("until step 11") |
| `bo_set_metadata/bo_query_info` | `GPU3D_AMDGPU_BO_METADATA` returns `B_UNSUPPORTED` (`:2877`) |
| `AMDGPU_INFO_DEV_INFO` values | take them from the recorded Linux entry (`amdgpu_devices.c:2317-2445`): `ids_flags 0x1d`, `virtual_address_offset 0x10000`, `virtual_address_max 0x800000000000`, `pte_fragment_size 2 MiB`, `gart_page_size 4096`, `high_va_offset 0xffff800000000000`, `high_va_max 0xffffffffffbfe000` (recording only; we report `0xffffffffffbf0000`), `wave_front_size 32`, `num_shader_visible_vgprs 1024`, `num_cu_per_sh 6`, `num_tcc_blocks 4`, `tcp 32 / sqc data 16 / sqc inst 32 / gl1c 256 / gl2c 2048`, `mall_size 0`, `family GC_11_0_1 (148)`, `external_rev 0x0a`, `chip_rev 0x09` (recording only; this box is 0xd / 0xc), `pci_rev 0x04`, `num_shader_engines 1`, `num_shader_arrays_per_engine 2`, `cu_active_number 12`, `cu_bitmap {0x3f,0x3f}`, `num_rb_pipes 4`, `enabled_rb_pipes_mask 0xf`, `num_hw_gfx_contexts 8`, `gpu_counter_freq 99810`, `vram_type 12 (LPDDR5)` (this box: DDR5), `vram_bit_width 128`; HW IP: gfx `ib_start_alignment 32, ib_size_alignment 32, available_rings 0x1`, compute `available_rings 0xf` (we report **0** until MES), `ip_discovery_version 0xb0001`; `GB_ADDR_CONFIG` `0x263e = 0x00000242`; fw ME 40/35, PFP 49/35, MEC 40/35 in that recording (the loaded firmware's own headers decide ours). This resolves U8 for the fields RADV reads; U8's "derivation" part still belongs to the kernel implementer |
| `ac_drm_va_range_*` limits | `GET_INFO.va_start/va_end` exist (`gpu3d.h`) |

### 2.3 Which of the 59 are stubs

**Real for stage A (harness reads through `ac_query_gpu_info`, 16):** `device_initialize`, `device_get_sync_provider`, `device_get_cookie`, `device_get_fd`, `device_deinitialize`, `query_info`, `read_mm_registers`, `query_hw_ip_count`, `query_hw_ip_info`, `query_firmware_version`, `query_gpu_info`, `query_sw_info`, `query_pci_bus_info`, `query_has_vm_always_valid`, `get_marketing_name`, `query_heap_info`. (`ac_gpu_info.c` calls exactly these plus `query_uq_fw_area_info`: FACT, `grep -o "ac_drm_[a-z_0-9]*" ac_gpu_info.c`.)

**Real for the first triangle, in addition (21):** `bo_alloc`, `bo_free`, `bo_cpu_map`, `bo_cpu_unmap`, `bo_wait_for_idle`, `bo_set_metadata`, `bo_query_info`, `bo_va_op_raw`, `bo_va_op_raw2`, `va_range_alloc`, `va_range_free`, `cs_ctx_create2`, `cs_ctx_free`, `cs_submit_raw2`, `cs_query_fence_status`, `cs_chunk_fence_info_to_data`, `cs_create_syncobj2`, `cs_destroy_syncobj`, `cs_syncobj_timeline_wait`, `cs_syncobj_query2`, `cs_syncobj_transfer`.

That is **37 real**. **22 stubs** (never called by RADV or the harness on this path, or unsupported by design):

| Stub | Return | Why it is safe |
|---|---|---|
| `bo_export`, `bo_import`, `create_bo_from_user_mem` | `-ENOSYS` | no external memory (D5, U11) |
| `cs_syncobj_export_sync_file`, `_export_sync_file2`, `_import_sync_file`, `cs_import_syncobj` | `-ENOSYS` | no fds (D5); the only RADV caller is the zero-IB path, patched (row 28) |
| `cs_syncobj_wait` | implement via provider (3 lines) or `-ENOSYS` | no RADV caller (kernel note 4.2: "none") |
| `cs_ctx_stable_pstate` | `-ENOSYS` | profiling only |
| `cs_query_reset_state2` | map `CONTEXT_QUERY_STATE` (cheap) or `-ENOSYS` | not called by RADV (kernel note 4.2) |
| `bo_va_op`, `va_range_query` | `-ENOSYS` | no caller |
| `query_sensor_info`, `query_video_caps_info`, `query_gpuvm_fault_info` | `-ENOSYS` | RADV asks `query_info(GPUVM_FAULT)` instead (`radv_amdgpu_winsys.c:88-91`) |
| `vm_reserve_vmid`, `vm_unreserve_vmid` | `-ENOSYS` | SQTT/SPM only |
| `query_uq_fw_area_info`, `create_userqueue`, `free_userqueue`, `userq_signal`, `userq_wait` | `-ENOSYS`; `info.has_userq` stays false because `userq_ip_mask == 0` | `ac_gpu_info.c:1535-1540` |

### 2.4 SDMA / transfer queue (U1 consequence)

FACT: RADV's transfer queue is opt-in. `radv_transfer_queue_enabled` (`radv_physical_device.c:110-119`) requires `RADV_EXPERIMENTAL_TRANSFER_QUEUE` or the drirc `enable_transfer_queue`, and `info.ip[AMD_IP_SDMA].num_queues != 0`. With `HW_IP_INFO(DMA).available_rings = 0` (kernel note 4.3, user DMA gated off by U1) `num_queues = 0` and RADV would run gfx only; since D15 (`620ed6c`) user DMA is on by default and DMA reports one ring, so `num_queues` is nonzero, but the transfer queue stays opt-in through the env var or drirc setting above. WSI's private SDMA prime-blit queue (`radv_wsi.c:34-60`) is only for cross-device presentation. `ac_gpu_info.c` only asks `HW_IP_COUNT` when `HW_IP_INFO` has rings (about `:1543-1553`), so one zero in `HW_IP_INFO(DMA)` is enough.

**Built (kernel, `adbaa18`, `af2ab75`):** SDMA is in the `SUBMIT` model; it was off unless the driver setting `gpu3d_user_dma` was true (U1: a user SDMA IB can run `VM_INVALIDATION` on any engine and VMID), and is on by default since D15 (`620ed6c`, user decision 2026-12-05, exposure accepted as Linux has it); `AMDGPU_INFO` is answered by `gpu3d_info.c` and, with the setting off, reports `HW_IP_INFO(DMA).available_rings = 0` as assumed here (docs/3D-KERNEL-INTERFACE.md 4.3, 6.4, U1).

## 3. Meson and the build

### 3.1 Toolchain facts (FACT, commands run)

| Check | Result |
|---|---|
| WSL machine | `uname -m` = `aarch64`; `~/xtools/usr/bin` = `x86_64-linux-gnu-{gcc-13, ar, ld, ...}` only; `x86_64-linux-gnu-gcc-13 -x c++` -> `cannot execute 'cc1plus'`; `find ~/xtools ~/haiku-sysroot-60072 -name iostream` empty |
| Sysroot-60072 contents | `headers/{config,os,posix,private}`, `lib/{_KERNEL_,haiku_version_glue.o,libroot.so}`, `etc/makefile-engine`. No `libbe.so`, `libnetwork.so`, `libstdc++`, `libgcc_s.so.1`, `libz`/`zlib.h` |
| Headers absent from the posix tree | `sys/sysmacros.h`, `elf.h`, `sys/eventfd.h`, `sys/syscall.h`, `sys/inotify.h`, `linux/*`, `sys/ioccom.h`, declaration of `mkstemps` |
| Needed cross flags | `-nostdinc -I<gcc include dir>` (a `-isystem` of the compiler's own dir is dropped by meson, the repo's `meson.build:31` comment says the same); `-isystem` on `headers/{posix,.,os,os/support,os/kernel,os/app,os/interface,os/storage,config}` (`<OS.h>` is `os/kernel/OS.h`, `<BeBuild.h>` is `os/BeBuild.h`); `-U__linux__ -U__gnu_linux__ -D__HAIKU__`; link `-nostdlib -L$SYS/lib -lroot -Wl,--allow-shlib-undefined` (libroot's `libgcc_s.so.1` / `_Unwind_*` are unresolved otherwise) |
| The box | `ssh haiku780`: Haiku hrev59866+79, `gcc`/`g++` 13.3.0, `meson`, `ninja`, `python3` in `/boot/system/bin`. **hrev59866 on the box vs hrev60072 in the sysroot** |

**JUDGEMENT.** The C-only cross toolchain is enough for the kernel add-on, not for Mesa. Options, in order of cost: (1) **native build on the box** (no setup; `mako`/`pyyaml` availability on the box is UNVERIFIED; the RenkuOS recipe lists `mako_python310`, `pyyaml_python310` as build prerequisites); (2) extract `g++-13-x86-64-linux-gnu` and `libstdc++-13-dev-amd64-cross` debs into `~/xtools` (the existing `PACKAGES.txt` shows how `gcc-13` was done) and copy Haiku's `libstdc++.so.6`, `libgcc_s.so.1`, `libbe.so`, `libnetwork.so`, `libz.so` (+ headers) from the box into the sysroot; the Linux libstdc++ headers are not Haiku's (gthr, `_GLIBCXX_HAVE_*`), so ACO may build and still crash at runtime: UNVERIFIED; (3) HaikuPorts' own cross toolchain from the Haiku source tree (a big separate task). Recommend (1) for step 11's harness and a decision on (2) vs (1) before step 12.

### 3.2 The invocation that works (FACT, with the hacks named)

Configure result: **success**, with these deviations from a real Haiku build: a `cpp` wrapper that runs the native aarch64 `g++` (configure only), empty stub `libnetwork.so`/`libm.so`/`libbe.so`, `-Dzlib=disabled -Dzstd=disabled -Dshader-cache=disabled`, one meson edit in the scratch copy (`meson.build:783`, row 1). On a real box the stubs, the wrapper and the zlib options go away.

```
meson setup build --cross-file haiku-x86_64-mesa.ini \
  -Dvulkan-drivers=amd -Dgallium-drivers= -Dplatforms=haiku \
  -Damd-use-llvm=false -Dllvm=disabled -Dglx=disabled -Degl=disabled -Dgbm=disabled \
  -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dbuild-tests=false \
  -Dvulkan-icd-dir=<addOnsDir>/vulkan/icd.d      # as the RenkuOS recipe does for lavapipe
```

* Required native tools were present in WSL: `glslangValidator` 15.1.0 (the BVH shaders, `src/amd/vulkan/bvh/meson.build:58`), `bison`, `flex`, Python 3.12 with `mako`, `pyyaml`, `packaging` in `~/src/mesa-venv`. Meson 1.12.1 there. `expat` falls back to its subproject and configures for Haiku.
* No `libelf` is needed (`dep_elf` optional, `meson.build:2148-2157`: errors only for radeonsi/NVK). No Rust.
* `-Degl=disabled` is for the probe; the RenkuOS recipe enables EGL with glvnd for llvmpipe. A combined recipe (lavapipe + RADV) keeps its own options and adds `amd` to `-Dvulkan-drivers`.

### 3.3 LLVM (FACT)

`-Dllvm=disabled -Damd-use-llvm=false` configured, `-DAMD_LLVM_AVAILABLE=0 -DDRAW_LLVM_AVAILABLE=0` are on every compile line, and RADV's LLVM backend is debug-only (`radv_physical_device.c:2651-2666`: aborts if `RADV_DEBUG=llvm` is asked for without LLVM, and releases refuse it anyway). ACO is the compiler. Nothing about LLVM is required for RADV on Haiku.

### 3.4 What fails with no patch (FACT; the progression)

| Step | Command / state | First failure |
|---|---|---|
| 0 | cross file with only `c` | `meson.build:4:0: 'cpp' compiler binary not defined`; with `x86_64-linux-gnu-gcc-13 -x c++`: `cannot execute 'cc1plus'` |
| 1 | `cpp` given, sysroot without stubs | `meson.build:831: Dependency "libdrm_amdgpu" not found (tried pkg-config)`. With the host's pkg-config path (aarch64 libdrm 2.4.125 visible) the failure is a version mismatch instead; **set `PKG_CONFIG_LIBDIR` to an empty dir** for a cross build |
| 2 | row 1 patched | `meson.build:1945: C shared or static library 'network' not found`; before it, with the plain cross file, every `cc.has_function` was `NO` because `libroot.so` could not link without `--allow-shlib-undefined` and `size of void*` was `-1` until `-I<gcc include>` was added |
| 3 | stubs + fake `cpp` | **configure OK**; `ninja -k 0`: 99 failures of 776: 98 x `sys/ioccom.h` (via `drm.h`), 87 of them also `xf86drm.h` (`radv_physical_device.h:33`), `libsync.h` (`radv_amdgpu_cs.c:9`), `os_drm.h:19`, `zlib.h` x3, `mkstemps` (`log.c:155`) |
| 4 | + `sys/ioccom.h`, `xf86drm.h` (copy of `util/libdrm.h`), `libsync` include fix, `-Dshader-cache=disabled`, `mkstemps` define | 9 failures: all `amdgpu.h` not found (`ac_linux_drm.h:14`), `os_drm.h` `DRM_IOC*`, `libsync.h` `_IOWR` |
| 5 | + `amdgpu.h` shim from the Windows-branch types | the list in 1.6 (incomplete `amdgpu_heap_info`, `amdgpu_cs_fence`, `AMDGPU_VA_RANGE_*`, `amdgpu_gpu_info` members, `major/minor`, `drmFreeDevice`), plus `ac_linux_drm.c` itself (moot, replaced) |

### 3.5 RenkuOS recipe and patchset (FACT unless marked)

Fetched `sys-libs/mesa/mesa-26.3.1.recipe` (5,142 bytes) and `patches/mesa-26.3.1.patchset` (65,412 bytes, 8 patches) from RenkuOS/RenkuOSPorts `main`, last touched by `f9764475` (2026-11-26).

* Recipe: `SOURCE_URI=https://archive.mesa3d.org/mesa-${portVersion}.tar.xz`, sha256 `4e4e438e...`, `PATCHES="mesa-$portVersion.patchset"`, `meson build -Degl=enabled -Dglvnd=enabled -Dglx=disabled -Dplatforms=haiku -Dgallium-rusticl=false -Dgallium-drivers=llvmpipe -Dvulkan-drivers=swrast -Dvulkan-icd-dir=$addOnsDir/vulkan/icd.d --buildtype=debugoptimized`, ICD json fixed with `sed` to `./libvulkan_lvp.so`. Build requires `libz`, `libLLVM >= 21`, `libexpat`, `libvulkan`. LLVM is required by llvmpipe/lavapipe, not by RADV.
* Patches: 1 renderdoc Haiku platform; 2-5 EGL Haiku fixes; **6** `VK_RENKU_surface` + the renku platform (`vk.xml`, `vulkan_renku.h`, `vk_icd.h`, `wsi_common.h`, `src/vulkan/meson.build`); **7** `wsi_common_renku.cpp` (710 lines, `BView::SetViewBitmap` copy) + `wsi_common.c`/`wsi_common_private.h`/`wsi/meson.build` (`if with_platform_haiku: files += wsi_common_renku.cpp; platform_deps += cpp.find_library('be')`); 8 lavapipe offers the surface.
* **`git apply --check` against pristine 26.3.0** (command run in `~/build/mesa-probe/src`): patches 1, 2, 3, 5, 6, 7, 8 apply; 4 fails only because it needs 3 (sequence). So 6 and 7 apply to 26.3.0 as they are.
* **Does the renku WSI work with RADV?** Patch 7's own text says the swapchain uses `wsi_configure_cpu_image` and "a GPU driver would blit into a host buffer". In `wsi_common.c` the CPU image type exists for HW drivers: `get_blit_type` (`:405-416`), `wsi_configure_cpu_image` (`:3612`), `WSI_SWAPCHAIN_BUFFER_BLIT` (`:3450`); `wsi_common_headless.c:527` uses it. RADV initialises WSI with `sw_device = false` (`radv_wsi.c:100`). **UNVERIFIED** whether the renku back end's `image->base.cpu_map` is valid for a blit buffer on a non-`sw` device; nobody has run it with a hardware driver (the RenkuOS test was lavapipe only).
* JUDGEMENT: base on this patchset, carry **6 and 7 verbatim**, do not take 1-5 (EGL/renderdoc, unrelated) or 8 (lavapipe, harmless but no use). Our series goes **after** them; the files do not overlap (6/7: vulkan headers, `src/vulkan/*`; ours: `meson.build`, `src/amd`, `src/util/os_drm.h`, `src/vulkan/runtime`). Rebase 26.3.0 -> 26.3.1 before stage B so the recipe and our series share one base. A future RenkuOS recipe can add `amd` to `-Dvulkan-drivers` and ship our patches as extra entries of its patchset.
* The RenkuOS recipe splits `lavapipe` into its own package with the ICD under `add-ons/vulkan/icd.d`; RADV would be a `mesa_radv` package in the same slot with an `radeon_icd.x86_64.json` pointing at `libvulkan_radeon.so`.

## 4. Where the code should live

| Option | For | Against |
|---|---|---|
| (a) local Mesa git branch in WSL, patches exported to `mesa/patches/` | `git rebase` between 26.3.x/26.4 works; `git format-patch` gives the RenkuOS patchset shape; history stays out of this repo | the tree is a scratch dir; a second machine cannot reproduce without the exports |
| (b) separate fork repo | full history, easy upstream branch, CI | a 400 MB tree to sync for about 3,000 lines of ours; the licence gate and `tools/` conventions of this repo do not reach it; the kernel ABI (`gpu3d.h`) and Mesa copy can drift across two repos |
| (c) new files vendored here plus a small patch | **the kernel interface header, the kernel driver, the client library and the host tests live in one repo and change together**; MIT (Mesa's licence) so no licence conflict, and `tools/license_gate.sh` already allows MIT; matches the existing precedent of `patches/*.patch` (app_server) and `upstream/` | patches against Mesa need rebasing at each Mesa release |

**Recommendation (JUDGEMENT): (c) as the shipped form, (a) as the working form.**

* `mesa/files/src/amd/common/haiku/...` (new files, real files, reviewable, license-gated, with host tests of the VA manager, provider table, errno map and chunk translation compiled by `tools/check_build.sh` like `gfx_ring.c`).
* `mesa/patches/00NN-*.patch` (the 300-350 lines to existing Mesa files, `git format-patch` style, series order = RenkuOS 6, 7, ours).
* `mesa/PINS` (Mesa tarball version and sha256, RenkuOS commit) and `mesa/apply.sh` (unpacks the tarball, copies `files/`, applies the series) and `mesa/make_patchset.sh` (turns files + patches into one `mesa-26.3.1.patchset` for a RenkuOSPorts recipe).
* Work happens in `~/src/mesa-haiku`, a `git init` of the 26.3.1 tarball with a branch per stage; `git format-patch` writes into `mesa/patches/` and `rsync` of `haiku/` writes `mesa/files/`.
* Reasons not (b): the interface is defined here, so the consumer must move with it; the carried Mesa diff is small; RenkuOS recipes consume a patchset, not a fork. Revisit (b) only if the series grows beyond about 1,500 lines of changes to existing files or an upstream merge request is wanted (it is not: the backend needs an out-of-tree kernel ABI).
* Rebasing risk: `ac_linux_drm.h` and `ac_drm_*` were refactored recently (userq functions, `util_sync_provider`); expect churn in `ac_haiku_*.c` at each Mesa minor. Pin to 26.3.1 and rebase at most once per Mesa minor.

## 5. Stage A test harness (step 11 exit test)

Executable `ac_info_probe` built in the Mesa tree (`src/amd/common/haiku/tests/`, `-Dbuild-tests=true`), run on the box.

1. Open the node (argv or scan `/dev/gpu`), `ac_drm_device_initialize(fd, false, &major, &minor, &dev)`; assert `major == 3 && minor >= 59`.
2. `ac_query_gpu_info(fd, dev, &info, true, true)`; `ac_print_gpu_info(stdout, &info, fd)` (prints `/proc/self/fd/N` readlink at `ac_gpu_info.c:1939`: harmless on Haiku, returns an error string, but check).
3. Assertions (values from the recorded Phoenix entry and the kernel's own state): `info.family == CHIP_PHOENIX` (from `chip_external_rev 0x0a` through `identify_chip2(PHOENIX1, PHOENIX)`, `ac_gpu_info.c:750`) and `gfx_level == GFX11`; `num_cu == 12`; `info.gb_addr_config == 0x242` and equals a direct `read_mm_registers(0x263e)`; `vram_size_kb`/`gtt_size_kb` equal `GET_INFO.domain_size[1]`/`[0]` and `AMDGPU_INFO_MEMORY`; `me_fw_version/pfp/mec` equal the loaded firmware headers (`gfx_fw.c`, `psp.c`); `ip[AMD_IP_GFX].num_queues == 1`, `ip[SDMA].num_queues == 0`; `has_syncobj && has_timeline_syncobj`; `has_userq == false`; `marketing_name` contains `780M`; `pci.valid` and the bus info equals `GET_INFO.pci_location`; `kernel_has_modifiers == false`.
4. **A2, the seam smoke (recommended, no RADV needed):** through `ac_drm_*` only: `bo_alloc` (GTT, 64 KiB) -> `va_range_alloc` -> `bo_va_op_raw` MAP -> `bo_cpu_map`; build a `WRITE_DATA` IB with `ac_cmdbuf_cp` helpers into a second BO -> `cs_ctx_create2` -> `cs_submit_raw2` with an IB chunk, a `FENCE` chunk (user fence) and a timeline signal -> `cs_query_fence_status` and `syncobj_timeline_wait`; read the pattern. Also a zero-IB dependency submit (the row 28 path), a wait-before-submit, and every stub returning `-ENOSYS` without crashing. This is the ioctl-level `gpu3d_test submit` redone through Mesa's API and is what makes 37 real functions testable before RADV exists.
5. Negative: `ENOTTY` mapped to `-ENOSYS`; 65th client; `device_deinitialize` leaves `listarea` stable (10,000 init/deinit cycles as in kernel step 2).
6. Build: needs `libamd_common` (so addrlib and a C++ compiler). **UNVERIFIED** whether `ac_gpu_info.c` + `amd_family.c` + `ac_haiku_*` + `libmesa_util` suffice without addrlib; if so a C-only harness could be cross-built today. Otherwise native on the box.

## 6. First triangle path (stage B, step 12)

1. **B0.** Mesa 26.3.1 base + RenkuOS 6, 7 + our series builds `libvulkan_radeon.so` for Haiku (toolchain decision of 3.1). Gate: links, no undefined symbol that is not libroot/libstdc++/libbe/libnetwork.
2. **B1.** `radv_haiku_device.c` (enumerator), `physical_devices.enumerate` set. ICD json `radeon_icd.x86_64.json`. Exit: `vulkaninfo --summary` (RenkuOS loader) lists `AMD RADV GFX1103...`; `vkCreateDevice` succeeds; no submit yet. This is the "minimal RADV Haiku enumerator" exit of step 11's table, which therefore lands at the start of step 12.
3. **B2.** Submit without shaders: `vkCmdFillBuffer`/`vkCmdCopyBuffer`; RADV's meta shaders may need ACO-compiled compute even for these (UNVERIFIED which copy path it takes). If compute is needed (ring 0 can run compute dispatches, MES not required), it is the first shader execution on this GPU.
4. **B3.** `vkCmdClearColorImage` then readback through a host-visible buffer; then a draw: hand-written SPIR-V (compiled offline with `glslangValidator`, as the BVH shaders are), vertex + fragment, one triangle, render to an image, copy to a buffer, compare pixels on the CPU with no WSI. Exit: pixel-exact. This isolates `SH_MEM_*` per VMID, clear-state, golden registers (kernel note step 12) from presentation.
5. **B4.** Presentation: the triangle app (BWindow + BView, `vkCreateSurfaceRENKU`) with the RenkuOS loader; swapchain on the CPU image path; one `vkQueuePresentKHR` per frame. `vkcube` itself has no Haiku WSI, so the "vkcube-class" app is a purpose-written test (the RenkuOS Wine port's `vksurfaceprobe` is a candidate: it is a plain-BView native window that already exercises create, FIFO/IMMEDIATE, resize, teardown, 34 checks on lavapipe).
6. **B5.** Soak: 10 minutes of animation (kernel step 8's hour soak redone through RADV), `listarea` stable, no GCVM fault, the display unaffected.

## 7. Risks and unknowns, ranked

1. **C++ build environment (high, blocks everything).** No C++ cross compiler or Haiku libstdc++; the box is hrev59866, the sysroot hrev60072. Cost of getting it wrong: days. Decide section 3.1 first. UNVERIFIED: mako/pyyaml on the box.
2. **First real shaders on this GPU (high, hardware).** Nothing but CP packets has run (U1 shader accesses untested, U2 for shaders). `SH_MEM_CONFIG/BASES`, clear-state, golden registers, GFXOFF/power gating with a long-running client (3D-BRINGUP 8) are all first exposed at B2/B3; the kernel's per-job restore IB resets `SH_MEM_*`, and RADV's own preamble also writes them: **conflict is possible**, not analysed.
3. **Kernel step 11 is not just Mesa (high, schedule).** `AMDGPU_INFO` and `BO_METADATA` are missing in the kernel (2.2), plus the SDMA count and `MAX_IBS`. The harness cannot pass until the kernel answers about 14 query ids.
4. **Sync semantics (medium-high).** The zero-IB path (row 28) replaces sync_file merging with a dependency job; RADV's `queue_syncobj` ordering, timeline wait-before-submit (`GPU3D_WAIT_FOR_SUBMIT`), the `vm_timeline_syncobj` raw2 path, and the `-ENOMEM` 1 s retry (`radv_amdgpu_cs.c`, M5) must match the kernel's actual `B_*` results. Kernel note 3.3's rules are "intended behaviour, not a transcription" (U7).
5. **`ac_drm_device_initialize` version check (medium, found now).** `ac_gpu_info.c:1503-1506` needs DRM 3.59+; the kernel note's table (major/minor = `GPU3D_API_VERSION`) is wrong for Mesa. Cheap to fix (report 3.59), but record it in the kernel note.
6. **CPU read speed of the presentation copy (medium).** Step 5 maps every device BO write-combined (`U5`, always WC). The renku WSI reads the frame on the CPU every present. If RADV places the blit buffer in VRAM (WC, reads uncached and slow) the copy will be very slow; the buffer must be a system (GTT) BO with a cached CPU mapping. The kernel flags `GPU3D_BO_CPU_WC` is "advisory for system", so a cached system mapping exists in principle: needs a test. JUDGEMENT: B4 may be correct but unusable until this is checked.
7. **Renku WSI on a non-`sw` device (medium, UNVERIFIED).** Section 3.5.
8. **Mesa churn (medium).** `ac_drm_*`/userq/`util_sync_provider` are young; the series needs a rebase per minor. Mitigation: option (c) keeps the volatile part in few files.
9. **RADV features that assume Linux (medium).** `VK_KHR_external_*_fd`, `VK_EXT_physical_device_drm`, image modifiers, `KHR_display` must be off; the extension tables (`radv_physical_device.c` around `:896`, `:2478`) are not inventoried here. Missing one means a crash or a wrong loader answer.
10. **`fork()` with mapped BOs (K1), BO mapping caches (low).** `pthread_atfork` unmap in `ac_haiku_bo.c`.
11. **Missing-header spillover (low).** `mkstemps` (row 13) and the `sys/*` headers are environment-dependent; `mkstemps` may simply be a sysroot-vs-box difference.
12. **Memory pressure (low for the triangle).** No eviction, no overcommit (D7); RADV's `AMDGPU_INFO_MEMORY`-based budget will believe whatever the kernel reports.

## 8. What was not checked

* No C++ object was built for Haiku; `libvulkan_radeon.so` was not linked; nothing was run on the box.
* The `inotify` row (25) and rows 20-24 are from reading, not from a failing compile (the compile stops at the first fatal error per file).
* `AMDGPU_INFO` ids RADV issues at run time beyond those in kernel note 4.3 (e.g. `RADV_DEBUG` dumps) were not enumerated again.
* The Mesa 26.3.1 tarball was not fetched; patches 6 and 7 were tested against 26.3.0 only.
