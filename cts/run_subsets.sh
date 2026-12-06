#!/bin/sh
# Copyright 2026 Druware. Distributed under the terms of the MIT License.
#
# run_subsets.sh <deqp-vk> <results-dir> <timeout_s> list.txt...
# Runs each case list through run_deqp.py into <results-dir>/<list name>/, and keeps beside it the
# kernel's side: the syslog lines the run added (syslog.txt) and the gpu3d report before and after
# (gpu3d-before.txt, gpu3d-after.txt; the driver's dev command, radeon_dcn 0.3.0).
exe=$1
res=$2
to=$3
shift 3
here=$(cd "$(dirname "$0")" && pwd)
gpu3d() { echo -n gpu3d > /dev/misc/radeon_dcn && grep "^gpu3d: \(clients\|engine\)" /dev/misc/radeon_dcn | tail -3; }
for l in "$@"; do
	n=$(basename "$l" .txt)
	d=$res/$n
	mkdir -p "$d"
	sync
	s=$(wc -l < /var/log/syslog)
	gpu3d > "$d/gpu3d-before.txt"
	t0=$(date +%s)
	python3 "$here/run_deqp.py" "$exe" "$l" "$d" "$to" > "$d/summary.txt" 2>&1
	t1=$(date +%s)
	sleep 2
	gpu3d > "$d/gpu3d-after.txt"
	tail -n +$((s + 1)) /var/log/syslog > "$d/syslog.txt"
	echo "$(date +%T) $n: $((t1 - t0)) s | $(tail -1 "$d/summary.txt") | syslog +$(wc -l < "$d/syslog.txt")" | tee -a "$res/progress.txt"
done
