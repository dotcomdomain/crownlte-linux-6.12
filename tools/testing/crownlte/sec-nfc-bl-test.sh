#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of drivers/misc/crownlte-sec-nfc-bl.h (hw5 gate G-NFC-BL).
# Usage: tools/testing/crownlte/sec-nfc-bl-test.sh   (from the kernel tree)
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
gcc -std=gnu11 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -g -Idrivers/misc \
	-o "$t/t" tools/testing/crownlte/sec-nfc-bl-test.c
"$t/t"
