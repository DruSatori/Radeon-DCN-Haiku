#!/bin/sh
# P2b.10 (a) soak.sh [MINUTES] (default 30): MINUTES on 1280x720@60, then MINUTES on native
# 1920x1080@60, both under load; a state line every 5 min; at the end a summary of the poller
# windows (t+N lines), underflow, refused writes and DMUB, set-mode results. ~2 x MINUTES + 1 min
. "$(dirname "$0")/common.sh"
M=${1:-30}
for mode in "1280 720 32 60" "1920 1080 32 60"; do
	L0=$(lines)
	tag=$(echo $mode | awk '{print $1"x"$2"@"$4}')
	say "=== soak $tag for $M min"
	screenmode -q $mode; say "screenmode rc=$? now: $(screenmode)"
	sleep 3
	state "$tag start"
	load_on
	i=0
	while [ $i -lt $M ]; do
		sleep 60; i=$((i + 1))
		[ $((i % 5)) -eq 0 ] && state "$tag t+${i}min"
	done
	load_off
	sleep 2
	state "$tag end"
	since $L0 > "$OUT/soak_$tag.syslog"
	F="$OUT/soak_$tag.syslog"
	say "summary $tag: set-mode: $(grep 'set-mode' $F | sed 's/.*set-mode: head 0 //' | tr '\n' ';')"
	say "  verify: $(grep 'verify: head 0' $F | grep -o '\(PASS\|FAIL\)$' | tr '\n' ' ')"
	say "  poller windows: $(grep -c 'retrace poller: t+' $F), not ok: $(grep 'retrace poller: t+' $F | grep -vc ': ok$')"
	say "  period mean ns min/max: $(grep -o 'period mean [0-9]*' $F | awk '{print $3}' | sort -n | sed -n '1p;$p' | tr '\n' ' ')"
	say "  underflow lines nonzero: $(grep -i 'underflow' $F | grep -c 'OTG [1-9]\|HUBP [1-9]\|optc [1-9]\|hubp [1-9]')"
	say "  refused writes lines: $(grep 'refused [1-9]' $F | wc -l), DMUB REFUSED: $(grep -c 'dmub gate.*REFUSED' $F), KDL/PANIC: $(grep -ci 'panic\|kernel debugger' $F)"
done
say "soak done; box on native 1920x1080@60 (saved)"
