#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of the crownlte sensor hub ttyBCM TX policy (Sol R1 #3b):
# builds drivers/sensorhub/brcm/bbdpl/bbd_rpc_lh.c (without its kernel
# includes) into shub-tlf-test.c and runs it under ASan/UBSan.
# Usage: tools/testing/crownlte/shub-tlf-test.sh   (from the kernel tree)
set -eu
t=$(mktemp -d)
trap "rm -rf $t" EXIT
python3 - drivers/sensorhub/brcm/bbdpl/bbd_rpc_lh.c "$t/bbd_rpc_lh_test.c" <<PY
import sys
s = open(sys.argv[1]).read()
a = s.index("#ifdef __KERNEL__\n#include <linux/kernel.h>")
b = s.index("#endif\n", s.index("#else", a)) + len("#endif\n")
open(sys.argv[2], "w").write(s[:a] + s[b:])
PY
cp tools/testing/crownlte/shub-tlf-test.c "$t/"
gcc -D__KERNEL__ -w -fsanitize=address,undefined -g -I"$t" -Idrivers/sensorhub/brcm -Iinclude/soc/samsung \
	-o "$t/t" "$t/shub-tlf-test.c"
ASAN_OPTIONS=detect_leaks=0 "$t/t"
