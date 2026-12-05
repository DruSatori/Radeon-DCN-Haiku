# 3D bring-up sequence: GC 11.0.1 (gfx1103) on the Radeon 780M, from the state as found to GFX and SDMA ring fences

Status: research output (phase 3.0 follow-up). Nothing in this document has been run on hardware. It describes what Linux amdgpu does on this chip, so that the sequence can be implemented natively on Haiku without reading Linux. It is written to be implemented in stages, each behind its own write-gate stage (see [DEVELOPER.md](../DEVELOPER.md) and the gate list in `src/kernel/host.h`).

Inputs: [3D-PROJECT.md](../3D-PROJECT.md); the hardware as found in `tests/fixtures/gfx-survey-haiku780.txt` and `tests/fixtures/ipdisc-haiku780.txt`; the existing PSP code `src/kernel/psp.c`; the retired plans `AMDGPU-P1-PLAN.md` and `AMDGPU-PORT-SCOPE.md` at tag `v0.3.0-1`.

## 0. How to read this document

Evidence tags used on every non-trivial statement:

- **(V)** verified in the Linux source at the pinned commit, with `file:line`.
- **(F)** verified by parsing the actual firmware files (linux-firmware tag 20261019, the tag `radeon_dcn_firmware` ships; the TOC hash matches `tools/fetch_firmware.sh`).
- **(D)** derived by arithmetic from (V) data (register shifts, header fields); recompute before relying on it.
- **(I)** inferred; not directly shown by source or hardware. Treat as a hypothesis to test.
- **(?)** unknown; listed again in section 14.

Source: Linux commit `65e4fd942f72a9dba0e4e257290c4fa1aa756854` (a 7.4-rc3 tree), fetched into a scratch directory outside the repository. Paths are relative to `drivers/gpu/drm/amd/`. Abbreviations: `amdgpu/` files are cited by bare name (`gfx_v11_0.c:4973`); `pm/swsmu/` files by their directory.

Licensing note: every Linux file consulted here (the `amdgpu/*.c|h` files, `include/*.h`, `include/asic_reg/**`, `pm/swsmu/**`) carries the AMD MIT permission notice and no GPL text; the register headers were checked the same way. The only GPL-tagged things that Linux's own code pulls in are kernel glue (`linux/*.h`, DRM core, TTM, `drm_sched`, `uapi/linux/kfd_ioctl.h` which `hdp_v5_2.c` and `nbio_v7_7.c` include for two constants), none of which is needed natively. Where this document says "describe, do not paste", it means the structures and formulas below must be re-expressed in new code; register names, offsets and field layouts are facts of the hardware. The firmware blobs are under `LICENSE.amdgpu` (redistributable, not MIT) and ship only in the `radeon_dcn_firmware` package.

Register addressing: a register's BAR5 byte offset is `(segment_base[BASE_IDX] + dword_offset) * 4`. Segment bases come from the IP discovery fixture:

| IP | BASE_IDX 0 | 1 | 2 | 3 | 4 | 5 |
|---|---|---|---|---|---|---|
| GC 11.0.1 (also SDMA0 6.0.1) | 0x1260 | 0xa000 | 0x2402c00 | | | |
| MMHUB 3.0.1 | 0x13200 | 0x1a000 | 0x2408800 | | | |
| OSSSYS (IH) 6.0.1 | 0x10a0 | 0x240a000 | | | | |
| HDP 5.2.1 | 0xf20 | 0x240a400 | | | | |
| NBIF (NBIO 7.7.0) | 0x0 | 0x14 | 0xd20 | 0x10400 | 0x241b000 | 0x4040000 |
| MP0 = MP1 = MP2 (13.0.4) | 0x4000 | 0x16000 | 0xdc0000 | 0xe00000 | 0xe40000 | 0x243fc00 |

Linux uses `gc_11_0_0_*` for all of GC 11.0.1 and SDMA 6.0.1 (`gfx_v11_0.c:36-37`, `sdma_v6_0.c:34-36`), `mmhub_3_0_1_*`, `osssys_6_0_0_*`, `hdp_5_2_1_*`, `nbio_7_7_0_*` and `mp_13_0_4_*`; the only register defined outside those headers is the GC 11.0.1 bootload status (`gfx_v11_0.c:62-63`) and `CGTT_WD_CLK_CTRL` (`gfx_v11_0.c:60-61`). BAR5 is 0x80000 bytes. Every GC, MMHUB, OSSSYS, HDP, MP0 and MP1 register used below is inside BAR5 (checked by script; the byte offsets in the tables reproduce the survey fixture exactly, e.g. `CP_RB0_CNTL` 0x0c104, `MMVM_L2_CNTL` 0x69c00). The exceptions are the NBIO "BIF_BX1", "BIF0" and "GDC0" registers (BASE_IDX 3 and 5): these are SMN-space addresses, accessed on Linux by the PCIE index/data pair at BAR5 bytes 0x38 (`PCIE_INDEX2`) and 0x3c (`PCIE_DATA2`) with the byte address as index (`amdgpu_reg_access.c:363`, indirect read at 590: write index, read it back, read data) (V). The existing `tools/ipdisc -m` path (MM_INDEX at BAR5 byte 0x0, MM_INDEX_HI at dword 6 = byte 0x18, MM_DATA at dword 1 = byte 0x4; `tools/ipdisc/amdgpu_ipdisc.c:36-38`) is the other indirect route.

## 1. Findings that change the plan

1. **Load type is PSP, and only PSP is supported for GC 11.0.1.** The default `amdgpu.fw_load_type=-1` maps to `AMDGPU_FW_LOAD_PSP` (`amdgpu_ucode.c:562-604`, V). RLC-backdoor autoload (type 3) cannot work on this chip: `imu_v11_0_program_rlc_ram` has golden tables only for GC 11.0.0, 11.0.2 and 11.0.3 and warns "Invalid GFX/IMU IP version" for 11.0.1 (`imu_v11_0.c:361-392`, V). DIRECT load only starts the IMU if `amdgpu_dpm > 0` (`gfx_v11_0.c:4992-5000`, V; default is -1, `amdgpu_drv.c:166`). The retired plans' "direct load, then PSP if needed" does not apply to GFX.
2. **There is a new PMFW message the driver must send: `EnableGfxImu` (PPSMC id 0x16, argument 1).** On APUs with PSP loading, `smu_hw_init` sends it before GFX init (`pm/swsmu/amdgpu_smu.c:1968,1992-1995`, `226-237`; `pm/swsmu/smu13/smu_v13_0.c:2112-2121`, V). There is no `PowerUpGfx` message in PMFW 13.0.4 (`pm/swsmu/inc/pmfw_if/smu_v13_0_4_ppsmc.h:54-107`, V). This is what takes the IMU out of reset (the fixture shows `GFX_IMU_CORE_CTRL.CRESET=1`); the exact hardware effect of the message is (I).
3. **The SMU mailbox for this message is `MP1_SMN_C2PMSG_66` (message), `_82` (argument), `_90` (response)** at BAR5 bytes 0x58a08 / 0x58a48 / 0x58a68 (`pm/swsmu/smu13/smu_v13_0_4_ppt.c:1127-1138`, V). The existing display clock manager uses a different mailbox, `C2PMSG_67/83/91` (0x58a0c / 0x58a4c / 0x58a6c), and the existing write gate (`GATE_SMU`) allows only those three registers. A new gate stage is required.
4. **The GC 11.0.1 CP firmware at tag 20261019 is the F32 flavour, not RS64** (F): `gc_11_0_1_pfp.bin`, `_me.bin`, `_mec.bin` all have header version 1.0. Linux enables RS64 only if the PFP header is 2.0 (`gfx_v11_0.c:760-764`, V), so here `rs64_enable=false`: PFP, ME and MEC1 are single images (MEC with a jump table that is skipped under autoload). This removes the whole `config_gfx_rs64` step and the per-pipe stack uploads. A future firmware tag may flip this; the code must read the header (section 7).
5. **The survey read the wrong RLC bootload register.** For GC 11.0.1 Linux polls `RLC_RLCS_BOOTLOAD_STATUS` at dword 0x4e7e (BASE_IDX 1), BAR5 byte **0x3b9f8**, not the generic 0x4e82 (byte 0x3ba08) that the survey tool printed (`gfx_v11_0.c:62-63,3165-3174`, V). Fix `tools/gfx_survey` before using the survey as a regression check.
6. **`boot_time_tmr` is false for PSP 13.0.4**, so Linux does send `SETUP_TMR`; the retired plan said the opposite (`amdgpu_psp.c:187-196` sets `boot_time_tmr = true` as the default; the 13.0.4 case at 272-274 sets it back to false, V). The existing `psp.c` already does LOAD_TOC then SETUP_TMR, which matches Linux.
7. **MES is mandatory in Linux on gfx11** (`amdgpu_discovery.c:3321-3345` sets `enable_mes` and `enable_mes_kiq` unconditionally for GC 11.0.1, V) and it maps the gfx queue through the MES scheduler. There is, however, a register-only CP ring path (`gfx_v11_0_cp_gfx_resume`, `gfx_v11_0.c:3834-3932`, V) that Linux keeps for `amdgpu.async_gfx_ring=0`. It needs no MES, no KIQ, no doorbell (the ring has a `use_doorbell == false` branch, `gfx_v11_0.c:5958-5989`, V). It is the recommended first implementation (I; Linux has not been observed running it without MES started).
8. **SDMA is programmed directly through registers, not MES** (`sdma_v6_0.c:471-618`, V), and on gfx11 SDMA translates through the **GFXHUB**, not MMHUB (`ring->vm_hub = AMDGPU_GFXHUB(0)`, `sdma_v6_0.c:1323`, V). SDMA therefore needs the GFXHUB programmed first.
9. **No GART is required if every GPU-visible buffer lives in the VRAM carve-out** (I): the system aperture covers the FB range, so FB-resident buffers bypass the page tables. The GFXHUB must still be configured (aperture, L1 TLB, L2, context 0 with a minimal table). Linux's rings, write-back page and IH ring live in GART-mapped system memory; that is a choice, not a hardware requirement.
10. **`SYSTEM_APERTURE_HIGH_ADDR = 0x0800003f` is not what Linux would write** (Linux writes `fb_end >> 18 = 0x203fff`); it was programmed by firmware (section 5.3).
11. **The firmware set for GFX is about 1.6 MiB of page-aligned parts plus the 2.5 KiB TOC**; the existing 4 MiB carve-out mapping (`CARVE_MAP`) and its PSP buffer layout must grow (section 7.5).

## 2. Linux's order, for this chip

IP block list (`amdgpu_discovery.c:4037-4101`, V): COMMON (soc21), GMC (gmc_v11_0), IH (ih_v6_0), PSP (psp_v13_0_4), SMU (smu_v13_0 via swsmu), DM (display), GFX (gfx_v11_0), SDMA (sdma_v6_0), RAS, VCN/JPEG, MES (mes_v11_0). PSP and SMU are in the list because the load type is PSP.

`amdgpu_device_ip_init` (`amdgpu_device.c:2377`, V):

| # | Step | Where | Native section |
|---|---|---|---|
| 1 | `sw_init` per block; right after each: COMMON `hw_init`; GMC `mem_scratch_init`, `hw_init`, `wb_init` (GART enabled here, before PSP) | 2377-2475 | 4, 5 |
| 2 | `amdgpu_ib_pool_init`, `amdgpu_ucode_create_bo` | 2467-2475 | 8 |
| 3 | `hw_init_phase1`: COMMON (already done), **IH** `hw_init` | 2195-2223 | 6 |
| 4 | `amdgpu_device_fw_loading`: **PSP `hw_init`** (`psp_load_fw`: ring, TOC, TMR, all non-PSP firmware, RLC autoload); SMU firmware load is a no-op for swsmu APUs (`amdgpu_dpm.c:669-676`) | 2250-2290 | 8 |
| 5 | `hw_init_phase2` in list order: **SMU `hw_init`** (sends `EnableGfxImu`), DM, **GFX `hw_init`** (wait autoload, GFXHUB, CP, MES KIQ, rings), **SDMA `hw_init`**, VCN, JPEG, MES (no-op, already up) | 2225-2248 | 9, 10, 11 |
| 6 | `late_init`: GMC (VM invalidate engine allocation), COMMON (selfring doorbell aperture), then clock-gating then power-gating GATE (GFX CGCG/MGCG, GFXOFF allow) | 2751-2780 | 13 |

The two ring-self-tests Linux runs: `gfx_v11_0_ring_test_ring` and `sdma_v6_0_ring_test_ring` inside the block `hw_init`; the IB tests run later, from `amdgpu_ib_ring_tests` (section 12).

## 3. Recommended native order (the sequence to implement)

Staged so each stage can be proven before the next; gate stage names are proposals.

