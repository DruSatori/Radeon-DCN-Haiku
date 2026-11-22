# AMDGPU P2b plan: real mode setting (EDID mode list, full modeset through DC, safety net) on the Radeon 780M (DCN 3.1.4)

Marks: **V** = verified (source line, command output, or hardware result). **I** = inference.
Paths: `ours` = this repo (`p1c-dc` @ 140721c). `Haiku` = the Renku/Haiku tree in WSL `~/renku/Source` (working branch HEAD 71197daf57, read 2026-11-21; app_server, Screen preferences, stock accelerants) and the box-synced sysroot headers (`tools/sync_haiku_sysroot.sh`, `~/haiku-sysroot/headers/os/add-ons/graphics/Accelerant.h`, `.../private/graphics/vesa/vesa_info.h`). `upstream` = `upstream/linux/drivers/gpu/drm/amd/display/` (Linux 7.4-rc3). `box` = `ssh haiku780`.
Inputs: `AMDGPU-PORT-SCOPE.md` (P2 row, section 4), `AMDGPU-P2A-PLAN.md` (2.4, 3.2, 3.3, 5f, 6, 7), `AMDGPU-P1D-PLAN.md` (2, 4, 6, 7.1, 8 P1d.6, 8a "plan-full"), `include/dcn_backend.h`, `backend/dc/dc_backend.c`, `src/kernel/{host,trace,scanout}.c`, `src/accelerant/accelerant.c`, the P1c.3 detect report (EDID bytes, see 1.1).
Status (2026-11-21): **planned, nothing built.** Start state: P2a done (5f): app_server runs on the GOP-lit 1920x1080@60 HDMI pipe that DC adopted (variant S, no buffer of our own), `radeon_dcn.accelerant` 0.1.0-2, retrace pacing by a read-only poller, a one-entry mode list, `SET_DISPLAY_MODE` accepting only the live mode, write gate `GATE_CLOSED` after bring-up.

## 0. Summary and recommendations

| Question | Recommendation | Section |
|---|---|---|
| What can the sink do | **One mode.** The Kiwi-1920A EDID has a single timing (1920x1080 142.38 MHz, 2100x1130), no established or standard timings, no CTA video data block, no range-limits descriptor, HDMI max TMDS 300 MHz. "Mode list from EDID" alone is **one entry** on this box, so Screen preferences could not change resolution. P2b therefore lists the EDID timing plus a curated, DC-validated set of standard timings (about 16 resolutions at about 60 Hz, <= native size, 25-165 MHz). The sink's acceptance of those is **unknown** and is what the user-watched stages find out | 1.1, 2.1 |
| Signalling | Stay **DVI-mode TMDS** (as P1d/P2a): no infoframes, no audio, RGB 8 bpc, 25-165 MHz (V, DC enforces). HDMI-mode signalling is a separate later step | 2.1 |
| Scanout memory | Native timing keeps the **GOP surface** (VRAM 0). Every other mode gets a buffer in two **26 MiB slots** at VRAM 8 and 34 MiB (ping-pong), cleared black before use; [60, 64) MiB reserved (cursor, P2c). The kernel maps VRAM [0, 64) MiB write-combined once; the accelerant clones it once and adds a per-mode offset | 2.2 |
| Modeset | One kernel orchestrator: validate (no write) -> clear slot -> open a **new narrow runtime gate `GATE_MODESET`** -> backend `set_mode` (new stream every time, plane add, no CRC) -> close gate -> verify (OTG0/DIG1/HPD1/frame counter/underflow) -> publish. Not the P1d.6 "GOP-lit full path" (power-down, golden init): after the P2a commit `is_accelerated_mode` is 1, so DC takes its normal Linux modeset path (V `dc.c:2323`) | 2.3 |
| Why a new gate | The P2a gate cannot be reused for any other mode (V): hard-deny registers abort the stage, the SMU allowlist has the 1080p DML clocks as **lower** bounds, the one DMUB STREAM_SETUP form it allows has the native pixel clock hard-coded, and HUBP0 address writes must land in [8, 64) MiB (so even "back to the GOP surface" is refused). `GATE_MODESET` is built from a dry plan (as P1d.1 was), then frozen and replayed offline against the recorded trace | 2.5 |
| Safety net | Seven layers, none new in the kernel except the verify-then-auto-revert: validate before any write; DC refuses before programming; post-modeset verify and **automatic revert to native**; DEAD state after a failed revert; **Screen preferences' own 12 s "Undo" countdown (V)**; dev-command dead-man thread (stages P2b.2-.4 only); fail-safe toggle, `modes edid` and `disabled` settings, ssh reboot. **No unconfirmed-mode watchdog in the graphics path** (nothing can confirm a user looked), so a mode set by a tool without Undo and not displayable is recovered by reboot | 2.6 |
| P1d's dead-man | Not reusable: it rewrote only HUBP0's address and ran from a timer with no DC call. After a real modeset the pipe is DC-programmed, so a revert is a full modeset to native and must run on the worker (a thread, not a timer) | 2.6 |
| Accelerant | EDID parse, mode list, `GET_PIXEL_CLOCK_LIMITS` and mode checks in the accelerant (user space, C, unit-tested off-box with the Kiwi EDID); the kernel gets the raw EDID in the shared area and validates and sets explicit timings (never trusts the caller). Same crash domain rule as P2a: an accelerant fault only falls back to `framebuffer` | 2.7 |
| In P2b | mode list, real pixel-clock limits, modeset to any listed mode and back to native, auto-revert, `frame_buffer_update` for KDL, poller re-latch, clone frame-buffer mapping (small, untested), 5f items 2-5, DPMS ON/OFF as the **last, optional** stage (P2b.7, after the exit) | 3 |
| Deferred | hardware cursor (P2c), DPMS standby/suspend as distinct states, HDMI-mode signalling and audio, RGB16/15/8 spaces, extra refresh rates, page flipping, multi-monitor, variant A (own buffer for the *native* mode) | 3 |
| P1e/P1f/P3 | **Not required.** Modeset is register polling + DMUB mailbox + SMU mailbox, all polled today. The mode list is frozen at bring-up (no EDID re-read, no HPD). The poller needs a nominal-period re-latch per mode. No unload. Details 2.9 | 2.9 |
| Plan | P2b.0 .. P2b.6 (+ P2b.7 optional), about 1.6k new lines (range 1.4-2.2k) | 4 |

## 1. Facts at the start

### 1.1 What the sink offers (EDID, V from the raw bytes; field meanings are the standard EDID 1.3 / CTA-861 layout, I)

The raw 256 bytes are in the P1c.3 detect report of an earlier session (`detect: link 1 edid 000..0e0`; not in this repo: the committed `docs/trace/*.txt` carry only the decoded preferred timing and no EDID bytes). P2b.0 commits them as a fixture (`docs/trace/p2b-edid.txt`, serial number removed) so the list builder is testable off-box.

