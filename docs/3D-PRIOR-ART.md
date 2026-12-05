# 3D prior art and userland / kernel-interface options

Status: research note, 2026-12-04. Written for phases 3.4 (userland kernel interface) and 3.5 (userland graphics stack) of [3D-PROJECT.md](../3D-PROJECT.md). Nothing here is implemented.

Conventions. "FACT" items were read from source, commit history or licence files; each carries a repository and commit hash, or says which listing it came from. "JUDGEMENT" items are this note's own conclusions. "UNVERIFIED" items could not be checked and must not be relied on. Scratch clones used for the survey were made outside this repository and are not kept.

The coordinator added one requirement during the survey: virtio-gpu is the next driver that will need 3D after the 780M, so the recommendation in section 7 is written to serve an amdgpu backend and a virtgpu backend together. The Haiku-side baseline for virtio-gpu is the RenkuOS fork (RenkuOS/Source), not upstream haiku/haiku.

## 1. Summary of findings

FACTs, in one place:

1. X547's "RadeonGfx" (GitHub login X547, display name X512) is a GFX6 / Southern Islands project (Tahiti, Cape Verde), not GFX11. It runs the GPU from a userland server process through `/dev/misc/poke`, implements the Linux amdgpu DRM ioctl ABI inside that server, and has been idle since 2023-01-27. It has no licence file. The 780M is out of its scope by about ten GPU generations.
2. X547's current work is `nvidia-haiku` (MIT, active until at least 2026-05-23 on `master`, later on side branches). It is the model that matters for us: a kernel module exposing the vendor's own ioctl set unchanged plus one Haiku-specific ioctl that turns a kernel allocation into an `area_id` in the caller's team; a native Mesa backend (`nvkmd/nvrm`) instead of libdrm emulation; and Vulkan presentation through a WSI layer that wraps an area in a `BBitmap`.
3. Neither upstream HaikuPorts nor RenkuOSPorts builds any hardware Mesa driver, libdrm, libdrm_amdgpu or virglrenderer. Mesa on Haiku is llvmpipe (OpenGL, through the `hgl` frontend and a software winsys that fills a `BBitmap`) plus lavapipe (Vulkan). Neither tree has an upstream Vulkan WSI for Haiku. RenkuOSPorts adds one (`VK_RENKU_surface`) that copies into a `BBitmap`.
4. RenkuOS already ships a 3D kernel driver, `powervr_jh7110` (MIT), whose ioctl design (client = GPU address space, buffer = kernel area cloned into the caller, import-area, timeline sequence numbers, wait ioctl) is the closest existing precedent for what phase 3.4 needs, and is reusable as a template.
5. The stock virtio_gpu driver in RenkuOS (`virtio_gpu.cpp`, 1037 lines) is strictly 2D. It negotiates only `VIRTIO_GPU_F_EDID`, sends only 2D commands, and exports three ioctls (private data area, device name, set display mode). The virtio PCI transport does not look up the shared-memory capability that host-visible blobs need.
6. Mesa already contains the seams we need on both sides. For amdgpu, `src/amd/common/ac_linux_drm.c` wraps libdrm_amdgpu (`ac_drm_*` functions) and already has a second backend for virtio native context, selected by an `is_virtio` flag; the RADV winsys uses only `ac_drm_*`. For Venus, `vn_renderer` is a four-table vtable with a virtgpu and a vtest implementation.

JUDGEMENT, in one place (details in section 7): do not build on RadeonGfx; build our own kernel driver in the `powervr_jh7110` / nvidia-haiku style (kernel-resident, area-id buffers, per-client address space); add Haiku backends at Mesa's existing seams (`ac_drm_*` for amdgpu, `vn_renderer` for Venus) instead of emulating libdrm_amdgpu or the DRM ioctls; go RADV-first (and Venus-first for virtgpu), with OpenGL later through Zink or radeonsi; ship presentation as a copy first, then an area-backed `BBitmap`, and leave real page-flip for later.

## 2. X547 / "X512": RadeonGfx and related work

### 2.1 Identity

FACT. GitHub user `X547` has the display name "X512" (`gh api users/X547`). The RadeonGfx server's application signature is `application/x-vnd.X512-RadeonGfx` (RadeonGfx `RadeonServer.h`). Haiku forum posts in the lavapipe thread are under X512. There is no GitHub user `X512` with a RadeonGfx repository (404).

### 2.2 RadeonGfx

Source: <https://github.com/X547/RadeonGfx>, master `797e94775d274f243d8e0fe18b434b672bdeb768`.

FACT, status and activity:

