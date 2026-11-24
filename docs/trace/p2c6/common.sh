# P2c.6 helpers, sourced by the scripts here (from docs/trace/p2b10/common.sh). Box: haiku780.
# Copy this directory to ~/p2c6 on the box; output goes to $OUT (default ~/p2c6/out).
D=/dev/misc/radeon_dcn
OUT=${OUT:-$HOME/p2c6/out}
mkdir -p "$OUT"
LOG=/var/log/syslog
ts() { date +%T; }
say() { echo "$(ts) $*" | tee -a "$OUT/run.log"; }
lines() { wc -l < $LOG; }
# the syslog lines since line $1
# shortcut: survives one rotation of the syslog (into syslog.1), not two
since() {
	if [ "$(lines)" -lt "$1" ]; then awk -v n="$1" 'NR > n' $LOG.1; cat $LOG
	else awk -v n="$1" 'NR > n' $LOG; fi
}
# DC object counts without a write: "stream-off 1" with head 1 off is a no-op (rdcn_modeset
# returns B_OK before any write) that prints the backend dump (live allocations, writes, cursor)
state() {
	echo clear > $D
	echo "stream-off 1" > $D
	cat $D | grep "live allocations\|register writes done\|: cursor: shapes" \
		| sed "s/^/  [$1] /" | tee -a "$OUT/run.log"
}
# cursor stats (reads only, allowed while the accelerant owns the cursor): its lines into
# $OUT/cs.txt and run.log
cstats() {
	l0=$(lines)
	echo "cursor stats" > $D
	sleep 1
	since $l0 | grep -a "radeon_dcn: cursor stats: " | sed "s/^.*cursor stats: //" > "$OUT/cs.txt"
	sed "s/^/  [$1] /" "$OUT/cs.txt" | tee -a "$OUT/run.log"
}
# a field of the last cstats: cs refused -> the word after "refused " (first match)
cs() { grep -o "$1 [^ ;]*" "$OUT/cs.txt" | head -1 | cut -d' ' -f2-; }
csen() { grep -o "(enable [01])" "$OUT/cs.txt" | tr -dc 01; }
# the stop rule after a cstats: rc 0 (and why) on no line, refused, DMUB, lost or frozen
cs_bad() {
	[ -s "$OUT/cs.txt" ] || { echo "no cursor stats line"; return 0; }
	[ "$(cs refused)" = 0 ] || { echo "refused $(cs refused)"; return 0; }
	[ "$(cs DMUB)" = 0 ] || { echo "DMUB $(cs DMUB)"; return 0; }
	[ "$(cs lost)" = no ] || { echo "cursor lost"; return 0; }
	[ "$(cs frozen)" = no ] || { echo "cursor frozen"; return 0; }
	return 1
}
