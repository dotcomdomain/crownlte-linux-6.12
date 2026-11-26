// SPDX-License-Identifier: GPL-2.0-only
/*
 * crownlte TRIAL ONLY: watch every system sleep cycle so that a stuck
 * suspend or resume ends in a stored panic and a reset instead of a dark
 * phone (Documentation/crownlte/sleep-1.md sections 19 and 19.5: the r17
 * hang).
 *
 * Bound only by the trial DT node "samsung,exynos9810-trial-sleep-watch"
 * (exynos9810-crownlte-trial-sleep-watch.dtsi), never by a daily DTB.
 *
 * Cycle watchdog. From dpm_prepare to the end of dpm_complete the watch
 * keeps the cycle's awake time (struct e9sw_clock): CLOCK_MONOTONIC outside
 * s2idle_enter(), where the platform legitimately waits for its wake event
 * (and CLOCK_MONOTONIC runs on if a CPU fell back to ordinary idle); a
 * deep cycle's firmware sleep is outside CLOCK_MONOTONIC anyway. A cycle is
 * stuck after the trial DT budget of awake time without PM progress (a
 * device phase or a device PM callback starting or ending, s2idle_enter()
 * returning), or after E9SW_CAP_MS of awake time in all (e9sw_verdict()).
 * An hrtimer on CLOCK_MONOTONIC checks it, stopped while asleep. It runs
 * in hard interrupt context: it also runs on a CPU that is livelocked in
 * the GIC-400 handler loop, where only hard interrupt handlers still run
 * (r17: CPU0 never left one interrupt entry, its hrtimers ran, nothing else
 * did). On a stuck verdict it prints a stall report; E9SW_STAGE2_MS later
 * (counted from the end of the report) it acts only if there was still no
 * PM progress (else the report is withdrawn and watching goes on): first
 * the CL0 watchdog's proven final stop (s3c2410wdt_crownlte_stop_petting_rearm():
 * CL0 owned by the recovery for good, its own backstop tick, WTDAT and a
 * WTCNT reload written whatever it finds, PMU routing on, a counter that
 * s2idle stopped or a deep sleep lost switched back on, WTCNT seen counting
 * down; never blocks), then the rest of the report, then a re-assert of
 * the same (a watchdog section that wrote after the first proof is undone)
 * and a panic whose message carries this boot's random token; the panic
 * notifier re-asserts once more with the other CPUs stopped. ramoops stores the
 * dmesg tail; the panic=30 restart reaches the restart guard, which for
 * this panic only (bound by the panic notifier to that exact message on
 * that CPU: exynos9810_sleep_watch_panicked(); trial DT
 * samsung,sleep-watch-panic-reset) issues its checked PMU SWRESET with the
 * normal INFORM2/INFORM3; if it refuses or the SoC does not reset, the CL0
 * watchdog resets it at the end of its backstop timeout. Either reset boots
 * normally: the shim returns to Lineage.
 *
 * Any other panic inside a cycle (softlockup_panic, an oops, an SError)
 * first gets the same proven CL0 final stop from the panic notifier (fix5:
 * before any output or register read, so a report that stalls cannot cost
 * the reset), then a compact CPU/GIC report (the panic CPU's line, the
 * others' stop state and busiest IRQs, the SPIs, the callbacks in flight:
 * softlockup_panic=1 panics an r17-type stall at 20-24 s, before the
 * budget). The
 * soft lockup detector's own panic inside a cycle is bound like the watch's
 * (exact message, hard interrupt context, TAINT_SOFTLOCKUP, a cycle armed:
 * e9sw_panic_kind()), so the guard's checked SWRESET returns the phone at
 * panic=30; every other one has its restart refused and CL0 resets.
 *
 * CL0 window: from the arming at dpm_prepare to the end of dpm_complete the
 * watchdog core and user space can no longer reload, start, stop or retime
 * CL0 (s3c2410wdt_crownlte_sleep_hold()): a cycle stuck while a CPU still
 * runs timers (a missed s2idle wake, with this timer stopped in
 * s2idle_enter()) would otherwise be kept alive by the core's pings. CL0
 * runs on budget + E9SW_CL0_MARGIN_MS there and is reloaded only on PM
 * progress (at most every E9SW_PET_MS) and by its own suspend and resume,
 * so it resets a cycle without progress, after the watch's own report.
 * At the end of the window CL0 is reloaded on that count; the run-time
 * timing comes back with the watchdog core's next ping (fix5). s2idle
 * keeps CL0 counting only while the sleep platform's trial plan runs
 * (samsung,keep-armed-in-plan-s2idle, fix5); after it, s2idle stops CL0
 * as in the daily kernel.
 *
 * Stall report, at most E9SW_OUT_MAX bytes so that it and the panic fit the
 * 16 KiB ramoops records, in priority order: the verdict and PM phase, one
 * line per online CPU from that CPU (interrupted context, GICC_HPPIR/RPR,
 * its banked SGI/PPI pending and active bits, its most frequent interrupts
 * since dpm_prepare), the SPIs pending+enabled or active in the distributor
 * with their Linux IRQ and handler; at stage 2 the CL0 proof first, then
 * the CPUs that did not answer, the device PM callbacks still running, the
 * last completed ones and at most E9SW_STACKS task stacks of at most
 * E9SW_STACK_DEPTH frames, one line each.
 *
 * Progress, deep cycles only: one line per device phase start, one per
 * callback on the way back that took >= 2 ms or failed (at most 24 per
 * cycle), and a summary at the end of dpm_complete.
 *
 * Every probe runs from the PM core's tracepoints (preemption off) and
 * never sleeps. Nothing here runs for the tracepoints the core fires with
 * interrupts off (a deep machine_suspend, CPU_OFF): only the device phase
 * actions and s2idle_enter()'s machine_suspend (interrupts on) are acted on.
 */

#define pr_fmt(fmt) "sleep watch: " fmt

#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/hardirq.h>
#include <linux/hrtimer.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqchip/arm-gic.h>
#include <linux/irqdesc.h>
#include <linux/irqdomain.h>
#include <linux/irqflags.h>
#include <linux/irqnr.h>
#include <linux/kernel_stat.h>
#include <linux/ktime.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/panic.h>
#include <linux/panic_notifier.h>
#include <linux/percpu.h>
#include <linux/pid.h>
#include <linux/pid_namespace.h>
#include <linux/platform_device.h>
#include <linux/random.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/sched/clock.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <linux/spinlock.h>
#include <linux/sprintf.h>
#include <linux/stacktrace.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <linux/timekeeping.h>

#include <asm/irq_regs.h>
#include <asm/ptrace.h>

#include <trace/events/power.h>

#include <soc/samsung/crownlte-wdt.h>
#include <soc/samsung/exynos9810-sleep-watch.h>

#define E9SW_STAGE2_MS		300
#define E9SW_FLIGHT		32
#define E9SW_RING		32
#define E9SW_NAME		40
#define E9SW_TOP		3
#define E9SW_SPI_MAX		12
#define E9SW_IRQ_SLACK		256
#define E9SW_DESC_LOCK_US	1000	/* bound for one irq_desc lock */
#define E9SW_LINE		320	/* one report line */
/*
 * Report output bound: the console and dmesg ramoops records are 16 KiB
 * each (the dmesg one deflated); the panic after the report needs ~3 KiB
 * (message, the panic CPU's stack, the stop of the other CPUs, the restart
 * guard's lines). Each line is counted with its timestamp and prefix.
 */
#define E9SW_OUT_MAX		10240
#define E9SW_LINE_OVERHEAD	32
/*
 * Printed outside e9sw_emit(), reserved up front: the s3c2410-wdt lines of
 * the final stop and of the re-assert before the panic, and that
 * re-assert's own CL0 line (e9sw_wdt_reassert()).
 */
