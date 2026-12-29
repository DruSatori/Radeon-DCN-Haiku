#!/bin/sh
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
#
# license_gate.sh [--allow LIST] FILE|DIR...
# Fails (exit 1) listing every source file (extensions: sources() below) that
# lacks an MIT grant (MIT text or SPDX "MIT" / "GPL-2.0 OR MIT"), carries a
# proprietary licence agreement, has an SPDX identifier without an MIT option,
# or names the GNU licence anywhere without an "OR MIT" SPDX identifier.
# A FILE|DIR that is missing or holds no source file is a failure too.
# --allow LIST (tools/license-allow.txt): "path sha256 id reason" lines for
# permissive non-MIT notices that must travel with the file (plan P1c 2.2).
# A listed file passes only if the sha256 of its first comment block still
# matches, so a rebase that changes the notice fails loudly. No wildcards.
# This script passes its own check: the patterns below use [G]PL and the like
# so that they do not match themselves.

allow=""
if [ "${1:-}" = "--allow" ]; then
	allow=$2
	shift 2
	[ -r "$allow" ] || { echo "license_gate: cannot read $allow" >&2; exit 2; }
fi
[ $# -gt 0 ] || { echo "usage: $0 [--allow LIST] FILE|DIR..." >&2; exit 2; }

sources() {
	find "$@" -type f \( -name '*.c' -o -name '*.h' -o -name '*.cc' -o -name '*.cpp' \
		-o -name '*.hpp' -o -name '*.S' -o -name '*.s' -o -name '*.asm' -o -name '*.inc' \
		-o -name '*.py' -o -name '*.sh' \)
}

if command -v sha256sum > /dev/null; then
	sha256() { sha256sum; }
else
	sha256() { shasum -a 256; }
fi

# sha256 of the first /* ... */ block
notice_hash() {
	LC_ALL=C awk '/\/\*/ { f = 1 } f { print } f && /\*\// { exit }' "$1" | sha256 | cut -d' ' -f1
}

# Does the text name the GNU licence? Lines are joined without comment marks (the
# name is often wrapped); the accepted dual forms and MODULE_LICENSE() are dropped.
# EXPORT_SYMBOL_GPL and other identifiers do not match.
names_gnu_licence() {
	LC_ALL=C tr -s '\n\r\t*#/;' '[ *]' < "$1" \
		| LC_ALL=C sed -E 's/MODULE_LICENSE *\([^)]*\)//g; s/[G]PL-2\.0(-only)? OR MIT//g; s/MIT OR [G]PL-2\.0//g' \
		| LC_ALL=C grep -qiE '(^|[^A-Za-z0-9_])[AL]?[G]PL(v?[0-9]|[^A-Za-z0-9_]|$)|(GNU|General) [P]ublic Licen[cs]e'
}

bad=0
allowed=0
checked=0
for a in "$@"; do
	[ -n "$(sources "$a")" ] || { echo "FAIL $a: missing, or no source files"; bad=$((bad + 1)); }
done
# shortcut: word-splits paths, so paths with spaces break; fine for source trees
files=$(sources "$@" | sort)
# one grep over everything, so that only a few files need names_gnu_licence
suspects=" $(echo "$files" | LC_ALL=C xargs grep -liE '[G]PL|Public' /dev/null | tr '\n' ' ')"
for f in $files; do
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
	spdx=$(LC_ALL=C sed -n -e '\|^[[:space:]/*#;]*SPDX-License-Identifier:[[:space:]]*|{' \
		-e 's|||; s/\*.*//; s/[[:space:]]*$//; p; q' -e '}' -e 60q "$f")
	reason=""
	dual=""
	if grep -qi 'Software [L]icense Agreement' "$f"; then
		reason="proprietary licence agreement"
	elif [ -n "$spdx" ]; then
		case "$spdx" in
			MIT) ;;
			"GPL-2.0 OR MIT"|"GPL-2.0-only OR MIT"|"MIT OR GPL-2.0"|"(GPL-2.0 OR MIT)") dual=1 ;;
			*) reason="SPDX without an MIT option: $spdx" ;;
		esac
	elif ! head -n 60 "$f" | grep -qiE \
			'Permission is hereby granted, free of charge|under the terms of the MIT License'; then
		reason="no MIT licence text or SPDX identifier"
	fi
	if [ -z "$reason$dual" ]; then
		case "$suspects" in
			*" $f "*) names_gnu_licence "$f" && reason="names the GNU licence without an OR MIT SPDX identifier" ;;
		esac
	fi
	if [ -n "$reason" ]; then
		echo "FAIL $f: $reason"
		bad=$((bad + 1))
	fi
done

echo "license_gate: $checked file(s) checked, $allowed allowlisted, $bad offender(s)"
[ "$bad" -eq 0 ]
