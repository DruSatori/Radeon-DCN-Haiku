# AMDGPU P1 plan: first register writes on the Radeon 780M (Phoenix3, GC 11.0.1 / DCN 3.1.4)

Marks: **V** = verified in source or on the hardware/box. **I** = inference.
Paths: `amd/` = `linux/drivers/gpu/drm/amd/` (Linux 7.4-rc3, commit 65e4fd94). `hk/` = Haiku master clone `haiku-kernel/` (hrev at clone: 5b0ce816). `nv/` = `nvidia-haiku/`. `box` = `ssh haiku780` (read-only inspection).
Inputs: `AMDGPU-PORT-SCOPE.md` sections 3, 4, 6. Hardware IP table: `amdgpu-p0/discovery.bin`.
Register values below use DCN segment bases from discovery (DMU: 0x12, 0xc0, 0x34c0, 0x9000, 0x2403c00). These equal `DCN_BASE__INST0_SEG0..4` in `amd/display/dmub/src/dmub_dcn314.c:34-39` (V), so the base table is cross-checked against Linux. BAR5 is 0x80000 bytes (V, P0), so a dword offset D is at byte D*4 and must be < 0x80000.

## 0. Answer in brief

1. Display-only does not need GFX, SDMA, MES, VCN, SMU swsmu, GART, IH, or (probably) PSP. The minimum is: read VBIOS (ACPI VFCT, present on this box), DMUB up, then DC. (V for the code paths, I for "it works on this silicon".)
2. Linux already has the shape of this: with `fw_load_type=0` the PSP and SMU blocks are never added (`amd/amdgpu/amdgpu_discovery.c:4057-4068`) and DMUB is backdoor-loaded (`amd/display/amdgpu_dm/amdgpu_dm_dmub.c:229-266`). Whether the Phoenix DMCUB accepts a backdoor load is the first real unknown (P1b).
3. Haiku x86_64 can run SSE/AVX in kernel code: the kernel is built without `-mno-sse` and its interrupt entry saves FPU state (V, section 7). The real risk is the 16 KiB kernel stack, not FPU state.
4. Recommended first write: **P1a, flip the GOP plane address** (section 6), about 450 lines, no Linux shim, restores itself on a timer.

## 1. Linux init order, display-only subset (question 1)

### 1.1 Full order for this ASIC (V)

Block list is built in `amd/amdgpu/amdgpu_discovery.c:4037-4101`: common, gmc, ih, [psp and smu only if `load_type == PSP`], display, gc, sdma, ras, [smu only if direct and `dpm==1`], mm (vcn/jpeg), mes.

| Phase | Source | What runs |
|---|---|---|
| early_init | `amdgpu_device.c:1983` | `amdgpu_ip_block_mask` check per block (`:2108`, bit i = block index i). Blocks with a clear bit get `status.valid=false` and are never touched again. After COMMON's early_init: parse VBIOS (`amdgpu_get_bios`, ATOM init, `:2128+`). |
| post | `amdgpu_device.c:3989-4002` | `need_post` -> `amdgpu_device_asic_init`. APU: `soc21_need_reset_on_init` returns false for APUs (`amd/amdgpu/soc21.c`, V). GOP already posted, skip. |
| sw_init, in order | `amdgpu_device.c:2377-2475` | per block. COMMON hw_init runs right after its sw_init (`:2395-2404`). GMC: `mem_scratch_init`, GMC hw_init, `wb_init` (`:2406-2432`). |
| pre-hw | `:2467-2475` | `ib_pool_init`, `ucode_create_bo` |
| hw phase1 | `:2195` | COMMON, IH (PSP only for SR-IOV) |
| fw loading | `:2250` | PSP hw_init (`psp_load_fw`), then `amdgpu_pm_load_smu_firmware` |
| hw phase2 | `:2225` | everything else: SMU, DM, GFX, SDMA, VCN, MES |
| late_init | `:2391+` and `amdgpu_device.c:4120-4140` | clock/power gating, `gmc_v11_0_late_init` (vm_inv_eng allocation, VM-fault irq get) |

### 1.2 Per-block hw_init writes that matter

| Block | hw_init | Register writes (names are Linux names) | Needed for display-only? |
|---|---|---|---|
| soc21 COMMON | `soc21.c:967` | NBIO: `amdgpu_nbio_program_aspm`; `nbio_v7_7_init_registers` (`BIF0_PCIE_MST_CTRL_3`, `RCC_DEV0_EPF5_STRAP4` bit 23; `nbio_v7_7.c`); `remap_hdp_registers` (`REMAP_HDP_MEM_FLUSH_CNTL`, `REMAP_HDP_REG_FLUSH_CNTL`); `enable_doorbell_aperture` (`RCC_DOORBELL_APER_EN`). late_init: `DOORBELL_SELFRING_GPA_APER_*`. | No (V by reading). Doorbells serve rings; HDP remap only matters for HDP flush after CPU writes through BAR0. Skip all of it. |
| GMC v11 | `gmc_v11_0.c:943` | `gmc_v11_0_gart_enable` -> `mmhub_v3_0_1_gart_enable` (`mmhub_v3_0_1.c:367`): `MMVM_CONTEXT0_PAGE_TABLE_BASE/START/END`, `MMMC_VM_AGP_BASE/BOT/TOP`, `MMMC_VM_SYSTEM_APERTURE_LOW/HIGH/DEFAULT_ADDR`, `MMVM_L2_PROTECTION_FAULT_*`, `MMMC_VM_MX_L1_TLB_CNTL`, `MMVM_L2_CNTL..5`, `MMVM_CONTEXT0_CNTL`, identity aperture, `MMVM_CONTEXT1..15_CNTL`, `MMVM_INVALIDATE_ENGn_ADDR_RANGE`; then HDP flush, `set_fault_enable_default`, `flush_gpu_tlb` (ENG17 REQ/ACK, direct register path `gmc_v11_0.c:268-296`). | Only if we use GART. The SBIOS already programmed these to scan out the GOP buffer (I, verify in P1a.0 dump). Display-only can skip GMC hw_init completely and only READ `MMMC_VM_FB_LOCATION_BASE` and `MMMC_VM_FB_OFFSET` (`mmhub_v3_0_1.c:503-517`, V). |
| GMC gfxhub | `gfx_v11_0.c:4817` calls `gfxhub.funcs->gart_enable` | not GMC | **V: gfxhub enable is done by the GFX block on GC 11, not by GMC** (`gmc_v11_0.c:924` only calls mmhub). Skipping GFX never touches gfxhub, so GC is not needed by GMC. |
| IH v6 | `ih_v6_0.c` `irq_init` | `IH_CHICKEN` (GPA mode), `IH_RB_*` ring regs, `IH_STORM_*`, `IH_INT_FLOOD_CNTL`, `IH_MSI_STORM_CTRL`, enable. | Not for P1a-P1d. P1e. |
| PSP v13_0_4 | `amdgpu_psp.c:4151` | see section 2 | Only if direct DMUB load fails. |
| SMU (swsmu) | `amdgpu_smu.c` | SMU init + `system_features_control` | No. DCN clk_mgr talks to PMFW via MP1 `C2PMSG` itself (`dc/clk_mgr/dcn314/dcn314_smu.c:106-141`, V per scope). Only added at all if `load_type==PSP` (`amdgpu_discovery.c:4065`). |
| DM | `amdgpu_dm.c:1397` -> `amdgpu_dm_init` (`:485`) | irq init, `dc_create`, `dm_dmub_hw_init`, `dc_hardware_init`, `dc_setup_system_context`, ... | Yes, in `dm-lite` form (section 6.3). |
| GFX / SDMA / MES / VCN | | RLC, IMU, CP rings, ... | No. |

### 1.3 Can GFX/SDMA/MES/VCN be skipped, and what breaks?

- **Mechanism (V).** Set `amdgpu.ip_block_mask` so only blocks {common?, gmc, ih, dm} are valid. Skipped blocks are skipped in `sw_init`, `hw_init`, `late_init` loops (`amdgpu_device.c:2380-2386`). We will not use that loop; the add-on calls the few functions it needs directly. The mask only tells us which blocks Linux treats as separable.
- **GC power (I).** `soc21.c:620-650` sets `AMD_PG_SUPPORT_GFX_PG` for GC 11.0.1. That flag is acted on only by the GFX block's `set_powergating_state`. With GFX skipped, GC stays in the SBIOS/PMFW state (clock-gated or off). Nothing in MMHUB, DCN, DMUB, or MP0 depends on GC (V for MMHUB flush path: `gmc_v11_0.c:238` only checks `gfx.is_poweron` for GFXHUB).
- **RLC/IMU (I).** RLC and IMU firmware are loaded by PSP autoload for GFX (`psp_load_non_psp_fw`, `amdgpu_psp.c:3978`). Display needs neither.
- **GMC flush (V).** MMHUB TLB flush uses direct register writes ("path is needed before KIQ/MES/GFXOFF are set up", `gmc_v11_0.c:268`). It does not need KIQ or MES.
- **What can break (I).** (a) `gmc_v11_0_late_init` -> `amdgpu_gmc_allocate_vm_inv_eng` iterates rings; with no rings it just does nothing. (b) Any code that reads `adev->gfx.*` structures that GFX sw_init would have filled. We avoid `amdgpu_device` entirely, so this is moot. (c) HDP flush after CPU writes: not needed when we write through the carve-out mapping (the carve-out is ordinary system RAM behind the MC, I) but use `sfence` after WC writes.
- **VBIOS (V).** DC and DMUB both need the VBIOS image: DMUB window 3 is a copy (`amdgpu_dm_dmub.c:238-243`), and `dc_create` takes it as `asic_id.atombios_base_address` (`amdgpu_dm.c:` dc_init block, `dc/core/dc.c:1112`). On Linux an APU reads it from ACPI VFCT. **The box has VFCT at 0x95BE9000, 0x4284 bytes (V, `/var/log/syslog` line 556)** and Haiku exposes `acpi_module_info::get_table` (`/boot/system/develop/headers/os/drivers/ACPI.h:294`, V on box). DC's bios parser calls `amdgpu_atom_execute_table` for some command tables (`dc/bios/command_table2.c:50`, V), so `amdgpu/atom.c` (MIT) is needed in P1c. DMUB runs the DIG/transmitter tables itself via `DMUB_CMD__VBIOS` commands (`dmub_cmd.h:1436-1464`, V).