| Stage | Action | Gate stage (new) | Sections |
|---|---|---|---|
| S0 | Read-only checks and placement arithmetic (FB base, FB offset, size) | read-only | 5.1 |
| S1 | Carve-out layout for all GPU-visible buffers; zero them | none | 5.5, 7.5 |
| S2 | PSP session: ring, LOAD_TOC, SETUP_TMR, 17 x LOAD_IP_FW in Linux order, AUTOLOAD_RLC (and DMUB in the same session) | `GATE_PSP_FW` (the PSP mailbox registers are already allowed under `GATE_DMUB`; this stage adds the new carve-out windows) | 7 |
| S3 | SMU: check MP1 flags, `EnableGfxImu(1)` via mailbox 66/82/90 | `GATE_SMU_GFX` | 8 |
| S4 | Poll RLC bootload complete and CP idle | read-only | 9.1 |
| S5 | GFXHUB programming and TLB flush | `GATE_GC_HUB` | 5.3, 5.4 |
| S6 | Golden registers, constants, CSIB (optional) | `GATE_GC` | 9.3-9.5 |
| S7 | CP gfx ring (register path), unhalt, optional clear state; ring test | `GATE_GC_RING` | 9.6, 12 |
| S8 | SDMA unhalt, queue 0, ring test | `GATE_SDMA` | 10, 12 |
| S9 | (later) MMHUB per Linux, GART, IH + MSI, MES, doorbells | `GATE_IRQ`, ... | 5, 6, 9.7 |

## 4. COMMON, NBIO and HDP (soc21 / nbio_v7_7 / hdp_v5_2)

`soc21_common_hw_init` (`soc21.c:967-985`, V) runs, in order: `amdgpu_nbio_program_aspm`; `nbio.init_registers`; `nbio.remap_hdp_registers`; `nbio.enable_doorbell_aperture(true)`. `soc21_common_late_init` (`soc21.c:919-955`) later enables the doorbell self-ring aperture.

| Function | Registers (NBIO 7.7.0) | Effect | Needed for the self-test? |
|---|---|---|---|
| `nbio_v7_7_init_registers` (`nbio_v7_7.c:236-255`) | `BIF0_PCIE_MST_CTRL_3` (SMN, BASE_IDX 5): set bits 27 (`CI_SWUS_MAX_READ_REQUEST_SIZE_MODE`) and 28 (`..._PRIV`); `RCC_DEV0_EPF5_STRAP4` (BASE_IDX 5): clear bit 23 | PCIe read request sizing | No (performance) |
| `nbio_v7_7_remap_hdp_registers` (`nbio_v7_7.c:30-35`) | `BIF_BX0_REMAP_HDP_MEM_FLUSH_CNTL` (0x12d, idx 2, BAR5 0x3934), `..._REG_FLUSH_CNTL` (0x12e, 0x3938): value `remap_offset + {0,4}`; remap offset = 0x80000 - 0x1000 = 0x7f000 for 4 KiB pages (`nbio_v7_7.c:334-345`; the two KFD constants live in a GPL-tagged uapi header, not verified here) | exposes the HDP flush register at BAR5+0x7f000 | No |
| `nbio_v7_7_enable_doorbell_aperture` (`nbio_v7_7.c:107-117`) | `RCC_DEV0_EPF0_0_RCC_DOORBELL_APER_EN` (0xc0, idx 2, BAR5 0x3780) bit 0 = 1 | doorbell BAR routing | Only if doorbells are used |
| `nbio_v7_7_enable_doorbell_selfring_aperture` (`nbio_v7_7.c:119-143`, from `late_init`) | `BIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_*` (idx 2, BAR5 0x3850...) | lets the GPU ring its own doorbells | Only with doorbells |
| `nbio_v7_7_sdma_doorbell_range` (`nbio_v7_7.c:64-85`) | `GDC0_BIF_CSDMA_DOORBELL_RANGE` (SMN, idx 3): OFFSET (bits 2+), SIZE (bits 16+) | SDMA doorbell window | Only with doorbells |
| `nbio_v7_7_ih_doorbell_range` (`nbio_v7_7.c:145-166`) | `GDC0_BIF_IH_DOORBELL_RANGE` (SMN, idx 3), size 2 | IH rptr doorbell | Only with IH doorbell |
| `nbio_v7_7_ih_control` (`nbio_v7_7.c:168-189`), called by IH init | `BIF_BX1_INTERRUPT_CNTL2` (SMN, idx 5) = `dummy_page_addr >> 8`; `BIF_BX1_INTERRUPT_CNTL`: `IH_DUMMY_RD_OVERRIDE`=0 (bit 0), `IH_REQ_NONSNOOP_EN`=0 (bit 3) | MSI dummy-read page | Only with IH |

HDP 5.2.1: Linux's HDP flush is `hdp_v5_2_flush_hdp` (`hdp_v5_2.c:30-52`, V): write 0 to the remapped `HDP_MEM_FLUSH_CNTL`, then read `RCC_CONFIG_MEMSIZE` to post it. **On x86-64 APUs `amdgpu_device_flush_hdp` returns immediately** (`amdgpu_device.c:6541-6547`, V) because Linux maps the carve-out through its system physical address (`gmc_v11_0_mc_init` sets `aper_base = FB_OFFSET << 24` for APUs, `gmc_v11_0.c:687-720`, V), not through BAR0, so the HDP is not in the path. The existing Haiku code reaches the carve-out through BAR0 aliasing (`gHost.carve`, `host.h`); CPU writes through BAR0 do traverse HDP, so either map the same pages by their system physical address (0x760000000 + offset; I) or flush by writing the remapped register (BAR5 + 0x7f000, value 0; the register address is (I)) and posting a read. No `HDP_*` register needs programming for GFX.

`RCC_CONFIG_MEMSIZE` (idx 2, BAR5 0x378c) reads 0x1000 = 4096 MiB in the ipdisc fixture; this is `mc_vram_size`.

Doorbells: Linux uses doorbells for every GFX, compute, MES, SDMA and IH ring. Doorbell indices (`amdgpu_doorbell.h:186-215`, V; ring values are stored `<< 1`): KIQ 0x0, MEC rings 0x3.., MES ring0 0xb, MES ring1 0xc, GFX ring0 0x8b, GFX ring1 0x8c, SDMA0 0x100, IH 0x178. Whether the doorbell BAR exists and can be mapped on Haiku is (?): the survey lists BAR5 only; add the full BAR list to the survey. The register-only path avoids doorbells entirely.

## 5. GMC v11: memory controller, MMHUB 3.0.1 and GFXHUB 3.0

### 5.1 Placement arithmetic (all (V), `gmc_v11_0.c:656-720`, `amdgpu_gmc.c:221-352`)

Inputs read from hardware (BAR5; values from the fixture): `MMMC_VM_FB_LOCATION_BASE` 0x8000, `..._TOP` 0x80ff, `MMMC_VM_FB_OFFSET` 0x760, `RCC_CONFIG_MEMSIZE` 4096 MiB.

- `vram_start = FB_LOCATION_BASE << 24 = 0x80_0000_0000`; `vram_end = vram_start + 4 GiB - 1 = 0x80_ffff_ffff`; `fb_start/fb_end` equal these.
- `vram_base_offset = FB_OFFSET << 24 = 0x7_6000_0000` (physical address of the carve-out). `mc2pa(mc) = mc - vram_start + vram_base_offset` (`amdgpu_gmc.c:1301`).
- AGP disabled: `agp_start = 0xffffffffffff`, `agp_end = 0` (`amdgpu_gmc.c:405-411`); AGP is only enabled for `amdgpu.agp=1` on GC < 11.5 (`gmc_v11_0.c:656-670`).
- GART: size defaults to 512 MiB (`amdgpu_gmc_set_gart_size(adev, SZ_512M)`, `gmc_v11_0.c:716`); placement HIGH: `gart_start = (min(mc_mask, 0x7fffffffffff) - size + 1) & ~(4 GiB - 1) = 0x7fff_0000_0000`, `gart_end = start + size - 1` (D from `amdgpu_gmc.c:310-352`). The MC address mask is 48 bit (`gmc_v11_0.c:827`). A much smaller GART is fine natively.
- GART table: `num_pages * 8` bytes of VRAM (`gmc_v11_0.c:723-742`, `amdgpu_gart.c:263-278`); the table is first filled with `gart_pte_flags` (MTYPE UC, executable) so unmapped entries are invalid-but-typed.

### 5.2 MMHUB (`mmhub_v3_0_1_gart_enable`, `mmhub_v3_0_1.c:367-381`, called from `gmc_v11_0_gart_enable`, `gmc_v11_0.c:912-941`)

Linux's order inside it: GART aperture regs, system aperture regs, TLB, L2 cache, enable context 0, disable the context-1 identity aperture, VMID 1-14 config, invalidation address ranges; then HDP flush, `set_fault_enable_default`, and a TLB flush of VMID 0 on hub MMHUB0.

| Register | dword | idx | BAR5 byte | Value |
|---|---|---|---|---|
| `MMVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32/HI32` | 0x7ab / 0x7ac | 1 | 0x69eac / 0x69eb0 | `(PA of the table) | 1`, split LO/HI. The PDE is the table's **physical** address (mc2pa) with VALID (bit 0); `get_vm_pde` converts VRAM MC addresses to PA (`gmc_v11_0.c:449-455`, `amdgpu_gmc.c:142-157`) |
| `MMVM_CONTEXT0_PAGE_TABLE_START_ADDR_LO32/HI32` | 0x7cb / 0x7cc | 1 | 0x69f2c / 0x69f30 | `gart_start >> 12`, `gart_start >> 44` |
| `MMVM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32/HI32` | 0x7eb / 0x7ec | 1 | 0x69fac / 0x69fb0 | `gart_end >> 12`, `gart_end >> 44` |
| `MMMC_VM_AGP_BASE / BOT / TOP` | 0x8f0 / 0x8ef / 0x8ee | 1 | 0x6a3c0 / 0x6a3bc / 0x6a3b8 | `0`, `0xffffff` (=`agp_start>>24` truncated to 24 bits), `0` (BOT > TOP disables) (D) |
| `MMMC_VM_SYSTEM_APERTURE_LOW_ADDR` | 0x8f1 | 1 | 0x6a3c4 | `min(fb_start, agp_start) >> 18` = `0x200000` |
| `MMMC_VM_SYSTEM_APERTURE_HIGH_ADDR` | 0x8f2 | 1 | 0x6a3c8 | `max(fb_end, agp_end) >> 18` = `0x203fff` |
| `MMMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_LSB/MSB` | 0x8d8 / 0x8d9 | 1 | 0x6a360 / 0x6a364 | PA of a 4 KiB "mem scratch" page in VRAM `>> 12`, `>> 44` (target of unmapped aperture accesses) |
| `MMVM_L2_PROTECTION_FAULT_DEFAULT_ADDR_LO32/HI32` | 0x70f / 0x710 | 1 | 0x69c3c / 0x69c40 | a dummy system page's bus address `>> 12`, `>> 44` |
| `MMVM_L2_PROTECTION_FAULT_CNTL2` | 0x709 | 1 | 0x69c24 | read-modify-write: set `ACTIVE_PAGE_MIGRATION_PTE_READ_RETRY` |
| `MMMC_VM_MX_L1_TLB_CNTL` | 0x8f3 | 1 | 0x6a3cc | RMW: `ENABLE_L1_TLB`=1 (bit 0), `SYSTEM_ACCESS_MODE`=3 (bits 4:3), `SYSTEM_APERTURE_UNMAPPED_ACCESS`=0 (bit 5), `ENABLE_ADVANCED_DRIVER_MODEL`=1 (bit 6), `ECO_BITS`=0 (bits 10:7), `MTYPE`=UC=3 (bits 12:11). From the fixture start 0x501 this gives **0x1859** (D) |
| `MMVM_L2_CNTL` | 0x700 | 1 | 0x69c00 | RMW: `ENABLE_L2_CACHE`=1, `ENABLE_L2_FRAGMENT_PROCESSING`=0, `ENABLE_DEFAULT_PAGE_OUT_TO_SYSTEM_MEMORY`=1 (bit 11), `L2_PDE0_CACHE_TAG_GENERATION_MODE`=0, `PDE_FAULT_CLASSIFICATION`=0, `CONTEXT1_IDENTITY_ACCESS_MODE`=1 (bit 19), `IDENTITY_MODE_FRAGMENT_SIZE`=0. From 0x00080602: **0x00080e01** (D) |
| `MMVM_L2_CNTL2` | 0x701 | 1 | 0x69c04 | RMW: set `INVALIDATE_ALL_L1_TLBS` (bit 0) and `INVALIDATE_L2_CACHE` (bit 1) |
| `MMVM_L2_CNTL3` | 0x702 | 1 | 0x69c08 | `0x80100007` base with `BANK_SELECT`=9 (bits 5:0), `L2_CACHE_BIGK_FRAGMENT_SIZE`=6 (bits 18:15): **0x80130009** (D). (`translate_further` is false here: `BANK_SELECT`=12, frag 9 otherwise.) |
| `MMVM_L2_CNTL4` | 0x718 | 1 | 0x69c60 | `0xc1` base with `VMC_TAP_PDE/PTE_REQUEST_PHYSICAL` (bits 6, 7) = 0: **0x00000001** (D) |
| `MMVM_L2_CNTL5` | 0x71e | 1 | 0x69c78 | `0x3fe0`, `L2_CACHE_SMALLK_FRAGMENT_SIZE`=0: **0x00003fe0** (D) |
| `MMVM_CONTEXT0_CNTL` | 0x740 | 1 | 0x69d00 | RMW: `ENABLE_CONTEXT`=1, `PAGE_TABLE_DEPTH`=0, `RETRY_PERMISSION_OR_INVALID_PAGE_FAULT`=0. From 0x01fffe00: **0x01fffe01** (D) |
| `MMVM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR_LO32/HI32` | 0x712 / 0x713 | 1 | 0x69c48 / 0x69c4c | `0xffffffff` / `0xf` |
| `MMVM_L2_CONTEXT1_IDENTITY_APERTURE_HIGH_ADDR_*`, `..._PHYSICAL_OFFSET_*` | 0x714-0x717 | 1 | 0x69c50-0x69c5c | 0 |
| `MMVM_CONTEXT1..15` (CNTL +1 dword apart, PT base/start/end +2 dwords apart) | 0x741.., 0x7ad.., 0x7cd.., 0x7ed.. | 1 | 0x69d04.., 0x69eb4.., 0x69f34.., 0x69fb4.. | Only for VMIDs 1-14 (user VMs). Not needed for kernel rings on VMID 0 |
| `MMVM_INVALIDATE_ENG0..17_ADDR_RANGE_LO32/HI32` | 0x787 + 2*n / +1 | 1 | 0x69e1c + 8*n | `0xffffffff` / `0x1f` for n = 0..17 |
| `MMVM_L2_PROTECTION_FAULT_CNTL` | 0x708 | 1 | 0x69c20 | `set_fault_enable_default(true)`: sets the eleven `*_PROTECTION_FAULT_ENABLE_DEFAULT` bits (shifts 2..12) (`mmhub_v3_0_1.c:414-450`) |

