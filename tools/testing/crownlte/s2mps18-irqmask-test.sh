#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of include/linux/mfd/samsung/s2mps18-irqmask.h (int16-sleepu-r8).
# Usage: tools/testing/crownlte/s2mps18-irqmask-test.sh   (from the kernel tree)
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
cp include/linux/mfd/samsung/s2mps18-irqmask.h "$t/"
gcc -std=gnu11 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -g \
	-I"$t" -o "$t/t" tools/testing/crownlte/s2mps18-irqmask-test.c
"$t/t"