#define E9SW_WDT_RESERVE	1024
#define E9SW_SHOW_FLIGHT	8	/* in-flight callbacks listed */
#define E9SW_SHOW_DONE		6	/* last completed callbacks listed */
#define E9SW_STACKS		4	/* task stack lines, if the bound allows */
#define E9SW_STACK_DEPTH	10	/* frames per stack line */
#define E9SW_PANIC_MSG		128

struct e9sw_cb {
	struct device *dev;		/* in flight: the callback's device */
	struct task_struct *task;	/* in flight: who runs it; NULL = free */
	u64 t0, dt;			/* local_clock() ns */
	int err;
	u8 phase;
	s16 cpu;
	char name[E9SW_NAME];		/* "<driver> <device>" */
};

enum e9sw_stage {
	E9SW_WATCHING,
	E9SW_REPORTED,			/* stage 1 done, confirming */
	E9SW_ACTING,			/* stage 2: final stop and panic */
};

static struct e9sw {
	void __iomem *gicd, *gicc;
	struct irq_domain *gic_domain;
	unsigned int gic_lines;
	u32 budget_ms;
	u64 budget_ns, cap_ns;
	u64 token;			/* this boot's, in the panic message */
	int hold_s;			/* CL0 timeout in the window, s */
	struct hrtimer timer;
	raw_spinlock_t lock;		/* everything below */
	bool armed, deep;
	enum e9sw_stage stage;
	bool overlong;			/* the report was for the cap */
	unsigned int cycle;
	struct e9sw_clock clk;
	unsigned int seq;		/* PM progress events this cycle */
	u64 pet_t;			/* e9sw_now() of the last CL0 progress pet */
	unsigned int report_seq;	/* seq at the report */
	unsigned int reports, withdrawn;
	u64 phase_t0;			/* local_clock() of the last phase event */
	u8 phase;
	bool phase_open;		/* started, not ended */
	pid_t pm_pid;			/* fix6: the task of the last phase event */
	struct e9sw_cb flight[E9SW_FLIGHT];
	unsigned int flight_lost;	/* starts with no free slot */
	struct e9sw_cb ring[E9SW_RING];
	unsigned int done;		/* completed callbacks this cycle */
	unsigned int cnt[E9SW_NR_PH];
	u64 sum_ns[E9SW_NR_PH];
	unsigned int failed, slow_printed, slow_dropped;
	/* kstat snapshot at dpm_prepare: [irq * nr_cpu_ids + cpu] */
	unsigned int snap_irqs;
	u32 *snap;
} e9sw;

static DEFINE_PER_CPU(call_single_data_t, e9sw_csd);
static DEFINE_PER_CPU(bool, e9sw_answered);
/* report output so far (bytes, see E9SW_OUT_MAX) and lines dropped */
static atomic_t e9sw_out = ATOMIC_INIT(0);
static atomic_t e9sw_out_dropped = ATOMIC_INIT(0);
/* stage 2 only (one per boot: E9SW_ACTING is entered once) */
static struct e9sw_cb e9sw_show[E9SW_SHOW_FLIGHT + E9SW_SHOW_DONE];
/* the panic notifier's report only (the panic CPU, the others stopped) */
static struct e9sw_cb e9sw_panic_show[E9SW_SHOW_FLIGHT + E9SW_SHOW_DONE];
/* the watch's own panic message, with e9sw.token */
static char e9sw_panic_msg[E9SW_PANIC_MSG];
/* CPU + 1 the watch calls panic(e9sw_panic_msg) on; 0: none */
static int e9sw_panic_cpu;
/* CPU + 1 whose panic is bound to that message (the guard's exception) */
static int e9sw_panic_bound;

/*
 * One report line, if the output bound allows it (else counted as dropped).
 * Any context, also from several CPUs at once (the report IPIs).
 */
static __printf(1, 2) void e9sw_emit(const char *fmt, ...)
{
	char buf[E9SW_LINE];
	va_list ap;
	int len;

	va_start(ap, fmt);
	len = vscnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (atomic_add_return(len + E9SW_LINE_OVERHEAD, &e9sw_out) >
	    E9SW_OUT_MAX) {
		atomic_inc(&e9sw_out_dropped);
		return;
	}
	pr_emerg("%s", buf);
}

static u64 e9sw_now(void)
{
	return ktime_get_mono_fast_ns();
}

/* ------------------------------------------------------------------------ */
/* Interrupt bookkeeping                                                    */
/* ------------------------------------------------------------------------ */

static unsigned int e9sw_irqs(void)
{
	unsigned int n = READ_ONCE(nr_irqs);

	return min(n, e9sw.snap_irqs);
}

/* Process context (dpm_prepare start), preemption off: no allocation. */
static void e9sw_snapshot(void)
{
	unsigned int irq, cpu, n = e9sw_irqs();

	for (irq = 0; irq < n; irq++)
		for_each_possible_cpu(cpu)
			e9sw.snap[irq * nr_cpu_ids + cpu] =
				kstat_irqs_cpu(irq, cpu);
	if (READ_ONCE(nr_irqs) > e9sw.snap_irqs)
		pr_warn("cycle %u: IRQs from %u on are not counted (nr_irqs %u)\n",
			e9sw.cycle, e9sw.snap_irqs, READ_ONCE(nr_irqs));
}

/*
 * Name of @irq for a log line, copied into @buf: its first action's name,
 * else its chip's, "-" without either, "?" without a descriptor. The
 * action list and the name are read under desc->lock, taken by a bounded
 * raw trylock with IRQs off (hard-IRQ safe; "(busy)" if not free within
 * E9SW_DESC_LOCK_US): __free_irq() unlinks an action under that lock
 * before free_irq() returns and its caller may free the name
 * (kernel/irq/manage.c), so a name reached under it is still valid. The
 * descriptor itself is freed only after an RCU grace period.
 */
static const char *e9sw_irq_name(unsigned int irq, unsigned long *hwirq,
				 char *buf, size_t len)
{
	struct irq_desc *desc;
	struct irq_chip *chip;
	unsigned long flags;
	unsigned int us;

	*hwirq = 0;
	rcu_read_lock();
	desc = irq_to_desc(irq);
	if (!desc) {
		rcu_read_unlock();
		return "?";
	}
	*hwirq = desc->irq_data.hwirq;
	local_irq_save(flags);
	for (us = 0; !raw_spin_trylock(&desc->lock); us++) {
		if (us >= E9SW_DESC_LOCK_US) {
			local_irq_restore(flags);
			rcu_read_unlock();
			return "(busy)";
		}
		udelay(1);
	}
	chip = desc->irq_data.chip;
	if (desc->action && desc->action->name)
		strscpy(buf, desc->action->name, len);
	else if (chip && chip->name)
		strscpy(buf, chip->name, len);
	else
		strscpy(buf, "-", len);
	raw_spin_unlock(&desc->lock);
	local_irq_restore(flags);
	rcu_read_unlock();
	return buf;
}

/* "INTID(virq name)" for a GIC INTID, appended to @buf. */
static int e9sw_intid_fmt(char *buf, size_t len, unsigned int intid)
{
	unsigned int virq = e9sw.gic_domain ?
		irq_find_mapping(e9sw.gic_domain, intid) : 0;
	char name[E9SW_NAME];
	unsigned long hw;

	if (!virq)
		return scnprintf(buf, len, " %u(unmapped)", intid);
	return scnprintf(buf, len, " %u(irq %u %s)", intid, virq,
			 e9sw_irq_name(virq, &hw, name, sizeof(name)));
}

/*
 * " irq(hw N name)+count" for @cpu's busiest interrupts since dpm_prepare,
 * into @buf. Any CPU's: the kstat counters are memory (a stopped CPU's
 * too).
 */
