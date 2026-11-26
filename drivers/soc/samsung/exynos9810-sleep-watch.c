// SPDX-License-Identifier: GPL-2.0-only
/*
 * crownlte TRIAL ONLY: watch every system sleep cycle so that a stuck
 * suspend or resume ends in a stored panic and a reset instead of a dark
 * phone (Documentation/crownlte/sleep-1.md section 19: the r17 hang).
 *
 * Bound only by the trial DT node "samsung,exynos9810-trial-sleep-watch"
 * (exynos9810-crownlte-trial-sleep-watch.dtsi), never by a daily DTB.
 *
 * Cycle watchdog. An hrtimer on CLOCK_MONOTONIC, which stands still while
 * the system sleeps (s2idle and deep), is armed when dpm_prepare starts and
 * cancelled when dpm_complete ends, so it measures the awake time of one
 * suspend/resume cycle. It runs in hard interrupt context: it also runs on
 * a CPU that is livelocked in the GIC-400 handler loop, where only hard
 * interrupt handlers still run (r17: CPU0 never left one interrupt entry,
 * its hrtimers ran, nothing else did). On expiry it prints a stall report;
 * E9SW_STAGE2_MS later (every CPU has answered by then) it stops petting
 * the CL0 watchdog for good, proven (s3c2410wdt_crownlte_stop_petting_rearm():
 * backstop timeout, PMU routing on, a counter that s2idle stopped or a deep
 * sleep lost switched back on, WTCNT seen counting down), and panics.
 * ramoops stores the dmesg tail; the panic=30 restart reaches the restart
 * guard, which for this panic only (exynos9810_sleep_watch_panicked(), trial
 * DT samsung,sleep-watch-panic-reset) issues its checked PMU SWRESET with
 * the normal INFORM2/INFORM3; if it refuses or the SoC does not reset, the
 * CL0 watchdog resets it at the end of its backstop timeout. Either reset
 * boots normally: the shim returns to Lineage. A cycle that completes
 * between the report and the panic is left alone.
 *
 * Any other panic inside a cycle (softlockup_panic, an oops) gets the same
 * proven CL0 final stop from a panic notifier (no SWRESET: the guard
 * refuses it), so an s2idle-stopped counter never leaves the phone dark.
 *
 * Stall report: the PM phase, then one line per online CPU from that CPU
 * (interrupted context, GICC_HPPIR/RPR, its banked SGI/PPI pending and
 * active bits, its most frequent interrupts since dpm_prepare), the SPIs
 * pending+enabled or active in the distributor with their Linux IRQ and
 * handler, the device PM callbacks still running (with their task's stack)
 * and the last completed ones.
 *
 * Progress, deep cycles only: one line per device phase start, one per
 * callback on the way back that took >= 2 ms or failed (at most 24 per
 * cycle), and a summary at the end of dpm_complete.
 *
 * Every probe runs from the PM core's tracepoints (preemption off) and
 * never sleeps. Nothing here runs for the tracepoints the core fires with
 * interrupts off (machine_suspend, CPU_OFF): only the device phase
 * actions are acted on.
 */

#define pr_fmt(fmt) "sleep watch: " fmt

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/hrtimer.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqchip/arm-gic.h>
#include <linux/irqdesc.h>
#include <linux/irqdomain.h>
#include <linux/irqnr.h>
#include <linux/kernel_stat.h>
#include <linux/ktime.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/panic.h>
#include <linux/panic_notifier.h>
#include <linux/percpu.h>
#include <linux/platform_device.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/sched/clock.h>
#include <linux/sched/debug.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <linux/spinlock.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/suspend.h>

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

struct e9sw_cb {
	struct device *dev;		/* in flight: the callback's device */
	struct task_struct *task;	/* in flight: who runs it; NULL = free */
	u64 t0, dt;			/* local_clock() ns */
	int err;
	u8 phase;
	s16 cpu;
	char name[E9SW_NAME];		/* "<driver> <device>" */
};

