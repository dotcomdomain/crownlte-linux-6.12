#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# crownlte int15 s1: G-SD power model (sd-power-model/model.c) on the real
# crownlte-acpm-sd.c and the real dw_mmc / mmc core / mmc regulator
# functions (sd-power-model/extract.py), against kshim.h.
#
# Usage (from the kernel tree):
#   tools/testing/crownlte/sd-power-model.sh            working tree + mutants
#   tools/testing/crownlte/sd-power-model.sh --rev REV  REV only (expect FAIL
#                                                       on a revision with a bug)
# MODEL_VERBOSE=1 SD_MODEL_KEEP=FILE keeps the working-tree trace.
# The working tree must PASS and every mutant must FAIL in its scenario:
#   M1 dw_mmc.c: 1.8 V accepted at power-up without CMD11 -> S1-failed-restore-after-uhs
#   M2 crownlte-acpm-sd.c: self-test result ignored       -> S4-selftest-*
#   M3 dw_mmc.c: card I/O not blocked when unconfirmed     -> S1-failed-restore-after-uhs
#   M4 dw_mmc.c: vqmmc enabled while vmmc is off           -> P6-vmmc-refused
#   M5 crownlte-acpm-sd.c: found-on rails not cleared after a FAIL -> S6-found-on-fail-cleared
#   M6 crownlte-acpm-sd.c: a failed off request not retried        -> S6-off-retried
#   M7 crownlte-acpm-sd.c: vmmc registered first (cleanup order)   -> L-late-cleanup-no-card
#   M8 crownlte-acpm-sd.c: vmmc off without the fresh vqmmc-off read -> S10-cleanup-vqmmc-off-fails
#   M9 crownlte-acpm-sd.c: rails registered with the gate closed    -> I5-gate-closed
#   M10 crownlte-acpm-sd.c: no closed-gate found-powered warning    -> S10-closed-found-on
#   M11 dw_mmc.c: power off vmmc first (4.9 order)                  -> S10-power-off-order
#   M12 crownlte-acpm-sd.c: vqmmc on without the fresh vmmc-on read -> S10-vqmmc-enable-needs-vmmc
#   M13 dw_mmc.c: rails off after a failed clock stop            -> S11-clock-stop-timeout
#   M14 crownlte-acpm-sd.c: per-instance (per-probe) warning flag -> S13-warning-once
#   M15 dw_mmc.c: no controller reset + clock-stop retry          -> S11-clock-stop-retry
#   M16 dw_mmc.c: no latch (pending power off not latched)         -> S15-second-power-off
#   M17 dw_mmc.c: latch ignored by requests                         -> S14-cmd0-after-recovery
#   M18 dw_mmc.c: power up allowed while latched                    -> S14-cmd0-after-recovery
#   M19 dw_mmc.c: suspend ignores the latch                         -> S15-suspend-latched
#   M20 dw_mmc.c: shutdown skips the pending power off              -> S15-shutdown-suspended-latched
#   M21 dw_mmc.c: recovery without a fresh init (no rescan)         -> S15-fresh-init
set -eu
here=tools/testing/crownlte/sd-power-model
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
FILES="drivers/mmc/core/core.c drivers/mmc/core/regulator.c drivers/mmc/host/dw_mmc.c
drivers/mmc/host/dw_mmc.h drivers/mmc/host/dw_mmc-exynos.c drivers/regulator/crownlte-acpm-sd.c
include/soc/samsung/acpm_mfd.h include/soc/samsung/acpm_mfd_rail.h"

for h in linux/delay.h linux/err.h linux/ktime.h linux/module.h linux/of.h linux/platform_device.h \
	linux/regulator/driver.h linux/regulator/machine.h linux/regulator/of_regulator.h \
	linux/sysfs.h linux/types.h linux/errno.h linux/scatterlist.h linux/mmc/core.h \
	linux/dmaengine.h linux/reset.h linux/fault-inject.h linux/hrtimer.h \
	linux/interrupt.h linux/workqueue.h linux/mutex.h soc/samsung/acpm_ipc_ctrl.h; do
	mkdir -p "$t/shim/$(dirname $h)"
	echo '#include "kshim.h"' > "$t/shim/$h"