static void e9sw_irq_top(unsigned int cpu, char *buf, size_t size)
{
	struct e9sw_top top[E9SW_TOP];
	unsigned int irq, n = e9sw_irqs(), i;
	int len = 0;

	e9sw_top_init(top, E9SW_TOP);
	for (irq = 0; irq < n; irq++)
		e9sw_top_add(top, E9SW_TOP, irq,
			     e9sw_delta(kstat_irqs_cpu(irq, cpu),
					e9sw.snap[irq * nr_cpu_ids + cpu]));
	buf[0] = '\0';
	for (i = 0; i < E9SW_TOP && top[i].irq >= 0; i++) {
		char nbuf[E9SW_NAME];
		unsigned long hw;
		const char *name = e9sw_irq_name(top[i].irq, &hw, nbuf,
						 sizeof(nbuf));

		len += scnprintf(buf + len, size - len, " %d(hw %lu %s)+%u",
				 top[i].irq, hw, name, top[i].count);
	}
	if (!len)
		scnprintf(buf, size, " none");
}

/*
 * The calling CPU's line: what it was doing when the interrupt came in,
 * what its GIC CPU interface sees pending, its banked SGI/PPI state, and
 * its busiest interrupts since dpm_prepare. One compact line.
 */
static void e9sw_cpu_line(void)
{
	struct pt_regs *regs = get_irq_regs();
	unsigned int cpu = smp_processor_id();
	u32 hppir = 1023, rpr = 0xff, ppend = 0, pact = 0;
	char buf[160];

	e9sw_irq_top(cpu, buf, sizeof(buf));
	if (e9sw.gicc) {
		hppir = readl_relaxed(e9sw.gicc + GIC_CPU_HIGHPRI) & 0x3ff;
		rpr = readl_relaxed(e9sw.gicc + GIC_CPU_RUNNINGPRI) & 0xff;
	}
	if (e9sw.gicd) {
		/* word 0 is banked: this CPU's SGIs and PPIs */
		ppend = readl_relaxed(e9sw.gicd + GIC_DIST_PENDING_SET);
		pact = readl_relaxed(e9sw.gicd + GIC_DIST_ACTIVE_SET);
	}
	if (regs && !user_mode(regs))
		e9sw_emit("cpu%u %s:%d at %pS; HPPIR %u RPR %#x; SGI/PPI pend %#x act %#x; IRQs:%s\n",
			  cpu, current->comm, task_pid_nr(current),
			  (void *)instruction_pointer(regs), hppir, rpr, ppend,
			  pact, buf);
	else
		e9sw_emit("cpu%u %s:%d in %s; HPPIR %u RPR %#x; SGI/PPI pend %#x act %#x; IRQs:%s\n",
			  cpu, current->comm, task_pid_nr(current),
			  regs ? "user mode" : "no irq frame", hppir, rpr,
			  ppend, pact, buf);
}

/*
 * On each online CPU, from the report IPI (or directly on the reporting
 * CPU): its line, then the answer mark.
 */
static void e9sw_cpu_report(void *unused)
{
	e9sw_cpu_line();
	WRITE_ONCE(*this_cpu_ptr(&e9sw_answered), true);
}

/* SPIs (INTID >= 32) the distributor holds pending+enabled, or active. */
static void e9sw_gic_spis(bool active)
{
	unsigned int w, b, shown = 0, total = 0;
	char buf[E9SW_LINE - 48];
	int len = 0;

	if (!e9sw.gicd)
		return;
	buf[0] = '\0';
	for (w = 1; w < e9sw.gic_lines / 32; w++) {
		u32 bits = e9sw_gic_bits(
			readl_relaxed(e9sw.gicd + GIC_DIST_ENABLE_SET + 4 * w),
			readl_relaxed(e9sw.gicd + GIC_DIST_PENDING_SET + 4 * w),
			readl_relaxed(e9sw.gicd + GIC_DIST_ACTIVE_SET + 4 * w),
			active);

		for (b = 0; b < 32; b++) {
			unsigned int intid = 32 * w + b;

			if (!(bits & BIT(b)))
				continue;
			total++;
			if (shown >= E9SW_SPI_MAX)
				continue;
			shown++;
			len += e9sw_intid_fmt(buf + len, sizeof(buf) - len,
					      intid);
			len += scnprintf(buf + len, sizeof(buf) - len, "->%#x",
					 readb_relaxed(e9sw.gicd +
						       GIC_DIST_TARGET + intid));
		}
	}
	e9sw_emit("GIC SPIs %s: %u%s%s\n",
		  active ? "active" : "pending+enabled", total,
		  total ? ":" : "", buf);
}

/* ------------------------------------------------------------------------ */
/* Stall report and panic (hard interrupt context)                          */
/* ------------------------------------------------------------------------ */

static void e9sw_stage1(void)
{
	unsigned long flags;
	unsigned int cpu, cycle, seq;
	u64 now = e9sw_now(), awake, quiet, since;
	bool deep, open, overlong;
	u8 phase;

	raw_spin_lock_irqsave(&e9sw.lock, flags);
	phase = e9sw.phase;
	open = e9sw.phase_open;
	since = local_clock() - e9sw.phase_t0;
	awake = e9sw_awake(&e9sw.clk, now);
	quiet = awake - min(e9sw.clk.quiet_ns, awake);
	deep = e9sw.deep;
	cycle = e9sw.cycle;
	overlong = e9sw.overlong;
	seq = e9sw.seq;
	raw_spin_unlock_irqrestore(&e9sw.lock, flags);

	atomic_set(&e9sw_out, 0);
	atomic_set(&e9sw_out_dropped, 0);
	e9sw_emit("TRIAL ONLY: %s cycle %u %s: %llu ms awake, no PM progress for %llu ms (budget %u ms, cap %u s, %u events); phase %s %s %llu ms ago; confirming, then CL0 final stop and panic\n",
		  deep ? "deep" : "s2idle", cycle,
		  overlong ? "OVERLONG" : "STUCK",
		  div_u64(awake, NSEC_PER_MSEC), div_u64(quiet, NSEC_PER_MSEC),
		  e9sw.budget_ms, E9SW_CAP_MS / 1000, seq,
		  e9sw_phase_name(phase), open ? "started" : "ended",
		  div_u64(since, NSEC_PER_MSEC));
	for_each_possible_cpu(cpu)
		WRITE_ONCE(*per_cpu_ptr(&e9sw_answered, cpu), false);
	for_each_online_cpu(cpu) {
		int ret = smp_call_function_single_async(cpu,
					per_cpu_ptr(&e9sw_csd, cpu));

		if (ret)
			e9sw_emit("cpu%u: report IPI not sent (%d)\n", cpu, ret);
	}
	e9sw_gic_spis(false);
	e9sw_gic_spis(true);
}

static void e9sw_show_cb(const char *what, const struct e9sw_cb *c, u64 now)
{
	if (c->task)
		e9sw_emit("%s: %s %s on %s:%d (cpu%d), %llu ms\n", what,
			  e9sw_phase_name(c->phase), c->name, c->task->comm,
			  task_pid_nr(c->task), c->cpu,
			  div_u64(now - c->t0, NSEC_PER_MSEC));
	else
		e9sw_emit("%s: %s %s %llu us%s (cpu%d)\n", what,
			  e9sw_phase_name(c->phase), c->name,
			  div_u64(c->dt, NSEC_PER_USEC),
			  c->err ? " FAILED" : "", c->cpu);
}

/*
 * Stacks of in-flight tasks not running now (a running one's CPU line has
 * its pc), under rcu_read_lock(): at most E9SW_STACKS, E9SW_STACK_DEPTH
 * frames each, one line through e9sw_emit(), so the bytes really printed
 * are counted; @skip (the PM task, printed first) is left out. Without
 * CONFIG_STACKTRACE (the stack API is not declared) one line says so.
 */
