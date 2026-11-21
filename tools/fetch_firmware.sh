#!/bin/sh
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
#
# fetch_firmware.sh DESTDIR [REF]
# Downloads the Phoenix PSP/DMUB firmware and LICENSE.amdgpu from the
# linux-firmware GitLab mirror into DESTDIR (blobs into DESTDIR/amdgpu/) and
# checks each file's sha256. REF is a linux-firmware tag (default 20261019,
# the radeon_dcn_firmware package version; another REF needs new hashes).
# The blobs are not MIT; they ship only in radeon_dcn_firmware.

set -e
[ $# -ge 1 ] || { echo "usage: $0 DESTDIR [REF]" >&2; exit 2; }
dest=$1
ref=${2:-20261019}
url="https://gitlab.com/kernel-firmware/linux-firmware/-/raw/$ref"

mkdir -p "$dest/amdgpu"
bad=0
# the licence moved to LICENSES/ upstream in 2026-06
for entry in \
	LICENSES/LICENSE.amdgpu:LICENSE.amdgpu:572872598565dc3513470de971a32bf9db301f47afeef3636345eadae33b2eee \
	amdgpu/psp_13_0_4_toc.bin:amdgpu/psp_13_0_4_toc.bin:11e3529d748e2b6b204681183360a6ead80665b8deda996dfcf35973f789fc3d \
	amdgpu/psp_13_0_4_ta.bin:amdgpu/psp_13_0_4_ta.bin:f4a2687e1cd940b016e308bc87b9b840f845526d9ef21147416d89c1c72a7944 \
	amdgpu/dcn_3_1_4_dmcub.bin:amdgpu/dcn_3_1_4_dmcub.bin:454d3eb73045d0a46f9014c42c76df9e65ae9e5da45b8c331584443fe49a8516; do
	src=${entry%%:*}
	rest=${entry#*:}
	name=${rest%%:*}
	want=${rest#*:}
	curl -fsSL -o "$dest/$name" "$url/$src"
	got=$(sha256sum "$dest/$name" | cut -d' ' -f1)
	if [ "$got" = "$want" ]; then
		echo "ok   $name"
	else
		echo "FAIL $name: sha256 $got, expected $want" >&2
		bad=1
	fi
done
exit $bad
