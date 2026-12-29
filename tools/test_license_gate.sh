#!/bin/sh
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
#
# test_license_gate.sh [GATE]
# Self-test of tools/license_gate.sh (or GATE) on small files in a temp dir.

gate=${1:-$(dirname "$0")/license_gate.sh}
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
fail=0
G=GP	# keeps the licence name out of this file, which the gate scans too
mit='Distributed under the terms of the MIT License.'

# want pass|fail NAME [GATE OPTION...]: run the gate on $t/d/NAME, with a good
# file beside it so that an extension the gate skips is noticed
want() {
	w=$1 name=$2
	shift 2
	echo "/* $mit */" > "$t/d/good.c"
	if out=$(sh "$gate" "$@" "$t/d" 2>&1); then got=pass; else got=fail; fi
	# a failure must be about this file
	case "$got $out" in fail*"FAIL $t/d/$name:"*|pass*) ;; *) got=error ;; esac
	if [ $got = "$w" ]; then
		echo "PASS $label"
	else
		echo "FAIL $label: want $w, got $got: $out"
		fail=1
	fi
	rm -f "$t"/d/*
}
mkdir "$t/d"

for e in c h cc cpp hpp S s asm inc py sh; do
	label="GNU-only .$e"
	echo "# SPDX-License-Identifier: ${G}L-2.0" > "$t/d/x.$e"
	want fail "x.$e"
done

label="MIT text and wrapped GNU text"
printf '/*\n * %s\n * Or under the GNU General\n * Public License.\n */\n' "$mit" > "$t/d/x.c"
want fail x.c
label="MIT SPDX and GNU short name"
printf '// SPDX-License-Identifier: MIT\n/* parts are %sLv2 */\n' "$G" > "$t/d/x.c"
want fail x.c
label="dual SPDX"
echo "/* SPDX-License-Identifier: ${G}L-2.0 OR MIT */" > "$t/d/x.c"
want pass x.c
label="plain MIT"
echo "# $mit" > "$t/d/x.py"
want pass x.py
label="EXPORT_SYMBOL and MODULE_LICENSE names"
printf '/* %s */\nEXPORT_SYMBOL_%sL(f);\nMODULE_LICENSE("%sL and additional rights");\n' "$mit" "$G" "$G" > "$t/d/x.c"
want pass x.c
label="no notice"
echo 'int x;' > "$t/d/x.c"
want fail x.c

label="allowlisted notice"
echo '/* some permissive notice */' > "$t/d/x.h"
sum=$( (sha256sum "$t/d/x.h" 2> /dev/null || shasum -a 256 "$t/d/x.h") | cut -d' ' -f1)
echo "$t/d/x.h $sum id reason" > "$t/allow"
want pass x.h --allow "$t/allow"
label="changed allowlisted notice"
echo '/* some changed notice */' > "$t/d/x.h"
want fail x.h --allow "$t/allow"

label="missing directory"
echo "/* $mit */" > "$t/d/good.c"
if sh "$gate" "$t/d" "$t/none" > /dev/null 2>&1; then
	echo "FAIL $label: want fail, got pass"
	fail=1
else
	echo "PASS $label"
fi

[ $fail -eq 0 ] && echo "test_license_gate: ALL PASS" || echo "test_license_gate: FAILURES"
exit $fail
