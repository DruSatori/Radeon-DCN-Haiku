# P2b.10 helpers, sourced by the loop scripts. Box: haiku780, radeon_dcn 0.2.0-1
D=/dev/misc/radeon_dcn
OUT=${OUT:-$HOME/p2b10}
mkdir -p "$OUT"
LOG=/var/log/syslog
ts() { date +%T; }
say() { echo "$(ts) $*" | tee -a "$OUT/run.log"; }
# DC object counts without a write: "stream-off 1" with head 1 already off is a no-op that
# prints the backend dump (live allocations, streams, planes) and writes done/refused
state() {
	echo clear > $D
	echo "stream-off 1" > $D
	cat $D | grep "live allocations\|register writes done\|scanout gate after" \
		| sed "s/^/  [$1] /" | tee -a "$OUT/run.log"
}
# load: the P2a.6 load (16 yes) plus 4 x dd bs=256M from /dev/zero (zero-fills 256 MiB per
# block: a DRAM write-bandwidth hog; no read hog, Haiku has no python and no stress tool)
load_on() {
	for i in $(seq 1 16); do yes > /dev/null & done
	for i in 1 2 3 4; do dd if=/dev/zero of=/dev/null bs=256M 2>/dev/null & done
	say "load on: 16 yes + 4 dd bs=256M"
}
load_off() { kill $(jobs -p) 2>/dev/null; wait 2>/dev/null; say "load off"; }
# the syslog lines since line $1
# shortcut: survives one rotation of the syslog (into syslog.1), not two
since() {
	if [ "$(lines)" -lt "$1" ]; then awk -v n="$1" 'NR > n' $LOG.1; cat $LOG
	else awk -v n="$1" 'NR > n' $LOG; fi
}
lines() { wc -l < $LOG; }
