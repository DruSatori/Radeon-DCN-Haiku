# AMDGPU P2b plan: real mode setting (EDID mode list, full modeset through DC, dark-link-first ladder, safety net) on the Radeon 780M (DCN 3.1.4)

Marks: **V** = verified (source line, command output, or hardware result). **I** = inference.
Paths: `ours` = this repo (`p1c-dc` @ 83c4c63, code unchanged since 140721c). `Haiku` = the Renku/Haiku tree in WSL `~/renku/Source` (working branch HEAD 71197daf57, read 2026-11-21; app_server, Screen preferences, stock accelerants) and the box-synced sysroot headers (`tools/sync_haiku_sysroot.sh`, `~/haiku-sysroot/headers/os/add-ons/graphics/Accelerant.h`, `.../private/graphics/vesa/vesa_info.h`). `upstream` = `upstream/linux/drivers/gpu/drm/amd/display/` (Linux 7.4-rc3). `box` = `ssh haiku780`. `twosink log` = the two-boot driver log of 2026-11-22 (agent scratchpad `p2b_twosink_boot.txt`, 701 lines, boot 1 = lines 1-351, boot 2 = lines 352-701; not in the repo, P2b.0 commits an excerpt as `docs/trace/p2b-twosink.txt`).
Inputs: `AMDGPU-PORT-SCOPE.md` (P2 row, section 4), `AMDGPU-P2A-PLAN.md` (2.4, 3.2, 3.3, 5f, 6, 7), `AMDGPU-P1D-PLAN.md` (2, 4, 6, 7.1, 8 P1d.6, 8a "plan-full"), `include/dcn_backend.h`, `backend/dc/dc_backend.c`, `src/kernel/{host,trace,scanout}.c`, `src/accelerant/accelerant.c`, the P1c.3 detect report (old EDID), the twosink log.
Status (2026-11-22): **planned, nothing built; revision 2 for the new hardware.** The 13 decisions of revision 1 were approved by the user on 2026-11-22 with the recommendations given there; section 6 records that and re-checks each against the new hardware (three need re-confirmation). Start state: P2a done (5f) with one regression found on the new hardware (1.2): app_server runs on the GOP-lit 1920x1080@60 pipe that DC adopted (variant S), `radeon_dcn.accelerant` 0.1.0-2, retrace pacing by a read-only poller, a one-entry mode list, `SET_DISPLAY_MODE` accepting only the live mode, write gate `GATE_CLOSED` after bring-up.

What changed since revision 1 (hardware, 2026-11-22): the Kiwi (a Cytrence Kiwi HDMI capture device, UVC on the dev PC) now reports a different EDID, and a **real monitor, Samsung C27F591, is on link 0 / DIG0 (the primary HDMI port) and is the one the GOP lights**. The Kiwi is on link 1 and is dark. This (a) makes a real EDID mode list possible, (b) exposes a **P2a regression at 148.5 MHz** and several DIG1/link-1 hard-codes, and (c) offers a safer ladder: do the first real full modesets on the dark link 1, watched through the capture device, before touching the lit monitor.

## 0. Summary and recommendations

| Question | Recommendation | Section |
|---|---|---|
| What the sinks offer | **Samsung C27F591 (link 0, lit):** EDID 1.3 with 8 established timings, 6 standard timings, DTD 1920x1080@60 (148.5 MHz, 2200x1125), a **range descriptor (50-72 Hz, 30-81 kHz, 170 MHz)**, CTA rev 3 with VICs 16 (native), 4, 31, 19, 3, 18, four extension DTDs, HDMI max TMDS 170 MHz. **Kiwi-Default0 (link 1, dark):** synthetic capture-device EDID: 1920x1080@60 DTD (148.5 MHz), 3 established, 2 standard timings, range 24-85 Hz / 30-100 kHz / 300 MHz, VICs 16, 31, 34, 33, 32, 4, 19, 62, 61, 60, 5, 20. A real list from EDID is now possible: **17 modes on the Samsung** | 1.1, 2.1 |
| P2a regression | `trace.c:330-331` hard-codes the DMUB STREAM_SETUP engine (DIG1) and pixel clock (142.38 MHz). At 148.5 MHz the gate **refuses 3 DMUB commands in both boots**; each costs about 0.5 s of DC timeout (bring-up 2.25 s, was 0.70 s); the verdict stays UP because the report ignores DMUB refusals. The refused commands also leave the DMUB inbox write pointer ahead of the hardware's. **Fix first (P2b.0, verified P2b.1)**: derive engine and clock from the adopted link; other link-1 hard-codes listed in 1.2 | 1.2, 2.5 |
| Risk ladder | **Dark link first.** The first real full modesets go to link 1 (Kiwi, a second stream on OTG1/HUBP1, DIG1, UNIPHY B), checked by the capture device and by DC/OTG state, with the lit Samsung desktop as the control. Rollback is stream-off of the dark head. Only after that the primary link 0: retime, other timing, other geometry | 2.10, 4 |
| Signalling | Stay **DVI-mode TMDS** on both heads (as P1d/P2a): no infoframes, no audio, RGB 8 bpc, 25-165 MHz (V, DC enforces) | 2.1 |
| Scanout memory | Native timing on the lit head keeps the **GOP surface** (VRAM 0). Other timings use buffers in [8, 64) MiB: **three 16 MiB slots** (head 0 ping-pong A/B, head 1) at VRAM 8, 24, 40 MiB and an 8 MiB reserve at 56 (cursor, P2c). The kernel maps VRAM [0, 64) MiB write-combined once | 2.2 |
| Modeset | One kernel orchestrator per head: validate (no write) -> clear slot -> open **`GATE_MODESET` scoped to that head** -> backend `set_mode` (new stream, plane add, no CRC) -> close gate -> verify -> publish. After the P2a commit `is_accelerated_mode` is 1, so DC takes its ordinary modeset path (V `dc.c:2323`) | 2.3 |
| Why a new gate | The P2a gate cannot be reused (V, 1.2). `GATE_MODESET` has two scopes: **dark head** (open: OTG1/HUBP1/DIG1/UNIPHYB; the lit head's registers keep P2a's same-value/trigger rules, retargeted to the adopted DIG) and **lit head** (open: OTG0/HUBP0/the adopted DIG and PHY). Built from dry plans, replayed offline | 2.5 |
| Safety net | validate before any write; DC refuses before programming; post-modeset verify and **auto-revert** (lit: to native; dark: stream-off); DEAD state; **Screen preferences' 12 s Undo (V)**; dev-command dead-man thread; fail-safe toggle, `modes native` and `disabled` settings, ssh reboot. No unconfirmed-mode watchdog in the graphics path | 2.6 |
| Accelerant | Single head (the adopted link). EDID parse, mode list, limits in the accelerant (user space, unit-tested off-box on **three EDID fixtures**); kernel validates and sets explicit timings | 2.7 |
| Multi-monitor pulled into P2b | per-head backend state (2 heads), two-stream commit, per-head gate scope and verify, a surface slot for head 1, stream removal. **app_server stays single-head** (primary link 0); the dark head is driver-internal plus dev commands. Everything else is P3 | 2.10 |
| Capture tooling | **Installed** (ffmpeg via winget, approved 2026-11-22, decision 14). The Kiwi is a DirectShow video device with MJPEG modes 640x480, 720x480, 720x576, 800x600, 1024x768, 1280x720, 1280x960 at 10-60 fps (V, orchestrator probe). A dark link grabs as a uniform near-black frame (about 0x07), so "no signal" is a black frame, not an error | 2.10, 6 |
| P1e/P1f/P3 | Not required (2.9): modeset is polled; the lists are frozen at bring-up; no unload | 2.9 |
| Plan | P2b.0 .. P2b.10 (+ P2b.11 optional), about 2.1k new lines (range 1.8-2.8k) | 4 |

## 1. Facts at the start

### 1.1 What the sinks offer (V from the raw bytes in the twosink log, `detect: link N edid 000..0e0`; field meanings are the standard EDID 1.3 / CTA-861 layouts, I; decoded by script and by hand; serial numbers deliberately left out)

**Link 0, lit by the GOP: Samsung C27F591** (mfr 0x2d4c, product 0x0d37, week 32 of 2017; `detect: link 0 ... signal DVI ... hdmi 0`: the HDMI sink is driven as DVI by `hdmi_mode` off, V).

