#!/bin/sh
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
#
# fetch_firmware.sh DESTDIR [REF]
# Downloads the Phoenix PSP/DMUB firmware, the GC 11.0.1 / SDMA 6.0.1 firmware
# for the 3D bring-up (setting gfx_bringup), and LICENSE.amdgpu from the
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
	amdgpu/dcn_3_1_4_dmcub.bin:amdgpu/dcn_3_1_4_dmcub.bin:454d3eb73045d0a46f9014c42c76df9e65ae9e5da45b8c331584443fe49a8516 \
	amdgpu/gc_11_0_1_pfp.bin:amdgpu/gc_11_0_1_pfp.bin:449c72cae1c57838185197ad4003aeee7ccbdba892a28bb2624d9e85f57a2df1 \
	amdgpu/gc_11_0_1_me.bin:amdgpu/gc_11_0_1_me.bin:62c5e749ad848941e5d8b85f66eeb2b969ee82919724dfd94dbf6e354be8befc \
	amdgpu/gc_11_0_1_mec.bin:amdgpu/gc_11_0_1_mec.bin:b0a4006b3934adc1d7996e6d901206dea37203b4839debe4a5ed4e393a615cbb \
	amdgpu/gc_11_0_1_rlc.bin:amdgpu/gc_11_0_1_rlc.bin:5f07dc1f0a75ecd9cb56d805ea869184a50ed9e43d811ebf833b8906534650ef \
	amdgpu/gc_11_0_1_imu.bin:amdgpu/gc_11_0_1_imu.bin:ac71f4eec713fc35b4a1fe27531e3eb04edd81eeac2cef64df01ac50d8510805 \
	amdgpu/gc_11_0_1_mes_2.bin:amdgpu/gc_11_0_1_mes_2.bin:962f56c7e661479e3cabf89c1fcd6344f10cfa8b8d1f672fc445bb21414c1392 \
	amdgpu/gc_11_0_1_mes1.bin:amdgpu/gc_11_0_1_mes1.bin:3a8b60ea88b7adbbc71da0ddee0370d5d65c1d66186fd4f4ba9d16a854b24db8 \
	amdgpu/gc_11_0_1_mes.bin:amdgpu/gc_11_0_1_mes.bin:4844bb3873ba1c141aa4f1374ab7ceca0c832f769e58efae82e25380bebfd5b9 \
	amdgpu/sdma_6_0_1.bin:amdgpu/sdma_6_0_1.bin:708c2c2c45262c98ebe8e34e32c3f1ce8eb5b007bab560c9ea9b576a8e4d6768; do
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