done
echo 'enum dma_transfer_direction { DMA_MEM_TO_DEV };' >> "$t/shim/linux/dmaengine.h"
echo "#include <asm-generic/errno.h>" > "$t/shim/linux/errno.h"

tree() {	# $1 dir, $2 revision ("" = working tree)
	for f in $FILES; do
		mkdir -p "$1/$(dirname $f)"
		if [ -n "$2" ]; then git show "$2:$f" > "$1/$f"; else cp "$f" "$1/$f"; fi
	done
}

run() {		# $1 dir: build and run the model, model output in $1/out
	python3 "$here/extract.py" "$1" "$1/gen.c"
	# a provider with the once-per-boot flag: every model boot() is a new boot
	once=
	grep -q 'static bool sd_found_on_warned' "$1/drivers/regulator/crownlte-acpm-sd.c" &&
		once=-DMODEL_RESET_ONCE
	# a host with the pending power off (int15 s5)
	grep -q 'dw_mci_9810_power_off_done' "$1/drivers/mmc/host/dw_mmc.c" &&
		once="$once -DMODEL_HAS_PWROFF"
	gcc -std=gnu11 -O1 -g -Wall -Werror -Wno-unused-function -Wno-unused-variable \
		-Wno-unused-but-set-variable -fsanitize=address,undefined $once \
		-DCONFIG_EXYNOS_ACPM -I"$t/shim" -I"$here" -I"$1/include" \
		-I"$1/drivers/mmc/host" -DGEN_C="\"$1/gen.c\"" \
		-DPROVIDER_C="\"$1/drivers/regulator/crownlte-acpm-sd.c\"" \
		-o "$1/model" "$here/model.c"
	ASAN_OPTIONS=detect_leaks=0 "$1/model" > "$1/out" 2>&1 && return 0 || return 1
}

mutant() {	# $1 name, $2 file, $3 perl substitution, $4 scenario that must fail
	d="$t/$1"
	tree "$d" ""
	perl -0pi -e "$3" "$d/$2"
	if cmp -s "$d/$2" "$2"; then echo "FAIL $1: mutation did not apply"; exit 1; fi
	if run "$d"; then
		echo "FAIL $1: mutant passes"; cat "$d/out"; exit 1
	fi
	grep -q "^FAIL $4" "$d/out" || { echo "FAIL $1: $4 not failed"; cat "$d/out"; exit 1; }
	echo "killed $1: $(grep -c '^FAIL ' "$d/out") failed checks, e.g. $(grep -m1 "^FAIL $4" "$d/out")"
}

if [ "${1:-}" = "--rev" ]; then
	tree "$t/rev" "$2"
	run "$t/rev" && rc=0 || rc=1
	cat "$t/rev/out"
	exit $rc
fi

