# DC shim measurement: running Linux DC on Haiku for DCN 3.1.4 (Radeon 780M)

Marks: **V** = measured here (command or tool output). **I** = inferred. Source: Linux 7.4-rc3 (commit 65e4fd94), `drivers/gpu/drm/amd/display` (`dc/`, `dmub/src`), gcc 13.3.0.
Purpose: replace the unverified "6-10k line shim" (AMDGPU-P1-PLAN.md section 8, P1c row) with a measured number before P1c is committed.

## 0. Headline

| Item | Result |
|---|---|
| DC files for DCN 3.1.4 display (link closure) | **187 `.c`, 169,957 lines (128,903 code)**, out of 550 files / 467,826 lines in `dc/`+`dmub/src` (V). Unmodified except 8 dispatch sites (+17 lines, V) |
| AMD headers on top | 326 DC/dmub headers (91k lines), 13 other AMD headers (18k), **37 generated register headers = 704,514 lines / 74.7 MB** (V) |
| Linux/DRM identifiers DC proper needs from outside AMD | **~118** (18 typedefs, 10 constants, 8 struct stubs, 26 trivial macros/functions, 52 simple wrappers, 3 kconfig macros, 1 hand struct). **None needs real kernel machinery**: no mutex, spinlock, workqueue, completion, idr/xarray, PCI, firmware (V) |
| Link contract of the 187 files | **101 undefined symbols**: 44 DM callbacks, 2 vendored `drm_dsc_*`, 2 `amdgpu_atom_*`, 53 Linux/compiler names (V, real `ld --gc-sections`) |
| Hand-written Haiku code for Option A | **~3.5-6k lines** (header shim 0.4-0.8k, dm-lite 2.5-4k, FPU/stack 0.2k) versus the plan's 8-12k (I, from V counts) |
| DC_FP_START sites reachable | **19 sites in 16 functions** (9 files); 13 files need SSE (V) |
| Licences | 186 of 187 `.c` are MIT; only `dce/dmub_abm_cacp.c` has no grant (V) |
| Recommendation | **Option A**, staged through Option C (section 6) |

The plan's 6-10k overshoots roughly tenfold for the DC-proper contract. Most of the remaining work is dm-lite (the 44 callbacks and the glue), not Linux emulation.

## 1. DC file set (question 1)

**Method (V).**
1. `gcc -E` of all 562 candidate files (all of `dc/`, `dmub/src`, 6 `amdgpu_dm`, 6 `amdgpu` files) with the real AMD headers, so macros such as `REG_UPDATE` expand to the real callee. Config: `CONFIG_DRM_AMD_DC_FP=1`, `DC_DCE=1`, `X86=1`, SI off.
2. A tokenizer finds function and initialised-table definitions per file and follows identifier references from roots (function-level reachability, like `ld --gc-sections`). The file set is every file with at least one reachable definition.
3. Cross-check by a real link (below).

**Roots:** about 45 dm-lite entry points taken from what `amdgpu_dm.c` calls (`dc_create`, `dc_hardware_init`, `dc_commit_streams`, `dc_update_planes_and_stream`, `dc_link_detect`, state/stream/plane, scanout/vblank/cursor, irq lookup/set, dmub notifications) plus the dispatch targets below. Using all 1,754 identifiers called anywhere in `amdgpu_dm/*.c` as roots adds only **5 DC files** (`dc_stat`, `dc_fused_io`, `dce_i2c`, `dce_i2c_sw`, `dmub_srv_stat`) and 5 DM-side files, so the closure is not sensitive to the root choice.

**Dispatch sites.** Without single-ASIC'ing them the closure pulls 517 of 562 files (V, first run). Eight sites, each a `switch` on `dce_version`, `chip_family`, `dmub_asic` or `dml_project`:

| Site | Patch |
|---|---|
| `dc_create_resource_pool` (`core/dc_resource.c`) | keep the `DCN_VERSION_3_14` case |
| `dc_clk_mgr_create`, `dc_destroy_clk_mgr` (`clk_mgr/clk_mgr.c`) | `AMDGPU_FAMILY_GC_11_0_1` -> `dcn314_clk_mgr_construct/destroy` |
| `dal_hw_factory_init`, `dal_hw_translate_init` (`gpio/`) | `dcn30` init (3.14 maps to it) |
| `dal_bios_parser_init_cmd_tbl_helper2` (`bios/command_table_helper2.c`) | dce112 table2 |
| `dml_init_instance` (`dml/display_mode_lib.c`) | `dml314_funcs` |
| `dmub_srv_hw_setup` (`dmub/src/dmub_srv.c`) | DCN31 block only |
| `dc_construct_soc_and_ip_translator` | empty (no translator for DCN3x) |