* 37 commits, first `358b229` on 2022-12-31, last `797e947` on 2023-01-27 ("Syncobj: remove signaled fences from timeline"). GitHub `pushed_at` is 2023-01-26. Not archived. No description. About 8.7k lines in the top-level `.cpp` and `.h` files (`wc -l`), plus the `drm/`, `kernel/`, `Units/` and `display/` directories.
* Earlier work was posted on the Haiku forum in December 2021 (lavapipe thread, X512, 2021-12-12 to 2021-12-15; page 17 of <https://discuss.haiku-os.org/t/vulkan-lavapipe-software-rendering-is-working-on-haiku/11363?page=17>): modesetting was left to UEFI GOP because radeon_hd modesetting did not work (ticket 17461), page-flip and vsync counters worked first from a timer and then from real interrupts (2021-12-15), window moves produced GPU page-fault logs, and "Connection with VideoStreams is working" (2021-12-12). The git history of the public repo starts a year later.
* The forum search did not turn up any later status post; the 2023 to 2026 status of RADV on Haiku is UNVERIFIED beyond the repository itself.

FACT, licence:

* No `LICENSE`, `COPYING` or `README` anywhere in the repository. GitHub reports no licence (`license: null`).
* File headers: the files RadeonGfx adds itself (for example `RadeonDevice.cpp`, `RadeonServer.cpp`, `drm/DrmInterface.cpp`, `Units/GfxV6Unit.cpp`, `radeon_gfx.accelerant/*`) carry no copyright or licence header. Inherited files do: `kernel/radeon_gfx/*` (Haiku `radeon_hd`, MIT), `atombios/*` and `headers/*_d.h` (AMD, MIT text), `display/CursorData.cpp` (Stephan Assmus, MIT).
* Consequence (JUDGEMENT, not legal advice): without a grant from the author the original files cannot be assumed reusable. The inherited MIT files can, but they are AMD register headers we already vendor from Linux.

FACT, which GPUs:

* `Units/InstantiateUnits.cpp` instantiates units only for `RADEON_CAPEVERDE` and `RADEON_TAHITI` (GFX6 / SI: `GfxV6Unit`, `DmaV1Unit`). The GMC, IH and DCE units are commented out in that function (their code lives elsewhere in the server; not traced). `RadeonInit.cpp` has golden-register tables for Tahiti, Pitcairn, Cape Verde, Oland and Hainan. The bundled firmware directory contains Tahiti, Verde and Polaris12 blobs only (36 files).
* The forum thread says the initial target was Southern Islands Verde with plans for later GPUs (search-result summary; the plan was not found in code). Nothing for GFX9 to GFX11 exists in the repository.

FACT, architecture:

* Two parts. A small kernel driver `kernel/radeon_gfx/` (forked from Haiku's `radeon_hd`; ioctls `B_GET_ACCELERANT_SIGNATURE`, `RADEON_GET_PRIVATE_DATA`, `RADEON_GET_DEVICE_NAME`; installs an io interrupt handler) and a userland server `RadeonGfx` (a BApplication-style server reached through `ThreadLink` messaging, X547/ThreadLink `c2d243e`).
* The server does the GPU programming from userland. It opens `/dev/misc/poke` (`Poke.cpp`: `POKE_GET_PHYSICAL_ADDRESS`, `POKE_GET_NTH_PCI_INFO`) to translate user pages to physical addresses and to reach PCI. Haiku's `poke` driver (`headers/private/drivers/poke.h` in haiku/haiku: port I/O, PCI config read/write, physical address lookup, map/unmap memory) is a raw hardware-access debugging driver.
* The server implements the Linux amdgpu DRM ioctl set in `drm/RadeonServerDrm.cpp` (395 lines) and `drm/DrmInterface.cpp` (665 lines). The set it actually implements is a useful, measured minimal list for what RADV of that era needed: `DRM_AMDGPU_INFO` (about 20 query kinds), `CTX`, `GEM_CREATE`, `GEM_OP`, `GEM_USERPTR`, `GEM_VA`, `GEM_MMAP`, `GEM_METADATA`, `CS` (chunks IB, FENCE, DEPENDENCIES, SYNCOBJ_TIMELINE_WAIT, SYNCOBJ_TIMELINE_SIGNAL, BO_HANDLES), `WAIT_CS`, `GEM_CLOSE`, PRIME handle/fd conversion, and `SYNCOBJ_{CREATE,DESTROY,HANDLE_TO_FD,FD_TO_HANDLE,WAIT,TIMELINE_WAIT,TRANSFER,RESET}`.
* Interrupts: a userland thread (`spawn_thread` in `RadeonInterrupts.cpp`) services the IH ring. A search-result summary of an OSNews article quotes X512 as saying that, because of a GFX ring reset workaround, only one command buffer can run at a time (UNVERIFIED, not read at the source, and the current state is unknown).
* Mesa side: X547/libdrm2 (`51afaf402bab744d14da46d0804288328984a53a`, 9 commits, 2022-10-31 to 2023-01-25) is a Haiku libdrm. `libdrm.cpp` forwards `drmIoctl` to `drmIoctlStub`; `amdgpu/amdgpu_device_haiku.cpp` overrides `amdgpu_device_initialize` to attach to an accelerant. So Mesa's RADV was run unmodified on top of libdrm_amdgpu, with libdrm replaced. The RADV changes themselves (if any) were not located in an X547 Mesa branch; the existing `mesa` fork branches are NVK, Zink and Wayland ones. How RADV was built against this is UNVERIFIED.
* Presentation: `display/DisplayConsumer.cpp` and the VideoStreams library (below). The accelerant `radeon_gfx.accelerant` connects to the server by messenger.

FACT, related X547 repositories (from `gh repo list X547`, all with no licence file unless stated):

| Repository | Last commit | What it is |
|---|---|---|
| VideoStreams | `f79488dc` 2023-01-13 | "Media Kit-like 3D hardware acceleration kit": producer/consumer buffer queues. `BufferRef` is either an `area_id` or a GPU `{fd, fenceFd}` pair. No licence file. |
| VideoStreamsWsi | `6bd3926c` 2023-01-28 (master); `29e87887` 2026-01-20 (`hwaccel-nvidia`) | Vulkan implicit WSI layer (`VK_LAYER_window_system_integration`). No licence file on master. |
| ThreadLink | `c2d243e` 2023-01-27 | Messaging used by the RadeonGfx server. |
| libdrm2 | `51afaf40` 2023-01-25 | Haiku libdrm with amdgpu emulation (above). |
| accelerant2 | `796cc4c` 2023-02-04 | Accelerant roster / amdgpu interface headers. MIT (Copyright 2023 X512). |
| libglvnd | `3dfe88c` 2023-01-25 | Fork of libglvnd (860 commits, mirror plus patches). |
| wayland-server | pushed 2026-08-07 | "In-proc Wayland server for Haiku": makes Mesa's Wayland WSI usable on Haiku. |
| mesa | pushed 2026-11-16 | Fork of notaz/mesa. Branches `mesa-nvk-r2`, `haiku-zink-r2`, `mesa-wayland`, `nvrm-event-sync-r5`. |

### 2.3 Verdict on RadeonGfx as a base (JUDGEMENT)

* It targets the wrong hardware generation, so every register block would be rewritten for GC 11.0.1 anyway.
* Its design runs the GPU from a root userland process via a raw-physical-memory driver. That gives no isolation between clients, no kernel-side hang recovery, and keeps the entire 3D path outside the kernel module that phase 3.0 already decided to scope. It also conflicts with section 6 of 3D-PROJECT.md (security model, per-process VM).
* There is no licence, and no activity since 2023.
* What is worth keeping is knowledge: the minimal amdgpu ioctl set above, the idea of a Haiku accelerant bridge, and the fact that RADV could run with a replaced libdrm. Treat the repository as reading material.

## 3. nvidia-haiku (X547)

Source: <https://github.com/X547/nvidia-haiku>, `master` `cc1849cb2c5c327af4f7eccf993b8616855ad7c5` (2026-05-23, "nvidia_gsp: simplify IntrSafePool ..."); 7 commits on master since `4d2180b` "init" on 2026-01-01; GitHub `pushed_at` 2026-11-29 (other branches: `indirect-framebuffer`, `nvdec-plugin`, `nvdec-turing-compute`, `work`).

FACT, licence: `LICENSE` is MIT (Copyright 2025 X512), "unless otherwise mentioned". The `open-gpu-kernel-modules` submodule (X547 fork, branch `570.86.16-haiku`, `2badeb8166`, 2025-12-31) is NVIDIA's code, "MIT except where noted" (NVIDIA's `COPYING`). The repository tracks two NVIDIA GSP firmware blobs (`firmware/570.86.16/gsp_tu10x.bin`, `gsp_ga10x.bin`) under NVIDIA's own firmware licence (not read). GitHub reports `NOASSERTION`.

FACT, scope: "Haiku drivers for Nvidia Turing+ GPUs based on official Nvidia kernel driver sources, Mesa NVK Vulkan Driver and Mesa Zink OpenGL driver" (repository description). Build order in `Build.sh`: `nvrm_sdk`, `nvrm_cpp_sdk`, `nvidia_gsp`, `accelerant`, `NvKmsTest`, `VideoStreamsWsi`, `mesa-nvk`, `mesa-zink`.

FACT, kernel interface:

* The kernel module (`nvidia_gsp/nvidia`, `nvidia_gsp/nvidia-modeset`) wraps NVIDIA's open RM and NVKMS code in a Haiku devfs driver. Userland talks to it with NVIDIA's own escape numbers (`NV_ESC_RM_ALLOC`, `_FREE`, `_CONTROL`, `_MAP_MEMORY_DMA`, ...) via ioctl number `cmd + NV_HAIKU_BASE`, where `NV_HAIKU_BASE = B_DEVICE_OP_CODES_END + 1` (`nvidia_gsp/nvidia/nv-haiku.h`; the Mesa copy of the header is identical).
* Memory mapping into a process: Haiku has no driver mmap hook, so the kernel adds `NV_HAIKU_MAP` (`nv_haiku_map_params`: name, address, address spec, protection). In `BaseDevice.cpp`, after `NV_ESC_RM_MAP_MEMORY` has recorded a mapping context on a per-memory file descriptor, `NV_HAIKU_MAP` creates the area with `vm_clone_area` (for the control device, from the allocation's kernel area) or `vm_map_physical_memory` / `vm_map_physical_memory_vecs` (for device memory), sets the memory type with `vm_set_area_memory_type`, and returns the new `area_id` as the ioctl result.
* Userland side (`src/nouveau/vulkan/nvkmd/nvrm/nvRmApi.c` in the Mesa fork): `nvRmIoctl(memFd, NV_HAIKU_MAP, ...)` returns the area id, stored in `mapping->area` and released with `delete_area`. On Linux the same code path calls `mmap`.

FACT, NVK backend: Mesa branch `mesa-nvk-r2` (`b28d7c6866821b2a70abc0fa0e67b70461bd9da4`, 2025-12-31). 27 commits on top of upstream merge base `26d98d283b1a` (2025-08-08) and 28 files changed (about 2.7k lines added), of which the new `src/nouveau/vulkan/nvkmd/nvrm/` backend is `nvkmd_nvrm_{pdev,dev,ctx,mem,va,sync}.c`, `nvRmApi.c`, `nvRmSemSurf.c` (about 2.6k lines). NVK already had a "kernel mode driver" abstraction (`nvkmd/nouveau/` for the Linux nouveau DRM driver); X547 added a second implementation of that abstraction for the vendor RM API instead of emulating DRM. Other edits are build glue and `wsi_common_wayland.c`.

FACT, OpenGL and presentation:

* OpenGL is Zink on top of NVK. Mesa branch `haiku-zink-r2` (`0b34cd74b9e6c93f02e2e7dc63bff639f570f427`, 2026-09-09) includes commit `37cd6b395b9` "zink: Haiku support" (2025-04-06), which makes Zink's `kopper` swapchain accept `VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT` with a `bitmapHook` key on Haiku (`zink_kopper_haiku.cpp`), plus changes to `hgl.c` and `egl_haiku.cpp`.
* Vulkan presentation for NVK: the `VideoStreamsWsi` layer intercepts the headless surface. In branch `hwaccel-nvidia` (`29e87887`), swapchain images are created from a Haiku area (`create_area(... B_FULL_LOCK, B_CLONEABLE_AREA)`) imported into Vulkan as host memory (`VK_EXT_external_memory_host`, `pHostPointer`) and a `BBitmap` is constructed over the same area (`B_BITMAP_IS_AREA`, `B_RGB32`). So the GPU renders into system memory shared with app_server by area id. The `master` branch of VideoStreamsWsi (2023) is a different, older design.
* Mesa's Wayland WSI is also used (`platforms=wayland` for NVK in `Build.sh`, with X547/wayland-server as an in-process Wayland server). Both paths exist in the same tree.

Not found: a README, a status list of what works, or any statement of tested GPUs. UNVERIFIED: whether NVK renders correctly or at what performance.

JUDGEMENT. This is the pattern to copy: kernel-resident driver, a Haiku ioctl that returns area ids, native Mesa backend at an existing seam, `BBitmap`-over-area presentation. Its pieces are MIT and can be read freely.

## 4. Haiku's Mesa port and the OpenGL / Vulkan path

### 4.1 Mesa on Haiku today

FACT, upstream Mesa (`3cab3758c7c12fccd7beaa23a1e1101f4f6efb82`, 2026-11-28, from gitlab.freedesktop.org/mesa/mesa):

* Haiku-specific Mesa code is `src/egl/drivers/haiku/egl_haiku.cpp`, `src/gallium/frontends/hgl/{hgl.c,hgl_context.h}` and `src/gallium/winsys/sw/hgl/hgl_sw_winsys.{cpp,h}`. `meson.build` selects `platforms = ['haiku']` on Haiku and gives it EGL.
* The only Haiku winsys is a software winsys. `hgl_sw_winsys.cpp` creates a `BBitmap` per display target and maps its bits; the surface is attached through the abstract class `BitmapHook { GetSize(); SetBitmap(BBitmap*) }` declared in `hgl_sw_winsys.h`. The EGL native window is a `BitmapHook*`. Who implements `BitmapHook` on the BGLView side was not located: UNVERIFIED.
* There is no Haiku Vulkan WSI platform in upstream Mesa (no matching file in `src/vulkan/wsi`).

FACT, HaikuPorts (haikuports/haikuports master tree listing fetched 2026-12-04, 13483 paths):

* `sys-libs/mesa` has `mesa-7.9.2.recipe` (gcc2), `mesa-22.0.5.recipe` and `mesa-25.3.6.recipe`. The 25.3.6 recipe builds with `-Dgallium-drivers=llvmpipe -Dvulkan-drivers=swrast -Dplatforms=haiku -Degl=enabled -Dglvnd=enabled -Dglx=disabled`, LLVM 21, and splits packages `mesa`, `mesa_devel`, `mesa_eglvnd` (EGL vendor library under add-ons `opengl/egl_vendor.d`) and lavapipe (Vulkan ICD under add-ons `vulkan/icd.d`). Patches: two (renderdoc Haiku platform, EGL libglapi include).
* `sys-libs/libglvnd`, `media-libs/vulkan-loader`, `dev-util/vulkan-headers`, `dev-util/spirv-tools`, `media-libs/libepoxy` exist.
* No recipe contains `libdrm`, `virglrenderer`, `radv`, `radeonsi` or `venus` (tree listing grepped).
* So: Gallium driver set is llvmpipe only; Vulkan driver set is lavapipe only; no hardware driver.

FACT, RenkuOS (RenkuOS/RenkuOSPorts `c26460486f23602b6725afa0105cfe7ec2fc958d`, 2026-12-03; HaikuPorts fork "started at HaikuPorts 46b2f4b3e13f (2026-10-21)", per its README). Where it differs from upstream HaikuPorts (RenkuOS wins for this project):

* `sys-libs/mesa/mesa-26.3.1.recipe`: same driver set (llvmpipe, swrast), Mesa 26.3.1, eight patches (`mesa-26.3.1.patchset`), no hardware drivers.
* Patches 2 to 5: EGL Haiku fixes (pbuffer window hook; context attributes honoured, so OpenGL 4.5 core can be requested; `EGL_KHR_create_context_no_error`; config describes surfaces).
* Patch 6 and 7 (rations, 2026-11-24): `VK_RENKU_surface` (Khronos registered the RENKU tag and extension number 735, Vulkan-Docs #2859, "supported=disabled") and `src/vulkan/wsi/wsi_common_renku.cpp` (710 lines). The swapchain renders into Mesa CPU images (`wsi_configure_cpu_image`). A present copies the image into a `BBitmap` (B_RGB32) and calls `BView::SetViewBitmap`; two bitmaps alternate; FIFO is timed from the display mode, not tied to retrace. The commit message states the omissions: no present regions, no present timing, colour spaces other than sRGB, and "anything faster than a copy (a shared buffer, an overlay)". Patch 8 offers the surface from lavapipe.
* Patched `vulkan-loader` and `vulkan-headers` (1.4.369) carry the extension too.
* Tested only on lavapipe (message says 34/34 checks of the Wine port's `vksurfaceprobe` on a build VM).

JUDGEMENT. Our 3D work will hit RenkuOS or upstream Haiku users first as an add-on Vulkan ICD (and later an EGL vendor library). The ICD directory layout (`add-ons/vulkan/icd.d`, `add-ons/opengl/egl_vendor.d`) is already settled by the lavapipe packaging, so a RADV ICD and a Venus ICD fit the same slots. The presentation path that exists today for any Vulkan driver is a CPU-image copy (RenkuOS) or X547's area-backed WSI layer (not packaged).

### 4.2 How a rendered frame reaches app_server today

FACT:

* OpenGL (llvmpipe): the sw winsys renders into a `BBitmap`'s bits, and the `BitmapHook` hands that bitmap to the view (`SetBitmap`). CPU, no GPU buffer sharing.
* Vulkan (RenkuOS): copy to `BBitmap`, `SetViewBitmap`.
* Vulkan (X547, `hwaccel-nvidia`): GPU writes into an area; `BBitmap(area, ..., B_BITMAP_IS_AREA)` shows it. The compositor still reads from system RAM.
* No path exists today that scans a GPU buffer out directly (the accelerant `set_surface` / `flip_status` ops of `dcn_backend.h` are not exposed to app_server).

## 5. libdrm and libdrm_amdgpu on Haiku

FACT:

* No libdrm recipe in HaikuPorts or RenkuOSPorts (tree listings). Mesa's meson still requires `dep_libdrm_amdgpu` for the amdgpu code (`src/amd/common/meson.build` lists it as a dependency).
* X547/libdrm2 (above) is the only Haiku libdrm found. It is a fork of libdrm with `amdgpu/*.c` retained and a Haiku shim: `drmIoctl` goes to a stub, `amdgpu_device_initialize` is replaced by `amdgpu_device_haiku.cpp`, which asks the accelerant roster for the device. It has no licence file; its files are libdrm's (MIT headers).
* In Mesa, the amdgpu winsys no longer calls libdrm_amdgpu directly. Mesa commit `049641ca54e` (2024-11-08, Marek Olsak, "amd: import libdrm_amdgpu ioctl wrappers") introduced `src/amd/common/ac_linux_drm.{c,h}` (34146 bytes for the `.c` today). Every RADV winsys file (`radv_amdgpu_{bo,cs,winsys}.c`) calls only `ac_drm_*` (88 call sites, zero direct `amdgpu_*` libdrm calls). **Correction (3D-KERNEL-INTERFACE.md, `49208a4`): the RADV winsys is not free of direct DRM calls: `radv_amdgpu_bo.c:743` issues the `GEM_MMAP` ioctl directly, and RADV proper (`radv_physical_device.c`) enumerates and opens the device through `drmGetDevices2`/`drmGetVersion`, outside the `ac_drm_*` seam.** The radeonsi winsys also calls `ac_drm_*` heavily; one `drmIoctl`-matching line remains in `amdgpu_bo.c` (not examined).
* `ac_linux_drm.h` declares 59 `ac_drm_*` functions (corrected from "about 70", see 3D-KERNEL-INTERFACE.md; bo alloc/import/export/map, VA ranges and VA ops, contexts, `cs_submit_raw2`, fence queries, syncobj create/wait/export/import/transfer, `query_info`, `query_hw_ip_info`, firmware and sensor queries, user queues, VMID reserve). `ac_drm_device_initialize(fd, is_virtio, ...)` already has two backends: libdrm_amdgpu, and the virtio native-context implementation in `src/amd/common/virtio/` (`amdgpu_virtio*.c`, about 50 kB), compiled under `HAVE_AMDGPU_VIRTIO` and selected by `is_virtio`.
* Remaining libdrm dependence in `ac_linux_drm.h`: it includes libdrm's `amdgpu.h` types (`amdgpu_device_handle`, `amdgpu_bo_handle`, ...) and `drm-uapi/amdgpu_drm.h`; `ac_linux_drm.c` calls `drmGetDevice`/`drmFreeDevice`. The Mesa loader and `util/os_drm.h` also assume DRM nodes. These are headers and a few calls, not a runtime requirement for a native backend (UNVERIFIED: how many other Mesa files assume a DRM fd, for example pipe-loader and EGL platform code; measure before committing).

JUDGEMENT. Emulating libdrm_amdgpu (X547's route) would mean implementing a Haiku `libdrm_amdgpu.so` exposing the whole libdrm_amdgpu ABI plus `drmIoctl`/`xf86drm` behaviour, then also mapping its internals to our ioctls: two layers. Adding a Haiku branch next to the `is_virtio` branch in `ac_linux_drm.c` replaces both layers with one function table and is about the size of a file Mesa already maintains. The cost is carrying a Mesa patch; the benefit is that nothing is pretended to be Linux.

## 6. virtio-gpu in Haiku and its 3D path

### 6.1 The RenkuOS baseline

FACT. Read from RenkuOS/Source `main` `5ff8207d90a29b016c2322b8a52366c57263e58b` ("Merge pull request 579 from idumych/pinephone-loader-panel", 2026-12-04), shallow clone:

* Files: `src/add-ons/kernel/drivers/graphics/virtio/virtio_gpu.cpp` (1037 lines, MIT, Jerome Duval 2023 plus RenkuOS edits), `viogpu.h` (450 lines, the BSD virtio-gpu header from Red Hat), `headers/private/graphics/virtio/virtio_info.h` (46 lines), accelerant `src/add-ons/accelerants/virtio/` (accelerant.cpp, hooks.cpp, mode.cpp; about 570 lines).
* It is 2D only. Commands sent: `GET_DISPLAY_INFO`, `GET_EDID`, `RESOURCE_CREATE_2D`, `RESOURCE_UNREF`, `RESOURCE_ATTACH_BACKING`, `RESOURCE_DETACH_BACKING`, `SET_SCANOUT`, `TRANSFER_TO_HOST_2D`, `RESOURCE_FLUSH`. No `CTX_*`, `*_3D`, `SUBMIT_3D`, capset, blob, UUID or cursor commands are issued (grepped for `VIRTIO_GPU_CMD`).
* Feature negotiation: `negotiate_features(..., VIRTIO_GPU_F_EDID, ...)` only; `VIRGL`, `RESOURCE_UUID` and `RESOURCE_BLOB` are only named by `get_feature_name`. `viogpu.h` does not define `VIRTIO_GPU_F_CONTEXT_INIT`, the ctx-create `context_init` field (it uses the older `padding`), `VIRTIO_GPU_FLAG_INFO_RING_IDX`, `ring_idx`, or the `VIRTIO_GPU_CAPSET_*` ids beyond `VIRGL` and `VIRGL2`. It does define the blob structs, `RESOURCE_MAP_BLOB` and `VIRTIO_GPU_SHM_ID_HOST_VISIBLE`, which are unused.
* Queues and commands: two queues are allocated (control, cursor); only the control queue is used. One page (`B_PAGE_SIZE`) command buffer, one command in flight under `commandLock`; every command is sent with `VIRTIO_GPU_FLAG_FENCE` and a monotonically increasing `fence_id`, waited on a semaphore released by the control-queue interrupt, with a fence-id check on the response. A kernel thread (`updateThread`) calls `TRANSFER_TO_HOST_2D` and `RESOURCE_FLUSH` periodically for the display resource.
* ioctl interface (the whole thing): `B_GET_ACCELERANT_SIGNATURE`, `VIRTIO_GPU_GET_PRIVATE_DATA` (returns the shared-info area id), `VIRTIO_GPU_GET_DEVICE_NAME`, `VIRTIO_GPU_SET_DISPLAY_MODE` (`B_DEVICE_OP_CODES_END + 1..3`). The shared info area holds the mode list, framebuffer area id, EDID.
* Transport: `src/add-ons/kernel/busses/virtio/virtio_pci/virtio_pci.cpp` looks up only the COMMON, ISR, DEVICE and NOTIFY capabilities (`virtio_pci_find_capability`); there is no handling of `VIRTIO_PCI_CAP_SHARED_MEMORY_CFG` (grepped: no match for `SHARED_MEMORY`). `VirtioDevice.cpp` negotiates `VIRTIO_FEATURE_VERSION_1` and 64-bit feature bits.
* RenkuOS planning (`RenkuOS/PlanAndGovernance` `9ed3893ac76274e3c1b63c8a9909dfd96ebb84e9`, `multi-monitor-design.md`): the design document says the driver "programs only output 0" and plans virtio_gpu multi-scanout in phase 0. No 3D or virgl/venus plan was found in that repository or in RenkuOS/Source issues (searched for virgl, venus, vulkan, powervr, radeon).
* Difference from upstream Haiku (haiku/haiku `master` `4eb5b8aa4ba4`): upstream's latest virtio-gpu commit is `924374053a` (2026-11-03) "virtio_gpu: support all enabled scanouts"; upstream `virtio_gpu.cpp` is 984 lines and also negotiates only `VIRTIO_GPU_F_EDID`. The RenkuOS tree was read as the baseline as instructed; its scanout handling was not compared line by line.

FACT, other attempts: no Haiku virgl, Venus or virglrenderer work was found in HaikuPorts, RenkuOSPorts, X547's repositories, the RenkuOS repositories, or GitHub repository search. A forum thread (cocobean, 2024-05-03, "Can you have hardware rendering on an emulated video card?") lists "VirGL Mesa driver" and "Zink (Vulkan)" as ideas, linked from a 2024 GSoC GPU thread, which was not read. Treat "no virgl/venus attempt exists" as UNVERIFIED for private or unindexed work.

### 6.2 How Mesa's virgl and Venus talk to the kernel

FACT, Mesa `3cab3758c7c1`:

* virgl (Gallium, OpenGL): `src/gallium/winsys/virgl/drm/virgl_drm_winsys.c` (46 kB) uses `DRM_IOCTL_VIRTGPU_{GETPARAM, GET_CAPS, RESOURCE_CREATE, RESOURCE_CREATE_BLOB, RESOURCE_INFO, MAP, EXECBUFFER, WAIT, TRANSFER_TO_HOST, TRANSFER_FROM_HOST, CONTEXT_INIT}`, `DRM_IOCTL_GEM_OPEN`, `GEM_FLINK`, plus libdrm calls `drmIoctl`, `drmPrimeHandleToFD`, `drmPrimeFDToHandle`, `drmGetVersion`, `drmCloseBufferHandle`.
* Alternative transport `src/gallium/winsys/virgl/vtest/` (socket to a `virgl_test_server` on the same machine; `virgl_vtest_socket.c`, `virgl_vtest_winsys.c`). It needs a host-side server process and is a development path; it does not use the guest kernel at all. Not useful inside a VM guest without that server.
* Venus (Vulkan): `src/virtio/vulkan/vn_renderer.h` defines `struct vn_renderer` with `ops` (`destroy`, `submit`, `wait`), `shmem_ops` (create/destroy), `bo_ops` (`create_from_device_memory`, `create_from_dma_buf`, `export_dma_buf`, `export_sync_file`, `map`, `flush`, `invalidate`, `destroy`) and `sync_ops` (timeline counter create/reset/read/write, syncobj import/export). Implementations: `vn_renderer_virtgpu.c` (39 kB, DRM virtgpu ioctls: `GETPARAM`, `GET_CAPS`, `CONTEXT_INIT`, `RESOURCE_CREATE_BLOB`, `RESOURCE_INFO`, `MAP`, `EXECBUFFER`, `WAIT`, `GEM_CLOSE`, prime) and `vn_renderer_vtest.c` (32 kB). `vn_renderer_sim_syncobj.c` simulates syncobj where the kernel has none.
* Ioctl surface needed: `drm_virtgpu_*` in `include/drm-uapi/virtgpu_drm.h`: `MAP, EXECBUFFER, GETPARAM, RESOURCE_CREATE, RESOURCE_INFO, TRANSFER_FROM_HOST, TRANSFER_TO_HOST, WAIT, GET_CAPS, RESOURCE_CREATE_BLOB, CONTEXT_INIT` (eleven). Params that Venus tests: `VIRTGPU_PARAM_RESOURCE_BLOB`, `HOST_VISIBLE`, `CROSS_DEVICE`, `CONTEXT_INIT`, `SUPPORTED_CAPSET_IDs`. Capset ids: `VIRGL 1, VIRGL2 2, GFXSTREAM_VULKAN 3, VENUS 4, CROSS_DOMAIN 5, DRM 6`. `VIRTGPU_EXECBUF_RING_IDX` and `VIRTGPU_CONTEXT_PARAM_NUM_RINGS` select the fence ring.
* amdgpu native context over virtio: `src/amd/common/virtio/amdgpu_virtio_device.c` connects with `vdrm_device_connect(fd, VIRTGPU_DRM_CONTEXT_AMDGPU)` over the `DRM` capset (6), via `src/virtio/vdrm/` (`vdrm_virtgpu.c` uses the same virtgpu ioctls).
* `src/drm-shim/` (`drm_shim.c`) fakes a DRM device by wrapping libc calls (open/ioctl/mmap) for testing without hardware. It is a test tool, not a production transport, and relies on LD_PRELOAD-style libc interposition; it is not suitable for shipping on Haiku (JUDGEMENT).

FACT, comparison with the amdgpu winsys: both Venus and amdgpu code reach the kernel through a narrow layer (`vn_renderer` vtable; `ac_drm_*` functions) whose Linux implementation is a thin wrapper over DRM ioctls. Both need: buffer objects with CPU mapping, importing and exporting buffers across processes (dma-buf), a fence/timeline primitive (syncobj, sync_file) and a command submit with a buffer list.

### 6.3 What the virtio driver would need for virgl / Venus (JUDGEMENT, from the facts above)

Kernel driver and transport:

1. Negotiate `VIRGL`, `RESOURCE_UUID`, `RESOURCE_BLOB` and the context-init feature; add the missing definitions to `viogpu.h` (`VIRTIO_GPU_F_CONTEXT_INIT`, `context_init` in `ctx_create`, `INFO_RING_IDX` flag with `ring_idx`, capset ids 3 to 6 and Venus/gfxstream/DRM constants).
2. Read capsets (`GET_CAPSET_INFO`, `GET_CAPSET`) and expose them.
3. Per-client contexts: `CTX_CREATE` with capset id, `CTX_ATTACH_RESOURCE`/`DETACH`, `SUBMIT_3D` with fence, `RESOURCE_CREATE_3D` (virgl), `TRANSFER_*_3D`, blob create, and host-visible mapping (`RESOURCE_MAP_BLOB` into the shared-memory region, which needs a `VIRTIO_PCI_CAP_SHARED_MEMORY_CFG` lookup and BAR mapping in the PCI transport).
4. Replace the single one-page command buffer and global `commandLock` with per-context submission, a descriptor chain for variable-length payloads (the driver already splits headers from data for ATTACH_BACKING), and fence handling that is not "queue must be empty or return B_ERROR". The current send routine returns `B_ERROR` if the control queue is not empty, and waits on one semaphore per command.
5. Per-client resource ownership and teardown (resources and contexts freed when the client's file is closed).
6. Host features: Venus needs the host to run QEMU with `blob=true,venus=true,hostmem=...` (QEMU documentation, search result; not tested here).

Userland:

7. Mesa backend: a Haiku `vn_renderer` implementation (copy of `vn_renderer_virtgpu.c` with the DRM ioctls swapped for the shared Haiku interface), and for GL either Zink on Venus or the virgl Gallium winsys with a Haiku replacement for `virgl_drm_winsys.c`.

## 7. Recommendation

Separate from the facts above; this is judgement.

### 7.1 Build on RadeonGfx or build our own: build our own

* Facts against reuse: GFX6 only, userland-resident via a raw-hardware-access driver, no licence on the files that matter, idle since 2023 (section 2).
* What we keep from it: the measured minimal amdgpu ioctl list (section 2.2), the lesson that RADV runs once the winsys layer is replaced, and the VideoStreams idea that a buffer reference is either an area or a GPU handle plus fence.
* The kernel driver stays kernel-resident (phase 3.0 option 1 or 2 of section 4 of 3D-PROJECT.md), as nvidia-haiku and RenkuOS's `powervr_jh7110` do. That is also what gives us per-client address spaces and hang handling.

### 7.2 Native winsys versus libdrm_amdgpu emulation: native, at Mesa's existing seams

* amdgpu: add a Haiku branch in `ac_linux_drm.c` beside the `is_virtio` branch (59 `ac_drm_*` functions, corrected from "about 70"; the seam is narrower than first stated: RADV also makes direct DRM calls outside it, `radv_amdgpu_bo.c:743` `GEM_MMAP` and the physical-device enumeration in `radv_physical_device.c`, so RADV needs a few patches beyond the backend, 3D-KERNEL-INTERFACE.md 4.4). RADV and radeonsi winsys code is otherwise unmodified. Do not ship a `libdrm_amdgpu.so`.
* virtgpu: add `vn_renderer_haiku` for Venus; for virgl, a Haiku variant of `virgl_drm_winsys.c`. Both would keep their Linux logic and replace only the kernel calls.
* Expect to carry a small Mesa patch set (a few hundred lines of glue plus the new backend files, estimate, UNVERIFIED) rebased onto Mesa as RenkuOS and X547 already do for their patches. Seek upstreaming of the seam changes later.
* Not recommended: a libdrm emulation layer (X547's 2022 route): it duplicates a layer Mesa has just abstracted, and each emulated Linux semantic (dma-buf fds, sync_file, syncobj, GEM flink) must be faked twice.
* Not recommended: `drm-shim` or vtest for production.

### 7.3 radeonsi-first or RADV-first: RADV-first (and Venus-first for virtgpu)

* The scope's exit criterion is "a Vulkan triangle through RADV" (3D-PROJECT.md, phase 3.5).
* Both RADV and Venus need only the Vulkan WSI, and Haiku has working Vulkan WSI precedents (RenkuOS copy path; X547 area path). OpenGL through radeonsi would need a hardware Gallium winsys path in the `hgl` frontend, and the only Haiku winsys that exists is the software one (section 4.1); no precedent exists to copy.
* OpenGL can then arrive through Zink on RADV or Venus (X547's `haiku-zink-r2` already makes Zink work on Haiku over a headless-surface WSI layer), or through radeonsi later if desired. Both radeonsi and RADV already share the `ac_drm_*` seam, so the kernel interface does not depend on this ordering.
* Caveat: Zink on Haiku exists only in X547's fork; moving it forward is work (UNVERIFIED size).

### 7.4 Presentation path

Three steps, each shippable:

1. Copy: render to a CPU-visible image and copy into a `BBitmap` shown with `SetViewBitmap` (the RenkuOS `VK_RENKU_surface` path, which already works with any Vulkan driver). Needs nothing from the kernel interface except CPU mapping of a render target.
2. Area-backed: allocate swapchain images as GPU buffers whose backing is a cloneable Haiku area and wrap them in a `BBitmap(area, B_BITMAP_IS_AREA)` (the `hwaccel-nvidia` WSI design). Needs the kernel interface to import an area as a GPU buffer (the `powervr_jh7110` `IMPORT_AREA` precedent). For the 780M GTT memory is system RAM, so this is a natural fit. Synchronisation: a fence wait before handing the area to app_server.
3. Flip: scanout from a GPU buffer using `set_surface` and flip events (requires accelerant, app_server and 2D-driver changes; not designed).

For virtgpu step 2 is also natural: the guest area is the blob/backing store (`ATTACH_BACKING` of guest pages), and step 3 maps to `SET_SCANOUT` with a resource.

### 7.5 A shared interface shape for amdgpu and virtgpu

The model below is derived from three Haiku precedents: RenkuOS `powervr_jh7110` (`headers/private/drivers/powervr_jh7110.h`, MIT), nvidia-haiku (`NV_HAIKU_MAP`), and the existing Mesa seams (`ac_drm_*`, `vn_renderer`).

Common model (the part that can be shared in meaning and, where cheap, in bytes):

* A devfs node per device, for example `/dev/graphics/<name>/3d` (name only; not decided). Every open file is a client: it owns its GPU address space (amdgpu: a VM with VMID; virtgpu: a host context plus resource id table; powervr: MMU context). Closing the file frees everything.
* `GET_INFO`: API version, driver id, capability bitmap, page size, driver-specific info blob (amdgpu: `AMDGPU_INFO`-like device info; virtgpu: params and capset list).
* Buffer objects are handles with an `area_id`. `BO_CREATE` returns `{handle, area_id}`: the kernel creates a kernel area (or, for host-only memory, a physical mapping) and clones it into the caller (the `powervr_create_buffer` and `NV_HAIKU_MAP` pattern: "no driver mmap hook"). `BO_IMPORT_AREA {area, offset, size}` makes a user area a buffer (Venus `VK_EXT_external_memory_host`, WSI step 2). `BO_EXPORT` returns a cloneable area id for cross-process sharing, replacing dma-buf and prime; `BO_IMPORT` takes one. `BO_CPU_ACCESS` begin/end for cache management (`powervr_buffer_cpu_access` precedent). Buffers are never exposed as fds.
* One fence model: a kernel timeline object per context or queue, 64-bit points, waitable from userland with timeout (backed by a semaphore), with `CREATE`, `SIGNAL`, `WAIT` (any/all), `QUERY`, and export/import of a fence object across processes by id. This one type serves amdgpu's `(ctx, ring, seq)` and syncobj timeline, Venus's `vn_renderer_sync`, virtgpu's `ring_idx` fences, and `powervr_wait`'s sequence numbers. Haiku has no sync_file fd; Mesa already has `vn_renderer_sim_syncobj` and `util_sync_provider` abstractions for platforms without syncobj, which a Haiku provider can implement.
* `SUBMIT`: `{context, engine/ring, opaque command payload (pointer+size, possibly multi-chunk), buffer list with read/write flags, wait points, signal points}` returning a fence point. The envelope is shared; the payload is driver specific (below).
* `WAIT_IDLE` / reset status per client (the `powervr_wait` flags and reset reason pattern), so hangs and page faults are reportable.

Genuinely driver-specific (do not try to unify):

* amdgpu: explicit GPU virtual address management (`GEM_VA` map/unmap with userland-chosen addresses), the IB packet format, BO placement domains (VRAM, GTT, GDS), tiling/metadata, `AMDGPU_INFO` queries, firmware/sensor queries, priority and preemption.
* virtgpu: no GPU VA in the guest; opaque host command streams (virgl, Venus, DRM native context) that the kernel forwards without parsing; capset negotiation; blob flags and host-visible mapping; resource ids; fence ring index.
* Security checking: the amdgpu kernel relies on the VM for isolation; virtgpu relies on the host. The shared envelope does not change either.
* Command stream validation, hang recovery (amdgpu ring/MES reset versus virtio host loss), and power (amdgpu only).

How to share in practice (JUDGEMENT): publish one small common header for the shared operations (info header, BO create/import-area/export/import/close/cpu-access, fence object, submit envelope) with the same opcode numbers in each driver, and let each driver add its own opcodes above a boundary (as `powervr` uses `B_DEVICE_OP_CODES_END + 0x5000`). Put the shared userland logic in one small Haiku library used by both Mesa backends: area mapping and cache of BO mappings, fence waits, the WSI presentation code. The alternative, one fully unified ioctl ABI, would force amdgpu's address-space and virtgpu's host-context models into a common struct, which costs both; do not do that.

Where the code sits: the 780M driver and virtio-gpu 3D can live in different kernel add-ons while sharing the header and the library (the driver for the 780M and its 2D display driver stay one add-on per phase 3.0's open question; this note does not decide that).

### 7.6 Order of work implied (JUDGEMENT)

1. Phase 3.4: write the shared header and the `powervr`-style client/BO/fence ioctls for the 780M (first consumer) and prototype the userland library with a trivial test client, before the kernel GFX bring-up completes.
2. Phase 3.5: Haiku branch in `ac_linux_drm.c`; RADV on a Linux-free winsys; step-1 presentation (copy) using the RenkuOS `VK_RENKU_surface` code as is.
3. virtgpu: `vn_renderer_haiku` and the transport and kernel work in 6.3. Venus first. This can proceed in a VM in parallel because it needs no real GPU; it is the cheapest place to validate the shared interface and the Mesa seams.
4. Presentation steps 2 and 3 after both backends work.

## 8. Other ports of amdgpu (comparison only)

FACT, measured from shallow clones and listings on 2026-12-04:

* FreeBSD `drm-kmod` (`98be24dc99949e0c040e02def52d125e6ddad179`, 2026-11-06): ports Linux DRM drivers with `linuxkpi`. `drivers/gpu/drm/amd/amdgpu`: 558 `.c`/`.h` files, 337 kLOC; `display`: 1047 files, 530 kLOC; `pm`: 258 files; `drm/ttm`: 14 files; scheduler: 4 files. Licence of the imported amdgpu code: 554 of 558 amdgpu files carry the MIT permission text or an MIT SPDX tag; 6 mention the GPL (for example `GPL-2.0 OR MIT` and one `GPL-2.0+`). In `ttm`, 11 of 14 mention GPL (`GPL-2.0 OR MIT`). In the display tree, 1046 of 1047 are MIT and none mention the GPL. The linuxkpi layer in the same repository is split by directory: `linuxkpi/bsd/` (headers including `dma-fence.h`, `dma-resv.h`, `dma-fence-array.h`; BSD-2-Clause) and `linuxkpi/gplv2/` (four headers: `dma-buf.h`, `dma-fence-unwrap.h`, `sync_file.h`, `uapi/linux/sync_file.h`; GPLv2). This confirms the licence reading in section 8 of 3D-PROJECT.md: the GPL exposure is in `dma-buf` and `sync_file`, not in `dma-fence` itself.
* OpenBSD (`openbsd/src` `f8e01e1b00`, 2026-12-04): imported amdgpu is under `sys/dev/pci/drm/amd/amdgpu`: 603 top-level files, 11.7 MB, as the GitHub contents API reported (top level only, without display or pm).
* NetBSD: `sys/external/bsd/drm2` has `amdgpu` (listing only; sizes not measured).

JUDGEMENT. The BSDs show that the amdgpu core, display and pm code is almost entirely MIT and importable; the cost is the compatibility layer, not the licence. For a Haiku native driver the relevant lesson is the one the scope already drew: the memory manager and fence/scheduler code are the entangled part, which the BO/fence/submit interface above is meant to avoid.

## 9. Verification log and gaps

Commits and listings read (all on 2026-12-04):

| What | Ref |
|---|---|
| X547/RadeonGfx | `797e94775d274f243d8e0fe18b434b672bdeb768` |
| X547/libdrm2 | `51afaf402bab744d14da46d0804288328984a53a` |
| X547/VideoStreams | `f79488dc4ef91fc9fe7aabf101aa5d69d4010160` |
| X547/VideoStreamsWsi | `6bd3926c4394f429ede1736835d17c591b84c353` (master), `29e87887ac1ffc5dad04f68eacef253eea051f94` (hwaccel-nvidia) |
| X547/nvidia-haiku | `cc1849cb2c5c327af4f7eccf993b8616855ad7c5` |
| X547/mesa branches | `mesa-nvk-r2` `b28d7c6866821b2a70abc0fa0e67b70461bd9da4`; `haiku-zink-r2` `0b34cd74b9e6c93f02e2e7dc63bff639f570f427`; zink commit `37cd6b395b9` |
| Mesa upstream | `3cab3758c7c12fccd7beaa23a1e1101f4f6efb82` (gitlab.freedesktop.org) |
| RenkuOS/Source | `5ff8207d90a29b016c2322b8a52366c57263e58b` |
| RenkuOS/RenkuOSPorts | `c26460486f23602b6725afa0105cfe7ec2fc958d` |
| RenkuOS/PlanAndGovernance | `9ed3893ac76274e3c1b63c8a9909dfd96ebb84e9` |
| haiku/haiku | `4eb5b8aa4ba4` (master), virtio driver last commit `924374053a` |
| HaikuPorts | master tree listing (13483 paths) |
| FreeBSD drm-kmod | `98be24dc99949e0c040e02def52d125e6ddad179` |

UNVERIFIED, in one list:

* Whether RADV on Haiku with RadeonGfx works today, and any RadeonGfx / X512 status after 2023-01-27. The forum lavapipe thread was only read at page 17 (December 2021) and through search summaries.
* What NVK on Haiku achieves (no README, no status).
* Who implements `BitmapHook` on the BGLView side, and the exact Haiku OpenGL kit location.
* Whether Haiku or RenkuOS contain any private or unpublished virgl, Venus, or amdgpu work; none was found.
* The text of the GSoC 2024 GPU acceleration forum thread (linked from the cocobean post, not opened).
* The NVIDIA GSP firmware licence terms.
* How many Mesa files beyond `ac_linux_drm.c`, the pipe-loader and the EGL platform code assume a DRM fd; the size of the Mesa patch set we would carry.
* Whether the QEMU/Venus host requirements quoted from search results match the QEMU version in use.
* Anything about the powervr userland: the RenkuOS header says the command streams are "as Mesa's pvr driver builds" but RenkuOSPorts builds no `pvr` Vulkan driver (`-Dvulkan-drivers=swrast`), so how that driver's userland reaches `/dev/gpu/powervr_jh7110` was not found.
* Haiku upstream's `virtio_gpu` scanout handling versus the RenkuOS copy beyond the commit and line counts quoted.
