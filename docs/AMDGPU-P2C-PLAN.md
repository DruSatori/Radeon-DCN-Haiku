# AMDGPU P2c plan: hardware cursor on head 0 (Radeon 780M, DCN 3.1.4) behind a runtime cursor gate, with the software cursor as the fallback

Marks: **V** = verified (source line, command output, or hardware result). **I** = inference. **U** = the user at the Samsung.
Paths: `ours` = this repo (`p1c-dc` @ 29eb8c9, package 0.2.0-2; read 2026-11-23, no ssh: the test box is being rebuilt, so nothing here was run). `Haiku` = the Renku/Haiku tree in WSL `~/renku/Source` (HEAD 71197daf57, the tree P2b read; app_server and the stock accelerants). `upstream` = `upstream/linux/drivers/gpu/drm/amd/display/` (Linux 7.4-rc3; paths below are relative to its `dc/`). `regs` = byte offsets computed from `dcn_3_1_4_offset.h` (a scratchpad copy of the Linux header: this repo vendors none, `tools/fetch_regs.py` fetches it at the pinned commit) with the segment bases of `gate_modeset.c:19` (seg2 0x34c0, seg3 0x9000 dwords); the HUBP0 CURSOR_CONTROL offset 0x0ece0 matches the one the repo already uses (`host.c:194`) and the one in the dry plans (`docs/trace/p2b6-head0-plan.txt:191`).
Inputs: `AMDGPU-P2B-PLAN.md` (sections 2.2, 2.3, 2.5, 2.7, 3, 6 decisions 4, 8, 9, 24, 25, 26; 8l-8n; 8g items 12, 20, 37, 43, 44), `include/dcn_backend.h`, `backend/dc/dc_backend.c`, `src/kernel/{host,trace,gate_modeset,modeset,scanout}.c`, `src/accelerant/accelerant.c`, `include/rdcn_dmode.h`, the DC cursor code listed in 1.2.
Status (2026-11-23): **proposal, not started.** P2b is done on 0.2.0-2 (P2b.11 DPMS deferred). Scope by the user: **a hardware cursor for head 0 (the Samsung, link 0) only**; multi-monitor is out; head 1 (the Kiwi) stays a test rig and gets no cursor.

## 0. Summary and recommendations

