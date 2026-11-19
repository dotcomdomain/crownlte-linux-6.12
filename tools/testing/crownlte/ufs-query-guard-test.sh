#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of the query guard policy ufshcd_read_only_devman() in
# drivers/ufs/core/ufshcd-readonly.h (Documentation/crownlte/ufs-query-guard.md),
# then five mutants of that policy, each of which must FAIL.
# Usage: tools/testing/crownlte/ufs-query-guard-test.sh   (from the kernel tree)
#
# Exit status: 0 only if the real policy passes (binary exit 0 and its PASS
# summary) and every mutant fails the way the test fails: binary exit 1 and
# its FAIL summary. A sanitizer abort (exit 97/98 below) or any other status
# counts as a broken run, not as a killed mutant.
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
CC="gcc -std=gnu11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -g"
ASAN_OPTIONS=exitcode=97:halt_on_error=1
UBSAN_OPTIONS=exitcode=98:halt_on_error=1:print_stacktrace=1
export ASAN_OPTIONS UBSAN_OPTIONS

$CC -Idrivers/ufs/core -o "$t/t" tools/testing/crownlte/ufs-query-guard-test.c
rc=0
"$t/t" > "$t/base.out" 2>&1 || rc=$?
tail -7 "$t/base.out"
if [ "$rc" -ne 0 ] || ! tail -1 "$t/base.out" | grep -q '^ufs-query-guard-test: PASS '; then
	echo "ufs-query-guard-test: baseline FAILED (exit $rc)"
	exit 1
fi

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
	mrc=0
	"$t/m$n/t" > "$t/m$n/out" 2>&1 || mrc=$?
	if [ "$mrc" -eq 1 ] && tail -1 "$t/m$n/out" | grep -q '^ufs-query-guard-test: FAIL '; then
		killed=$((killed + 1))
		echo "mutant $n killed: $(tail -1 "$t/m$n/out")"
	elif [ "$mrc" -eq 0 ]; then
		echo "mutant $n survived: $m"
	else
		echo "mutant $n broken run (exit $mrc, not a kill): $(tail -1 "$t/m$n/out")"
	fi
done
echo "ufs-query-guard-test mutants: $killed/$n killed"
[ "$killed" -eq "$n" ]
