# haiku-radeon-dcn

`radeon_dcn` is a 2D display driver for Haiku that targets AMD's DCN display
engine, starting with the Radeon 780M (Phoenix, DCN 3.1.4). The display code is
ported from the Linux `amdgpu` DC/DMUB stack. It ships as a standalone package
(`radeon_dcn`, with the firmware in `radeon_dcn_firmware`) built from this repo.
Upstreaming into Haiku is a separate decision for later. The plans are in
`docs/`.

## Status

- **P0 (done):** probe add-on and IP-discovery dump. Both are read-only.
- **P1a (in progress):** P1a.0 is the read-only DCN survey and address-model
  gate (`tools/dcn_survey`). P1a.1, the GOP plane flip, has not started.

## Layout

| Path | What |
|---|---|
| `driver/p0/` | `amdgpu_p0` reference P0 add-on (makefile-engine) |
| `tools/ipdisc/` | `amdgpu_ipdisc`: IP discovery table dump |
| `tools/dcn_survey/` | `dcn_survey`: P1a.0 survey and gate |
| `tools/license_gate.sh` | fails on any `.c`/`.h` without an MIT grant |
| `tools/fetch_firmware.sh` | fetches the PSP/DMUB blobs and `LICENSE.amdgpu` |
| `docs/` | port scope and P1 plan |

## Build and run (on Haiku, stock gcc)

```
# P0 add-on
cd driver/p0 && make            # output: objects.*/amdgpu_p0

# tools (each BUILD.txt has the exact line)
cd tools/ipdisc && gcc -O2 -Wall -I/boot/system/develop/headers/private \
    -o amdgpu_ipdisc amdgpu_ipdisc.c && ./amdgpu_ipdisc -o discovery.bin
cd tools/dcn_survey && gcc -O2 -Wall -I/boot/system/develop/headers/private \
    -o dcn_survey dcn_survey.c && ./dcn_survey

# licence check (any POSIX sh)
tools/license_gate.sh driver tools

# firmware (not in git)
tools/fetch_firmware.sh firmware
```

## Cross build of `radeon_dcn` (P1c, on the dev PC)

The DC-based add-on is cross-compiled in WSL Ubuntu 24.04 (no root needed);
see `docs/AMDGPU-P1C-PLAN.md` section 3 and `UPSTREAM.md`.

```
# one time
tools/setup_toolchain.sh ~/xtools                    # Ubuntu gcc-13 x86_64 cross + meson (apt-get download, venv)
tools/sync_haiku_sysroot.sh haiku780 SYSROOT         # from a shell with ssh to the box; scp only, read-only
. ~/xtools/env.sh
tools/fetch_regs.py ~/rdcn-regs                      # 37 register headers, sha256-verified (kernel.org)
# build
meson setup ~/build/rdcn --cross-file tools/haiku-x86_64.ini -Dhaiku_sysroot=SYSROOT -Dlinux_regs=$HOME/rdcn-regs
ninja -C ~/build/rdcn                                # radeon_dcn, radeon_dcn_p1b (parity build)
REGS=~/rdcn-regs tools/check_build.sh ~/build/rdcn SYSROOT [box-built radeon_dcn_p1b]
```

| Path | What |
|---|---|
| `include/dcn_backend.h` | the display-backend boundary (19 ops + host ops) |
| `upstream/` | unmodified Linux DC/DMUB subset (`MANIFEST.txt`, `EXCLUDED.txt`) |
| `overlay/` | our stand-ins for dead-path and unlicensed upstream functions |
| `shim/` | clean-room Linux API subset for DC (`hdcn_linux.h`, `hdcn_os.h`) |
| `backend/dc/` | dm-lite (the 44 DM callbacks), FPU wrapper, atom-lite, backend #1 |
| `src/kernel/` | host: driver hooks, register gate/trace, carve-out, DC worker, shim impl |
| `patches/` | generated diff of the single-ASIC transform (review only) |

## Licence

Our code is MIT (`LICENSE`, Copyright 2026 Druware). Any code taken from Linux
`amdgpu` keeps its AMD MIT notice. The firmware blobs are AMD's and are
covered by `LICENSE.amdgpu`, not MIT. They are fetched by
`tools/fetch_firmware.sh`, never committed, and ship only in the separate
`radeon_dcn_firmware` package.
