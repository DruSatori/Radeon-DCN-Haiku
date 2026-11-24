# AMDGPU P3 plan: DPMS, hotplug and a second head (Radeon 780M, DCN 3.1.4), then the final 2D release

Marks: **V** = verified (source line, command output, or hardware result). **I** = inference. **U** = the user at the Samsung. **K** = unattended, verified by the Kiwi capture on the dev PC with the lit Samsung as the control. **A** = agent (build, offline, review).
Paths: `ours` = this repo (`p1c-dc` @ 84728cf, package 0.3.0-1; read 2026-11-24). `Haiku` = the Renku tree in WSL `~/renku/Source` (HEAD 71197daf57; the tree P2b and P2c read; paths below are relative to `src/` unless they start with `headers/`). `upstream` = `upstream/linux/drivers/gpu/drm/amd/display/dc/` (Linux 7.4-rc3). `box` = `ssh haiku780` (Renku hrev60072+1188), read-only: `/dev/graphics/` holds `framebuffer` and `radeon_dcn_650000` (V), `/boot/system/bin/dpms` and `screen_blanker` exist (V).
Inputs: `AMDGPU-PORT-SCOPE.md` section 4 (P3), `AMDGPU-P2B-PLAN.md` (2.3, 2.4, 2.9, 2.10, decisions 17, 24, 25, 26, the P2b.11 row, 8h), `AMDGPU-P2C-PLAN.md` (structure and the cursor machine hooks), `include/dcn_backend.h`, `include/rdcn_ioctl.h`, `src/kernel/{host,modeset,gate_modeset,trace}.c`, `backend/dc/dc_backend.c`, `src/accelerant/accelerant.c`, the DC link code listed in 1.3 and 1.4, and the app_server, accelerant and devfs sources listed in 1.1, 1.2 and 1.5.
Status (2026-11-24): **plan approved 2026-11-24, P3.1a in progress.** Scope as decided by the user on 2026-11-24 (recorded as decision 1): **in:** (1) DPMS on/off/standby/suspend through the accelerant hooks, sleep and wake without a reset; (2) hotplug: HPD detect of connect and disconnect on both links, re-read EDID, rebuild the mode list, relight or stream-off, tell app_server as far as Haiku allows; (3) a **second head usable by app_server** (the capture device as a second screen). **Out: suspend/resume** (Haiku lacks it). The wrap is **a release only** (final 2D tag or prerelease plus docs), **no upstream proposal**. Autonomy: head-1 modesets may run unwatched with the capture as the verifier; head-0 steps are watched by the user; power-cycle only through a remote switch.

## 0. Summary and recommendations

| Question | Recommendation | Section |
|---|---|---|
| Order | P3.1 DPMS (head 1 by Kiwi first, then head 0 watched) -> P3.2 hotplug -> P3.3 second head in the driver (a node, tested without app_server) -> P3.4 app_server -> P3.5 release | 4 |
| DPMS how | **Reuse the proven machine:** OFF = stream-off (V: head 1, P2b.5, 50 cycles), ON = a forced modeset of the remembered mode on its surface (V: head 0 reprogram scope, P2b.7). Head 0 gets an "off" state it never had (`modeset.c:155`). DC's own `dpms_off` stream update (V `dc.c:4453-4475`) is the alternative, not taken first: a new write sequence and a new gate for no gain a TMDS sink can see | 2.1 |
| DPMS states | all four advertised (`ON`, `STAND_BY`, `SUSPEND`, `OFF`); on a TMDS link all three non-ON states are the same hardware state (no sync-only signalling exists), the requested state is only remembered and reported | 2.1 |
| Who calls it | the Screen Saver's `screen_blanker` and the `dpms` tool, through `BScreen::SetDPMS` -> app_server `AS_SET_DPMS` -> `HWInterface::SetDPMSMode` -> the accelerant hook; app_server also calls ON once at start (V). **app_server routes DPMS to its single HWInterface and ignores the screen id** | 1.2 |
| Hotplug detect | **poll** the HPD sense bit (V: already read in every verify) every 100 ms in a small kernel thread, debounce 3 samples, then `dc_link_detect` under the existing `GATE_DDC` (V: ran on both links at every bring-up). No IRQ: HPD interrupts need the IH ring, which P1e never built | 2.2 |
| Hotplug policy | head 1 gone: stream-off. Head 0 gone: **keep scanning** (nothing to power down that a reconnect does not rebuild). Reconnect: new EDID and list (generation bump), then a **forced relight of the same mode if the new list still has it**; the kernel never changes geometry behind app_server's back | 2.2 |
| Telling app_server | stock: nothing exists (V: the only caller of the "screen changed" path is the remote HWInterface). Proposed: a private accelerant hook returning a hotplug semaphore, one watcher thread in `AccelerantHWInterface`, node appear/disappear for head 1 through the devfs watch that app_server already has and ignores (V TODO). Stock app_server keeps its cached mode list: documented limit | 1.4, 2.4 |
| Second head | **a second graphics node served by the same kernel driver, one accelerant per node, the head index carried by the open cookie.** One accelerant per node works with no accelerant change: `load_add_on` loads a fresh image with its own globals every time (V `runtime_loader/elf.cpp:635-655`, the already-loaded shortcut is skipped for add-ons). Not: one node with two outputs (a new accelerant API), span (one 3840-wide surface, one mode for both heads), clone (kept as a fallback, 3.) | 2.3 |
| app_server work | **a design spike first, then a go/no-go.** app_server is single-screen at its core (V, 1.1). Recommended shape: one Desktop, one DrawingEngine, one virtual frame; an `AccelerantHWInterface` that drives N nodes and copies back-to-front per output. About 1.0-1.5k lines of C++ in a patch under `patches/`, carried like the drag-image patch | 2.4 |
| Size | driver and accelerant about 2.3k new lines (range 1.8-3.4k; P2b and P2c ran 2-3x their estimates), app_server about 1.2k (range 0.8-2.0k) | 4 |
| Defaults at the release | `dpms` true and `hotplug` true after their exits; `head1_node` **false** (a published second node could be picked by stock app_server, 5, R7); `hw_cursor` stays false (P2c decision 14) | 6 |

## 1. Facts at the start

### 1.1 How app_server handles screens today (V, `Haiku`)

