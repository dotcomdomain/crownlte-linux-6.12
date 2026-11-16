#!/bin/sh
# int15 s1 (Sol R1-S5): driver mutants the host model must catch.
# Each mutant is the real driver with one fix removed, compiled into the model
# (MODEL_DRIVER) and run on its regression scenario: the run must FAIL.
# usage: ./mutants.sh <scratch dir>     exit status = mutants NOT caught
set -u
D=${1:?usage: mutants.sh <scratch dir>}
M=$(cd "$(dirname "$0")" && pwd)
DRV=$M/../../../../drivers/soc/samsung/exynos9810-max77705-muic.c
F="-std=gnu11 -O1 -g -Wall -Wno-unused-function -Wno-unused-variable -fsanitize=address,undefined -I$M -I$M/shim"
missed=0

mut() {	# name scenario sed-script
	sed "$3" "$DRV" > "$D/mut-$1.c"
	if cmp -s "$DRV" "$D/mut-$1.c"; then
		echo "mutant $1: the edit did not apply"
		exit 100
	fi
	gcc $F -DMODEL_DRIVER="\"$D/mut-$1.c\"" -o "$D/model-mut-$1" "$M/model.c" || exit 100
	if MODEL_SCEN=$2 "$D/model-mut-$1" 0 > "$D/mut-$1.log" 2>&1; then
		echo "mutant $1: NOT caught"
		missed=$((missed + 1))
	else
		echo "mutant $1: caught by $2: $(grep -m1 '^FAIL' "$D/mut-$1.log")"
	fi
}

# R1-S3: no generation check at dispatch
mut nogen s1_hook_gen 's/if (c && qe.gen == s9p_hook_gen) {/if (c) {/'
# R1-S4: the self-test result ignored
mut selftest-ignored s1_selftest_fail 's/^\t\t\ttc_selftest_failed(t);$/\t\t\t;/'
# R1-S4: the boost not refused after a FAIL
mut boost-not-refused s1_selftest_fail 's/^\tif (t->st_failed) {$/\tif (0) {/'
# R1-S4: the interrupt left serving after a FAIL
mut irq-left-on s1_selftest_fail '/^static void tc_selftest_failed/,/^}/s/^\t\tt->irq_on = false;$/\t\t;/'
exit $missed
