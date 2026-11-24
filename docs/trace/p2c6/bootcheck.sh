#!/bin/sh
# P2c.6 cold-boot check, read only (from p2b10, which hardcoded 1280x720). bootcheck.sh [W H]
# (default 1920 1080, native): PASS = radeon_dcn UP with 0 refused writes and 0 refused DMUB
# commands, its accelerant loaded, no panic/KDL text, the screen at W x H @ 60 Hz. Also prints
# the cursor settings line and cursor stats (reads only; owner accelerant with hw_cursor true).
# A fail-safe boot prints FAIL by design (framebuffer accelerant, no bring-up): read the lines.
W=${1:-1920} H=${2:-1080}
D=/dev/misc/radeon_dcn
T=/tmp/bootcheck.$$
cat /var/log/syslog.1 /var/log/syslog 2>/dev/null > $T.all
L=$(grep -an -e "Welcome to the Haiku boot loader" -e "Failed to open packages activation file: No such" $T.all | tail -1 | cut -d: -f1)
if [ -z "$L" ]; then	# the boot's lines have rotated out of syslog.1 (long uptime)
	echo "uptime:       $(uptime)"; echo "boot log:     not in syslog/syslog.1 any more"
	echo "screen:       $(screenmode)"; echo "verdict:      UNKNOWN"; rm -f $T.all; exit 2
fi
awk -v n="$L" 'NR >= n' $T.all > $T
up=$(grep -a "radeon_dcn: bring-up: \(UP\|FAILED\|UP-DEGRADED\)" $T | tail -1 | sed 's/.*bring-up: //')
acc=$(grep -ao "\(radeon_dcn\|framebuffer\): acc: [a-z_.]*" $T | tail -1)
mode=$(screenmode)
pkg=$(ls /boot/system/packages | grep "^radeon_dcn-[0-9]")
fixb=$(grep -ac "bring-up: GOP buffer .* smaller than" $T)
sm=$(grep -a -m1 "radeon_dcn: set-mode" $T | sed 's/.*set-mode: head 0 //')
nsm=$(grep -ac "radeon_dcn: set-mode" $T)
v1=$(grep -a -m1 "radeon_dcn: verify: head 0" $T | grep -o '\(PASS\|FAIL\)$')
kdl=$(grep -aci "panic\|kernel debugging land\|kernel debugger:" $T)
hc=$(grep -a -m1 "radeon_dcn: .*hw_cursor" $T | sed 's/.*radeon_dcn: //')
n=$(wc -l < /var/log/syslog)
[ -e $D ] && { echo "cursor stats" > $D; sleep 1; }
cst=$(awk -v n=$n 'NR > n' /var/log/syslog | grep -a "radeon_dcn: cursor stats: " | sed 's/.*cursor stats: /              /')
echo "uptime:       $(uptime)"
echo "package:      $pkg"
echo "bring-up:     ${up:-none}"
echo "Fix B path:   $([ "$fixb" -gt 0 ] && echo "taken (GOP smaller than the timing)" || echo "not taken")"
echo "accelerant:   ${acc:-none}"
echo "boot restore: ${sm:-none} (verify ${v1:-none}; set-modes this boot $nsm)"
echo "screen:       $mode"
echo "cursor:       ${hc:-no cursor settings line (hw_cursor false, the default)}"
echo "cursor stats:"; echo "${cst:-              none}"
echo "panic/KDL:    $kdl"
ok=1
echo "$up" | grep -q "^UP (No error).*writes done [0-9]* refused 0; DMUB commands refused 0$" || ok=0
echo "$acc" | grep -q "radeon_dcn: acc: radeon_dcn.accelerant" || ok=0
echo "$mode" | grep -q "Resolution: $W $H, .* 60 Hz" || ok=0
[ "$kdl" -eq 0 ] || ok=0
echo "verdict:      $([ $ok -eq 1 ] && echo PASS || echo FAIL) (expected ${W}x${H}@60)"
rm -f $T $T.all