| Item | Evidence |
|---|---|
| `ScreenManager` creates **one** `AccelerantHWInterface` and stops: the loop is `while (initDrivers) {...; initDrivers = false;}`, with the comment "Eventually we will loop through drivers until one can't initialize in order to support multiple monitors" | `servers/app/ScreenManager.cpp:193-212` |
| A `Screen` is one interface plus an id (`Screen(interface, fScreenList.CountItems())`); `AcquireScreens` hands the whole list to the Desktop and has "TODO: don't ignore the wish list" | `ScreenManager.cpp:127, 215-250` (`_AddHWInterface`) |
| app_server already watches `/dev/graphics` (`watch_node(B_WATCH_DIRECTORY)`) and **ignores the notification** ("TODO: handle notification") | `ScreenManager.cpp:84-86, 255-258` |
| `AccelerantHWInterface::Initialize` takes the **first** openable node: `for (i = 0; fCardFD != B_ENTRY_NOT_FOUND; i++) { _OpenGraphicsDevice(i); if (_OpenAccelerant() == B_OK) break; }`; `_RecursiveScan` counts every non-`vesa`/`framebuffer` entry under `/dev/graphics/`, subdirectories included. A second interface would start at 0 again and open the same node | `servers/app/drawing/interface/local/AccelerantHWInterface.cpp:184-207, 218-258, 263-290` |
| `_OpenAccelerant`: signature ioctl, `load_add_on(path)`, `B_INIT_ACCELERANT(fd)`, hooks into members (DPMS at `:403-406`) | `AccelerantHWInterface.cpp:292-360` |
| **Add-ons always load a fresh image:** the "already loaded" lookup in `load_library` runs only `if (!addOn)`. Two `AccelerantHWInterface`s in one team therefore get two accelerant images with separate `sInfo` globals | `system/runtime_loader/elf.cpp:635-655` |
| `VirtualScreen` is a list of screens but is single-screen in effect: each `AddScreen` overwrites `fDrawingEngine`, `fHWInterface` and `fFrame` ("TODO: this works only for single screen configurations"), `UpdateFrame` just sums widths ("TODO: compute virtual size depending on the actual screen position"), `RemoveScreen` returns `B_ERROR` ("not implemented yet") | `servers/app/VirtualScreen.cpp:153-160, 166-170, 186` |
| The Desktop draws through the one `fVirtualScreen.DrawingEngine()` / `HWInterface()` (9 `DrawingEngine()` uses in `Desktop.cpp`, 25 in `ServerWindow.cpp`, 23 `HWInterface()` in `ServerApp.cpp`); new windows go to `_DetermineScreenFor` = `ScreenAt(0)` ("TODO: choose the screen depending on where most of the area is"); the event stream and cursor are the one interface's | `Desktop.cpp:3488-3493`, `Desktop.h:143-145`, counts by grep |
| Screen ids are mostly ignored: `AS_SET_DPMS`, `AS_GET_DPMS_*` read the id and then use `fDesktop->HWInterface()`; five other handlers say "We aren't using the screen_id for now"; only the mode calls (`Desktop::SetScreenMode`, `GetScreenMode`) use `ScreenByID` | `ServerApp.cpp:3312-3390, 3409-3450`; `Desktop.cpp:794, 863, 903` |
| Configurations are stored per monitor identity (`ScreenConfigurations::BestFit(id, monitor_info)`), so a swapped monitor gets its own stored mode | `ScreenConfigurations.h`, `VirtualScreen.cpp:249-261` |
| The "monitor changed" path exists but only the **remote** interface uses it: `HWInterface::_NotifyScreenChanged` -> `ScreenChangeListener` -> `ScreenManager::ScreenChanged` -> `Desktop::ScreenChanged` (calls `SetPreferredMode`, then `_ScreenChanged`: redraw and `B_SCREEN_CHANGED` to the windows of that screen) | `drawing/HWInterface.cpp:1095-1103`, `drawing/interface/remote/RemoteHWInterface.cpp:292`, `ScreenManager.cpp:44-65, 180-190`, `Desktop.cpp:3640-3690` |
| The accelerant's mode list is cached once (`_UpdateModeList` only when `fModeList == NULL`); EDID and preferred mode are read from the accelerant on request | `AccelerantHWInterface.cpp:685-700, 735-760, 811-896` |
| Screen preferences' multi-monitor code is the old Radeon "settings tunnel" through `ProposeMode`; it tests for that private reply and does nothing otherwise | `preferences/screen/multimon.cpp:15-80, 189-230` |

### 1.2 DPMS in Haiku (V, `Haiku`)

| Item | Evidence |
|---|---|
| Hooks `B_DPMS_CAPABILITIES`, `B_DPMS_MODE`, `B_SET_DPMS_MODE` ("required if driver supports DPMS"); flags `B_DPMS_ON`, `_STAND_BY`, `_SUSPEND`, `_OFF`, `_REDUCED_ON`; `set_dpms_mode(uint32)` -> status; the mode flag `B_DPMS` | `headers/os/add-ons/graphics/Accelerant.h:49-51, 190, 197-201, 305-307` |
| Callers: `BScreen::SetDPMS` -> `AS_SET_DPMS` -> `HWInterface()->SetDPMSMode` (write lock, held for the whole blocking hook) -> `fAccSetDPMSMode`; `DPMSMode` and `DPMSCapabilities` take the read lock. Without the hooks: `B_UNSUPPORTED` | `servers/app/ServerApp.cpp:3409-3450`; `AccelerantHWInterface.cpp:1005-1042` |
| **`Desktop::Init` calls `SetDPMSMode(B_DPMS_ON)` once at start**, so an ON request with the head already on must be a no-op | `Desktop.cpp:528` |
| Who asks: `screen_blanker` (`SetDPMS(B_DPMS_ON)` on input, `SetDPMS(mode)` for the mode its timers chose; on failure it "keeps running the screen saver"), the `dpms` CLI (`on|standby|suspend|off|caps|state`), and the Screen Saver preferences, which show only the states `DPMSCapabilites()` reports | `bin/screen_blanker/ScreenBlanker.cpp:98-125`, `bin/dpms.cpp:20-58`, `preferences/screensaver/ScreenSaverWindow.cpp:488-501` |
| Other accelerants: intel_extreme reports all four and keeps the requested state in shared info; vesa forwards `VESA_GET_DPMS_MODE` / `VESA_SET_DPMS_MODE` and reads `dpms_capabilities` from the shared info | `add-ons/accelerants/intel_extreme/dpms.cpp:182-206`, `vesa/dpms.cpp:14-38`, `headers/private/graphics/vesa/vesa_info.h:49, 61-64` |
| Nothing in the driver or accelerant today: `set_dpms` OFF is stream-off, ON is `B_UNSUPPORTED`; head 0 has no off state; no DPMS hooks | `dc_backend.c:1272-1278`, `modeset.c:155`, `accelerant.c:292-` |

### 1.3 What DC does for DPMS and detect on DCN 3.1.4 (V, `upstream`; I where marked)

