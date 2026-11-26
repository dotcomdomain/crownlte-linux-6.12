#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Host test of the crownlte TRIAL ONLY sleep watch
# (drivers/soc/samsung/exynos9810-sleep-watch.c,
# Documentation/crownlte/sleep-1.md sections 19 and 19.5):
#  - the pure block of include/soc/samsung/exynos9810-sleep-watch.h, built
#    with -Wall -Wextra -Werror and run against the trial DT budget and every
#    trace_suspend_resume() action in the tree: the stall rules on simulated
#    cycles (healthy s2idle waits with CLOCK_MONOTONIC running, slow
#    progressing cycles, stuck callbacks, the r17 stall, withdrawn reports,
#    the cap), the confirmation and the exact-panic binding;
#  - structural checks of the driver and the trial DT wiring: s2idle
#    excluded only through s2idle_enter()'s tracepoints, every timer start
#    under the lock, stage 2 relative to the end of the report, CL0 first in
#    stage 2, the report bounded to the ramoops records, the IRQ name read
#    under desc->lock, the panic notifier's binding, the restart guard's
#    exception (0x41c checked twice, never next to the panic-restart route)
#    and the stall-to-reset timeline;
#  - fix4: the CL0 window (held from the arming to the end of dpm_complete,
#    pets on progress only outside e9sw.lock, the core's ops gated), the
#    stack lines only with CONFIG_STACKTRACE, the panic notifier's report
#    before its CL0 final stop (bounded trylock, no IPI) and the soft
#    lockup binding against kernel/watchdog.c;
#  - fix5: the panic notifier's CL0 final stop (and the own panic's
#    re-assert) before any output or register read of its report; s2idle
#    kept armed only while the sleep platform's trial plan runs
#    (samsung,keep-armed-in-plan-s2idle, told by the plan before every
#    cycle and when it is done).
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
base=$dts/exynos9810-crownlte-romram-v23a.dts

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
	e9sw_snapshot e9sw_fire e9sw_stage1 e9sw_stage2 e9sw_cpu_report \
	e9sw_irq_name e9sw_panic_notify e9sw_wdt_report e9sw_s2idle \
	e9sw_progress e9sw_now e9sw_irq_top e9sw_cpu_line e9sw_panic_report \
	e9sw_task_stacks e9sw_cl0_pet; do
	[ -n "$(fn $f)" ] || fail "function $f not found"
done
# tracepoint probes and the hard-IRQ paths never sleep or allocate
for f in e9sw_tp_phase e9sw_tp_cb_start e9sw_tp_cb_end e9sw_arm e9sw_disarm \
	e9sw_snapshot e9sw_fire e9sw_stage1 e9sw_stage2 e9sw_cpu_report \
	e9sw_gic_spis e9sw_show_cb e9sw_irq_name e9sw_intid_fmt \
	e9sw_panic_notify e9sw_wdt_report e9sw_wdt_reassert e9sw_s2idle \
	e9sw_progress e9sw_irq_top e9sw_cpu_line e9sw_panic_report \
	e9sw_task_stacks e9sw_cl0_pet; do
	if fn $f | grep -qE 'GFP_KERNEL|kmalloc|kzalloc|kcalloc|mutex_|msleep|usleep|might_sleep|schedule\(|wait_for_|(^|[^_])spin_lock'; then
		fail "$f may sleep or uses a sleeping lock"
	fi
done
# the phase probe ignores every non-phase action before doing anything,
# except s2idle_enter()'s machine_suspend with interrupts on
fn e9sw_tp_phase | grep -A1 'enum e9sw_phase p = e9sw_phase_of(action);' >/dev/null ||
	fail "phase probe does not classify first"
fn e9sw_tp_phase | awk '/if \(p == E9SW_PH_NONE\)/{f=1} f&&/return;/{ok=1; exit} END{exit !ok}' ||
	fail "phase probe does not return on E9SW_PH_NONE"
fn e9sw_tp_phase | awk '/E9SW_PH_NONE/{n=NR} /e9sw_arm\(\)/{a=NR} END{exit !(n && a && n < a)}' ||
	fail "phase probe arms before the NONE check"