static struct e9sw {
	void __iomem *gicd, *gicc;
	struct irq_domain *gic_domain;
	unsigned int gic_lines;
	u32 budget_ms;
	struct hrtimer timer;
	raw_spinlock_t lock;		/* everything below */
	bool armed, deep, reported;
	unsigned int cycle;
	ktime_t armed_at;
	u64 phase_t0;			/* local_clock() of the last phase event */
	u8 phase;
	bool phase_open;		/* started, not ended */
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
/* CPU + 1 the watch's own panic() is called on (stage 2); 0: none */
static int e9sw_panic_on;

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
 * On each online CPU, from the report IPI (or directly on the reporting
 * CPU): what it was doing when the interrupt came in, what its GIC CPU
 * interface sees pending, and its busiest interrupts since dpm_prepare.
 */
static void e9sw_cpu_report(void *unused)
{
	struct pt_regs *regs = get_irq_regs();
	struct e9sw_top top[E9SW_TOP];
	unsigned int cpu = smp_processor_id(), irq, n = e9sw_irqs(), i;
	u32 hppir = 1023, rpr = 0xff, ppend = 0, pact = 0;
	char buf[192];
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

		len += scnprintf(buf + len, sizeof(buf) - len,
				 " %d(hw %lu %s)+%u", top[i].irq, hw, name,
				 top[i].count);
	}
	if (!len)
		scnprintf(buf, sizeof(buf), " none");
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
		pr_emerg("cpu%u: %s:%d interrupted at %pS; GICC HPPIR %u RPR %#x; SGI/PPI pending %#x active %#x; IRQs since dpm_prepare:%s\n",
			 cpu, current->comm, task_pid_nr(current),
			 (void *)instruction_pointer(regs), hppir, rpr, ppend,
			 pact, buf);
	else
		pr_emerg("cpu%u: %s:%d interrupted in %s; GICC HPPIR %u RPR %#x; SGI/PPI pending %#x active %#x; IRQs since dpm_prepare:%s\n",
			 cpu, current->comm, task_pid_nr(current),
			 regs ? "user mode" : "no interrupt frame", hppir, rpr,
			 ppend, pact, buf);
	WRITE_ONCE(*this_cpu_ptr(&e9sw_answered), true);
}

/* SPIs (INTID >= 32) the distributor holds pending+enabled, or active. */
static void e9sw_gic_spis(bool active)
{
	unsigned int w, b, shown = 0, total = 0;
	char buf[640];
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
	pr_emerg("GIC SPIs %s: %u%s%s\n",
		 active ? "active" : "pending and enabled", total,
		 total ? ":" : "", buf);
}

/* ------------------------------------------------------------------------ */
/* Stall report and panic (hard interrupt context)                          */
/* ------------------------------------------------------------------------ */

static void e9sw_stage1(void)
{
	unsigned long flags;
	unsigned int cpu;
	u64 since;
	u8 phase;
	bool open;

	raw_spin_lock_irqsave(&e9sw.lock, flags);
	phase = e9sw.phase;
	open = e9sw.phase_open;
	since = local_clock() - e9sw.phase_t0;
	raw_spin_unlock_irqrestore(&e9sw.lock, flags);

	pr_emerg("TRIAL ONLY: %s cycle %u STUCK: %lld ms awake since dpm_prepare (budget %u ms); phase %s %s %llu ms ago; report, then CL0 watchdog final stop and panic\n",
		 e9sw.deep ? "deep" : "s2idle", e9sw.cycle,
		 ktime_ms_delta(ktime_get(), e9sw.armed_at), e9sw.budget_ms,
		 e9sw_phase_name(phase), open ? "started" : "ended",
		 div_u64(since, NSEC_PER_MSEC));
	for_each_possible_cpu(cpu)
		WRITE_ONCE(*per_cpu_ptr(&e9sw_answered, cpu), false);
	for_each_online_cpu(cpu) {
		int ret = smp_call_function_single_async(cpu,
					per_cpu_ptr(&e9sw_csd, cpu));

		if (ret)
			pr_emerg("cpu%u: report IPI not sent (%d)\n", cpu, ret);
	}
	e9sw_gic_spis(false);
	e9sw_gic_spis(true);
}