static void e9sw_task_stacks(const struct e9sw_cb *show, unsigned int nf,
			     const struct task_struct *skip)
{
#ifdef CONFIG_STACKTRACE
	unsigned int i, stacks = 0;

	for (i = 0; i < nf && stacks < E9SW_STACKS; i++) {
		unsigned long ent[E9SW_STACK_DEPTH];
		char st[E9SW_LINE - 64];
		unsigned int n, k;
		int sl = 0;

		if (show[i].task == skip || task_curr(show[i].task))
			continue;
		n = stack_trace_save_tsk(show[i].task, ent, ARRAY_SIZE(ent), 0);
		st[0] = '\0';
		for (k = 0; k < n; k++)
			sl += scnprintf(st + sl, sizeof(st) - sl, " %pS",
					(void *)ent[k]);
		e9sw_emit("stack %s:%d:%s\n", show[i].task->comm,
			  task_pid_nr(show[i].task), n ? st : " none");
		stacks++;
	}
#else
	if (nf)
		e9sw_emit("task stacks not available (CONFIG_STACKTRACE off)\n");
#endif
}

/*
 * fix6 (sleep-1.md 20.3): r18's soft lockup report had no "in flight:"
 * line. Its resume stalled with no device PM callback running (the PM task
 * waited between callbacks, e.g. for a superior or an async resume that
 * needed CPU0), and both reports listed running callbacks only. Both now
 * say so ("in flight: none") and give the stack of the PM task, the task
 * of the last device phase event (dpm_resume() and the others run in it).
 * uart-a fix2 (Sol R1-5, 20.6): its stack comes first, before the stacks
 * of the in-flight tasks, which leave it out: four other blocked tasks
 * can no longer use up the stack quota ahead of it. Under
 * rcu_read_lock(): the task is looked up by its pid, in the initial
 * namespace (task_pid_nr()). Return: the PM task (for the skip), or NULL.
 */
static const struct task_struct *e9sw_pm_task_stack(pid_t pid,
						    const struct e9sw_cb *show,
						    unsigned int nf)
{
	struct e9sw_cb pm = { };
	bool inflight = false;
	unsigned int i;

	pm.task = pid ? pid_task(find_pid_ns(pid, &init_pid_ns), PIDTYPE_PID) :
			NULL;
	if (!pm.task) {
		e9sw_emit("PM task %d: not found\n", pid);
		return NULL;
	}
	for (i = 0; i < nf; i++)
		if (show[i].task == pm.task)
			inflight = true;
	if (task_curr(pm.task)) {
		e9sw_emit("PM task %s:%d: running on cpu%u (its CPU's line, if any, has the pc)\n",
			  pm.task->comm, pid, task_cpu(pm.task));
		return pm.task;
	}
	e9sw_emit("PM task %s:%d: state %c, %s\n", pm.task->comm, pid,
		  task_state_to_char(pm.task),
		  inflight ? "in a device PM callback (listed above)" :
			     "not in a device PM callback");
	e9sw_task_stacks(&pm, 1, NULL);
	return pm.task;
}

/*
 * The CL0 watchdog after its final stop, as read back by
 * s3c2410wdt_crownlte_stop_petting_rearm() (Exynos9810 PMU 0x408
 * AUTOMATIC_WDT_RESET_DISABLE, 0x40c MASK_WDT_RESET_REQUEST).
 */
static void e9sw_wdt_report(int ret, const struct crownlte_wdt_proof *p)
{
	unsigned int f = crownlte_wdt_proof_faults(p);

	if (ret == -ENODEV) {
		e9sw_emit("CL0 watchdog: no guarded instance (-19): no CL0 reset\n");
		return;
	}
	e9sw_emit("CL0 watchdog: PMU 0x408 %#x 0x40c %#x (bit %#x)%s; WTCON %#x; WTCNT %#x -> %#x in %u us%s%s\n",
		  p->pmu_disable, p->pmu_mask, p->pmu_bit,
		  p->pmu_err ? " UNREADABLE" : "", p->wtcon, p->wtcnt0,
		  p->wtcnt1, p->waited_us, p->rearmed ? "; re-armed: " : "",
		  p->rearmed ? p->rearmed : "");
	if (ret > 0)
		e9sw_emit("CL0 watchdog: reset PROVEN, due within %d s (the backstop: the panic=30 restart's checked SWRESET comes first; the shim boots Lineage after either)\n",
			  ret);
	else
		e9sw_emit("CL0 watchdog: reset NOT proven (%d, faults %#x:%s%s%s%s%s%s): only the panic=30 restart's checked SWRESET can reset\n",
			  ret, f,
			  f & CROWNLTE_WDT_PMU_READ ? " PMU-unreadable" : "",
			  f & CROWNLTE_WDT_PMU_DISABLED ? " PMU-disabled" : "",
			  f & CROWNLTE_WDT_PMU_MASKED ? " PMU-masked" : "",
			  f & CROWNLTE_WDT_OFF ? " off" : "",
			  f & CROWNLTE_WDT_NO_RESET ? " no-reset" : "",
			  f & CROWNLTE_WDT_NOT_COUNTING ? " not-counting" : "");
}

/*
 * The recovery's re-assert of CL0 and a new proof (the second and later
 * s3c2410wdt_crownlte_stop_petting_rearm() calls: only what differs from
 * what the recovery left is rewritten), one compact line, printed directly:
 * stage 2 reserved it (E9SW_WDT_RESERVE), the panic notifier's is part of
 * the panic's share of the records.
 */
static void e9sw_wdt_reassert(const char *when)
{
	struct crownlte_wdt_proof p = { };
	int ret = s3c2410wdt_crownlte_stop_petting_rearm(when, &p);

	if (ret > 0)
		pr_emerg("CL0 re-assert (%s): reset PROVEN, due within %d s; PMU 0x408 %#x 0x40c %#x; WTCON %#x; WTCNT %#x -> %#x%s%s\n",
			 when, ret, p.pmu_disable, p.pmu_mask, p.wtcon, p.wtcnt0,
			 p.wtcnt1, p.rearmed ? "; repaired: " : "",
			 p.rearmed ? p.rearmed : "");
	else
		pr_emerg("CL0 re-assert (%s): reset NOT proven (%d, faults %#x); PMU 0x408 %#x 0x40c %#x; WTCON %#x; WTCNT %#x -> %#x\n",
			 when, ret, crownlte_wdt_proof_faults(&p), p.pmu_disable,
			 p.pmu_mask, p.wtcon, p.wtcnt0, p.wtcnt1);
}

/*
 * Stage 2, once per boot (E9SW_ACTING): CL0 first, then the rest of the
 * report in priority order within the output bound, then the panic.
 */