fn e9sw_tp_phase | tr -d '\n\t' |
	grep -q 'if (e9sw_sleep_action(action) && val == PM_SUSPEND_TO_IDLE &&    !irqs_disabled() && READ_ONCE(e9sw.armed))e9sw_s2idle(start);' ||
	fail "s2idle exclusion not limited to s2idle_enter() with interrupts on"
# fix2 item 1: those tracepoints are s2idle_enter()'s, around the wait
awk '/^static void s2idle_enter\(/{f=1} f&&/^}/{exit} f' kernel/power/suspend.c > "$t/s2e"
grep -q 'trace_suspend_resume(TPS("machine_suspend"), PM_SUSPEND_TO_IDLE, true);' "$t/s2e" &&
	grep -q 'trace_suspend_resume(TPS("machine_suspend"), PM_SUSPEND_TO_IDLE, false);' "$t/s2e" &&
	awk '/PM_SUSPEND_TO_IDLE, true/{a=NR} /swait_event_exclusive/{w=NR} /PM_SUSPEND_TO_IDLE, false/{b=NR}
		END{exit !(a && w && b && a < w && w < b)}' "$t/s2e" ||
	fail "s2idle_enter() tracepoints moved (the awake time relies on them)"
# progress: every phase event and every callback start and end
for f in e9sw_tp_phase e9sw_tp_cb_start e9sw_tp_cb_end; do
	fn $f | grep -q 'e9sw_progress(e9sw_now());' || fail "$f is no progress event"
