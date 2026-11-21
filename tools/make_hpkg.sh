#!/bin/sh
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
#
# make_hpkg.sh BUILDDIR FWDIR [HOST]
# Builds radeon_dcn and radeon_dcn_firmware .hpkg with `package create` on
# HOST (default haiku780, plan P2a decision 9), leaves them in HOST:~ and
# copies them to BUILDDIR. BUILDDIR holds radeon_dcn and radeon_dcn.accelerant,
# FWDIR is the output of tools/fetch_firmware.sh. Run from the repo root.

set -e
[ $# -ge 2 ] || { echo "usage: $0 BUILDDIR FWDIR [HOST]" >&2; exit 2; }
b=$1 fw=$2 host=${3:-haiku780}
hpkg() { awk '$1=="name"{n=$2} $1=="version"{v=$2} $1=="architecture"{a=$2}
	END{print n "-" v "-" a ".hpkg"}' "$1"; }
drv=$(hpkg packaging/radeon_dcn.PackageInfo)
fwp=$(hpkg packaging/radeon_dcn_firmware.PackageInfo)

t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
d=$t/drv/add-ons
mkdir -p $d/kernel/drivers/bin $d/accelerants $t/drv/data/licenses/radeon_dcn \
	$t/fw/data/firmware/amdgpu "$t/fw/data/licenses"
cp "$b/radeon_dcn" $d/kernel/drivers/bin/
cp "$b/radeon_dcn.accelerant" $d/accelerants/
# MIT/HPND need the notices with binaries (plan P1c 2.2)
{
	cat LICENSE
	printf '\nThird-party code in this driver is under these notices:\n\n'
	grep -rhoE --include='*.[ch]' 'Copyright.*' upstream overlay shim src \
		backend include driver | grep -v Druware \
		| sed 's/[[:space:]]*\*\/.*//; s/[[:space:]]*$//' | sort -u
	printf '\nMIT notice (upstream/linux/drivers/gpu/drm/amd/display/dc/core/dc.c):\n'
	sed -n '3,19p' upstream/linux/drivers/gpu/drm/amd/display/dc/core/dc.c
	printf '\nHPND notice (upstream/linux/include/drm/display/drm_dp.h):\n'
	sed -n '2,20p' upstream/linux/include/drm/display/drm_dp.h
} > $t/drv/data/licenses/radeon_dcn/THIRD-PARTY-NOTICES
cp "$fw"/amdgpu/*.bin "$fw/LICENSE.amdgpu" $t/fw/data/firmware/amdgpu/
cp "$fw/LICENSE.amdgpu" "$t/fw/data/licenses/AMD (firmware)"
cp packaging/*.PackageInfo $t/

ssh "$host" 'rm -rf ~/hpkg-stage'
scp -rq "$t" "$host:hpkg-stage"
ssh "$host" "set -e; cd ~/hpkg-stage
	mkdir -p drv/add-ons/kernel/drivers/dev/graphics
	ln -s ../../bin/radeon_dcn drv/add-ons/kernel/drivers/dev/graphics/radeon_dcn
	chmod 755 drv/add-ons/kernel/drivers/bin/radeon_dcn drv/add-ons/accelerants/*
	rm -f ~/$drv ~/$fwp
	package create -q -C drv -i radeon_dcn.PackageInfo ~/$drv
	package create -q -C fw -i radeon_dcn_firmware.PackageInfo ~/$fwp
	cd; rm -rf ~/hpkg-stage; ls -l ~/$drv ~/$fwp"
scp -q "$host:$drv" "$host:$fwp" "$b/"
