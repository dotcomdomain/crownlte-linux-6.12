#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Read-only idle snapshot over adb, for 4.9 and 6.12 alike (no root needed):
# /proc/uptime, every cpuidle state's name/usage/time/above/below of every CPU,
# /proc/interrupts, and the current cpufreq of each policy. Run it twice with
# the screen off and the phone idle, N seconds apart, then compare:
#
#   tools/testing/crownlte/idle-snapshot.sh a.txt; sleep 60
#   tools/testing/crownlte/idle-snapshot.sh b.txt
#   python3 tools/testing/crownlte/idle-compare.py a.txt b.txt
#
# Nothing is written on the phone (the files are written on the PC). On Git
# Bash run "export MSYS_NO_PATHCONV=1" first. ADB_SERIAL selects the device.
# See Documentation/crownlte/efficiency-1.md.
set -euo pipefail
out=${1:?usage: idle-snapshot.sh <out-file>}
adb=(adb)
[ -n "${ADB_SERIAL:-}" ] && adb=(adb -s "$ADB_SERIAL")
"${adb[@]}" shell '
echo "## uname $(uname -r)"
echo "## uptime $(cat /proc/uptime)"
echo "## wakefulness $(dumpsys power 2>/dev/null | grep -m1 mWakefulness= | tr -d " ")"
for c in /sys/devices/system/cpu/cpu[0-9]*; do
	n=${c##*/cpu}
	for s in $c/cpuidle/state*; do
		[ -d "$s" ] || continue
		a=$(cat $s/above 2>/dev/null || echo -); b=$(cat $s/below 2>/dev/null || echo -)
		echo "## idle cpu$n ${s##*/} $(cat $s/name) $(cat $s/usage) $(cat $s/time) $a $b"
	done
done
for p in /sys/devices/system/cpu/cpufreq/policy*; do
	echo "## freq ${p##*/} $(cat $p/scaling_cur_freq 2>/dev/null)"
done
echo "## interrupts"
cat /proc/interrupts
' | tr -d '\r' > "$out"
echo "wrote $out ($(grep -c '^## idle' "$out") idle states)"
