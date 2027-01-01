#!/bin/sh
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
#
# REGS=DIR check_build.sh BUILDDIR SYSROOT [REF_P1B]
# The P1c.0 offline gates (plan 3.3 steps 3-4, 8 row P1c.0). Run in the
# toolchain environment (. ~/xtools/env.sh) from the repo root.
#   1 ELF shape: DYN, NEEDED == /boot/system/develop/lib/_KERNEL_ only,
#     program headers LOAD/DYNAMIC/GNU_EH_FRAME only, .hash (sysv), no
#     TEXTREL, relocations JUMP_SLOT/RELATIVE/GLOB_DAT/64 only
#   2 every undefined symbol is a _KERNEL_ export; exports = driver API only
#   3 DC alone (dc libs + 7 stubs, no dm-lite/host): undefined set ==
#     tools/expected-undefs.txt; the 44 DM callbacks are among them
#   4 stack (tools/stackdepth.py), register offsets (tools/reg_audit.py)
#   5 upstream/ unmodified (MANIFEST), patches/ regenerates identically
#   6 licence gate (with the allowlist) over tools/license_dirs.txt and REGS, the
#     fetched register headers (tools/fetch_regs.py); REGS unset is a failure
#   7 with REF_P1B: the cross-built radeon_dcn_p1b has the box build's shape
#   8 every undefined symbol of radeon_dcn.accelerant is a libroot.so export;
#     the host selftest (tests/host_selftest.c, native cc or $HOSTCC) passes, its GFX firmware
#     parser cases on the fetched blobs ($FW, default firmware/, fetched by
#     tools/fetch_firmware.sh when missing); a SKIPPED case fails the check;
#     tests/host_gpu3d_dev.c (ioctls of gpu3d_dev.c on a stand-in kernel) passes
#     tests/host_mesa_sync.c (the Mesa backend's transfers over the kernel's fence code) passes
set -u
B=$1
S=$2
REF=${3:-}
K=$S/lib/_KERNEL_
fail=0
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT

ok() { echo "PASS $*"; }
bad() { echo "FAIL $*"; fail=1; }

shape() {	# file -> normalized shape lines
	f=$1
	x86_64-linux-gnu-readelf -h "$f" | awk '/Type:/ { print "type", $2 }'
	x86_64-linux-gnu-readelf -d "$f" | awk '/NEEDED|SONAME|TEXTREL|SYMBOLIC|BIND_NOW|FLAGS/ { print "dyn", $2, $NF }'
	x86_64-linux-gnu-readelf -l -W "$f" | awk '/^  [A-Z]/ && $1 != "Type" && $1 != "Segment" { print "phdr", $1 }' | sort -u
	x86_64-linux-gnu-readelf -S -W "$f" | awk '{ for (i = 1; i <= NF; i++) if ($i ~ /^\.(hash|gnu\.hash|note\.gnu\.build-id|note\.GNU-stack)$/) print "sect", $i }'
	x86_64-linux-gnu-readelf -r "$f" | awk '/R_X86_64/ { print "reloc", $3 }' | sort -u
}

check_elf() {	# file name
	shape "$1" > "$T/$2.shape"
	want="type DYN
dyn (NEEDED) [/boot/system/develop/lib/_KERNEL_]
phdr DYNAMIC
phdr GNU_EH_FRAME
phdr LOAD
sect .hash"
	got=$(grep -v '^reloc' "$T/$2.shape")
	[ "$got" = "$want" ] && ok "elf $2: $(echo "$got" | tr '\n' ';')" \
		|| { bad "elf $2:"; echo "$got"; }
	extra=$(grep '^reloc' "$T/$2.shape" | grep -vE 'R_X86_64_(JUMP_SLO|RELATIVE|GLOB_DAT|64)$')
	[ -z "$extra" ] && ok "relocs $2: $(grep '^reloc' "$T/$2.shape" | awk '{print $2}' | tr '\n' ' ')" \
		|| bad "relocs $2: $extra"
}

