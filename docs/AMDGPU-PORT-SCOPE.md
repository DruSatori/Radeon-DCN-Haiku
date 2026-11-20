# amdgpu on Haiku for Radeon 780M (Phoenix3 / Hawk Point, PCI 1002:1900 rev c4): scoping

Pass 1 is 2D/display only. 3D is secondary and far lower priority.

Sources:
- `notes-amdgpu-phoenix.md` (called "A" below)
- `notes-nvidia-haiku.md` (called "N" below)

Both are in the scratchpad directory. Section numbers (A1..A6, N1..N6) refer to sections of those notes.
Marks: **V** = verified in source or URL. **I** = inference.

## 1. Summary

**Verdict.** A 2D/display-only amdgpu port for Phoenix is feasible and can be MIT-licensed. The display core (DC for DCN 3.14, plus DMUB) is OS-agnostic. The full 3D port is a separate and much larger project. (V for the architecture facts, I for feasibility.) Caveat: the MIT result holds only after excluding `dc_memory_pool.[ch]` (AMD proprietary licence) and stubbing the CACP backlight path (`dmub_abm_cacp.[ch]`, no licence grant); see section 5. Delivery decision (user, 2026-11-20): the driver ships as a separate package from its own repo. It is not in the Haiku tree for now; merging into Haiku is a later, separate decision once it is stable and long-term viable. The MIT goal and the licence gate stay, because they govern any eventual upstreaming (section 5).

**Recommended architecture (I).**
- One Haiku kernel add-on hosts the amdgpu bring-up blocks: soc21, nbio_v7_7, hdp_v5_2, gmc_v11, ih_v6_0, psp_v13_0_4. It also hosts DC, driven directly by a small "dm-lite" layer instead of amdgpu_dm and DRM KMS.
- A minimal Linux-API shim sits underneath it, written for amdgpu only. It is not a full linuxkpi.
- An `amdgpu_bo` substitute replaces TTM.
- A Haiku accelerant talks to the add-on over devfs ioctls.

**Effort (I, A6).**

| Part | Lines |
|---|---|
| Shim | 15-25k |
| amdgpu patches | 5-10k |
| Accelerant and glue | 5-10k |

3D adds roughly 2-3x on top.

**Size of what gets compiled (V, A1).** Tier (a) is about 400k lines as an upper bound, or about 270k lean. Generated register headers are counted separately.