static void e9sw_show_cb(const char *what, const struct e9sw_cb *c, u64 now)
{
	if (c->task)
		pr_emerg("%s: %s %s on %s:%d (cpu%d), %llu ms\n", what,
			 e9sw_phase_name(c->phase), c->name, c->task->comm,
			 task_pid_nr(c->task), c->cpu,
			 div_u64(now - c->t0, NSEC_PER_MSEC));
	else
		pr_emerg("%s: %s %s %llu us%s (cpu%d)\n", what,
			 e9sw_phase_name(c->phase), c->name,
			 div_u64(c->dt, NSEC_PER_USEC),
			 c->err ? " FAILED" : "", c->cpu);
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
		pr_emerg("CL0 watchdog: no guarded instance (-19): no CL0 reset\n");
		return;
	}
	pr_emerg("CL0 watchdog: PMU 0x408 %#x 0x40c %#x (bit %#x)%s; WTCON %#x; WTCNT %#x -> %#x in %u us%s%s\n",
		 p->pmu_disable, p->pmu_mask, p->pmu_bit,
		 p->pmu_err ? " UNREADABLE" : "", p->wtcon, p->wtcnt0,
		 p->wtcnt1, p->waited_us, p->rearmed ? "; re-armed: " : "",
		 p->rearmed ? p->rearmed : "");
	if (ret > 0)
		pr_emerg("CL0 watchdog: reset PROVEN, due within %d s (the backstop: the panic=30 restart's checked SWRESET comes first; the shim boots Lineage after either)\n",
			 ret);
	else
		pr_emerg("CL0 watchdog: reset NOT proven (%d, faults %#x:%s%s%s%s%s%s): only the panic=30 restart's checked SWRESET can reset\n",
			 ret, f,
			 f & CROWNLTE_WDT_PMU_READ ? " PMU-unreadable" : "",
			 f & CROWNLTE_WDT_PMU_DISABLED ? " PMU-disabled" : "",
			 f & CROWNLTE_WDT_PMU_MASKED ? " PMU-masked" : "",
			 f & CROWNLTE_WDT_OFF ? " off" : "",
			 f & CROWNLTE_WDT_NO_RESET ? " no-reset" : "",
			 f & CROWNLTE_WDT_NOT_COUNTING ? " not-counting" : "");
}

static void e9sw_stage2(void)
{
	struct crownlte_wdt_proof proof = { };
	unsigned long flags;
	unsigned int i, cpu, n, first;
	u64 now = local_clock();
	int ret;

	raw_spin_lock_irqsave(&e9sw.lock, flags);
	for (i = 0, n = 0; i < E9SW_FLIGHT; i++) {
		struct e9sw_cb *c = &e9sw.flight[i];

		if (!c->task)
			continue;
		n++;
		e9sw_show_cb("in flight", c, now);
		/* a running task's saved stack is stale: its CPU line has it */
		if (!task_curr(c->task))
			sched_show_task(c->task);
	}
	pr_emerg("%u device PM callbacks in flight (%u not tracked), %u completed this cycle (failed %u)\n",
		 n, e9sw.flight_lost, e9sw.done, e9sw.failed);
	n = min_t(unsigned int, e9sw.done, E9SW_RING);
	first = e9sw.done - n;
	for (i = 0; i < n; i++)
		e9sw_show_cb("done", &e9sw.ring[(first + i) % E9SW_RING], now);
	raw_spin_unlock_irqrestore(&e9sw.lock, flags);

	for_each_online_cpu(cpu)
		if (!READ_ONCE(*per_cpu_ptr(&e9sw_answered, cpu)))
			pr_emerg("cpu%u: no answer to the report IPI in %u ms (interrupts off?)\n",
				 cpu, E9SW_STAGE2_MS);

	ret = s3c2410wdt_crownlte_stop_petting_rearm("sleep watch", &proof);
	e9sw_wdt_report(ret, &proof);
	/* the restart guard's SWRESET exception: this panic, on this CPU */
	WRITE_ONCE(e9sw_panic_on, smp_processor_id() + 1);
	panic("sleep watch: %s cycle %u stuck in %s (TRIAL ONLY)",
	      e9sw.deep ? "deep" : "s2idle", e9sw.cycle,
	      e9sw_phase_name(e9sw.phase));
}

static enum hrtimer_restart e9sw_fire(struct hrtimer *t)
{
	if (!READ_ONCE(e9sw.armed))
		return HRTIMER_NORESTART;
	if (!e9sw.reported) {
		e9sw.reported = true;
		e9sw_stage1();
		hrtimer_forward_now(t, ms_to_ktime(E9SW_STAGE2_MS));
		return HRTIMER_RESTART;
	}
	e9sw_stage2();
	return HRTIMER_NORESTART;
}

/* ------------------------------------------------------------------------ */
/* PM core tracepoints                                                      */
/* ------------------------------------------------------------------------ */

static void e9sw_arm(void)
{
	unsigned long flags;

	e9sw_snapshot();
	raw_spin_lock_irqsave(&e9sw.lock, flags);
	e9sw.cycle++;
	e9sw.deep = pm_suspend_target_state == PM_SUSPEND_MEM;
	e9sw.reported = false;
	memset(e9sw.flight, 0, sizeof(e9sw.flight));
	e9sw.flight_lost = 0;
	e9sw.done = 0;
	memset(e9sw.cnt, 0, sizeof(e9sw.cnt));
	memset(e9sw.sum_ns, 0, sizeof(e9sw.sum_ns));
	e9sw.failed = 0;
	e9sw.slow_printed = 0;
	e9sw.slow_dropped = 0;
	e9sw.armed_at = ktime_get();
	WRITE_ONCE(e9sw.armed, true);
	raw_spin_unlock_irqrestore(&e9sw.lock, flags);
	hrtimer_start(&e9sw.timer, ms_to_ktime(e9sw.budget_ms),
		      HRTIMER_MODE_REL_HARD);
}