## 2. PSP on this APU (question 2)

- **Is the SOS already running from the SBIOS? Almost certainly (I), and Linux has no way to load it (V).**
  - `psp_v13_0_4_init_microcode` requests only `psp_13_0_4_toc.bin` and `psp_13_0_4_ta.bin` (`psp_v13_0_4.c:36-55`). There is no sos/kdb/sysdrv blob for 13.0.4.
  - `bootloader_load_sos` and every `bootloader_load_*` return 0 immediately when `C2PMSG_81 != 0` (`psp_v13_0_4.c:60-66, 92-93, 125-126`).
  - P0 read `MP0_SMN_C2PMSG_33 = 0x80000000` (V, hardware). C2PMSG_81 and C2PMSG_64 were not read. P1a.0 reads them (byte offsets in 6.1).
- **What `psp_hw_init` does on 13.0.4 (V, `amdgpu_psp.c`).**

| Step | Source | On this ASIC |
|---|---|---|
| `amdgpu_ucode_init_bo` | `:4156`, `amdgpu_ucode.c:1213` | copies each registered fw (only DMCUB for us) into `firmware.fw_buf` (GTT unless `debug_use_vram_fw_buf`, `amdgpu_ucode.c:1191`, `amdgpu_drv.c:2303`) |
| `psp_ring_init` | `:70-91` | 4 KiB ring bo (VRAM|GTT) |
| `psp_hw_start` | `:3395` | all `bootloader_load_*` skipped (sos alive). `psp_ring_create` (`psp_v13_0_4.c:165-215`): wait `C2PMSG_64` bit31 ready; write ring MC addr to `C2PMSG_69/70`, size to `C2PMSG_71`, then `C2PMSG_64 = ring_type<<16`; `mdelay(20)`; wait `C2PMSG_64` bit31 response. Wptr via `C2PMSG_67`. |
| TMR | `psp_tmr_init :1055`, `psp_tmr_load :1109` | `boot_time_tmr` and `autoload_supported` are both true for 13.0.4 (`amdgpu_psp.c:192-195`), so `psp_skip_tmr` returns true (`:1098-1106`) and **no TMR command is sent**. No TMR bo is allocated (`:1074`). `psp_tmr_init` still sends `GFX_CMD_ID_LOAD_TOC` (`psp_load_toc :1029`), only to size the TMR. |
| `psp_load_non_psp_fw` | `:3978` | loops registered ucode; with autoload, SMC and MEC JT are skipped (`fw_load_skip_check :3899`). With GFX/SDMA/MES skipped, the only entry is `AMDGPU_UCODE_ID_DMCUB` -> `psp_execute_ip_fw_load` -> command `LOAD_IP_FW`, type `GFX_FW_TYPE_DMUB` (`amdgpu_psp.c:3684`) |
| ASD / RL | `psp_asd_initialize :2108`, `psp_rl_load :1600` | no asd/rl binary for 13.0.4; skipped (I) |
| TAs | `:4086-4113` | ras, hdcp, dtm, rap, securedisplay: each `dev_err` on failure and continues |

- **Which TAs are optional (V).** All of them. Failure only logs. HDCP and DTM are used only by `amdgpu_dm_hdcp` and the DM modules (content protection). RAP and securedisplay are not display-critical. Do not load `psp_13_0_4_ta.bin` in P1.
- **Minimal PSP command sequence, if PSP is needed (I from V code):**
  1. Allocate in the VRAM carve-out: 4 KiB ring, 1 KiB cmd buffer (`struct psp_gfx_cmd_resp`) plus extended tail, fence buffer, fw private buffer, DMCUB fw staging buffer. Use `debug_use_vram_fw_buf` semantics, so no GART is needed.
  2. `psp_ring_create` handshake above.
  3. Submit `GFX_CMD_ID_LOAD_IP_FW` (type DMUB, source = MC address of the staged `inst_const` incl. the 256-byte PSP header). Wait on the fence word (the submit path polls memory, no IRQ needed, I).
  4. Do not send LOAD_TOC, TMR, TA loads.
- **Cost estimate (I).** `amdgpu_psp.c` is 5.6k lines; the minimal path is about 400 lines hand-written against `psp_gfx_if.h` (MIT, `amd/amdgpu/psp_gfx_if.h`). Do not port `amdgpu_psp.c`.

## 3. DMUB load: PSP vs direct (question 3)

| | PSP load (Linux default) | Direct / backdoor (`fw_load_type=0`) |
|---|---|---|
| Selection | `amdgpu_ucode_get_load_type` default branch: non-zero -> PSP (`amdgpu_ucode.c:595-604`). Module param default -1 (`amdgpu_drv.c:167`). | `load_type == 0` -> `AMDGPU_FW_LOAD_DIRECT` (`amdgpu_ucode.c:597-598`); documented as "if supported by the ASIC" (`amdgpu_drv.c:386-391`). |
| Blocks added | PSP + SMU + IH with `use_bus_addr=false` | No PSP, no SMU (`amdgpu_discovery.c:4057-4068`); IH ring uses bus addresses (`ih_v6_0.c:633`) |
| DM sw_init | registers `ucode[DMCUB]` for PSP (`amdgpu_dm_dmub.c:604-613`) | nothing registered |
| DM hw_init | `dm_dmub_hw_init` (`:163`): `dmub_srv_hw_reset`, copy bss/vbios/mailbox clears, **no** inst_const copy (`:229-236`), `load_inst_const=false` (`:265-267`) | memcpy `inst_const` into window 0 (`:234-237`), `load_inst_const=true` |
| `dmub_srv_hw_init` | `dmub_srv.c:` (see `:845-935`): `hw_funcs.reset`, `setup_windows` (CW3..CW6 regs), `setup_mailbox`, `enable_dmub_boot_options` (`SCRATCH14`), `reset_release` (`SCRATCH15`, `DMCUB_CNTL.ENABLE`, `DMCUB_CNTL2.SOFT_RESET=0`) | additionally `dmub_dcn31_backdoor_load` (`dmub_dcn31.c:157-189`): `DMCUB_SEC_CNTL.SEC_RESET=1`; `DMCUB_REGION3_CW0_OFFSET/_HIGH/BASE/TOP` set to `gpu_addr - fb_base + fb_offset`, `CW1` likewise; `SEC_RESET=0`, `MEM_UNIT_ID=0x20` |
| Then | `dmub_srv_wait_for_auto_load` (100 ms): `SCRATCH0` bits `dal_fw` and `mailbox_rdy` (`dmub_srv.c`, V) | same |

- **Is direct load accepted by Phoenix hardware? Unknown (I).** There is no check, comment, or quirk for DCN 3.1.4 against it in the display code. `grep load_type` in `amd/display` finds only the three places above (V). Linux treats direct as a debug option. The same signed image is used (the direct path skips the 256-byte header and the footer, `amdgpu_dm_dmub.c:178-179`, `dmub_srv.c:175-203`). Whether the DMCUB security fuses allow a CPU-side CW0 is only answerable on the box. Evidence to collect first (read-only, P1b.0): `DMCUB_CNTL.DMCUB_ENABLE`, `DMCUB_SCRATCH0`, `DMCUB_SEC_CNTL.DMCUB_SEC_RESET_STATUS`, `DMCUB_CNTL2.DMCUB_SOFT_RESET`. `dmub_dcn31.c:478` exposes `is_dmcub_secure_reset` in diagnostics, so the SEC_RESET path is real hardware behaviour.
- **GOP state matters.** `dmub_dcn31_is_hw_init` = ENABLE and `dal_fw` (`dmub_dcn31.c`, V). If the SBIOS/VBIOS already runs a DMUB (likely, I), `dm_dmub_hw_init` first stops and resets it (`dmub_dcn31_reset`: GPINT `STOP_FW`, `SOFT_RESET`, `DMUB_CNTL.ENABLE=0`). If our load then fails, the DMUB-owned features (eDP power sequencing, ABM/backlight, PSR) stay down. Scanout itself continues (HUBP/OTG are independent). Backlight loss is the realistic failure (I). Rollback is a reboot.
- **Can P1 skip PSP entirely? NO (V hardware, P1b.1, 2026-11-20): direct load is impossible on this part, see the P1b results below.** The original reasoning was (I): That also drops the TOC/TA files from P1 (they stay in P0 for later). Decision rule in P1b: try direct first. If `SCRATCH0` never shows `dal_fw` or `SEC_RESET_STATUS` sticks, go to P1b' (PSP route).

## 4. Memory: carve-out only, no GART (question 4)

