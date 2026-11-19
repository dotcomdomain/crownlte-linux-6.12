#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of the query guard policy ufshcd_read_only_devman() in
# drivers/ufs/core/ufshcd-readonly.h (Documentation/crownlte/ufs-query-guard.md),
# then five mutants of that policy, each of which must FAIL.
# Usage: tools/testing/crownlte/ufs-query-guard-test.sh   (from the kernel tree)
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
CC="gcc -std=gnu11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -g"
$CC -Idrivers/ufs/core -o "$t/t" tools/testing/crownlte/ufs-query-guard-test.c
"$t/t" | tail -8
killed=0
n=0
for m in \
	's/return idn == 0x03 || idn == 0x0d;/return idn == 0x03 || idn == 0x0d || idn == 0x0c;/' \
	'0,/if (function != 0x81 || index || selector)/s//if (index || selector)/' \
	's/return idn == 0x04;/return idn == 0x04 || idn == 0x02;/' \
	's/if (transaction == 0x00)/if (transaction <= 0x01)/' \
	's/return function == 0x01;/return 1;/'; do
	n=$((n + 1))
	mkdir -p "$t/m$n"
	sed "$m" drivers/ufs/core/ufshcd-readonly.h > "$t/m$n/ufshcd-readonly.h"
	if cmp -s drivers/ufs/core/ufshcd-readonly.h "$t/m$n/ufshcd-readonly.h"; then
		echo "mutant $n: sed did not apply ($m)"
		continue
	fi
	$CC -I"$t/m$n" -o "$t/m$n/t" tools/testing/crownlte/ufs-query-guard-test.c
	if "$t/m$n/t" > "$t/m$n/out" 2>&1; then
		echo "mutant $n survived: $m"
	else
		killed=$((killed + 1))
		echo "mutant $n killed: $(tail -1 "$t/m$n/out")"
	fi
done
echo "ufs-query-guard-test mutants: $killed/$n killed"
[ "$killed" -eq "$n" ]