Flush (`gmc_v11_0_flush_gpu_tlb`, `gmc_v11_0.c:224-318`, V): invalidate engine 17 is used for GART flushes. Request value for VMID 0, flush type 0: `PER_VMID_INVALIDATE_REQ = 1<<vmid` (bits 15:0) | `FLUSH_TYPE` (bits 18:16) | `INVALIDATE_L2_PTES/PDE0/PDE1/PDE2/L1_PTES` (bits 19..23) = **0x00f80001** (D from `mmhub_v3_0_1.c:82-98`, shifts at `mmhub_3_0_1_sh_mask.h:5900-5909`). Direct-register path (used before KIQ/MES are up): for MMHUB acquire `MMVM_INVALIDATE_ENG17_SEM` (0x762, BAR5 0x69d88) by reading until bit 0 is 1, write `MMVM_INVALIDATE_ENG17_REQ` (0x774, 0x69dd0), poll `MMVM_INVALIDATE_ENG17_ACK` (0x786, 0x69e18) for `1<<vmid` up to 100 ms (`usec_timeout`, `amdgpu.h:278`), write the semaphore to 0. For GFXHUB there is no semaphore; the registers are `GCVM_INVALIDATE_ENG17_REQ/ACK` (0x16bc/0x16ce, idx 0, BAR5 0xa470/0xa4b8). The GFXHUB flush returns without doing anything if GC is not powered (`gfx.is_poweron` false, `gmc_v11_0.c:241`). On an APU the MMHUB path additionally does a "private invalidation" only if `vm_l2_bank_select_reserved_cid2` is set, which is not set for MMHUB 3.0.1.

What can go wrong: a single GART PTE or page-table address outside the 48-bit hole faults every client; VMID 0 faults are fatal for MP0 (PSP) and DCN DMUB traffic because they share MMHUB; the 0x1859 L1 TLB value changes `SYSTEM_ACCESS_MODE` from 0 to 3, which makes accesses outside `[LOW, HIGH]` and outside the GART go through the (empty) default path. Do the narrow `HIGH` rewrite only after confirming that nothing the PSP, DMUB or DCN uses lies outside the FB aperture or the GART.

### 5.3 SYSTEM_APERTURE_HIGH = 0x0800003f, explained as far as it can be

- The register has a 30-bit `LOGICAL_ADDR` field in 256 KiB units (Linux shifts addresses by 18; `mmhub_3_0_1_sh_mask.h:7234-7238`, V). `LOW = 0x00200000` is exactly `0x80_0000_0000 >> 18`, i.e. the FB base, so the unit is right (D).
- Linux's formula gives `HIGH = 0x203fff` for this FB (fb_end `0x80_ffff_ffff`). The fixture value decodes to `0x0800003f << 18 = 0x2000_00fc_0000`: bit 27 plus 0x3f. That is 32 TiB + 0xfc0000, beyond the start of the VM address hole (0x8000_0000_0000 for this 3-level VM, `amdgpu_gmc.h:36-39`) and beyond anything the box maps. It is therefore not an end-of-FB value.
- Interpretation (I): firmware (SBIOS/VBIOS init, or the PMFW/PSP) wrote an "everything above the FB base" style sentinel so the aperture is wide open; as long as `HIGH >= LOW` the aperture is enabled. There is no Linux code that produces this value, so it was not written by a Linux-compatible driver. The scan-out path does not depend on it (DCN has its own `DCN_VM_*` copies).
- Native recommendation: when programming MMHUB per section 5.2, write Linux's values. When not programming MMHUB (first stage), leave it. The GFXHUB register file reads zero in the fixture (GC unpowered), so there the Linux values are simply written (section 5.4).

### 5.4 GFXHUB 3.0 (GC `GCMC_*`/`GCVM_*`), done by the GFX block, **after** the IMU/RLC have powered GC

`gfx_v11_0_gfxhub_enable` (`gfx_v11_0.c:4812-4831`, V) calls `gfxhub_v3_0_gart_enable` (`gfxhub_v3_0.c:357-390`), then flushes HDP (no-op on this APU), `gfxhub_v3_0_set_fault_enable_default` (414-450), and `flush_gpu_tlb(0, GFXHUB(0), 0)`. The content is the same as the MMHUB table with the GC register names and these differences:

| Item | GFXHUB value |
|---|---|
| Registers | `GCMC_VM_*` and `GCVM_*`, BASE_IDX 0: `GCMC_VM_FB_LOCATION_BASE/TOP` 0x1678/0x1679 (BAR5 0xa360/0xa364), `GCMC_VM_FB_OFFSET` 0x15a7 (0xa01c), `GCMC_VM_AGP_BASE/BOT/TOP` 0x167c/0x167b/0x167a (0xa370/0xa36c/0xa368), `GCMC_VM_SYSTEM_APERTURE_LOW/HIGH_ADDR` 0x167d/0x167e (0xa374/0xa378), `..._DEFAULT_ADDR_LSB/MSB` 0x15a8/0x15a9 (0xa020/0xa024), `GCMC_VM_MX_L1_TLB_CNTL` 0x167f (0xa37c), `GCVM_L2_CNTL..5` 0x15bc,0x15bd,0x15be,0x15d4,0x15da (0xa070,0xa074,0xa078,0xa0d0,0xa0e8), `GCVM_CONTEXT0_CNTL` 0x1688 (0xa3a0), `GCVM_CONTEXT0_PAGE_TABLE_BASE/START/END_ADDR_LO32` 0x16f3/0x1713/0x1733 (0xa54c/0xa5cc/0xa64c; HI32 is +1 dword), `GCVM_L2_PROTECTION_FAULT_CNTL/CNTL2/STATUS/DEFAULT_ADDR` 0x15c4/0x15c5/0x15c8/0x15cb (0xa090/0xa094/0xa0a0/0xa0ac), `GCVM_INVALIDATE_ENG17_REQ/ACK/SEM` (above) |
| `GCVM_L2_PROTECTION_FAULT_CNTL2` | also sets `ENABLE_RETRY_FAULT_INTERRUPT` (bit 19); the `ACTIVE_PAGE_MIGRATION_PTE_READ_RETRY` bit is bit 18 |
| `GCVM_L2_CNTL3` | base `0x80120007` (not `0x80100007`); result still **0x80130009** since both fields are overwritten (D, `gc_11_0_0_default.h:1256`) |
| `GCMC_VM_FB_LOCATION_BASE/TOP`, `FB_OFFSET` | Linux **does not write** these on bare metal; it reads FB location from the MMHUB (`gmc_v11_0.c:656-670`). The fixture shows them 0 (GC unpowered). Under PSP loading the IMU firmware must set them (I): after the IMU boots, expect 0x8000 / 0x80ff / 0x760. If they read 0, write them (Linux does exactly that for SR-IOV VFs, `gfxhub_v3_0.c:360-370`, V). |
| Extra | `gfxhub_v3_0_set_fault_enable_default` first sets `CP_DEBUG.CPG_UTCL1_ERROR_HALT_DISABLE`=1 (`CP_DEBUG` 0x1e1f, BAR5 0xc1fc) so a GC page fault does not halt the CP |

GFXHUB hardware default is a disabled hub (L1 TLB 0, context 0 off). The recommended GART for the carve-out-only design: 1 context-0 table of 4 KiB (512 PTEs = 2 MiB GART) in the carve-out, base `PA | 1`, start/end at any 4 KiB-aligned range outside the FB aperture, e.g. `0x7fff_0000_0000 .. +2 MiB - 1` (I). Every FB-resident ring, fence and MQD address is then reached through the system aperture. The GART PTE format, if system memory is later mapped: bit 0 VALID, 1 SYSTEM, 2 SNOOPED, 4 EXEC, 5 READ, 6 WRITE, 11:7 fragment, 47:12 physical page, 50:48 MTYPE; Linux's `gart_pte_flags` = MTYPE UC (3<<48) | EXEC (PTE/PDE bit layout comment at `gmc_v11_0.c:418-447`, `gart_pte_flags` at 738, V).

### 5.5 Memory the later steps need (all in the carve-out)

Linux allocates these in GTT (system memory through the GART) or VRAM; natively put all of them in the carve-out and treat the MC address as `fb_mc_base + CARVE_OFFSET + off` (what `psp.c` already does):

