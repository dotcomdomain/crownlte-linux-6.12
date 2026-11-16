#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host tests of drivers/soc/samsung/crownlte-max77705-pmic.c (G-HAPTIC, G-LED):
# 1. the pure 4.9 maths (LEDBLNK/LEDRMP codes, LED current maths, haptic duty,
#    haptic_engine parser) against 4.9 oracles, plus three mutants;
# 2. int15 s1: max77705-pmic-model/, the real driver (probe, run, stop, timer
#    expiry, home key, packets, suspend, resume, shutdown, remove, self-tests)
#    against a simulated MAX77705 0x66 register file and PWM timer with I2C and
#    PWM fault injection, plus four mutants that must be caught.
# Usage: tools/testing/crownlte/max77705-pmic-test.sh [driver.c]   (from the kernel tree)
set -eu
src=${1:-drivers/soc/samsung/crownlte-max77705-pmic.c}
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
extract() {
	sed -n '/^\/\* HOSTTEST-BEGIN \*\/$/,/^\/\* HOSTTEST-END \*\/$/p' "$1" > "$2"
	[ -s "$2" ] || { echo "HOSTTEST region not found in $1"; exit 1; }
}
build() {
	gcc -std=gnu11 -O1 -Wall -Wextra -Wno-unused-function -Werror \
		-fsanitize=address,undefined -g -I"$1" -o "$2" tools/testing/crownlte/max77705-pmic-test.c
}
m=tools/testing/crownlte/max77705-pmic-model
build_model() {
	gcc -std=gnu11 -O1 -g -Wall -Wno-unused-function -Wno-unused-variable -Werror \
		-fsanitize=address,undefined -I$m -I$m/shim -DPMIC_SRC="\"$(realpath "$1")\"" \
		-o "$2" $m/model.c
}
mkdir "$t/ok"
extract "$src" "$t/ok/pmic-maths.h"
build "$t/ok" "$t/t"
"$t/t"
build_model "$src" "$t/model"
if ! "$t/model" > "$t/model.log" 2>&1; then
	grep -v '^CLOSED-LOG: ' "$t/model.log"; exit 1
fi
grep -v '^CLOSED-LOG: ' "$t/model.log"
# mutants: each must make a test fail
mutant() {
	kind=$1; name=$2; expr=$3
	mkdir "$t/$name"
	sed "$expr" "$src" > "$t/$name/src.c"
	if cmp -s "$src" "$t/$name/src.c"; then
		echo "mutant $name: anchor not found"; exit 1
	fi
	if [ "$kind" = maths ]; then
		extract "$t/$name/src.c" "$t/$name/pmic-maths.h"
		build "$t/$name" "$t/$name/t"
	else
		build_model "$t/$name/src.c" "$t/$name/t"
	fi
	if "$t/$name/t" > "$t/$name/log" 2>&1; then
		echo "mutant $name: NOT caught"; exit 1
	fi
	echo "mutant $name: caught ($(grep -c '^FAIL' "$t/$name/log") FAIL lines)"
}
mutant maths blnk-3000 's/t < 3250 ? (t - 500)/t < 3000 ? (t - 500)/'
mutant maths duty-u32 's/\*duty = half + ((s64)max_duty - half) \* intensity/*duty = half + (u32)(max_duty - half) * intensity/'
mutant maths scale-floor 's/return v ? v : 1;/return v;/'
# the old home key: MOTOR_EN with the PWM as it is
mutant model homekey-en-without-pwm 's/^\t\t\tret = mx_haptic_drive(h);$/\t\t\tret = mx_haptic_en_on(h);/'
# the timer expiry does not stop
mutant model missing-expiry-stop '/on every expiry \*\//{n;s/mx_haptic_stop_locked(h);/;/}'
# a failed self-test is ignored and the function activated
mutant model ignored-haptic-selftest-fail 's/if (ret || h->off_owed) {/if (h->off_owed) {/'
mutant model ignored-led-selftest-fail 's/ret = mx_led_selftest(l);/ret = mx_led_selftest(l); ret = 0;/'
