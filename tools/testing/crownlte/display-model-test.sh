#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host state-machine model of the crownlte sleep-2 display path (Sol R1):
# compiles tools/testing/crownlte/display-model-test.c against
# include/soc/samsung/exynos9810-display-model.h (the decisions dpu_power.c,
# panel_bright.c and sec_ts_y771.c use) with -Wall -Wextra -Werror and runs
# it. Documentation/crownlte/sleep-2.md section 12.
# Usage: tools/testing/crownlte/display-model-test.sh   (from the kernel tree)
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
cc -std=gnu11 -Wall -Wextra -Werror -O2 -Iinclude/soc/samsung \
	-o "$t/t" tools/testing/crownlte/display-model-test.c
"$t/t"