static void e9sw_disarm(void)
{
	s64 awake;

	WRITE_ONCE(e9sw.armed, false);
	/* a running callback is short (stage 1) or panics (stage 2) */
	hrtimer_cancel(&e9sw.timer);
	awake = ktime_ms_delta(ktime_get(), e9sw.armed_at);
	if (e9sw.deep)
		pr_info("deep cycle %u: %lld ms awake (budget %u ms)%s; callbacks prepare %u suspend %u late %u noirq %u; back: noirq %u (%llu ms) early %u (%llu ms) resume %u (%llu ms) complete %u; failed %u; slow lines %u (+%u not printed); untracked %u\n",
			e9sw.cycle, awake, e9sw.budget_ms,
			e9sw.reported ? ", STALL REPORTED then completed" : "",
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
	else if (e9sw.reported || awake * 2 > e9sw.budget_ms)
		pr_warn("s2idle cycle %u: %lld ms awake (budget %u ms)%s\n",
			e9sw.cycle, awake, e9sw.budget_ms,
			e9sw.reported ? ", STALL REPORTED then completed" : "");
}

static void e9sw_tp_phase(void *data, const char *action, int val, bool start)
{
	enum e9sw_phase p = e9sw_phase_of(action);
	unsigned long flags;

	if (p == E9SW_PH_NONE)
		return;
	if (p == E9SW_PH_PREPARE && start)
		e9sw_arm();
	if (!READ_ONCE(e9sw.armed))
		return;
	raw_spin_lock_irqsave(&e9sw.lock, flags);
	e9sw.phase = p;
	e9sw.phase_open = start;
	e9sw.phase_t0 = local_clock();
	raw_spin_unlock_irqrestore(&e9sw.lock, flags);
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

	if (!READ_ONCE(e9sw.armed))
		return;
	raw_spin_lock_irqsave(&e9sw.lock, flags);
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
}

static void e9sw_tp_cb_end(void *data, struct device *dev, int error)
{
	enum e9sw_line line = E9SW_LINE_NONE;
	struct e9sw_cb done = { };
	unsigned long flags;
	unsigned int i;

	if (!READ_ONCE(e9sw.armed))
		return;
	raw_spin_lock_irqsave(&e9sw.lock, flags);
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
 * panic being restarted is the watch's own stall panic, called on @cpu
 * (the guard passes the panic CPU it runs on). Any context.
 */
bool exynos9810_sleep_watch_panicked(unsigned int cpu)
{
	return READ_ONCE(e9sw_panic_on) == (int)cpu + 1;
}

/*
 * Any other panic while a cycle is armed (softlockup_panic, an oops, a
 * hung callback that panics), on the panic CPU before kmsg_dump: the same
 * proven CL0 final stop as stage 2, so a counter that s2idle switched off
 * (or a deep sleep lost) still resets the SoC after the refused restart.
 * Stage 2 has done it already for the watch's own panic.
 */
static int e9sw_panic_notify(struct notifier_block *nb, unsigned long ev,
			     void *msg)
{
	struct crownlte_wdt_proof proof = { };
	int ret;

	if (!READ_ONCE(e9sw.armed) || READ_ONCE(e9sw_panic_on))
		return NOTIFY_DONE;
	pr_emerg("panic inside %s cycle %u (phase %s): CL0 watchdog final stop\n",
		 e9sw.deep ? "deep" : "s2idle", e9sw.cycle,
		 e9sw_phase_name(e9sw.phase));
	ret = s3c2410wdt_crownlte_stop_petting_rearm("sleep watch: panic in a sleep cycle",
						     &proof);
	e9sw_wdt_report(ret, &proof);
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

	dev_warn(dev, "TRIAL ONLY: every system sleep cycle must finish within %u ms of awake time, else stall report, proven CL0 watchdog final stop and panic (GIC %s, %u INTIDs, %u IRQs counted)\n",
		 e9sw.budget_ms, e9sw.gicd && e9sw.gicc ? "mapped" : "not mapped",
		 e9sw.gic_lines, e9sw.snap_irqs);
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
