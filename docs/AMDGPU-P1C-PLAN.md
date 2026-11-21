# AMDGPU P1c plan: run Linux DC on Haiku for the Radeon 780M (DCN 3.1.4)

Marks: **V** = verified (source line, command output, or hardware result). **I** = inference.
Paths: `amd/` = `linux/drivers/gpu/drm/amd/` (Linux 7.4-rc3, 65e4fd94). `dc/` = `amd/display/dc/`. `box` = `ssh haiku780` (read-only for planning; boot volume 1 GiB, never build or unpack there).
Inputs: `AMDGPU-P1-PLAN.md` (P1c/P1d rows, sections 7, 8, 9, 11), `DC-SHIM-MEASUREMENT.md` (file set, 118 names, 101 undefined symbols, 44 DM callbacks, single-ASIC patch, 7 stubs, FPU 19 sites / 13 SSE files).
Start state: `main` at ecf94c2. P1a (HUBP flip) and P1b (DMUB loaded through PSP 13.0.4, `dal_fw`=1, NULL and QUERY_FEATURE_CAPS round trips) are done on hardware.
Status 2026-11-20: **P1c complete** (P1c.0, 1a, 1b, 2a, 2b, 3 done on hardware; branch `p1c-dc` @ 06f583c). Open from this plan: P1c.1c items 2-3 (DML under a timer storm, DML hash vs quiet run) have no code; `selftest` (`src/kernel/worker.c`) covers only the worker, the 128 KiB stack and the MXCSR wrapper. P1d.0 carries them. Next: `AMDGPU-P1D-PLAN.md`.

## 0. Decision (user, 2026-11-20)

- **Run DC now (Option A), staged through seamless boot (Option C).** The recommended route in `DC-SHIM-MEASUREMENT.md` section 6 stands.
- **Native Haiku DCN (Option B), up to a full native replacement of DC, stays a supported future path.** P1c is built so that nothing above one small interface knows DC exists (section 1), and the DC work is recorded as a spec for a native backend (sections 1.5, 10).

| Question | Recommendation | Section |
|---|---|---|
| Layout | `upstream/` (526 non-generated files, committed, unmodified) + `overlay/` (new files: stubs, shim headers) + scripted single-ASIC transform; 37 register headers fetched at configure time | 2 |
| Build | Cross-compile on the dev PC (WSL Ubuntu 24.04, aarch64) with Ubuntu's `gcc-13-x86-64-linux-gnu`, Haiku sysroot copied from the box; Meson | 3 |
| Shim | 0.4-0.8k header shim (two-world rule) + dm-lite 2.5-4k; 44 callbacks, 16 real in P1c, 28 stubbed | 4 |
| FPU/stack | wrapper = depth counter + MXCSR; one worker thread on a 128 KiB area stack via asm trampoline; measure with `-fcallgraph-info=su` + stack painting | 5 |
| Atom | `atom-lite` (header parse + counting `execute_table` stub), because `debug.dmub_command_table = true` on 3.1.4 | 6 |
| DMUB | native PSP load (P1b) stays; vendored `dmub_srv` takes over from `dmub_srv_hw_init` on | 7 |
| Gate | P1c.0 offline, .1a/.1b read-mostly, .2a dry run, .2b real hw init, .3 detect + EDID; scanout unchanged at every step | 8 |

**Finding that changes the plan (V): DC's seamless boot is eDP-only.** The box drives an external monitor (P1b.0: `SCRATCH5 edp_on`=0). `dc_validate_boot_timing` returns false unless `sink_signal == SIGNAL_TYPE_EDP` (`dc/core/dc.c:1887`), so no stream will be marked seamless (`dc/core/dc_resource.c:4231-4238`). What still keeps the live pipe is the `init_pipes` skip in `dcn31_init_hw` (`dc/hwss/dcn31/dcn31_hwseq.c:195-218`), which is keyed on `config.seamless_boot_edp_requested`, not on the sink. P1c.2 therefore keeps the GOP pipe alive through init, and the first real modeset (P1d) re-programs it (the monitor will blank once there). Details in 8.2.

## 1. Display-backend boundary (keeps the native path open)

### 1.1 Rules

1. The accelerant, the ioctl layer, and every kernel file outside `backend/dc/` include only `include/dcn_backend.h`. No `struct dc`, `dc_*`, `dmub_*`, `u32`, or Linux type appears in it.
2. A backend is a `const dcn_backend_ops` table. `backend/dc/` is backend #1, `backend/native/` is #2 (starts as a thin one wrapping P1a code, grows block by block). Selection: `driver_settings` key `backend` = `dc` (default) or `native`, so both can be A/B'd on the box with one reboot.
3. The host (`src/kernel/`, native, never DC-owned) provides services to a backend through `dcn_host_ops`: register access, carve-out allocator, VBIOS, firmware state, logging, big-stack runner.
4. Hardware touched by a backend is not touched by the host after `create` (single writer rule), except the read-only diagnostics ioctls.

### 1.2 Interface (`include/dcn_backend.h`, MIT, about 150 lines)

```c
/* Backend-neutral types: Haiku ints only. */
typedef struct { uint32 clock_khz, hdisplay, hsync_start, hsync_end, htotal,
                 vdisplay, vsync_start, vsync_end, vtotal, flags; } dcn_mode;   /* flags: +hsync +vsync interlace */
typedef struct { uint64 carve_offset; uint32 pitch_bytes, width, height, format; } dcn_surface; /* VRAM offset, linear */
typedef struct { uint32 kind /*DP,eDP,HDMI,...*/, flags /*HAS_AUX,HAS_DDC*/; char name[16]; } dcn_connector_info;
typedef struct { uint32 connected, max_lanes, max_rate_khz; } dcn_connection;
typedef struct { uint8 type; uint32 crtc, conn; uint64 timestamp_ns; } dcn_event;  /* HPD, VBLANK, ERROR */

typedef struct dcn_host_ops {            /* host -> backend */
	uint32   (*rd32)(void* h, uint32 dword_off);               /* BAR5; offsets >= BAR5 size reported, not silently wrapped */
	void     (*wr32)(void* h, uint32 dword_off, uint32 v, const char* who); /* write gate + trace (8.4) */
	void*    (*carve_alloc)(void* h, size_t size, size_t align, uint64* mc_addr);
	void     (*carve_free)(void* h, void* p);
	const void* vbios;  size_t vbios_len;                      /* VFCT image (P1b) */
	const struct dcn_fw_state* fw;                             /* PSP-loaded DMUB: version, regions, fb_info */
	status_t (*run_big_stack)(void* h, void (*fn)(void*), void* arg);
	void     (*log)(const char* fmt, ...);   bigtime_t (*now_ns)(void);
	void     (*post_event)(void* h, const dcn_event* e);       /* P1e; polled before that */
	uint16 pci_device, pci_revision;  uint64 fb_mc_base, fb_phys_base;
} dcn_host_ops;

typedef struct dcn_backend_ops {         /* core -> backend */
	uint32 abi;  const char* name;
	status_t (*create)(const dcn_host_ops*, void* host, struct dcn_backend** out);
	void     (*destroy)(struct dcn_backend*);
	status_t (*adopt_boot)(struct dcn_backend*, dcn_mode* m, dcn_surface* s, uint32* conn); /* what firmware left lit; read-only */
	uint32   (*connector_count)(struct dcn_backend*);
	status_t (*connector_info)(struct dcn_backend*, uint32 conn, dcn_connector_info*);
	status_t (*detect)(struct dcn_backend*, uint32 conn, dcn_connection*);                 /* polled until P1e */
	status_t (*read_edid)(struct dcn_backend*, uint32 conn, uint8* buf, size_t* len);
	status_t (*validate_mode)(struct dcn_backend*, uint32 conn, const dcn_mode*, const dcn_surface*);
	status_t (*set_mode)(struct dcn_backend*, uint32 conn, const dcn_mode*, const dcn_surface*, uint32 flags);
	status_t (*set_surface)(struct dcn_backend*, uint32 crtc, const dcn_surface*, uint32 flags); /* flip: VSYNC|IMMEDIATE */
	status_t (*flip_status)(struct dcn_backend*, uint32 crtc, uint64* addr_in_use, bool* pending);
	status_t (*set_cursor)(struct dcn_backend*, uint32 crtc, const void* argb64x64, int32 x, int32 y, bool on);
	status_t (*set_dpms)(struct dcn_backend*, uint32 conn, uint32 mode);
	status_t (*set_backlight)(struct dcn_backend*, uint32 conn, uint32 level_q16);
	status_t (*get_vblank)(struct dcn_backend*, uint32 crtc, uint64* count, uint64* ts_ns);
	status_t (*poll_events)(struct dcn_backend*, dcn_event* out, uint32 max, uint32* n);
	status_t (*suspend)(struct dcn_backend*);  status_t (*resume)(struct dcn_backend*);
	status_t (*dump)(struct dcn_backend*, char* buf, size_t len);   /* state + write trace, for dcnctl */
} dcn_backend_ops;   /* 19 ops */
```

Mapping to the accelerant (P2): `GET_MODE_LIST`/`GET_EDID_INFO` = `read_edid`; `SET_DISPLAY_MODE` = `set_mode`; `SET_FRAME_BUFFER`/`MOVE_DISPLAY` = `set_surface`; `SET_CURSOR_*` = `set_cursor`; `DPMS_*` = `set_dpms`; `SET_BRIGHTNESS` = `set_backlight`; vsync wait = `get_vblank`. Surfaces are carve-out offsets, never `dc_plane_address` (I).

