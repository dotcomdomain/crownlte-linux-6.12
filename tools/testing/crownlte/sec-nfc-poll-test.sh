#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of drivers/misc/crownlte-sec-nfc-poll.h (int14 r6: no HAL read
# spin while the chip is off), plus its mutant: 4.9's mask while off must
# make the modelled HAL spin.
# Usage: tools/testing/crownlte/sec-nfc-poll-test.sh   (from the kernel tree)
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
gcc -std=gnu11 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -g -Idrivers/misc \
	-o "$t/t" tools/testing/crownlte/sec-nfc-poll-test.c
"$t/t"
# mutant: the r5 mask (EPOLLERR while off) must fail the test
mkdir "$t/m"
sed 's/^\t\treturn 0;$/\t\treturn EPOLLERR;/' drivers/misc/crownlte-sec-nfc-poll.h > "$t/m/crownlte-sec-nfc-poll.h"
if cmp -s drivers/misc/crownlte-sec-nfc-poll.h "$t/m/crownlte-sec-nfc-poll.h"; then
	echo "mutant anchor not found"; exit 1
fi
gcc -std=gnu11 -O1 -w -I"$t/m" -o "$t/mt" tools/testing/crownlte/sec-nfc-poll-test.c
if "$t/mt" > "$t/mlog" 2>&1; then
	echo "mutant r5-epollerr-while-off: NOT caught"; exit 1
fi
echo "mutant r5-epollerr-while-off: caught ($(grep -c '^FAIL' "$t/mlog") FAIL lines)"
