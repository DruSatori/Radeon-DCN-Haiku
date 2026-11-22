# AMDGPU P2a plan: first accelerant, app_server on the DC-owned pipe (Radeon 780M, DCN 3.1.4)

Marks: **V** = verified (source line, command output, or hardware result). **I** = inference.
Paths: `ours` = this repo (`p1c-dc` @ 3752ad4). `Haiku` = the Renku/Haiku tree in WSL `~/renku/Source` (app_server files read at `origin/main` e9cb87f8c3 of 2026-11-21; driver and accelerant files read in the working branch `hyperv/acpi-gicc-gicr`). The paths are the same as in github.com/haiku/haiku (I: that site was not fetched). `box` = `ssh haiku780` (Haiku hrev60107+618, built 2026-11-13; read-only use only).
Inputs: `AMDGPU-P1-PLAN.md` (9, 11), `AMDGPU-P1D-PLAN.md` (7.1-7.3, 6.3, 8e), `include/dcn_backend.h`, `src/kernel/{host,trace,scanout}.c`, `backend/dc/dc_backend.c`, `meson.build`, `tools/`.
Status (2026-11-21): **P2a.0-P2a.6 done on the box (results in 5a-5f, exit summary in 5f, with caveats); P2a.7 is optional.** Start state before P2a: P1d done on hardware (seamless adopt of the GOP-lit 1920x1080@60 HDMI pipe, plane on our buffer, vsync flips, 10 min soak, no blink). No ioctl layer, no accelerant, no node under `/dev/graphics`.

## 0. Summary and recommendations

| Question | Recommendation | Section |
|---|---|---|
| How app_server finds us | It scans `/dev/graphics/**`, **skipping `vesa` and `framebuffer`**, opens the first other node, asks the signature ioctl, loads that accelerant; if open, load or `init_accelerant` fails it moves on and ends at `framebuffer`. A native node therefore wins automatically and **failure falls back by itself** (V, `AccelerantHWInterface.cpp:185-361`). No driver-side arbitration is needed | 1.2 |
| `radeon_hd` conflict | None. 1002:1900 is not in its table, and it refuses every DCN-class chip anyway (V) | 1.4 |
| Which surface app_server draws into | **The adopted GOP surface (VRAM 0, 1920x1080, pitch 7680): "variant S".** DC takes the plane on the address already scanned, so there is no copy, no visual jump, no dead-man revert, KDL stays visible, and fail-safe video mode still works. The P1d own-buffer scheme (8 MiB at 32 MiB, "variant A") stays available as optional P2a.7 and is what P2b mode switching will need | 2.4 |
| Bring-up trigger | **First accelerant ioctl** (`VESA_GET_PRIVATE_DATA` / `RDCN_GET_INFO`), not boot, not `open()`. Load stays read-only (P1 plan 9 rule kept); `open()` and the signature ioctl write nothing | 2.1 |
| Accelerant | Stage 1 reuses the base system's **`framebuffer.accelerant`** (the Hyper-V driver does the same with `vesa.accelerant`): zero new user-space code for the first real app_server start. Our own `radeon_dcn.accelerant` (about 350 lines, C) comes after, for the retrace semaphore, device info and later DPMS/modes | 3 |
| Retrace without IRQ | A kernel thread polling `OTG0_OTG_STATUS_FRAME_COUNT` (0x14030) releases the semaphore once per frame; app_server's compositor then paces on it instead of a 16.7 ms timer (V, `Compositor.cpp:210-230`). P1e replaces the poller with the IRQ | 3.5 |
| Double buffering | Not needed: app_server always draws into a malloc back buffer and copies to the front buffer we hand it (V, `AccelerantHWInterface.cpp:640-662`) | 3.4 |
| Write gates | **Keep.** `GATE_COMMIT` brackets the bring-up commit exactly as in P1d; after bring-up the gate is `GATE_CLOSED` so any later DC write is refused and logged. Text commands stay on the misc node for regression, exclusive with the graphics path (one bring-up per boot) | 2.3 |
| Recovery | Boot menu "fail-safe video mode" skips our node (V); "Disable user add-ons" skips loose installs (V); both work because bring-up is lazy and, in variant S, the framebuffer driver and ours scan the same VRAM | 4.3 |
| P1d open items | None blocks P2a. Two small ones are done inside it (CRC off in production; the check fix is dev-tool only) | 2.6 |

## 1. Haiku graphics architecture as it applies

### 1.1 Pieces (V, `Haiku`)

| Piece | Role | Evidence |
|---|---|---|
| Kernel driver (legacy module) | `init_hardware`, `init_driver`, `publish_devices`, `find_device`, `uninit_driver`; publishes names like `graphics/radeon_hd_<bus><dev><fn>`; devfs loads it when `dev/graphics` is probed (a link in `add-ons/kernel/drivers/dev/graphics/` -> `../../bin/<driver>`) | `kernel/drivers/graphics/radeon_hd/driver.cpp:809-870`; box `ls` of `/boot/system/add-ons/kernel/drivers/dev/graphics` (11 links, V) |
| ioctl contract | `B_GET_ACCELERANT_SIGNATURE` returns the accelerant file name; everything else is driver-private (the accelerant talks to the driver by ioctl and clones a shared-info area) | `framebuffer/device.cpp:107-140` |
| Accelerant | add-on `get_accelerant_hook(feature, data)` returning function pointers; lives in `add-ons/accelerants/<signature>` | `accelerants/framebuffer/hooks.cpp` |
| app_server | `AccelerantHWInterface` owns the card fd and the hooks | `servers/app/drawing/interface/local/AccelerantHWInterface.cpp` |

### 1.2 How app_server picks a driver (V)

`Initialize()` (`:185-210`) loops `i = 0, 1, ...`: `_OpenGraphicsDevice(i)` then `_OpenAccelerant(fd)`; on failure it closes and tries the next index.

- `_RecursiveScan` (`:219-250`) walks `/dev/graphics/`, **skipping `/dev/graphics/vesa` and `/dev/graphics/framebuffer`**, and returns the i-th remaining entry. With one native node, index 0 is us.
- `_OpenGraphicsDevice` (`:264-293`) returns `vesa` or else `framebuffer` only when the scan found fewer than `i` devices. Traced for one native node whose accelerant fails: i=0 ours, init fails, close; i=1 `fd = -1`, continue; i=2 `count (1) < 2` so it opens `framebuffer`. **Fallback is automatic** (V by reading; also the path taken by a missing accelerant file, `:296-361`).
- `use_fail_safe_video_mode()` (`:76-90`, safe-mode option `fail_safe_video_mode`, `headers/private/system/safemode_defs.h:12`) skips the scan: app_server goes straight to `vesa`/`framebuffer` and never opens our node.
- `_OpenAccelerant` (`:296-361`): signature ioctl, then `load_add_on` over `B_FIND_PATH_ADD_ONS_DIRECTORY + "/accelerants/<signature>"`, `B_INIT_ACCELERANT` -> `init_accelerant(fd)`. Hooks **required** by `_SetupDefaultHooks` (`:382`): `GET_FRAME_BUFFER_CONFIG`, `ACCELERANT_MODE_COUNT`, `GET_MODE_LIST`, `SET_DISPLAY_MODE`, `GET_DISPLAY_MODE`, `GET_PIXEL_CLOCK_LIMITS`. Optional: `GET_TIMING_CONSTRAINTS`, `PROPOSE_DISPLAY_MODE`, `GET_PREFERRED_DISPLAY_MODE`, `GET_MONITOR_INFO`, `GET_EDID_INFO`, cursor, DPMS, brightness, overlay. `B_GET_ACCELERANT_DEVICE_INFO`, `B_CLONE_ACCELERANT`, `CLONE_INFO_SIZE`, `GET_ACCELERANT_CLONE_INFO` are marked required in `Accelerant.h:32-35` (box header, V) though app_server only calls DEVICE_INFO.
- `SetMode` (`:552-680`): the first (initial) mode switch calls the accelerant; if it fails, `_SetFallbackMode` (`:526`) tries the closest and then every listed mode, and finally `GET_DISPLAY_MODE`. **A one-entry mode list therefore always works.** After the switch it reads `GET_FRAME_BUFFER_CONFIG` and calls `_kern_frame_buffer_update` (`:634`); that syscall rejects user addresses (`frame_buffer_console.cpp:568`, V), so it is a no-op for us. The kernel console is moved only by a driver calling `frame_buffer_update()` itself.

### 1.3 How the EFI framebuffer driver claims the device today (V)

- `framebuffer` is not a PCI driver. `init_hardware` returns B_OK iff the loader left a frame-buffer boot item and **no** VESA mode list (`framebuffer/driver.cpp:51-58`); it publishes `graphics/framebuffer` (`:75`). Box log: `framebuffer: acc: framebuffer.accelerant`; `/dev/graphics` holds only `framebuffer`.
- On `open` it maps the boot frame buffer write-combined, calls `frame_buffer_update()` for the kernel console, fills a `vesa_shared_info` area (current mode from the boot item, EDID from boot item `vesa_edid/v1`) (`framebuffer.cpp:107-149`). Its ioctls: signature, `VESA_GET_PRIVATE_DATA` (shared area id), `VESA_CLONE_FRAME_BUFFER` (`vm_clone_area` into the caller, then `_user_get_area_info`), `VESA_GET_DEVICE_NAME` (`device.cpp:107-140`).
- The box log shows the boot frame buffer area already carries memory type 0x20000000 (write-combining, I from the constants) when the driver maps it again: `assuming memory type 20000000 for overlapping 0x7c00000000, 0x7e9000` (V, syslog).
- The accelerant (`accelerants/framebuffer/`) is a 24 KB file already on the box (V). It needs only the shared area: `create_mode_list` makes **one** mode from `current_mode` (`mode.cpp:50-72`), `set_display_mode` accepts only that mode (`:97-105`), `get_frame_buffer_config` returns the cloned area and `bytes_per_row` (`:130-140`), `retrace_semaphore` returns -1 (`accelerant.cpp`, hooks table `hooks.cpp`). It has no cursor, no DPMS, no PROPOSE hooks.

So "taking precedence" costs nothing: publish a node under `/dev/graphics` that is not named `vesa`/`framebuffer`.

### 1.4 `radeon_hd` and 1002:1900 (V)

`radeon_hd` matches vendor 0x1002 + class display/VGA + an id in `kSupportedDevices`; the table has no 0x1900 (nor 0x15bf). Even for listed Raven/Renoir ids, anything `>= RADEON_RAVEN` is skipped with a message because DCN cannot be driven by its AtomBIOS path (`driver.cpp:680-715`). Box syslog has `radeon_hd: init_hardware` and no device line (V). The older `radeon` driver reports "no supported devices found" (V). No other driver binds; no conflict, nothing to blocklist.

### 1.5 The shared-info and clone pattern (V)

Driver creates an area `B_FULL_LOCK ... B_CLONEABLE_AREA`, hands its id out by ioctl; the accelerant `clone_area()`s it (`framebuffer.cpp:96-103`, `accelerants/framebuffer/accelerant.cpp` `init_common`). Clone info for `B_CLONE_ACCELERANT` is the device name (`B_PATH_NAME_LENGTH`). The frame buffer is cloned by the driver (`vm_clone_area`, kernel-only symbol, used by `framebuffer` and `hyperv`) or, as `intel_extreme` does, mapped with `B_CLONEABLE_AREA` so the accelerant can `clone_area` it. **A kernel semaphore handed to app_server must be given to its team** (`set_sem_owner`): `intel_extreme.cpp:429-436` ("userland apps cannot acquire kernel semaphores"); `s3/driver.cpp:370`, `via/driver.c:685` do the same.

## 2. Kernel side

### 2.1 What exists and what changes

Today (V, `src/kernel/host.c`): load is read-only (`init_driver` `:421-507`, ends with `sReady = gate && vbios && fw && carve`, `:501`); one text command per boot, gated by `atomic_test_and_set(&sCommandRan)` (`:1428`); the whole bring-up lives inside `cmd_hwinit` (`:1268-1315`: PSP load, `create(HWINIT)`, `detect_links`, then `run_plan` `:1123` which mixes the real commit with test reporting); `rdcn_control` returns `B_DEV_INVALID_IOCTL` (`:1348`); publishes `misc/radeon_dcn` and `misc/radeon_dcn_trace` (`:112`); `free_all` leaks the DC after a commit (`:274-282`, no unload until P1f).