### 1.3 Native vs DC-owned in P1c-P1d

| Piece | Owner | Reason | How native code stays usable |
|---|---|---|---|
| PCI, BAR5 map, carve-out sub-allocator (`carve`, `carve_mc`, p1b:877-940), VFCT read (p1b:624), firmware file load and meta parse (p1b:485-580) | **native host** | Linux also keeps these outside DC (amdgpu core) | feed `dcn_host_ops`; unchanged |
| PSP ring, LOAD_TOC, SETUP_TMR, LOAD_IP_FW DMUB (p1b:1003-1175) | **native host** | Linux does this in `psp_hw_init`, not in DM (P1 plan 3) | stays a separate file `psp.c`; the "firmware loading phase" |
| `dmub_srv` (create, region calc, `hw_init`, inbox/outbox ring, cmd queue) | **DC side** (vendored `dmub/src`) | `dc_dmub_srv_create(dc, dmub_srv)` wraps a `struct dmub_srv*` that DM must supply (`dc/dc_dmub_srv.c:58`, called at `amdgpu_dm/amdgpu_dm_dmub.c:316`); DC dereferences it in `dcn31_init_hw` (`dcn31_hwseq.c:277`) | P1b's hand-written regions/hw_init/submit (p1b:700-760, 1237-1400) become `radeon_dcnctl dmub-null`, a no-DC smoke tool, and the parity reference (section 7) |
| HUBP surface flip | **DC** via `dc_update_planes_and_stream` (flip_addr update) | DC caches `pipe_ctx`/plane address; a native write behind its back is reverted by the next update (I) | P1a code kept as `backend/native` `set_surface` and as the `dcnctl flip` tool; P1d parity test: DC's flip writes equal P1a's (HIGH then LOW, `p1a` section 6.2) |
| SMU mailbox (`MP1_SMN_C2PMSG_67/83/91`) | **DC** (`dc/clk_mgr/dcn314/dcn314_smu.c:135-141`) | clk_mgr owns it | host write gate allowlists these 3 registers plus the 10 `dc_create` init writes (8.1) in P1c.1b |
| VBIOS image | native host reads, DC parses | `bp_init_data.bios` takes the pointer (`dc/core/dc.c:1112`) | none needed |

### 1.4 How a native backend replaces DC

- **Block by block.** DC is table driven (`struct hw_sequencer_funcs`, `struct resource_pool` of `hubp/dpp/mpc/opp/optc/dccg/link_enc`). A native block can replace one table entry inside backend #1 (e.g. native `optc` timing) while DC owns the rest. This is a development convenience, not the contract (I).
- **Wholesale.** `backend/native` implements the 19 ops directly with its own state; DC and its 187 files are not linked (build option `-Dbackend_dc=false`). The host, accelerant, tools and tests do not change.
- **Reused even by a native backend (I):** DML (`dc/dml/*`, pure math, MIT, only needs the FPU wrapper), `dmub_srv` (or native `dmub.c`), `atomfirmware` structs, the register headers, the DPCD/EDID constants, the write trace (1.5).

### 1.5 DC as oracle for the native path

The shim's `dm_write_reg_func` receives the calling function name (`amdgpu_dm/amdgpu_dm.c:6795` signature has `func_name`, V). Every P1c/P1d run records `(seq, func, dword offset, value)` to the write trace (8.4) and commits the traces of the "golden" runs to `docs/trace/`. A native backend is accepted by replaying the same operations and diffing its writes against the trace (order-insensitive per register, allowed differences listed). This is the main way P1c work pays for the native path (I).

## 2. Repo layout and vendoring (Q1)

```
upstream/                 # UNMODIFIED subset of the pinned Linux tag; never edited
  linux/drivers/gpu/drm/amd/{display,include,amdgpu(atom.h, atomfirmware.h only)}/...   526 files, 9.9 MB, 1.75 MB gz (V)
  linux/drivers/gpu/drm/display/drm_dsc_helper.c  linux/include/drm/display/{drm_dp,drm_dp_helper,drm_dsc,drm_dsc_helper}.h
  MANIFEST.txt            # path + sha256 per file, generated
  EXCLUDED.txt            # files deliberately not vendored (licence), with reason
overlay/                  # new files, zero rebase tax
  stubs/dead_on_dcn314.c        # 7 functions (below)
  stubs/dmub_abm_cacp_stub.c    # 8 dmub_cacp_* functions, returns false/0
  include/dc/dce/dmub_abm_cacp.h  # prototypes only (our own text; found via -I because upstream/ omits the original)
patches/                  # GENERATED diff of the single-ASIC transform, for review (CI checks it regenerates identically)
shim/include/{linux,asm,drm,trace}/*.h   # clean-room, header-only (4.1)
shim/hdcn_os.h + src/kernel/shim_impl.c  # the only place Haiku headers meet shim names
src/kernel/               # host: pci, mmio, carveout, psp, vbios, fw, fpu, worker, ioctl, trace
backend/dc/               # dm-lite: dm_services.c dm_helpers.c dc_glue.c dmub_host.c atom_lite.c fpu.c
backend/native/           # P1a flip wrapper at first
include/dcn_backend.h
tools/  sync-upstream.sh  closure.py  single_asic.py  license_gate.sh  license-allow.txt  check-build.sh  stackdepth.py
```

| Question | Answer |
|---|---|
| Unmodified upstream, pinned | `UPSTREAM.md` records the tag and commit; `upstream/MANIFEST.txt` has sha256. The measurement used 7.4-rc3; move the pin to a released tag before the first release (P1 plan 11.5) |
| Single-ASIC patch (8 sites, +17/-989, V) | **Scripted transform, not hunks.** `tools/single_asic.py` (from `scratchpad\dcmeasure\patchsingle.py`: brace-matched replacement of the named `switch` bodies) writes the patched copies into `build/src/` at configure time. It is a semantic edit, so it survives line drift on a new tag; `git apply --3way` of a stored patch does not. The resulting diff is committed under `patches/` as a generated artifact |
| 7 dead-path stubs (V, `ld3.sh`) | `overlay/stubs/dead_on_dcn314.c`: `spl_calculate_scaler_params`, `translate_SPL_in_params_from_pipe_ctx`, `translate_SPL_out_params_to_pipe_ctx`, `dml2_create`, `dml2_create_copy`, `dml2_destroy`, `bios_parser_create`. Each logs and bumps a counter "dead path executed" (I: dead means unreached; the counter proves it) |
| `dmub_abm_cacp.[ch]` (no grant, V) | listed in `EXCLUDED.txt`, not vendored; replaced by the 8-function stub + prototype header in `overlay/`. `dmub_abm.c` calls the 8 `dmub_cacp_*` functions (`dc/dce/dmub_abm.c:98-252`, V) |
| `dc_memory_pool.[ch]` | not in the closure (V); also in `EXCLUDED.txt` |
| Rebase script | `tools/sync-upstream.sh <tag>`: (1) `git clone --depth 1 --filter=blob:none --no-checkout --branch <tag>` of the kernel tree into a cache dir, (2) `tools/closure.py` regenerates the file list with `gcc -M -MG` over the 187 roots using `shim/include` (from `closure.py`, `deps.sh`), (3) sparse-checkout and copy to `upstream/`, rewrite `MANIFEST.txt`, print "new in closure" / "gone upstream" / "changed in DCN 3.1.4 paths" (`git diff --stat` limited to the manifest), (4) run `single_asic.py`, report any `assert` failure (a `switch` moved), (5) run the licence gate, (6) run `check-build.sh` including the undefined-symbol diff against `tools/expected-undefs.txt` (the 101 names, from `dcmeasure/undef3.txt`) |

### 2.1 Register headers (the 74.7 MB)

Measured (V, `gcc -M` over the 187 files): **37 headers, 704,514 lines, 74.68 MB raw; 5.03 MB gzip, 1.27 MB xz.** All 37 are needed to compile the unmodified file set, because dcn10/20/30/31 resource files include their own generation's tables:

| Group | Headers | Raw | Pulled in by |
|---|---|---:|---|
| DCN 3.1.4 (the target) | `dcn_3_1_4_{offset,sh_mask}.h`, `dpcs_3_1_4_*` | 16.1 MB | `dcn314_resource.c`, `dmub_dcn314.c`, `irq_service_dcn314.c` |
| DCN 3.1.2 | `dcn_3_1_2_*`, `dpcs_4_2_0_*` (11.5 MB alone), `nbio_7_2_0`, `mmhub_2_3_0` | 24.7 MB | `dcn31_resource.c`, `dmub_dcn31.c` (3.1.4 resource reuses 3.1 code) |
| DCN 3.0 / 2.0 / 1.0 | `dcn_3_0_0_*`, `dcn_2_0_0_*`, `dcn_1_0_*`, dpcs/mmhub/nbio/vega10/navi10/sienna ip offsets, `dce_11_0_*`, `clk_11_0_0`, `irqsrcs_dcn_1_0` | 33.9 MB | `dcn30/20/10_resource.c`, `hw_factory_dcn30.c`, `dce_audio.c`, `dce_aux.c` |
| `mp_13_0_5_offset.h` | PMFW mailbox regs for `dcn314_smu.c` | 47 KB | `dcn314_smu.c` |

Needed *content* is far smaller (V, `gcc -E -dU`, macros actually expanded or tested in the 187 files): **6.5 MB, 58,904 lines, 0.38 MB gzip** (8.8% of the bytes). Only 2 of the 37 are fully consumed (`dcn_3_1_4_*`); the dcn10/20/30 headers are used for register tables of constructors the 3.1.4 binary never calls, but the unmodified files still need them to compile.