- **Layout (V, `amd/amdgpu/amdgpu_gmc.c:1190-1230`, `gmc_v11_0.c:687-720`).** On an APU Linux sets `aper_base = MMHUB FB_OFFSET << 24` (system physical base of the carve-out, here 0x760000000, V from P0) and `aper_size = real_vram_size` (4 GiB). The pre-OS (GOP) framebuffer is at carve-out offset 0 with size = `PRI_VIEWPORT_HEIGHT * SURFACE_PITCH.PITCH * 4` (`gmc_v11_0.c:519-537`, which reads `regHUBP0_DCSURF_PRI_VIEWPORT_DIMENSION`, `regHUBPREQ0_DCSURF_SURFACE_PITCH`, `D1VGA_CONTROL`). Haiku's EFI map has the whole range reserved, not RAM: `phys 0x75f340000-0x860000000 EfiReservedMemoryType` (V, box syslog), so Haiku never hands it out and `map_physical_memory` is the way in.
- **MC address vs physical (V).** Anything a GPU agent (DCN, DMUB, PSP, PMFW, IH) reads from the carve-out uses MC address `fb_start + off`, where `fb_start = MMMC_VM_FB_LOCATION_BASE << 24`. Physical = `mc - FB_LOCATION_BASE + FB_OFFSET` (the same formula is in `dmub_dcn31.c:79-86`, `dmub_dcn31_translate_addr`).
- **Can DC and DMUB run with zero GART? Yes (V for each piece).**
  - DMUB: every window is `DMUB_WINDOW_MEMORY_TYPE_FB` (`amdgpu_dm_dmub.c:524-537`); the bo is allocated VRAM|GTT (`:700+`), we force VRAM.
  - DC's own "GPU memory" requests (`dm_helpers_allocate_gpu_mem`, used by `dcn314_clk_mgr.c:819,831` for the PMFW watermark and DPM tables) are plain buffers whose MC address is handed to PMFW. Satisfy with the carve-out sub-allocator; return `fb_start + off` as the address (I).
  - DCN's own VM: `dc_setup_system_context` -> `dcn31_init_sys_ctx` -> `hubbub31_init_dchub_sys_ctx` programs `DCN_VM_FB_LOCATION_BASE/TOP`, `DCN_VM_FB_OFFSET`, `DCN_VM_AGP_*`. **The GART block (VMID 0/15 setup) is skipped when `page_table_start_addr == page_table_end_addr`** (`dcn31_hubbub.c`, V). Fill `dc_phy_addr_space_config` like `mmhub_read_system_context` (`amdgpu_dm.c:339-416`) with fb_base/fb_top/fb_offset from the MMHUB reads, AGP disabled (`agp_bot > agp_top`, as `amdgpu_gmc_set_agp_default`, `amdgpu_gmc.c:405-411`), gart start = end = 0, `is_hvm_enabled=false`, and set `init_data.flags.gpu_vm_support=false` (allowed, `amdgpu_dm.c:565-580`).
  - IH ring: system memory by bus address (section 5), also no GART.
- **GMC hw_init writes that DC depends on (V).** Only indirectly, through the MMHUB values it consumes by read: `MMMC_VM_FB_LOCATION_BASE/TOP`, `MMMC_VM_FB_OFFSET`, `MMMC_VM_AGP_*`, `MMMC_VM_SYSTEM_APERTURE_LOW/HIGH`. DC copies them into the DCN HUBBUB (`DCN_VM_*`). Linux's GMC rewrites the MMHUB aperture/TLB/L2 registers from its own placement; **we do not rewrite them in P1** (they are what scans out the GOP FB now). Dump and compare in P1a.0.
- **If GART is later needed (P2+, system-memory surfaces, GTT):** `gmc_v11_0_gart_init` + `mmhub_v3_0_1_gart_enable` + `flush_gpu_tlb` is a bounded 600-line port (I). Not in P1.

### Registers to read for memory (byte offsets into BAR5, V computed from headers + discovery)

| Register | Byte offset |
|---|---|
| `MMMC_VM_FB_LOCATION_BASE` | 0x6a3b0 |
| `MMMC_VM_FB_LOCATION_TOP` | 0x6a3b4 |
| `MMMC_VM_FB_OFFSET` | 0x6a35c |
| `MMMC_VM_AGP_BASE / BOT / TOP` | 0x6a3c0 / 0x6a3bc / 0x6a3b8 |
| `MMMC_VM_SYSTEM_APERTURE_LOW / HIGH_ADDR` | 0x6a3c4 / 0x6a3c8 |
| `MMMC_VM_MX_L1_TLB_CNTL` | 0x6a3cc |
| `MMVM_L2_CNTL` / `MMVM_CONTEXT0_CNTL` | 0x69c00 / 0x69d00 |
| `MMVM_L2_PROTECTION_FAULT_STATUS` | 0x69c30 |
| `DCN_VM_FB_LOCATION_BASE / TOP / OFFSET` | 0xe4d4 / 0xe4d8 / 0xe4dc |
| `DCN_VM_AGP_BOT / TOP / BASE` | 0xe4e0 / 0xe4e4 / 0xe4e8 |

(MMHUB segments: 0x13200, 0x1a000, 0x2408800; MMHUB regs here use seg index 1 = 0x1a000. Computed with `scratchpad\regs.py` from `mmhub_3_0_1_offset.h`.)

## 5. Interrupts (question 5)

- **IH is not needed in P1a-P1d.** Polling replacements (I from V code):
  - vblank: poll `OTG_STATUS_FRAME_COUNT` / `OTG_STATUS_POSITION` (OTG0: 0x14030 / 0x14028) or `dc_stream_get_scanoutpos`.
  - flip complete: poll `HUBPREQ0_DCSURF_FLIP_CONTROL.SURFACE_FLIP_PENDING` (bit 8) and `SURFACE_EARLIEST_INUSE` (6.2; `SURFACE_INUSE` reads 0 on the live pipe, V survey).
  - DMUB inbox commands: synchronous by design (`dmub_srv_wait_for_idle` in `dc_dmub_srv_cmd_execute`, I). DMUB outbox notifications (HPD, AUX reply for DPIA): poll `dmub_srv_stat_get_notification` from a timer thread (`dmub_srv_stat.c`, 128 lines, I).
  - HPD: poll `dc_link_detect` every ~1 s until P1e.
- **P1e: IH + MSI.**
  - `ih_v6_0` registers: `IH_RB_BASE/CNTL/RPTR/WPTR/WPTR_ADDR`, `IH_CHICKEN.MC_SPACE_GPA_ENABLE`, `IH_STORM_*`, `IH_INT_FLOOD_CNTL`, `IH_MSI_STORM_CTRL` (`ih_v6_0.c:211-420`).
  - With non-PSP load the ring is a bus-address (GPA) ring in system RAM (`ih_v6_0.c:633`, V). That needs bus == physical, which holds on Haiku (no IOMMU driver, scope section 6). **Caveat (V on box):** the ACPI `IVRS` table exists (syslog line 574), so the firmware describes an AMD-Vi. If the SBIOS left it enabled with a DTE for the GPU, DMA would be remapped or blocked. Haiku has no AMD-Vi driver, so it is normally left disabled (I); check in P1e.0 by reading the IOMMU control register via the IVRS base.
  - MSI on Haiku follows nvidia-haiku `nv/nvidia_gsp/nvidia/Device.cpp:131-137`: `get_msi_count` >= 1, `configure_msi(..., 1, &vector)`, `enable_msi`, `install_io_interrupt_handler`. Haiku on the box allocates single MSI vectors fine (syslog `msi_allocate_vectors: allocated 1 vectors`, V). Verify the GPU has MSI in its capability list (box `listdev -v`, P1e.0).
  - Top half: read `IH` wptr from the ring tail word, queue a DPC (`DPC.h` is on the box, V), bottom half decodes client ids (DCE client for vblank/HPD, DMUB outbox via `DMCUB` irq source).
  - DC irq services needed: `dm_irq` (`amdgpu_dm_irq.c`, 2.6k lines, MIT, V gate) is replaced by a small dispatcher keyed on DC `dc_irq_source` (I, ~600 lines).

## 6. EFI GOP takeover, staged path (question 6)

### 6.1 Registers for P1a (DCN 3.1.4, V computed with `regs.py` from `dcn_3_1_4_offset.h`; all have BASE_IDX 2 = segment 0x34c0)

Byte offset = (0x34c0 + reg) * 4. Pipe n = HUBP n.

| Register | HUBP0 | HUBP1 | HUBP2 | HUBP3 |
|---|---|---|---|---|
| `HUBPREQn_DCSURF_PRIMARY_SURFACE_ADDRESS` (low 32) | 0xeb28 | 0xee98 | 0xf208 | 0xf578 |
| `HUBPREQn_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH` | 0xeb2c | 0xee9c | 0xf20c | 0xf57c |
| `HUBPREQn_DCSURF_FLIP_CONTROL` | 0xeb6c | 0xeedc | 0xf24c | 0xf5bc |
| `HUBPREQn_DCSURF_SURFACE_CONTROL` | 0xeb68 | 0xeed8 | 0xf248 | 0xf5b8 |
| `HUBPREQn_DCSURF_SURFACE_INUSE` / `_HIGH` | 0xeb84 / 0xeb88 | 0xeef4 / 0xeef8 | 0xf264 / 0xf268 | 0xf5d4 / 0xf5d8 |
| `HUBPREQn_DCSURF_SURFACE_EARLIEST_INUSE` / `_HIGH` | 0xeb94 / 0xeb98 | 0xef04 / 0xef08 | 0xf274 / 0xf278 | 0xf5e4 / 0xf5e8 |
| `HUBPREQn_DCSURF_SURFACE_PITCH` | 0xeb1c | 0xee8c | 0xf1fc | 0xf56c |
| `HUBPREQn_VMID_SETTINGS_0` | 0xeb24 | (not listed) | | |
| `HUBPn_DCHUBP_CNTL` | 0xeacc | 0xee3c | 0xf1ac | 0xf51c |
| `HUBPn_HUBP_CLK_CNTL` | 0xead0 | 0xee40 | 0xf1b0 | 0xf520 |
| `HUBP0_DCSURF_SURFACE_CONFIG` / `PRI_VIEWPORT_START` / `_DIMENSION` | 0xea94 / 0xeaa4 / 0xeaa8 | | | |

OTG n = 0..3 (V): `OTGn_OTG_CONTROL` 0x14004, 0x14204, 0x14404, 0x14604; `OTGn_OTG_STATUS` 0x14024 (+0x200 each); `OTGn_OTG_STATUS_POSITION` 0x14028; `OTGn_OTG_STATUS_FRAME_COUNT` 0x14030; `OTGn_OTG_H_TOTAL` 0x13fa8; `OTGn_OTG_V_TOTAL` 0x13fbc; `OTGn_OTG_V_BLANK_START_END` 0x13fd8 (OTG0 shown; OTG1 = +0x200 for the 0x14xxx group, OTG1 H_TOTAL 0x141a8).

