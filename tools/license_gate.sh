#!/bin/sh
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
#
# license_gate.sh [--allow LIST] FILE|DIR...
# Fails (exit 1) listing every .c/.h that lacks an MIT grant (MIT text or
# SPDX "MIT" / "GPL-2.0 OR MIT"), carries a "Software License Agreement",
# or has a GPL-only SPDX identifier.
# --allow LIST (tools/license-allow.txt): "path sha256 id reason" lines for
# permissive non-MIT notices that must travel with the file (plan P1c 2.2).
# A listed file passes only if the sha256 of its first comment block still
# matches, so a rebase that changes the notice fails loudly. No wildcards.

allow=""
if [ "${1:-}" = "--allow" ]; then
	allow=$2
	shift 2
	[ -r "$allow" ] || { echo "license_gate: cannot read $allow" >&2; exit 2; }
fi
[ $# -gt 0 ] || { echo "usage: $0 [--allow LIST] FILE|DIR..." >&2; exit 2; }

# sha256 of the first /* ... */ block
notice_hash() {
	LC_ALL=C awk '/\/\*/ { f = 1 } f { print } f && /\*\// { exit }' "$1" | sha256sum | cut -d' ' -f1
}
allowed=0

bad=0
checked=0
# shortcut: word-splits paths, so paths with spaces break; fine for source trees
for f in $(find "$@" -type f \( -name '*.c' -o -name '*.h' \) | sort); do
	checked=$((checked + 1))
	if [ -n "$allow" ]; then
		entry=$(awk -v p="${f#./}" '$1 == p { print $2, $3; exit }' "$allow")
		if [ -n "$entry" ]; then
			if [ "$(notice_hash "$f")" = "${entry%% *}" ]; then
				echo "ALLOW $f: ${entry#* }"
				allowed=$((allowed + 1))
				continue
			fi
			echo "FAIL $f: listed in $allow but its notice changed"
			bad=$((bad + 1))
			continue
		fi
	fi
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

echo "license_gate: $checked file(s) checked, $allowed allowlisted, $bad offender(s)"
[ "$checked" -gt 0 ] || { echo "license_gate: no .c/.h files found" >&2; exit 1; }
[ "$bad" -eq 0 ]
