#!/bin/sh
# P2c.6 (a1) soak.sh [MINUTES] (default 30): the hardware cursor under app_server (settings
# hw_cursor true) while the user uses the mouse. Every 60 s: cursor stats (counters, per-move
# p50/p90/p99/max, registers) and the poller window lines since the last tick. WATCH markers at
# the start and at MINUTES-10. Stops at once on refused, DMUB, lost or frozen. At the end: the
# syslog slice in $OUT/soak.syslog and a summary. ~MINUTES + 1 min
. "$(dirname "$0")/common.sh"
M=${1:-30}
L0=$(lines)
say "=== P2c.6 soak, app_server hardware cursor, $M min; screen: $(screenmode)"
cstats "start"
[ "$(cs owner)" = accelerant ] || { say "STOP: owner $(cs owner), not accelerant (hw_cursor true?)"; exit 1; }
state "start"
say "WATCH: first 10 min (user watches and moves the mouse)"
i=0
lt=$(lines)
while [ $i -lt $M ]; do
	sleep 60; i=$((i + 1))
	[ $i -eq 10 ] && say "WATCH END: first 10 min; the user keeps using the mouse"
	[ $i -eq $((M - 10)) ] && [ $M -gt 20 ] && say "WATCH: last 10 min (user watches)"
	since $lt | grep -a "retrace poller: t+" | sed "s/^.*retrace poller: /  [t+${i}min] poller /" \
		| tee -a "$OUT/run.log"
	lt=$(lines)
	cstats "t+${i}min"
	why=$(cs_bad) && { say "STOP t+${i}min: $why"; since $L0 > "$OUT/soak.syslog"; exit 1; }
done
state "end"
since $L0 > "$OUT/soak.syslog"
F="$OUT/soak.syslog"
say "summary: poller windows $(grep -ac 'retrace poller: t+' $F), not ok $(grep -a 'retrace poller: t+' $F | grep -avc ': ok$'), underflow nonzero $(grep -a 'retrace poller: t+' $F | grep -ac 'OTG [1-9]\|HUBP [1-9]')"
say "  last: $(grep 'per move' "$OUT/cs.txt")"
say "  last: $(head -1 "$OUT/cs.txt")"
say "  refused-write lines $(grep -a 'refused [1-9]' $F | wc -l), DMUB REFUSED $(grep -ac 'dmub gate.*REFUSED' $F), KDL/PANIC $(grep -aci 'panic\|kernel debugger' $F)"
say "soak done"