| Item | Evidence |
|---|---|
| DC's native DPMS is a stream update: `stream_update.dpms_off`: **OFF** = `link_set_dpms_off` (AVMUTE only for an HDMI signal, our heads are DVI-signalled; audio off; `blank_stream`; `disable_stream` then `disable_link` = the DMUB transmitter-off commands) with the pipe and plane resources kept, `optimized_required` set; **ON** = `prepare_bandwidth` then `link_set_dpms_on`. The update type is FULL | `core/dc.c:3192-3195, 4453-4475`; `link/link_dpms.c:2408-2500, 2590-2640` |
| `pipe_need_reprogram` is true when `dpms_off` differs, or the sink changed | `core/dc_resource.c:5576-5606` |
| Our proven off path is different: `do_stream_off` commits the **other** head's stream alone and releases this head's plane and stream (186 writes, DIG back end off, OTG off; 50 cycles on head 1, DC allocations flat at 179); ON is the P2b.3 modeset (489 writes, 140 ms) | `dc_backend.c:1239-1270`; P2B 8h.5 |
| DC detect: `link_detect` -> `detect_link_and_local_sink`: HPD state (`link_get_hpd_state`: `link_enc->funcs->get_hpd_state`, a **read**), `link_disconnect_sink` (drops `local_sink`, a new `dc_sink` object on every reconnect), DDC EDID read through `dm_helpers_read_local_edid` when connected; **a disconnect writes nothing** (type none, hdcp caps cleared). `verify_link_capability` follows; for DVI-signalled TMDS there is no training (the boot detect already runs with `skip_detection_link_training`) | `link/link_detection.c:495-503, 1104-1180, 1470-1560, 1580-1660`; `link/protocols/link_hpd.c:36-41`; `dc_backend.c:286-320` |
| Detect is an existing, proven gate: `GATE_DDC` allows only the DC I2C engine and DDC pad registers; HPD stays read-only; detect ran on both links at every bring-up, link 0 lit (`detect_links`) | `trace.c:450-470`, `host.c:1264-1300`, `host.c:1840` |
| The HPD sense bit is read today in every verify and sampler: `DC_HPD_INT_STATUS` at byte 0x14f50 + 0x20 x link, bit 1 | `host.c:2612-2632`, `host.c:759-763` |
| HPD interrupts would need the IH ring, MSI and DC's irq sources (`irq_source_hpd` is only logged); P1e never built them | `dc_backend.c:1202-1204`, P2B 2.9 |
| After a detect that replaced `local_sink`, the live stream still holds the old sink, so the next commit of that head is a reprogram (sink differs), not a seamless one (I from `pipe_need_reprogram`) | `dc_resource.c:5576-5606` |

### 1.4 What Haiku offers for hotplug (V, `Haiku`)

| Item | Evidence |
|---|---|
| No accelerant hotplug hook exists; the accelerant API has `B_ACCELERANT_PRIVATE_START` (0x80000000) for private hooks (a stock app_server never asks for them) | `Accelerant.h:25-82` |
| devfs can add and remove a legacy driver's nodes at run time: the driver calls the kernel function `devfs_rescan_driver(name)`, which re-runs `publish_devices`, publishes new names and **unpublishes missing ones**. Two drivers use it (usb stack, bluetooth_hid). It is private API (header `headers/private/kernel/fs/devfs.h`) | `system/kernel/device_manager/legacy_drivers.cpp:288-348, 1466-1474`, `devfs.cpp:2276-2280`, `add-ons/kernel/bus_managers/usb/Stack.cpp:419` |
| app_server's watch on `/dev/graphics` would see such nodes appear and vanish (1.1) | `ScreenManager.cpp:84-86` |
| A window is told about a screen change by `B_SCREEN_CHANGED` (frame, colour space) from `Desktop::_ScreenChanged`; there is no message for "monitor replaced" | `Desktop.cpp:3653-3690`, `headers/os/app/AppDefs.h:59` |

### 1.5 What our code does today (V)

| Item | Evidence | P3 consequence |
|---|---|---|
| One graphics node (`graphics/radeon_dcn_<bus><dev><fn>`), one cookie value `GFX_COOKIE`; one shared-info area, one mode list (`sModeList`, built once, `version != 0` = cached), one retrace semaphore and one poller (OTG0) | `host.c:177-185, 3967-3979, 3908-3930, 2081-2215`, `bringup_commit` `:1708-1723` | per-head arrays and a head-carrying cookie; list invalidation by generation |
| The machine already has two heads: `RDCN_HEADS` 2, per head `live`, `stuck`, `mode`, `surf`; head 1 = "the first other link with a sink", cached in `sHeadConn[1]` for the boot; `RDCN_SET_MODE` and `rdcn_ms_list` are head 0 only | `modeset.h:34-48, 58-77`; `host.c:2316, 2944-2953`; `modeset.c:208-260` | head parameter on list and set; the cache must be reset by hotplug |
| Head 0 cannot be off: `run()` returns `B_BAD_VALUE` for a NULL mode on head 0 ("no off state until DPMS (P2b.11)"); `revert()` and the DEAD/stuck rules assume head 0 is lit | `modeset.c:150-160, 102-135` | the DPMS state and its failure policy are new |
| Head 1 scanout is the slot at VRAM 40 MiB (16 MiB, enough for 1920x1080x4 = 8.3 MB), filled by the dev **test pattern**; the kernel mapping of the slots (`sSlots`, VRAM [8, 56) MiB, WC) is kernel-only; user space can clone only the GOP surface (`sFbArea`) | `modeset.h:16-20`, `host.c:2355-2385`, `1714-1723`, `4006-4012` | a clonable slot area for head 1, a black fill for app-driven modes |
| Head 1 has run 50 on/off cycles, the P2b.5 ladder (1080p60 with timing sync, 1080p50/30/24, 720p50/25/60, 1024x768, 800x600, 640x480 after the flag-clear fix) and failure boots, all with the Samsung lit; no head-0 modeset is recorded with head 1 lit: P2b.7 ran none (decision 21 g), and in P2b.10 the head-1 loop (50 of 50, under CPU load, app_server on head 0) and the head-0 `screenmode` loop ran as separate runs | P2B 8e-8h, 8j-8n | both-heads-live dry plans before any real run (R9) |
| Cursor: head 0 only, `GATE_CURSOR`, quiesce before every commit and rearm after head 0's publish | `modeset.c:91-100`, `gate_cursor.c` | the DPMS ON publish rearms; no head-1 cursor in P3 (decision 10) |
| The backend ABI already carries `crtc`/`conn`; `set_dpms` exists; `detect` and `read_edid` exist; no new op is needed for scope A | `dcn_backend.h:124-150` | ABI stays 3 unless a decision below adds an op |

## 2. Design

### 2.1 DPMS