static void e9sw_stage2(void)
{
	struct crownlte_wdt_proof proof = { };
	struct e9sw_cb *show = e9sw_show;
	unsigned int i, cpu, inflight = 0, nf = 0, nd, first, done, lost;
	unsigned int failed, cycle;
	unsigned long flags;
	char cpus[64];
	int ret, len = 0;
	const struct task_struct *pm_task;
	pid_t pm_pid;
	bool deep;
	u64 now;
	u8 phase;

	/* 1. CL0: owned by the recovery for good, proven, before any output */
	atomic_add(E9SW_WDT_RESERVE, &e9sw_out);
	ret = s3c2410wdt_crownlte_stop_petting_rearm("sleep watch", &proof);
	e9sw_wdt_report(ret, &proof);

	/* 2. the CPUs that did not answer the report IPI */
	cpus[0] = '\0';
	for_each_online_cpu(cpu)
		if (!READ_ONCE(*per_cpu_ptr(&e9sw_answered, cpu)))
			len += scnprintf(cpus + len, sizeof(cpus) - len, " %u",
					 cpu);
	if (len)
		e9sw_emit("no answer to the report IPI from CPU%s (interrupts off?)\n",
			  cpus);

	/* 3. callbacks in flight and the last completed, copied under the lock */
	now = local_clock();
	raw_spin_lock_irqsave(&e9sw.lock, flags);
	for (i = 0; i < E9SW_FLIGHT; i++) {
		if (!e9sw.flight[i].task)
			continue;
		inflight++;
		if (nf < E9SW_SHOW_FLIGHT)
			show[nf++] = e9sw.flight[i];
	}
	done = e9sw.done;
	nd = min_t(unsigned int, done, min(E9SW_RING, E9SW_SHOW_DONE));
	first = done - nd;
	for (i = 0; i < nd; i++)
		show[nf + i] = e9sw.ring[(first + i) % E9SW_RING];
	lost = e9sw.flight_lost;
	failed = e9sw.failed;
	deep = e9sw.deep;
	cycle = e9sw.cycle;
	phase = e9sw.phase;
	pm_pid = e9sw.pm_pid;
	raw_spin_unlock_irqrestore(&e9sw.lock, flags);

	/* RCU: a task_struct is freed only after a grace period */
	rcu_read_lock();
	for (i = 0; i < nf; i++)
		e9sw_show_cb("in flight", &show[i], now);
	if (!inflight)
		e9sw_emit("in flight: none (no device PM callback runs: the PM task waits outside them, its stack below)\n");
	e9sw_emit("%u device PM callbacks in flight (%u listed, %u not tracked), %u completed this cycle (failed %u, last %u listed)\n",
		  inflight, nf, lost, done, failed, nd);
	for (i = 0; i < nd; i++)
		e9sw_show_cb("done", &show[nf + i], now);
	/* 4. the PM task's stack (fix6), then the other in-flight tasks' (fix2) */
	pm_task = e9sw_pm_task_stack(pm_pid, show, nf);
	e9sw_task_stacks(show, nf, pm_task);
	rcu_read_unlock();
	if (atomic_read(&e9sw_out_dropped))
		pr_emerg("%d report lines not printed (output bound %u bytes: the 16 KiB ramoops records)\n",
			 atomic_read(&e9sw_out_dropped), E9SW_OUT_MAX);

	/*
	 * 5. CL0 once more, right before the panic: a section that held the
	 * watchdog lock past the recovery's bound may have stopped, masked or
	 * retimed CL0 after the first proof and wedged before its re-check.
	 */
	e9sw_wdt_reassert("sleep watch: before its panic");

	/* 6. the panic, bound to this exact message by the panic notifier */
	scnprintf(e9sw_panic_msg, sizeof(e9sw_panic_msg),
		  "sleep watch: %s cycle %u stuck in %s (TRIAL ONLY, %016llx)",
		  deep ? "deep" : "s2idle", cycle, e9sw_phase_name(phase),
		  e9sw.token);
	WRITE_ONCE(e9sw_panic_cpu, smp_processor_id() + 1);
	panic("%s", e9sw_panic_msg);
}

/*
 * All timer (re)programming happens under e9sw.lock with hrtimer_start(),
 * here and in the s2idle and arm paths, and the callback returns
 * HRTIMER_NORESTART: a start from another CPU while this runs is never
 * overwritten (a queued timer is left alone).
 */
static enum hrtimer_restart e9sw_fire(struct hrtimer *t)
{
	enum { E9SW_NONE, E9SW_REPORT, E9SW_ACT, E9SW_WITHDRAW } act = E9SW_NONE;
	u64 now = e9sw_now(), next = 0;
	unsigned int seq = 0, rseq = 0;
	enum e9sw_verdict v;
	unsigned long flags;

	raw_spin_lock_irqsave(&e9sw.lock, flags);
	if (!e9sw.armed || e9sw.clk.asleep || hrtimer_is_queued(t))
		goto out;
	switch (e9sw.stage) {
	case E9SW_WATCHING:
		v = e9sw_verdict(&e9sw.clk, now, e9sw.budget_ns, e9sw.cap_ns,
				 &next);
		if (v == E9SW_WAIT) {
			hrtimer_start(t, ns_to_ktime(next),
				      HRTIMER_MODE_REL_HARD);
			goto out;
		}
		e9sw.stage = E9SW_REPORTED;
		e9sw.overlong = v == E9SW_OVERLONG;
		e9sw.report_seq = e9sw.seq;
		e9sw.reports++;
		act = E9SW_REPORT;
		break;
	case E9SW_REPORTED:
		if (e9sw_still_stuck(e9sw.report_seq, e9sw.seq,
				     e9sw.overlong)) {
			e9sw.stage = E9SW_ACTING;
			act = E9SW_ACT;
			break;
		}
		e9sw.stage = E9SW_WATCHING;
		e9sw.withdrawn++;
		seq = e9sw.seq;
		rseq = e9sw.report_seq;
		v = e9sw_verdict(&e9sw.clk, now, e9sw.budget_ns, e9sw.cap_ns,
				 &next);
		hrtimer_start(t, ns_to_ktime(v == E9SW_WAIT ? next : 0),
			      HRTIMER_MODE_REL_HARD);
		act = E9SW_WITHDRAW;
		break;
	default:
		goto out;
	}
	raw_spin_unlock_irqrestore(&e9sw.lock, flags);

	switch (act) {
	case E9SW_REPORT:
		e9sw_stage1();
		/* stage 2 relative to the end of the report: IPI answers */
		raw_spin_lock_irqsave(&e9sw.lock, flags);
		if (e9sw.armed && !e9sw.clk.asleep &&
		    e9sw.stage == E9SW_REPORTED && !hrtimer_is_queued(t))
			hrtimer_start(t, ms_to_ktime(E9SW_STAGE2_MS),
				      HRTIMER_MODE_REL_HARD);
		raw_spin_unlock_irqrestore(&e9sw.lock, flags);
		break;
	case E9SW_WITHDRAW:
		e9sw_emit("stall report withdrawn: %u PM progress events since it; watching on\n",
			  seq - rseq);
		break;
	case E9SW_ACT:
		e9sw_stage2();
		break;
	default:
		break;
	}
	return HRTIMER_NORESTART;
out:
	raw_spin_unlock_irqrestore(&e9sw.lock, flags);
	return HRTIMER_NORESTART;
}

/* ------------------------------------------------------------------------ */
/* PM core tracepoints                                                      */
/* ------------------------------------------------------------------------ */

/*
 * With e9sw.lock held: one PM progress event. True if CL0 is due a reload
 * for it (e9sw_pet_due()): the caller calls e9sw_cl0_pet() after the unlock.
 */
static bool e9sw_progress(u64 now)
{
	e9sw.seq++;
	e9sw_clk_progress(&e9sw.clk, now);
	if (!e9sw_pet_due(now, e9sw.pet_t))
		return false;
	e9sw.pet_t = now;
	return true;
}

/*
 * PM progress reloads CL0 in the window: the watchdog core no longer does
 * (s3c2410wdt_crownlte_sleep_hold()), so CL0 counts the time without
 * progress, on a count longer than the budget. Outside e9sw.lock (it takes
 * the watchdog's lock); refused once the recovery owns CL0.
 */
static void e9sw_cl0_pet(bool due)
{
	if (due)
		s3c2410wdt_crownlte_hold_pet();
}