| Option | Cost | Verdict |
|---|---|---|
| **Fetch at configure time (recommended)** | `tools/sync-upstream.sh --regs` does a sparse partial clone of the 37 paths at the pinned tag into a cache (about 5 MB over the wire), verifies against `MANIFEST.regs.sha256` (committed), and symlinks/copies to `build/upstream-regs/`. Repo stays small; reproducible by hash; needs network once | **take this** |
| Commit all 37 unchanged | 74.7 MB working tree on the PC, but about 5 MB in `.git` (V gzip figure; git zlib behaves similarly). The box never needs them (cross-build) | acceptable fallback if offline builds matter |
| Commit a trimmed set (`tools/trim_regs.py`, only used `#define`s) | 6.5 MB tree, 0.4 MB packed | **not** unmodified upstream; harder to review and to rebase; use only if the user wants a self-contained repo |

Hash-pinning gives the same "unmodified" guarantee for the fetched set as for `upstream/`.

### 2.2 Licence gate coverage

- Today's gate (`tools/license_gate.sh`) accepts MIT text, or SPDX MIT / `GPL-2.0 OR MIT`, and fails everything else (V, read). It would fail the vendored Keith Packard files: `drm_dp.h` (1,903 lines) and `drm_dp_helper.h` (1,041) carry "Copyright (C) 2008 Keith Packard ... Permission to use, copy, modify, distribute, and sell ... without fee ... name of the copyright holders not be used in advertising" (V, `include/drm/display/drm_dp.h:1-21`; `drm_dp_helper.h` carries the same text, V). That is the HPND-sell-variant family (I; SPDX id to be confirmed by the user, a lawyer is not needed for a permissive notice but the notice must travel).
- **Change:** `license_gate.sh --allow tools/license-allow.txt`. Each entry = `path  sha256-of-the-notice-comment  id  reason`. A file passes only if it is listed **and** its first comment block hashes to the recorded value, so a rebase that changes the notice fails loudly. Initial entries: `drm_dp.h`, `drm_dp_helper.h` (HPND-sell-variant). No wildcard entries; GPL-only SPDX, "Software License Agreement" and missing grants stay hard failures.
- Run in CI over `upstream/`, `build/upstream-regs/`, `overlay/`, `shim/`, `src/`, `backend/`, `include/`. Measurement result for the 187 `.c`: 186 MIT, 1 without grant (`dmub_abm_cacp.c`, now excluded); headers 375/376 MIT (V).
- **Binary distribution:** the `.hpkg` ships `data/licenses/radeon_dcn/THIRD-PARTY-NOTICES` containing the AMD MIT notice, the Keith Packard notice, and the Linux DSC helper MIT notice (MIT and HPND require the notice with copies; I). Firmware stays in `radeon_dcn_firmware` (`LICENSE.amdgpu`, not MIT).

## 3. Build (Q2)

### 3.1 Facts (V unless marked)

- Dev PC is **Windows on ARM**: WSL Ubuntu 24.04 is `aarch64`, gcc 13.3.0, ninja present, no clang/meson (V, WSL). `which gcc` is absent in the Windows shell.
- The box compiler is `x86_64-unknown-haiku` gcc 13.3.0 (2023_08_10), hrev60107 (V, `ssh`). Kernel add-ons are built by makefile-engine as: `-D_KERNEL_MODE=1`, link `-nostdlib /boot/system/develop/lib/_KERNEL_ /boot/system/develop/lib/haiku_version_glue.o -z max-page-size=0x1000`; the P1b result is `ET_DYN`, `NEEDED /boot/system/develop/lib/_KERNEL_`, 26 `R_X86_64_JUMP_SLOT` + 19 `RELATIVE` relocs (V, `readelf` on `objects.x86_64-cc13-release/radeon_dcn_p1b`).
- `_KERNEL_` is a 2.3 MB stub ELF exporting 4,092 `T` symbols (V, `nm -D`), including `memcpy`, `vsnprintf`, `spawn_kernel_thread[_etc]`, `map_physical_memory`, `vm_set_area_memory_type`, `call_all_cpus`, `__stack_chk_fail`, `__stack_chk_guard`. `thread_get_current_thread` is **not** exported (inline from `%gs`).
- Haiku installed headers on the box: 14 MB total (`os` 1.8 MB, `posix` 431 KB, `private/kernel` 1.6 MB) (V, `du`).

### 3.2 Routes

| Route | Pros | Cons | Verdict |
|---|---|---|---|
| **R1. Ubuntu cross gcc in WSL:** `gcc-13-x86-64-linux-gnu` 13.3.0-6ubuntu2~24.04.1cross1 + `binutils-x86-64-linux-gnu` 2.42 (V, `apt-cache policy`, arm64 host) | same gcc 13.3 as the box, so the measured frame sizes (V, box 12 files) stay comparable; one `apt install`; freestanding, so no Haiku libc/sysroot libs needed, only headers and `_KERNEL_` | Linux-ELF target triple: must override defaults (`-D__HAIKU__ -U__linux__`, `-fno-pie -fPIC`, `-fno-stack-protector -fcf-protection=none`); ABI parity proven by a check (3.3 step 6), not assumed | **recommended** |
| R2. clang 18 + lld 18, `--target=x86_64-unknown-haiku` (V: apt candidate) | no triple hacks, one toolchain | different codegen and frame sizes from the measured gcc; Linux DC is clang-clean, but stack numbers must be re-measured | second compiler in CI for warnings only |
| R3. `haiku/cross-compiler` Docker image | official | Docker Hub tags are amd64-only (`x86_64-r1beta4`, older gcc), so emulation on this ARM host; a full Haiku sysroot we do not need | no |
| R4. Build Haiku `buildtools` (`configure --build-cross-tools x86_64`, `haiku.git build/scripts/build_cross_tools_gcc4`) natively on WSL | exact Haiku compiler | about an hour of build, needs the Haiku source tree | fallback if the R1 parity check fails |
| R5. Build on the box | none | 1 GiB boot volume; a previous agent filled it and hung the box (V) | **forbidden** |
| R6. Haiku VM | | x86_64 emulated on this PC, slow | no |

### 3.3 Exact steps (R1). User runs the installs; agents do the rest.

```
# 0. one time, WSL Ubuntu-24.04 (needs sudo, about 100 MB):
sudo apt install gcc-13-x86-64-linux-gnu binutils-x86-64-linux-gnu meson ninja-build
# 1. sysroot from the box, read-only (14 MB headers + 2.3 MB _KERNEL_ + 832 B glue):
tools/sync-haiku-sysroot.sh haiku780 build/sysroot        # scp; records `uname -v` (hrev60107)
# 2. upstream + regs (hash-verified), then configure/build:
tools/sync-upstream.sh --regs                             # no-op if MANIFEST hashes match
meson setup build --cross-file tools/haiku-x86_64.ini && ninja -C build radeon_dcn
# 3. static gates (offline): ELF type/NEEDED, undefined set, stack, licence
tools/check-build.sh build/radeon_dcn
# 4. parity (once, before trusting R1): build driver/p1b with the same flags
#    expect: DYN, NEEDED /boot/system/develop/lib/_KERNEL_, same undefined symbols as the box build,
#    and the loose-installed add-on reproduces the P1b report on hardware (user runs, read-only load only)
# 5. install loose and reboot: same RUN.txt layout as P1b
```

`tools/haiku-x86_64.ini` (I): `c = 'x86_64-linux-gnu-gcc-13'`, `ar`, `strip`, host_machine `x86_64`/`cpu_family x86_64`. Common flags:

| Group | Flags |
|---|---|
| all | `-std=gnu11 -O2 -ffreestanding -nostdinc -isystem $(gcc -print-file-name=include) -fno-pie -fPIC -fvisibility=hidden -fno-stack-protector -fcf-protection=none -mno-red-zone -fno-omit-frame-pointer -fno-strict-aliasing -fno-delete-null-pointer-checks -fwrapv -fno-common -ffunction-sections -fdata-sections -fcallgraph-info=su -fstack-usage -D__HAIKU__ -U__linux__ -D_KERNEL_MODE=1 -D__KERNEL__ -DCONFIG_DRM_AMD_DC_FP=1 -DCONFIG_DRM_AMD_DC_DCE=1 -DCONFIG_X86=1 -DCONFIG_X86_64=1 -DCONFIG_64BIT=1 -DBUILD_FEATURE_TIMING_SYNC=0 -D__LITTLE_ENDIAN=1234` (the CONFIG/defines are the measurement's `env.sh` DEFS, V) |
| 174 non-SSE DC files | `-mgeneral-regs-only`: any float/double use is a compile error, the CI proof that FPU code stays inside `DC_FP_START` sections (I) |
| 13 SSE files (list in measurement 5: `display_mode_lib.c`, `display_mode_vba.c`, `dml1_frl_cap_chk.c`, `dcn_calcs.c`, `dcn_calc_math.c`, `dcn20_fpu.c`, `dcn30_fpu.c`, `display_mode_vba_30.c`, `dcn31_fpu.c`, `dcn314_fpu.c`, `display_mode_vba_314.c`, `display_rq_dlg_calc_314.c`, `rc_calc_fpu.c`) | `-msse2 -mhard-float -mstackrealign -mno-avx -mno-avx512f` (Linux builds them with `-msse -msse2`, V from `dml/Makefile` per P1 plan 7.2; Haiku itself uses `xsave` with an AVX-512 mask 0xe7, V syslog, so we stay on xmm only) |
| `src/kernel`, `backend/` | `-mgeneral-regs-only`; the FPU entry points are in the SSE group's wrapper only |

Link: `-shared -nostdlib -Xlinker -soname=radeon_dcn -z max-page-size=0x1000 -Wl,--gc-sections -Wl,--no-undefined-version build/sysroot/lib/_KERNEL_ build/sysroot/lib/haiku_version_glue.o`. `check-build.sh` requires every undefined symbol of the result to appear in `nm -D _KERNEL_` (V approach; 4,092 exports).

**Size (I):** the aarch64 `-O1` gc-sections link of the 187 files plus 7 stubs was `text 992,799 / data 22,000 / bss 480` bytes (V, `size dcl3.out`). x86_64 `-O2` is expected at 0.9-1.2 MB text; with shim, dm-lite, atom-lite, host: **1.0-1.4 MB add-on** (P1b is 40 KB, V). Runtime heap: `sizeof(struct dc)` is 3.06 MB, `struct dc_state` 405 KB, `struct display_mode_lib` 217 KB, `struct pipe_ctx` 4.3 KB (V, aarch64 layout via the measurement tree), so `kzalloc`/`kvzalloc` must back allocations above 64 KiB with `create_area` (4.2).

## 4. Shim and dm-lite (Q3)

### 4.1 Header shim: the 118 names (V from measurement section 2)

**Two-world rule:** DC objects compile against `shim/include` only (never Haiku headers, which define `bool`, `min`, `B_*`, `uint32` differently). Everything that needs Haiku goes through plain-C `hdcn_*` functions declared in `shim/hdcn_os.h` and implemented once in `src/kernel/shim_impl.c` (I).

| Class | n | Provided as |
|---|---:|---|
| scalar typedefs (u8..u64, intN_t, uintptr_t, size_t, ssize_t, bool, va_list, `__be16`) | 18 | `shim/include/linux/types.h` |
| structs (`kref` real; `mutex i2c_adapter work_struct delayed_work` empty; fwd decls) | 8 | `linux/kref.h`, `linux/mutex.h`, ... |
| constants (`GFP_KERNEL UINT_MAX LONG_MAX EPROTO ...`) | 10 | headers |
| trivial or no-op (`DRM_ERROR drm_dbg* WARN_ON* pr_debug`, 4 `trace_*`, `TRACE_EVENT`, attributes, `adev_to_drm`) | 26 | macros to `hdcn_log`; **`WARN_ON`/`ASSERT` log and count, never silently vanish** |
| simple wrappers (k*alloc, str/mem, udelay/msleep/fsleep/usleep_range, ktime, le/cpu, div64, min/max/swap/ilog2, kref_*) | 52 | `static inline` over `hdcn_alloc/free`, `snooze`, `system_time`, `atomic_add` |
| kconfig (`IS_ENABLED` ...) | 3 | `0` |
| outside the 187 files, at link | 8 | 4 FPU (5), 2 `drm_dsc_*` (vendored `drm_dsc_helper.c`, MIT), 2 `amdgpu_atom_*` (6) |

`struct amdgpu_device` is a 3-line stub with `mode_info.atom_context` (the only field DC reads, V `dc/bios/command_table2.c:50-70`). `cgs_read_register/write_register` (`amdgpu/amdgpu_cgs.c:44-55`, V) are 2 one-liners in dm-lite. Hand-written estimate: shim 0.4-0.8k lines.

### 4.2 The 44 DM callbacks (V list, `undef3.txt`) and what each does on Haiku

"P1c" = required for P1c.1-P1c.3 exit. "stub" = returns the documented failure value and logs once. Every stub logs its first call so an unexpected hit is visible.

| Group (n) | Symbols | Haiku implementation | Stage |
|---|---|---|---|
| Reg access (2) | `dm_read_reg_func`, `dm_write_reg_func(ctx, dword_addr, val, func_name)` | `rd32/wr32` on BAR5; byte offset = `dword*4`. A read/write at or above BAR5 size (0x80000) is an error + counter, not a wrap (I: DCN idx0-3 bases and the CLK regs in `dcn314_clk_mgr.c:80-99` stay under it; **P1c.0 audit**: max dword per BASE_IDX x4 < 0x80000, else add the NBIO RSMU index/data path, `regBIF_BX_PF0_RSMU_INDEX/DATA` at NBIO seg1 +0/+1, V `nbio_7_7_0_offset.h:3358-3361`). Writes go through the gate and the trace (8.4). No `amdgpu_dm_exit_ips_for_hw_access` (IPS is DCN 3.5+, I) | **P1c** |
| FPU (4) | `dc_fpu_begin/end`, `dc_is_fp_enabled`, `dc_assert_fp_enabled` | section 5 | **P1c** |
| DMUB (4) | `dm_execute_dmub_cmd`, `dm_execute_dmub_cmd_list` | `dmub_srv_cmd_queue` + `cmd_execute` + `wait_for_idle` on the vendored `dmub_srv` (as `dc_dmub_srv_cmd_*`) | **P1c** |
| | `dm_helper_dmub_aux_transfer_sync`, `dm_helpers_dmub_set_config_sync` | DPIA (USB4) AUX / set_config over DMUB | stub until USB-C displays (P2) |
| GPU memory (2) | `dm_helpers_allocate_gpu_mem`, `dm_helpers_free_gpu_mem` | carve-out allocator; return `fb_mc_base + off` as the address (PMFW watermark and DPM tables, `dcn314_clk_mgr.c:819,831`) | **P1c** |
| DPCD (2) | `dm_helpers_dp_read_dpcd`, `dm_helpers_dp_write_dpcd` | **every DPCD access in DC goes through these** (`dc/link/protocols/link_dpcd.c:51,66`, V). Implement as 16-byte chunks over `dc_link_aux_transfer_raw(link->ddc, &payload, &res)` (`dc/core/dc_link_exports.c:319` -> `dce_aux_transfer_raw`, DC's own AUX engine). Linux routes the same calls through `drm_dp_aux` (`amdgpu_dm_helpers.c:686-719`); we drop `drm_dp_aux` and the `link->priv` check | **P1c** |
| I2C/EDID (7) | `dm_helpers_read_local_edid` | DC's `link_query_ddc_data` over `dce_i2c_hw` (DDC) or AUX-I2C; return the block to the core (Linux reads through `i2c_adapter`, `amdgpu_dm_helpers.c:1273+`) | **P1c.3** |
| | `dm_helpers_submit_i2c`, `dm_helpers_submit_i2c_over_aux` | `dce_i2c` / AUX-I2C command | **P1c.3** |
| | `dm_helpers_parse_edid_caps` | minimal: monitor name, max pixel clock, basic audio flag; full SAD parsing later (the accelerant parses EDID itself) | **P1c.3** |
| | `dm_helpers_is_dp_sink_present`, `dm_helpers_dp_update_branch_info`, `dm_helpers_read_mccs_caps` | sink present = DPCD read of `DP_DPCD_REV`; others return false/0 | **P1c.3** / stub |
| Panel/DSC/test (5) | `dm_helpers_init_panel_settings`, `dm_helpers_override_panel_settings`, `dm_helpers_dp_write_dsc_enable`, `dm_helpers_dp_write_hblank_reduction`, `dm_helpers_dp_handle_test_pattern_request` | no-op / return false (the external monitor needs none; eDP panel quirks and DP CTS are out of scope) | stub |
| MST (10) | `dm_helpers_dp_mst_{start,stop}_top_mgr`, `_write_payload_allocation_table`, `_send_payload_allocation`, `_clear_payload_allocation_table`, `_poll_for_allocation_change_trigger`, `_poll_pending_down_reply`, `_update_branch_bandwidth`, `_update_mst_mgr_for_deallocation`, `dm_helpers_mst_enable_stream_features` | return false. `dm_helpers_dp_mst_start_top_mgr` returning true would make detection treat the branch as MST (`dc/link/link_detection.c:790-796`); false makes it fall back to SST | stub (P2+) |
| Timing/log (8) | `dm_get_elapse_time_in_ns`, `dm_perf_trace_timestamp`, `dm_helpers_dmu_timeout`, `dm_helpers_smu_timeout`, `dm_dtn_log_begin/append_v/end`, `dm_acpi_process_phy_transition_interlock` | `system_time()`, trace; timeouts log; dtn to `dump`; ACPI interlock no-op | trivial |

Clocks: **no `dm_pp_*` callbacks are linked** (the symbol list has none, V). DCN 3.1.4 reaches PMFW directly: `dcn314_smu_send_msg_with_param` writes `MP1_SMN_C2PMSG_91` (clear), `_83` (param), `_67` (message id), then polls `_91`, reads `_83` (`dc/clk_mgr/dcn314/dcn314_smu.c:119-164`, V). Byte offsets (MP1 seg0 0x16000, `mp_13_0_5_offset.h`:255,287 and `dcn314_smu.c:38`): `_67` 0x58a0c, `_83` 0x58a4c, `_91` 0x58a6c (I, computed). This is a **different mailbox** from the swsmu one the P1 plan assumed (`C2PMSG_66/82/90`, I). The wait is 10 us x 200,000 = up to 2 s per message (`dcn314_smu.c:125,143`), so SMU calls run on the worker thread, never in an ioctl context holding a lock.

Totals: 16 real in P1c (2 reg, 4 FPU, 2 exec, 2 mem, 2 DPCD, 4 EDID path), 28 stubbed or trivial. Estimates: dm-lite callbacks 1.0-1.8k lines, glue (`dc_create` input, init data, hw init, stream/plane/state build) 1.0-1.5k, IRQ later (P1e) 0.6-1.0k, FPU+stack 0.15-0.25k, atom-lite 0.1k, backend adapter 0.3k: **P1c hand-written about 3-4.5k lines** (below the measurement's 3.5-6k because IRQ is P1e).

### 4.3 `dc_create` input (`dm-lite`, mirrors `amdgpu_dm_init`)

`struct dc_init_data` (`dc/dc.h:1365-1398`, V): `asic_id.chip_family = AMDGPU_FAMILY_GC_11_0_1` (148, `dal_asic_id.h:253`; selects `DCN_VERSION_3_14`, `dc/core/dc_resource.c:247`), `chip_id = 0x1900`, `pci_revision_id`, `hw_internal_rev = rev_id + 0x1` (GC 11.0.1 in `amdgpu/soc21.c:596`, I: confirm the case on the discovery table), `atombios_base_address` = VBIOS pointer, `driver` = our ctx, `cgs_device`, `flags.gpu_vm_support = false`, `dce_environment = DCE_ENV_PRODUCTION_DRV`, `num_virtual_links = 1` (DCN >= 3.0, `amdgpu_dm.c`), `dcn_reg_offsets/nbio/clk` NULL (only DCN 3.5+ require them, `dc.h:1389-1393`). Linux order (V, `amdgpu_dm.c`): `dc_create` :649, `dm_dmub_hw_init` :711, `dc_hardware_init` :717, `dc_setup_system_context` :742, link detect at boot :2599.

## 5. FPU wrapper and stack (Q4)

### 5.1 What Haiku does (V unless marked; `src/system/kernel/arch/x86/64/interrupts.S` master, fetched)

| Path | Behaviour |
|---|---|
| Interrupt from **kernel mode** (`intr_bottom`, ~:222-246) | aligns the stack to 64, zeroes then `fxsave`/`xsave` (patched by `ALTCODEPATCH_TAG_XSAVE`, mask `gXsaveMask`) the whole FPU state **on the current kernel stack**, calls the handler, restores. 2,432 B + iframe on this box (V, syslog `enable XSAVEC 0xe7 2432`, P1 plan 7.1) |
| Entry from user mode (`intr_bottom_user`, ~:273-279, return ~:305-311) | saves to `thread->user_fpu_state`, restores on exit |
| MXCSR / x87 | **never reset on entry** (no `ldmxcsr`/`fninit` in the file). A kernel thread sees whatever the last user context left. `CLEAR_FPU_STATE` zeroes xmm0-15 on exit only |
| Voluntary context switch | saves GPRs only (P1 plan 7.2). xmm are caller-saved in the SysV ABI, so a blocking call inside a section does not corrupt compiled code; only MXCSR is lost (I) |
| Preemption | timer interrupt in kernel mode: the xmm state sits in the interrupted thread's stack frame, so preemption of a thread using SSE is safe (I from the above) |

### 5.2 The wrapper (`backend/dc/fpu.c`, about 60 lines)

| Item | Design |
|---|---|
| `dc_fpu_begin(fn, line)` | depth counter (a plain global: **only the DC worker thread may call DC**, 5.3); at depth 0->1: `stmxcsr` save, `ldmxcsr 0x1f80`, `fnstcw`/`fldcw 0x37f`; optional `fninit`. No `preempt_disable` analogue (not needed, see table) |
| `dc_fpu_end` | at depth 1->0 restore MXCSR/x87 CW; underflow = log + counter |
| `dc_is_fp_enabled`, `dc_assert_fp_enabled` | depth >= 1; assert also checks `find_thread(NULL) == worker` |
| Policy | no blocking inside a section (matches Linux, `amdgpu_dm/dc_fpu.c:90-107`): `msleep/snooze` while depth > 0 logs a violation. DC already complies (I). Not callable from an ISR (P1e bottom halves run on the worker) |
| Proof of coverage | 174 files built `-mgeneral-regs-only` (3.3); 19 `dc_fpu_begin` sites in 16 functions (V, measurement 5), runtime counter per site (P1 plan 12 item "which sites are reached") |

### 5.3 Stack plan

- **Fixed:** `spawn_kernel_thread` has no stack-size parameter, and `attributes.stack_size` applies only to user threads; a kernel thread's stack comes from an object cache whose constructor makes it `KERNEL_STACK_SIZE` (V, `thread.cpp`: `create_kernel_stack`, `thread_create_thread` userland-only `create_thread_user_stack`). `KERNEL_STACK_SIZE` = 4 pages = **16 KiB** on 64-bit, 1 guard page (V, `headers/private/kernel/kernel.h`); overflow shows as a double fault (V, same header).
- **Design:** one worker thread owns DC. `run_big_stack(fn, arg)` posts a request and waits on a semaphore; the worker switches `rsp` to the top of a **128 KiB** `create_area(B_FULL_LOCK, kernel rw)` region in a 20-line asm trampoline, calls `fn`, switches back. Safe because Haiku finds the current thread via `%gs:0`, and kernel-mode interrupts just keep using `rsp` (V from `interrupts.S`); stack bounds are only consulted by debug code (I; `Thread::kernel_stack_base/top` are `immutable after thread creation`, V `thread_types.h:309-310`). Canary words at the bottom plus the painting below replace a guard page.
- **Measure before sizing (P1c.1c):**
  1. *Static:* `-fcallgraph-info=su -fstack-usage` (gcc 13) gives per-function frame and call edges. `tools/stackdepth.py` computes the worst path from the roots `dc_create`, `dc_hardware_init`, `dc_commit_streams`, `dc_link_detect`, `dcn314_validate_bandwidth`. DC calls through function-pointer tables, so this is a **lower bound**; the script also adds the largest frame of each table's targets (resolved from initialisers) as an upper estimate (I). Known: max frame 1,376 B (`UseMinimumDCFCLK`), 2 frames > 1 KiB, none > 2 KiB (V, box x86_64 12 DML files; aarch64 all files 1,472 B). CI gate: fail if any DML frame > 2.5 KiB.
  2. *Runtime, native stack first:* run `dcn314_validate_bandwidth` on a synthetic `dc_state` for 1080p60 on a plain 16 KiB kernel thread with the stack painted (`kernel_stack_base` from the inline `thread_get_current_thread()`; paint from base to `rsp - 512`, scan after). Report high-water mark.
  3. *Runtime, storm:* same call while a 1 kHz `add_timer` handler clobbers xmm0-15 with a pattern and checks nothing else changed; DML output hash must equal the quiet run (proves the interrupt-saves-FPU claim on this CPU, I -> V). Run with the 128 KiB stack and record the high-water mark under interrupts.
  4. Decide the final stack size from the measured maximum x 2. If the measured depth plus 2.4 KiB iframe fits 16 KiB with margin, the trampoline is dropped (it is cheap insurance, not a goal).
- Fallback if the storm test fails: DML in a separate userland worker (P1 plan 7.5(b)) or Option B restricted to the hot path (measurement 6).

## 6. VBIOS and atom (Q5)

- **Image (V):** VFCT at phys 0x95be9000, VBIOS 0x4200 bytes, `55 AA` + ATOM header verified in P1b (p1b:624). `bp_init_data.bios` = pointer to that copy (`dc/core/dc.c:1112`). `dal_bios_parser_create` -> `bios_parser2` (atomfirmware; `bios_parser_create`, the v1 parser, is stubbed as dead, V).
- **The 2 undefined symbols (V):** `amdgpu_atom_execute_table(ctx, index, params, size)` and `amdgpu_atom_parse_cmd_header(ctx, index, &frev, &crev)`, both used through macros in `dc/bios/command_table2.c:49-56`, with `ctx = ((struct amdgpu_device*)ctx->driver_context)->mode_info.atom_context`. They interpret/describe *command tables* of the VBIOS.
- **Which tables run on DCN 3.1.4 (V):** `dc/resource/dcn314/dcn314_resource.c:954` and `dc/resource/dcn31/dcn31_resource.c:934` set `.dmub_command_table = true`. With it, `digxencodercontrol`, both `dig1transmittercontrol` versions, `setpixelclock`, `enabledisppowergating`, `lvtma_control` are executed by **DMUB** (`DMUB_CMD__VBIOS_*`, `command_table2.c:117-119, 254-256, 316-318, 475-476, 840-842, 1047-1049`) and never reach atom. The tables that always go through the atom interpreter (`setcrtc_usingdtdtiming`, `enablecrtc`, `setdceclock`, `getsmuclockinfo`, `command_table2.c:696,746,969,1006`) are DCE legacy; `init_enable_crtc` leaves a NULL function for other revisions (I). The only remaining atom use on this path is `BIOS_CMD_TABLE_REVISION(...)` (header parse for `crev`) at table-init (`command_table2.c:230,457,598,717,777,819,910`).
- **Satisfy them with `backend/dc/atom_lite.c` (about 100 lines):**
  - `struct atom_context` gets `bios`, `bios_size`, `cmd_table`, `data_table` (master table offsets read from the ATOM ROM header, as `amdgpu_atom_parse` does, `amdgpu/atom.c:1608+`).
  - `amdgpu_atom_parse_cmd_header`: real (reads frev/crev from the table header at `cmd_table + 4 + 2*index`, MIT logic copied from `atom.c`).
  - `amdgpu_atom_execute_table`: returns `-EINVAL`, logs, increments `atom_exec_count`. **Gate:** `atom_exec_count == 0` after P1c.3, else vendor the real `amdgpu/atom.c` (1,739 lines, MIT; needs `mutex`, `drm_info`, `drm_can_sleep`, `get_unaligned_*`, and a `card_info` with `reg_read/reg_write/mc_read/pll_*`, `atom.h:119-130`).
- Not needed: `amdgpu_atom_asic_init` (we do not POST; the GOP already did, P1 plan 1.1), `amdgpu_atombios.c`.
- **Open item:** DMUB must also receive the VBIOS (window CW3, `amdgpu_dm_dmub.c:238-243`); P1b already copies it (V).

## 7. Integration with P1b: DC owns `dmub_srv` (Q7)

DC cannot be given a hand-written DMUB: `dc_dmub_srv_create(dc, dmub)` stores the `struct dmub_srv*` and DC calls `dmub_srv_*` directly (`dc/dc_dmub_srv.c:58+`, `dcn31_hwseq.c:277`). Reconcile as Linux splits it: **native = firmware loading phase, vendored `dmub_srv` = everything after.**

| Step | P1b today (hand) | P1c (Linux-shaped) |
|---|---|---|
| PSP ring, TOC, TMR, `LOAD_IP_FW` DMUB | native (p1b:1003-1175) | **unchanged**, becomes `src/kernel/psp.c`; called once by the host, `dcn_fw_state` records fw version, TMR, regions |
| Region/mem layout | hand `calc_regions` (p1b:703-735 = `dmub_srv_calc_region_info`+`calc_mem_info`) | vendored `dmub_srv_calc_region_info`/`calc_mem_info`; our carve-out allocator provides the buffer, `fb_info` filled from it |
| `dm_dmub_hw_init` minus backdoor (p1b:1277-1350) | hand: stop, copy VBIOS, windows, mailbox, `SCRATCH14`, release | `dmub_srv_create` (base funcs = `rd32/wr32`) + `dmub_srv_hw_init` with `load_inst_const = false` (as Linux with PSP, `amdgpu_dm_dmub.c:265-298`; `hw_params`: `fb_base`, `fb_offset`, `psp_version`, `dpia_supported`), then `dc_dmub_srv_create` |
| Commands | hand `dmub_submit` (p1b:1181) | `dmub_srv_cmd_queue/execute/wait_for_idle` via DC; hand version retired at runtime (single writer) and kept in `dcnctl dmub-null` |

**Parity gate P1c.1a (user-run, no DC yet):** run the vendored `dmub_srv` path against the same hardware and compare its register write set with the P1b log (56 writes, V P1b DONE). They must match register-for-register and value-for-value except buffer addresses. Because `dmub_srv_hw_init` resets and re-releases the DMCUB, which then re-runs the PSP-loaded image (V from P1b.1: the core re-ran the PSP image after reset), the DMCUB state is re-created cleanly (I). Exit: `dal_fw` + `mailbox_rdy`, NULL and QUERY_FEATURE_CAPS through `dmub_srv` return the P1b values (psr 2, replay 1).
`dmub_srv_hw_setup` is patched to the DCN31 case only (patch site 6 of 8, V).

## 8. Sub-steps (Q6)

Convention: **A** = agent may run (build, offline checks, read-only load); **U** = user runs on hardware (writes). Every U step has `tail -f /var/log/syslog` open on the PC and a console on the box (P1 plan 9, 10.2). Gate on every step: HUBP0 address, `OTG0_OTG_CONTROL` enable, OTG0 timing, `OTG_STATUS_FRAME_COUNT` advancing, and the user sees the picture.

| Step | What | Exit criterion | Who | Risk |
|---|---|---|---|---|
| **P1c.0** offline | vendor `upstream/` + regs, overlay, single-ASIC transform, shim, dm-lite stubs, host refactor of P1b; cross-build `radeon_dcn`; parity-build P1b with R1 | (a) builds with `-Werror` for our code; (b) undefined symbols of `libdc.a` == `tools/expected-undefs.txt` (101) before dm-lite and **0** after, all remaining undefined are `_KERNEL_` exports; (c) `-mgeneral-regs-only` build of the 174 files succeeds; (d) licence gate 0 offenders (allowlist: 2 Keith Packard files); (e) stack gate (frames, static depth); (f) register-offset audit (4.2); (g) P1b cross-build reproduces the box build's ELF shape | A | L |
| **P1c.1a** DMUB takeover | load add-on with host + vendored `dmub_srv` only (no DC) | parity gate (7); scanout unchanged | U | M (DMCUB reset, as P1b). **DONE 2026-11-20 (V, haiku780):** 56 writes identical to P1b register-for-register and value-for-value, `dal_fw` 1, `mailbox_rdy` 1, NULL ok, QUERY_FEATURE_CAPS psr 2 replay 1, scanout gate PASS |
| **P1c.1b** `dc_create` | on the worker, write gate allowing only `MP1_SMN_C2PMSG_67/83/91`, the 10 audio/HPD init registers of 8.1, and carve-out memory; `dc_create(&init)`; no `dc_hardware_init` | `dc != NULL`, `dce_version == DCN_VERSION_3_14`, `res_pool->pipe_count`, `stream_enc_count`, `link_count` printed; `dm_write_reg_func` blocked count == 0 except the 3 MP1 regs and the 10 of 8.1; SMU version read; link table printed (connector signal, DDC id, HPD id); scanout gate PASS; stack high-water mark reported | U (A can run it with the gate closed and see failures) | M. **First run 2026-11-20 (V, haiku780):** `dc_create` returned a `dc` in 24 ms, `dce_version` 23 (`DCN_VERSION_3_14`), `hw_internal_rev` 0xd, `res_pool` pipes 4, stream_enc 6, audio 5, clk_src 5, dpia 4; `smu_ver` 0x4c5400, dprefclk 600000 kHz, dentist_vco 2400000 kHz; stack high water 4504/131072 B; scanout gate PASS. The gate (3 regs only) refused 13 writes, all of 8.1, hence the 3+10 allowlist |
| **P1c.1c** FPU/stack self-test | 5.3 items 2-3, no GPU writes | DML hash equal under storm; high-water mark recorded; no `atom_exec_count`; FPU site counter list | A (read-only load) | L |
| **P1c.2a** `dc_hardware_init` dry run | `seamless_boot_edp_requested = true` (keeps the GOP pipe), `allow_seamless_boot_optimization = true`; **all writes dropped and logged** (`func`, address, value); reads real | trace saved to `docs/trace/p1c2a.txt`; user and agent review the list: nothing touching HUBP0/OTG0/DIG-BE of the lit path other than what 8.2 expects; REG_WAIT timeouts expected and counted | U | L (no writes). **DONE 2026-11-20 (V, haiku780, 70c2346, `hwinit-dry`):** 130 writes, 127 refused (GATE_DRY passes only create's 10 audio/HPD regs; DMCUB and SMU mailbox closed), 0 REG_WAIT timeouts; no writes to HUBP0, OTG0 timing, DIG1 enable, HPD1, DCCG pixel clock; 11 DMUB commands blocked; per-block table in 8.2a |
| **P1c.2b** `dc_hardware_init` real | same flags, write gate open with a **deny list** built from 2a (HUBP0 surface address/flip, OTG0 control/timing) as an assertion; WAL of (offset, old, new) for every write | scanout gate PASS before/after (the P1a gate), picture unchanged for 60 s; `dc_dmub_srv_query_caps_cmd` result logged (`dcn31_hwseq.c:277`); trace saved | U | **H**. **DONE 2026-11-20 (V, haiku780, 9c5640e, `hwinit`):** 125 writes, 0 refused, 0 deny-list hits (13 lit-path ranges), 0 REG_WAIT timeouts, hw_init 80 ms (2a: 5.6 s of DMUB timeouts); caps psr 2 replay 1; 60 s sampling and scanout gate PASS before, after, after 60 s and after reboot. Register evidence only, nobody watched the screen; see 8.2a |
| **P1c.3** detect + EDID | `skip_detection_link_training = true`, `dc_link_detect(link, DETECT_REASON_BOOT)` per link, `read_edid`, native mode list | link type/caps/lane count printed; EDID bytes equal what the accelerant/`listdev` shows; preferred mode 1920x1080@60; **no link training happened** (trace has no DPCD `DP_LANE_COUNT_SET`/`TRAINING_PATTERN_SET` writes); scanout unchanged | U | M-H. **DONE 2026-11-20 (V, haiku780, 06f583c, `detect`):** links 0/2/3 no sink; link 1 HDMI sink, 256 B EDID (2 blocks, both checksums ok, verified independently), mfr 0x340f product 0x852a, 'Kiwi-1920A', 2024, hdmi 1 scdc 0 hdcp2 0; preferred 1920x1080@60.000, pixel clock 142380 kHz, htotal 2100 vtotal 1130. 97 detection writes (3 I2C transactions: EDID blocks 0 and 1, HDCP2 version), 0 refused, 0 deny-list hits, 0 REG_WAIT timeouts; 60 s lit-path sampling PASS; clean reboot. DPIA links 4-7 and virtual link 8 skipped (shortcut, DMUB HPD query, P1e). Details in 8.2b. **P1c is complete.** |

### 8.1 What "dc_create is read-mostly" means (V/I)

`dc_create` builds the resource pool and clk_mgr from register reads, one SMU transaction (version, tables via the carve-out; `dcn314_clk_mgr.c:819,831`), and parses the VBIOS. It is **not write-free** (V, P1c.1b first run, 13 writes refused by the gate): besides the 3 MP1 SMU mailbox registers it writes 10 registers, none in HUBP/OTG/DIG (user decision 2026-11-20: allowlisted in P1c.1b):

| Registers (BAR5 byte offset) | Value | Writer |
|---|---|---|
| `AZF0ENDPOINT0..4_AZALIA_F0_CODEC_ENDPOINT_INDEX` (0x0e118, 0x0e130, 0x0e148, 0x0e160, 0x0e178) | 0x56 | `dce_aud_endpoint_valid` (audio pool construction) |
| `DC_GPIO_HPD_MASK` (0x176d0), 4 writes | 0x44440440 | HPD GPIO open in link construction |
| `HPD0/1/2/4_DC_HPD_TOGGLE_FILT_CNTL` (0x14f60, 0x14f80 = 0x00a00032; 0x14fa0, 0x14fe0 = 0x00000008) | as listed | `program_hpd_filter` (`link_factory.c:874`) |

It does not run init sequencing; links are created but **not detected** (detection happens later, `amdgpu_dm.c:2599`). So `link_blank_all_dp_displays`, which skips links with `local_sink == NULL` (`dc/link/link_dpms.c:85-88`), is a no-op during `dc_hardware_init` as long as detection has not run, which keeps the DP sink from being powered down by init (V reading, I for runtime).

### 8.2 Seamless boot on dcn31x, exactly (V)

| Mechanism | Source | On this box |
|---|---|---|
| Driver flags | `init_data.flags.seamless_boot_edp_requested = true` and `allow_seamless_boot_optimization = true` (`amdgpu_dm/amdgpu_dm.c:592-597`; Linux gates on `amdgpu_device_seamless_boot_supported`, APU and DCE >= 3.0.0) | we set both unconditionally |
| Skip pipe reset | `dcn31_init_hw`: `init_pipes` runs only if `is_accelerated_mode(dcb) || !seamless_boot_edp_requested` (`dc/hwss/dcn31/dcn31_hwseq.c:195-218`); the VBIOS has not set accelerated mode after a GOP boot (I), so with the flag set the lit HUBP0/OTG0 are kept | **works regardless of sink type** |
| Stream marking | `mark_seamless_boot_stream` needs `allow_seamless_boot_optimization`, not accelerated mode, and `dc_validate_boot_timing` (`dc/core/dc_resource.c:4222-4238`) | `dc_validate_boot_timing` returns false for non-eDP (`dc/core/dc.c:1887-1889`) -> no stream is seamless -> **P1d modeset reprograms the pipe and the monitor blanks briefly** |
| Link side | `enable_link_dp` skips full training for `apply_seamless_boot_optimization` streams (`dc/link/link_dpms.c:2062-2077`) | n/a (flag false) |
| Other init writes that touch the lit path | `link_enc->funcs->hw_init` per link (`dcn31_hwseq.c:171`; the code expects the DIG to stay enabled afterwards and records `link_active`, lines 174-178), `dccg_init` (:134), `disable_vga` and `bios_golden_init` (:128, only `!accelerated`), `init_watermarks` (:260, resets hubbub watermarks to the default high values), `clk_mgr init_clocks` (:125) | these are what 2a/2b observe; **gate risk**: if the monitor goes dark here, rollback is a reboot (GOP is restored by the SBIOS) |
| Detection | `verify_link_capability_destructive` **trains the link** for DP unless `debug.skip_detection_link_training` or embedded signal (`dc/link/link_detection.c:946-966, 1006-1012`; flag `dc/dc.h:1156`) | set the flag in P1c.3 |
| eDP-only path | `dce110_hwseq.c:2101` `can_apply_edp_fast_boot` | not used on DCN |

**Closed (V, P1c.1b first run 2026-11-20): the monitor is on HDMI, link 1** (enum 4, ddc 1, hpd irq 2; HPD1 sense 1, DIG1 TMDS). Link table: link 0 HDMI (enum 3, ddc 0, hpd irq 1), link 1 HDMI, links 2-3 DP, links 4-7 DPIA, link 8 virtual. `link_blank_all_dp_displays` and the destructive verify are DP-only, so an HDMI link skips both (FRL only on `IS_HDMI_FRL_CAPABLE`, `link_detection.c:979-`); the P1c.3 DP link-training concern does not apply to this monitor (I, confirm in the 2a trace).

### 8.2a Results: `dc_hardware_init` 2a (dry) and 2b (real) (V, haiku780, 2026-11-20)

BIOS_SCRATCH_6 ACC_MODE is not set after the GOP boot, so `bios_golden_init` and `disable_vga` run (V). Writes per block (2a; 2b is the same sequence minus 5 DMCUB WPTRs, 130 -> 125):

| Block | Writes | Content |
|---|---|---|
| ABM | 48 | |
| DIG/DIO | 24 | VPG mem power, `DIO_MEM_PWR_CTRL`, `DIGn_TMDS_CTL_BITS` unchanged, DP_AUX0/1/2/4 control, DPHY_RX |
| DMCUB | 11 | inbox1 WPTR (2b: 6) |
| SMU | 9 | 3 msgs: 0x0e/0x0f WM table addr, 0x11 `TransferTableDram2Smu` |
| PG | 8 | `DOMAIN*_PG_CONFIG` 0 -> 1 |
| other | 8 | VGA 6 (no change), MMHUBBUB mem pwr, `COMPBUF_RESERVED_SPACE` |
| DCCG | 7 | no change |
| AZ | 7 | |
| MPC | 6 | mem pwr |
| ODM, HUBBUB | 1 + 1 | `ODM_MEM_PWR_CTRL3`; HUBBUB |

2a blocked 11 DMUB commands: 5x VBIOS `ENABLE_DISP_POWER_GATING` from `dcn10_bios_golden_init` (pipe 0 INIT, pipes 0-3 DISABLE), 4x ABM `SET_PWM_FRAC`, `QUERY_FEATURE_CAPS`, IDLE_OPT `SET_DC_POWER_STATE` D0.

2b: `bios_golden_init` replaced by a logging no-op (the VBIOS power-gating commands are not sent; dropping them at the inbox does not work because DMCUB reads up to WPTR). ABM, caps and D0 commands executed. SMU received DC's watermark table (real PMFW state change until reboot). Trace pre-read is skipped for Azalia `ENDPOINT_DATA` ports (read-sensitive).

Open for P1c.3 (closed 2026-11-20, 8.2b): HPD1 writes are not needed for detection (HPD sense is a read, `dal_hw_hpd_get_value`). Still open, carried to `AMDGPU-P1D-PLAN.md` section 4: whether `bios_golden_init` must ever run before a real modeset.

### 8.2b Results: detect (P1c.3) (V, haiku780, 06f583c, 2026-11-20)

`detect` = `hwinit` (2b) then `dc_link_detect(link, DETECT_REASON_BOOT)` on each physical link with `debug.skip_detection_link_training = true` (`backend/dc/dc_backend.c` `do_detect`), under `GATE_DDC` (`src/kernel/trace.c`): everything refused except `DC_I2C_*` (0x14d60-0x14ddc), `DC_GPIO_DDC1..DDCVGA` (0x17640-0x176ac), `PHY_AUX_CNTL` (0x176fc), `DC_GPIO_AUX_CTRL_5` (0x17774), and **bit 0 only** of `DIO_MEM_PWR_CTRL` (0x14e78). The 13 deny-list ranges stay armed.

| Run | Result |
|---|---|
| 1 (`DIO_MEM_PWR_CTRL` refused) | I2C engine setup REG_WAIT timeouts x3, no EDID; lit path unaffected (sampling PASS). Cause: `dcn31_init_hw` sets `I2C_LIGHT_SLEEP_FORCE` (`dc/hwss/dcn31/dcn31_hwseq.c:245-246` -> `dcn10_dio.c:27`) and `dce_i2c_hw` setup_engine clears it (`dc/dce/dce_i2c_hw.c:330`, release sets it again, `:439`); the gate had refused the clear |
| 2 (bit 0 allowed) | links 0, 2, 3: no sink (3 ms each). Link 1 (HDMI, ddc 1, hpd irq 2, enc 1): sink yes, signal HDMI, 256 B EDID, mfr 0x340f, product 0x852a, 'Kiwi-1920A', week 1 of 2024, `edid_hdmi` 1, scdc 0, hdcp2 version 0; detect 30.6 ms. Preferred timing 1920x1080@60.000, 142380 kHz, htotal 2100, vtotal 1130. 97 writes (3 I2C transactions), 0 refused, 0 deny hits, 0 REG_WAIT timeouts, dm warnings 4, worker stack high water 4264 of 131072 B |
| Lit path | 60 s sampling PASS: HUBP0 address and EARLIEST_INUSE 0x8000000000 constant, OTG0 ctl 0x00010301, frame counter +60/s, DIG1 BE_EN 0x101, HPD1 sense 1; scanout gate PASS before and after; clean reboot and read-only reload |

Not run (not needed for P1c): DP training (no DP sink; HDMI skips the destructive verify, 8.2), DPIA links 4-7 (`dcb_detect` returns B_UNSUPPORTED for non-PHY endpoints: the DPIA HPD state is a DMUB query, P1e). HPD1 writes were not needed. EDID is a 2-block read without E-DDC segment pointer (`dm_helpers_read_local_edid` shortcut, enough here). P1d continues in `AMDGPU-P1D-PLAN.md`.

### 8.3 Rollback

Reboot. Nothing is written to disk by the add-on; the GOP framebuffer returns (V P1a/P1b: a reboot restores the VBIOS DMUB and scanout). In-session: `dcnctl restore` rewrites HUBP0 `ADDRESS_HIGH/ADDRESS`/`FLIP_CONTROL` from the WAL (P1a mechanism). Keep P1 plan 9's recovery ladder (restore address, DMUB reset and reload, `dc_hardware_init` again, reboot). No Mode1/PCI reset (wipes SBIOS state).

### 8.4 Write gate and trace (host, `src/kernel/trace.c`, about 120 lines)

`wr32(h, dword, val, func)` checks the **stage allowlist** (`P1c.1b`: 3 MP1 regs + 10 audio/HPD regs of 8.1; `2a`: none; `2b`: all except the deny list, which asserts), verifies the device-alive and all-ones rule (P1 plan 9), logs `(seq, func, dword, value)` to a 1 MiB in-memory ring readable through `/dev/misc/radeon_dcn` and to `dprintf` when the stage asks, and writes the old value to the WAL. Dropped writes in 2a return as if done and are counted. This is also the "DC as oracle" recorder (1.5).

## 9. Risks, sizes, open decisions

| Risk | Level | Mitigation |
|---|---|---|
| `dcn31_init_hw` (or the link encoder `hw_init`) blanks the live external display | H | 2a dry run first; deny-list assertion; user watches; reboot. If it blanks, fall back to Option C: skip `dc_hardware_init`, run only `dc_create` + native flip (P1a) and defer DC init to P1d's full modeset. **2b result (V register evidence, I for the picture): did not blank with `bios_golden_init` skipped**; HUBP0, OTG0, frame counter (~60/s), DIG1 BE_EN, HPD1 unchanged for 60 s; nobody watched the screen. Residual: whether `bios_golden_init` must ever run (kept skipped for the GOP handoff) |
| Stack depth under DML + 2.4 KiB iframe | M-H | 5.3: measure first, 128 KiB area stack, canaries, static gate |
| SMU mailbox (`C2PMSG_67/83/91`) unresponsive or busy: 2 s per message | M | worker thread, timeout log, `smu_present=false` path (`dcn314_clk_mgr.c:847` area), only these 3 plus the 10 of 8.1 allowed in 1b |
| `dmub_srv_hw_init` after our own P1b init, or vendored vs hand write sets differ | M | parity gate 7 before DC exists |
| `WARN_ON`/`ASSERT`/stubs hide a real fault | M | every one logs and counts; P1c exit requires an empty "unexpected" list |
| Heap: 3.06 MB `struct dc`, 405 KB `dc_state` copies | L-M | area-backed allocations above 64 KiB; allocation counter |
| Wrong `hw_internal_rev` or family selects different code (e.g. `YELLOW_CARP_B0` branches, `dcn31_resource.c:2177,2367`) | L-M | print the revision and each ASIC-rev branch taken in 1b |
| Register offset beyond BAR5 | L | audit (P1c.0 f) and hard error |
| Licence: Keith Packard notice, `dmub_abm_cacp` | L | 2.2 |
| Linux rebase churn | L | scripted transform, 8 sites, manifest diff report |

**Decisions needed from the user:** (1) fetch-at-configure for the 37 register headers (recommended) or commit them (5 MB in git); (2) permission to `apt install` the cross compiler in WSL (R1); (3) ~~the monitor's connector type~~ answered by 1b: HDMI link 1; (4) OK for P1c.2b to run with the unconditional `seamless_boot_edp_requested` even though the sink is not eDP (the alternative is to skip `dc_hardware_init` until P1d).

## 10. Native path notes (the P1c work as a spec for a native backend)

DCN 3.1.4 blocks DC programs, where, and what a native replacement needs. Estimates are the measurement's Option B table (I); `dcn314 reg trace` means the golden write trace from 8.4.

| Block | What DC does | Linux files (`dc/`) | A native backend needs | Est. lines |
|---|---|---|---|---:|
| **OTG** (OPTC) | program H/V total, blank, sync polarity, vupdate/vready, global sync, master update lock, `OTG_CONTROL` enable | `optc/dcn10,20,30,31,314/*optc.c` (3.5k) | timing from `dcn_mode`; enable/disable/blank; lock/unlock; we already know OTG0 live values (P1a survey) | 500-800 |
| **HUBP / HUBBUB** | surface address+pitch+format, viewport, request/DLG/TTU regs from DML, VM aperture (`init_dchub_sys_ctx`, `hubbub31_init_dchub_sys_ctx`, `dcn31_hubbub.c:906`), watermarks, p-state, CRB | `hubp/dcn10-31`, `hubbub/dcn10-31` (8.8k) | flip + linear surface (**done natively in P1a**), fixed watermark/DLG values for 1080p60 (from the trace) or DML | 1,200-2,000 |
| **DPP / MPC / OPP** | plane in (scaler, CM, gamut, cursor), MPC mux/blend tree, OPP formatter/dither | `dpp/dcn10,20,30`, `mpc/dcn10,20,30`, `opp/dcn10,20` (8.3k) | 1:1 bypass, one plane, no CM; later cursor and gamma | 800-1,200 |
| **DIO / DIG** (stream + link encoder) | DIG FE/BE mux, stream encoder (`dcn314_dio_stream_encoder`), link enc (`dcn31_dio_link_encoder`), AFMT/APG/VPG audio, HPO DP (128b/132b) | `dio/dcn10-314`, `hpo/dcn31`, audio dirs (7.5k) | DIG mapping from the live regs, 8b/10b SST only; transmitter control **through DMUB** (`DMUB_CMD__VBIOS_DIG1_TRANSMITTER_CONTROL`, `command_table2.c:254-318`) using the P1b mailbox | 600-900 |
| **PHY / link training / AUX** | AUX engine (`dce_aux`), DPCD, LTTPR, 8b/10b training (CR, EQ), fallback, eDP power sequencing, PHY enable/disable | `link/protocols/link_dp_training*.c`, `link_dp_phy.c`, `link_dp_capability.c`, `link_dpcd.c`, `link_ddc.c`, `dce/dce_aux.c`, `dce_i2c_hw.c`, `gpio/*` (about 20k) | AUX transactions and DPCD (**first native piece worth having: it also serves EDID**), CR/EQ loop, one rate/lane set from EDID/DPCD | 1,500-2,500 |
| **Clocks** (clk_mgr, DCCG, clock source) | `dcn314_clk_mgr`: DISPCLK/DPPCLK/DCFCLK/dprefclk/DTBCLK via SMU messages (`dcn314_smu.c`, MP1 `C2PMSG_67/83/91`), DCCG DTO/divider programming, pixel clock by DMUB `SET_PIXEL_CLOCK` | `clk_mgr/dcn31,314`, `dccg/dcn20,31,314`, `dce/dce_clock_source.c` (3k) | SMU message wrapper (the 3 registers above), fixed clock set for 1080p60, DCCG DTO from the trace, pixel clock through DMUB | 500-800 |
| **DMUB** | `dmub_srv` (regions, inbox/outbox rings, hw_init), `dc_dmub_srv` (cmd run, notifications), PSR/ABM/replay/HW lock mgr | `dmub/src/*`, `dc/dc_dmub_srv.c`, `dce/dmub_*.c` (4k) | **already native in P1b** (PSP load, windows, mailbox, `NULL`/`QUERY_CAPS`); add outbox polling | exists |
| **bios parser** | atomfirmware object table (connectors, encoders, HPD/DDC ids), firmware_info (crystal, clocks), integrated_info (SS, DPHY), command tables (DMUB path) | `bios/bios_parser2.c`, `command_table2.c`, `command_table_helper2.c` (6.4k) | small parser: object table + integrated system info; command tables always via DMUB (`debug.dmub_command_table = true`, `dcn314_resource.c:954`) | 400-600 |
| **DML** | compute RQ/DLG/TTU, watermarks, clock requirements, pipe split, ODM for a `dc_state` | `dml/dcn20,30,31,314`, `dml/display_mode_vba*.c`, `dcn314_fpu.c` (22k code) | **keep it**: pure math with the FPU wrapper (5), linked as a library by the native backend; or table-driven values for fixed modes | 0 (reuse) or 400 |
| Init / power gating | `dcn31_init_hw`: golden init, DCCG init, PG domains (HUBP/DPP/DSC/HPO), memory low power, link/audio/abm init, watermark init, query caps | `hwss/dcn10,20,30,31,314/*hwseq.c` (14.7k) | skip all of it when adopting the GOP state; implement only what a mode change needs (PG on, un-gate the pipe) | 300-600 |
| Irq / HPD / vblank | `irq_service_dcn314`, GPIO HPD, DMUB outbox | `irq/*`, `gpio/*`, `dce/dmub_outbox.c` | polled first (P1e later) | 300-600 |
| DSC, PSR, MST, HDCP, audio, HDR | optional features | many | out of the native scope | 0 |

Native replacement order that the P1c artifacts support: (1) `adopt_boot` + `set_surface` (P1a, exists), (2) AUX/DPCD/EDID (also gives `read_edid`, `detect`), (3) clocks via the SMU wrapper, (4) OTG + HUBP + DPP bypass for fixed 1080p modes, (5) DIG/PHY with DMUB transmitter commands and 8b/10b training, (6) DML or tables for other modes. Each step is validated by the trace diff (1.5) and A/B'd against backend `dc` with the same `dcn_backend_ops`.
