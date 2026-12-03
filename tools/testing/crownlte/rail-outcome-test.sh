#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of include/soc/samsung/acpm_mfd_rail.h (integration-8 r2, Sol R1-S1).
# Usage: tools/testing/crownlte/rail-outcome-test.sh   (from the kernel tree)
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
gcc -Wall -Werror -fsanitize=address,undefined -g -Iinclude/soc/samsung \
	-o "$t/t" tools/testing/crownlte/rail-outcome-test.c
"$t/t"