static void e9sw_arm(void)
{
	unsigned long flags;
	int ret;

	/*
	 * The window first, under the watchdog's lock: no watchdog core or
	 * user space reload lands after it, before the cycle is watched.
	 */
	ret = s3c2410wdt_crownlte_sleep_hold(true);
	if (ret < 0)
		pr_warn_once("CL0 window not held (%d): the watchdog core still pets CL0 in a cycle\n",
			     ret);
	e9sw_snapshot();
	raw_spin_lock_irqsave(&e9sw.lock, flags);
	e9sw.pet_t = e9sw_now();
	e9sw.cycle++;
	e9sw.deep = pm_suspend_target_state == PM_SUSPEND_MEM;
	e9sw.stage = E9SW_WATCHING;
	e9sw.overlong = false;
	e9sw.seq = 0;
	e9sw.report_seq = 0;
	e9sw.reports = 0;
	e9sw.withdrawn = 0;
	memset(e9sw.flight, 0, sizeof(e9sw.flight));
	e9sw.flight_lost = 0;
	e9sw.done = 0;
	memset(e9sw.cnt, 0, sizeof(e9sw.cnt));
	memset(e9sw.sum_ns, 0, sizeof(e9sw.sum_ns));
	e9sw.failed = 0;
	e9sw.slow_printed = 0;
	e9sw.slow_dropped = 0;
	e9sw_clk_start(&e9sw.clk, e9sw_now());
	WRITE_ONCE(e9sw.armed, true);
	hrtimer_start(&e9sw.timer, ns_to_ktime(e9sw.budget_ns),
		      HRTIMER_MODE_REL_HARD);
	raw_spin_unlock_irqrestore(&e9sw.lock, flags);
}

static void e9sw_disarm(void)
{
	unsigned int reports, withdrawn;
	unsigned long flags;
	u64 awake;

	raw_spin_lock_irqsave(&e9sw.lock, flags);
	WRITE_ONCE(e9sw.armed, false);
	awake = div_u64(e9sw_awake(&e9sw.clk, e9sw_now()), NSEC_PER_MSEC);
	reports = e9sw.reports;
	withdrawn = e9sw.withdrawn;
	raw_spin_unlock_irqrestore(&e9sw.lock, flags);
	/* a running callback sees !armed under the lock, or panics (stage 2) */
	hrtimer_cancel(&e9sw.timer);
	/* the window ends: run-time timing back, the watchdog core pets again */
	s3c2410wdt_crownlte_sleep_hold(false);
	if (e9sw.deep)
		pr_info("deep cycle %u: %llu ms awake (budget %u ms without progress)%s; callbacks prepare %u suspend %u late %u noirq %u; back: noirq %u (%llu ms) early %u (%llu ms) resume %u (%llu ms) complete %u; failed %u; slow lines %u (+%u not printed); untracked %u\n",
			e9sw.cycle, awake, e9sw.budget_ms,
			reports ? ", STALL REPORTED then progressed" : "",
			e9sw.cnt[E9SW_PH_PREPARE], e9sw.cnt[E9SW_PH_SUSPEND],
			e9sw.cnt[E9SW_PH_SUSPEND_LATE],
			e9sw.cnt[E9SW_PH_SUSPEND_NOIRQ],
			e9sw.cnt[E9SW_PH_RESUME_NOIRQ],
			div_u64(e9sw.sum_ns[E9SW_PH_RESUME_NOIRQ], NSEC_PER_MSEC),
			e9sw.cnt[E9SW_PH_RESUME_EARLY],
			div_u64(e9sw.sum_ns[E9SW_PH_RESUME_EARLY], NSEC_PER_MSEC),
			e9sw.cnt[E9SW_PH_RESUME],
			div_u64(e9sw.sum_ns[E9SW_PH_RESUME], NSEC_PER_MSEC),
			e9sw.cnt[E9SW_PH_COMPLETE], e9sw.failed,
			e9sw.slow_printed, e9sw.slow_dropped, e9sw.flight_lost);
	else if (reports || awake * 2 > e9sw.budget_ms)
		pr_warn("s2idle cycle %u: %llu ms awake (budget %u ms without progress)%s\n",
			e9sw.cycle, awake, e9sw.budget_ms,
			reports ? ", STALL REPORTED then progressed" : "");
	if (withdrawn)
		pr_warn("cycle %u: %u stall reports, %u withdrawn on progress\n",
			e9sw.cycle, reports, withdrawn);
}

/*
 * s2idle_enter() (machine_suspend, PM_SUSPEND_TO_IDLE, interrupts on):
 * the platform waits for its wake event in there, for as long as it
 * legitimately takes. The awake time stops and the timer with it; on the
 * way out the awake time resumes, that is progress, and a pending report is
 * moot (the cycle got as far as s2idle).
 */
static void e9sw_s2idle(bool start)
{
	unsigned long flags;
	u64 now, next = 0;
	bool pet = false;

	raw_spin_lock_irqsave(&e9sw.lock, flags);
	if (!e9sw.armed || e9sw.stage == E9SW_ACTING)
		goto out;
	now = e9sw_now();
	if (start) {
		e9sw_clk_sleep(&e9sw.clk, now);
		/* a running callback sees asleep under the lock */
		hrtimer_try_to_cancel(&e9sw.timer);
		goto out;
	}
	e9sw_clk_wake(&e9sw.clk, now);
	e9sw.seq++;
	e9sw.pet_t = now;
	pet = true;
	e9sw.stage = E9SW_WATCHING;
	if (e9sw_verdict(&e9sw.clk, now, e9sw.budget_ns, e9sw.cap_ns,
			 &next) != E9SW_WAIT)
		next = 0;
	hrtimer_start(&e9sw.timer, ns_to_ktime(next), HRTIMER_MODE_REL_HARD);
out:
	raw_spin_unlock_irqrestore(&e9sw.lock, flags);
	/* waking from s2idle is progress: CL0 reloaded (none while asleep) */
	e9sw_cl0_pet(pet);
}

static void e9sw_tp_phase(void *data, const char *action, int val, bool start)
{
	enum e9sw_phase p = e9sw_phase_of(action);
	unsigned long flags;
	bool pet;

	if (p == E9SW_PH_NONE) {
		/* a deep machine_suspend runs with interrupts off: ignored */
		if (e9sw_sleep_action(action) && val == PM_SUSPEND_TO_IDLE &&
		    !irqs_disabled() && READ_ONCE(e9sw.armed))
			e9sw_s2idle(start);
		return;
	}
	if (p == E9SW_PH_PREPARE && start)
		e9sw_arm();
	if (!READ_ONCE(e9sw.armed))
		return;
	raw_spin_lock_irqsave(&e9sw.lock, flags);
	e9sw.phase = p;
	e9sw.phase_open = start;
	e9sw.phase_t0 = local_clock();
	e9sw.pm_pid = task_pid_nr(current);
	pet = e9sw_progress(e9sw_now());
	raw_spin_unlock_irqrestore(&e9sw.lock, flags);
	e9sw_cl0_pet(pet);
	if (e9sw.deep && start)
		pr_info("deep cycle %u: %s\n", e9sw.cycle, e9sw_phase_name(p));
	if (p == E9SW_PH_COMPLETE && !start)
		e9sw_disarm();
}

static void e9sw_tp_cb_start(void *data, struct device *dev,
			     const char *pm_ops, int event)
{
	unsigned long flags;
	unsigned int i;
	bool pet;

	if (!READ_ONCE(e9sw.armed))
		return;
	raw_spin_lock_irqsave(&e9sw.lock, flags);
	pet = e9sw_progress(e9sw_now());
	for (i = 0; i < E9SW_FLIGHT; i++) {
		struct e9sw_cb *c = &e9sw.flight[i];

		if (c->task)
			continue;
		c->dev = dev;
		c->task = current;
		c->t0 = local_clock();
		c->dt = 0;
		c->err = 0;
		c->phase = e9sw.phase;
		c->cpu = raw_smp_processor_id();
		scnprintf(c->name, sizeof(c->name), "%s %s",
			  dev_driver_string(dev), dev_name(dev));
		break;
	}
	if (i == E9SW_FLIGHT)
		e9sw.flight_lost++;
	raw_spin_unlock_irqrestore(&e9sw.lock, flags);
	e9sw_cl0_pet(pet);
}

