#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of drivers/usb/gadget/android_configfs_uevent_state.h (int16-sleepu-r9).
# Usage: tools/testing/crownlte/android-uevent-test.sh   (from the kernel tree)
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
cp drivers/usb/gadget/android_configfs_uevent_state.h "$t/"
gcc -std=gnu11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -g \
	-I"$t" -o "$t/t" tools/testing/crownlte/android-uevent-test.c
"$t/t"
