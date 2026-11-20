#!/bin/sh
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
#
# license_gate.sh FILE|DIR...
# Fails (exit 1) listing every .c/.h that lacks an MIT grant (MIT text or
# SPDX "MIT" / "GPL-2.0 OR MIT"), carries a "Software License Agreement",
# or has a GPL-only SPDX identifier.

[ $# -gt 0 ] || { echo "usage: $0 FILE|DIR..." >&2; exit 2; }

bad=0
checked=0
# shortcut: word-splits paths, so paths with spaces break; fine for source trees
for f in $(find "$@" -type f \( -name '*.c' -o -name '*.h' \) | sort); do
	checked=$((checked + 1))
	spdx=$(head -n 60 "$f" | sed -n 's/.*SPDX-License-Identifier:[[:space:]]*\([^*]*\).*/\1/p' | head -n 1 | sed 's/[[:space:]]*$//')
	reason=""
	if grep -qi 'Software License Agreement' "$f"; then
		reason="proprietary 'Software License Agreement'"
	elif [ -n "$spdx" ]; then
		case "$spdx" in
			MIT|"GPL-2.0 OR MIT"|"GPL-2.0-only OR MIT"|"MIT OR GPL-2.0"|"(GPL-2.0 OR MIT)") ;;
			*GPL*) reason="GPL-only SPDX: $spdx" ;;
			*) reason="non-MIT SPDX: $spdx" ;;
		esac
	elif ! head -n 60 "$f" | grep -qiE \
			'Permission is hereby granted, free of charge|under the terms of the MIT License'; then
		reason="no MIT licence text or SPDX identifier"
	fi
	if [ -n "$reason" ]; then
		echo "FAIL $f: $reason"
		bad=$((bad + 1))
	fi
done

echo "license_gate: $checked file(s) checked, $bad offender(s)"
[ "$checked" -gt 0 ] || { echo "license_gate: no .c/.h files found" >&2; exit 1; }
[ "$bad" -eq 0 ]
