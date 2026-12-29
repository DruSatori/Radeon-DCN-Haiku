#!/bin/sh
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
#
# make_patchset.sh TARBALL OUT
# Writes the whole Haiku series (patches/ plus files/ as one commit, apply.sh's tree) as one
# git format-patch stream, the form of a HaikuPorts / RenkuOSPorts mesa-<version>.patchset.

set -e
[ $# -eq 2 ] || { echo "usage: $0 TARBALL OUT" >&2; exit 2; }
here=$(cd "$(dirname "$0")" && pwd)
out=$(cd "$(dirname "$2")" && pwd)/$(basename "$2")
. "$here/PINS"
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
sh "$here/apply.sh" "$1" "$t/mesa" >/dev/null
git -C "$t/mesa" format-patch -q --stdout "mesa-$MESA_VERSION"..HEAD > "$out"
echo "$out: $(grep -c '^From [0-9a-f]\{40\} ' "$out") patches"
