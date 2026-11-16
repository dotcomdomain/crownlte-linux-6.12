#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of the pure 4.9 maths of drivers/soc/samsung/crownlte-max77705-pmic.c
# (LEDBLNK/LEDRMP codes, LED current maths, haptic duty, haptic_engine parser)
# against 4.9 oracles, plus two mutants that must be caught.
# Usage: tools/testing/crownlte/max77705-pmic-test.sh   (from the kernel tree)
set -eu
src=drivers/soc/samsung/crownlte-max77705-pmic.c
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
mkdir "$t/ok"
extract "$src" "$t/ok/pmic-maths.h"
build "$t/ok" "$t/t"
"$t/t"
# mutants: each must make the test fail
mutant() {
	name=$1; expr=$2
	mkdir "$t/$name"
	sed "$expr" "$src" > "$t/$name/src.c"
	if cmp -s "$src" "$t/$name/src.c"; then
		echo "mutant $name: anchor not found"; exit 1
	fi
	extract "$t/$name/src.c" "$t/$name/pmic-maths.h"
	build "$t/$name" "$t/$name/t"
	if "$t/$name/t" > "$t/$name/log" 2>&1; then
		echo "mutant $name: NOT caught"; exit 1
	fi
	echo "mutant $name: caught ($(grep -c '^FAIL' "$t/$name/log") FAIL lines)"
}
mutant blnk-3000 's/t < 3250 ? (t - 500)/t < 3000 ? (t - 500)/'
mutant duty-u32 's/\*duty = half + ((s64)max_duty - half) \* intensity/*duty = half + (u32)(max_duty - half) * intensity/'
mutant scale-floor 's/return v ? v : 1;/return v;/'
