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

## Licence

Our code is MIT (`LICENSE`, Copyright 2026 Druware). Any code taken from Linux
`amdgpu` keeps its AMD MIT notice. The firmware blobs are AMD's and are
covered by `LICENSE.amdgpu`, not MIT. They are fetched by
`tools/fetch_firmware.sh`, never committed, and ship only in the separate
`radeon_dcn_firmware` package.
