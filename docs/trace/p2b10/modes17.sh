#!/bin/sh
# P2b.10: every listed mode once through screenmode -q (the accelerant SET path), HOLD s
# (default 10) each; ends on native, saved. Stops at the first non-zero rc or verify FAIL.
# ~ 18 x (HOLD + 1) s: about 3.5 min
. "$(dirname "$0")/common.sh"
H=${1:-10}
L00=$(lines); state "modes17 start"
for mode in "640 480 32 59.94" "720 480 32 59.94" "720 576 32 50" "800 600 32 56.5" "800 600 32 60.3" \
	"800 600 32 72.2" "1024 768 32 60" "1024 768 32 70.1" "1280 720 32 50" "1280 720 32 60" \
	"1280 800 32 60" "1280 1024 32 60" "1440 900 32 60" "1600 900 32 60" "1680 1050 32 60" \
	"1920 1080 32 50" "1920 1080 32 60"; do
	L0=$(lines)
	screenmode -q $mode; rc=$?
	sleep $H
	v=$(since $L0 | grep 'verify: head 0' | grep -o '\(PASS\|FAIL\)$' | tr '\n' ' ')
	s=$(since $L0 | grep 'set-mode' | sed 's/.*set-mode: head 0 //' | tr '\n' ';')
	w=$(since $L0 | grep 'register writes attempted' | awk '{print $4"/"$10}' | tr '\n' ' ')
	u=$(since $L0 | grep -o 'underflow after plane + [0-9] frames: optc [0-9] hubp [0-9]' | sed 's/.*: //' | tr '\n' ' ')
	dk=$(since $L0 | grep -o '\(OTG0\|DIG BE_EN\) on at [0-9]* us after [0-9]* us' | sed 's/ on at [0-9]* us after/:/' | tr '\n' ' ')
	dm="$(since $L0 | grep -c 'dmub gate.*allowed')/$(since $L0 | grep -c 'dmub gate.*REFUSED')"
	say "$mode rc=$rc now [$(screenmode)] set [$s] verify [$v] writes/refused [$w] DMUB $dm uf [$u] dark [$dk]"
	if [ $rc -ne 0 ] || echo "$v" | grep -q FAIL; then say "STOP at $mode"; break; fi
done
state "modes17 end"
since $L00 > "$OUT/modes17.syslog"
