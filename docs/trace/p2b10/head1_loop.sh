#!/bin/sh
# P2b.10 (c) head1_loop.sh [CYCLES] [ON]: the P2b.5 head-1 loop (8h.5) under load: per cycle
# "modeset 1 1280x720@60 60" (60 s dead-man), ON s (default 10) lit, explicit "stream-off 1";
# report kept per cycle; stops at the first failure. CYCLES default 50: about 50 x 11.5 s
# = 10 min. Needs the Kiwi on link 1 (HPD1 sense 1) and the desktop up on head 0.
. "$(dirname "$0")/common.sh"
C=${1:-50}; ON=${2:-10}
L00=$(lines); state "head1 start"; load_on
c=1
while [ $c -le $C ]; do
	echo clear > $D; echo "modeset 1 1280x720@60 60" > $D; rc=$?
	sleep $ON
	echo "stream-off 1" > $D; rc2=$?
	cat $D > "$OUT/head1_$c.txt"
	v=$(grep '^verify: head 1' "$OUT/head1_$c.txt" | grep -o '\(PASS\|FAIL\)$' | tr '\n' ' ')
	a=$(grep 'live allocations' "$OUT/head1_$c.txt" | sed 's/.*live allocations/alloc/' | tr '\n' ';')
	d=$(grep 'lit snapshot differs' "$OUT/head1_$c.txt" | grep -o 'lit snapshot differs [0-9]*' | sort -u | tr '\n' ' ')
	echo "$(ts) cycle $c on rc=$rc off rc=$rc2 verify [$v] $d $a" >> "$OUT/head1.log"
	if [ $rc -ne 0 ] || [ $rc2 -ne 0 ] || echo "$v" | grep -q FAIL; then
		say "STOP head1 cycle $c rc=$rc/$rc2 verify [$v]"; break
	fi
	c=$((c + 1))
done
load_off
state "head1 end"
since $L00 > "$OUT/head1.syslog"
say "head1 summary: cycles $((c - 1)) of $C, DMUB REFUSED $(grep -c 'dmub gate.*REFUSED' $OUT/head1.syslog), refused-write lines $(grep 'refused [1-9]' $OUT/head1.syslog | wc -l)"
