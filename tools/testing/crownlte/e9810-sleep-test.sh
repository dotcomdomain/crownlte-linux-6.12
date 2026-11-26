#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of the crownlte sleep-1 decision model: extracts the
# e9810-sleep-pure block of include/soc/samsung/exynos9810-sleep.h, compiles
# tools/testing/crownlte/e9810-sleep-test.c against it with -Wall -Werror,
# and passes the samsung,wakeup-stat-irqno values of
# arch/arm64/boot/dts/exynos/exynos9810-crownlte-sleep1.dtsi for the check
# against the 4.9 table. Documentation/crownlte/sleep-1.md section 8.
# Usage: tools/testing/crownlte/e9810-sleep-test.sh   (from the kernel tree)
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
h=include/soc/samsung/exynos9810-sleep.h
a=$(grep -n 'e9810-sleep-pure-begin' "$h" | cut -d: -f1)
b=$(grep -n 'e9810-sleep-pure-end' "$h" | cut -d: -f1)
[ -n "$a" ] && [ -n "$b" ] && [ "$a" -lt "$b" ]
sed -n "${a},${b}p" "$h" > "$t/pure.h"
cc -std=gnu11 -Wall -Wextra -Werror -O2 -I"$t" \
	-o "$t/t" tools/testing/crownlte/e9810-sleep-test.c
irq=$(sed -n '/samsung,wakeup-stat-irqno/,/>;/p' \
	arch/arm64/boot/dts/exynos/exynos9810-crownlte-sleep1.dtsi |
	tr -c '0-9\n' ' ' | tr -s ' ' '\n' | grep -v '^$' | tr '\n' ' ')
# shellcheck disable=SC2086
"$t/t" $irq

driver=drivers/soc/samsung/exynos9810-sleep.c
sed -n \
	-e '/^static void e9s_cal_cancel(/,/^}/p' \
	-e '/^static int e9s_cal_arm(/,/^}/p' \
	-e '/^static int e9s_enter(/,/^}/p' \
	-e '/^static void e9s_syscore_resume(/,/^}/p' "$driver" > "$t/undo-driver.h"
cc -std=gnu11 -Wall -Wextra -Werror -Wno-unused-parameter -O2 -I"$t" \
	-o "$t/undo" tools/testing/crownlte/e9810-sleep-undo-test.c
"$t/undo"
