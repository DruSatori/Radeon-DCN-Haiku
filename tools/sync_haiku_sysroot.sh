#!/bin/sh
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
#
# sync_haiku_sysroot.sh HOST DEST
# Copies what the cross build needs from a Haiku box, read-only on the box
# (scp only: nothing is written, unpacked or built there):
#   DEST/headers/{config,os,posix,private}   ~9 MB
#   DEST/lib/_KERNEL_, DEST/lib/haiku_version_glue.o, DEST/lib/libroot.so (accelerant)
#   DEST/etc/makefile-engine, DEST/VERSION (uname -a)
# Run it from a machine whose ssh config knows HOST (the dev PC's Git Bash).
set -eu
[ $# -eq 2 ] || { echo "usage: $0 HOST DEST" >&2; exit 2; }
HOST=$1
DEST=$2
D=/boot/system/develop

mkdir -p "$DEST/headers" "$DEST/lib" "$DEST/etc"
for h in config os posix private; do
	scp -q -r "$HOST:$D/headers/$h" "$DEST/headers/"
done
scp -q "$HOST:$D/lib/_KERNEL_" "$HOST:$D/lib/haiku_version_glue.o" "$HOST:$D/lib/libroot.so" 	"$DEST/lib/"
scp -q "$HOST:$D/etc/makefile-engine" "$DEST/etc/"
ssh "$HOST" 'uname -a' > "$DEST/VERSION"
cat "$DEST/VERSION"
du -sk "$DEST/headers" "$DEST/lib"