| Item | Decoded value |
|---|---|
| Blocks | 2 (base + CTA-861 extension, tag 0x02), both checksums ok (V, P1c.3 report) |
| Base block | EDID 1.3, digital input, 53 x 30 cm, feature byte 0xea; **established timings 0, standard timings 0** (all `0101`); descriptor 1 = DTD 1920x1080, 142 380 kHz, htotal 2100, vtotal 1130, hfp 88, hsw 44, vfp 4, vsw 5, H negative, V positive, 527 x 297 mm (equals the live GOP timing, P2a 2.5); descriptor 2 = name `Kiwi-1920A`; descriptors 3 and 4 empty. **No range-limits descriptor (0xFD)** |
| CTA extension | revision 3, flags 0x71 (basic audio, YCbCr 4:4:4 and 4:2:2); data blocks: audio (LPCM 2 ch, 32/44.1/48 kHz, 16/20/24 bit), speaker allocation, **HDMI VSDB with max TMDS clock byte 0x3c = 300 MHz**; **no video data block (no VICs)**; the DTD area after the blocks is empty (no second timing) |
| Consequence | The sink declares **exactly one mode: 1920x1080 at 60.000 Hz**. Nothing else is endorsed, so nothing else can be validated against the sink: only against DC and the link limits |
| Stock Haiku behaviour for such an EDID (V, `create_display_modes.cpp:230-310`) | with no range descriptor `hasRanges` stays false, so **every** entry of Haiku's base list (about 40 timings, `:25-85`, one per resolution: the first listed) is added unfiltered. Stock drivers would offer this monitor 16-plus resolutions it never said it supports |

### 1.2 What the code does today (V)

| Item | Evidence | P2b consequence |
|---|---|---|
| `set_mode` allows one commit per boot: a second call returns `B_BUSY` ("shortcut: one commit per boot until mode changes are staged (P1d.6)") | `dc_backend.c:825-828` | rework: replace the stream, release the old plane and stream after success |
| `dc_commit_streams` returns early when the stream list equals the current one **by pointer** | `upstream dc/core/dc.c:1855-1872`, `:2543-2560` | every modeset must build a **new** `dc_stream_state` (re-committing a mutated stream is a silent no-op) |
| DC validates before programming: `dc_validate_stream` per stream, then `dc_validate_with_context`; on failure it returns before `dc_commit_state_no_check` | `dc.c:2568-2624` | a rejected mode leaves hardware and DC state unchanged: a clean refusal |
| The first commit set ACC_MODE (`bios is_accelerated_mode` 1); `dc_commit_state_no_check` runs `enable_accelerated_mode` (and its `power_down_all_hw_blocks`) only when it is 0, and the seamless-flag branch only while a stream still carries the flag (cleared at the plane add) | `dc.c:2323-2329`; 5b/5d logs | the second commit is the **ordinary DC modeset** (reset old back end, program new timing, PLL and PHY through DMUB), not the P1d.1 `plan-full` path that began from GOP state (V 8a: that path ran `power_down_all_hw_blocks`, 486 dropped writes, 9 REG_WAIT timeouts, never run for real) |
| On DCN 3.1.4 the pixel clock and the PHY are programmed by **DMUB VBIOS commands**, invisible to the register trace: SET_PIXEL_CLOCK, DIGX_ENCODER_CONTROL (STREAM_SETUP), transmitter control | P1d 8a ("plan-full": 5 SET_PIXEL_CLOCK off, SET_PIXEL_CLOCK 142.38 MHz, STREAM_SETUP, transmitter enable); `command_table2.c` via P1C 8.2 | **the DMUB command allowlist is the real gate of a modeset**, not the register list. Only STREAM_SETUP was ever sent for real (P2a bring-up); SET_PIXEL_CLOCK and transmitter enable/disable have never reached the hardware |
| `commit_class`: a changed register inside the former deny list is HARD (aborts) unless it is DIG1 FE stereosync, in a small budget, or (after the plane stage) in the plane budget | `trace.c:243-277`; hard-deny set `:82-97` | every OTG0 timing write of a modeset is HARD: the gate must change |
| SMU plane allowlist: dispclk 146-600, dppclk 144-600, dcfclk 200-800, deep-sleep 11-400 MHz; the comment says the low bounds are the 1080p mode's DML requirement | `trace.c:196-207` | a smaller mode needs **lower** clocks: refused, stage aborted. Bounds must become hardware limits, not mode values |
| DMUB gate allows exactly: `DIGX_ENCODER_CONTROL` STREAM_SETUP DIG1 DVI 4 lanes, **pixel clock word `0x0000379e` (142 380 kHz) hard-coded**, and CLK_MGR NOTIFY_CLOCKS inside the SMU ranges | `trace.c:324-337` (`c[2] == 0x0000379e`) | any other clock is refused and the inbox is vetoed until the stage ends |
| HUBP0 address writes must have a low dword in [8, 64) MiB; value-identical writes pass first | `trace.c:271-272` | a switch **back to the GOP surface** (low dword 0, different from a slot) is REFUSED today |
| `scanout_valid` accepts [8, 64) MiB surfaces (4 KiB aligned, pitch % 256, <= 16384 px) **and exactly the adopted GOP surface** | `scanout.c:275-289` | slots and the GOP surface are both already valid host policy; only the slot sizes (`BUFFER_SIZE` 8 MiB for A/B at 32/40 MiB, `scanout_buffer` `:292-303`) change |
| The kernel frame-buffer area maps only the GOP surface (0x7e9000 B) of Haiku's boot frame buffer, write-combined; `VESA_CLONE_FRAME_BUFFER` clones that | `host.c:1581-1586`, `:2122-2130` | map [0, 64) MiB; BAR0 is 256 MiB and a 64 MiB WC mapping was used in P1d (V P1d 5.2) |
| The accelerant: `ACCELERANT_MODE_COUNT` is 1; `SET_DISPLAY_MODE` accepts only a mode with the live geometry, space and display start; `GET_PIXEL_CLOCK_LIMITS` is low = high = live clock, `B_BAD_VALUE` otherwise; `frame_buffer` is the primary's cloned pointer; a clone has none | `accelerant.c:141-145`, `:164-168`, `:186-196`, `:71-85`, `:177-184` | all rewritten in 2.7 |
| The poller reads `sLive.m` once at start for its nominal period; `next_wake` assumes the real period is within 200 us of nominal | `host.c:1903-1904`, `:1886-1890` | re-latch the nominal period after every modeset |
| `rdcn_control` serves the VESA trio and `RDCN_GET_RETRACE_SEM`; `vesa_info.h` already defines `VESA_SET_DISPLAY_MODE`, `VESA_GET_DPMS_MODE`, `VESA_SET_DPMS_MODE` | `host.c:2108-2143`; `vesa_info.h` (sysroot) | new private ioctls beside them (`RDCN_VALIDATE_MODE`, `RDCN_SET_MODE`); the VESA DPMS codes serve P2b.7 |
| Backend ops are fixed at 19; `set_dpms`, `set_cursor(on)` are stubs; flags are `DCN_SETMODE_ADOPT`, `DCN_SETMODE_NO_CRC` | `dcn_backend.h:105-107`, `:141-172`; `dc_backend.c:1001-1005`, `:1083-1086` | **no ABI change needed for P2b core**: `set_mode` without `ADOPT` is already "full path"; only its body changes |