check_syms() {	# file name
	# compare names with their symbol version (KERNEL_BASE, ...): ref@VER vs def@@VER
	x86_64-linux-gnu-nm -D --defined-only "$K" | awk '{ sub(/@@/, "@", $3); print $3 }' | sort -u > "$T/kexp"
	x86_64-linux-gnu-nm -D --undefined-only "$1" | awk '{ print $2 }' | sort -u > "$T/$2.undef"
	missing=$(comm -23 "$T/$2.undef" "$T/kexp")
	n=$(wc -l < "$T/$2.undef")
	[ -z "$missing" ] && ok "undefined $2: $n symbols, all _KERNEL_ exports" \
		|| bad "undefined $2 not exported by _KERNEL_: $missing"
	x86_64-linux-gnu-nm -D --defined-only "$1" | awk '{ print $3 }' | sort > "$T/$2.def"
	want="__bss_start _end _gSharedObjectHaikuABI _gSharedObjectHaikuVersion api_version find_device init_driver init_hardware publish_devices uninit_driver"
	got=$(tr '\n' ' ' < "$T/$2.def" | sed 's/ $//')
	[ "$got" = "$want" ] && ok "exports $2: $got" || bad "exports $2: $got"
}

echo "== radeon_dcn"
check_elf "$B/radeon_dcn" radeon_dcn
check_syms "$B/radeon_dcn" radeon_dcn
x86_64-linux-gnu-size "$B/radeon_dcn" | tail -n 1 | awk '{ print "INFO size text", $1, "data", $2, "bss", $3 }'
ls -l "$B/radeon_dcn" | awk '{ print "INFO file", $5, "bytes" }'

echo "== radeon_dcn.accelerant"
# P2a 5f item 3: an undefined symbol libroot.so does not export fails app_server's load_add_on
x86_64-linux-gnu-nm -D --defined-only "$S/lib/libroot.so" | awk '{ sub(/@.*/, "", $3); print $3 }' \
	| sort -u > "$T/rexp"
x86_64-linux-gnu-nm -D --undefined-only "$B/radeon_dcn.accelerant" | awk '{ sub(/@.*/, "", $2); print $2 }' \
	| sort -u > "$T/acc.undef"
missing=$(comm -23 "$T/acc.undef" "$T/rexp")
[ -z "$missing" ] && ok "undefined radeon_dcn.accelerant: $(wc -l < "$T/acc.undef") symbols, all libroot.so exports" \
	|| bad "undefined radeon_dcn.accelerant not exported by libroot.so: $missing"

FW=${FW:-firmware}
[ -f "$FW/amdgpu/sdma_6_0_1.bin" ] || tools/fetch_firmware.sh "$FW" > "$T/fw" 2>&1 || { cat "$T/fw"; }
echo "== host selftest (P2b.0: EDID lists, test pattern, modeset machine, slots; P2b.3b: GATE_MODESET replay; P2c.0a: cursor, GATE_CURSOR)"
${HOSTCC:-cc} -std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
	-Wno-sign-compare -Werror -Iinclude -Isrc/kernel -Itests/haiku tests/host_selftest.c src/kernel/modeset.c \
	src/kernel/gate_modeset.c src/kernel/gate_cursor.c src/kernel/gfx_fw.c src/kernel/gfx_ring.c src/kernel/gpu3d_ring.c \
	src/kernel/gpu3d_fence.c src/kernel/gpu3d_heap.c src/kernel/gpu3d_vm.c src/kernel/gpu3d_submit.c src/kernel/gpu3d_info.c -o "$T/host_selftest" > "$T/hst" 2>&1 && "$T/host_selftest" tests/fixtures "$FW/amdgpu" >> "$T/hst" 2>&1
r=$?
grep -E '^(FAIL|SKIPPED|     want)|error' "$T/hst"
grep -q '^SKIPPED' "$T/hst" && r=1
[ $r -eq 0 ] && ok "$(tail -n 1 "$T/hst")" || bad "host selftest: $(tail -n 1 "$T/hst")"
${HOSTCC:-cc} -std=gnu11 -O2 -fwrapv -Iinclude -Isrc/kernel -Itests/haiku tests/host_gpu3d_dev.c \
	src/kernel/gpu3d_fence.c src/kernel/gpu3d_heap.c src/kernel/gpu3d_vm.c src/kernel/gpu3d_submit.c \
	src/kernel/gpu3d_ring.c src/kernel/gpu3d_info.c src/kernel/gfx_ring.c src/kernel/gfx_fw.c \
	-o "$T/host_gpu3d_dev" > "$T/hgd" 2>&1 && "$T/host_gpu3d_dev" >> "$T/hgd" 2>&1
