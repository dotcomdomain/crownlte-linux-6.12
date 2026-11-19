#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# crownlte modem-1 host tests (Documentation/crownlte/modem-1.md section 7).
# Usage: modem-tests.sh <tree> <k49> <m0.dtb> <dtc> <out/drivers/misc/modem_v1> <workdir>
set -u
SRC=$1; K49=$2; DTB=$3; DTC=$4; OBJ=$5; W=$6
mkdir -p "$W"
T=$SRC/tools/testing/crownlte
rc=0
step() { echo "TEST $1 rc=$2 $(tail -1 "$W/$1.log")"; [ "$2" -eq 0 ] || rc=1; }

cc -O1 -Wall -Werror -I"$SRC/drivers/misc/modem_v1" "$T/modem-gate-test.c" \
	"$SRC/drivers/misc/modem_v1/modem_gate.c" -o "$W/modem-gate-test" > "$W/gate.log" 2>&1 &&
	"$W/modem-gate-test" >> "$W/gate.log" 2>&1
step gate $?
bash "$T/modem-gate-mutants.sh" "$SRC" "$W/gm" > "$W/gate-mutants.log" 2>&1
step gate-mutants $?
bash "$T/modem-framing-test.sh" "$SRC" "$W/fr" > "$W/framing.log" 2>&1
step framing $?
cc -O1 -Wall -Werror -I"$SRC/drivers/misc/mcu_ipc" "$T/modem-shm-map-test.c" \
	-o "$W/modem-shm-map-test" > "$W/shm-map.log" 2>&1 &&
	"$W/modem-shm-map-test" >> "$W/shm-map.log" 2>&1
step shm-map $?
bash "$T/modem-shm-map-mutants.sh" "$SRC" "$W/sm" > "$W/shm-map-mutants.log" 2>&1
step shm-map-mutants $?
bash "$T/modem-sbd-layout-test.sh" "$SRC" "$W/sbd" > "$W/sbd-layout.log" 2>&1
step sbd-layout $?
python3 -I "$T/modem-abi-check.py" --k49 "$K49" --tree "$SRC" --dtb "$DTB" --dtc "$DTC" \
	--obj "$OBJ" > "$W/abi.log" 2>&1
step abi $?
bash "$T/modem-abi-mutants.sh" "$K49" "$SRC" "$DTB" "$DTC" "$W/am" > "$W/abi-mutants.log" 2>&1
step abi-mutants $?
echo "modem-tests: $([ $rc -eq 0 ] && echo PASS || echo FAIL)"
exit $rc