| Question | Recommendation | Section |
|---|---|---|
| What P2c delivers | `radeon_dcn.accelerant` gets `B_SET_CURSOR_BITMAP`, `B_MOVE_CURSOR`, `B_SHOW_CURSOR`; app_server then draws no software cursor (V: it picks per `SetCursor` call by the hook's return). ARGB only, up to 128x128, a software fallback on any refusal. Opt-in setting `hw_cursor` (default off until the exit, then on) | 1, 2.5 |
| How app_server chooses | the bitmap hook first, the 1-bit shape hook only if it fails, else software; `B_HARDWARE_CURSOR` is **not read** by app_server; every move is an `fAccMoveCursor` call under app_server's write lock | 1.1 |
| Hardware path | DC's own cursor programming (`program_cursor_attributes` / `program_cursor_position`, **not** the `dc_stream_program_*` wrappers) on the DC worker, from two new ioctls. No MMIO ever reaches user space. DMUB is not involved on this link (PSR/Replay only) | 1.2, 2.2 |
| Gate | a **new** `GATE_CURSOR` value with its own small classifier (`gate_cursor.c`), opened only around a cursor call, only over `GATE_CLOSED`, only under the command lock. `GATE_COMMIT` and `GATE_MODESET` tables are not edited. Needed: the MPC cursor-lock register 0x25454 is **refused today** by `GATE_MODESET` (V) | 2.3 |
| Memory | the P2b reserve [56, 64) MiB: two 256 KiB buffers A/B (shape change = fill the idle one, flip under the MPC cursor lock); kernel WC mapping of 512 KiB; 4 KiB aligned | 2.1 |
| Modeset machine | cursor **quiesced before every commit, re-armed after verify** (also after a successful revert); never part of the modeset verdict; refused when head 0 is DEAD or the bring-up DEGRADED | 2.4 |
| Per move | one ioctl, one DC worker call, about 10-14 register writes; budget p99 200 us (I, to be measured in P2c.3). The shared-memory + per-frame apply alternative is built only if the budget is missed | 2.2 |
| Fallback | an attribute failure returns an error, so app_server falls back to software at that `SetCursor` (V); a move failure cannot be signalled (void hook): the cursor freezes, is logged, and the next shape set fails over | 2.6 |
| Stages | P2c.0a/0b build, P2c.1 dry plans + replay, P2c.2 first real cursor (dev command), P2c.3 shapes/edges/rate, P2c.4 modeset interaction and `fail_at`, P2c.5 app_server, P2c.6 soak, loops, cold boots, package 0.3.0 | 4 |
| Size | about 1.3k new lines (range 1.0-2.0k; P2b ran 2-3x its estimates) | 4 |

## 1. Facts at the start

### 1.1 The Haiku cursor API and how app_server uses it (V, `Haiku`)

| Item | Evidence |
|---|---|
| Four optional hooks: `B_MOVE_CURSOR` (0x200), `B_SET_CURSOR_SHAPE`, `B_SHOW_CURSOR`, `B_SET_CURSOR_BITMAP`; typedefs `set_cursor_shape(w, h, hotX, hotY, andMask, xorMask)` -> status, `set_cursor_bitmap(w, h, hotX, hotY, color_space, bytesPerRow, bits)` -> status, `move_cursor(uint16 x, uint16 y)` and `show_cursor(bool)` -> **void** | `Accelerant.h:59-62, 316-322` |
| app_server fetches all four; a NULL hook is allowed (software cursor) | `AccelerantHWInterface.cpp:394-400` |
| `SetCursor`: under `LockExclusiveAccess` (= the HWInterface **write lock**, the one `SetMode` holds: `AutoWriteLocker` at `:550`; `HWInterface.h:93`) it tries `fAccSetCursorBitmap` first (`:1235-1248`, width/height/hotspot as uint16, `cursor->ColorSpace()`, `BytesPerRow()`, `Bits()`); only if that is NULL or returns non-OK and the cursor has 68-byte BeOS data does it call the shape hook (`:1250-1285`, AND mask = NOT of the transparency plane, XOR = the cursor plane); `fHardwareCursorEnabled` = whether one succeeded; on a software-to-hardware switch it erases the software cursor, calls `fAccMoveCursor(location)`, then `fAccShowCursor(cursorSet)` | `AccelerantHWInterface.cpp:1227-1314` |
| `MoveCursorTo(x, y)` and `SetCursorVisible` call the void hooks under the same lock only while hardware is enabled; `_DrawCursor` draws nothing then. A move is one hook call per mouse event (`EventDispatcher.cpp:784, 1009`); positions are `(uint16)float` | `:1317-1347, 1386-1390` |
| `ServerCursor(const uint8* data)` (every BeOS 68-byte cursor, including the default arrow) is turned into a 16x16 **B_RGBA32** bitmap (black 0xff000000, white 0xffffffff, transparent 0), so the bitmap hook alone covers every cursor; the shape hook is a dead fallback in practice (I from this) | `ServerCursor.cpp:63-100` |
| `SetMode` does not touch the cursor, and nothing after a mode change calls `SetCursor` again, so the **driver must carry the cursor across a modeset** | `AccelerantHWInterface.cpp:548-680` (no cursor call) |
| `B_HARDWARE_CURSOR` (1 << 2) is a mode flag that app_server never reads; only `create_display_modes.cpp:20` ORs it into stock lists | grep of `src` and `headers` (V) |
| Other accelerants: **intel_extreme** writes MMIO from user space, shape hook only (<= 64x64, 2-colour AND/XOR planes, no bitmap hook), hooks offered only if `cursor_memory != NULL`; its move computes y with `cursor_hot_x` (a bug, `cursor.cpp:91`). **radeon_hd** has no cursor hooks. **vesa** has them behind `FAKE_HARDWARE_CURSOR_SUPPORT 0` | `intel_extreme/cursor.cpp:17-99`, `hooks.cpp:80-89`; `radeon_hd/*` (only `NI_CURSOR_DEGAMMA` at `display.cpp:652`); `vesa/hooks.cpp:18, 252-260` |
| P2b recorded the cursor as deferred: hooks omitted, flags only "what is real", reserve [56, 64) MiB | P2B 2.1 (`:135`), 2.2 (`:144`), 2.7 (`:229`), section 3 (`:283`), decision 9 |

### 1.2 What DC does for a cursor on DCN 3.1.4 (V, `upstream`, `dc/`)

| Item | Evidence |
|---|---|
| Hooks of dcn314: `cursor_lock = dcn10_cursor_lock`, `set_cursor_attribute = dcn10_set_cursor_attribute`, `set_cursor_position = dcn10_set_cursor_position`, `set_cursor_sdr_white_level`, `build_cursor_pos_update_params`; hubp `hubp2_cursor_set_attributes/position` (via dcn31_hubp); dpp `dpp3_set_cursor_attributes` + `dpp1_set_cursor_position` | `hwss/dcn314/dcn314_init.c:69, 87-89, 125`; `hubp/dcn31/dcn31_hubp.c:97-98`; `dpp/dcn30/dcn30_dpp.c:1521-1523` |
| **Max size 256x256** (`dc->caps.max_cursor_size`; the live box reported `max_cursor 256`, P1d 31); pitch in pixels must be **64, 128 or 256** (else `DC_ERR`, falls back to 64); width up to 9 bits, hotspot 8 bits each, position 14 bits each | `resource/dcn314/dcn314_resource.c:2002`; `hubp/dcn10/dcn10_hubp.c:1125-1146`; regs masks (`CURSOR_SIZE` 0x1ff/0x1ff0000, `HOT_SPOT` 0xff/0xff0000, `POSITION` 0x3fff each) |
| Formats `enum dc_cursor_color_format`: MONO (2 bpp), COLOR_1BIT_AND, **PRE_MULTIPLIED_ALPHA**, UN_PRE_MULTIPLIED_ALPHA, 64-bit FP x2; the enum order is the CURSOR_MODE field (3 bits, 0x700 in HUBP CURSOR_CONTROL, 0x70 in CNVC CURSOR0_CONTROL); mono sets COLOR0/COLOR1 to 0 / 0xffffffff with a "todo: clarify" note. Linux uses PRE_MULTIPLIED for ARGB cursors (I: `amdgpu_dm` is not vendored, from memory) | `dc_hw_types.h:628-635`; `dpp/dcn30/dcn30_dpp.c:400-436`; `hubp/dcn20/dcn20_hubp.c:607-655` |
| Attributes (`program_cursor_attributes`): lock (`dcn10_cursor_lock` -> MPC `CUR_VUPDATE_LOCK_SET` of the stream's OPP) -> `set_cursor_attribute` (HUBP: ADDRESS, ADDRESS_HIGH, SIZE, CONTROL mode/pitch/lines-per-chunk, SETTINGS; DPP CNVC CURSOR0_CONTROL mode, COLOR0/1 for mono) -> `update_cursor_info_to_dmu` -> `set_cursor_sdr_white_level` (CNVC FP_SCALE_BIAS) -> unlock. **The enable bit is not set here, it is set by the position call** (`hubp2_cursor_set_position` writes CURSOR_CONTROL.ENABLE only when its software cache `hubp->pos.cur_ctl.cur_enable` differs; dpp1 does the same for CUR0_ENABLE) | `core/dc_stream.c:303-384`; `hwss/dcn10/dcn10_hwseq.c:2308-2332, 3961-3987`; `hubp/dcn20/dcn20_hubp.c:994-1100`; `dpp/dcn10/dcn10_dpp.c:441-500`; `mpc/dcn10/dcn10_mpc.c:458-463` |
| Position (`program_cursor_position`): `dcn10_build_cursor_pos_update_params` turns the stream-space position into plane space (viewport, scale, rotation/mirror, a negative x or y moves into the hotspot, `enable` cleared when the plane is video or `resource_can_pipe_disable_cursor`); hubp writes CURSOR_POSITION, HOT_SPOT, DST_OFFSET; both hubp and dpp clear the enable when the cursor is wholly off the viewport | `core/dc_stream.c:493-573`; `hwss/dcn10/dcn10_hwseq.c:3737-3957`; `hubp/dcn20/dcn20_hubp.c:1000-1090` |
| `delay_cursor_until_vupdate`: when the beam is less than 70 us before VUPDATE the lock **stalls** (`udelay`) until VUPDATE ends, so one cursor update never straddles it; the cursor registers are double-buffered and the lock makes all fields land in one frame (the basis of "moving does not tear") | `hwss/dcn10/dcn10_hwseq.c:2260-2305` |
| The wrappers `dc_stream_program_cursor_attributes/position` add `dc_z10_restore` (a DMUB `DCN_RESTORE` command **only** if DMUB says restore is required: `dcn31_z10_restore`, `hwss/dcn31/dcn31_hwseq.c:444-460`), a DMUB hw-control lock (only if `dc_state_is_alt_in_use`), and `dc_allow_idle_optimizations` toggles. The lower `program_cursor_attributes/position` (exported, `dc_stream.h:534-538`) do none of those | `core/dc_stream.c:449-491, 595-669` |
| **No DMUB cursor traffic on this link:** `dc_dmub_should_update_cursor_data` is true only for PSR v1/SU, or Replay (`dc_dmub_srv.c:1067-1084`); `dmub_hw_lock_mgr_does_link_require_lock` likewise (`dce/dmub_hw_lock_mgr.c:80-98`); the Samsung is HDMI (no PSR, no Replay). DMUB cursor offload is enabled only by `dc_dmub_srv_cursor_offload_init` (`dc_dmub_srv.c:1250-1289`), which nothing in `backend/`, `shim/` or `src/` calls (grep) | |
| A front-end rebuild reprograms the cursor **only if `stream->cursor_attributes.address != 0`** (`dcn10_hwseq.c:3168-3185`, `dcn20_hwseq.c:1838-1857`); a new stream (every modeset builds one) starts with 0, so DC leaves the cursor registers alone unless the backend sets them. The registers themselves are not cleared by a rebuild as far as the code shows (I) | |
| DML budgets a **256-wide 32-bit cursor for every plane pipe regardless of use** (`num_cursors` from the IP, `cur0_src_width = 256`, `cur0_bpp = 32`), so enabling a cursor changes no watermark or DLG value (I that dcn314 reaches this populate function through dcn31) | `dml/dcn20/dcn20_fpu.c:1545-1555` |
| MALL cursor caching exists only under idle optimisations (`dcn30_hwseq.c:1100-1136`); `p1d_knobs` disable stutter and Z10 and nothing enables idle optimisations (I) | `dc_backend.c:456-461` |

### 1.3 What our code does today (V)

| Item | Evidence | P2c consequence |
|---|---|---|
| Backend op `set_cursor(crtc, const void* argb64x64, x, y, on)`: a stub, `on` returns `B_UNSUPPORTED`; no size, hotspot or separate move; ABI 2, 20 ops | `dcn_backend.h:47, 141, 163-164`; `dc_backend.c:1067-1071` | replace by two ops, ABI 3 (decision 10) |
| Write path: every register write is `host_wr32`, classified by the **global** `gHost.gate`; every write goes to the 65 536-entry trace ring (spinlock, interrupts off); a refusal bumps `writes_dropped`, which the dev soaks and exit terms read | `trace.c:495-666`, `host.h:34-44` | cursor positions must not flood the ring (2.3) |
| **`host_dmub_cmd` returns at once for any gate other than COMMIT/PLAN/MODESET**, so under a new gate a DC DMUB command would be published unchecked, and its WPTR write refused afterwards = the inbox desync of P2B R3 | `trace.c:350-356` | `GATE_CURSOR` must be added to that check: every DMUB command is a refusal |
| `GATE_MODESET` classes by span: the cursor registers of the head's own pipe (HUBP0 span 0x0ea94-0x0ed20 incl. CURSOR0_0, CNVC_CUR0 inside 0x10614-0x10b68) are `open` for the head in scope and `same value` for the other head; **the MPC cursor lock 0x25454 (`CUR_VUPDATE_LOCK_SET0`, 0x14 per OPP) is in no span, so it is REFUSED** | `gate_modeset.c:43-65, 90-132`; regs | a cursor call cannot run under the modeset gate; a new class is required |
| One non-blocking **command lock** (`sCmdLock`, `B_BUSY` to the loser) shared by the dev commands, `RDCN_GET_MODES`, `RDCN_SET_MODE`; app_server's cursor and mode calls cannot overlap each other (same write lock, 1.1) | `host.c:404, 2999-3021, 3137-3168` | the cursor ioctls take it too |
| The modeset machine: steps validate, fill, commit, verify, publish, revert; head 0 stuck after a revert, DEAD if the revert fails, `state` UP/DEGRADED/DEAD; the commit step brackets `trace_modeset_begin` ... `GATE_CLOSED` | `modeset.c:150-215`; `host.c:2380-2460, 2598-2625` | a `cursor` step is added (2.4) |
| VRAM [56, 64) MiB is reserved and unmapped; `sSlots` maps [8, 56) MiB write-combined at the first fill; the plane address rule (HUBPREQ0 low dword in [8, 64) MiB) covers the plane address register, not the cursor's | `modeset.h:16-20`; `host.c:2257-2309`; `trace.c:262` | a separate 512 KiB WC mapping; a cursor address validator |
| Accelerant: 15 hooks, none for the cursor; list entries have `flags` 0; `current_mode` comes from shared info; the clone path and `uninit` exist | `accelerant.c:239-283`; `rdcn_dmode.h:32-40` | hooks, converter, flag |
| The dev samplers (`adopt`, `plane`, `flips`) count "cursor on" as a failure | `host.c:1116-1141, 1851-1884` | they learn "cursor expected" (dev only; the production poller never reads it) |

## 2. Design

### 2.1 Cursor surface in the reserve (VRAM [56, 64) MiB)

| Item | Design |
|---|---|
| Layout | buffer A at 56 MiB, buffer B at 56 MiB + 256 KiB, each sized for 256x256x4 (the hardware maximum, so a later size increase moves nothing); 4 KiB aligned (I: DC puts no alignment into the register, which holds the full 32-bit low dword; page alignment is what Linux BOs have); the remaining 7.5 MiB stay unused |
| Address | `fb_mc_base + 56 MiB (+256 KiB)`; the validator takes the low dword in [56 MiB, 64 MiB - size] and the high dword = `fb_mc_base >> 32` (the same MC base the planes use, V `dc_backend.c:504`) |
| Format | ARGB8888 **premultiplied** (CURSOR_MODE 2), pitch 64, 128 or 256 pixels chosen from the width, rows padded with 0; the converter (accelerant, portable header, host-tested) takes B_RGBA32 (straight alpha) and B_RGB32 (alpha forced 0xff); any other colour space is `B_BAD_VALUE` (software). The mode 3 (un-premultiplied) exists in the hardware but is not what Linux ships (I), so the conversion is done once per shape in software |
| Size limit | P2c accepts width and height <= 128 (pitch 64 or 128); larger returns `B_BAD_VALUE` and app_server draws it in software. 256 is a decision (4) |
| Write and flip | `RDCN_CURSOR_SET` copies the pixels from user space into the **idle** buffer through a kernel WC mapping (`map_physical_memory(sBar0 + 56 MiB, 512 KiB, WC)`, `sBar0Size` is 256 MiB, V), `sfence`, reads back a few dwords (as `ms_fill`, V `host.c:2310-2328`), then programs the attributes with that buffer's address under the MPC cursor lock, so the hardware switches shape and surface in one frame; A and B swap roles. A cursor that never changes is written once |
| Hotspot | accelerant passes it; kernel keeps it; the hardware applies it (HOT_SPOT regs; negative positions are folded into it by DC). Hotspots above 255 are refused (software) |
| Lifetime | the kernel owns the buffers; app_server's pixel pointer is copied, never kept. On `INIT_ACCELERANT` the accelerant sends `RDCN_CURSOR_RESET` (enable off, shape forgotten), so a crashed app_server's cursor is replaced, not inherited |

### 2.2 Where the programming runs: the three paths weighed

| Path | What | Safety | Per-move cost | Verdict |
|---|---|---|---|---|
| **B1 ioctl per move into DC** | `RDCN_CURSOR_MOVE(x, y, show)` under the command lock; the backend calls `dc_stream_set_cursor_position` + DC's `program_cursor_position` on the DC worker (`run_big_stack`) under `GATE_CURSOR` | all of DC's transforms and clipping reused; the gate sees every write; no new register formulas | one syscall + a worker hand-off + about 10-14 register accesses + at most about one VUPDATE window of `udelay` (I: tens of us, to be measured); app_server holds its write lock for it | **recommended first cut** (decision 2) |
| B2 kernel computes the registers | the host writes CURSOR_POSITION/HOT_SPOT/DST_OFFSET/enable itself for a 1:1 unrotated plane | smallest allowlist; but a second copy of DC's transform whose DC software state (`hubp->pos`, `curs_attr`) goes stale | a few us, no worker | not taken: duplicates DC for a latency problem not shown to exist |
| B3 shared position + per-frame apply | accelerant stores x, y, show in the shared page (no syscall); the existing retrace poller applies the **latest** position once per frame | app_server's hot path loses the ioctl; but the poller (read-only today) becomes a writer, and a position applied after the retrace latches one frame later (I: up to 16.7 ms at 60 Hz, no worse than the software cursor's own scan-out delay) | zero in app_server | only if P2c.3 misses the budget (P2c.7, optional) |
| Direct MMIO from the accelerant | map BAR5 pages into user space (as intel_extreme does) | **bypasses every gate**; one wild write can hang the GPU | lowest | never (recorded so it is not asked again) |

The two calls: **attributes** (rare: a shape or a re-arm) and **position** (mouse rate). `RDCN_CURSOR_SET(w, h, hotX, hotY, pitch, pixel pointer)` is one worker call (fill idle buffer, attributes, read-back verify). `RDCN_CURSOR_MOVE(x, y, flags: SHOW)` is one worker call; the kernel clamps x, y to [0, w) x [0, h) of the published mode, remembers them (for the re-arm) and drops the call with `B_BUSY` if the command lock is taken (a dev hold; app_server cannot collide with its own SET, 1.1). An accelerant that gets a failure keeps the last position and retries on the next event. The per-move cost is measured in P2c.3 with `system_time()` around the backend call (us resolution) and reported as p50/p99/max in the dump.

### 2.3 `GATE_CURSOR` (new, `src/kernel/gate_cursor.c/.h`, portable C like `gate_modeset.c`)

| Rule | Design |
|---|---|
| When it is open | `gHost.gate = GATE_CURSOR` only inside a cursor call, only if the gate was `GATE_CLOSED` and the command lock is held, only if head 0 is live and the machine UP (decision 7); closed to `GATE_CLOSED` on every exit path. Never nested over COMMIT/MODESET, so those classifiers cannot be reached by cursor traffic and the existing tables are not edited |
| Registers allowed (head 0, byte offsets, regs) | HUBP0 `CURSOR0_0_*`: CONTROL 0x0ece0, SURFACE_ADDRESS 0x0ece4, _HIGH 0x0ece8, SIZE 0x0ecec, POSITION 0x0ecf0, HOT_SPOT 0x0ecf4, DST_OFFSET 0x0ecfc; `HUBPREQ0_CURSOR_SETTINGS` 0x0ec70; CNVC_CUR0: CURSOR0_CONTROL 0x106c4, COLOR0/COLOR1 0x106c8/0x106cc, FP_SCALE_BIAS 0x106d0; MPC `CUR_VUPDATE_LOCK_SET0` 0x25454. Everything else (any other pipe, MEM_PWR 0x0ed00 unless the first-light check needs it, the DMUB and SMU mailboxes, OTG/DIG/PHY) is **refused** |
| Value checks | SURFACE_ADDRESS in the cursor buffers, HIGH = the MC base; CONTROL: mode 2 only, pitch field in {64, 128, 256}, enable only with a programmed address, no 2x magnify, no rotation/mirror bypass bits; SIZE <= 128 x 128 (256 if decision 4 says so); POSITION < 16384 per axis; HOT_SPOT <= 255; CNVC mode = 2; the lock register 0 or 1. A **per-call write budget** of 16 writes (one position call is 12-14 by the code read, I) aborts the call and disables the cursor |
| DMUB, SMU | none expected (1.2). `host_dmub_cmd` is extended: under `GATE_CURSOR` **every** command is refused, counted and sets `sDmubStale`; the bring-up verdict rule of P2B decision 15 then applies (UP-DEGRADED, cursor off for the boot). C2PMSG and DMCUB registers are refused by the class |
| Safe failure | a refused write aborts the call; if the MPC lock was taken, the gate puts it back with `host_revert_wr32(0x25454, 0)` (the same exception the SMU put-back uses, V `trace.c:562, 586`), the cursor enable is cleared the same way, the cursor goes `lost` for the boot (logged, counted, `writes_dropped` incremented so the soaks see it) |
| Trace ring | a position call's writes are **counted** (`sCur.writes`, `sCur.moves`) and not recorded in the 65 536-entry ring (125-1000 moves/s would wrap it in under a minute); attribute calls and every refusal are recorded in full. The ring stays usable for `trace_report` of the modeset stages |
| Hardening (optional, does not weaken) | under `GATE_MODESET` the HUBP0 cursor block and CNVC_CUR0 for the lit head become same-value-only (they are `open` for the head in scope today; DC touches them only when the stream carries cursor attributes, 1.2). Replay of every committed fixture must stay at 0 refused (decision 3) |
| Offline | the cursor class is built from the P2c.1 dry plans and replayed on the host: expected 0 refused; mutated copies refused: another pipe's CURSOR_CONTROL, an address outside [56, 64) MiB, HIGH != the MC base, mode 3, pitch 96, a lock write to OPP1, a DMUB WPTR write, a C2PMSG write, CURSOR_CONTROL enable with address 0, the 17th write of a call |

### 2.4 The modeset machine, the revert, the dead-man and Fix B

| Event | Design |
|---|---|
| Before every commit (head 0, head 1, dry too) | `cursor(quiesce)`: position call with enable 0 (so DC's software cache and the hardware agree), stream cursor address zeroed; the registers keep the shape. One rule for both heads (head 1 quiesce is dev-only noise) |
| After verify and publish (head 0) | `cursor(rearm)`: the clamped last position, same shape, new stream: set the stream's attributes, `program_cursor_attributes`, then the position call with enable. A rearm failure leaves the cursor off and `lost`; **the modeset result is unchanged** (the cursor is not part of the verdict, `ms_verify` and the gate-clean term never include it) |
| Failed modeset, successful revert | the revert re-arms on the previous mode (the cursor was quiesced by the first commit and the revert is a commit) |
| Head 0 stuck | allowed: stuck means no more mode calls, not that the pipe is unknown |
| Head 0 DEAD, bring-up DEGRADED | cursor calls return `B_NOT_ALLOWED`; nothing is written (picture unknown, or the inbox is out of sync) |
| `fail_at modeset[-verify]` | unchanged; with the cursor on, the expected end state is the previous mode, cursor visible, head 0 stuck |
| Dead-man timer | the P1d.3 timer and the head-1 watch thread are dev-command devices and are not involved; a cursor has no unconfirmed state. The dev `cursor on <s>` command (2.7) has its own auto-off thread so a test never leaves a stray cursor |
| Fix B (small GOP buffer rebuild) | runs inside the bring-up before any accelerant exists; the cursor is off and has no shape at that point; `RDCN_CURSOR_RESET` at `INIT_ACCELERANT` keeps it so |
| app_server restart | `kill` leaves the last cursor visible and frozen until the new app_server runs `INIT_ACCELERANT` (reset) and `SetCursor` (V 1.1); recorded, expected |
| Locking against `RDCN_SET_MODE` | the same `sCmdLock`; app_server cannot overlap them anyway (1.1); a dev command during an app session gets `B_BUSY` and the cursor call is dropped |

`modeset.c` gains one op in `rdcn_ms_ops` (`cursor(c, QUIESCE|REARM)`), called from `run()`/`revert()`, with fake steps in the host selftest (about 25 lines plus cases: quiesce before commit, rearm after publish and after a clean revert, not after DEAD, a rearm failure leaves the status).

### 2.5 Accelerant hooks

| Hook | Behaviour |
|---|---|
| `B_SET_CURSOR_BITMAP` | validate (space, size <= limit, hotspot <= 255), convert to premultiplied ARGB in a stack/static buffer, `RDCN_CURSOR_SET`; any error returns it, so app_server falls back to software for that cursor (V 1.1) |
| `B_MOVE_CURSOR`, `B_SHOW_CURSOR` | `RDCN_CURSOR_MOVE`; errors dropped (void hooks); the last position is kept in the accelerant |
| `B_SET_CURSOR_SHAPE` | **omitted** (decision 4): app_server tries the bitmap hook first and every cursor reaches it as a B_RGBA32 bitmap (1.1); a shape hook would be about 25 lines of AND/XOR to ARGB conversion with an unrepresentable "invert" case |
| Registration | the three hooks are returned only when the kernel reports cursor capability in the shared info (`hw_cursor` on, bring-up UP); otherwise NULL and app_server keeps the software cursor |
| `INIT_ACCELERANT` | `RDCN_CURSOR_RESET` |
| Mode flags | `B_HARDWARE_CURSOR` set in list entries when capable (3 lines; app_server ignores it, 1.1; harmless to `is_live`, which compares timing only) |

### 2.6 Failure and fallback policy

| Failure | Result |
|---|---|
| Attribute call fails (refusal, verify read-back wrong, `fail_at cursor`, `cursor-verify`) | the call returns the error with the cursor disabled; app_server then draws software and sends `show_cursor(false)` (V); the shape that failed is never kept |
| Move call refused or fails | cursor frozen where it was (no more writes), logged, counted; after 3 failures the cursor is `lost`: the next `RDCN_CURSOR_SET` returns `B_NOT_ALLOWED`, so the next shape change switches app_server to software. **There is no way to tell app_server earlier** (void hook, I) |
| Any refused DMUB command or write | the call aborts, the safe-failure puts back (2.3), `lost` and, for DMUB, DEGRADED |
| User switches | settings `hw_cursor false` (hooks not offered, kernel path never entered); dev `cursor off` over ssh (kernel disables and marks lost; restart app_server to get software); fail-safe boot (framebuffer accelerant) never reaches the driver's cursor code |

### 2.7 Settings, dev commands, fail_at

`hw_cursor` (bool; default **false** until P2c.6 exits, then true, as `modes` in P2B decision 24 f), `cursor_tint` (bool; the kernel swaps red and blue in the shape so the user can tell the hardware cursor from the software one by eye), `fail_at cursor`, `cursor-verify`, `cursor-move` (one per boot; the first two fail attribute calls before the write and after it, the third the first move). Dev commands through the existing write interface: `cursor-plan <shape> <x> <y>` (dry, `GATE_PLAN`), `cursor on <s>` (test arrow, scripted move, auto-off thread), `cursor off`, `cursor shape <16|32|64|128>`, `cursor move x y`, `cursor-test <s> <hz>` (a moving cursor at a given rate with the latency histogram; refused while the accelerant owns the cursor). `dump` gains a line: shapes, moves, writes, refused, p50/p99/max us, lost, owner.

## 3. Candidates: in P2c or deferred

| Candidate | Decision | Why |
|---|---|---|
| ARGB cursor to 128x128, A/B shapes, move/show, software fallback | **P2c core** | exit |
| Quiesce/rearm in the modeset machine | **P2c core** | app_server never re-sends the cursor after a mode change (1.1) |
| `GATE_CURSOR` and its replay | **P2c core** | the MPC lock is refused today; a gate widening must not touch COMMIT/MODESET |
| 256x256, hotspot > 255 | defer (decision 4) | no cursor in sight needs it; DML already budgets 256 wide |
| `B_SET_CURSOR_SHAPE` (1-bit) | omit | dead fallback (1.1) |
| MONO / 1-bit-AND / FP cursor modes, ROM degamma, HDR white level | out | untested modes; ARGB only |
| B3 per-frame apply | **P2c.7 optional**, only if the P2c.3 budget fails | 2.2 |
| Cursor on head 1; extend/clone; rotation; scaled planes; PSR/Replay cursor DMUB, cursor offload | **out** (multi-head by the user's choice; none of the rest exists on this link) | |
| DPMS, hotplug, suspend | out | not in scope |

## 4. Stages

**A** = agent (build, offline, review). **U** = the user at the Samsung, a second terminal on `tail -f /var/log/syslog` and ssh open; any stage that enables the cursor on the lit head is U. Reboot between U stages; a KDL hangs the box until power-cycled. Size = lines of new C or script (I; P2b ran 2-3x).

| Step | What | Exit criterion | Who | Risk | Rollback | Size |
|---|---|---|---|---|---|---|
| **P2c.0a** build (pure) | `include/rdcn_cursor.h` (B_RGBA32/B_RGB32 -> premultiplied ARGB, pitch choice, limits), `gate_cursor.c/.h` (2.3 classifier and validators, the replay hook), the `host_dmub_cmd` change, the `cursor` op of the machine with fake steps, `include/rdcn_ioctl.h` ioctl numbers (`RDCN_CURSOR_SET/MOVE/RESET`), fixtures: the default 16x16 arrow, 32x32, 64x64, 128x128 with hotspots and alpha edges | `-Werror` build, `check_build.sh`, `license_gate.sh`, `host_selftest` pass; converter cases (straight-to-premultiplied rounding at alpha 0, 1, 127, 254, 255; padding; refused spaces and sizes); gate cases (the accepted set; every mutation of 2.3 refused; DMUB always refused; the committed P2b fixtures replay at 0 refused with the hardening on); machine cases (quiesce before commit, rearm after publish and clean revert, none after DEAD, rearm failure keeps the status) | A | L | none | ~450 |
| **P2c.0b** build (plumbing) | backend ABI 3 (`cursor_attr`, `cursor_pos` replace `set_cursor`; `dc_backend.c` via `dc_stream_set_cursor_*` + `program_cursor_*` on the worker, stream address zeroed after each attribute call), kernel state, ioctl handlers (copy-in with `user_memcpy`, command lock), the 512 KiB WC mapping, shape fill and flip, stats, settings and `fail_at` hooks, dev commands, accelerant hooks and capability flag; **no GPU write at load, `hw_cursor` false** | build and host tests as above; the dump shows the cursor line with zeros; a boot with the setting off is byte-for-byte the P2b behaviour (bring-up UP, 762 writes, 0 refused, accelerant hooks NULL) | A | L | `hw_cursor false` | ~600 |
| **P2c.1** dry plans and replay | bring-up as P2b.3 (real adopt commit), then `cursor-plan` under `GATE_PLAN` (every write dropped and recorded): attributes for 16x16, 64x64, 128x128; positions at (0,0), centre, the bottom-right corner, a hotspot that folds a negative position, wholly off the right and bottom edges; at 1920x1080@60, 1280x720@60 and 640x480@60; `plan-modeset 0` is not run (a dry modeset forbids real calls this boot) | `docs/trace/p2c1-*.txt` fixtures; every DC write named; **DC took the MPC lock at 0x25454, touched only the registers of 2.3, sent no DMUB command and no SMU message, and no call made more than 16 writes**; the gate class built from them replays at 0 refused; a position call is 10-14 writes (I confirmed or corrected) | U (light: bring-up writes are real, no cursor write) + A | L | reboot | ~100 (fixtures, tests) |
| **P2c.2** first real cursor, no app_server | `framebuffer_accelerant true` boot (the stock accelerant, desktop and software cursor on head 0); `cursor on 20`: a bright arrow (tinted), shape set, positioned at the centre, moved on a scripted path for 20 s, then auto-off. The user sees **two** cursors (the software one under the mouse) and says which is which | verify PASS (read-back of ADDRESS, SIZE, CONTROL, CNVC mode, POSITION each step); the arrow is seen at the scripted places and gone at the end; 0 refused; no DMUB command; underflow 0 (OTG and HUBP flags before and after); poller missed 0; the desktop unaffected (lit snapshot unchanged); no blink; stop rule as P2b.6 (nothing visible by 10 s, or any refusal: stop, report, reboot) | U | **M-H** (first writes to the cursor block and the MPC lock; a new gate) | auto-off thread, `cursor off`, reboot | ~40 |
| **P2c.3** shapes, edges, rate, latency | dev commands: sizes 16, 32, 64, 128; alpha edges and a 1-px hotspot; positions at all four edges with partial and no visibility; A/B shape flips while moving (no torn shape: the user watches); `cursor-test 60 125`, `500`, `1000` (moves per second) with the histogram; a cursor on and a window drag by the user in the same boot | every shape correct (the user's report per size); no frame ever shows half of an old and half of a new shape (U); edge clipping right; p99 per move **<= the decision 8 budget**, max <= 2 ms at every rate, 0 refused in 3 x 60 s; underflow 0; the poller periods unchanged (within 0.3 ms of 16.667 ms); DC allocations flat (179) | U | M | `cursor off`, reboot | ~60 |
| **P2c.4** modeset interaction and `fail_at` | cursor on, then `modeset 0 <mode> 20` for one mode per clock class (1280x720@60, 1024x768@60, 800x600@60, 640x480@60, 1680x1050@60, 720x576@50) and back: quiesce, rearm, clamped position; head-1 dev modeset with the cursor on (head-0 cursor registers untouched: lit snapshot, same-value rule); then three boots: `fail_at modeset-verify` with the cursor on (previous mode, cursor visible, head 0 stuck, the cursor still movable), `fail_at cursor` and `fail_at cursor-verify` on the first shape set (error, cursor off, desktop unharmed), `fail_at cursor-move` (frozen, logged, `lost` after 3) | each switch: verify PASS, the cursor present within one frame of the picture at the same place (clamped), 0 refused, DMUB 9 allowed per switch as before; every injected failure ends as designed; a warm reboot after the last boot is UP and MATCH (R2) | U | M | reboot | ~30 |
| **P2c.5** accelerant and app_server | `hw_cursor true`, `cursor_tint true`: matrix **(a)** desktop up, the cursor is the tinted hardware cursor, the software one is not drawn; **(b)** shape changes (I-beam over text, resize edges, busy, drag cursors, 8 distinct) each correct, and a cursor above the size limit (a large custom one) shows in software; **(c)** Screen preferences changes and `screenmode` to 6 listed modes: the cursor is present after each; **(d)** `kill` app_server: the last cursor stays until the new one starts, then the arrow is the hardware cursor again; **(e)** reboot with a saved mode: cursor from the first frame app_server draws; **(f)** fail-safe boot: framebuffer driver, software cursor, no regression; **(g)** `fail_at cursor` boot: app_server falls back to software and the desktop works; **(h)** `hw_cursor false` boot: P2b behaviour; **(i)** the user drags windows and plays a video under the cursor: no tearing or ghost of the cursor, no artefact in the picture | all of (a)-(i); the dump: shapes N, moves M, refused 0, p99 within budget; `paced by the vertical retrace` after each mode change; 0 refused writes and DMUB commands; app_server survives every change; no KDL | U | M-H (first real use under app_server) | `hw_cursor false`, fail-safe toggle, reboot | ~40 |
| **P2c.6** soak, loops, boots, packaging, exit | 30 min with the user's mouse moving (first and last 10 min watched) and `cursor-test` moves on the stock accelerant boot at 500 Hz; a `screenmode` loop of 4 modes x 50 with the cursor on (user watches the first and last 10); 3 cold boots with a saved non-native mode; fail-safe boot; head-1 on/off loop with the head-0 cursor on; **package 0.3.0-1, `hw_cursor` default true**; the P2b.9 matrix repeated once | **P2c exit** (section 1): underflow 0 in every poller window, 0 refused writes and DMUB commands in every bring-up and run, no KDL, DC allocations flat, the cursor right after every mode change, all of P2c.5 from the package | U | M | package remove, `hw_cursor false`, reboot | ~60 |
| **P2c.7** (optional) per-frame apply | only if P2c.3 missed the budget or app_server's lock hold is visible: 2.2 path B3 | budget met, no new gate rule | U | M | `hw_cursor false` | ~120 |

Failure rule of every U boot (as P2B decision 21 f): a refused write or DMUB command, a DC error, a verify FAIL, a command-count surprise, or no cursor where one is due 10 s after the call returns: stop, no second try in the boot, report, reboot over ssh.

Risk labels as in P2B: L no write or only proven writes; M proven writes in a new setting; H first time on this path.

## 5. Risks and open questions

| Risk | Level | Mitigation |
|---|---|---|
| R1 first real writes to the cursor block and the MPC lock (never run on this chip) | M-H | dry plans first (P2c.1), the exact allowlist from them, `GATE_CURSOR` separate from the proven gates, safe-failure put-back, a short dev stage before app_server |
| R2 a path outside the plan reaches DMUB (`z10_restore`, a hw-control lock) and desyncs the inbox | M | the wrappers are not called; every DMUB command under the gate is a refusal and DEGRADED; the dry plans must show none |
| R3 cursor registers or the DC software cache disagree after a modeset (enable lost, stale position), giving an invisible or ghost cursor | M | quiesce writes enable 0 through DC (cache = hardware), rearm re-sets attributes then enables; P2c.4 on six modes |
| R4 underflow with the cursor on | L-M | DML already budgets a 256-wide 32-bit cursor (V 1.2); underflow flags, poller windows and the soak in every stage |
| R5 app_server's write lock held for the whole call: a slow move stalls drawing | M | per-move budget (decision 8) measured in P2c.3; B3 as the answer |
| R6 a move failure cannot be signalled to app_server (void hook) | L-M | freeze, count, `lost`; the next shape change falls back (2.6); `hw_cursor false` and ssh `cursor off` |
| R7 colour or alpha errors: straight vs premultiplied, the DPP cursor ROM degamma, blend space | L | converter tests; the user's eye on the alpha edges at P2c.3; the tint check; a fixed fallback is the software cursor |
| R8 cursor memory power: `CURSOR_MEM_PWR_CTRL` may need a wake the first time (I) | L-M | read `MEM_PWR_STATUS` in P2c.1/P2c.2 before enabling; add the one register to the class only if needed |
| R9 trace ring flood and the per-call write count | L | positions counted, not recorded; the 16-write budget |
| R10 head-1 dev commands while the head-0 cursor is armed | L | quiesce rule for any commit; the cursor registers are same-value-only for the dark scope (P2B 2.5) |
| R11 the dev sampler "cursor on" failure term | L | a `cursor expected` input to the dev samplers; the production poller never read it |
| R12 stale cursor after an app_server crash | L | reset at `INIT_ACCELERANT`; recorded as expected |

Not solved by P2c (by design): a cursor on head 1, multi-monitor, rotation or scaling, the 1-bit shape hook, mono and FP cursor formats, HDR cursor levels, cursor offload and PSR/Replay cursor updates, DPMS, hotplug, suspend, a vblank-IRQ driven apply.

## 6. Decisions (numbers are this plan's; P2B decisions are quoted as "P2B n")

1. **Scope and exit.** Head 0 only, ARGB hardware cursor behind `hw_cursor`, software fallback, exit as in P2c.6. Recommended: yes. Alternative: stop at P2c.4 (dev-only cursor), no app_server.
2. **Programming path.** B1: an ioctl per move into DC's own `program_cursor_position` on the worker, under `GATE_CURSOR`; B3 only if the budget fails; no user-space MMIO ever. Recommended: B1. Alternatives: B2 (kernel register formulas), B3 first.
3. **Gate.** A new `GATE_CURSOR` with the classifier of 2.3, DMUB refusals counted (DEGRADED rule of P2B 15), positions counted not traced, plus the optional hardening of the modeset tables (cursor block same-value-only under `GATE_MODESET`, only if every committed fixture still replays at 0 refused). Recommended: yes to both. Alternative: add the MPC lock to `GATE_MODESET` (rejected: it widens a proven gate).
4. **Format and size.** Premultiplied ARGB only, converted in the accelerant, up to 128x128, hotspot <= 255, `B_SET_CURSOR_SHAPE` omitted. Recommended: yes. Alternatives: allow 256 (more test, same code); a shape hook (dead code in practice); mode 3 un-premultiplied (untested by Linux).
5. **Memory.** A/B buffers at 56 MiB and 56.25 MiB, 256 KiB each, 4 KiB aligned, a 512 KiB WC mapping. Recommended: yes.
6. **Failure policy.** An attribute failure returns the error (software takes over); a move failure freezes and counts, `lost` after 3, the next shape set returns an error; no automatic recovery inside the boot. Recommended: yes. Alternative: disable the cursor on a move failure (an invisible cursor is worse than a frozen one, I).
7. **Machine interaction.** Quiesce before every commit, rearm after verify and a clean revert, never in the verdict, refused when DEAD or DEGRADED, allowed when head 0 is stuck. Recommended: yes.
8. **Per-move budget.** p99 <= 200 us, max <= 2 ms, 0 refused, at 60, 125, 500 and 1000 moves per second (I: a number to be confirmed by the first measurement; the user may set another). Recommended: yes; P2c.7 (B3) only on a miss.
9. **Default and flag.** `hw_cursor` default off until P2c.6 exits, then on (the P2B 24 f pattern); `B_HARDWARE_CURSOR` set in list entries only when capable. Recommended: yes.
10. **Backend ABI.** Replace `set_cursor` by `cursor_attr(crtc, buffer, w, h, pitch, hot, format)` and `cursor_pos(crtc, x, y, show)`; `DCN_BACKEND_ABI` 2 -> 3, 21 ops (the P2B.5 `clear_underflow` precedent, 8g item 12). Recommended: two ops. Alternative: one op with a struct.
11. **Dev aids.** `cursor_tint`, `cursor-plan`, `cursor on <s>`, `cursor-test <s> <hz>`; no synthetic-mouse tool is built (the user moves the mouse; `set_mouse_position` is declared only in the game-kit header `WindowScreen.h` in this tree and was not followed, I). Recommended: yes.
12. **User presence and packaging.** U for P2c.2-P2c.6 (light for P2c.1); package 0.3.0-1 at the exit. Recommended: yes. Alternative: agent-driven middle of the soak after the first 10 minutes (as P2B 16).
13. **Out of scope confirmed:** no DPMS, hotplug, multi-head, head-1 cursor, rotation, FP/mono formats, cursor offload. Recommended: yes.

## 7. What could not be verified

- **Nothing ran.** The test box was being rebuilt (no ssh): every hardware statement is from code, the headers or P2b results. The dry plans of P2c.1 are what turn "DC writes about 12 registers per move" and "no DMUB traffic" into V.
- **Register offsets** (2.3) are my computation from a scratchpad copy of `dcn_3_1_4_offset.h`; only 0x0ece0 is confirmed by an existing trace. Re-derive them with `tools/fetch_regs.py` and the trace before the gate is frozen. The MPC lock at 0x25454 and its being unlisted in `gate_modeset.c` are from reading `kInst`/`kShared` (V by code, not run).
- **CURSOR_MODE meanings** (2 = premultiplied ARGB, 3 = straight) follow the enum order and the DC comments; the register spec is not in the tree. Whether Linux ships mode 2 is from memory (`amdgpu_dm` is not vendored). Colour and alpha behaviour on this pipe are a P2c.3 visual check.
- **Cursor address alignment**, `CURSOR_MEM_PWR` state at first use, and whether a DC front-end rebuild clears the cursor registers are I.
- **Per-move latency** and the 70 us `udelay` window are I until P2c.3; app_server's per-move cost under its lock was not measured on this tree.
- **Haiku:** the Renku working branch was read, not the public tree; `set_mouse_position` was not followed into app_server; whether any client reads `B_HARDWARE_CURSOR` beyond app_server (Screen preferences, Deskbar) was not searched beyond `src` and `headers` greps.
- **Straight vs premultiplied alpha of `B_RGBA32` cursors** from app_server is I (it is Haiku's convention; `ServerCursor` fills opaque black/white/transparent only).
- **Size:** about 1.3k lines; the gate, the quiesce/rearm and the app_server matrix are the likely overruns.