OTG update lock: `OTGn_OTG_MASTER_UPDATE_LOCK` 0x14128 (OTG0), 0x14328, 0x14528, 0x14728; `OTGn_OTG_GLOBAL_CONTROL0` 0x1413c...; `OTGn_OTG_GLOBAL_CONTROL2` 0x14144....

Power gating: `DOMAIN0..3_PG_STATUS` 0xd504, 0xd50c, 0xd514, 0xd51c (config at -4). Check before touching a pipe (a gated HUBP can read as all-ones; do not write).

DMCUB (for P1b.0 read-only): `DMCUB_CNTL` 0xdad8, `DMCUB_CNTL2` 0xdb00, `DMCUB_SEC_CNTL` 0xda38, `DMCUB_SCRATCH0` 0xda8c (boot status), `SCRATCH7` 0xdaa8, `SCRATCH14` 0xdac4, `SCRATCH15` 0xdac8, `INBOX1_WPTR/RPTR` 0xda58 / 0xda5c, `REGION3_CW0_OFFSET` 0xd9d4.

PSP (for P1a.0 read-only; MP0 seg 0x16000): `C2PMSG_33` 0x58184, `_35` 0x5818c, `_36` 0x58190, `_64` 0x58200, `_67` 0x5820c, `_69/70/71` 0x58214/18/1c, `_81` 0x58244.

Field bits (V, `dcn_3_1_4_sh_mask.h:17479-17488`): `DCSURF_FLIP_CONTROL`: bit0 `SURFACE_UPDATE_LOCK`, bit1 `SURFACE_FLIP_TYPE` (0 = flip at vsync/vupdate, 1 = immediate), bits 4+ `SURFACE_FLIP_VUPDATE_SKIP_NUM`, bit8 `SURFACE_FLIP_PENDING`, bit9 `HUBPREQ_MASTER_UPDATE_LOCK_STATUS`.

### 6.2 Double-buffer and flip semantics (V)

- Linux writes `SURFACE_FLIP_TYPE`, then `DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH`, **then** `_ADDRESS` low: "HW automatically latch rest of address register on write to DCSURF_PRIMARY_SURFACE_ADDRESS if SURFACE_UPDATE_LOCK is not used ... program high first and then the low addr, order matters!" (`dc/hubp/dcn30/dcn30_hubp.c`, `hubp3_program_surface_flip_and_addr`; DCN 3.1.4 uses it via `dcn31_hubp.c:87`).
- Completion: `hubp1_is_flip_pending` logic (`dcn10_hubp.c`, used by 3.x): flip pending = `FLIP_CONTROL.SURFACE_FLIP_PENDING` or `SURFACE_EARLIEST_INUSE != requested`. Poll both.
- Grouped update (not needed in P1a): `optc3_lock` (`dc/optc/dcn30/dcn30_optc.c`): `OTG_GLOBAL_CONTROL2.OTG_MASTER_UPDATE_LOCK_SEL = inst`; `OTG_MASTER_UPDATE_LOCK.OTG_MASTER_UPDATE_LOCK = 1`; wait `UPDATE_LOCK_STATUS`; unlock = write 0.
- MC address meaning: the HUBP address is a GPU virtual address in VMID 0; inside `[DCN_VM_FB_LOCATION_BASE, TOP]` it is the FB aperture, translated by `FB_OFFSET` (V from the dmub formula, `dmub_dcn31.c:79-86`, and `dm_dmub_hw_init` passing `fb_start` / `vram_base_offset`, `amdgpu_dm_dmub.c:251-252`). So the P1a buffer must be inside the carve-out and the same pitch/format/tiling as the GOP surface. GOP surfaces are linear (I, verify `SURFACE_CONFIG`).

### 6.3 Stages, smallest risk first

**P1a.0 DONE 2026-11-20 (V hardware, survey on haiku780).** Facts recorded below; they replace the I-level guesses in 6.1-6.2 where they differ.

| Item | Value (V) |
|---|---|
| Panel path | HUBP0 -> OTG0 only; OTG1-3 off; all four HUBP power domains on |
| Timing | 1920x1080 @ 60 Hz, total 2100x1130, ~142.4 MHz pixel clock |
| Surface | ARGB8888, linear, pitch 1920 (pixels) |
| HUBP0 surface address | MC `0x80_00000000` (VMID 0, FB aperture) |
| MMHUB and DCN_VM FB location | `0x8000`-`0x80ff` (x 2^24 = MC `0x80_00000000`-`0x80_ffffffff`), `FB_OFFSET` 0x760 (phys `0x760000000`) |
| AGP | BASE/BOT/TOP = 0/0/0: a 16 MiB window at MC 0, no overlap with the FB aperture |
| SYSTEM_APERTURE | LOW `0x00200000`, HIGH `0x0800003f` |
| PSP | sOS alive (`C2PMSG_64` bit 31 set). `C2PMSG_35` reads all-ones through BAR5 and is unusable; do not use it |
| Haiku fb | phys `0x7c00000000` = BAR0 + 0; BAR0 aliases carve-out offset 0; frame contents match the HUBP0 surface |
| `SURFACE_INUSE` | reads 0 on the live pipe; use `SURFACE_EARLIEST_INUSE` and `FLIP_PENDING` |


| Stage | What | New code | GPU writes | Exit |
|---|---|---|---|---|
| **P1a** flip GOP plane (**DONE 2026-11-20, V hardware**) | survey, then flip `PRIMARY_SURFACE_ADDRESS` to our own buffer in the carve-out, hold, restore | ~450 lines C, no shim | 2 dwords x (flip + restore), plus buffer fill | pattern visible, original restored; completion judged by `SURFACE_EARLIEST_INUSE` == requested address and `FLIP_PENDING` == 0 (`SURFACE_INUSE` reads 0 on the live pipe, V survey) |
| **P1b** DMUB up | carve-out sub-allocator, vendored `dmub/src` subset, direct load (then PSP route if needed), read fw state, send `DMUB_CMD__NULL` (`dmub_cmd.h:1905`) and one real query | ~800 hand + vendored dmub (~3.5k compiled for 3.1.x) + tiny shim | DMCUB regs, carve-out buffers | `SCRATCH0` shows `dal_fw` + `mailbox_rdy`; command round trip works |
| **P1c** `dc_create` + `dc_hardware_init`, no modeset | VBIOS from VFCT, atom, cgs, dm_helpers/dm_services, FPU wrapper, big-stack worker; seamless boot flags | shim 6-10k (I), dm-lite 2k | many (hw init), but plane/OTG/DIG untouched when seamless boot applies | links detected, EDID read, native mode listed, scanout unchanged |
| **P1d** full modeset | `dc_commit_streams` at native mode, our plane, flip loop | dm-lite 1.5k | full display pipeline | test image stable 10 min; flips tear-free |
| **P1e** IH + MSI | vblank/HPD/DMUB outbox by interrupt | ~1k | IH regs | vblank rate matches mode |
| **P1f** unload/reload | unload leaves scanout intact or restores GOP | ~300 | restore | survives unload/load |

**P1a DONE 2026-11-20 (V hardware).** Code: `driver/p1a/radeon_dcn_p1a.c` (branch `p1a-flip`).

| Item | Result (V) |
|---|---|
| In-kernel gate | PASS: boot frame buffer phys `0x7c00000000` = BAR0 alias, VRAM offset 0 |
| Test buffer | VRAM offset `0x2000000` (MC `0x8002000000`) |
| Avoided region | DMCUB visible windows REG4/CW3-6 at VRAM `0xffe00000`-`0xffe6ffff` (CW0/CW1 are not visible) |
| Write | HUBP0 `ADDRESS_HIGH` = `0x80`, then `ADDRESS` = `0x02000000` |
| Flip | confirmed via `EARLIEST_INUSE` after 2365 us with `FLIP_TYPE` 0 (vsync) |
| Display | user saw the magenta box on the panel |
| Restore | 5 s timer wrote `0x80`/`0x0`; `EARLIEST_INUSE` read back `0x8000000000` on the first check |
| Notes | Haiku keeps its framebuffer graphics driver throughout (expected). A reboot with the misc driver installed booted normally. |

**P1b.0 DONE 2026-11-20 (V hardware).**

| Item | Value (V) |
|---|---|
| DMUB at handoff | running the pre-OS (VBIOS/PSP-loaded) firmware: `DMCUB_CNTL` 0x001900c6, `SCRATCH0` 0x2 (`dal_fw`=0, `mailbox_rdy`=1) |
| GOP DMUB memory | VRAM `0xffe00000`-`0xffe6ffff`: REGION4 inbox, CW3 VBIOS, CW4-6 |
| CW0/CW1/CW2 | read 0: PSP-owned, secure |
| Window roles (correction) | CW2 = bss/data (never programmed on dcn31), CW3 = VBIOS |
| PSP | sOS alive, no ring created |
| VBIOS | VFCT image 0x4200 bytes at phys `0x95be9000` |
| Display | external monitor (`SCRATCH5` `edp_on`=0) |

**P1b.1 FAILED as a load (V hardware, 2026-11-20).** Code: `driver/p1b/radeon_dcn_p1b.c` (direct/backdoor load; buffers through the carve-out alias at phys `0x764000000`, uncached).
- STOP_FW and reset were clean. The data windows CW3-6, REGION5, INBOX1 and OUTBOX0/1 took our writes.
- `DMCUB_SEC_CNTL`, CW0 and CW1 **ignore host writes** (read back 0): secure and PSP-owned (`dmub_dcn31.c:478`, `is_dmcub_secure_reset`).
- On release the core re-ran the PSP-loaded pre-OS image (same code pointers in fw_state, `SCRATCH0` 0x2 again, 106 trace entries, no faults), so `dal_fw` was never set.
- Scanout (HUBP0 to OTG0) stayed up with DMUB stopped and held in reset.
- **Conclusion: direct load is impossible on this Phoenix part.** Linux also defaults to PSP load here (`amdgpu_ucode.c:597-603`). The "direct first, PSP fallback" decision rule above is closed: P1b.2 is now the main route and PSP is required.

