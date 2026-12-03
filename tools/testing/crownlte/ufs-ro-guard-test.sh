#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of drivers/ufs/core/ufshcd-readonly.h (int16-sleepu-r4).
# Usage: tools/testing/crownlte/ufs-ro-guard-test.sh   (from the kernel tree)
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
gcc -std=gnu11 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -g \
	-Idrivers/ufs/core -o "$t/t" tools/testing/crownlte/ufs-ro-guard-test.c
"$t/t"
