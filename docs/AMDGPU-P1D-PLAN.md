# AMDGPU P1d plan: first modeset through Linux DC on the Radeon 780M (DCN 3.1.4)

Marks: **V** = verified (source line, command output, or hardware result). **I** = inference.
Paths: `amd/` = `upstream/linux/drivers/gpu/drm/amd/` (Linux 7.4-rc3, 65e4fd94). `dc/` = `amd/display/dc/`. `box` = `ssh haiku780` (read-only for planning). Register byte offsets are BAR5 offsets, `(segment base + dword) * 4` (seg1 0xc0, seg2 0x34c0, `dcn_3_1_4_offset.h`).
Inputs: `AMDGPU-P1-PLAN.md` (P1d/P1e rows, 6.2-6.4, 9), `AMDGPU-P1C-PLAN.md` (whole, 8.2, 8.2a, 8.2b), `include/dcn_backend.h`, `backend/dc/dc_backend.c`, `src/kernel/{host,trace}.c`.
Start state: `p1c-dc` @ 06f583c. P1a (HUBP0 flip), P1b (DMUB via PSP), P1c (`dc_create`, `dc_hardware_init`, detect, EDID) done on hardware. P1d exit (from the P1 plan): **test image stable 10 min; flips tear-free.**
**Status (2026-11-21): P1d DONE (exit met; V `haiku780`, `p1c-dc`; 8a-8e). P1d.5 @ 260eaf8: 600 s soak, 598 s sampler PASS, static CRC constant for 540 s, 3556 flips with 0 timeouts and underflow 0, revert and post-revert PASS; user saw a steady picture and a smooth bar without tearing (U). The run's verdict line says FAIL only on 1 "unchanged" CRC after a 2-frame flip, a check artifact (8e; fix in progress). Open items: end of 8e.**

## 0. Summary and recommendations

| Question | Recommendation | Section |
|---|---|---|
| Blank or not | **Adopt the running pipe; no blink predicted.** DC's own seamless check refuses (eDP-only, and a preferred-engine test that fails for link 1); the backend instead sets `stream->apply_seamless_boot_optimization` itself after a timing check against the live OTG0. A visible blank is unavoidable only for (a) HDMI signalling, (b) any mode other than the GOP's, (c) adoption failing and the full path running | 2 |
| Signalling | Drive the sink as **DVI-mode TMDS** (what the GOP does: DIG1 BE mode DVI, V) by leaving `edid_hdmi` false in dm-lite, so DC's own "HDMI-DVI dongle" rule picks `SIGNAL_TYPE_DVI_SINGLE_LINK`. No infoframes, no audio; 142.38 MHz < 165 MHz | 3 |
| Golden init | Keep `bios_golden_init` **skipped** through the seamless path; test it only inside the optional full-modeset stage | 4 |
| Plane | two 8 MiB ARGB8888 linear buffers at VRAM 32 MiB and 40 MiB, CPU-filled through BAR0; plane added by a second, full `dc_update_planes_and_stream`; flips with `flip_immediate = false` | 5 |
| Polled completion | `dc_plane_get_status().is_flip_pending` (FLIP_PENDING or EARLIEST_INUSE != requested) and `dc_stream_get_vblank_counter` (OTG0 frame counter); machine proof of "tear-free" = OTG CRC set equals {crcA, crcB} | 5.3 |
| Safety | deny list becomes a hard-deny set plus a plan-then-apply budget; dry run first; dead-man revert timer; sampler; reboot | 6 |
| Boundary | 19 ops unchanged; 6 stubs get bodies; surface memory is host-owned; no accelerant in P1d | 7 |
| Plan | P1d.0 .. P1d.5 (+ optional .6), about 1.2-1.5k new lines | 8 |

## 1. Facts at the start (V, box log 2026-11-20)

| Item | Value |
|---|---|
| Lit path | HUBP0 -> OTG0 -> DIG1 (FE1, BE1, mode **DVI**, `BE 0x10020200`, `FE 0x01000000` source OTG 0) -> UNIPHY B -> HDMI link 1, HPD1 sense 1; HUBP1-3 blank, power domains on |
| OTG0 | `OTG_CONTROL 0x00010301`, frame counter +60/s, timing 1920x1080, total 2100x1130, 142.38 MHz |
| Surface | ARGB8888 (format 8), linear (`tiling 0x80`), pitch 1920 px, 0x7e9000 B, MC `0x80_00000000` = VRAM offset 0, VMID 0, `FLIP_CONTROL 0x04100000`; BAR0 `0x7c00000000` size 256 MiB is Haiku's frame buffer (alias of VRAM 0) |
| ACC_MODE | not set (`BIOS_SCRATCH_6`), so `is_accelerated_mode()` is false (8.2a) |
| Link 1 | HDMI-A enum 4, `link_enc_hw_inst` 1, ddc 1, hpd irq 2; sink `Kiwi-1920A`, `edid_hdmi` 1, scdc 0; preferred DTD 1920x1080 142380 kHz, htotal 2100, vtotal 1130 |
| DC | `dce_version` DCN_VERSION_3_14, 4 pipes, 6 stream enc, `max_planes` 4, `max_cursor` 256, `zstate_support` 1, `ips_support` 0, `smu_present` 1; `dc_hardware_init` 80 ms with `bios_golden_init` skipped |
| VRAM map | 4 GiB; GOP surface [0, 7.9 MiB); our carve-out [64 MiB, 68 MiB) (DC slice 2 MiB, PSP buffers); TMR [128, 192 MiB) (V: PSP loaded DMUB at TMR `0x80_08d10000`, TMR size 0x4000000); DMUB windows at the top (`0xffe00000`+) |

**Free for P1d (I from the map):** VRAM [8 MiB, 64 MiB). P1a already used offset 32 MiB (V, `P1A_BUF_OFFSET`).

## 2. GOP to DC takeover on an HDMI link (the central question)

### 2.1 What DC checks, and why it says no (V)

| Step | Source | Result for link 1 |
|---|---|---|
| `dc_commit_streams` -> `dc_validate_with_context` -> `mark_seamless_boot_stream` | `dc/core/dc.c:2543-2639`; `dc/core/dc_resource.c:4222-4238, 4352` (also `:4770` in the validate path) | returns at once if the stream already has the flag (`:4229`); else needs `allow_seamless_boot_optimization` (we set it, `dc_backend.c:170`), **not** `is_accelerated_mode` (true here) and `dc_validate_boot_timing` |
| `dc_validate_boot_timing` | `dc/core/dc.c:1874-2011` | fails twice: (1) `sink_signal != SIGNAL_TYPE_EDP` (`:1886-1889`); (2) `tg_inst != link->link_enc->preferred_engine` (`:1938`): OTG0 is 0, `preferred_engine` is the transmitter's DIG (UNIPHY_B = `ENGINE_ID_DIGB` = 1, `dc/dio/dcn31/dcn31_dio_link_encoder.c:452-455`; I that link 1 is UNIPHY_B: enc hw inst 1, PHY B in the probe). Even a patched eDP test would fail on (2). The timing comparison itself (`:1949-2011`, via `optc1_get_hw_timing`, `dc/optc/dcn10/dcn10_optc.c:1306`) is fine |
| Pipe/encoder lookup | `acquire_resource_from_hw_enabled_state`, `dc/core/dc_resource.c:4111-4200` | pure register reads (`is_dig_enabled`, `get_dig_frontend` = DIGB from BE mask 0x02, `stream_enc[1]->dig_source_otg` = 0, `read_mpcc_state`); signal-type independent. On failure it clears the flag and the normal path runs (`:4359-4361`), so a wrong guess degrades to the full path, it does not corrupt |
| Stream encoder pick | `dcn10_find_first_free_match_stream_enc_for_link`, `dc/resource/dcn10/dcn10_resource.c:1265-1302` | picks the encoder whose id equals `preferred_engine` = DIGB = the live FE1 (V consistent with the probe) |

### 2.2 What the flag does downstream (V; all independent of eDP)

| Place | Effect with the flag set |
|---|---|
| `dc_commit_state_no_check`, `dc/core/dc.c:2323-2325` | `!is_accelerated_mode` -> `disable_vbios_mode_if_required` (eDP-only body, `:1526-1580`: no-op for us) then `enable_accelerated_mode` |
| `dce110_enable_accelerated_mode`, `dc/hwss/dce110/dce110_hwseq.c:2061-2187` | `init_pipes`; then the **power-down block (`power_down_all_hw_blocks`: encoders off, OTGs disabled, clock sources off, `disable_vga_and_power_gate_all_controllers`) is skipped when any stream is seamless** (`:2140-2158`); ends with `bios_set_scratch_acc_mode_change(1)` (`:2187`, writes `BIOS_SCRATCH_6`) |
| `dcn10_init_pipes`, `dc/hwss/dcn10/dcn10_hwseq.c:1626-1760` | seamless pipe skipped for blank, DET reset, MPC reset (`:1649, 1673, 1689`); `tg_init`, `hubp->power_gated = true` (SW flag) (`:1706-1718`); only pipes 1-3 are reset |
| `dc_commit_state_no_check`, `dc/core/dc.c:2348` | `prepare_bandwidth` skipped (clocks and watermarks stay at the init values) until the first plane update (`update_seamless_boot_flags`, `:3716-3735`, called at `:3957`; the flag clears there and `optimized_required` is set; `dc_post_update_surfaces_to_stream`, `:2746`, then runs `optimize_bandwidth`) |
| `dce110_apply_single_controller_ctx_to_hw`, `dce110_hwseq.c:1698-1830` | `enable_stream_timing` (pixel clock via DMUB `SET_PIXEL_CLOCK`, OTG `program_timing`, `enable_crtc`; `dc/hwss/dcn20/dcn20_hwseq.c:841-976`) **skipped** (`dce110_hwseq.c:1775`). Still run: audio (none, 3), `opp_program_fmt`, `dig_connect_to_otg` (`:1798`), `setup_vupdate_interrupt`, DRR/static-screen OTG writes, `set_dpms_on` |
| `link_set_dpms_on`, `dc/link/link_dpms.c:2520-2611, 2799-2840` | `pre_enable_link` runs `link_enc->setup`, `set_out_mux`, `setup_stream_attribute`, VPG power-on, infoframes, then **returns `DC_DPMS_SKIPPED_HANDSHAKE` (`:2598-2611`), which ends `link_set_dpms_on` (`:2823-2824`): no `enable_link` (no TMDS transmitter control, no PHY), no `enable_stream`/unblank** |
| `dce110_apply_ctx_to_hw`, `dce110_hwseq.c:2736-2737` | `dcn314_resync_fifo_dccg_dio` -> `dccg314_trigger_dio_fifo_resync` (`dc/dccg/dcn314/dcn314_dccg.c:49-57`) re-writes `DENTIST_DISPCLK_CNTL.WDIVIDER := RDIVIDER` (byte 0x00490, seg1 0xc0 + 0x64): a **trigger write on the live clock path** (I: may disturb the DIO FIFO for a frame). P1d.1 (8a) showed it is **not** value-identical: the live register reads WDIVIDER 0 while RDIVIDER is 0x3d, so the write is 0x00193d00 -> 0x00193d3d |

### 2.3 The sequence the backend runs

1. `dc_create_stream_for_sink(link->local_sink)`; fill `timing` from the EDID DTD (section 5.1); `stream->signal` is DVI (section 3).
2. Our own check: `tg->funcs->get_hw_timing(tg0)` equals the stream timing field for field (the same comparison as `dc.c:1949-2011`); DIG1 enabled; HUBP0 address inside our known surfaces. On mismatch: stop, do not commit.
3. Set `stream->apply_seamless_boot_optimization = true` (public field; no source edit; `mark_seamless_boot_stream` honours it at `dc_resource.c:4229`).
4. `dc_commit_streams` with the stream and no planes (a brand-new stream has no status, so `set` has zero planes, `dc.c:2543-2570`). For the pipe this is "unchanged, unused" in `dcn20_detect_pipe_changes` (`dc/hwss/dcn20/dcn20_hwseq.c:1557-1558`), so HUBP0/MPC/DPP are not touched yet.
5. `dc_update_planes_and_stream` with the plane (full update: rem/add planes, DML validate, `commit_planes_for_stream`, `dc.c:3860-3935`): HUBP0 is programmed with our surface at VUPDATE under the OTG lock; `dcn20_update_mpcc` reuses the live MPCC (seeded from `read_mpcc_state`). The first picture change happens here.
6. `dc_post_update_surfaces_to_stream` (as amdgpu_dm does after each commit): `optimize_bandwidth`, SMU clock messages.

