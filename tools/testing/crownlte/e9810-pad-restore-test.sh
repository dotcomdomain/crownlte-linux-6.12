#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of the crownlte GPIO pad save/restore around SYS_SLEEP
# (Documentation/crownlte/sleep-1.md 20, 20.6): extracts the real code of
# drivers/pinctrl/samsung/pinctrl-samsung.c between its
# crownlte-sys-sleep and crownlte-pm-ops markers, the enum pincfg_type of
# pinctrl-samsung.h, the Exynos850 bank type and the Exynos9810 banks of
# pin controllers 4-7 (FSYS0, FSYS1, PERIC0, PERIC1) of
# pinctrl-exynos-arm64.c, and the e9810-sleep-pure block of
# include/soc/samsung/exynos9810-sleep.h, then builds and runs
# tools/testing/crownlte/e9810-pad-restore-test.c with -Wall -Wextra
# -Werror. Also checks that the four controllers carry the slots the sleep
# driver expects, in the order of the bank counts.
# Usage: tools/testing/crownlte/e9810-pad-restore-test.sh   (from the kernel tree)
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }

pc=drivers/pinctrl/samsung/pinctrl-samsung.c
ph=drivers/pinctrl/samsung/pinctrl-samsung.h
arm=drivers/pinctrl/samsung/pinctrl-exynos-arm64.c
h=include/soc/samsung/exynos9810-sleep.h

a=$(grep -n 'e9810-sleep-pure-begin' "$h" | cut -d: -f1)
b=$(grep -n 'e9810-sleep-pure-end' "$h" | cut -d: -f1)
[ -n "$a" ] && [ -n "$b" ] && [ "$a" -lt "$b" ] || fail "pure markers"
sed -n "${a},${b}p" "$h" > "$t/pure.h"

sed -n '/^enum pincfg_type {$/,/^};$/p' "$ph" > "$t/pincfg.h"
grep -q 'PINCFG_TYPE_NUM' "$t/pincfg.h" || fail "enum pincfg_type"
grep '^#define PIN_CON_FUNC_OUTPUT[[:space:]]' "$ph" >> "$t/pincfg.h"
grep -q 'PIN_CON_FUNC_OUTPUT' "$t/pincfg.h" || fail "PIN_CON_FUNC_OUTPUT"
sed -n '/^static const struct samsung_pin_bank_type exynos850_bank_type_off *= {$/,/^};$/p' \
	"$arm" > "$t/banktype.h"
grep -q 'fld_width' "$t/banktype.h" || fail "exynos850_bank_type_off"

{
	echo 'struct tbank { unsigned int pins, offset; const char *name; };'
	for n in 4 5 6 7; do
		echo "static const struct tbank banks$n[] = {"
		sed -n "/^static const struct samsung_pin_bank_data exynos9810_pin_banks$n\[\] __initconst = {\$/,/^};\$/p" "$arm" |
			sed -n 's/^[[:space:]]*EXYNOS850_PIN_BANK_EINTG(\([0-9]*\), \(0x[0-9A-Fa-f]*\), \("[a-z0-9]*"\), 0x[0-9A-Fa-f]*),$/	{ \1, \2, \3 },/p'
		echo "};"
	done
} > "$t/banks.h"
[ "$(grep -c '^	{ ' "$t/banks.h")" = 17 ] || fail "exynos9810 banks 4-7: not 17 EINTG banks"

for m in sys-sleep pm-ops; do
	a=$(grep -n "^/\* crownlte-$m-begin " "$pc" | cut -d: -f1)
	b=$(grep -n "^/\* crownlte-$m-end \*/\$" "$pc" | cut -d: -f1)
	[ -n "$a" ] && [ -n "$b" ] && [ "$a" -lt "$b" ] || fail "$m markers"
	sed -n "${a},${b}p" "$pc" > "$t/$m.h"
done
grep -q '^static int __maybe_unused samsung_pinctrl_suspend(' "$t/pm-ops.h" &&
	grep -q '^static int __maybe_unused samsung_pinctrl_resume(' "$t/pm-ops.h" ||
	fail "PM ops not between the markers"

# the slots: banks4 FSYS0, banks5 FSYS1, banks6 PERIC0, banks7 PERIC1, no other
slots=$(sed -n '/^static const struct samsung_pin_ctrl exynos9810_pin_ctrl\[\] __initconst = {$/,/^};$/p' "$arm" |
	awk '/\.pin_banks *= exynos9810_pin_banks[0-9]+,/{n=$0; sub(/.*exynos9810_pin_banks/, "", n); sub(/,.*/, "", n)}
	/\.sys_sleep_slot *= 1 \+ E9810_PADS_/{s=$0; sub(/.*E9810_PADS_/, "", s); sub(/,.*/, "", s); printf "%s%s:%s", sep, n, s; sep=" "}')
[ "$slots" = "4:FSYS0 5:FSYS1 6:PERIC0 7:PERIC1" ] || fail "sys_sleep_slot wiring: $slots"
[ "$(grep -c 'sys_sleep_slot' "$arm")" = 5 ] || fail "sys_sleep_slot outside the 9810 table"
# the probe adds a controller only at the end of a successful probe
awk '/^static int samsung_pinctrl_probe\(/{f=1} f&&/^}/{exit} f' "$pc" |
	awk '/platform_set_drvdata\(pdev, drvdata\);/{p=NR} /samsung_pinctrl_sys_sleep_add\(drvdata, ctrl->sys_sleep_slot\);/{a=NR}
	/return 0;/ && !r{r=NR} END{exit !(p && a && r && p < a && a < r)}' || fail "probe adds the slot"

# -Wno-sign-compare: the mainline PM ops loop with an int over nr_banks
cc -std=gnu11 -Wall -Wextra -Werror -Wno-sign-compare -O2 -I"$t" -o "$t/t" \
	tools/testing/crownlte/e9810-pad-restore-test.c
"$t/t"