r=$?
grep -E '^FAIL|error' "$T/hgd"
[ $r -eq 0 ] && ok "$(tail -n 1 "$T/hgd")" || bad "host gpu3d dev: $(tail -n 1 "$T/hgd")"
${HOSTCC:-cc} -std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
	-Wno-sign-compare -Werror -Itests/mesa -Itests/haiku -Iinclude -Isrc/kernel -Imesa/files/src/amd/common/haiku \
	tests/host_mesa_sync.c mesa/files/src/amd/common/haiku/ac_haiku_sync.c src/kernel/gpu3d_fence.c -pthread \
	-o "$T/host_mesa_sync" > "$T/hms" 2>&1 && "$T/host_mesa_sync" >> "$T/hms" 2>&1
r=$?
grep -E '^FAIL|error' "$T/hms"
[ $r -eq 0 ] && ok "$(tail -n 1 "$T/hms")" || bad "host mesa sync: $(tail -n 1 "$T/hms")"

echo "== DC alone (before dm-lite)"
roots=$(grep -v '^#' tools/dc_roots.txt | grep -v '^worker_start$' | sed 's/^/-Wl,-u,/' | tr '\n' ' ')
# shellcheck disable=SC2086
x86_64-linux-gnu-gcc-13 -nostdlib -shared -o "$T/dconly.so" -Wl,--gc-sections \
	-Wl,--unresolved-symbols=ignore-all $roots -Wl,--whole-archive \
	"$B/libdc_nofpu.a" "$B/libdc_fpu.a" "$B/libdc_patched.a" "$B/libdc_patched_fpu.a" \
	-Wl,--no-whole-archive 2> "$T/dconly.err" || { bad "DC-only link"; cat "$T/dconly.err"; }
x86_64-linux-gnu-nm -D --undefined-only "$T/dconly.so" | awk '{ print $2 }' | sort -u > "$T/dconly.undef"
if diff -u tools/expected-undefs.txt "$T/dconly.undef" > "$T/undef.diff"; then
	ok "DC-only undefined set == tools/expected-undefs.txt ($(wc -l < "$T/dconly.undef") symbols)"
else
	bad "DC-only undefined set differs from tools/expected-undefs.txt:"
	cat "$T/undef.diff"
fi
ndm=$(grep -cE '^(dm_|dc_fpu_|dc_is_fp|dc_assert_fp)' "$T/dconly.undef")
[ "$ndm" -eq 44 ] && ok "DM callbacks undefined in DC alone: 44" || bad "DM callbacks: $ndm (want 44)"

echo "== stack"
python3 -I tools/stackdepth.py "$B" || fail=1
echo "== register offsets"
python3 -I tools/reg_audit.py "$B" || fail=1
echo "== upstream"
python3 -I tools/extract_upstream.py --check || fail=1
python3 -I tools/single_asic.py --src upstream/linux --diff "$T/single.diff"
cmp -s "$T/single.diff" patches/single_asic.diff && ok "patches/single_asic.diff regenerates identically" \
	|| bad "patches/single_asic.diff is stale (rerun tools/single_asic.py --diff)"
echo "== licence"
# shellcheck disable=SC2046
sh tools/license_gate.sh --allow tools/license-allow.txt $(cat tools/license_dirs.txt) \
	${REGS:+"$REGS"} > "$T/lic" 2>&1 || fail=1
grep -v '^ALLOW' "$T/lic"
[ -n "${REGS:-}" ] || bad "REGS unset: fetched register headers not licence-checked"

if [ -n "$REF" ]; then
	echo "== P1b parity (cross build vs box build)"
	check_elf "$B/radeon_dcn_p1b" p1b
	shape "$REF" > "$T/ref.shape"
	diff "$T/ref.shape" "$T/p1b.shape" > /dev/null && ok "p1b shape == box build" \
		|| { bad "p1b shape differs from box build:"; diff "$T/ref.shape" "$T/p1b.shape"; }
	check_syms "$B/radeon_dcn_p1b" p1b
	x86_64-linux-gnu-nm -D --undefined-only "$REF" | awk '{ print $2 }' | sort -u > "$T/ref.undef"
	cmp -s "$T/ref.undef" "$T/p1b.undef" && ok "p1b undefined symbols == box build ($(wc -l < "$T/ref.undef"))" \
		|| { bad "p1b undefined symbols differ:"; diff "$T/ref.undef" "$T/p1b.undef"; }
	x86_64-linux-gnu-size "$REF" "$B/radeon_dcn_p1b" | awk 'NR > 1 { print "INFO size", $1, $2, $3, $6 }'
fi

[ $fail -eq 0 ] && echo "check_build: ALL PASS" || echo "check_build: FAILURES"
exit $fail
