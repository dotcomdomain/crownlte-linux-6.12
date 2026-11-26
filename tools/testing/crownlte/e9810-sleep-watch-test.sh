#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of the crownlte TRIAL ONLY sleep watch
# (drivers/soc/samsung/exynos9810-sleep-watch.c,
# Documentation/crownlte/sleep-1.md section 19):
#  - the pure block of include/soc/samsung/exynos9810-sleep-watch.h, built
#    with -Wall -Wextra -Werror and run against the trial DT budget and every
#    trace_suspend_resume() action in the tree;
#  - structural checks of the driver and the trial DT wiring, the IRQ name
#    read under desc->lock, the panic notifier, the restart guard's
#    exception for the watch's own panic and the stall-to-reset timeline.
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
wdt=drivers/watchdog/s3c2410_wdt.c
guard=drivers/soc/samsung/exynos9810-diagnostic-restart.c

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
	e9sw_snapshot e9sw_fire e9sw_stage1 e9sw_stage2 e9sw_cpu_report 	e9sw_irq_name e9sw_panic_notify e9sw_wdt_report; do
	[ -n "$(fn $f)" ] || fail "function $f not found"
done
# tracepoint probes and the hard-IRQ paths never sleep or allocate
for f in e9sw_tp_phase e9sw_tp_cb_start e9sw_tp_cb_end e9sw_arm e9sw_disarm \
	e9sw_snapshot e9sw_fire e9sw_stage1 e9sw_stage2 e9sw_cpu_report \
	e9sw_gic_spis e9sw_show_cb e9sw_irq_name e9sw_intid_fmt 	e9sw_panic_notify e9sw_wdt_report; do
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
# stage 2: report, then the proven CL0 final stop and its report, then the
# guard's flag (this panic, this CPU), then panic (in that order)
fn e9sw_stage2 | awk '/sched_show_task/ && !s{s=NR} /stop_petting_rearm/ && !w{w=NR}
	/e9sw_wdt_report\(ret, &proof\)/ && !r{r=NR}
	/WRITE_ONCE\(e9sw_panic_on, smp_processor_id\(\) \+ 1\)/ && !f{f=NR} /panic\(/ && !p{p=NR}
	END{exit !(s && w && r && f && p && s < w && w < r && r < f && f < p)}' || fail "stage 2 order"
[ "$(grep -c 'e9sw_panic_on, ' "$drv")" = 1 ] || fail "e9sw_panic_on written outside stage 2"
# item 3: the action list and its name only under desc->lock (bounded raw
# trylock, hard-IRQ safe), copied out; no unlocked READ_ONCE(desc->action)
fn e9sw_irq_name | awk '/raw_spin_trylock\(&desc->lock\)/ && !t{t=NR} /raw_spin_unlock\(&desc->lock\)/ && !u{u=NR}
	/action/ {if (!a) a=NR; z=NR}
	END{exit !(t && u && a && t < a && z < u)}' || fail "irq name read outside desc->lock"
fn e9sw_irq_name | grep -q 'strscpy(buf, desc->action->name, len);' || fail "irq name not copied"
fn e9sw_irq_name | grep -q 'E9SW_DESC_LOCK_US' || fail "desc->lock wait unbounded"
fn e9sw_irq_name | grep -q 'rcu_read_lock();' || fail "irq_desc lookup outside RCU"
[ "$(grep -cE 'desc->action|irqaction' "$drv")" = "$(fn e9sw_irq_name | grep -cE 'desc->action|irqaction')" ] ||
	fail "an irqaction read outside e9sw_irq_name"
grep -q 'kernel/irq/manage.c' "$drv" || fail "teardown reference"
# item 4: any other panic inside a cycle gets the same proven final stop
fn e9sw_panic_notify | awk '/READ_ONCE\(e9sw.armed\)/ && !a{a=NR} /READ_ONCE\(e9sw_panic_on\)/ && !o{o=NR}
	/stop_petting_rearm/ && !w{w=NR} END{exit !(a && o && w && a < w && o < w)}' ||
	fail "panic notifier gate"
grep -q 'atomic_notifier_chain_register(&panic_notifier_list, &e9sw_panic_nb);' "$drv" ||
	fail "panic notifier not registered"
fn e9sw_panic_notify | grep -q 'return NOTIFY_DONE;' && ! fn e9sw_panic_notify | grep -q NOTIFY_STOP ||
	fail "panic notifier may stop the chain"
# the restart guard's exception: only this panic, on the panic CPU
awk '/^static int diagnostic_restart_guard\(/{f=1} f&&/^}/{exit} f' "$guard" |
	grep -q 'exynos9810_sleep_watch_panicked(cpu)' || fail "guard exception not tied to the watch's panic"
grep -q '#include <soc/samsung/exynos9810-sleep-watch.h>' "$guard" || fail "guard header"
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
# the guard exception: only the trial dtsi sets it, on the diagnostic restart node
awk '/^&\{\/diagnostic-restart@14060000\} \{/{f=1} f&&/samsung,sleep-watch-panic-reset;/{ok=1} f&&/^\};/{f=0}
	END{exit !ok}' "$dtsi" || fail "samsung,sleep-watch-panic-reset not on the restart guard"
grep -l 'samsung,sleep-watch-panic-reset' "$dts"/*.dts "$dts"/*.dtsi |
	grep -v 'trial-sleep-watch.dtsi$' && fail "sleep-watch-panic-reset outside the trial dtsi"
# timeline: the panic=N restart (checked SWRESET) before the CL0 backstop
pt=$(echo "$got" | tr ' ' '\n' | sed -n 's/^panic=\([0-9]*\)$/\1/p')
sus=$(sed -n 's/^#define S3C2410_WDT_SUSPEND_TIMEOUT[[:space:]]*\([0-9]*\).*/\1/p' "$wdt")
grep -q '^#define S3C2410_WDT_BACKSTOP_TIMEOUT[[:space:]]*S3C2410_WDT_SUSPEND_TIMEOUT$' "$wdt" ||
	fail "backstop timeout definition"
[ -n "$pt" ] && [ -n "$sus" ] && [ "$pt" -gt 0 ] && [ $((pt + 15)) -le "$sus" ] ||
	fail "panic=$pt restart not at least 15 s before the CL0 backstop ($sus s)"
echo "e9810-sleep-watch-test.sh: structure and DT wiring OK"