### 1.3 What app_server and Screen preferences do on a mode change (V, `Haiku`)

| Step | Evidence |
|---|---|
| Screen preferences' Apply calls `BScreen::SetMode(workspace, mode, makeDefault = true)` through app_server, then opens a **"Confirm changes" alert with a 12 s countdown, buttons Undo and Keep; the countdown reaching 0 sends Undo, which `Revert()`s to the previous mode with another `SetMode`** | `ScreenWindow.cpp:1425-1470`; `AlertWindow.cpp:32, 44-55`; `ScreenMode.cpp:193, 217-231, 324-333` |
| `Desktop::SetScreenMode` **stores the new mode as the workspace default immediately** (`StoreWorkspaceConfiguration`) when `makeDefault`, before Keep/Undo. A power cycle inside the 12 s leaves the new mode saved | `Desktop.cpp:780-845` |
| `AccelerantHWInterface::SetMode`: under the write lock it calls the accelerant's `SET_DISPLAY_MODE`; on failure after the first mode switch it just returns the error (no rollback, `fDisplayMode` unchanged); on success it re-reads `GET_FRAME_BUFFER_CONFIG`, allocates a new malloc back buffer, repaints everything (`_NotifyFrameBufferChanged`). `_kern_frame_buffer_update` is rejected for user addresses (`frame_buffer_console.cpp:561-572`), so the kernel console is only moved by a driver | `AccelerantHWInterface.cpp:548-680`; `frame_buffer_console.cpp:561-572` |
| The **initial** switch (app_server start) tries the saved mode, then the closest listed mode, then **every** listed mode in order (`_SetFallbackMode`), then `GET_DISPLAY_MODE`. A restored mode that is no longer listed still reaches `SET_DISPLAY_MODE` (radeon_hd re-checks it: "app_server can restore a saved mode that is no longer in the mode list") | `AccelerantHWInterface.cpp:522-545, 575-612`; `radeon_hd/mode.cpp:178-200` |
| Preferred mode: from `B_GET_PREFERRED_DISPLAY_MODE` if present, else from the EDID DTDs matched to the mode list; `PROPOSE_DISPLAY_MODE` absent gives `B_UNSUPPORTED` and Screen preferences does not call it | `AccelerantHWInterface.cpp:790-860`; `ScreenWindow.cpp` (no `ProposeMode`) |
| Cursor: the accelerant hooks `SET_CURSOR_BITMAP`, `MOVE_CURSOR`, `SHOW_CURSOR` are optional; absent, app_server uses its software cursor (as today) | `AccelerantHWInterface.cpp:1226-1345` |
| Stock accelerants: `intel_extreme` and `radeon_hd` keep `frame_buffer_offset` in the shared info and return `graphics_memory + offset` from `GET_FRAME_BUFFER_CONFIG`; pixel-clock limits are "about 48 Hz refresh" at the low end and the PLL maximum at the high end | `intel_extreme/mode.cpp:747-790`; `radeon_hd/mode.cpp:265-310` |

## 2. Design

### 2.1 Mode list

Built in the accelerant at `INIT_ACCELERANT` from the raw EDID in the shared area (2.7). Policy, by setting `modes`:

| Setting | List | Use |
|---|---|---|
| `edid` | the EDID timings only (here: 1 mode; identical to P2a) | default until P2b.5 passes; rescue |
| `standard` | the EDID timings, plus **one entry per resolution** from a curated table (the ~60 Hz entry of Haiku's `kBaseModeList`, V `create_display_modes.cpp:25-85`; shared `include/rdcn_modes.h`), kept only if all hold | the P2b target default (decision 1) |

`standard` filter, in order: (a) space `B_RGB32` only (the plane is ARGB8888 linear; 16/15/8 bit deferred); (b) pixel clock 25-165 MHz: DC rejects DVI-mode streams on an HDMI connector above 165 MHz and any stream below 25 MHz (V `dcn10_link_encoder.c:565-596`, `signal_types.h:30-32`); (c) h and v display <= the EDID preferred timing (never "upscale" past the panel; the sink gave no limits, so native is the only bound we know); (d) EDID DTD wins a resolution it covers (stock behaviour, V `:290-300`); (e) virtual size = display size, display start 0 (no panning, no B_SCROLL); (f) buffer fits a slot (pitch rounded to 256 B, <= 26 MiB: 3840x1800 at 32 bpp; I: irrelevant below 165 MHz, the largest listed buffer is about 9 MB); (g) **`RDCN_VALIDATE_MODE`**: DC's own `dc_validate_stream` and the DML run with a plane on a copy of the state, no register write (V `do_validate`, `dc_backend.c:565-620`; DML cost about 0.12 ms per run, I from P1d.1: 2000 runs in 245 ms). Modes DC refuses are dropped. By the table that leaves about 16 resolutions (my count of Haiku's table: 39 entries in `:27-84`, 32 within 25-165 MHz and <= 1920x1080, 16 distinct resolutions).

Mode flags: only what is real (`B_PARALLEL_ACCESS`; `B_HARDWARE_CURSOR` and `B_DPMS` only when P2c / P2b.7 land). `virtual_width/height` equal the display size. Sorted by size then refresh, duplicates removed (as stock `Clean()`).

Signalling stays DVI (`hdmi_mode` off, P1d 3). Reasons to keep it: it is what the GOP and DC drive today (V P2a), it changes nothing electrically at the native mode, and HDMI mode (AVI infoframes, VIC codes, audio, up to the 300 MHz the VSDB allows) is a separate watched risk with no benefit below 165 MHz.

### 2.2 Scanout memory and the GOP handover