- firmware staging buffer (section 7.5), PSP ring (4 KiB), PSP fence (4 KiB), PSP command buffer (4 KiB, 1 KiB used), PSP TOC buffer (1 MiB, size `PSP_1_MEG`), TMR (size from the TOC; Linux aligns it to 1 MiB, `amdgpu_psp.h:40-41`);
- write-back page(s) (4-byte slots: ring rptr, wptr shadow, fence, scratch; 8-byte aligned for 64-bit wptr), GART table, the 4 KiB "mem scratch" page and a dummy page, GFX ring (8 KiB is Linux's default: `max_dw`=1024 dwords x 4 bytes x 2 hw submissions, `amdgpu_ring.c:211-300`, `amdgpu_drv.c:181`), SDMA ring (8 KiB), IH ring (256 KiB, `amdgpu_ih.h:30`), MQDs and MES buffers if MES is used.

## 6. IH 6.0.1 and MSI/MSI-X

IH is not needed for the polled self-test. It is needed for any later interrupt work. `ih_v6_0_hw_init` (`ih_v6_0.c:342-440`, V) after `sw_init` (618-680):

1. `amdgpu_irq_init` (`amdgpu_irq.c:358-414`, V), called from IH `sw_init`: **request exactly one vector** with `pci_alloc_irq_vectors(1, 1, PCI_IRQ_ALL_TYPES)`; the PCI core order is MSI-X, then MSI, then INTx; Linux then installs a shared handler on vector 0. The fixture shows both capabilities present and disabled: MSI (64-bit, 4 vectors capable) and MSI-X (4 entries, table at BAR5+0x42000, PBA at BAR5+0x43000), and `COMMAND.BUSMASTER=1`. Linux also calls `pci_set_master` in `ih_v6_0_irq_init`. One MSI or MSI-X message is enough (IH raises a single message); `IH_RB_CNTL.RPTR_REARM` is set when MSI is in use.
2. Disable interrupts: for each ring, clear `RB_ENABLE` (and `ENABLE_INTR` for ring 0) (`ih_v6_0.c:127-188`).
3. `nbio.ih_control` (section 4): `BIF_BX1_INTERRUPT_CNTL2 = dummy_page_addr >> 8` (a valid system bus address page, 40-bit); `INTERRUPT_CNTL`: `IH_DUMMY_RD_OVERRIDE`=0, `IH_REQ_NONSNOOP_EN`=0.
4. `IH_CHICKEN.MC_SPACE_GPA_ENABLE` (bit 4, `IH_CHICKEN` 0x18d, BAR5 0x48b4; fixture 0x36): Linux sets it **only** for DIRECT/backdoor loading, where the ring uses a bus address. **With PSP loading Linux uses `use_bus_addr = false`**: the ring is a GPU-virtual (GTT) allocation addressed with `MC_SPACE=4` (`ih_v6_0.c:633`, comment "until ih_chicken is programmed ... by psp bl", V). Natively the ring goes in the carve-out and keeps `MC_SPACE=4`; whether a host write to `IH_CHICKEN` sticks under PSP loading is (?).
5. Ring 0 registers (OSSSYS, BASE_IDX 0; offsets reproduce the survey): `IH_RB_BASE` 0x81 (BAR5 0x4484) = `ring_mc >> 8`; `IH_RB_BASE_HI` 0x82 (0x4488) = `(ring_mc >> 40) & 0xff`; `IH_RB_CNTL` 0x80 (0x4480); `IH_RB_WPTR_ADDR_LO/HI` 0x86/0x85 (0x4498/0x4494) = write-back address (hi masked to 16 bits); `IH_RB_WPTR` 0x84 (0x4490) = 0; `IH_RB_RPTR` 0x83 (0x448c) = 0; `IH_DOORBELL_RPTR` 0x87 (0x449c): ENABLE=0 for the register path, or offset `0x178<<1` + enable. `IH_RB_CNTL` fields: `RB_ENABLE` bit 0; `RB_SIZE` bits 5:1 = `log2(ring_bytes/4)` (256 KiB -> 16); `WPTR_WRITEBACK_ENABLE` bit 8; `WPTR_OVERFLOW_ENABLE` bit 16; `ENABLE_INTR` bit 17 (ring 0 only); `MC_SNOOP` bit 20 = 1; `RPTR_REARM` bit 21 (= 1 with MSI/MSI-X); `MC_RO` bit 22 = 0; `MC_VMID` bits 27:24 = 0; `MC_SPACE` bits 30:28 = 4 (2 for a bus address); `WPTR_OVERFLOW_CLEAR` bit 31. Example for ring 0 with MSI: setup value `0xc0310120` (D), then the enable sequence writes `RB_ENABLE=1` with clear=0 (`0x40310121`), again with clear=1 (`0xc0310121`), then clear=0 plus `ENABLE_INTR` (`0x40330121`) (`ih_v6_0.c:127-188`, D). The fixture shows `0x40610000`: `MC_SPACE`=4, overflow-enable, rearm and MC_RO set, ring off.
6. Ring 1 (dGPU only) is not created on APUs (`ih_v6_0.c:641-651`). `IH_STORM_CLIENT_LIST_CNTL.CLIENT18_IS_STORM_CLIENT`=1, `IH_INT_FLOOD_CNTL.FLOOD_CNTL_ENABLE`=1, `IH_MSI_STORM_CTRL.DELAY`=3, then enable. Finally `force_update_wptr_for_self_int(threshold 0, timeout 8)` (`ih_v6_0.c:93-118`).
7. Entry format: 32 bytes (8 dwords); dw0 = client_id [7:0], src_id [15:8], ring_id [23:16], vmid [27:24], vmid_src [31]; dw1/dw2 timestamp; dw3 = pasid [15:0]; dw4..dw7 = src_data (`amdgpu_ih.c`, decode helper, V). Read wptr from the write-back memory; on overflow (bit 0 of that wptr, `IH_RB_WPTR__RB_OVERFLOW`; corrected, the earlier text said bit 31, which is `IH_RB_CNTL.WPTR_OVERFLOW_CLEAR`, `46f8f53`), re-read the register, set rptr to `(wptr + 32) & mask` and pulse `WPTR_OVERFLOW_CLEAR` (`ih_v6_0.c:471-516`). After consuming, write rptr (`IH_RB_RPTR` or the doorbell) (`ih_v6_0.c:552-576`).
8. Client ids for the self-test sources: GFX CP end-of-pipe client `SOC21_IH_CLIENTID_GRBM_CP` 0x14, src 181 (0xb5); SDMA trap/fence client `SOC21_IH_CLIENTID_GFX` 0x0a, src 49 (0x31) and 67 (0x43) (`soc15_ih_clientid.h:84-110`, `ivsrcid/gfx/irqsrcs_gfx_11_0_0.h`, V). Enabling CP/SDMA to raise these is separate (`CP_INT_CNTL_RING0`, `SDMA0_CNTL.TRAP_ENABLE`).

What can go wrong: the ring address must be reachable by the IH with `MC_SPACE=4` (VMID 0, so inside the system aperture/FB or the GART); the dummy-page bus address must be real DRAM; MSI storms if rptr is not rearmed.

## 7. Firmware loading: PSP 13.0.4, TOC, TMR, autoload

### 7.1 What Linux does (V)

`psp_hw_init` (`amdgpu_psp.c:4151-4175`) -> `amdgpu_ucode_init_bo` -> `psp_load_fw` (4060-4150):

1. `psp_ring_init` (4 KiB ring buffer, fence buffer zeroed); `psp_hw_start` (3395-3520): all `bootloader_load_*` return immediately because `MP0_SMN_C2PMSG_81 != 0` (sOS alive; `psp_v13_0_4.c:61-69`); `psp_ring_create(KM)` (`psp_v13_0_4.c:223-290`); then, because `psp->boot_time_tmr == false` and `autoload_supported == true`, `psp_tmr_init` (1055-1096): `psp_load_toc` (copy the TOC to the 1 MiB `fw_pri` buffer, command `GFX_CMD_ID_LOAD_TOC` 0x20, read `resp.tmr_size`), allocate the TMR; then `psp_tmr_load` -> `SETUP_TMR` 0x05 with `virt_phy_addr`=1 (1109-1130, 994-1015). `psp_update_fw_reservation` does nothing for MP0 13.0.4.
2. `psp_load_non_psp_fw` (3978-4057): `psp_load_smu_fw` (no SMC firmware is registered for 13.0.4, so nothing), then every registered firmware in `AMDGPU_UCODE_ID` enum order via `GFX_CMD_ID_LOAD_IP_FW` 0x06, skipping `fw_load_skip_check` entries (3934-3960: the MEC jump-table parts under autoload); **after the `RLC_G` image it sends `GFX_CMD_ID_AUTOLOAD_RLC` 0x21** (`psp_rlc_autoload_start`, 4368-4381; no payload). The remaining PSP steps (ASD, RL, TAs) are skipped or optional: there is no ASD/RL firmware for 13.0.4, the TAs only log on failure (4085-4115).
3. Each command goes through `psp_cmd_submit_buf` (893-967): clear the 1 KiB-used command buffer, copy the command, increment the fence value, write a 64-byte ring frame (`cmd_buf_addr_lo/hi`, `fence_addr_lo/hi`, `fence_value`) at the wptr (`psp_ring_cmd_submit`, 4383-4433), set `C2PMSG_67` (wptr in dwords, advanced by 16 modulo ring size / 4), then poll the fence memory word for the new value for up to `psp_timeout = 20000` iterations of 150-300 us (**about 3-6 s**; `amdgpu_psp.c:303`, loop at 899-925). A non-zero `resp.status` is only a warning (the "PSP FW doesn't write 0" comment); a fence timeout is the failure.

Everything in 1 above except the `fw_buf` allocation is already implemented in `src/kernel/psp.c` (`ring_create`, `submit`, `psp_load_dmcub`).

### 7.2 Files (F: tag 20261019, all fetched; sizes and hashes recorded)

| File | Size | Used for | sha256 |
|---|---|---|---|
| `psp_13_0_4_toc.bin` | 2560 | LOAD_TOC (already shipped) | 11e3529d748e2b6b204681183360a6ead80665b8deda996dfcf35973f789fc3d |
| `gc_11_0_1_pfp.bin` | 263424 | CP PFP (F32, header v1.0) | 449c72cae1c57838185197ad4003aeee7ccbdba892a28bb2624d9e85f57a2df1 |
| `gc_11_0_1_me.bin` | 263424 | CP ME (F32) | 62c5e749ad848941e5d8b85f66eeb2b969ee82919724dfd94dbf6e354be8befc |
| `gc_11_0_1_mec.bin` | 268160 | CP MEC1 (F32; jump table 224 dwords at dword offset 66752) | b0a4006b3934adc1d7996e6d901206dea37203b4839debe4a5ed4e393a615cbb |
| `gc_11_0_1_rlc.bin` | 157040 | RLC (header v2.3) | 5f07dc1f0a75ecd9cb56d805ea869184a50ed9e43d811ebf833b8906534650ef |
| `gc_11_0_1_imu.bin` | 132352 | IMU I-RAM + D-RAM | ac71f4eec713fc35b4a1fe27531e3eb04edd81eeac2cef64df01ac50d8510805 |
| `gc_11_0_1_mes_2.bin` | 266976 | MES scheduler pipe (pipe 0) | 962f56c7e661479e3cabf89c1fcd6344f10cfa8b8d1f672fc445bb21414c1392 |
| `gc_11_0_1_mes1.bin` | 235600 | MES KIQ pipe (pipe 1) | 3a8b60ea88b7adbbc71da0ddee0370d5d65c1d66186fd4f4ba9d16a854b24db8 |
| `gc_11_0_1_mes.bin` | 287712 | fallback for the scheduler pipe if `_mes_2` is missing | 4844bb3873ba1c141aa4f1374ab7ceca0c832f769e58efae82e25380bebfd5b9 |
| `sdma_6_0_1.bin` | 34560 | SDMA0 (header v2.0: two threads) | 708c2c2c45262c98ebe8e34e32c3f1ce8eb5b007bab560c9ea9b576a8e4d6768 |
| `dcn_3_1_4_dmcub.bin` | (existing) | DMCUB | (existing) |

Names come from the ucode prefix `gc_11_0_1` (`amdgpu_ucode_ip_version_decode`), `sdma_6_0_1`, `psp_13_0_4` (V: `MODULE_FIRMWARE` at `gfx_v11_0.c:96-99`, `sdma_v6_0.c:51`, `mes_v11_0.c:39-41`, `imu_v11_0.c:36`, `psp_v13_0_4.c:31-32`); there is no "kicker" variant for device 1900 (`amdgpu_ucode.c:33-36` lists only 744B and 7551). `tools/fetch_firmware.sh` and the `radeon_dcn_firmware` package must be extended with the nine new blobs (hashes above), and the firmware search path in `psp.c` already covers the install directories.

All headers start with the 32-byte common header: `size_bytes`, `header_size_bytes`, `header_version_major/minor` (u16 each), `ip_version_major/minor`, `ucode_version`, `ucode_size_bytes`, `ucode_array_offset_bytes`, `crc32` (`amdgpu_ucode.h:30-41`). All array offsets here are 256.

### 7.3 Ucode order, parts, sizes and PSP types

`AMDGPU_UCODE_ID` order (V, `amdgpu_ucode.h:478-558`; command order follows it, with `RLC_G` last). The part is cut from the file as shown; `fw_size` in the command is the exact (unaligned) part size; the part's address is a 4 KiB-aligned slot.

| # | ucode id | fw_type (`psp_gfx_if.h`) | Part from file | Size (this tag) |
|---|---|---|---|---|
| 1 | `SDMA_UCODE_TH0` | 71 | array at 256, `ctx_ucode_size_bytes` | 17408 (F) |
| 2 | `SDMA_UCODE_TH1` | 72 | absolute `ctl_ucode_offset` (17664), `ctl_ucode_size_bytes` | 16896 (F) |
| 3 | `CP_PFP` | 2 (`CP_PFP`) | array at 256, full `ucode_size_bytes` | 263168 (F) |
| 4 | `CP_ME` | 1 (`CP_ME`) | array at 256, full | 263168 (F) |
| 5 | `CP_MEC1` | 4 (`CP_MEC`) | array at 256, `ucode_size_bytes - jt_size*4` | 267008 (F) |
| - | `CP_MEC1_JT` | 5 | skipped under autoload (`fw_load_skip_check`) | not sent |
| 6 | `CP_MES` (from `mes_2`) | 33 (`CP_MES`) | `mes_ucode_offset_bytes`, `mes_ucode_size_bytes` | 135648 (F) |
| 7 | `CP_MES_DATA` | 34 (`MES_STACK`) | `mes_ucode_data_offset_bytes`, `mes_ucode_data_size_bytes` | 131072 (F) |
| 8 | `CP_MES1` (from `mes1`) | 81 (`CP_MES_KIQ`) | same fields in `mes1.bin` | 104272 (F) |
| 9 | `CP_MES1_DATA` | 82 (`MES_KIQ_STACK`) | same | 131072 (F) |
| 10 | `IMU_I` | 68 | array at 256, `imu_iram_ucode_size_bytes` | 66048 (F) |
| 11 | `IMU_D` | 69 | array at 256 + iram size, `imu_dram_ucode_size_bytes` | 66048 (F) |
| 12 | `RLC_RESTORE_LIST_GPM_MEM` | 20 | v2.1 `save_restore_list_gpm_*` | 2560 (F) |
| 13 | `RLC_RESTORE_LIST_SRM_MEM` | 21 | v2.1 `save_restore_list_srm_*` | 21104 (F) |
| 14 | `RLC_IRAM` | 26 | v2.2 `rlc_iram_ucode_*` | 66048 (F) |
| 15 | `RLC_DRAM` | 48 (`RLC_DRAM_BOOT`) | v2.2 `rlc_dram_ucode_*` | 33280 (F) |
| 16 | `RLC_P` | 25 | v2.3 `rlcp_ucode_*` | 8704 (F) |
| 17 | `RLC_G` | 8 | array at 256, full `ucode_size_bytes` | 25088 (F) |
| - | **`GFX_CMD_ID_AUTOLOAD_RLC` (0x21)** | | sent right after #17 | |

Registration is conditional (V, `amdgpu_rlc.c:552-580`, `amdgpu_gfx.c:1480-1630`, `amdgpu_sdma.c:182-260`): the RLC sub-images exist only when their size is non-zero (here `RLC_RESTORE_LIST_CNTL` size 0 and `RLC_V` size 0 are not sent; there are no tap-delay or `_1` images because the header is 2.3); the SDMA parts are the v2.0 thread pair (version 1 would be one `SDMA0` image, version 3 one RS64 image); CP parts are the F32 set (`CP_PFP`, `CP_ME`, `CP_MEC1`, `CP_MEC1_JT`) only because the PFP header is 1.0; with a v2.0 PFP header the table becomes `RS64_PFP/ME/MEC` plus P0/P1 (and MEC P0-P3) stack parts cut from `data_offset_bytes/data_size_bytes`, the stack part being the same bytes sent several times (fw_types 87-97 in `psp_gfx_if.h`). **The loader must branch on the headers at run time** (D from the V code).

Per-part layout in `fw_buf`: parts are placed in this order at 4 KiB alignment: `fw_offset += ALIGN(part_size, 4096)` (`amdgpu_ucode.c:1213-1255`, V). For this tag the aligned total is 1,667,072 bytes (0x197000), plus 4096 for the unsent `MEC1_JT` slot if you mimic Linux exactly (D, computed with the sizes in 7.3). The buffer must stay intact until the RLC reports bootload complete (the TMR copy is made by the sOS during autoload; I).

### 7.4 Command formats (all V, `psp_gfx_if.h:633-658`, `332-341`, `615-628`)

Command buffer (1 KiB structure, `cmd_resp`): `+0 buf_size`, `+4 buf_version`, `+8 cmd_id`, `+12..+27 resp_buf_*` (zero for GPCOM), `+28 command payload`, `+864 resp`. `resp`: `+0 status`, `+4 session_id`, `+8 fw_addr_lo`, `+12 fw_addr_hi`, `+16 tmr_size`. `LOAD_IP_FW` payload: `+28 fw_phy_addr_lo`, `+32 fw_phy_addr_hi` (4 KiB aligned MC address), `+36 fw_size`, `+40 fw_type`. `AUTOLOAD_RLC`: `cmd_id = 0x21`, nothing else. This is exactly the layout `psp.c` already builds for DMUB (`CMDB_*` constants).

### 7.5 What must be added to `src/kernel/psp.c`

1. **Firmware table and parsers.** New file-name constants for the nine blobs; a parser per header family (common v1.0 `gfx_firmware_header_v1_0`: `ucode_feature_version`, `jt_offset`, `jt_size`; v2.0 for RS64: `ucode_size_bytes`, `ucode_offset_bytes`, `data_size_bytes`, `data_offset_bytes`, `ucode_start_addr_lo/hi`; `rlc_firmware_header_v2_0..2_5`; `imu_firmware_header_v1_0`; `sdma_firmware_header_v2_0`; `mes_firmware_header_v1_0`) producing an ordered list of `{fw_type, source pointer, size}` per section 7.3, including the size-zero skips and the header-version branches. Bounds-check every offset/size against the file size (the current DMUB code does this for its header, `psp_prepare`).
2. **Placement.** Raise `CARVE_MAP` (now 4 MiB at VRAM 64 MiB; the DC slice `[0, 2 MiB)` and the PSP buffers from 0x200000) to hold the GFX staging area (about 1.7 MiB, section 7.3), the rings, write-back, GART table and MQDs; keep the TMR out of it (VRAM 128 MiB, 64 MiB max, unchanged). Recommended: a second contiguous window at VRAM 72 MiB, 16 MiB, so the existing offsets stay valid (I). The fill code (`fill_at`) copies and reads back each part; keep that, and add a page-alignment check on every slot.
3. **Commands.** Add `GFX_CMD_AUTOLOAD_RLC 0x21`, a table of the fw_type values in 7.3, and a loop `for each part: LOAD_IP_FW` with the existing `submit()`; send `AUTOLOAD_RLC` after the `RLC_G` part. Keep the existing response checks (`status != 0` logged), but treat a fence timeout as fatal and abort without retry as today. Record each `resp.status` in the log on the first run to learn what this PSP returns for GFX parts (what values appear is (?)).
4. **One session.** Linux sends LOAD_TOC and SETUP_TMR once per boot of the sOS. The 2D driver already ran them for DMUB. Whether a second `SETUP_TMR` with a new TMR is accepted is (?). Safest design: a single `psp_load_all()` that performs ring create, TOC, TMR, all GFX parts, AUTOLOAD_RLC and DMUB in one pass; if DMUB must stay independent, make the second call skip TOC and TMR using the saved `sTmrSize` and keep the ring alive (currently `psp_ring_stop` is only called on failure, so the ring stays up, as in Linux).
5. **No wait in `psp.c`.** The wait for bootload completion belongs after the SMU message (section 9.1).
6. **Gate.** The PSP mailbox/ring writes are already allowed under `GATE_DMUB`; the new carve-out regions must be added to `windows_clear()`'s checks; the DMCUB-window check (`windows_clear`) stays valid.

What can go wrong: a PSP command timeout leaves the ring in an unknown state (reboot is the only recovery; `psp_ring_stop` destroys it); sending `AUTOLOAD_RLC` before all parts, or with the TMR smaller than the TOC says, makes the autoload fail silently (it shows up as the bootload poll never completing, section 9.1); parts must not overlap the TMR or the GOP surface.

## 8. SMU 13.0.4 and power: the minimum to bring GC up and keep it up

Linux's order (V): `smu_hw_init` (`pm/swsmu/amdgpu_smu.c:1968-2035`), phase 2, before GFX:

1. `smu_start_smc_engine` (1929-1966): for PSP loading no firmware load; `check_fw_status`: read MP1 firmware flags at SMN address `MP1_Public | smnMP1_V13_0_4_FIRMWARE_FLAGS` = `0x3b00000 | 0x3010028` (read through `PCIE_INDEX2/DATA2`), bit 0 `INTERRUPTS_ENABLED` must be 1 (`smu_v13_0.c:237-259`; the header constants are `smu_v13_0.h:33,38`); then `GetDriverIfVersion`/`GetPmfwVersion` (a mismatch is logged, driver IF version 8).
2. For APUs: **`smu_set_gfx_imu_enable`** -> `EnableGfxImu` with argument **1** (`ENABLE_IMU_ARG_GFXOFF_ENABLE`, `smu_v13_0.c:86`), skipped when `amdgpu_in_reset` or `in_s0ix` (`amdgpu_smu.c:226-237`). Then `PowerUpVcn`/`PowerUpJpeg`, MALL, `smu_set_gfx_cgpg` (not implemented for 13.0.4, V grep).
3. `smu_smc_hw_setup` (1711-1828): driver table DRAM address, DPM tables, thermal alerts etc. None of it is needed to bring up GC (I; Linux runs it, but nothing in the GC code reads its result).

Mailbox protocol (`smu_msg_v1_send_msg`, `pm/swsmu/smu_cmn.c:485-627`, V), registers at BAR5 (MP1 BASE_IDX 1 is the same 0x16000 base as MP0): message `MP1_SMN_C2PMSG_66` = dword 0x282, byte **0x58a08**; argument `C2PMSG_82` = 0x292, byte **0x58a48**; response `C2PMSG_90` = 0x29a, byte **0x58a68**. Sequence: poll response != 0 (the previous command finished) unless this is the first message after `smc_fw_state == INIT`; write 0 to the response register; write the argument; write the message id; poll the response register until non-zero, 1 us steps, up to `usec_timeout * 20` = **2,000,000 us (2 s)** (`smu_v13_0_4_ppt.c:1137`, `smu_cmn.c:320-333`). Responses: 0x1 OK, 0xff failed, 0xfe unknown command, 0xfd prerequisite not met, 0xfc busy (retry in 10 us) (`smu_v13_0_4_ppsmc.h:43-47`). **The 13.0.4 mailbox uses 66/82/90; the display clock manager uses 67/83/91; do not mix them.**

Message ids that matter (`smu_v13_0_4_ppsmc.h`, V): `TestMessage` 0x01, `GetPmfwVersion` 0x02, `GetDriverIfVersion` 0x03, `EnableGfxImu` 0x16, `AllowGfxOff` 0x19, `DisallowGfxOff` 0x1a, `SetSoftMaxGfxClk` 0x1b, `SetHardMinGfxClk` 0x1c, `SetSoftMinGfxclk` 0x09, `GetGfxclkFrequency` 0x17, `PowerUpVcn` 0x07, `GfxDeviceDriverReset` 0x11 (arg 2 = mode-2 reset).

GFXOFF and gating:

- GFXOFF is off until the driver allows it: `gfx_off_req_count` starts at 1 (`amdgpu_device.c:3906`, V) and `AllowGfxOff` is first sent from `late_init` through `gfx_v11_0_set_powergating_state(GATE)` (`gfx_v11_0.c:5838-5877`; `gfx_v11_cntl_pg` plus `amdgpu_gfx_off_ctrl(true)`) (V). Linux never sends `DisallowGfxOff` on the init path. Natively: **do not send `AllowGfxOff` and do not enable power gating; no clock gating either** (CGCG/MGCG/FGCG are enabled in `late_init` via `gfx_v11_0_update_gfx_clock_gating`, `gfx_v11_0.c:5879-5909`). That keeps GC powered and registers readable. That PMFW really starts in "disallowed" and stays so is (I); watch for GC registers reading 0xffffffff or zero after idle as the symptom (GFXOFF entered).
- There is no "PowerUpGfx" message; the powering up is the IMU's job after `EnableGfxImu` (I).
- Clocks: PMFW already runs GFXCLK DPM; nothing is required. For stable benchmarking later: `SetHardMinGfxClk`/`SetSoftMaxGfxClk` (frequency in MHz argument) exist; not needed for the self-test.
- RLC safe mode (`RLC_SAFE_MODE` 0x980, idx 1, BAR5 0x2a600) is only used by Linux around clock/power-gating changes (`gfx_v11_0.c:5479-5501`); not needed when gating is not enabled (I).

What can go wrong: response 0xfd ("bad prerequisites") if the PSP never delivered the IMU image; a 2 s timeout if the PMFW is busy with a display-side message (retry on 0xfc); sending `EnableGfxImu` twice (undefined; Linux sends it once per boot).

## 9. GFX 11.0.1 hw_init (`gfx_v11_0_hw_init`, `gfx_v11_0.c:4973-5095`, V)

### 9.1 RLC, IMU and CP are started by firmware; the driver waits

For PSP loading the driver does **not** touch IMU registers, the RLC, or the CP microcode (`imu_v11_0_load/setup/start` are DIRECT-only, `gfx_v11_0.c:4992-5000`; `gfx_v11_0_rlc_resume` for PSP only does `init_csb` and `rlc_enable_srm`, `gfx_v11_0.c:2567-2602`). The IMU question: **is `imu_v11_0` needed on gfx1103?** The IMU firmware is needed (it is loaded as `IMU_I`/`IMU_D` through the PSP), but its start is done by the PMFW message `EnableGfxImu` (section 8) rather than by the driver's `imu_v11_0_start` (which clears `GFX_IMU_CORE_CTRL.CRESET`, `imu_v11_0.c:173-189`, and is only used on the DIRECT path). So the driver-side `imu_v11_0` code is not needed; the firmware part is.

`gfx_v11_0_wait_for_rlc_autoload_complete` (`gfx_v11_0.c:3149-3232`): poll for up to `usec_timeout` (100 ms) at 1 us for **`CP_STAT == 0` and `RLC_RLCS_BOOTLOAD_STATUS.BOOTLOAD_COMPLETE (bit 31) == 1`**, where for GC 11.0.1 the register is dword 0x4e7e (idx 1), BAR5 **0x3b9f8**, not 0x3ba08 (finding 5). `CP_STAT` is dword 0xf40 (idx 0), BAR5 0x8680. The extra CP cache configuration after it is for the backdoor type only. Then `gfx.is_poweron = true`. The 100 ms budget is Linux's; the IMU/RLC boot time on this part is unknown, so use a longer budget (e.g. 2 s) and log the elapsed time (?).

Useful read-backs while waiting (all BAR5, V names): `GFX_IMU_CORE_CTRL` 0x382d8 (fixture 0x9: CRESET=1 means still in reset), `GFX_IMU_CORE_STATUS` 0x382dc, `GFX_IMU_GFX_RESET_CTRL` 0x382f0 (fixture 0x10; Linux's `imu_v11_0_wait_for_reset_status` waits for `(value & 0x1f) == 0x1f`, a DIRECT-path poll that may also be meaningful here, I), `GFX_IMU_STATUS` 0x38154, `RLC_CNTL` 0x3b000 (reset default 1), `RLC_STAT` 0x3b010, `RLC_GPM_STAT` 0x3b9ac, `GFX_IMU_SCRATCH_0` 0x381a0 (holds the IMU firmware version after boot; Linux reads it near the end of `hw_init`, `gfx_v11_0.c:5067-5068`), `GRBM_STATUS` 0x8010. After a successful bootload expect `CP_ME_CNTL` back at its reset default 0x15000000 (CE/PFP/ME halted), `CP_MEC_CNTL` 0x50000000 (fixture shows 0 only because GC is off) (D from `gc_11_0_0_default.h:2778-2779`).

Then `get_gb_addr_config` (`gfx_v11_0.c:4852-4886`): read `GB_ADDR_CONFIG` (0x13de, idx 0, BAR5 0x98f8); a zero value is a warning and means GC is not really up (use it as a second health check).

### 9.2 GFXHUB

Program as in section 5.4 and flush (`gfx_v11_0.c:5025-5026`).

### 9.3 Golden registers and constants (`gfx_v11_0.c:5029-5042`, V)

`gfx_v11_0_init_golden_registers`: `soc15_program_register_sequence` for `golden_settings_gc_11_0_1` then `golden_settings_gc_11_0` (`gfx_v11_0.c:319-340` area). Per entry: if `and_mask == 0xffffffff` the value is `or_mask`, else `value = (read & ~and_mask) | (or_mask & and_mask)` (`soc15.c:455-486`). Entries (GC BASE_IDX shown by the BAR5 byte offset): `CGTT_GS_NGG_CLK_CTRL` (0x3c21c) and=0x9fff8fff or=0x10; `CGTT_WD_CLK_CTRL` 0x5086 (0x3c218) and=0xffff8fff or=0x10; `CPF_GCR_CNTL` (0xc6cc) and=0x7ffff or=0xc200; `GL2C_CTRL3` (0x33830) and=0xffff001b or=0x00f01988; `PA_CL_ENHANCE` (0x8a14) and=0xf0ffffff or=0x00880007; `PA_SC_ENHANCE_3` (0x2a510) and=0xfffffffd or=0x8; `PA_SC_VRS_SURFACE_CNTL_1` (0x2a580) and=0xfff891ff or=0x55480100; `TA_CNTL_AUX` (0x9508) and=0xf7f7ffff or=0x01030000; `TCP_CNTL2` (0x2e68c) and=0xfcffffff or=0xa; then `TCP_CNTL` (0x2e688) and=or=0x20000000. These tune shader/3D blocks; not needed for the ring self-test, needed before shaders (I).

`gfx_v11_0_constants_init` (2231-2279): `GRBM_CNTL.READ_TIMEOUT`=0xff (0x8000), `setup_rb`, CU info, `DB_RING_CONTROL`, and for each VMID `GRBM_GFX_CNTL` select + `SH_MEM_CONFIG` (0x2a790) = `DEFAULT_SH_MEM_CONFIG` (ADDRESS_MODE_64, UNALIGNED, INITIAL_INST_PREFETCH=3) and `SH_MEM_BASES` (0x2a78c) for VMIDs > 0, plus GDS/GWS/OA clears. Needed before compute/3D shaders (I); not for ring tests on VMID 0.

`GRBM_GFX_CNTL` (0x900, idx 1, BAR5 0x2a400): `PIPEID` bits 1:0, `MEID` bits 3:2, `VMID` bits 7:4, `QUEUEID` bits 10:8, `CTXID` 13:11 (`gc_11_0_0_sh_mask.h:24045-24054`). Every `soc21_grbm_select` is a read-modify-free write of the whole register (V, `soc21.c:270-280`); always restore it to 0 afterwards, under a lock.

### 9.4 RLC clear state buffer (optional for the self-test)

`gfx_v11_0_init_csb` (2351-2362): write `RLC_CSIB_ADDR_HI/LO` (0x988/0x987, idx 1, BAR5 0x2a620/0x2a61c; LO masked `& 0xfffffffc`) and `RLC_CSIB_LENGTH` (0x989, 0x2a624) after filling a buffer with the clear-state preamble (`gfx_v11_0_get_csb_buffer`, 881-897: PREAMBLE_CNTL begin, CONTEXT_CONTROL, `SET_CONTEXT_REG` extents from `gfx11_cs_data` in `clearstate_gfx11.h` (MIT), `PA_SC_TILE_STEERING_OVERRIDE`, PREAMBLE end, CLEAR_STATE). Then `RLC_SRM_CNTL` (0x4c80, 0x3b200) |= `AUTO_INCR_ADDR` | `SRM_ENABLE`. The CSIB is what the RLC replays after a GFXOFF power cycle; with GFXOFF never allowed it is not exercised (I), but fill it anyway before enabling gating.

### 9.5 CP: halt/unhalt and registers (F32 firmware)

- `gfx_v11_0_cp_resume` (`gfx_v11_0.c:4727-4804`): `cp_set_doorbell_range` (`CP_RB_DOORBELL_RANGE_LOWER/UPPER` 0x1dfa/0x1dfb, BAR5 0xc168/0xc16c; `CP_MEC_DOORBELL_RANGE_LOWER/UPPER` 0x1dfc/0x1dfd, 0xc170/0xc174; values `(index * 2) << 2` for the gfx and kiq indices), then (default `async_gfx_ring=1`) `cp_compute_enable(true)` and `cp_gfx_enable(true)`, then the KIQ/MES step (9.7), `kcq_resume` (compute rings), then `cp_async_gfx_ring_resume` (MES maps the gfx queue) and ring tests for gfx and compute.
- `gfx_v11_0_cp_gfx_enable` (3234-3253): `CP_ME_CNTL` (0x803, idx 1, BAR5 0x2a00c): `ME_HALT` bit 28 and `PFP_HALT` bit 26 cleared to unhalt (set to halt), then poll `CP_STAT == 0` for up to 100 ms. Other bits: `CE_HALT` 24, `PFP_PIPE0/1_RESET` 18/19, `ME_PIPE0/1_RESET` 20/21, `*_INVALIDATE_ICACHE` 6/8 (`gc_11_0_0_sh_mask.h:24003-24021`).
- `gfx_v11_0_cp_compute_enable` for F32 (3935-3978): `CP_MEC_CNTL` (0x802, idx 1, BAR5 0x2a008): `MEC_ME1_HALT` = 0; `MEC_ME2_HALT` = 0 only if MES KIQ is not enabled; 50 us delay.
- `CP_MAX_CONTEXT` (0x1e4e, 0xc2b8) = `max_hw_contexts - 1` = 7; `CP_DEVICE_ID` (0x1deb, 0xc12c) = 1 (`gfx_v11_0.c:3722-3735`, `gfx_v11_0_gpu_early_init` max_hw_contexts=8, 1156-1198).

### 9.6 The register-only gfx ring (recommended first implementation; `gfx_v11_0_cp_gfx_resume`, `gfx_v11_0.c:3834-3932`)

Sequence (registers: GC BASE_IDX 0, BAR5 bytes shown):

| # | Register (dword) BAR5 byte | Write |
|---|---|---|
| 1 | `CP_RB_WPTR_DELAY` (0xf61) 0x8704 | 0 |
| 2 | `CP_RB_VMID` (0x1df1) 0xc144 | 0 (VMID 0) |
| 3 | `GRBM_GFX_CNTL` | select pipe 0 (`PIPEID`=0), me/queue 0 |
| 4 | `CP_RB0_CNTL` (0x1de1) 0xc104 | `RB_BUFSZ` (bits 5:0) = `log2(ring_bytes / 8)`; `RB_BLKSZ` (bits 13:8) = `RB_BUFSZ - 2`; `KMD_QUEUE` (bit 29) = 1. 8 KiB ring: BUFSZ 10, BLKSZ 8 -> **0x2000080a**; 4 KiB: BUFSZ 9, BLKSZ 7 -> **0x20000709** (D; shifts at `gc_11_0_0_sh_mask.h:15095-15107`) |
| 5 | `CP_RB0_WPTR` (0x1df4) 0xc150, `CP_RB0_WPTR_HI` (0x1df5) 0xc154 | 0 |
| 6 | `CP_RB0_RPTR_ADDR` (0x1de3) 0xc10c, `CP_RB0_RPTR_ADDR_HI` (0x1de4) 0xc110 | write-back address of the rptr (hi masked to 16 bits) |
| 7 | `CP_RB_WPTR_POLL_ADDR_LO/HI` (0x1e8b/0x1e8c) 0xc3ac/0xc3b0 | write-back address of the wptr shadow |
| 8 | wait 1 ms, then `CP_RB0_CNTL` again with the same value | |
| 9 | `CP_RB0_BASE` (0x1de0) 0xc100, `CP_RB0_BASE_HI` (0x1e51) 0xc2c4 | `ring_mc >> 8`, `ring_mc >> 40` |
| 10 | `CP_RB_ACTIVE` (0x1f40) 0xc680 | 1 |
| 11 | `CP_RB_DOORBELL_CONTROL` (0x1e8d) 0xc3b4 | `DOORBELL_EN` (bit 30) = 0 for the register path (or offset in bits 29:2 plus enable); `CP_RB_DOORBELL_RANGE_LOWER/UPPER` set as in 9.5 |
| 12 | `GRBM_GFX_CNTL` | back to 0 |
| 13 | `CP_MAX_CONTEXT`, `CP_DEVICE_ID`, then `CP_ME_CNTL` unhalt (9.5) | (`gfx_v11_0_cp_gfx_start` at 3722) |
| 14 | optional: submit the clear-state packets (9.4) on the ring | |

After this, the driver submits packets by writing them into the ring and writing the new wptr (in **dwords**, 32-bit, monotonic; the hardware wraps) to `CP_RB0_WPTR` (+HI) (`gfx_v11_0_ring_set_wptr_gfx`, V). The ring pad rule: `gfx` ring `align_mask` is 0xff dwords; the pad is a `PACKET3(NOP, n)` header followed by filler dwords (`gfx_v11_ring_insert_nop`, `gfx_v11_0.c:566-579`); a single dword pad is the header value `PACKET3(NOP, 0x3fff)` = `0xffff1000`.

Why this path and not MES (I): it uses exactly the code Linux keeps for `async_gfx_ring=0`, with no scheduler firmware, no doorbell and no KIQ. It is not exercised by Linux on gfx11 without the MES KIQ also started, so whether the F32 ME will run a ring programmed this way while the MES pipes stay halted must be tested (?). If it does not, go to 9.7.

### 9.7 MES and KIQ (Linux's actual path; needed for compute/user queues and as the fallback)

(V, `mes_v11_0.c`, `gfx_v11_0.c:4727-4781`, `amdgpu_gfx.c:801-857`.) Linux: MES-KIQ is a firmware-managed pair of CP pipes (`ME 3`, pipe 0 = scheduler running `mes_2`, pipe 1 = KIQ running `mes1`). `gfx_v11_0_cp_resume` calls `mes_v11_0_kiq_hw_init` (2016-2069):

1. `mes_v11_0_enable(true)` (1393-1455): `CP_MES_CNTL` (0x2807, idx 1, BAR5 0x3201c): set `MES_PIPE0_RESET` (bit 16) and `MES_PIPE1_RESET` (bit 17); for pipe 0 and 1: `GRBM_GFX_CNTL` select `me=3, pipe=n`, write `CP_MES_PRGRM_CNTR_START` (0x2800, 0x32000) and `_HI` (0x289d, 0x32274) with `uc_start_addr >> 2` (lo/hi) from the MES header fields `mes_uc_start_addr_lo/hi` (here `0xfffffffff0005000` for all three MES images, F; `>>2` -> lo `0xfc001400`, hi `0x3fffffff`, D); select back to 0; write `CP_MES_CNTL` = `MES_PIPE0_ACTIVE` (bit 26) | `MES_PIPE1_ACTIVE` (bit 27) (reset and halt bits cleared); wait 500 us. The instruction-cache/data base registers (`CP_MES_IC_BASE_*`, `CP_MES_MDBASE_*`, bounds) are programmed only for DIRECT; under PSP the autoload does it (I).
2. `mes_v11_0_kiq_setting`: `RLC_CP_SCHEDULERS` (0x98a, idx 1, BAR5 0x2a628) low byte = `(me<<5)|(pipe<<3)|queue` of the KIQ ring (me 3, pipe 1, queue 0 = 0x68) | 0x80.
3. `mes_v11_0_queue_init(KIQ)` (1740-1775): fill the KIQ MQD (`v11_compute_mqd`, header 0xC0310800; 2 KiB EOP buffer; `CP_HQD_PQ_CONTROL` fields `QUEUE_SIZE`, `RPTR_BLOCK_SIZE`, `UNORD_DISPATCH`=1, `PRIV_STATE`=1, `KMD_QUEUE`=1, `NO_UPDATE_RPTR`=1; doorbell `mes_ring1` index 0xc<<1) and program the HQD registers (1658-1718): `GRBM_GFX_CNTL` (me 3, pipe 1), `CP_HQD_VMID`=0, `CP_HQD_PQ_DOORBELL_CONTROL` EN=0, `CP_MQD_BASE_ADDR/HI`, `CP_MQD_CONTROL`, `CP_HQD_PQ_BASE/HI`, `RPTR_REPORT_ADDR/HI`, `CP_HQD_PQ_CONTROL`, `WPTR_POLL_ADDR/HI`, `CP_HQD_PQ_DOORBELL_CONTROL`, `CP_HQD_PERSISTENT_STATE`, `CP_HQD_ACTIVE`=1.
4. For the scheduler pipe: fill its MQD (doorbell `mes_ring0` 0xb<<1), then submit a **PM4 `MAP_QUEUES`** (opcode 0xa2, 7 dwords: `gfx11_kiq_map_queues`, `gfx_v11_0.c:389-424`: ME=2, engine_sel=5 for the MES type) on the KIQ ring (a MES pipe-1 ring using doorbell write + a `WRITE_DATA`-register ring test), then test the KIQ ring.
5. If the scheduler firmware version (`sched_version`, read from `CP_MES_GP3_LO` with `GRBM_GFX_CNTL` selecting me 3 and each pipe, `mes_v11_0_get_fw_version`, 1367-1390) is >= 0x47 (`enable_legacy_queue_map`), `mes_v11_0_hw_init` (2088-2178): `SET_HW_RSRC` (mask of gfx/compute/sdma HQDs; GC/MMHUB/OSSSYS segment bases; `g_sch_ctx` and fence write-back addresses), `SET_HW_RSRC_1` if version >= 0x52, `QUERY_SCHEDULER_STATUS`. API packets use the structures in `include/mes_v11_api_def.h` (MIT) through the MES scheduler ring (1024 dwords, doorbell required): write the packet followed by a `QUERY_SCHEDULER_STATUS` whose fence is the ring fence, ring the doorbell, poll the status memory word for non-zero (and the ring fence for the sequence number) for up to **2100 ms** (`mes_v11_0_submit_pkt_and_poll_completion`, 176-324).
6. The gfx queue is mapped by `amdgpu_gfx_enable_kgq` -> `amdgpu_mes_map_legacy_queue` -> `mes_v11_0_map_legacy_queue` (812-835): `ADD_QUEUE` with `map_legacy_kq=1`, `pipe_id`, `queue_id`, `doorbell_offset`, `mqd_addr`, `wptr_addr`, queue type GFX. The gfx MQD is filled by `gfx_v11_0_gfx_mqd_init` (`gfx_v11_0.c:4208-4298`; `CP_GFX_HQD_CNTL` with `KMD_QUEUE`, ring base `>>8`, rptr/wptr-poll write-back addresses, `CP_RB_DOORBELL_CONTROL`, `cp_gfx_hqd_active`=1) and the same clear-state packets then go through the ring.

MES is mandatory for user queues, compute queues and any later work; it needs doorbells (the MES rings have no register wptr path, `mes_v11_0.c:80-92`).

What can go wrong: the MES pipes never reach ACTIVE if the firmware parts were not all loaded before autoload; the `MAP_QUEUES` ring test fails if the doorbell BAR is not mapped; `SET_HW_RSRC` fails if the GC/MMHUB/OSSSYS segment bases passed (five dwords each) are wrong (they are the ipdisc bases, section 0).

## 10. SDMA 6.0.1 (`sdma_v6_0.c`)

Load: PSP loads `SDMA_UCODE_TH0`/`TH1` (section 7.3); the driver never writes the SDMA microcode registers under PSP (`sdma_v6_0_start`, 779-812: `load_microcode` is DIRECT-only). Registers are the GC `SDMA0_*` names (`gc_11_0_0_offset.h`); most are BASE_IDX 0, `SDMA0_F32_CNTL` (0x589a) is BASE_IDX 1 (the "HYP_DEC" range 0x5880-0x589a, `sdma_v6_0.c:128-143`); per-instance offset 0x600 for instance 1 (there is only SDMA0 on this chip, ipdisc).

Start (`sdma_v6_0_start` -> `sdma_v6_0_enable(true)`, `sdma_v6_0_ctxempty_int_enable`, `sdma_v6_0_gfx_resume_instance`, 396-618, V):

| # | Register (dword) BAR5 byte | Write |
|---|---|---|
| 1 | `SDMA0_F32_CNTL` (0x589a) 0x3e268 | RMW `HALT` (bit 0) = 0 (default 0x08084001 has HALT=1); also `TH1_RESET` (bit 13) = 0 |
| 2 | `SDMA0_CNTL` (0x1c) 0x49f0 | RMW `CTXEMPTY_INT_ENABLE` (bit 28) = 1 |
| 3 | `SDMA0_SEM_WAIT_FAIL_TIMER_CNTL` (0x22) 0x4a08 | 0 |
| 4 | `SDMA0_QUEUE0_RB_CNTL` (0x80) 0x4b80 | RMW: `RB_SIZE` (bits 6:1) = `log2(ring_bytes / 4)` (8 KiB -> 11), `RB_PRIV` (bit 23) = 1 (default 0x00040800) |
| 5 | `SDMA0_QUEUE0_RB_RPTR` (0x83) 0x4b8c, `_RPTR_HI` (0x84) 0x4b90, `_WPTR` (0x85) 0x4b94, `_WPTR_HI` (0x86) 0x4b98 | 0 |
| 6 | `SDMA0_QUEUE0_RB_WPTR_POLL_ADDR_LO/HI` (0xb3/0xb2) 0x4c4c/0x4c48 | write-back address of the 64-bit wptr shadow |
| 7 | `SDMA0_QUEUE0_RB_RPTR_ADDR_LO` (0x89) 0x4ba4 (`& 0xfffffffc`), `_HI` (0x88) 0x4ba0 | write-back address of the 64-bit rptr |
| 8 | `RB_CNTL` RMW: `RPTR_WRITEBACK_ENABLE` (bit 12) = 1, `WPTR_POLL_ENABLE` (bit 8) = 0, `F32_WPTR_POLL_ENABLE` (bit 11) = 1 | |
| 9 | `SDMA0_QUEUE0_RB_BASE` (0x81) 0x4b84, `_HI` (0x82) 0x4b88 | `ring_mc >> 8`, `ring_mc >> 40` |
| 10 | `SDMA0_QUEUE0_MINOR_PTR_UPDATE` (0xb5) 0x4c54 | 1; write `RB_WPTR`/`_HI` = 0 again; later 0 |
| 11 | `SDMA0_QUEUE0_DOORBELL` (0x92) 0x4bc8 / `_DOORBELL_OFFSET` (0xab) 0x4c2c | doorbell path: `DOORBELL.ENABLE` (bit 28) = 1 and `DOORBELL_OFFSET.OFFSET` (bits 27:2) = ring doorbell index `0x100 << 1` = 0x200 (register value 0x800); register path: ENABLE = 0; plus the NBIO SDMA doorbell range (section 4) |
| 12 | `SDMA0_WATCHDOG_CNTL` (0x2e) 0x4a38 | `QUEUE_HANG_COUNT` = max(usec_timeout/100000, 1) = 1 |
| 13 | `SDMA0_UTCL1_CNTL` (0x3c) 0x4a70 | RMW `RESP_MODE` (bits 11:9) = 3, `REDO_DELAY` (bits 4:0) = 9 |
| 14 | `SDMA0_UTCL1_PAGE` (0x3f) 0x4a7c | `(old & 0xff0fff)` with `RD_L2_POLICY`/`WR_L2_POLICY` = default, `LLC_NOALLOC` (bit 24) = 1 |
| 15 | `SDMA0_F32_CNTL` | `HALT`=0, `TH1_RESET`=0 again |
| 16 | `RB_CNTL`: `RB_ENABLE` (bit 0) = 1; `SDMA0_QUEUE0_IB_CNTL` (0x8a) 0x4ba8: `IB_ENABLE` (bit 0) = 1 | |
| 17 | ring test (section 12) | |

Example: `RB_CNTL` for an 8 KiB ring = default 0x40800 + `RB_SIZE`(11<<1 = 0x16) + `RB_PRIV` 0x800000 + `RPTR_WRITEBACK_ENABLE` 0x1000 = **0x00841816**, then with `RB_ENABLE` **0x00841817** (D).

Pointers: the SDMA rptr/wptr are **byte** counts held in 64-bit write-back words (`ring->rptr >> 2`, `wptr << 2`; `sdma_v6_0.c:170-206`); the pad is `align_mask` 0xf dwords of NOP `0x00000000`. `ring_set_wptr` (208-241): doorbell path writes the 64-bit `wptr << 2` to the write-back shadow and rings the doorbell; **the non-doorbell branch writes `SDMA0_QUEUE0_RB_WPTR`/`_HI` directly** but does not update the poll shadow. Because `F32_WPTR_POLL_ENABLE` is 1 (the F32 microcode polls the shadow in memory), the register-only path may not be seen by the SDMA firmware (?). Plan: write both (shadow first, then the registers), and if the engine still does not advance, enable the doorbell path (needs the doorbell BAR). 

What can go wrong: the SDMA fetches the ring and the destination through the GFXHUB/UTCL2, so a GFXHUB that is not programmed gives no progress and a GCVM fault (`GCVM_L2_PROTECTION_FAULT_STATUS` 0x15c8, BAR5 0xa0a0 shows it); SDMA instance 1 does not exist.

## 11. Late init (what to skip)

`gmc_v11_0_late_init` (`gmc_v11_0.c:644`): assigns invalidate engines per ring (engine 17 is reserved for GART flushes) and enables the VM-fault interrupt. `amdgpu_device_ip_late_init`: clock-gating GATE (`gfx_v11_0_update_gfx_clock_gating`), power-gating GATE (`gfx_v11_cntl_pg`, `AllowGfxOff`), UMD profile, RAS. All skipped for the first bring-up (sections 8 and 9.3). Enable them one at a time, with `RLC_SAFE_MODE` handshakes as Linux does (`gfx_v11_0.c:5479-5501`), only after the self-test passes.

## 12. Self-test: the minimum Linux runs, with packets

Common ring rules: write packets into the ring, pad to the ring's `align_mask`, memory barrier, then update the write pointer (`amdgpu_ring_commit`, `amdgpu_ring.c:154-174`, V). Polls use `usec_timeout` = 100000 iterations of 1 us (100 ms).

**GFX ring test** (`gfx_v11_0_ring_test_ring`, `gfx_v11_0.c:581-620`): write `0xCAFEDEAD` to `SCRATCH_REG0` (0x2040, idx 1, BAR5 **0x30100**); emit three dwords: `PACKET3(SET_UCONFIG_REG, 1)` = `0xc0017900` (opcode 0x79, count 1; `PACKET3(op,n) = 0xc0000000 | (n << 16) | (op << 8)`, `nvd.h:48-50`), the second dword is the register's dword address minus `PACKET3_SET_UCONFIG_REG_START` (0xc000): Linux computes `SOC15_REG_OFFSET(GC, 0, regSCRATCH_REG0) - 0xc000` where the left side is the GC BASE_IDX 1 base 0xa000 plus 0x2040 = 0xc040, giving **0x40** (D; `gfx_v11_0.c:581-596`); the third dword is `0xDEADBEEF`. Commit; poll `SCRATCH_REG0` (CPU read through BAR5) until it equals `0xDEADBEEF`.

**GFX WRITE_DATA / fence to memory** (the IB test, `gfx_v11_0_ring_test_ib`, `gfx_v11_0.c:622-686`, V): the five-dword payload is `PACKET3(WRITE_DATA, 3)` = `0xc0033700` (opcode 0x37), control `WRITE_DATA_DST_SEL(5) | WR_CONFIRM` = `(5 << 8) | (1 << 20)` = `0x00100500` (dst_sel 5 = memory, async/direct; bit 20 wait for write confirm; engine select 0 = ME), `addr_lo`, `addr_hi` (dword-aligned), data `0xDEADBEEF`. Linux puts them in a 20-dword IB invoked by `PACKET3(INDIRECT_BUFFER, 2)` (opcode 0x3f) `0xc0023f00` + `ib_addr_lo` + `ib_addr_hi` + control (`length_dw | vmid << 24`, 4 dwords, `gfx_v11_0_ring_emit_ib_gfx`, 6043-6075); the same five dwords may be placed directly on the ring (I). The target slot is initialised to `0xCAFEDEAD`; success = the slot reads `0xDEADBEEF` after the job fence signals (poll the slot for up to 100 ms natively). The real fence is `RELEASE_MEM` (`PACKET3(RELEASE_MEM, 6)`, opcode 0x49, a header plus 7 payload dwords: control with event `CACHE_FLUSH_AND_INV_TS_EVENT` and GCR bits, then `DATA_SEL` 1 (32-bit) or 2 (64-bit) with `INT_SEL` 0 or 2, address lo/hi, seq lo/hi, 0; `gfx_v11_0_ring_emit_fence`, 6112-6143; use `INT_SEL`=0 while polling).

**SDMA ring test** (`sdma_v6_0_ring_test_ring`, `sdma_v6_0.c:876-936`): initialise a write-back dword to `0xCAFEDEAD`; five dwords: header `SDMA_OP_WRITE | (SDMA_SUBOP_WRITE_LINEAR << 8)` = `0x00000002`, `addr_lo`, `addr_hi`, `COUNT(0)` = 0 (a count of 1 dword), data `0xDEADBEEF`; commit (pads to 16 dwords of NOP `0`, wptr in bytes); poll the dword (op codes `sdma_v6_0_0_pkt_open.h:26-62`). The SDMA fence is `SDMA_OP_FENCE` (5) | `MTYPE(3) << 16`, addr lo/hi, seq (4 dwords), optionally followed by `SDMA_OP_TRAP` (6) (`sdma_v6_0.c:357-394`). The IB test (938-1016) puts the same write plus three NOPs in an 8-dword IB executed with `SDMA_OP_INDIRECT` (4).

Write-back requirements: the SDMA and CP write the rptr and the fence/WRITE_DATA target to memory; CPU read of those words needs the carve-out CPU mapping to be cache-coherent or uncached (the existing carve mapping is uncached; reads see the data once the GPU write lands) and, if the buffer is reached via BAR0, an HDP flush before the GPU reads data the CPU wrote (section 4).

What can go wrong in the tests: scratch/WRITE_DATA never lands -> check `CP_STAT`, `GRBM_STATUS`, `CP_RB0_RPTR` (0x8700, BAR5; the CP's view of the read pointer) and the GCVM fault status; a hung ring requires a reset (`GfxDeviceDriverReset` via the SMU mailbox, mode 2, or a PSP mode-1 reset; both untested).

## 13. Consolidated checklist of what is verified, inferred, unknown

Verified in source (V): block order and load type; PSP command sequence and constants; firmware names, header layouts and per-part rules; `EnableGfxImu` and the MP1 mailbox protocol/timeouts; GFX/SDMA/MES/IH/MMHUB/GFXHUB register sequences, values and polls; ring packets for the three tests. Verified in the firmware files (F): F32 CP images, RLC 2.3, SDMA 2.0, MES headers, all sizes. Derived (D): the packed register values.

Inferred (I), each needs a hardware test: that `EnableGfxImu` is the only driver action that starts the IMU; GFXOFF stays disallowed without `DisallowGfxOff`; the legacy CP_RB0 path with MES halted; carve-out-only operation without GART; the IMU programs GFXHUB FB location; the IH ring in the carve-out with `MC_SPACE=4`; HDP behaviour through BAR0 versus the physical alias; whether register-written SDMA wptr works.

## 14. Open questions and things not determined

1. Does a second `SETUP_TMR` (or `LOAD_TOC`) fail after the 2D driver's first PSP session? (7.5 item 4.) **Answered (`468e6d6`): the question does not arise; the GFX parts are loaded in the same PSP session as the DMUB, so `LOAD_TOC`/`SETUP_TMR` run once.**
2. What `resp.status` does the sOS return for each GFX part, and does it return non-zero statuses for parts it ignores (e.g. `RLC_P`)? Capture a baseline on the first run. **Answered (`468e6d6`): on haiku780 all 17 parts return `resp.status` 0.**
3. Time for IMU/RLC bootload to complete; Linux budgets 100 ms and the real value was never measured here.
4. Does `EnableGfxImu` need anything before it (a PSP `AUTOLOAD_RLC` completion, MP1 firmware flags, a DPM table)? Response `0xfd` would say prerequisites are missing.
5. Does GC come up with GFXOFF allowed by default in PMFW 13.0.4 after `EnableGfxImu(1)`? The argument's literal name suggests it enables GFXOFF support.
6. Can the F32 ME/PFP run `CP_RB0` while the MES pipes are halted? If not, MES (9.7) is on the critical path and needs doorbells. **Answered (`c767c9f`): yes for MES, which can stay halted; but the F32 PFP needs MEC ME1 unhalted before PFP/ME are released, so MEC is unhalted first.**
7. Is the doorbell BAR (usually BAR2) present and mappable on Haiku? The survey lists only BAR5 (and ipdisc BAR0). Needed for MES, optional otherwise.
8. SDMA wptr without a doorbell under `F32_WPTR_POLL_ENABLE` (section 10).
9. The origin of `SYSTEM_APERTURE_HIGH = 0x0800003f` (section 5.3); the DMUB/PSP/DCN clients' dependence on the wide aperture, i.e. whether rewriting MMHUB to Linux's narrow values breaks the 2D driver.
10. Whether the IMU programs `GCMC_VM_FB_LOCATION_BASE/TOP/FB_OFFSET`. **Answered (`468e6d6`, S4 survey, `tests/fixtures/gfx-survey-haiku780-s4.txt`): yes; the IMU programs the GFXHUB (FB location, system aperture, L1 TLB, L2). S5 in `c767c9f` then read-compares those against Linux's values before its 24 writes.**
11. Whether `IH_CHICKEN` accepts a host write under PSP loading, and whether the carve-out is a valid IH target.
12. `RLC_SAFE_MODE` field values and whether register writes to GC need the RLC safe-mode handshake while the RLC runs with gating off (Linux uses it around gating changes only).
13. The TOC format (2304 bytes at offset 256): its entries tell the sOS what to expect; not parsed here.
14. The `HDP_*` remap constants (`KFD_MMIO_REMAP_*`) live in a GPL-tagged uapi header not fetched; values assumed 0 and 4.
15. A newer linux-firmware tag may ship RS64 CP firmware for GC 11.0.1; the RS64 path (stack parts, `config_gfx_rs64`) is described in 7.3 and `gfx_v11_0.c:3064-3147` but was not exercised.
16. MES API packet layouts are in `include/mes_v11_api_def.h`; this document names the commands but does not transcribe the structures.
17. Haiku-side items (interrupt API for MSI-X, mapping of BAR2) are out of scope for this document.

Found on hardware, not asked above (haiku780):

18. `CP_GFX_MQD_BASE_ADDR` must be set on the register-ring path: left 0 it made the PFP fault at MC 0 (`c767c9f`).
19. The SDMA trap interrupt arrives as IH client id `0x0a` (`46f8f53`); the CP EOP and SDMA trap IVs were decoded, MSI vector 62, 0 interrupts/s idle.

## Appendix A. Register summary (name, dword, BASE_IDX, BAR5 byte offset)

All computed from the pinned headers and the discovery bases; they reproduce the survey fixture where the survey has the register. GC registers:

| Register | dword | idx | BAR5 byte |
|---|---|---|---|
| `GRBM_STATUS` / `GRBM_STATUS2` / `GRBM_CNTL` / `GRBM_SOFT_RESET` | 0xda4 / 0xda2 / 0xda0 / 0xda8 | 0 | 0x8010 / 0x8008 / 0x8000 / 0x8020 |
| `GRBM_GFX_CNTL` | 0x900 | 1 | 0x2a400 |
| `CP_STAT` / `CP_BUSY_STAT` | 0xf40 / 0xf3f | 0 | 0x8680 / 0x867c |
| `CP_ME_CNTL` / `CP_MEC_CNTL` / `CP_MEC_RS64_CNTL` | 0x803 / 0x802 / 0x2904 | 1 | 0x2a00c / 0x2a008 / 0x32410 |
| `CP_RB0_CNTL` / `_BASE` / `_BASE_HI` / `_WPTR` / `_WPTR_HI` / `_RPTR_ADDR` / `_RPTR_ADDR_HI` | 0x1de1 / 0x1de0 / 0x1e51 / 0x1df4 / 0x1df5 / 0x1de3 / 0x1de4 | 0 | 0xc104 / 0xc100 / 0xc2c4 / 0xc150 / 0xc154 / 0xc10c / 0xc110 |
| `CP_RB_ACTIVE` / `CP_RB_VMID` / `CP_RB_WPTR_DELAY` / `CP_RB_WPTR_POLL_ADDR_LO/HI` | 0x1f40 / 0x1df1 / 0xf61 / 0x1e8b, 0x1e8c | 0 | 0xc680 / 0xc144 / 0x8704 / 0xc3ac, 0xc3b0 |
| `CP_RB0_RPTR` | 0xf60 | 0 | 0x8700 |
| `SCRATCH_REG0` | 0x2040 | 1 | 0x30100 |
| `RLC_CNTL` / `RLC_STAT` / `RLC_GPM_STAT` / `RLC_PG_CNTL` / `RLC_SAFE_MODE` / `RLC_SRM_CNTL` | 0x4c00 / 0x4c04 / 0x4e6b / 0x4c43 / 0x980 / 0x4c80 | 1 | 0x3b000 / 0x3b010 / 0x3b9ac / 0x3b10c / 0x2a600 / 0x3b200 |
| `RLC_RLCS_BOOTLOAD_STATUS` (GC 11.0.1 variant) | 0x4e7e | 1 | **0x3b9f8** |
| `RLC_CP_SCHEDULERS` / `RLC_CSIB_ADDR_LO/HI` / `RLC_CSIB_LENGTH` | 0x98a / 0x987, 0x988 / 0x989 | 1 | 0x2a628 / 0x2a61c, 0x2a620 / 0x2a624 |
| `GFX_IMU_CORE_CTRL` / `_CORE_STATUS` / `_GFX_RESET_CTRL` / `_STATUS` / `_SCRATCH_0` / `_C2PMSG_16` | 0x40b6 / 0x40b7 / 0x40bc / 0x4055 / 0x4068 / 0x4010 | 1 | 0x382d8 / 0x382dc / 0x382f0 / 0x38154 / 0x381a0 / 0x38040 |
| `CP_MES_CNTL` / `CP_MES_PRGRM_CNTR_START` / `_HI` / `CP_MES_IC_OP_CNTL` | 0x2807 / 0x2800 / 0x289d / 0x2820 | 1 | 0x3201c / 0x32000 / 0x32274 / 0x32080 |
| `CP_HQD_ACTIVE` / `CP_HQD_VMID` / `CP_MQD_BASE_ADDR` / `CP_MQD_CONTROL` / `CP_HQD_PQ_BASE` / `_PQ_CONTROL` / `_PQ_DOORBELL_CONTROL` / `_PERSISTENT_STATE` | 0x1fab / 0x1fac / 0x1fa9 / 0x1fcb / 0x1fb1 / 0x1fba / 0x1fb8 / 0x1fad | 0 | 0xc82c / 0xc830 / 0xc824 / 0xc8ac / 0xc844 / 0xc868 / 0xc860 / 0xc834 |
| `GB_ADDR_CONFIG` | 0x13de | 0 | 0x98f8 |
| `CP_DEBUG` / `CP_MAX_CONTEXT` / `CP_DEVICE_ID` | 0x1e1f / 0x1e4e / 0x1deb | 0 | 0xc1fc / 0xc2b8 / 0xc12c |
| `SDMA0_*` | see section 10 | 0 (F32_CNTL 1) | |
| `GCMC_*`/`GCVM_*` | see section 5.4 | 0 | 0xa01c-0xa650 |

OSSSYS, MP and NBIO rows are in sections 4, 6 and 8. The MMHUB rows are in section 5.2. HDP `HDP_HOST_PATH_CNTL` 0xcc (BAR5 0x3fb0) and the other HDP registers are not touched by the sequence.

## Appendix B. Verification checkpoints (read-back values to assert at each stage)

| After | Read | Expect |
|---|---|---|
| S2 (PSP) | `MP0_C2PMSG_64` bit 31 after each command; fence word == fence value | as `psp.c` today |
| S3 (SMU) | `MP1_SMN_C2PMSG_90` | 0x1 |
| S4 | `RLC_RLCS_BOOTLOAD_STATUS` (0x3b9f8) bit 31; `CP_STAT` | 1; 0 |
| S4 | `GB_ADDR_CONFIG` (0x98f8) | non-zero |
| S4 | `GFX_IMU_CORE_CTRL` (0x382d8) | `CRESET` bit 0 cleared |
| S4 | `CP_ME_CNTL` (0x2a00c) | 0x15000000 (halted) before the unhalt |
| S5 | `GCVM_CONTEXT0_CNTL` (0xa3a0), `GCMC_VM_MX_L1_TLB_CNTL` (0xa37c), `GCVM_L2_CNTL` (0xa070) | 0x01fffe01 (from default), 0x1859, 0x00080e01 |
| S5 | `GCMC_VM_FB_LOCATION_BASE/TOP`, `FB_OFFSET` | 0x8000, 0x80ff, 0x760 |
| S7 | `CP_RB0_CNTL` (0xc104) | the written value |
| S7 | `SCRATCH_REG0` (0x30100) | 0xDEADBEEF after the test |
| S8 | `SDMA0_QUEUE0_RB_CNTL` (0x4b80), `SDMA0_F32_CNTL` (0x3e268) | 0x00841817; HALT bit clear |