**Top 3 risks.**
1. **Bring-up unknowns on real hardware.** The IP versions are now resolved (V hardware, section 6). PSP, TMR, DMUB and GART ordering must still be proven on the 780M. Skipping GFX with `ip_block_mask` is untested.
2. **Kernel FPU.** DML calls `DC_FP_START` about 120 times (A3 counted 116 in 34 files within `display/dc`; the coordinator's grep over all of `amd/display` found 121 non-#define uses) (V). Haiku needs kernel SSE/FPU context save, and I could not verify it exists.
3. **Rebase cost and DMA.** DC tracks Linux (7.4-rc3 here). FreeBSD (minor 61) and OpenBSD (minor 64) lag it. Every upgrade is a re-port. The nvidia-haiku DMA path also assumes bus == physical with no IOMMU, which is unsolved for AMD-Vi (V, N3).

## 2. Key finding: nvidia-haiku does not transfer as an interface

**Why.**
- nvidia-haiku's shim implements NVIDIA's own OS-interface layer: `os-interface.h` (264 lines) and the `nv_*` hooks. It is not a Linux KPI emulation. (V, N2.)
- It defines about 137 `os_*`/`nv_*` functions in `os-haiku.cpp`, plus about 46 `nvkms_*` functions.
- amdgpu has no equivalent layer. It calls Linux, DRM and TTM APIs directly.
- NVIDIA's RM and NVKMS are self-contained cores. The equivalent for amdgpu is DC plus the PSP/DMUB bring-up, and that has to be hosted by a purpose-built Linux-API shim. (I.)

**What does transfer.** These are Haiku-side primitives, about 1.5-2.5k lines of plumbing (I, N inferences). All ratings are from N3.

| Piece | Rating |
|---|---|
| PCI enumeration and BARs (`Device.cpp:19-110`; change vendor to 0x1002) | Reusable as-is pattern |
| MSI (`Device.cpp:112-150`; count only, 1 vector) | Reusable. MSI-X would need new work. |
| Interrupt top/bottom half through `DPCQueue` | Reusable pattern |
| ISR-safe malloc pool (`IntrSafePool.cpp`, 88 lines) | Reusable if an ISR must allocate. Haiku malloc cannot run in an ISR. |
| DMA memory: `create_area(B_CONTIGUOUS / B_FULL_LOCK)` + `get_memory_map` | Adaptable for GART scatter lists |
| Cache types WC/UC via `vm_set_area_memory_type` | Reusable |
| User mapping ioctl `NV_HAIKU_MAP` (`vm_map_physical_memory` / `vm_clone_area`, returns area_id) | Reusable pattern. Haiku has no driver mmap hook. |
| devfs ioctl transport (`B_DEVICE_OP_CODES_END+1+cmd`) | Adaptable. Replace `rm_ioctl` with amdgpu-private ioctls. |
| Firmware loader (`os-haiku.cpp:1761-1830`; searches `find_directory` data dirs) | Reusable. Rename the path to `/firmware/amdgpu/`. |
| `select`/notify (for vblank events) | Reusable |
| Devfs C++ wrappers, `TimerQueue` (261 lines) | Reusable |
| Accelerant skeleton (`Accelerant.cpp:736-1000`, about 400 lines of hook boilerplate) | Reusable structure. Hook bodies must be rewritten. |
| ModesetTool (313 lines) | Reusable app. Screen prefs does not expose refresh rate. |
| EDID decode (`edid_decode`) | Reusable. The EDID source differs. |
| Boot framebuffer handoff idea (`frame_buffer_console` boot item, `os-haiku.cpp:1162-1190`) | Adaptable |

**Gaps in nvidia-haiku that amdgpu inherits (V, N3).**
- Single head only. The accelerant picks the first connected display and hardcodes `fHead = 0`.
- No IOMMU or DMA API.
- ACPI and I2C are stubs (`os-haiku.cpp:1581-1679`).
- RGB32 only, with only DPMS on/off.
- Firmware loads at first open, not at boot.
- `/dev/graphics/nvidia0` is hardcoded in the clone info.

Not carried over: the whole NVIDIA RM and the prebuilt `nv-kernel.o` link model. Its Meson/Ninja-on-Haiku build, with firmware blobs committed in-repo, is also not a model for amdgpu.

## 3. Recommended 2D architecture

```
app_server -> amdgpu.accelerant (Haiku, C++)
              |  devfs ioctls (modeset, EDID, vblank, FB alloc, area mapping)
              v
amdgpu kernel add-on (drivers/bin, C with Haiku shim)
  - bring-up: soc21, nbio_v7_7, hdp_v5_2, gmc_v11 (+gfxhub_v3_0, mmhub_v3_0_1), ih_v6_0, psp_v13_0_4
  - DC (DCN 3.14) + DMUB, driven by dm-lite
  - amdgpu_bo substitute, GART, Linux-API shim, FPU wrapper
```

**Pieces.**
1. **Bring-up blocks (V, A1).** `soc21.c`, `gmc_v11_0.c` with `gfxhub_v3_0.c`, `mmhub_v3_0_1.c` and `athub_v3_0.c`, `ih_v6_0.c` with `amdgpu_ih.c` and `amdgpu_irq.c`, `nbio_v7_7.c`, `hdp_v5_2.c` (HDP is 5.2.1 on this box, not the 6.0 that note A1 guessed; `amdgpu_discovery.c:3909`), `psp_v13_0_4.c` with `amdgpu_psp.c`. These sit in the lean amdgpu core of about 30k lines, plus 7k lines of IP files (I).
2. **DC and DMUB (V).**
   - DC for DCN 3.14 is about 220k lines lean (up to 270k as an upper bound).
   - It touches no TTM, GEM, fence, dma-buf, sched or KMS symbols.
   - Its OS interface is `dm_services.h` (34 declarations), `dm_helpers.h` (34 helpers) and cgs (`amdgpu_cgs.c`, 414 lines).
   - Its only DRM dependence is the DP/DSC helpers, which are MIT.
3. **dm-lite (V sizes, I design).** Skip about 29k of the 36k `amdgpu_dm` lines (DRM-KMS glue with 566 atomic/KMS references). Keep and adapt about 7k lines: helpers 2.0k, irq 2.6k, pp_smu 0.85k, services 0.18k, dmub 1.0k, dc_fpu 0.13k. Drive DC directly with `dc_create`, `dc_commit_streams`, and the plane/stream update calls (`dc.c:1589`, `dc.c:2543`).
4. **Scanout without TTM (V).** The plane address given to DC is only a GPU/MC address (`amdgpu_dm_plane.c:1273`: `afb->address = amdgpu_bo_gpu_offset(rbo)`). That address can be the VRAM aperture or a GART address. The EFI/GOP framebuffer or a Haiku contiguous area is enough.
5. **`amdgpu_bo` substitute (I).** About 1.5-2.5k lines, backed by contiguous Haiku areas plus GART mapping, with no TTM (7.6k lines), `drm_mm` or `drm_buddy`. It serves the kernel-internal buffers: GART table, DMUB fb window, PSP TMR and firmware buffers, writeback, the IH ring.
6. **Minimal Linux-API shim (I), 15-25k lines.** This is sized from the grep counts in A3 for the tier (a) set. Categories:
   - memory: `k*alloc`, `vmalloc`, `dma_*`, page, `ioremap`
   - sync: spinlock, mutex, rwsem, completion, waitqueue, atomics, `ww_mutex`
   - deferred work: workqueue, timers, kthread, `delay`, `ktime`
   - data structures: list, idr, xarray, rbtree, kref, bitmap
   - PCI, MSI, IRQ
   - firmware request
   - `drm_print`
   - FPU wrapper
   - stubs for debugfs, sysfs/hwmon, RAS, XGMI, SR-IOV, ACPI, trace, perf, coredump
7. **FPU for DML (V need, I solution).** Wrap `DC_FP_START/END` (`dc_fpu.c:29`, about 120 uses across `amd/display`) in Haiku kernel FPU/SSE save and restore. FreeBSD's `linux_fpu.c` is a model.
8. **Power and SMU (V/I).** The DCN 3.14 clock manager talks to PMFW through MP1 `C2PMSG` registers (`dcn314_smu.c:106-141`). The swsmu block (17k lines) is not needed for display clocks, only for power management.
9. **Firmware (V, A2).** Needed files: `psp_13_0_4_toc.bin`, `psp_13_0_4_ta.bin`, `dcn_3_1_4_dmcub.bin`. SMU firmware comes from SBIOS (no blob exists). DMUB loads either through PSP or directly (`amdgpu_dm_dmub.c:229-266`; `fw_load_type=0` selects direct). Whether direct loading works on Phoenix is untested.
10. **Accelerant (I).** Reuse the nvidia-haiku skeleton. Add multi-head from the start (the nvidia version hardcodes head 0).

**Alternatives considered.**

| Option | Size and facts | Why not now / when to prefer |
|---|---|---|
| Full linuxkpi port as FreeBSD does | FreeBSD linuxkpi: 74k lines (466 files), about 50k excluding 802.11/usb. Mostly BSD-2. drm-kmod carries a full patched tree (about 282k lines of amdgpu .c, 50k lines of DRM headers, its own linuxkpi). (V, A5.) | Heavier than needed for display-only. It also drags in the drm core, TTM and dma-buf, and the GPL dma-fence/dma-buf problem. Prefer it for the 3D phase or if Haiku wants other DRM drivers. Its BSD-2 pieces can seed the shim, e.g. idr, xarray, workqueue, `ww_mutex`, firmware. |
| OpenBSD-style in-place edits, small compat layer | Compat: 268 linux headers (12.8k lines), 87 drm headers, `drm_linux.c` 4.2k. Edits in place: 179 `notyet`, 69 `STUB()` in 58 amd files. (V, A5.) | Smallest compat, but manual merge per release and a growing local fork. Prefer if the goal is a stable fork tracking one Linux release, not a rebase pipeline. |
| Rewrite natively | No equivalent of NVIDIA's thin OS ABI exists for amdgpu (I, N inferences). | Rejected. Display init (PSP, DMUB, GMC) is a very large body of register-level code. |

The recommended path is closest to OpenBSD in spirit. It keeps DC unmodified in DC-only form, and keeps the shim small by compiling only the files in the tier (a) set.

## 4. Phase plan with exit criteria

**P0. Discovery dump and firmware load on the real 780M: COMPLETE 2026-11-20 (V hardware).**
- **Discovery dump:** raw blob `amdgpu-p0/discovery.bin`, decoder `scratchpad/decode.py`, all three table checksums OK. Results in section 6. Method: the table must be read via `MM_INDEX` / `MM_INDEX_HI` / `MM_DATA` (as Linux `amdgpu_device_mm_access` does), because this box has a 4 GiB VRAM carve-out at phys `0x760000000`, BAR0 is only 256 MiB, and the CPU reads all-ones in the top 64 KiB. A v1 binary header's 7th table slot is garbage and must be ignored. Tool: `amdgpu-p0/amdgpu_ipdisc.c` (`-m` flag). The `MM_INDEX` restore readback was not captured.
- **Kernel add-on (`amdgpu-p0/driver/amdgpu_p0.c`, 330 lines, MIT, read-only MMIO, no register writes), device `/dev/misc/amdgpu_p0`:** found 1002:1900 rev c4 at 101:0:0, mapped BAR5 `0xdc600000` (size `0x80000`) read-only, read `RCC_CONFIG_MEMSIZE=0x1000` (4096 MiB), `IP_DISCOVERY_VERSION=2`, `C2PMSG_33=0x80000000`. It survived a devfs reload.
- **Firmware loaded into kernel memory** from `/boot/system/non-packaged/data/firmware/amdgpu/` (fetched from the linux-firmware GitLab mirror); common header valid for all three: `psp_13_0_4_toc.bin` 2560 B (hdr v1.0, ucode_ver 0xb), `psp_13_0_4_ta.bin` 254976 B (hdr v2.0), `dcn_3_1_4_dmcub.bin` 350624 B (hdr v1.0, ucode_ver 0x08006500).
- **License gate:** `amdgpu-p0/license_gate.sh` passes the P0 sources and fails `dc_memory_pool.c` and `dmub_abm_cacp.c`, as intended.
- Still open: the add-on is built with `-mno-sse` etc., so kernel FPU for DML is unresolved (P1).
- Next is P1, the first phase that writes GPU registers.

**P1. PSP + DMUB up; scan out.**
- Bring up GMC and GART, IH, PSP (TOC, TA, TMR), then DMUB. Test the direct vs PSP DMUB load path.
- `dc_create`, `dc_hardware_init`, and scan out either the EFI/GOP-inherited framebuffer or an own contiguous framebuffer at the native mode.
- Exit: a static test image shows on the internal panel and survives a driver unload/load. IH delivers vblank interrupts.

**P2. Mode setting, EDID, hotplug.**
- Accelerant `SET_DISPLAY_MODE`, mode list from EDID, cursor, DPMS on/off.
- DP AUX/DPCD via the dm helpers, HPD interrupts.
- Exit: app_server runs on the 780M at a chosen mode. ModesetTool works. Hotplug of an external display is detected.

**P3. Multi-monitor, DPMS, suspend if feasible.**
- Multiple heads, display clone/extend design (nvidia-haiku has no multi-head to copy), DPMS states, optional PSR/replay, suspend/resume if Haiku supports it.
- Exit: two monitors working simultaneously; DPMS sleep and wake without a reset.

**P4 (optional, much later). 3D.**
- GFX 11, SDMA 6, MES 11 (about 19k lines of IP code plus about 25k lines of core: vm, cs, ib, ring, fence, ctx, job, sync, gem).
- Kernel scheduling with drm_sched (3.0k), a memory manager (TTM 7.6k, or a simpler VM allocator), and a clean-room `dma_fence` (the Linux file is GPL). Firmware: `gc_11_0_1_{pfp,me,mec,rlc,imu,mes,mes_2,mes1}`, `sdma_6_0_1`.
- Userland: libdrm_amdgpu ABI or a native winsys, and a RADV winsys. The NVK precedent (V, N4) added a new backend (`nvkmd/nvrm`) instead of emulating DRM. RADV's `radv_amdgpu_winsys` uses libdrm_amdgpu; a Haiku-specific winsys is the analogous move (I).
- Exit: a Vulkan triangle through RADV.

## 5. Licensing

**Tier (a) display-only: an MIT result is achievable (V, A4).**
- amdgpu core, IP files, pm and dm are all MIT or `GPL-2.0 OR MIT`. Two core files are `GPL-2.0 OR MIT`: `amdgpu_wb.c` and `amdgpu_vm_pt.c`.
- DC: 268 files MIT text, 36 SPDX MIT.
- The DRM files reached via DC and the helpers are MIT: `drm_dp_helper.c`, `drm_dsc_helper.c`, `drm_hdmi_helper.c`.

**Non-MIT files inside DC (reviewer-verified; this corrects my earlier note of "two headerless files, not seen as GPL").**
- `dc/dc_memory_pool.c` and `.h` (281 + 107 lines) carry an AMD proprietary Software License Agreement header ("You may not use this software ... except in compliance with the ... Software License Agreement", no reverse engineering). Not MIT. It is listed in `dc/Makefile:69` (`FILES += dc_memory_pool.o`), but grep finds no other DC file referencing it (V). Exclude it from the build.
- `dc/dce/dmub_abm_cacp.c` and `.h` (213 + 20 lines) have a copyright line only, no licence grant. Inside Linux that defaults to the kernel's GPL-2.0. It is used by `dce/dmub_abm.c`, `hwss/dcn21/dcn21_hwseq.c` and `hwss/dcn31/dcn31_hwseq.c` (V). DCN 3.14 uses it: `hwss/dcn314/dcn314_init.c:40` sets `.init_hw = dcn31_init_hw` and includes `dcn31/dcn31_hwseq.h`, and `dcn31_hwseq.c` includes `dce/dmub_abm_cacp.h` (line 57) and builds a `DMUB_CMD__CACP` backlight command (V). This is the ABM/CACP adaptive-backlight path. Stub it out, or ask AMD to relicense.
- `dpp/dcn60/dcn60_dpp_cm.c` also lacks licence text. It is not in the DCN 3.14 set (note only).
- Revised conclusion: an MIT result is achievable for tier (a) only after excluding `dc_memory_pool` and stubbing CACP.

**License gate.** Add a per-file SPDX/header check to the P0 exit criteria, and make it a build gate: the build fails on any compiled file that lacks an MIT or GPL-2.0-OR-MIT header (and any other licence). This catches the files above and any added by future rebases.

**GPL-only files to avoid (V).**
- `drivers/dma-buf/dma-fence.c` and `include/linux/dma-fence*.h` (GPL-2.0-only).
- `drivers/dma-buf/dma-buf.c` and `include/linux/dma-buf.h` (GPL-2.0-only).
- `drm_managed.c` (GPL-2.0 only).
- `drm_gem_ttm_helper.c` (GPL-2.0-or-later).
- The Linux core headers a shim would otherwise copy. Write the shim clean-room, as FreeBSD and OpenBSD did for dma-fence. drm-kmod keeps its GPL dma-buf headers in a separate `gplv2` dir, which shows the risk. OpenBSD's `dma-fence.h` is public domain.
- Some DRM core and header files (GPL-2.0 / GPL-2.0-or-later) exist. Check per file before pulling any in. Not needed in tier (a).

**Delivery: standalone package from its own repo (DEFAULT, user decision 2026-11-20).** The scope of the code is too large to split into pieces small enough to merge into Haiku. The driver is therefore developed and shipped out of tree. Upstreaming into Haiku is a later, separate decision, taken only once the driver is stable and long-term viable. The MIT goal and the licence gate above are kept, because they decide whether upstreaming stays possible. The package route also remains the fallback if GPL turns out to be unavoidable. Names (user decision): repo `Druware/haiku-radeon-dcn` (GitHub, private to start); kernel driver `radeon_dcn` (`dev/graphics/radeon_dcn`); accelerant `radeon_dcn.accelerant`; packages `radeon_dcn` and `radeon_dcn_firmware`. These avoid Haiku's `radeon_hd` / `radeon` / `ati`, X547's RadeonGfx, and Linux's `amdgpu`; DCN names the display engine the 2D-first driver targets. Repo layout, build system and packaging detail: `AMDGPU-P1-PLAN.md`, section 11 "Repo and packaging". (The mechanics below are I unless marked.)
- Applies to the driver and any GPL-derived pieces: CACP if not stubbed, or a dma-fence/dma-buf that cannot be made clean-room in the 3D phase.
- (I) Distribute as a separate HaikuPorts-style `radeon_dcn` `.hpkg` installed into `/boot/system/packages` (kernel add-ons must come from the system packages hierarchy, not `~/config/packages`), providing `add-ons/kernel/drivers/bin/radeon_dcn` plus a `dev/graphics/radeon_dcn` link and `add-ons/accelerants/radeon_dcn.accelerant`. Loose-file testing during development can use `/boot/system/non-packaged/add-ons/kernel/drivers`. Not merged into the Haiku system tree or image for now (later, separate decision).
- The stock MIT system keeps `radeon_hd` / the framebuffer driver as the fallback.
- Firmware ships as its own package, `radeon_dcn_firmware`, together with `LICENSE.amdgpu`.
- Open question: does loading a kernel add-on from a user-installed package need anything special (driver_settings, blocklisting)? Boot-time availability before packagefs mounts is unknown; the GOP framebuffer covers boot. Both are unverified.

**Tier (b)** hits dma-fence and dma-buf through `amdgpu_fence/sync/ctx/cs`. That requires clean-room reimplementation. The `dma-resv.c`, TTM, drm_sched, drm_syncobj and drm_buddy files are MIT-compatible.

**Firmware (V, A2).** `LICENSES/LICENSE.amdgpu` in linux-firmware: redistribution is allowed in binary form only, free of license fees. No reverse engineering, decompilation or disassembly. The copyright notice, permission notice and disclaimers must be reproduced in documentation. It carries a US export-law notice. It is redistributable but not MIT or open source. Ship it as a separate package with the notice, not inside the MIT driver package. This is my reading, not legal advice. By contrast, nvidia-haiku's repo is MIT but its GSP firmware license is unverified, and VideoStreamsWsi has no license file (N6).

## 6. Open questions and unverified items

| Item | Status |
|---|---|
| Discovery table versions | **Resolved (V hardware, 2026-11-20).** Box: Ryzen 9 8945HS (Hawk Point), PCI 1002:1900 rev c4 "Phoenix3", not 15bf. Linux selects by IP version, so the file and firmware set in this doc holds. GC 11.0.1 (gfx1103, 1 SE x 2 SA x 3 WGP = 12 CUs), DCN 3.1.4, MP0/PSP 13.0.4, MP1/SMU 13.0.4, SDMA0 6.0.1 (no SDMA1), VCN 4.0.2 (variant 2), NBIO 7.7.0, IH/OSSSYS 6.0.1, MMHUB 3.0.1, ATHUB 3.0.1, HDP 5.2.1 (so `hdp_v5_2.c`, not 6.0), DF 4.0.0 and SMUIO 13.0.7 (Linux assigns no funcs for either), LSDMA 6.0.1, ISP 3.0.1 (no Linux block), no VPE, nothing harvested. Firmware confirmed: `psp_13_0_4_toc/ta`, `dcn_3_1_4_dmcub` (2D); `gc_11_0_1_{pfp,me,rlc,mec,imu,mes_2 or mes,mes1}`, `sdma_6_0_1`, `vcn_4_0_2` (3D, later); SMU from SBIOS. The `MM_INDEX` restore readback was not captured. P0 complete 2026-11-20: MMIO read from a kernel add-on, firmware loaded into kernel memory, license gate working (section 4). |
| `ip_block_mask` skipping GFX/SDMA/MES for display-only | Supported by the framework (`amdgpu_device.c:2108`, V). Untested on Phoenix. GC may need RLC/IMU for some hub init or gating (I). |
| Haiku kernel FPU/SSE use | Unverified. Needed for DML. FreeBSD `linux_fpu.c` is a model. |
| DMUB load path: PSP vs direct | Both exist (V). Which works on Phoenix, and whether PSP is needed at all for display-only, is untested. |
| PSP/TMR bring-up on an APU where SOS is already running from SBIOS | Inference only. |
| IOMMU (AMD-Vi) | The Haiku DMA path assumes bus == physical (V, N3). Unsolved. |
| Multi-monitor design | Not implemented in nvidia-haiku (V, N3). New design needed. |
| Rebase cadence | Here: Linux 7.4-rc3 (KMS minor 65). drm-kmod is at minor 61, OpenBSD at 64 (V). Patch volume in drm-kmod is only lower-bounded (30 amd files, 62 `__FreeBSD__` occurrences) because the clone is depth 1. |
| libdrm_amdgpu and RADV winsys sizes | Not checked. The A6 numbers for those are guesses. |
| Public kernel API use | nvidia-haiku uses private Haiku kernel APIs (`vm_*`, `DPCQueue`, `boot_item`, `user_fd_kernel_ioctl`). They exist in stock Haiku (N5, from hit counts), not verified by building. |
| Exact build model | nvidia-haiku builds with Meson on Haiku. amdgpu would need a C kernel build with Linux-style headers. Jam or Meson is undecided. |
| Fallback if the display path stalls | Not designed. A simple framebuffer path from the GOP framebuffer without DC is the obvious fallback (I). |
