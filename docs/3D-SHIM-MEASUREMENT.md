# 3D kernel hosting: what the Linux amdgpu 3D path and virtio_gpu need

Marks: **M** = measured here (command or tool output). **E** = estimate (arithmetic on M numbers plus a stated calibration). **J** = judgement. Measurements and judgement are kept in separate sections: sections 1 to 8 are M (with labelled caveats), section 9 is E, section 10 is J.

Purpose: replace the guess in 3D-PROJECT.md section 4 ("pick on measurements") with numbers. Method follows the retired `DC-SHIM-MEASUREMENT.md` (tag `v0.3.0-1`): define a closure, compile it, count what is undefined, group by subsystem. Two things changed against that method, both forced by the size of the problem: the closure is computed from a real link graph (not a token scan), and the shim-header compile cannot be iterated to zero errors (section 4), so the link-level contract is counted against the real Linux headers and the shim is measured by coverage.

Chip: GC 11.0.1, SDMA 6.0.1, MES 11, IH 6.0.1, GMC v11 + MMHUB 3.0.1 + GFXHUB 3.0, PSP 13.0.4, SMU 13.0.4, NBIO 7.7.0, HDP 5.2.1. Second driver (added requirement): Linux `drivers/gpu/drm/virtio` (virtio_gpu), the next driver that needs 3D. The Haiku-side baseline is RenkuOS (see 3D-PRIOR-ART.md section 6).

## 0. Headline

| Item | amdgpu 3D (GC 11.0.1) | virtio_gpu |
|---|---|---|
| Files in the driver closure | **55 `.c`**: 14 IP + 25 core + 16 additions (M) | **14 `.c`** (M) |
| Lines (raw / code) | **60,265 / 42,474** (IP 17,307; core 30,169; additions 12,789) | **6,346 / 4,780** |
| Licence of the driver files | 52 MIT, 3 `GPL-2.0 OR MIT`, **0 GPL-only** | 12 MIT, **2 GPL-2.0-only** (`virtgpu_vram.c` 255 lines, `virtgpu_trace_points.c` 5 lines) |
| Undefined symbols against real Linux headers (link level) | **357** (IP files alone: 54) | **245** |
| of which `EXPORT_SYMBOL_GPL` | 38 | 40 |
| Distinct kernel-API identifiers named by the sources (types, macros, functions) | **1,240** | **564** |
| Already named by the current shim (`shim/`) | 207 (17%) | 95 (17%) |
| Compile against the current shim headers (first pass) | 19,608 errors in 55 files, 460 distinct failing names (178 are kernel API) | 1,123 errors in 14 files, 242 distinct (121 kernel API) |
| Needs from the other driver | overlap: **87** link symbols, **279** identifiers | |
| Minimum DRM render core to vendor (MIT or dual) | 27 files, 20,756 lines (TTM, drm_sched, drm_mm, buddy, exec, suballoc, syncobj, gem, prime, vma, dma_resv) | 7 files, 7,233 lines (gem, prime, vma, syncobj, mm, resv, print) |
| GPL-only implementations that must be clean-room if the consumer is vendored | 8 files, 4,806 lines | 10 files, 6,792 lines |
| Residual base-kernel symbols (workqueue, idr/xarray, locking, mm, pci, irq, ...) | 199 | 105 (all inside the amdgpu 199) |

Two structural facts (M): (1) the 14 IP files are almost DRM-free: 8 of them touch 1 to 7 DRM-family symbols each (mostly `drm_printf`/`DRM_ERROR` plumbing and a few `dma_fence` calls); the DRM entanglement is concentrated in 12 core files (19.2k lines). (2) The virtio_gpu closure is dominated by KMS and the DRM device layer (56 of its 245 link symbols are KMS; 23 device-layer/KMS files, 36,581 lines, are left over after the render core is vendored), which a Haiku virtio accelerant does not use.

## 1. Method and reproduction

Source: Linux `torvalds/linux.git` commit `65e4fd942f72a9dba0e4e257290c4fa1aa756854` (the UPSTREAM.md pin), full tree, shallow fetch by commit into WSL (`~/m3d/linux`, ext4, LF endings, outside the repo). Toolchain: WSL Ubuntu 24.04 aarch64, gcc 13.3.0. The kernel is built for `ARCH=arm64` because that is the native compiler of the measurement host; the amdgpu source has no x86-only dependency in this closure. See caveat C1.

```
git init linux && cd linux && git remote add origin https://github.com/torvalds/linux.git
git fetch --depth 1 origin 65e4fd942f72a9dba0e4e257290c4fa1aa756854 && git checkout FETCH_HEAD
make O=~/m3d/out ARCH=arm64 defconfig
scripts/config --file ~/m3d/out/.config -e DRM -e DRM_AMDGPU -d DRM_AMD_DC -d HSA_AMD -d DRM_AMDGPU_SI \
  -d DRM_AMDGPU_CIK -d DRM_AMDGPU_USERPTR -d DEBUG_FS -d DRM_AMD_ISP -d DRM_AMD_SECURE_DISPLAY \
  -d VGA_SWITCHEROO -d DRM_AMDGPU_WERROR -d DRM_ACCEL -d WERROR -e VIRTIO -e VIRTIO_PCI -e DRM_VIRTIO_GPU -e DRM_VIRTIO_GPU_KMS
make O=~/m3d/out ARCH=arm64 olddefconfig && make O=~/m3d/out ARCH=arm64 -j6 prepare
make O=~/m3d/out ARCH=arm64 -j6 -k drivers/gpu/drm/amd/amdgpu/ drivers/gpu/drm/ttm/ drivers/gpu/drm/scheduler/ \
  drivers/gpu/drm/virtio/ drivers/dma-buf/ drivers/gpu/buddy.o $(ls drivers/gpu/drm/*.c | sed 's/\.c$/.o/')
```

Config choices, all of which shrink the measured contract and are what a port would drop first: Display Core off (the 2D driver owns display), HSA/KFD off, userptr (MMU notifier/HMM) off, debugfs off (stubs), SI/CIK off, tracepoints off (so no `__tracepoint_*` symbols; the `trace_*` calls become nothing). All DRM core files that the config enables were compiled: 85 of the 95 top-level `drivers/gpu/drm/*.c`; the other 10 are config-disabled optional features (`drm_debugfs`, `drm_debugfs_crc`, `drm_edid_load`, `drm_pagemap`, `drm_pagemap_util`, `drm_panic`, `drm_panic_helper`, `drm_privacy_screen`, `drm_ras`, `drm_ras_genl_family`).

