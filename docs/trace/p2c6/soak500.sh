#!/bin/sh
# P2c.6 (a2) soak500.sh [MINUTES] (default 30): cursor-test at 500 moves/s in runs of up to 600 s
# on a settings "hw_cursor dev" boot (no accelerant cursor hooks: app_server draws its software
# cursor and the kernel test arrow moves on its own). cursor-test is refused while the
# accelerant owns the cursor, so this cannot share the hw_cursor true boot. Each run's summary
# lines (p50/p90/p99/max, budget, refused, underflow, allocations, verify) go to run.log; stops
# at the first run that does not end "PASS". ~MINUTES + 1 min
. "$(dirname "$0")/common.sh"
M=${1:-30}
L0=$(lines)
say "=== P2c.6 soak500, cursor-test 500 Hz, $M min; screen: $(screenmode)"
cstats "start"
[ "$(cs owner)" = none ] || { say "STOP: owner $(cs owner) (needs hw_cursor dev)"; exit 1; }
state "start"
left=$((M * 60))
r=0
while [ $left -gt 0 ]; do
	s=$((left < 600 ? left : 600)); left=$((left - s)); r=$((r + 1))
	l0=$(lines)
	echo "cursor-test 500 $s" > $D || { say "STOP run $r: cursor-test refused"; exit 1; }
	n=0
	while ! since $l0 | grep -aq "cursor-test 500 Hz: refused" && [ $n -lt $((s + 30)) ]; do
		sleep 5; n=$((n + 5))
	done
	since $l0 | grep -a "cursor-test" | sed "s/^.*radeon_dcn: /  [run $r] /" | tee -a "$OUT/run.log"
	since $l0 | grep -a "cursor-test 500 Hz: refused" | grep -q ": PASS$" \
		|| { say "STOP run $r: no PASS"; since $L0 > "$OUT/soak500.syslog"; exit 1; }
done
cstats "end"
state "end"
since $L0 > "$OUT/soak500.syslog"
F="$OUT/soak500.syslog"
say "summary: runs $r, budget met $(grep -ac 'budget p99 <= 200 us and max <= 2000 us: met' $F) (runs + the end stats line), poller not ok $(grep -a 'retrace poller: t+' $F | grep -avc ': ok$'), KDL/PANIC $(grep -aci 'panic\|kernel debugger' $F)"
say "soak500 done"
