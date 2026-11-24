#!/bin/sh
# P2b.10 cold-boot check, read only. PASS = radeon_dcn UP with 0 refused writes and 0 refused
# DMUB commands, its accelerant loaded, no panic/KDL text, desktop on 1280x720@60
T=/tmp/bootcheck.$$
cat /var/log/syslog.1 /var/log/syslog 2>/dev/null > $T.all
L=$(grep -n -e "Welcome to the Haiku boot loader" -e "Failed to open packages activation file: No such" $T.all | tail -1 | cut -d: -f1)
if [ -z "$L" ]; then	# the boot's lines have rotated out of syslog.1 (long uptime)
	echo "uptime:       $(uptime)"; echo "boot log:     not in syslog/syslog.1 any more"
	echo "screen:       $(screenmode)"; echo "verdict:      UNKNOWN"; rm -f $T.all; exit 2
fi
awk -v n="$L" 'NR >= n' $T.all > $T
up=$(grep "radeon_dcn: bring-up: \(UP\|FAILED\|UP-DEGRADED\)" $T | tail -1 | sed 's/.*bring-up: //')
acc=$(grep -o "\(radeon_dcn\|framebuffer\): acc: [a-z_.]*" $T | tail -1)
mode=$(screenmode)
pkg=$(ls /boot/system/packages | grep "^radeon_dcn-[0-9]")
fixb=$(grep -c "bring-up: GOP buffer .* smaller than" $T)
sm=$(grep -m1 "radeon_dcn: set-mode" $T | sed 's/.*set-mode: head 0 //')
nsm=$(grep -c "radeon_dcn: set-mode" $T)
v1=$(grep -m1 "radeon_dcn: verify: head 0" $T | grep -o '\(PASS\|FAIL\)$')
kdl=$(grep -ci "panic\|kernel debugging land\|kernel debugger:" $T)
echo "uptime:       $(uptime)"
echo "package:      $pkg"
echo "bring-up:     ${up:-none}"
echo "Fix B path:   $([ "$fixb" -gt 0 ] && echo "taken (GOP smaller than the timing)" || echo "not taken")"
echo "accelerant:   ${acc:-none}"
echo "boot restore: ${sm:-none} (verify ${v1:-none}; set-modes this boot $nsm)"
echo "screen:       $mode"
echo "panic/KDL:    $kdl"
ok=1
echo "$up" | grep -q "^UP (No error).*writes done [0-9]* refused 0; DMUB commands refused 0$" || ok=0
echo "$acc" | grep -q "radeon_dcn: acc: radeon_dcn.accelerant" || ok=0
echo "$mode" | grep -q "1280 720, .* 60 Hz" || ok=0
[ "$kdl" -eq 0 ] || ok=0
echo "verdict:      $([ $ok -eq 1 ] && echo PASS || echo FAIL)"
rm -f $T $T.all