Measurements, each run by a script kept outside the repo (copy in `C:\Users\dru_s\3d-shim-measurement-scripts\`, WSL path `~/m3d/py`):

| Step | What it does | Script |
|---|---|---|
| Link graph | `nm -g --defined-only -P` and `nm -g -u -P` for every built object (1,267 objects) | `graph.py` |
| Closure | roots = the IP and core lists; add every file that defines a symbol the closure leaves undefined (fixpoint); dispatch and sink files are cut and what they must supply is reported | `clos.py`, `lists.py`, `cl2.py` |
| External contract | symbols undefined after the closure; classified by the file that defines them (built object, else `EXPORT_SYMBOL*` in the tree via `git grep`), licence by SPDX/notice of that file | `rep2.py`, `prov.py`, `exports.py` |
| Identifier surface | per translation unit, the exact kernel command line from `.*.o.cmd`, `gcc -E -dD` plus `-aux-info`; identifiers named in the driver source and its private headers that are defined by non-driver headers | `surf.py`, `rep1.py`, `subsys.py` |
| Shim compile | `gcc -fsyntax-only` against `shim/include` with every other non-AMD header an empty stub (the 2D method), errors parsed | `shimcc.py`, `shimerr.py` |
| Second level | which DRM/dma-buf files provide the roots; descend through permissively licensed files only | `rep3.py`, `rep4.py` |
| Licences and sizes | SPDX or notice text, raw lines, code lines (comments and blanks stripped) | `common.py`, `rep5.py` |
| Entanglement | per file, external symbols that are DRM-family versus plain kernel base | `rep7.py` |

The closure algorithm (the part that decides the numbers):

```
closure(seeds, cut): work = seeds
  for f in work: for each undefined symbol s of f (not a tracepoint):
      for p in files defining s (amdgpu/*.o):
          if p in cut: cutneed[p].add(s)  else if p not in closure: add p, push
```

Cut set (M, choice): two groups. Other-ASIC dispatch targets (the 2D port patched the same kind of switch sites): `gfx_v11_0_3, imu_v11_0_3, gfxhub_v3_0_3, gfxhub_v11_5_0, mmhub_v3_0/_2/_3, gmc_v9_0, soc15, psp_v3..v15 except v13_0_4, umc_*, mxgpu_*, athub_v1/2/4, ...` (40+ files, listed in `lists.py`). Driver-core and sink files that the 3D closure would otherwise drag everything in through: `amdgpu_device, amdgpu_drv, amdgpu_kms, amdgpu_discovery, amdgpu_ip, amdgpu_ras, amdgpu_virt, amdgpu_xgmi, amdgpu_xcp, amdgpu_amdkfd, amdgpu_userq*, amdgpu_dma_buf, amdgpu_acpi, ...` (68,533 lines in total). Without the cut the closure is **255 files** (M, first run); with the other-ASIC cut only it is still 255, because `amdgpu_device`/`amdgpu_discovery` register every IP block. The cut files are not free: the closure needs **129 distinct symbols** from the driver-core cut files (Appendix B), which is the hand-written "dm-lite" analogue for 3D.

## 2. Closures

### 2.1 (a) IP-level files (14, seeds)

IH version check (M, `amdgpu_discovery.c:2800-2830`): OSSSYS 6.0.1 maps to `ih_v6_0` (not `ih_v6_1`). HDP 5.2.1 maps to `hdp_v5_2`. `gfx_v11_0_3`, `imu_v11_0_3`, `gfxhub_v3_0_3` are for GC 11.0.3 only (`gfx_v11_0.c:1168`, `imu_v11_0.c:377`, `gmc_v11_0.c:605`); GC 11.0.1 selects the default `gfxhub_v3_0` and `mmhub_v3_0_1` (`gmc_v11_0.c:583`). They are therefore dispatch-only and cut.

| File | raw lines | code lines | Licence |
|---|---:|---:|---|
| gfx_v11_0.c | 7,466 | 5,878 | MIT |
| mes_v11_0.c | 2,237 | 1,750 | MIT |
| sdma_v6_0.c | 1,872 | 1,313 | MIT |
| soc21.c | 1,115 | 943 | MIT |
| gmc_v11_0.c | 1,072 | 709 | MIT |
| ih_v6_0.c | 846 | 541 | MIT |
| mmhub_v3_0_1.c | 592 | 464 | MIT |
| gfxhub_v3_0.c | 516 | 391 | MIT |
| imu_v11_0.c | 398 | 323 | MIT |
| nbio_v7_7.c | 369 | 283 | MIT |
| psp_v13_0_4.c | 355 | 245 | MIT |
| hdp_v5_2.c | 206 | 151 | MIT |
| athub_v3_0.c | 142 | 98 | MIT |
| lsdma_v6_0.c | 121 | 78 | MIT |
| **Total (14)** | **17,307** | **13,167** | all MIT |

RLC support is in `amdgpu_rlc.c` (core list). `psp_v13_0.c` is not needed (13.0.4 has its own file); only `amdgpu_psp.c` (5,580 lines, in the additions) carries the autoload/TOC logic. The scope's "about 19k lines of IP code" is 17.3k here.

### 2.2 (b) Core files

Seeds (the task's list, 25 files, 30,169 raw / 19,805 code): `amdgpu_vm` 3,310; `amdgpu_ttm` 3,047; `amdgpu_gfx` 3,231; `amdgpu_mes` 2,004; `amdgpu_gmc` 1,935; `amdgpu_cs` 1,857; `amdgpu_object` 1,754; `amdgpu_ucode` 1,589; `amdgpu_gem` 1,434; `amdgpu_ring` 1,138; `amdgpu_fence` 1,050; `amdgpu_vm_pt` 992 (`GPL-2.0 OR MIT`); `amdgpu_ctx` 955; `amdgpu_irq` 881; `amdgpu_ids` 729; `amdgpu_sdma` 648; `amdgpu_rlc` 624; `amdgpu_gart` 538; `amdgpu_ib` 532; `amdgpu_job` 515; `amdgpu_sync` 512 (SPDX MIT); `amdgpu_ih` 317; `amdgpu_vm_sdma` 310; `amdgpu_vm_cpu` 144; `amdgpu_vm_tlb_fence` 123 (`GPL-2.0 OR MIT`).

Additions found by the link graph (16 files, 12,789 raw / 9,502 code), with the requester and the justification:

| Added file | lines | Pulled in by (symbol) | Why it stays in |
|---|---:|---|---|
| amdgpu_psp.c | 5,580 | amdgpu_gmc (`psp_memory_partition`), IP files | firmware autoload, TOC, TMR for GC/SDMA/MES; the 2D `src/kernel/psp.c` covers only the DMUB load, so either extend it or take this file |
| atom.c | 1,739 | amdgpu_atomfirmware (`amdgpu_atom_parse_data_header`) | AtomBIOS interpreter |
| amdgpu_atomfirmware.c | 1,117 | amdgpu_gmc (`..._get_umc_info`) | VRAM/UMC info read by GMC init |
| amdgpu_vram_mgr.c | 1,037 | amdgpu_cs (`amdgpu_vram_mgr_vis_usage`) | VRAM TTM manager (buddy based) |
| amdgpu_reg_access.c | 982 | amdgpu_psp (`amdgpu_device_rreg`) | register accessors used by every `RREG32` |
| amdgpu_bios.c | 694 | soc21 (`amdgpu_soc15_read_bios_from_rom`) | VBIOS fetch |
| amdgpu_gtt_mgr.c | 423 | amdgpu_ttm | GTT TTM manager |
| amdgpu_bo_list.c | 259 | amdgpu_cs | BO lists for submit |
| amdgpu_doorbell_mgr.c | 244 | amdgpu_gmc (`amdgpu_mm_wdoorbell`) | doorbell access |
| amdgpu_csa.c | 139 | amdgpu_sdma | context save area |
| amdgpu_wb.c | 129 | amdgpu_ih | writeback slots for rings and IH (`GPL-2.0 OR MIT`) |
| amdgpu_sa.c | 121 | amdgpu_ib | sub-allocator for IBs |
| amdgpu_lsdma.c | 99 | lsdma_v6_0 | |
| amdgpu_nbio.c | 96 | soc21 | |
| amdgpu_hdp.c | 84 | amdgpu_gmc | |
| amdgpu_mmhub.c | 46 | amdgpu_gmc | |

Not added although tempting: `amdgpu_userq*`/`mes_userqueue.c` (user queues, cut, 4 symbols needed), `amdgpu_dma_buf.c` (prime, cut, 3 symbols: `amdgpu_gem_prime_export/import`, `amdgpu_dmabuf_is_xgmi_accessible`), `amdgpu_eviction_fence.c` (cut, 2 symbols), `amdgpu_umc.c`/`mca` (RAS, cut), `amdgpu_vcn/jpeg/uvd/vce` (video, out of scope). `amdgpu_seq64.c` is simply not reached by the link graph.

Closure totals (M): **55 files, 60,265 raw lines, 42,474 code lines**. Scope's guess was about 19k IP + 25k core = 44k; measured 17.3k + 43.0k (core seeds plus additions) = 60.3k.

SMU (not in the 55, measured separately): `amdgpu_dpm.c` 2,260, `amdgpu_smu.c` 4,337, `smu_v13_0.c` 2,380, `smu_v13_0_4_ppt.c` 1,157 = **10,134 lines, all MIT**; the 55-file closure needs only 15 `amdgpu_dpm_*` symbols and 1 RAS-manager symbol from `pm/`. The SMU files have 100 undefined symbols of their own (27 in `amdgpu/`, 73 kernel/DRM). Whether GFX needs SMU at all for stable clocks is an open hardware question (3D-PROJECT.md section 6), not answered here.

### 2.3 Headers (M)

The closure's own private headers (`drivers/gpu/drm/amd/**`, via the `.cmd` dependency lists): **266 files, 663,309 lines**, 258 MIT and 8 `GPL-2.0 OR MIT`; 26 of them are generated register headers (561,676 lines; several belong to other generations, for example `dcn_3_2_0_sh_mask.h` 223k and `nbio_7_7_0_sh_mask.h` 154k). Register headers are fetched at configure time in the 2D build and not vendored. Plus `include/uapi/drm/amdgpu_drm.h` (1,744, MIT) and `include/drm/amd_asic_type.h` (79, MIT). Non-AMD headers the real build includes: **879 distinct**, of which 732 are GPL-only, 44 MIT, 12 HPND, 10 `GPL-2.0 OR MIT`, 20 `GPL OR permissive`, 2 BSD, 20 with no notice. None of the GPL-only ones can be copied into a shim; this is why the shim headers are rewritten from the documented semantics (as `hdcn_linux.h` was).

## 3. The link-level contract: undefined symbols against the real Linux headers

Counting rule (M): symbols that remain undefined after linking the closure objects together, minus the symbols defined by the cut files (reported in Appendix B). Classified by the file that defines the symbol; "GPLexp" = exported only with `EXPORT_SYMBOL_GPL`; "unmapped" = no export and no built definition (name-pattern fallback, for example `_dev_err`).

### 3.1 amdgpu closure, 357 symbols

| Subsystem (defining files) | all 55 | IP files only | core+adds only | GPLexp (all) |
|---|---:|---:|---:|---:|
| base lib/arch (str/mem/bitmap/sort/ratelimit) | 46 | 12 | 44 | 1 |
| TTM (`drivers/gpu/drm/ttm`) | 42 | 1 | 42 | 0 |
| DRM core (`drm_print`, `drm_drv`, `drm_file`, `drm_cache`, ...) | 27 | 9 | 21 | 0 |
| drm_sched | 22 | 0 | 22 | 0 |
| locking/RCU (mutex, spinlock, rwsem, **ww_mutex**, rcu) | 21 | 9 | 21 | 3 |
| device model/vfs (`dev_*`, sysfs, fd, pm_runtime) | 21 | 3 | 21 | 8 |
| mm/io (slab, pages, vmap, shmem, shrinker, ioremap) | 19 | 4 | 19 | 1 |
| sched/time/wait (waitqueue, timers, schedule) | 19 | 3 | 18 | 2 |
| idr/xarray/rbtree | 19 | 1 | 19 | 0 |
| drm_exec / drm_suballoc / drm_syncobj | 18 | 0 | 18 | 0 |
| dma_fence (fence, chain, unwrap) | 14 | 2 | 14 | 1 |
| dma-mapping/scatterlist | 14 | 2 | 12 | 2 |
| workqueue/kthread | 12 | 5 | 12 | 2 |
| pci/pm | 11 | 1 | 10 | 1 |
| GEM / prime / vma | 10 | 0 | 10 | 0 |
| irq | 10 | 0 | 10 | 6 |
| dma_resv | 9 | 0 | 9 | 5 |
| drm_buddy (`gpu_buddy_*`) | 7 | 0 | 7 | 0 |
| dma_buf / sync_file | 6 | 0 | 6 | 5 |
| drm_mm | 5 | 0 | 5 | 0 |
| firmware | 3 | 0 | 3 | 1 |
| printk | 2 | 2 | 1 | 0 |
| **Total** | **357** | **54** | **344** | **38** |

(Rows sum to the totals; the IP and core columns overlap by 41 symbols.) Unmapped: 9 device-model names, 2 base. Tracepoint symbols: 0 (tracing off). Built for arm64, the list contains about 8 arm64 artefacts (`arm64_use_ng_mappings`, `alt_cb_patch_nops`, `memstart_addr`, `__arch_copy_*`, `rsi_present`, `prot_ns_shared`); x86_64 differs by a handful, not by tens.

IP to core interface (M): the IP files call **159 distinct symbols** defined in 26 core/addition files (by file: `amdgpu_gfx` 42, `amdgpu_mes` 13, `amdgpu_gmc` 13, `amdgpu_ring` 11, `amdgpu_reg_access` 11, `amdgpu_ucode` 8, `amdgpu_vm` 8, `amdgpu_object` 7, `amdgpu_sdma` 6, `amdgpu_irq` 5, `amdgpu_rlc` 5, `amdgpu_psp` 5, the rest 1 to 3) and **40 symbols** from the cut driver-core files. They also read **56 first-level members** of `struct amdgpu_device` (210 two-level paths; the whole closure: 118 and 458), whose definition is 357 lines in `amdgpu.h`.

### 3.2 virtio_gpu, 245 symbols

| Subsystem | symbols | GPLexp |
|---|---:|---:|
| KMS/display (`drm_atomic*`, connector, crtc, plane, edid, vblank, ...) | 56 | 0 |
| GEM / prime / vma (incl. 16 `drm_gem_shmem_*`/`gem_fb`/`gem_plane` helpers) | 37 | 12 |
| DRM core | 25 | 0 |
| base lib/arch | 18 | 2 |
| mm/io | 16 | 1 |
| virtio bus (`virtqueue_*`, `register_virtio_driver`, ...) | 14 | 12 |
| locking/RCU | 13 | 0 |
| dma_buf / sync_file | 9 | 7 |
| dma_fence | 8 | 2 |
| dma-mapping/scatterlist | 8 | 1 |
| sched/time/wait | 7 | 0 |
| drm_exec/syncobj, pci, device model | 5 each | 0 |
| drm_mm | 4 | 0 |
| dma_resv | 4 | 2 |
| workqueue 3, idr 2, firmware/video 4, printk 1, unclassified 1 | 11 | 1 |
| **Total** | **245** | **40** |

virtio_gpu uses no drm_sched, no TTM, no `gpu_buddy`, no `drm_exec` (its fences are `dma_fence` objects signalled from the virtqueue interrupt).

## 4. The identifier surface, and the existing shim

Linux headers define far more than functions: structs the driver embeds by value, enum constants, macros. Counted by home header (M, heuristic, caveat C3): identifiers named in the driver's `.c` files and AMD-private headers that a non-driver header defines.

| Home header group | amdgpu | virtio_gpu | in both |
|---|---:|---:|---:|
| base (types, compiler, list, bits, string, printk, bug) | 379 | 114 | 90 |
| mm/io | 103 | 36 | 22 |
| TTM | 98 | 0 | 0 |
| device model/vfs/module | 86 | 22 | 10 |
| sched/time/wait | 54 | 16 | 12 |
| uapi (other) | 47 | 23 | 17 |
| DRM core | 44 | 40 | 12 |
| KMS/display | 42 | 105 | 19 |
| drm_sched | 42 | 0 | 0 |
| idr/xarray/rbtree | 41 | 4 | 2 |
| pci/pm | 37 | 11 | 2 |
| locking/RCU | 34 | 15 | 12 |
| dma-mapping/scatterlist/iommu | 34 | 26 | 19 |
| dma_fence | 32 | 15 | 11 |
| drm_exec/suballoc/syncobj | 29 | 6 | 6 |
| workqueue/kthread | 22 | 4 | 4 |
| dma_resv | 22 | 12 | 10 |
| drm_buddy | 18 | 0 | 0 |
| irq | 17 | 0 | 0 |
| GEM / prime / vma | 15 | 43 | 8 |
| drm_mm | 13 | 9 | 7 |
| dma_buf / sync_file | 12 | 16 | 8 |
| DRM uapi | 9 | 12 | 4 |
| kref/refcount | 6 | 1 | 1 |
| firmware | 4 | 0 | 0 |
| virtio bus | 0 | 26 | 0 |
| other (tracepoint headers, xen) | 0 | 8 | 0 |
| **Total** | **1,240** | **564** | **279** |

The existing shim (`shim/include/hdcn_linux.h` and stubs) defines 461 identifiers (292 macros, 85 functions, 47 typedefs, 23 tags). It already names **207 of the 1,240** amdgpu identifiers (17%), almost all in base (128 of 379), uapi (22) and mm (17); and **0** of the TTM (98), drm_sched (42), idr/xarray (41), dma_fence (32), dma_resv (22), dma-mapping (34), exec/suballoc (29), buddy (18), GEM (15), drm_mm (13) identifiers. It names 95 of virtio_gpu's 564.

Compile against the current shim headers (the 2D method, M): `gcc -fsyntax-only`, `shim/include` first, the AMD include directories, every other non-AMD header an empty stub (about 900 generated), `kconfig.h` forced. Result: **none of the 69 translation units compiles**. amdgpu: 55 files, **19,608 errors**, 460 distinct failing names (2,807 unknown-type, 7,119 incomplete-struct, 1,833 undeclared, 6,028 no-member errors, 1,821 other); of the 460 names, 178 are kernel API (TTM 36, mm 29, base 21, drm_sched 14, uapi 14, buddy 8, ...) and 282 are driver-local or cascade (for example `CHIP_*` because `amd_asic_type.h` is not in the shim). virtio_gpu: 14 files, 1,123 errors, 242 distinct names (121 kernel API: KMS 43, GEM 20, DRM core 11). Because `struct amdgpu_device` embeds `drm_device`, `ttm_device`, `drm_gpu_scheduler`, `dma_fence` and dozens more structs, one missing definition cascades, so this count is a floor and the iteration of the 2D method (stand-ins until zero errors, 5 rounds for 118 names) was not run. There is therefore no "undefined symbols against the shim" number for 3D; sections 3 and 4 are the substitutes. The 2D closure needed 101 undefined symbols and about 118 names; the 3D closure needs 357 and about 1,240.

## 5. virtio_gpu (Linux `drivers/gpu/drm/virtio`)

14 files, 6,346 raw / 4,780 code lines (M): `virtgpu_vq` 1,592; `virtgpu_ioctl` 789; `virtgpu_plane` 625; `virtgpu_submit` 550 (SPDX MIT); `virtgpu_kms` 420; `virtgpu_display` 412; `virtgpu_prime` 388; `virtgpu_drv` 362; `virtgpu_object` 361; `virtgpu_gem` 317; `virtgpu_vram` 255 (GPL-2.0); `virtgpu_fence` 158; `virtgpu_debugfs` 112; `virtgpu_trace_points` 5 (GPL-2.0). Headers: `virtgpu_drv.h` 570, `virtgpu_trace.h` 56 (GPL-2.0), `include/uapi/linux/virtio_gpu.h` 469 (BSD notice), `include/uapi/drm/virtgpu_drm.h` 281 (MIT).

DRM-family symbols per file (M): `virtgpu_display` 46 and `virtgpu_plane` 17 (KMS), `virtgpu_prime` 20, `virtgpu_object` 17, `virtgpu_drv` 18, `virtgpu_submit` 14; the 3D-relevant files (`ioctl`, `submit`, `vq`, `object`, `gem`, `fence`, `vram`, `kms`) total about 4.7k lines.

What its closure pulls in beyond the driver (M): vendoring only the render side needs 7 MIT/dual files (7,233 lines: `drm_gem`, `drm_prime`, `drm_vma_manager`, `drm_syncobj`, `drm_mm`, `dma-resv`, `drm_print`) and 10 GPL-only files that must be clean-room (6,792 lines): the dma-fence cluster and `dma-buf.c`/`sync_file.c` (4,330 together), `drm_gem_shmem_helper` 1,059, `drm_gem_framebuffer_helper` 622, `drm_gem_atomic_helper` 460, `drm_managed` 321. The KMS part reaches 23 files and 36,581 lines of DRM display code (HPND and MIT) for 76 symbols; a Haiku virtio accelerant does not use KMS. Its base-kernel residual is 105 symbols, all of them also in the amdgpu residual.

RenkuOS baseline (M, `RenkuOS/Source` `5ff8207d90a29b016c2322b8a52366c57263e58b`): `src/add-ons/kernel/drivers/graphics/virtio/virtio_gpu.cpp` 1,037 + `viogpu.h` 450 lines, MIT (J. Duval, 2023), 2D only, three ioctls; accelerant `src/add-ons/accelerants/virtio/` about 570 lines; virtio bus manager `src/add-ons/kernel/bus_managers/virtio/` (VirtioDevice 339, VirtioModule 343, VirtioQueue 428, VirtioPrivate.h 172, virtio_ring.h 165). This is the same finding as 3D-PRIOR-ART.md 6.1. `viogpu.h` already defines the `CTX_*`, `*_3D`, `SUBMIT_3D`, blob command numbers; the driver issues none of them.

## 6. Overlap between the two drivers (M)

| Measure | Value |
|---|---:|
| Link-level undefined symbols: amdgpu / virtio_gpu / both / union | 357 / 245 / **87** / 515 |
| Identifiers: amdgpu / virtio_gpu / both | 1,240 / 564 / **279** |
| Base-kernel residual after vendoring the render core: amdgpu / virtio_gpu / both | 199 / 105 / **105** (virtio is a subset) |
| Render-core DRM files needed (vendored, MIT/dual): amdgpu / virtio_gpu | 27 / 7; all 7 virtio files (`drm_gem`, `drm_prime`, `drm_vma_manager`, `drm_syncobj`, `drm_mm`, `dma-resv`, `drm_print`) are also in the amdgpu set |
| GPL clean-room set (dma-fence cluster, dma-buf, sync_file, drm_managed) | shared: both need it; amdgpu adds `drm_gem_ttm_helper` (155), virtio adds the GEM shmem/fb/atomic helpers (2,141) |

The overlap by link symbols is concentrated in mm/io (13), locking incl. `ww_mutex` (13), base (11), sched/wait (6), GEM (5), exec/suballoc/syncobj (5), dma_fence (5), dma_buf/sync_file (5), DRM core (5), drm_mm (4), dma-mapping (4), dma_resv (4). What is not shared: all of KMS (56 symbols, virtio only), the virtio bus (14, virtio only), TTM (42), drm_sched (22), buddy (7), IDR/xarray usage beyond 2 symbols, workqueue beyond 2 (amdgpu only).

## 7. GPL-only interfaces and the minimal cut (M for the lists, section 8 of 3D-PROJECT.md for the policy)

Policy recap: our code is MIT, the gate fails on any compiled file without an MIT grant (HPND notices via the allow-list), GPL-only code is not copied. Two different things are counted below and must not be conflated: the licence of the *implementing file* (copying it is the problem) and whether the symbol is `EXPORT_SYMBOL_GPL` (a Linux-module policy; irrelevant if the implementation is ours, it only marks interfaces the kernel authors consider GPL-bound).

| Layer / interface | Linux implementation licence | Used by (M) | Unavoidable? | Minimal cut |
|---|---|---|---|---|
| `dma_fence` (`dma-fence.c` 1,221, header `include/linux/dma-fence.h` 799 lines, **GPL-2.0-only**) and `dma-fence-chain` 288, `-array` 332, `-unwrap` 206 | GPL-only (all four) | 14 symbols from amdgpu proper; also required by every MIT consumer: TTM, drm_sched (`gpu_scheduler.h` includes it), `dma_resv`, `drm_syncobj`; embedded by value in `amdgpu_fence`, `drm_sched_fence` | **Yes, as soon as any of TTM/drm_sched/dma_resv/syncobj or `amdgpu_fence` is vendored** | clean-room `struct dma_fence` and the used subset of the API (init, signal, wait, callbacks, context alloc, get_stub), compatible layout for the inline accessors; chain/array/unwrap only if `drm_syncobj`/`amdgpu_sync` timelines are kept. OpenBSD's `dma-fence` is the existing precedent (3D-PROJECT.md section 8) |
| `dma_buf`, `sync_file` (`dma-buf.c` 1,876, `sync_file.c` 407, headers GPL-2.0-only) | GPL-only | 6 symbols (`dma_buf_pin/unpin/map_attachment/unmap_attachment/invalidate_mappings`, `sync_file_create`), reached via `amdgpu_dma_buf.c`, `drm_prime.c`, `amdgpu_cs`; 9 in virtio_gpu | **No** | do not vendor `amdgpu_dma_buf.c` (cut, 685 lines); stub the `dma_buf_*` and `sync_file_*` calls to fail; replace PRIME and sync_file with Haiku areas and a native fence object (this is what 3D-PRIOR-ART.md 7.5 proposes) |
| `dma_resv` (`dma-resv.c`, MIT, but 5 of its 9 symbols are `EXPORT_SYMBOL_GPL`) | MIT | amdgpu_object/ttm/vm/sync/cs | No | vendor `dma-resv.c` unmodified once `dma_fence` is clean-room |
| `drm_managed` (`drm_managed.c` 321, GPL-only) | GPL-only | `ttm_bo_vm` (`__drmm_add_action_or_reset`), virtio (`drmm_kfree`, `drmm_kmalloc`), `drm_gem` | Yes if TTM or `drm_gem.c` is vendored | clean-room (about 4 functions in use) |
| `drm_gem_ttm_helper` (155, GPL-only) | GPL-only | `amdgpu_object` (`drm_gem_ttm_vmap/vunmap/mmap`) | No | 3 trivial functions, write natively |
| GEM shmem / fb / atomic helpers (2,141, GPL-only) | GPL-only | virtio_gpu only | No | not needed by a native virtio driver; clean-room only if Linux's virtio_gpu is hosted |
| `drm_sysfs`, `drm_lease`, `drm_writeback` (1,922, GPL-only) | GPL-only | only through `drm_drv.c`/KMS (the DRM device layer) | No | do not vendor the DRM device layer: replace `drm_drv/file/ioctl/auth` (3,799 lines) with the Haiku devfs interface; the render core needs only 8 symbols from them (`drm_dev_enter/exit/get/put`, `drm_is_current_master`, `drm_memory_stats_is_zero`, `drm_timeout_abs_to_jiffies`) |
| virtio bus API (`virtio_ring`/`virtio.c`) | GPL-only | 14 symbols, 12 `EXPORT_SYMBOL_GPL` | No | map onto the RenkuOS virtio bus manager API (it exists, `bus_managers/virtio`) |
| Base kernel (`mutex`, `ww_mutex`, spinlock, rcu, workqueue, idr, xarray, slab, mm, irq, pci, dma-mapping, firmware loader, printk) | GPL-2.0 (all in-tree), headers GPL | 199 symbols after vendoring the render core, 357 without | The *semantics* are unavoidable; the code is not | write from documented semantics (the 2D shim method), or adapt a BSD-licensed layer (FreeBSD linuxkpi, BSD-2-Clause, section 9) |

Everything else the closure needs from Linux's DRM tree is permissive (M, by file): TTM 11 files 7,325 lines (all MIT or `GPL-2.0 OR MIT`), drm_sched 4 files 2,684 (MIT), `drm_mm` 1,007 (MIT), `drm_buddy.c` 73 + `drivers/gpu/buddy.c` 2,201 (MIT), `drm_exec` 362 and `drm_suballoc` 525 (`GPL-2.0 OR MIT`), `drm_syncobj` 1,687 (MIT), `drm_gem` 1,763 and `drm_prime` 1,118 (MIT), `drm_vma_manager` 422 (`GPL-2.0 OR MIT`), `drm_print` 418, `drm_cache` 353 (MIT), `dma-resv` 818 (MIT). The KMS files are HPND-sell notices (`drm_connector`, `drm_plane`, `drm_crtc`, `drm_framebuffer`, `drm_property`, ...), not literal MIT; they are outside the render core and would need the same allow-list treatment as `drm_dp.h`.

Net (M): keeping GPL out costs a clean-room `dma_fence` (and chain/unwrap if syncobj timelines stay), `drm_managed`, stubs for `dma_buf`/`sync_file`, a Haiku replacement of the DRM device layer, and a base-kernel layer. The Linux sizes of what is replaced: dma-fence cluster 2,047 lines + 799 header, `dma-buf`/`sync_file` 2,283, `drm_managed` 321, `drm_gem_ttm_helper` 155, device layer 3,799.

## 8. What vendoring Linux's generic DRM pieces costs (M, second level)

Roots: the symbols each closure leaves undefined. Descent through permissively licensed files only; GPL-only files are recorded as clean-room and not descended into. Variant R "render core": descent restricted to TTM, drm_sched, mm, buddy, exec, suballoc, syncobj, gem, prime, vma, print, cache, resv; anything else (device layer, KMS) is reported as a symbol demand on the host. Variant F "full": descent through every permissive DRM file (device layer and KMS included).

| | amdgpu R | amdgpu F | virtio R | virtio F | both F |
|---|---:|---:|---:|---:|---:|
| Vendorable files / lines | 27 / 20,756 | 57 / 59,898 | 7 / 7,233 | 53 / 58,178 | 38 / 46,728 |
| of which HPND (KMS) | 0 | 11 | 0 | 15 | 11 |
| GPL-only clean-room files / lines | 8 / 4,806 | 11 / 6,728 | 10 / 6,792 | 13 / 8,714 | 10 / 6,573 |
| Device-layer demand not satisfied (files / lines / symbols) | 4 / 2,935 / 8 | 0 | 23 / 36,581 / 76 | 0 | 0 |
| Residual base-kernel symbols | **199** | 294 | 105 | 261 | 224 |

(The "both F" column is the descent from the 87 symbols both drivers need; the F-variant residuals include symbols from `drm_drv`, `drm_file`, sysfs, of, fbdev, i2c. In variant F the GPL-only stops of virtio add `drm_gem_shmem_helper`, `drm_gem_framebuffer_helper`, `drm_gem_atomic_helper`; those of amdgpu add `drm_gem_ttm_helper`; both add `drm_lease`, `drm_sysfs`, `drm_writeback` through the device layer.) The 199 amdgpu R residual by subsystem: mm/io 58, locking/RCU 25, base 24, device model/vfs 22, idr/xarray 22, sched/time/wait 19, dma-mapping 12, workqueue/kthread 11, other 6. Of the 199, 38 are of one kind (M, by name, from the residual list; the attribution to the vendored TTM and `drm_gem` files is by inspection of those files, not per-symbol tracing): shmem (`shmem_file_setup`, `shmem_read_folio_gfp`, `shmem_truncate_range`, `shmem_write_folio`, 6 in all), shrinker (3), `list_lru_*` (5), folio and page-cache helpers (`__folio_put`, `folio_mark_dirty`, `folio_clear_dirty_for_io`, `set_page_dirty`, `mark_page_accessed`, ...), `split_page`, `vmf_insert_pfn_prot`, `unmap_mapping_range`, `mm_get_unmapped_area`, and the pseudo-filesystem calls (`fc_mount_longterm`, `kern_unmount`, `get_fs_type`, `anon_inode_getfile`). That is the memory-management coupling a TTM/GEM-hosting option inherits.

## 9. Estimates for the three hosting options (E)

Everything in this section is an estimate. Calibrations (M unless noted): the 2D shim cost 0.4 to 0.8k lines for 118 names (4 to 7 lines per name, E from the retired document); FreeBSD linuxkpi at `3439036e119b` (`sys/compat/linuxkpi`, BSD-2-Clause) is **32,925 lines in 51 `.c` files plus 40,761 lines in 310 headers**, with the relevant services as follows (lines): `linux_work.c` 821 + `workqueue.h` 268; `linux_idr.c` 820 + `idr.h` 169; `linux_xarray.c` 446 + `xarray.h` 170; `linux_radix.c` 593; `linux_kthread.c` 181; `linux_schedule.c` 475; `linux_slab.c` 390; `linux_page.c` 773; `linux_lock.c` 184 + `ww_mutex.h` 149; `linux_rcu.c` 461; `linux_interrupt.c` 251; `linux_firmware.c` 251; `linux_pci.c` 2,600; `linux_compat.c` 3,152. FreeBSD's linuxkpi has no dma_fence, dma_buf or dma_resv (the drm-kmod tree carries those), and it is written against FreeBSD kernel primitives, so a Haiku port rewrites most of each file; assume 60 to 100% of the lines are new.

| | 1. Grow the clean-room shim, vendor everything | 2. linuxkpi-style layer (shared) | 3. Haiku-native core, vendor IP and register-level files |
|---|---|---|---|
| What is vendored (unmodified) | the 55-file closure (60.3k) + render-core DRM (20.8k) = **about 81k lines** | same 81k, plus a BSD-2 seed of roughly 5 to 8k source and 3 to 6k header lines | the 14 IP files (17.3k) + core files that are DRM-light (ring, ib, fence, ids, irq, ih, gmc, gart, gfx, sdma, mes, rlc, ucode, psp, atom/bios, hdp, nbio, mmhub, ...): about **43k lines**; not vendored: the 17 files that implement Linux's uapi and memory model (`vm*`, `ttm`, `object`, `gem`, `cs`, `ctx`, `sync`, `job`, `vram_mgr`, `gtt_mgr`, `bo_list`, `sa`, `csa`; 16.9k Linux lines) |
| New or ported hand-written code, amdgpu | header shim for about 1,033 missing identifiers: 4 to 7k; base services for 199 symbols: 3.5 to 6k; clean-room dma_fence cluster, managed, dma_buf stubs: 1.5 to 2.5k; DRM device layer replacement: 1 to 2k; TTM/GEM mm glue (about 38 shmem, shrinker, list_lru, folio, fs_context symbols): 1.5 to 3k; driver-core glue for the 129 cut symbols: 2.5 to 4.5k; Haiku ioctl front: 1 to 1.5k. **Total about 15 to 26k** | port of the relevant linuxkpi subset to Haiku: 6 to 10k; clean-room dma_fence etc.: 1.5 to 2.5k; device layer: 1 to 2k; mm glue: 1 to 2k; driver-core glue: 2.5 to 4.5k; ioctl front 1 to 1.5k. **Total about 13 to 22k**, of which 6 to 10k is the reusable layer | native BO/GART/VM manager (page tables for GMC v11, VMIDs, fixed or simple eviction policy; scope's own figure for the BO substitute is 1.5 to 2.5k): 3 to 5k; submit/ctx/sync/job and a single in-order scheduler per ring: 1.5 to 2.5k; Haiku ioctl front (3D-PRIOR-ART.md 7.5 shape): 1 to 1.5k; driver-core (IP ordering, init/fini, discovery-table use, replacing `amdgpu_device`/`ip`/`discovery`): 2.5 to 4.5k; thin base shim for the roughly 60 to 100 base symbols the kept files use, plus `struct amdgpu_device`-family headers: 1 to 2k; dma_fence-lite, a drm_sched-lite for `amdgpu_ring`/`amdgpu_gfx`/`amdgpu_sdma` (they embed `struct drm_gpu_scheduler` and call `drm_sched_init`; per-file symbol counts 4, 6, 3), `drm_print`-lite: 1.2 to 2k; PSP glue (extend `src/kernel/psp.c` or take `amdgpu_psp.c`): 0.5 to 2k. **Total about 11 to 20k** |
| Marginal cost of virtio_gpu 3D | host Linux virtio_gpu (4.7k relevant lines) over the layer: virtio bus adapter 0.4 to 0.8k, clean-room GEM shmem helper 1 to 1.5k, KMS not used: **about 2 to 4k**, and the existing RenkuOS native driver would be replaced or duplicated | same as 1 (the layer is shared, so the base services are not paid twice): about 2 to 4k | extend the RenkuOS native driver (1.5k now) with contexts, `SUBMIT_3D`, blob, capsets and per-client resources (3D-PRIOR-ART.md 6.3): about **1.5 to 3k**; the shared Haiku interface header is the only code shared with amdgpu |
| GPL exposure | clean-room dma_fence cluster is mandatory; `drm_managed`; base layer; HPND KMS files only if KMS is vendored | same; BSD-2 notice duty for the seed | clean-room `dma_fence`-lite for the kept amdgpu fence/ring files (a subset of the 14 `dma_fence` symbols; no chain/array/unwrap); no dma_buf, no TTM, no `drm_sched` implementation (only the small struct and init calls the ring files use) |
| Rebase cost on a Linux bump | low for the vendored 81k (it is unmodified), but each new Linux internal API use in TTM/sched/amdgpu forces a shim change; patch-point count unknown | same, plus tracking the BSD layer | medium: the IP-to-core ABI (159 symbols, 118 `adev` members) is replaced by hand-written equivalents that must track Linux struct changes in the IP files; the IP files themselves rebase cleanly |
| Largest risks (E) | TTM (shmem, shrinker, folios, eviction) and `ww_mutex` semantics on Haiku; `drm_sched` threads and workqueue timing; the shim ceases to be small (about 1.2k identifiers, 199 services, 27 DRM files, 8 clean-room files); hard to debug failures inside 81k lines of unmodified code | as 1, but a proven layering (FreeBSD runs amdgpu on it) and a reusable result; risk of building a general layer nobody else uses | semantic mismatch between the hand-written VM/BO/ring code and what the kept IP files assume (`amdgpu_ring`/`amdgpu_bo` struct layouts, `amdgpu_vm` calls from `gmc_v11`/`gfx_v11`); less Linux behaviour for free (eviction, residency, preemption) |

## 10. Recommendation (J)

Recommendation: option 3, hybrid, for the amdgpu kernel driver: vendor the 14 IP files and the DRM-light amdgpu helpers unmodified under a thin amdgpu-context shim, and write the memory manager, submission, scheduling and ioctl front natively. Do not build a general linuxkpi layer now; keep the new base-kernel compat headers driver-neutral so that one can grow out of them. Host Linux's virtio_gpu nowhere; extend the RenkuOS native driver for 3D.

Reasons, each tied to a measurement:

1. The entanglement is where the Linux uapi and Linux memory model live, and the 3D plan already declines both. 12 files with 10 or more DRM-family symbols (19.2k lines) carry the DRM entanglement: `amdgpu_ttm`, `gem`, `vm`, `cs`, `object`, `ctx`, `gfx`, `vram_mgr`, `job`, `sync`, `gtt_mgr`, `ring`. 3D-PRIOR-ART.md 7.2 and 7.5 already choose a native Mesa winsys and a Haiku-shaped interface (areas instead of dma-buf, one fence model instead of sync_file/syncobj). With those choices the cs/gem/ctx/sync/prime ioctl semantics are not needed, so hosting them (options 1 and 2) buys fidelity to an interface nobody will call.
2. The part that is hard to write is hardware knowledge, and it is nearly free of DRM. The 14 IP files are 17.3k lines, all MIT, and their own kernel demand is 54 symbols (12 base lib, 9 locking, 9 DRM core, i.e. `drm_printf`/device logging, 5 workqueue, 4 mm, 3 time, 3 device model, 2 dma-mapping, 2 printk, 2 dma_fence, 1 each pci, idr, TTM). None comes from drm_sched, GEM, exec/syncobj, buddy, dma_resv or dma_buf.
3. TTM is the expensive single dependency: 42 link symbols, 98 identifiers, 7.3k vendored lines, and (with `drm_gem`) about 38 memory-management symbols (shmem, shrinker, list_lru, folio, `vmf_insert_pfn_prot`, fs_context) that have no obvious Haiku equivalent. On a 780M with a 4 GiB VRAM carve-out and GTT in system RAM (3D-PROJECT.md section 3.1) the eviction machinery is least valuable. Option 3 avoids TTM, drm_exec/suballoc/syncobj, buddy and the GPL `drm_gem_ttm_helper` entirely (42 + 18 + 7 + 3 = 70 of the 357 link symbols) and reduces drm_sched from 22 symbols to the few that `amdgpu_ring`, `amdgpu_gfx` and `amdgpu_sdma` use (per-file counts 4, 6, 3), which a small sched-lite or a patch absorbs.
4. GPL exposure shrinks to the one unavoidable item: a clean-room `dma_fence`-lite for `amdgpu_fence`/`amdgpu_ring` (a subset of the 14 `dma_fence` symbols, no chain/array/unwrap, no dma_buf, no sync_file). Options 1 and 2 need the whole 8-file, 4.8k-line GPL set re-implemented.
5. The shared layer buys little for virtio_gpu. The overlap is 87 of 245 link symbols and 105 base symbols that a thin shim has to write anyway; what virtio_gpu needs that amdgpu does not (KMS 56 symbols, the virtio bus 14 symbols with 12 GPL-exported, the GPL GEM shmem helpers) is exactly what Haiku already has natively: RenkuOS ships a virtio bus manager, a 1.5k-line MIT driver and an accelerant. Hosting Linux's virtio_gpu would duplicate a working native driver and import 6.8k lines of GPL-only helper behaviour to be re-written. The virtio 3D work (contexts, `SUBMIT_3D`, blobs) is a thin command forwarder; extending the native driver (E: 1.5 to 3k lines) is cheaper than hosting Linux's (E: 2 to 4k plus the layer).
6. Cost is comparable, so the tie-break is risk and licence. The estimates overlap (E: option 1 15 to 26k, option 2 13 to 22k, option 3 11 to 20k hand-written lines), so the totals do not decide it. Option 3 has the smallest unmodified-code surface to debug, the least GPL work, and does not depend on getting TTM's memory-management coupling right first.

What would change the recommendation (J): (a) a decision that Haiku/RenkuOS wants more Linux DRM drivers (Intel, nouveau, others): then option 2's 6 to 10k reusable layer pays back and the render-core 27 files plus clean-room fence cluster become shared assets; the numbers here (199 base symbols, 27 DRM files, 8 clean-room files) are the seed of that layer, and an option 3 driver built now does not preclude it. (b) Evidence that amdgpu's VM/eviction behaviour is needed to run Mesa/RADV correctly on this APU; then keep `amdgpu_vm*` and `amdgpu_object` vendored (6.6k lines, 67 DRM-family symbols per `rep7.py`) and replace only TTM/sched/syncobj/gem/cs. (c) A failed spike (below): if the IP-to-core ABI (159 symbols, 118 `adev` members) turns out to need most of `amdgpu_vm`/`amdgpu_object` semantics, option 3 degenerates toward option 1.

Cheap spike before committing (J, not run here): compile the 14 IP files and the kept helpers against a thin shim and count undefined symbols; the expectation from this document is about 100 base plus about 160 core-interface symbols, the latter provided by the native code. If the base count is far above 100, option 3 is not cheaper than 2.

## 11. Not measured, and caveats

* C1. The build is arm64, not x86_64. Inline-only helpers do not show up as symbols; the identifier surface in section 4 covers them. About 8 arm64-only symbols are in the 357. The x86_64 numbers were not produced (no x86_64 kernel toolchain in the WSL setup).
* C2. The kernel configuration is a defconfig plus the changes listed in section 1. Each disabled feature (DC, KFD/HSA, userptr/HMM, debugfs, tracing, SI/CIK, ISP) removes callers and symbols. Userptr in particular is optional for a first bring-up but RADV uses it for host-pointer memory; with it enabled `mmu_notifier`/`hmm` symbols would be added.
* C3. The identifier surface is a heuristic parse of preprocessed output: typedef, tag, enumerator, macro and function names defined in non-driver headers and spelled in the driver sources. It over-counts generic names (for example `alignment`, `desc`, `edid`, 3 spurious `drm_sched` tags in the overlap), and it does not follow macro expansion. Treat 1,240 and 564 as +/- 5%.
* C4. The shim compile is a first pass; cascades make the 19,608 and 460 floors, not totals. The retired method iterated to zero; that was not done (section 4).
* C5. The closure depends on the cut set. The 129 driver-core symbols (Appendix B) and the 40+ other-ASIC files are decisions, not measurements; a different cut changes the file count (255 uncut, 55 cut).
* C6. Nothing was run on hardware. Whether PSP autoload alone brings up GFX/SDMA/MES on this 780M, whether SMU interaction is needed, hang recovery, and the power/clock behaviour are not addressed. The SMU size (10,134 lines) is a size, not a need.
* C7. Not measured: runtime behaviour of any hosted Linux code on Haiku; stack use of the call chains; libdrm_amdgpu/RADV winsys sizes (3D-PRIOR-ART.md section 5 and 7.2 discuss a native seam); drm-kmod's actual patch volume against Linux; OpenBSD's linuxkpi-like layer (the 12.8k lines / 268 headers in section 9 of the retired document were not re-measured); the Haiku kernel primitives available for `ww_mutex`, RCU, workqueues, shrinkers (RenkuOS headers were not read beyond the virtio files).
* C8. All estimates in section 9 are arithmetic on the M numbers with the stated calibrations. The ranges are wide on purpose. The "lines to write" figures for option 2 assume the FreeBSD layer is rewritten rather than ported mechanically.
* C9. FreeBSD numbers are from a sparse blobless clone of `freebsd/freebsd-src` at `3439036e119b295a9d35114a2e516476a5dab760`, directory `sys/compat/linuxkpi` only.
* C10. `drivers/gpu/buddy.c` (2,201 lines, MIT) was added to the build late; it is in all section 3 to 8 numbers except that its own undefined symbols were folded into the 199 residual only in the final rerun.

## Appendix A. The 55 files and the virtio set

IP (14): `gfx_v11_0 imu_v11_0 sdma_v6_0 mes_v11_0 ih_v6_0 gmc_v11_0 mmhub_v3_0_1 gfxhub_v3_0 hdp_v5_2 nbio_v7_7 psp_v13_0_4 soc21 athub_v3_0 lsdma_v6_0`.
Core seeds (25): `amdgpu_ring ib fence vm vm_pt vm_cpu vm_sdma vm_tlb_fence gart object ttm gem cs ctx sync job ids irq ucode rlc gfx sdma mes gmc ih`.
Additions (16): `amdgpu_atomfirmware bios bo_list csa doorbell_mgr gtt_mgr hdp lsdma mmhub nbio psp reg_access sa vram_mgr wb`, `atom`.
virtio_gpu (14): `virtgpu_debugfs display drv fence gem ioctl kms object plane prime submit trace_points vq vram`.

DRM-family entanglement (M, `rep7.py`): DRM-free files 16 (6,828 lines): `mmhub_v3_0_1 gfxhub_v3_0 hdp_v5_2 nbio_v7_7 athub_v3_0 lsdma_v6_0 amdgpu_irq amdgpu_mes amdgpu_ih amdgpu_doorbell_mgr amdgpu_hdp amdgpu_lsdma amdgpu_mmhub amdgpu_nbio amdgpu_reg_access amdgpu_wb`. Entangled files 39 (53,437 lines). Most entangled (DRM-family symbols / lines): `amdgpu_ttm` 35/3,047; `amdgpu_gem` 34/1,434; `amdgpu_vm` 29/3,310; `amdgpu_cs` 28/1,857; `amdgpu_object` 24/1,754; `amdgpu_ctx` 18/955; `amdgpu_gfx` 17/3,231; `amdgpu_vram_mgr` 15/1,037; `amdgpu_job` 14/515; `amdgpu_sync` 11/512; `amdgpu_gtt_mgr` 11/423; `amdgpu_ring` 10/1,138; then `amdgpu_fence` 9, `gfx_v11_0` 7, `amdgpu_ids` 6, `sdma_v6_0` 5. IP files: `gfx_v11_0` 7, `sdma_v6_0` 5, `gmc_v11_0` 3, `soc21` 3, `imu_v11_0` 2, `mes_v11_0` 2, `ih_v6_0` 1, `psp_v13_0_4` 1; the rest 0.

## Appendix B. What the cut driver-core files must supply (M)

Distinct symbols the 55-file closure needs from cut files (129 from the driver-core group, 25 more from the other-ASIC dispatch sites): `amdgpu_drv.c` 28 (module-parameter globals such as `amdgpu_agp`, `amdgpu_dpm`, `amdgpu_emu_mode`, `amdgpu_disable_cu`, `amdgpu_compute_multipipe`); `amdgpu_device.c` 20 (`amdgpu_device_flush_hdp`, `amdgpu_device_gpu_recover`, `amdgpu_device_aper_access`, `amdgpu_device_enforce_isolation`, `amdgpu_device_get_rev_id`, `amdgpu_device_has_display_hardware`, ...); `amdgpu_ras.c` 14 (RAS hooks, stubbable); `amdgpu_virt.c` 10 (SR-IOV, stub); `amdgpu_amdkfd.c` 7 and `amdgpu_userq.c` 7 (KFD/user-queue hooks, stub); `amdgpu_xgmi.c` 6, `amdgpu_xcp.c` 4, `mes_userqueue.c` 4, `amdgpu_ip.c` 4 (`amdgpu_device_ip_get_ip_block`, `..._wait_for_idle`, `..._soft_reset`), `amdgpu_mca.c` 3, `amdgpu_dma_buf.c` 3, `amdgpu_ring_mux.c` 3, `amdgpu_acpi.c` 2, `amdgpu_umc.c` 2, `amdgpu_jpeg.c` 2, `amdgpu_eviction_fence.c` 2, `amdgpu_preempt_mgr.c` 2, and 1 each from `amdgpu_discovery`, `amdgpu_display`, `amdgpu_dev_coredump`, `amdgpu_ualink`, `amdgpu_securedisplay`, `psp_*` (other versions). Linux sizes of the group: `amdgpu_device` 6,902, `amdgpu_discovery` 4,171, `amdgpu_drv` 3,264, `amdgpu_kms` 2,078, `amdgpu_ras` 5,071, `amdgpu_virt` 2,188, `amdgpu_acpi` 1,759, `amdgpu_userq` 1,595, `amdgpu_xgmi` 1,520, `amdgpu_xcp` 1,143, `amdgpu_ip` 484. Of these only about 20 symbols (the `amdgpu_device_*` and `amdgpu_ip_*` ones) need real behaviour; the module parameters are constants and the RAS/virt/KFD/xGMI hooks are stubs.