**P1b DONE 2026-11-20 (V hardware, P1b.2 PSP route).** Code: `driver/p1b/radeon_dcn_p1b.c`, branch `p1b-dmub`.

| Step | Result (V) |
|---|---|
| S0 | sOS alive, ring-ready |
| PSP KM ring | created at MC `0x8004300000` (`C2PMSG_69/70/71/64`) |
| `LOAD_TOC` | returned `tmr_size` |
| `SETUP_TMR` | at VRAM 128 MiB (MC `0x8008000000`); fence OK after 50 ms, status 0 |
| `LOAD_IP_FW` DMUB | type 51, 0x558a0 bytes; fence OK after 68 ms, status 0; PSP placed the DMCUB at TMR MC `0x80_08d10000` |
| State after load | the PSP left the VBIOS DMUB stopped: `CNTL.ENABLE`=0, `SOFT_RESET`=1, `SCRATCH7` 0xdeaddead |
| `dm_dmub_hw_init` minus backdoor | CW3-6, REGION5, mailboxes, `SCRATCH14` 0x08000280, release: `SCRATCH0` 0x3 (`dal_fw`=1, `mailbox_rdy`=1) after 6 us |
| Commands | `DMUB_CMD__NULL` and `QUERY_FEATURE_CAPS` round trips OK (`ret_status` 0: psr 2, replay 1, others 0) |
| Firmware | 0x08006500 |
| Scanout | HUBP0 unchanged (gate PASS); 56 register writes; no faults |

Notes: CW BASE registers read back only bits 28:0 (0x63000000 reads 0x03000000), which is expected.

Open: (1) the `SETUP_TMR` placement at 128 MiB is not proven against the VBIOS fw-usage table. (2) The PSP ring is destroyed only on unload.

Next: **P1c** (`dc_create` + `dc_hardware_init` with seamless boot; FPU wrapper + big-stack worker; Linux-API shim).

(Original P1b.2 plan, kept for reference) **P1b.2 PSP route**: PSP ring create, `LOAD_IP_FW` type `GFX_FW_TYPE_DMUB`, then reset, data windows, mailbox, `SCRATCH14`, release. Treat an auto-load timeout as a warning, as Linux does (`amdgpu_dm_dmub.c:305-307`). Gate success on `mailbox_rdy` plus a `DMUB_CMD__NULL` / query round trip.

Driver fixes to carry into P1b.2: verify that every register write sticks (read back and compare); fix the "after -1 us" timeout print; tolerate the auto-load timeout.

P1a detail (as planned):
1. P1a.0 survey (read-only). Dump section 6.1 and 4 registers; read Haiku's `frame_buffer` boot item (physical address, size, pitch; `nv/nvidia_gsp/.../os-haiku.cpp:1162-1190` shows the pattern, per scope). Decide: active pipe = a HUBP with nonzero `PRIMARY_SURFACE_ADDRESS`, `DCHUBP_CNTL` not blanked, its PG domain on, `VMID_SETTINGS_0.VMID == 0`. Compare **VRAM offsets, not raw physical addresses** (V survey: Haiku's fb phys is `0x7c00000000` = BAR0 + 0, a different alias of carve-out offset 0 from the `0x760000000` base): require `mc - (FB_LOCATION_BASE<<24)` == `haiku_fb_phys - BAR0_base` (equivalently `- carve-out base` when the carve-out is addressed directly), and require the surface (`pitch * height`) to fit inside BAR0 so the CPU can map it. If not, stop: the model is wrong.
2. P1a.1 flip. Pick the new buffer at carve-out offset `align(GOP_end, 2 MiB) + 64 MiB`, never in the top 128 MiB (TMR/discovery live there, V P0: top 64 KiB reads all-ones). Map with `map_physical_memory`, set write-combining (`vm_set_area_memory_type`, per scope N3), copy the GOP image, draw a visible marker, `sfence`. Save `FLIP_CONTROL`, ADDR, ADDR_HIGH. Write HIGH then LOW. Poll up to 100 ms (>= 2 frames at 60 Hz, I). Hold 5 s. Restore HIGH then LOW. Poll. A kernel timer restores unconditionally at 8 s even if the userland tool dies. The ioctl refuses to run twice without an explicit `restore`.
3. Hang guards: before each batch, read PCI vendor id via the PCI module (device-alive check); read `DOMAINn_PG_STATUS`; never write if a read returned 0xffffffff.

### 6.4 Seamless boot (V)

Linux's own takeover of a GOP-lit APU panel is `seamless_boot_edp_requested` (`amdgpu_dm.c`, `init_data.flags.seamless_boot_edp_requested`; enabled by `amdgpu_device_seamless_boot_supported`, APU and DCE >= 3.0.0, `amdgpu_device.c`). DC then keeps the eDP timing and skips the full blank (`dc.c:191-200, 2326-2348`). Use it in P1c/P1d; it is the GOP-to-DC bridge Linux itself uses.

## 7. Kernel FPU (question 7)

### 7.1 What Haiku provides (V from `hk/` and the box)

- The kernel is compiled **without** `-mno-sse`: only `-mno-red-zone -fno-omit-frame-pointer` for x86_64 (`hk/build/jam/ArchitectureRules:455-456`). (The P0 `Makefile` adds `-mno-sse` and the comment "the kernel does not save FPU state". That comment is wrong, see below; the flags are harmless for P0.)
- Entry from user mode (interrupt, exception, syscall paths in `intr_bottom_user`) does `xsave`/`fxsave` of the full state mask into `thread->user_fpu_state` and restores it on exit (`hk/src/system/kernel/arch/x86/64/interrupts.S:263-280, 295-312`).
- Interrupt from kernel mode (`intr_bottom`, `:216-246`) **saves the whole FPU state on the current stack** (`gFPUSaveLength` bytes, aligned 64) and restores it after the handler. So a kernel thread that is preempted while using SSE/AVX keeps its registers, and ISRs may use FPU too.
- `gX86SwapFPUFunc` is 32-bit only (`arch_thread.cpp:234-236`, `#ifndef __x86_64__`). x86_64 relies on the above.
- This box: `xsave xsavec xsaves avx avx2 avx512*`, and the kernel logged `enable XSAVEC 0xe7 2432` (V, syslog line 427): XSAVEC with mask 0xe7 (x87, SSE, AVX, opmask, ZMM_Hi256, Hi16_ZMM) and a **2432-byte** save area.
- Kernel stack is 16 KiB on 64-bit (`hk/headers/private/kernel/kernel.h:70-72`, `KERNEL_STACK_SIZE = 4 pages`).
- No `kernel_fpu_begin`-style API exists. None is needed for correctness (I), with the following requirements.

### 7.2 Requirements for `kernel_fpu_begin/end` on Haiku (I)

1. No blocking inside the section. A voluntary context switch on x86_64 saves only GPRs (`x86_context_switch`), so XMM contents are not preserved across a sleep. Linux has the same rule (`preempt_disable` in `dc_fpu_begin`, `amd/display/amdgpu_dm/dc_fpu.c:90-107`), and DC already complies (it cannot sleep under `DC_FP_START`).
2. Set a sane FP environment on entry: `fnclex; fninit`-equivalent for x87 (DML does not use x87 for the hot path but `long double` can appear) and `ldmxcsr 0x1f80`. User MXCSR could unmask exceptions. Restore the saved MXCSR on exit. Keep the nesting counter per CPU/thread, like `dc_fpu.c` (`fpu_recursion_depth`), because DC nests sections.
3. Do not call from an ISR (DC does not; `WARN_ON_ONCE(!in_task())` exists in Linux too).
4. Compile the DML files with `-msse2 -mhard-float`-equivalent (default on x86_64 GCC) and `-mstackrealign` (cheap insurance). Do not enable AVX-512 codegen (`-mno-avx512f`): fewer state bytes touched, no frequency/state surprises (I).
5. Linux builds exactly these with `CC_FLAGS_FPU` (`amd/display/dc/dml/Makefile`, V: a per-file list incl. `dcn314_fpu.o`, `display_mode_vba_314.o`, `dcn31_fpu.o`, `dcn30_fpu.o`, `dcn20_fpu.o`, `display_mode_vba.o`). Everything else in DC is built `CC_FLAGS_NO_FPU`. Mirror that (I): the non-DML DC code has to compile with `-mgeneral-regs-only` to prove it never touches SSE outside DC_FP sections.

### 7.3 The real risk: stack depth (I)

- Interrupt-from-kernel adds 2432 bytes plus the iframe to the interrupted stack. `display_mode_vba_31/314` frames are large (Linux warns at 3072 bytes, `dml/Makefile` `frame_warn_limit`). DML call chains also nest several levels. 16 KiB can overflow under an interrupt in the worst spot (Haiku notes a stack overflow shows as a double fault, `kernel.h:64-68`).
- Mitigations, in order: (1) run every DC entry point on one dedicated worker thread (needed anyway: DC takes locks and sleeps); (2) give it a 128 KiB stack: allocate with `create_area(B_FULL_LOCK, B_KERNEL_READ_AREA|B_KERNEL_WRITE_AREA)` and switch `rsp` in a 20-line asm trampoline around DC calls. Haiku locates the current thread through `%gs:0`, not through `rsp` (V, `interrupts.S:263` `movq %gs:0,%r12`), and kernel-mode interrupts just continue on the current `rsp`. Only stack-walking debug code looks at the thread's stack bounds (I). Prove with a test in P1c: call a DML function under a synthetic 1 kHz timer storm. (3) `-fstack-usage` gate in CI: fail if any DML function frame exceeds 2.5 KiB.

### 7.4 DC_FP_START sites hit by DCN 3.1.4 (I with V counts)

