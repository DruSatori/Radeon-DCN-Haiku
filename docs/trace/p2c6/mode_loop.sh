#!/bin/sh
# P2c.6 (b) mode_loop.sh [CYCLES] [HOLD]: CYCLES (default 50) x 4 modes via screenmode -q with
# app_server's hardware cursor on (settings hw_cursor true), HOLD s (default 3) each. After each
# switch: the set-mode and verify lines, then cursor stats; stops at the first non-zero rc,
# verify FAIL, refused, DMUB, lost, frozen or CONTROL enable 0 (no typing during the loop:
# app_server hides the cursor while typing). WATCH gates before cycles 1 and 41: the script waits
# for touch $OUT/go (GATE_MAX s, default 600, then it goes on). Ends on native 1920x1080.
# ~ CYCLES x 4 x (HOLD + 1.5) s: 50 x 4 x 4.5 s = about 15 min plus the waits
. "$(dirname "$0")/common.sh"
C=${1:-50}; H=${2:-3}
gate() {
	rm -f "$OUT/go"; say "WATCH: $1 -- waiting for touch $OUT/go"
	n=0; while [ ! -f "$OUT/go" ] && [ $n -lt ${GATE_MAX:-600} ]; do sleep 1; n=$((n + 1)); done
	say "WATCH: $1 -- starting"
}
L00=$(lines)
cstats "loop start"
[ "$(cs owner)" = accelerant ] || { say "STOP: owner $(cs owner), not accelerant (hw_cursor true?)"; exit 1; }
why=$(cs_bad) && { say "STOP before cycle 1: $why"; exit 1; }
state "loop start"
c=1
while [ $c -le $C ]; do
	[ $c -eq 1 ] && gate "cycles 1-10 (user watches)"
	[ $c -eq 11 ] && say "WATCH END: cycles 1-10 done; 11-40 unwatched"
	[ $c -eq 41 ] && gate "cycles 41-50 (user watches)"
	for mode in "1920 1080 32 60" "1280 720 32 60" "1024 768 32 60" "1680 1050 32 60"; do
		L0=$(lines)
		screenmode -q $mode; rc=$?
		sleep $H
		v=$(since $L0 | grep -a 'verify: head 0' | grep -o '\(PASS\|FAIL\)$' | tr '\n' ' ')
		s=$(since $L0 | grep -a 'set-mode' | sed 's/.*set-mode: head 0 //' | tr '\n' ';')
		cstats "cycle $c $mode" > /dev/null
		why=$(cs_bad) || why=
		[ "$(csen)" = 1 ] || why="${why:+$why, }CONTROL enable $(csen)"
		echo "$(ts) cycle $c $mode rc=$rc verify [$v] $s cursor: moves $(cs moves) refused $(cs refused) enable $(csen) $(grep -o 'p99 [0-9]* max [0-9]*' "$OUT/cs.txt")" >> "$OUT/loop.log"
		if [ $rc -ne 0 ] || echo "$v" | grep -q FAIL || [ -n "$why" ]; then
			say "STOP cycle $c $mode rc=$rc verify [$v] $s $why"; since $L00 > "$OUT/loop.syslog"; exit 1
		fi
	done
	[ $((c % 10)) -eq 0 ] && { say "cycle $c done"; state "after cycle $c"; }
	c=$((c + 1))
done
say "WATCH END: cycles 41-50 done"
screenmode -q 1920 1080 32 60; sleep 3
cstats "loop end"
state "loop end"
since $L00 > "$OUT/loop.syslog"
F="$OUT/loop.syslog"
say "summary: switches $(grep -ac 'set-mode' $F), errors $(grep -a 'set-mode' $F | grep -avc 'No error'), verify FAIL $(grep -a 'verify: head 0' $F | grep -c 'FAIL$'), DMUB REFUSED $(grep -ac 'dmub gate.*REFUSED' $F), refused-write lines $(grep -a 'refused [1-9]' $F | wc -l), poller not ok $(grep -a 'retrace poller: t+' $F | grep -avc ': ok$')"