static void e9sw_tp_cb_end(void *data, struct device *dev, int error)
{
	enum e9sw_line line = E9SW_LINE_NONE;
	struct e9sw_cb done = { };
	unsigned long flags;
	unsigned int i;
	bool pet;

	if (!READ_ONCE(e9sw.armed))
		return;
	raw_spin_lock_irqsave(&e9sw.lock, flags);
	pet = e9sw_progress(e9sw_now());
	for (i = 0; i < E9SW_FLIGHT; i++) {
		struct e9sw_cb *c = &e9sw.flight[i];

		if (c->task != current || c->dev != dev)
			continue;
		c->dt = local_clock() - c->t0;
		c->err = error;
		c->task = NULL;
		c->dev = NULL;
		done = *c;
		e9sw.ring[e9sw.done % E9SW_RING] = done;
		e9sw.done++;
		e9sw.cnt[done.phase]++;
		e9sw.sum_ns[done.phase] += done.dt;
		if (error)
			e9sw.failed++;
		line = e9sw_cb_line(e9sw.deep, done.phase, done.dt, error,
				    e9sw.slow_printed);
		if (line == E9SW_LINE_PRINT)
			e9sw.slow_printed++;
		else if (line == E9SW_LINE_DROP)
			e9sw.slow_dropped++;
		break;
	}
	raw_spin_unlock_irqrestore(&e9sw.lock, flags);
	e9sw_cl0_pet(pet);
	if (line == E9SW_LINE_PRINT)
		pr_info("%s %s: %llu us%s\n", e9sw_phase_name(done.phase),
			done.name, div_u64(done.dt, NSEC_PER_USEC),
			done.err ? " FAILED" : "");
}

/* ------------------------------------------------------------------------ */
/* Panics                                                                   */
/* ------------------------------------------------------------------------ */

/*
 * For the restart guard (exynos9810-diagnostic-restart.c): true if the
 * panic being restarted on @cpu (the guard passes the panic CPU it runs
 * on) is the watch's own stall panic or the soft lockup panic of a watched
 * cycle, as bound by its panic notifier. Any context.
 */
bool exynos9810_sleep_watch_panicked(unsigned int cpu)
{
	return READ_ONCE(e9sw_panic_bound) == (int)cpu + 1;
}

/*
 * fix4: the compact stall report from the panic notifier, for a panic
 * inside a cycle that is not the watch's own: softlockup_panic=1 panics an
 * r17-type stall at 20-24 s, before the watch's budget, so stage 1 never
 * ran. On the panic CPU after smp_send_stop(): no IPI, nothing waited for
 * (a stopped CPU may hold any lock): e9sw.lock and every irq_desc lock by
 * bounded trylock only, output through e9sw_emit() (bounded). This CPU's
 * full line (the interrupted context, GICC HPPIR/RPR, its banked SGI/PPI
 * pending/active, busiest IRQs since dpm_prepare); for every other CPU what
 * memory holds: whether it stopped for the panic and its busiest IRQs
 * (its pc and banked GIC state can only be read on it); the distributor's
 * pending+enabled and active SPIs; the callbacks in flight.
 */
static void e9sw_panic_report(unsigned int self)
{
	struct e9sw_cb *show = e9sw_panic_show;
	unsigned int cpu, i, nf = 0, cycle, seq, us;
	unsigned int inflight = 0, nd = 0, first, done = 0, lost = 0, failed = 0;
	const struct task_struct *pm_task;
	u64 now = e9sw_now(), awake = 0, quiet = 0;
	bool deep, open, locked = false;
	unsigned long flags;
	pid_t pm_pid = 0;
	char buf[160];
	u8 phase;

	local_irq_save(flags);
	for (us = 0; us < E9SW_DESC_LOCK_US; us++) {
		locked = raw_spin_trylock(&e9sw.lock);
		if (locked)
			break;
		udelay(1);
	}
	/* without the lock: the scalars as they are (a stopped writer) */
	deep = READ_ONCE(e9sw.deep);
	cycle = READ_ONCE(e9sw.cycle);
	seq = READ_ONCE(e9sw.seq);
	phase = READ_ONCE(e9sw.phase);
	open = READ_ONCE(e9sw.phase_open);
	if (locked) {
		awake = e9sw_awake(&e9sw.clk, now);
		quiet = awake - min(e9sw.clk.quiet_ns, awake);
		for (i = 0; i < E9SW_FLIGHT; i++) {
			if (!e9sw.flight[i].task)
				continue;
			inflight++;
			if (nf < E9SW_SHOW_FLIGHT)
				show[nf++] = e9sw.flight[i];
		}
		/* fix6: the last completed callbacks and the PM task too */
		done = e9sw.done;
		nd = min_t(unsigned int, done, min(E9SW_RING, E9SW_SHOW_DONE));
		first = done - nd;
		for (i = 0; i < nd; i++)
			show[nf + i] = e9sw.ring[(first + i) % E9SW_RING];
		lost = e9sw.flight_lost;
		failed = e9sw.failed;
		pm_pid = e9sw.pm_pid;
		raw_spin_unlock(&e9sw.lock);
	}
	local_irq_restore(flags);

	e9sw_emit("TRIAL ONLY: panic inside %s cycle %u: %llu ms awake, no PM progress for %llu ms (%u events); phase %s %s%s; report from the panic CPU%u, the others stopped\n",
		  deep ? "deep" : "s2idle", cycle, div_u64(awake, NSEC_PER_MSEC),
		  div_u64(quiet, NSEC_PER_MSEC), seq, e9sw_phase_name(phase),
		  open ? "started" : "ended",
		  locked ? "" : " (watch state busy: times and callbacks not read)",
		  self);
	e9sw_cpu_line();
	for_each_possible_cpu(cpu) {
		if (cpu == self)
			continue;
		e9sw_irq_top(cpu, buf, sizeof(buf));
		e9sw_emit("cpu%u %s; IRQs:%s\n", cpu,
			  cpu_online(cpu) ? "did NOT stop for the panic (interrupts off?)" :
					    "stopped (or offline)", buf);
	}
	e9sw_gic_spis(false);
	e9sw_gic_spis(true);
	rcu_read_lock();
	for (i = 0; i < nf; i++)
		e9sw_show_cb("in flight", &show[i], local_clock());
	if (!locked) {
		e9sw_emit("in flight: not read (watch state busy)\n");
	} else {
		if (!inflight)
			e9sw_emit("in flight: none (no device PM callback runs: the PM task waits outside them, its stack below)\n");
		e9sw_emit("%u device PM callbacks in flight (%u listed, %u not tracked), %u completed this cycle (failed %u, last %u listed)\n",
			  inflight, nf, lost, done, failed, nd);
		for (i = 0; i < nd; i++)
			e9sw_show_cb("done", &show[nf + i], local_clock());
		pm_task = e9sw_pm_task_stack(pm_pid, show, nf);
		e9sw_task_stacks(show, nf, pm_task);
	}
	rcu_read_unlock();
}

/*
 * On the panic CPU, before kmsg_dump, for every panic() call (a nested one
 * too), the other CPUs stopped. The watch's own panic (exactly its message,
 * on the CPU it called panic() on) binds the guard's SWRESET exception, and
 * so (fix4) does the soft lockup detector's panic inside a watched cycle
 * (e9sw_panic_kind()); any other one unbinds it (a fatal SError or a
 * nested panic after a bound one never inherits the exception). Every
 * panic inside a cycle but the watch's own (which reported already) first
 * gets the same proven CL0 final stop as stage 2 (fix5: before any output
 * or register read of the report), so a counter that s2idle switched off
 * (or a deep sleep lost) still resets the SoC if the restart is refused,
 * the SWRESET does not reset or the report stalls; then the compact
 * CPU/GIC report (e9sw_panic_report()).
 */
