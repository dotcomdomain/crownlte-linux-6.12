#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test: hw-6 touch low power and sleep-3 display power refusals together
# (integration-14 section 3). Usage: from the kernel tree.
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
cc -std=gnu11 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined -Iinclude/soc/samsung \
	-o "$t/t" tools/testing/crownlte/int14-refusal-model.c
"$t/t"
# int14 r1: the header with r0's refill restored must fail both models
mkdir -p "$t/inc"
cp include/soc/samsung/exynos9810-display-model.h "$t/inc/"
sed 's|\t\treturn E9810_TLP_SUSP_OK;\t/\* int14 r1: no refill \*/|\t\treturn (*fails = 0), E9810_TLP_SUSP_OK;|' \
	include/soc/samsung/exynos9810-touch-lp-model.h > "$t/inc/exynos9810-touch-lp-model.h"
if cmp -s include/soc/samsung/exynos9810-touch-lp-model.h "$t/inc/exynos9810-touch-lp-model.h"; then
	echo "source mutant r0-refill: NOT APPLIED"; exit 1
fi
for m in int14-refusal-model touch-lp-model-test; do
	cc -std=gnu11 -Wall -Wextra -Werror -O2 -I"$t/inc" -o "$t/$m" tools/testing/crownlte/$m.c
	if "$t/$m" > "$t/$m.log" 2>&1 && ! grep -q "^int14-refusal-model: FAIL" "$t/$m.log"; then
		echo "source mutant r0-refill: NOT caught by $m"; exit 1
	fi
	echo "source mutant r0-refill: caught by $m ($(grep -m1 "FAIL" "$t/$m.log" | cut -c1-90))"
done
echo "int14-refusal-model.sh: PASS"