| Change | Detail | Size (I) |
|---|---|---|
| **`rdcn_bringup()`** | extract from `cmd_hwinit`/`run_plan`: checks (`p1a_check_gate`, `psp_checks`), `worker_start`, `psp_load_dmcub` (GATE_DMUB), `create(HWINIT)`, `detect_links` (GATE_DDC), `adopt_boot` + EDID timing check, `set_mode(ADOPT, plane on the adopted surface, DCN_SETMODE_NO_CRC)` under `GATE_COMMIT`, then `GATE_CLOSED` and a final `p1a_check_gate`. State machine `IDLE -> BUSY -> UP / FAILED` under a mutex; FAILED is sticky (reboot to retry, same policy as `sCommandRan`). Stage log lines unchanged (they already `dprintf`, `report()` `:149`). | ~150 |
| **Trigger** | `RDCN_GET_INFO` and `VESA_GET_PRIVATE_DATA` call `rdcn_bringup()` once (any later call returns the state). `open()`, `B_GET_ACCELERANT_SIGNATURE`, `VESA_GET_DEVICE_NAME` never write. The ioctl runs in app_server's thread; DC runs on the existing worker (`host_run_big_stack`) | ~40 |
| **ioctl layer** | `rdcn_control` (`:1348`): `B_GET_ACCELERANT_SIGNATURE` (`user_strlcpy`), `VESA_GET_PRIVATE_DATA`, `VESA_CLONE_FRAME_BUFFER`, `VESA_GET_DEVICE_NAME` (values `B_DEVICE_OP_CODES_END + 1..3`, `headers/private/graphics/vesa/vesa_info.h`), later `RDCN_GET_INFO`, `RDCN_GET_RETRACE_SEM` (`+0x100`). Every user pointer through `user_memcpy`/`user_strlcpy` (V pattern, `framebuffer/device.cpp`) | ~120 |
| **Shared area** | `create_area(... B_CLONEABLE_AREA)` holding `vesa_shared_info` first (so `framebuffer.accelerant` works unchanged) plus an `rdcn` tail (live timing + clock, 256 B EDID, retrace sem id, vram size). Filled after bring-up: `current_mode` {1920x1080, B_RGB32}, `bytes_per_row` 7680, EDID block 0 into `edid_info`, `has_edid`. `vesa_info.h` may not compile as C (I): then restate the ~20-line struct in `host.h` with a `_Static_assert` on its size | ~60 |
| **Frame buffer area** | `map_physical_memory(BAR0 phys, 8 MiB, B_ANY_KERNEL_ADDRESS \| B_WRITE_COMBINING_MEMORY, B_KERNEL_READ_AREA \| B_KERNEL_WRITE_AREA \| B_CLONEABLE_AREA)` (same call as `scanout.c:fill`, V). `VESA_CLONE_FRAME_BUFFER` needs `vm_clone_area` and `_user_get_area_info` (private prototypes declared by hand; `vm/vm.h` is C++, I) | ~40 |
| **Publish** | `publish_devices` returns the graphics node `graphics/radeon_dcn_<bus><dev><fn>` (radeon_hd naming) only when `sReady` at load, else only the misc nodes: a failed load-time check means app_server never sees us. Move the driver link from `dev/misc` to `dev/graphics` (P1 plan 11.0); the misc nodes keep being published from the same driver (I: devfs registers published names whatever the link directory; confirm in P2a.1) | ~30 |
| **Production commit flag** | `DCN_SETMODE_NO_CRC` (ABI: a flag value, like P1d): skip `dc_stream_configure_crc` (`dc_backend.c:902`); CRC is a test instrument and was left on after P1d (8c item 4) | ~10 |
| **Surface rule** | `scanout_valid` (`scanout.c:263`) accepts, besides `[8, 64) MiB`, exactly the surface `adopt_boot` returned (offset, pitch, size). VRAM policy stays in the host | ~20 |
| **Retrace poller** | 3.5 | ~60 |
| **Driver settings** | `load_driver_settings("radeon_dcn")` in `init_hardware`: `disabled` (return B_ERROR: not loaded), `fail_at` (`checks`/`dmub`/`create`/`hwinit`/`detect`/`commit`, fault injection for P2a.3), `stop_after` (same names, P2a staging). The file is `~/config/settings/kernel/drivers/radeon_dcn` (I: the box has the directory with a `kernel` file, V; the API was not exercised) | ~40 |
| **Reload guard** | a driver binary replaced on disk is reloaded at the next `devices_used == 0` (`legacy_drivers.cpp:1284-1286`, `binary_updated`, V), i.e. `uninit_driver` then a fresh `init_driver` over a live DC. Guard: at bring-up end create a named kernel area `radeon_dcn up`; `init_driver` finding it (`find_area`) refuses to publish the graphics node and logs "reboot". Install = copy then reboot (as the P1 flow already does) | ~20 |

Total about 600 lines of kernel code, mostly moves; no change to `dcn_backend_ops` (one flag).

### 2.2 Boot-time versus first-open versus first-accelerant-ioctl

| Option | For | Against |
|---|---|---|
| Boot (`init_driver`) | simplest; DC ready before app_server | breaks the "no write at load" rule (P1 plan 9); a hang or abort happens before any fallback exists; **fail-safe video mode would still find our bring-up done** (and, in variant A, the GOP buffer no longer scanned: blank) |
| First `open()` | lazy | `open()` is also what `Initialize()` does to probe every node; report-only/fallback stages could not avoid the writes |
| **First accelerant ioctl (recommended)** | writes only when a real consumer wants the display; no accelerant file or init failure before it means zero writes; fail-safe mode never gets there (V 1.2) | the ioctl blocks app_server's startup for the bring-up time (hwinit 80 ms, commit+plane 55 ms, detect ~30 ms per link, V in P1c/P1d; PSP/DMUB load time is not recorded in the docs, to be measured in P2a.2) |

### 2.3 Gates, safety, revert, failure, unload

- **Write gates stay** (`GATE_DMUB`, `GATE_SMU`, `GATE_OPEN`, `GATE_DDC`, `GATE_COMMIT`; `trace.c` `allowed()`, `:420-520`). They are a seatbelt that already passed 3 committed runs with 0 refusals (8b-8e). Production sequence: `DMUB -> (SMU/OPEN inside create) -> DDC -> COMMIT -> CLOSED`. After `CLOSED` every DC write is dropped and counted; the later services (poller, EDID read, status) only read. `GATE_PLAN`/`GATE_DRY` and the text commands remain for regression (`plan`, `commit`, `plane`, `flips`, `soak`), refused with `B_BUSY` once either path ran.
- **Failure inside bring-up** (return the error from the ioctl; app_server falls back, V 1.2):

| Failure at | Hardware state (V from P1b-P1d) | Fallback picture |
|---|---|---|
| checks, PSP/DMUB load, `dc_create`, `dc_hardware_init`, detect | lit path untouched: hard-deny set and gates kept it (P1c.2b, P1c.3: scanout gate PASS) | GOP buffer, as today |
| commit refused/aborted (`trace_commit_abort` makes every later write refuse, `trace.c:296`) | OTG/DIG hard-deny held in all runs; HUBP0 address unchanged in variant S (I: the plane config under it may be half programmed; **unproven, P2a.3 injects it**) | same VRAM, still scanned |
| plane commit succeeded, final gate check fails | log, mark FAILED, error out | same VRAM |

  No unrecoverable state is known, but a failed commit cannot be rolled back (SMU/DMUB side effects, P1d 6.3), so a failure after the commit leaves PMFW/DC clocks changed until reboot. The framebuffer fallback does not care.
- **Revert / dead-man (6.3) in production.** Variant S: nothing to revert, the surface is the one the GOP used; the timer stays a dev-command feature. Variant A: `revert()` (writes HUBP0 back, `host.c:621`) becomes an ioctl-callable "give the screen back" used when app_server closes the device last; only HUBP0's address is restored (8c item 3), reboot is the real fallback. App_server hung or killed: the last picture stays on screen (as with `framebuffer` today); the launch_daemon restarts it, it re-runs `Initialize()`, our state is already UP, bring-up is not repeated.
- **Unload/destroy (P1f).** Not needed: legacy drivers are unloaded only when they publish nothing or via the `binary_updated` path (`legacy_drivers.cpp:285-356`, `:1284-1310`, V), never on a plain last close. Keep "no unload after a commit"; `uninit_driver` (`:1317`) keeps leaking the DC and only stops the poller thread and the PSP ring; the reload guard of 2.1 covers the accidental reload. P1f stays after P2a.
- **In-flight watch.** A 60 s post-bring-up sampler (the existing `sample_lit_path`, `host.c:828`, moved to a background thread so the ioctl returns) logs OTG0 timing, frame rate, HUBP0 address, underflow flags, SMU response to syslog. Underflow is the main new risk (6, R3).

### 2.4 Variant S versus variant A (decision 1)