static int e9sw_panic_notify(struct notifier_block *nb, unsigned long ev,
			     void *msg)
{
	unsigned int cpu = raw_smp_processor_id();
	struct crownlte_wdt_proof proof = { };
	enum e9sw_panic_kind kind;
	bool armed, unbound = false;
	int ret;

	armed = READ_ONCE(e9sw.armed);
	kind = e9sw_panic_kind(READ_ONCE(e9sw_panic_cpu), cpu, msg,
			       e9sw_panic_msg, armed, in_hardirq(),
			       test_taint(TAINT_SOFTLOCKUP));
	if (kind == E9SW_PANIC_OWN) {
		WRITE_ONCE(e9sw_panic_bound, cpu + 1);
		/* the other CPUs are stopped now: the last word on CL0, first */
		e9sw_wdt_reassert("sleep watch: in its panic");
		pr_emerg("the watch's own panic on CPU%u (token %016llx): the restart guard may SWRESET\n",
			 cpu, e9sw.token);
		return NOTIFY_DONE;
	}
	if (kind == E9SW_PANIC_SOFTLOCKUP) {
		WRITE_ONCE(e9sw_panic_bound, cpu + 1);
	} else if (READ_ONCE(e9sw_panic_bound)) {
		WRITE_ONCE(e9sw_panic_bound, 0);
		unbound = true;
	}
	/*
	 * fix5: inside a cycle, CL0's proven final stop comes first, before
	 * any output and any GIC/CPU register read: an MMIO read that stalls
	 * in the report (or a console that blocks) then costs the report
	 * only, never CL0 (nor, for a report that returns, the panic=30
	 * restart). Its lines are reserved (E9SW_WDT_RESERVE), the report
	 * fills the rest of the bound.
	 */
	if (armed) {
		ret = s3c2410wdt_crownlte_stop_petting_rearm("sleep watch: panic in a sleep cycle",
							     &proof);
		atomic_set(&e9sw_out, E9SW_WDT_RESERVE);
		atomic_set(&e9sw_out_dropped, 0);
		e9sw_wdt_report(ret, &proof);
	}
	if (kind == E9SW_PANIC_SOFTLOCKUP)
		pr_emerg("soft lockup panic on CPU%u inside sleep cycle %u (token %016llx): the restart guard may SWRESET\n",
			 cpu, READ_ONCE(e9sw.cycle), e9sw.token);
	else if (unbound)
		pr_emerg("another panic after a bound one: no SWRESET exception\n");
	if (!armed)
		return NOTIFY_DONE;
	e9sw_panic_report(cpu);
	if (atomic_read(&e9sw_out_dropped))
		pr_emerg("%d report lines not printed (output bound %u bytes)\n",
			 atomic_read(&e9sw_out_dropped), E9SW_OUT_MAX);
	return NOTIFY_DONE;
}

static struct notifier_block e9sw_panic_nb = {
	.notifier_call = e9sw_panic_notify,
	.priority = INT_MAX - 1,	/* early, before anything that may hang */
};

/* ------------------------------------------------------------------------ */
/* Probe                                                                    */
/* ------------------------------------------------------------------------ */

static int e9sw_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *gic;
	unsigned int cpu;
	int ret;

	if (of_property_read_u32(dev->of_node, "samsung,cycle-budget-ms",
				 &e9sw.budget_ms) ||
	    !e9sw_budget_ok(e9sw.budget_ms))
		return dev_err_probe(dev, -EINVAL,
				     "samsung,cycle-budget-ms missing or outside %u..%u\n",
				     E9SW_BUDGET_MIN_MS, E9SW_BUDGET_MAX_MS);
	e9sw.budget_ns = (u64)e9sw.budget_ms * NSEC_PER_MSEC;
	e9sw.cap_ns = (u64)E9SW_CAP_MS * NSEC_PER_MSEC;
	e9sw.token = get_random_u64();
	/*
	 * CL0's count in the window, longer than the budget: the watch's
	 * report and panic come first (e9sw_hold_ok()). Sleeps (clk_get_rate()).
	 */
	e9sw.hold_s = s3c2410wdt_crownlte_hold_setup(
				e9sw_hold_timeout_s(e9sw.budget_ms));
	if (!e9sw_hold_ok(e9sw.hold_s, e9sw.budget_ms))
		dev_warn(dev, "CL0 window count %d s does not outlast the %u ms budget by %u ms: CL0 may reset a stall before its report\n",
			 e9sw.hold_s, e9sw.budget_ms, E9SW_CL0_MIN_MARGIN_MS);

	gic = of_parse_phandle(dev->of_node, "samsung,gic", 0);
	if (gic) {
		e9sw.gicd = of_iomap(gic, 0);
		e9sw.gicc = of_iomap(gic, 1);
		e9sw.gic_domain = irq_find_host(gic);
		of_node_put(gic);
	}
	if (!e9sw.gicd || !e9sw.gicc)
		dev_warn(dev, "no GIC registers (samsung,gic): the report has no GIC state\n");
	if (e9sw.gicd)
		e9sw.gic_lines = e9sw_gic_lines(readl_relaxed(e9sw.gicd +
							      GIC_DIST_CTR));

	e9sw.snap_irqs = READ_ONCE(nr_irqs) + E9SW_IRQ_SLACK;
	e9sw.snap = devm_kcalloc(dev, (size_t)e9sw.snap_irqs * nr_cpu_ids,
				 sizeof(*e9sw.snap), GFP_KERNEL);
	if (!e9sw.snap)
		return -ENOMEM;

	raw_spin_lock_init(&e9sw.lock);
	hrtimer_init(&e9sw.timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL_HARD);
	e9sw.timer.function = e9sw_fire;
	for_each_possible_cpu(cpu)
		INIT_CSD(per_cpu_ptr(&e9sw_csd, cpu), e9sw_cpu_report, NULL);

	ret = register_trace_device_pm_callback_start(e9sw_tp_cb_start, NULL);
	if (ret)
		return dev_err_probe(dev, ret, "device_pm_callback_start\n");
	ret = register_trace_device_pm_callback_end(e9sw_tp_cb_end, NULL);
	if (ret)
		goto err_start;
	ret = register_trace_suspend_resume(e9sw_tp_phase, NULL);
	if (ret)
		goto err_end;
	atomic_notifier_chain_register(&panic_notifier_list, &e9sw_panic_nb);

	dev_warn(dev, "TRIAL ONLY: a sleep cycle with %u ms of awake time (s2idle waits excluded) without PM progress, or %u s awake in all, gets a stall report, a proven CL0 watchdog final stop and a panic (GIC %s, %u INTIDs, %u IRQs counted); in a cycle only PM progress reloads CL0 (%d s)\n",
		 e9sw.budget_ms, E9SW_CAP_MS / 1000,
		 e9sw.gicd && e9sw.gicc ? "mapped" : "not mapped",
		 e9sw.gic_lines, e9sw.snap_irqs, e9sw.hold_s);
	return 0;

err_end:
	unregister_trace_device_pm_callback_end(e9sw_tp_cb_end, NULL);
err_start:
	unregister_trace_device_pm_callback_start(e9sw_tp_cb_start, NULL);
	tracepoint_synchronize_unregister();
	return dev_err_probe(dev, ret, "PM tracepoints\n");
}

static const struct of_device_id e9sw_of_match[] = {
	{ .compatible = "samsung,exynos9810-trial-sleep-watch" },
	{ }
};

static struct platform_driver e9sw_driver = {
	.probe = e9sw_probe,
	.driver = {
		.name = "exynos9810-trial-sleep-watch",
		.of_match_table = e9sw_of_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(e9sw_driver);
