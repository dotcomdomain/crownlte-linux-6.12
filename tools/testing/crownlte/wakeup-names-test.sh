#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of crownlte_trial_ws_format() (include/linux/crownlte_trial_wakeup.h).
# Usage: tools/testing/crownlte/wakeup-names-test.sh   (from the kernel tree)
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
# only this header, not include/linux (it would shadow the libc headers)
cp include/linux/crownlte_trial_wakeup.h "$t/"
gcc -std=gnu11 -O1 -Wall -Wextra -Werror -Wno-format-truncation -fsanitize=address,undefined \
	-fno-sanitize-recover=all -g -I"$t" -o "$t/t" tools/testing/crownlte/wakeup-names-test.c
"$t/t"