| | S: adopted GOP surface (VRAM 0, 0x7e9000 B) | A: own buffer (VRAM 32 MiB, P1d) |
|---|---|---|
| First frame | already on screen, no copy | needs GOP copy: P1d.5's fill took **5.16 s** (8e; BAR0 reads), so it would be a 5 s start delay unless read with `movntdqa` (I: untried) or skipped for a black frame |
| Visible jump | none | plane switch to a copy; seamless in P1d, but app_server's repaint follows |
| Plane commit risk | same-address plane add (`hubp2_is_flip_pending` equal address: not pending, I); needs a dry `plan` with this surface (P2a.2a) | proven 3x on hardware |
| Revert story | none needed | HUBP0 revert (partial) |
| KDL / `frame_buffer_update` | boot console already points there: **KDL stays visible** | driver must call `frame_buffer_update(our kernel mapping)`; if it fails KDL is invisible |
| Fail-safe video mode | works (same VRAM) | blank if the plane already moved (eliminated by lazy bring-up only if app_server did not trigger it) |
| Needed later | no | yes for P2b (modes other than the GOP's allocate buffers in [8, 64) MiB) |

Recommendation: **S for P2a**, A as the optional P2a.7 once S is stable. In S the "driver's buffer" is the one the driver adopted and DC now owns; app_server draws into it through our cloned area.

### 2.5 Mode, EDID, format facts for the shared area (V)

Adopt at load (P1d 1): 1920x1080, OTG total 2100x1130, 142 380 kHz, hsync +/-, vsync -/+ per OTG polarity registers, surface ARGB8888 linear pitch 7680, conn 1 (HDMI-A driven as DVI), sink `Kiwi-1920A` with a 256 B EDID whose preferred DTD equals the live timing (8a, 8e). `read_edid` returns 256 B; the accelerant's `B_GET_EDID_INFO` takes `edid1_info` (128 B, `framebuffer/mode.cpp:112-125`), so only block 0 goes in the shared area. Colour space `B_RGB32`; the GOP alpha byte is ignored because the plane has `per_pixel_alpha = false` (P1d 5.2).

### 2.6 P1d open items (8e) versus P2a

| Item | Blocks P2a? | Plan |
|---|---|---|
| 1 "unchanged" check after a 2-frame flip | no (dev tool only) | fix when `flips`/`soak` are next run |
| 2 `0x0ea98` plan vs real | no; not on the commit/flip path of any real run | stays open; answered in 5b: same-address does not change it (plan 0x00050006, real 0x00010007, as in P1d); cause of the plan/real difference still open |
| 3 revert restores only HUBP0 | only variant A | irrelevant in S |
| 4 CRC left on | no | `DCN_SETMODE_NO_CRC` in production (2.1) |
| 5 trace ring wrap | no: bring-up writes about 700 (hwinit 125, detect 97, commit 93, plane 275, 8b-8e) and the gate is closed afterwards | none |
| 6 FMT dither unchecked | **watch item**, not a blocker | P2a.4 includes a user gradient check on the real desktop (dither/truncation difference would show as banding; unknown 0 over 465 positions showed determinism only) |
| 7 `OTG_STATUS` bits, 8 report overflow, 9 "0 frame" latencies | no | ignore |
| 10 P1d.6 full modeset | no (native mode only) | belongs to P2b |

## 3. Accelerant design

### 3.1 Two steps

1. **Stage 1 (P2a.4): `framebuffer.accelerant`.** The driver answers the signature with `framebuffer.accelerant` and implements the three VESA ioctls. Behaviour on hardware = today's, plus DC owning the pipe. Pacing stays "a timer" (retrace -1, V, `hooks.cpp` and the box log `compositor paced by a timer`).
2. **Stage 2 (P2a.5): `radeon_dcn.accelerant`**, C, one file, ~350 lines, derived from the framebuffer accelerant (MIT, Axel Doerfler / Jessica Hamilton notices kept; `license_gate.sh` must see the grant). Adds the retrace semaphore, a real device-info string, the live EDID DTD timing in the mode, and the hook for later DPMS. It cannot be built by the current Meson cross file (C only, kernel link): add `lib/libroot.so` to `tools/sync_haiku_sysroot.sh` (scp only), a `shared_module` target with `-nostdlib -shared -Wl,-soname` against it, and the licence entry. Building on the box is excluded (1 GiB volume, 353.7 MiB free, V `df`; project rule).

### 3.2 Hook set

| Hook | P2a behaviour |
|---|---|
| `INIT_ACCELERANT(fd)` | `RDCN_GET_INFO` (this is the bring-up trigger), clone the shared area, clone the frame buffer, build the one-entry mode list; any failure returns an error and app_server falls back |
| `UNINIT_ACCELERANT`, `ACCELERANT_CLONE_INFO_SIZE` (= `B_PATH_NAME_LENGTH`), `GET_ACCELERANT_CLONE_INFO` (ioctl `VESA_GET_DEVICE_NAME`), `CLONE_ACCELERANT` | as `framebuffer`: clone opens `/dev/<name>`, clones the shared area read-write and the mode list read-only; the clone never triggers bring-up (state is UP) |
| `GET_ACCELERANT_DEVICE_INFO` | name `Radeon 780M (DCN 3.1.4)`, chipset `Phoenix`, `memory` = carve-out size |
| `ACCELERANT_MODE_COUNT` / `GET_MODE_LIST` | **1 mode**: the live timing (from the EDID DTD whose timings equal the OTG values, the same check `run_plan` makes, `host.c:1140-1160`), `space B_RGB32`, `virtual` 1920x1080, `h/v_display_start` 0. Only settable modes are listed (see 3.3) |
| `GET_DISPLAY_MODE` | the live mode |
| `SET_DISPLAY_MODE` | `B_OK` if geometry, space and display start equal the live mode (nothing to do: no `set_mode`, no blink); otherwise `B_BAD_VALUE`. P2b replaces this with `set_mode` (ADOPT when the timing equals the live one, the full path otherwise) |
| `GET_FRAME_BUFFER_CONFIG` | `frame_buffer` = cloned area address, `frame_buffer_dma` = NULL, `bytes_per_row` = 7680 |
| `GET_PIXEL_CLOCK_LIMITS` | low = high = live clock for the live geometry, else `B_BAD_VALUE` |
| `GET_EDID_INFO` | `edid1_info` from the shared area, version `EDID_VERSION_1` |
| `ACCELERANT_RETRACE_SEMAPHORE` | 3.5 |
| `PROPOSE_DISPLAY_MODE`, `GET_TIMING_CONSTRAINTS`, `GET_PREFERRED_DISPLAY_MODE`, `GET_MONITOR_INFO` | omitted (optional, V; the framebuffer accelerant omits them too). Revisit if the Screen preferences panel misbehaves |
| cursor hooks | omitted: `fAccSetCursorShape/Bitmap` NULL gives app_server's **software cursor** (`AccelerantHWInterface.cpp:1231-1315`, V). Hardware cursor = `set_cursor` backend op, P2b |
| DPMS (`DPMS_CAPABILITIES`/`DPMS_MODE`/`SET_DPMS_MODE`) | omitted: app_server returns `B_UNSUPPORTED` (`:1010-1029`); backend `set_dpms` stays a stub |
| 2D engine, overlay, brightness | none |

### 3.3 Mode list from EDID, native only

The list is built from the sink EDID but filtered to what can actually be set: the DTDs and CTA VICs whose timing equals the live OTG timing. On this sink that is the preferred DTD. Listing modes that fail on `SET_DISPLAY_MODE` would make app_server's `_SetFallbackMode` (`:526`) walk the list on the first switch; listing only settable modes keeps it to one call. When P2b lands, the full EDID list goes in and non-native modes take the blanking path.

### 3.4 Front buffer, double buffering, tearing (V)

`SetMode` always (re)creates a malloc `fBackBuffer` of B_RGBA32 and `_CopyBackToFront` converts/copies damaged rows into the accelerant's front buffer (`AccelerantHWInterface.cpp:640-662`; `IsDoubleBuffered()` is `fBackBuffer.IsSet()`, `:1373`). Our surface is the **front** buffer; the driver needs no second buffer. This Renku app_server also has a `Compositor` thread: with a retrace it builds the frame first and copies the changed regions right after the retrace, otherwise a 16 667 us timer (`Compositor.cpp:33, 170-230`, V). The copy still writes the scanned surface directly, so tearing is reduced, not removed; **page-flipping presentation needs app_server cooperation and is out of P2a** (the P1d A/B flip machinery stays unused by app_server). Write-combined VRAM writes at 60 Hz full-screen are about 0.5 GB/s (I).

### 3.5 Retrace semaphore without an IRQ

The driver creates `sem_id` (count 0) at bring-up end. `RDCN_GET_RETRACE_SEM` does `set_sem_owner(sem, caller team)` (V pattern, 1.5) and starts a kernel thread `radeon_dcn vblank` (priority `B_URGENT_DISPLAY_PRIORITY`): it reads `OTG0_OTG_STATUS_FRAME_COUNT` (0x14030 bits 23:0, `host.c:OTG0_FRAME_COUNT`, V, the sampler reads it) and, on a change, `get_sem_count()` and, only when the count is negative (a waiter is blocked), `release_sem_etc(sem, -count, B_DO_NOT_RESCHEDULE)` (exactly `intel_extreme.cpp:73-82`, V), so the count never accumulates. To avoid 1 kHz wakeups it sleeps to about 14 ms after each edge and then polls every 250 us; the frame period is known (16.67 ms). Reads go through `host_rd32` (no gate involved). The accelerant returns the sem id; `WaitForRetrace` (`AccelerantHWInterface.cpp:999`) returns B_OK or B_TIMED_OUT and the compositor then reports "paced by the vertical retrace". If the thread misses frames the compositor merely waits its 16.7 ms timeout. P1e replaces the thread with the vblank interrupt.

### 3.6 Mode switch from the GOP buffer to ours

Variant S has none: app_server's first `SET_DISPLAY_MODE` is a no-op and its first frame goes over the GOP picture in place (the boot splash is replaced by the desktop as it is today). Variant A (P2a.7): fill A with the GOP copy before the plane add (the `scanout_fill` path, 5 s with the current read; try `movntdqa` in the kernel FPU wrapper, `backend/dc/fpu.c`) or accept a black frame; the plane switch itself was seamless in P1d.

## 4. Packaging, install, recovery

### 4.1 Layout (.hpkg, P1 plan 11.3 updated)

```
add-ons/kernel/drivers/bin/radeon_dcn                        1.7 MB (V box: radeon_dcn 1 700 704 B)
add-ons/kernel/drivers/dev/graphics/radeon_dcn -> ../../bin/radeon_dcn    (V: same shape as the 11 shipped links)
add-ons/accelerants/radeon_dcn.accelerant                    (P2a.5; stage 1 needs none)
bin/radeon_dcnctl                                            dev tool, optional
radeon_dcn_firmware (separate): data/firmware/amdgpu/{dcn_3_1_4_dmcub.bin, psp_13_0_4_ta.bin, psp_13_0_4_toc.bin}   610 KB (V)
```

`.PackageInfo`: `requires haiku >= hrev60107`; `provides radeon_dcn`; `suggests radeon_dcn_firmware`. Without the firmware files `psp_prepare` fails, `sReady` is false and no graphics node is published (2.1): the package is harmless. `meson install --destdir` into a staging dir, then `package create` (the `package` tool is on Haiku; creating one on the box from a scp'd staging dir is about 2 MB, still a project-rule question: decision 9). Kernel add-ons are read from `/boot/system/packages` (system hierarchy; `~/config/packages` is not available that early, I).

### 4.2 Loose install for testing (no package)

Today the box has `/boot/system/non-packaged/add-ons/kernel/drivers/bin/{radeon_dcn,amdgpu_p0}` and `dev/misc/radeon_dcn` (V). Change for P2a: remove `dev/misc/radeon_dcn`, add `dev/graphics/radeon_dcn -> ../../bin/radeon_dcn` (same `.new` + `mv` install as before, then reboot, never a live swap: 2.1 reload guard); accelerant to `/boot/system/non-packaged/add-ons/accelerants/radeon_dcn.accelerant` (the directory does **not** exist yet, V `ls`; create it; app_server searches `B_FIND_PATH_ADD_ONS_DIRECTORY`, which includes the non-packaged dirs, I). Firmware already at `/boot/system/non-packaged/data/firmware/amdgpu/` (V).

### 4.3 Recovery matrix

| Situation | Action | Verified? |
|---|---|---|
| desktop never appears / app_server loops | reboot, boot loader menu, "Use fail-safe video mode": `AccelerantHWInterface` skips the scan and uses `framebuffer` (V code). Our driver is loaded but never brought up (lazy bring-up), so the GOP surface is untouched (S: even if it had been, same VRAM) | code V; EFI menu item present (`boot/platform/efi/menu.cpp:37`, V); behaviour V in 5d (use the toggle, not the mode picker) |
| driver crashes at load | loader menu "Disable user add-ons": `DirectoryIterator` skips the first 3 of 4 driver paths, i.e. user and **system non-packaged** (`legacy_drivers.cpp:941-950`, V). Covers loose installs only | V |
| driver installed as a system package | that safe-mode switch does not skip `/boot/system/add-ons`; use fail-safe video mode (lazy bring-up makes it enough for display faults), or the loader's package-state selection (I: not checked), or `settings: disabled true` (2.1) over ssh/console | partly I |
| remote | `ssh haiku780 'rm .../dev/graphics/radeon_dcn; shutdown -r'`; or `echo disabled true` into `~/config/settings/kernel/drivers/radeon_dcn` | I (settings API) |
| picture wrong after bring-up, ssh up | `shutdown -r`; nothing is written to disk, the GOP restores at power-on (P1 plan 9) | V (every P1d stage ended so) |
| app_server killed | launch_daemon restarts it; state stays UP; picture persists meanwhile | U, twice (5d; not in the saved logs) |

Disk: the box boot volume is 1.0 GiB, 353.7 MiB free (V `df`). The add-on, accelerant and firmware add 2.3 MB. Build never happens there (WSL cross build).

## 5. Stages

**A** = agent (build, offline, read-only or dry). **U** = user present at the monitor with a second terminal on `tail -f /var/log/syslog`. Reboot between stages. Dry and read-only first. Size = lines of new C (I).

| Step | What | Exit criterion | Who | Risk | Rollback | Size |
|---|---|---|---|---|---|---|
| **P2a.0** build (built, 423b334) | kernel changes of 2.1 except the poller: `rdcn_bringup`, ioctl layer (signature + VESA trio), shared area, frame-buffer area, publish rule, `DCN_SETMODE_NO_CRC`, surface rule, settings (`disabled`, `fail_at`, `stop_after`), reload guard; `scanout_selftest` and a selftest for the state machine with a fake backend | `-Werror` build, `check_build.sh` gates, `license_gate.sh`, `selftest` passes, size and stack gates unchanged; `nm` shows no new undefined kernel symbols except `vm_clone_area`, `_user_get_area_info` (both exported, used by `framebuffer`, V) | A | L | none | ~450 |
| **P2a.1** publish only (**DONE**, 5a) | install with bring-up unreachable (build flag or `stop_after = none`); node `/dev/graphics/radeon_dcn_<bdf>` published; **no accelerant installed** | reboot: `ls /dev/graphics` lists ours plus `framebuffer`; syslog shows our signature line, then `framebuffer: acc: framebuffer.accelerant`; desktop identical to today and `compositor paced by a timer`; trace seq stays 0 (no register write); `/dev/misc/radeon_dcn` still answers (confirms 2.1 "published names independent of link dir") | A (install, reboot, read) | L | remove link, reboot | ~0 |
| **P2a.2a** dry `plan` on the adopted surface (**DONE**, 5b) | the P1d `plan` run with surface = adopted GOP surface under `GATE_PLAN` (2b hwinit writes real as in `plan`; commit dropped) | trace review: no hard-deny change, same classes as 8a; the HUBP0 address write is value-identical; record whether `0x0ea98` and the flip-pending check behave; REG_WAIT timeouts expected as in 8a | A (run), A (review) | L-M | reboot | ~40 |
| **P2a.2b** real `adopt` command (variant S) (**DONE**, 5b) | new text command `adopt <s>`: `detect` bring-up, then `set_mode(ADOPT, plane on the GOP surface, NO_CRC)` under `GATE_COMMIT`, then background sampler for `<s>` s; **the normal desktop (framebuffer driver, app_server running) stays live** | user: no blink, desktop unchanged and live (drag windows, open a video) for 30 min; hard-deny 0; underflow 0; frame rate 60 +- 2; SMU resp 1; then the **load test** (all CPUs busy plus a memory-bandwidth hog; UMA carve-out is system DRAM, I) with underflow counters; scanout gate PASS | U | **M-H** (first plane commit under a live app_server; same-address plane) | reboot | ~80 |
| **P2a.3** fault injection through the real path (**DONE**, 5c) | ioctl trigger live; settings `fail_at = dmub, create, hwinit, detect, commit` one boot each; **the accelerant is `framebuffer.accelerant` selected by signature** | each boot: bring-up returns the error, app_server falls back to `framebuffer` (the log shows both signature lines), desktop up, picture intact, trace shows no write after the failing step (`commit`: refused after the abort) ; also `disabled true` boot: no node; fail-safe video boot: our node never opened | U (light) | M | remove setting, reboot | ~0 |
| **P2a.4** first real start, `framebuffer.accelerant` (**DONE**, 5d) | no failure injection; signature `framebuffer.accelerant`; bring-up at `VESA_GET_PRIVATE_DATA`; app_server draws into our cloned area (variant S) | desktop up; syslog `desktop is composited` + `paced by a timer` (as today); `OTG0`/`HUBP0`/DIG snapshot equal to load, sampler PASS; **user checks**: no blink at app_server start, a gradient strip and the colour patches look as before (FMT dither, colour range), WebPositive/video playback; `killall app_server` twice: restarts, no second bring-up (state UP); 3 reboots; one fail-safe video boot | U | **M** | remove link, reboot; fail-safe boot | ~0 |
| **P2a.5** `radeon_dcn.accelerant` + retrace (**DONE**, 5e) | build the accelerant (3.1, 3.2) and the poller (3.5); signature `radeon_dcn.accelerant`; install loose, create the accelerants dir | desktop up; syslog `compositor paced by the vertical retrace`; mode list 1 entry, `GET_EDID_INFO` returns the sink EDID (Screen panel shows it); retrace period 16.67 ms +- 0.3 over 10 min (a log in the poller); poller CPU < 1%; a missing/corrupt accelerant falls back (test once with the file removed, then with a copy that returns B_ERROR in init) | A (build), U (run) | M | switch signature back or delete the file, reboot | ~400 (350 accelerant + 60 poller, + Meson/sysroot 30) |
| **P2a.6** soak, packaging, exit (**DONE**, 5f) | 1 h normal use incl. video and window dragging, 30 min under CPU/memory load, 3 cold boots from the **package** install; `radeon_dcn` and firmware `.hpkg` built | **P2a exit:** underflow 0, sampler PASS, no KDL, no visible artefact, app_server restart and fail-safe boot both work, package installs and boots without the loose files | U | M | remove package, reboot | ~60 (recipe) |
| **P2a.7** (optional) own buffer, variant A | `scanout_buffer`/`scanout_fill` at 32 MiB, GOP copy (with `movntdqa` read), `frame_buffer_update`, `revert` ioctl, `set_surface` once | no blink, copy under 1 s or a black frame accepted; KDL visible; fail-safe boot still shows a picture; revert works | U | H | revert, reboot | ~150 |

Risk labels: L no write or only proven writes; M proven writes in a new setting; H first time on this path.

## 5a. Results: P2a.1 (V, `ssh haiku780`, `p1c-dc` @ 423b334, 2026-11-21)

Logs (agent scratchpad): no dedicated `p2a1_*` file. The same configuration (`stop_after none`, no failure injection) is the boot header of `p2a2b_adopt_report.txt` and `p2a2b_load_report.txt` and the whole of `p2a3_restored.txt` (the boot after P2a.3 with the settings put back; the syslog line numbers below are that file's). The P2a.1 boot's own result is from the session (U); the lines below are the same code path (I).

### P2a.1 publish only (DONE)

| Item | Result |
|---|---|
| Nodes | `/dev/graphics`: `framebuffer`, `radeon_dcn_650000`; `/dev/misc`: `radeon_dcn`, `radeon_dcn_trace`. Node line (1410): `P2a graphics node /dev/graphics/radeon_dcn_650000: published; signature framebuffer.accelerant, bring-up at the first VESA_GET_PRIVATE_DATA; settings: fail_at -, stop_after none`. **One driver publishes both a `graphics/` and a `misc/` name** (answers the section 8 devfs question) |
| app_server path | opened our node first: `radeon_dcn: acc: framebuffer.accelerant` (1428); the bring-up answered `stop_after none: stopped before checks` and `FAILED, sticky until reboot (Operation not allowed) after 1048 us; worker stack high water 0; writes done 0 refused 0` (1430-1431); app_server then fell back: `framebuffer: acc: framebuffer.accelerant` (1434). Both signature lines, in that order |
| Desktop | `desktop is composited` (1440), `compositor paced by a timer` (1442); identical to today (U) |
| Writes | **0 done, 0 refused**; scanout gate PASS at load (1386); the node answered the signature and nothing touched hardware |
| Accelerant | none of ours installed; the signature answered is `framebuffer.accelerant` |

**Exit (section 5 P2a.1): met** on every term, including "`/dev/misc/radeon_dcn` still answers" (the same boots ran `adopt` and read the trace device through it).

## 5b. Results: P2a.2 (V, `ssh haiku780`, `p1c-dc` @ 32050dd, 2026-11-21)

Logs (agent scratchpad): `p2a2a_plan_{report,trace_raw,rc}.txt` (dry), `p2a2b_adopt_report.txt` (`adopt 1800`, written 11:32), `p2a2b_load_report.txt` (`adopt 900` under load, written 12:49). Committed excerpt: `docs/trace/p2a2-adopt.txt` (settings and node line, dry-run summaries and key writes, adopt summaries and key writes, the sampler every 300 s and the verdicts). The state-machine self-test with the fake backend (`p2a2_selftest2.txt`): PASS.

### P2a.2a `plan-adopt` (dry, every write dropped, DONE)

| Item | Result |
|---|---|
| Surface | plane on the adopted GOP surface MC 0x8000000000 (= load-time HUBP0), the scanout validator accepts it; EDID preferred DTD equals the load-time adopt: yes |
| `set_mode(ADOPT \| NO_CRC)` | No error, **1.59 s** (1593526 us; DMUB and REG_WAIT timeouts, as in 8a); REG_WAIT timeouts **2** (`optc3_lock` line 128, `mpc3_power_on_ogam_lut` line 184), deny list hits 0 |
| Hooks | `enable_accelerated_mode` 1, `init_pipes` 1, `resync_fifo_dccg_dio` 1; `enable_stream_timing`, `enable_tmds_link_output`, `enable_stream`, `unblank_stream` 0 (as 8a) |
| GATE_COMMIT, commit part | 93 writes: open 71, same value 14 (hard-deny registers 2), trigger 2, DIG1 FE stereosync 2, plan budget 2, DMUB 2; refused 0, hard-deny 0 (equals the P1d.2 plan run, 8b) |
| GATE_COMMIT, plane part | 267 writes: open 169, same value 35, trigger 6, plane budget 37, DMUB 2, SMU plane allowlist 18; refused 0, hard-deny 0; DMUB allowed 3, refused 0. Total **360 dropped** (`trace: 360 register writes attempted, 0 written, 360 refused`) |
| HUBP0 address write | **value-identical**: `[0x0eb2c]` 0x80 -> 0x80 and `[0x0eb28]` 0 -> 0, both "same value" (seq 590/591) |
| `0x0ea98` | seq 579, 0 -> **0x00050006** (the plan value of 8c item 5; the real run writes 0x00010007, below) |
| `flip_status` | No error, in use 0x0, pending **0**: with the address unchanged the dropped flip has nothing to latch, as the log's own comment predicts; `get_vblank` count 1533 |
| Sampler 60 s | PASS (frame rate, HUBP0 address, OTG0/DIG1/HPD1 all unchanged); scanout gate PASS after the run and after the 60 s |

**Exit (section 5 P2a.2a): met.** No hard-deny change, the same classes as 8a/8b, the HUBP0 address write is value-identical, the REG_WAIT timeouts are the expected ones; `0x0ea98` and the flip-pending check are recorded above.

### P2a.2b `adopt 1800` (idle, real, the framebuffer desktop live, DONE)

| Item | Result |
|---|---|
| User at the monitor | **no blink; the desktop worked normally for the 30 min** (U). Dragging windows and a video are not itemised in the run notes (I: covered by "worked normally") |
| Bring-up | `adopt: UP (No error) after 706587 us`, **0.71 s** from the first step to UP (checks 36 ms, DMUB/PSP load about 0.24 s, `dc_create` + `dc_hardware_init` 83 ms of which the core 10 ms, detect 40 ms over 4 links, `set_mode` 45 ms; the remaining ~0.27 s is not itemised in the log, I: report printing; the step times are derived from the p2a3 `fail_at` boot times); worker stack high water 5864 of 131072 B; **665 writes done, 0 refused** |
| `set_mode(ADOPT \| NO_CRC)` | No error, 45.2 ms (commit 8.7 ms, plane add 18.6 ms); seamless flag 1 after the commit, 0 after the plane add; `bios is_accelerated_mode` 1 |
| GATE_COMMIT, commit part | **93 writes** (seq 303-395): open 71, same value 15, trigger 2, DIG1 FE stereosync 1 (seq 373, `0x1592c` 0x01000000 -> 0x01000100, bit 8), plan budget 2, DMUB 2; refused 0, hard-deny 0. **Identical to 8b** |
| GATE_COMMIT, plane part | **269 writes**: open 171, same value 37, trigger 6, plane budget 35, DMUB 2, SMU plane allowlist 18 (6 messages); refused 0, hard-deny 0, dropped 0; DMUB allowed 3, refused 0. 8e had 275 (plane budget 42, same value 36): the difference is the same-address plane (I) |
| HUBP0 address, `0x0ea98` | `[0x0eb2c]` 0x80 -> 0x80 and `[0x0eb28]` 0 -> 0 **same value** (seq 592/593), as in the dry run; `0x0ea98` 0 -> **0x00010007** (seq 581), **the real P1d value** (8c item 5); the plan run's 0x00050006 stays plan-only |
| Scanout gate | PASS after the commit (`hard-deny hits 0; lit path clean; scanout gate after: PASS; write gate closed`); no gate line is printed after the sampler (I: nothing writes after it) |
| Sampler 1800 s | **PASS after 1800 of 1800 s**: frame rate outside 60 +- 2/s 0 (59 or 60 fps in every 30 s line), HUBP0 not 0x8000000000 0, OTG0/DIG1 BE/HPD1 off 0, snapshot differs 0 (DIG1 FE bit 8 masked, 8b), underflow 0, flip pending 0, cursor on / SMU not 1 0, writes refused 0 |

### P2a.2b `adopt 900` under load (DONE)

Reboot, `adopt 900`, then 16 `yes` and 4 `dd bs=64M` (load average about 16-20, U; 20 busy threads on the box's 16 CPUs, I from 8a).

| Item | Result |
|---|---|
| Bring-up | `adopt: UP (No error) after 706499 us`, **665 writes, 0 refused**; `set_mode` 51.9 ms (commit 8.7 ms, plane add 25.7 ms); commit part 93 and plane part 269 writes, same classes and counts as the idle run; `0x0ea98` 0x00010007 again |
| Sampler 900 s | **PASS after 900 of 900 s**, every counter 0 as above (59 or 60 fps), underflow 0 |
| User | the display stayed steady; **WebPositive (on a news site) froze while the mouse kept moving and everything else stayed alive**, so not the display path (U). Cause not investigated (I: starved by the 20 busy threads) |

### P2a.2 against the section 5 exit

| Criterion | Result |
|---|---|
| No blink, desktop unchanged and live 30 min | **met** (U, 1800 s) |
| Hard-deny 0; underflow 0; frame rate 60 +- 2; SMU resp 1 | **met** in both runs: 0 / 0 / 59-60 / 0 bad seconds |
| Load test with underflow counters; scanout gate PASS | **met** for 900 s (sampler PASS, gate PASS after the commit); P2a.6 still has the 30 min load run |
| Same-address plane (R2) | **closed**: the plane add on the live pipe held HUBP0 at 0x8000000000 for 1800 s, flip pending 0 |

**P2a.2 exit met.**

## 5c. Results: P2a.3 (V, `ssh haiku780`, `p1c-dc` @ 32050dd, 2026-11-21; I: no source commit between P2a.2 and these boots)

Logs (agent scratchpad): `p2a3_{dmub,create,hwinit,detect,commit,disabled,restored,failsafe}.txt`. Committed excerpt: `docs/trace/p2a3-faults.txt` (per boot: settings, node and signature lines, bring-up lines, the commit run's abort and summaries, the settings-restored and fail-safe boots). Boots 13:06-13:21, fail-safe 14:34. The five `fail_at` boots ran with `stop_after commit`; the user watched lightly (the screen was read from the logs).

### P2a.3 `fail_at` boots, `disabled true`, fail-safe video (DONE)

| Boot | Bring-up line | Writes at the failure | Time | Then |
|---|---|---|---|---|
| `fail_at dmub` | `dmub FAILED (General system error), injected by fail_at` | **0** done, 0 refused | 36.4 ms | `framebuffer: acc: framebuffer.accelerant`, `desktop is composited`, `paced by a timer` |
| `fail_at create` | `create FAILED ...` | **7** done (PSP ring, TOC, TMR, DMUB load of the dmub step), 0 refused | 272.3 ms | same |
| `fail_at hwinit` | `create (stop after the core) -> No error, dc_hardware_init not reached, after 10239 us`, then `hwinit FAILED` | **32** done (7 + the 25 of the SMU prelude), 0 refused | 286.7 ms | same |
| `fail_at detect` | `create (hwinit) -> No error, dc_hardware_init ran, after 80919 us`, then `detect FAILED` | **206** done (through `dc_hardware_init`), 0 refused | 356.4 ms | same |
| `fail_at commit` | `COMMIT ABORT: fail_at commit (driver settings); every later write refused`, then `commit FAILED` | **303** done (PSP, create, hwinit, detect), **360 refused** (commit part 93 + plane part 267) | 2.33 s | same |

Every boot: both signature lines in order (`radeon_dcn: acc: framebuffer.accelerant`, then `framebuffer: acc: framebuffer.accelerant`), `ls /dev/graphics` = `framebuffer` + `radeon_dcn_650000`, state `FAILED, sticky until reboot`, the load-time HUBP0 snapshot at 0x8000000000 with the scanout gate PASS.

| Boot | Result |
|---|---|
| `fail_at commit`, hardware | hard-deny hits 0; gate PASS after; **HUBP0 `ADDRESS_HIGH` 0x80, `ADDRESS` 0, `EARLIEST_INUSE` 0x8000000000 unchanged** (the section 2.3 "unproven" claim is now shown). The 93 + 267 writes are the same counts as the dry run, each marked `(dropped: commit aborted / DMUB inbox closed)` |
| `disabled true` | `radeon_dcn: disabled in the driver settings; not loaded` (1351); `/dev/graphics` = `framebuffer` only; no radeon names under `/dev/misc`; desktop up with `framebuffer.accelerant`. `radeon_hd: init_hardware` (1353) is logged too; its outcome is not in the capture (plan 1.4: it refuses DCN-class chips, V) |
| Settings restored | `stop_after none`, `fail_at -`: the P2a.1 state again (5a); node published, bring-up stopped before checks, desktop up |
| Fail-safe video boot (user at the boot menu) | desktop up (U); only `framebuffer.accelerant` opened (`framebuffer: acc:` line 296); **our node published (276) but never opened**: no `radeon_dcn: acc:` line and no bring-up line; `vesa: init_hardware()` loaded as expected |

### Aborted commit: DC runs to the end

With every write dropped DC still performs the whole commit, as in the P2a.2a dry run (set_mode 1592500 us here, 1593526 us there; the same two REG_WAIT timeouts, `optc3_lock` line 128 and `mpc3_power_on_ogam_lut` line 184):

- `dc_commit_streams` 552.7 ms, plane add 520.5 ms, `set_mode` 1.59 s; `bring-up: FAILED ... after 2333237 us` against about 0.36 s to reach detect. app_server's first ioctl is held for that long.
- 3 x `dc[E] dc_dmub_srv_log_diagnostic_data: DMCUB error - collecting diagnostic data` (I: the three DMUB commands never reach the firmware because their inbox write is dropped), and `bios is_accelerated_mode 0` (1 on a real commit, 5b).
- The summary says `DMUB commands since the stage began: allowed 3, refused 0`: allowed by the gate, delivered 0 (I).

### P2a.3 against the section 5 exit

| Criterion | Result |
|---|---|
| Each boot: bring-up returns the error, app_server falls back, both signature lines, desktop up, picture intact | **met** (logs; picture by the light watch, U) |
| Trace shows no write after the failing step (`commit`: refused after the abort) | **met**: writes at the failure 0 / 7 / 32 / 206 with 0 refused, and 303 done / 360 refused after the commit abort |
| `disabled true`: no node | **met** |
| Fail-safe video boot: our node never opened | **met** |

**P2a.3 exit met.** With 5a and 5b: **P2a.1, P2a.2 and P2a.3 are done; P2a.4 is next** (remove the settings file's `stop_after none` line and any `fail_at`, then the first real bring-up under the unmodified `framebuffer.accelerant`).

### Open items before P2a.4 (none blocks it)

1. **`fail_at hwinit` is not a separate step.** `dc_hardware_init` runs inside `create`; the `hwinit` injection stops `create` after the core (10.2 ms, the 25 SMU-prelude writes; the 49-write DMUB hw_init stage and the 125 `dc_hardware_init` writes are not run). The five boots still cover five distinct write prefixes (0, 7, 32, 206, 303). Rename or document the setting value.
2. **An aborted commit still runs DC to the end**: 2.33 s total (`set_mode` 1.59 s) against about 0.36 s to detect, delaying app_server's start, with 3 DMCUB errors and 2 REG_WAIT timeouts (all writes dropped). Consider leaving DC early after `trace_commit_abort`; it only matters on a real commit failure.
3. **Cosmetic wording**: the commit summary says `lit path REFUSED WRITES` when the writes were dropped by the abort, and `DMUB commands ... allowed 3, refused 0` although none was delivered.
4. **`bios is_accelerated_mode` 0** on the aborted commit, 1 on a real one (I: set by the real DMUB STREAM_SETUP); harmless while the state is FAILED.
5. **syslog rotates at boot on this box**: read `syslog.1` plus `syslog` when a run spans a reboot.
6. **Report line overflow** (8d item 2, still present): the `adopt sampler: ... first 32` line is cut and the next line follows it directly, in both adopt reports.
7. **`0x0ea98`** (2.6 item 2): same-address does not change the picture: plan 0x00050006 (dry run), real 0x00010007 (P2a.2b, as in P1d). Why the dry run differs is not explained (I: a read-modify-write pre-image changed by the dropped earlier writes); not on the flip path.
8. **WebPositive froze under the load test** (display unaffected): not investigated; note what runs in the P2a.6 load run.
9. **Not yet covered, by plan**: the first real start by app_server through the ioctl (P2a.4), `killall app_server`, three reboots, FMT dither and colour patches (2.6 item 6), the 30 min load run and the 1 h soak (P2a.6).

## 5d. Results: P2a.4 (V, `ssh haiku780`, `p1c-dc` @ 32050dd, 2026-11-21; I: the build is the one of P2a.2/P2a.3, the commits since are docs only)

Logs (agent scratchpad): `p2a4_boot1.txt` (first real start, 14:57, full driver report), `p2a4_boot{2,3,4}.txt` (three reboots, 15:02-15:04), `p2a4_failsafe.txt` (first fail-safe attempt, 15:11), `p2a4_failsafe2.txt` (valid fail-safe boot, 15:17). Committed excerpt: `docs/trace/p2a4-start.txt` (node line, bring-up lines, commit and plane summaries, load and after snapshots, the three reboots, both fail-safe boots). The user watched every boot (U). The two app_server kills are a session observation only: no saved log holds them.

### P2a.4 first real start (DONE)

The settings file holds one comment line (no `stop_after`, no `fail_at`); the node line reads `settings: fail_at -, stop_after commit` (the default stage), signature `framebuffer.accelerant`.

| Item | Result |
|---|---|
| app_server path | opened our node: `radeon_dcn: acc: framebuffer.accelerant`; the first `VESA_GET_PRIVATE_DATA` ran the bring-up; **no `framebuffer: acc:` fallback line** after it; `desktop is composited`, `compositor paced by a timer` (as today). I: the desktop is drawn into the node's frame-buffer area (variant S); no log line names the area clone |
| Bring-up | `UP (No error) after 700695 us`, **0.70 s**; **665 writes done, 0 refused**, hard-deny 0, lit path clean, `scanout gate after: PASS; write gate closed`; worker stack high water 5864 of 131072 B. Steps: PSP ring/TOC/TMR/DMUB-load fences 1.2 + 49.6 + 64.6 ms, `create` incl. `dc_hardware_init` 83091 us, detect about 40 ms (link 1 32.2 ms, links 0/2/3 about 3 ms each), `set_mode` 49332 us (commit 8660 us, plane add 23112 us) |
| Commit and plane parts | commit **93 writes** (open 71, same value 15, trigger 2, DIG1 FE stereosync 1, plan budget 2, DMUB 2), plane **269 writes** (open 171, same value 36, trigger 6, plane budget 36, DMUB 2, SMU allowlist 18); refused 0, hard-deny 0, DMUB allowed 3 / refused 0. **The same counts and classes as `adopt` (5b)**; `0x0ea98` 0 -> 0x00010007, `[0x0eb2c]` 0x80 -> 0x80 and `[0x0eb28]` 0 -> 0 same value |
| `set_mode` check | `live OTG0 ... 1920x1080 total 2100x1130 fp 88/4 sync 44/5 ...: MATCH`; seamless flag 1 after the commit, 0 after the plane add; `bios is_accelerated_mode 1` |
| Snapshot against load (driver report) | HUBP0 after the bring-up equals the load-time line: ADDRESS_HIGH 0x80, ADDRESS 0, `EARLIEST_INUSE` 0x8000000000, FLIP_CONTROL 0x04100000, format 8, tiling 0x80, viewport 1920x1080, pitch 1920 px, OTG master_en 1, blank 0; HUBP1-3 blank 1 as before. `DCHUBP_CNTL` reads 0x000f0400 against 0x000f1002 at load: status and plane-add bits, not compared by value (P1D plan 8a) |
| User, start | **no blink at app_server start; WebPositive up and clean; colours "pretty much spot on"** (U) |
| app_server killed twice | `kill` of the app_server team (128 -> 913 -> 988; the plan row says `killall`, the same effect): it restarted each time, opened our node again, Tracker and Deskbar came back, the desktop was normal (U); the driver report shows **one bring-up** (one `UP` line, no second run), so the state stayed UP. The `radeon_dcn: acc:` count (3 in the session) is not in a saved log |
| Three reboots | 15:02, 15:03, 15:04: UP after **690231, 694277, 704187 us**, 665 writes, 0 refused, hard-deny 0, gate PASS, app_server, Tracker and Deskbar running; no blink on any boot (U). Stack high water 5224 / 5864 / 5864 B |

### P2a.4 fail-safe video boot (DONE)

| Boot | Result |
|---|---|
| First attempt (mode picker) | The user chose "Select fail-safe video mode" (a picker), **not** the "Use fail-safe video mode" toggle. app_server opened our node and the bring-up ran (UP after 690787 us, normal). **Not a driver fault.** I (Haiku master `AccelerantHWInterface.cpp`, `use_fail_safe_video_mode()`, about lines 77 and 254; not re-read for this note): app_server skips the non-VESA accelerants only when `B_SAFEMODE_FAIL_SAFE_VIDEO_MODE` is set, and the picker does not set it. **Procedure: use the toggle** |
| Second attempt (toggle on) | desktop up (U); only `framebuffer: acc: framebuffer.accelerant`; our node published (node line) but **never opened**; **0 bring-up lines** in the report; `screenmode` prints `1920 1080, 24 bits, -nan Hz` (the framebuffer driver reports no refresh rate) |

### Evidence limits

- The syslog `acc:` counts printed in the `boot2-4` files are **not evidence**: syslog rotates at boot and each file was read seconds after boot. The bring-up reports are the evidence for the reboots. In `p2a4_failsafe2.txt` the `2:`/`3:` prefixed lines are (I) two syslog files, the previous boot and this one: the `2:` UP line (690787 us) is the first attempt's; only the `3:` lines and `bringup_lines=0` belong to the fail-safe boot.
- The head of `p2a4_boot1.txt` shows a `framebuffer: acc:` line before the `radeon_dcn: acc:` line (I: the previous boot, in the older syslog file). The driver report prints no state line; "one bring-up" rests on the single `UP` line and the user's session.
- No sampler ran: the bring-up through the ioctl has none (the sampler is a text command of the misc node, exclusive with the graphics path, section 7 item 4).

### P2a.4 against the section 5 exit

| Criterion | Result |
|---|---|
| Desktop up; `desktop is composited` + `paced by a timer` | **met** (boot 1 and the reboots) |
| `OTG0`/`HUBP0`/DIG snapshot equal to load, sampler PASS | **partly met**: the post-commit snapshot (HUBP0 as above, OTG0 `MATCH`, DIG1 FE only bit 8 changed, as in 8b) and the scanout gate PASS on all four starts. **The sampler term was not run**: the sampler is a time series (frame rate, address, underflow), the gate PASS is one read after the commit. 5b holds the 1800 s and 900 s PASS with the same 665 writes. **Moves to P2a.5** (the poller log carries frame rate and underflow flags, R3) and the P2a.6 exit |
| User: no blink at app_server start | **met** (U, four starts) |
| User: gradient strip, colour patches as before | **colour patches met by eye** ("pretty much spot on", U); **no gradient strip was shown**, so the FMT dither question (2.6 item 6, R10) has an informal answer only. **Moves to P2a.6** as an explicit user step (gradient strip, banding check) |
| User: WebPositive/video playback | WebPositive up and clean (U); **video playback was not tried**. Moves to P2a.6 (1 h soak with video) |
| `killall app_server` twice: restarts, no second bring-up | **met** (U and the single `UP` line; not in a saved log) |
| 3 reboots | **met** (690-704 ms, 665 writes, 0 refused, no blink) |
| One fail-safe video boot | **met** on the second attempt (toggle); the first used the wrong menu item |

**P2a.4 exit met, with two terms carried forward** (the time-series sampler to P2a.5/P2a.6; the gradient strip and video to P2a.6). **P2a.5 is next.** Risk R1 is measured: the first ioctl is held 0.69-0.70 s (whether the user noticed the delay is not recorded). R10: colour patches fine by eye, gradient open.

### Box state after P2a.4

Bring-up enabled (settings file: a comment line only). Backups on the box: `~/radeon_dcn.settings.orig` and `~/radeon_dcn.settings.p2a3`. Recovery as in section 4.3, now with the toggle note above.

## 5e. Results: P2a.5 (V, `ssh haiku780`, `p1c-dc` @ 3a9f1eb, 2026-11-21)

Logs (agent scratchpad): `p2a5_boot1.txt` (first start, 15:47), `p2a5_poller10.txt` (10 min poller log, captured 15:58), `p2a5_fb_missing.txt` (15:59), `p2a5_fb_corrupt.txt` (16:00:00), `p2a5_fb_initfail.txt` (16:00:43). Committed excerpt: `docs/trace/p2a5-accelerant.txt`. The user watched the boots (U). Not in any saved file, so session observations: the file hashes, the on-box selftest lines, the final restore boot (16:01), and everything marked U.

### What was built

Commit 3a9f1eb (`git show --stat`: 6 files, 536 insertions, 12 deletions):

| File | Change | Content |
|---|---|---|
| `src/accelerant/accelerant.c` | +244 | `radeon_dcn.accelerant`, C, one file, MIT notices of the framebuffer accelerant kept; the hook set of 3.2 (one mode, device info, sink EDID, retrace semaphore, strict pixel-clock limits) |
| `src/kernel/host.c` | +244 / -7 | signature switch, shared-info fill (live timing, name, VRAM size, EDID check), `RDCN_GET_RETRACE_SEM`, the poller thread with its statistics and log, the period selftest, poller stop at unload. The poller block alone is lines 1818-2011 (about 194 lines) |
| `include/rdcn_ioctl.h` | +20 | `RDCN_ACCELERANT_NAME`, `RDCN_GET_RETRACE_SEM` |
| `meson.build`, `tools/link_addon.py`, `tools/sync_haiku_sysroot.sh` | +20/-1, +6/-2, +2/-2 | user-space target linked against the box's `libroot.so` (`--user` keeps its DT_NEEDED); `libroot.so` added to the sysroot scp |

**Size: about 540 lines against the plan's ~400** (350 accelerant + 60 poller + 30 build): the accelerant came in 106 lines under (244 against 350), the kernel side about 3 times over (the plan's 60 for the poller did not count the statistics, the log, the selftest, the semaphore lifetime and the shared-info fill).

Setting `framebuffer_accelerant true` switches the signature back to `framebuffer.accelerant` (the P2a.4 stage-1 behaviour): a recovery lever that needs no rebuild.

### Deviations from the plan (3.1, 3.2, 3.5)

| Plan | Built | Why (I: from the code, not tested against the alternative) |
|---|---|---|
| 3.5: `set_sem_owner(sem, caller team)` on every `RDCN_GET_RETRACE_SEM` | the semaphore is created, and its owner set, **only when none is alive**; a later caller (a clone) gets the same id, owner unchanged | a team's semaphores die with it: the first app_server owns it, a restarted app_server (new team) finds it dead and gets a fresh one, a client clone cannot move it to a team that may exit first |
| 3.5: semaphore created at the end of bring-up | created at the first `RDCN_GET_RETRACE_SEM` (needs state UP, else `B_NO_INIT`) | it needs the caller's team (above) |
| 3.5: sleep to about 14 ms, then poll every 250 us | sleep 85 % of the nominal frame (14.17 ms), then poll every 250 us; 10 ms polls when the counter has not moved for 100 ms | the same idea, scaled to the nominal period (16666666 ns from the live timing) |
| 3.2: `INIT_ACCELERANT` clones the frame buffer | only the primary does (`VESA_CLONE_FRAME_BUFFER`); a clone has `frame_buffer` NULL | open item 1 |
| 3.1: `license_gate.sh` must see the grant | `tools/license_gate.sh` is tracked and unchanged by the commit; `check_build.sh` runs it over `src` and `include`, so `accelerant.c` and `rdcn_ioctl.h` are covered | implementer-reported (build session): `license_gate: 733 file(s) checked, 2 allowlisted, 0 offender(s)`; not re-run for this note |
| exit: "a copy that returns B_ERROR in init" | replaced by `fail_at checks` with our accelerant installed (fallback 3 below) | the failing init is reached through the real code path of our accelerant; the plan's wording needed a purpose-built bad binary |

### P2a.5 first start (DONE)

The settings file holds one comment line; the node line reads `signature radeon_dcn.accelerant ... settings: fail_at -, stop_after commit`. Installed 15:4x: driver md5 a36500b3..., accelerant md5 6aaf3314..., accelerant at `/boot/system/non-packaged/add-ons/accelerants/radeon_dcn.accelerant`, mode 555 (session).

| Item | Result |
|---|---|
| app_server path | `radeon_dcn: acc: radeon_dcn.accelerant`, **no `framebuffer: acc:` line after it**; `retrace: semaphore 916 for team 140`; poller started, nominal 16666666 ns; **`app_server: compositor paced by the vertical retrace`**. The lines before the first `acc:` line in the saved syslog excerpt (the older `paced by a timer` pair, two more node lines) are earlier boots (I: the file does not label them) |
| Bring-up | `UP (No error) after 699092 us`, **0.70 s** as in P2a.4 (0.69-0.70 s); **665 writes done, 0 refused**, hard-deny 0 in both parts, lit path clean, `scanout gate after: PASS`, stack high water 5864 of 131072 B |
| Shared info | 1920x1080, 142380 kHz; `EDID boot EDID = the sink's (product, serial)`: the loader's decoded EDID is published only because its product and serial equal the sink's raw EDID (there is no kernel decoder, so this is the whole check) |
| User | **no blink at app_server start, windows drag smoothly, Screen preferences shows "Kiwi" 1920x1080 and "Radeon 780M"** (U). Whether the panel showed the full device-info string `Radeon 780M (DCN 3.1.4)` is not recorded |
| On-box selftest | bring-up state machine **19 cases PASS**; retrace period statistics **PASS** (synthetic edges, mean 16667333 ns) (session) |

### Retrace poller, 10 min

Ten 60 s windows after the first start, the desktop in normal use (whether anything heavy ran during them is not recorded):

| Item | Result |
|---|---|
| Frames | **36009**, every window 3600-3601, 60.000-60.001 fps; **missed 0** in every window and in total |
| Period | total mean **16666532 ns** against nominal 16666666 ns (-134 ns); window means 16666164-16666622 ns; limit +-300000 ns; every window `ok`, `windows 10, bad 0: PASS` |
| Underflow | **OTG 0, HUBP 0** in all ten windows. The flags are sticky and the poller does not clear them (I: the bring-up does), so the last window covers the whole run |
| CPU of the poller thread | **0.8198-0.8442 %** per window (limit 1 %): a slight rise over the first 7 windows, flat at 0.84 % after. The poller's own thread only, not app_server's wakeups |
| Wakeups (the semaphore had a waiter) | 595, 657, then 388-402 per window: app_server waits on the retrace only when it has work, about 11 % of the frames |
| Per-edge min..max | 15227-18203 us in windows 1, 3 and 10, 16016-17293 us in window 2, 16.5-16.9 ms in the others. It includes poll quantisation, sleep overshoot and scheduling, so **a single edge can be seen up to about 1.5 ms off**; the means are exact over the window. Information only, the exit does not use it |

### Fallback boots (DONE)

All three reached the desktop with no problems (U). Each was one boot, then the good state was restored.

| Boot | Evidence | Result |
|---|---|---|
| 1. Accelerant file removed | `ls` confirms the file is absent; syslog: `radeon_dcn: acc: radeon_dcn.accelerant`, then `framebuffer: acc: framebuffer.accelerant`, `desktop is composited`, `paced by a timer` | app_server asked our node, could not load the add-on, moved on to `framebuffer`. No bring-up line saved (I: none ran, the bring-up starts in the accelerant's init, which never ran) |
| 2. Corrupt copy (`head -c 2000` of the good file) | `ls` shows the file; **no log lines**: the syslog of that boot was lost to rotation, so the logs do not show which accelerant app_server ran | desktop, app_server, Tracker and Deskbar up (U). **The fallback itself is not evidenced**, only the outcome. No bring-up line saved |
| 3. `fail_at checks`, our accelerant installed | `bring-up: FAILED, sticky until reboot (General system error) after 2856 us; writes done 0 refused 0`; syslog: `acc: radeon_dcn.accelerant`, then `framebuffer: acc: framebuffer.accelerant`, `paced by a timer` | our init failed on the first `VESA_GET_PRIVATE_DATA`, app_server fell back, **0 writes**, the GOP picture untouched |

Restored: good accelerant copy back (md5 6aaf3314...), settings back to the comment line. The boot at 16:01: `UP after 692160 us`, `paced by the vertical retrace` (session). Backups on the box: `~/radeon_dcn.accelerant.good`, `~/radeon_dcn.settings.p2a4`.

### Evidence limits

- Fallback 2 has no log at all (rotation); fallbacks 1 and 3 rest on the order of two `acc:` lines. Boots 1 and 2 test app_server's loader, not our code; boot 3 tests our init failure path.
- The poller log and the 0.82-0.84 % figure come from one boot, once, with the desktop in normal use and no load run. R3 (real-desktop load) is still owed 30 min in P2a.6.
- The selftest lines, the hashes and the 16:01 restore boot are not in saved files (session).
- Build gates for 3a9f1eb are implementer-reported (build session), not re-run for this note: `license_gate: 733 file(s) checked, 2 allowlisted, 0 offender(s)` (covers `src/` and `include/`) and `check_build: ALL PASS` (the new kernel undefineds `get_sem_count`, `release_sem_etc`, `set_sem_owner`, `_get_thread_info` are all `_KERNEL_` exports). The accelerant's undefined symbols against `libroot.so` were checked by hand (`__ioctl`, `clone_area`, `close`, `delete_area`, `open`, `strlcat`, `strlcpy`).
- The accelerant has no SONAME and no init symbol and loaded fine (the boot worked); not looked at further.
- `killall app_server` with the new accelerant was **not** run. It exercises the changed semaphore-owner path (a restarted app_server gets a fresh semaphore; the poller reads the id on every edge).

### P2a.5 against the section 5 exit

| Criterion | Result |
|---|---|
| Desktop up; syslog `compositor paced by the vertical retrace` | **met** (first start; the 16:01 restore boot too, session) |
| Mode list 1 entry; `GET_EDID_INFO` returns the sink EDID (Screen panel shows it) | **met**: the EDID check passed (product and serial equal the sink's), the Screen panel showed the monitor name and 1920x1080 (U). The one-entry list is by the code (`rdcn_mode_count` returns 1), not enumerated on the box |
| Retrace period 16.67 ms +- 0.3 over 10 min (poller log) | **met**: mean 16666532 ns, 10 of 10 windows, 0 missed frames, underflow 0 |
| Poller CPU < 1 % | **met, with little margin**: 0.82-0.84 % (open item 2) |
| Missing / corrupt accelerant falls back (file removed; a copy that returns B_ERROR in init) | **met with two changes**: removed file met (log); the corrupt copy reached the desktop (U) but no log shows the fallback; the B_ERROR copy is replaced by `fail_at checks` (log, 0 writes) |
| Carried from P2a.4: the time-series sampler term | **partly met**: frame rate and underflow are now a 10 min series (poller log). The HUBP0 address is not in the poller log, so the address term stays with the P2a.6 exit (the sampler is a text command, exclusive with the graphics path, section 7 item 4) |

**P2a.5 exit met.** Terms still carried to P2a.6: the gradient strip and video playback (5d), the 30 min load run and the 1 h soak, `killall app_server` with the new accelerant, the package install. **P2a.6 is next.** R1 holds: the first ioctl is held 0.70 s, as before.

### Open items after P2a.5 (none blocks P2a.6)

1. **Clone has no frame buffer.** A clone (for example a `BWindowScreen` client) never maps the frame buffer, so `frame_buffer` is NULL for it. app_server uses the primary; no client was run. Decide in P2b or on first need.
2. **Poller CPU 0.82-0.84 % of the 1 % limit.** Coarser polling after the 85 % sleep would lower it, at the cost of a later edge timestamp (up to the poll step); the per-edge spread is already up to 1.5 ms in some windows. P1e (the vblank IRQ) removes the thread; until then keep it unless the P2a.6 load run pushes it past 1 %.
3. **`GET_PIXEL_CLOCK_LIMITS` is strict**: `B_BAD_VALUE` for any total other than the live one (as designed, 3.2). The Screen panel showed no complaint (U); revisit when P2b lists more modes.
4. **EDID is the loader's decoded boot EDID**, published only if product and serial match the sink's raw EDID. Nothing else is compared (no kernel EDID decoder).
5. **No `check_build.sh` gate for the accelerant's undefined symbols against `libroot.so`** (checked by hand only, see evidence limits): add one.
6. **Fallback 2 (corrupt file) has no log.** Repeat once and read the syslog before the next reboot if the evidence is wanted.
7. **Per-edge spread** (up to about 1.5 ms off in some windows): cause not investigated (I: scheduling or the 250 us step).

### Box state after P2a.5

`radeon_dcn.accelerant` (good copy) installed, settings a comment line only, bring-up enabled; the desktop is paced by the vertical retrace. Recovery as in section 4.3; to return to stage 1 without removing the file, set `framebuffer_accelerant true` in the settings file and reboot. Backups on the box: `~/radeon_dcn.accelerant.good`, `~/radeon_dcn.settings.p2a4`, and those of 5d.

## 5f. Results: P2a.6 (V, `ssh haiku780`, `p1c-dc` @ d156e9a then 45f6aa5, 2026-11-21 16:28-20:56)

Logs (agent scratchpad): `p2a6_pkgboot1.txt` (first package boot), `p2a6_cold{1,2,3}.txt` (16:43, 16:51, 16:58), `p2a6_kill.txt`, `p2a6_failsafe.txt` (17:21), `p2a6_soak1h.txt` and `p2a6_load.txt` (run 1, package 0.1.0-1, 17:22-18:53), `p2a6b_soak1h.txt` and `p2a6b_load.txt` (run 2, package 0.1.0-2, 19:24-20:55). Committed excerpt: `docs/trace/p2a6-soak.txt`. The user watched the installs, boots, kills and the fail-safe boot (U). Not in any saved file, so session observations: the 0.1.0-2 install and its boot, the package and driver hashes, the on-box selftest line, the load commands, and everything marked U.

### What was built

| Commit | Files | Content |
|---|---|---|
| d156e9a | `packaging/radeon_dcn.PackageInfo`, `packaging/radeon_dcn_firmware.PackageInfo`, `tools/make_hpkg.sh`, `tools/fetch_firmware.sh`, `src/kernel/psp.c` (127 insertions, 23 deletions in 5 files) | two packages: `radeon_dcn` (driver, `dev/graphics` link, accelerant, third-party notices) and `radeon_dcn_firmware` (linux-firmware tag 20261019, sha256-pinned, `LICENSE.amdgpu`), both made by `package create` **on the box** by `make_hpkg.sh` (the plan's decision 9; whether the user confirmed it is not recorded). `psp.c` looks for the firmware in `/boot/system/non-packaged/data/firmware/amdgpu/` first, then `/boot/system/data/firmware/amdgpu/`, and logs `fw: loaded <path>` |
| 45f6aa5 | `src/kernel/host.c` (+50 / -6), `packaging/radeon_dcn.PackageInfo` (version 0.1.0-2) | poller fix (below) |

Two small differences from 4.1: `radeon_dcn` **requires** `radeon_dcn_firmware` (the plan said `suggests`), and `psp_13_0_4_ta.bin` is fetched and checked but only the DMCUB and TOC files are read by the driver (I: from `psp.c`). Which files the firmware package holds was not listed on the box.

### Package install and cold boots (DONE)

| Item | Result |
|---|---|
| First boot with 0.1.0-1 | `fw: loaded /boot/system/data/firmware/amdgpu/dcn_3_1_4_dmcub.bin` and `.../psp_13_0_4_toc.bin` (the **packaged** path); `bring-up: UP (No error) after 700269 us`, 665 writes done, 0 refused, hard-deny 0 in both parts; `retrace: semaphore 916 for team 139`. The listing in the log: `/boot/system/add-ons/accelerants/radeon_dcn.accelerant` (mode 555, 6304 B) and the `dev/graphics/radeon_dcn` link into `../../bin/radeon_dcn`, both dated 16:28, the **non-packaged firmware directory empty** and the non-packaged driver `bin` holding only `amdgpu_p0`. The user watched: **no blink, the desktop normal** (U) |
| Cold boots 1-3 (16:43, 16:51, 16:58) | the packaged firmware path each time; UP after **700395, 710064, 699199 us** (0.70-0.71 s, as P2a.4/5); 665 writes, 0 refused; stack high water 5864 / 5224 / 5864 B; the retrace semaphore created for the app_server team. **No blink on any boot** (U) |

### app_server kills (DONE)

`kill` of the app_server team twice (130 -> 433 -> 507; `killall` is absent on the box, as in 5d). Each restart opened our node again and was `paced by the vertical retrace`; the driver report shows **one bring-up** both times (`bringups=1`) and a **new retrace semaphore per team**: 2190 for team 433, then 2567 for team 507, each created by the first `RDCN_GET_RETRACE_SEM` of the new team. This is the path of the changed semaphore-owner rule (5e deviations) that 5e had not run. The poller was **not** restarted (one `retrace poller: started` line). The desktop came back normal each time (U).

### Fail-safe video boot (DONE)

With the toggle (17:21, package 0.1.0-1 installed): `framebuffer: acc: framebuffer.accelerant`, `compositor paced by a timer`, our node published, **0 bring-ups** (`bringups=0`); the desktop was up (U).

### Soak and load, run 1 (package 0.1.0-1): FAIL on poller CPU

1 h idle soak (17:22-18:22): **15 windows, all BAD**, only on CPU: **1.37-1.41 %** per window against the limit of 1 %. Everything else was perfect: **216000 frames, period mean 16666795 ns, missed 0, underflow OTG 0 / HUBP 0**, per edge 16.3-17.1 ms after the first minutes. 30 min load run (16 `yes` + 4 `dd`, from the commit message and session; the load itself is not in a saved log): CPU **0.43-0.57 %** (the three load windows themselves read `ok`), underflow 0, but **1 missed frame** in the last window and **per-edge gaps up to 32.6 ms** (32.6, 29.4, 32.3 ms in the three windows). Total 324000 frames, windows 18, **bad 15: FAIL**.

| Finding | Cause |
|---|---|
| CPU 1.4 % at idle | After each edge the poller slept 85 % of the frame, then polled every 250 us: 14.17 ms, then 2.5 ms in 0.25 ms steps, **about 10 wakeups per frame** (V, from the code of 5e). I: each wakeup costs more on an idle box (the core clocks down and has to leave idle), so the same code costs more CPU time than under load: the load windows read 0.43-0.57 %. **Inferred, not measured** (no frequency or idle-state data) |
| Gaps to 32.6 ms and a missed frame under load | **Priority starvation** (I, consistent with the code): the poller ran at `B_URGENT_DISPLAY_PRIORITY` (20); 16 `yes` + 4 `dd` delayed it by up to 16 ms. The display itself is unaffected (the poller only reads); what suffers is the retrace semaphore release, so the compositor wakes late. Underflow stayed 0 |

Note: the **same poller code** read 0.82-0.84 % in the first 10 minutes of 5e and 1.37-1.41 % here (nothing in the poller changed between 3a9f1eb and d156e9a). The difference is **not explained**; the idle-clock reason above is one candidate, nothing was measured to tell the candidates apart.

### The fix, 45f6aa5 (package 0.1.0-2)

| Change | Content |
|---|---|
| Wake schedule | `next_wake(prevRead, nominal)` = `prevRead + period - 200 us`, where `prevRead` is the last read that still showed the old count: the next edge cannot come before that plus one period. The poller sleeps until then and polls every 250 us. About **2.5 reads per frame** instead of 10 (the code's shortcut comment: it assumes the real period is within 200 us of nominal) |
| Priority | the thread is spawned at `B_REAL_TIME_DISPLAY_PRIORITY` (was `B_URGENT_DISPLAY_PRIORITY`). Risk (I): a real-time thread that looped without sleeping would freeze the box; the loop sleeps on every path (`snooze` or `snooze_until`; read in the diff) |
| Selftest | new `selftest: retrace wake schedule` (600 frames, edges every 16667 us, wake latency 0-150 us): **PASS on the box**, missed 0, late 0, **249 reads per 100 frames** (session; not in a saved log). The reads per frame of the real poller were not counted |
| Package | `radeon_dcn` 0.1.0-2; driver md5 e5008e8821816b3bad69972814461e24, hpkg md5 363699bdd04d23e59dae7492657c822f (commit message and session; not re-hashed for this note). Installed 19:23, **UP after 701378 us** (session) |

### Soak and load, run 2 (package 0.1.0-2): PASS

| Item | Result |
|---|---|
| 1 h soak (19:24-20:25) | **15 windows, every one `ok`**; CPU **0.369-0.382 %**; per edge **16439-16788 us**; period mean 16666637 ns (-29 ns against nominal); missed 0; underflow 0; 216013 frames. (Run 1: per edge 14168-32559 us over soak and load) |
| 30 min load run (20:25-20:55) | CPU **0.28 %** (0.2848, 0.2804, 0.2815); per edge 16438-16804 us; **missed 0**; underflow 0 |
| Total | **324016 frames, period mean 16666637 ns, missed 0, windows 18, bad 0: PASS** |

The CPU is a factor of about 3.7 lower than run 1 (0.38 against 1.40 %) for about a quarter of the reads, which fits the cause above. The per-edge spread shrank from up to 1.5 ms (5e) to 0.35 ms; the cause of 5e's open item 7 was not investigated, but the new schedule removes the 85 % sleep and the 250 us steps that item named (I).

The `wakeups` column (edges at which app_server was waiting on the semaphore) reads 4532 / 29121 / 36000 in run 1 and 3113 / 24056 / 36001 in run 2 for the windows ending at 20, 30 and 40 min (36000 = every frame). So app_server had work for every frame in some windows, against about 11 % in an idle desktop (5e). Run 1 stays at 36000 up to 60 min; run 2 reads 18166 at 50 min and 2738 at 60 min. The cause is not recorded (video, window dragging or something else). In the load windows: run 1 35318 / 35299 / 35426, run 2 11903 / 35999 / 35989.

### Evidence limits

- **Not recorded: whether the user played video or dragged windows during either soak.** The user was not asked to report during them. The `wakeups` column shows drawing every frame for part of the run, which is not proof of video.
- **The gradient strip was not shown**: the FMT dither question (2.6 item 6, R10) is still open, with only the colour patches "pretty much spot on" (5d).
- No subjective check during the soaks: the underflow flags (sticky, never cleared by the poller, so the last window covers each run) and the poller statistics are the only record. No flicker was reported on the boots and kills; for the soaks nothing was reported either way.
- The load was `yes` x16 and `dd` x4 (commit message). The `dd` arguments of these runs are not recorded; 5b used `dd bs=64M`. Whether it was a real **memory-bandwidth hog** (the plan's wording, R3) was not checked, nor whether the user watched the screen during it. The UMA contention question (section 8) stays unmeasured.
- "No KDL" is I: the poller logged continuously (one start per run, 324000 frames), which a KDL or reboot would have broken; no KDL screen was reported to the agent.
- The HUBP0 address was not sampled. The sampler is a text command on the misc node and is exclusive with the graphics path (section 7 item 4); frame rate and underflow come from the poller.
- The cold-boot logs hold the firmware lines, the UP line and the semaphore only; the `scanout gate after: PASS` line is in none of the saved 5f logs (the first package boot has the commit-part and plane-part lines with refused 0 and hard-deny 0). 665 writes, 0 refused hold on all four package boots.
- "Cold" is the user's word; whether each boot was a power-off or a reboot is not recorded (the uptime in the logs only shows each file was read right after boot).
- How the package was installed on the box (copy into `/boot/system/packages`, reboot) was not captured, and the first package boot log is a read taken after the boot. The packages were built from a tree committed two minutes later (package files dated 16:28, d156e9a at 16:30): not checked that the tree is identical.
- Syslog rotates at boot, so the kill logs and boot reads use the driver report, not the syslog, for the bring-up counts.
- Procedure: Haiku `ps` puts the team id three fields from the end (`$(NF-3)`) when the command has arguments; `killall` is absent, use `kill <team>`.

### P2a.6 against the section 5 exit

| Criterion | Result |
|---|---|
| 1 h soak | **met**: the 1 h soak ran (run 2: 15 windows, all `ok`, 216013 frames, missed 0, underflow 0) |
| Video and window dragging during it | **not shown**: whether either happened is not recorded; the `wakeups` column shows drawing every frame for part of the run (I), which is not proof |
| 30 min under CPU/memory load | **met with caveat**: run 2, 30 min, missed 0, underflow 0, CPU 0.28 %; run 1 missed 1 frame (poller starvation, fixed in 45f6aa5; no underflow); a memory hog is not shown |
| Underflow 0 | **met**: OTG 0 and HUBP 0 in every window of both runs (sticky flags) |
| Sampler PASS | **met with caveat**: poller windows 18 / bad 0 / PASS in run 2 (60.000 fps, mean -29 ns, missed 0); the HUBP0 address term was not sampled |
| No KDL | **met** (I: continuous logs; no KDL screen reported) |
| No visible artefact | **met with caveat**: no blink on 4 package boots, 2 kills and the fail-safe boot (U); the gradient strip was not shown, and nothing was reported about the soaks |
| app_server restart works | **met**: 2 kills, 1 bring-up, a new semaphore per team, retrace pacing again (also the `killall` term carried from 5e) |
| Fail-safe boot works | **met**: toggle boot, 0 bring-ups, framebuffer only, desktop up |
| Package installs and boots without the loose files | **met with caveat**: firmware from `/boot/system/data/...`, accelerant and link in `/boot/system/add-ons/...`, the non-packaged firmware directory empty; the non-packaged accelerant directory and driver link are not in the listing |
| 3 cold boots from the package | **met**: 3 boots, UP 0.70-0.71 s, no blink (U) |
| `.hpkg` built | **met**: `radeon_dcn` 0.1.0-2 and `radeon_dcn_firmware` 20261019-1, built on the box; sizes not recorded |

**P2a.6 exit met except video and window dragging during the soak, which are unrecorded (the other caveats are in the rows above), after one rework: run 1 failed on poller CPU and the poller was changed.** 5e's open item 2 (CPU close to 1 %) is closed: 0.37-0.38 % idle, 0.28 % under load.

### P2a exit summary

The plan has one exit statement for P2a (the P2a.6 row, section 5). Its terms and the terms carried forward from 5b-5e:

| Exit term | Status | Evidence |
|---|---|---|
| app_server runs on the DC-owned pipe, no blink | **met** | 5d (4 starts), 5e, 5f: 4 package boots and 2 restarts, no blink (U); 665 writes, 0 refused, hard-deny 0 each time |
| Own accelerant, retrace pacing | **met** | `radeon_dcn.accelerant`, `paced by the vertical retrace` (5e, 5f); run 2 poller 324016 frames, missed 0 |
| Underflow 0 | **met** | 5b (1800 s idle, 900 s load), 5e (10 min), 5f (both runs; sticky flags, 0) |
| Sampler PASS | **met with caveat** | 5b time series with the address; 5e/5f poller windows (frame rate, underflow). No time series with the HUBP0 address on the production path |
| Poller CPU < 1 % | **met** | 0.37-0.38 % idle, 0.28 % under load (5f run 2); was 1.4 % in run 1 |
| No KDL | **met** | none reported in 5a-5f; for the long runs (5b, 5f) I: from continuous logs |
| No visible artefact | **met with caveat** | colour patches by eye (5d); gradient strip never shown; no video report |
| app_server restart works | **met** | 5d (twice), 5f (twice, new semaphore each time) |
| Fail-safe boot works | **met** | 5d (toggle), 5f (toggle, package install) |
| Fallback when our accelerant or node fails | **met with caveat** | `fail_at` boots (5c), removed accelerant and `fail_at checks` (5e); the corrupt-copy boot has no log (5e) |
| Package installs and boots without loose files | **met with caveat** | 5f: packaged firmware, accelerant and link, 4 boots; how it was installed is not captured |
| Real-desktop load (R3) | **met with caveat** | 5b 900 s, 5f 30 min with 16 `yes` + 4 `dd`; a memory-bandwidth hog not shown |
| 1 h normal use with video and dragging | **not shown** | the 1 h ran; its content is not recorded |

**Verdict: P2a is done as a working base, with these caveats and no failed term.** The plan's own text asks for an hour of video and window dragging; that is not recorded, and the gradient strip and a memory-bandwidth load were not run. **P2a.7** (own buffer, variant A) is optional and was not started.

### Open items after P2a.6

Carried from 5c and 5e, none blocks P2b:

1. **A clone has a NULL frame buffer** (5e item 1): only the primary maps it.
2. **`GET_PIXEL_CLOCK_LIMITS` is strict** (5e item 3): `B_BAD_VALUE` for any total other than the live one.
3. **No `check_build.sh` gate for the accelerant's undefined symbols against `libroot.so`** (5e item 5).
4. **An aborted commit still runs DC for 2.33 s** (5c, "Aborted commit").
5. **Real-time priority** (new): the poller thread at `B_REAL_TIME_DISPLAY_PRIORITY` would freeze the box if its loop ever stopped sleeping. It sleeps on every path today; no test guards that.

Closed here: 5e item 2 (poller CPU). 5e items 4 and 6 are unchanged; item 7 (per-edge spread) is smaller, cause not investigated. New and unexplained: the same poller code read 0.84 % in 5e and 1.4 % in the first soak. The `next_wake` assumption (real period within 200 us of nominal) holds for the live mode; recheck it when P2b adds modes.

### Box state after P2a.6

`radeon_dcn` 0.1.0-2 and `radeon_dcn_firmware` 20261019-1 installed as packages; the non-packaged firmware directory is empty and the non-packaged driver `bin` holds only `amdgpu_p0` (I: the loose `radeon_dcn` files were removed before the first package boot, per the listing). Bring-up enabled; the desktop is paced by the vertical retrace. Recovery as in section 4.3: the loader's "disable user add-ons" does **not** skip `/boot/system`, so for a package install use the fail-safe toggle (tested here) or `disabled true` in the settings file.

## 6. Risks and open questions

| Risk | Level | Mitigation |
|---|---|---|
| R1 bring-up blocks app_server's first ioctl (seconds if REG_WAITs misbehave); a hang means no desktop | M | lazy trigger so fail-safe boot skips it; no thread cancel is possible (DC owns the worker), so the stage log pinpoints the step; `disabled true`; measured times in P2a.2 |
| R2 same-address plane add behaves differently from P1d's different-address one | M, **closed in 5b** | P2a.2a dry first, P2a.2b watched; variant A stays as the proven alternative |
| R3 **real-desktop load**: the carve-out is system DRAM (I), so CPU/GPU/memcpy traffic competes with display fetch; P1d soaked only a static image and a bar. DML watermarks with `disable_stutter`/`disable_z10`/`MPC_SPLIT_AVOID` (V, `dc_backend.c:450-452`) were computed for one plane; an underflow shows as flicker | M, **closed with caveat in 5b and 5f** (900 s and 30 min load, underflow 0; the load was 16 `yes` + 4 `dd`, a memory-bandwidth hog is not shown) | load test in P2a.2b and P2a.6; underflow flags in the sampler and the poller log |
| R4 stack depth, FPU in the ioctl context | L | all DC work already runs on the worker with a 128 KiB stack (high water 5864, V); the ioctl thread only waits |
| R5 a replaced binary reloads the driver over a live DC (`binary_updated`, V) | M | reload guard (2.1), install = copy + reboot |
| R6 HDMI hot-plug / sink power cycle: no HPD handling before P1e; the TMDS output keeps running, so a replug of the same monitor should recover, a different monitor does not | L | document; P1e |
| R7 suspend/resume not handled (`suspend`/`resume` stubs) | L | out of scope; P2b/P3 |
| R8 `vesa_info.h` may not be C-clean; `vm_clone_area` signature is private and may differ by hrev | L-M | restated struct + prototype checked against the sysroot headers at build (`_Static_assert`/compile error, not a runtime surprise); stage 2 removes the dependency by using a `B_CLONEABLE_AREA` mapping the accelerant clones itself |
| R9 the box app_server may differ from the tree I read (box built 2026-11-13, tree is 2026-11-21) | L | box log strings `desktop is composited` / `compositor paced by a timer` match `Compositor.cpp:216`; the `AccelerantHWInterface` logic is old Haiku code |
| R10 EFI GOP surface alpha byte and format: plane reads ARGB8888, app_server writes B_RGB32 | L | `per_pixel_alpha = false` (V P1d 5.2); colour patch check in P2a.4 |

Not solved by P2a (by design): modes other than 1920x1080@60 (P2b, blanking full path, P1d.6), hardware cursor, DPMS, vblank IRQ and HPD (P1e), unload (P1f), page flipping from app_server, GART/system-memory surfaces (P1g), multi-monitor (links 0, 2, 3 have no sink here; DPIA skipped, P1c.3).

## 7. Decisions needed from the user

1. **Surface for P2a.** Recommended: variant S (the adopted GOP surface); variant A as optional P2a.7. Alternative: A first (matches the wording "driver's own buffer"), accepting the GOP copy delay and weaker fail-safe story.
2. **Bring-up trigger.** Recommended: first accelerant ioctl. Alternatives: boot (rejected, 2.2), first `open()`.
3. **Accelerant order.** Recommended: first start with the base `framebuffer.accelerant` (P2a.4), own `radeon_dcn.accelerant` after (P2a.5). Alternative: own accelerant from the start (one more new thing in the first real run).
4. **Gates in production.** Recommended: keep all; `GATE_CLOSED` after bring-up; text commands remain on the misc node, exclusive with the graphics path. Alternative: retire `GATE_PLAN`/commands after P2a.6.
5. **Names.** Recommended: driver `radeon_dcn`, node `graphics/radeon_dcn_<bus><dev><fn>`, signature `radeon_dcn.accelerant` (P1 plan 11.0 names kept), misc nodes `misc/radeon_dcn`, `misc/radeon_dcn_trace` kept for control and trace.
6. **Fallback mechanism.** Recommended: nothing beyond app_server's own (V) plus lazy bring-up and the `disabled` setting. No custom watchdog.
7. **P1d open items first?** Recommended: no; only `DCN_SETMODE_NO_CRC` (inside P2a.0). The "unchanged" check fix rides along with the next dev-tool change.
8. **Retrace poller before P1e.** Recommended: yes (60 lines, removes the timer pacing); alternative: skip, keep timer pacing until P1e.
9. **Packaging step.** Recommended: P2a.6 builds the `.hpkg` with `package create` (2 MB) from a scp'd staging dir on the box; confirm that this is allowed despite the "never build on the box" rule, else a Windows/WSL-side tool is needed (none identified, I).
10. **Exit bar.** Recommended: the 1 h soak plus 30 min load test of P2a.6, with the user watching the first and last 10 minutes; confirm whether a longer unattended soak (overnight) is wanted.

## 8. What could not be verified

- GitHub `haiku/haiku` was not fetched; all Haiku source cites are from the local Renku tree (same paths, I).
- The box's app_server and accelerant binaries were not disassembled; the code that runs on the box is assumed equal to the tree's (R9).
- `driver_settings` API behaviour for a driver named `radeon_dcn` on this box; `load_driver_settings` was not run.
- Whether devfs publishes a `graphics/` name and a `misc/` name from one driver linked only in `dev/graphics`: **yes** (5a).
- `vesa_info.h` C compatibility, the exact `vm_clone_area` prototype in this hrev (private, header read: `vm/vm.h`, not compiled), and `B_CLONEABLE_AREA` on a write-combined physical mapping cloned by a user team.
- PSP + DMUB load and `dc_create` timings are not in the P1c/P1d docs (hwinit 80 ms, detect 30 ms per link, commit+plane 55 ms are); the full bring-up time is now measured: 0.71 s to UP (5b).
- Same-address plane behaviour (R2): closed in 5b. Real-desktop underflow behaviour (R3): 900 s under load clean (5b); the 30 min load run is clean too (5f, run 2).
- The packagefs boot-state selection as a recovery for a system-package install was not checked in the loader source.
- Whether UMA carve-out bandwidth contention matters (I) was not measured.