| Item | Design |
|---|---|
| Native timing | scans the **GOP surface** (VRAM 0, 0x7e9000 B, pitch 7680): accepted by `scanout_valid` as the adopted surface (V). Keeps the fail-safe/KDL story of variant S whenever the desktop is at native |
| Other timings | slot A = VRAM [8, 34) MiB, slot B = [34, 60) MiB, used alternately (**ping-pong**). Slot size 26 MiB (I); the policy owner stays the host (`scanout.c`); `scanout_buffer(i, ...)` changes from "A 32 MiB, B 40 MiB, 8 MiB each" to these slots (the P1d dev commands `plane/flips/soak` keep working: any [8, 64) surface is valid, and they never run in the same boot as the graphics path) |
| Reserved | [60, 64) MiB for the P2c cursor surface; carve-out starts at 64 MiB, TMR at 128 MiB (V P1d 1) |
| Why ping-pong | a **failed** switch leaves app_server believing it is in the old mode (V 1.3: no rollback, no repaint). The old picture must still be in the old surface when the revert re-lights it. With one slot the failed switch would have cleared it |
| Mapping | `map_physical_memory(sFbPhys, 64 MiB, WC)` once at bring-up (today 7.9 MiB, `host.c:1581-1586`); kernel pointer for clear, pattern and `frame_buffer_update`; the same area cloned into app_server by `VESA_CLONE_FRAME_BUFFER` (V mechanism P2a). Shared info gains `fb_offset` (byte offset of the current surface) |
| Clear | before the commit the new slot is filled black with 0xff000000 (WC writes; about 8 MB at the 1080p size, I: a few ms; P1d.5's 5 s was BAR0 **reads**). The plane ignores alpha (`per_pixel_alpha = false`, V `dc_backend.c:505`) |
| What is seen during a switch | old picture -> black (commit lights the pipe with **no plane**, V `dc.c:2568-2586`: a new stream has no status, so zero planes; the backend's second call adds the plane) -> new slot (black) -> app_server's full repaint (V 1.3). Native-to-native retime keeps the same surface, so the old picture reappears |
| Handover out of variant S | the GOP surface is **never freed, cleared or reused** as a slot: it is the native surface and the revert target. The plane address write GOP -> slot and slot -> GOP are the first non-identical HUBP0 address writes since P1d (gate rule, 2.5) |
| Kernel console | after every successful modeset the driver calls the kernel's `frame_buffer_update(kernel address of the current surface, w, h, 32, pitch)` (V: exported, used by the `framebuffer` driver, `framebuffer.cpp:68`; `headers/private/kernel/frame_buffer_console.h:34`; the user path rejects user addresses, V 1.3). Restores "KDL visible" in every mode; a KDL still hangs the box (box constraint), so this is for diagnosis only |

### 2.3 The modeset sequence (kernel, one function, one mutex)

`rdcn_modeset(mode, flags)`; callers: `RDCN_SET_MODE` (app_server's thread), the dev commands, the auto-revert. The DC work runs on the existing worker (`host_run_big_stack`).

| # | Step | Write? | On failure |
|---|---|---|---|
| 1 | state must be UP and not DEAD; mutex (a second caller gets `B_BUSY`) | no | `B_BUSY` / `B_NO_INIT` |
| 2 | sanity: timing totals, sync order, size limits, display start 0, virtual == display, pixel clock 25-165 MHz, space `B_RGB32` | no | `B_BAD_VALUE` |
| 3 | `validate_mode(conn, mode, surface)` (DC + DML with plane, on a copy) | no | `B_BAD_VALUE`; **hardware untouched, nothing to revert** |
| 4 | if the mode equals the live one (same timing and surface): return `B_OK` (as P2a) | no | |
| 5 | pick the surface: native -> GOP; else the slot not in use; fill it black | slot only | `B_IO_ERROR` (readback), hardware untouched |
| 6 | `trace_commit_begin`, `gHost.gate = GATE_MODESET`; backend `set_mode(conn, mode, surface, NO_CRC)` (new stream; `dc_commit_streams`; `DCN_STAGE_PLANE`; plane add; `dc_post_update_surfaces_to_stream`); gate closed | **yes** | go to 9 |
| 7 | verify (registers only, reads): OTG0 enabled and its H/V timing equals the requested one; HUBP0 address = the surface and `EARLIEST_INUSE` follows; DIG1 BE enabled with the FE fed by OTG0; HPD1 sense 1; frame counter advances at the requested rate for 3 frames; underflow flags 0; gate report clean (0 refused, 0 hard-deny) | no | go to 9 |
| 8 | publish: shared info (`current_mode`, `fb_offset`, `bytes_per_row`, a generation count), poller nominal re-latch, `frame_buffer_update`; the old slot is now free | no | |
| 9 | **auto-revert** (once, only if the failing mode was not native): steps 5-8 with the native DTD and the GOP surface and a `reverted` flag; return the **original** error. If the revert itself fails: state **DEAD** (sticky, no further DC call, every later `RDCN_SET_MODE` returns `B_NOT_ALLOWED`, picture unknown, reboot) | yes | DEAD |

Cost (I): step 6 is DC's normal modeset plus a sink relock. P2a measured 45-55 ms for the seamless commit with plane; the full path has the PLL and PHY DMUB commands and OTG disable/enable (V plan-full order: OTG_CONTROL 0x10301 -> 0x10300 -> 0x10201 -> 0x10301), the blank itself is the sink's re-lock time (unmeasured, I: 0.5-3 s). A refused write inside DC makes DC run to the end with REG_WAIT timeouts (2.33 s for the P2a aborted commit, V 5c item 2), so a failing modeset costs seconds before the revert starts. P2b.0 considers cutting DC short after `trace_commit_abort` (5f item 4); it is not required.

### 2.4 Backend changes (`dc_backend.c`, about 110 lines, no ABI change)

- `do_set_mode`: drop the `B_BUSY` shortcut for non-ADOPT calls (ADOPT stays once per boot). Build a new stream every call (V 1.2), commit it, then the plane, then release the old plane and stream only after both succeed. On a failed commit before programming, keep the old objects.
- Keep `p1d_knobs` (stutter and Z10 off, `MPC_SPLIT_AVOID`) and `dither_option = DISABLE` (V `build_stream`): P2b adds no new DC feature flags.
- `validate_mode` is already implemented (V); P2b calls it per candidate and per `SET`.
- No new op. DC reports the OTG it used in `stream->out.otg_offset` after the commit (V `dc.c:2640-2644`): the backend logs it and fails `set_mode` with `B_ERROR` if it is not 0. The host additionally verifies by registers (step 7), so if DC chose another DIG or HUBP the verify fails and the revert runs (R5). The hooks wrapper (`hooks_install`, `:636-743`) keeps logging `enable_accelerated_mode`, `enable_stream_timing`, `enable_tmds_link_output`, `enable_stream`, `unblank_stream`, `power_down_all_hw_blocks` calls: the P2b.2 log must show `enable_accelerated_mode` **not** called and `enable_stream_timing` called once.
- `set_dpms` (P2b.7): OFF = `dc_commit_streams` with zero streams (release stream and plane, keep the last mode and surface in the host); ON = the same `set_mode` as step 6 with the remembered mode (I: Linux does DPMS as an atomic commit that removes and re-adds the stream; the DC `dpms_off` field was not traced here).

### 2.5 `GATE_MODESET` (host `trace.c`, about 160 lines, built from the dry plan)

The P2a/P1d gate asserts "DC does not touch the lit path". For a modeset it must allow the lit path to change and still bound what DC may do.

| Part | Rule | Source of the lists |
|---|---|---|
| Registers | open: OTG0, ODM0, OPP/FMT, MPC/DPP, HUBP0/HUBPREQ0, DCHUBBUB, DCCG, DIO/DIG1 FE/BE, link encoder 1 and UNIPHYB for the lit path; **refused and abort** for HUBP1-3 enable/address, OTG1-3, DIG0/2/3/4 enable, UNIPHY A/C/D/E, HPD (every instance), `DIG1_FORCE_DIG_DISABLE`, and the DMUB/PSP/SMU mailboxes outside their own rules | the reviewed dry `plan-modeset` trace (P2b.1), as `kPlaneBudget` came from the P1d.1 plan; same class names for the report |
| HUBP0 address | value must be the GOP surface or a slot address (offset in [8, 60) MiB), 4 KiB aligned; nothing else | fixes `trace.c:271-272` |
| DMUB | exact command forms with parameter checks: `DIGX_ENCODER_CONTROL` (engine DIG1, actions STREAM_SETUP/other as recorded, mode DVI, lanes 4, pixel clock inside 25-165 MHz and equal to the mode being set); `DIG1_TRANSMITTER_CONTROL` (PHY B: init/disable/enable as recorded); `SET_PIXEL_CLOCK` (clock source and pixel clock inside the same range, 0 for "off"); CLK_MGR NOTIFY_CLOCKS inside the SMU range. **`ENABLE_DISP_POWER_GATING` (golden init) refused.** A refused command vetoes the inbox for the rest of the stage (V behaviour kept) | the recorded command list of the three dry sequences; the clock is checked against the *requested* mode, not a constant |
| SMU | messages 0x04, 0x06, 0x07, 0x08, 0x12, 0x15 as today (V `kSmuPlane`), plus any the plan shows (for example a PHY clock message); parameters bounded by **hardware limits** (dispclk/dppclk <= 600, dcfclk <= 800, deep sleep <= 400 MHz; low bound 0), not by the 1080p requirement | the dry plan's message list, and the PMFW DPM table DC reads at create (the SMU 0x10 transfer into the carve-out, V `trace.c:27-37`; the table values were not recorded in the docs, so the real maxima are read from it in P2b.1, I) |
| Abort | any refused write, DMUB command or SMU message aborts the stage and triggers the step-9 revert (V mechanism: `trace_commit_abort`) |
| Closed otherwise | `GATE_CLOSED` between modesets, as in P2a: the poller, EDID and status paths still only read |

**Offline replay (P2b.1b):** the recorded dry traces (`docs/trace/p2b1-plan.txt`: registers, DMUB commands, SMU messages) are fed through the classifier on the host (WSL, plain C): expect 0 refused for the three sequences, and refusals for mutated copies (a write to HUBP1, a DMUB clock of 200 MHz, an SMU dispclk of 900 MHz, a golden-init command). This is the P1d.1 "plan then apply" discipline with a machine check added.

### 2.6 Safety nets

| Layer | Catches | Mechanism | Evidence |
|---|---|---|---|
| L0 validate | a mode DC or the link cannot do | steps 2-3 of 2.3, no write | V `do_validate`; DC validates again inside the commit and returns before programming (`dc.c:2568-2624`) |
| L1 refuse in DC | the same, at commit time | `dc_commit_streams` error before `dc_commit_state_no_check` | V |
| L2 verify + auto-revert | the commit "succeeded" but the pipe is not scanning the mode (wrong OTG, no frames, DIG off, underflow) | step 7 then step 9: full modeset to native on the GOP surface, original error returned | design (I); the revert path is a full modeset, proven by P2b.2 |
| L3 DEAD | the revert fails too | sticky state, no DC call, error; the display is unknown; **reboot** (ssh, or power button) | design; no automatic recovery exists for a failed full modeset (SMU/DMUB side effects, V P1d 6.3) |
| L4 user Undo | the new mode works electrically but the sink cannot show it (out of range, no picture) | Screen preferences' 12 s countdown sends Undo with **no click needed** and sets the previous mode | V `AlertWindow.cpp:44-55` |
| L5 dev dead-man | the same, for the dev commands used before app_server is involved | `modeset <mode> <s>`: a **thread** (not a timer: DC needs the worker's stack) calls `rdcn_modeset(native)` at the deadline; the P1d timer writing HUBP0 is not applicable after a real modeset | design; replaces P1d 6.3 for P2b |
| L6 boot | a saved bad mode applied at every boot (V 1.3: stored before Keep) | fail-safe video toggle skips our node (V P2a 5d, 5f: tested twice, toggle not the mode picker); `modes edid` and `disabled true` in the settings file over ssh; the initial switch's fallbacks (`_SetFallbackMode` tries other listed modes) | V code; settings are I until P2b.5 |
| L7 reboot | everything else | nothing is written to disk by the driver; the firmware re-lights the GOP at power-on | V for P1d stages; **unproven after a real PHY/PLL reprogram** (R2) |

Not provided, on purpose: a driver-side watchdog for a mode set through the graphics path that nobody confirms. The driver cannot know that a person saw the picture; any such timer would revert good modes. Tools that call `BScreen::SetMode` without Undo (for example the `screenmode` command) get no net beyond L2-L7.

### 2.7 Accelerant hooks (P2b)

| Hook | P2b behaviour |
|---|---|
| `INIT_ACCELERANT` | as P2a, plus: clone the 64 MiB frame-buffer area; read the raw EDID and the limits from the shared area; build the list (2.1) with one `RDCN_VALIDATE_MODE` per candidate; any failure returns an error and app_server falls back (V P2a) |
| `ACCELERANT_MODE_COUNT`, `GET_MODE_LIST` | the built list; count fixed for the run (no hotplug) |
| `SET_DISPLAY_MODE` | `RDCN_SET_MODE` with the **explicit timing** (a restored or custom mode need not be in the list); kernel re-validates; `B_OK` writes nothing in the live case |
| `GET_DISPLAY_MODE` | shared `current_mode` (generation-checked read) |
| `GET_FRAME_BUFFER_CONFIG` | `frame_buffer = cloned base + fb_offset`, `bytes_per_row` from shared; read after every `SET` by app_server (V 1.3) |
| `GET_PIXEL_CLOCK_LIMITS(mode)` | low = max(25 000, h_total x v_total x 48 / 1000) kHz (about 48 Hz, like `intel_extreme`/`radeon_hd`), high = 165 000 kHz (the DVI-mode limit from the shared area); `B_BAD_VALUE` if low > high, or the resolution is not allowed (larger than native, buffer too big). Replaces the P2a strict form (5f item 2) |
| `GET_EDID_INFO` | as P2a (loader's decoded block, shared only when product and serial match the sink) |
| `GET_PREFERRED_DISPLAY_MODE`, `PROPOSE_DISPLAY_MODE`, `GET_TIMING_CONSTRAINTS`, `GET_MONITOR_INFO` | omitted (optional; app_server derives the preferred mode from the EDID DTD and the list, V 1.3) |
| `ACCELERANT_RETRACE_SEMAPHORE` | as P2a; the poller re-latches (2.9) |
| clone (`CLONE_ACCELERANT`) | now also maps the frame buffer via `VESA_CLONE_FRAME_BUFFER` (per-team clone in the kernel, V P2a) and reads shared offset on every `GET_FRAME_BUFFER_CONFIG`; **no known client, untested** unless the user has a `BWindowScreen`-style app (5f item 1) |
| DPMS hooks | P2b.7 only (`dpms_capabilities` ON/OFF; `STAND_BY`/`SUSPEND` treated as OFF); until then omitted (V: app_server answers `B_UNSUPPORTED`) |
| cursor hooks | omitted: software cursor (P2c) |

Shared info: the stock `vesa_shared_info` first (so `framebuffer.accelerant` still works for the fallback and `framebuffer_accelerant true`), then an `rdcn` tail: version, generation, raw EDID (256 B) and length, min/max pixel clock, native timing, `fb_offset`, state (UP/DEAD), the reverted flag. One page (I: `sizeof(vesa_shared_info)` is about 300 B). Only the kernel writes it.

### 2.8 Settings (driver settings file, V mechanism P2a)

`modes edid|standard` (default `edid` until P2b.5 exits, then `standard`), `fail_at modeset` and `fail_at modeset-verify` (the first fails inside DC with all writes refused, as `fail_at commit` did; the second fails step 7 to exercise the auto-revert), `native_only true` (refuse every non-native `RDCN_SET_MODE` with `B_BAD_VALUE`: the boot rescue that keeps the accelerant), existing `disabled`, `stop_after`, `framebuffer_accelerant`.

### 2.9 Dependencies on P1e, P1f, P3

| Item | P2b | Why |
|---|---|---|
| P1e vblank IRQ | **avoided** | modeset waits are DC `REG_WAIT` polling (V P1d/P2a, no interrupt in any stage); pacing stays the poller. Needs: nominal period re-latch per mode, a stats window reset, tolerance for the OTG counter freezing or restarting during a modeset (the poller already falls to 10 ms polls when the counter stalls, V `host.c:1919`; a counter jump counts as an edge and as "missed" in the log only, I) |
| P1e HPD | **avoided** | the mode list and EDID are read once at bring-up. A sink swap while running is unsupported (R6 of P2a); a modeset never re-reads EDID or touches HPD1 (gate refuses HPD writes) |
| P1e DMUB outbox | avoided | not used by the full path (I) |
| P1f unload | avoided | none after a commit (P2a 2.3); the reload guard stays |
| P3 suspend, multi-monitor | avoided | one connector, `crtc 0` only; `suspend/resume` stay stubs |
| P1g GART | avoided | all surfaces in VRAM [0, 64) MiB |

## 3. Candidate stages: in P2b or deferred

| Candidate | Decision | Why |
|---|---|---|
| Real mode list, pixel-clock limits, modeset, back to native, auto-revert, `frame_buffer_update`, poller re-latch | **P2b core** | the exit criteria |
| Clone frame buffer (5f item 1) | **in P2b.5**, about 15 lines, untested | the clone and primary then share one code path (offset from shared info); no client to test with |
| `GET_PIXEL_CLOCK_LIMITS` real (5f item 2) | **in P2b.5** | Screen preferences needs it once there are modes |
| `check_build.sh` gate for the accelerant's undefined symbols (5f item 3) | **in P2b.0**, about 20 lines | the accelerant grows; today it is checked by hand |
| Early exit from DC after a commit abort (5f item 4) | **try in P2b.0, optional** | a failed modeset now costs seconds before the revert; a clean cut is not guaranteed (DC runs on) |
| Poller real-time priority guard (5f item 5) | **in P2b.0**: re-read the loop for every path that does not sleep; a selftest of `next_wake` for the new mode periods (50-85 Hz); no other change | the poller code is touched anyway |
| **DPMS ON/OFF** | **P2b.7, optional, after the exit** | it is the same relight machinery (OFF = zero streams, ON = step 6); small (about 120 lines) but a distinct wake risk; `STAND_BY`/`SUSPEND` map to OFF |
| **Hardware cursor** (`set_cursor`) | **defer to P2c** | needs a runtime write class for cursor registers and a per-move DC call from app_server's thread (hundreds per second) through the worker; software cursor works and the [60, 64) MiB slot is reserved |
| HDMI-mode signalling, audio, 300 MHz modes | defer (own stage after P2b) | separate electrical risk; nothing below 165 MHz needs it |
| RGB16/15/8, extra refresh rates, `B_SCROLL` | defer | no requirement; one plane format and one refresh per resolution keeps validation small |
| Variant A for the native mode (own buffer instead of the GOP surface) | defer (P2a.7 stays optional) | the GOP surface is a good native surface; non-native already gets own buffers |
| Page flipping from app_server, multi-monitor, hotplug, suspend | out (P1e/P3) | 2.9 |

## 4. Stages

**A** = agent (build, offline, review). **U** = user at the monitor with a second terminal on `tail -f /var/log/syslog` and ssh open. Reboot between U stages; every GPU-writing stage is U. A KDL hangs the box until power-cycled, so a KDL screen is the end of a stage: recover by power cycle, then record the last syslog lines. Size = lines of new C (I; P2a came in about 1.2-1.4x its estimate overall and 3x on the poller, so ranges are given).

| Step | What | Exit criterion | Who | Risk | Rollback | Size |
|---|---|---|---|---|---|---|
| **P2b.0** build | shared `include/rdcn_modes.h` (curated table) and `rdcn_edid.h` (DTD, CTA blocks, range descriptor; header-only, used by the accelerant, the kernel dev commands and the tests); EDID fixture `docs/trace/p2b-edid.txt`; scanout slots, 64 MiB mapping, black fill, test pattern; backend repeatable `set_mode` (2.4); `rdcn_modeset` (2.3) with verify, auto-revert, DEAD, `frame_buffer_update`; poller re-latch; settings of 2.8; dev commands `validate`, `plan-modeset`, `modeset <mode> <s>` with the dead-man thread; state-machine selftest with a fake backend; `check_build.sh` accelerant-symbol gate | `-Werror` build, `check_build.sh`, `license_gate.sh`, `selftest` pass (new cases: list builder on the **Kiwi EDID fixture** gives the EDID mode plus the table filtered as 2.1 says; slot ping-pong; revert and DEAD paths with failures injected at every step; `B_BUSY` on a second caller); undefined kernel symbols new: `frame_buffer_update` only; **no GPU write at load** | A | L | none | ~900 |
| **P2b.1** `plan-modeset` (dry) | boot, the P2a bring-up (real adopt commit, 665 writes as in 5d), `validate` of the 16 candidates plus negatives (2560x1440, 1920x1200, 1920x1080 at 75 Hz, 170 MHz), then **three dry modesets under `GATE_PLAN`** (every write dropped and recorded; DMUB commands and SMU messages recorded): (a) native timing again, (b) 1920x1080 at 148.5 MHz (2200x1125, the CEA timing), (c) 1280x720 in slot A, (d) back to native on the GOP surface. The desktop stays on `framebuffer.accelerant` | `docs/trace/p2b1-plan.txt` committed; `validate` table (accepted/refused with the DC status); the plan names every register class, every DMUB command and every SMU message of a modeset; **`enable_accelerated_mode` not called, `power_down_all_hw_blocks` not called** (V 1.2 predicts); DC picked OTG0/HUBP0/DIG1/UNIPHYB (else R5 stops the plan); hard-deny set changes listed and reviewed with the user | U (run), A (review) | M (bring-up writes are real, the modesets are dropped) | reboot | ~60 (the command is in P2b.0) |
| **P2b.1b** freeze the gate | `GATE_MODESET` tables from the review (2.5); replay tool on the host | replay of the recorded sequences: 0 refused; mutated copies refused (list in 2.5); size gates unchanged | A | L | none | ~260 (160 gate + 100 replay) |
| **P2b.2** first real full modeset: native timing, same surface | `modeset native 30` after the bring-up; dead-man 30 s (a no-op revert target here); desktop live on `framebuffer.accelerant` (GOP surface, same timing: the picture returns by itself). The user **times the blank** | sink re-lights, desktop back; blank duration recorded; log: `enable_stream_timing` 1 call, `enable_accelerated_mode` 0; verify PASS (OTG0 timing equals, frame rate 60 +- 2, DIG1 BE on, HPD1 1, underflow 0) for 30 s; 0 refused, 0 hard-deny; scanout checks as P2a; **one warm reboot afterwards shows the firmware/boot menu and the desktop normally** (R2). **Stop rule:** if it does not light, stop and report; no automatic golden-init retry (decision 4) | U | **H** (SET_PIXEL_CLOCK and transmitter DMUB commands on the PHY, never run; the whole link relights) | reboot (ssh) or power cycle | ~40 (fixes found) |
| **P2b.3** other timing, same geometry | `modeset 1920x1080@60-cea 30` (148.5 MHz, same surface), then back to native by the dead-man | lit at the new timing: frame rate 60 +- 2 and poller period within 0.3 ms of 16 667 us (148.5 MHz at 2200x1125 is exactly 60.000 Hz); PLL/clock change worked; return to native by the dead-man lit and verified; underflow 0; user: blank times, no flicker | U | M-H (new pixel clock through DMUB) | reboot | ~0-30 |
| **P2b.4** other geometry, own slot, failures | per mode, its own boot or in one run: `modeset 1280x720 30`, `1024x768`, `800x600`, `640x480` (increasing risk: sink acceptance unknown), a test pattern in the slot (colour bars, a border box 4 px from every edge, a 1 px grid) so geometry, centring and scaling are judged by eye; then the failure tests: `modeset 2560x1440` (refused by validate, **no blank**), `fail_at modeset` (DC refuses, display untouched), `fail_at modeset-verify` (auto-revert to native after the blank), and a slot ping-pong A -> B -> A | each mode lit with the right pattern or the user reports "out of range" (then the list excludes it for this sink: `standard` gets a settable deny entry, decision 1); verify PASS for 30 s per lit mode; every return to native (dead-man) verified and visible; refusals leave the picture untouched; auto-revert shows native again; trace per modeset about 500-700 writes, 0 refused | U | M-H | dead-man, reboot | ~80 |
| **P2b.5** accelerant and app_server | `radeon_dcn.accelerant` 2.7 (list, set, limits, offset, clone fb), ioctls `RDCN_VALIDATE_MODE` / `RDCN_SET_MODE`, shared tail, `modes standard` for the test. Test matrix, user at the monitor: **(a)** Screen preferences lists the modes; change to 1280x720, **Keep**; **(b)** change to 1024x768, **Undo**; **(c)** change, do nothing: the 12 s timeout reverts; **(d)** each listed mode and back to native; **(e)** `kill` the app_server team in a non-native mode: restart, no second bring-up, mode kept; **(f)** reboot with the non-native mode saved: desktop in that mode after one blank; **(g)** reboot with the fail-safe toggle and a saved non-native mode: desktop up on `framebuffer` (I: the saved mode falls back); **(h)** `screenmode` from ssh sets and returns; **(i)** `fail_at modeset-verify` through Screen preferences: error alert, native desktop | all of (a)-(i) pass; no KDL; app_server survives every change (windows repaint, WebPositive and a video still run); `retrace` pacing resumes after each change (syslog `paced by the vertical retrace` once, poller windows ok); the preferred-mode logic selects the native mode at a fresh start; a restored unlisted mode is either set or refused cleanly | U | M-H | settings `modes edid` or `native_only`; fail-safe toggle; reboot | ~270 (170 accelerant + 100 ioctl/shared) |
| **P2b.6** soak, boots, packaging, exit | 30 min on a non-native mode and 30 min on native under the P2a.6 load (16 `yes` + 4 `dd`, plus a memory-bandwidth hog this time); a `screenmode` loop switching 4 modes 50 times from ssh with the user watching the first and last 10 switches (checks DC object release: stream and plane counts do not grow, `dump`); 3 cold boots with a saved non-native mode; fail-safe boot; package 0.2.0 built and installed; default `modes standard` | **P2b exit:** underflow 0 in every poller window (new mode periods within +-0.3 ms), 0 refused writes, no KDL, no visible artefact (gradient strip and a video this time, closing P2a 5f's open terms), DC object counts flat over the loop, all of P2b.5 repeated once from the package | U | M | package remove, `modes edid`, reboot | ~60 (recipe, version) |
| **P2b.7** (optional, after the exit) DPMS ON/OFF | `set_dpms` per 2.4; accelerant `dpms_capabilities`/`dpms_mode`/`set_dpms_mode` over `VESA_GET/SET_DPMS_MODE`; `B_DPMS` in the mode flags | the screen blanker (or `BScreen::SetDPMS`) turns the monitor off and on 20 times: the picture returns, verify PASS, no KDL; wake blank time recorded | U | M (relight, same machinery) | `B_DPMS` flag off, reboot | ~120 |

Risk labels as in P2a: L no write or only proven writes; M proven writes in a new setting; H first time on this path.

## 5. Risks and open questions

| Risk | Level | Mitigation |
|---|---|---|
| R1 first real full modeset: DMUB SET_PIXEL_CLOCK and transmitter commands never reached the PHY (V 1.2); a failed relight leaves a black screen | **H** | P2b.1 dry plan, exact DMUB allowlist, P2b.2 on the native timing first (same electrical result), user watching, ssh up, stop rule |
| R2 a warm reboot after a PHY/PLL reprogram may not re-light the GOP (every earlier stage left clocks and PHY as the firmware programmed them) | M | P2b.2 ends with a warm reboot check; if it fails, every later stage needs a power cycle (cost, not danger) |
| R3 a refused DMUB command or write mid-sequence leaves DC waiting and the hardware half-programmed (P2a 5c: DC runs to the end, 2.33 s, 3 DMCUB errors) | M-H | gate built from the dry plan and replayed offline; abort -> auto-revert -> DEAD |
| R4 SMU message outside the allowlist band (clock bounds) | M | bounds are hardware limits (2.5), not mode values; messages recorded in P2b.1 |
| R5 DC selects a different OTG/HUBP/DIG than 0/1/UNIPHYB for the new stream (the gate, sampler, poller and verify hard-code OTG0/HUBP0/DIG1) | M | P2b.1 records the pipe choice; verify fails -> revert; if the dry plan already shows a different pipe, stop and generalise (decision, not a patch) |
| R6 the sink does not accept non-EDID timings (no range limits; the EDID declares one mode) | L-M | the stages try them one at a time, Undo/dead-man, a per-sink deny list in the table; `modes edid` default until proven |
| R7 underflow at lower or higher clocks (watermarks from DML per mode; knobs `disable_stutter`, `disable_z10`, `MPC_SPLIT_AVOID` only validated at 1080p) | M | poller and sampler flags in every stage; soak per mode in P2b.6 |
| R8 a saved bad mode at boot (V: stored before Keep); the initial switch then tries every listed mode, each a possible modeset and revert | M | L6; `SET` fails fast on validation (no blank) so the fallback walk costs hardware time only for real hardware failures |
| R9 app_server draws into a pointer that is no longer the front buffer during the switch | L | the old slot stays mapped and intact (ping-pong); app_server holds its write lock across `SetMode` (V `Desktop.cpp:780-845`, `AccelerantHWInterface.cpp:548`) |
| R10 DC object leaks per modeset (streams, plane states, the old context) and trace ring wrap (65 536 entries, 500-700 writes per modeset) | L-M | release rule 2.4; the 50-switch loop with `dump` counts; the gate report counts per stage, not from the ring |
| R11 revert fails: no picture, state DEAD | L-M | ssh `shutdown -r`, power button; reboot is free; nothing is on disk |
| R12 the poller's `next_wake` assumption (period within 200 us of nominal) at 50-85 Hz modes and the counter restart | L | per-mode nominal; selftest for 50-85 Hz; per-window verdict as today |
| R13 `frame_buffer_update` with our kernel pointer is wrong after a later mode change or unmapped | L | the 64 MiB kernel area lives until reboot; the call is repeated after every success |
| R14 the 64 MiB WC mapping and a 64 MiB clone in app_server cost memory or fail | L | BAR0 is 256 MiB (V); P1d mapped 64 MiB (V); the clone is a mapping, not a copy (I); `INIT_ACCELERANT` failure falls back (V) |
| R15 the EDID fixture and the curated table are copied from sources with their own terms | L | numbers from VESA/CEA timings as listed in Haiku's MIT table (V header of `create_display_modes.cpp`); `license_gate.sh` covers `include/` and `src/` |

Not solved by P2b (by design): hardware cursor, DPMS states beyond ON/OFF, HDMI-mode signalling and audio, 16/15/8 bpp, extra refresh rates, page flipping, hotplug and sink swap, suspend, multi-monitor, vblank IRQ, unload.

## 6. Decisions needed from the user

1. **Mode list default.** Recommended: `standard` (EDID timing plus the curated, DC-validated set) once P2b.5 passes, `edid` until then and always available as a setting. The sink declares one mode only, so `edid` means no resolution change on this box. Alternative: ship `edid` only (P2b then cannot meet "Screen preferences changes resolution").
2. **Native surface.** Recommended: native timing keeps scanning the GOP surface, other modes use two 26 MiB slots. Alternative: copy native into a slot too (uniform, but loses the fail-safe/KDL story and adds a copy).
3. **Mode persistence at boot.** Recommended: honour the saved mode (as every Haiku driver); nets are the fail-safe toggle, `modes edid`, `native_only`, ssh. Alternative: force native at every boot until the user applies a mode again (safe, annoying).
4. **First H stage.** Accept P2b.2 (real full modeset at the native timing, visible blank of unknown length, never-run DMUB commands on the PHY, possible need for a power cycle after it). Recommended: yes, with the stop rule "no automatic golden-init retry; stop and report". Alternative: also authorise one golden-init retry (P1d section 4 decision rule) in a second boot.
5. **New runtime gate.** `GATE_MODESET` reopens narrow DC writes at runtime (P2a closed the gate after bring-up). Recommended: yes, built from the dry plan and replay-checked. Alternative: no runtime writes, which means no mode setting.
6. **Signalling.** Stay DVI-mode (<= 165 MHz, no audio) in P2b. Recommended: yes. HDMI mode (audio, up to 300 MHz) as a separate later stage.
7. **Watchdog.** Accept no unconfirmed-mode watchdog in the graphics path (Screen preferences' 12 s Undo is the net). Recommended: yes. Alternative: none exists that cannot revert good modes.
8. **DPMS.** Recommended: P2b.7, optional, after the exit. Alternative: defer to P3.
9. **Hardware cursor.** Recommended: defer to P2c (needs its own runtime gate class and a per-move cost decision).
10. **Clone frame buffer.** Recommended: include (about 15 lines, untested for lack of a client). Alternative: defer to first need.
11. **Where the mode list is built.** Recommended: accelerant (user space; the kernel validates every explicit timing and re-checks limits). Alternative: kernel builds and publishes the list (one place, but an EDID parser in the kernel).
12. **Refresh rates.** One entry per resolution at about 60 Hz. Recommended: yes for P2b; more later.
13. **Exit bar.** P2b.6 as written (30 min per class under load, 50-switch loop, gradient strip and video). Confirm, or ask for a longer unattended soak.

## 7. What could not be verified

- **The sink's acceptance of any timing but its native one.** The EDID has no range limits and no other timings; only the user-watched stages answer it.
- **The EDID raw bytes are not in this repo.** They were read from the P1c.3 detect report of an earlier session (a scratch file, not committed); `docs/trace/*.txt` hold only the decoded preferred timing. The decode in 1.1 is mine (hand-decoded, field meanings per the EDID 1.3 and CTA-861 layouts, not run through a tool); P2b.0 commits the bytes.
- **Whether a second DC commit from the adopted state takes the ordinary modeset path on this hardware.** By code yes (`dc.c:2323`, ACC_MODE 1 after the first commit, flag cleared at the plane add); never run. The P1d.1 `plan-full` dry run predates the adopted state and is not a prediction for it.
- **DMUB command parameters for SET_PIXEL_CLOCK and transmitter control** (only STREAM_SETUP was recorded for real; the dry plan-full list is not committed). P2b.1 records them.
- **Blank duration and sink re-lock time** (0.5-3 s is a guess).
- **Warm-reboot recovery after a PHY/PLL reprogram** (R2).
- **DC's choice of pipe for the second stream** (R5), and whether `commit_minimal_transition_state` is inserted (`dc.c:2630-2633`) for a pipe-topology change at these modes.
- **Whether a failed `dc_commit_state_no_check` leaves `dc->current_state` consistent** enough for the revert's `dc_commit_streams`; the DEAD state is the fallback.
- **The `dc_stream_state.dpms_off` path for DPMS** and the DPMS wake behaviour (P2b.7).
- **`frame_buffer_update` from a driver after app_server's own `_kern_frame_buffer_update`** (rejected for user addresses by code, V, so no conflict is expected).
- **Haiku source versions.** The Renku working branch (HEAD 71197daf57) was read, not the public tree or the box's binaries; the box app_server is assumed to match (as P2a R9). The Screen preferences countdown, `SetMode`, `Desktop::SetScreenMode` and `create_display_modes` lines were read in that branch.
- **Clone frame-buffer behaviour** for a second team (no client to test).
- The size estimate: 1.6k lines is an estimate; the P2a overshoot (poller 3x) shows the verify, revert and gate code are the likely overruns.
