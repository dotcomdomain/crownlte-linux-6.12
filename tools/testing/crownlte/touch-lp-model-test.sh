#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of include/soc/samsung/exynos9810-touch-lp-model.h (crownlte hw6
# touch low-power mode: screen plan, 4.9 gesture decode, LPM single-tap
# pairing), against sleep-2's exynos9810-display-model.h.
# Documentation/crownlte/hardware-6.md section 1.6.
# Usage: tools/testing/crownlte/touch-lp-model-test.sh   (from the kernel tree)
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
cc -std=gnu11 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined -Iinclude/soc/samsung \
	-o "$t/t" tools/testing/crownlte/touch-lp-model-test.c
"$t/t"