tree "$t/wt" ""
run "$t/wt" || { cat "$t/wt/out"; exit 1; }
[ -n "${SD_MODEL_KEEP:-}" ] && cp "$t/wt/out" "$SD_MODEL_KEEP"
tail -1 "$t/wt/out"
mutant M1 drivers/mmc/host/dw_mmc.c 's/host->state != STATE_WAITING_CMD11_DONE/0/' S1-failed-restore-after-uhs
mutant M2 drivers/regulator/crownlte-acpm-sd.c 's/if \(selftest && sd_selftest\(dev, policy\)\)/if (selftest \&\& (sd_selftest(dev, policy), 0))/' S4-selftest
mutant M3 drivers/mmc/host/dw_mmc.c 's/if \(dw_mci_vsig_unconfirmed\(slot\)\) \{(\s+mrq->cmd->error = -EIO;)/if (0) {${1}/' S1-failed-restore-after-uhs
mutant M4 drivers/mmc/host/dw_mmc.c 's/!mmc->regulator_enabled\) \{/0) {/' P6-vmmc-refused
mutant M5 drivers/regulator/crownlte-acpm-sd.c 's/if \(st_failed && policy == 1\)(\s+sd_fail_off)/if (0)${1}/' S6-found-on-fail-cleared
mutant M6 drivers/regulator/crownlte-acpm-sd.c 's/#define SD_OFF_TRIES\t3/#define SD_OFF_TRIES\t1/' S6-off-retried
mutant M7 drivers/regulator/crownlte-acpm-sd.c 's/\{ SD_VQMMC, SD_VMMC \}/{ SD_VMMC, SD_VQMMC }/' L-late-cleanup-no-card
mutant M8 drivers/regulator/crownlte-acpm-sd.c 's/else if \(rdev_get_id\(rdev\) == SD_VMMC && !sd_vqmmc_fresh_off\(s->dev\)\)/else if (0)/' S10-cleanup-vqmmc-off-fails
mutant M9 drivers/regulator/crownlte-acpm-sd.c 's/i < SD_NUM && policy == 1 && !st_failed/i < SD_NUM \&\& !st_failed/' I5-gate-closed
mutant M10 drivers/regulator/crownlte-acpm-sd.c 's/if \(policy != 1 && !rr\[SD_VMMC\]/if (0 \&\& !rr[SD_VMMC]/' S10-closed-found-on
mutant M11 drivers/mmc/host/dw_mmc.c 's/(\tdw_mci_vqmmc_off\(slot\);\n\tif \(host->vqmmc_enabled\) \{)/\tif (!IS_ERR(mmc->supply.vmmc))\n\t\tmmc_regulator_set_ocr(mmc, mmc->supply.vmmc, 0);\n${1}/' S10-power-off-order
mutant M12 drivers/regulator/crownlte-acpm-sd.c 's/if \(rdev_get_id\(rdev\) == SD_VQMMC && !sd_vmmc_fresh_on\(s->dev\)\)/if (0)/' S10-vqmmc-enable-needs-vmmc
mutant M13 drivers/mmc/host/dw_mmc.c 's/clk_off = dw_mci_setup_bus\(slot, false\);/clk_off = (dw_mci_setup_bus(slot, false), true);/' S11-clock-stop-timeout
mutant M14 drivers/regulator/crownlte-acpm-sd.c 's/ &&\s+!sd_found_on_warned\) \{/) {/' S13-warning-once
mutant M15 drivers/mmc/host/dw_mmc.c 's/clk_off = dw_mci_ctrl_reset\(host, SDMMC_CTRL_RESET\) &&/clk_off = 0 \&\&/' S11-clock-stop-retry
mutant M16 drivers/mmc/host/dw_mmc.c 's/host->pwroff_pending = true;/host->pwroff_pending = false;/' S15-second-power-off
mutant M17 drivers/mmc/host/dw_mmc.c 's/if \(dw_mci_9810_latched\(host\)\) \{(\s+mrq->cmd->error = -ENOMEDIUM;)/if (0) {${1}/' S14-cmd0-after-recovery
mutant M18 drivers/mmc/host/dw_mmc.c 's/if \(host->pwroff_pending && ios->power_mode != MMC_POWER_OFF\)/if (0)/' S14-cmd0-after-recovery
mutant M19 drivers/mmc/host/dw_mmc.c 's/if \(!host->pwroff_pending\)\n\t\tgoto out;/if (1)\n\t\tgoto out;/' S15-suspend-latched
mutant M20 drivers/mmc/host/dw_mmc.c 's/if \(host->pwroff_pending\) \{(\s+ok = dw_mci_9810_power_off\(host->slot, false\) \|\|)/if (0) {${1}/' S15-shutdown-suspended-latched
mutant M21 drivers/mmc/host/dw_mmc.c 's/mmc_detect_change\(slot->mmc, 0\);/(void)0;/' S15-fresh-init
echo "PASS sd-power-model.sh: working tree passes, 21/21 mutants killed"
