#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of drivers/misc/crownlte-sec-nfc-seq.h (hw7: the S3NRN82
# normal-mode wake sequence of 4.9 + HAL, CORE_INIT_RSP version).
# Usage: tools/testing/crownlte/sec-nfc-seq-test.sh   (from the kernel tree)
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
gcc -std=gnu11 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -g -Idrivers/misc \
	-o "$t/t" tools/testing/crownlte/sec-nfc-seq-test.c
"$t/t"
