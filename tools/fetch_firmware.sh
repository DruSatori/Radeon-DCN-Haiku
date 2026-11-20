#!/bin/sh
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
#
# fetch_firmware.sh DESTDIR [REF]
# Downloads the Phoenix PSP/DMUB firmware and LICENSE.amdgpu from the
# linux-firmware GitLab mirror into DESTDIR (blobs into DESTDIR/amdgpu/) and
# checks each blob's size. REF is a linux-firmware branch, tag or commit
# (default: main). The blobs are not MIT; they ship only in radeon_dcn_firmware.

set -e
[ $# -ge 1 ] || { echo "usage: $0 DESTDIR [REF]" >&2; exit 2; }
dest=$1
ref=${2:-main}
url="https://gitlab.com/kernel-firmware/linux-firmware/-/raw/$ref"

mkdir -p "$dest/amdgpu"
curl -fsSL -o "$dest/LICENSE.amdgpu" "$url/LICENSE.amdgpu"

bad=0
# shortcut: size check only; pin REF to a commit and add sha256 before packaging
for entry in psp_13_0_4_toc.bin:2560 psp_13_0_4_ta.bin:254976 \
		dcn_3_1_4_dmcub.bin:350624; do
	name=${entry%%:*}
	want=${entry##*:}
	curl -fsSL -o "$dest/amdgpu/$name" "$url/amdgpu/$name"
	got=$(wc -c < "$dest/amdgpu/$name" | tr -d ' ')
	if [ "$got" = "$want" ]; then
		echo "ok   amdgpu/$name ($got bytes)"
	else
		echo "FAIL amdgpu/$name: $got bytes, expected $want" >&2
		bad=1
	fi
done
exit $bad
