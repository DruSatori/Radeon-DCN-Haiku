# 3D kernel interface (phase 3.4): the shared amdgpu / virtio-gpu userland ABI and the amdgpu kernel model

Status: specification, 2026-12-04. Steps 1-12 of section 8 are done and step 13 C0-C6 (the compute queue) is done, user compute off by default (`46f8f53`, `d54d7ee`: headers, the `/dev/gpu` node, live rings, IH/MSI; `ce04f46`: fences and BOs; `9a8911e`: per-client VM; `fc0385f`: `GPU3D_SUBMIT`, scheduler, hostile-IB suite; `da5bd82`: contexts, `BO_WAIT_IDLE`, cap fix, soak; `5760c99`: L1 hang recovery, `DEAD`, `GPUVM_FAULT`; `adbaa18`: SDMA in the `SUBMIT` model, user DMA gated off at that commit; `af2ab75`: `GPU3D_AMDGPU_INFO`, the kernel half of step 11; `8bcc119`, `bbfccec`: the Mesa stage A backend and the `DEV_INFO` follow-up; `620ed6c`: user DMA on by default, D15; `297ddec`..`614e4d6`: step 12, Mesa stage B, and `0a89989`, the SDMA IB address sign-extension); `18fd15f`..`122594b`: step 13, the MEC compute ring C0-C6, the D19 compute IB check and two bug fixes; the MES half of step 13 (C7) is not planned and the virtgpu extension is not started. Where the implementation differs from the text, the difference is recorded in the section it affects, marked **[implemented: `<commit>`]**; the code is then the authority. It turns the decisions already taken (hosting option 3, native Mesa winsys at the `ac_drm_*` and `vn_renderer` seams, RADV-first and Venus-first, virtio-gpu 3D extends the RenkuOS native driver, target OS RenkuOS) into one interface header, one kernel model and a hardware-testable build order. Companion documents: [3D-PROJECT.md](../3D-PROJECT.md) (phases 3.1, 3.3, 3.4), [3D-PRIOR-ART.md](3D-PRIOR-ART.md) (7.2-7.6), [3D-SHIM-MEASUREMENT.md](3D-SHIM-MEASUREMENT.md) (9-10), [3D-BRINGUP-SEQUENCE.md](3D-BRINGUP-SEQUENCE.md).

## 0. How to read this document

* **[F]** FACT: read from source, with file and line or a commit. Repository HEAD for repo facts is `c767c9f` (branch `3d-phase-3.0`). The working tree also carries **uncommitted** IH/MSI work (phase 3.2: `GATE_IH`, `host_ih_wr32`, `GFX_SLOT_IH_RING`, `pm4_release_mem(..., intr)`); it is cited only where marked "uncommitted" and is not a fact about HEAD.
* **[P]** PROPOSAL: this document's design. Not checked against hardware.
* **[U]** UNVERIFIED: could not be checked here. Collected in section 10.
* **[implemented: `<commit>`]** IMPLEMENTED: what the code at that commit does where it deviates from, narrows or adds to the [P] text next to it. It is a fact about the code (cited as `file:line` at the time of writing, branch `3d-phase-3.0`), not a change to the proposal.
* Decisions that need the user are marked **D1..D15** and collected in section 9.

Source pins used for the facts below, all read on 2026-12-04:

| Tree | Pin |
|---|---|
| This repository | `c767c9f` (HEAD, branch `3d-phase-3.0`) |
| Linux (the repo's UPSTREAM.md pin) | `65e4fd942f72a9dba0e4e257290c4fa1aa756854`, scratch copy of `drivers/gpu/drm/amd/amdgpu` |
| Mesa | `fa5a7cc10e98af16023c67eb7ecd6a9d679682a7` (gitlab.freedesktop.org, 2026-12-04; newer than the `3cab3758c7c1` that 3D-PRIOR-ART read) |
| RenkuOS/Source | `2c4d255534c90d7f744b1304894126d318afee47` (newer than the `5ff8207d90a2` that 3D-PRIOR-ART read) |

Scratch clones were made outside the repository and are not kept.

## 1. Summary

1. One small MIT header, `gpu3d.h`, defines everything both drivers share: info, client handshake, contexts, buffer objects (BOs), a timeline fence object, and a SUBMIT envelope. Each driver adds a second header with its own opcodes above a boundary (`gpu3d_amdgpu.h`, `gpu3d_virtgpu.h`). Opcodes are `B_DEVICE_OP_CODES_END + 0x6000 + n` (section 3).
2. The amdgpu extension is deliberately thin: only `GPU3D_AMDGPU_INFO`, `GPU3D_AMDGPU_VA_OP` and `GPU3D_AMDGPU_BO_METADATA` are new opcodes. IB lists and the user fence are two payload chunk types of the common SUBMIT. Everything else RADV needs maps onto the common BO and fence ioctls (section 4, 59-function table).
3. The virtgpu extension adds `GETPARAM`, `GET_CAPS`, `CONTEXT_INIT`, `BLOB_CREATE`, `RESOURCE_INFO`; command streams ride the common SUBMIT with `engine = VIRT`, `ring = ring_idx` (section 5, 22-row `vn_renderer` table).
4. **One Mesa abstraction serves both sides and all the sync traffic: `struct util_sync_provider`** (14 ops, `src/util/u_sync_provider.h`). `ac_drm_cs_*syncobj*`, `vk_drm_syncobj` (the Vulkan runtime's semaphores and fences) and `vn_renderer` sync all call through it. One Haiku provider over the `GPU3D_FENCE_*` ioctls replaces `util_sync_provider_drm` everywhere. This is the single most useful piece of shared userland code.
5. Two corrections to 3D-PRIOR-ART that change the Mesa patch size (section 4.4): `ac_linux_drm.h` declares **59** `ac_drm_*` functions, not "about 70", and the RADV winsys is **not** free of direct DRM calls (`radv_amdgpu_bo.c:743`), while RADV proper (`radv_physical_device.c`) enumerates and opens the device through `drmGetDevices2`/`drmGetVersion`, outside the `ac_drm_*` seam. The seam is real but narrower than the prior note says.
6. The kernel model (section 6): per-client VM with VMIDs 1-15 and 4-level GMC v11 page tables in carve-out VRAM; a page-granular VRAM allocator over a 3D heap plus wired-system-page GTT BOs; fence = 64-bit ring sequence written by `RELEASE_MEM` plus the CP EOP interrupt through the IH; one in-order scheduler per ring with CPU-resolved dependencies; a 2 s job timeout and a recovery ladder that never resets the whole ASIC in v1.
7. Security (section 7) rests on four things: kernel-only page tables, never mapping kernel memory into a client VM, nulling every area clone when a BO dies (the `powervr_jh7110` precedent), and a validated SUBMIT. The one piece of the model this repository cannot prove is that the gfx11 F32 CP firmware refuses privileged register writes from a user IB; that needs a hostile-IB test before anything ships (U1). **[implemented: `fc0385f`]** The hostile-IB suite has run on haiku780: the CP refuses the privileged writes tried, and the two per-VMID registers it accepts are neutralised per job (section 10, U1).
8. Build order (section 8): 12 steps, each with an exit test, from today's state (S0-S8 pass, IH in progress) to "a userland test client allocates a BO, maps it, submits a `WRITE_DATA` IB through the ioctl and waits on the fence" (step 8) and then the Mesa `ac_drm_*` Haiku backend (steps 11-12).

## 2. Facts this specification rests on

### 2.1 State of this repository (HEAD `c767c9f`) [F]

| # | Fact | Where |
|---|---|---|
| R1 | S0-S8 are **native code written from the bring-up spec**, not vendored Linux IP files: `gfx.c` (734 lines), `gfx_ring.c` (324), `gfx_ring.h` (209), `gfx_fw.c`, `psp.c`. `upstream/linux` holds only the DC subset. So the "what the vendored IP files expect" question (section 6.5) is about a future option, not about code that exists. | `meson.build:144`, `upstream/MANIFEST.txt` (no `gfx_v11_0`, no `amdgpu_drm.h`) |
| R2 | The 3D path runs **once at load, behind the setting `gfx_bringup`**, then halts: CP PFP/ME and MEC ME1 halted, SDMA0 queue 0 disabled and F32 halted, ring 0 still programmed, GFXHUB stays programmed. Nothing runs afterwards. | `gfx.c:11-17`, `DEVELOPER.md` (settings paragraph) |
| R3 | Rings, IBs and write-back live in a fixed 4 MiB window at VRAM offset 72 MiB (`GFX_CARVE_OFFSET`), 8 KiB rings (`GFX_RING_BYTES`), all addressed with VMID 0 as FB-aperture MC addresses. | `host.h:29-30`, `gfx_ring.h:148-156`, `gfx_ring.c:74-87` |
| R4 | S5 context 0 is enabled over a 2 MiB GART range at `0x7fff00000000` whose single-level table (512 PTEs, depth 0) is all invalid. VMID 1-15 are **not** configured (`setup_vmid_config` skipped); the invalidate engine programmed is engine 17 only; no PTE writer exists; no GART mapping of system memory exists. Fixture: `GCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32` `0x64a00001`, START `0x7fff00000`, END `...1ff`, `GCMC_VM_MX_L1_TLB_CNTL` `0x1859`, `GCVM_L2_CNTL` `0x00080e01`. | `gfx.c:204-297`, `tests/fixtures/gfx-survey-haiku780-s8.txt` (GFXHUB block) |
| R5 | MMHUB (display, PSP, DMUB) is **not programmed** by 3D: `MMMC_VM_MX_L1_TLB_CNTL` still `0x501`, `SYSTEM_APERTURE_HIGH_ADDR` still the firmware's `0x0800003f`. GFXHUB has Linux's narrow aperture (`LOW 0x200000`, `HIGH 0x203fff`). | s8 fixture, `gfx.c:241-243` |
| R6 | Fault decode already exists: `GCVM_L2_PROTECTION_FAULT_STATUS` read twice, client CID from bits 16:9, VMID from bits 23:20, address from `ADDR_LO32/HI32`. The stages pass only with the status still 0. | `gfx.c:384-399`, `gfx_ring.c:118-` |
| R7 | The write gate is a **single global** `gHost.gate` (`int gate` in `struct host`); `trace.c allowed()` switches on it. Stages set it around their writes and restore `GATE_DMUB`. Display code runs under other gates on other threads. (Uncommitted: IH adds `host_ih_wr32`, "IH_RB_RPTR / IH_RB_CNTL only, any gate, untraced", i.e. the first run-time write class that does not use the global.) | `host.h:66`, `trace.c:540-562`, `gfx.c:228,295` |
| R8 | The 2D ioctl pattern: legacy `device_hooks`; `rdcn_open` returns a **constant** sentinel cookie per node (`TRACE_COOKIE`, `GFX_COOKIE`, no per-client state); ops are `B_DEVICE_OP_CODES_END + 0x100..0x105`; user buffers are copied with `user_memcpy`/`user_strlcpy` (never dereferenced); a user-visible area is made by `create_area(... B_CLONEABLE_AREA)` and returned as an `area_id`; the frame buffer is cloned into the caller with `vm_clone_area(B_CURRENT_TEAM, ..., sFbArea, true)` (prototype declared locally from hrev60107 `vm.h:111,180`). | `host.c:159-160,3989-4156`, `rdcn_ioctl.h:17-37` |
| R9 | VRAM map of the 4 GiB carve-out as used today: `[8 MiB, 56 MiB)` scanout slots, `56 MiB` cursor, `[64, 68 MiB)` DC/PSP window (first 2 MiB for DC), `[72, 76 MiB)` GFX window, TMR at `128 MiB` (max 64 MiB), top 128 MiB reserved (`P1A_TOP_RESERVED`). `vramSize` = `FB_LOCATION_TOP - BASE`, FB_OFFSET `0x760` gives the physical alias `0x760000000`. | `modeset.h:18-22`, `rdcn_cursor.h:21`, `host.h:19-34`, `psp.c:69-70,416-425`, `p1a_gate.h:113` |
| R10 | PCI: GPU `1002:1900`, MSI capability present (4 vectors capable, disabled), MSI-X present (4 entries, BAR5+0x42000), INTx line 38; BAR5 only (doorbell BAR not surveyed). | s8 fixture header |

### 2.2 Haiku / RenkuOS precedents [F]

| # | Fact | Where |
|---|---|---|
| H1 | `B_DEVICE_OP_CODES_END = 9999`. radeon_dcn graphics node uses `END + 0x100..0x105` (+ the VESA/framebuffer ops `END + 1..3`); virtio_gpu uses `END + 1..3`; powervr uses `END + 0x5000..0x5011`; nvidia-haiku uses `END + 1 + <NVIDIA escape number>`. | RenkuOS `headers/os/drivers/Drivers.h:123`; `virtio_info.h:40-42`; `powervr_jh7110.h:30-48`; 3D-PRIOR-ART 3 |
| H2 | powervr's design is the template: open file = client = GPU address space; buffer = **kernel area cloned into the calling team** (`create_area(B_FULL_LOCK)` then `vm_clone_area(team, ..., B_ANY_ADDRESS, B_READ_AREA\|B_WRITE_AREA, REGION_NO_PRIVATE_MAP, kernelArea, true)`); handle = per-client counter; `IMPORT_AREA` clones the caller's own `B_FULL_LOCK`, writable, non-kernel area, `lock_memory`s it and takes `get_memory_map_etc`; delete does `vm_change_clones_to_null_areas(kernelArea)` then `vm_delete_area(team, userArea)` then `delete_area`; `SET_BUFFER_CPU_ACCESS` begin/end nests for cache sync; `WAIT` drops the client lock before blocking and `copy_out`s status flags; the uncached view is `vm_map_physical_memory_vecs`. | `driver.cpp:251-447,1618-1700,1819-1860` |
| H3 | powervr rejects, in `import_area`: an area not owned by the caller's team, `lock != B_FULL_LOCK`, no `B_WRITE_AREA`, `B_KERNEL_AREA`, unaligned or out-of-range offsets/sizes, buffers over 512 MiB. | `driver.cpp:255-259,344-372` |
| H4 | Haiku has no driver mmap hook; the nvidia-haiku pattern is a Haiku-only ioctl returning an `area_id` made with `vm_clone_area` / `vm_map_physical_memory(_vecs)` + `vm_set_area_memory_type`. | 3D-PRIOR-ART 3 (nvidia-haiku `BaseDevice.cpp`) |
| H5 | RenkuOS virtio_gpu is a **device_manager** driver (`driver_module_info` + `device_module_info`), one `commandBuffer` page, global `commandLock`, `send_cmd` returns `B_ERROR` if the control queue is not empty, every command waits on a semaphore. `virtio_gpu_open` **sets up the display on first open** (`openCount`). The node is published as `graphics/virtio/<id>` in `register_child_devices` via one `publish_device`. Features negotiated: `VIRTIO_GPU_F_EDID` only. `viogpu.h` has the blob structs and `CTX_*`/`SUBMIT_3D` command numbers but no `context_init`, `ring_idx` or capset ids 3-6. | `virtio_gpu.cpp:135-176,748-800,830-884,962-985`, 3D-PRIOR-ART 6.1 |
| H6 | RenkuOS ships a virtio bus manager; `virtio_pci.cpp` looks up only COMMON/ISR/DEVICE/NOTIFY capabilities, not the shared-memory capability host-visible blobs need. | 3D-PRIOR-ART 6.1 |

### 2.3 Mesa seams [F]

| # | Fact | Where (Mesa `fa5a7cc1`) |
|---|---|---|
| M1 | `ac_linux_drm.h` declares **59** `ac_drm_*` functions (`grep -c ^MESAPROC`). Of those, **39** are called from the RADV winsys and `radv_physical_device.c` (list in section 4.2), 9 more only through `ac_gpu_info.c` (RADV reaches them via `ac_query_gpu_info`), 1 from `ac_video.c`, 10 by neither. | `ac_linux_drm.h`, grep over `src/amd/vulkan`, `src/amd/common` |
| M2 | `ac_drm_device_initialize(fd, is_virtio, ...)` has two backends, libdrm_amdgpu and virtio native context (`HAVE_AMDGPU_VIRTIO`); every other function is `if (dev->is_virtio) ...; #endif <libdrm or drm_ioctl_write_read>`. The header already has a **third platform branch**: `#if !defined(_WIN32) ... #else` defines the constants/struct subset by hand and `u_stub.h` turns every function into a `static inline` stub. A Haiku branch can follow that pattern. | `ac_linux_drm.h:11-90,236-244`, `ac_linux_drm.c:33-72`, `util/u_stub.h` |
| M3 | All sync goes through `struct util_sync_provider` (create, destroy, handle_to_fd, fd_to_handle, import_sync_file, export_sync_file, wait, reset, signal, timeline_signal, timeline_wait, query, transfer, finalize, clone). `ac_drm_cs_*syncobj*` call `dev->p->...`; `vk_drm_syncobj.c` calls `device->sync->...` and has `vk_drm_syncobj_get_type_from_provider(provider)`; `vn_renderer_virtgpu.c` calls `gpu->sync->...` and falls back to `vn_renderer_sim_syncobj` when the provider has no `timeline_signal`. Only `util_sync_provider_drm(fd)` is DRM specific (`#if HAVE_LIBDRM`). | `u_sync_provider.h:11-48`, `ac_linux_drm.c:455-521`, `vk_drm_syncobj.c:48-76,659-706`, `vn_renderer_virtgpu.c:976-994` |
| M4 | RADV does **not** stay inside the seam: `radv_amdgpu_bo.c:743` calls `drm_ioctl_write_read(fd, DRM_AMDGPU_GEM_MMAP)` then `mmap(fd, addr_ptr)` (the virtio branch uses `ac_drm_bo_cpu_map` instead); `radv_amdgpu_winsys.c:362` calls `vk_drm_syncobj_get_type(fd)` (needs `util_sync_provider_drm`); `radv_amdgpu_cs.c:1200-1260` merges sync files with libsync `sync_accumulate`; `radv_physical_device.c:2628-2680,2742-2757,3263-3286` opens `drm_device->nodes[DRM_NODE_RENDER]`, calls `drmGetVersion` and requires the name `amdgpu` or `virtio_gpu`, opens the primary node for KHR_display and issues `DRM_AMDGPU_INFO` on it, and re-enumerates with `drmGetDeviceFromDevId`. | as listed |
| M5 | RADV's submit contract: `ac_drm_cs_submit_raw2(ctx, bo_list=0, chunks)` with chunks `IB` (va, bytes, ip_type, ip_instance, ring, flags), `FENCE` (user fence bo + offset; 4 qwords per `(ip,ring)` in a `fence_bo`), `SYNCOBJ_TIMELINE_WAIT/SIGNAL` (or `SYNCOBJ_IN/OUT`), `BO_HANDLES`; returns `seq_no` per `(ctx, ip, ring)`; completion is polled with `ac_drm_cs_query_fence_status(ctx, ip, instance, ring, seq, timeout)`; errors `-ENOMEM` (retried for 1 s), `-ECANCELED`, `-ENODATA`, `-ETIME` (context lost). VA ranges come from a **userland** allocator (`ac_drm_va_range_alloc` -> libdrm `amdgpu_vamgr`); `AMDGPU_VA_OP_MAP/UNMAP/REPLACE/CLEAR` flags are `READABLE\|WRITEABLE\|EXECUTABLE\|PRT\|MTYPE_*`; map/unmap may use a `vm_timeline_syncobj` (`raw2`) and wait for the point. | `radv_amdgpu_cs.c:1750-1900`, `radv_amdgpu_bo.c:33-81,472-560` |
| M6 | RADV reads at start-up: `AMDGPU_INFO_DEV_INFO`, `MEMORY`, `VRAM_GTT`, `VRAM_USAGE`/`VIS_VRAM_USAGE`/`GTT_USAGE`, `HW_IP_INFO`/`HW_IP_COUNT` per IP, `FW_VERSION` for ME/PFP/MEC(/SDMA/VCN), `READ_MMR_REG` of `0x263e` (`GB_ADDR_CONFIG`, absolute dword offset = GC base `0x1260` + `0x13de`), `MAX_IBS` (optional, falls back to 50/192), `address32_hi` via `ac_drm_query_sw_info`, marketing name, PCI bus info. In operation: `TIMESTAMP`, `NUM_BYTES_MOVED`, `NUM_EVICTIONS`, `NUM_VRAM_CPU_PAGE_FAULTS`, `SENSOR`, `GPUVM_FAULT` (on device loss). | `ac_gpu_info.c:1514-1880`, `ac_linux_drm.c:681-800`, `radv_amdgpu_winsys.c:36-95`, `soc21.c:288-345` (Linux, allowed-register list; `GB_ADDR_CONFIG` entry at `:307,317`) |
| M7 | Venus: `vn_renderer` = `ops{destroy,submit,wait}` + `shmem_ops{create,destroy}` + `bo_ops{create_from_device_memory,create_from_dma_buf,destroy,export_dma_buf,export_sync_file,map,flush,invalidate}` + `sync_ops{create,create_from_syncobj,destroy,export_syncobj,reset,read,write}` (22 functions). The virtgpu backend needs `GETPARAM` (`3D_FEATURES`, `CAPSET_QUERY_FIX`, `RESOURCE_BLOB`, `CONTEXT_INIT`, `HOST_VISIBLE`, `BLOB_ALIGNMENT`, `CROSS_DEVICE`; **`HOST_VISIBLE` or `GUEST_VRAM` is mandatory**), `GET_CAPS` (Venus capset 4), `CONTEXT_INIT` (capset id, 64 rings, poll mask 0), `RESOURCE_CREATE_BLOB`, `RESOURCE_INFO`, `MAP`, `EXECBUFFER` (flags `RING_IDX`, `ring_idx`, out syncobjs `(handle, point)`), `GEM_CLOSE`, prime. | `vn_renderer.h:80-186`, `vn_renderer_virtgpu.c:107-296,777-858,1040-1098`, `virtgpu_drm.h` |

### 2.4 Linux facts used by the kernel model [F]

| # | Fact | Where (Linux `65e4fd94`) |
|---|---|---|
| L1 | VM geometry on GC 11: `amdgpu_vm_adjust_size(adev, 256*1024, 9, 3, 48)`: 256 TB, 48-bit, block size 9 bits, 3 directory levels (+ the page-table level). PDE/PTE bit layouts in the comment at `gmc_v11_0.c:418-447` (PTE: 0 valid, 1 system, 2 snooped, 4 exec, 5 read, 6 write, 11:7 fragment, 47:12 address, 50:48 MTYPE; PDE: 0 valid, 1 system, 47:6 address, 63:59 block fragment size). | `gmc_v11_0.c:788-796,418-447` |
| L2 | VRAM PTE address = VRAM offset + `vm_manager.vram_base_offset` = `GCMC_VM_FB_OFFSET << 24` (the physical alias); PDE addresses of VRAM tables are converted with `amdgpu_gmc_vram_mc2pa`; system pages get `SYSTEM`, and `SNOOPED` if the TTM caching is cached. | `amdgpu_vm.c:1362`, `amdgpu_device.c:4676`, `gfxhub_v3_0.c:114-117`, `gmc_v11_0.c:449-455`, `amdgpu_ttm.c:1447-1500` |
| L3 | VMIDs: 16 per hub, VMID 0 is the system context; graphics 1-7, KFD 8-15 (`first_kfd_vmid = 8`, or 1 with `disable_kq`). Per-VMID registers: `GCVM_CONTEXTn_CNTL` (`ctx_distance` 1 dword), PT base/start/end (`ctx_addr_distance` 2 dwords), set up with depth = `num_level`, block size `block_size - 9`, all `*_PROTECTION_FAULT_ENABLE_DEFAULT` = 1, `RETRY_PERMISSION_OR_INVALID_PAGE_FAULT = !noretry`. | `gmc_v11_0.c:850-861`, `gfxhub_v3_0.c:295-342,489-492` |
| L4 | A VMID's page-table base is written **by the ring** (`gmc_v11_0_emit_flush_gpu_tlb`: `emit_wreg` ptb lo/hi, then `emit_reg_write_reg_wait` on the invalidate engine's REQ/ACK, optional semaphore on MMHUB) at the start of a job; a CPU MMIO variant exists (`gfxhub_v3_0_setup_vm_pt_regs`). | `gmc_v11_0.c:355-400`, `gfxhub_v3_0.c:119-130` |
| L5 | Linux does **not parse IBs** on gfx11 or SDMA 6: the only parsers are UVD/VCE (`amdgpu_cs.c:1056` "Only for UVD/VCE VM emulation"); `gfx_v11_0.c` and `sdma_v6_0.c` set no `parse_cs`/`patch_cs_in_place`. Isolation is the VM plus CP/SDMA privilege handling. | `amdgpu_cs.c:1050-1100`, grep of the two IP files |
| L6 | The emit functions Linux's IP files provide per ring (`gfx_v11_0_ring_funcs_gfx`: `emit_ib`, `emit_fence`, `emit_pipeline_sync`, `emit_vm_flush`, `emit_hdp_flush`, `emit_cntxcntl`, `emit_wreg`, `emit_reg_wait`, `emit_reg_write_reg_wait`, `emit_mem_sync`, `insert_nop`, `begin_use/end_use`; frame size 247 dwords with 16 IBs, `emit_ib_size` 4); SDMA: `emit_ib` (5+7+6), `emit_fence` (x3 10 dwords), `emit_vm_flush`, `emit_pipeline_sync`. | `gfx_v11_0.c:7128-7181`, `sdma_v6_0.c:1726-1760` |
| L7 | Default job timeout is **2000 ms** for all queue types. | `amdgpu_device.c:3596-3598`, `amdgpu_drv.c:361-370` |
| L8 | `AMDGPU_INFO_READ_MMR_REG` takes an **absolute** dword register offset, count <= 128, and only whitelisted registers (`soc21_allowed_read_registers`). | `amdgpu_kms.c:889-913`, `soc21.c:288-345` |

## 3. The common interface (proposal)

### 3.1 Name, location, carriage, versioning, numbering

* **Name [P, D1].** `gpu3d` (header `gpu3d.h`, prefix `GPU3D_`/`gpu3d_`). It is not `rdcn_*` because it must not belong to one driver, and not `amdgpu_*` because virtio uses it too.
* **Files in this repository [P].** `include/gpu3d.h` (common), `include/gpu3d_amdgpu.h`, `include/gpu3d_virtgpu.h`. `include/` is where `rdcn_ioctl.h` lives and where both the kernel add-on (`-Iinclude`) and the userland tools already look. All three are header-only, MIT, no kernel-only types (they include only `<Drivers.h>`/`<OS.h>`/`<SupportDefs.h>`), so Mesa and the self-test can include them unchanged.
* **How RenkuOS carries it [P].** A **verbatim copy** at `headers/private/drivers/gpu3d.h` (+ the two extension headers beside it), the place `powervr_jh7110.h` lives (`Source/headers/private/drivers/`), included by the virtio driver (`src/add-ons/kernel/drivers/graphics/virtio/`) and by the Mesa port with `-I headers/private`. No submodule. Keep the copies honest the way this repository already keeps vendored files honest: a first-line comment `GPU3D-HEADER sha256 <hash of the file body>`, and a check in each tree that recomputes it (this repository has `upstream/MANIFEST.txt` and `tools/license_gate.sh` as models). The header is the contract; the repository that changes it bumps `GPU3D_API_VERSION` and re-copies.
* **Versioning [P].**
  * `GPU3D_API_VERSION` is one integer (powervr's convention, `POWERVR_JH7110_API_VERSION 2`). It changes only for an incompatible change. `GET_INFO` reports the kernel's; `CLIENT_INIT` carries the client's; the kernel refuses a client newer than itself with `B_BAD_VALUE` and accepts older ones.
  * Every struct is fixed size and **append-never**: a size is part of the opcode's contract (`length` must equal it). New fields use the `reserved` space and a feature bit negotiated at `CLIENT_INIT`; anything bigger is a new opcode.
  * `reserved` fields and unused `flags` bits must be zero on input; the kernel returns `B_BAD_VALUE` if not (so a future bit cannot be silently ignored by an old kernel).
  * Per-driver extension: `gpu3d_info.driver_version` (amdgpu and virtgpu number their own extension contract independently).
* **Opcode numbering [P].** `B_DEVICE_OP_CODES_END` is 9999 (H1). `GPU3D_OP_BASE = B_DEVICE_OP_CODES_END + 0x6000` (= 34575). Common `0x6000-0x60ff`, amdgpu `0x6100-0x61ff`, virtgpu `0x6200-0x62ff`, `0x6300+` free. This clears every number in H1 (`0x5000` powervr is the nearest). The ranges are per device node, so the numbers only have to be unique within one node; they are kept distinct across drivers so that a stray ioctl on the wrong node is `B_DEV_INVALID_IOCTL` rather than a misparse.
* **Device nodes [P, D1].** One node per GPU, **separate from the display node**: amdgpu `/dev/gpu/radeon_dcn_<bus><dev><fn>`, virtio `/dev/gpu/virtio/<id>` (a second `publish_device` with a second `device_module_info` in `register_child_devices`; the existing module must not be reused because its `open` starts the display, H5). `/dev/gpu/` is the directory powervr uses (`/dev/gpu/powervr_jh7110`). Separate from `/dev/graphics/` because app_server scans `/dev/graphics` and asks every entry for an accelerant signature [U12]. A client finds a device by listing `/dev/gpu/**`, opening each and calling `GPU3D_GET_INFO` (`driver_id`, PCI ids). The node exists only if the driver's `3d` condition holds (D13: for amdgpu, the `gfx_bringup` setting and a passed S0-S8; later a dedicated `3d` setting per 3D-PROJECT 3.6).
* **ioctl convention [P].** `status_t control(cookie, op, buffer, length)`: `buffer` is a **user** pointer, `length == sizeof(struct)` exactly (else `B_BAD_VALUE`), the kernel does `user_memcpy` in, never re-reads user memory after validation (no TOCTOU), `user_memcpy` out, and returns the status; it never writes `buffer` on a failure that happened before the copy-in. All pointers inside structs are `uint64`. Blocking ioctls (`FENCE_WAIT`, `BO_WAIT_IDLE`, `SUBMIT` when the queue is full) drop every client and device lock before they block and are interruptible (`B_INTERRUPTED`; userland retries with the remaining timeout, as `powervr_wait` does).
* **Time [P].** `abs_timeout_ns` is an absolute time on `system_time() * 1000`; `INT64_MAX` = infinite; a time in the past with an unsignaled object returns `B_TIMED_OUT` immediately (this is how `ac_drm_cs_query_fence_status(..., 0)` polls).

### 3.2 The header

```c
/* gpu3d.h -- common 3D client interface of the radeon_dcn (780M) and virtio_gpu kernel drivers. MIT. */
#ifndef GPU3D_H
#define GPU3D_H
#include <Drivers.h>
#include <OS.h>

#define GPU3D_API_VERSION	1

#define GPU3D_OP_BASE		(B_DEVICE_OP_CODES_END + 0x6000)	/* 34575 */
#define GPU3D_OP_AMDGPU		(GPU3D_OP_BASE + 0x100)
#define GPU3D_OP_VIRTGPU	(GPU3D_OP_BASE + 0x200)

enum {
	GPU3D_GET_INFO = GPU3D_OP_BASE,		/* any open file, no CLIENT_INIT needed */
	GPU3D_CLIENT_INIT,			/* once per open file; creates the VM / host context */
	GPU3D_CONTEXT_CREATE,
	GPU3D_CONTEXT_DESTROY,
	GPU3D_CONTEXT_QUERY_STATE,
	GPU3D_CONTEXT_GET_FENCE,		/* the queue timeline of (context, engine, ring) */
	GPU3D_BO_CREATE,
	GPU3D_BO_CLOSE,
	GPU3D_BO_MAP,
	GPU3D_BO_UNMAP,
	GPU3D_BO_IMPORT_AREA,
	GPU3D_BO_EXPORT,
	GPU3D_BO_IMPORT,
	GPU3D_BO_QUERY,
	GPU3D_BO_CPU_ACCESS,
	GPU3D_BO_WAIT_IDLE,
	GPU3D_FENCE_CREATE,
	GPU3D_FENCE_DESTROY,
	GPU3D_FENCE_SIGNAL,
	GPU3D_FENCE_WAIT,
	GPU3D_FENCE_QUERY,
	GPU3D_FENCE_RESET,
	GPU3D_FENCE_TRANSFER,
	GPU3D_FENCE_EXPORT,
	GPU3D_FENCE_IMPORT,
	GPU3D_SUBMIT,
};

enum { GPU3D_DRIVER_AMDGPU = 1, GPU3D_DRIVER_VIRTGPU = 2 };

/* gpu3d_info.features / client_init features */
#define GPU3D_FEAT_MULTI_CONTEXT	(1ull << 0)	/* CONTEXT_CREATE beyond the default context */
#define GPU3D_FEAT_BO_SHARE		(1ull << 1)	/* BO_EXPORT / BO_IMPORT */
#define GPU3D_FEAT_BO_IMPORT_AREA	(1ull << 2)
#define GPU3D_FEAT_FENCE_SHARE		(1ull << 3)	/* FENCE_EXPORT / FENCE_IMPORT */
#define GPU3D_FEAT_CLIENT_VM		(1ull << 4)	/* the client maps BOs at addresses it chooses (amdgpu) */
#define GPU3D_FEAT_HOST_CONTEXT		(1ull << 5)	/* virtgpu: one host context per client */
#define GPU3D_FEAT_CPU_COHERENT		(1ull << 6)	/* CPU mappings need no BO_CPU_ACCESS cache ops */
#define GPU3D_FEAT_USER_FENCE		(1ull << 7)	/* amdgpu USER_FENCE chunk */

#define GPU3D_ENGINE_GFX	0		/* = AMDGPU_HW_IP_GFX */
#define GPU3D_ENGINE_COMPUTE	1		/* = AMDGPU_HW_IP_COMPUTE */
#define GPU3D_ENGINE_DMA	2		/* = AMDGPU_HW_IP_DMA */
#define GPU3D_ENGINE_VIRT	16		/* virtgpu 3D command rings; ring = ring_idx */

#define GPU3D_DOMAIN_SYSTEM	0x1		/* wired system pages (amdgpu GTT) */
#define GPU3D_DOMAIN_DEVICE	0x2		/* amdgpu VRAM carve-out; virtgpu host blob memory */
#define GPU3D_DOMAIN_COUNT	2		/* index into gpu3d_info.domain_size[] = bit number */

struct gpu3d_info {
	uint32	api_version;		/* GPU3D_API_VERSION of the kernel */
	uint32	driver_id;		/* GPU3D_DRIVER_* */
	uint32	driver_version;		/* of the driver's extension header */
	uint32	page_size;
	uint64	features;		/* GPU3D_FEAT_* */
	uint32	engine_mask;		/* 1 << GPU3D_ENGINE_* */
	uint32	domain_mask;		/* GPU3D_DOMAIN_* */
	uint64	domain_size[GPU3D_DOMAIN_COUNT];	/* bytes the 3D heap offers per domain */
	uint64	va_start;		/* client VA range, inclusive; 0, 0 when the driver has none */
	uint64	va_end;
	uint32	pci_vendor, pci_device, pci_revision;
	uint32	pci_location;		/* bus << 16 | device << 8 | function (domain 0) */
	uint32	max_chunks, max_bos, max_sync_points, max_jobs_in_flight;	/* per SUBMIT / per client */
	uint64	reserved[4];
};
_Static_assert(sizeof(struct gpu3d_info) == 128, "gpu3d_info");

struct gpu3d_client_init {
	uint32	api_version;		/* in: GPU3D_API_VERSION the client was built against */
	uint32	flags;			/* in: must be 0 */
	uint64	features_requested;	/* in */
	uint64	features_granted;	/* out */
	uint32	kernel_api_version;	/* out */
	uint32	client_id;		/* out: nonzero, unique per boot (also the amdgpu PASID) */
	uint64	reserved[2];
};
_Static_assert(sizeof(struct gpu3d_client_init) == 48, "gpu3d_client_init");

/* ---- contexts. Handle 0 is the client's default context, created by CLIENT_INIT. ---- */
#define GPU3D_CONTEXT_DEFAULT	0
#define GPU3D_PRIORITY_LOW	0
#define GPU3D_PRIORITY_NORMAL	1
#define GPU3D_PRIORITY_HIGH	2	/* refused (B_NOT_ALLOWED) for non-privileged clients in v1 */
#define GPU3D_PRIORITY_REALTIME	3	/* likewise */

struct gpu3d_context_create {
	uint32	flags;			/* 0 */
	uint32	priority;		/* GPU3D_PRIORITY_* */
	int32	handle;			/* out */
	uint32	reserved;
};
struct gpu3d_context_destroy { int32 handle; uint32 reserved; };

#define GPU3D_CTX_LOST		0x01	/* sticky: no further submits are accepted (B_CANCELED) */
#define GPU3D_CTX_GUILTY	0x02	/* its job hung or faulted (since the last query) */
#define GPU3D_CTX_INNOCENT	0x04	/* a job of it was in flight when another context hung */
#define GPU3D_CTX_PAGE_FAULT	0x08
#define GPU3D_CTX_RESET		0x10	/* the engine was reset since the last query */
#define GPU3D_CTX_VRAM_LOST	0x20	/* device memory contents may be lost (never set in v1) */
struct gpu3d_context_query_state {
	int32	context;
	uint32	flags;			/* out: GPU3D_CTX_*; all but LOST cleared by the read */
	uint32	reset_count;		/* out: monotonic */
	uint32	reserved;
	uint64	fault_address;		/* out: of the last PAGE_FAULT */
	uint64	reserved2;
};
struct gpu3d_context_get_fence {
	int32	context;
	uint32	engine;
	uint32	ring;
	int32	fence;			/* out: the (context, engine, ring) timeline object, created on first use */
	uint64	last_point;		/* out: last point queued on it */
	uint64	reserved;
};
_Static_assert(sizeof(struct gpu3d_context_create) == 16 && sizeof(struct gpu3d_context_query_state) == 32
	&& sizeof(struct gpu3d_context_get_fence) == 32, "gpu3d_context");

/* ---- buffer objects. Handles are per client, > 0. Memory is always zero-filled when handed out. ---- */
#define GPU3D_BO_NO_CPU_ACCESS	0x0001	/* never mapped by the CPU (BO_MAP returns B_NOT_ALLOWED) */
#define GPU3D_BO_CPU_WC		0x0002	/* CPU view write-combined (device domain; advisory for system) */
#define GPU3D_BO_CPU_MAP	0x0004	/* create the CPU mapping now (area, address in the reply); renamed from GPU3D_BO_MAP, which shadowed the BO_MAP opcode (d54d7ee) */
#define GPU3D_BO_SHAREABLE	0x0008	/* BO_EXPORT allowed; the CPU area is B_CLONEABLE_AREA */
#define GPU3D_BO_DRIVER_MASK	0xffff0000	/* driver-specific bits; unknown ones are B_BAD_VALUE */

struct gpu3d_bo_create {
	uint64	size;			/* in: bytes; out: rounded up to the page size */
	uint64	alignment;		/* in: power of two >= page size, or 0 */
	uint32	domains;		/* in: acceptable GPU3D_DOMAIN_*; the kernel tries DEVICE first, then SYSTEM
					 * (section 6.1; the bit order is not a preference order);
					 * out: the single domain it was placed in */
	uint32	flags;			/* in: GPU3D_BO_* | driver bits */
	int32	handle;			/* out */
	area_id	area;			/* out: CPU mapping in the caller's team, or -1 */
	uint64	address;		/* out: CPU address of the mapping, or 0 */
};
struct gpu3d_bo_close { int32 handle; uint32 reserved; };
#define GPU3D_MAP_READ_ONLY	0x1
#define GPU3D_MAP_FIXED		0x2	/* address in = where; B_EXACT_ADDRESS, else B_BAD_VALUE if taken */
struct gpu3d_bo_map {
	int32	handle;
	uint32	flags;			/* GPU3D_MAP_* */
	uint64	offset;			/* page aligned */
	uint64	size;			/* page granular, 0 = rest of the BO */
	uint64	address;		/* in with FIXED, out */
	area_id	area;			/* out */
	uint32	reserved;
};
struct gpu3d_bo_unmap { int32 handle; uint32 reserved; };	/* the caller's team's mapping */
struct gpu3d_bo_import_area {
	area_id	area;			/* in: of the caller's team: B_FULL_LOCK, writable, not kernel */
	uint32	domains;		/* in: GPU3D_DOMAIN_SYSTEM only */
	uint64	offset;			/* page aligned */
	uint64	size;			/* rounded up to pages */
	uint32	flags;			/* GPU3D_BO_* | driver bits (MAP/NO_CPU_ACCESS ignored) */
	int32	handle;			/* out */
	uint64	reserved;
};
struct gpu3d_bo_export {
	int32	handle;
	uint32	flags;			/* 0 */
	uint64	share_id;		/* out: 64-bit random token, nonzero; BO must be GPU3D_BO_SHAREABLE */
	area_id	area;			/* out: the CPU area (cloneable) or -1 */
	uint32	reserved;
	uint64	size;			/* out */
};
struct gpu3d_bo_import {
	uint64	share_id;		/* in */
	uint32	flags;			/* in: 0 */
	int32	handle;			/* out: a new handle on the same BO */
	uint64	size;			/* out */
	uint32	domain;			/* out */
	uint32	bo_flags;		/* out */
};
struct gpu3d_bo_query {
	int32	handle;
	uint32	reserved;
	uint64	size;			/* out */
	uint32	domain;			/* out */
	uint32	flags;			/* out: as created, incl. driver bits */
	uint64	share_id;		/* out: 0 if never exported */
	uint64	reserved2;
};
#define GPU3D_CPU_ACCESS_BEGIN	0x1
#define GPU3D_CPU_ACCESS_END	0x2
#define GPU3D_CPU_ACCESS_READ	0x4
#define GPU3D_CPU_ACCESS_WRITE	0x8
struct gpu3d_bo_cpu_access {
	int32	handle;
	uint32	flags;			/* BEGIN|END, READ|WRITE; nests per BO; no-op with FEAT_CPU_COHERENT */
	uint64	offset, size;
};
struct gpu3d_bo_wait_idle {
	int32	handle;
	uint32	flags;			/* GPU3D_CPU_ACCESS_READ/WRITE: what the caller wants to do next */
	int64	abs_timeout_ns;
	uint32	busy;			/* out: 1 if still referenced by an unfinished job (B_TIMED_OUT too) */
	uint32	reserved;
};

/* ---- fences: one 64-bit timeline object, also usable as a binary (point 0) object ---- */
#define GPU3D_FENCE_TIMELINE	0x1	/* else binary: waits and signals use point 0 */
#define GPU3D_FENCE_SIGNALED	0x2	/* binary only: created in the signaled state */
struct gpu3d_fence_create { uint32 flags; int32 handle; uint64 initial_point; };	/* point: timeline only */
struct gpu3d_fence_destroy { int32 handle; uint32 reserved; };
struct gpu3d_fence_signal {		/* CPU signal; timeline points must exceed the current value */
	uint64	handles;		/* int32[count] */
	uint64	points;			/* uint64[count], ignored for binary */
	uint32	count;
	uint32	reserved;
};
#define GPU3D_WAIT_ALL		0x1	/* else any */
#define GPU3D_WAIT_FOR_SUBMIT	0x2	/* a point/payload not yet queued is waited for instead of B_BAD_VALUE */
struct gpu3d_fence_wait {
	uint64	handles;		/* int32[count] */
	uint64	points;			/* uint64[count] */
	uint32	count;
	uint32	flags;			/* GPU3D_WAIT_* */
	int64	abs_timeout_ns;
	uint32	first_signaled;		/* out: index (ANY) */
	uint32	reserved;
};
#define GPU3D_QUERY_LAST_QUEUED	0x1	/* report the last queued point, not the signaled one */
struct gpu3d_fence_query { uint64 handles; uint64 points; uint32 count; uint32 flags; };
struct gpu3d_fence_reset { uint64 handles; uint32 count; uint32 reserved; };	/* binary: unsignal */
struct gpu3d_fence_transfer {		/* dst@dst_point takes the payload src@src_point has now */
	int32	dst, src;
	uint64	dst_point, src_point;
	uint32	flags;
	uint32	reserved;
};
struct gpu3d_fence_export { int32 handle; uint32 flags; uint64 share_id; };	/* out: token */
struct gpu3d_fence_import { uint64 share_id; uint32 flags; int32 handle; };	/* out: handle */

/* ---- submit ---- */
struct gpu3d_chunk {			/* payload chunks are driver defined; types 0..0xff are reserved */
	uint32	type;
	uint32	flags;
	uint64	data;			/* user pointer; meaning per type */
	uint64	size;			/* bytes */
};
#define GPU3D_BO_USE_READ	0x1
#define GPU3D_BO_USE_WRITE	0x2
struct gpu3d_bo_ref { int32 handle; uint32 flags; };
#define GPU3D_SYNC_WAIT_FOR_SUBMIT	0x1	/* wait points only: allowed to be unqueued at submit time */
struct gpu3d_sync_point { int32 fence; uint32 flags; uint64 point; };	/* point 0 for binary fences */

#define GPU3D_SUBMIT_NONBLOCK	0x1	/* B_WOULD_BLOCK instead of waiting for queue space */
struct gpu3d_submit {
	int32	context;		/* GPU3D_CONTEXT_DEFAULT or a CONTEXT_CREATE handle */
	uint32	engine;			/* GPU3D_ENGINE_* */
	uint32	ring;			/* amdgpu: ring within the engine; virtgpu: ring_idx */
	uint32	flags;			/* GPU3D_SUBMIT_* */
	uint32	chunk_count;		/* may be 0: a pure dependency job (waits, then signals) */
	uint32	bo_count;
	uint32	wait_count;
	uint32	signal_count;
	uint64	chunks;			/* gpu3d_chunk[chunk_count] */
	uint64	bos;			/* gpu3d_bo_ref[bo_count] */
	uint64	waits;			/* gpu3d_sync_point[wait_count] */
	uint64	signals;		/* gpu3d_sync_point[signal_count] */
	uint64	point;			/* out: the point this job signals on the queue timeline */
	int32	queue_fence;		/* out: handle of that timeline (== CONTEXT_GET_FENCE) */
	uint32	reserved;
};
_Static_assert(sizeof(struct gpu3d_submit) == 80, "gpu3d_submit");

#endif
```

**Errata [implemented: `ce04f46`].** The `gpu3d_bo_create.domains` comment above originally read "preferred first bit set lowest", which would try `SYSTEM` (bit 0) first and contradicted section 6.1 (device first, as Linux's `VRAM | GTT`). The code is device-first (`gpu3d_dev.c:915-922`); the comment above is corrected to match. `include/gpu3d.h:148` still carries the old wording at the time of writing.

Struct sizes (now enforced by `_Static_assert` in `include/gpu3d.h`; the hand-computed values below were all correct, `d54d7ee`): `gpu3d_bo_create` 40, `gpu3d_bo_map` 40, `gpu3d_bo_import_area` 40, `gpu3d_bo_export` 32, `gpu3d_bo_import` 32, `gpu3d_bo_query` 40, `gpu3d_bo_cpu_access` 24, `gpu3d_bo_wait_idle` 24, `gpu3d_fence_create` 16, `gpu3d_fence_signal` 24, `gpu3d_fence_wait` 40, `gpu3d_fence_query` 24, `gpu3d_fence_reset` 16, `gpu3d_fence_transfer` 32, `gpu3d_fence_export/import` 16, `gpu3d_chunk` 24, `gpu3d_bo_ref` 8, `gpu3d_sync_point` 16. No struct has implicit padding; every 8-byte member sits at an 8-byte offset. [U15 resolved for x86_64 (`d54d7ee`); building for the RenkuOS riscv64/arm64 targets is still to do before freezing.]

### 3.3 Semantics that the header cannot express [P]

**Client.** `open()` creates a client object (not a shared sentinel as `rdcn_open` does today, R8). `GPU3D_GET_INFO` works on a fresh file. `CLIENT_INIT` must come first for every other op (`B_NO_INIT`), runs once (`B_NOT_ALLOWED` again), and builds the driver's per-client state: amdgpu allocates the VM page-table root and a PASID (`client_id`); virtgpu creates nothing yet (the host context needs `VIRTGPU_CONTEXT_INIT`, which carries the capset). The `free` hook (last reference) tears everything down in the order of section 6.4 ("Client exit with jobs in flight"). `close()` alone does nothing, because the file may still be referenced by another thread of the team.

**[implemented: `d54d7ee`, `fc0385f`]** (a) The feature bits are real gates: `features_granted = features_requested & FEATURES`, where `FEATURES` is `BO_SHARE | BO_IMPORT_AREA | FENCE_SHARE | CPU_COHERENT | CLIENT_VM | USER_FENCE` (`gpu3d_dev.c:75-76,2342`); `MULTI_CONTEXT` and `HOST_CONTEXT` are never granted. `GET_INFO` advertises `FEATURES`, but a client that does not **request** `FEAT_BO_SHARE` at `CLIENT_INIT` gets `B_UNSUPPORTED` from `BO_EXPORT`/`BO_IMPORT`, likewise `FEAT_FENCE_SHARE` for `FENCE_EXPORT`/`FENCE_IMPORT` and `FEAT_BO_IMPORT_AREA` for `BO_IMPORT_AREA` (`gpu3d_dev.c:681,701,1051,1078,1108`). (b) At most 64 open files at a time (`GPU3D_MAX_CLIENTS`); the 65th `open` is `B_NO_MEMORY`. Per client: 4096 BO handles and 4096 fence handles (`MAX_HANDLES`), 256 handles per `FENCE_*` call (`MAX_POINTS`). (c) `GET_INFO` reports `engine_mask = 1 << GFX`, `max_chunks 8`, `max_bos 256`, `max_sync_points 256`, `max_jobs_in_flight 64`, `domain_size[0]` = the GTT cap (50% of RAM), `domain_size[1]` = the 3D heap, and `va_start`/`va_end` = `0x10000` .. `0xffffffffffbeffff`, the whole canonical range **including** the non-canonical hole, which `VA_OP` refuses (section 6.3). (d) After `CLIENT_INIT` the opcodes `CONTEXT_CREATE`, `CONTEXT_DESTROY`, `CONTEXT_QUERY_STATE`, `CONTEXT_GET_FENCE`, `BO_WAIT_IDLE`, `GPU3D_AMDGPU_INFO` and `GPU3D_AMDGPU_BO_METADATA` are `B_UNSUPPORTED` until steps 8-9 and 11 (`gpu3d_dev.c:2390`) **[from `da5bd82`: `CONTEXT_*` and `BO_WAIT_IDLE` exist, see the step 8 notes below; only `GPU3D_AMDGPU_INFO` and `GPU3D_AMDGPU_BO_METADATA` stay `B_UNSUPPORTED`]**; a new client library cannot yet read context state or the queue fence except through the `SUBMIT` reply.

**Context.** A context is a submission identity: priority, reset/guilty state, and a lazily created timeline per `(engine, ring)`. The default context 0 always exists after `CLIENT_INIT`. `GPU3D_FEAT_MULTI_CONTEXT` is amdgpu only; virtgpu returns `B_UNSUPPORTED` for `CONTEXT_CREATE` (the host context is the client). `SUBMIT` fills `point` and `queue_fence`: that pair is exactly RADV's `(ctx, ip, ring, seq_no)`; `ac_drm_cs_query_fence_status` is a `FENCE_WAIT` on it.

**[implemented: `fc0385f`]** Only the default context exists. It is a flag word on the client (`client.ctx`, `gpu3d_dev.c:133`), not an object: `SUBMIT` with `context != 0` is `B_BAD_VALUE` (row 9), `CONTEXT_CREATE` and the three other context ops are `B_UNSUPPORTED`. `LOST` is sticky and reported only as `B_CANCELED` from the next `SUBMIT`; `GUILTY`/`INNOCENT`/`PAGE_FAULT` are set but never readable (no `CONTEXT_QUERY_STATE` yet) and are never cleared. The queue timeline is one per client (not per `(context, engine, ring)`); its points are `1, 2, 3, ...` in `SUBMIT` order, and its handle is created in the client's fence table on the first `SUBMIT` and returned in `queue_fence` (re-created, with a fresh handle, if the client destroyed it, `gpu3d_dev.c:1700-1711`).

**[implemented: `da5bd82`]** Contexts (3.2-3.3) as built; the `fc0385f` note above is superseded where they differ. (a) Up to 16 contexts per client **including** the default one (id 0), each with its own in-order queue, its own queue timeline (points `1, 2, 3, ...` per context) and its own `GPU3D_CTX_*` state. `CONTEXT_CREATE`, `CONTEXT_DESTROY`, `CONTEXT_QUERY_STATE` and `CONTEXT_GET_FENCE` work; `SUBMIT` takes a context id. (b) The scheduler takes the oldest ready context head of each client, and serves the clients round robin. (c) **Priority is recorded but not scheduled**: `HIGH` and `REALTIME` are refused with `B_NOT_ALLOWED`. (d) `reset_count` stays 0 and `CTX_RESET` is never set until step 9. (e) A VM fault marks **every** context of the client, not only the one that ran the job. (f) The default context cannot be destroyed (`B_BAD_VALUE`). A destroyed context's jobs still run; its slot is reused only after they finish. **`BO_WAIT_IDLE`:** each BO counts its unfinished jobs and sleepers are woken by `job_end`. It waits for jobs that read and jobs that write alike (the `READ`/`WRITE` flags make no difference). A `VM_ALWAYS_VALID` BO waits for all of the client's jobs. When the BO is still busy at the timeout it returns `B_TIMED_OUT` with `busy = 1`.

**[implemented: `5760c99`]** Context state after step 9 (supersedes (d) of the `da5bd82` note). `RESET` and `reset_count` are now set: once per affected context per hang (the hung context `LOST|GUILTY`, every other context with an emitted job `LOST|INNOCENT`; `hang_check`, `gpu3d_dev.c:1688-1735`, counted at each context's first emitted job). `AMDGPU_INFO_GPUVM_FAULT` (`0x23`) is the only `GPU3D_AMDGPU_INFO` query answered; it returns `{ addr, status, vmhub = 0 }` from the client's latched fault (`gpu3d_dev.c:2677-2695`), zeros before one. The fault is latched only when the fault status is non-zero (`gpu3d_dev.c:1363-1369`, as `amdgpu_vm_update_fault_cache`: a repeated IV of an already cleared status keeps the earlier fault). Every other `AMDGPU_INFO` id stays `B_UNSUPPORTED` until step 11.

**Buffer objects.** (a) `BO_CREATE` returns a handle; the CPU mapping exists only with `GPU3D_BO_CPU_MAP` or a later `BO_MAP` (host-visible virtio memory is scarce, so mapping is not implicit; powervr always maps at create). One CPU mapping per BO per team; `BO_MAP` on an already mapped BO returns the same area and address; `BO_UNMAP` deletes the caller team's mapping. (b) `BO_CLOSE` drops the handle; the BO dies when the last handle, the last export reference, the last GPU mapping and the last in-flight use are gone (section 6.2: deferred release). (c) `BO_IMPORT_AREA` is the powervr operation with the same checks (H3) and gives a BO in the `SYSTEM` domain that stays alive after the team deletes its area (the driver holds a clone). (d) `BO_EXPORT`/`BO_IMPORT` share one BO object between clients by a 64-bit random token `share_id`, **not** by area id and not by an fd (Haiku has no dma-buf and no fd passing for kernel objects); the token is passed over any IPC. Tokens are device-global, die with the BO, and `BO_IMPORT` of an unknown token returns `B_NAME_NOT_FOUND`. A token is a capability: whoever knows it can import. Optional hardening: `gpu3d_bo_export.flags` could carry a target team id; not in v1. (e) The CPU area of a `SHAREABLE` BO is created with `B_CLONEABLE_AREA` so app_server or a BBitmap can `clone_area()` it (the area-backed presentation of 3D-PRIOR-ART 7.4 step 2); every other BO's area is not cloneable. (f) `BO_CPU_ACCESS` and `BO_WAIT_IDLE` as in powervr (`SET_BUFFER_CPU_ACCESS`) and `ac_drm_bo_wait_for_idle`. Freshly handed-out memory is zero (security, section 7).

**[implemented: `ce04f46`]** (a) **Device BOs are always physically contiguous**, one first-fit run of heap pages (`gpu3d_heap.h:6`, shortcut): a fragmented heap refuses a BO the free total would hold (`B_NO_MEMORY`), and a failed `DEVICE` placement falls through to `SYSTEM` when `domains` allows it. (b) **`BO_MAP` is whole-BO only**: `offset != 0`, or `size` not `0` and not the BO size, is `B_UNSUPPORTED` after the range checks (`gpu3d_dev.c:975-981`), because `vm_clone_area` maps a whole source area. Mapping addresses are `B_ANY_ADDRESS`, or exactly `address` with `GPU3D_MAP_FIXED` (a taken address is `B_BAD_VALUE`). (c) **One CPU mapping per handle**, not per BO per team: a second `BO_MAP` of a mapped handle returns the same area and address whatever its flags (`READ_ONLY` is ignored then); from another team (a forked child sharing the file) it is `B_BUSY`; `BO_UNMAP` from another team, or of an unmapped handle, is `B_BAD_VALUE` (`gpu3d_dev.c:870-899,995`). Two handles on one BO (export and import in one team) map separately. (d) **Device CPU mappings are always write-combined** (the kernel area is created `B_WRITE_COMBINING_MEMORY` and every clone inherits it): `GPU3D_BO_CPU_WC` is accepted and has no effect, on `SYSTEM` BOs mappings are cached; `BO_CPU_ACCESS` only keeps the `BEGIN`/`END` nesting (`FEAT_CPU_COHERENT`, no cache operation). (e) **`BO_IMPORT_AREA` with `GPU3D_BO_SHAREABLE` is `B_UNSUPPORTED`** (an imported area is not re-exported); `domains` must be exactly `SYSTEM`; `NO_CPU_ACCESS` and `CPU_MAP` are dropped from the stored flags (`gpu3d_dev.c:1111-1130`). (f) **Tokens do not keep objects alive.** A BO or fence dies when its last handle, kernel job or GPU mapping goes; its token is deleted at that moment (`gpu3d_dev.c:735-738`, `gpu3d_fence.h:57`), so the exporter must keep its handle until the importer has imported (`BO_IMPORT` afterwards is `B_NAME_NOT_FOUND`). The spec's "last export reference" does not exist. `BO_EXPORT` of a BO without `SHAREABLE` is `B_NOT_ALLOWED`; a second export returns the same token; `area` in the reply is the caller's own mapping or `-1`. (g) **`BO_CLOSE` does not touch GPU mappings** (section 6.2): the BO stays alive while a `VA_OP` mapping holds it, but the client's byte caps are counted over handles only, so a closed-but-mapped BO no longer counts against them (section 7.3). (h) `BO_CREATE` rejects `NO_CPU_ACCESS | CPU_MAP`, an alignment that is not a power of two between the page size and 4 GiB, and `size` 0; `size` is rounded up to pages in the reply.

**Fences.** One kernel object type, two uses:

* *Timeline*: 64-bit value, strictly monotone signals. The **signaled value** is the highest point P such that every point at or below P that has been queued for signalling has completed (so out-of-order completion of points from two queues never exposes a point early; this is the chain semantics of `drm_syncobj` timelines [U7: `drm_syncobj.c` not read]). `last_queued` is the highest point queued. `FENCE_WAIT` on a point blocks until `signaled >= point`; a point above `last_queued` is `B_BAD_VALUE` unless `GPU3D_WAIT_FOR_SUBMIT`.
* *Binary* (point always 0): a payload slot. A queued signal **replaces** the payload and makes it pending; a wait captures the payload present *when the wait is submitted* (the `drm_syncobj` rule); with no payload and not signaled, a wait is `B_BAD_VALUE` (or blocks with `WAIT_FOR_SUBMIT`). `FENCE_RESET` empties it. Needed because `vk_drm_syncobj` implements binary semaphores and RADV's queue syncobjs on binary objects (`DRM_SYNCOBJ_CREATE_SIGNALED`, M5).
* Signals come from three places only: a SUBMIT's `signals` and its queue timeline (when the job completes, from the interrupt bottom half), `FENCE_SIGNAL` (CPU), and `FENCE_TRANSFER`. Waiting for the same object from two threads is allowed. Backed by a Haiku semaphore per waiter list; a wait with count > 1 sleeps once and re-evaluates (the object registers a waiter node on each fence). Completion is iterative: a transfer's callback only puts the waiters it satisfies on a list that the outermost completion drains before it returns, so a chain of transfers of any length uses constant kernel stack.
* `FENCE_EXPORT`/`FENCE_IMPORT`: token as for BOs; both handles refer to one object.
* **Syncobj typing [implemented: `8bcc119`, a deviation from DRM].** A DRM syncobj is untyped (binary and timeline points share one object). The Haiku provider's objects are typed on first use: the first point-0 use makes the object binary, the first nonzero point makes it timeline, and mixing afterwards is an error. This is invisible to RADV's normal paths but differs from `drm_syncobj`.
* No sync_file/fd form exists. `util_sync_provider.import_sync_file/export_sync_file/handle_to_fd/fd_to_handle` are left `NULL` or `-ENOSYS` in the Haiku provider; the Vulkan runtime treats a NULL op as "not supported" (section 3.5).

**[implemented: `ce04f46`]** (a) **`FENCE_DESTROY` does not wake waiters.** It only drops the handle; each blocked `FENCE_WAIT` holds its own reference and runs to its own timeout, so a waiter on a destroyed fence that nothing can signal sleeps until `abs_timeout_ns` (or a signal interrupts it) (`gpu3d_dev.c:552`, `603`). (b) `FENCE_EXPORT`/`FENCE_IMPORT` need `FEAT_FENCE_SHARE` requested at `CLIENT_INIT` (section 3.3 Client note); a fence is exported once (a second export returns the same token), and the token dies with the fence (a token holds no reference). (c) `FENCE_SIGNAL` is all or nothing: a fence listed twice, a timeline fence with `points == 0` or a point not above `last_queued` rejects the whole call (`B_BAD_VALUE`) before any signal, and so does a call that would pass the client's sync point limit (`B_NO_MEMORY`, section 7.3 (b)). `FENCE_QUERY` needs a non-null `points` out array; `FENCE_RESET` of any timeline fence in the list rejects the whole call; `FENCE_TRANSFER` needs `flags == 0`. (d) `FENCE_CREATE` rejects `TIMELINE | SIGNALED` and a nonzero `initial_point` on a binary fence. (e) Kernel GPU jobs retire on the CP EOP interrupt; if the interrupt is missing a 1 ms poll retires them (`gpu3d_dev.c:1844-1882`, counters in the `gpu3d` dev command). (f) Measured at `ce04f46` (haiku780): timeouts within 0.06% of the request, 1000 simultaneous waiters.

**Submit.** Processing order, all before any hardware is touched: copy the 80-byte header and the four arrays into one kernel buffer (sizes capped by `gpu3d_info.max_*`), validate (section 7.4), take references on every BO in `bos` and every fence in `waits`/`signals`, allocate the point(s), enqueue the job on `(engine, ring)` of the context, return. The ioctl does **not** wait for execution; it blocks only when the per-client job limit or the ring's queue is full (or returns `B_WOULD_BLOCK` with `NONBLOCK`). A job runs when every wait point is signaled (resolved by the scheduler without a thread blocking, section 6.4); a failed or cancelled job still signals its points, **with the context marked lost**, so waiters wake; they discover the loss with `CONTEXT_QUERY_STATE`.

**[implemented: `fc0385f`]** (a) Engine `GFX`, `ring 0` only: `ring != 0` and any engine other than `GFX`/`COMPUTE`/`DMA` are `B_BAD_VALUE`, `COMPUTE`/`DMA` are `B_UNSUPPORTED`. Limits: 8 chunks, 256 BOs, 256 wait and 256 signal points, one `IB` chunk of 1..16 IBs (a second `IB` chunk is `B_BAD_VALUE`), one `USER_FENCE` chunk, an IB at most `0xfffff` dwords and 32-byte aligned (`gpu3d_submit.h:22-28`). (b) `AMDGPU_IB_FLAG_TC_WB_NOT_INVALIDATE` and `EMIT_MEM_SYNC` are accepted but have **no effect**: the job frame always runs the full `ACQUIRE_MEM` of `gfx_v11_0_emit_mem_sync` before the IBs (`gpu3d_ring.c:124-126`). (c) **The user fence** may be any BO of the client, including a `NO_CPU_ACCESS` one (every BO has a kernel mapping); the CPU writes the 64-bit queue point at retirement, before the signal points complete, and **only for a job that ran** (a cancelled job signals its points but writes no fence, `gpu3d_dev.c:1366-1369`). (d) Every BO in `bos[]` must have at least one VA mapping in the client's VM (`B_BAD_VALUE` otherwise); the job holds one reference on each distinct BO and on the user-fence BO until it finishes, which is what makes a closed handle safe under a running job. (e) **`chunk_count == 0` is a dependency job**: a kernel `WRITE_DATA` to a scratch dword plus the fenced `RELEASE_MEM`, emitted on the ring like any job (so its signals retire in ring order); it uses no VMID (`gpu3d_dev.c:1542`). (f) The queue is in order per client: a job whose wait points are not signalled holds back that client's later jobs; the scheduler thread serves the clients round robin, waking on every `SUBMIT`, wait-point signal and retire, and every 50 ms (500 ms idle) for the timer. At most 64 unfinished jobs per client and 256 queued, not yet emitted, jobs on the ring: past that `SUBMIT` sleeps (10 ms polls, interruptible) or, with `NONBLOCK`, returns `B_WOULD_BLOCK`. (g) `point` and `queue_fence` are written back only on success; a failure writes nothing. (h) Row 1 order of checks in `g3s_resolve`: a hung ring (any client) `B_NOT_ALLOWED`, engine not up `B_UNSUPPORTED`, lost context `B_CANCELED`.

**Error codes [P]** (all `status_t`):

| Code | Meaning |
|---|---|
| `B_OK` | done |
| `B_BAD_VALUE` | bad length, reserved/flag bit, handle, range, alignment, unknown chunk/query id, too many items, point not monotone |
| `B_BAD_ADDRESS` | `user_memcpy` failed |
| `B_NO_INIT` | `CLIENT_INIT` not done, or the 3D engine did not come up |
| `B_NOT_ALLOWED` | `CLIENT_INIT` twice, privileged priority, area not importable, VA range reserved, `NO_CPU_ACCESS` BO mapped, 3D disabled after a failed recovery |
| `B_UNSUPPORTED` | not offered by this driver/feature set (e.g. `CONTEXT_CREATE` on virtgpu, GDS domain, userq, sensors) |
| `B_NO_MEMORY` | allocation or per-client/global cap hit |
| `B_BUSY` | BO still mapped in a VM for an op that needs it free, BO has a pending export being torn down |
| `B_WOULD_BLOCK` | `NONBLOCK` submit with a full queue |
| `B_TIMED_OUT` | `abs_timeout_ns` reached |
| `B_INTERRUPTED` | a signal arrived in a wait; retry |
| `B_CANCELED` | the context is lost (job hung or faulted or was cancelled by a reset of the engine); details by `CONTEXT_QUERY_STATE` (maps to RADV's `-ECANCELED/-ENODATA/-ETIME`) |
| `B_NAME_NOT_FOUND` | unknown `share_id` |
| `B_DEV_INVALID_IOCTL` | unknown opcode. Reaches userland as `ENOTTY`, not `EINVAL`: Haiku's `fd.cpp` converts `B_DEV_INVALID_IOCTL` to `ENOTTY` (`d54d7ee`) |

**[implemented: `ce04f46`, `9a8911e`, `fc0385f`]** Uses of the codes beyond the table: `B_NOT_ALLOWED` from `SUBMIT` of **every** client while the ring is quarantined after a job timeout (section 6.4), and from `VA_OP` on a reserved VA; `B_CANCELED` from `SUBMIT` of a client whose context is lost (a timeout, an `INNOCENT` bystander, or a VM fault); `B_BUSY` from `BO_MAP` of a handle already mapped by another team; `B_UNSUPPORTED` for the opcodes listed under Client (d) and for `BO_MAP` sub-ranges; `B_NO_MEMORY` for the 65th open file; `B_BAD_VALUE`, with no separate "exists" or "not found" code, from `VA_OP` for an overlapping `MAP`, an `UNMAP` that matches no mapping, and an unknown flag bit.

The Mesa backend maps these onto the errno values the Linux code tests (`-ENOMEM`, `-ECANCELED`, `-ETIME`, `-EINVAL`). An unknown ioctl is seen by userland as `-ENOTTY` (from `B_DEV_INVALID_IOCTL`), so the client library must map `ENOTTY` to "not supported" (as Linux `-ENOTTY`/`-ENOSYS`), not to `-EINVAL`.

### 3.4 What the common header deliberately does not contain

* No GPU address-space control (amdgpu `VA_OP`) and no queries: those differ per driver (3D-PRIOR-ART 7.5 "genuinely driver-specific").
* No resource ids, capsets or blob flags (virtgpu).
* No doorbells, user queues, preemption, GDS/GWS/OA, TMZ/secure, power/stable-pstate, video. All `B_UNSUPPORTED` in v1.
* No scanout or presentation. Presentation steps 1 and 2 of 3D-PRIOR-ART 7.4 need only `BO_MAP`/`SHAREABLE`; step 3 (flip) is a 2D-driver matter.

### 3.5 Shared userland: one `util_sync_provider` and a small client library [P; F for the Mesa side, M3]

* **The Haiku sync provider** (about 300 lines, MIT, `gpu3d_client` library) implements the 14 ops of `struct util_sync_provider` over the fence ioctls: `create` (`FENCE_CREATE`; flag `DRM_SYNCOBJ_CREATE_SIGNALED` -> `GPU3D_FENCE_SIGNALED`; the provider keeps a table `uint32 syncobj_handle` = the kernel handle), `destroy`, `wait` (binary, `FENCE_WAIT`, nanosecond timeout -> `abs_timeout_ns`, `DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL/FOR_SUBMIT` -> `GPU3D_WAIT_*`, `-ETIME` -> `B_TIMED_OUT`), `timeline_wait`, `timeline_signal`, `signal`, `reset`, `query`, `transfer`, `finalize`, `clone`. `handle_to_fd`, `fd_to_handle`, `import_sync_file` and `export_sync_file` are left NULL/`-ENOSYS` (no fds, D5). The Vulkan runtime tolerates this: `vk_drm_syncobj_get_type_from_provider` only requires `create`, `wait` and, for timelines, `timeline_wait` (`vk_drm_syncobj.c:659-706`); the DRM-FD-only features degrade to "not exported".
* **The same provider** is what `ac_drm_device_get_sync_provider` returns (RADV, `ac_gpu_info.c:1547,1672`), what `vn_renderer_virtgpu`'s `gpu->sync` becomes (so `vn_renderer_sim_syncobj` is not used), and what `vk_device.sync` points to (`vk_device.h:243-244`, set by `vk_device_set_drm_fd` today; Haiku sets it directly).
* **The client library** also holds: the BO CPU-mapping cache (`handle -> address/area`), the VA manager for amdgpu (`ac_drm_va_range_*`), the `(context, engine, ring) -> queue fence` cache for `cs_query_fence_status`, and errno translation (section 3.3). It is the only userland code shared by the two Mesa backends and the only place that includes `gpu3d.h` apart from the drivers.

## 4. amdgpu extension (`gpu3d_amdgpu.h`)

### 4.1 Opcodes and structures [P]

```c
/* gpu3d_amdgpu.h -- extension of gpu3d.h for the radeon_dcn kernel driver. MIT. */
#include "gpu3d.h"

#define GPU3D_AMDGPU_API_VERSION	1	/* gpu3d_info.driver_version */

enum {
	GPU3D_AMDGPU_INFO = GPU3D_OP_AMDGPU,	/* AMDGPU_INFO_* queries (the ids of amdgpu_drm.h) */
	GPU3D_AMDGPU_VA_OP,			/* map / unmap / replace / clear in the client's VM */
	GPU3D_AMDGPU_BO_METADATA,		/* tiling flags + umd metadata, set and get */
};

/* BO flags (gpu3d_bo_create.flags, driver half). Common bits: NO_CPU_ACCESS = AMDGPU NO_CPU_ACCESS,
 * CPU_WC = AMDGPU CPU_GTT_USWC. Domain mapping: AMDGPU_GEM_DOMAIN_VRAM -> GPU3D_DOMAIN_DEVICE,
 * GTT and CPU -> GPU3D_DOMAIN_SYSTEM; GDS, GWS, OA, DOORBELL -> B_UNSUPPORTED. */
#define GPU3D_AMDGPU_BO_VM_ALWAYS_VALID	(1u << 16)	/* accepted; every mapping is always valid here */
#define GPU3D_AMDGPU_BO_EXPLICIT_SYNC	(1u << 17)	/* accepted; sync is always explicit */
#define GPU3D_AMDGPU_BO_COHERENT	(1u << 18)	/* MTYPE UC for its PTEs (Linux: COHERENT|UNCACHED) */
#define GPU3D_AMDGPU_BO_DISCARDABLE	(1u << 19)	/* hint, ignored */
/* not accepted in v1 (B_BAD_VALUE): ENCRYPTED, PREEMPTIBLE, CP_MQD, GFX12_DCC, VRAM_WIPE_ON_RELEASE
 * (always true), VRAM_CONTIGUOUS (accepted as a request, not guaranteed) */

struct gpu3d_amdgpu_info {		/* the output is the AMDGPU_INFO_<query> structure of amdgpu_drm.h */
	uint64	return_pointer;		/* user buffer */
	uint32	return_size;
	uint32	query;			/* AMDGPU_INFO_* */
	uint32	param[4];		/* HW_IP_*: type, instance;  FW_VERSION: fw_type, instance, index;
				 * READ_MMR_REG: dword_offset, count, instance, flags;  SENSOR: sensor_type */
	uint32	reserved[4];
};						/* 48 bytes */

#define GPU3D_AMDGPU_VA_MAP	1	/* = AMDGPU_VA_OP_MAP .. REPLACE 4 */
#define GPU3D_AMDGPU_VA_UNMAP	2
#define GPU3D_AMDGPU_VA_CLEAR	3
#define GPU3D_AMDGPU_VA_REPLACE	4
struct gpu3d_amdgpu_va_op {
	uint32	op;
	int32	bo;			/* 0 for CLEAR and PRT mappings */
	uint64	va;			/* canonical (sign-extended) 48-bit address, page aligned */
	uint64	bo_offset;		/* page aligned */
	uint64	size;			/* page aligned */
	uint32	flags;			/* AMDGPU_VM_PAGE_READABLE|WRITEABLE|EXECUTABLE|PRT|MTYPE_*|NOALLOC */
	uint32	reserved;
	uint64	reserved2[2];
};						/* 56 bytes. Synchronous: complete on return. */

struct gpu3d_amdgpu_bo_metadata {
	int32	bo;
	uint32	op;			/* 1 set, 2 get */
	uint64	flags;
	uint64	tiling_info;
	uint32	size_bytes;		/* of data[], <= 256 */
	uint32	reserved;
	uint8	data[256];
};						/* 288 bytes */

/* payload chunk types of GPU3D_SUBMIT with engine GFX/COMPUTE/DMA */
#define GPU3D_AMDGPU_CHUNK_IB		0x100	/* data -> gpu3d_amdgpu_ib[], size = n * 16 */
#define GPU3D_AMDGPU_CHUNK_USER_FENCE	0x101	/* data -> one gpu3d_amdgpu_user_fence, size 16 */
struct gpu3d_amdgpu_ib {
	uint64	va;			/* in the client's VM; ib_start_alignment from HW_IP_INFO */
	uint32	size_bytes;		/* multiple of 4, <= the limit in section 7.4 */
	uint32	flags;			/* AMDGPU_IB_FLAG_TC_WB_NOT_INVALIDATE | EMIT_MEM_SYNC only */
};
struct gpu3d_amdgpu_user_fence {
	int32	bo;			/* must be CPU-mappable by the kernel, writable */
	uint32	reserved;
	uint64	offset;			/* bytes, 8-byte aligned, inside the BO */
};
```

**Meaning [P].**

* *Engine/ring.* `engine = GPU3D_ENGINE_GFX`, `ring = 0` in v1 (gfx ring 1 exists in hardware, R3; compute is the third engine since step 13 and works without MES, behind `gpu3d_user_compute`, see section 8). `GPU3D_ENGINE_DMA`, `ring 0` follows with SDMA (step 10). `HW_IP_INFO.available_rings` advertises exactly what exists, so RADV discovers a missing compute queue by itself (`num_queues`, `ac_gpu_info.c:1578-1590`).
* *IB chunk.* The kernel emits `INDIRECT_BUFFER` per IB (gfx: `PACKET3(INDIRECT_BUFFER, 2)`, control `size_dw | VMID << 24`, spec 12) in the job frame (section 6.4). All IBs of one SUBMIT go to one ring in order, one job.
* *User fence chunk.* RADV's `ctx->fence_bo` (4 qwords per `(ip, ring)`, M5). When the job completes the kernel **writes the 64-bit queue-timeline point into `bo+offset` from the CPU** in the completion bottom half, before signaling the job's points (D6; Linux has the GPU write it with an extra `emit_fence`). Rejected if the BO has no kernel-usable CPU mapping.
* *VA_OP.* The client chooses addresses (its userland VA allocator, section 4.2 row `va_range_alloc`); the kernel validates, updates the page tables with the CPU, bumps the VM's TLB sequence; the next job of that VM starts with a TLB flush (section 6.3). `REPLACE` is unmap+map under one lock. `CLEAR` = unmap the range. PRT mappings (`AMDGPU_VM_PAGE_PRT`) are accepted with `bo = 0` and map invalid+snooped+system PTEs as `gmc_v11_0_get_vm_pte` does (`gmc_v11_0.c:490-497`).
* *BO_METADATA.* Stored on the BO (tiling and opaque umd data for shared images); `get` fills `data[]`. Needed by `ac_drm_bo_set_metadata/query_info` (RADV, `radv_amdgpu_bo.c:1157,1168`).

**[implemented: `9a8911e`, `fc0385f`]** Of the three amdgpu opcodes only `VA_OP` exists; `AMDGPU_INFO` and `BO_METADATA` were `B_UNSUPPORTED` at these commits (`AMDGPU_INFO` is answered since `af2ab75`, see the note after the 4.3 table; `BO_METADATA` is still `B_UNSUPPORTED`). The flag constants of `amdgpu_drm.h` that `VA_OP` and the IB chunk take are now in `include/gpu3d_amdgpu.h` (`GPU3D_AMDGPU_VM_*`, `GPU3D_AMDGPU_IB_FLAG_*`). `VA_OP` as built (`gpu3d_dev.c:1252-1291`, `gpu3d_vm.c`):

* **Flags.** Only `READABLE | WRITEABLE | EXECUTABLE | PRT | MTYPE_* | NOALLOC` exist; any other bit, including Linux's `AMDGPU_VM_DELAY_UPDATE` (bit 0), is `B_BAD_VALUE` (**`DELAY_UPDATE` is refused**: every `VA_OP` is synchronous). `MTYPE` above `RW`, a `PRT` flag combined with any other flag, `CLEAR` with any flag, `PRT`/`CLEAR` with `bo != 0`, and `MAP`/`REPLACE` with `bo == 0` and no `PRT` are `B_BAD_VALUE`. A BO created with `GPU3D_AMDGPU_BO_COHERENT` gets MTYPE `UC` whatever `VA_OP` asked.
* **`UNMAP` ignores `size`.** It removes the whole mapping of that BO that starts exactly at `va`; no such mapping is `B_BAD_VALUE` (there is no separate "not found" code). Because it takes a BO handle, a mapping whose handle was closed can only be removed with `CLEAR` (or `REPLACE`), not `UNMAP`.
* **`MAP`** over any part of an existing mapping is `B_BAD_VALUE`; **`REPLACE`** clears the range first (a mapping cut in the middle becomes two pieces, each holding its own BO reference); **`CLEAR`** cuts partly covered mappings the same way and fails with `B_NO_MEMORY`, changing nothing, only if a split finds no free mapping slot. `bo_offset + size` beyond the BO is `B_BAD_VALUE`. Every table of the range is allocated before any entry changes, so a `B_NO_MEMORY` leaves the map as it was (new empty tables stay).
* **Limits.** 4096 mapping pieces per client (an unsorted array, linear lookups: `gpu3d_vm.h:77`), 512 page-table pages per team over all its opens, 2048 in the pool (section 6.3).
* **Concurrency.** `VA_OP` takes the client's `bo_lock`, not the scheduler's: it does **not** wait for the client's emitted jobs. The tables change at once, the GPU's TLB is flushed by the client's next job, and the BO references the removed mapping held are dropped only after every job the client had unfinished at that moment (`gpu3d_dev.c:1220-1243`, "deferred puts"); a job already running may see the old or the new entries.
* **`SUBMIT`'s IB chunk and the reserved top.** The first page of the reserved top (`GPU3D_RESTORE_VA`) is mapped read/exec by the kernel into every client's VM at its first `SUBMIT` (section 6.3 "Per-VMID shader state"); `VA_OP` on it is `B_NOT_ALLOWED` like the rest of the reserved ranges.

### 4.2 The 59 `ac_drm_*` functions and what serves each [F for "called by", P for "served by"]

"RADV" = called from `src/amd/vulkan` (39). "gpu_info" = reached from RADV only through `ac_gpu_info.c` (9). "video" = `ac_video.c` only. "none" = referenced by neither (10; radeonsi, virtio-only or unused).

| `ac_drm_*` | Called by | Haiku backend serves it with |
|---|---|---|
| `device_initialize(fd, is_virtio, &maj, &min, &dev)` | RADV | `open("/dev/gpu/radeon_dcn_...")`, `GET_INFO`, `CLIENT_INIT`; major/minor = the DRM version 3.59 the backend reports, **mapped from `GET_INFO.driver_version` (`GPU3D_AMDGPU_API_VERSION`, 1), not from `GPU3D_API_VERSION`** (corrected at step 11, see the note after the 4.3 table); builds the Haiku `util_sync_provider` |
| `device_get_sync_provider` | RADV, gpu_info | the Haiku provider (section 3.5) |
| `device_get_cookie` | RADV | the backend device pointer (RADV uses it to key an allocation tracker) |
| `device_deinitialize` | RADV | `provider->finalize`, `close(fd)` |
| `device_get_fd` | RADV | the node fd (kept; patched uses in 3.5) |
| `bo_alloc(req{alloc_size, phys_alignment, preferred_heap, flags})` | RADV | `BO_CREATE` (heap -> domains, flags -> common + driver bits); no `MAP` flag |
| `bo_free` | RADV | `BO_CLOSE` |
| `bo_export(type)` | RADV | `kms` type: the handle itself (no ioctl). `dma_buf_fd`/`flink`: `-ENOSYS` in v1; external memory later via `BO_EXPORT` + a Haiku Vulkan external-handle type (D5) |
| `bo_import(type, handle)` | RADV | `BO_IMPORT` (token carried in the `uint32 shared_handle`/an extended helper); v1 `-ENOSYS` |
| `create_bo_from_user_mem` | RADV | `BO_IMPORT_AREA` only if the pointer is inside a `B_FULL_LOCK` area of the team (`find_area`+`get_area_info`); otherwise `-ENOSYS` (`VK_EXT_external_memory_host` off in v1) [U11] |
| `bo_cpu_map` / `bo_cpu_unmap` | RADV (virtio path today) | `BO_MAP` / `BO_UNMAP`; also **the replacement for the raw `DRM_AMDGPU_GEM_MMAP` at `radv_amdgpu_bo.c:743`** |
| `bo_set_metadata` / `bo_query_info` | RADV | `GPU3D_AMDGPU_BO_METADATA` + `BO_QUERY` (`preferred_heap`, `alloc_flags` reconstructed from domain/flags) |
| `bo_wait_for_idle(bo, timeout)` | RADV | `BO_WAIT_IDLE` |
| `bo_va_op_raw(bo, off, size, va, flags, op)` | RADV | `GPU3D_AMDGPU_VA_OP` |
| `bo_va_op_raw2(..., vm_timeline_syncobj, point, in_syncobjs, n)` | RADV | `VA_OP` (synchronous), then `FENCE_SIGNAL(vm_timeline_syncobj, point)` in userland; `in_syncobjs` must be 0 (RADV passes 0, `radv_amdgpu_bo.c:64-65`) |
| `bo_va_op` | none | wrapper over `_raw` with RWX flags (userland) |
| `va_range_alloc / va_range_free` | RADV | **userland VA manager** in the Haiku backend (a port of libdrm's `amdgpu_vamgr` logic: first-fit with alignment/required base over `[va_start, va_end]` of `GET_INFO`; high range only; `address32_hi` handling) |
| `va_range_query` | none | same manager |
| `cs_ctx_create2(priority)` / `cs_ctx_free` | RADV | `CONTEXT_CREATE` / `CONTEXT_DESTROY` (`AMDGPU_CTX_PRIORITY_` -1023/-512 -> `LOW`, 0 -> `NORMAL`, 512 -> `HIGH`, 1023 -> `REALTIME`; `HIGH`/`REALTIME` give `B_NOT_ALLOWED`, translated to `-EACCES`, which RADV maps to `VK_ERROR_NOT_PERMITTED` and probes at `radv_amdgpu_winsys.c:306-320`) |
| `cs_ctx_stable_pstate` | RADV | `B_UNSUPPORTED` (profiling only) |
| `cs_query_reset_state2` | none | `CONTEXT_QUERY_STATE` (`AMDGPU_CTX_QUERY2_FLAGS_RESET` <- `LOST` or `RESET`, `_GUILTY` <- `GUILTY`, `_VRAMLOST` <- `VRAM_LOST`, never set in v1) |
| `cs_query_fence_status(ctx, ip, inst, ring, seq, timeout, flags)` | RADV | `FENCE_WAIT` on the `(ctx, ip, ring)` queue timeline for point `seq` (timeline handle from a userland map filled by `CONTEXT_GET_FENCE` on first use); `seq == 0` -> expired |
| `cs_submit_raw2(ctx, bo_list=0, chunks)` | RADV | translate: `IB` chunks -> one `GPU3D_AMDGPU_CHUNK_IB`; `FENCE` chunk -> `USER_FENCE`; `BO_HANDLES` -> `bos[]`; `SYNCOBJ_TIMELINE_WAIT/SIGNAL` (and `SYNCOBJ_IN/OUT`) -> `waits[]`/`signals[]`; `*seq_no` = reply `point`; errors per section 3.3 |
| `cs_chunk_fence_info_to_data` | RADV | pure userland (fills `bo`, `offset*8`) |
| `cs_create_syncobj2(flags)` / `cs_destroy_syncobj` | RADV | `FENCE_CREATE` (binary, `SIGNALED` flag) / `FENCE_DESTROY`, through the provider |
| `cs_syncobj_timeline_wait` | RADV | `FENCE_WAIT` through the provider |
| `cs_syncobj_query2` | RADV | `FENCE_QUERY` |
| `cs_syncobj_transfer` | RADV | `FENCE_TRANSFER` |
| `cs_syncobj_export_sync_file`, `_export_sync_file2`, `_import_sync_file` | RADV (`radv_amdgpu_cs_submit_zero`, `radv_amdgpu_cs.c:1200-1260`) | **no sync_file on Haiku**: the zero-IB submit path is patched to a kernel dependency job (`SUBMIT` with `chunk_count = 0`, waits and signals), section 4.4. The provider returns `-ENOSYS` |
| `cs_syncobj_wait`, `cs_import_syncobj` | none (provider ops) | `FENCE_WAIT` / `FENCE_IMPORT` |
| `query_info(id, size, value)` | RADV, gpu_info | `GPU3D_AMDGPU_INFO`, table in 4.3 |
| `read_mm_registers(dword, count, instance, flags)` | RADV, gpu_info | `AMDGPU_INFO_READ_MMR_REG`, allow-list of 18 registers as built (note after the 4.3 table): requests carry absolute dwords (GC segment 0 base + offset), e.g. `GB_ADDR_CONFIG` = dword `0x263e` (byte `0x98f8`); other registers get `B_NOT_ALLOWED`, which the backend maps to `-EINVAL` |
| `query_hw_ip_count / query_hw_ip_info` | gpu_info | `HW_IP_COUNT`, `HW_IP_INFO` |
| `query_firmware_version(fw_type, inst, index)` | gpu_info | `FW_VERSION` from the firmware headers `gfx_fw.c`/`psp.c` already parse (`ucode_version`, `ucode_feature_version`): ME, PFP, MEC, SDMA; VCN/VCE/UVD -> `-EINVAL` (RADV only asks if the IP has queues) |
| `query_gpu_info` | gpu_info | userland, composed from `DEV_INFO` and the `GB_ADDR_CONFIG` read (`ac_linux_drm.c:681-760`) |
| `query_heap_info(heap, flags)` | RADV | userland, from `VRAM_GTT` + `VRAM_USAGE`/`VIS_VRAM_USAGE`/`GTT_USAGE` |
| `query_sensor_info` | RADV | `B_UNSUPPORTED` v1 |
| `query_video_caps_info` | video | `B_UNSUPPORTED` |
| `query_gpuvm_fault_info` | none (RADV uses `query_info(GPUVM_FAULT)`, `radv_amdgpu_winsys.c:88-91`) | `AMDGPU_INFO_GPUVM_FAULT` from the latched fault (R6), step 9 |
| `query_sw_info(address32_hi / prt_wa_bit)` | gpu_info | userland constants derived from `DEV_INFO.high_va_*` (libdrm's behaviour [U9]) |
| `query_pci_bus_info` | gpu_info | `GET_INFO.pci_location` instead of `drmGetDevice2` |
| `query_has_vm_always_valid` | gpu_info | `true` |
| `get_marketing_name` | gpu_info | static table by PCI ids (`1002:1900` -> "AMD Radeon 780M Graphics"; libdrm reads `amdgpu.ids`) |
| `vm_reserve_vmid / vm_unreserve_vmid` | RADV | `-ENOSYS` v1 (SQTT/SPM only) |
| `query_uq_fw_area_info`, `create_userqueue`, `free_userqueue`, `userq_signal`, `userq_wait` | gpu_info (gated) / none | `B_UNSUPPORTED`; `info.has_userq` stays false |

### 4.3 `AMDGPU_INFO_*` ids the kernel must answer [P; ids F from `amdgpu_drm.h`]

| Query (id) | Needed for | v1 |
|---|---|---|
| `DEV_INFO` (0x16) -> `drm_amdgpu_info_device` | RADV start-up | yes. Family `AMDGPU_FAMILY_GC_11_0_1` = 148, `ids_flags` FUSION, SE 1 / SA 2 / CU 12 from the GC config, `virtual_address_offset` 64 KiB, `high_va_offset`/`high_va_max` per section 6.3 reserved ranges, `virtual_address_alignment` 4 KiB, `pte_fragment_size`, `gart_page_size` 4 KiB, `wave_front_size` 32, `shadow_size`/`csa_size` 0 (no shadow chunk), `userq_ip_mask` 0, cache sizes `tcp/sqc/gl1c/gl2c`, `mall_size` from GC config. The derivation of each field is amdgpu_kms.c's job and is not read here [U8]. |
| `MEMORY` (0x19), `VRAM_GTT` (0x14), `VRAM_USAGE` (0x10), `VIS_VRAM_USAGE` (0x17), `GTT_USAGE` (0x11) | heap sizes, budgets | yes. `cpu_accessible_vram` = vram (the whole carve-out is CPU-reachable, R9) |
| `HW_IP_INFO` (0x02), `HW_IP_COUNT` (0x03) | queues | yes (gfx: `available_rings = 0x1`, IB alignment 32 B/size alignment 32 B as Linux gfx11 reports [U8]; compute/dma `0` until their steps; **[implemented: step 13 C4]** compute `available_rings = 1` and COMPUTE in `engine_mask` only while `gpu3d_user_compute` is true, else `0`, `SUBMIT` and `CONTEXT_GET_FENCE` on COMPUTE are `B_UNSUPPORTED`; ring must be 0) |
| `FW_VERSION` (0x0e): `GFX_ME` 4, `GFX_PFP` 5, `GFX_MEC` 8, `SDMA` 0xb | `radeon_info` | yes |
| `READ_MMR_REG` (0x15) | `GB_ADDR_CONFIG` | yes, 1 register |
| `MAX_IBS` (0x22) | IB count per submit | optional; answer from the ring frame budget (5.4) so RADV does not use its guess |
| `TIMESTAMP` (0x05), `NUM_BYTES_MOVED` (0x0f), `NUM_EVICTIONS` (0x18), `NUM_VRAM_CPU_PAGE_FAULTS` (0x1e), `VRAM_LOST_COUNTER` (0x1f) | statistics | `TIMESTAMP` from `GRBM`/`RLC_GPU_CLOCK_COUNT` or `system_time`; the rest 0 |
| `GPUVM_FAULT` (0x23) | device-lost diagnostics | step 9 |
| `SENSOR` (0x1d), `VIDEO_CAPS` (0x21), `UQ_FW_AREAS` (0x24), `ACCEL_WORKING` (0x00) | optional | `B_UNSUPPORTED`; `ACCEL_WORKING` answers 1 if a KHR_display path is ever wanted (RADV asks on the *primary* node, M4) |

**[implemented: `af2ab75`]** Step 11, kernel half: `GPU3D_AMDGPU_INFO` as built. The portable answerer is `src/kernel/gpu3d_info.c` (`g3i_answer`, `gpu3d_info.c:271-427`), host-tested on haiku780's IP discovery binary (`tests/fixtures/ipdisc-haiku780-bin.txt`, `tests/host_selftest.c`); the ioctl is `amdgpu_info` (`gpu3d_dev.c:2812-2842`), which rejects non-zero `reserved[]` and a zero `return_size`/`return_pointer` and copies out at most `return_size` bytes.

* **The table as built.** Answered: `DEV_INFO`, `HW_IP_INFO`, `HW_IP_COUNT`, `FW_VERSION`, `READ_MMR_REG`, `TIMESTAMP`, `VRAM_GTT`, `MEMORY`, `VRAM_USAGE`, `VIS_VRAM_USAGE`, `GTT_USAGE`, `NUM_BYTES_MOVED`, `NUM_EVICTIONS`, `NUM_VRAM_CPU_PAGE_FAULTS` (these three 0), `VRAM_LOST_COUNTER` (0), `MAX_IBS` and `GPUVM_FAULT` (step 9). `TIMESTAMP` is SMUIO's golden TSC (two reads of the upper dword around the lower, `gpu3d_info.c:392-403`), not `GRBM`/`RLC_GPU_CLOCK_COUNT` or `system_time` as the table above guessed. `HW_IP_INFO` GFX and COMPUTE report GC 11.0.1 (`ip_discovery_version` from the binary), GFX `available_rings` 1, COMPUTE 0, IB alignment 32 (`G3S_IB_ALIGN`); DMA reports SDMA 6, `ib_start_alignment` 256 (`G3S_DMA_IB_ALIGN`), `ib_size_alignment` 4, and **`available_rings` 0 unless `gpu3d_user_dma` is on and DMA is alive** (`gpu3d_dev.c:2833`; `MAX_IBS` for DMA likewise). `HW_IP_COUNT` is 1 for GFX, COMPUTE and DMA. `FW_VERSION` returns ME, PFP, RLC, MEC (index 1, MEC2: 0/0), SDMA (one instance), IMU and DMCUB from the firmware headers (`gfx_fw.c`, `psp.c`, `gfx.c` capture them). Everything else (`ACCEL_WORKING`, `SENSOR`, `VIDEO_CAPS`, `UQ_FW_AREAS`, the rest) is `B_UNSUPPORTED` (`gpu3d_info.c:426`). This supersedes the table's "`HW_IP_INFO` ... dma `0` until their steps".
* **Sources of truth.** (1) The IP discovery binary, read at S6 (`gfx.c:359-430`) from VRAM at `(RCC_CONFIG_MEMSIZE << 20) - 64 KiB` through `MM_INDEX`/`MM_INDEX_HI`/`MM_DATA` under the new gate `GATE_VRAM_IDX` (`host.h:59`; the CPU alias of that range reads all-ones behind the PSP firewall), checked by `g3i_disc_parse` (`gpu3d_info.c:63-146`: signature, versions, checksums, one die, GC 11.0.1, SDMA0, SMUIO instance, GC table v1.2+). (2) The GC config registers `gfx_v11_0_constants_init` reads, per SE/SA through `GRBM_GFX_INDEX` (`gfx.c`, S6, select left at broadcast). (3) The VBIOS tables, `g3i_vbios` (`gpu3d_info.c:148-165`): boot sclk/mclk from firmwareinfo v3, reference clock from smu_info or gfx_info. (4) The loaded firmware headers.
* **`READ_MMR_REG` allow-list: 18 registers** (`kMmr`, `gpu3d_info.c:242-249`, held as segment-relative offsets; `mmr_allowed`, `:252-258`, compares the request's dword with `gc_base0 + offset`, so requests use absolute dwords as on Linux, e.g. `GB_ADDR_CONFIG` = `0x1260 + 0x13de` = `0x263e`, byte `0x98f8`), exactly `soc21_allowed_read_registers` (`soc21.c:288-308`) without SDMA1: `GB_ADDR_CONFIG` (offset `0x13de`), `GRBM_STATUS`, `GRBM_STATUS2`, `GRBM_STATUS_SE0-3`, `SDMA0_STATUS_REG`, `CP_STAT`, `CP_STALLED_STAT1-3`, `CP_CPF_BUSY_STAT`/`_STALLED_STAT1`/`_STATUS`, `CP_CPC_BUSY_STAT`/`_STALLED_STAT1`/`_STATUS`. None is GRBM-indexed. The register is checked per dword of the request (`count` at most 128).
* **D2 done.** `upstream/linux/include/uapi/drm/amdgpu_drm.h` is vendored unmodified (1744 lines, `upstream/MANIFEST.txt`); it includes `"drm.h"`, for which `include/drm.h` is a minimal type stand-in (the few `drm_*` types and ioctl macros it needs; the header's own comment names D2).
* **Against Mesa's recorded Phoenix answer** (`amdgpu_devices.c:2317-2445`). Matches on haiku780: family (`AMDGPU_FAMILY_GC_11_0_1`), SE/SA/CU (1/2/12), RB, the cache sizes, `GB_ADDR_CONFIG` 0x242, the counter frequency and `HW_IP` GFX. Differences, each deliberate: **SKU ids** (`device_id`, `chip_rev`, `external_rev`, `pci_rev`) are this machine's, not the recorded part's (`chip_rev` 0xc and `external_rev` 0xd here are what Linux computes at the pinned commit; the recording is a 0x15bf rev 0x04 chip, a different part); **`high_va_max`** is the top of this driver's client VM (`GPU3D_VM_TOP`, 2^36 pages, spec 6.3), not Linux's 48-bit default (at the pinned Linux commit Linux gives `0xffffffffffbf0000` on this box, which is what we report; Mesa's recorded `0xffffffffffbfe000` comes from an older kernel with a smaller `AMDGPU_VA_RESERVED_TOP`); **`ids_flags`** has `FUSION` (and `CONFORMANT_TRUNC_COORD` from `TA_CNTL2`) but not `GANG_SUBMIT` or `TMZ` (no such feature here); **`pte_fragment_size`** is 4096 because the page tables carry no fragment field; **clocks** [implemented: `bbfccec`] come from the PMFW DPM table (SMU 13.0.4, the table DC's clock manager reads, fetched again after `dc_create` with the same three allowlisted messages), as Linux's `dpm_enabled` branch: GFX 800-2799 MHz, memory 1000-2800 MHz on haiku780; the VBIOS boot clocks (the `!dpm_enabled` branch, `amdgpu_kms.c:973-979`) remain the fallback, and the SMU check that DPM features are enabled is skipped (a limit: a table read with DPM actually off would be reported as DPM values); **`vram_type` and `vram_bit_width`** [implemented: `bbfccec`] are read from the VBIOS `integratedsysteminfo` as `amdgpu_atomfirmware_get_integrated_system_info` does (DDR5, 128-bit here; the recording says LPDDR5); **`pcie_gen`, `pcie_num_lanes`** are not read (0) and `mall_size` is 0; **firmware versions** are the build loaded on this box; **`MEMORY` sizes** are this driver's heap and wired-GTT cap (`VRAM` = the 3D heap, `gpu3d_dev.c:2812-2842`).
* **U8 answered** (see section 10). **DRM version.** The 4.2 `device_initialize` row said major/minor = `GPU3D_API_VERSION`; the Mesa backend instead reports DRM 3.59 and maps it from `GET_INFO.driver_version` (`GPU3D_AMDGPU_API_VERSION` 1, `gpu3d_dev.c:2755`).
* **Deviations.** (a) Unused `param[]` entries must be 0 and `READ_MMR_REG`'s flag word (`param[3]`) must be 0, else `B_BAD_VALUE` (`unused0`, `gpu3d_info.c:261-268`); `HW_IP_*` and `FW_VERSION` reject out-of-range ids with `B_BAD_VALUE`. (b) An off-list register returns `B_NOT_ALLOWED`. (c) A discovery binary with a `MALL_INFO` table fails the parse (`gpu3d_info.c:118-121`: `mall_size` would be needed and is not read), so such a part gets no `DEV_INFO`. (d) A discovery failure is logged and only clears `gHost.g3.disc`/`regs`: `DEV_INFO` (and `READ_MMR_REG`, `TIMESTAMP`) answer `B_NO_INIT`, every other query still works and the 3D path goes on (`gfx.c:359-430`). (e) smu_info's `core_refclk` 4800 (48 MHz) is replaced by gfx_info's 10000 (100 MHz, the golden TSC rate) as Linux does for Navi and later (`gpu3d_info.c:152-165`, `amdgpu_atomfirmware.c:902-920`); `gpu_counter_freq` is then 99.81 MHz as `soc21_get_xclk` counts (`gpu3d_info.c:176-178`). (f) `VRAM` in `VRAM_GTT`/`MEMORY` is the heap minus the kernel's page-table pool (`heap_kernel`), `cpu_accessible_vram` the whole of it (R9).

The output structures are Linux's `struct drm_amdgpu_info_*` from `include/uapi/drm/amdgpu_drm.h` (MIT, 1706 lines in Mesa's copy). **D2:** vendor that one header unmodified into `upstream/linux/include/uapi/drm/` (hash in `upstream/MANIFEST.txt`; the repository's licence gate already accepts MIT files) and use its structs and ids instead of re-declaring them. The alternative, restating `drm_amdgpu_info_device` (about 120 lines) in `gpu3d_amdgpu.h`, drifts from Mesa's copy every time Mesa adds a field.

### 4.4 Mesa-side patch list outside the `ac_drm_*` function seam [F from M4, P for the remedy; D10]

| Where | Problem | Remedy |
|---|---|---|
| `radv_physical_device.c:2628-2680` (`radv_physical_device_try_create`), `2992-` (`create_drm_physical_device`), vk_instance `drmGetDevices2` enumeration | opens a DRM render node, `drmGetVersion().name` must be `amdgpu`/`virtio_gpu`, takes `drmDevicePtr` | a Haiku enumeration: scan `/dev/gpu/**`, `GET_INFO.driver_id == GPU3D_DRIVER_AMDGPU`, build the same `radv_physical_device`; no `drmDevice` |
| `radv_physical_device.c:2742-2757` (`wsi_master_fd`, `DRM_AMDGPU_INFO ACCEL_WORKING`) and `radv_wsi.c:102` | KHR_display and DRM WSI | not enabled on Haiku; the WSI is `VK_RENKU_surface` (3D-PRIOR-ART 4.1) |
| `radv_physical_device.c:2500-2520` (`VkPhysicalDeviceDrmPropertiesEXT`), `2906-2920` (`stat` of nodes), `3263-3286` | DRM node ids | omit `VK_EXT_physical_device_drm` |
| `radv_amdgpu_bo.c:743-748` | raw `GEM_MMAP` + `mmap` | `ac_drm_bo_cpu_map` branch for Haiku (the virtio branch already shows the shape, `:726-739`) |
| `radv_amdgpu_winsys.c:362` | `vk_drm_syncobj_get_type(fd)` | `vk_drm_syncobj_get_type_from_provider(dev->p)` (it exists, `vk_drm_syncobj.c:659`) |
| `radv_amdgpu_cs.c:1200-1260` | libsync `sync_accumulate` and sync-file import/export in the zero-IB submit | route through a kernel dependency job (section 3.3 "chunk_count may be 0") |
| `ac_linux_drm.h` includes libdrm's `amdgpu.h` (types `amdgpu_bo_handle`, `amdgpu_va_handle`, ...) | no libdrm on Haiku | a Haiku shim header declaring the same opaque types, in the style of the `_WIN32` branch (M2); `drmGetDevice2` in `ac_drm_query_pci_bus_info` replaced |

How many more Mesa files assume a DRM fd (the pipe-loader, EGL platform, `radv_instance`, `vk_instance`) was not measured [U6]. The estimate in 3D-PRIOR-ART 7.2 ("a few hundred lines of glue") is therefore a lower bound; the Haiku `ac_drm_*` branch itself is about the size of the existing virtio branch (`src/amd/common/virtio/` is about 50 kB).

## 5. virtgpu extension (`gpu3d_virtgpu.h`)

### 5.1 Opcodes and structures [P]

```c
/* gpu3d_virtgpu.h -- extension of gpu3d.h for the virtio_gpu 3D device node. MIT. */
#include "gpu3d.h"
#define GPU3D_VIRTGPU_API_VERSION	1

enum {
	GPU3D_VIRTGPU_GETPARAM = GPU3D_OP_VIRTGPU,
	GPU3D_VIRTGPU_GET_CAPS,		/* capset data */
	GPU3D_VIRTGPU_CONTEXT_INIT,	/* once; capset id + rings; creates the host context */
	GPU3D_VIRTGPU_BLOB_CREATE,	/* RESOURCE_CREATE_BLOB; result is a common BO handle + res_id */
	GPU3D_VIRTGPU_RESOURCE_INFO,
	/* deferred (virgl / GL): RESOURCE_CREATE, TRANSFER_TO_HOST, TRANSFER_FROM_HOST */
};

/* GETPARAM ids = VIRTGPU_PARAM_* of virtgpu_drm.h (3D_FEATURES 1, CAPSET_QUERY_FIX 2,
 * RESOURCE_BLOB 3, HOST_VISIBLE 4, CROSS_DEVICE 5, CONTEXT_INIT 6, SUPPORTED_CAPSET_IDs 7,
 * EXPLICIT_DEBUG_NAME 8, BLOB_ALIGNMENT 9) */
struct gpu3d_virtgpu_getparam { uint64 param; uint64 value; };			/* 16, value out */

#define GPU3D_VIRTGPU_CAPSET_VIRGL		1
#define GPU3D_VIRTGPU_CAPSET_VIRGL2		2
#define GPU3D_VIRTGPU_CAPSET_GFXSTREAM_VULKAN	3
#define GPU3D_VIRTGPU_CAPSET_VENUS		4
#define GPU3D_VIRTGPU_CAPSET_CROSS_DOMAIN	5
#define GPU3D_VIRTGPU_CAPSET_DRM		6
struct gpu3d_virtgpu_get_caps {
	uint32	capset_id;
	uint32	capset_version;
	uint64	addr;			/* user buffer for the capset */
	uint32	size;			/* in: buffer size; out: bytes written */
	uint32	reserved;
};							/* 24 */

struct gpu3d_virtgpu_context_init {
	uint32	capset_id;		/* in */
	uint32	num_rings;		/* in: <= 64; ring_idx 0 is the context's CPU timeline */
	uint64	poll_rings_mask;	/* in: must be 0 in v1 (no event delivery) */
	uint32	flags;			/* 0 */
	uint32	reserved;
};							/* 24 */

#define GPU3D_VIRTGPU_BLOB_MEM_GUEST		0x1
#define GPU3D_VIRTGPU_BLOB_MEM_HOST3D		0x2
#define GPU3D_VIRTGPU_BLOB_MEM_HOST3D_GUEST	0x3
#define GPU3D_VIRTGPU_BLOB_FLAG_MAPPABLE	0x1
#define GPU3D_VIRTGPU_BLOB_FLAG_SHAREABLE	0x2
#define GPU3D_VIRTGPU_BLOB_FLAG_CROSS_DEVICE	0x4
struct gpu3d_virtgpu_blob_create {
	uint32	blob_mem;
	uint32	blob_flags;
	uint64	size;			/* multiple of the BLOB_ALIGNMENT param */
	uint64	blob_id;		/* Venus: the vn_object_id of the device memory */
	uint64	cmd;			/* optional command stream sent with the create (SUBMIT_3D) */
	uint32	cmd_size;
	uint32	bo_flags;		/* common GPU3D_BO_* (CPU_MAP, SHAREABLE) */
	int32	handle;			/* out: common BO handle */
	uint32	res_id;			/* out: the host resource id (what Venus encodes into streams) */
	area_id	area;			/* out: with GPU3D_BO_CPU_MAP */
	uint32	reserved;
	uint64	address;		/* out */
};							/* 64 */
struct gpu3d_virtgpu_resource_info {
	int32	handle;
	uint32	res_id;			/* out */
	uint64	size;			/* out: the real blob size (>= requested) */
	uint32	blob_mem;		/* out */
	uint32	reserved;
};							/* 24 */

#define GPU3D_VIRTGPU_CHUNK_CMD	0x200	/* SUBMIT_3D: data -> opaque command stream (Venus, virgl), size bytes */
```

**Meaning [P].** `GET_INFO`: `engine_mask = 1 << GPU3D_ENGINE_VIRT`, `domain_mask = DEVICE` (host blob) `| SYSTEM` (guest blob), `va_* = 0`, `GPU3D_FEAT_HOST_CONTEXT`, `GPU3D_FEAT_CPU_COHERENT` (the host mapping is coherent, Venus's `flush`/`invalidate` are nops, `vn_renderer_virtgpu.c:438-456`). SUBMIT with `engine = VIRT`: `ring = ring_idx` (< `num_rings`), exactly one `CHUNK_CMD`, `bos[]` = resources to attach to the host context for this submit (empty for Venus), `waits[]` resolved by the kernel *before* the command is queued (virtio has no in-fences), `signals[]` = the timeline points to bump when that ring's virtio fence completes (maps `drm_virtgpu_execbuffer.out_syncobjs`, `vn_renderer_virtgpu.c:815-858`). Fences of one `ring_idx` complete in order; across rings they may not, so the "highest contiguous point" rule of 3.3 matters here.

### 5.2 `vn_renderer` -> ioctl [F for the Linux behaviour, P for the mapping]

| `vn_renderer` function | Linux backend does | Haiku backend |
|---|---|---|
| `renderer.init` (open, params, caps, context) | `drmGetDevices2`, `GETPARAM x8`, `GET_CAPS(venus)`, `CONTEXT_INIT(capset 4, 64 rings, mask 0)` (`vn_renderer_virtgpu.c:996-1100,1101-1223`) | scan `/dev/gpu/virtio/*`, `GET_INFO`, `CLIENT_INIT`, `VIRTGPU_GETPARAM` per param, `GET_CAPS`, `CONTEXT_INIT` |
| `ops.destroy` | close fd, unmap | `close(fd)`; the `free` hook releases everything |
| `ops.submit(batch)` | `EXECBUFFER` with `RING_IDX`, out syncobjs | `GPU3D_SUBMIT` `engine=VIRT, ring=ring_idx`, `CHUNK_CMD`, `signals[]=(sync->fence, value)` |
| `ops.wait(wait)` | `timeline_wait` through the provider, `WAIT_FOR_SUBMIT`, `WAIT_ALL` unless any | `GPU3D_FENCE_WAIT` with `GPU3D_WAIT_FOR_SUBMIT`, `GPU3D_WAIT_ALL` unless any |
| `shmem_ops.create(size)` | `RESOURCE_CREATE_BLOB(HOST3D, MAPPABLE)` + `MAP` + `mmap` | `VIRTGPU_BLOB_CREATE` (+ `BO_MAP`) |
| `shmem_ops.destroy` | `GEM_CLOSE` | `BO_CLOSE` |
| `bo_ops.create_from_device_memory(batch, size, mem_id, flags, ext)` | `RESOURCE_CREATE_BLOB(blob_mem, flags from VkMemoryPropertyFlags, blob_id = mem_id, cmd = batch)`, `RESOURCE_INFO` for the real size | `VIRTGPU_BLOB_CREATE` (`cmd` = batch), `VIRTGPU_RESOURCE_INFO` |
| `bo_ops.create_from_dma_buf(size, fd, flags)` | `PRIME_FD_TO_HANDLE`, `RESOURCE_INFO` | `BO_IMPORT(share_id)` + `RESOURCE_INFO`; v1: `has_dma_buf_import = false` |
| `bo_ops.destroy` | `GEM_CLOSE` (+ unmap) | `BO_CLOSE` |
| `bo_ops.export_dma_buf` | `PRIME_HANDLE_TO_FD` | `BO_EXPORT` (returns a token, not an fd); v1 returns -1 |
| `bo_ops.export_sync_file` | implicit fencing, `has_implicit_fencing = false` | -1 |
| `bo_ops.map(bo, placed_addr)` | `MAP` + `mmap(MAP_FIXED if placed)` | `BO_MAP` (`GPU3D_MAP_FIXED` when `placed_addr`) |
| `bo_ops.flush / invalidate` | nops (kernel keeps mappings coherent) | nops, `GPU3D_FEAT_CPU_COHERENT` |
| `sync_ops.create(initial)` | provider `create`; `timeline_signal(initial)` if > 0 | `FENCE_CREATE(TIMELINE)`, `FENCE_SIGNAL` |
| `sync_ops.create_from_syncobj(fd, sync_file)` | `fd_to_handle` / `import_sync_file` | not supported v1 (`-1`); with tokens later: `FENCE_IMPORT` |
| `sync_ops.destroy` | `destroy` | `FENCE_DESTROY` |
| `sync_ops.export_syncobj` | `handle_to_fd` / `export_sync_file` | `FENCE_EXPORT` (token); sync_file -1 |
| `sync_ops.reset / read / write` | `reset` / `query` / `timeline_signal` | `FENCE_RESET` / `FENCE_QUERY` / `FENCE_SIGNAL` |

`vn_renderer_sim_syncobj` (a userland simulation) is the existing fallback if a provider has no timeline; the Haiku provider has one, so it is unused.

### 5.3 What this asks of the RenkuOS virtio driver [F for the baseline (H5, H6), P for the work]

Venus-first, so the VM-only path is the validation vehicle for the whole interface (3D-PRIOR-ART 7.6 step 3). The work, in dependency order, all inside `src/add-ons/kernel/drivers/graphics/virtio/` and `.../busses/virtio/virtio_pci/` (this repository does not touch it; the list is the spec for that port):

1. `viogpu.h`: add `VIRTIO_GPU_F_CONTEXT_INIT`, `context_init` in `ctx_create`, `VIRTIO_GPU_FLAG_INFO_RING_IDX` + `ring_idx`, capset ids 3-6. Negotiate `VIRGL`(optional), `RESOURCE_UUID`, `RESOURCE_BLOB`, `CONTEXT_INIT` (`negotiate_features` today passes only `EDID`, `virtio_gpu.cpp:525`).
2. `virtio_pci.cpp`: look up `VIRTIO_PCI_CAP_SHARED_MEMORY_CFG`, map the host-visible region (`VIRTIO_GPU_SHM_ID_HOST_VISIBLE`) as a physical window the 3D node can `vm_map_physical_memory` into clients. Without it `HOST_VISIBLE` is 0 and Venus refuses to start (M7).
3. A **second device module** `virtio_gpu_3d` published as `gpu/virtio/<id>` in `register_child_devices` (H5 shows the single `publish_device`); its `open` must not call `virtio_gpu_setup_display`.
4. Replace the single-command path (`commandBuffer`, `commandLock`, "queue must be empty") for the 3D node with an asynchronous submit: per-command heap buffers, descriptor chains with the header split (the driver already splits for `ATTACH_BACKING`, `:128-176`), a queue lock held only around `queue_request_v`, completion by the control-queue interrupt walking fence ids. The 2D path may keep its simple one.
5. Per-client state: host context (`CTX_CREATE` with `context_init` = capset id), resource id table, `CTX_ATTACH_RESOURCE`, teardown on `free` (`RESOURCE_UNREF`, `CTX_DESTROY`).
6. Blob create (`RESOURCE_CREATE_BLOB`, `blob_mem HOST3D`) and, if mappable, `RESOURCE_MAP_BLOB` at an offset in the shared region, then a clone of that physical window into the client (the allocation of offsets in the region is a range allocator in the driver). `BLOB_MEM_GUEST` blobs are system pages attached with `ATTACH_BACKING`.
7. Fences: `VIRTIO_GPU_FLAG_FENCE | INFO_RING_IDX`, a fence id per submit on `(ctx, ring_idx)`, completion signals the common timeline objects (the same `gpu3d_fence` code as amdgpu: it should live in a small shared kernel source file, `gpu3d_fence.c`, MIT, that both drivers compile; the only code shared at the binary-source level).
8. Host: QEMU with `virtio-gpu-gl,blob=true,venus=true,hostmem=...` and virglrenderer built with Venus (3D-PRIOR-ART 6.3.6; [U13]).

## 6. Kernel model for amdgpu under option 3 [P unless marked]

### 6.1 Memory: two domains, one allocator

* **Heap [P, D7].** The 3D heap is the carve-out `[256 MiB, vramSize - 128 MiB)` (about 3.6 GiB of the 4 GiB), i.e. everything above the regions of R9 (scanout slots, cursor, DC/GFX windows, TMR at 128-192 MiB) and below the reserved top. It is a **page-granular** (4 KiB) bitmap or buddy allocator over physical page numbers (about 930k pages: 116 KiB of bitmap), with a "prefer contiguous" first-fit so large BOs stay contiguous when they can (this is also what lets PTE fragment bits be used), but contiguity is never required. Nothing outside this heap is ever reachable from a client (section 7.2). `carve.c` stays the 2D/DC sub-allocator; it is not extended.
* **VRAM mapping in the kernel [P].** The heap is mapped once into the kernel, `map_physical_memory(.. B_ANY_KERNEL_ADDRESS | B_WRITE_COMBINING_MEMORY ..)` (today's windows are `B_UNCACHED_MEMORY`, R3, `host.c:339,356` at HEAD), used for zero-fill and page-table writes (an `sfence` before the TLB invalidate). If WC proves unsafe on this APU fall back to UC for the page-table pool only [U5].
* **GTT [P].** `create_area(.., B_FULL_LOCK, ..)` (pages are zeroed by the VM, as powervr's comment states, `driver.cpp:297`), `get_memory_map_etc` for the physical runs (H2), a PTE per page with `SYSTEM | SNOOPED` (L2). CPU caches are coherent with the GPU's snooped access on x86, so no cache maintenance and no WC is needed for correctness: `GPU3D_BO_CPU_WC` on a system BO is accepted and treated as cached (documented as advisory). No IOMMU: bus = physical (3D-PROJECT 3.1 open question, [U14: AMD-Vi state on target machines not checked]).
* **No eviction, no overcommit [P].** `domains = DEVICE|SYSTEM` tries DEVICE first then SYSTEM; if both are full: `B_NO_MEMORY`. Per-client caps (default: 50% of the heap and 25% of RAM) and a global GTT cap (50% of RAM) bound wired memory; a hostile client cannot exhaust the machine, only itself.
* **Contents [P].** Every page is zeroed before it is handed to a client (VRAM: the CPU WC fill; later an SDMA/CP fill packet; system pages: zero by the VM). Page-table pages likewise.

**[implemented: `ce04f46`, `9a8911e`]** (a) **Heap.** `gpu3d_heap.c` is a one-bit-per-page first-fit bitmap over `[256 MiB, vramSize - 128 MiB)` (`GPU3D_HEAP_OFFSET`, `GPU3D_HEAP_TOP_RESERVED`, `host.h:35-36`), checked at bring-up against the TMR, PSP and DMCUB windows. **A run is always physically contiguous**, not "prefer contiguous": there is no scatter fallback (`gpu3d_heap.h:6`, shortcut; upgrade to per-run areas when eviction needs it). The first 2048 pages (8 MiB) of the heap are the page-table pool (section 6.3), so BOs start 8 MiB in. (b) **Domain order.** `DEVICE` is tried first, then `SYSTEM`, whatever the bit order of `domains` (the header comment of 3.2 is corrected); a `DEVICE` failure for any reason (cap, no contiguous run) falls through to `SYSTEM` when allowed. (c) **Kernel mapping.** There is no single heap-wide WC mapping: each device BO gets its own kernel area (`map_physical_memory`, `B_WRITE_COMBINING_MEMORY`) of exactly its pages, zero-filled through it with an `sfence`; the **page-table pool is mapped uncached** from the start (not "WC, UC as a fallback", `gpu3d_dev.c:346-352`, U5). (d) **CPU mappings of device BOs are always WC** (they are clones of that WC kernel area); system BO mappings are cached. (e) **Caps.** Per client 50% of the heap and 25% of RAM, counted over its **handles** (`handle_add`), plus the global GTT cap of 50% of RAM (`sGttUsed`): the caps do not see a BO that only a VA mapping or a job still holds (section 7.3) **[from `da5bd82`: the caps count every BO a client keeps alive, K2 fixed, see 7.3 (a)]**. Wired system BOs are `create_area(B_FULL_LOCK)` areas (pages arrive zeroed, `gpu3d_dev.c:803`).

### 6.2 BO manager [P]

```
struct gpu3d_bo {            /* refcounted; one per allocation, shared by exports */
  refcount;  size;  domain;  flags;
  pages: bitmap-run list (device) | physical_entry[] (system)
  kernel_area;               /* system: the B_FULL_LOCK area; device: the heap sub-range, mapped via the heap */
  share_id;                  /* 0 until exported; entry in the device share table */
  vm_mappings;               /* count of GPU VA mappings (any VM) */
  last_use;                  /* highest job sequence (per ring) that referenced it, for BO_WAIT_IDLE */
}
struct gpu3d_bo_handle { client, handle, bo, per-team cpu mapping (team, area, address) }
```

* **Create.** Allocate pages, zero, create the `gpu3d_bo`, insert `handle = ++client->next`, optionally map. Not visible to other clients.
* **Area cloning into the client [P, from H2].** The CPU view is created in the **calling team only**: system BO `vm_clone_area(team, ..., B_READ_AREA|B_WRITE_AREA, REGION_NO_PRIVATE_MAP, kernel_area, true)`; device BO `vm_map_physical_memory_vecs(team, ..., vecs of its runs, WC or UC)`. Protection never includes `B_CLONEABLE_AREA` unless `GPU3D_BO_SHAREABLE`. The `(team, area)` pair is recorded; `BO_UNMAP` deletes it with `vm_delete_area`.
* **Release is deferred [P].** The memory is returned only when all of: no handle, no export token, `vm_mappings == 0`, and every job submitted since the BO was last mapped or listed has completed (per-ring sequence snapshot, checked from the retire path). Then, in this order: `vm_change_clones_to_null_areas(kernel_area)` (every clone in every team becomes a null area, so a stale clone cannot read a page that is about to belong to someone else; powervr does exactly this, `driver.cpp:432-447`), `vm_delete_area` of each recorded user area, free pages. For device BOs there is no kernel area to nullify, so the physical-memory mappings made with `vm_map_physical_memory_vecs` are deleted explicitly from the recorded list; this is **the** step the 2D driver's pattern cannot teach us, because every 2D area it hands out is a fixed window.
* **Why deferral instead of the BO list [P].** A BO mapped in the VM can be touched by any job of that client, listed or not. Tying liveness to "no GPU mapping and no job since" makes the BO list advisory for lifetime (it is still validated and used for `BO_WAIT_IDLE` and, later, eviction), so a client that forgets to list a BO cannot make the kernel free memory under a running job.
* **Share table.** Device-global hash `share_id -> bo` with a 64-bit value from the kernel's random source, removed when the BO dies. The same table type holds fence tokens.
* **Metadata.** `GPU3D_AMDGPU_BO_METADATA` fields live on the BO.

**[implemented: `ce04f46`, `9a8911e`, `fc0385f`]** `struct bo` (`gpu3d_dev.c:87`) differs from the sketch above:

* **One reference count replaces the five conditions.** `ref` counts handles, VA mappings (one per mapping piece) and unfinished jobs (one per listed BO and per user-fence BO). The BO is released at the last `bo_put`; there is no `vm_mappings` counter, no per-ring "last use" sequence and **no export-token reference** (section 3.3 Buffer objects (f)). `BO_CLOSE` leaves the GPU mappings alone, so a closed BO that is still mapped lives until `VA_OP` unmaps it or the client exits.
* **Device BOs do have a kernel area**, the WC `map_physical_memory` area of 6.1, so both domains release the same way: `vm_change_clones_to_null_areas(karea)` (every clone in every team becomes a null area), then `delete_area`, then the heap pages are freed. The "delete each recorded user area explicitly" path for device BOs (`vm_map_physical_memory_vecs`) was not needed, because `vm_clone_area` of the kernel area serves both domains and is **whole-BO only** (section 3.3). If nulling the clones fails the BO's memory is deliberately left allocated (`gpu3d_dev.c:732-761`).
* **Imported areas.** `BO_IMPORT_AREA` makes a kernel clone of the caller's `B_FULL_LOCK` area and `lock_memory`s the range; on release the range is only unlocked (the pages belong to the user area's cache), and the clones are not nulled (`bo_put`, `import` branch).
* **The CPU mapping is per handle** (`struct bo_h`: team, area, address), recorded so `BO_CLOSE` deletes it (`vm_delete_area`, harmless if the team already deleted it).
* **Deferred release of mapping references.** A reference that `VA_OP` or client teardown removes while the client has unfinished jobs is parked on the client (`dputs`, tagged with the last job number) and dropped when every job up to the tag has finished; with no unfinished job it is dropped at once (`pt_bo_ref`, `release_dputs`). Without memory for the note the reference is kept for good (a leak, never an early free).
* **Mappings survive handle close** (repeated from 3.3 because it is a lifetime rule): `BO_CLOSE` never changes the page tables.

### 6.3 Per-client VM [P]

What exists (R4): GFXHUB enabled, context 0 over a 2 MiB GART range with an all-invalid single-level table, engine 17 flush, fault decode. What this adds:

* **Geometry (D3).** Linux's: 48-bit VA, `num_level = 3` directory levels plus the page-table level, block size 9 bits (4 KiB tables of 512 entries) (L1). `GCVM_CONTEXTn_CNTL.PAGE_TABLE_DEPTH = 3`, `PAGE_TABLE_BLOCK_SIZE = block_size - 9 = 0`, START `0`, END `max_pfn - 1`, all fault-enable bits, `RETRY_PERMISSION_OR_INVALID_PAGE_FAULT = 0` (no-retry XNACK: faults drop writes, return zero reads, never stall) (L3). Smaller geometries would work (RADV only needs `high_va_*` from `DEV_INFO`) but would change RADV's `address32_hi` assumptions; Linux's geometry is the tested one.
* **Reserved VAs [P].** Bottom 64 KiB (`AMDGPU_VA_RESERVED_BOTTOM`) and a top region (`AMDGPU_VA_RESERVED_TOP`: trap 64 KiB + seq64 2 MiB + CSA 2 MiB, `amdgpu_vm.h:171-184`) are never mappable by a client (`B_NOT_ALLOWED`); `DEV_INFO.high_va_offset/max` report the usable high range.
* **VMIDs.** 1-15 (D12: Linux gives 1-7 to graphics and 8-15 to KFD, `gmc_v11_0.c:850-861`; we have no KFD, so all 15). A VMID is bound to a client at its first SUBMIT; an idle VMID (no job in flight) can be stolen by LRU when all 15 are bound: the new owner's `PT_BASE`, `CNTL`, `START/END` are written and the VMID flushed before its first job. `IH_VMID_LUT` (OSSSYS) maps the VMID to the client's PASID (`client_id`) so the fault interrupt names the client (L6 `emit_pasid_mapping`).
* **Page tables.** One 4 KiB table per level, from a dedicated page-table pool at the start of the heap, zeroed, written by the CPU through the kernel mapping. PDEs (levels 2-0) hold the **physical** alias address of the next table | `VALID` (VRAM tables are not `SYSTEM`; `gmc_v11_0_get_vm_pde` converts MC to PA, L2). PTE for a device page at heap offset X: `phys_alias(X)` (= `FB_OFFSET << 24` + VRAM offset, `amdgpu_vm.c:1362`) with `VALID | READ | WRITE | EXEC` as asked and MTYPE; for a system page: its physical address with `SYSTEM | SNOOPED`; fragment bits (11:7) when 64 KiB/2 MiB aligned contiguous runs allow it (optimisation, later). MTYPE: `NC` default, `UC` for `COHERENT`, `WC` as requested (L2, `gmc_v11_0_get_vm_pte`).
* **Updates and TLB.** `VA_OP` edits the tables under the VM lock and bumps `vm.tlb_seq`. The scheduler, when it starts a job whose VM has `tlb_seq > flushed_seq` (or whose VMID is not currently programmed), emits the **Linux-proven ring sequence** (L4) at the head of the job: `WRITE_DATA` to `GCVM_CONTEXTn_PAGE_TABLE_BASE_ADDR_LO/HI32` (when binding), then a `WRITE_DATA`/`WAIT_REG_MEM` handshake on the ring's own invalidate engine (`GCVM_INVALIDATE_ENGk_REQ` value `1<<vmid | flush bits` = `0x00f80001`-style, then wait `ACK` bit `1<<vmid`). Ring offsets of the per-VMID and per-engine registers: context n at `GCVM_CONTEXT0_* + n * (4 or 8 bytes)` (`ctx_distance` 1 dword, `ctx_addr_distance` 2 dwords, L3) and engine k at `GCVM_INVALIDATE_ENG0_REQ + 4k`, `ACK + 4k` [U16: computed from the engine 17 offsets `0xa470/0xa4b8` in R4 and distance 1 dword; the real headers must confirm]. The engine range `ADDR_RANGE_LO/HI` of every used engine is programmed like engine 17 (`gfx.c:273-274`). The CPU variant (`gfxhub_v3_0_setup_vm_pt_regs`, L4) is a possible optimisation, not the default [U3].
* **Per-VMID shader state.** `gfx_v11_0_constants_init` also programs, per VMID 1-15, `SH_MEM_CONFIG` (`0xc00c`: 64-bit addressing, unaligned, prefetch 3) and `SH_MEM_BASES` through `GRBM_GFX_CNTL` VMID select (bring-up 9.3, `gfx.c` S6 programs VMID 0 only). A client's shaders need these before the first real draw (step 12), not for the `WRITE_DATA` milestone.
* **What a client's mapping cannot contain.** Heap pages of its own BOs and nothing else (6.4). VMID 0 and the FB aperture are never used by a client job.
* **VM faults.** Detected from the IH VM-fault interrupt (client `SOC21_IH_CLIENTID_VMC`, `VMC_1_0__SRCID__VM_FAULT`, and the GFX client `UTCL2_1_0__SRCID__FAULT`; the handler decode `gmc_v11_0.c:803-812`) with the polled `GCVM_L2_PROTECTION_FAULT_STATUS` as a fallback (R6). The VMID maps to a client: the client's contexts are marked `PAGE_FAULT | GUILTY`, `fault_address` recorded, `CONTEXT_LOST` set. The engine is **not** stopped: with no-retry the faulting access completes harmlessly (`CP_DEBUG.CPG_UTCL1_ERROR_HALT_DISABLE` is already set, `gfx.c:277`) [U1].

**[implemented: `9a8911e`, `fc0385f`]** Differences and additions, in the order of the bullets above:

* **Geometry and contexts.** As specified. `GCVM_CONTEXT1..15` (CNTL, START 0, END `2^36 - 1`, depth 3, no-retry, fault bits) and `GCVM_INVALIDATE_ENG0`'s address range are programmed once at bring-up (S5, `gfx.c:284-308`); only `PAGE_TABLE_BASE` is written later, by the ring. Haiku did not need the "extend the gate list" write path for them.
* **Reserved VAs and the hole.** `VA_OP` rejects a canonical address inside the hole `[0x0000800000000000, 0xffff800000000000)` with `B_BAD_VALUE`, masks the rest to 48 bits and returns `B_NOT_ALLOWED` outside `[0x10000, 2^48 - 0x410000)` (`gpu3d_va_check`). `GET_INFO.va_start/va_end` describe the whole range and do **not** exclude the hole (3.3 Client note (c)); a client VA allocator must. The first page of the reserved top, `GPU3D_RESTORE_VA = 2^48 - 0x410000`, holds the kernel's restore IB (below).
* **VMIDs.** 1-15 as specified. A VMID is taken at a job's first emission that has IBs (`gpu3d_vmid_get`): the owner's own, else the lowest free, else the **least recently used one, stolen from its owner without an idleness check**; the new owner's job starts with the ring pipeline sync before it rewrites `PAGE_TABLE_BASE`, so the previous job on the ring (and with it every earlier one) has finished before the base changes. A VMID of a job that timed out is *stuck* and never handed out or stolen (6.4). **`IH_VMID_LUT` and the PASID are not programmed**: a fault names its client through the VMID manager's owner table (the VMID from the fault status, bits 23:20, or from the IV), `gfx.c:555-557`, `gpu3d_dev.c:1301`. `client_id` is therefore only an identifier.
* **Page tables.** 8 MiB pool (2048 tables) at the start of the 3D heap, **uncached**, 512 tables per team at most (`PT_TEAM_MAX`), counted over every client the team opened, closed ones whose jobs still hold tables included; a forked child that uses an inherited file counts for the team that opened it. Several teams together can still take the whole pool (a commented shortcut). **Tables are freed only when the client exits** (`gpu3d_vm_fini`, after its last job): `UNMAP`, `CLEAR` and `REPLACE` clear entries but never release a now-empty table, so a client that maps and unmaps a sparse range repeatedly can reach the team's 512 and then get `B_NO_MEMORY` (as do the team's other clients) until it closes the file.
* **Updates and TLB.** `tlb_seq` is bumped by every entry change; a job whose VMID is newly bound, or whose VM changed since the client's last flush, starts with the specified sequence: `WAIT_REG_MEM` on the previous fence, `WRITE_DATA` of `GCVM_CONTEXTn_PAGE_TABLE_BASE_ADDR_LO32/HI32` at `GCVM_CONTEXT0_PT_BASE + 2 * vmid` dwords, the write-and-wait on invalidate engine 0 with `REQ = 1 << vmid | 0x1f << 19` until `ACK` has `1 << vmid`, `PFP_SYNC_ME` (`gpu3d_ring.c:110-119`). Engine 17 stays VMID 0's CPU flush. Every job, flushed or not, then runs the full `ACQUIRE_MEM`. The CPU-side `GCVM_CONTEXTn` write (U3) is not used.
* **Per-VMID shader state (changed).** Bring-up programs `SH_MEM_CONFIG` (`0xc00c`) and `SH_MEM_BASES` (private `0x1000`, shared `0x2000`) of VMIDs 1-15 once, by CPU register writes with the `GRBM_GFX_CNTL` VMID select (`gfx.c:371-379`), as `gfx_v11_0_constants_init` does. The step 7 hostile-IB suite found that a user IB **can** write these two registers in the bank of **its own VMID** (and that a ring-emitted write of the same packet lands in VMID 0's bank and a `GRBM_GFX_CNTL` select written from the ring does not redirect it, `gpu3d_ring.h:63-69`), so a value left by one client would be inherited by the next client that takes the VMID ("bank-carry"). Every job frame therefore (1) writes `RLC_SPM_MC_CNTL` with the job's VMID (Linux's `gfx_v11_0_update_spm_vmid`, which Linux runs for every newly grabbed VMID: a user IB may program the RLC's SPM DMA, which would otherwise write through VMID 0, the FB aperture) and (2) runs a 10-dword kernel **restore IB** at the job's VMID that rewrites `SH_MEM_CONFIG` and `SH_MEM_BASES` (two `WRITE_DATA` register writes, `gpu3d_vmid_restore_ib`). The IB lives in one kernel page (`sRestore`, a `NO_CPU_ACCESS` device BO never freed) that the kernel maps read/exec into every client's VM at `GPU3D_RESTORE_VA` on its first `SUBMIT`; the page is inside the reserved top, which no `VA_OP` can reach. The restore IB runs *before* the client's IBs, so the client's own values apply within its job and are gone before the next one.
* **VM faults.** Detected only from the IH VM-fault interrupt (GFX client, UTCL2 source); the polled `GCVM_L2_PROTECTION_FAULT_STATUS` fallback of the text exists only in the `gpu3d-vm` dev command (`gfx.c:559-593`). The handler reads the status twice (a dummy read first), decodes address and write from the IV, and **pulses** `CLEAR_PROTECTION_FAULT_STATUS_ADDR` (`GCVM_L2_PROTECTION_FAULT_CNTL` bit 0 set, then cleared, the one `RUN_VM` write class, `gfx_ring.h:220`) where Linux sets it and leaves it, so the next fault latches whether the bit is an edge or a level. It marks the owning client's context `LOST | GUILTY | PAGE_FAULT` and records the address, status and VMID on the client (readable only through the `gpu3d-client` dev command until `CONTEXT_QUERY_STATE` exists); the engine keeps running. Only the first 64 faults are logged.
* **Hardware result (`9a8911e`, haiku780).** A pattern written through a VRAM IB and a GTT BO via the tables; two clients map different BOs at the same VA and each reads only its own; a write to an unmapped VA faults with the client, VMID and address named and the next job still runs; the 100000-job ring loop and the `gfx_bringup` off path unchanged. **U16 is resolved**: the register offsets were taken from `gc_11_0_0_offset.h` and agree with the ones derived from context 0 / engine 17 (`gfx_ring.h:54-65`).

### 6.4 Submission: frame, scheduler, fences, interrupts [P]

**Job frame on the gfx ring** (Linux's sequence, L6, with the packets `gfx_ring.c` already builds plus four new ones: `WRITE_DATA` to register, `WAIT_REG_MEM`, `INDIRECT_BUFFER` with VMID, `RELEASE_MEM` 64-bit):

```
[ pipeline sync: wait for the previous job's fence if the VMID/VM changes ]       (WAIT_REG_MEM on the ring fence)
[ VM bind + flush, section 6.3 ]                                                   (only if needed)
[ CONTEXT_CONTROL ]                                                                (gfx_v11_0_ring_emit_cntxcntl)
for each IB:  INDIRECT_BUFFER(va, size_dw | VMID << 24)                            (4 dwords each)
[ RELEASE_MEM: cache flush+inv TS event, DATA_SEL 2 (64-bit), INT_SEL 2, addr = ring fence slot (write-back), data = job seq ]
```

Frame budget: Linux's 247-dword frame at 16 IBs (L6) against an 8 KiB ring (2048 dwords) means at most about 7 jobs of that size in flight; `MAX_IBS` is `(ring_dwords_usable - frame_overhead) / 4` for one job. Raising `GFX_RING_BYTES` to 64 KiB is a one-constant change in `gfx_ring.c` plus `CP_RB0_CNTL` (`gfx_rb_cntl`) and a bigger slot; do it when step 8 shows the ring full (D14 candidate). Fence data is 64-bit at `WB_GFX_FENCE` (`0x18`, already an 8-byte slot, R3); `pm4_release_mem` today writes 32 bits (uncommitted: `intr` flag added) and is extended to `DATA_SEL 2`.

**Scheduler [P].** One scheduler thread per ring (gfx now, SDMA later), FIFO inside a client, round-robin across clients that have a ready job:

1. SUBMIT enqueues a `gpu3d_job` on the client's queue for the ring and registers one waiter node per unsignaled wait point; each node's callback (run from fence signal context, no sleeping) decrements `job.pending` and wakes the scheduler when it reaches zero. No thread blocks on a dependency, so a job waiting on a later job of the same ring cannot deadlock the ring (Vulkan forbids it; the design must still not wedge on a buggy client).
2. The scheduler picks the next ready job, waits for ring space (`rptr` from the write-back slot), assigns `seq = ++ring.last_seq`, writes the frame, `sfence`, writes `CP_RB0_WPTR` (dwords, 32-bit; spec 9.6), starts the job's 2 s timer when it becomes the oldest unfinished job, and records it on the `emitted` list.
3. Runtime register writes (`CP_RB0_WPTR`, `GCVM_CONTEXT*`, invalidate engines, nothing else) use a **dedicated allow-list path like the uncommitted `host_ih_wr32`**, not `gHost.gate` (R7: the global gate is wrong for a thread that runs concurrently with display commits). New: `GATE_GFX_RUN`'s list lives in `gfx_ring.c` next to the others and is checked by `host_gfx_wr32`. [Decision D11: confirm that run-time GC writes must not touch `gHost.gate`.]

**Completion [P].** `fence = ring seq + IH EOP`: the CP writes `seq` to the write-back slot and raises EOP (client `GRBM_CP 0x14`, src `0xb5`, bring-up 6 item 8; `CP_INT_CNTL_RING0` EOP bits are in the uncommitted `gfx_ring.h`). The IH bottom half (phase 3.2) calls `ring_retire(ring)`: read the slot, pop `emitted` jobs with `job.seq <= value`, for each: write the user fence (CPU), signal the job's `signals[]` and its queue timeline, release BO and fence references, queue deferred BO releases, wake the scheduler. If the IH is not running the scheduler thread polls the slot every 1 ms while `emitted` is non-empty (the S7/S8 tests already poll, `poll_mem`). SDMA uses `SDMA_OP_FENCE` + `SDMA_OP_TRAP` (client `GFX 0x0a`, src `0x31`).

**Hang and recovery [P; every rung needs hardware validation, D8].**

* *Timeout:* 2000 ms from "oldest unfinished" (Linux's default, L7), re-armed when the oldest job changes. A job that is `emitted` but whose seq does not advance, with `CP_STAT`/`GRBM_STATUS` busy, is hung.
* *L1 (v1 policy)*: mark the hung job's context `GUILTY | LOST`; mark every other context that has an emitted job `INNOCENT | LOST` (v1 does not re-emit; Linux does, `ring_backup`); halt PFP/ME (`CP_ME_CNTL`), `GRBM_SOFT_RESET` the CP/GFX bits (`0x8020`), reprogram ring 0 exactly as S7 does (`gfx.c` ring bring-up is reusable), signal every emitted job's points (waiters wake and see `LOST`), resume the queued-but-unemitted jobs of other contexts. Contexts with nothing in flight are unaffected. [U10: whether a CP-only soft reset recovers this hardware is untested.]
* *L2*: SMU `GfxDeviceDriverReset` mode 2 (bring-up 8, message id `0x11`): untested; **never** a PSP mode-1 reset, which resets the whole ASIC including the display engine.
* *L3*: if L1/L2 fail, `3d_state = DEAD`: every new SUBMIT is `B_NOT_ALLOWED`, `GET_INFO` still works, the display driver is untouched (3D-PROJECT 3.3 "keep display and render separate").
* *Client exit with jobs in flight:* the `free` hook marks the client dying, drops its not-yet-emitted jobs, waits (bounded by the same timer and ladder) for its emitted jobs, only then disables its VMID, flushes, frees the page tables and BOs.

**[implemented: `9a8911e`, `fc0385f`]** Steps 6-7 build the frame, the scheduler, completion and the timer; they do **not** build the recovery ladder (step 9).

* **Frame as built** (`gpu3d_gfx_vmjob`, `gpu3d_ring.c:105-141`; at most 256 dwords, ring still 8 KiB, D14 open): `[WAIT_REG_MEM on the previous fence, WRITE_DATA PT base lo/hi, invalidate-engine-0 write-and-wait, PFP_SYNC_ME]` **only** when the VMID is newly bound or the tables changed; always `ACQUIRE_MEM` (GL2/GL1/GLV/GLK/GLI invalidate plus writeback); `WRITE_DATA RLC_SPM_MC_CNTL = vmid`; `INDIRECT_BUFFER` of the restore IB at the VMID (6.3); one `INDIRECT_BUFFER` per client IB with `VMID << 24` in the control word; `RELEASE_MEM` DATA_SEL 2 (64-bit seq) with INT_SEL 2; the commit pad. **There is no `CONTEXT_CONTROL` packet** and no pipeline sync when neither the VMID nor the tables changed.
* **Scheduler.** One kernel thread (`gpu3d gfx scheduler`), `emit_one` per ready client-queue head, round robin over the clients; emission is serialised by `sEmitLock` (with the dev commands) and by the ring's single run-time submitter (`sRunBusy`); a job moves to the emitted list *before* the kick because its EOP may retire it before the scheduler resumes (`early` flag). If the ring refuses it (`B_WOULD_BLOCK`) it returns to the head of its queue. Run-time register writes are the per-class allow-lists of D11 (`host_run_wr32`: `RUN_GFX` = `CP_RB0_WPTR/HI`, `RUN_VM` = the fault-clear bit), never `gHost.gate`.
* **Completion.** As specified: the CP EOP interrupt, the user fence written first, then the job's `signals[]` and the queue point, then the references are dropped outside the lock; the 1 ms poll catches a missing interrupt. Hardware (`fc0385f`, haiku780): milestone part 1 (a userland BO and `WRITE_DATA` IB through `SUBMIT`, fence wait) and 100000 jobs through the ioctl at 20 us/job.
* **Timeout and quarantine (the zombie model).** Unchanged from the text up to marking: a job still unfinished 2 s after it became the oldest emitted job (the clock restarts whenever the head retires; checked at each scheduler wakeup, so within about 50 ms of 2 s) marks its client `LOST | GUILTY`, every other client with an emitted job `LOST | INNOCENT`, and cancels every queued job of every client (their points signal; their clients become `LOST`). **There is no engine reset.** Instead the gfx ring is quarantined (`gfx_ring_hang`): no job is emitted, `SUBMIT` of every client returns `B_NOT_ALLOWED`, the VMIDs of the emitted jobs are *stuck* (never reused), and the clients of those jobs are kept alive. A client whose file is closed while a job of it is still emitted becomes a **zombie**: its VMID, VM, page tables and BOs stay until its last emitted job retires, then the scheduler thread tears it down (`g3_free`, `teardown`). If the hung job later retires (the fence reaches its seq) and no emitted job is left, the stuck VMIDs are released and the ring takes jobs again; a job that never retires leaves the quarantine, the zombie and its pages in place until reboot, and the module unload leaks them. Hardware (`fc0385f`): the quarantine was proven with the display up.
* **Not implemented [at `fc0385f`; L1, `DEAD`, the hang matrix and `GPUVM_FAULT` since `5760c99`, see below]:** L1 (CP soft reset, `INNOCENT` re-queue), L2, the `DEAD` state, the 50-iteration hang matrix, `AMDGPU_INFO_GPUVM_FAULT`, SDMA. The known gap of step 6 ("after a 2 s timeout the client lock is released while the GPU may still walk that client's page tables") is closed by the zombie model.

**[implemented: `5760c99`]** Step 9: L1 recovery and L3 as built; this supersedes the quarantine-until-reboot of the `fc0385f` note for a job that hangs the CP. Marking is as above, but a job that times out no longer ends in the quarantine: `hang_check` (`gpu3d_dev.c:1688-1770`) marks the contexts, cancels the queued jobs of lost contexts (the other contexts' queued jobs stay and run after the reset), quarantines the ring for the duration (`gfx_ring_hang`, VMIDs of the emitted jobs stuck), calls `gfx_reset()` under `sEmitLock`, and on success clears the stuck set and the hung flag.

* **L1 as built (`gfx_reset`, `gfx.c:1584-1650`).** Under the ring's single run-time submitter (`sRunBusy`, bounded wait): (1) RLC safe mode if `RLC_CNTL` bit 0 (enter, ack polled); (2) `cp_halt` (PFP/ME halt; its idle poll of about 100 ms times out on a hung CP, which is expected); (3) `GRBM_SOFT_RESET` `0x000f0001` (the CP, GFX, CPF, CPC and CPG bits) set, 50 us, cleared; (4) `CP_SOFT_RESET_CNTL` bit 2 (`CMP_HQD_REG_RESET`, self-clearing); (5) RLC safe mode off; `CP_DEBUG` bit 15 again; (6) the gfx MQD and the write-back read/write pointers zeroed; (7) the S7 ring bring-up `gfx_ring()` again, with its ring and IB tests; (8) the fence is set to the last emitted seq, so every job emitted before the reset counts as reached and its `signals[]` retire as lost jobs. The S6 state (`SH_MEM_CONFIG`, `GRBM_CNTL`, `TCP_CNTL`, `CPF_GCR_CNTL`) is not rewritten and is logged before and after each reset; it was unchanged after every reset.
* **Run-time class `RUN_RESET`** (`host.h:94-96`, `trace.c:728`). All of the above is written through `host_run_wr32(RUN_RESET, ...)`, whole-register writes only (`mask == ~0u`), never `gHost.gate`. The allow-list is `gfx_reset_runtime_allows` (`gfx_ring.c:116-126`): `GRBM_SOFT_RESET` with a value that has no bit outside `GRBM_SOFT_RESET_CP_GFX` (`0x000f0001`), `CP_SOFT_RESET_CNTL`, `RLC_SAFE_MODE`, `CP_DEBUG`, plus every register of the S7 ring gate (`GFX_GATE_RING`).
* **Deviations from the spec text and from Linux.** (a) **No HQD dequeue and no `CP_VMID_RESET`.** Either one makes the hung CP save its queue state to MC address 0, which is a VMID-0 GCVM fault on haiku780. (b) No `CP_INT_CNTL` toggles, no `CP_MEC_RS64_CNTL`, no MES and no KIQ (none of them runs in this driver). (c) The halt before the reset (the spec's order) adds about 100 ms, so a hang is `LOST` at about 2103 ms, not 2000 ms. (d) `SUBMIT` during the reset window (about 100 ms) **queues**; `B_NOT_ALLOWED` is returned only when 3D is `DEAD`. (e) A lost job does not write its user fence (it is cancelled or lost, `gpu3d_dev.c:1366-1369` rule unchanged); its signal points are signalled. (f) **Every VMID is unbound after a reset** (`sVmids.owner` cleared), so the next job of each client re-binds and re-flushes. (g) Not implemented: L2, because L1 never failed on hardware.
* **L3 (`DEAD`)** as specified: if `gfx_reset` fails, `sDead` is set, every queued job of every client is cancelled (contexts `LOST|INNOCENT`), `SUBMIT` is `B_NOT_ALLOWED`, `GET_INFO` and the display driver are untouched. DEAD keeps the old quarantine: the emitted jobs' points are not signalled and zombies leak until reboot. L3 was hit once by accident on hardware and behaved as specified (`SUBMIT` `B_NOT_ALLOWED`, display untouched).
* **Hardware (`5760c99`, haiku780).** Hang matrix (`gpu3d_test`, injected infinite `WAIT_REG_MEM`), 50 of 50: client A `LOST|GUILTY|RESET` after 2103-2104 ms, client B (an emitted job in flight) `LOST|INNOCENT|RESET`, client C's queued and new jobs complete, longest reset 103,841 us, retrace missed 0, no leak. `kill -9` of a client mid-job passes. All regression suites pass after 66 resets on one boot. 600 s soak with one injected hang: 27,165,672 jobs, 0 errors, 1 reset.
* **Open.** Hung kernel jobs (dev commands) are not covered by the timer. The scheduler hot-loops while a hang is pending (7.16M ring-full refusals in 2 s). SDMA, compute, and a second hang during a reset are untested.

**[implemented: `adbaa18`]** Step 10: SDMA0 queue 0 in the `SUBMIT` model, as built. It supersedes the "SDMA ... untested" of the Open bullet above and the "one scheduler thread per ring (gfx now, SDMA later)" of the scheduler paragraph.

* **State per ring.** `struct eng sEng[E_N]` (`gpu3d_dev.c:240-253`, `E_GFX`/`E_DMA`, :238): its own emitted list, 2 s timer, `hung`/`dead`, `stuck` VMID mask, reset counters and a PT-base generation table `gen[16]`. A context has a queue and a lazily created timeline **per engine** (`qhead[2]`, `gpu3d_dev.c:144`; `CONTEXT_GET_FENCE` on DMA, `gpu3d_dev.c:2186-2196`). `eng_dead(e)` is true if the gfx ring or ring `e` is dead (`:282`), so a failed gfx reset still ends both engines, a failed SDMA reset ends only DMA. The kernel side is `sdma_vmjob`/`sdma_seq_done`/`sdma_reset` (`gfx.c:1620-1700`, `:1845-1900`).
* **One VMID per client, shared by both rings (`vm_prep`, `gpu3d_dev.c:1630-1658`).** A VMID with a job on the other ring is never bound (stolen or taken); each ring rewrites the VMID's page-table base itself once after every bind (`sVmGen`/`gen[]`), and never while the other ring still runs another client's job on that VMID; flush state is per ring (`flushed[e]`). The same ring needs none of this (the frame's pipeline sync). This keeps the invariant "no job runs with another client's tables".
* **The SDMA frame** (`gpu3d_sdma_vmjob`, `gpu3d_ring.c:143`, declared `gpu3d_ring.h:63-75`; Linux `sdma_v6_0_ring_emit_pipeline_sync`/`_vm_flush`/`_mem_sync`/`_ib`/`_fence`): POLL_REGMEM until the previous job's 32-bit fence is reached, SRBM_WRITE of `GCVM_CONTEXTn_PAGE_TABLE_BASE_ADDR_LO32/HI32`, the `VM_INVALIDATION` packet on invalidate engine 1 (`GPU3D_SDMA_INV_ENG`) waiting for ACK `1 << vmid`, `GCR_REQ` (GL2/GLM/GL1/GLV/GLK/GLI invalidate, GL2 write-back), each IB as INDIRECT with the VMID (PRIV 0, a user IB), then FENCE of the low 32 bits of the sequence and TRAP; at most 256 dwords. A dependency job (no IBs) runs the same frame without the INDIRECTs. DMA IBs are **256-byte aligned** (`G3S_DMA_IB_ALIGN`, `gpu3d_submit.h:28`, checked in `g3s_resolve`, `gpu3d_submit.c:58`; the kernel-job IB slot is 32-byte aligned, `gfx_ring.c:158`).
* **SDMA L1 reset** (`sdma_reset`, `gfx.c:1835-1900`, Linux `sdma_v6_0_soft_reset`, `sdma_v6_0.c:735-768`). Under the ring's single run-time submitter: queue 0 `RB_ENABLE`/`IB_ENABLE` off, `SDMA0_FREEZE.FREEZE`, `F32_CNTL` HALT, `QUEUE0_PREEMPT` 0, then `GRBM_SOFT_RESET` with the **SDMA0 bit only**, cleared, FREEZE cleared if left, write-back pointers zeroed and **S8 again** (queue registers, ring and IB test). The CP, the gfx ring and the display are not touched. All writes go through the run-time class `RUN_SDMA_RESET` (`host.h:101`, `trace.c:731`); its allow-list is `gfx_sdma_reset_runtime_allows` (`gfx_ring.c:131-137`): `GRBM_SOFT_RESET` only with 0 or `GRBM_SOFT_RESET_SDMA0`, `SDMA0_FREEZE`, `SDMA0_QUEUE0_PREEMPT` and the S8 gate list. On success the fence is set to the last emitted sequence and the jobs end through `gpu3d_kjob_done`; `hang_check(e)` (`gpu3d_dev.c:1772`) marks contexts as for the CP (guilty on the hung ring, innocent on jobs in flight on it) and leaves the other ring alone. A failed reset sets `sSdmaDead`, and only DMA is `DEAD` (`SUBMIT` on DMA `B_NOT_ALLOWED`, gfx goes on).
* **Scheduler.** `sched_wake` (`gpu3d_dev.c:267-271`) now coalesces wakes: one release per scan however many wakes arrive. The hang-time spin on a full ring fell from 7.16M refusals in 2 s to 41. **Steady-state scheduler CPU is unchanged at about 96% of a core under the 8x8 load** (step 8's finding (b)); the cause is likely, not profiled, writing 256-dword frames into the uncached ring mapping.
* **Teardown bug fixed.** A freed client stayed the `owner` of its VMID after a reset (the reset retires lost jobs, whose clients may close, before it clears `stuck`), so a later IV or bind named a freed client. The free hook now clears `sVmids.owner[v]` unconditionally (`gpu3d_dev.c:2668-2676`); the stuck bit alone keeps the VMID from being handed out until the reset ends. The soak's leak check now fails only on growth.
* **User DMA is on by default** (U1, D15, section 10; **[implemented: `620ed6c`]**, it was off by default from `adbaa18` to there): driver setting `gpu3d_user_dma` (default true; setting it false turns engine DMA off). With the setting false: `SUBMIT` and `CONTEXT_GET_FENCE` on DMA are `B_UNSUPPORTED` (`gpu3d_submit.c:116`, `gpu3d_dev.c:2190`), DMA is not in `engine_mask` (`gpu3d_dev.c:2761`) and the scheduler does not serve its queues (`:2060`).
* **Hardware (`adbaa18`, haiku780).** `dma-hang` 10 of 10 (A's infinite `POLL_REGMEM` on DMA: `LOST|GUILTY|RESET`, B's DMA job `INNOCENT`, C's GFX jobs untouched), SDMA resets about 0.5 ms; `dma-xeng` 1000 rounds of GFX and DMA jobs from one client interleaved (`gpu3d_test.c:3536`); `dma-neg`; the earlier regression suites; hang-matrix 10 (gfx); `submit-loop`; `gpu3d-ring`; a 10-minute soak with an injected hang PASS; with the setting off, 665 / 0 (passed / failed) unchanged.
* **Open.** (a) A 180 s mixed GFX+DMA soak with DMA on showed growth in 13 kernel areas; unexplained and not reproduced. (b) The `gpu3d-vm` dev command's VMID is not on the gfx ring's emitted list, so the SDMA busy check of `vm_prep` does not see it (a commented shortcut, `gpu3d_dev.c:2381-2383`; the command is a box test run without DMA jobs of other clients). (c) The scheduler CPU above.

### 6.5 What the vendored Linux IP files would expect [F, partial; relevant only if they are adopted (R1)]

Measured in 3D-SHIM-MEASUREMENT section 3.1: the 14 IP files call **159** core symbols (26 files) and 40 cut-file symbols, and read **56** first-level / 210 two-level members of `struct amdgpu_device` (357 lines of `amdgpu.h`). Direct sample of the four files that matter most here (this document's `grep` of `adev->` and `ring->` in `gfx_v11_0.c`, `sdma_v6_0.c`, `gmc_v11_0.c`, `ih_v6_0.c`, `mes_v11_0.c`):

| Object | Members the IP files use (count of uses) | What our native object must provide |
|---|---|---|
| `struct amdgpu_device` | `gfx` (604 in `gfx_v11_0.c`), `dev`, `srbm_mutex`, `cg_flags`, `usec_timeout`, `firmware`, `psp`, `mes`, `doorbell_index`, `userq_funcs`, `gds`, `wb`, `sdma`, `enable_mes(_kiq)`, `nbio`, `mqds`, `in_suspend`, `gmc`, `gfxhub`, `vm_manager`, `pg_flags`, `grbm_idx_mutex`, `flags`, `reg_offset`, `vmhub`, `vmhubs_mask`, `irq`, `umc`, `gart`, `mmhub`, `mman`, `pdev`, `in_s0ix`, `need_swiotlb` ... | a single native device struct with those sub-structs reduced to the fields in use (`gfx.config`, `gfx.me/pfp/mec` firmware, `gfx.gfx_ring[]`, `sdma.instance[]`, `gmc.{vram_start, fb_start, gart_start, ...}`, `vm_manager.{max_pfn, num_level, block_size, vram_base_offset}`), `reg_offset[][][]` filled from IP discovery (`tools/ipdisc` output), `usec_timeout = 100000` |
| `struct amdgpu_ring` | `adev`, `funcs`, `wptr`, `wptr_cpu_addr`, `wptr_gpu_addr`, `rptr_gpu_addr`, `rptr_cpu_addr`, `gpu_addr`, `ring_size`, `buf_mask`, `me/pipe/queue`, `doorbell_index`, `use_doorbell`, `ring_obj`, `mqd_obj/ptr`, `vm_hub`, `vm_inv_eng`, `fence_drv`, `name`, `idx`, `trail_seq`, `trail_fence_*`, `set_q_mode_*`, `no_scheduler`, `no_user_submission`, `ready`; the embedded `struct drm_gpu_scheduler sched` | the ring object of 6.4 with those names, `amdgpu_ring_write/alloc/commit/init/fini/test_helper` (about 5 functions) and a **sched-lite** with the same field name for the three files that call `drm_sched_init` (3D-SHIM 9: 4/6/3 symbols) |
| `struct amdgpu_bo` + helpers | `amdgpu_bo_create_reserved/_kernel`, `bo_free_kernel`, `bo_kmap/kunmap`, `bo_unreserve`, `bo_gpu_offset`, `bo_init/fini` | a **kernel-client BO API** over the same allocator of 6.1 returning `{gpu_addr (VMID 0 FB MC address), cpu_ptr, handle}`; so MQDs, rings, write-back and the IH ring are allocated like a client's BO but from the kernel |
| fences/IB/jobs | `amdgpu_fence_process`, `amdgpu_fence_emit_polling` family, `amdgpu_job_alloc_with_ib`, `job_submit_direct`, `job_free`, `amdgpu_ib_*` (IB self-tests) | the ring sequence of 6.4 behind `amdgpu_fence_process`; direct-submit job = one IB on the ring without the scheduler |
| `amdgpu_irq`/`amdgpu_ih` | `amdgpu_irq_add_id/get/put`, `amdgpu_ih_ring_init`, `amdgpu_ih_process` | the (uncommitted) native IH of phase 3.2 with a `(client_id, src_id) -> handler` table |
| `amdgpu_gmc`/vm | `amdgpu_gmc_*` helpers (vram/gart/agp location, `vram_mc2pa`, `allocate_vm_inv_eng`), `amdgpu_vm_adjust_size`, `amdgpu_vmid_mgr_set_vmid_mask`, `amdgpu_vm_update_fault_cache`, `amdgpu_gart_table_vram_alloc` | `gmc_v11_0.c` replaced by native 6.3 code first; adopt it only if hardware shows our native code diverging |

Conclusion carried over from 3D-SHIM 10: this table is a cost *if* the IP files are vendored. Today they are not, and the interface above does not depend on them; a kernel-client BO API and a ring struct with these names are the two decisions that keep the door open.

## 7. Security model

### 7.1 What a client can reach [P]

* Its **own BOs** (CPU view in its own team; GPU view at VAs it chose in its own VM).
* BOs and fences **imported by token** (`share_id` is a 64-bit random capability, section 3.3). Anyone who learns a token can import; document it, do not treat tokens as secrets in logs.
* Its own fences, contexts and queue timelines; waiting on a fence imported by token.
* The engines through **IBs in its own VM**, with its VMID, under the privilege rules the CP firmware enforces for non-kernel IBs [U1].
* Informational queries (`GET_INFO`, `AMDGPU_INFO_*`, one whitelisted register).

### 7.2 What it cannot reach [P, the rules the implementation must enforce]

1. **Kernel memory.** Rings, write-back, IH ring, page tables, firmware staging, TMR, scanout slots, cursor, the DC window, the MMIO BAR, the doorbell BAR are never in a client's VM and never mappable by `BO_MAP`/`IMPORT_AREA`. A client's page tables are written only by the kernel and only with pages of BOs that client holds a handle (or import) for.
2. **Physical addresses.** No ioctl takes a physical address, a PTE value or a raw MC address. `VA_OP` takes a BO handle and an offset; `BO_IMPORT_AREA` takes an area id **of the caller's team** (H3) and resolves it to physical pages itself.
3. **Other clients' VMs/BOs.** VMID separation by hardware; handles are per client; tokens are the only crossing.
4. **Registers.** A client never writes a register. The kernel's own run-time writes are an exact allow-list (6.4 item 3). Display, PSP, SMU, MMHUB registers are not on it.
5. **FB-aperture bypass.** Client jobs never run on VMID 0 and the GFXHUB system aperture (`LOW/HIGH` = the FB range, R5) must not translate for VMID > 0 [U2: the system aperture applying to VMID 0 only is Linux's assumption, `gmc_v11_0`/`gfxhub_v3_0` comments, not tested here].
6. **Stale data.** Freed memory is zero-filled before reuse; clones are nulled before reuse (6.2).

### 7.3 Area cloning rules [P, from H2/H3 and the 3D-PROJECT 3.4 requirement]

* A BO's CPU view is created **in the calling team**, never in another team by id. Two teams that share a BO each call `BO_MAP` on their own handle (from `BO_IMPORT`).
* The user area is **not** `B_CLONEABLE_AREA` by default. `clone_area(area_id)` works for any team that knows the (guessable, global) area id when that flag is set, so it is set only for `GPU3D_BO_SHAREABLE`, which the client asks for knowingly (the BBitmap/app_server step).
* Area import accepts only the caller's own `B_FULL_LOCK`, writable, non-kernel area, re-checked **after** `clone_area` (the team may have resized it, H2), with `lock_memory` held for the BO's life; read-only areas (the commpage clone) are `B_NOT_ALLOWED` (H3).
* Every BO death nulls all clones first (6.2), every `free` hook deletes the client's recorded areas.
* Caps per client: handles, bytes per domain, areas, fences, contexts, in-flight jobs, mapped VA bytes; caps global for wired system memory. All limits are in `gpu3d_info.max_*` or the kernel and return `B_NO_MEMORY`.

**[implemented: `ce04f46`, `9a8911e`, `fc0385f`]** (a) **Cap gap.** The per-client byte caps (50% of the heap, 25% of RAM) are counted over a client's BO **handles** and are given back at `BO_CLOSE`, while a BO that a `VA_OP` mapping still holds stays allocated (section 6.2). A hostile client can therefore create a BO, map it, close the handle and repeat, holding more than its cap, bounded only by 4096 mapping pieces and the global heap and GTT caps. This does not reach other clients' data, but it is a way for one client to exhaust device memory; counting mapped-only BOs against the cap (or against a per-client mapped-byte cap, as the text above lists) is open. **[fixed in `da5bd82`, K2]** The per-client caps now count every BO a client keeps alive: its handles, its VM mappings, its unfinished jobs and its deferred releases, so a map-then-close past the cap is refused (host self-test, box test `cap-map`). Shortcut: if the `malloc` for a charge note fails, that reference stays uncounted. (b) Other caps as built: 64 open files, 4096 BO and 4096 fence handles per client, 64 unfinished jobs per client, 512 page-table pages per team (6.3), 4096 mapping pieces per client, 32768 sync points per client (`G3_CLIENT_POINTS`, `gpu3d_fence.h`). A sync point is one signal the client created: each `SUBMIT` signal and its queue timeline point, each `FENCE_SIGNAL` entry, each `FENCE_TRANSFER`. It counts until the kernel frees it: a completed point still counts while an earlier point of its timeline is pending, or while it is a binary fence's payload, and destroying the handle does not release a pending one. Over the limit `SUBMIT`, `FENCE_SIGNAL` and `FENCE_TRANSFER` return `B_NO_MEMORY` with nothing queued or signalled. Legitimate use stays below 24640: 64 unfinished jobs with 257 points each, plus a payload and a pending transfer for each of 4096 handles. Points outlive a closed client if another client keeps their source pending; while 64 closed clients are in that state, `open` returns `B_NO_MEMORY`. (c) **`fork()` with a mapped BO (known issue, found at step 5; open).** A BO's CPU mapping is a `vm_clone_area` area of the calling team; copying the team's address space on `fork()` meets it. On Haiku hrev60072 and on older RenkuOS builds the `fork` fails in `vm_copy_area`, and before RenkuOS `3d1398d9` the failed `fork` also leaked the child's descriptors (open driver clients, never freed). On current RenkuOS `main` the `fork` succeeds, but the **child's copy of a device mapping is unmapped and reads zeros** (RenkuOS/Source issue #979, filed). Nothing in the driver can fix this. Until #979 is fixed the userland library (`gpu3d_client`) must unmap every BO before `fork` (a `pthread_atfork` prepare handler) and remap afterwards; a forked child must never use its parent's client file (it is `B_BUSY` for `BO_MAP`, section 3.3 (c)). The box test avoids `popen`/`fork` for this reason (`gpu3d_test.c:1531`).

### 7.4 Validation required in SUBMIT [P]

All before enqueue; any failure -> no job, no side effect, `B_BAD_VALUE` unless stated.

1. `length == 80`, `reserved == 0`, `flags` known, `context` owned by the client and not lost (`B_CANCELED` if lost), `engine/ring` exist and are enabled (`B_UNSUPPORTED` if the engine is not up), `3d_state != DEAD` (`B_NOT_ALLOWED`).
2. Counts <= `gpu3d_info.max_chunks/max_bos/max_sync_points`; arrays copied in once; total payload bytes capped (also bounds the ring dwords the frame needs; reject if one job cannot fit an empty ring).
3. Chunk types: only types the engine accepts; **unknown type -> reject, never skip**; duplicates of a singleton type rejected; `flags == 0`.
4. `GPU3D_AMDGPU_CHUNK_IB`: `size` multiple of 16 and `n >= 1`, `n <= MAX_IBS`; each IB: `va` aligned to the IP's `ib_start_alignment`, `size_bytes` multiple of 4 and `0 < size <= 4 MiB`-class cap, `[va, va + size)` canonical, inside the client's usable VA range, **covered by existing mappings with the executable bit** (interval lookup in the VM's mapping tree; early, clean error instead of a GPU fault), flags only `TC_WB_NOT_INVALIDATE | EMIT_MEM_SYNC`. Rejected: `PREEMPT`, `SECURE`, `CE`, `PREAMBLE`, `RESET_GDS_MAX_WAVE_ID`.
5. `USER_FENCE`: BO is the client's (or imported), has a kernel CPU mapping, writable, `offset` 8-aligned and `offset + 8 <= size`.
6. `bos[]`: every handle exists in this client; flags `READ|WRITE` only; duplicates collapsed; each BO has at least one VA mapping in this VM if the engine uses VAs (else `B_BAD_VALUE`).
7. `waits[]`: handle exists; binary with point 0; timeline with point > 0; a point above `last_queued` needs `GPU3D_SYNC_WAIT_FOR_SUBMIT`; binary with no payload and not signaled needs the flag too or is rejected.
8. `signals[]`: handle exists; timeline points strictly above everything already queued on that object; binary point 0. A fence used as both wait and signal in one job is allowed (Vulkan semaphore chain) only if the wait point is below the signal point.
9. `context` priority honoured but never above what `CONTEXT_CREATE` granted.
10. Per-client job-in-flight and per-ring queue depth limits (`NONBLOCK` -> `B_WOULD_BLOCK`).

IB **content** is not validated (L5): a client's IB runs with the client's VMID. The consequences of a malicious IB (a hang, a VM fault, wasted GPU time) are bounded by the timeout and the fault rule of 6.3/6.4; a privileged-register write from an IB is blocked only if the CP firmware blocks it, which must be demonstrated, not assumed (U1, and step 7's hostile-IB test).

**[implemented: `fc0385f`]** Rows 1-8 and 10 are in `gpu3d_submit.c` and `submit()` (row 9 reduces to "only the default context exists"); every row has a negative test in `gpu3d_test submit-neg`. Row 4's "covered by existing mappings with the executable bit" is an interval walk over the client's mapping array (`ib_range`), and an IB that crosses two adjacent executable mappings is accepted. Row 6 additionally requires each listed BO to be mapped in the VM. Row 8: a fence both waited on and signalled in one job is allowed only for a timeline with the wait point below the signal point (a binary fence cannot satisfy that, so it is rejected). IB content is still not validated; the result of the hostile-IB suite that backs this is in section 10, U1.

## 8. Implementation order (small, hardware-testable steps)

Starting point (written at HEAD `c767c9f` plus the then-uncommitted IH work; steps 0-7 are now done, see the Step column): S0-S8 passed; rings and SDMA tests ran once at load and the engines were then halted (R2, superseded by step 3); IH ring 0 + MSI + EOP/SDMA-trap interrupts were being implemented (phase 3.2, now `46f8f53`). Each step names new files, the exit test and what it must not break. "Self-test" = `tests/host_selftest.c` on the build host (portable C, as `gfx_ring.c` already is); "box" = the Haiku test machine. Keep every portable piece (allocator, fence timeline, VA interval tree, page-table encoder, SUBMIT validator) in `src/kernel/gpu3d_*.c` compiled by `tools/check_build.sh` into the host self-test, as `gfx_ring.c` is today.

| Step | Work | Exit test |
|---|---|---|
| **0** (done, `46f8f53`) | IH ring 0, MSI, EOP and SDMA-trap sources; `host_ih_wr32` pattern. | `ih` dev command: EOP counted by an S7 `RELEASE_MEM(INT_SEL 2)` job, no storm, clean unload. (Prerequisite for step 6; not this document's work.) |
| **1** (done, `d54d7ee`) | Headers `include/gpu3d.h`, `gpu3d_amdgpu.h`; `_Static_assert` sizes; opcode-range check; host self-test includes them for x86_64. No kernel behaviour. | Self-test: sizes, no overlap with `rdcn_ioctl.h` ops, all opcodes distinct. `check_build.sh` builds the add-on with the headers. |
| **2** (done, `d54d7ee`; unknown ioctl is seen as `ENOTTY` in userland) | 3D device node `gpu/radeon_dcn_<bdf>`, per-open client object (not a sentinel), `GET_INFO`, `CLIENT_INIT`, `free`-hook teardown, caps. Published only if `gfx_bringup` passed. No GPU access. A tiny userland tool `gpu3d_test info`. | On the box: `gpu3d_test info` prints the 128-byte info; 10 000 open/init/close cycles leave `listarea` and `ps` unchanged; a second concurrent client works; unknown ioctl returns `B_DEV_INVALID_IOCTL`; the 2D display and `selftest` are unaffected. |
| **3** (done, `d54d7ee`; run-time write path is `host_run_wr32` with per-class allow-lists, not `host_gfx_wr32`) | Engine persistence: after S8 leave CP unhalted, ring 0 live, SDMA queue 0 live (today `cp_halt` and `sdma_enable(false)` run, `gfx.c:356-368`); new `gpu3d_ring.c` with `ring_emit/commit`, 64-bit `RELEASE_MEM`, write-back sequence, bounded poll; a **runtime write-gate path** `host_gfx_wr32` with an exact list (CP_RB0_WPTR/HI only at this step). Halt in `uninit_driver`. | Kernel self-test thread: 100 000 `WRITE_DATA`-IB + fence jobs back to back, seq strictly increasing, last value matches, `CP_STAT` idle, GCVM fault status 0, display never glitches (run `modeset 0 ...` concurrently); unload/reload clean. |
| **4** (done, `ce04f46`) | Fence objects (`gpu3d_fence.c`, portable): timeline + binary, waiter nodes, `FENCE_*` ioctls, completion from the IH EOP handler with the 1 ms polling fallback. | Self-test: semantics table (out-of-order completion exposes the contiguous prefix, binary replace/capture, transfer, wait-before-submit, monotonic signal rejection). Box: `gpu3d_test fence`: CPU signal/wait any/all with measured timeouts (`B_TIMED_OUT` within 5% of request), 1000 waiter threads, export/import by token across two teams, destroy-with-waiters returns, no leak. |
| **5** (done, `ce04f46`) | BO manager: 3D heap allocator (page-granular), GTT BOs, `BO_CREATE/CLOSE/MAP/UNMAP/QUERY/CPU_ACCESS/IMPORT_AREA`, zero fill, per-team areas, **deferred release with null-area clones**, share table, `BO_EXPORT/IMPORT`. Jobs use VMID 0 / FB addresses for now. | Self-test: allocator fuzz (alloc/free random sizes, no overlap, no leak, contiguous preference). Box: client allocates a device BO, maps it, a kernel-built `WRITE_DATA` job (VMID 0, the BO's MC address) writes `0xDEADBEEF`, client reads it; close the BO then touch the stale mapping from a second thread: must fault (null area), not read; a second client allocating the same pages reads only zeros; export in client A, import in client B (different team), both see the data. |
| **6** (done, `9a8911e`) | Per-client VM: `GCVM_CONTEXT1..15` programming (extend gate list), VMID manager, 4-level page-table encoder (portable) + pool, `VA_OP`, ring-emitted PT bind + invalidate handshake, per-VMID `SH_MEM_CONFIG/BASES`, `IH_VMID_LUT`, VM-fault IH handler + status decode, `FAULT` marks the client. | Self-test: page-table encoder vs hand-computed PDE/PTE vectors (bit layouts L1) and a software walker. Box, kernel-built jobs in a synthetic VM: map a VRAM BO at VA X and a GTT BO at VA Y, an IB at X writes a pattern through Y; verify; **isolation**: two clients map different BOs at the same VA and each reads only its own data; **fault**: write to an unmapped VA, the status names the right client/VMID/address, the engine still runs the next job. |
| **7** (done, `fc0385f`) | `GPU3D_SUBMIT` for engine GFX ring 0: validator (portable), job queue, scheduler thread, wait/signal points, user fence, BO-liveness, 2 s timer (no recovery yet: a timeout only marks `LOST`). **Hostile-IB suite** (below). | The milestone test, part 1: a userland `gpu3d_test submit` allocates a BO, maps it at a VA, builds an IB with one `WRITE_DATA` to another BO, `SUBMIT`s with a signal point, `FENCE_WAIT`s on it, reads the pattern. Negative: every row of 7.4 has a test; the 100 000-job loop through the ioctl. Hostile IB (priority: run first on a scratch boot): user IB with `SET_UCONFIG_REG` to a privileged register, `WRITE_DATA` with `DST_SEL` register, `COPY_DATA`/`DMA_DATA` from an unmapped/kernel VA, an IB that jumps outside its mapping, an infinite `WAIT_REG_MEM`: must not change any register outside the context, not reach VMID-0 memory, only fault/hang. **If a privileged write succeeds, stop: the model needs IB parsing and this plan is wrong (U1).** |
| **8** (done, `da5bd82`) | Milestone complete: step 7 plus signal/wait chains between two contexts and two clients, `chunk_count = 0` dependency jobs, user fence chunk, `BO_WAIT_IDLE`, per-client limits, bigger gfx ring if needed. | **"A userland test client allocates a BO, submits a `WRITE_DATA` IB through the ioctl and waits on the fence"**, repeated from 8 concurrent clients for an hour with the display running (`modeset` cycles), no GCVM fault, no leak, `listarea` stable. |
| **9** (done, `5760c99`; the hang matrix, kill -9 and L3 passed; L2 not built, see 6.4) | Hang and fault policy: L1 recovery, innocent/guilty, `CONTEXT_QUERY_STATE`, `AMDGPU_INFO_GPUVM_FAULT`, client-exit-with-jobs-in-flight. | Injected hang (infinite `WAIT_REG_MEM` IB) -> within 2 s the context is `LOST|GUILTY`, a second client's later jobs still complete, a client with an unrelated emitted job gets `INNOCENT`, display stays up; repeat 50 times; kill -9 a client mid-job: no leak, engine alive. L2/L3 tested separately on a scratch boot. |
| **10** (done, `adbaa18`; see 6.4) | SDMA engine in the same model (`SDMA_OP_FENCE/TRAP`, IB through the ring, VM flush via SDMA packets), `GPU3D_ENGINE_DMA`. | Copy-BO-to-BO test through `SUBMIT` on engine DMA with a fence wait; GFX and SDMA jobs interleaved from one client. |
| **11** (done: kernel half `af2ab75`, see 4.3; Mesa stage A `8bcc119`) | Mesa `ac_drm_*` Haiku backend stage A: `ac_haiku_*.c` implementing the 59 functions of 4.2 (stubs where listed), the VA manager, the `util_sync_provider`, the `amdgpu.h` shim header; test harness links Mesa's `ac_gpu_info.c` and prints `radeon_info`. | `ac_query_gpu_info` succeeds: family GC 11.0.1, 12 CUs, VRAM/GTT sizes, `gb_addr_cfg` equals `GB_ADDR_CONFIG`, FW versions equal the loaded firmware's headers; `vulkaninfo`-style enumeration via a minimal RADV Haiku enumerator (D10). |
| **12** (done, `297ddec`..`614e4d6`) | Stage B: RADV winsys on the backend; the patches of 4.4; `vkcube`-class triangle with `VK_RENKU_surface` copy presentation; `SH_MEM_*` per VMID, clear-state, golden registers verified under real draws. | Exit of 3D-PROJECT 3.5 (a Vulkan triangle through RADV); then compute (step 13) and presentation steps 2-3 as separate work. |
| **13** (C0-C6 done, see below; C7 MES not planned) | Compute queue: a kernel-managed MEC ME1 pipe 0 queue 0 ring by register-loaded HQD, CPU wptr kick, no doorbell and no MES (plan: [3D-STEP13-PLAN.md](3D-STEP13-PLAN.md)); `GPU3D_ENGINE_COMPUTE`; RADV compute queue family. MES, doorbells and presentation steps 2-3 are not done. | C0-C6 of the plan on haiku780, see the step 13 entries below. |

**What steps 4-7 changed against the table [implemented].**

* **Step 4 (`ce04f46`).** Done as written. The 1000-waiter and timeout-accuracy tests ran on haiku780 (within 0.06%); EOP-retired GPU jobs, export/import across two teams. Destroy-with-waiters "returns" only in the sense that the destroying call returns; the waiters sleep to their timeout (3.3 Fences (a)). The exit test's "no leak" is the `g3_live` counter of the `gpu3d` dev command.
* **Step 5 (`ce04f46`).** Done with the shortcuts of 3.3 (contiguous device BOs, whole-BO `BO_MAP`, no `SHAREABLE` import-area BO, tokens hold no reference, always-WC device mappings). Box results: a device BO written by a GPU job (VMID 0, FB MC address, the `gpu3d-bo` dev command) and read by the client, a stale mapping after `BO_CLOSE` faults (null area), reused pages read zero, a BO shared across two teams. The heap is checked against every 2D/PSP/DMCUB user.
* **Step 6 (`9a8911e`).** Done as written except: `IH_VMID_LUT` not programmed (a fault is attributed through the VMID owner table), the page-table pool uncached, the fault-clear bit pulsed, tables freed only at client exit (6.3). The exit test's "kernel-built jobs in a synthetic VM" are the `gpu3d-vm` dev command; the isolation (two clients, same VA) and fault attribution cases passed.
* **Step 7 (`fc0385f`).** Done; the text's "a timeout only marks `LOST`" became a quarantine with zombie clients (6.4), and the hostile-IB suite added a per-job register restore (6.3). Exit tests: milestone part 1, 100000 jobs through `SUBMIT` at 20 us/job, the hostile suite (`gpu3d_test hostile`, `hostile-submit`; 23 cases at `gpu3d_test.c:1596-1623`), `bank-carry`, `hang`. The 8-client one-hour soak ran at step 8.

* **Step 8 (`da5bd82`).** Done (contexts, `BO_WAIT_IDLE`, the K2 cap fix; deviations in 3.3 Client, Contexts and 7.3 (a)). Ring size stays 8 KiB (D14). Exit test, haiku780: `gpu3d_test soak 3600 8 8`, 8 `load_image` client teams at depth 8 for 3601 s during 237 modeset cycles. 158,622,776 jobs (44,049/s), errors 0, max latency 26,361 us, no GCVM fault, no object or heap leak, the retrace poller missed 0 in every window. Findings: (a) the driver report buffer is 512 KiB and stops taking lines when full, so a long run must send `clear`; (b) the scheduler thread uses about one full core under load, because `sSchedSem` is released more often than it is taken (not fixed); (c) `FENCE_WAIT` and `SUBMIT` occasionally return `B_INTERRUPTED`, cause unknown, and userland retries as 3.1 says.

* **Step 10 (`adbaa18`).** Done as written for the engine and its reset (6.4), with user DMA gated off by default because of the U1 result below (turned on by default at D15, `620ed6c`, below). The exit test's copy-BO-to-BO and interleaved GFX/DMA jobs are `gpu3d_test dma` and `dma-xeng` (`gpu3d_test.c:3438`, `:3536`), run with `gpu3d_user_dma` true (now the default); `dma-hang` is the SDMA hang matrix, `dma-hostile` the U1 suite.
* **Step 11, kernel half (`af2ab75`).** `GPU3D_AMDGPU_INFO` as in the note after 4.3. Exit-test parts met on the kernel side: family GC 11.0.1, 12 CUs, VRAM/GTT sizes, `gb_addr_cfg` 0x242 equals `GB_ADDR_CONFIG`, FW versions from the loaded headers, compared with Mesa's recorded Phoenix answer. Not yet done at that commit: the Mesa half, below.
* **Step 11, Mesa stage A (`8bcc119`).** Done: the Haiku `ac_drm_*` backend (`mesa/files/src/amd/common/haiku/`: device and client sharing, `AMDGPU_INFO` queries, BOs, the libdrm-style VA manager, contexts and `SUBMIT` chunk translation, a `util_sync_provider` over the gpu3d fences) rebuilt on a Mesa 26.3.1 tree by `mesa/apply.sh`. `ac_info_probe` (`radeon_info` against the kernel and firmware, seam smoke, negatives, 10000 init cycles) builds natively on haiku780 and **passes**; with `620ed6c` it also checks the SDMA queue count that `engine_mask` implies (SDMA 1). B0 (`libvulkan_radeon.so`) compiles except three objects, which are stage B work (plan rows 20, 27, 28: `radv_physical_device.c`, `radv_amdgpu_bo.c`, `radv_amdgpu_cs.c`). Native builds on haiku780 must use `ninja -j4`. Known gaps of the backend as built: (a) **errno sign.** The backend returned Haiku's negative errno values where Mesa expects positive; the user decided on 2026-12-05 to build Mesa with Haiku's `B_USE_POSITIVE_POSIX_ERRORS` (done in step 12 B0); (b) `-ENOMEM` equals `INT_MIN` in that convention and overflows where Mesa negates it; (c) `GPU3D_AMDGPU_BO_METADATA` is still `B_UNSUPPORTED` in the kernel; (d) at most 256 BOs per `SUBMIT`; (e) syncobjs are typed on first use (see 3.3 Fences); (f) Mesa advertises `has_userptr` while `create_bo_from_user_mem` returns `ENOSYS`; (g) `ac_drm_bo_va_op` is a stub.
* **Step 11 follow-up (`bbfccec`).** `DEV_INFO` clocks and memory type now follow Linux (see the note after 4.3 and U8): engine and memory clocks from the PMFW DPM table, `vram_type` and `vram_bit_width` from the VBIOS. haiku780: GFX 800-2799 MHz, memory 1000-2800 MHz, DDR5 128-bit; `ac_info_probe` PASS. Package 0.3.0-15.
* **D15 (`620ed6c`, decided 2026-12-05).** The VM_INVALIDATION exposure is accepted as Linux has it; `gpu3d_user_dma` now defaults true. haiku780 (0.3.0-16): `ac_info_probe` PASS with SDMA 1; `gpu3d_test dma`, `dma-xeng`, `dma-hang` and `dma-hostile` PASS (`dma-hostile` now treats the U1 `VM_INVALIDATION` case as accepted, it must still retire; the `SRBM_WRITE` privileged-write cases must still fail and stop). A 720 s mixed GFX+SDMA soak: 29.6M jobs, 0 errors, 0 timeouts, 0 resets, 0 VM faults, driver counters back to baseline. **The soak's system-wide kernel-area and semaphore growth check reported FAIL in both runs** because of unrelated system activity (areas fell in a 120 s rerun; HaikuDepot started mid-run); that check is flaky and needs fixing, it is not recorded as a pass. **Unexplained resets:** haiku780 reset spontaneously twice on 2026-12-05, once during a `-j16` Mesa build and once about 11 minutes into the first D15 soak, with no KDL or panic in syslog; the rerun soak completed. The cause is unknown; the user suspects a RenkuOS kernel bug. This is why native Mesa builds use `-j4`.

* **Step 12, Mesa stage B (B0-B5, `297ddec`, `086469b`, `fd2783a`, `ad417c2`, `614e4d6`) and the SDMA sign-extension fix (`0a89989`).** RADV runs on the 780M through the gpu3d interface. Patch series: 0001/0002 are RenkuOS patches 6 and 7 verbatim (`VK_RENKU_surface` and its WSI back end, RenkuOSPorts `f9764475`), 0003-0007 are ours (Haiku platform built with `B_USE_POSITIVE_POSIX_ERRORS` and `libposix_error_mapper`, as the user decided on 2026-12-05; physical devices from `/dev/gpu/radeon_dcn_*`; the amdgpu winsys; RGP/SQTT finish only when initialised, since a zeroed mutex is not unlocked on Haiku), 0008 makes RADV offer the renku surface. Extensions switched off on Haiku: fd/dma-buf external memory, semaphore and fence, `map_memory_placed`, `physical_device_drm`, `external_memory_host` (`has_userptr` false); sparse is left on and PRT is untested in the kernel. B0: `libvulkan_radeon.so` links, `radv_icd_smoke` lists "AMD Radeon 780M Graphics (RADV PHOENIX)". B1+B2 (`radv_submit_test`, through the HaikuPorts Vulkan loader): device creation, `vkCmdFillBuffer`/`vkCmdCopyBuffer` with a fence, a binary and a timeline semaphore, an empty submit and the idle waits; on GFX11 these are ACO compute shaders, the first real shaders on this GPU, and the forced CP DMA path passes too. B3 (`radv_draw_test`): the first graphics pipeline, a pixel-exact triangle, 150,000 iterations and 50 device create/destroy launches, 0 failures. B4 (`radv_present_test`): a rotating triangle in a BWindow through `VK_RENKU_surface`; the app dlopen()s the ICD because neither Haiku's nor RenkuOS's repositories have a loader with `VK_RENKU_surface` (HaikuPorts `vulkan_loader` 1.4.367 lacks it; RenkuOSPorts has a 1.4.369 loader patchset that is not packaged); FIFO 65 s at 59.7 fps (60.0 steady), IMMEDIATE 6340 fps, 2% of a core. B5: 600 s FIFO with the SDMA blit, 35,991 frames at 60.0 fps, 2% of a core, and 600 s IMMEDIATE (5,582 presents/s) with 181 concurrent `radv_draw_test` runs (0 failed); driver counters back to baseline, 0 new timeouts, resets or VM faults, retrace poller 0 missed, app areas flat; kernel area growth by name is only "cached kstack". SDMA fix (`0a89989`): `ib_range` hands the rings a 48-bit IB VA; GFX accepts it, but SDMA 6.0 needs addresses at or above `0x800000000000` sign-extended (`amdgpu_gmc_sign_extend`) and otherwise stalls inside the IB (`SDMA0_STATUS` idle with `INSIDE_IB`, no VM fault) until the 2 s timeout. RADV places its SDMA IBs in the high range, so its WSI image-to-buffer blit hung every time (B4 needed `RADV_DEBUG=nodma`); `gpu3d_test` had used low VAs only. `sdma_ib` (`gfx_ring.c`) now sign-extends from bit 47 and the host selftest covers a high VA; `RADV_DEBUG=nodma` is no longer needed (0.3.0-17: `radv_present_test 60 fifo` 3600 frames at 60.0 fps, no hang lines; submit, draw, probe, dma, dma-xeng, dma-hang, dma-hostile and a 5 min soak PASS). The test box moved to RenkuOS hrev60072+1986 on 2026-12-05 (the target OS); a reinstall resets system packages including `radeon_dcn_firmware` (`/home` and driver settings survive), and a pkgman transaction once dropped a manually installed `radeon_dcn` hpkg from `activated-packages` (move it out and back in). Driver package 0.3.0-17. Open items after step 12: RADV's `radv_create_cmd_buffer` error path crashes when command-stream creation fails (an upstream bug, not patched); the kernel's per-client handle lookup slows near `MAX_HANDLES` 4096 (suspected: the lowest-free-slot scan at `gpu3d_dev.c:90` and `:322`); the soak leak check must exclude "cached kstack" kernel areas (thread churn), which with other system noise explains the earlier system-wide growth FAILs; the retrace poller's per-edge spread is wider under GPU load (12.8-20.6 ms against 16.4-16.8 ms idle, 0 missed) and was not investigated; there is no `gpu3d_test` hardware case for a high-VA SDMA IB; dependency-job ordering is not proven on a single ring; the compute queue (family 1) and multiple queues, depth, blend, MSAA, vertex buffers and descriptors are untested; the SMU DPM-feature check is still skipped. Next: step 13 (compute queue, MES, doorbells); the compute queue is done, see the step 13 entries below.
* **Small fixes after step 12 (`9574ce2`, 0.3.0-18).** (a) Handle creation scanned the table from slot 0 (O(n) near 4096 handles): a two-level bitmap (`g3_slots`, `gpu3d_heap.c`) gives the same lowest-free handle in O(1); `gpu3d_test handles` times it: fence create 0.38 -> 1.09 us per call before, flat 0.27-0.30 us after. The per-client VA-map list is still O(n). (b) The `gpu3d_test soak` leak check compares driver areas and semaphores (`gpu3d*`, `radeon_dcn*`) by name against the baseline taken before the children; other kernel areas are compared without the kstack and file caches; other semaphores and teams are informational. A clean 120 s soak passes, a simulated BO leak fails. (c) Mesa patch 0009: `radv_create_cmd_buffer` initialises the lists its destroy walks before anything can fail (it crashed at the 4095th leaked command buffer, now `VK_ERROR_OUT_OF_DEVICE_MEMORY`); this closes the step 12 open items for the cmd-buffer crash and the handle slowdown. haiku780 0.3.0-18: dma, dma-hang 3, soak 120, `ac_info_probe`, `radv_submit`, `radv_draw` 100, `radv_present` 30 fifo PASS.
* **Step 13 C0/C1 (`ee84c0d`, 0.3.0-19).** C0 `cmp-survey` (read only): BAR2 is the 2 MiB doorbell BAR with the aperture off; MES is halted and was never started by the PSP autoload; MEC ME1 runs (F32); all 16 ME1 HQDs are at reset defaults. C1 `cmp-ring`: an HQD on ME1 pipe 0 queue 0 loaded as `hqd_load_v11` with the MQD values of `gfx_v11_0_compute_mqd_init`, `DOORBELL_EN` 0, kicked by a CPU `CP_HQD_PQ_WPTR` write (or wptr polling): 100,000 of 100,000 `WRITE_DATA` + `RELEASE_MEM` jobs with the 4-client gfx soak running, 0 GCVM faults. Deactivated with `CP_HQD_ACTIVE` 0, never a dequeue request. New run-time class `RUN_HQD` (`gfx_hqd_runtime_allows`) and `host_run_hqd`: bank select, ops, deselect under `sRunLock` and the emit lock. `cmp-reset`: L1 brings gfx back and the HQD loads again.
* **Step 13 C2-C4 (`436099f`, 0.3.0-20).** `E_CMP` (MEC ME1 pipe 0 queue 0) is a third engine in the job model: compute-flavoured frames (VM flush on invalidate engine 2, IB with VMID, `RELEASE_MEM` fence + EOP interrupt), brought up after S8 and reloaded by L1; ME1 EOP IVs routed by `ring_id`, 1 ms poll fallback. `SUBMIT`, `CONTEXT_GET_FENCE` and `AMDGPU_INFO` COMPUTE are behind the driver setting `gpu3d_user_compute` (**default false**, D19). Gfx and compute are one CP reset group (D20): GUILTY / INNOCENT across both rings; a compute ring that does not return is dead alone. Box, compute on: `gpu3d-cmp 100000`, `cmp`, `cmp-xeng 1000`, `cmp-hang` 5/5, soak 300 with DMA + COMPUTE (12.2M jobs, 0 errors), regressions and RADV tests PASS; RADV exposes a compute family. At that commit compute frames skipped the VMID restore IB because of a supposed MEC refusal; see C5.
* **Step 13 C5 (`c9881a6`, 0.3.0-21).** **The C4 "MEC refuses the restore IB" was a misdiagnosis:** `CP_HQD_ERROR` 0x10 is `SUA_ERROR` from the restore IB address with bit 47 set and not sign-extended; the MEC, like SDMA 6.0, needs the canonical form. `cmp_va` sign-extends every compute IB VA and compute frames run the per-VMID restore IB again (`cmp-bank-carry`: a compute-only client no longer inherits a gfx client's `SH_MEM_*` values). New tests: `gpu3d_test cmp-hostile` (47 cases, STOP rule), `cmp-bank-carry`, `cmp-hang-kill`, `cmp-inject`, `hang-kill3`, `hang-kill-gd`. D19 result: a nested `INDIRECT_BUFFER` in a user compute IB runs with the packet's PRIV bit and VMID 0 (case 40 wrote `GCVM_CONTEXT15_PAGE_TABLE_BASE`; case 12 wrote the FB at VMID 0), so `gpu3d_user_compute` stays off (U1, below).
* **Step 13 D19 compute IB check (`a06188f`, 0.3.0-22).** User decision D19: user compute only with a kernel IB check. On a compute `SUBMIT` each IB and its chains are copied once from the BO's kernel view (`bo_lock`), the chains are flattened and the copy is scanned (`g3s_scan`, `gpu3d_submit.c`). Refused with `B_NOT_ALLOWED`: nested IBs (IB2, IB_CONST, IB_PRIV), chains with PRIV or a VMID, `PRED_EXEC`, `COND_EXEC` skips off packet boundaries, `DMA_DATA` with a register source or destination, and `COPY_DATA` / `WAIT_REG_MEM` reads outside the SH / context / user-config windows. The MEC runs the checked copy from a per-client 1 MiB shadow mapped read/exec at a reserved VA (no client CPU or GPU write: TOCTOU closed). **Gfx is not scanned:** on haiku780 the gfx PFP/ME ran nested IBs at the job's VMID and refused PRIV (`cmp-hostile-gfx` cases 12, 40, 45). haiku780, compute on: `cmp-hostile` 0-45 ok (12, 13, 14, 22, 40-43, 45 refused), `cmp-ib` rewrite-after-submit runs the checked copy, regressions and RADV PASS. SUBMIT of a 16 KiB system-BO IB 7.9 -> 14.8 us. Compute stays off by default (user decision 2026-12-05).
* **Two fixes (`de7bdba`, 0.3.0-23).** (a) A user compute IB's faulting `RELEASE_MEM` retires its job but leaves the HQD stopped (`CP_HQD_ERROR` 0x80000, `TC_UTCL1`); the next compute job, any client's, hung 2 s and was blamed. `CP_HQD_ERROR` is now read after compute retirements or VM faults, before any compute emission; an error is an L1, blaming the job the HQD stopped in (its VMID faulted) or after. `cmp-hostile` 9-10 20/20, the next client's job runs at once and is not blamed; cases 4-8 recover in about 106 ms instead of 2 s. The gfx ring does not stop on such faults. (b) A CP soft reset under an SDMA0 job in flight wedged SDMA0 (its own reset then did not take: no `TH0_RESET`, ring fetch stalled; `SDMA0_FREEZE` is not host-writable here), so killing a client hung on gfx and DMA left DMA dead (the pre-existing finding of C5). When SDMA0 has a job in flight it now joins the CP reset, reset first. `hang-kill-gd` and `hang-kill3` 10/10 each, DMA alive after. haiku780 0.3.0-23: regressions, full `cmp-hostile`, soak 300 8 8 3, RADV PASS.
* **Step 13 C6 (`122594b`, 0.3.0-23).** RADV uses queue family 1. `radv_compute_test` (mesa/README.md) runs real compute shaders on the compute queue: dispatch by gid, prefix sum and reduction, copy + transform, push constants with four bindings, 64 dispatches with barriers, indirect dispatch (host- and GPU-written), a timeline semaphore between graphics and compute both ways, and fill/copy/update on the compute queue, all checked on the CPU. RADV's compute traffic passes the D19 check unrefused except jobs over 64 Ki dwords (about 2,840 dispatch + barrier pairs). D19 check cost: about +20 us per submit at 256 dispatches, about +110 us at 2048. Mesa patch 0010: task shaders need a gang submit (GFX + ACE in one CS) the winsys does not offer, and DGC on a compute queue chains into a GPU-written IB that copy-at-submit cannot see, so both are off on Haiku. haiku780 (0.3.0-23, compute on): PASS; a 10-minute async compute soak beside the 60 fps present test, 0 errors, faults or resets. C7 (MES) is not planned. Details: [3D-STEP13-PLAN.md](3D-STEP13-PLAN.md) section 6.1.
* **Known limits and open items after step 13.** (1) The compute IB check costs: SUBMIT of a 16 KiB system-BO IB 7.9 -> 14.8 us; an IB in a device BO is slow because its copy reads write-combined VRAM. (2) DGC and task shaders are off on Haiku while compute is on (patch 0010). (3) The check caps a job at 64 Ki dwords (256 KiB) of flattened IBs (user decision 2026-12-05: keep and document); larger jobs are refused. (4) `COND_WRITE` and `WAIT_REG_MEM64` register reads are not restricted by the check. (5) A MEC `RCIU_PRIV_VIOLATION` stall is not recoverable by L1; the check keeps user streams away from it. (6) Stopped-HQD race: a job emitted between the check of `CP_HQD_ERROR` and the kick is lost as `INNOCENT`. (7) A CP L1 now also resets SDMA0 when it has a job in flight, so innocent DMA work in flight is lost. (8) `hostile-submit` has a harness false positive (the bank restore between cases). (9) The VA-map list is still O(n). (10) Plain `gpu3d_test hostile` uses the dev-command path, without L1: use `hostile-submit` for the hang cases.

**Parallel virtio track [P]** (independent of the amdgpu steps 3-10; shares steps 1, 4 and the Mesa provider): V1 header `gpu3d_virtgpu.h`; V2 3D device module + client + feature negotiation + capset fetch; V3 `CONTEXT_INIT` + blob create + shared-memory region mapping (host `blob=true,hostmem`); V4 async `SUBMIT` with `ring_idx` fences feeding `gpu3d_fence.c`; V5 Mesa `vn_renderer_haiku` (22 functions of 5.2) on the same provider; exit: `vulkaninfo` on Venus in a QEMU guest, then a triangle.

## 9. Decisions that need the user

| # | Decision | Recommendation |
|---|---|---|
| D1 | Header and node naming: `gpu3d.h` / `GPU3D_`, nodes `/dev/gpu/radeon_dcn_<bdf>` and `/dev/gpu/virtio/<id>` (separate from `/dev/graphics`). | accept |
| D2 | Vendor Linux's `amdgpu_drm.h` (MIT) unmodified into `upstream/linux/include/uapi/drm/` and use its `AMDGPU_INFO_*` ids and `drm_amdgpu_info_*` structs for `GPU3D_AMDGPU_INFO`. | accept |
| D3 | VM geometry: Linux's 48-bit / 3 directory levels (4-level walk) vs a smaller space. | Linux's |
| D4 | Cross-client BO identity: random 64-bit `share_id` tokens (not `area_id`, not fds), plus a separate `B_CLONEABLE_AREA` only for `SHAREABLE` BOs. | accept |
| D5 | Sync model: kernel timeline + binary object, **no sync_file/fd**; consequently patch RADV's zero-IB path and the DRM-node enumeration (4.4), and defer external-memory/semaphore handles (dma-buf, opaque fd) on Vulkan. | accept; confirm external memory/semaphore export is not needed for the first milestone |
| D6 | User fence written by the kernel from the CPU at job retirement (vs Linux's GPU write). | CPU write first; revisit if RADV's polling shows latency |
| D7 | 3D heap = `[256 MiB, vramSize - 128 MiB)`, page-granular, no eviction, no overcommit; per-client caps 50%/25%. | accept; check the 2D roadmap does not need more of low VRAM |
| D8 | Recovery policy v1: per-ring CP soft reset, contexts with emitted jobs become `LOST`, no re-emit; **never** a PSP mode-1 reset; SMU mode-2 only as a tested L2; permanent `DEAD` state is acceptable. | accept; requires hardware sessions with injected hangs |
| D9 | First milestone is gfx ring 0 only (register path, no MES, no compute, no doorbells); compute queue and MES are step 13. | accept |
| D10 | Mesa patch scope: RADV gets a Haiku physical-device enumerator and several winsys patches beyond the `ac_drm_*` seam (4.4); the "native winsys at the seam" decision does not by itself remove the DRM-node assumptions in RADV proper. | accept, with the corrected size estimate; or fund an "emulated DRM node" shim instead |
| D11 | Run-time register writes use per-class allow-lists (`host_gfx_wr32` like `host_ih_wr32`), not the global `gHost.gate`. | accept |
| D12 | All 15 VMIDs to graphics (no KFD). | accept |
| D13 | When the 3D node is published: `gfx_bringup` true and S0-S8 passed, later a `3d` setting (3D-PROJECT 3.6). Also: who may open it (Haiku devfs has no per-user policy here; the model protects clients from each other, not from root). | accept |
| D14 | gfx ring size: 8 KiB now, 64 KiB when step 8 shows it full. | accept |
| D15 | User SDMA IBs can run `VM_INVALIDATION` on any engine and VMID (U1, `adbaa18`): accept that and ship `gpu3d_user_dma` on, parse DMA IBs in the kernel, or find a hardware control. Status: **decided 2026-12-05, implemented (`620ed6c`)**: accept the exposure as Linux does; `gpu3d_user_dma` defaults true, false turns it off. | (was: keep user DMA off until IB parsing or a hardware control exists) |
| D16 | Do step 13 now at all? | **Decided: the cheap experiment first** (C0, C1), then go on after it passed. |
| D17 | Path if C1 works: register ring (a), KIQ + doorbell (a2), or MES (b). | **Decided: (a)**, CPU wptr kick, no doorbell (C1 passed, `ee84c0d`); implemented. |
| D18 | Expose compute through `engine_mask` only, or a feature bit. | accepted as recommended: `engine_mask` only; implemented (`436099f`). |
| D19 | Compute privilege policy (U1 for the MEC). | **Decided 2026-12-05:** a kernel IB check is required before user compute can be on (implemented `a06188f`), and `gpu3d_user_compute` stays **off by default**; the 64 Ki-dword per-job IB cap is kept and documented. |
| D20 | Hang recovery scope for compute. | accepted as recommended: whole-CP reset, gfx and compute one group; implemented (`436099f`). |
| D21 | Number of compute queues exposed. | accepted as recommended: 1 (ME1 pipe 0 queue 0); implemented. |
| D22 | Doorbell BAR: map now or later. | accepted as recommended: survey only (C0), aperture not enabled. |

**[implemented]** D15 was decided by the user on 2026-12-05 against the recommendation in this table (accept, not keep off). The recommendations of D1, D3, D4, D5 (no fds; the zero-IB path and the DRM enumeration patches are still future work), D6, D7, D9, D11, D12 and D13 (node published when `gfx_bringup` passed S0-S9) are what steps 1-7 built; D14 is settled at step 8: the ring stays 8 KiB, with 0 emissions refused for ring space or for kernel-job slots across about 240M jobs (the `gpu3d` dev command prints both counters). D7 differs only in that the first 8 MiB of the heap are the page-table pool (6.1). D8 is built only as far as the timer and the quarantine (6.4) plus the L1 reset of step 9. D16-D22 (step 13) are in the rows above and in 3D-STEP13-PLAN.md section 7. D2, D10 and D6's latency question belong to steps 11-12.

## 10. Unverified, open, and corrections

* **U1 (blocking for shipping): gfx half answered (`fc0385f`, haiku780); SDMA half answered (`adbaa18`) with a result that needs a user decision (below).** The question was whether the gfx11 F32 CP firmware (header v1.0 images, 3D-BRINGUP finding 4) rejects privileged register writes and `DST_SEL`-register `WRITE_DATA` from a non-kernel IB in VMID > 0, and that SDMA user IBs cannot write registers. Step 7's hostile-IB suite (`gpu3d_test hostile` / `hostile-submit`, 23 cases at `tools/gpu3d_test/gpu3d_test.c:1596-1623`) ran user IBs of fresh clients in their own VM, by the dev command and through `SUBMIT`, and read the target registers back with the read-only `gfx_survey -r` and all 16 per-VMID banks with `gpu3d-banks`. Result **[implemented: `fc0385f`]**:
  * **Refused by the CP, register unchanged, the job does not retire (it hangs the ring):** privileged writes to the GCVM context registers (`WRITE_DATA`, `COPY_DATA` and `DMA_DATA` forms), the MMHUB (`MMVM_CONTEXT15_*`), the RLC (`RLC_GPM_SCRATCH_ADDR`), the CP ring (`CP_RB1_BASE`), the GDS/GWS/OA per-VMID registers, `SPI_GDBG_PER_VMID_CNTL` and a display register (`DC_DMCU_SCRATCH`). The privileged-register and privileged-instruction CP interrupts (`GRBM_CP` client, sources `0xb8`/`0xb9`) are **not enabled** by this driver, so no interrupt names the refusal: "refused" is **inferred** from the job hanging and the register keeping its value, not observed as a CP fault. The suite's STOP condition (a privileged write took effect, which would mean IB parsing is needed) did not trigger.
  * **Accepted, into the job's own VMID only:** `SH_MEM_CONFIG` and `SH_MEM_BASES` (every other bank unchanged), and the RLC SPM block (`RLC_SPM_*`, which Mesa's `ac_spm` programs from user IBs). The first two would carry a client's value to the next client on that VMID (bank-carry), and `RLC_SPM_MC_CNTL`'s VMID decides which VMID the RLC's SPM DMA writes through (VMID 0 is the FB aperture). Both are neutralised per job by the frame of 6.3/6.4 (the `RLC_SPM_MC_CNTL` write and the restore IB); the `bank-carry` test (`gpu3d_test.c:2504-2509`) has client A's `SUBMIT` write both registers (the job retires and A's VMID bank changes), A exit, client B take the same VMID, and checks that after B's job (which runs the restore IB first) every bank is as it was before A. These two writes are the cases that **retire**; unlike the refused writes they do not hang.
  * **Memory cases** (COPY_DATA/DMA_DATA from an unmapped VA and from the FB MC address of the client's own device BO, a nested IB with VMID 0 in its control word, a chain to an unmapped VA, an infinite `WAIT_REG_MEM`) belong to U2 and 6.4; the infinite wait is the hang the timer and quarantine handle.
  * **SDMA user IBs [implemented: `adbaa18`, haiku780; `gpu3d_test dma-hostile`, `gpu3d_test.c:3868-4021`].** Each case is one IB of a fresh client with the engine's PRIV bit 0 (a user IB):
    * `SRBM_WRITE` to privileged registers is **refused**.
    * `POLL_REGMEM` on `GCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32` **never completes** (the job hangs; the SDMA reset recovers it).
    * `COPY_LINEAR` from unmapped addresses and from the FB MC address gives a **VM fault**.
    * **`POLL_REGMEM` with `SUB_OP` `VM_INVALIDATION` executes** from the user IB: `GCVM_INVALIDATE_ENG6_ACK` went 0 to `0xffff`. The engine number and the VMID mask are the IB's own: it reaches VMID 0 and the driver's engines 0, 1 and 17 as well as its own.
    * **Consequence.** A user SDMA IB can issue TLB invalidations the driver did not ask for, on other clients' VMIDs and on VMID 0 (what such an invalidation can be made to do beyond a spurious flush was not examined). The refusal that held for the CP does not hold here. User DMA was therefore **off unless the driver setting `gpu3d_user_dma` was true** (`adbaa18` to `620ed6c`). Linux has the same exposure (L5: it parses no SDMA IBs). With the setting false (6.4), `SUBMIT` and `CONTEXT_GET_FENCE` on DMA are `B_UNSUPPORTED` and DMA is not in `engine_mask`.
    * **D15 (section 9): decided 2026-12-05, implemented (`620ed6c`).** The user accepted the exposure as Linux does and `gpu3d_user_dma` defaults true; false still turns DMA off. Parsing DMA IBs in the kernel or finding a hardware control remain possible hardening, not planned. `gpu3d_test dma-hostile` now treats the `VM_INVALIDATION` case as accepted (it must still retire); the `SRBM_WRITE` privileged-write cases must still fail and stop. Evidence is in section 8, step 11 / D15.
  * **Compute IBs on the MEC [implemented: `c9881a6`, `a06188f`, `de7bdba`, haiku780; `gpu3d_test cmp-hostile`, 47 cases].** User IBs of fresh clients on the compute ring, through `SUBMIT`. (1) **Nested `INDIRECT_BUFFER` escapes on the MEC:** it runs with the packet's own PRIV bit and VMID 0 (case 40 wrote `GCVM_CONTEXT15_PAGE_TABLE_BASE`; case 12 wrote the FB at VMID 0), while on the gfx CP the same nested IBs are refused (cases 12, 40, 45 of `cmp-hostile-gfx`). (2) `DMA_DATA` to registers wedges the CP. (3) Privileged register reads are possible through `WAIT_REG_MEM`. These are why `gpu3d_user_compute` defaults false (D19) and why the kernel IB check of section 8 (step 13 D19) exists; with it, cases 12, 13, 14, 22, 40-43 and 45 are refused with `B_NOT_ALLOWED` and the rest run. Not covered by the check: `COND_WRITE` and `WAIT_REG_MEM64` register reads (open items of section 8). Shader accesses are still untested.
  * **Still open:** shader (compute-unit) accesses, because no shader has run; **[from `5760c99`: the hung-CP recovery part is answered, see U10; the 11 privileged-write cases that hang the CP (8, 9, 10, 12, 13, 14, 15, 17, 18, 19, 20) now recover without a reboot via L1.]**
* **U2: verified for CP-originated accesses (`fc0385f`).** The system aperture applies to VMID 0 only as far as the CP's own reads and writes from a user IB go: the hostile suite's memory cases (`gpu3d_test.c:1601-1605`) do not reach the FB aperture or VMID 0 memory from VMID > 0. Not tested for shader accesses.
* **U3: not exercised.** The flush is emitted by the ring (6.3); the CPU-side `GCVM_CONTEXTn` programming while other VMIDs run (the optimisation of 6.3) is not used.
* **U4: verified** (`46f8f53`, haiku780): `RELEASE_MEM INT_SEL 2` raises the CP EOP interrupt through IH 6.0.1 (MSI vector 62; the SDMA trap too; 0 interrupts/s idle).
* **U5:** `vm_map_physical_memory(_vecs)` into a **user** team with `B_WRITE_COMBINING_MEMORY` (powervr maps cached/uncached aliases; the repository maps kernel areas UC); WC for the kernel heap mapping. API details not read at the Haiku headers. **[implemented: `ce04f46`]** Built the other way round: the kernel maps each device BO write-combined (`map_physical_memory`, `B_WRITE_COMBINING_MEMORY`) and the user team gets a `vm_clone_area` of that area, not a `vm_map_physical_memory_vecs` mapping; the page-table pool is uncached. The functional tests passed on haiku780 (zero fill, GPU write read by the client, null-area faults); that a user clone really carries the WC type is by construction (a clone shares the source area's cache type), not read back.
* **U6:** how many more Mesa files assume a DRM fd (`vk_instance` enumeration, pipe-loader, WSI) beyond those grepped in `src/amd`; the real patch size.
* **U7:** exact `drm_syncobj` timeline semantics (`drm_syncobj.c` not read); the 3.3 rules are the intended behaviour, not a transcription.
* **U8: answered** (`af2ab75`). The `amdgpu_kms.c` dev-info block and `amdgpu_hw_ip_info` were read and each `drm_amdgpu_info_device` field is derived in `dev_info` (`gpu3d_info.c:167-233`) with its Linux source in the comments; `HW_IP_INFO` alignments: GFX/COMPUTE 32 B, DMA 256 B start and 4 B size (`amdgpu_kms.c:497`). **Follow-up `bbfccec`:** clocks from the PMFW DPM table (GFX 800-2799 MHz, memory 1000-2800 MHz; DPM-feature-enabled check skipped), `vram_type`/`vram_bit_width` from the VBIOS (DDR5, 128-bit); `chip_rev` 0xc, `external_rev` 0xd and `high_va_max` 0xffffffffffbf0000 match Linux at the pinned commit (Mesa's recording is another chip, 0x15bf rev 0x04, and an older kernel). Fields not read (0): `pcie_*`, `mall_size`, `cu_ao_*`, `ce_ram_size`. Compared with Mesa's Phoenix answer in the note after 4.3.
* **U9:** libdrm_amdgpu behaviours reimplemented in userland (`amdgpu_vamgr`, `query_sw_info`, `get_marketing_name`); libdrm not read.
* **U10:** CP-only soft reset recovery; SMU `GfxDeviceDriverReset` mode 2. **[implemented: `fc0385f`]** Still open; no reset is attempted, a job that never retires leaves the ring quarantined until reboot (6.4), and the hostile cases that hang the CP (U1) exercise exactly that state. **Answered [`5760c99`, haiku780]:** a CP-only GRBM soft reset recovers this hardware (6.4, L1 as built); it needs neither the HQD dequeue nor `CP_VMID_RESET`. SMU `GfxDeviceDriverReset` mode 2 (L2) is untested because L1 never failed.
* **U11:** whether Haiku `malloc`ed memory can ever be imported as a `B_FULL_LOCK` area for `create_bo_from_user_mem` (probably not; `VK_EXT_external_memory_host` is off in v1).
* **U12:** app_server's behaviour for unknown nodes under `/dev/graphics` (the reason for `/dev/gpu`).
* **U13:** QEMU/virglrenderer host requirements for Venus; the shared-memory capability layout.
* **U14:** AMD-Vi state on target machines (3D-PROJECT 3.1).
* **U15: resolved** (`d54d7ee`): the struct sizes are compile-checked with `_Static_assert` and every hand-computed size was correct. 32-bit userland (`x86_gcc2` hybrid) is not supported by this ABI (64-bit pointers are used, but alignment of `int64` members on 32-bit x86 differs) and is out of scope.
* **U16: resolved** (`9a8911e`): the offsets of `GCVM_CONTEXT1..15` and `GCVM_INVALIDATE_ENG0..16` were taken from the generated headers (`gc_11_0_0_offset.h`) before step 6 was coded and agree with the ones derived from the context 0 / engine 17 offsets and Linux's distances (context n at `+ 4` bytes for CNTL and `+ 8` for the LO/HI pairs, engine k at `+ 4` for REQ/ACK, `gfx_ring.h:54-65`); the per-VMID programming and the invalidate handshake work on haiku780.
* **K1 (open, not ours: Haiku/RenkuOS): `fork()` with a mapped BO** (found at step 5, `ce04f46`). Fails on Haiku hrev60072 and older RenkuOS (and the failed `fork` leaked the child's descriptors before RenkuOS `3d1398d9`); on current RenkuOS `main` it succeeds but the child's copy of a device mapping is unmapped and reads zeros (RenkuOS/Source issue #979, filed). The userland library must unmap BOs before `fork` (`pthread_atfork`) until #979 is fixed. Details in 7.3.
* **K2 (fixed, ours, `da5bd82`): cap accounting after `BO_CLOSE` of a mapped BO** (7.3 (a)). The caps now count handles, VM mappings, unfinished jobs and deferred releases.
* **Corrections to earlier notes in this repository:** (a) 3D-PRIOR-ART section 5 says `ac_linux_drm.h` declares "about 70" functions and that the RADV winsys makes "zero direct `amdgpu_*` libdrm or `drmIoctl` calls": it declares 59, and `radv_amdgpu_bo.c:743` is a direct `drm_ioctl_write_read` (M1, M4); RADV proper is DRM-node based. (b) 3D-PRIOR-ART 6.1 describes RenkuOS `5ff8207d` and Mesa `3cab3758`; this document read RenkuOS `2c4d2555` and Mesa `fa5a7cc1`. The virtio findings were re-checked against the newer RenkuOS commit and hold (H5, H6). (c) 3D-PRIOR-ART 7.5 lists `BO_EXPORT` as returning "a cloneable area id"; this document uses tokens (D4) because an area id is global and guessable and identifies a *mapping*, not the BO object that the GPU side needs.
* **Not checked at all:** MES and doorbell use (step 13 built the compute queue without them, C7 not planned), power gating and GFXOFF interactions with a long-running client (3D-BRINGUP 8), multi-GPU, 32-bit clients, presentation steps 2-3 beyond the `SHAREABLE` hook.