| Item | Decoded value |
|---|---|
| Blocks | 2 (base + CTA-861 tag 0x02), both checksums ok (V log) |
| Base | EDID 1.3, digital, 60 x 34 cm, feature 0x2a |
| Established timings (bytes b3 8c 00) | 720x400@70, 640x480@60, 640x480@67, 800x600@56, 800x600@60, 800x600@72, 1024x768@60, 1024x768@70 |
| Standard timings | 1280x720, 1280x800, 1280x1024, 1440x900, 1600x900, 1680x1050, all at 60 Hz |
| DTD 1 (preferred) | 1920x1080, 148 500 kHz, 2200x1125, hfp 88, hsw 44, vfp 4, vsw 5, H+ V+, 598 x 336 mm. **Equals the live GOP timing** (V: `adopt: 1920x1080 148500 kHz`, hsync 2008-2052 +, vsync 1084-1089 +, conn 0) |
| Range descriptor (0xfd) | vertical **50-72 Hz**, horizontal **30-81 kHz**, max pixel clock **170 MHz** |
| Names | `C27F591`, plus a serial-number string (omitted) |
| CTA extension | rev 3, flags 0xf1 (underscan, basic audio, YCbCr 4:4:4/4:2:2, 1 native). **VDB: VIC 16 (1080p60, native), 4 (720p60), 31 (1080p50), 19 (720p50), 3 (480p60 16:9), 18 (576p50 16:9)**; audio LPCM 2 ch; speaker allocation; HDMI VSDB, **max TMDS 170 MHz** (byte 0x22 x 5 MHz). **Four extension DTDs:** 1280x720@50 (74.25 MHz, 1980x750), 720x576@50 (27 MHz, 864x625), 720x480@59.94 (27 MHz, 858x525), 1280x720@60 (74.25 MHz, 1650x750); all progressive |
| Endorsed modes (union, progressive) | 720x400@70, 640x480@60/67, 800x600@56/60/72, 1024x768@60/70, 1280x720@60/50, 1280x800@60, 1280x1024@60, 1440x900@60, 1600x900@60, 1680x1050@60, 1920x1080@60/50, 720x576@50, 720x480@59.94: 19 modes, 13 resolutions. All are inside the range descriptor (my arithmetic: 31-81 kHz, 50-72 Hz) |
| Buildable with the shared table (2.1) | **17**: 720x400@70 and 640x480@67 have no entry in Haiku's table (it has 640x400@70 and no 67 Hz timing) and are dropped rather than computed |

**Link 1, dark: "Kiwi-Default0"** (mfr 0x340f, product 0x8520, week 1 of 2024), read in both boots of the twosink log. A **capture device's synthetic EDID, not a real monitor's**. It changed between 2026-11-21 and 2026-11-22: before it was "Kiwi-1920A", product 0x852a, one timing at 142.38 MHz (V, P1c.3 report).

