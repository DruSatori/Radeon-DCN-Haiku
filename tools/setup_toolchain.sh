#!/bin/sh
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
#
# setup_toolchain.sh [PREFIX]
# Installs the x86_64 cross compiler (Ubuntu gcc 13.3, the same version as the
# Haiku box's gcc) and meson into PREFIX (default ~/xtools) without root:
# `apt-get download` the .debs, `dpkg -x` them into PREFIX, meson in a venv.
# Sources: the Ubuntu archive (apt) and PyPI (pip) only.
# Host: Ubuntu 24.04 (tested on arm64 under WSL). The host-side shared
# libraries gcc needs (libisl23 libmpc3 libmpfr6 libgmp10 libzstd1 libjansson4
# libsframe1 binutils-common) must already be installed; the native gcc-13 and
# binutils packages pull them in, and the script checks for them.
set -eu

PREFIX=${1:-$HOME/xtools}
PKGS="gcc-13-x86-64-linux-gnu cpp-13-x86-64-linux-gnu gcc-13-x86-64-linux-gnu-base
binutils-x86-64-linux-gnu libgcc-13-dev-amd64-cross"
HOSTLIBS="libisl23 libmpc3 libmpfr6 libgmp10 libzstd1 libjansson4 libsframe1 binutils-common"
MESON_VERSION=1.5.2

for p in $HOSTLIBS; do
	dpkg -s "$p" >/dev/null 2>&1 || { echo "missing host package $p (apt install $p)" >&2; exit 1; }
done

mkdir -p "$PREFIX/debs"
cd "$PREFIX/debs"
# shellcheck disable=SC2086
apt-get download $PKGS
for d in *.deb; do
	dpkg -x "$d" "$PREFIX"
done
ls -1 *.deb > "$PREFIX/PACKAGES.txt"

# gcc finds cc1/as/ld relative to its own bin dir; binutils' private
# libbfd/libopcodes (host arch dir) need LD_LIBRARY_PATH. Source env.sh.
LIBDIR=$(dirname "$(find "$PREFIX/usr/lib" -name 'libbfd-*-amd64.so' | head -n 1)")
cat > "$PREFIX/env.sh" <<EOF
export PATH="$PREFIX/usr/bin:$PREFIX/venv/bin:\$PATH"
export LD_LIBRARY_PATH="$LIBDIR\${LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH}"
EOF
. "$PREFIX/env.sh"
echo 'int f(int a) { return a * 3; }' > "$PREFIX/t.c"
x86_64-linux-gnu-gcc-13 -c -O2 "$PREFIX/t.c" -o "$PREFIX/t.o"
x86_64-linux-gnu-readelf -h "$PREFIX/t.o" | grep -q 'X86-64' || { echo "cross gcc broken" >&2; exit 1; }
rm -f "$PREFIX/t.c" "$PREFIX/t.o"
x86_64-linux-gnu-gcc-13 --version | head -n 1

if [ ! -x "$PREFIX/venv/bin/meson" ]; then
	python3 -m venv "$PREFIX/venv"
	"$PREFIX/venv/bin/pip" install --quiet "meson==$MESON_VERSION"
fi
"$PREFIX/venv/bin/meson" --version
command -v ninja >/dev/null || echo "note: ninja not found (apt install ninja-build, or pip install ninja into $PREFIX/venv)" >&2
echo "toolchain ready in $PREFIX; use it with: . $PREFIX/env.sh"