done
fn e9sw_s2idle | grep -q 'e9sw_clk_wake(&e9sw.clk, now);' || fail "s2idle wake not progress"
fn e9sw_s2idle | grep -q 'hrtimer_try_to_cancel(&e9sw.timer);' || fail "s2idle sleep keeps the timer"
fn e9sw_s2idle | grep -q 'hrtimer_cancel(' && fail "hrtimer_cancel under e9sw.lock"
# every timer start under e9sw.lock; never restarted from the callback's return
awk '/raw_spin_lock_irqsave\(&e9sw.lock/{l=1} /raw_spin_unlock_irqrestore\(&e9sw.lock/{l=0}
	/^[[:space:]]*(\/\*|\*)/{next} /hrtimer_start\(/{n++; if (!l) bad=1} END{exit !(n >= 5 && !bad)}' "$drv" ||
	fail "an hrtimer_start outside e9sw.lock"
grep -qE 'HRTIMER_RESTART|hrtimer_forward|hrtimer_set_expires' "$drv" &&
	fail "the timer is restarted outside hrtimer_start under the lock"
[ "$(grep -oE 'HRTIMER_MODE_[A-Z_]+' "$drv" | sort -u)" = HRTIMER_MODE_REL_HARD ] ||
	fail "timer modes differ from HRTIMER_MODE_REL_HARD"
grep -q 'hrtimer_init(&e9sw.timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL_HARD);' "$drv" ||
	fail "timer not hard-IRQ CLOCK_MONOTONIC"
fn e9sw_fire | awk '/raw_spin_lock_irqsave/ && !l{l=NR} /hrtimer_is_queued\(t\)/ && !q{q=NR}
	/e9sw.clk.asleep/ && !s{s=NR} END{exit !(l && q && s && l < q && l < s)}' ||
	fail "callback does not check asleep and a queued restart under the lock"
# fix2 item 7: stage 2 relative to the end of the report
fn e9sw_fire | awk '/e9sw_stage1\(\);/{s=NR} /hrtimer_start\(t, ms_to_ktime\(E9SW_STAGE2_MS\),/{h=NR}
	END{exit !(s && h && s < h)}' || fail "stage 2 not relative to the end of the report"
fn e9sw_fire | grep -q 'e9sw_still_stuck(e9sw.report_seq, e9sw.seq,' ||
	fail "stage 2 does not confirm the stall"
fn e9sw_disarm | awk '/raw_spin_unlock_irqrestore/{u=NR} /hrtimer_cancel\(&e9sw.timer\);/{c=NR}
	END{exit !(u && c && u < c)}' || fail "disarm cancels under the lock"
# stage 2: CL0 first (its lines reserved), then the report, the stacks, the
# re-assert of CL0 (fix3), the flag, the panic
fn e9sw_stage2 | awk '/atomic_add\(E9SW_WDT_RESERVE, &e9sw_out\);/ && !v{v=NR}
	/stop_petting_rearm/ && !w{w=NR} /e9sw_wdt_report\(ret, &proof\)/ && !r{r=NR}
	/e9sw_show_cb\("in flight"/ && !i{i=NR} /e9sw_task_stacks\(show, nf, pm_task\);/ && !s{s=NR}
	/e9sw_wdt_reassert\("sleep watch: before its panic"\);/ && !x{x=NR}
	/WRITE_ONCE\(e9sw_panic_cpu, smp_processor_id\(\) \+ 1\)/ && !f{f=NR} /panic\("%s", e9sw_panic_msg\)/ && !p{p=NR}
	/e9sw_emit|pr_emerg/ && !e{e=NR}
	END{exit !(v && w && r && i && s && x && f && p && v < w && w < r && r < i && i < s && s < x && x < f && f < p && e >= r)}' ||
	fail "stage 2 order (CL0 first, re-assert last)"
# nothing printed, no stack taken, under the raw lock in stage 2
fn e9sw_stage2 | awk '/raw_spin_lock_irqsave/{l=1} /raw_spin_unlock_irqrestore/{l=0}
	l && /e9sw_emit|pr_emerg|stack_trace_save|e9sw_show_cb|e9sw_wdt_reassert/{bad=1} END{exit bad}' ||
	fail "stage 2 prints under the raw lock"
# fix3 item 7: stacks as bounded lines through e9sw_emit (bytes counted), never
# a whole-stack dump
grep -qE 'sched_show_task|show_stack|dump_stack' "$drv" && fail "an unbounded stack dump"
fn e9sw_task_stacks | grep -q 'n = stack_trace_save_tsk(show\[i\].task, ent, ARRAY_SIZE(ent), 0);' &&
	fn e9sw_task_stacks | grep -q 'unsigned long ent\[E9SW_STACK_DEPTH\];' &&
	fn e9sw_task_stacks | grep -q 'e9sw_emit("stack %s:%d:%s\\n", show\[i\].task->comm,' ||
	fail "stack lines not bounded or not through e9sw_emit"
fn e9sw_task_stacks | grep -q 'stacks < E9SW_STACKS' || fail "stacks not capped"
# fix4 item 2: the stack API only with CONFIG_STACKTRACE (undeclared without)
[ "$(grep -c 'stack_trace_save' "$drv")" = 1 ] || fail "stack API used outside e9sw_task_stacks"
fn e9sw_task_stacks | awk '/^#ifdef CONFIG_STACKTRACE$/{a=NR} /stack_trace_save_tsk/{s=NR} /^#else$/{e=NR}
	/^#endif$/{z=NR} /CONFIG_STACKTRACE off/{o=NR} END{exit !(a && s && e && z && o && a < s && s < e && e < o && o < z)}' ||
	fail "stack lines not guarded by CONFIG_STACKTRACE"
# the re-assert line is printed outside the bound: reserved (three wdt lines)
res=$(sed -n 's/^#define E9SW_WDT_RESERVE[[:space:]]*\([0-9]*\).*/\1/p' "$drv")
[ -n "$res" ] && [ "$res" -ge $((3 * 320)) ] || fail "E9SW_WDT_RESERVE $res too small"
fn e9sw_wdt_reassert | grep -q 's3c2410wdt_crownlte_stop_petting_rearm(when, &p);' ||
	fail "re-assert not through the recovery"
# the report lines go through the output bound
for f in e9sw_cpu_report e9sw_gic_spis e9sw_stage1 e9sw_show_cb e9sw_wdt_report \
	e9sw_cpu_line e9sw_irq_top e9sw_panic_report e9sw_task_stacks; do
	fn $f | grep -q 'pr_emerg' && fail "$f prints outside the output bound"
done
grep -q 'atomic_add_return(len + E9SW_LINE_OVERHEAD, &e9sw_out) >' "$drv" ||
	fail "e9sw_emit not bounded"
outmax=$(sed -n 's/^#define E9SW_OUT_MAX[[:space:]]*\([0-9]*\).*/\1/p' "$drv")
rec=$(sed -n 's/.*record-size = <\(0x[0-9a-f]*\)>;.*/\1/p' "$base")
con=$(sed -n 's/.*console-size = <\(0x[0-9a-f]*\)>;.*/\1/p' "$base")
[ -n "$outmax" ] && [ -n "$rec" ] && [ -n "$con" ] || fail "output bound or ramoops sizes"
# the report and ~3 KiB of panic output fit the smaller record
[ $((outmax + 3072)) -le $((rec)) ] && [ $((outmax + 3072)) -le $((con)) ] ||
	fail "report bound $outmax does not fit the ramoops records ($rec/$con)"
[ "$(grep -c 'WRITE_ONCE(e9sw_panic_cpu, ' "$drv")" = 1 ] || fail "e9sw_panic_cpu written outside stage 2"
[ "$(grep -c 'WRITE_ONCE(e9sw_panic_bound, ' "$drv")" = "$(fn e9sw_panic_notify | grep -c 'WRITE_ONCE(e9sw_panic_bound, ')" ] ||
	fail "e9sw_panic_bound written outside the panic notifier"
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
# fix2 item 5: the notifier binds the exception to the exact message first;
# any other panic unbinds it, and inside a cycle gets the CL0 final stop
fn e9sw_panic_notify | awk '/armed = READ_ONCE\(e9sw.armed\);/ && !r{r=NR}
	/e9sw_panic_kind\(READ_ONCE\(e9sw_panic_cpu\), cpu, msg,/ && !b{b=NR}
	/WRITE_ONCE\(e9sw_panic_bound, cpu \+ 1\)/ && !s{s=NR}
	/WRITE_ONCE\(e9sw_panic_bound, 0\)/ && !u{u=NR}
	/if \(armed\) \{/ && !a{a=NR} /stop_petting_rearm/ && !w{w=NR}
	END{exit !(r && b && s && u && a && w && r < b && b < s && s < u && u < a && a < w)}' ||
	fail "panic notifier binding/gate"
# fix4 item 3: the soft lockup binding uses the exact context; inside a
# cycle the compact report comes first, then CL0; the report never waits
fn e9sw_panic_notify | tr -d '\n\t ' |
	grep -q 'kind=e9sw_panic_kind(READ_ONCE(e9sw_panic_cpu),cpu,msg,e9sw_panic_msg,armed,in_hardirq(),test_taint(TAINT_SOFTLOCKUP));' ||
	fail "soft lockup binding context"
fn e9sw_panic_notify | awk '/if \(kind == E9SW_PANIC_SOFTLOCKUP\) \{/{k=NR}
	/WRITE_ONCE\(e9sw_panic_bound, cpu \+ 1\)/{n++; last=NR} END{exit !(k && n == 2 && k < last)}' ||
	fail "soft lockup kind does not bind"
# fix5: inside a cycle the CL0 final stop first (before any output, any
# register read of the report), its lines reserved, then the report
fn e9sw_panic_notify | awk '/if \(armed\) \{/ && !a{a=NR}
	/stop_petting_rearm\("sleep watch: panic in a sleep cycle"/ && !w{w=NR}
	/atomic_set\(&e9sw_out, E9SW_WDT_RESERVE\);/ && !o{o=NR} /e9sw_wdt_report\(ret, &proof\);/ && !x{x=NR}
	/if \(!armed\)/ && !g{g=NR} /e9sw_panic_report\(cpu\);/ && !p{p=NR}
	END{exit !(a && w && o && x && g && p && a < w && w < o && o < x && x < g && g < p)}' ||
	fail "CL0 final stop not before the panic report"
fn e9sw_panic_notify | awk '/if \(kind == E9SW_PANIC_OWN\)/{f=1} f && /^\t}$/{f=0; next} f{next}
	/stop_petting_rearm\("sleep watch: panic in a sleep cycle"/{exit} /^[[:space:]]*(\/\*|\*)/{next}
	/pr_emerg|e9sw_emit|e9sw_panic_report|e9sw_cpu_line|e9sw_gic_spis|readl|e9sw_wdt_report/{bad=1} END{exit bad}' ||
	fail "output or a register read before the panic notifier's CL0 final stop"
grep -q 'atomic_set(&e9sw_out, 2 \* E9SW_WDT_RESERVE)' "$drv" && fail "old report-first bound"
grep -q '^#define E9SW_SOFTLOCKUP_MSG	"softlockup: hung tasks"$' "$h" || fail "soft lockup message define"
awk '/add_taint\(TAINT_SOFTLOCKUP, LOCKDEP_STILL_OK\);/{t=NR} /if \(softlockup_panic\)/{c=NR}
	/panic\("softlockup: hung tasks"\);/{p=NR} END{exit !(t && c && p && t < c && c == p - 1)}' kernel/watchdog.c ||
	fail "kernel/watchdog.c soft lockup panic differs from the binding"
fn e9sw_panic_report | grep -qE 'smp_call_function|raw_spin_lock|spin_lock\(|wait_for|udelay\(10' &&
	fail "panic report may wait on a stopped CPU"
fn e9sw_panic_report | grep -q 'raw_spin_trylock(&e9sw.lock)' &&
	fn e9sw_panic_report | grep -q 'us < E9SW_DESC_LOCK_US' ||
	fail "panic report lock not a bounded trylock"
fn e9sw_panic_report | awk '/e9sw_cpu_line\(\);/{c=NR} /e9sw_irq_top\(cpu, buf, sizeof\(buf\)\);/{t=NR}
	/e9sw_gic_spis\(false\);/{g=NR} /e9sw_show_cb\("in flight"/{f=NR} END{exit !(c && t && g && f && c < t && t < g && g < f)}' ||
	fail "panic report content/order"
# fix6 (sleep-1.md 20.3): both reports always have an "in flight:" line (r18
# had none: no callback ran) and the counts; the PM task is the one of the
# last device phase event, recorded under the lock. uart-a fix2 (Sol R1-5,
# 20.6): the PM task's stack comes first, then the in-flight tasks' stacks,
# which leave the PM task out, so the stack quota cannot skip it
for f in e9sw_stage2 e9sw_panic_report; do
	fn $f | awk '/e9sw_show_cb\("in flight"/ && !i{i=NR} /e9sw_emit\("in flight: none /{n=NR}
		/device PM callbacks in flight/{c=NR} /e9sw_task_stacks\(show, nf, pm_task\);/{s=NR}
		/pm_task = e9sw_pm_task_stack\(pm_pid, show, nf\);/{p=NR}
		/e9sw_task_stacks\(show, nf\)/{old=NR}
		END{exit !(i && n && c && s && p && !old && i < n && n < c && c < p && p < s)}' ||
		fail "$f: in-flight part (fix6, PM task first: fix2)"
done
fn e9sw_task_stacks | grep -qF 'if (show[i].task == skip || task_curr(show[i].task))' ||
	fail "in-flight stacks do not leave the PM task out"
fn e9sw_pm_task_stack | awk '/return NULL;/{z++} /return pm.task;/{r++}
	/inflight \? "in a device PM callback \(listed above\)"/{l=1}
	/its stack is above/{old=1} END{exit !(z == 1 && r == 2 && l && !old)}' ||
	fail "PM task: its stack is not always printed when it is in flight"
fn e9sw_panic_report | grep -qF 'e9sw_emit("in flight: not read (watch state busy)' ||
	fail "panic report: no line when the watch state is busy"
fn e9sw_tp_phase | awk '/raw_spin_lock_irqsave/{l=1} /raw_spin_unlock_irqrestore/{l=0}
	l && /e9sw.pm_pid = task_pid_nr\(current\);/{ok=1} END{exit !ok}' ||
	fail "PM task not recorded under the lock"
fn e9sw_pm_task_stack | grep -q 'find_pid_ns(pid, &init_pid_ns)' &&
	fn e9sw_pm_task_stack | grep -q 'e9sw_task_stacks(&pm, 1, NULL);' ||
	fail "PM task stack not through the bounded stack lines"
fn e9sw_pm_task_stack | grep -qE 'pr_emerg|GFP_KERNEL|mutex_|(^|[^_])spin_lock' &&
	fail "PM task stack prints unbounded or may sleep"
# fix4 item 1: the CL0 window from the arming to the end of dpm_complete;
# progress pets only outside e9sw.lock; the ops of the watchdog core gated
fn e9sw_arm | awk '/s3c2410wdt_crownlte_sleep_hold\(true\);/{h=NR} /WRITE_ONCE\(e9sw.armed, true\);/{a=NR}
	END{exit !(h && a && h < a)}' || fail "window not held before arming"
fn e9sw_disarm | awk '/hrtimer_cancel\(&e9sw.timer\);/{c=NR} /s3c2410wdt_crownlte_sleep_hold\(false\);/{h=NR}
	END{exit !(c && h && c < h)}' || fail "window not released after the timer"
code() { grep -vE '^[[:space:]]*(/\*|\*)' "$drv"; }
[ "$(code | grep -c 's3c2410wdt_crownlte_sleep_hold(')" = 2 ] || fail "window held or released elsewhere"
[ "$(code | grep -c 's3c2410wdt_crownlte_hold_pet(')" = 1 ] &&
	fn e9sw_cl0_pet | grep -q 's3c2410wdt_crownlte_hold_pet();' || fail "progress pet outside e9sw_cl0_pet"
for f in e9sw_tp_phase e9sw_tp_cb_start e9sw_tp_cb_end; do
	fn $f | grep -q 'pet = e9sw_progress(e9sw_now());' || fail "$f: progress does not decide the pet"
done
for f in e9sw_tp_phase e9sw_tp_cb_start e9sw_tp_cb_end e9sw_s2idle; do
	fn $f | awk '/raw_spin_unlock_irqrestore\(&e9sw.lock/{u=NR} /e9sw_cl0_pet\(pet\);/{p=NR}
		END{exit !(u && p && u < p)}' || fail "$f: no CL0 pet after the unlock"
done
awk '/raw_spin_lock_irqsave\(&e9sw.lock/{l=1} /raw_spin_unlock_irqrestore\(&e9sw.lock/{l=0}
	/^[[:space:]]*(\/\*|\*)/{next} /e9sw_cl0_pet\(pet\)/ && l{bad=1} END{exit bad}' "$drv" ||
	fail "CL0 pet under e9sw.lock"
fn e9sw_progress | grep -q 'if (!e9sw_pet_due(now, e9sw.pet_t))' || fail "progress pet not rate-limited"
tr -d '\n\t' < "$drv" | grep -q 'e9sw.hold_s = s3c2410wdt_crownlte_hold_setup(e9sw_hold_timeout_s(e9sw.budget_ms));' ||
	fail "window count not set up from the budget"
awk '/^static const struct watchdog_ops s3c2410wdt_ops = \{/{f=1} f&&/^\};/{f=0} f' "$wdt" > "$t/ops"
grep -q '\.start = s3c2410wdt_ops_start,' "$t/ops" && grep -q '\.ping = s3c2410wdt_ops_ping,' "$t/ops" &&
	grep -q '\.stop = s3c2410wdt_ops_stop,' "$t/ops" && grep -q '\.set_timeout = s3c2410wdt_ops_set_timeout,' "$t/ops" ||
	fail "watchdog core ops not gated by the window"
# fix3 item 3: the watch's own panic re-asserts CL0 in the notifier too
fn e9sw_panic_notify | awk '/WRITE_ONCE\(e9sw_panic_bound, cpu \+ 1\)/ && !s{s=NR}
	/e9sw_wdt_reassert\("sleep watch: in its panic"\);/ && !x{x=NR}
	/pr_emerg\("the watch.s own panic/ && !m{m=NR}
	/WRITE_ONCE\(e9sw_panic_bound, 0\)/ && !u{u=NR}
	END{exit !(s && x && m && u && s < x && x < m && m < u)}' || fail "own panic without the CL0 re-assert first"
fn e9sw_panic_notify | grep -q 'e9sw_panic_on\|smp_processor_id() + 1' && fail "binding by CPU only"
grep -q 'atomic_notifier_chain_register(&panic_notifier_list, &e9sw_panic_nb);' "$drv" ||
	fail "panic notifier not registered"
fn e9sw_panic_notify | grep -q 'return NOTIFY_DONE;' && ! fn e9sw_panic_notify | grep -q NOTIFY_STOP ||
	fail "panic notifier may stop the chain"
grep -q 'e9sw.token = get_random_u64();' "$drv" && grep -q '(TRIAL ONLY, %016llx)' "$drv" ||
	fail "panic message without this boot's token"
# the restart guard's exception: only the bound panic, on the panic CPU
awk '/^static int diagnostic_restart_guard\(/{f=1} f&&/^}/{exit} f' "$guard" |
	grep -q 'exynos9810_sleep_watch_panicked(cpu)' || fail "guard exception not tied to the watch's panic"
grep -q '#include <soc/samsung/exynos9810-sleep-watch.h>' "$guard" || fail "guard header"
# fix2 item 4: 0x41c checked before and after the DFD preparation
awk '/^static void diagnostic_sleep_watch_panic_reset\(/{f=1} f&&/^}/{exit} f' "$guard" > "$t/swr"
awk '/CPU_RESET_DISABLE_FROM_SOFTRESET\)\) &/{c[++n]=NR} /diagnostic_dfd_prepare\(ctx\)/{d=NR}
	/writel\(1, ctx->pmu \+ SWRESET\)/{s=NR}
	END{exit !(n == 2 && d && s && c[1] < d && d < c[2] && c[2] < s)}' "$t/swr" ||
	fail "0x41c not checked before and after the DFD preparation"
grep -q '^#define CPU_RESET_DISABLE_PEND 0x3$' "$guard" || fail "0x41c PEND mask"
# fix2 item 4: never next to the trial panic-restart route
awk '/^static const char \*diagnostic_sleep_watch_refusal\(/{f=1} f&&/^}/{exit} f' "$guard" > "$t/ref"
grep -q 'of_property_read_bool(np, TRIAL_PANIC_RESET_MARKER)' "$t/ref" &&
	grep -q 'IS_ENABLED(CONFIG_CROWNLTE_TRIAL_PANIC_RESET)' "$t/ref" &&
	grep -q '^#define TRIAL_PANIC_RESET_MARKER "samsung,trial-panic-reset"$' "$guard" ||
	fail "route exclusion"
tr -d '\n\t' < "$guard" | grep -q 'ctx->sleep_watch_panic_reset =of_property_read_bool(dev->of_node, "samsung,sleep-watch-panic-reset") &&!diagnostic_sleep_watch_refusal(dev->of_node);' ||
	fail "exception set up without the refusal check"
# a DTS and everything it includes, recursively
closure() {
	printf '%s\n' "$1"
	for i in $(sed -n 's/^#include "\(.*\)"$/\1/p' "$1"); do
		if [ -f "$dts/$i" ]; then closure "$dts/$i"; fi
	done
}
for u in $(grep -l 'exynos9810-crownlte-trial-sleep-watch.dtsi' "$dts"/*.dts || true); do
	hits=$(closure "$u" | sort -u |
		xargs grep -lE '^[[:space:]]*samsung,trial-panic-reset[[:space:]]*;' || true)
	[ -z "$hits" ] || fail "$u: the sleep watch next to the trial panic-restart marker ($hits)"
	closure "$u" | grep -q 'exynos9810-crownlte-int16-fw-path.dtsi$' ||
		fail "$u: include closure not followed"
done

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
# fix3/fix5: CL0 kept armed through s2idle in the trial only (its dtsi), on
# the guarded CL0 node, and only while the trial plan runs (never the
# unconditional keep-armed-in-suspend); deep as in the daily sleep1.dtsi
awk '/^&\{\/soc@0\/watchdog@10050000\} \{/{f=1} f&&/samsung,keep-armed-in-plan-s2idle;/{p=1}
	f&&/samsung,keep-armed-in-deep-suspend;/{d=1} f&&/^\};/{f=0} END{exit !(p && d)}' "$dtsi" ||
	fail "CL0 not kept armed through plan s2idle and deep in the trial"
grep -q 'samsung,keep-armed-in-suspend;' "$dtsi" && fail "trial keeps CL0 armed in every s2idle"
grep -q 'samsung,keep-armed-in-suspend' "$dts/exynos9810-crownlte-sleep1.dtsi" &&
	fail "keep-armed-in-suspend in the daily sleep1.dtsi"
grep -l 'samsung,keep-armed-in-plan-s2idle' "$dts"/*.dts "$dts"/*.dtsi |
	grep -v 'trial-sleep-watch.dtsi$' && fail "keep-armed-in-plan-s2idle outside the trial dtsi"
# fix5: the plan tells the watchdog before every cycle and when it is done;
# the watchdog's suspend keeps s2idle armed only on that
slp=drivers/soc/samsung/exynos9810-sleep.c
awk '/^static void e9s_plan_prepare\(/{f=1} f&&/^}/{exit} f' "$slp" |
	awk '/s3c2410wdt_crownlte_plan_s2idle\(e9s_plan_running\(\)\);/{c=NR} /if \(p->done\) \{/{d=NR}
	END{exit !(c && d && c < d)}' || fail "plan does not tell the watchdog before every cycle"
awk '/^static void e9s_plan_post\(/{f=1} f&&/^}/{exit} f' "$slp" |
	awk '/p->done = true;/{d=NR} /s3c2410wdt_crownlte_plan_s2idle\(false\);/{c=NR} END{exit !(c && d && d < c)}' ||
	fail "plan done not told to the watchdog"
[ "$(grep -c 's3c2410wdt_crownlte_plan_s2idle(' "$slp")" = 2 ] || fail "plan_s2idle called elsewhere"
awk '/^static bool s3c2410wdt_plan_keeps_armed\(/{f=1} f&&/^}/{exit} f' "$wdt" | tr -d '\n\t ' |
	grep -q 'keep=wdt->keep_armed_plan&&wdt->plan_s2idle&&pm_suspend_target_state==PM_SUSPEND_TO_IDLE;' ||
	fail "plan keep-armed rule"
grep -q 'samsung,keep-armed-in-plan-s2idle' "$wdt" || fail "plan keep-armed property not parsed"
grep -q '^&{/soc@0/watchdog@10050000} {$' "$dts/exynos9810-crownlte-sleep1.dtsi" ||
	fail "watchdog node path differs from sleep1.dtsi's"
# timeline: the panic=N restart (checked SWRESET) before the CL0 backstop
pt=$(echo "$got" | tr ' ' '\n' | sed -n 's/^panic=\([0-9]*\)$/\1/p')
sus=$(sed -n 's/^#define S3C2410_WDT_SUSPEND_TIMEOUT[[:space:]]*\([0-9]*\).*/\1/p' "$wdt")
grep -q '^#define S3C2410_WDT_BACKSTOP_TIMEOUT[[:space:]]*S3C2410_WDT_SUSPEND_TIMEOUT$' "$wdt" ||
	fail "backstop timeout definition"
[ -n "$pt" ] && [ -n "$sus" ] && [ "$pt" -gt 0 ] && [ $((pt + 15)) -le "$sus" ] ||
	fail "panic=$pt restart not at least 15 s before the CL0 backstop ($sus s)"
# uart-a fix2 (Sol R1-5): the stack lines themselves, run against mocked
# tasks (e9810-sleep-watch-stack-test.c): the PM task's stack first and
# always, the in-flight quota for the others
{
	sed -n '/^#define E9SW_\(LINE\|NAME\|STACKS\|STACK_DEPTH\)[[:space:]]/p' "$drv"
	sed -n '/^struct e9sw_cb {$/,/^};$/p' "$drv"
	fn e9sw_task_stacks
	fn e9sw_pm_task_stack
} > "$t/watch-stacks.h"
[ "$(grep -c '^#define E9SW_' "$t/watch-stacks.h")" = 4 ] || fail "stack test constants"
cc -std=gnu11 -Wall -Wextra -Werror -Wno-unused-parameter -Wno-format -O2 -I"$t" \
	-o "$t/stacks" tools/testing/crownlte/e9810-sleep-watch-stack-test.c ||
	fail "stack test build"
"$t/stacks" || fail "stack test"
echo "e9810-sleep-watch-test.sh: structure and DT wiring OK"
