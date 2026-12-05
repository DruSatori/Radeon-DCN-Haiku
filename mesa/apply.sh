#!/bin/sh
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
#
# apply.sh TARBALL DESTDIR
# Builds the Haiku RADV Mesa tree from the pinned tarball (PINS): checks its sha256, unpacks it into
# DESTDIR (which must not exist), makes it a git repository (commit "Mesa <version> tarball", tag
# mesa-<version>), applies patches/*.patch in order with git am, then adds files/ and this repository's
# include/gpu3d.h and include/gpu3d_amdgpu.h (into src/amd/common/haiku/) as one more commit.
# The result is the working tree of docs/3D-MESA-BACKEND-PLAN.md section 4; make_patchset.sh turns it
# into one patchset.

set -e
[ $# -eq 2 ] || { echo "usage: $0 TARBALL DESTDIR" >&2; exit 2; }
tarball=$1 dest=$2
here=$(cd "$(dirname "$0")" && pwd)
. "$here/PINS"
[ ! -e "$dest" ] || { echo "apply.sh: $dest exists" >&2; exit 1; }

sum=$(sha256sum "$tarball" | cut -d' ' -f1)
[ "$sum" = "$MESA_SHA256" ] || { echo "apply.sh: $tarball sha256 $sum, want $MESA_SHA256" >&2; exit 1; }

mkdir -p "$dest"
tar -xJf "$tarball" -C "$dest" --strip-components=1
cd "$dest"
git init -q
git config user.name "radeon_dcn apply.sh"
git config user.email "apply@radeon-dcn.invalid"
git config core.autocrlf false
git add -A
git commit -qm "Mesa $MESA_VERSION tarball"
git tag "mesa-$MESA_VERSION"

for p in "$here"/patches/*.patch; do
	[ -e "$p" ] || continue
	git am -q --keep-cr "$p"
done

cp -R "$here/files/." .
cp "$here/../include/gpu3d.h" "$here/../include/gpu3d_amdgpu.h" src/amd/common/haiku/
git add -A
git commit -qm "amd: the Haiku ac_drm_* backend over the radeon_dcn gpu3d interface

New files only: src/amd/common/haiku/ (the backend, its shim headers, the ac_info_probe harness) and
gpu3d.h, gpu3d_amdgpu.h from the radeon_dcn repository."
git log --oneline "mesa-$MESA_VERSION"..HEAD
