#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of include/soc/samsung/exynos9810-usb-host-hold.h (int16-sleepu-r10).
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
cp include/soc/samsung/exynos9810-usb-host-hold.h "$t/"
gcc -std=gnu11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -g \
	-I"$t" -o "$t/t" tools/testing/crownlte/usb-host-hold-test.c
"$t/t"