### 2.4 Verdict on the blank

- **Predicted (I from V source): no blank, no blink.** The pixel clock PLL, OTG timing, DIG1/TMDS enable and PHY are not written; the sink sees an unbroken signal whose contents switch buffer at a vupdate.
- **Not provable from source** (so P1d.1 measures them and P1d.2/3 watch them): the `DENTIST_DISPCLK_CNTL` resync; the SMU dispclk/dppclk/dcfclk changes at step 6; first HUBP0 enable programming (`hubp3_init` writes `HUBPREQ_DEBUG` bit 26 and clears `HUBP_TTU_DISABLE`, `dc/hubp/dcn30/dcn30_hubp.c:619-631`); OPP formatter and clamping values that differ from what the GOP programmed (colour range or dither change, not a blank).
- **If adoption fails** (flag cleared, `dc_resource.c:4359-4361`): `power_down_encoders` (`dce110_hwseq.c:1850`) disables DIG1 and the PHY, `power_down_controllers` (`:1879`) disables OTG0, then `enable_stream_timing` and `enable_link` (DMUB `SET_PIXEL_CLOCK`, DIG1 transmitter control, `dc/bios/command_table2.c:254-318, 840-842`) relight it: a full blank of at least the sink's re-lock time (unmeasured; I: 0.5-3 s). It also runs VBIOS command tables inside the DMCUB on the PHY, which no run has exercised. That path is stage P1d.6, not the default.
- Plain statement: **a visible blank is unavoidable for any timing other than 1920x1080 2100x1130 142.38 MHz, and for a switch to HDMI mode; it is avoidable for the native DVI-mode takeover.**

## 3. DVI mode versus HDMI mode (V/I)

- GOP leaves DIG1 BE in **DVI** mode (`0x10020200`, mode field 2, V probe log). Treating the sink as HDMI makes DC rewrite `DIG_BE_CNTL` to HDMI mode (`link_enc->setup`, `link_dpms.c:2564`) and send AVI/other infoframes (`dcn31_update_info_frame`): an in-stream change from a DVI-style stream to one with data islands and guard bands. Whether this sink re-syncs (blink) is unknown (I).
- DC picks DVI itself: `detect_link_and_local_sink`, `dc/link/link_detection.c:1446-1449`: `sink_signal == HDMI && !edid_caps.edid_hdmi -> SIGNAL_TYPE_DVI_SINGLE_LINK`; the same path any HDMI-to-DVI dongle takes. `edid_hdmi` comes from our `dm_helpers_parse_edid_caps` (`backend/dc/dm_lite.c:280-296`). Change: a dm-lite policy flag `hdmi_mode` (default off in P1d) that suppresses `edid_hdmi`. P1d needs this at detect, so it takes effect on the next boot's run; no DC patch.
- Costs: no HDMI audio, no infoframes (AVI, VIC), RGB 8 bpc only, 165 MHz limit. All irrelevant to P1d; HDMI mode becomes a deliberate, watched step in P1d.6 or P2.

## 4. `bios_golden_init` (V/I)

- **What it is (V):** `dcn10_bios_golden_init`, `dc/hwss/dcn10/dcn10_hwseq.c:1132-1170`: VBIOS `ENABLE_DISP_POWER_GATING` through DMUB (`dc/bios/command_table2.c:832-881`): `ASIC_PIPE_INIT` for D0, then `ASIC_PIPE_DISABLE` for every pipe (P1c.2a: 5 commands). It runs from `dcn31_init_hw` only when `!is_accelerated_mode` (`dc/hwss/dcn31/dcn31_hwseq.c:126-130`). Its semantics live in DMCUB firmware, not in the source (`ATOM_INIT`/`ATOM_DISABLE`/`ATOM_ENABLE` = 7/0/1, `amd/include/atomfirmware.h:121-123`).
- **Only caller on this ASIC (V):** `.enable_display_power_gating = dcn10_dummy_display_power_gating` (`dc/hwss/dcn314/dcn314_init.c:132`), so `dce110_apply_ctx_to_hw`'s `enable_display_power_gating` calls (`dce110_hwseq.c:2694`) are no-ops. Pipe power gating on DCN 3.1.4 is DC-side register work (`DOMAINn_PG_CONFIG`, `dcn31_hubp_pg_control`/dpp; P1c.2b saw 8 PG writes), so a modeset does not need the VBIOS call to un-gate a pipe (I).
- **Why it stays skipped:** `ASIC_PIPE_DISABLE` for pipe 0 targets the live pipe. Linux runs it on a GOP boot too (ACC_MODE 0, same code), so it presumably spares an active pipe, but that is unproven for this DIG/HUBP0 and cannot be told from source. 2b ran without it, no register moved, the pipe kept scanning.
- **What could be missing (I):** `ASIC_PIPE_INIT` may set DCN global state a first full bring-up needs; evidence against: DC never re-issues it, and nothing in the seamless path (pipe stays up, DC un-gates pipes through registers) depends on it. **Decision rule:** seamless stages P1d.1-.5 run without it; if the optional full modeset (P1d.6) fails to light, rerun that stage once with golden init enabled (a separate boot, the full path is already blank), and record the result either way.
- `disable_vga` ran in 2b (6 writes, no value changed, V) and stays.

## 5. Plane, surface, flips, polling

### 5.1 Stream timing from the mode

`dc_crtc_timing` (`dc/dc_hw_types.h:950`): `h_addressable` = hdisplay 1920, `h_total` 2100, `h_front_porch` = hsync_start - hdisplay, `h_sync_width` = hsync_end - hsync_start, vertical likewise (v_total 1130); `pix_clk_100hz` = clock_khz x 10 = 1423800; `display_color_depth = COLOR_DEPTH_888`, `pixel_encoding = PIXEL_ENCODING_RGB`, `flags.HSYNC/VSYNC_POSITIVE_POLARITY` from the DTD, `vic = hdmi_vic = 0`; stream `src = dst = {0,0,1920,1080}`, `output_color_space = COLOR_SPACE_SRGB`, `dpms_off = false`, **no `audio_info`** (audio is acquired only when `audio_info.mode_count != 0`, `dc_resource.c:4452`). Cursor: never call `dc_stream_set_cursor_attributes` (cursor stays off; P1d.1 shows whether DC writes cursor registers; `CURSOR0_0_CURSOR_CONTROL` is byte 0x0ece0, outside the old deny list, so the sampler reads it).

### 5.2 Buffers and `dc_plane_state` (V fields, I values)

- **Memory:** two buffers, 8 MiB each (1920 x 4 x 1080 = 8,294,400 B < 8,388,608), at VRAM 32 MiB and 40 MiB (MC `fb_mc_base + off`, `fb_mc_base` = 0x80_00000000). CPU access through BAR0 (256 MiB, V) mapped 64 MiB (P1a mapped uncached; P1d should add write-combining, P1 plan 6.3, and fill with `sfence`). The existing 4 MiB carve-out mapping is **too small** for a surface (8.3 MB) and is DC's slice, so surfaces are a separate host region. The host validates every surface against [8 MiB, 64 MiB) minus nothing else before handing it to the backend (single owner of VRAM policy).
- **Fields** (`dc/dc.h:1693`, `dc_hw_types.h:69, 142, 286, 403`): `address.type = PLN_ADDR_TYPE_GRAPHICS`, `address.grph.addr.quad_part = MC`; `format = SURFACE_PIXEL_FORMAT_GRPH_ARGB8888` (use XRGB if `per_pixel_alpha` is wanted off: `per_pixel_alpha = false`, `visible = true`); `plane_size.surface_pitch = 1920` (pixels; `linear_pitch_alignment` 64, `dc.c:1599-1615`, 1920 = 30 x 64), `surface_size = {0,0,1920,1080}`; `src_rect = dst_rect = clip_rect = {0,0,1920,1080}`; `tiling_info` zeroed = `DC_SW_LINEAR` (`hubp2_program_tiling` writes `info->gfx9.swizzle`, `dc/hubp/dcn20/dcn20_hubp.c:323`; set `gfxversion = DcGfxVersion9`); `dcc.enable = false`; `rotation = ROTATION_ANGLE_0`; `color_space = COLOR_SPACE_SRGB`; `flip_immediate = false`; `layer_index = 0`. Allocate with `dc_create_plane_state`.
- **Transition GOP -> our surface** is the full update of step 2.3.5. To keep it invisible, buffer A is first filled with a **copy of the live GOP surface** plus a marker, so the only visible change is the marker (P1a did the same).

### 5.3 Flips and completion by polling (V)

