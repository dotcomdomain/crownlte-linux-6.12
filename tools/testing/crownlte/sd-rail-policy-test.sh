#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of the microSD (G-SD) requests in include/soc/samsung/acpm_mfd_rail.h
# (crownlte int15, sd-audit.md): exact request set, state decoding, read-back
# merge, the 4.9 vs 6.12 voltage choice oracle, the 4.9 ramp.
# Usage: tools/testing/crownlte/sd-rail-policy-test.sh   (from the kernel tree)
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
gcc -Wall -Werror -O1 -fsanitize=address,undefined -g -Iinclude/soc/samsung \
	-o "$t/t" tools/testing/crownlte/sd-rail-policy-test.c
"$t/t"