| Item | Decoded value |
|---|---|
| Base | EDID 1.3, 70 x 39 cm, feature 0x02 |
| Established (21 08 00) | 640x480@60, 800x600@60, 1024x768@60 |
| Standard | 1920x1080@60, 1280x720@60, then six entries `0100` (not the unused marker `0101`; they decode as 256x160, and Haiku's builder ignores `h_size <= 256`, V `create_display_modes.cpp:223`) |
| DTD 1 | 1920x1080, 148 500 kHz, 2200x1125, H+ V+ (flags 0x1e); the CTA extension DTD repeats it with **H- V-** (flags 0x18): the EDID contradicts itself on sync polarity |
| Range descriptor | **24-85 Hz, 30-100 kHz, 300 MHz** |
| CTA | rev 3, flags 0x71; VDB VICs 16, 31, 34, 33, 32, 4, 19, 62, 61, 60, 5, 20 (1080p60/50/30/25/24, 720p60/50/30/25/24, 1080i60/50); VSDB max TMDS 300 MHz |
| Use | a **test vector with many timings** (24-60 Hz, 640x480 to 1080p), accepted or not by the capture hardware, not by a person |

Both boots detect both links: in boot 2 link 0 sink yes (32 ms), link 1 sink yes (32 ms), links 2 and 3 none (V twosink log lines 487-517), so DC has a `local_sink` for the dark link and can build a stream for it. In boot 2 **DIG0 is enabled (FE source OTG 0, BE mode DVI), DIG1..4 are off; HUBP1-3 are blanked and only OTG0 has `master_en`** (V log lines 360-363, 378-382). In boot 1 it is DIG1 that is enabled (line 27) with the Kiwi lit at 148.5 MHz, conn 1. VBIOS paths: link 0 = HDMI-A enum 3, encoder 0x211e; link 1 = HDMI-A enum 4, encoder 0x221e (V `probe`, log).

Stock Haiku on these EDIDs: `hasRanges` is true so the stock builder filters its base list by range, **but its horizontal-frequency test is wrong**: it computes `h_total x vertical_frequency / 1000` instead of pixel clock / `h_total` (V `create_display_modes.cpp:304-307`; 1280x720@60 comes out as 99 kHz instead of 45 kHz). P2b's builder computes it properly.

### 1.2 What the code does today (V)

| Item | Evidence | P2b consequence |
|---|---|---|
| **148.5 MHz regression.** The GATE_COMMIT DMUB allowlist accepts exactly one STREAM_SETUP: `c[1] == 0x04020f01` (engine DIG1, action 0x0f, DVI, 4 lanes) and `c[2] == 0x0000379e` (142 380 kHz in 10 kHz units) | `trace.c:330-331` | The adopted GOP timing is now 148 500 kHz (word `0x00003a02`) on **either** link. Boot 1 (Kiwi on link 1): `04020f01 00003a02` REFUSED. Boot 2 (Samsung on link 0): `04020f00 00003a02` REFUSED (engine 0) (V log lines 171, 535). So even at the old 142.38 MHz, a lit link 0 would have failed on the engine byte |
| The two later refusals (CLK_MGR NOTIFY_CLOCKS, type 73, `0002533c 000247a3 00030d40 000029b1`) are a **veto cascade**, not a content failure: `host_dmub_cmd` sets `sDmubVeto` on the first refusal and `ok = !sDmubVeto && ...` refuses everything after it for the stage | `trace.c:330-332`; log lines 186, 193, 550, 557 | The same words are in range: 152 380 / 149 411 / 200 000 / 10 673 kHz give 153 / 150 / 200 / 11 MHz, inside `kSmuPlane` (146-600, 144-600, 200-800, 11-400); the deep-sleep value sits **on** its lower bound (11) |
| Cost and verdict | bring-up **UP after 2 222 324 us (boot 1) and 2 252 668 us (boot 2), writes done 662 / 759, refused 3** (P2a: 0.70 s, refused 0); `set_mode` 1 568 142 us in boot 1 (was 45-55 ms); `dc_commit_streams` 0.51 s and plane add 0.53 s (boot 2); 3 x `DMCUB error - collecting diagnostic data`. The poller still passes (60.000 fps, missed 0, underflow 0, CPU 0.37 %) and the picture is steady | log lines 198, 334, 691, 540, 554 |
| **Why the verdict stays UP:** `bringup_commit` fails only when `trace_commit_report` returns false, and that returns `n[C_REFUSED]==0 && n[C_HARD]==0 && n[C_SMU]==0 && !sCommitAbort`. A refused DMUB command is counted in `sDmubRefused` (printed) but is in none of those: the WPTR write is classed `C_DMUB` when the report replays it, and the live veto is not an abort | `trace.c:478-479, 494, 723-731`; `host.c:1645` | **Open question:** is UP-with-refused-DMUB acceptable? See decision 15 |
| **Inbox desync.** The refused publishes are `[0x0da58] 0x200 -> 0x240`, `0x280`, `0x2c0` (hardware WPTR stays 0x200 while DC's software pointer advanced to 0x2c0). The gate's own comment says a refused command "would run with the next publish" | log lines 211, 243, 322; `trace.c:310` | I: the **first later publish (any P2b modeset) would make the DMCUB execute the three stale commands first**. P2a never publishes again, so it never showed. For P2b a bring-up with a refused DMUB command is unsafe for modesets |
| `commit_class`: a changed register inside the former deny list is HARD (aborts) unless it is the DIG1 FE stereosync bit, in a small budget, or (after the plane stage) in the plane budget | `trace.c:243-277`; hard-deny `:82-97` | every OTG0 timing write of a lit-head modeset is HARD |
| SMU plane allowlist bounds are the 1080p142.38 DML requirement as **lower** bounds ("may repeat but never lower") | `trace.c:196-207` | a smaller mode needs lower clocks and is refused; bounds become hardware limits (and, for a dark head, "never below the lit head's current value") |
| HUBP0 address writes must have a low dword in [8, 64) MiB; same-value writes pass first | `trace.c:271-272` | a switch **back to the GOP surface** is REFUSED today |
| `scanout_valid` accepts [8, 64) MiB surfaces and exactly the adopted GOP surface | `scanout.c:275-289` | policy exists; only the slot layout changes |
| `set_mode` allows one commit per boot (`B_BUSY` otherwise) and keeps one stream and one plane in the backend (`b->stream`, `b->plane`) | `dc_backend.c:825-828, 866, 875` | rework to per-head state (2.4) |
| `dc_commit_streams` returns early when the stream list equals the current one by pointer; it passes each stream's existing planes through `dc_stream_get_status`; it validates before programming | `dc.c:1855-1872, 2568-2624` | a new `dc_stream_state` for every modeset; a two-stream commit lists the unchanged lit stream first; a rejected mode leaves hardware and DC state unchanged |
| The first commit set ACC_MODE (`is_accelerated_mode` 1: log lines 176, 540); `dc_commit_state_no_check` runs `enable_accelerated_mode` only when it is 0 | `dc.c:2323-2329` | later commits take DC's ordinary modeset path, not the P1d.1 `plan-full` path (V 8a: `power_down_all_hw_blocks`, 486 dropped writes, never run for real) |
| On DCN 3.1.4 pixel clock and PHY are programmed by **DMUB VBIOS commands** invisible to the register trace (SET_PIXEL_CLOCK, STREAM_SETUP, transmitter control); only STREAM_SETUP was ever sent for real | P1d 8a; P1C 8.2 | the DMUB allowlist is the real gate of a modeset |
| New-stream pipe choice: reuse the OTG made free by a removed stream first, else a free pipe not used in the current state; `tg = timing_generators[pipe_idx]`. A stream added beside a live one gets a free pipe, expected **pipe 1 = OTG1/HUBP1/OPP1/DPP1** (I: lowest index). Stream encoder = the one matching the link's preferred engine (link 1: DIGB, V P1d 2.1). DC reports the OTG it used in `stream->out.otg_offset` after the commit | `dc_resource.c:4268-4312`; `dc.c:2640-2644` | the pipe is checked, not assumed (R5) |
| Clock source: DVI/HDMI streams share an in-use PLL when the timing matches, otherwise take the first free PLL | `dc_resource.c:5530-5568, 776-790` | a dark stream at the lit head's timing may share, or DC may think the GOP's PLL is free: the DMUB SET_PIXEL_CLOCK parameters are checked in the dry plan (R16) |
| Register strides (bytes): DIG 0x400 (`dc_backend.c:380-381`, DIG1 BE 0x159c4 = DIG0 + 0x400), HUBP 0x370 and OTG 0x200 (`p1a_gate.h` arrays: HUBP1 address 0x0ee98, OTG1 control 0x14204) | `p1a_gate.h:84-89` | OTG1's block starts about 0x141a8, above the OTG0 deny range (top 0x14184, `trace.c:65`): **OTG1 is already "open"**, and DIG1/UNIPHYB/HPD1 (denied today) are the dark head's own registers |
| Poller reads `sLive.m` once for its nominal period and OTG0 only | `host.c:1903-1904`, `:1886-1890` | re-latch per mode; OTG0 is the lit head in both boots (V log) |
| The kernel frame-buffer area maps only the GOP surface; `VESA_CLONE_FRAME_BUFFER` clones that | `host.c:1581-1586`, `:2122-2130` | map [0, 64) MiB |
| The accelerant: 1 mode, `SET_DISPLAY_MODE` live-only, strict pixel-clock limits, primary-only frame buffer | `accelerant.c:141-145, 164-168, 186-196, 71-85, 177-184` | rewritten (2.7) |
| `vesa_info.h` defines `VESA_SET_DISPLAY_MODE`, `VESA_GET/SET_DPMS_MODE`; `rdcn_control` serves the VESA trio and `RDCN_GET_RETRACE_SEM` | `host.c:2108-2143` | new private ioctls beside them |
| Backend ABI: 19 ops; `crtc` is already a parameter of `set_surface`, `flip_status`, `get_vblank`, `set_cursor`; `set_mode` takes `conn` only; `set_dpms`, `set_cursor(on)` are stubs | `dcn_backend.h:105-107, 141-172`; `dc_backend.c:1001-1005, 1083-1086` | head index = `crtc`; `set_mode(conn)` selects the head from `conn`; no new op for core |

**Other link-1 / DIG1 hard-codes in the P2a path (V file:line)**

| Where | What | Effect on the two boots |
|---|---|---|
| `trace.c:330-331` | DMUB STREAM_SETUP engine 1 and clock 0x379e | the regression above |
| `trace.c:59-72` (`kDeny`), `:82-97` (`kHardDeny`), `:98-102` (`kSameOnly`) | the "lit path" is DIG1, UNIPHYB, DIO_LINKB, HPD1, DCIO_UNIPHY1, DIG1_FORCE_DIG_DISABLE (OTG0/HUBP0/ODM0/DCCG-OTG0 are generic) | **in boot 2 the lit link is DIG0/UNIPHYA/HPD0, which no rule protects**: its writes classify as "open". The seamless-commit assertion is a no-op for the real lit PHY and DIG; the guarded registers are the dark Kiwi's |
| `trace.c:128, 472-476, 710-713` | `DIG1_DIG_FE_CNTL` stereosync class (`C_FE`), `sFePre` | boot 2 counts "DIG1 FE stereosync 0" and "open 77" (boot 1: 1 and 71): the DIG0 FE toggle went through as open |
| `host.c:157-164` | `kSnapRegs` = DIG1 FE/BE/BE_EN and HPD1; `DIG1_FE_STEREOSYNC` | dev samplers only |
| `host.c:1038, 1756` | `rd(0x159c8)` DIG1 BE_EN and `rd(0x14f70)` HPD1 in `sample_lit_path` / `adopt_sampler`; `dark` flag if either is off | dev commands (`adopt`, `plane`, `flips`, `soak`) would report the lit Samsung as dark in boot 2; the graphics path does not use them |
| `trace.c:196-207` | SMU bounds from the 142.38 MHz mode | in range at 148.5 MHz, no margin on deep sleep |
| docs `AMDGPU-P2A-PLAN.md` 2.5 and risk R6, `AMDGPU-P1D-PLAN.md` 1 | "link 1, DIG1, UNIPHY B, conn 1" as facts | historic; valid for the old hardware only |
| `dc_backend.c:432-433`, `host.c:1564` | `conn` = DIG index at load (a shortcut), later matched to the DC link by `link_enc_hw_inst`; `sBootConn == sLive.conn` | works because link index = DIG index on this board (V: conn 1/1 in boot 1, 0/0 in boot 2); now a named assumption |

The generic parts held: `adopt_boot` (DIG scan), `live_timing_matches`, `bringup_adopt`, the scanout gate (OTG0/HUBP0), the poller (OTG0), and the boot-EDID match (V log line 527: "boot EDID = the sink's" for the Samsung).

### 1.3 What app_server and Screen preferences do on a mode change (V, `Haiku`; unchanged from revision 1)

| Step | Evidence |
|---|---|
| Screen preferences' Apply calls `BScreen::SetMode(workspace, mode, makeDefault = true)`, then opens a **"Confirm changes" alert with a 12 s countdown, Undo/Keep; reaching 0 sends Undo, which `Revert()`s to the previous mode with another `SetMode`** | `ScreenWindow.cpp:1425-1470`; `AlertWindow.cpp:32, 44-55`; `ScreenMode.cpp:193, 217-231, 324-333` |
| `Desktop::SetScreenMode` **stores the new mode as the workspace default immediately** when `makeDefault`, before Keep/Undo | `Desktop.cpp:780-845` |
| `AccelerantHWInterface::SetMode`: under the write lock it calls `SET_DISPLAY_MODE`; on failure after the first switch it returns the error (no rollback, `fDisplayMode` unchanged); on success it re-reads `GET_FRAME_BUFFER_CONFIG`, allocates a new back buffer, repaints everything. `_kern_frame_buffer_update` is rejected for user addresses | `AccelerantHWInterface.cpp:548-680`; `frame_buffer_console.cpp:561-572` |
| The initial switch tries the saved mode, then the closest listed mode, then **every** listed mode, then `GET_DISPLAY_MODE`; a restored unlisted mode still reaches `SET_DISPLAY_MODE` (radeon_hd re-checks it) | `AccelerantHWInterface.cpp:522-545, 575-612`; `radeon_hd/mode.cpp:178-200` |
| Preferred mode from the EDID DTDs matched to the list; `PROPOSE_DISPLAY_MODE` absent gives `B_UNSUPPORTED` and Screen preferences does not call it | `AccelerantHWInterface.cpp:790-860` |
| Cursor hooks optional; absent = software cursor | `AccelerantHWInterface.cpp:1226-1345` |
| Stock accelerants keep `frame_buffer_offset` in shared info; pixel-clock limits are "about 48 Hz" low, PLL max high | `intel_extreme/mode.cpp:747-790`; `radeon_hd/mode.cpp:265-310` |
| app_server drives **one card per `HWInterface`**; the accelerant API has no head parameter (multi-monitor in Haiku today is one graphics device per card; `PORT-SCOPE` P3 notes no multi-head design to copy) | `AccelerantHWInterface.cpp` (single `fCardFD`); Accelerant.h (hook set) |

## 2. Design

### 2.1 Mode list

Built in the accelerant at `INIT_ACCELERANT` from the raw EDID in the shared area (2.7), for the **primary head only**. The dev commands build the same list for head 1 (Kiwi) from its EDID. Policy by setting `modes`:

| Setting | List | Use |
|---|---|---|
| `edid` | every progressive timing the EDID endorses (established, standard, DTDs, CTA extension DTDs, CTA VICs), timing from the DTD/VIC when there is one, else from the shared table (the Haiku rule: refresh within 1.2 % of the table entry, V `_AddBaseMode`, `create_display_modes.cpp:405-408`); then the filters below | **proposed default** (decision 1, re-confirm) |
| `standard` | as `edid`, plus one ~60 Hz entry per resolution of the shared table when the EDID has **no range descriptor or endorses one mode only** (the old Kiwi case; stock Haiku adds them always) | rescue for sinks with a poor EDID; `modes standard` forces it |
| `native` | only the preferred timing (= P2a) | rescue (`native_only`) |

Filter, in order: (a) space `B_RGB32` only; (b) progressive only (a timing with the interlace flag is dropped; DC support untried); (c) pixel clock 25-165 MHz (DC rejects DVI-mode streams on an HDMI connector above 165 MHz and any below 25 MHz, V `dcn10_link_encoder.c:565-596`, `signal_types.h:30-32`); (d) the **range descriptor when present** (vertical Hz, horizontal kHz = pixel clock / `h_total`, max clock) and, for the CTA VSDB, max TMDS; (e) h and v display <= the preferred timing; (f) virtual = display size, display start 0; (g) buffer fits a 16 MiB slot (largest listed is about 9 MB); (h) `RDCN_VALIDATE_MODE`: `dc_validate_stream` and the DML run with a plane on a copy of the state, no register write (V `do_validate`, `dc_backend.c:565-620`; about 0.12 ms per run, I from P1d.1). Refused modes are dropped. Dedupe: same size and refresh within 0.1 %, DTD wins. Sort by size then refresh.

Expected list on the Samsung (17): 640x480@60, 720x480@59.94, 720x576@50, 800x600@56/60/72, 1024x768@60/70, 1280x720@50/60, 1280x800@60, 1280x1024@60, 1440x900@60, 1600x900@60, 1680x1050@60, 1920x1080@50/60. The revision-1 rule "one entry per resolution" is dropped for `edid` (it would lose endorsed 50 Hz and 56/72 Hz modes). CTA VICs need a small table (VIC 3, 4, 16, 18, 19, 31 here; the Kiwi adds 32-34, 60-62, 5, 20); on the Samsung only VIC 31 (1080p50, 148.5 MHz, 2640x1125, H+ V+) has no DTD to copy, and the table values are from CTA-861 by memory (I; four of the Samsung's VICs are cross-checked by its own extension DTDs and VIC 16 by its base DTD).

Mode flags: only what is real (`B_PARALLEL_ACCESS`; `B_HARDWARE_CURSOR`, `B_DPMS` only when P2c / P2b.11 land). Signalling stays DVI-mode on both heads (`hdmi_mode` off, P1d 3): it is what the GOP and DC drive today (V), nothing below 165 MHz needs HDMI mode, and both sinks' VSDBs allow it (170 / 300 MHz).

### 2.2 Scanout memory and the GOP handover

| Item | Design |
|---|---|
| Native timing, head 0 | scans the **GOP surface** (VRAM 0, 0x7e9000 B, pitch 7680), accepted by `scanout_valid` as the adopted surface (V) |
| Head 0, other timings | slots A = VRAM [8, 24) MiB and B = [24, 40) MiB, **ping-pong** |
| Head 1 (dark, dev only) | one slot at [40, 56) MiB |
| Reserve | [56, 64) MiB (P2c cursor surface); carve-out at 64 MiB, TMR at 128 MiB (V P1d 1). Slot size 16 MiB (I): holds 2560x1600 at 32 bpp; the largest mode below 165 MHz is about 9 MB. (Revision 1 had two 26 MiB slots; the layout changed only to give head 1 a surface. Decision 2 is unaffected.) |
| Why ping-pong | a **failed** switch leaves app_server believing it is in the old mode (V 1.3: no rollback, no repaint), so the old picture must still be in the old surface when the revert re-lights it |
| Mapping | `map_physical_memory(sFbPhys, 64 MiB, WC)` once at bring-up (today 7.9 MiB); the same area is cloned to app_server; shared info gains `fb_offset`. BAR0 is 256 MiB (V `BAR0 ... size 0x10000000`, log line 3) and P1d mapped 64 MiB (V) |
| Clear | the new slot is filled black (0xff000000, WC writes, I: a few ms for 8 MB) before the commit; the plane ignores alpha (V `dc_backend.c:505`) |
| During a switch | old picture -> black (a commit lights the pipe with **no plane**, V `dc.c:2568-2586`; the backend's second call adds the plane) -> the black slot -> app_server's repaint |
| Handover out of variant S | the GOP surface is never freed, cleared or reused as a slot: it is the native surface and the revert target |
| Kernel console | after each successful lit-head modeset the driver calls `frame_buffer_update(kernel address of the surface, w, h, 32, pitch)` (V: exported, used by the `framebuffer` driver, `framebuffer.cpp:68`; `frame_buffer_console.h:34`) |

### 2.3 The modeset sequence (kernel, one function per head, one mutex)

`rdcn_modeset(head, mode, flags)`; callers: `RDCN_SET_MODE` (app_server, head 0 only), the dev commands (both heads), the auto-revert. DC work runs on the existing worker.

| # | Step | Write? | On failure |
|---|---|---|---|
| 1 | state UP, not DEAD, not DEGRADED (decision 15); mutex | no | `B_BUSY` / `B_NO_INIT` / `B_NOT_ALLOWED` |
| 2 | sanity: totals, sync order, size, display start 0, virtual == display, clock 25-165 MHz, `B_RGB32` | no | `B_BAD_VALUE` |
| 3 | `validate_mode` (DC + DML with plane; for head 1 with both streams in the copy) | no | `B_BAD_VALUE`; **hardware untouched** |
| 4 | live mode already: `B_OK` | no | |
| 5 | pick the surface (head 0: native -> GOP, else the free slot; head 1: its slot); fill black | slot only | `B_IO_ERROR`, hardware untouched |
| 6 | `trace_commit_begin`, `gHost.gate = GATE_MODESET` with the head scope; `set_mode` (new stream; `dc_commit_streams` with the **whole stream list**; `DCN_STAGE_PLANE`; plane add; `dc_post_update_surfaces_to_stream`); gate closed | **yes** | go to 9 |
| 7 | verify (registers, reads): the head's OTG enabled, timing equal to the request, HUBP address = surface and `EARLIEST_INUSE` follows, its DIG BE enabled and fed by that OTG, HPD sense 1, frame counter advancing at the requested rate for 3 frames, underflow 0, gate report clean **including DMUB refusals (now counted)**, `out.otg_offset` as expected, **and for head 1 the lit head's snapshot unchanged** (OTG0 timing and enable, DIG0 FE/BE, HPD0, HUBP0 address, frame rate 60 +- 2) | no | go to 9 |
| 8 | publish: shared info (head 0), poller nominal re-latch, `frame_buffer_update` | no | |
| 9 | **revert, once:** head 0: full modeset to native on the GOP surface (the old picture stays in the old slot). **Head 1: stream-off** (`dc_commit_streams` with the lit stream only), then verify DIG1 BE off, OTG1 off. Return the original error. If the revert fails: head 1 = **stuck** (reported, no more head-1 calls, lit head unaffected: checked by the snapshot); head 0 = **DEAD** (sticky, no DC call, picture unknown, reboot) | yes | stuck / DEAD |

Cost (I): P2a measured 45-55 ms for the seamless commit with plane; the full path adds PLL and PHY DMUB commands and OTG disable/enable; the blank is the sink's re-lock time (unmeasured, I: 0.5-3 s). A refused write makes DC run to the end with timeouts (0.5 s per refused DMUB command, V 1.2), so a failing modeset costs seconds before the revert. Cutting DC short after an abort stays optional (5f item 4).

### 2.4 Backend changes (`dc_backend.c`, about 230 lines, no ABI change)

- **Per-head state**: `struct head { conn, stream, plane, surface, mode }[2]`; `crtc` = head index (V: the ABI already carries `crtc`); `set_mode(conn)` maps `conn` to a head (head 0 = the adopted link, head 1 = the other connected physical link). `flip_status`, `get_vblank`, `set_surface` use the head. The single-stream `b->stream`/`b->plane` become `head[0]`.
- **`do_set_mode`**: ADOPT stays once per boot (head 0, `B_BUSY` after). Non-ADOPT: build a **new stream**, list **all live streams** (unchanged ones by their existing pointer, so DC keeps their OTG, V `dc_resource.c:4268-4280`) plus the new/replaced one, `dc_commit_streams`, then the plane add for the new stream, then release the old plane/stream only after success. Check `stream->out.otg_offset` and log it; head 0 expects 0, head 1 expects 1 (else `B_ERROR` and the step-9 path).
- **Stream-off**: `dc_commit_streams` with the remaining streams and release (also what DPMS OFF needs, P2b.11).
- Keep `p1d_knobs` (stutter and Z10 off, `MPC_SPLIT_AVOID`) and `dither_option = DISABLE`; add nothing else to DC. The hooks wrapper keeps logging; the P2b.4 log must show `enable_accelerated_mode` **not** called and `enable_stream_timing` called once for the new stream.
- `validate_mode` exists (V); it must build the copy with the live streams for head 1.

### 2.5 `GATE_MODESET` (host `trace.c`, about 260 lines, built from the dry plans)

The P2a gate asserts "DC does not touch the lit path" with the lit path hard-coded as DIG1. Two corrections, then the new scope.

**P2a fix (P2b.0, verified P2b.1).** The lit link is recorded at bring-up from `adopt_boot` (DIG index, OTG, PHY, HPD, timing): `trace_commit_begin(lit)` takes it; the deny/same-only/stereosync rules are expressed relative to the **adopted DIG/PHY/HPD** (offsets by stride: DIG 0x400, others from the register headers via `tools/fetch_regs.py`, I for UNIPHY/HPD strides), and the DMUB STREAM_SETUP check becomes `engine == adopted DIG && clock == adopted clock / 10`. The recorded words become test fixtures: `04020f01 0000379e` (old Kiwi, link 1), `04020f01 00003a02` (boot 1), `04020f00 00003a02` (boot 2): each accepted for its own adoption, refused for the others. The SMU bounds stay as in 1.2 for the bring-up commit. The bring-up verdict counts DMUB refusals (decision 15).

**Scope.**

| Part | Dark head (head 1, link 1) | Lit head (head 0) |
|---|---|---|
| Registers: open | OTG1, ODM1, OPP1, HUBP1/HUBPREQ1, DPP1/MPC slice, DIG1 FE/BE, link encoder 1, UNIPHYB, DCCG for OTG1 and PHY B, DIO/HPD1 **reads** | OTG0, ODM0, OPP0, HUBP0/HUBPREQ0, DPP0/MPC, the adopted DIG and PHY, DCCG for OTG0 |
| Registers: protected | **the lit head**: OTG0 timing/enable, HUBP0 (address same-value), the adopted DIG FE/BE/force-disable, the adopted PHY, HPD of the lit link, DCCG OTG0 pixel rate and its PHY clocks; only P2a's classes pass (same value, triggers: `DENTIST_DISPCLK_CNTL` resync, `OTG_MASTER_UPDATE_LOCK`, DOUBLE_BUFFER, `FLIP_CONTROL`, the DIG FE stereosync bit) | HUBP1-3 enable/address, OTG1-3, the other DIGs, other PHYs, HPD (every instance) |
| HUBP address | head's slot (offset in [8, 56) MiB, 4 KiB aligned) | slot, or the GOP surface |
| DMUB | exact forms with parameter checks: `DIGX_ENCODER_CONTROL` (engine = the head's DIG, DVI, 4 lanes, clock = the **requested** mode); transmitter-control commands for the **head's PHY only**; `SET_PIXEL_CLOCK` with a PLL id that is **not the other head's** and a clock inside 25-165 MHz or 0 ("off"); CLK_MGR NOTIFY_CLOCKS inside the SMU band. `ENABLE_DISP_POWER_GATING` (golden init) refused. A refused command vetoes the inbox for the stage (kept) and **counts as a stage failure** | same, with the lit head's engine/PHY |
| SMU | messages 0x04, 0x06, 0x07, 0x08, 0x12, 0x15 as today; parameters bounded by hardware limits (dispclk/dppclk <= 600, dcfclk <= 800, deep sleep <= 400 MHz); **lower bound = the last value the lit head runs at** (monotone up while the lit head scans: the dark head never lowers a shared clock) | lower bound 0 |
| Abort | any refused write, DMUB command or SMU message aborts the stage and runs step 9 | same |
| Closed otherwise | `GATE_CLOSED` between modesets | same |

The lists come from the dry plans (P2b.3: dark head first, then lit head). **Offline replay (P2b.3b):** the recorded dry traces (registers, DMUB words, SMU messages) go through the classifier on the host; expect 0 refused, and refusals for mutated copies (a write to HUBP0 in dark scope, an OTG0 timing write in dark scope, a DMUB clock of 200 MHz, a PLL id of the other head, an SMU dispclk of 900 MHz, a golden-init command, **a DMUB word from the wrong engine**).

### 2.6 Safety nets

| Layer | Catches | Mechanism | Evidence |
|---|---|---|---|
| L0 validate | a mode DC or the link cannot do | steps 2-3, no write | V `do_validate`; DC validates again inside the commit |
| L1 refuse in DC | the same at commit time | `dc_commit_streams` error before `dc_commit_state_no_check` | V `dc.c:2568-2624` |
| L2 verify + revert | the commit "succeeded" but the head is not scanning the mode (wrong OTG, no frames, DIG off, underflow, **a refused DMUB command, a changed lit snapshot**) | step 7 then 9 | design (I) |
| L3 stuck/DEAD | the revert fails too | head 1 stuck (lit head keeps scanning, checked); head 0 DEAD, reboot | design; no automatic recovery of a failed full modeset (V P1d 6.3) |
| L4 user Undo | the mode works but the sink cannot show it | Screen preferences' 12 s countdown, **no click needed** | V `AlertWindow.cpp:44-55` |
| L5 dev dead-man | the same for the dev commands | `modeset <head> <mode> <s>`: a **thread** (DC needs the worker's stack) restores native (head 0) or stream-off (head 1) at the deadline | design; replaces P1d 6.3 |
| L6 boot | a saved bad mode at every boot (V 1.3: stored before Keep) | fail-safe video toggle skips our node (V P2a 5d, 5f); `modes native`/`disabled true` over ssh; the initial switch's fallbacks | V code; settings I until P2b.9 |
| L7 reboot | everything else | nothing is on disk; the firmware re-lights the GOP at power-on | V for P1d stages and P2a; **unproven after a real PHY/PLL reprogram** (R2) |
| L8 dark first | any failure of the first real full modesets | they run on link 1 where the desktop is not (2.10) | design |

Not provided, on purpose: a watchdog for a mode set through the graphics path that nobody confirms (the driver cannot know a person looked; it would revert good modes). Tools that call `BScreen::SetMode` without Undo get no net beyond L2-L7.

### 2.7 Accelerant hooks (P2b; single head)

| Hook | P2b behaviour |
|---|---|
| `INIT_ACCELERANT` | as P2a, plus: clone the 64 MiB frame-buffer area; read raw EDID and limits from the shared area; build the list (2.1) with one `RDCN_VALIDATE_MODE` per candidate (about 40-60 calls, I: milliseconds); any failure returns an error and app_server falls back (V P2a) |
| `ACCELERANT_MODE_COUNT`, `GET_MODE_LIST` | the built list; count fixed for the run |
| `SET_DISPLAY_MODE` | `RDCN_SET_MODE` with the **explicit timing** (a restored or custom mode need not be in the list); the kernel re-validates; live mode: `B_OK`, nothing written |
| `GET_DISPLAY_MODE` | shared `current_mode` (generation-checked) |
| `GET_FRAME_BUFFER_CONFIG` | `frame_buffer = cloned base + fb_offset`, `bytes_per_row` from shared; re-read by app_server after every `SET` (V 1.3) |
| `GET_PIXEL_CLOCK_LIMITS` | low = max(25 000, h_total x v_total x 48 / 1000) kHz, high = min(165 000, the range descriptor's max clock); `B_BAD_VALUE` if low > high or the resolution is not allowed (5f item 2) |
| `GET_EDID_INFO` | as P2a |
| preferred/propose/timing-constraints/monitor-info | omitted (V 1.3) |
| `ACCELERANT_RETRACE_SEMAPHORE` | as P2a; the poller re-latches (2.9) |
| clone | also maps the frame buffer via `VESA_CLONE_FRAME_BUFFER`; offset from shared; **no known client, untested** (5f item 1) |
| DPMS hooks | P2b.11 only |
| cursor hooks | omitted (P2c) |

Shared info: the stock `vesa_shared_info` first, then an `rdcn` tail: version, generation, raw EDID of the primary (256 B) and length, min/max clock and range limits, native timing, `fb_offset`, state (UP / DEGRADED / DEAD), the reverted flag. Only the kernel writes it. Head 1 is **not** in the shared info.

### 2.8 Settings (V mechanism P2a)

`modes edid|standard|native` (default `edid` after P2b.9; `native` until then), `fail_at modeset`, `fail_at modeset-verify`, and the head-1 forms `fail_at modeset1`, `fail_at modeset1-verify`, `native_only true`, existing `disabled`, `stop_after`, `framebuffer_accelerant`.

### 2.9 Dependencies on P1e, P1f, P3

| Item | P2b | Why |
|---|---|---|
| P1e vblank IRQ | **avoided** | waits are DC `REG_WAIT` polling; pacing stays the poller (nominal re-latch per mode, stats reset, counter freeze/restart tolerated: the poller already falls to 10 ms polls when the counter stalls, V `host.c:1919`). The dark head's rate is read from OTG1's counter in verify; no semaphore |
| P1e HPD | **avoided** | lists read once at bring-up; a modeset never re-reads EDID or writes HPD |
| P1e DMUB outbox | avoided | not used by the full path (I) |
| P1f unload | avoided | none after a commit |
| P3 | **partly pulled** (2.10): per-head state, two-stream commit, stream removal. **Not pulled:** extend/clone design, a second accelerant head or device node, per-head vblank, HPD hotplug, audio, cursor per head, suspend |
| P1g GART | avoided | all surfaces in VRAM [0, 64) MiB |

### 2.10 Second head: the dark link first

Why: every earlier plan put the first never-run DMUB commands (SET_PIXEL_CLOCK, transmitter enable/disable) on the only lit monitor. The Kiwi on link 1 is a second sink that is **dark and watchable from the dev PC**, so a failure there leaves the Samsung desktop alone.

What it needs:

| Need | Design | Evidence |
|---|---|---|
| A second stream and pipe | backend per-head state; two-stream `dc_commit_streams` with the lit stream first and unchanged; plane add for the new stream; DC chooses OTG1/HUBP1 (checked via `out.otg_offset` and registers; a different pipe stops the stage) | 1.2 pipe-choice row; the dark link has a `local_sink` (V log: link 1 sink yes in boot 2) |
| Gate scope for a dark pipe vs the lit one | the two-scope `GATE_MODESET` (2.5). The old deny list (DIG1, UNIPHYB, HPD1) **becomes the dark head's open set**, and the lit head (DIG0, UNIPHYA, HPD0) gets the protection it never had in boot 2 | 1.2 hard-code table |
| SMU/DISPCLK interaction with the lit pipe | dispclk/dppclk/dcfclk are **global**. A dark stream at a pixel clock <= the lit one's (148.5 MHz) should not raise the requirement (dispclk follows the highest pipe, I) so the SMU messages repeat the lit values or none are sent; `prepare_bandwidth` takes max(old, new), `optimize_bandwidth` returns to the lit value on teardown. The gate lower bound is the lit head's value, so nothing can lower a clock under the lit pipe. Each commit still re-writes `DENTIST_DISPCLK_CNTL` through `resync_fifo_dccg_dio` (a trigger on the lit clock path, V 8b: did not blink in P2a): **the user watches the Samsung for a blink at every dark commit** | `trace.c:196-207`; hooks log "resync_fifo_dccg_dio called (otg/pipe 0)" (V log line 539) |
| Shared clock source | a dark stream with the lit timing may share the lit PLL (reprogram risk); a different timing takes the first free PLL, which DC may think is the GOP's own. The dry plan records the PLL id in SET_PIXEL_CLOCK; **the first dark stage uses 1280x720@60 (74.25 MHz, different clock)**, 1080p60 comes second | `dc_resource.c:5530-5568` |
| Rollback | stream-off of head 1 (`dc_commit_streams` with the lit stream only), verified: DIG1 BE off, OTG1 off, lit snapshot unchanged. The dead-man thread calls it | 2.3 step 9 |
| What is checked, and by whom | **capture:** the dev PC records the Kiwi; a test pattern (colour bars, a border box 4 px inside every edge, a binary mode-id strip, a moving bar stepped by a CPU thread) shows the head is scanning and what it shows. **DC/OTG state:** the verify list of 2.3 step 7 (the authority for timing and rate; a capture device may rescale and cannot be trusted for geometry or refresh). **Lit head:** snapshot and poller windows unchanged; the user's eyes on the Samsung | design; one 1280x720 frame grabbed from the dark link: uniform near-black (V, 2026-11-22); how a 1080p input is rescaled into the capture modes is unknown (I) |
| Capture tooling | **installed** (decision 14, approved 2026-11-22): ffmpeg (winget Gyan.FFmpeg; refresh PATH from the User environment in a new shell). Device name in the DirectShow list is "Cytrence Kiwi (<id>)"; the id is left out here. MJPEG modes 640x480, 720x480, 720x576, 800x600, 1024x768, 1280x720, 1280x960 at 10-60.0002 fps; **the capture is at most 1280x960, so a 1080p head-1 timing is seen rescaled**. The vendor app CytrenceKiwi holds the device exclusively; the user allowed closing it before a grab. Grab recipe (V, one frame): `ffmpeg -f dshow -vcodec mjpeg -video_size 1280x720 -framerate 30 -i video="<device>" -frames:v 1 out.png`. Nothing is installed on the box | |
| app_server | **single-head**: the accelerant, mode list and `SET_DISPLAY_MODE` serve the adopted link only. A second Screen means a second graphics node or a head API (P3); not trivial, so not in P2b | 1.3 last row |
| After the stage | head 1 is turned off after every test (stream-off), so production state is as P2a: link 1 dark | |

## 3. Candidate stages: in P2b or deferred

| Candidate | Decision | Why |
|---|---|---|
| Real mode list, limits, modeset, back to native, auto-revert, `frame_buffer_update`, poller re-latch | **P2b core** | exit criteria |
| **P2a gate regression fix** (engine/clock from the adopted link; DMUB refusals counted in the verdict) | **P2b.0, first** | V regression on both boots; blocks every modeset (inbox desync) |
| Dark-link head 1: per-head backend, two-stream commit, scope-parametrised gate, stream-off, head-1 slot, dev commands | **P2b core** (lowers the risk of the first full modesets) | 2.10 |
| Capture tooling and a pattern generator | **P2b.2 / P2b.0** (ffmpeg installed; decoder and script remain) | the only way to see head 1 |
| Clone frame buffer (5f item 1) | in P2b.9, about 15 lines, untested | one code path with the primary |
| Real `GET_PIXEL_CLOCK_LIMITS` (5f item 2) | in P2b.9 | needed once there are modes |
| `check_build.sh` gate for the accelerant's undefined symbols (5f item 3) | P2b.0, about 20 lines | the accelerant grows |
| Early exit from DC after a commit abort (5f item 4) | try in P2b.0, optional | a failed modeset costs seconds; the 148.5 MHz refusals cost 0.5 s each |
| Poller real-time priority guard (5f item 5) | P2b.0: re-read the loop for every non-sleeping path; selftest `next_wake` for 24-85 Hz periods | the poller code is touched |
| **DPMS ON/OFF** | **P2b.11, optional, after the exit** | stream-off is already built for head 1; ON = a modeset |
| **Hardware cursor** | **defer to P2c** | needs a runtime cursor gate class and a per-move DC call |
| app_server multi-head, extend/clone, second node | **P3** | no accelerant head API; one device per card |
| HDMI-mode signalling, audio, 170/300 MHz modes | defer | separate electrical risk |
| RGB16/15/8, interlaced modes, `B_SCROLL` | defer | one plane format, progressive only |
| Variant A for native; page flipping; hotplug; suspend | out | P2a.7 optional; P1e/P3 |

## 4. Stages

**A** = agent (build, offline, review). **U** = user at the monitor with a second terminal on `tail -f /var/log/syslog` and ssh open; for the dark-link stages the user watches the **Samsung desktop** for any glitch while the agent reads the capture. Reboot between U stages; every GPU-writing stage is U (decision 16 asks whether the loop in P2b.5 may relax this). A KDL hangs the box until power-cycled. Size = lines of new C or script (I; P2a came in 1.2-1.4x its estimate, the poller 3x).

| Step | What | Exit criterion | Who | Risk | Rollback | Size |
|---|---|---|---|---|---|---|
| **P2b.0** build | the **P2a gate fix** (2.5) and DMUB refusals counted in the bring-up verdict (a refused command = **UP-DEGRADED** per decision 15: native only, modesets refused, loud log); parametrised lit-link rules; per-head backend (2.4); shared `rdcn_modes.h` (table, VIC table) and `rdcn_edid.h` (established/standard/DTD/CTA DTD/VIC/range) used by accelerant, dev commands and tests; **three EDID fixtures** (`docs/trace/p2b-edid-*.txt`: Samsung, Kiwi-Default0, old Kiwi-1920A, serials removed) and the twosink excerpt; slots, 64 MiB mapping, black fill, test pattern (bars, border, id strip, moving bar); `rdcn_modeset` per head (2.3) with verify, revert, stuck/DEAD, `frame_buffer_update`, poller re-latch; settings (2.8); dev commands `validate <head>`, `plan-modeset <head>`, `modeset <head> <mode> <s>`, `stream-off <head>`, dead-man thread; state-machine selftest with a fake backend; `check_build.sh` accelerant-symbol gate | `-Werror` build, `check_build.sh`, `license_gate.sh`, `selftest` pass; new cases: list builder gives **17 modes on the Samsung fixture** (and the stated sets for the two Kiwi fixtures); the three recorded DMUB words accepted for their own adoption and refused for the others; slot ping-pong; revert/stuck/DEAD with a failure injected at every step; `B_BUSY` on a second caller; no GPU write at load | A | L | none | ~1200 |
| **P2b.1** regression fix check | current hardware (Samsung on link 0, Kiwi on link 1 dark): reboot into the fixed build, bring-up as P2a, four times | **refused 0** (DMUB allowed 3, SMU allowed), bring-up UP in about 0.7 s (P2a: 0.69-0.71 s), `set_mode` about 50 ms, 665-760 writes, poller windows PASS, scanout gate PASS, no blink (U), the Samsung desktop normal; the dark Kiwi stays dark. The old link-1 configuration is covered by the fixtures only (the hardware is no longer there) | U (light) | M (the same writes as P2a with the gate corrected) | revert the gate commit, reboot | ~30 (fixes found) |
| **P2b.2** capture decoder | ffmpeg is installed and a dark-link frame was grabbed (2.10). Remaining: a script (`tools/capture_check`) that closes/avoids the vendor app, grabs frames with the recipe of 2.10, treats a near-black uniform frame as "no signal", and decodes the test pattern (bar order, border box, id strip, frame-to-frame motion) tolerant of MJPEG artefacts and rescaling | the script runs on a grab of the dark link (baseline recorded as no signal); the pattern decoder passes on a synthetic image, also after a simulated rescale to 1280x720 and MJPEG compression. The first dark modeset is the live calibration | A | L | none | ~100 (script) |
| **P2b.3** dry plans | bring-up (real adopt commit, as P2b.1), `validate` of the Samsung list and of the Kiwi's candidates plus negatives (2560x1440, 1920x1200, 1920x1080 at 75 Hz, 170 MHz), then **dry modesets under `GATE_PLAN`** (every write dropped and recorded, DMUB commands and SMU messages recorded): **head 1** (1280x720@60 in its slot; 1920x1080@60 for the PLL-sharing answer; stream-off) then **head 0** (a: native timing again, b: 1920x1080@50, c: 1280x720@60 in a slot, d: back to native on the GOP surface). The desktop stays on `framebuffer.accelerant` | `docs/trace/p2b3-plan.txt`; `validate` table; **DC picked OTG1/HUBP1/DIG1/UNIPHYB for head 1** and OTG0/HUBP0/the adopted DIG for head 0 (else stop); the lit head's registers appear only in P2a's classes during head-1 plans; **SET_PIXEL_CLOCK PLL id of head 1 differs from head 0's** at 74.25 MHz (the 148.5 MHz case answers the sharing question); `enable_accelerated_mode` and `power_down_all_hw_blocks` not called; every DMUB word, SMU message and register class named | U (run), A (review) | M (bring-up writes real, the modesets dropped) | reboot | ~80 |
| **P2b.3b** freeze the gate | `GATE_MODESET` tables from the review (2.5); replay tool on the host | replay of the recorded sequences: 0 refused; every mutated copy of 2.5 refused | A | L | none | ~300 (200 gate + 100 replay) |
| **P2b.4** first real full modeset: **dark link 1** | `modeset 1 1280x720@60 30`: head 1 on the Kiwi (pattern in its slot), 30 s, then `stream-off 1` (dead-man 45 s as backup). The user watches the Samsung; the agent reads the capture. Repeat five times | head 1 verify PASS (OTG1 timing, 60 +- 0.1 Hz frame rate from its counter, DIG1 BE on, HPD1, underflow 0); the capture shows the pattern (or reports a signal and frame size if it cannot decode); `out.otg_offset` 1; **lit snapshot unchanged, Samsung poller windows PASS (missed 0), no blink on the Samsung (U)**; stream-off leaves DIG1 BE off and OTG1 off; 0 refused DMUB/SMU; a warm reboot afterwards shows the firmware menu and the desktop normally (R2) | U (+ capture) | **M-H** (first SET_PIXEL_CLOCK / transmitter commands on a PHY; a second pipe beside a live one), but the **lit desktop is not the target** | stream-off, reboot | ~60 |
| **P2b.5** dark-link ladder | head 1: 1080p60 (the PLL-sharing case), 1080p50, 1024x768@60, 800x600@60, 640x480@60, 1080p30/24 and 720p50/25 (the Kiwi's other timings), each lit for 30 s then stream-off; failure tests: `validate` refusal (no write, no blank), `fail_at modeset1` (DC refuses, lit unaffected), `fail_at modeset1-verify` (stream-off after the blank), a **50-cycle on/off loop** with `dump` object counts and the Samsung poller windows | per timing: verify PASS and a capture that matches or an explained difference; the capture's reported rate/size recorded per timing so its limits are known; refusals leave both heads untouched; loop: stream/plane counts flat, trace ring accounted, 0 refused, **Samsung desktop unaffected (U on the first and last 10 cycles)**, poller 0 missed | U (+ capture) | M | stream-off, reboot | ~80 |
| **P2b.6** lit link: native timing, same surface | `modeset 0 native 30` (desktop live on `framebuffer.accelerant`); the user times the blank; dead-man 30 s (a no-op revert target) | sink re-lights, desktop back; blank duration recorded; `enable_stream_timing` called once, `enable_accelerated_mode` 0; verify PASS 30 s; 0 refused; one warm reboot afterwards normal. **Stop rule:** if it does not light, stop and report; no automatic golden-init retry (decision 4, re-confirm) | U | **M-H** (the DMUB commands are proven on head 1; new here: replacing the lit stream, the blank on the primary) | reboot (ssh) or power cycle | ~40 |
| **P2b.7** lit link: other timing, same geometry | `modeset 0 1920x1080@50 30` (148.5 MHz, 2640x1125, endorsed by the Samsung's VIC 31), then back to native by the dead-man | lit at 50 Hz: poller period within 0.3 ms of 20 000 us; return to native verified; underflow 0; blank times | U | M | reboot | ~0-30 |
| **P2b.8** lit link: other geometry, slots, failures | per mode (its own boot or one run): 1280x720@60, 1024x768@60, 800x600@60, 640x480@60, 1680x1050@60, with the test pattern in the slot; failure tests: `modeset 0 2560x1440` (refused by validate, no blank), `fail_at modeset` (display untouched), `fail_at modeset-verify` (auto-revert to native), slot ping-pong A -> B -> A; **any mode the Samsung rejects** is recorded and removed from its list | each mode lit with the right pattern or "out of range" reported by the user; verify PASS 30 s; every return to native verified; refusals leave the picture untouched; 500-700 writes per modeset, 0 refused | U | M-H | dead-man, reboot | ~60 |
| **P2b.9** accelerant and app_server | `radeon_dcn.accelerant` 2.7, ioctls `RDCN_VALIDATE_MODE` / `RDCN_SET_MODE`, shared tail, `modes edid`. User matrix: **(a)** Screen preferences lists the 17 modes; change to 1280x720, Keep; **(b)** change to 1024x768, Undo; **(c)** change, do nothing: the 12 s timeout reverts; **(d)** each listed mode and back to native; **(e)** `kill` the app_server team in a non-native mode: restart, no second bring-up; **(f)** reboot with a saved non-native mode: desktop in it after one blank; **(g)** fail-safe toggle with a saved non-native mode: desktop up on `framebuffer`; **(h)** `screenmode` from ssh; **(i)** `fail_at modeset-verify` through Screen preferences: error alert, native desktop | all pass; no KDL; app_server survives every change; `paced by the vertical retrace` after each change; the preferred mode at a fresh start is native; a restored unlisted mode is set or refused cleanly | U | M-H | `modes native`, fail-safe toggle, reboot | ~300 |
| **P2b.10** soak, boots, packaging, exit | 30 min on a non-native mode and 30 min on native under the P2a.6 load plus a memory-bandwidth hog; a `screenmode` loop switching 4 modes 50 times with the user watching the first and last 10; **head 1 on/off loop once more with the desktop under load**; 3 cold boots with a saved non-native mode; fail-safe boot; package 0.2.0; default `modes edid` | **P2b exit:** underflow 0 in every poller window (new periods within +-0.3 ms), 0 refused writes **and 0 refused DMUB commands in every bring-up**, no KDL, no visible artefact (gradient strip and a video this time), DC object counts flat over both loops, all of P2b.9 repeated once from the package | U | M | package remove, `modes native`, reboot | ~60 |
| **P2b.11** (optional, after the exit) DPMS ON/OFF | `set_dpms` per 2.4 (OFF = stream-off, ON = the step-6 modeset); accelerant `dpms_capabilities`/`dpms_mode`/`set_dpms_mode` over `VESA_GET/SET_DPMS_MODE` | the screen blanker turns the Samsung off and on 20 times: picture returns, verify PASS, no KDL | U | M | `B_DPMS` flag off, reboot | ~120 |

Risk labels: L no write or only proven writes; M proven writes in a new setting; H first time on this path.

## 5. Risks and open questions

| Risk | Level | Mitigation |
|---|---|---|
| R1 first real full modeset: DMUB SET_PIXEL_CLOCK and transmitter commands never reached a PHY | M-H (was H) | **moved to the dark link** (P2b.4); dry plan, exact DMUB allowlist, capture, user watching the Samsung |
| R2 a warm reboot after a PHY/PLL reprogram may not re-light the GOP | M | checked at the end of P2b.4 (dark head: the lit PHY was not reprogrammed, so this proves less) and again at P2b.6; a failure costs power cycles |
| R3 a refused DMUB command or write mid-sequence leaves DC waiting and the hardware half-programmed; **a refused publish desynchronises the inbox, and the next publish runs the stale commands** (V log, 1.2) | M-H | gate from dry plans and replay; refused DMUB = stage failure; bring-up with a refusal = DEGRADED, no modesets |
| R4 SMU message outside the allowlist band | M | hardware limits, lit-value lower bound for the dark head |
| R5 DC selects another pipe/OTG/DIG than expected (head 1 expects OTG1/HUBP1/DIG1; head 0 OTG0) | M | dry plan records it; `out.otg_offset` and register verify; stop if different |
| R6 the Samsung rejects some endorsed timing, or its EDID overstates | L | each lit-head mode tried in P2b.8; per-sink drop list; Undo/dead-man |
| R7 underflow at other clocks, and **with two active pipes** (DML run with one stream so far; watermarks, `disable_stutter`, `MPC_SPLIT_AVOID` validated at 1080p only) | M | underflow flags and poller in every stage; the 50-cycle loop; head-1 validation includes both streams |
| R8 a saved bad mode at boot (V: stored before Keep); the initial switch walks the list | M | L6; `SET` fails fast on validation |
| R9 app_server draws into a pointer that is no longer the front buffer | L | the old slot stays mapped; app_server holds its lock |
| R10 DC object leaks per modeset; trace ring wrap (65 536 entries) | L-M | release rule; both 50-cycle loops with `dump` counts; per-stage gate reports |
| R11 revert fails: no picture (head 0) or head 1 stuck | L-M | ssh `shutdown -r`; the lit head is unaffected by a stuck head 1 (snapshot) |
| R12 the poller's `next_wake` assumption at 50-85 Hz and across a counter restart | L | per-mode nominal; selftest 24-85 Hz |
| R13 `frame_buffer_update` pointer stale | L | the 64 MiB area lives to reboot; repeated on success |
| R14 64 MiB WC mapping and clone | L | BAR0 is 256 MiB (V); P1d mapped 64 MiB (V); init failure falls back |
| R15 the curated table and fixtures carry other parties' numbers | L | VESA/CTA timings as in Haiku's MIT table; `license_gate.sh` covers `include/` and `src/` |
| **R16 clock sources:** a dark stream may share the lit PLL (reprogram) or take the PLL the GOP uses because DC's accounting does not know it is in use | M | first dark stage at a different clock (74.25 MHz); SET_PIXEL_CLOCK PLL id checked per head in the gate and recorded in P2b.3 |
| **R17 shared clocks and the lit pipe:** a dark commit can change DISPCLK/DCFCLK or write `DENTIST_DISPCLK_CNTL` (resync trigger) under the live Samsung | M | dark head at <= the lit clock; lower bound = lit value; the user watches the Samsung for a blink; the first stages are short |
| **R18 the capture device is not an oracle:** it may rescale, drop frames, report its own mode, or show a stale frame; its EDID is synthetic and has changed once | L-M | DC/OTG state is the authority; the capture confirms "something sane is being scanned"; capture limits recorded in P2b.5 |
| **R19 the P2a evidence (5f) was on a 142.38 MHz GOP mode only**; the P2a exit held there and fails the "0 refused" term on 148.5 MHz | M | P2b.1 re-establishes it before anything else; P2a 5f is not edited, this plan carries the finding |
| **R20 the verdict policy:** UP with refused DMUB commands hides a desynced inbox | M | decision 15; verdict counts DMUB refusals; degraded state blocks modesets |

Not solved by P2b (by design): hardware cursor, DPMS states beyond ON/OFF, HDMI-mode signalling and audio, 16/15/8 bpp, interlaced modes, page flipping, hotplug and sink swap, suspend, app_server multi-monitor, vblank IRQ, unload.

## 6. Decisions

### 6.1 Record: approved 2026-11-22

The user approved all 13 decisions of revision 1 with the recommendations given there (2026-11-22). They were written against one-timing Kiwi-1920A hardware, so each is re-checked below against the new hardware (a real monitor on link 0, the Kiwi as a capture sink on link 1, the 148.5 MHz regression).

| # | Approved recommendation (revision 1) | Re-check on the new hardware | Status |
|---|---|---|---|
| 1 | mode list default `standard` (EDID timing + curated table) after P2b.5; `edid` until then | The Samsung's EDID carries 19 endorsed timings and a range descriptor, so a list from EDID alone is real (17 modes); the curated table is only a filler for poor EDIDs. Proposed: default **`edid`**, with the filler only for range-less or one-timing EDIDs (`standard` forces it) | **needs re-confirmation** (recommendation changes) |
| 2 | native timing keeps the GOP surface; other modes use ping-pong slots | The Samsung's native timing is the GOP's (148.5 MHz, 2200x1125), so the GOP surface is still the native surface. Only the slot layout changed (three 16 MiB slots + 8 MiB reserve) to give head 1 a surface | stands |
| 3 | honour the saved mode at boot | unchanged; the Samsung's range descriptor makes an out-of-range saved mode less likely; nets L6 unchanged | stands |
| 4 | first real full modeset = P2b.2 on the **lit** native timing, accept the blank and possible power cycle; stop rule, no golden-init retry | The first real full modeset now goes to the **dark link 1** (P2b.4); the lit-link retime is P2b.6, after the dark ladder. Same stop rule, lower risk, but the stage the user approved moved and is watched through the capture (ffmpeg now installed) | **needs re-confirmation** (stage order and scope changed) |
| 5 | new narrow runtime gate `GATE_MODESET` | stands, with two-head scope and the P2a fix (the DIG1 hard-codes made the old gate wrong on the lit link) | stands |
| 6 | stay DVI-mode signalling | the Samsung's VSDB (170 MHz) and the Kiwi's (300 MHz) both allow it; both are driven as DVI today (V log) | stands |
| 7 | no unconfirmed-mode watchdog | unchanged | stands |
| 8 | DPMS as optional P2b.11 after the exit | stream-off for head 1 is built earlier, which shrinks P2b.11; position unchanged | stands |
| 9 | hardware cursor deferred to P2c | unchanged | stands |
| 10 | clone frame buffer included, untested | unchanged | stands |
| 11 | mode list built in the accelerant | unchanged; the builder is bigger (CTA VICs, extension DTDs, ranges: about 100 more lines) and is tested on three fixtures | stands |
| 12 | one entry per resolution at about 60 Hz | The Samsung endorses 50 Hz and 56/72 Hz modes (1920x1080@50, 1280x720@50, 800x600@56/72, 1024x768@70); one-per-resolution would drop endorsed modes. Proposed: list **every endorsed refresh rate** (17 entries), keep one ~60 Hz entry per resolution only for the filler table | **needs re-confirmation** (recommendation changes) |
| 13 | exit bar as in P2b.6 of revision 1 | now P2b.10, plus: 0 refused DMUB commands in every bring-up, and the head-1 on/off loop under load | stands (scope grew; no change of intent) |

### 6.2 New decisions

14. **Capture tooling on the dev PC.** **Approved 2026-11-22 and done:** ffmpeg installed (winget Gyan.FFmpeg); the user allowed closing the vendor app that holds the Kiwi exclusively. Recorded here; no action left except the P2b.2 script.
15. **Bring-up verdict with refused DMUB commands.** After the gate fix a refusal should not happen; if it does, the inbox is out of sync (1.2). Recommended: **UP-DEGRADED** (native only, `RDCN_SET_MODE` refused, desktop runs, loud log). Alternatives: FAILED (falls back to `framebuffer`; the commit's writes already happened) or keep today's UP (unsafe for P2b).
16. **User presence for the dark-link loop.** Recommended: the user is present and watching the Samsung for P2b.4 and the first and last 10 cycles of the P2b.5 loop; the middle of the loop may run agent-driven with the capture if the user agrees. Alternative: user present for every cycle.
17. **app_server stays single-head.** Recommended: yes; head 1 is driver-internal plus dev commands in P2b; a second Screen is P3. Alternative: none that is small (no head API in the accelerant interface).

## 7. What could not be verified

- **Capture side (still unknown):** how a 1080p head-1 input is rescaled into the capture's modes (at most 1280x960), MJPEG artefacts versus decoding the test pattern, and whether the Kiwi reports the incoming timing (its fps range 10-60.0002 does not say). Known now: the device opens, a dark link grabs as a near-black frame, one 1280x720 frame was grabbed. The dev PC is ARM64 Windows (inferred from its device list).
- **Whether DC puts a second stream on OTG1/HUBP1/DIG1/UNIPHYB** (by code yes, `dc_resource.c:4268-4312`; the lowest free index is inferred), which PLL SET_PIXEL_CLOCK targets for it, and whether DC's accounting knows the GOP's PLL is in use.
- **DISPCLK/DCFCLK behaviour with two pipes**, and whether a dark commit disturbs the lit Samsung (the resync trigger did not blink in P2a with one stream).
- **That the three refused DMUB commands desynchronise the inbox** (the pointers are in the log; the consequence, stale commands at the next publish, is inferred from the gate's own comment and DMUB's ring semantics, not run).
- **Whether a second DC commit from the adopted state takes the ordinary modeset path on this hardware** (by code yes; never run), the DMUB parameters of SET_PIXEL_CLOCK and transmitter control, blank duration, warm-reboot recovery after a PHY/PLL reprogram.
- **CTA VIC timings** (VIC 31 and the Kiwi's extra VICs) from memory; the Samsung's four extension DTDs and its DTD cross-check five of its six VICs. UNIPHY/HPD register strides and OTG1/HUBP1 block ranges for the gate come from the register headers in P2b.0 (not available in this checkout); only the DIG (0x400), HUBP (0x370) and OTG (0x200) strides are verified from code.
- **Haiku sources:** the Renku working branch (HEAD 71197daf57) was read, not the public tree or the box's binaries; the Screen preferences countdown, `SetMode`, `Desktop::SetScreenMode`, `create_display_modes` lines were read in that branch.
- **Clone frame-buffer behaviour** for a second team (no client). The EDID decode is mine, by script and by hand, not through a standard tool; the old Kiwi-1920A bytes are from the earlier P1c.3 report (a scratch file, not in the repo) and were decoded the same way.
- The size estimate: about 2.1k lines; P2a overshot its estimates (poller 3x), and the gate, verify and revert code are the likely overruns.