**Patch size (V):** 8 files, +17 lines, -989 lines (the removed lines are the other ASICs' cases). Ship this as a small patch; the alternative is 50+ extra files per generation.

**Dead on 3.1.4, replaced by 7 stub functions (about 15 lines, V link test):**
- SPL scaler (`use_spl`): `sspl/` and `dc_spl_translate.c`.
- DML2 (`using_dml2`): `dml2_create`, `dml2_create_copy`, `dml2_destroy`.
- v1 VBIOS parser: `bios_parser_create` (Phoenix uses atomfirmware, `bios_parser2`).

*Without* stubbing DML2, `dc_state.c` pulls in **+46 files / +53,274 lines** (V). That is the largest avoidable item. That these paths are dead at runtime is I (source reading, not run).

### Result (V)

| Group (dir under `dc/`) | .c files | raw lines | code lines |
|---|---:|---:|---:|
| core | 11 | 26,080 | 19,402 |
| dml (+calcs, dcn20/30/31/314, dsc) | 14 | 25,370 | 22,077 |
| link (protocols, hwss, accessories) | 31 | 21,881 | 15,937 |
| hwss (dce, dce110, dcn10/20/21/30/31/314) | 9 | 14,764 | 10,815 |
| resource (dcn10/20/30/31/314) | 5 | 12,185 | 9,532 |
| dce (abm, aux, clock_source, i2c, dmub_*, audio) | 13 | 8,927 | 6,509 |
| dio (stream/link encoders) | 11 | 7,501 | 5,172 |
| bios | 8 | 6,432 | 4,800 |
| hubp, dpp, hubbub, optc, mpc, opp, dccg (5/6/5/5/3/2/3 files) | 29 | 22,328 | |
| other (clk_mgr, dsc, gpio, hpo, dmub/src, basics, irq, dwb, hdcp, dcnNN helper dirs, dc top level) | 56 | 24,489 | |
| **Total** | **187** | **169,957** | **128,903** |

By generation (V): common (core/link/basics/bios/dsc/gpio/dce/hdcp/dmub) 101 files / 81,165 lines; dce110+dce112 2 / 3,987; dcn10 16 / 17,862; dcn20 16 / 16,548; dcn21 3 / 1,929; dcn30 22 / 22,292; **dcn301 0 files** (never referenced); dcn31 15 / 10,362; dcn314 12 / 15,812. Nothing from dcn32 or later is pulled once the dispatch sites are cut. Full list: Appendix A.

**Headers (V, `gcc -M` over the 187 files):**

| | files | raw lines | code lines |
|---|---:|---:|---:|
| `.c` | 187 | 169,957 | 128,903 |
| DC/dmub headers | 326 | 91,384 | 64,057 |
| other AMD headers (`include/`, `amdgpu/atom.h`, `pmfw_if`) | 13 | 18,267 | 13,378 |
| **generated register / IP-offset / irq-src headers** | **37** | **704,514** | **627,042** (74.7 MB) |

The 37 register headers include other generations (e.g. `dpcs_4_2_0_sh_mask.h`, 103k lines) because the dcn20/30 resource files include them. They are compile-time only.

**Cross-check by real link (V).** All 187 files were compiled to objects (aarch64 gcc 13.3, `-O1 -ffunction-sections`, stub headers, patched dispatchers), then linked with `ld --gc-sections -u <roots>`. **183 objects keep at least one section.** The 4 others are `basics/vector.c` (my tokenizer over-approximates by name there) and the 3 `dmub/src` files that only `dc_dmub_srv_create` reaches (DM calls it, `dc_create` does not). The undefined symbols after the link are exactly Linux, DM, atom and dsc, with **no leak into any other ASIC**.

DM-side files in the Linux closure (the parts dm-lite replaces, V): `amdgpu_dm_helpers.c` 1,974, `amdgpu_dm_dmub.c` 984, `amdgpu_dm_services.c` 178, `dc_fpu.c` 131, `amdgpu/atom.c` 1,739 lines. With the full DM root set also `amdgpu_dm_irq.c` 2,647 and `amdgpu_dm_pp_smu.c` 846.

## 2. Linux API surface (question 2)

**Method (V).** `gcc -fsyntax-only -std=gnu11` on each of the 187 files with an include path of AMD headers only.
- Every non-AMD header is an **empty file** (24 distinct ones are included, listed below).
- `amdgpu.h` is replaced by a 3-line stub with `struct amdgpu_device { mode_info.atom_context }`. That is the only field DC reads (`bios/command_table2.c:50-70`).
- Vendored: `drm_dp.h`, `drm_dp_helper.h`, `drm_dsc.h`, `drm_dsc_helper.h`, `amd_asic_type.h`.
- An iteration script adds a stand-in for each name gcc reports (staged: base typedefs, structs, constants) and records every name, until **0 errors remain** (5 iterations).
- Macros whose arguments are types or statements (`container_of`, `kzalloc_obj`, `min_t`, `offsetof`, TRACE_EVENT) cascade into syntax errors, so they are pre-seeded. I kept only seeds that appear in the sources or headers (18 seeds were unused and are excluded).
- Cross-check: a regex over the 187 sources for Linux API prefixes (`k*alloc`, `mutex_`, `spin_`, `list_`, `wait_`, `queue_work`, `ktime_`, `atomic_`, `dev_`, `i2c_`, `pci_`, ...) finds the same functions and nothing else (memset, kfree, kzalloc_obj, memcpy, le16_to_cpu, ARRAY_SIZE, udelay, memcmp, msleep, div_u64, min, container_of, swap, kref_*, fsleep, kvfree, drm_dsc_*, ...).

Empty-stub headers included (24): `linux/{vmalloc,types,slab,mm,kgdb,i2c,delay,compiler_attributes,string,kref}.h`, `asm/byteorder.h`, `drm/{drm_print,drm_device,drm_connector}.h` (all 187 files); `linux/{tracepoint,stdarg,hdmi}.h`, `trace/define_trace.h`, `drm/drm_{plane,framebuffer,fourcc,encoder,crtc,atomic}.h` (4 files or fewer, via `dc_trace.h`).

| Class | Count | Items | Needs |
|---|---:|---|---|
| Types: scalar typedefs | 18 | u8 u16 u32 u64, uint8..64_t, int8..64_t, uintptr_t, size_t, ssize_t, bool, va_list, `__be16` | typedefs (b) |
| Types: structs | 8 | `kref` (b); 7 unused by DC code, present only because vendored `drm_dp_helper.h` embeds them: `mutex i2c_adapter work_struct delayed_work` (empty structs), fwd decls `edid seq_file drm_printer` | (a) |
| Constants | 10 | true false NULL GFP_KERNEL UINT_MAX LONG_MAX EPROTO TASK_UNINTERRUPTIBLE HDMI_INFOFRAME_TYPE_AVI HDMI_AVI_INFOFRAME_SIZE | (b) |
| **(a) trivial / no-op** | 26 | DRM_ERROR DRM_DEBUG_KMS DRM_DEBUG_DRIVER drm_dbg drm_dbg_kms drm_dbg_dp drm_err drm_warn pr_debug WARN_ON WARN_ON_ONCE; `trace_amdgpu_dm_dc_clocks_state`, `trace_amdgpu_dm_dce_clocks_state`, `trace_amdgpu_dm_dc_pipe_state`, `trace_dcn_optc_lock_unlock_state`; TRACE_EVENT DECLARE_EVENT_CLASS DEFINE_EVENT; `__counted_by __printf __maybe_unused __packed noinline noinline_for_stack EXPORT_SYMBOL adev_to_drm` | macros to dprintf or nothing |
| **(b) simple wrappers** | 52 | kzalloc kcalloc kmalloc_obj kzalloc_obj(s) kvzalloc_obj kvmalloc_obj kfree kvfree krealloc_array kmemdup; memset memcpy memcmp memmove strncmp vsnprintf; udelay msleep fsleep usleep_range; ktime_get_raw_ns; le16/32_to_cpu cpu_to_le16/32 le16_add_cpu; div_u64 div64_u64 div64_s64 div_u64_rem div64_u64_rem; ARRAY_SIZE min max min_t swap BIT ilog2 container_of offsetof BUILD_BUG_ON static_assert READ_ONCE fallthrough va_start/arg/end str_yes_no; kref_init/get/put | one-liners over Haiku `malloc/free/memset/spin/snooze/atomic_add` |
| kconfig | 3 | IS_ENABLED IS_BUILTIN IS_MODULE | defined to 0 |
| **(c) real work, in DC proper** | **0** | | |
| (c) outside the 187 files, at link | 8 | FPU: `dc_fpu_begin/end`, `dc_is_fp_enabled`, `dc_assert_fp_enabled` (4, DM side, section 5); `drm_dsc_compute_rc_parameters`, `drm_dsc_pps_payload_pack` (2, vendorable MIT); `amdgpu_atom_execute_table`, `amdgpu_atom_parse_cmd_header` (2, MIT `atom.c` or stub) | |

**Not needed by DC proper (V: absent from the link and the grep):** workqueues, delayed work, completion/wait queues, idr/xarray, spinlock/mutex, PCI, firmware, i2c adapters, `drm_dp_*` helper functions, kthread, atomics, per-cpu, `preempt_*`, `kernel_fpu_*`. In Linux these appear only on the DM side (`mutex_lock`, `reinit_completion`, `wait_for_completion_timeout`, `this_cpu_*`, `kernel_fpu_*`, `preempt_*`, `list_*`, `time_after`, `drm_dp_mst_*`, `drm_edid_*`, `i2c_transfer`, `amdgpu_bo_*`, `acpi_*`; token scan, I).

**The 44 DM-callback symbols (V, link output) and effort to implement:**

| Group | n | Effort |
|---|---:|---|
| MST (`dm_helpers_dp_mst_*`, `mst_enable_stream_features`) | 10 | stub, return false (I) |
| FPU (`dc_fpu_begin/end`, `dc_is_fp_enabled`, `dc_assert_fp_enabled`) | 4 | section 5 |
| reg access (`dm_read_reg_func`, `dm_write_reg_func`) | 2 | MMIO plus optional trace |
| DMUB (`dm_execute_dmub_cmd(_list)`, `dm_helper_dmub_aux_transfer_sync`, `dm_helpers_dmub_set_config_sync`) | 4 | P1b mailbox exists |
| GPU memory (`dm_helpers_allocate/free_gpu_mem`) | 2 | carve-out allocator exists (P1b) |
| DPCD, I2C, EDID (`dp_read_dpcd`, `dp_write_dpcd`, `submit_i2c`, `submit_i2c_over_aux`, `read_local_edid`, `parse_edid_caps`, `is_dp_sink_present`, `read_mccs_caps`, `dp_update_branch_info`) | 9 | real work; build on DC's own `dce_aux` / `dce_i2c_hw` (I) |
| panel, DSC, test pattern (`init/override_panel_settings`, `write_dsc_enable`, `write_hblank_reduction`, `handle_test_pattern_request`) | 4 | mostly no-op or small |
| timeouts, perf trace, dtn log (3), acpi interlock, elapsed time | 9 | trivial |

DC proper's only other OS-side need is the `dc_create()` input (`dc_init_data`: asic id, VBIOS image, register accessors). That is dm-lite glue, not a symbol.

## 3. Shim size (question 3)

Calibration (V, whole-file line counts in the other trees):

| Needed | FreeBSD linuxkpi (`sys/compat/linuxkpi/common`) | OpenBSD (`sys/dev/pci/drm`) |
|---|---|---|
| slab / vmalloc / string | slab.h 318, vmalloc.h 45, string.h 406 | slab.h 57, vmalloc.h 66, string.h 176 |
| delay | delay.h 99 | delay.h 63 |
| kref | kref.h 129 | kref.h 103 (inline, includes atomics) |
| types / math64 / kernel | types.h 98, math64.h 186, kernel.h 401, log2.h 41 | types.h 74, math64.h 88, kernel.h 46, log2.h 28 |
| FPU | `src/linux_fpu.c` 99 + `asm/fpu/api.h` 40 | none |
| drm_print | (drm-kmod) | `drm_print.h` 796 + `drm_print.c` 501 |
| whole compat | 74k lines linuxkpi | 268 headers, 12.8k lines, plus `drm_linux.c` 4.2k (scope doc) |

Both implement whole subsystems. DC needs about 118 names, so the right calibration is the OpenBSD per-header sizes trimmed to the names used.

| Part | Estimate (lines) | Reasoning (I, from V counts) |
|---|---:|---|
| Header-only compile shim (types, consts, 26 trivial, 52 wrappers, kconfig, `amdgpu.h` stub, trace/DRM_* macros) | **400-800** | the OpenBSD headers for the same area sum to ~700 and carry far more than the used names. Essentially 100% can be header-only |
| dm-lite callbacks (44; 10 MST stubs, DPCD/I2C/EDID real) | 1,000-1,800 | Linux `amdgpu_dm_helpers.c` is 1,974 lines, mostly MST/HDCP/KMS glue that is dropped |
| dm-lite glue (`dc_create`, init data, VBIOS, `dc_hardware_init`, stream/plane/state build, seamless boot) | 1,000-1,500 | consistent with the plan's "dm-lite 2k" |
| IRQ (HPD, vblank, DMUB outbox) | 600-1,000 | Linux `amdgpu_dm_irq.c` is 2,647 lines; this is P1e |
| FPU wrapper and stack trampoline | 150-250 | FreeBSD 99 + 40 is the floor |
| **Hand-written total** | **~3.5-6k** | plan: shim 6-10k + dm-lite 2k = 8-12k |
| Vendored, unmodified | ~5k | `drm_dsc_helper.c` 1,566 (MIT); headers `drm_dp.h` 1,903, `drm_dp_helper.h` 1,041, `drm_dsc.h` 602, `amd_asic_type.h` 79; optional `atom.c` 1,739 |
| Patches to DC | 8 sites, +17/-989, 7 stubs ~15 lines | V |

The floor assumes dm-lite callbacks are thin over DC's own helpers. The ceiling adds Haiku-specific EDID/AUX plumbing and IRQ. These ranges do not bound runtime bring-up risk (`dc_hardware_init` on this GOP state), which no static count can.

## 4. drm/* pieces (question 4)

| Piece | Needed by | Lines | SPDX / licence | Verdict |
|---|---|---:|---|---|
| `include/drm/display/drm_dp.h` | DC (DPCD constants via `os_types.h`) | 1,903 | no SPDX; Keith Packard notice ("use, copy, modify, distribute, and sell ... without fee", HPND-sell-variant style) | **vendor**. Permissive but not literal MIT, so the licence gate must allow it |
| `drm_dp_helper.h` | DC (struct/inline defs; embeds `mutex`, `i2c_adapter`, `work_struct`, `delayed_work`) | 1,041 | same notice | **vendor**, or patch the 4 members out |
| `drm_dp_helper.c` | not DC (0 `drm_dp_*` in the 187-file link); only Linux `dm_helpers_*` | 4,917 | same notice | not needed |
| `drm_dp_mst_helper.h`, `drm_dp_mst_topology.c` | DM only | 1,076 / 6,213 | Red Hat permission notice (HPND-like) | not needed (MST stubbed) |
| `drm_dsc.h`, `drm_dsc_helper.h` | DC `dsc/`, `link/` | 602, 36 | SPDX **MIT** | **vendor** |
| `drm_dsc_helper.c` | 2 functions: `drm_dsc_compute_rc_parameters`, `drm_dsc_pps_payload_pack` | 1,566 | SPDX **MIT** | **vendor** (or stub if no DSC) |
| `drm_print.h`, `drm_print.c` | DC logging macros | 799 / 418 | MIT notice | replace with the 26 trivial macros |
| `drm_fixed.h` | DM only (DC has `fixed31_32.h`) | 259 | MIT notice | not needed |
| `drm_edid.h`, `drm_edid.c` | DM only (`parse_edid_caps`: SAD, speaker allocation, monitor name) | 496 / 7,914 | MIT notice | not needed; the accelerant parses EDID anyway |
| `linux/hdmi.h` | 2 constants | 471 | MIT notice | define 2 macros |
| `amdgpu_drm.h` (uapi) | DM only | 1,744 | MIT notice | not needed |
| `drm_device.h`, `drm_connector.h`, `drm_atomic.h`, ... | included only | | | empty stubs |

All sizes V. Licences: of the 187 `.c` files, 159 have the MIT text and 28 an SPDX MIT tag; of 376 headers, 375 are MIT; only `dc/dce/dmub_abm_cacp.[ch]` lacks a grant (V). It is in the closure (called by `dcn31_hwseq.c`, per P1 plan section 5), so stub it or ask for a relicense. `dc_memory_pool.[ch]` is not in the closure (V).

## 5. FPU (question 5)

**DC_FP_START sites in the closure (V):** 19 `dc_fpu_begin` and 19 `dc_fpu_end` tokens in **16 functions across 9 files**.

| File | Functions (sites) |
|---|---|
| `resource/dcn314/dcn314_resource.c` | `dcn314_populate_dml_pipes_from_context`, `dcn314_update_bw_bounding_box`, `dcn314_validate_bandwidth` (3) |
| `resource/dcn31/dcn31_resource.c` | `dcn31_calculate_wm_and_dlg` (1) |
| `resource/dcn30/dcn30_resource.c` | `dcn30_populate_dml_writeback_from_context`, `dcn30_set_mcif_arb_params` (2) |
| `resource/dcn20/dcn20_resource.c` | `dcn20_validate_apply_pipe_split_flags` (1) |
| `core/dc_state.c` | `dc_state_create` (2), `dc_state_create_copy` (2), `dc_state_free` (1): DML2 path, gated by `using_dml2` (I) |
| `core/dc_resource.c`, `core/dc_stream.c` | `dc_update_modified_pix_clock_for_dsc_with_padding`, `dc_create_stream_for_sink` (1 each) |
| `dsc/rc_calc.c` | `calc_rc_params` (1) |
| `hpo/dcn30/dcn30_hpo_frl_stream_encoder.c` | 3 functions, 4 sites: HDMI FRL only |

For a DP/eDP modeset the hot sites are about 10. The plan's "15-25 distinct sites" is confirmed.

**Files that need SSE (V, from Linux `dml/Makefile` `CC_FLAGS_FPU`):** 13 of the 187: `dml/display_mode_lib.c`, `display_mode_vba.c`, `dml1_frl_cap_chk.c`, `calcs/dcn_calcs.c`, `calcs/dcn_calc_math.c`, `dcn20/dcn20_fpu.c`, `dcn30/dcn30_fpu.c`, `dcn30/display_mode_vba_30.c`, `dcn31/dcn31_fpu.c`, `dcn314/dcn314_fpu.c`, `dcn314/display_mode_vba_314.c`, `dcn314/display_rq_dlg_calc_314.c`, `dsc/rc_calc_fpu.c`. A token scan finds `double`/`float` in 11 of them. Linux builds every other DC file without FPU (resource files use the begin/end wrapper instead). Mirror that: compile the other 174 with `-mgeneral-regs-only` (I, not tested on Haiku).

**Stack (V, Haiku box gcc 13.3 x86_64, `-O2 -msse2 -fstack-usage`, 12 DML/FPU files, stub headers):** 247 functions. Largest single frame **1,376 B** (`UseMinimumDCFCLK` in `display_mode_vba_314.c`); 2 frames over 1 KiB, none over 2 KiB. The aarch64 `-O1` pass over all 187 files gives a maximum of 1,472 B. Call-chain depth (`dcn314_validate_bandwidth` -> `dcn30_internal_validate_bw` -> `dml314_*` -> helpers) was not measured. A chain of 3-4 such frames plus Haiku's 2.4 KiB interrupt frame is the plan's concern (I), so the 128 KiB worker stack in the plan still applies. `dcn314_resource.c` could not be built on the box (needs the register headers), so its frame sizes come only from the aarch64 pass.

## 6. Options compared (question 6)

| | **A: run DC (measured shim)** | **B: hand-written native DCN 3.1.4 modeset** | **C: seamless boot only** |
|---|---|---|---|
| What you get | All of DC: modeset, eDP/DP/HDMI, DSC, PSR, multi-head, hotplug, DPMS (MST stubbed at first) | Only what is implemented: single-config modeset | Keep the GOP mode: tear-free flips, HW cursor, blank/unblank, backlight |
| Mode set (needed for P2 `SET_DISPLAY_MODE`) | yes (`dc_commit_streams`) | yes | **no** |
| New hand-written code | **~3.5-6k** (V counts, I sum) | **~7-11k** (I, table below) | ~1-1.5k on top of P1a/P1b (I) |
| Reused code | 187 files / 170k lines MIT, plus a 17-line patch | register headers only | register headers only |
| Largest risks | DML FPU and stack (frames small, chain not measured); dm-lite DPCD/EDID plumbing; first `dc_hardware_init` on this GOP state; whether DMUB runs all needed VBIOS tables so `atom.c` can be stubbed (I) | every sequence, ordering and silicon workaround is rediscovered on hardware; DML replaced by hand-tuned watermarks and DLG values | cannot reach P2 |
| Maintenance | rebase on Linux releases: 8 patch sites, ~7 stubs | all local, no upstream | none |

**Option B, what must be hand-written (I).** Linux lines are from the closure (V). The hand estimate assumes one or two heads, DP/eDP SST, no DSC/MST/audio/HDR, 1:1 scaling, color bypass, fixed clocks.

| Block | Linux lines (closure) | Hand estimate |
|---|---:|---:|
| OTG/OPTC timing, enable, blank | 3,539 | 500-800 |
| HUBP/HUBBUB surface config, request/DLG/watermarks without DML | 4,837 + 3,968 | 1,200-2,000 |
| DPP, MPC, OPP (plane in, blend, out) | 4,718 + 2,732 + 893 | 800-1,200 |
| DIO stream + link encoder (DIG) | 7,501 | 600-900 |
| PHY/transmitter through DMUB VBIOS commands (`DMUB_CMD__VBIOS`), eDP power sequencing | bios 6,432 | 300-600 |
| DCCG DTO, PHY PLL | 1,641 | 300-500 |
| DP AUX, DPCD, link training (8b/10b, eDP) | link protocols ~8k | 1,500-2,500 |
| Clocks: `dcn314_clk_mgr` and SMU mailbox messages | 934 + 398 | 500-800 |
| Init, power gating, EDID/mode list, HPD/IRQ | hwss ~14.7k | 1,200-2,000 |
| **Total** | | **~7-11k** |

Option C is what P1a/P1b already proved plus cursor and backlight. DC's own `seamless_boot_edp_requested` path (`dc.c:191-200, 2326-2348`) is the same idea inside A, so C is the first milestone of A. The box currently drives an external monitor (`SCRATCH5 edp_on=0`, P1b.0), so the eDP seamless path is untested here.

### Recommendation: A, staged through C

1. Measured, not estimated: the Linux contract of DC proper is ~118 trivial names plus 44 callbacks. The plan's 6-10k shim is not needed; a 0.4-0.8k header shim suffices.
2. B needs about twice A's hand-written code, rebuilds DP training, DSC and PSR from scratch, and gives up DML.
3. C cannot set modes, so it cannot satisfy P2. As the first milestone of A it costs nothing extra.

Gates for P1c, in order:
- **G1 (no hardware):** build the 187 files (+17-line patch, 7 stubs) on Haiku against the shim header and link with stub callbacks. Expected undefined list: the 101 symbols measured here.
- **G2:** `dc_create` with the FPU wrapper on the dedicated stack. Run `dcn314_validate_bandwidth` under a 1 kHz timer storm and measure depth.
- **G3:** `dc_hardware_init` with seamless boot, then read-only link detect and EDID.

Fallback if G2 fails: DML in a separate worker (plan 7.5(b)), or Option B restricted to the hot path.

## 7. Caveats and method limits

- The syntax, link and first frame passes ran in WSL (aarch64 gcc 13.3.0, the same version as the box). x86_64 is V only for the 12 DML/FPU frame sizes (box). Type sizes differ, so the link test is a symbol-level check only.
- The closure uses identifier-name matching, so a static or local with a global's name can over-approximate. The link test shows the effect is 1 file (`vector.c`).
- Roots are my dm-lite guess; the full DM root set adds 5 DC files. Anything dm-lite calls beyond that adds files.
- "Dead on 3.1.4" for `use_spl`, `using_dml2` and the v1 parser is from source reading, not run (I).
- Probe stand-ins treat unknown macros as implicit functions; real macro semantics (`min`, `READ_ONCE`, `container_of`) are not exercised (I).
- Box impact: my first copy of the source tree (390 MB) filled the 1 GiB volume to 100%, and the box became unreachable shortly after my 14-parallel `gcc -E` run. I removed my trees; the user later power-cycled it. The x86 frame-size run happened after that boot and completed (12 objects, 247 functions). Left on the box: `~/radeon_dcn/dcmeasure`, 12 MB of scripts and `.su` files; free space about 379 MiB.
- Reproduce: scratchpad `dcmeasure` dir (`closure.py`, `iter.py`, `patchsingle.py`, `roots_lite_nodml2.txt`, `ld3.sh`).

## Appendix A: the 187 files (`.c`, by directory under `display/`)

```
dc: dc_dmub_srv dc_helper
dc/basics: conversion custom_float dc_common fixpt31_32 vector
dc/bios: bios_parser2 bios_parser_common bios_parser_helper bios_parser_interface command_table2 command_table_helper command_table_helper2
dc/bios/dce112: command_table_helper2_dce112
dc/clk_mgr: clk_mgr
dc/clk_mgr/dcn10: dcn10_clk_mgr
dc/clk_mgr/dcn20: dcn20_clk_mgr
dc/clk_mgr/dcn31: dcn31_clk_mgr
dc/clk_mgr/dcn314: dcn314_clk_mgr dcn314_smu
dc/core: dc dc_debug dc_hw_sequencer dc_link_enc_cfg dc_link_exports dc_resource dc_sink dc_state dc_stream dc_surface dc_vm_helper
dc/core2: dc_core2 dc_core2_init
dc/dc_api_dispatch: api_shim
dc/dccg/dcn20: dcn20_dccg
dc/dccg/dcn31: dcn31_dccg
dc/dccg/dcn314: dcn314_dccg
dc/dce: dce_abm dce_audio dce_aux dce_clock_source dce_i2c_hw dce_scl_filters dmub_abm dmub_abm_cacp dmub_abm_lcd dmub_hw_lock_mgr dmub_outbox dmub_psr dmub_replay
dc/dcn10: dcn10_cm_common dcn10_hw_sequencer_debug
dc/dcn20: dcn20_vmid
dc/dcn30: dcn30_afmt dcn30_cm_common dcn30_mmhubbub dcn30_vpg
dc/dcn31: dcn31_afmt dcn31_apg dcn31_panel_cntl dcn31_vpg
dc/dio/dcn10: dcn10_dio dcn10_link_encoder dcn10_stream_encoder
dc/dio/dcn20: dcn20_link_encoder dcn20_stream_encoder
dc/dio/dcn30: dcn30_dio_link_encoder dcn30_dio_stream_encoder
dc/dio/dcn31: dcn31_dio_link_encoder
dc/dio/dcn314: dcn314_dio_stream_encoder
dc/dio/virtual: virtual_link_encoder virtual_stream_encoder
dc/dml: display_mode_lib display_mode_vba display_rq_dlg_helpers dml1_frl_cap_chk
dc/dml/calcs: dcn_calc_math dcn_calcs
dc/dml/dcn20: dcn20_fpu
dc/dml/dcn30: dcn30_fpu display_mode_vba_30
dc/dml/dcn31: dcn31_fpu
dc/dml/dcn314: dcn314_fpu display_mode_vba_314 display_rq_dlg_calc_314
dc/dml/dsc: rc_calc_fpu
dc/dpp/dcn10: dcn10_dpp dcn10_dpp_cm dcn10_dpp_dscl
dc/dpp/dcn20: dcn20_dpp
dc/dpp/dcn30: dcn30_dpp dcn30_dpp_cm
dc/dsc: dc_dsc rc_calc rc_calc_dpi
dc/dsc/dcn20: dcn20_dsc
dc/dwb/dcn30: dcn30_dwb dcn30_dwb_cm
dc/gpio: gpio_base gpio_service hw_ddc hw_factory hw_generic hw_gpio hw_hpd hw_translate
dc/gpio/dcn30: hw_factory_dcn30 hw_translate_dcn30
dc/hdcp: hdcp_msg
dc/hpo/dcn30: dcn30_hpo_frl_link_encoder dcn30_hpo_frl_stream_encoder
dc/hpo/dcn31: dcn31_hpo_dp_link_encoder dcn31_hpo_dp_stream_encoder
dc/hubbub/dcn10: dcn10_hubbub
dc/hubbub/dcn20: dcn20_hubbub
dc/hubbub/dcn21: dcn21_hubbub
dc/hubbub/dcn30: dcn30_hubbub
dc/hubbub/dcn31: dcn31_hubbub
dc/hubp/dcn10: dcn10_hubp
dc/hubp/dcn20: dcn20_hubp
dc/hubp/dcn21: dcn21_hubp
dc/hubp/dcn30: dcn30_hubp
dc/hubp/dcn31: dcn31_hubp
dc/hwss/dce: dce_hwseq
dc/hwss/dce110: dce110_hwseq
dc/hwss/dcn10: dcn10_hwseq
dc/hwss/dcn20: dcn20_hwseq
dc/hwss/dcn21: dcn21_hwseq
dc/hwss/dcn30: dcn30_hwseq
dc/hwss/dcn31: dcn31_hwseq
dc/hwss/dcn314: dcn314_hwseq dcn314_init
dc/irq: irq_service
dc/irq/dcn314: irq_service_dcn314
dc/link: link_detection link_dpms link_factory link_resource link_validation
dc/link/accessories: link_dp_cts link_dp_trace
dc/link/hwss: link_hwss_dio link_hwss_dio_fixed_vs_pe_retimer link_hwss_dpia link_hwss_hpo_dp link_hwss_hpo_fixed_vs_pe_retimer_dp link_hwss_hpo_frl link_hwss_virtual
dc/link/protocols: link_ddc link_dp_capability link_dp_dpia link_dp_dpia_bw link_dp_irq_handler link_dp_panel_replay link_dp_phy link_dp_training link_dp_training_128b_132b link_dp_training_8b_10b link_dp_training_auxless link_dp_training_dpia link_dp_training_fixed_vs_pe_retimer link_dpcd link_edp_panel_control link_hdmi_frl link_hpd
dc/mmhubbub/dcn20: dcn20_mmhubbub
dc/mpc/dcn10: dcn10_mpc
dc/mpc/dcn20: dcn20_mpc
dc/mpc/dcn30: dcn30_mpc
dc/opp/dcn10: dcn10_opp
dc/opp/dcn20: dcn20_opp
dc/optc/dcn10: dcn10_optc
dc/optc/dcn20: dcn20_optc
dc/optc/dcn30: dcn30_optc
dc/optc/dcn31: dcn31_optc
dc/optc/dcn314: dcn314_optc
dc/resource/dcn10: dcn10_resource
dc/resource/dcn20: dcn20_resource
dc/resource/dcn30: dcn30_resource
dc/resource/dcn31: dcn31_resource
dc/resource/dcn314: dcn314_resource
dc/soc_and_ip_translator: soc_and_ip_translator
dmub/src: dmub_dcn31 dmub_dcn314 dmub_reg dmub_srv
```