- Whole `amd/display`: 121 non-define sites (scope section 1, V). Sites in files compiled for DCN 3.1.4:
  - `dc/resource/dcn314/dcn314_resource.c`: 3 (`populate_dml_pipes_from_context :1830-1837`, `update_bw_bounding_box :1848-1850`, `:1879`)
  - `dc/resource/dcn31/dcn31_resource.c`: 7 (`:1811, 1838, 1892, 1902, 1913, 1937, 1987`)
  - `dc/core/dc_state.c`: 7 (`:212-300, 392`), `dc/core/dc_resource.c`: 1 (`:4843`), `dc/dsc/rc_calc.c`: 1 (`:58`)
  - shared helpers from dcn30/dcn20 resource and `dc/hwss/dcn10/dcn10_hwseq.c` (2) are reachable (`dcn30_resource.c`: 13, `dcn20_resource.c`: 8). Count only reachable ones in P1c with a trace counter in the shim.
  - **Estimate: 15-25 distinct sites reachable** (I). All DML work lives in `dml/dcn314`, `dml/dcn31`, `dml/dcn30`, `dml/dcn20`, `dml/dsc`, `display_mode_vba.c` (about 40k lines of the 54k found by `wc` in `dml/dcn20,30,31,314` plus top level).

### 7.5 Options and recommendation

| Option | Cost | Risk |
|---|---|---|
| **(a) kernel FPU wrapper + big-stack worker** | ~150 lines (section 7.2) + 20 lines asm | stack depth (mitigated), MXCSR hygiene |
| (b) DML in userland (a `dml_server` process fed by an ioctl, structs copied) | needs DML + all `dc_state`/`dml_ctx` structures marshalled; DML is called from deep inside DC (`dc_validate_global_state`) many times per modeset | large re-architecture; round-trip latency; every DML touch of `dc` structs becomes a protocol |
| (c) software FP emulation | none exists for x86_64 GCC DML; `-mno-sse` makes doubles go through libgcc soft-float; DML would compile (`-msoft-float` unsupported on x86_64 without libgcc build) | not viable (I) |

**Recommend (a).** The kernel already preserves FPU state on every path that can interrupt kernel code (V), so the work is a wrapper, not kernel changes. Keep (b) as the escape hatch only if the stack test fails.

## 8. Linux-API shim scope for P1 only (question 8)

### 8.1 Can P1a and P1b be hand-written without the shim?

- **P1a: yes, entirely.** Only PCI lookup, BAR5 mapping with write access, `map_physical_memory` for the carve-out, `dprintf`, a timer, an ioctl. No Linux headers. ~450 lines.
- **P1b: yes with a ~300-line header set.** `display/dmub/src/*.c` includes `os_types.h` (`dmub_srv.c:46`), which in Linux pulls `<linux/slab.h>`, `<linux/delay.h>`, `drm_print.h`. Provide our own `os_types.h` first on the include path: `uint*_t`, `udelay`, `memcpy/memset/memcmp`, `ASSERT`, `BREAK_TO_DEBUGGER`, `DRM_ERROR`-style logging macro to `dprintf`, `container_of`, endian helpers. DMUB's own OS surface is just two register callbacks (`dmub_srv_create`, `reg_read/reg_write`) and `udelay` (`dmub_srv.c`, V: the struct is caller-allocated). The register headers `dcn_3_1_4_*` and `yellow_carp_offset.h` are plain `#define`s. The `dmub_srv.c` file lists 20 ASIC variants; carry a patch that compiles only DCN20/21/30/31/314 (`patches/0001`, ~60 lines).

### 8.2 P1c shim (what must exist to compile and run DC for 3.1.4) (I, from V include scan)

| Area | Needed | Source of truth |
|---|---|---|
| Headers DC includes | `linux/slab.h` (`kzalloc/kmalloc/kfree/kcalloc/krealloc`), `vmalloc.h`, `delay.h` (`udelay/mdelay/msleep/usleep_range`), `mm.h`, `kgdb.h` (stub), `compiler_attributes.h`, `asm/byteorder.h`, `drm/drm_print.h`, `drm/display/drm_dp_helper.h` (+ `drm_dp_mst_helper.h` types), `drm/drm_device.h`, `drm/display/drm_dsc_helper.h`, `cgs_common.h`, `amdgpu_dm/dc_fpu.h` | `amd/display/dc/os_types.h:30-58` (V) |
| `dm_services.h` | 34 declarations: `dm_read/write_reg_func`, `dm_get_timestamp`, `dm_delay_in_microseconds`, `dm_sleep_in_milliseconds`, `dm_bandwidth_update`... | `dc/dm_services.h` (305 lines, V) |
| `dm_helpers.h` | 36 helpers: `dm_helpers_dp_*` (AUX/DPCD), `dm_helpers_parse_edid_caps`, `dm_helpers_allocate_gpu_mem`, `dm_helpers_*_hdmi`..., many can be no-ops in P1c | `dc/dm_helpers.h` (260 lines, V) |
| cgs | `cgs_read/write_register`, `cgs_read_pci_config`, `cgs_atom_*` | `amdgpu/amdgpu_cgs.c` (414 lines, V in scope) |
| Fake `struct amdgpu_device` | only `mode_info.atom_context`, `reg_offset[]`, `pdev` for `command_table*.c` and DM helpers | `dc/bios/command_table2.c:50` (V) |
| Atom | `amdgpu/atom.c`, `amdgpu_atombios.c` subset; or stub if DMUB runs all needed tables | |
| DP helper | `drm_dp_*` constants and a few aux helpers; skip the I2C-over-AUX adapter | `drm/display/drm_dp_helper.c` MIT |
| FPU | `DC_FP_START/END`, `dc_assert_fp_enabled`, per-CPU depth | 7.2 |
| Sync | `spinlock`, `mutex`, `completion`, `wait_for_completion_timeout`, `atomic_t`, `kref`, `list_head`, `ktime_get`, workqueue (single worker) | |
| `dm-lite` | `dc_create` with `dc_init_data`, `dc_hardware_init`, `dc_setup_system_context`, stream/plane creation, `dc_commit_streams`, plane update | scope section 3.3; replaces `amdgpu_dm.c` |
| Not needed in P1 | TTM, GEM, drm_sched, dma-fence, dma-buf, KMS (`drm_crtc` etc.), hwmon, debugfs, RAS, XGMI, SR-IOV | |

Files by phase and licence status are in section 10.3.

## 9. Safety and recovery (question 9)

- **Design rules for the add-on.**
  - `init_hardware`/`init_driver` only read (map BAR5, read registers, enumerate). **No write at load.** Every write is an explicit ioctl from a root tool the user runs. A boot-time auto-load therefore cannot hang the box.
  - Publish as `misc/radeon_dcn`, not `graphics/...`, so app_server keeps using the EFI framebuffer driver (V box: `framebuffer: ... acc: framebuffer.accelerant`).
  - Device-alive check (PCI vendor id read) and an all-ones check before each write batch. A write-ahead log of (offset, old value) in a kernel ring so every write can be undone.
  - Watchdog kernel timer that restores the saved HUBP address and `FLIP_CONTROL` at a deadline (P1a); in P1b+ it restores GOP state if DC never reports ready.