- **Flip:** `dc_update_planes_and_stream` with `surface_update.flip_addr` (`dc_hw_types.h:286`), no stream update: classified fast (`commit_planes_for_stream_fast`, `dc.c:4729-4846`): `hwss_build_fast_sequence` brackets the update with the OTG pipe lock (`hwss_add_optc_pipe_control_lock`, `dc/core/dc_hw_sequencer.c:1269`, i.e. **every flip writes `OTG0_OTG_MASTER_UPDATE_LOCK` 0x14128 and GLOBAL_CONTROL**) and calls `dcn20_update_plane_addr` -> `hubp3_program_surface_flip_and_addr` (address HIGH then LOW, P1 plan 6.2; P1d.1 parity-checks the writes against P1a's).
- **Tear-free by construction (I):** with `flip_immediate = false` the address latches at VUPDATE; a frame never mixes buffers.
- **Completion:** `dc_plane_get_status(plane, {.bits.address = 1})` (`dc/core/dc_surface.c:111-165`) -> `dcn10_update_pending_status` (`dcn10_hwseq.c:3691-3727`) -> `hubp2_is_flip_pending` (`dcn20_hubp.c:930-955`): pending if `FLIP_CONTROL.SURFACE_FLIP_PENDING` (bit 8) or `EARLIEST_INUSE != request_address`. `flip_status` returns `is_flip_pending` and `status.current_address` as a VRAM offset. The first flip after the plane enable must be a vsync flip (an immediate flip on a just-enabled pipe is unsupported on DCN, `dcn20_post_unlock_program_front_end`, `dcn20_hwseq.c:2316-2330`). Poll every 500 us, timeout 100 ms (3 frames; P1a latency expectation < 20 ms). `hubp->power_gated` makes the check return false (`:936`), so P1d.3 asserts it is cleared after the plane enable.
- **Vblank:** `get_vblank` = `dc_stream_get_vblank_counter` (`dc/core/dc_stream.c:844`) = OTG0 `OTG_STATUS_FRAME_COUNT` (0x14030), plus `now_ns` for the timestamp. Pacing of the 60 Hz loop: poll the counter, submit a flip right after each edge.
- **Machine proof of "tear-free" and "stable":** `dc_stream_configure_crc` / `dc_stream_get_crc` (`dc/dc_stream.h:584-598`; `.configure_crc = optc1_configure_crc`, `dc/optc/dcn314/dcn314_optc.c:234-235`) in continuous mode. Static image: one CRC for 10 minutes. Flip loop A/B: every sampled CRC is crcA or crcB; a third value is a torn or underflowed frame. The R/G/B CRC registers are read non-atomically, so read twice and require equality (I). Also poll `hwseq->funcs.did_underflow_occur` (`dcn10_hwseq.c:861-877`; OTG and HUBP underflow, clears on read) once a second; expected 0.
- **Test content:** static buffers A and B differ by a 32 px vertical bar (A at x0, B at x0 + 16 px); flip A/B each frame so the bar steps 16 px per frame. A tear shows as a split bar. No full-screen strobing.

## 6. Safety: deny list, WAL, sampler, revert

### 6.1 What the deny list becomes (`src/kernel/trace.c`, 13 ranges)

The list asserted "DC never touches the lit path". P1d must let DC write much of it, so it is replaced by three layers, built from the dry run:

| Layer | Content |
|---|---|
| **Hard deny** (all P1d seamless stages; a hit refuses and aborts the stage) | OTG0 timing and enable: 0x13fa8-0x13fbc (H timing, `V_TOTAL`), 0x13fd8-0x13ffc (V blank/sync, triggers, flow), 0x14004 `OTG_CONTROL`, 0x14010 interlace, 0x1403c-0x14040 count, 0x14070 `OTG_MASTER_EN`; DCCG pixel rate and PHY clocks: 0x00500-0x0050c, 0x0d44c; `DIG1_FORCE_DIG_DISABLE` 0x15a98; `DIO_LINKB_CNTL` 0x14f14; HPD1 0x14f70-0x14f80; UNIPHYB 0x174bc-0x174c0 and `DCIO_UNIPHY1` 0x17b00-0x17be4 |
| **Same-value only** | `OTG0_V_TOTAL_MIN/MAX/MID/CONTROL` 0x13fc0-0x13fcc (DC writes the no-DRR values on every commit, `set_drr_and_clear_adjust_pending`, `dce110_hwseq.c:1783`), `DIG1_DIG_FE_CNTL` 0x1592c, `DIG1_DIG_BE_CNTL`/`BE_EN_CNTL` 0x159c4-0x159c8: a write passes only if `(new ^ old) & mask == 0` (the trace already reads `old` before each write, `trace.c:host_wr32`) |
| **Plan budget** (opened: HUBP0 0x0ea94-0x0eaf0, HUBPREQ0 0x0eb1c-0x0eca0, ODM0 0x13e28-0x13e44, OTG0 `UPDATE_LOCK`/`DOUBLE_BUFFER_CONTROL` 0x14068-0x1406c, vertical interrupts 0x14088-0x1409c, CRC 0x140a0-0x140e8, static screen through spare (`MASTER_UPDATE_LOCK`, vstartup/vupdate/vready, keepout, global control, DRR, request control) 0x14104-0x14184) | a write to a former deny-list register passes only if its offset is in the reviewed dry-run trace (`docs/trace/p1d1-plan.txt`); others are refused, counted, and abort the stage |
| SMU | message allowlist rebuilt from the dry run (expected: 0x04 SetDispclk, 0x06 SetDppclk, 0x07 SetHardMinDcfclk, 0x08 SetMinDeepSleepDcfclk, 0x11 WM table; maybe 0x12, 0x17), parameter range checked. `GATE_OPEN` today has **no** SMU message filter (`trace.c:allowed()`, V); P1d adds one |

OTG0 register names/offsets above are from `dcn_3_1_4_offset.h` (V, computed).

### 6.2 Plan-then-apply (the replacement for "assert nothing happens")

P1d.1 runs the whole commit with **every write dropped** (`GATE_PLAN`: like `GATE_DRY`, all registers closed, DMUB commands blocked, SMU refused) while `host_wr32` records `(seq, who, offset, old, new)`. The report prints, for lit-path ranges: (a) writes whose `new != old` (predicted changes), (b) **same-value writes to trigger-type registers** (`DENTIST_DISPCLK_CNTL` resync, `OTG_MASTER_UPDATE_LOCK`, `DCHUBPREQ FLIP_CONTROL`, `OTG_DOUBLE_BUFFER_CONTROL`): these cannot be judged by value and are listed for human review. Limits (I): with writes dropped DC's REG_WAITs time out (2a: 5.6 s of DMUB timeouts) and read-back-driven branches follow the unchanged hardware, so the plan is a prediction of the register set, not of values after the first divergence.

### 6.3 Revert, WAL, sampler, reboot

- **Dead-man revert:** every commit command takes a duration (10 s, 30 s, 60 s, 600 s as the stages grow). A kernel timer writes HUBP0 `ADDRESS_HIGH` then `ADDRESS` back to the GOP surface (P1a mechanism, no DC call from a timer) and logs it. After a revert the add-on refuses further DC calls until reboot (DC's cached plane state no longer matches the hardware). There is no unload after a commit until P1f (`destroy` would run `dc_destroy` against a live pipe): the module stays loaded; reboot ends the session.
- **WAL:** the existing trace ring (65,536 entries, 1.5 MiB, old and new values) is the write-ahead log; `trace_report` plus `/dev/misc/radeon_dcn_trace` read it back. It is used for diagnosis and the P1d.1/P1d.2 comparison, not for an automatic undo (SMU/DMUB side effects are not undoable).
- **Sampler** (extends `sample_lit_path`, `host.c`): once a second, HUBP0 address and EARLIEST_INUSE in {GOP, A, B}; OTG0 H_TOTAL/V_TOTAL/V_BLANK/OTG_CONTROL equal to the load-time snapshot; frame counter advancing 60 +- 2/s; DIG1 FE/BE equal to snapshot, BE_EN set, HPD1 sense 1; cursor control 0x0ece0 bit 0 clear; underflow flags; CRC membership; SMU mailbox `C2PMSG_91` = OK. Any failure: log, revert, stop.
- **Reboot recovery (V):** ssh does not depend on the GPU; nothing is written to disk; every earlier stage ended with a clean reboot restoring the GOP picture. PMFW state changed by SMU messages (WM table in 2b, clock messages here) is cleared by the reboot. No Mode1/PCI reset. If the screen is wrong and ssh is up: `ssh haiku780 'shutdown -r'`; otherwise the power button.
- **What needs a human (cannot be measured by the add-on):** (1) any blank, flicker, flash or resync at the commit and at the plane switch, and how long; (2) tearing or banding in the bar test; (3) colour/range change at the plane switch (compare black, white and mid-grey boxes in our test image against the desktop); (4) steadiness for the whole soak (watch the first and last minute, glance in between); (5) whether the sink shows its own "no signal" or mode OSD. The user reports these per stage in plain words; the add-on cannot see the HDMI sink.

## 7. Backend boundary and accelerant scope

### 7.1 `dcn_backend_ops` (include/dcn_backend.h): what exists, what P1d fills

| Op | State at 06f583c | P1d |
|---|---|---|
| create, destroy, connector_count, connector_info, detect, read_edid, dump | implemented (`dc_backend.c`) | `create` stage `DCN_CREATE_FULL` (hwinit + detect + keep dc); `dump` adds stream, plane, pipe, seamless flag, last commit report |
| adopt_boot(mode, surface, conn) | B_UNSUPPORTED | read the live OTG0/HUBP0 state through `ops->rd32` (no DC needed, usable at load): mode 1920x1080 (clock from the EDID DTD whose timings equal the OTG values), surface offset 0 pitch 7680 B, conn 1 |
| validate_mode | B_UNSUPPORTED | build the stream, `dc_validate_stream`; with a surface also the DML run `dc_validate_global_state`-style on a copy (no writes) |
| set_mode(conn, mode, surface, flags) | B_UNSUPPORTED | section 2.3 steps 1-5; new flag `DCN_SETMODE_ADOPT` (take over the running pipe; fail with `B_BUSY` if the live timing differs, never fall back silently). Without the flag: full path, P1d.6 only |
| set_surface(crtc, surface, flags) | B_UNSUPPORTED | flip (5.3); `DCN_FLIP_VSYNC` -> `flip_immediate = false`; `DCN_FLIP_IMMEDIATE` -> true; surface validated by the host |
| flip_status | B_UNSUPPORTED | pending + current address as VRAM offset (5.3) |
| get_vblank | B_UNSUPPORTED | `dc_stream_get_vblank_counter` + `now_ns` |
| set_cursor | B_UNSUPPORTED | `on == false` returns B_OK (no-op); `on == true` stays B_UNSUPPORTED (P2) |
| set_dpms, set_backlight, suspend, resume, poll_events | stubs | unchanged (no events before P1e; backlight is eDP/PWM and absent on this HDMI sink) |

No ABI-breaking change: one new flag value. The seamless/full outcome and the reason of any failure go to `dump` and `log`, not into a new out-parameter.

### 7.2 Host additions (`src/kernel/`, outside the backend, as P1c rule 3/4)

`scanout.c` (new, ~300 lines): VRAM surface region [8 MiB, 64 MiB) allocator and validator; BAR0 64 MiB mapping with write combining; test-image generator (GOP copy + marker, bar buffers A/B); CRC/sampler; revert timer. `trace.c`: `GATE_PLAN`, `GATE_COMMIT` (6.1). `host.c`: commands `plan`, `commit <s>`, `plane <s>`, `flips <s>`, `soak <s>`, one per boot like the others. P1d keeps the text-command interface; the ioctl layer is not built yet (`rdcn_control` returns `B_DEV_INVALID_IOCTL`, `host.c`).

### 7.3 Minimal accelerant (not P1d; scope for P2a)

P1d needs **no accelerant**: app_server keeps `framebuffer.accelerant` on the GOP buffer; after the commit our test image replaces it and a revert brings the desktop back. The first accelerant (published as `graphics/radeon_dcn`, replacing the EFI framebuffer driver for this device) needs: `GET_MODE_LIST`/`GET_EDID_INFO`/`PROPOSE`/`GET_DISPLAY_MODE` from `read_edid` (DTDs, CTA VICs; parsed in user space), `SET_DISPLAY_MODE` -> `set_mode` with `DCN_SETMODE_ADOPT` when the requested timing equals the live one (**native mode only, no blink**), else the full path (P1d.6, blank), `GET_FRAME_BUFFER_CONFIG` -> the surface the host allocated (app_server then draws into our buffer, not the GOP one), `SET_DPMS_MODE`, pixel-clock limits and timing constraints, no 2D engine hooks, software cursor. That is gated on P1d exit and on P1d.6 for any other mode. Later: hardware cursor (`set_cursor`), vblank wait via IRQ (P1e), mode lists beyond EDID (P2).

## 8. Stages

**A** = agent (build, offline, read-only load, trace review). **U** = user runs on the box and watches (GPU writes; auto mode blocks agent GPU-writing runs). Every U stage: second terminal on `tail -f /var/log/syslog`, user in front of the monitor, reboot between stages (one command per boot).

| Step | What | Exit criterion | Who | Risk | Rollback | Size |
|---|---|---|---|---|---|---|
| **P1d.0** build and read-only (**DONE**, 8a) | backend ops of 7.1, host `scanout.c`, `GATE_PLAN`/`GATE_COMMIT`, dm-lite `hdmi_mode` policy, `adopt` text in the load report; **P1c.1c items 2-3** (DML under a 1 kHz timer storm, hash equal to the quiet run) run as part of the `plan` stage below | `-Werror` build, `check_build.sh` gates, load report shows `adopt: 1920x1080 142380 kHz, surface offset 0 pitch 7680, conn 1` equal to the EDID DTD and `gate PASS`; no GPU write at load | A | L | none | ~700 |
| **P1d.1** `plan` (dry commit) (**DONE**, 8a) | boot, the `detect` bring-up (dmub, create, 2b hwinit, detect) with `hdmi_mode` off (so the sink is DVI), then stream build, our timing check, seamless flag, `dc_commit_streams`, `dc_update_planes_and_stream`, flip, CRC configure, all under `GATE_PLAN`; second boot: same with the flag **not** set (`plan-full`, tells us the cost of the full path) | `docs/trace/p1d1-plan.txt` committed; review finds **no predicted change** in the hard-deny set for the seamless plan; every lit-path write value-identical or in the expected class (HUBP0, flip, update lock, MPC/DPP/OPP, hubbub, watermarks); trigger-register list reviewed with the user; SMU/DMUB command lists reviewed; stack high water recorded (DML on the 128 KiB stack); DML hash equal under storm; unexpected dm stubs/warnings 0 | U (run), A (review) | L-M (2b's writes only) | reboot | +150 |
| **P1d.2** `commit 30` (**DONE**, 8b) | real `dc_commit_streams` of the seamless stream, **no plane**; `GATE_COMMIT`; sampler; revert timer 30 s (no-op: nothing to revert) | user: **no blink, no flicker, desktop unchanged**; hard-deny hits 0; `OTG0`/`DIG1`/HPD1 snapshot equal (exceptions: DIG1 FE STEREOSYNC_GATE_EN, 8b); same-value writes as predicted (exception: seq 375, 8b); frame counter 60/s; scanout gate PASS; log says "seamless adopted" (flag survived) | U | **M-H** (first DC write sequence on the live pipe; the resync trigger) | reboot | +100 |
| **P1d.3** `plane 30` (**DONE**, 8c) | P1d.2, then plane update to buffer A (GOP copy + marker), `dc_post_update_surfaces_to_stream`, CRC on, sampler, revert timer 30 s | user reports: any blank at the switch (expect none), marker visible, colours/range as desktop; HUBP0 EARLIEST_INUSE == A, `is_flip_pending` false, `hubp->power_gated` false; underflow 0; CRC stable; SMU messages only the allowlist; revert at 30 s restores the desktop | U | **H** (first HUBP0/MPC/DPP/OPP programming, clock change under scan) | revert timer, reboot | +150 |
| **P1d.4** `flips 120` (**DONE**, 8d) | P1d.3, then A/B flip loop at 60 Hz with the bar pattern, polled completion, latency histogram | every sampled CRC in {crcA, crcB}; flip latency <= 2 frames, 0 timeouts; underflow 0; user: no tearing, no flicker, bar steps cleanly | U | M | revert timer 120 s, reboot | +100 |
| **P1d.5** `soak 600` (**DONE**, 8e) | static image 540 s, flip loop last 60 s; sampler every second | **P1d exit:** 10 min, sampler 0 failures, CRC constant (static), CRC in {A,B} (flips), underflow 0, SMU responsive, user: picture steady, flips tear-free | U | M | revert timer 600 s, reboot | +50 |
| **P1d.6** (optional, not in the P1d exit) full modeset | flag not set, `enable_accelerated_mode` + `enable_stream_timing` + `enable_link`; first without, then (second boot) with `bios_golden_init`; the user times the blank | lights up at native mode; blank duration recorded; no PHY or DMUB fault; golden-init verdict (section 4); then HDMI mode once, watched | U | **H** (DMUB VBIOS commands on the PHY, never run; whole link) | reboot (GOP returns at power-on) | +150 |

Dry-run (P1d.1) has its own gate: it may only proceed if `plan` showed the seamless flag survived `acquire_resource_from_hw_enabled_state` (log line) and the timing check passed; otherwise the answer to section 2 changes to "blank is unavoidable" and the user decides before P1d.2. **Gate passed** (8a): flag 1 after `dc_commit_streams`, timing MATCH.

Sizes are lines of new C (I): backend ~450, host ~450 (scanout, sampler, commands), trace ~100, dm-lite ~20, report/tools ~100; total 1.2-1.5k, in line with the P1 plan's 1.5k.

## 8a. Results: P1d.0 and P1d.1 (V, `ssh haiku780`, `p1c-dc` @ b3354ba, 2026-11-20)

Logs (agent scratchpad; the P1d.1 exit-criterion listing is `docs/trace/p1d1-plan.txt`): `p1d_0_load.txt`, `p1d_1_plan_{report,decoded,sequence}.txt`, `p1d_1_full_*`. Both boots: scanout gate PASS before and after, 60 s sampling PASS (frame counter never stalled, HUBP0 address unchanged, OTG0/DIG1 BE/HPD1 unchanged), `rc=0`.

### P1d.0 (read-only load, DONE)

- Load report line: `adopt: 1920x1080 142380 kHz`, htotal 2100 vtotal 1130, hsync 2008-2052 -, vsync 1084-1089 +, surface offset 0x0 pitch 7680, conn 1. It is the boot EDID DTD and equals the sink's preferred DTD (checked again in `plan`: "equal to the load-time adopt: yes"). The load also prints `adopt: surface rejected by the scanout validator` (the GOP surface is outside [8, 64) MiB by design, expected).
- Selftest on the 128 KiB worker stack PASS: high water **9040 B**; scanout surfaces A 0x2000000, B 0x2800000, pitch 7680, range checks PASS. No GPU write at load.
- dm-lite `hdmi_mode` off: "HDMI VSDB present; hdmi_mode off, edid_hdmi cleared"; link 1 signal **DVI** (3).
- P1c.1c items 2-3 ran inside `plan`, as planned: DML hash **0xa6176f76**, identical over 5 quiet runs + 2000 runs under a 1 kHz xmm-clobbering timer on 16 CPUs (3920 ticks in 245 ms), hook readback errors 0, mismatches 0 (same hash in `plan-full`, 3936 ticks). `dc_validate` with plane: dispclk 145454, dppclk 143283, dcfclk 200000 kHz. `dc_hardware_init` 79 ms.

### P1d.1 `plan` (seamless, every write dropped, DONE)

| Item | Result |
|---|---|
| Timing check | live OTG0 (DIG FE 1, preferred_engine 1) 1920x1080 total 2100x1130 fp 88/4 sync 44/5 equals the stream: MATCH |
| Seamless flag | set by the backend; **survives `dc_commit_streams`** (1); cleared at the plane add (0, `optimized_required` 1), as predicted in 2.2 |
| Hooks | `power_down_all_hw_blocks` **skipped**; `enable_stream_timing`, `enable_tmds_link_output`, `enable_stream`, `unblank_stream` **0 calls**; `init_pipes` 1, `resync_fifo_dccg_dio` 1 |
| Writes | **330 dropped writes to 244 registers**; dm stubs hit 0, REG_WAIT timeouts 3 (expected with writes dropped), deny list hits 0 |
| Hard-deny set | 1 would change: `OTG0_OTG_TRIGA_MANUAL_TRIG` (0x13fe8) 0 -> 1, x2: plane add and flip only (`dc.c:5277-5283`, needs `addr_update`; seq 614, 632). 2 same-value: `OTG0_OTG_CONTROL` 0x14004 (0x00010301), `OTG0_OTG_H_TIMING_CNTL` 0x13fb8 (0x00030000) |
| Same-value-only | 1 violation: `DIG1_DIG_FE_CNTL` 0x1592c, x5, 0x01000000 -> 0x01000100 -> 0x01000000 (`STEREOSYNC_GATE_EN` 0 -> 1 -> 0, `enc1_setup_stereo_sync`): ends on the old value, which a pure value check cannot see |
| Trigger registers (5) | `DENTIST_DISPCLK_CNTL` 0x00490 (changes, see 2.2); `OTG0_OTG_DOUBLE_BUFFER_CONTROL` 0x1406c 0 -> 0x02000000; `OTG0_OTG_MASTER_UPDATE_LOCK` 0x14128; `HUBPREQ0_DCSURF_FLIP_CONTROL` 0x0eb6c and `_CONTROL2` 0x0eb70 (same value) |
| FMT0 | `FMT_BIT_DEPTH_CONTROL` 0 -> 0xc900 (spatial dither on), already in the commit (before the DENTIST write); `FMT_CLAMP_CNTL` 0 -> 1 (full range): the OPP formatter would differ from what the GOP left |
| DMUB tried | commit: VBIOS `DIGX_ENCODER_CONTROL` STREAM_SETUP (DIG1, DVI, 4 lanes, 142.38 MHz) and GPINT `IDLE_OPT_NOTIFY_STREAM_MASK` (param 1); plane add: `CLK_MGR` NOTIFY_CLOCKS |
| SMU tried (plane add) | 0x15; 0x12; 0x07 200 MHz; 0x08 11 MHz; 0x04 146 MHz; 0x06 144 MHz (none is on the 2b allowlist; the rebuilt allowlist of 6.1 starts from this list) |
| Times (dry, inflated by DMUB/REG_WAIT timeouts) | commit 551 ms, plane add 819 ms, `set_mode` 1.38 s |
| Limit | `dc_post_update_surfaces_to_stream` returned early (the dropped flip looks pending), so `optimize_bandwidth` and its SMU messages were **not observed**; unknown until P1d.3. `flip_status` pending 1 is expected with dropped writes |
| Observation | `HUBP0_DCHUBP_CNTL` reads 0x000e1000 after the run (0x000f1002 before) although no write reached the hardware: the changed bits are live status (the full run read 0x000f1002 right after and 0x000e1000 only after 60 s). Do not compare the register by value in the sampler |

### P1d.1 `plan-full` (flag not set, second boot, DONE)

Full path confirmed: `power_down_all_hw_blocks` RUNS; VBIOS transmitter disable, 5 `SET_PIXEL_CLOCK` (clock sources off, pixel clock 0), then `SET_PIXEL_CLOCK` 142.38 MHz, `DIGX_ENCODER_CONTROL` STREAM_SETUP, transmitter enable; `enable_stream_timing`, `enable_tmds_link_output`, `enable_stream`, `unblank_stream` 1 call each; OTG0 `OTG_CONTROL` 0x10301 -> 0x10300 (disable) -> 0x10201 -> 0x10301 (re-enable). 486 dropped writes to 267 registers; hard-deny 3 would change (`OTG_CONTROL`, `H_TIMING_CNTL`, `TRIGA_MANUAL_TRIG`), 9 same-value; REG_WAIT timeouts 9. **This confirms the full path blanks.** `dc_commit_streams` took 6.96 s, but that is dry-run time dominated by REG_WAIT and DMUB timeouts (100000 x 1 us waits in `mpc2_assert_idle_mpcc` and `optc314_disable_crtc`, `enc314_reset_fifo`, blocked DMUB commands), **not a measure of the blank**.

### Open decisions before P1d.2/P1d.3

*Decisions 1-4 were applied in ba7ac37 (decision 1 was later found wrong for the real run, 8b).*

1. **Gate rule for the `DIG1_DIG_FE_CNTL` stereosync toggle** that ends on the old value (0 -> 1 -> 0): allow a write sequence whose final value equals the old one, or exempt this field.
2. **Reclassify `OTG0_OTG_TRIGA_MANUAL_TRIG`** (0x13fe8) from hard-deny to trigger: a one-shot manual vupdate trigger written only at plane add and flip. Requires DRR off (V_TOTAL_MIN/MAX/CONTROL stay at the no-DRR values); the rest of 0x13fd8-0x13ffc stays hard-deny.
3. **`stream->dither_option = DITHER_OPTION_DISABLE`** to keep FMT0 identical to the GOP (no spatial dither); re-run `plan` and expect `FMT_BIT_DEPTH_CONTROL` to drop out of the change list (clamp 0 -> 1 to be reviewed separately).
4. **Make the DML timer storm an opt-in selftest.** It clobbers xmm in interrupt context on all CPUs, including interrupted user threads, so it must not run in a normal `plan` or `commit`.

Still unproven: the effect of the VBIOS `DIGX_ENCODER_CONTROL` STREAM_SETUP on the live DIG1. It runs inside the DMCUB and is invisible to the register trace; P1d.2 (watched, no plane) is the first time it reaches hardware.

## 8b. Results: P1d.2 (V, `ssh haiku780`, `p1c-dc` @ ba7ac37, 2026-11-21)

Logs (agent scratchpad): `p1d2_commit_{report,trace_raw,rc}.txt`, `p1d2_plan_{report,trace_raw}.txt` (the plan run of the same build). Committed excerpts: `docs/trace/p1d1-plan.txt` (the 330 dry writes of P1d.1), `docs/trace/p1d2-commit.txt` (the 93-write commit stage). `rc=0`.

### P1d.2 `commit 30` (real `dc_commit_streams`, no plane, DONE)

| Item | Result |
|---|---|
| User at the monitor | **no blink, screen unchanged** (U) |
| `set_mode(ADOPT, no plane)` | No error, 17.3 ms; `dc_commit_streams` DC OK 8.7 ms (553 ms in the dry plan run, where REG_WAIT timed out); timing check MATCH; EDID DTD equals the load-time adopt |
| Seamless flag | 1 before, **1 after commit**; `bios is_accelerated_mode` 1 |
| Hooks | `power_down_all_hw_blocks` **skipped**; `enable_accelerated_mode` 1, `init_pipes` 1, `resync_fifo_dccg_dio` 1; `enable_stream_timing`, `enable_tmds_link_output`, `enable_stream`, `unblank_stream` **0** |
| GATE_COMMIT | **93 writes** (seq 303-395, applied): open 71, same value 15 (2 on hard-deny regs: `OTG0_OTG_CONTROL` 0x14004, `OTG0_OTG_H_TIMING_CNTL` 0x13fb8), trigger 2, DIG1 FE 1, plan budget 2, DMUB 2. Refused 0, hard-deny hits 0, REG_WAIT timeouts 0 (since load) |
| Trigger | `OTG0_OTG_DOUBLE_BUFFER_CONTROL` 0x1406c 0 -> 0x02000000 (seq 321); `DENTIST_DISPCLK_CNTL` 0x00490 0x00193d00 -> 0x00193d3d (seq 378) |
| Budget | 0x13e28 (`ODM0_OPTC_INPUT_GLOBAL_CONTROL`) 0 -> 0x1000 (seq 322); 0x14104 0x02010000 -> 0x00020000 (seq 368) |
| DMUB | VBIOS `DIGX_ENCODER_CONTROL` STREAM_SETUP (type 128, `04020f01 0000379e`) **allowed 1, refused 0**; GPINT `NOTIFY_STREAM_MASK` = `0x0dae0` 0 -> 0x10080001 with inbox WPTR `0x0da58` 0x200 -> 0x240 |
| SMU | **none in the commit stage** (the `smu: message` lines 0x02, 0x0e, 0x0f, 0x10 and 0x0e, 0x0f, 0x11 in the report are the stage 2/3 prelude, create and `dc_hardware_init`, before seq 303; the SMU mailbox is closed in gate 7) |
| Scanout gate | PASS after commit and after the 30 s sampler |
| Sampler 30 s | frame rate 60 +- 2 in all 31 samples (60 or 61 per second); HUBP0 address 0x8000000000 and in-use unchanged; OTG0 ctl 0x00010301, DIG1 BE_EN 0x101, HPD1 sense 1 throughout. Verdict **FAIL** only on "differs from load": 31 hits; the 16 printed samples (t+0..t+15) show it is `DIG1_DIG_FE_CNTL` 0x1592c = 0x01000100 vs load 0x01000000 (`STEREOSYNC_GATE_EN` 1); the other 15 are not printed (I: same register, the count equals the sample count) |
| Observation | `HUBP0_DCHUBP_CNTL` 0x000f1002 before the sampler, 0x000e1000 after 30 s: status bits, as in 8a (do not compare by value) |

### Deviation from the P1d.1 prediction: `DIG1_DIG_FE_CNTL` ends at 0x01000100

Write sequence to 0x1592c (all by `generic_reg_update_ex`; old = read-back; `trace_raw` seq 369-376):

| seq | P1d.1 plan and P1d.2 plan (writes dropped) | P1d.2 commit (applied) |
|---|---|---|
| 369 | 0x01000000 -> 0x01000000 | same |
| 372 | 0x01000000 -> 0x01000000 | same |
| 373 | 0x01000000 -> **0x01000100** | same (lands) |
| 374 | DMUB inbox WPTR (the VBIOS STREAM_SETUP) | same |
| 375 | **0x01000000 -> 0x01000000** | **0x01000100 -> 0x01000100** |
| 376 | 0x01000000 -> 0x01000000 | 0x01000100 -> 0x01000100 |

Explanation (V for the code; I for the mapping of seq numbers to functions: the order and values fit, the trace records only the writer name `generic_reg_update_ex`):

- seq 372/373 are `enc1_setup_stereo_sync()` (`upstream/linux/drivers/gpu/drm/amd/display/dc/dio/dcn10/dcn10_stream_encoder.c:1482-1489`), called from `setup_dio_stream_attribute()` (`dc/link/hwss/link_hwss_dio.c:124`, for a non-RGB, non-virtual signal): `REG_UPDATE(DIG_FE_CNTL, DIG_STEREOSYNC_SELECT, tg_inst)` then `REG_UPDATE(DIG_FE_CNTL, DIG_STEREOSYNC_GATE_EN, !enable)`. With no 3D timing `enable` is false, so GATE_EN becomes 1 (0x100). The GOP left it 0.
- seq 374 and 375/376 are `enc1_stream_encoder_dvi_set_stream_attribute()` (`dcn10_stream_encoder.c:601-623`): the VBIOS encoder-control call (the DMUB STREAM_SETUP), then `enc1_stream_encoder_set_stream_attribute_helper()` (`dcn10_stream_encoder.c:464-478`), two more `REG_UPDATE(DIG_FE_CNTL, ...)`: `TMDS_PIXEL_ENCODING` and `TMDS_COLOR_FORMAT`, both 0.
- `REG_UPDATE` is a read-modify-write. In the dry run seq 373 was dropped, so the read at 375/376 returned 0x01000000 and the writes of the other fields kept it. On hardware the read returned 0x01000100 and they kept bit 8. **The dry-run "set, then cleared" (0 -> 1 -> 0) was an artifact of the dropped write; no code clears GATE_EN.** The final 0x01000100 is DC's intended state, `STEREOSYNC_GATE_EN` = !(3D enabled) = 1. The P1d.1 prediction "ends on the old value" (8a) and the final-value rule built on it (`src/kernel/trace.c:175-176`, "only STEREOSYNC_GATE_EN may differ; end value checked") were wrong for the real run.
- The same artifact shows in P1d.2 plan vs commit on other read-modify-write registers: only the old/new values differ, at seq 336/345 `DC_IP_REQUEST_CNTL`, 351/379 0x00148, 354/361/362/390 0x13400, 387 `DC_GPIO_GENERIC_MASK` 0x17620, each following an earlier applied write. The (register, writer) sequence of seq 303-395 is otherwise identical (I, by diff of the two `trace_raw` files).
- The plan run's own GATE_COMMIT simulation matched the real commit in every class count except this register: plan "same value 14, DIG1 FE stereosync 2" vs commit "same value 15, DIG1 FE stereosync 1" (seq 375 reclassified once the pre-image is real). Open 71, trigger 2, plan budget 2, DMUB 2, refused 0, hard-deny 0 are equal. The DMUB result matched too (VBIOS allowed 1); the plan's second refusal (`CLK_MGR`) belongs to the plane add, not the commit.

### Open decisions before P1d.3

1. **FE rule** (`trace.c:175-176`): let `DIG1_DIG_FE_CNTL` writes through when only `STEREOSYNC_GATE_EN` (bit 8) differs from the pre-image, with **no end-value check**, and **drop bit 8 from the sampler's load-time snapshot compare**. Recommended: the user saw no change, DC sets it by design, and nothing in DC clears it. Any other bit on 0x1592c stays refused.
2. **Plane-stage budget** (input to P1d.3's GATE_COMMIT budget and SMU allowlist). In the plan run, the plane + flip part (237 writes: open 122, same 39, trigger 13, DMUB 1) refuses **44 lit-path writes, 18 SMU mailbox writes (6 messages) and 1 DMUB command**. Offsets are from `p1d2_plan_report.txt`; block names are by offset range (I):

| Block | Writes | Registers (old -> new) |
|---|---|---|
| OTG0 (0x14118-0x14120) | 3 | 0x14118 0xd -> 0x2f; 0x1411c 0x0140020d -> 0x00f7020d; 0x14120 0x12c -> 0x148 |
| OTG0/OPTC0 (0x140a0-0x140b0) | 5 | 0x140a4 0 -> 0x07800000; 0x140a8 0 -> 0x04380000; 0x140ac 0 -> 0x07800000; 0x140b0 0 -> 0x04380000 (1920, 1080); 0x140a0 0 -> 0x11 |
| HUBP0 control (0x0eab0-0x0eadc) | 8 | 0x0eacc `DCHUBP_CNTL` x4 (0x000f1002 -> 0x000f0002 -> 0x000f1002 -> 0x000e1400 -> 0x000f0002); 0x0eadc 0 -> 0x04000000 (first-enable `HUBPREQ_DEBUG` bit 26, 2.4); 0x0eac4 0x300 -> 0x055d1b40; 0x0eac0 0 -> 0x04380780; 0x0eab0 0 -> 0x04380780 |
| HUBPREQ0 DLG/TTU/RQ (0x0ec10-0x0ec74) | 18 | 0x0ec10, 14, 18, 1c, 20, 2c, 34, 38, 3c, 40, 44, 48, 4c, 58, 5c, 68, 6c, 74 |
| HUBPREQ0 surface/flip (0x0ea98-0x0ebc0, 0x0eb28) | 10 | 0x0ea98 0 -> 0x00050000; 0x0eba4 0x55 -> 0x56; 0x0eba8 0 -> 0x05870000; 0x0ebac 0xe3000a64 -> 0xe0003681; 0x0ebb0 0x08000000 -> 0x08002b26; 0x0ebb4 0 -> 0x2b26; 0x0ebb8 and 0x0ebc0 0 -> 0x08000000; 0x0eb28 0 -> 0x02000000 -> 0x02800000 |
| SMU mailbox (0x58a6c, 0x58a4c, 0x58a0c: response clear, parameter, message; I) | 18 | 6 messages: 0x15 param 0; 0x12 param 0; 0x07 param 200 (0xc8); 0x08 param 11 (0xb); 0x04 param 146 (0x92); 0x06 param 144 (0x90). The same six as the P1d.1 plane add (8a) |
| DMUB | 1 | `DMUB_CMD__CLK_MGR` (type 73, sub_type 0), payload `0002382e 00022fb3 00030d40 000027f9` (NOTIFY_CLOCKS, 8a) |

   3 + 5 + 8 + 18 + 10 = 44 lit-path writes. Also in the plane part and not refused, to be budgeted in the same list: triggers `OTG0_OTG_MASTER_UPDATE_LOCK` 0x14128 (x4), `OTG0_OTG_TRIGA_MANUAL_TRIG` 0x13fe8 (x2; trigger class since ba7ac37, 8a decision 2 applied; allowed only with DRR off, i.e. V_TOTAL_MIN/MAX/CONTROL at the no-DRR values), `HUBPREQ0_DCSURF_FLIP_CONTROL` 0x0eb6c and `_CONTROL2` 0x0eb70. Still unobserved: `optimize_bandwidth` and its SMU messages (8a "Limit").

## 8c. Results: P1d.3 (V, `ssh haiku780`, `p1c-dc` @ 8bb3da8, 2026-11-21)

Logs (agent scratchpad): `p1d3_plane_{report,trace_raw,rc}.txt`, `p1d3_plan_{report,trace_raw}.txt` (the plan run of the same build). Committed excerpt: `docs/trace/p1d3-plane.txt` (the non-open classified lines of both parts, SMU/DMUB lines, sampler t+0/1/28). `rc=0`.

### P1d.3 `plane 30` (real commit + plane on buffer A, DONE)

| Item | Result |
|---|---|
| User at the monitor | **no blink at the switch or at the revert; marker box and black/grey/white patches showed; colours looked right** (U) |
| Buffer A fill | VRAM 0x2000000: GOP copy 1920x1080 read back ok, marker and patches ok, **4.22 s** (4218440 us), before gate 7 |
| `set_mode(ADOPT, plane on buffer A)` | No error, **54.7 ms**; timing check MATCH (live OTG0 equals the stream: total 2100x1130, fp 88/4, sync 44/5, pol h0 v1); EDID DTD equals the load-time adopt |
| Seamless flag | 1 before, **1 after `dc_commit_streams`** (DC OK 8.6 ms, `bios is_accelerated_mode` 1); **0 after the plane add** (plane add 27.8 ms, `optimized_required` 1: a plane change drops the seamless state) |
| Hooks | `enable_accelerated_mode` 1 (`power_down_all_hw_blocks` skipped), `init_pipes` 1, `resync_fifo_dccg_dio` 1; `enable_stream_timing`, `enable_tmds_link_output`, `enable_stream`, `unblank_stream` **0** |
| `dc_post_update_surfaces_to_stream` | **ran to the end, `optimized_required` 0**: this is the `optimize_bandwidth` step 8a could not observe (the dry run returned early with 1). Its writes are in the plane part below |
| CRC | OTG CRC continuous -> 1 (configure); CRC RG 0xd77d3f14 B 0x52bfe3fd, **constant in all 29 samples** |
| GATE_COMMIT, commit part | **93 writes** (seq 303-395): open 71, same value 15 (2 on hard-deny regs), trigger 2, DIG1 FE stereosync 1, plan budget 2, plane budget 0, DMUB publish/GPINT 2, SMU 0. Refused 0, hard-deny 0. Identical to P1d.2 (8b) |
| GATE_COMMIT, plane part | **275 writes** (seq 396-670): open 171, same value 35 (1 on a hard-deny reg), trigger 6, plane budget 43, DMUB publish/GPINT 2, SMU plane allowlist 18. **Refused 0, hard-deny 0**, dropped after abort 0; REG_WAIT timeouts 0 (since load). Triggers: `OTG0_OTG_MASTER_UPDATE_LOCK` 0x14128 (seq 455 0 -> 1, seq 615 0x101 -> 0), `OTG0_OTG_TRIGA_MANUAL_TRIG` 0x13fe8 (seq 616 0 -> 1). Plane budget as the 8b table (OTG 0x14118-0x14120, OPTC 0x140a0-0x140b0 at seq 665-670, HUBP0 control, HUBPREQ0 DLG/TTU/RQ, surface address 0x0eb28 0 -> 0x02000000 with 0x0eb2c 0x80 = MC 0x8002000000) |
| SMU (plane stage) | **6 messages, all sent** (not refused): 0x15 p 0; 0x12 p 0; 0x07 p 0xc8; 0x08 p 0xb; 0x04 p 0x92; 0x06 p 0x90 (18 mailbox writes: clear 0x58a6c, param 0x58a4c, message 0x58a0c). Same six as the plan; all from the plane add, none from `dc_post_update_surfaces_to_stream`. SMU resp 0x1 in every sample. None in the commit part |
| DMUB | 3 commands, allowed 3, refused 0: VBIOS `DIGX_ENCODER_CONTROL` STREAM_SETUP (type 128, `04020f01 0000379e`, @0x200, commit); `CLK_MGR` NOTIFY_CLOCKS (type 73, `0002382e 00022fb3 00030d40 000027f9`) **twice, identical payload**, @0x240 (plane add) and @0x280 (post-update). Inbox WPTR 0x0da58 0x200 -> 0x240 -> 0x280 -> 0x2c0 (seq 374, 416, 664); GPINT `NOTIFY_STREAM_MASK` 0x0dae0 0 -> 0x10080001 (seq 395) |
| Latency to A | `EARLIEST_INUSE` 0x8002000000 (buffer A) reached **after 7 us** (I: the first latch after the plane enable; no flip was queued behind it) |
| Sampler 28 s | **PASS**: frame rate 60/s in all 29 samples (frame 90384 -> 92064 = 1680 in 28 s); HUBP0 addr and in-use 0x8002000000; OTG0 ctl 0x00010301, DIG1 BE_EN 0x101, HPD1 sense 1; OTG0/DIG1/HPD1 equal to load (the bit-8 exemption of 8b decision 1 worked: no "differs" hits); underflow OTG 0 HUBP 0. One sample (t+6) shows OTG0 status 0x00010002 instead of 0x00020002; no check tripped (I: not meaningful) |
| Plane checks | **PASS**: expected 0x8002000000, flip pending 0, HUBP power-gated 0, underflow 0, CRC changes 0 (from t+1 s), torn reads 0, cursor/SMU/flip_status errors 0 |
| Revert | dead-man timer at 30 s: `COMMIT ABORT: revert`, wrote HUBP0 `ADDRESS_HIGH` 0x80 then `ADDRESS` 0 (seq 671-672: 0x0eb2c 0x80, 0x0eb28 0x02000000 -> 0); no DC call. `EARLIEST_INUSE` back to the GOP surface 0x8000000000 **after 7996 us** (about half a frame, I). User: no blink (U). Scanout gate PASS after the stage and after 30 s |
| Post-revert 3 s | sampling **PASS** (frame 92170 -> 92350, 60/s, addr 0x8000000000, OTG/DIG1/HPD1 as load). "plane checks" **FAIL**, only on "CRC changes 2": expected, not a hardware fault. HUBP0 is back on the GOP surface, which is the live desktop (app_server keeps drawing into it), so its CRC changes (RG at t+1..t+3: 0xa4755a28, 0xdf08608d, 0xc4dac6bd). The CRC-constant check must not apply after the revert (open item 1) |
| Counts, cost | stack high water 5864 of 131072 bytes (plan run 9040); `dc_hardware_init` 79.5 ms; deny-list hits 0; dm stubs hit 0; 4 warnings (the `dmub_cacp_enable_fractional_pwm` stub, from `dc_hardware_init`, unchanged); writes done 671 refused 0 out-of-BAR 0; trace for the stage: 370 written, 0 refused (incl. the 2 revert writes) |
| End state | `HUBP0_DCHUBP_CNTL` 0x000f0408 after the stage, 0x000f0400 after 30 s, vs 0x000f1002 at load: status bits, do not compare by value (8a, 8b) |

### The formatter clamp (FMT0)

I: `FMT_CLAMP_CNTL` is 0x13414 in this log (the trace has no register names; the 0 then 1 pair matches 8a). It went **0 -> 1 (full range) already in the commit part** (seq 360, applied, as in P1d.2: `p1d2_commit_trace_raw.txt` seq 360), and the plane part toggles it **1 -> 0 -> 1** (seq 611, 612; a read-modify-write pair, final value 1). The user saw correct colours and range with it applied (U), and the CRC is constant, so the clamp change was harmless on this sink. Whether 8a decision 3 (`DITHER_OPTION_DISABLE`, `FMT_BIT_DEPTH_CONTROL`) was applied in this build is not visible in this log (not checked).

### Real plane part versus the plan simulation (`p1d3_plan_report.txt`)

The plan run's plane part ends before its flip to buffer B (seq 621-632, 12 writes); the comparison is plane add + post-update.

| Class | Plan (seq 396-620) | Real (396-670) | Why |
|---|---|---|---|
| Writes | 225 | **275** | +50 |
| open | 122 | **171** | +49 |
| same value | 35 | 35 | equal |
| trigger | 6 | 6 | equal |
| plane budget | 43 | 43 | equal |
| SMU plane allowlist | 18 | 18 | equal: all six messages come from the plane add (V) |
| DMUB publish/GPINT | 1 | **2** | the second `CLK_MGR` NOTIFY_CLOCKS (seq 664) comes from `dc_post_update_surfaces_to_stream`, which the dry run left early (the dropped flip looked pending; 8a "Limit") (I) |
| refused, hard-deny | 0, 0 | 0, 0 | equal |
| DMUB commands (stage total) | 2 (VBIOS + 1 CLK_MGR) | 3 | same cause |
| Commit part | 93: same value 14, FE stereosync 2 | 93: same value 15, FE stereosync 1 | the read-modify-write artifact of 8b (seq 375), nothing new |

Where the +49 open writes are (real trace seq; I: block names by offset range): seq 617-663 = **47 writes of the post-update (`optimize_bandwidth`)**, all open class: `0x10a48` x2 and `0x10b38` x2 (0 -> 0x33, 0 -> 0x3300), the DCHUBBUB watermark block `0x0e6f0-0x0e778` (the writes at 0x0e6f4-0x0e778 are all old = new, i.e. the programmed values written again; `0x0e6f0` 0x20001002 same, `0x0e5e8` 0x00040202 -> 0x00040219), `0x00564` 0x00ff00ff and `0x005d8` x4 (same value); and **2 writes** `0x0d554` 0 -> 1 -> 0 inside the plane add, which the plan run issues in its commit part but not in its plane part (I: a conditional path that depends on earlier writes being real). So the first look at the `optimize_bandwidth` register set: watermarks re-written with their own values, one more NOTIFY_CLOCKS, no SMU message.

Further differences, none changing a class count:

- **`0x0ea98`** (HUBPREQ0, `generic_reg_update_ex`, old 0 in both runs): plan 0 -> **0x00050006**, real 0 -> **0x00010007**. Not a dropped-write artifact (old is 0 in both), so the dry run predicted other field values than the hardware path programs. I cannot name the fields from the trace (no register map in the docs); the P1d.2 plan had 0x00050000. Same budget class in both. The colours were right on hardware (U). Open item 5.
- Read-modify-write artifacts of the dropped writes (same writers, different old values; as 8b, I): `DCHUBP_CNTL` 0x0eacc (the dry run keeps 0x000f1002 as old; real 0x000f0002, 0x000e0000, 0x000e0400, 0x000f0402), 0x10640 (0x24000000 vs 0x00100001 -> 0x24100101), 0x25600 0x4000 vs 0x4100, 0x2400c 0xffff0461/0421 vs 0462/0422, 0x13400, 0x13414, 0x14128, 0x0eb6c 0x04100000 vs 0x04100200, 0x10780.
- Timing: plan 1.39 s (commit 554 ms, plane add 821 ms; `REG_WAIT` timeouts in `optc3_lock` and `mpc3_power_on_ogam_lut`; "DMCUB error - collecting diagnostic data" after each allowed DMUB command, because the inbox write was dropped and the firmware never saw the command: I) versus real 54.7 ms with 0 timeouts (V).
- Flip: the plan continues with a flip to buffer B (`0x0eb28` -> 0x02800000); `plane 30` does not flip, so none of that is in the real run.

### Open items before P1d.4

1. **Post-revert CRC check off.** "plane checks FAIL" after the revert is "CRC changes 2" only: HUBP0 shows the live desktop, so constancy cannot hold. The sampler must not apply the CRC-constant check (or must not count CRC changes) after the revert; every other post-revert check passed. Code follow-up.
2. **Buffer B is not filled.** `src/kernel/scanout.c:10`: `shortcut: B (the P1d.4 bar pattern) is not filled yet`. P1d.4's pass rule (every CRC in {crcA, crcB}) needs B filled and crcB known before the flip loop. The A fill takes 4.2 s (outside the gate window); a pattern fill for B needs no GOP read.
3. **The revert restores only HUBP0's address.** No DC call until reboot: the DPP/MPC/OPP, OTG0 OPTC/DLG, DCHUBBUB watermarks, FMT clamp and the six SMU clock requests stay as DC left them while the GOP surface is scanned again (I). The user saw no change at the revert and the 3 s post-revert sampler passed; for the 120 s P1d.4 run keep the reboot as the real fallback and sample longer after the revert.
4. **OTG CRC stays enabled after the revert** (`OTG CRC continuous -> 1`, never turned off; I). Harmless; for P1d.4 it is the pass criterion, so decide explicitly to leave it on.
5. **`0x0ea98` plan versus real mismatch** (above): resolve before trusting the plan run as the predictor of the flip writes (same surface path).
6. **Latency numbers**: 7 us to A is the first latch with no flip pending, not a flip latency; the P1d.4 flip latency (<= 2 frames, 0 timeouts) is still unmeasured.
7. **FMT dither**: confirm the dither setting of this build before P1d.4 compares bar-pattern CRCs (a dither change would alter crcB).

## 8d. Results: P1d.4 (V, `ssh haiku780`, `p1c-dc` @ 65ac441, 2026-11-21)

Logs (agent scratchpad): `p1d4_flips_{report,trace_raw,rc}.txt`, `p1d4_plan_{report,trace_raw,rc}.txt`, `p1d4_selftest.txt`. Committed excerpt: `docs/trace/p1d4-flips.txt` (fill, both GATE_COMMIT summaries, the first flip, the sampler every 10 s, the flip summary, revert and post-revert). `flips 120` rc=0; the `plan` run (`GATE_PLAN`, writes dropped) rc=0.

### P1d.4 `flips 120` (A/B flip loop, DONE; the run's own verdict line is FAIL on torn reads, see below)

| Item | Result |
|---|---|
| User at the monitor | **smooth bar, no tearing, no blink** (U) |
| Buffer fill | A (VRAM 0x2000000) and B (0x2800000) from one GOP copy, 1920x1080 read back ok, marker and patches ok; **pixels differing on VRAM read-back A 0, B 0**; **5.16 s** (5161330 us), before gate 7 (outside the gate window). Offline `selftest` PASS: bar 64 px grey, 8 px/flip, 93 positions over 800 px, 369 flips over 2 buffers: pixels wrong 0, out of range 0, uneven steps 0, ends reached 5 of 5 |
| `set_mode(ADOPT, plane on buffer A)` | No error, **53.1 ms**; live OTG0 equals the stream (MATCH); `dc_commit_streams` OK 8.6 ms, seamless flag 1 after the commit (log: "seamless adopted"), 0 after the plane add (plane add 26.3 ms); `dc_post_update_surfaces_to_stream` done; CRC continuous on |
| GATE_COMMIT, commit part | **93 writes**, identical to 8b/8c: open 71, same value 15, trigger 2, DIG1 FE stereosync 1, plan budget 2, plane budget 0, DMUB 2. Refused 0, hard-deny 0 |
| GATE_COMMIT, plane part | **275 writes**: open 171, same value **36**, trigger 6, plane budget **42**, DMUB publish/GPINT 2, SMU plane allowlist 18. Refused 0, hard-deny 0, dropped 0; DMUB commands allowed 3, refused 0 (the same three as 8c). Versus 8c: same total, same value 35 -> 36, plane budget 43 -> 42 (below) |
| GATE_COMMIT, first flip | **12 writes** (seq 671-682): open 0, same value 4, trigger 7, plane budget 1, DMUB 0, SMU 0; refused 0, hard-deny 0. The one budget write is the surface address `0x0eb28` 0x02000000 -> 0x02800000 (A to B); triggers include `OTG0_OTG_MASTER_UPDATE_LOCK` 0x14128 (0 -> 1, later 0x101 -> 0) and `OTG0_OTG_TRIGA_MANUAL_TRIG` 0x13fe8 (0 -> 1). **Class counts identical to the plan run's flip part** (12 writes: same value 4, trigger 7, plane budget 1), so the `plan` prediction held for the flip path. No DMUB command and no SMU message per flip (the DMUB count stays at the stage's 3) |
| Flip loop | **6917 flips** at vsync, bar 64 px grey, 8 px/flip, from about t+3 s to t+118 s (the loop was armed for 117 s before the 120 s deadline); OTG0 frame counter 20662 -> 27743 |
| Latency (OTG0 frames from submit to the poll that saw completion) | 0: **15**, 1: **6902**, 2: 0, >=3: 0; **mean 16333 us, max 24151 us** (the max is already in the t+3 s line, so it is one of the first 16 flips; never exceeded after). **Timeouts 0** |
| CRC check | **6913 checked over 465 bar positions x direction** (the bar moves every frame, so the rule is "CRC equals the table entry of its position and direction", replacing "in {crcA, crcB}"). Unknown (torn / underflow / wrong frame) **0**; unchanged **0** (the CRC changed on every flip: every flip showed); lag 0 in the sampler lines (the summary line cuts the lag text off) |
| Torn reads | **3** (see "Why the run says FAIL") |
| Sampler 118 s | **PASS**: frame rate outside 60 +- 2/s 0, HUBP0 address not the expected surface 0, OTG0/DIG1 BE/HPD1 off 0, OTG0 timing/DIG1/HPD1 differ from load 0; flip_status ok, flip pending 0, underflow OTG 0 and HUBP 0, cursor 0, SMU resp 0x1 in all 119 samples |
| Plane checks | **PASS**: expected 0x8002000000; flip pending 0, HUBP power-gated 0, underflow 0, CRC changes 0 and torn reads 0 (that line counts only the sampler's own CRC reads, the static-image check, off during the loop), cursor / SMU / flip_status errors 0 |
| Revert | **by the loop, 1 s before the deadline**: `COMMIT ABORT: revert`, wrote HUBP0 `ADDRESS_HIGH` 0x80 then `ADDRESS` 0 (the GOP surface); no DC call until reboot. `EARLIEST_INUSE` back to 0x8000000000 after **7442 us** (about half a frame, I) |
| Post-revert 3 s | sampling **PASS** (frame 27745 -> 27925, 60/s, addr 0x8000000000) and plane checks **PASS** (the 8c item 1 fix works: no CRC-constant check after the revert; the CRC does change there, RG 0x6ba79995, 0x1e6aa31a, 0x9e0cbaf1, 0x9e0cbaf1) |
| Counts, cost | writes done 83675 refused 0 out-of-BAR 0; the trace counted 83374 stage writes and kept only the last 65536 (the raw trace starts at seq 18141, so the first flip is only in the report); `dc_hardware_init` 81.0 ms, REG_WAIT timeouts 0, deny-list hits 0, dm stubs hit 0, 4 warnings (unchanged); stack high water 5864 of 131072 bytes; scanout gate PASS after the stage and after 120 s |
| End state | `HUBP0_DCHUBP_CNTL` 0x000f0402 after the stage, 0x000f0408 after 120 s, vs 0x000f1002 at load: status bits, do not compare by value (8a, 8b) |

### Why the run says "flip checks FAIL"

The verdict line reads `flip checks FAIL (no failure or refusal, latency <= 2 frames, 0 timeouts, CRC unknown/unchanged/torn 0; underflow: the sampler)`. Its only failing term is **torn reads 3**: every other term is 0 or inside its limit, and the sampler and plane checks passed. A torn read here means two back-to-back reads of the CRC register pair (RG then B) differed, i.e. the hardware updated the CRC between the reads (I: that is how the check is built in the 65ac441 code; the pair is read twice and compared). It is **not image tearing**: every CRC that was compared matched its per-position table (unknown 0, unchanged 0), and the user saw no tearing (U). 3 of 6917 reads is consistent with an unsynchronised pair read against a CRC that updates every frame (I). A fix is in progress (working tree, not in 65ac441): retry the pair until two consecutive reads agree (up to 4 tries) and count a torn read only when none stabilises; the retry count is reported. This is a code fix to a measurement; the 8d numbers stay.

Report cosmetics from the same run: the flip summary line overflowed the **256-byte report buffer**. It ends `lag (not a fa` and the verdict `flips: flip checks FAIL ...` starts on the same line (one line in the log, line 717). The torn-read count and the CRC figures are printed, the retry and lag values after them are cut.

### The 15 "0 frame" latencies (I)

Latency is the OTG0 frame-counter difference between the submit and the poll that saw EARLIEST_INUSE equal the new address (polled every 500 us). 15 of 6917 flips (0.2 %) were seen complete with the counter not advanced. Read cautiously: it does not mean the flip took 0 time. A submit just after a counter increment and a latch at the next vsync, polled before the counter register changes, would read the same way, and the counter and the latch are separate registers (I). Supporting evidence that nothing is wrong: the histogram has no 2 or 3-frame flip, unchanged 0 (every flip showed) and unknown 0 (no wrong frame). The count starts at t+4 s (1), 2 at t+7 s, 12 at t+114 s, 15 at the end. Confirm with a finer clock (the OTG position register) before using the histogram as a latency claim; for the P1d.4 criterion (<= 2 frames, 0 timeouts) it is irrelevant.

### Plane part versus 8c: same value 36 vs 35, plane budget 42 vs 43

Same write total (275) and the same open, trigger, DMUB and SMU counts. Comparing the classified plane-part lines by seq (`docs/trace/p1d3-plane.txt` against this run): 104 non-open lines in each, 5 differ, all on **`0x0eacc`** (`HUBP0_DCHUBP_CNTL`, 8a/8b) and all in the read-modify-write **old** value:

| seq | 8c (P1d.3) | P1d.4 | Class change |
|---|---|---|---|
| 476 | 0x000f1002 -> 0x000e0000 budget | 0x000f1002 -> 0x000f0002 budget | none |
| 482 | 0x000f0002 -> 0x000f0002 same | 0x000f0002 -> 0x000e0000 budget | same <-> budget swap with 484 |
| 484 | 0x000f0002 -> 0x000e0000 budget | 0x000f0002 -> 0x000f0002 same | same <-> budget swap with 482 |
| 511 | 0x000e0000 -> 0x000f0402 budget | 0x000f0002 -> 0x000f0402 budget | none |
| 594 | 0x000e0400 -> 0x000f0402 budget | 0x000f0402 -> 0x000f0402 **same value** | **budget -> same value: the one-write difference** |

(V from the two traces.) Each write has the same target and final value 0x000f0402; what differs is the value the register read back when the read-modify-write started (bits 19:16 read 0xe where 8c read 0xf, in places, and 0xf where 8c read 0xe at seq 594). I: those are the DCHUBP_CNTL status bits that move by themselves (8a and 8b already say not to compare this register by value); not checked bit by bit. No new register is written, hard-deny 0, refused 0.

### Open items before P1d.5

1. **Torn reads: retry the CRC pair until stable** (in progress, above). Re-run `flips 120` after the fix for a clean PASS line on record.
2. **Report line overflow.** Split or enlarge the flip summary line (cut at 256 bytes; the verdict line runs into it). Same patch.
3. **OTG0 `OTG_STATUS` (0x14024) varies and no check looks at it.** The sampler prints it; in the 119 flip samples: 0x00020021 x101; 0x00010021 x8 (t+9, 27, 36, 60, 69, 81, 98, 118); 0x00020025 x5 (t+12, 50, 80, 88, 90); 0x00050021 x3 (t+14, 42, 85); and two samples with the low byte 0x02 as at load and after the revert, 0x00010002 (t+24) and 0x00020002 (t+64). After the revert (GOP surface): 0x00020002 x4 (in 8c, one sample 0x00010002). Facts only: bits 31:20 are 0 in every sample, bits 19:16 take 1, 2 or 5, the low byte is 0x21 (0x25 five times) in all but two plane-on samples. `upstream/.../dcn10_optc.h` names the register's fields (`OTG_V_BLANK`, `OTG_V_ACTIVE_DISP`, and others), but the bit positions are in the generated `sh_mask` headers, which are not under `upstream/`, so I assign no bits. No check tripped (60 frames/s, timing equal to load, underflow 0). Look up the field layout, then decide whether P1d.5 checks any of it or only logs it.
4. **P1d.5 `soak 600`** (540 s static, then 60 s of flips): the 118 s run showed no drift in HUBP0 address, DIG1, HPD1, timing or SMU response (0x1 in every sample) and underflow 0; the trace buffer keeps only 65536 writes (83374 here), so a 10 minute run with flips needs the per-run write count checked or the flip part of the trace left uncounted.
5. **Carry-overs from 8c.** The revert restores only HUBP0's address (8c item 3): it worked again and the 3 s post-revert sampler passed; keep the reboot as the real fallback. OTG CRC stays on after the revert (8c item 4; it is the pass criterion, left on). FMT dither (8c item 7) is still not visible in this log and was not checked; 0 unknown CRCs over 465 positions shows the pixel pipeline was deterministic during the run (I). `0x0ea98` plan versus real (8c item 5) is not on the flip path and stays open.

## 8e. Results: P1d.5 (V, `ssh haiku780`, `p1c-dc` @ 260eaf8, 2026-11-21)

Logs (agent scratchpad): `p1d5_soak_{report,trace_raw,rc}.txt`. Committed excerpt: `docs/trace/p1d5-soak.txt` (fill, GATE_COMMIT summaries, first flip, sampler every 60 s plus t+537..t+541 and the last, flip summary, revert, post-revert). `soak 600` rc=0; run window 09:46:52-09:56:59 (607 s; the end is the rc file's time, the start as given with the run, I). Writes were applied to hardware.

### P1d.5 `soak 600` (540 s static, then 60 s A/B flips, DONE; the run's own verdict line is FAIL on 1 "unchanged", see below)

| Item | Result |
|---|---|
| User at the monitor | **box and patches showed, steady through the static part; smooth bar, no tearing; the desktop came back clean** (U) |
| Buffer fill | A (VRAM 0x2000000) and B from one GOP copy, 1920x1080 read back ok, marker and patches ok; pixels differing on VRAM read-back A 0, B 0; **5.16 s** (5159463 us), before gate 7 |
| `set_mode(ADOPT, plane on buffer A)` | No error, 49.5 ms (49472 us); live OTG0 equals the stream (MATCH); `dc_commit_streams` OK 8.6 ms, seamless flag 1 after the commit, 0 after the plane add (22.5 ms); revert timer 600 s armed |
| GATE_COMMIT, commit part | **93 writes**: open 71, same value 15, trigger 2, DIG1 FE stereosync 1, plan budget 2, plane budget 0, DMUB 2; refused 0, hard-deny 0 (identical to 8b-8d) |
| GATE_COMMIT, plane part | **275 writes**: open 171, same value 36, trigger 6, plane budget 42, DMUB 2, SMU plane allowlist 18; refused 0, hard-deny 0, dropped 0; DMUB commands allowed 3, refused 0 (identical to 8d) |
| GATE_COMMIT, first flip | **12 writes** (seq 671-682): open 0, same value 4, trigger 7, plane budget 1, DMUB 0, SMU 0; refused 0, hard-deny 0 (identical to 8d) |
| Sampler | **598 s PASS**: frame rate outside 60 +- 2/s 0, HUBP0 address not the expected surface 0, OTG0/DIG1 BE/HPD1 off 0, OTG0 timing/DIG1/HPD1 differ from load 0. 599 samples (t+0..t+598): HUBP0 addr and in-use 0x8002000000 in all; flip_status ok, flip pending 0, underflow OTG 0 and HUBP 0, cursor 0, SMU resp 0x1 in all; OTG0 frame counter 47662 -> 83543 |
| Static CRC | constant for the whole static phase: RG 0x489eb095, B 0x52bf95aa in all 539 samples (t+0..t+538). **Plane checks PASS**: expected 0x8002000000; flip pending 0, HUBP power-gated 0, underflow 0, **CRC changes 0**, torn reads 0, **retried 0**, cursor / SMU / flip_status errors 0 |
| Flip loop | starts at t+539; bar 64 px grey, 8 px/flip; **3556 flips**; latency 0 frames **7**, 1 **3548**, 2 **1**, >=3 0; **mean 16315 us, max 24084 us**; **timeouts 0** |
| CRC check | **3554 checked over 465 bar positions x direction**: unknown (torn / underflow / wrong frame) **0**, **unchanged 1**, torn reads 0, read retries **1** (not a failure), lag 0 |
| Revert | **by the loop, 1 s before the deadline**: `COMMIT ABORT: revert`, wrote HUBP0 `ADDRESS_HIGH` 0x80 then `ADDRESS` 0; `EARLIEST_INUSE` back to 0x8000000000 after **5318 us**; no DC call until reboot |
| Post-revert 3 s | sampling **PASS** (frame 83545 -> 83725, 60/s, addr 0x8000000000) and plane checks **PASS** (the CRC changes there: RG 0xdbf8e213, then 0xff724760 x3; no constant check after the revert, 8c item 1) |
| Counts, cost | trace: 43042 register writes attempted, 43042 written, 0 refused; stage writes from seq 303 to 43345, **under the 65536-entry ring, so the raw trace holds the whole run**; `dc_hardware_init` 81.2 ms; REG_WAIT timeouts 0, deny-list hits 0, dm stubs hit 0, 4 warnings; DM reg reads 402894 |

### Why the run says "flip checks FAIL" (unchanged 1)

The verdict line reads `flip checks FAIL (no failure or refusal, latency <= 2 frames, 0 timeouts, CRC unknown/unchanged/torn 0; underflow: the sampler)`. Its only failing term is **unchanged 1**; every other term is 0 or inside its limit. The count is already 1 in the first flip line (t+539, flips 16, latency 0/15/1/0, max 24084 us) and never moves again to t+598:

`soak: t+539 s flips 16, latency frames 0/1/2/3+ 0/15/1/0 max 24084 us, timeouts 0, CRC unknown 0 unchanged 1 lag 0`

So the one unchanged CRC and the single 2-frame-latency flip both fall within the first 16 flips. Cause (I, from the counts and the mechanism): the completion check compares the CRC read at completion with the one for the previous flip. A flip that takes 2 frames shows flip k-1's picture twice, so the completion CRC equals the previous one and is counted "unchanged". That is neither a stuck flip nor tearing (unknown 0, torn 0, every other CRC matched its per-position table, user saw none, U). The criterion allows latency <= 2 frames, so the unchanged check contradicts it. A code fix (skip the unchanged check after a 2-frame flip) is in progress, not in 260eaf8. The 8e numbers stay.

P1d.4 also had its slowest flip early (I): max latency 24151 us is already in the t+3 s line (flips 16; V, `p1d4_flips_report.txt`), so it was among the first 16 flips there too. That run had latency-2 count 0 and unchanged 0, so it was not a 2-frame flip; the same cause is not shown. Both runs put the slowest flip at the start, which fits a slow first flip after the plane add (I).

### P1d exit (against the section 8 P1d.5 criterion)

| Criterion | Result |
|---|---|
| 10 min | **met**: 600 s deadline, run 09:46:52-09:56:59, 599 samples, rc=0 |
| Sampler 0 failures | **met**: 598 s sampling PASS, plane checks PASS, post-revert PASS |
| CRC constant (static) | **met**: 539 of 539 static samples RG 0x489eb095 B 0x52bf95aa; CRC changes 0, retried 0 |
| CRC in {A,B} (flips), replaced by the per-position table (8d) | **met** for the picture: 3554 checked over 465 positions x direction, unknown 0, torn 0 (1 retry resolved); the one "unchanged" is the artifact above |
| Underflow 0 | **met**: OTG 0 and HUBP 0 in all 599 samples |
| SMU responsive | **met**: resp 0x1 in all samples; 0 SMU refusals |
| User: picture steady, flips tear-free | **met** (U) |

**P1d exit met.** The only failing check is "unchanged 1" after a 2-frame flip, a measurement artifact.

### Open items after P1d

1. **Unchanged check after a 2-frame flip** (8e): code fix in progress; re-run `soak` or `flips` for a clean PASS line on record.
2. **`0x0ea98` plan versus real** (8c item 5): plan 0x00050006, real 0x00010007, not on the flip path; unresolved.
3. **Revert scope** (8c item 3; 8d, 8e): the revert restores only HUBP0's address; it worked in 8c, 8d and 8e; reboot stays the real fallback.
4. **OTG CRC left on after the revert** (8c item 4): still on; it is the pass criterion.
5. **Trace ring wrap on long runs** (8d item 4): not hit in 8e (43345 writes < 65536); a longer run or more flips will wrap, so the write count must be checked or the flip part left uncounted.
6. **FMT dither confirmation** (8c item 7; 8d item 5): not checked directly; unknown 0 over 465 positions shows a deterministic pixel pipeline (I).
7. **OTG0 `OTG_STATUS` (0x14024) bits** (8d item 3): varies (8e: 0x00010002, 0x00020002, 0x00050002, 0x00010021, 0x00020021, 0x00020025), no check, field layout not looked up.
8. **Report line overflow** (8d item 2): status of its patch not re-verified; the 8e summary lines are intact.
9. **"0 frame" latencies** (8d): 7 of 3556 here; not a latency claim without a finer clock (I).
10. **P1d.6** (optional full modeset, section 8): not started; not part of the P1d exit.

## 9. Risks and open questions

| Risk | Level | Mitigation |
|---|---|---|
| Seamless adoption not as predicted (flag cleared, full path runs under the commit) | M | P1d.1 reads `plan` log for the flag and for `power_down_*` writes before anything real runs |
| `dccg314_trigger_dio_fifo_resync` or the OTG lock glitches the live signal | M | listed in P1d.1 review; P1d.2 watched; if it blinks, evaluate patching it out in the single-ASIC transform (not by hand) |
| First DML run on hardware (validate with a plane), real stack depth, FPU under interrupts | M | P1c.1c items 2-3 inside `plan`; high-water mark; 128 KiB stack |
| SMU clock/watermark change while scanning causes underflow | M | underflow poll + CRC; conservative DC knobs for the first run: `debug.disable_stutter`, `debug.disable_z10`, `pipe_split_policy` avoid-split (`dc.h:1097, 1105, 1224`), none of them changes the display path itself |
| New DM callbacks hit during commit (stubs) | L-M | `plan` prints stub hits; each hit is explained before apply |
| Surface in the wrong VRAM range (TMR, DMUB, carve-out) | M | host-owned allocator and validator, one range [8, 64) MiB |
| DC state desynced after revert | L | after a revert, no more DC calls; reboot |
| No unload after commit | L | documented; P1f |

**Decisions needed from the user:**
1. DVI-mode signalling (no audio, no infoframes) for P1d. Recommended: yes.
2. Backend sets the seamless flag itself (no edit of vendored `dc.c`). Recommended: yes; the alternative, patching `dc.c:1886-1889` and `:1938` in the single-ASIC transform, changes upstream logic.
3. If the dry run says adoption fails: stop and decide, or go to the blanking full path? Recommended: stop.
4. Acceptable that PMFW holds the DC clock/watermark state until reboot (as after 2b)? Recommended: yes.
5. The user is at the monitor for P1d.2-.5 and for P1d.1's second boot; photosensitivity: the flip test is a moving bar, never a strobe.
6. Buffers at VRAM 32/40 MiB. Confirm nothing of Haiku's own uses VRAM above the 7.9 MiB GOP surface (the EFI framebuffer driver only maps the GOP surface; I).

## 10. P1e.0 facts (read-only, `ssh haiku780`, 2026-11-20)

| Item | Result |
|---|---|
| GPU function | 1002:1900 rev c4 at 101:0:0 (V, `/var/log/syslog` PCI dump). Capabilities: **vendspec, PM, PCIe, MSI, MSI-X**; extended: Vendor Unique, Secondary PCIe, ACS, ATS, PRI, PASID, Physical Layer 16 GT/s, Lane Margining. `interrupt_line 26 pin 1`. BAR0 `0x7c00000000` 256 MiB, BAR2 `0xdc000000` 2 MiB, BAR5 `0xdc600000` 512 KiB. So **MSI is present** (and MSI-X); vector count is not in the log (`get_msi_count` at init) |
| `listdev -v` | does not exist on this Haiku (`usage: listdev [-d]`); `listdev -d` has no capability list. The syslog PCI dump is the only source |
| Haiku MSI works | `msi_allocate_vectors: allocated 1 vectors` / `msi enabled: 0x0081` for `hda` (vector 63, log lines 7-9) and for other devices (vectors 56, 57, 62; lines 1790-1801, 2396) (V) |
| IOMMU | PCI 00:00.2 `1022:14e9` "Generic system peripheral (IOMMU)", capabilities Secure Device, MSI, HyperTransport (V); ACPI **IVRS** present: `0x95BC3000`, length 0x1F8, rev 2 (V syslog line 953). `grep -i 'iommu\|amd-vi\|DMAR'` finds no driver message: Haiku has no AMD-Vi driver (V by absence). Whether the SBIOS left translation enabled is **not known**: it needs the IOMMU Control register (IVHD base address from the IVRS table, `IommuEn`) |
| P1e.0 action | a read-only host probe (about 40 lines): `acpi->get_table("IVRS")`, find the IVHD entries' IOMMU base, map, read control/device-table-base; report. If translation is on and the GPU has no DTE, the IH ring in system memory (P1 plan 5) and any GPU DMA need AMD-Vi handling or must stay in VRAM |
| DMUB outbox | not needed by P1d; P1e |

Not done (needs the IVRS read): the AMD-Vi enable state.