| Item | Design |
|---|---|
| State | per head `on` / `off` plus the requested DPMS word (what `B_DPMS_MODE` returns), kept in a driver tail after `vesa_shared_info` (version, generation, per-head dpms state, per-head sink-present flag) so the hook is a memory read under app_server's read lock, not an ioctl |
| OFF (any of STAND_BY, SUSPEND, OFF) | the machine's stream-off: `cursor(QUIESCE)`, `commit(NULL)` (`do_stream_off`), verify "head is off" (OTG off, DIG back end off, unchanged for head 1), `h->live = false`, the mode and surface **kept**. For head 0 the scanout surface (VRAM 0) is never written, so the picture is intact at wake. Backend addition: after the commit check that the remaining head's stream is still on its OTG (`otg_offset` unchanged; DC could move it, R3) |
| ON | `run(head, h->mode, RDCN_MS_FORCE)` on the remembered surface: the existing steps 5-8, `publish`, `cursor(REARM)`. Head 0 takes the P2b.7 reprogram scope, head 1 the dark-head scope, the other head's registers protected as today |
| ON when already on, ON at app_server's start | no call, `B_OK` (V `Desktop.cpp:528`) |
| Failure | OFF fails: the verify/revert rules of the machine (head 1 stuck as in P2b; head 0: verify only, decision 4 as P2b.6). ON fails: **one retry at the adopted native mode** (the picture is already lost, a second try costs nothing more), then head 0 is DEAD for the boot (decision 4) and head 1 stuck. The user recovers over ssh or the remote switch |
| Gate | head 1: no change. Head 0 OFF needs a new scope `poweroff` in `gate_modeset.c` (own link, OTG, HUBP open for the DMUB off forms only; the other head same-value; no SET_PIXEL_CLOCK or on forms; SMU bounds unchanged), **frozen from dry plans** (P3.1b) and replayed on the host with mutations. ON uses the reprogram scope that P2b.7 froze |
| Accelerant | `B_DPMS_CAPABILITIES` (all four), `B_DPMS_MODE` (shared tail), `B_SET_DPMS_MODE` (`VESA_SET_DPMS_MODE` ioctl, errno back); `B_DPMS` in the mode flags; offered only when the kernel setting `dpms` is true and the bring-up is UP |
| Interplay | the retrace poller already tolerates a stalled counter and logs OTG/DIG transitions (P2B 2.9, 8k); while a head is DPMS-off a hotplug event is recorded and not acted on (2.2); the screen blanker's wake ON runs under app_server's write lock for the ON duration (about 0.2-1 s of work plus the sink's re-lock), recorded, budget decision 3 |
| Dev | `dpms <head> <on|standby|suspend|off> [s]` (with the auto-ON dead-man for head 0), `plan-dpms <head> <off|on>` (dry), `fail_at dpms-off`, `fail_at dpms-on` (one per boot) |

### 2.2 Hotplug

| Item | Design |
|---|---|
| Detection | one kernel thread `radeon_dcn hpd`, started at bring-up UP, reads `DC_HPD_INT_STATUS` sense of every physical link every `hpd_poll_ms` (100) and needs 3 equal samples (300 ms) before it acts; reads only, nothing traced |
| Rescan | under the command lock, over `GATE_CLOSED`, never while a head command or `RDCN_SET_MODE` holds the machine (the event stays pending and is retried): `GATE_DDC`, `detect(link)`, `read_edid`, EDID compare (length and a hash). Same EDID: no list change. Different, or gone: generation bump, per-link cache reset (`sHeadConn[1]`, `sModeList[head].version = 0`), shared-tail update, hotplug semaphore released |
| Policy, disconnect | head 1: stream-off through the machine (V path). Head 0: **hardware untouched**, flag "no sink" in the tail. A head that is DPMS-off stays off |
| Policy, connect | EDID read, list rebuilt by the existing `rdcn_edid_list` and `rdcn_ms_list`. If the head ran a mode and it is in the new list: `FORCE` modeset of that mode (the sink and PHY re-lock; for head 0 a reprogram). If not: **no relight on a new geometry**; the tail says "mode lost", the head stays as it is (head 0 keeps scanning) and the accelerant's list now shows what the new sink can do, so a patched app_server can pick (2.4) and a stock one at least shows the new list after a restart. A reconnect while DPMS-off updates the list and stays off; the ON uses the fresh list |
| Dev aid | `hpd force <link> off|on|auto`: the **read** of the HPD sense bit in `host_rd32` is overridden for that link, so DC's real detect runs on both its paths (disconnect: no DDC; connect: a real EDID read of the real sink). No hardware write, dev settings only. This makes every hotplug path testable unattended, including head 0, without touching a cable; the electrical side is the real-cable steps |
| Gate | no new gate: detect under `GATE_DDC`; the relight is an ordinary modeset (its scopes). A dry `plan-detect <link>` records what detect writes on a lit link (I: nothing outside the `kDdcAllowed` classes) |
| Settings | `hotplug` (default true after the P3.2 exit), `hpd_poll_ms`, `fail_at rescan` |

### 2.3 The second head: a second node served by the same driver

| Question | Answer |
|---|---|
| Does one accelerant clone per node work? | Yes for **separate nodes**: each node's `B_INIT_ACCELERANT(fd)` gets its own image and globals (V loader, 1.1); the accelerant needs no head awareness except the frame-buffer offset. The head index is the open cookie (`GFX_COOKIE` for head 0, `GFX1_COOKIE` for head 1); every ioctl (`VESA_GET_PRIVATE_DATA`, clone, `RDCN_GET_MODES`, `RDCN_SET_MODE`, retrace, DPMS, hotplug) routes by it. A clone (`B_CLONE_ACCELERANT`, device name ioctl) already returns the node's own name (V `host.c:4016`) |
| Node name and publication | head 0 unchanged (`graphics/radeon_dcn_650000` on the box). Head 1 = `graphics/radeon_dcn_650000_1`, published at load only if the setting `head1_node` is true and link 1 has a sink; **republished with `devfs_rescan_driver("radeon_dcn")` when that sink appears or goes** (decision 9). app_server must open nodes **by path**, not by scan index (the index order is directory order, I) |
| Per-head state | `sShared[2]` and per-head shared areas (head 1: its slot's current mode, pitch, EDID, name "Radeon 780M head 1"); `sModeList[2]`; per-head retrace semaphore and poller (OTG1 counter; the poller body already works from a nominal period and a counter register, a head parameter and a thread each); `modes_build(head)` over `head_edid(head)`; `rdcn_ms_list/set(head)` (the list-match and range rules of P2B decisions 24-25 as for head 0); head 1's geometry is not locked to the native one |
| Frame buffer | head 1's surface is its slot (VRAM 40 MiB, 16 MiB). A clonable kernel area over the slots (the `sSlots` mapping, made at bring-up for head 1 instead of at the first pattern fill); the accelerant returns `fb base + slot offset`. The kernel fills the slot **black** for an app-driven mode (the pattern stays for the dev commands). The surface is never moved during a mode change on the same head (pitch = width x 4 at the 256-byte alignment the backend takes) |
| Cursor | head 1: software only in P3 (decision 10). With `hw_cursor` off (the shipped default) nothing differs |
| Both heads live | shared clocks (dispclk, dppclk, SMU bounds from the other head's pixel clock: the scope's `other_khz`, V `gate_modeset.h:14-24`), DC timing sync when both run 1080p60 (V head 1 under a lit head 0, 7 extra writes, P2B 8h.2), pipe choice (R5 check in the backend). **Head 0 modesets and DPMS with head 1 lit are not recorded anywhere**: dry plans first (P3.1b, P3.3c), then real runs with the user watching the Samsung and the capture running on head 1 |
| Alternatives | **One node, two outputs:** a private accelerant API that app_server must learn, no use of the Screen-per-device design app_server already has. **Span (one wide mode, `virtual_width` 3840, each head scanning a half):** no app_server change for drawing, but one mode and one timing family for both sinks, the 16 MiB slot barely holds 3840x1080x4 (16.6 MB), head 0 would have to leave the GOP surface, and a monitor swap changes the app_server mode. **Clone (head 1 scans head 0's surface):** driver-only, needs equal active size; cheap, shown in 3 as a fallback |

### 2.4 app_server changes (patch set under `patches/`, carried like `app_server-drag-hwcursor.patch`; sizes are I until the spike)

| Piece | Change | Lines (I) |
|---|---|---|
| Device selection | `AccelerantHWInterface` takes the node path (or index) instead of scanning from 0; `ScreenManager::_ScanDrivers` loops over the nodes, in path order | 60 |
| Hotplug in a single screen | one watcher thread per interface, waiting on the accelerant's private hotplug semaphore (`B_ACCELERANT_PRIVATE_START + n`; absent for other accelerants); on a release: `fModeList` invalidated, `GetEDID`/monitor info re-read, `_NotifyScreenChanged`; a **new** `Desktop::MonitorChanged(screen)` (not `ScreenChanged`, which forces the preferred mode): keep the current mode if still listed, else the stored configuration for the new monitor (`BestFit`), else preferred; then `_ScreenChanged` | 150 |
| Node appear/disappear | `ScreenManager::MessageReceived` handles `B_ENTRY_CREATED` / `B_ENTRY_REMOVED` for `/dev/graphics` (fills the existing TODO): add or retire an output | 100 |
| Two outputs | recommended shape: **one Desktop, one DrawingEngine, one virtual frame**; a multi-output `AccelerantHWInterface` (outputs = nodes, each with its front buffer, frame offset and accelerant) over one back buffer; `_CopyBackToFront` splits the region per output; the software cursor drawn per output; frames side by side (head 1 right of head 0, setting); `VirtualScreen::UpdateFrame` and the configurations per output; windows can span and move across | 600-1000 |
| DPMS | `AS_SET_DPMS` and the two getters apply to every output (`B_DPMS_ON` at start included) | 40 |
| Not in the patch | Screen preferences UI for positions or per-output modes (position by a setting, modes of head 1 through the stored configuration), true per-Screen DrawingEngines (the upstream TODO, 2k+ lines, not taken), `BWindowScreen` | 0 |

### 2.5 Verification tooling

| Tool | Use |
|---|---|
| `tools/capture_check.py` (V P2b.2) | the Kiwi frame grab decoded to "no signal" or the test pattern id, rate and size; reused for DPMS off/on, hotplug and the head-1 accelerant tests |
| a marker app (Haiku, new, ~120 lines) | a borderless window filling a given frame and drawing the same pattern through app_server, so the capture decodes "the desktop's second screen" automatically in P3.4 |
| `rdcn_head1` test client (Haiku, new, ~250 lines) | opens the head-1 node, loads the accelerant image as app_server does, sets listed modes, draws into the frame buffer, drives DPMS hooks and the retrace semaphore: the P3.3 verifier without app_server |
| `hpd force` (2.2) and the dev `dpms` / `plan-*` commands | unattended hotplug and DPMS loops; the user's real cable pulls are the electrical check |

## 3. Candidates: in P3 or deferred

| Candidate | Decision | Why |
|---|---|---|
| DPMS on both heads, four states, hooks, `B_DPMS` | **P3 core** | scope |
| HPD polling, rescan, relight policy, hotplug semaphore | **P3 core** | scope |
| Second node, per-head state, both-heads-live runs | **P3 core** | scope |
| app_server: node selection, hotplug watcher, `MonitorChanged`, two outputs, DPMS to all | **P3 core**, behind a go/no-go after the spike | scope; the largest and least certain piece |
| Clone mode in the driver (head 1 scans head 0's surface, equal size, ~150 lines) | **fallback only**, if the app_server patch is stopped at the checkpoint | gives the capture device the desktop with no app_server change |
| DC-native `dpms_off` path | defer | a new write sequence and gate for no visible benefit |
| HPD interrupts (IH ring, MSI) | defer | P1e; polling at 100 ms is enough for a person plugging a cable |
| Head-1 hardware cursor | defer (decision 10) | P2c-sized work (~350 lines, own stages); software cursor works |
| Per-output modes in Screen preferences, display position UI | out | no Haiku support to build on (1.1) |
| Audio over HDMI, HDMI-mode signalling, HDR, PSR | out | as P2b |
| Suspend/resume | **out (user)** | Haiku lacks it |
| Upstream proposals | out (user) | release only |

## 4. Stages

**A** = agent (build, offline, review). **K** = unattended, Kiwi-verified, the Samsung desktop untouched and watched only through the machine's own controls (snapshot, poller, underflow). **U** = the user at the Samsung, a second terminal on `tail -f /var/log/syslog` and ssh open. Reboot between U stages; a KDL hangs the box until the remote switch. Size = lines of new C, C++ or script (I; P2b and P2c ran 2-3x). The failure rule of every real boot is P2B decision 21 f (a refused write or DMUB command, a DC error, a verify FAIL, a count surprise, no picture where one is due 10 s after the call returns: stop, no second try in the boot, report, reboot).

| Step | What | Exit criterion | Who | Risk | Rollback | Size |
|---|---|---|---|---|---|---|
| **P3.1a** DPMS build | machine: head state `off`, `rdcn_ms_dpms`, ON = FORCE modeset of the remembered mode, retry-at-native on a failed ON, cursor quiesce/rearm; remaining-head `otg_offset` check in stream-off; `VESA_GET/SET_DPMS_MODE` ioctls (head from the cookie), the shared tail, accelerant hooks and `B_DPMS`, settings `dpms`, `fail_at dpms-on/off`, dev `dpms`; **no GPU write at load, `dpms` false** | `-Werror` build, `check_build.sh`, `license_gate.sh`, `host_selftest` pass with the new machine cases: OFF/ON order of steps, standby = suspend = off, ON when on is a no-op, ON failure then native retry then DEAD, cursor order, busy, stuck head; a boot with `dpms false` is the 0.3.0-1 behaviour (762 writes, 0 refused, hooks NULL) | A | L | `dpms false` | ~450 |
| **P3.1b** DPMS dry plans and the head-0 scope | two boots: head 0 `plan-dpms 0 off` then `plan-dpms 0 on` (head 1 dark), and the same with head 1 lit (a real head-1 modeset first, K); freeze `poweroff` in `gate_modeset.c` from the fixtures | `docs/trace/p3-dpms-*.txt` committed; every write named; DC kept head 1 on OTG1; DMUB commands only the off forms for OFF and the P2b.7 families for ON; SMU messages inside the P2b bounds; the scope replays every fixture at 0 refused and refuses the mutations (another pipe, an on form under OFF, a lower SMU bound with head 1 lit, a write to head 1's registers other than same-value) | A + K (U light for the head-0 boots: the bring-up writes are real) | L-M | reboot | ~200 |
| **P3.1c** head-1 DPMS loop | `dpms 1 off|standby|suspend|on` cycles at 1280x720@60 and 1920x1080@60, 50 of each; capture decodes no-signal while off and the pattern after ON; one `fail_at dpms-on` boot | 50/50 per mode: verify PASS, capture right in both states, 0 refused writes and DMUB commands, lit snapshot differs 0, poller missed 0, underflow 0, DC allocations flat (179), writes = 762 + n x (489 + 186); ON time and picture-return time recorded; the failure boot ends as designed (head 1 stuck, desktop unharmed) | K | M | stream-off, reboot | ~40 (scripts) |
| **P3.1d** head-0 DPMS, watched | boot A: dev `dpms 0 off 20` (auto-ON); boot B: `dpms off`, `dpms standby`, `dpms suspend`, `dpms on`, `dpms state` through app_server; boot C: `screen_blanker` with stand-by 1 min, suspend 2 min, off 3 min, wake by mouse and key; boot D: `hw_cursor true`, cursor present after wake; boot E: `fail_at dpms-on` (retry at native, then DEAD or recovered); warm reboot at the end | each: verify PASS, the picture identical after ON (U), cursor present, app_server alive, 0 refused, wake-to-picture within the decision 3 budget, `screen_blanker` and the Screen Saver preferences show the states, no KDL; the warm reboot is UP and MATCH (R2) | U | **M-H** (the first lit-link off state; P2b.7's ON half is proven) | `dpms false`, remote switch | ~30 |
| **P3.1e** DPMS loops and package | head-0 loop of 50 `dpms off`/`on` (the user watches the first and last 10, the middle on his agreement as P2B decision 16) with a head-1 loop in the background; 3 cold boots; fail-safe boot; package 0.4.0~p3.1 | 50/50, underflow 0 in every poller window (both heads), 0 refused, no KDL, allocations flat, the P2b.9 matrix (a), (b), (e), (f) repeated once | U + K | M | package remove, `dpms false` | ~20 |
| **P3.2a** hotplug build | HPD poller thread, debounce, rescan under `GATE_DDC`, EDID compare, generation, policy actions, `RDCN_GET_HOTPLUG_SEM`, tail fields, accelerant list and EDID refresh on a generation change, `hpd force`, settings `hotplug`, `hpd_poll_ms`, `fail_at rescan`; **default false** | build and host tests: the state machine selftest (debounce, flap, disconnect/connect while on, off, busy and DPMS-off; same and different EDID; a relight failure), the list rebuilt from the Samsung and Kiwi fixtures (V in `docs/trace`) | A | L-M | `hotplug false` | ~600 |
| **P3.2b** detect dry plan | `plan-detect 1` (K, with `hpd force 1 on` and a real link-1 sink) and `plan-detect 0` (U light: link 0 lit, one dry plan per boot) | fixtures committed; the writes are all inside `kDdcAllowed` (or the diff is named and decided), no DMUB, no SMU, no OTG/DIG/PHY register; replay under `GATE_DDC` at 0 refused | K + U light | L-M | reboot | ~60 |
| **P3.2c** link-1 hotplug loop | `hpd force 1 off|on` 100 times at 0.2-10 s intervals, including 50 ms flaps; with head 1 on, off, DPMS-off, and during a head-1 modeset (deferred) and a head-0 DPMS; capture after each reconnect; experiment E1: does a PC-side disable and enable of the capture device drop the sink's HPD (if so, 20 real cycles) | each reconnect: the pattern back within 3 s, list and EDID generation bumped once, 0 refused, lit snapshot differs 0, poller missed 0, no stuck head, no leaked DC allocation (179 flat); flaps produce one event per 300 ms; E1 answered | K | M | `hotplug false` | ~40 |
| **P3.2d** head-0 hotplug, watched | `hpd force 0 off` 10 s then `on` (3x); then the real cable pull 10 s (5x); a pull while DPMS-off; a pull during `screen_blanker`; the monitor's own power button | head 0 keeps scanning while "gone"; at the reconnect the same mode is relit (verify PASS) and the picture is back within the decision 3 budget; app_server alive; EDID generation bumped; a monitor power-off that drops HPD is recorded either way (R4) | U | **M-H** (a forced relight of the lit link on a real event) | `hotplug false`, remote switch | ~30 |
| **P3.2e** stock app_server and package | with stock app_server: list and EDID after a hotplug through the accelerant hooks, `screenmode`, Screen preferences open during a replug (no crash, the stale-list behaviour recorded); package 0.4.0~p3.2; the P2b.9 matrix once | no crash or hang; the recorded behaviour is the documented limit; 0 refused | U | L-M | `hotplug false` | ~40 |
| **P3.3a** second node build | cookie per head, per-head shared info, mode lists, retrace semaphores and pollers, `modes_build(head)`, `rdcn_ms_list/set(head)`, head-1 slot area and black fill, accelerant frame-buffer offset, node publication (`head1_node`, `devfs_rescan_driver`); **`head1_node` false by default** | build and host tests (machine with two heads, per-head list-match, the cookie routing); `head1_node false` is the P3.2 behaviour byte for byte | A | L-M | `head1_node false` | ~700 |
| **P3.3b** head-1 through the node | `rdcn_head1` client against the node: every listed mode set through the accelerant hooks, a moving pattern in the frame buffer, DPMS hooks, retrace semaphore rate, hotplug through node appear/vanish; a second team clone; **head 0's node untouched** | per mode: verify PASS, capture decodes, retrace rate within 0.1 Hz, underflow 0 over 60 s, the client survives node removal; both nodes' accelerants loaded in one process (image separation V by test); lit snapshot differs 0 | K | M | `head1_node false` | ~300 (kernel part counted in 3a; the client ~250) |
| **P3.3c** both heads live | dry plans: `plan-modeset 0 <mode>` with head 1 lit and `plan-dpms 0 off|on` (fixtures, scope check); real, the user watching: head 0 through `modeset 0` to 6 modes (as P2c.4) and DPMS while head 1 runs the moving pattern under the capture; then head 1 modes while head 0 runs a window drag | head 1's capture continuous (no frozen frame, no rate change beyond 0.1 Hz) during every head-0 change; head 0 verify PASS, no blink beyond the known blank, underflow 0 both heads, 0 refused; the SMU lower bound rule held | A + K, U for the head-0 steps | **M-H** (head 0 modesets with head 1 lit are new) | stream-off head 1, reboot | ~60 |
| **P3.3d** package | 0.4.0~p3.3; the P2b.10 head-1 loop of 50 cycles on the node path | 50/50 as P2b.5, allocations flat | K | M | `head1_node false` | ~20 |
| **P3.4a** app_server spike and checkpoint | read the stages' needs against a prototype of the multi-output interface built in a Renku worktree and run on the box with the head-1 node (a patch under `patches/`); a short design note with a sized list | a prototype shows the desktop's right-hand part on the Kiwi (capture decode of the marker app); **a go/no-go with the re-sized estimate from the user**; no-go: the clone fallback (P3.4z) | A + K | M | drop the patch | ~300 (prototype) |
| **P3.4b** app_server, single screen | node selection by path, hotplug watcher and the private semaphore hook (accelerant side ~40), `Desktop::MonitorChanged`, `ScreenManager` node events | P3.2d and P3.2e rerun with the patch: list and mode refreshed after a replug, a different stored configuration chosen for a different monitor (simulated by a second EDID file, I), no crash | U | M | stock app_server (the patch is a package) | ~250 |
| **P3.4c** app_server, two outputs | the multi-output `AccelerantHWInterface`, frames side by side, per-output cursor (software), DPMS to all outputs, output add/remove | a marker app moved to the right of head 0 appears on the capture (decode PASS) and a window dragged back disappears from it; DPMS from `screen_blanker` blanks both and wakes both; removing head 1 (`hpd force 1 off`) retires the output and the desktop frame shrinks, adding it restores it | K + U | **M-H** | stock app_server, `head1_node false` | ~700 |
| **P3.4d** app_server matrix | windows across the outputs, workspace switches, `screenmode` and Screen preferences on head 0 with head 1 lit, app_server `kill` and restart with both heads, reboot with both, the fail-safe boot (framebuffer on head 0 only), `hw_cursor true` boot (head 0 hardware cursor beside a software cursor on head 1), video on head 1 | all pass; app_server survives each change; underflow 0 in every poller window; 0 refused; no KDL | U + K | M-H | stock app_server | ~100 |
| **P3.4z** clone fallback (only after a no-go) | head 1 scans head 0's surface at the same size (timing of its own, refresh within 1 Hz), follows head 0's mode changes | the capture decodes the live desktop; head 0 unchanged | K + U | M | `clone false` | ~150 |
| **P3.5** soak, boots, release | 30 min with both heads and the user's mouse (first and last 10 min watched), 3 cold boots with a stored head-0 mode, the P2b.9 and P2c.5 matrices once, hotplug and DPMS loops in the package; docs (README, settings, known limits, the patch list); package **0.4.0-1** and the tag or prerelease | **P3 exit:** DPMS 50/50 on both heads and through `screen_blanker`; hotplug 100/100 on link 1 and the real pulls on link 0; the desktop on the capture through app_server; underflow 0 in every poller window; 0 refused writes and DMUB commands in every bring-up and run; allocations flat; no KDL; defaults as decision 14 | U + K | M | package remove, settings off | ~60 |

Risk labels as in P2B: L no write or only proven writes; M proven writes in a new setting; H first time on this path.

## 5. Risks and open questions

| Risk | Level | Mitigation |
|---|---|---|
| R1 head 0's OFF state is new: the first off of the lit link by DPMS (its ON half is the proven P2b.7 reprogram) | M-H | the same code on head 1 first (K, 50 cycles); dry plans and a frozen scope; watched; the remote switch |
| R2 a failed ON leaves a black screen | M | one retry at native, then DEAD; ssh and the remote switch; `dpms false` |
| R3 removing head 0's stream while head 1 is lit: DC may move head 1's pipe | M | the `otg_offset` check, dry plan with both lit, the machine's verify of both heads |
| R4 a sink drops HPD when it sleeps or powers off, so DPMS looks like a hotplug | M | events while DPMS-off are recorded and not acted on; a monitor power-button test (U) |
| R5 the kernel relights or changes a mode behind app_server's back, so app_server draws the wrong geometry | M | relight only the same mode; never a geometry change without a Screen call (2.2); a "mode lost" flag for a patched app_server |
| R6 stock app_server keeps a stale list after a hotplug | L | documented; the accelerant answers current data; a restart refreshes |
| R7 a second node is picked by stock app_server as its only screen (the scan index order is directory order, I) | M | `head1_node` false by default; app_server patch opens by path |
| R8 `devfs_rescan_driver` is private API; unpublishing a node that is open | M | used by two in-tree drivers (V); tested with the client holding the node open (P3.3b); the setting off keeps both nodes out |
| R9 head 0 modesets and DPMS with head 1 lit (shared dispclk, SMU bounds, timing sync at 1080p60 in the other direction) | M-H | dry plans first, the scope's `other_khz` rule, head 1 at 720p first, the user watching |
| R10 underflow on head 1 under a real app_server load (P2b tested static patterns; the flag-clear fix of 0.1.0-8 hid a start-up one-shot, cause not found) | M | poller windows per head, the verify's underflow term, the soak; 1080p60 only if the 720p run is clean |
| R11 DC's detect on a lit link at run time writes something outside `GATE_DDC` | L-M | `plan-detect` on both links before any real rescan; a refusal aborts and clears `hotplug` for the boot |
| R12 the app_server patch is bigger than 1.5k lines or drifts with the Renku base | M | the spike and a go/no-go; the clone fallback; patches kept as upstream-style commits (no proposal) |
| R13 the capture cannot tell standby from off, rescales input, and the vendor app holds the device (V, P2B 2.10) | L | the machine's own verify (OTG, DIG back end, HPD) is the authority for state; the capture for "a picture or none" |
| R14 `hpd force` masks a real event during a test | L | dev setting, read-path only, logged, `auto` restores; refused unless `hotplug` is on |
| R15 the retrace poller thread (real-time priority) twice | L | CPU 0.35 % each in P2b; per-head windows in the dump |
| R16 trace ring: DPMS and relights are full sequences (186 and 489 writes) | L | 65 536 entries; the loops are accounted as in P2b.5 (writes = 762 + n x per-cycle) |

Not solved by P3 (by design): suspend/resume, HPD interrupts, a head-1 hardware cursor, per-output modes in Screen preferences, true per-Screen DrawingEngines, audio, HDR, upstreaming.

## 6. Decisions (numbers are this plan's; P2B and P2C decisions are quoted as "P2B n", "P2C n"; all approved 2026-11-24)

1. **Scope, order and exit. Approved by the user 2026-11-24 as recommended.** Record the user's decisions of 2026-11-24 as the scope (header). Order P3.1 -> P3.5, exit as P3.5. Recommended: yes. Alternative: second head before hotplug (no: hotplug is the policy the second node depends on).
2. **DPMS implementation. Approved by the user 2026-11-24 as recommended.** OFF = stream-off, ON = a forced modeset of the remembered mode (2.1). Recommended: yes (proven writes, no new ones). Alternative: DC's native `dpms_off` stream update (keeps the pipe; new sequence, new gate, a dry-plan project of its own).
3. **DPMS states and wake budget. Approved by the user 2026-11-24 as recommended.** All four states advertised and mapped to the one off state; wake-to-picture budget **<= 5 s** (head 0), recorded per run. Recommended: yes. Alternative: `ON` and `OFF` only (the Screen Saver then offers only the off timer).
4. **Failed ON. Approved by the user 2026-11-24 as recommended.** One retry at the adopted native mode, then head 0 DEAD for the boot (head 1 stuck). Recommended: yes. Alternative: no retry (P2B decision 4 as it stands, a black screen on the first failure).
5. **HPD detection. Approved by the user 2026-11-24 as recommended.** Polling every 100 ms, 3-sample debounce, in a kernel thread; no IRQ. Recommended: yes. Alternative: HPD interrupts through the IH ring (P1e: MSI, ring, DC irq sources; +800 lines and the first interrupt on this chip).
6. **Hotplug policy. Approved by the user 2026-11-24 as recommended.** Head 1 gone: stream-off. Head 0 gone: untouched. Reconnect: new list, forced relight of the same mode only; a geometry change only through app_server. Recommended: yes. Alternative: stream-off head 0 on disconnect (saves the PHY power, costs a full ON at every replug); relight at the new sink's native mode (breaks a stock app_server's geometry).
7. **Telling app_server. Approved by the user 2026-11-24 as recommended.** A private accelerant hook returning a hotplug semaphore for a changed monitor on an existing output, and node appear/vanish for head 1, both consumed by the app_server patch. Recommended: yes. Alternative: node events only (head 0 monitor swaps then need an app_server restart); polling EDID from app_server.
8. **Second head architecture. Approved by the user 2026-11-24 as recommended.** A second graphics node of the same driver, one accelerant per node, the head in the cookie (2.3). Recommended: yes. Alternatives: one node with two outputs (a new accelerant API); span (one wide mode); clone (P3.4z fallback).
9. **Head-1 node publication. Approved by the user 2026-11-24 as recommended.** Setting `head1_node`, default **false** at the release; when true the node exists only while link 1 has a sink (`devfs_rescan_driver`). Recommended: yes. Alternatives: always published (risk R7); published once at load only (no dynamic node, no node events).
10. **Head-1 cursor. Approved by the user 2026-11-24 as recommended.** Software only in P3; the hardware cursor stays head 0 and opt-in. Recommended: yes. Alternative: a head-1 hardware cursor (+~350 lines, `GATE_CURSOR` scope for HUBP1/CNVC1/OPP1, its own stages).
11. **app_server shape and the checkpoint. Approved by the user 2026-11-24 as recommended.** One Desktop, one DrawingEngine, a multi-output interface; side by side; a spike and a go/no-go (P3.4a). Recommended: yes. Alternatives: true per-Screen engines (2k+ lines, the upstream TODO); stop after P3.4b (hotplug for one screen) and ship clone.
12. **Both-heads-live rules. Approved by the user 2026-11-24 as recommended.** Dry plans before any real head-0 change with head 1 lit; head 1 follows the head-0 list rules (list-match, black fill, no geometry lock); 720p before 1080p60. Recommended: yes. Alternative: head 1 limited to the modes P2b.5 ran.
13. **Autonomy and presence. Approved by the user 2026-11-24 as recommended.** As the user recorded: K stages unattended, U stages watched, power-cycle through the remote switch only; the middle of the head-0 DPMS loop unwatched only with the user's agreement (P2B 16 pattern); real cable pulls are U. Recommended: yes.
14. **Defaults and packaging. Approved by the user 2026-11-24 as recommended.** 0.4.0-1: `dpms` true, `hotplug` true after their exits, `head1_node` false, `hw_cursor` false; the app_server patch is shipped as a file in `patches/` and a build note, not in the package. Recommended: yes. Alternatives: `dpms` false (opt-in); an app_server package (a system-package replacement, not attempted so far).
15. **No upstream work. Approved by the user 2026-11-24 as recommended.** The patches stay upstream-style and documented; no proposal in P3. Recommended: yes (user).

## 7. What could not be verified

- **Nothing ran.** Every hardware statement is from code, DC source, the P2b and P2c records, and two read-only box facts. Not known: how the Samsung and the Kiwi behave on TMDS loss (a sink that drops HPD in standby, R4), the time to picture after ON, and whether the capture device's HPD can be dropped from the dev PC (E1).
- DC's runtime detect on a **lit** link is from reading `link_detection.c` and from the boot detect, which ran on both links; its writes at run time are I until `plan-detect` (R11).
- `devfs_rescan_driver` was read in the tree and its two in-tree users; unpublishing a node that a client holds open, and the order of `/dev/graphics` entries, are I.
- The "fresh image per `load_add_on`" claim is from the loader source (V) and must be shown on the box with two accelerant images in one team (P3.3b).
- app_server sizes (2.4) are estimates from the call sites; the spike decides. The Renku working tree was read, not the public Haiku tree.
- DC's pipe choice for head 1 when head 0's stream is removed (R3) and head 0 modesets with head 1 lit (R9) are I.
- Whether `screen_blanker`'s default timers are used by the user, and how the Screen Saver preferences present DPMS states with four capabilities, are not checked on the box.
- **Size:** about 2.3k driver lines plus about 1.2k app_server lines; the second-head per-head plumbing, the both-heads-live gate work and the app_server two-output interface are the likely overruns.

## 8. Results

(Left empty. Each stage adds a subsection here when it runs: marks as at the top, the commit, the package, the fixtures under `docs/trace/p3-*`, and the box state.)

### 8a P3.1 DPMS

### 8b P3.2 hotplug

### 8c P3.3 second node

### 8d P3.4 app_server

### 8e P3.5 release
