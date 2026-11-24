#!/bin/sh
# P2b.10 (b) mode_loop.sh [CYCLES] [HOLD]: CYCLES (default 50) x 4 modes via screenmode -q,
# HOLD s (default 3) each; WATCH markers before cycles 1-10 and 41-50: the script waits for
# $OUT/go (touch it) before cycle 1 and before cycle 41 (10 min max, then it goes on);
# a state line every 10 cycles; stops at the first non-zero rc or verify FAIL. Ends on native.
# ~ CYCLES x 4 x (HOLD + 0.5) s: 50 x 4 x 3.5 s = about 12 min plus the waits
. "$(dirname "$0")/common.sh"
C=${1:-50}; H=${2:-3}
gate() {
	rm -f "$OUT/go"; say "WATCH: $1 -- waiting for touch $OUT/go"
	n=0; while [ ! -f "$OUT/go" ] && [ $n -lt ${GATE_MAX:-600} ]; do sleep 1; n=$((n + 1)); done
	say "WATCH: $1 -- starting"
}
L00=$(lines); state "loop start"
c=1
while [ $c -le $C ]; do
	[ $c -eq 1 ] && gate "cycles 1-10 (user watches)"
	[ $c -eq 11 ] && say "WATCH END: cycles 1-10 done; 11-40 unwatched"
	[ $c -eq 41 ] && gate "cycles 41-50 (user watches)"
	for mode in "1920 1080 32 60" "1280 720 32 60" "1024 768 32 60" "1680 1050 32 60"; do
		L0=$(lines)
		screenmode -q $mode; rc=$?
		sleep $H
		v=$(since $L0 | grep 'verify: head 0' | grep -o '\(PASS\|FAIL\)$' | tr '\n' ' ')
		s=$(since $L0 | grep 'set-mode' | sed 's/.*set-mode: head 0 //' | tr '\n' ';')
		echo "$(ts) cycle $c $mode rc=$rc verify [$v] $s" >> "$OUT/loop.log"
		if [ $rc -ne 0 ] || echo "$v" | grep -q FAIL; then
			say "STOP cycle $c $mode rc=$rc verify [$v] $s"; since $L00 > "$OUT/loop.syslog"; exit 1
		fi
	done
	[ $((c % 10)) -eq 0 ] && { say "cycle $c done"; state "after cycle $c"; }
	c=$((c + 1))
done
say "WATCH END: cycles 41-50 done"
screenmode -q 1920 1080 32 60; sleep 3
state "loop end"
since $L00 > "$OUT/loop.syslog"
F="$OUT/loop.syslog"
say "summary: switches $(grep -c 'set-mode' $F), errors $(grep 'set-mode' $F | grep -vc 'No error'), verify FAIL $(grep 'verify: head 0' $F | grep -c 'FAIL$'), DMUB REFUSED $(grep -c 'dmub gate.*REFUSED' $F), refused-write lines $(grep 'refused [1-9]' $F | wc -l), nonzero underflow $(grep 'underflow after plane' $F | grep -c 'optc [1-9]\|hubp [1-9]')"