- **GPU reset options on this APU (V).**
  - `soc21_asic_reset_method`: MP1 13.0.4 -> `AMD_RESET_METHOD_MODE2` (`amd/amdgpu/soc21.c`, `soc21_asic_reset_method`).
  - Mode2 = SMU message `SMU_MSG_GfxDeviceDriverReset` with `SMU_RESET_MODE_2` (`amd/pm/swsmu/smu13/smu_v13_0_4_ppt.c:1081-1085`). It resets the GFX side only, **not DCN, DMUB, or MMHUB** (I). It cannot recover a display hang. PMFW is alive from the SBIOS, but the message path needs the MP1 mailbox (`C2PMSG_66/82/90` for 13.0.4, I; same mailbox DC's clk_mgr uses).
  - Mode1 and PCI reset are not used on this APU; on an APU they would also wipe SBIOS state (GOP, PMFW config) (I). Do not issue.
  - `soc21_need_reset_on_init` is false on APUs (V), so a reload does not reset.
- **Recovery ladder for the display (I).** (1) write back saved HUBP address; (2) `dmub_dcn31_reset` and reload DMUB (`DMCUB_CNTL2.SOFT_RESET`); (3) `dc_hardware_init` again; (4) reboot, which restores the GOP framebuffer (nothing persistent is written to disk).
- **Keeping the box reachable (I).** ssh does not depend on the GPU (network and NVMe are separate PCI devices, V listdev/syslog). Failure modes that do kill the CPU side: (a) PCIe completion timeout on a read of an unpowered block (machine check or hang); mitigated by the PG status and alive checks; (b) a stray DMA write to RAM through an unprogrammed IH/DMUB address (only possible after P1b); mitigated by using only carve-out addresses in P1a-P1d and `create_area(B_CONTIGUOUS)` memory for IH in P1e; (c) stack overflow (7.3). Have a second terminal on the box (`ssh haiku780`), plus a local console for `kdl`.
- **Logs across KDL/reboot (V partly).**
  - Haiku keeps the previous boot's debug output: `kernel_args.h:93-100` has `previous_debug_output` and `previous_debug_size` (V, box header). Use `dprintf` (not buffered user-space logging) for every step with a short step tag so the last line identifies the stage.
  - The box has `/var/log/syslog` only, 211 KB, no `syslog.old` or `previous_syslog` file (V, `ls`). So **after a hang, the previous-session tail is not reliably on disk (I)**. Add: (1) the add-on keeps a 64 KiB in-memory ring readable through `/dev/misc/radeon_dcn` (lost on reboot); (2) run `ssh haiku780 'tail -f /var/log/syslog'` from the dev PC during every write test so the last lines are on the PC; (3) call `sync()` equivalent is not available in-kernel for the log; use the tail-f.
- **Rollback (V).** Delete the add-on (and its `dev/misc` symlink) from `/boot/system/non-packaged/add-ons/kernel/drivers/` (V on box: `bin` and `dev` dirs exist, P0 is installed there) and reboot. The EFI framebuffer driver returns (it loads at every boot). To stop an in-progress test without a reboot: unloading is not safe after a write (Haiku has no `rescan` command); use the tool's `restore` command first.

## 10. The plan

### 10.1 Sub-phases

Sizes are lines of **new** code unless "vendored". Risk: L/M/H.

| Phase | Goal | Exact actions | Files to port or write | Size | Exit criterion | Risk | Rollback |
|---|---|---|---|---|---|---|---|
| **P1a.0** | read-only survey | extend P0 `amdgpu_p0.c` (or new `radeon_dcn.c`) with a read-only `survey` ioctl dumping 4, 6.1 registers and the Haiku `frame_buffer` boot item; print Linux-equivalent derived values | `radeon_dcn.c`, tool `radeon_dcnctl.c` | ~250 | dump shows an active HUBP, `phys` formula equals Haiku fb phys, MMHUB aperture covers the GOP surface, PG domains on | L | none (no writes) |
| **P1a.1** | prove CPU write + scanout | flip/hold/restore, 6.3 | same | +200 | marker pattern visible 5 s, original restored automatically, repeatable 10x | L-M | `restore` cmd, watchdog, reboot |
| **P1b.0** (**DONE 2026-11-20**) | read-only DMUB/PSP survey | read DMCUB regs, C2PMSG_33/35/64/81, `DMCUB` boot status; decide direct vs PSP | add to survey | +100 | recorded: DMUB running? `dal_fw`? SOS alive? | L | none |
| **P1b.1** (**FAILED 2026-11-20, direct load impossible**) | carve-out allocator + DMUB direct load | allocator over carve-out; compile vendored `dmub/src` subset with `os_types.h`; build `dmub_srv_create/calc_region_info/calc_mem_info/hw_init` with `load_inst_const=true`; `fw_in_system_memory=false`; VFCT -> VBIOS window | vendored `dmub_srv.c, dmub_srv_stat.c, dmub_reg.c, dmub_dcn31.c, dmub_dcn314.c` + headers; hand `carveout.c`, `fw.c`, `acpi_vbios.c`, `p1b.c` | ~900 + vendored | `wait_for_auto_load` OK; `DMUB_CMD__NULL` round trip; fw version equals 0x08006500 | **M-H** (stops VBIOS DMUB) | reboot; backlight may be lost until reboot |
| **P1b.2** (**DONE 2026-11-20**) | PSP route | psp ring, `LOAD_IP_FW` DMUB, as 2 | hand `psp.c` against vendored `psp_gfx_if.h` | ~450 | DMUB boots via PSP | M | reboot |
| **P1c** | `dc_create`, `dc_hardware_init` | VBIOS parser init, `dc_create`, `dc_hardware_init` with seamless boot, `dc_setup_system_context` (6/4), link detect, EDID | vendored DC subset (dc/core, basics, bios, dce/dcn31/dcn314 res, hwss, clk_mgr dcn31/dcn314, dml, link, dsc, gpio, irq(for stubs)); shim, dm-lite | shim 6-10k, dm-lite 2k, vendored ~220k | DC created, links/EDID reported, scanout unchanged, DML FPU + stack test passes | **H** | reboot |
| **P1d** | modeset | `dc_commit_streams` native mode, plane at own buffer, flip loop, cursor off | dm-lite | +1.5k | stable 10 min, flips tear-free | H | reboot |
| **P1e** | interrupts | MSI + IH v6 + dispatcher; vblank/HPD/DMUB outbox | `ih_v6_0.c` (vendored subset or hand), `irq.c` | ~1k | vblank count matches refresh | M | disable IH, back to polling |
| **P1f** | unload/reload | leave scanout or restore GOP; reload works | `fini` path | ~300 | unload/load cycle x5 | M | reboot |
| **P1g** (optional) | GART | `gmc_v11_0` GART + `mmhub_v3_0_1_gart_enable` subset | `gmc.c` | ~600 | system-memory surface scans out | M | reboot |

### 10.2 Commands the USER runs (auto mode blocks GPU-writing runs by agents)

All on the dev PC unless stated. Paths use the box layout confirmed in P0.

```
# 0. one-time: confirm firmware files exist (P0 did this)
ssh haiku780 'ls -l /boot/system/non-packaged/data/firmware/amdgpu/'

# 1. build on the box (makefile-engine, same as P0)
scp -r radeon-dcn-p1 haiku780:~/ ; ssh haiku780 'cd ~/radeon-dcn-p1/driver && make && cd ../tools && make'

# 2. install loose (reversible)
ssh haiku780 'cp ~/radeon-dcn-p1/driver/objects.*/radeon_dcn /boot/system/non-packaged/add-ons/kernel/drivers/bin/ &&
  ln -sf ../../bin/radeon_dcn /boot/system/non-packaged/add-ons/kernel/drivers/dev/misc/radeon_dcn '
# Haiku has no `rescan` command: reboot to load a new binary

# 3. P1a.0 read-only survey
ssh haiku780 '~/radeon-dcn-p1/tools/radeon_dcnctl survey > ~/survey.txt; cat ~/survey.txt'

# 4. P1a.1 write test, with live log on the PC (second terminal)
ssh haiku780 'tail -f /var/log/syslog | grep radeon_dcn'          # terminal A
ssh haiku780 '~/radeon-dcn-p1/tools/radeon_dcnctl flip --hold 5'      # terminal B, needs you to watch the panel
ssh haiku780 '~/radeon-dcn-p1/tools/radeon_dcnctl restore'            # if the pattern stays

# 5. P1b.0 / P1b.1 (after review of the survey)
ssh haiku780 '~/radeon-dcn-p1/tools/radeon_dcnctl dmub-survey'
ssh haiku780 '~/radeon-dcn-p1/tools/radeon_dcnctl dmub-load --direct'

# abort / rollback at any time
ssh haiku780 'rm /boot/system/non-packaged/add-ons/kernel/drivers/dev/misc/radeon_dcn \
  /boot/system/non-packaged/add-ons/kernel/drivers/bin/radeon_dcn; shutdown -r'
```

The agent builds and reviews code and can run the read-only `survey`; the user runs `flip`, `dmub-load`, and everything that writes.

### 10.3 Licence status per ported file (run `license_gate.sh` before each import)

`amdgpu-p0\license_gate.sh` was run on these sets from the Linux tree (V): 21 files (amdgpu core and IP: `amdgpu_psp.c, psp_v13_0_4.c, gmc_v11_0.c, mmhub_v3_0_1.c, ih_v6_0.c, amdgpu_ih.c, nbio_v7_7.c, amdgpu_gmc.c, amdgpu_gart.c, amdgpu_ucode.c, soc21.c, hdp_v5_2.c, amdgpu_discovery.c, amdgpu_bios.c, amdgpu_acpi.c, atom.c, amdgpu_atombios.c, amdgpu_irq.c, amdgpu_wb.c, amdgpu_psp_ta.c, gfxhub_v3_0.c`): **0 offenders**. 120 files (`display/dmub` whole dir, `dc/hubp/dcn10,20,21,30,31`, `dc/optc`, `dc/dml/dcn20,21,30,31,314`, `dml/display_mode_vba.c`, `amdgpu_dm/{dc_fpu,amdgpu_dm_dmub,amdgpu_dm_irq,amdgpu_dm_helpers,amdgpu_dm_services,amdgpu_dm_pp_smu}.c`, `amdgpu_cgs.c`, `dcn_3_1_4_offset.h`, `mp_13_0_4_offset.h`): **0 offenders**.

| File or dir | Phase | Licence (gate) |
|---|---|---|
| `display/dmub/src/*`, `dmub/inc/*` | P1b | MIT (pass) |
| `include/asic_reg/dcn/dcn_3_1_4_{offset,sh_mask}.h`, `include/yellow_carp_offset.h` | P1a-P1b | MIT (pass for offset; run on the others) |
| `amdgpu/psp_gfx_if.h`, `include/asic_reg/mp/mp_13_0_4_*.h` | P1b.2 | MIT (run gate on import) |
| `dc/*` (DCN 3.1.4 set) | P1c | MIT, **except exclude** `dc_memory_pool.[ch]` (proprietary SLA) and stub `dce/dmub_abm_cacp.[ch]` (no grant) per scope section 5 |
| `dc/dml/dcn20,21,30,31,314`, `dml/display_mode_vba.c`, `dml/dsc` | P1c | MIT (pass) |
| `amdgpu_dm/{dc_fpu,amdgpu_dm_dmub,amdgpu_dm_helpers,amdgpu_dm_services,amdgpu_dm_pp_smu,amdgpu_dm_irq}.c`, `amdgpu_cgs.c` | P1c, adapted into dm-lite | MIT (pass); our adapted copies keep headers |
| `amdgpu/atom.c`, `amdgpu_atombios.c`, `amdgpu_bios.c`, `amdgpu_acpi.c` (VFCT part only) | P1c | MIT (pass) |
| `amdgpu/ih_v6_0.c`, `amdgpu_ih.c`, `amdgpu_irq.c` | P1e | MIT (pass); likely hand-reduced |
| `gmc_v11_0.c`, `mmhub_v3_0_1.c`, `amdgpu_gmc.c`, `amdgpu_gart.c` | P1g | MIT (pass) |
| `amdgpu_psp.c`, `psp_v13_0_4.c` | **reference only** (hand-written P1b.2) | MIT (pass) |
| Firmware blobs (`psp_13_0_4_toc/ta`, `dcn_3_1_4_dmcub`) | all | `LICENSE.amdgpu`: redistributable, not MIT; separate package (section 11) |

Hand-written files (P1a, shim, dm-lite, accelerant) are MIT with the repo header. Run `license_gate.sh` over `upstream/` and `src/` in CI so any new import or rebase failure is caught.

## 11. Repo and packaging

User decision (2026-11-20): the driver ships as a **package from its own repo**; upstreaming into Haiku is a later, separate decision once it is stable and long-term viable. The MIT goal and the licence gate stay because they govern any later merge.

### 11.0 Names (user decision)

| Thing | Name |
|---|---|
| Repo | `Druware/haiku-radeon-dcn` (GitHub, private to start) |
| Kernel driver | `radeon_dcn` (`dev/graphics/radeon_dcn`; in P1 the test node is `/dev/misc/radeon_dcn`) |
| Accelerant | `radeon_dcn.accelerant` |
| Packages | `radeon_dcn`, `radeon_dcn_firmware` |
| Control tool | `radeon_dcnctl` |

Rationale: avoids Haiku's existing `radeon_hd` / `radeon` / `ati` names, X547's RadeonGfx, and Linux's `amdgpu`. DCN names the display engine this 2D-first driver targets. The P0 probe keeps its name `amdgpu_p0`. The firmware directory stays `amdgpu/` because that is where linux-firmware and the P0 loader put the blobs.

### 11.1 Proposed layout

```
haiku-radeon-dcn/
  README.md  LICENSE (MIT)  LICENSES/ (MIT text; AMD per-file notices stay in the files)
  UPSTREAM.md                # pinned Linux tag + commit; file manifest; local-patch index
  upstream/amd/              # VENDORED, UNMODIFIED subset of drivers/gpu/drm/amd + include/asic_reg + required drm/display headers
  upstream/MANIFEST.txt      # one path per line + sha256; generated from the build lists
  patches/                   # ordered series (git format-patch), applied into build/ at configure time
    0001-dmub-restrict-asics.patch  0002-stub-abm-cacp.patch  0003-no-dc_memory_pool.patch ...
  shim/                      # clean-room Linux-API shim headers + impl (linux/*.h, drm/*.h, asm/*.h)
  src/kernel/                # add-on: pci, mmio, carveout, bo, fw loader, vbios (VFCT), fpu, irq, ioctl, dm-lite
  src/accelerant/            # radeon_dcn.accelerant (from P2)
  src/p0/                    # existing amdgpu_p0 probe, kept as a diagnostics tool
  tools/                     # ipdisc, decode.py, regs.py, survey ctl, license_gate.sh, fetch-firmware.sh, rebase.sh, gen-manifest.sh
  packaging/                 # .PackageInfo templates, haikuporter recipe(s)
  docs/                      # these plans, register notes
  .github/workflows/ or ci/  # license_gate, stack-usage gate, build on a Haiku runner/VM
```

- **Vendored unmodified.** `upstream/` is a straight copy of selected files at a pinned tag with `MANIFEST.txt` hashes. Never edited. All local changes are patches applied to a copy in `build/` (or via `-I` ordering for shim headers). This is what keeps rebase cost bounded: every patch is a rebase tax, every shim header is not.
- **Firmware is not in the repo.** `tools/fetch-firmware.sh` fetches from the linux-firmware GitLab at a pinned commit and verifies sha256. Blobs go only into the firmware package.
- **License gate in CI.** `license_gate.sh` over `upstream/` and `src/` as a required check. Known offenders are listed in a small allow-never list: `dc_memory_pool.*`, `dmub_abm_cacp.*` (excluded from the build or stubbed by patch).

### 11.2 Build system recommendation: Meson (with makefile-engine kept for P1a/P1b only)

| Option | For | Against |
|---|---|---|
| makefile-engine (what P0 uses) | zero setup; stock on Haiku; `DRIVER_PATH` handling | flattens object names (collisions risk across ~700 DC files, I); no per-file flags without hacks (DML needs `-msse2 -mstackrealign`, others need `-mgeneral-regs-only`); no patch/manifest step; one target per Makefile |
| **Meson (as nvidia-haiku does)** | many sources and per-file flags, `files()` generated from `MANIFEST.txt`, `custom_target` for the patch step, separate targets for kernel add-on and accelerant, out-of-tree `build/`, `meson install --destdir` straight into a package staging dir; already proven on Haiku by `nv/` (V per scope) | needs a custom link line for a kernel add-on (`-nostdlib -shared -Xlinker -soname=...` against `_KERNEL_`, replicating what makefile-engine does; one-time, I); kernel flags must be set by hand (`-mno-red-zone -fno-omit-frame-pointer -D_KERNEL_MODE ...`) |
| HaikuPorts recipe | the way to build the .hpkg reproducibly (`haikuporter`) | not a build system; wraps Meson. Use it for packaging, not for development |

**Recommendation: Meson for the repo, haikuporter recipe for packaging.** Use makefile-engine only for P1a and P1b.0/P1b.1 while the code is one directory (P0 already works this way) and port to Meson at the start of P1c.

### 11.3 Packages

| Package | Contents | Install location |
|---|---|---|
| `radeon_dcn-<ver>-1-x86_64.hpkg` | `add-ons/kernel/drivers/bin/radeon_dcn`; symlink `add-ons/kernel/drivers/dev/graphics/radeon_dcn -> ../../bin/radeon_dcn` (from P2; in P1 the node is `dev/misc/`); `add-ons/accelerants/radeon_dcn.accelerant` (P2+); `bin/radeon_dcnctl` | `/boot/system/packages` (system packages hierarchy; kernel add-ons from `~/config/packages` are not available at boot, I per scope) |
| `radeon_dcn_firmware-<linux-firmware-date>-1-any.hpkg` | `data/firmware/amdgpu/*.bin` (only the needed set), `data/licenses/LICENSE.amdgpu` | same; separate so the MIT driver package never contains non-MIT blobs |

- `.PackageInfo`: `requires: haiku >= <hrev>` (kernel ABI), `provides: radeon_dcn`, `suggests: radeon_dcn_firmware`. The driver refuses to touch the GPU if firmware files are missing (read-only report only).
- Recipe `SRC_URI` points at the tagged repo and at the pinned linux-firmware commit (checksums in the recipe); haikuporter fetches, so no blobs in git.
- Boot safety: the GOP framebuffer covers boot (no dependency on packagefs timing). Add `driver_settings` blocklist hint in docs so a bad build can be disabled from the boot menu (safe mode already skips non-system add-ons, I).

### 11.4 Development iteration (haiku780)

- **Loose install, no package.** Add-on to `/boot/system/non-packaged/add-ons/kernel/drivers/bin/`, symlink in `.../drivers/dev/misc/` (P1) or `.../dev/graphics/` (P2+), accelerant to `/boot/system/non-packaged/add-ons/accelerants/`, firmware in `/boot/system/non-packaged/data/firmware/amdgpu/` (V: all four paths exist on the box and P0 already uses the firmware path).
- `make install-box` (or `ninja install-box`) = build, `scp`, `reboot` (Haiku has no `rescan` command; a new add-on binary loads at boot). A reboot is the reset for anything that touched hardware (10.2).
- Build on the box with stock tools for now; cross-building from the PC needs a Haiku cross toolchain (not available here, I). A Haiku VM with the same toolchain is the CI runner.
- Produce an `.hpkg` only at milestone tags.

### 11.5 Rebase strategy against upstream Linux

1. Pin a **released tag** (not `-rc`). Today's snapshot is 7.4-rc3, commit 65e4fd94 (V); move the pin to the matching final tag before the first release.
2. `tools/rebase.sh <tag>`: fetch the tag into a scratch clone; regenerate `upstream/` from `MANIFEST.txt` (list of paths; new files reported as "missing from manifest", deleted ones as "gone upstream"); apply `patches/` with `git apply --3way`; run `license_gate.sh`; print patch hunks that failed and files that changed in DCN 3.1.4 paths (`git diff --stat` limited to the manifest).
3. Cadence: **only with a reason**: a DCN 3.1.4/DMUB bug fix, a firmware version requirement (`dmub_cmd.h` struct changes require a matching `dcn_3_1_4_dmcub.bin`, version 0x08006500 now, V), or a security fix. Otherwise once a year at most. DC is the fast-moving part (dml2 and dcn4x churn does not touch the 3.1.x files we vendor, I).
4. Keep patches few and small. Prefer shim headers (no rebase cost) over patches. Each patch carries a one-line reason and the file/line it touches in `UPSTREAM.md`.
5. Pin the firmware separately (linux-firmware commit) and test a firmware bump together with the DC pin, since DMUB command structs are versioned together.

## 12. Open items for P1a/P1b (verify on the box before anything else)

| Item | How |
|---|---|
| SOS alive: `C2PMSG_81 != 0`, `C2PMSG_64` ready bit | P1a.0 survey (6.1 offsets) |
| Active HUBP, pipe mapping, VMID, surface format/pitch | P1a.0 |
| GOP surface address model equals Haiku fb phys | P1a.0, hard gate |
| DMUB state at handoff (`ENABLE`, `SCRATCH0`, `SEC_RESET_STATUS`) | P1b.0 |
| Direct DMUB load accepted | P1b.1 (first true unknown) |
| Free region of carve-out for our buffers; top 128 MiB reserved | P1a.0 (probe words read), keep buffers below 1 GiB |
| AMD-Vi state vs bus-address IH | P1e.0 |
| Stack depth under DML + interrupts | P1c synthetic test |
| GPU exposes MSI | `listdev -v`, P1e.0 |
| Which DC_FP_START sites are reached | counter in shim, P1c |

## 13. Corrections to earlier notes

- `AMDGPU-PORT-SCOPE.md` section 6 says Haiku kernel FPU use is unverified. Verified: allowed and state-preserving on x86_64 (7.1). The P0 `Makefile` comment "the kernel does not save FPU state" is wrong; it does (on interrupt entry from user mode and from kernel mode).
- The SMU/swsmu block is not part of P1: Linux adds it only for PSP load type (`amdgpu_discovery.c:4065`), and DC's clk_mgr reaches PMFW directly.
- GC/GFX is not needed by GMC on GC 11: gfxhub is enabled by `gfx_v11_0.c:4817`.
