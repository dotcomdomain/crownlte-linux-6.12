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
# s1b (chg-49 R2-S7): CNFG_02 RMW without the shared CHG_CNFG lock
mut cnfg02-nolock s1b_cnfg02 's/(reg == CHG_CNFG_00 || reg == CHG_CNFG_02)/reg == CHG_CNFG_00/'
# s1b: the restore writes the whole snapshot byte (5:0 included)
mut restore-whole-byte s1b_cnfg02 's/^\t\*sv = v & mask;$/\t*sv = v;/; s/r = tc_xupdate(t, CHG_ADDR, CHG_CNFG_02, CNFG02_OTG_ILIM_MASK,/r = tc_xupdate(t, CHG_ADDR, CHG_CNFG_02, 0xff,/'
# s2 (Sol R2-S6): a boost found on not tracked (never switched off)
mut stray-not-tracked s2_stray '/^static int tc_otg_stray_off/,/^}/s/^\t\t\tt->stray = true;$/\t\t\t;/'
# s2: the found boost cleared without the read-back (tc_xupdate) but taken as off at once
mut stray-off-unconfirmed s2_stray '/^static int tc_otg_stray_off/,/^}/s/^\tret = tc_xupdate(t, CHG_ADDR, CHG_CNFG_00, CNFG00_OTG_CTRL, 0, "G-OTG");$/\tret = 0;/'
# s3 (Sol R3-S9): the pending stray check not protected (only a confirmed stray is)
mut pending-not-protected s3_pending 's/^\treturn t->stray || t->stray_check;$/\treturn t->stray;/'
# s4 (S9 policy): the backoff without its 60 s cap
mut no-backoff-cap s4_backoff 's/^#define TC_BO_MAX_MS\t\t60000$/#define TC_BO_MAX_MS\t\t600000/'
# s4: the protection released before the confirmed off (found boost)
mut released-before-confirmed s4_backoff 's/^\t\ttc_bo_fail(t, "found on, not switched off");$/&\n\t\tt->stray = false;/'
# s4: the summary line at every retry
mut log-every-retry s4_backoff 's/time_after_eq(jiffies, t->bo_logged + msecs_to_jiffies(TC_BO_LOG_MS))/1/'
exit $missed
