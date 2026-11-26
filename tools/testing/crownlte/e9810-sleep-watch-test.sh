#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of the crownlte TRIAL ONLY sleep watch
# (drivers/soc/samsung/exynos9810-sleep-watch.c,
# Documentation/crownlte/sleep-1.md section 19):
#  - the pure block of include/soc/samsung/exynos9810-sleep-watch.h, built
#    with -Wall -Wextra -Werror and run against the trial DT budget and every
#    trace_suspend_resume() action in the tree;
#  - structural checks of the driver and the trial DT wiring.
# Usage: tools/testing/crownlte/e9810-sleep-watch-test.sh   (from the kernel tree)
set -eu
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }

h=include/soc/samsung/exynos9810-sleep-watch.h
drv=drivers/soc/samsung/exynos9810-sleep-watch.c
dts=arch/arm64/boot/dts/exynos
dtsi=$dts/exynos9810-crownlte-trial-sleep-watch.dtsi
fwp=$dts/exynos9810-crownlte-int16-fw-path.dtsi

a=$(grep -n 'e9810-sleep-watch-pure-begin' "$h" | cut -d: -f1)
b=$(grep -n 'e9810-sleep-watch-pure-end' "$h" | cut -d: -f1)
[ -n "$a" ] && [ -n "$b" ] && [ "$a" -lt "$b" ] || fail "pure markers"
sed -n "${a},${b}p" "$h" > "$t/pure.h"
cc -std=gnu11 -Wall -Wextra -Werror -O2 -I"$t" \
	-o "$t/t" tools/testing/crownlte/e9810-sleep-watch-test.c

budget=$(sed -n 's/.*samsung,cycle-budget-ms = <\([0-9]*\)>;.*/\1/p' "$dtsi")
[ -n "$budget" ] || fail "no budget in $dtsi"
actions=$(grep -rhoE 'trace_suspend_resume\(TPS\("[A-Za-z_]+"\)' \
	kernel/power kernel/cpu.c drivers/base/power |
	sed 's/.*TPS("\([A-Za-z_]*\)")/\1/')
[ -n "$actions" ] || fail "no suspend_resume actions found"
# shellcheck disable=SC2086
"$t/t" "$budget" $actions

# --- driver structure -----------------------------------------------------
fn() { sed -n "/^static [a-z0-9_ *]*$1(/,/^}/p" "$drv"; }
for f in e9sw_tp_phase e9sw_tp_cb_start e9sw_tp_cb_end e9sw_arm e9sw_disarm \
	e9sw_snapshot e9sw_fire e9sw_stage1 e9sw_stage2 e9sw_cpu_report; do
	[ -n "$(fn $f)" ] || fail "function $f not found"
done
# tracepoint probes and the hard-IRQ paths never sleep or allocate
for f in e9sw_tp_phase e9sw_tp_cb_start e9sw_tp_cb_end e9sw_arm e9sw_disarm \
	e9sw_snapshot e9sw_fire e9sw_stage1 e9sw_stage2 e9sw_cpu_report \
	e9sw_gic_spis e9sw_show_cb e9sw_irq_name e9sw_intid_fmt; do
	if fn $f | grep -qE 'GFP_KERNEL|kmalloc|kzalloc|kcalloc|mutex_|msleep|usleep|might_sleep|schedule\(|wait_for_|(^|[^_])spin_lock'; then
		fail "$f may sleep or uses a sleeping lock"
	fi
done
# the phase probe ignores every non-phase action before doing anything
fn e9sw_tp_phase | grep -A1 'enum e9sw_phase p = e9sw_phase_of(action);' >/dev/null ||
	fail "phase probe does not classify first"
fn e9sw_tp_phase | awk '/if \(p == E9SW_PH_NONE\)/{f=1} f&&/return;/{ok=1; exit} END{exit !ok}' ||
	fail "phase probe does not return on E9SW_PH_NONE"
fn e9sw_tp_phase | awk '/E9SW_PH_NONE/{n=NR} /e9sw_arm\(\)/{a=NR} END{exit !(n && a && n < a)}' ||
	fail "phase probe arms before the NONE check"
# stage 2: report, then the CL0 final stop, then panic (in that order)
fn e9sw_stage2 | awk '/sched_show_task/ && !s{s=NR} /stop_petting_rearm/ && !w{w=NR} /panic\(/ && !p{p=NR}
	END{exit !(s && w && p && s < w && w < p)}' || fail "stage 2 order"
# stage 1 sends the per-CPU report before stage 2 runs (re-armed timer)
fn e9sw_fire | grep -q 'hrtimer_forward_now(t, ms_to_ktime(E9SW_STAGE2_MS));' ||
	fail "stage 2 not delayed"
grep -q 'HRTIMER_MODE_REL_HARD' "$drv" || fail "timer not hard-IRQ"
grep -q 'CLOCK_MONOTONIC' "$drv" || fail "timer not on CLOCK_MONOTONIC"
[ "$(grep -c 'HRTIMER_MODE_REL_HARD' "$drv")" = 2 ] || fail "init/start modes differ"

# --- trial DT wiring ------------------------------------------------------
want=$(sed -n 's/.*bootargs = "\(.*\)";/\1/p' "$fwp")
got=$(sed -n 's/.*bootargs = "\(.*\)";/\1/p' "$dtsi")
[ "$got" = "$want softlockup_panic=1" ] ||
	fail "trial bootargs drift: '$got' vs fw-path '$want'"
grep -q 'samsung,gic = <&{/soc@0/interrupt-controller@10101000}>;' "$dtsi" ||
	fail "gic reference"
# only trial (sleepu) DTS files include it, after the fw-path dtsi
users=$(grep -l 'exynos9810-crownlte-trial-sleep-watch.dtsi' "$dts"/*.dts || true)
[ -n "$users" ] || fail "no DTS includes the trial sleep watch"
for u in $users; do
	case "$u" in *-sleepu*.dts) ;; *) fail "non-trial DTS $u includes it" ;; esac
	awk '/int16-fw-path.dtsi/{f=NR} /trial-sleep-watch.dtsi/{w=NR}
		END{exit !(f && w && f < w)}' "$u" || fail "$u: include order"
done
grep -l 'samsung,exynos9810-trial-sleep-watch' "$dts"/*.dts "$dts"/*.dtsi |
	grep -v 'trial-sleep-watch.dtsi$' && fail "compatible outside the trial dtsi"
echo "e9810-sleep-watch-test.sh: structure and DT wiring OK"
