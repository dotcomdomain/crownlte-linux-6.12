// SPDX-License-Identifier: GPL-2.0
/*
 * crownlte idle wakeup statistics (efficiency-1 measurement self-test).
 *
 * Opt-in by DT only (compatible "samsung,crownlte-idle-stats"); without the
 * node nothing is registered and no tracepoint is touched. Over a window it
 * records, per CPU:
 *
 *   - idle exits ("wakes") and the source of each: the first interrupt
 *     handled after the exit (irq_handler_entry, which also covers the arch
 *     timer PPI and the IPIs), refined by the IPI reason (ipi_entry) and by
 *     the first hrtimer that expires inside that interrupt
 *     (hrtimer_expire_entry), so a timer wake names its timer function;
 *   - every handled interrupt, IPI, hrtimer, timer_list expiry and work item
 *     (by function), for the "top periodic" lists;
 *   - idle entries and how many kept the scheduler tick running
 *     (tick_nohz_tick_stopped() at cpu_idle entry, after the governor);
 *   - cpuidle state usage/residency/above/below deltas per state.
 *
 * Windows start at fixed boot times from DT (and each may switch the
 * cpuidle governor first, restoring the original after the last window), or
 * on demand through /sys/devices/platform/<node>/run (write seconds, root).
 * The report is printed with the "idle-stats:" prefix and kept for
 * .../report. The line format matches tools/testing/crownlte/idle-compare.py,
 * which computes the same per-CPU numbers on 4.9 from /proc/interrupts and
 * cpuidle sysfs over adb (Documentation/crownlte/efficiency-1.md).
 *
 * Cost while a window runs: a few per-CPU counter updates per interrupt, timer
 * and idle transition, with local interrupts off. Outside windows the probes
 * are unregistered. The windows themselves add one work item at each end.
 */
#define pr_fmt(fmt) "idle-stats: " fmt

#include <linux/cpu.h>
#include <linux/cpuidle.h>
#include <linux/cpumask.h>
#include <linux/fs.h>
#include <linux/hash.h>
#include <linux/hrtimer.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/irqnr.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/percpu.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/sysfs.h>
#include <linux/tick.h>
#include <linux/timer.h>
#include <linux/topology.h>
#include <linux/tracepoint.h>
#include <linux/workqueue.h>

#include <trace/events/ipi.h>
#include <trace/events/irq.h>
#include <trace/events/power.h>
#include <trace/events/timer.h>
#include <trace/events/workqueue.h>
#include <soc/samsung/crownlte-trial.h>

#include "cpuidle.h"

#define IS_MAX_WINDOWS		8
#define IS_WIN_MIN_MS		5000
#define IS_WIN_MAX_MS		600000
#define IS_START_DEFAULT_MS	180000
#define IS_WIN_DEFAULT_MS	60000
/* integration-11: one timed trial at a time (crownlte-trial.h) */
#define IS_TRIAL_WAIT_MS	2000
static const char is_who[] = "idle-stats window";
static unsigned int is_trial_waits;
#define IS_GAP_DEFAULT_MS	60000
#define IS_FN_BITS		7
#define IS_FN_SLOTS		(1 << IS_FN_BITS)
#define IS_FN_PROBE		8
#define IS_IPI_SLOTS		8
#define IS_MAX_IRQS		4096
#define IS_IDX			4	/* idle state indexes counted separately */
#define IS_TOP			12
#define IS_MAX_CL		8	/* clusters listed; more share the last row */
#define IS_REPORT_SIZE		(48 * 1024)

/* wake attribution state of one CPU */
enum { IS_P_NONE, IS_P_WOKE, IS_P_IRQ, IS_P_DONE };

struct is_fn {
	void *fn;
	u32 n;
	u32 wake;
};

struct is_cpu {
	u8 pend;
	u32 wakes;		/* idle exits */
	u32 wakes_noirq;	/* exits not followed by an interrupt */
	u32 entries[IS_IDX];	/* idle entries by state index */
	u32 entries_tick[IS_IDX];	/* ... with the tick still running */
	u32 drops;		/* function table full */
	u32 *irq_n;		/* [is_nr_irqs] handled */
	u32 *irq_wake;		/* [is_nr_irqs] first after an idle exit */
	u32 irq_other, irq_other_wake;	/* irq >= is_nr_irqs */
	struct is_fn ipi[IS_IPI_SLOTS];
	struct is_fn hrt[IS_FN_SLOTS];
	struct is_fn tmr[IS_FN_SLOTS];
	struct is_fn wq[IS_FN_SLOTS];
};

struct is_usage {
	u64 usage, time_ns, above, below, rejected;
};

/* one merged function row of a report */
struct is_row {
	void *fn;
	u64 n, wake;
	u32 *cpu_n;		/* [nr_cpu_ids] */
};

static struct device *is_dev;
static DEFINE_MUTEX(is_lock);		/* windows, report, governor */
static struct is_cpu __percpu *is_pcpu;
static unsigned int is_nr_irqs;
static bool is_active;			/* read by the probes */
static struct is_usage *is_u0;		/* [nr_cpu_ids * CPUIDLE_STATE_MAX] */
static ktime_t is_t0;
static char *is_report;
static size_t is_report_len;
static unsigned int is_runs;

/* DT schedule */
static u32 is_start_ms = IS_START_DEFAULT_MS, is_win_ms = IS_WIN_DEFAULT_MS,
	   is_gap_ms = IS_GAP_DEFAULT_MS, is_nwin;
static const char *is_gov[IS_MAX_WINDOWS];
static char is_gov_orig[CPUIDLE_NAME_LEN];
static unsigned int is_win_next;	/* next scheduled window */
static bool is_win_manual;		/* the running window came from sysfs */
static struct delayed_work is_start_work, is_end_work;

/* ---- probes (per CPU, local interrupts off) ---------------------------- */

static struct is_fn *is_fn_slot(struct is_cpu *c, struct is_fn *t, void *fn)
{
	unsigned int h = hash_ptr(fn, IS_FN_BITS), i;

	for (i = 0; i < IS_FN_PROBE; i++) {
		struct is_fn *e = &t[(h + i) & (IS_FN_SLOTS - 1)];

		if (e->fn == fn)
			return e;
		if (!e->fn) {
			e->fn = fn;
			return e;
		}
	}
	c->drops++;
	return NULL;
}

static void is_probe_idle(void *data, unsigned int state, unsigned int cpu)
{
	struct is_cpu *c;
	unsigned long flags;

	if (!READ_ONCE(is_active))
		return;
	local_irq_save(flags);
	c = this_cpu_ptr(is_pcpu);
	if ((int)state == PWR_EVENT_EXIT) {
		c->wakes++;
		c->pend = IS_P_WOKE;
	} else {
		unsigned int i = min_t(unsigned int, state, IS_IDX - 1);

		if (c->pend == IS_P_WOKE)
			c->wakes_noirq++;
		c->pend = IS_P_NONE;
		c->entries[i]++;
		if (!tick_nohz_tick_stopped())
			c->entries_tick[i]++;
	}
	local_irq_restore(flags);
}

static void is_probe_irq(void *data, int irq, struct irqaction *action)
{
	struct is_cpu *c;
	unsigned long flags;
	bool wake;

	if (!READ_ONCE(is_active))
		return;
	local_irq_save(flags);
	c = this_cpu_ptr(is_pcpu);
	wake = c->pend == IS_P_WOKE;
	if (wake)
		c->pend = IS_P_IRQ;
	if (irq >= 0 && irq < is_nr_irqs) {
		c->irq_n[irq]++;
		if (wake)
			c->irq_wake[irq]++;
	} else {
		c->irq_other++;
		if (wake)
			c->irq_other_wake++;
	}
	local_irq_restore(flags);
}

static void is_probe_irq_exit(void *data, int irq, struct irqaction *action,
			      int ret)
{
	struct is_cpu *c;
	unsigned long flags;

	if (!READ_ONCE(is_active))
		return;
	local_irq_save(flags);
	c = this_cpu_ptr(is_pcpu);
	if (c->pend == IS_P_IRQ)
		c->pend = IS_P_DONE;
	local_irq_restore(flags);
}

static void is_probe_ipi(void *data, const char *reason)
{
	struct is_cpu *c;
	unsigned long flags;
	unsigned int i;

	if (!READ_ONCE(is_active))
		return;
	local_irq_save(flags);
	c = this_cpu_ptr(is_pcpu);
	for (i = 0; i < IS_IPI_SLOTS; i++) {
		struct is_fn *e = &c->ipi[i];

		if (e->fn && e->fn != reason)
			continue;
		e->fn = (void *)reason;
		e->n++;
		if (c->pend == IS_P_IRQ)
			e->wake++;
		break;
	}
	if (i == IS_IPI_SLOTS)
		c->drops++;
	local_irq_restore(flags);
}

static void is_probe_hrtimer(void *data, struct hrtimer *t, ktime_t *now)
{
	struct is_cpu *c;
	struct is_fn *e;
	unsigned long flags;

	if (!READ_ONCE(is_active))
		return;
	local_irq_save(flags);
	c = this_cpu_ptr(is_pcpu);
	e = is_fn_slot(c, c->hrt, (void *)t->function);
	if (e) {
		e->n++;
		if (c->pend == IS_P_IRQ)
			e->wake++;
	}
	if (c->pend == IS_P_IRQ)
		c->pend = IS_P_DONE;
	local_irq_restore(flags);
}

static void is_probe_timer(void *data, struct timer_list *t,
			   unsigned long baseclk)
{
	struct is_cpu *c;
	struct is_fn *e;
	unsigned long flags;

	if (!READ_ONCE(is_active))
		return;
	local_irq_save(flags);
	c = this_cpu_ptr(is_pcpu);
	e = is_fn_slot(c, c->tmr, (void *)t->function);
	if (e)
		e->n++;
	local_irq_restore(flags);
}

static void is_probe_work(void *data, struct work_struct *w)
{
	struct is_cpu *c;
	struct is_fn *e;
	unsigned long flags;

	if (!READ_ONCE(is_active))
		return;
	local_irq_save(flags);
	c = this_cpu_ptr(is_pcpu);
	e = is_fn_slot(c, c->wq, (void *)w->func);
	if (e)
		e->n++;
	local_irq_restore(flags);
}

static int is_register(void)
{
	int ret;

	ret = register_trace_cpu_idle(is_probe_idle, NULL);
	if (ret)
		return ret;
	ret = register_trace_irq_handler_entry(is_probe_irq, NULL);
	if (ret)
		goto e_idle;
	ret = register_trace_irq_handler_exit(is_probe_irq_exit, NULL);
	if (ret)
		goto e_irq;
	ret = register_trace_ipi_entry(is_probe_ipi, NULL);
	if (ret)
		goto e_irq_exit;
	ret = register_trace_hrtimer_expire_entry(is_probe_hrtimer, NULL);
	if (ret)
		goto e_ipi;
	ret = register_trace_timer_expire_entry(is_probe_timer, NULL);
	if (ret)
		goto e_hrt;
	ret = register_trace_workqueue_execute_start(is_probe_work, NULL);
	if (ret)
		goto e_tmr;
	return 0;

e_tmr:
	unregister_trace_timer_expire_entry(is_probe_timer, NULL);
e_hrt:
	unregister_trace_hrtimer_expire_entry(is_probe_hrtimer, NULL);
e_ipi:
	unregister_trace_ipi_entry(is_probe_ipi, NULL);
e_irq_exit:
	unregister_trace_irq_handler_exit(is_probe_irq_exit, NULL);
e_irq:
	unregister_trace_irq_handler_entry(is_probe_irq, NULL);
e_idle:
	unregister_trace_cpu_idle(is_probe_idle, NULL);
	tracepoint_synchronize_unregister();
	return ret;
}

static void is_unregister(void)
{
	unregister_trace_workqueue_execute_start(is_probe_work, NULL);
	unregister_trace_timer_expire_entry(is_probe_timer, NULL);
	unregister_trace_hrtimer_expire_entry(is_probe_hrtimer, NULL);
	unregister_trace_ipi_entry(is_probe_ipi, NULL);
	unregister_trace_irq_handler_exit(is_probe_irq_exit, NULL);
	unregister_trace_irq_handler_entry(is_probe_irq, NULL);
	unregister_trace_cpu_idle(is_probe_idle, NULL);
	/* every probe that saw is_active has returned after this */
	tracepoint_synchronize_unregister();
}

/* ---- buffers ------------------------------------------------------------ */

static void is_free(void)
{
	unsigned int cpu;

	if (is_pcpu) {
		for_each_possible_cpu(cpu) {
			struct is_cpu *c = per_cpu_ptr(is_pcpu, cpu);

			kfree(c->irq_n);
			kfree(c->irq_wake);
		}
		free_percpu(is_pcpu);
		is_pcpu = NULL;
	}
	kfree(is_u0);
	is_u0 = NULL;
}

static int is_alloc(void)
{
	unsigned int cpu;

	is_nr_irqs = min_t(unsigned int, nr_irqs, IS_MAX_IRQS);
	is_pcpu = alloc_percpu(struct is_cpu);
	is_u0 = kcalloc(nr_cpu_ids * CPUIDLE_STATE_MAX, sizeof(*is_u0),
			GFP_KERNEL);
	if (!is_pcpu || !is_u0)
		goto fail;
	for_each_possible_cpu(cpu) {
		struct is_cpu *c = per_cpu_ptr(is_pcpu, cpu);

		c->irq_n = kcalloc(is_nr_irqs, sizeof(u32), GFP_KERNEL);
		c->irq_wake = kcalloc(is_nr_irqs, sizeof(u32), GFP_KERNEL);
		if (!c->irq_n || !c->irq_wake)
			goto fail;
	}
	return 0;
fail:
	is_free();
	return -ENOMEM;
}

/* cpuidle counters of every possible CPU; a CPU without a device reads 0 */
static void is_read_usage(struct is_usage *u)
{
	unsigned int cpu, i;

	memset(u, 0, nr_cpu_ids * CPUIDLE_STATE_MAX * sizeof(*u));
	for_each_possible_cpu(cpu) {
		struct cpuidle_device *dev = per_cpu(cpuidle_devices, cpu);
		struct cpuidle_driver *drv;

		if (!dev)
			continue;
		drv = cpuidle_get_cpu_driver(dev);
		if (!drv)
			continue;
		for (i = 0; i < drv->state_count && i < CPUIDLE_STATE_MAX; i++) {
			struct is_usage *d = &u[cpu * CPUIDLE_STATE_MAX + i];
			struct cpuidle_state_usage *s = &dev->states_usage[i];

			d->usage = READ_ONCE(s->usage);
			d->time_ns = READ_ONCE(s->time_ns);
			d->above = READ_ONCE(s->above);
			d->below = READ_ONCE(s->below);
			d->rejected = READ_ONCE(s->rejected);
		}
	}
}

/* ---- governor ---------------------------------------------------------- */

/* is_lock held; returns the governor in use afterwards */
static const char *is_switch_governor(const char *name)
{
	struct cpuidle_governor *gov;

	mutex_lock(&cpuidle_lock);
	if (name && cpuidle_curr_governor &&
	    strncmp(name, cpuidle_curr_governor->name, CPUIDLE_NAME_LEN)) {
		gov = cpuidle_find_governor(name);
		if (!gov)
			pr_warn("governor \"%s\" not built in: keeping %s\n",
				name, cpuidle_curr_governor->name);
		else if (cpuidle_switch_governor(gov))
			pr_warn("governor \"%s\" refused: keeping %s\n", name,
				cpuidle_curr_governor->name);
	}
	name = cpuidle_curr_governor ? cpuidle_curr_governor->name : "none";
	mutex_unlock(&cpuidle_lock);
	return name;
}

/* ---- report ------------------------------------------------------------ */

static __printf(1, 2) noinline_for_stack void is_out(const char *fmt, ...)
{
	char line[512];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vscnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	pr_info("%s\n", line);
	if (is_report && is_report_len + n + 2 < IS_REPORT_SIZE) {
		memcpy(is_report + is_report_len, line, n);
		is_report_len += n;
		is_report[is_report_len++] = '\n';
		is_report[is_report_len] = '\0';
	}
}

/* rate per second times ten, from a count over @ms */
#define IS_R(cnt, ms)	((u32)div64_u64((u64)(cnt) * 10000ULL, max_t(u64, (ms), 1)))
/* percent times ten of @ns over @ms (of one CPU, or ms * cpus) */
#define IS_P(ns, ms)	((u32)div64_u64((ns), max_t(u64, (ms), 1) * 1000ULL))
/* two printf arguments: integer part and tenths (checkpatch: a list, on purpose) */
#define IS_RF(x)	(x) / 10, (x) % 10

static int is_row_cmp(const void *a, const void *b)
{
	const struct is_row *x = a, *y = b;

	if (x->wake != y->wake)
		return x->wake < y->wake ? 1 : -1;
	if (x->n != y->n)
		return x->n < y->n ? 1 : -1;
	return 0;
}

static int is_row_cmp_n(const void *a, const void *b)
{
	const struct is_row *x = a, *y = b;

	if (x->n != y->n)
		return x->n < y->n ? 1 : -1;
	return 0;
}

/* merge one function table (offset @off into struct is_cpu) of all CPUs */
static unsigned int is_merge(struct is_row *rows, u32 *cpu_n, size_t off,
			     unsigned int slots)
{
	unsigned int cpu, i, j, nr = 0;

	for_each_possible_cpu(cpu) {
		struct is_fn *t = (void *)per_cpu_ptr(is_pcpu, cpu) + off;

		for (i = 0; i < slots; i++) {
			if (!t[i].fn || (!t[i].n && !t[i].wake))
				continue;
			for (j = 0; j < nr && rows[j].fn != t[i].fn; j++)
				;
			if (j == nr) {
				rows[nr].fn = t[i].fn;
				rows[nr].n = rows[nr].wake = 0;
				rows[nr].cpu_n = cpu_n + nr * nr_cpu_ids;
				memset(rows[nr].cpu_n, 0, nr_cpu_ids * sizeof(u32));
				nr++;
			}
			rows[j].n += t[i].n;
			rows[j].wake += t[i].wake;
			rows[j].cpu_n[cpu] += t[i].n;
		}
	}
	return nr;
}

static void is_cpus_str(char *b, size_t sz, const u32 *cpu_n, u64 ms)
{
	unsigned int cpu;
	size_t n = 0;

	b[0] = '\0';
	for_each_possible_cpu(cpu) {
		u32 r = IS_R(cpu_n[cpu], ms);

		if (cpu_n[cpu] && n < sz)
			n += scnprintf(b + n, sz - n, " c%u=%u.%u", cpu, IS_RF(r));
	}
}

static noinline_for_stack void is_print_fns(const char *what, size_t off,
					    unsigned int slots, bool by_wake,
					    u64 ms)
{
	unsigned int max = nr_cpu_ids * slots, nr, i;
	struct is_row *rows;
	u32 *cpu_n;
	char b[160];

	rows = kcalloc(max, sizeof(*rows), GFP_KERNEL);
	cpu_n = kcalloc((size_t)max * nr_cpu_ids, sizeof(u32), GFP_KERNEL);
	if (!rows || !cpu_n) {
		is_out("%s: no memory for the merge", what);
		goto out;
	}
	nr = is_merge(rows, cpu_n, off, slots);
	sort(rows, nr, sizeof(*rows), by_wake ? is_row_cmp : is_row_cmp_n, NULL);
	for (i = 0; i < nr && i < IS_TOP; i++) {
		u32 r = IS_R(rows[i].n, ms), w = IS_R(rows[i].wake, ms);

		is_cpus_str(b, sizeof(b), rows[i].cpu_n, ms);
		if (by_wake)
			is_out("top %s: %ps %u.%u/s wakes %u.%u/s |%s", what,
			       rows[i].fn, IS_RF(r), IS_RF(w), b);
		else
			is_out("top %s: %ps %u.%u/s |%s", what, rows[i].fn,
			       IS_RF(r), b);
	}
	if (!nr)
		is_out("top %s: none", what);
out:
	kfree(cpu_n);
	kfree(rows);
}

#define IS_NAME_LEN	32

/*
 * Name and effective affinity of @irq, copied under desc->lock (Sol R1-S4:
 * free_irq() unlinks and frees the action, and its name, under that lock;
 * irq_lock_sparse() in the caller keeps the descriptor itself).
 */
static void is_irq_name(unsigned int irq, char *name, char *aff, size_t asz)
{
	struct irq_desc *desc = irq_to_desc(irq);
	unsigned long flags;

	strscpy(name, "?", IS_NAME_LEN);
	aff[0] = '\0';
	if (!desc)
		return;
	raw_spin_lock_irqsave(&desc->lock, flags);
	if (desc->action && desc->action->name)
		strscpy(name, desc->action->name, IS_NAME_LEN);
	scnprintf(aff, asz, "%*pbl", cpumask_pr_args(
		  irq_data_get_effective_affinity_mask(&desc->irq_data)));
	raw_spin_unlock_irqrestore(&desc->lock, flags);
}

/* devices and IPIs of one CPU, by wakes then count */
static noinline_for_stack void is_print_cpu_irqs(unsigned int cpu, u64 ms)
{
	struct is_cpu *c = per_cpu_ptr(is_pcpu, cpu);
	unsigned int shown = 0, i, irq, best;
	char line[400], aff[48], name[IS_NAME_LEN];
	size_t n = 0;
	u32 done[IS_TOP];

	n = scnprintf(line, sizeof(line), "cpu%u irqs:", cpu);
	/* IPIs by reason */
	for (i = 0; i < IS_IPI_SLOTS && c->ipi[i].fn; i++) {
		u32 r = IS_R(c->ipi[i].n, ms), w = IS_R(c->ipi[i].wake, ms);

		n += scnprintf(line + n, sizeof(line) - n, " [IPI %s %u.%u w%u.%u]",
			       (const char *)c->ipi[i].fn, IS_RF(r), IS_RF(w));
	}
	is_out("%s", line);

	/* the IS_TOP busiest non-IPI interrupts, by wakes then count */
	n = scnprintf(line, sizeof(line), "cpu%u devirqs:", cpu);
	while (shown < IS_TOP) {
		u64 bk = 0, k;

		best = UINT_MAX;
		for (irq = 0; irq < is_nr_irqs; irq++) {
			bool seen = false;

			if (!c->irq_n[irq])
				continue;
			for (i = 0; i < shown; i++)
				seen |= done[i] == irq;
			if (seen)
				continue;
			k = ((u64)c->irq_wake[irq] << 32) | c->irq_n[irq];
			if (k > bk) {
				bk = k;
				best = irq;
			}
		}
		if (best == UINT_MAX)
			break;
		done[shown++] = best;
		{
			u32 r = IS_R(c->irq_n[best], ms);
			u32 w = IS_R(c->irq_wake[best], ms);

			is_irq_name(best, name, aff, sizeof(aff));
			if (!strcmp(name, "IPI"))
				continue;	/* listed by reason above */
			n += scnprintf(line + n, sizeof(line) - n,
				       " [%u:%s %u.%u w%u.%u aff %s]", best, name,
				       IS_RF(r), IS_RF(w), aff);
		}
	}
	if (c->irq_other) {
		u32 r = IS_R(c->irq_other, ms), w = IS_R(c->irq_other_wake, ms);

		n += scnprintf(line + n, sizeof(line) - n, " [irq>=%u %u.%u w%u.%u]",
			       is_nr_irqs, IS_RF(r), IS_RF(w));
	}
	is_out("%s", line);
}

static noinline_for_stack void is_print_cpu(unsigned int cpu,
					    const struct is_usage *u1, u64 ms,
					    u64 *cl_idle_ns, u64 *cl_state_ns,
					    u64 *cl_wakes)
{
	struct cpuidle_device *dev = per_cpu(cpuidle_devices, cpu);
	struct cpuidle_driver *drv = dev ? cpuidle_get_cpu_driver(dev) : NULL;
	struct is_cpu *c = per_cpu_ptr(is_pcpu, cpu);
	u32 tick_e = 0, all_e = 0, irqw = 0, timer_w = 0, ipi_w = 0;
	u64 idle_ns = 0;
	char line[480];
	size_t n;
	unsigned int i, irq;
	char aff[8], name[IS_NAME_LEN];

	for (i = 0; i < IS_IDX; i++) {
		all_e += c->entries[i];
		tick_e += c->entries_tick[i];
	}
	for (irq = 0; irq < is_nr_irqs; irq++) {
		if (!c->irq_wake[irq])
			continue;
		irqw += c->irq_wake[irq];
		is_irq_name(irq, name, aff, sizeof(aff));
		if (!strcmp(name, "arch_timer"))
			timer_w += c->irq_wake[irq];
		else if (!strcmp(name, "IPI"))
			ipi_w += c->irq_wake[irq];
	}
	irqw += c->irq_other_wake;
	if (drv)
		for (i = 0; i < drv->state_count && i < CPUIDLE_STATE_MAX; i++) {
			const struct is_usage *a = &is_u0[cpu * CPUIDLE_STATE_MAX + i];
			const struct is_usage *b = &u1[cpu * CPUIDLE_STATE_MAX + i];

			idle_ns += b->time_ns - a->time_ns;
			cl_state_ns[i] += b->time_ns - a->time_ns;
		}
	*cl_idle_ns += idle_ns;
	*cl_wakes += c->wakes;
	{
		u32 wr = IS_R(c->wakes, ms), tr = IS_R(timer_w, ms);
		u32 ir = IS_R(ipi_w, ms), dr = IS_R(irqw - timer_w - ipi_w, ms);
		u32 nr = IS_R(c->wakes_noirq, ms);
		u32 idle_pm = IS_P(idle_ns, ms);

		is_out("cpu%u: idle %u.%u%% wakes %u.%u/s (timer %u.%u ipi %u.%u dev %u.%u none %u.%u) entries %u tick-kept %u%%",
		       cpu, IS_RF(idle_pm), IS_RF(wr), IS_RF(tr), IS_RF(ir),
		       IS_RF(dr), IS_RF(nr), all_e,
		       all_e ? (u32)div_u64((u64)tick_e * 100, all_e) : 0);
	}
	if (!drv)
		return;
	n = scnprintf(line, sizeof(line), "cpu%u states:", cpu);
	for (i = 0; i < drv->state_count && i < CPUIDLE_STATE_MAX; i++) {
		const struct is_usage *a = &is_u0[cpu * CPUIDLE_STATE_MAX + i];
		const struct is_usage *b = &u1[cpu * CPUIDLE_STATE_MAX + i];
		u64 cnt = b->usage - a->usage, t = b->time_ns - a->time_ns;
		u32 r = IS_R(cnt, ms);
		u32 res = IS_P(t, ms);
		u32 avg = cnt ? (u32)div64_u64(t, cnt * 1000ULL) : 0;
		u32 tk = i < IS_IDX && c->entries[i] ?
			 (u32)div_u64((u64)c->entries_tick[i] * 100, c->entries[i]) : 0;

		n += scnprintf(line + n, sizeof(line) - n,
			       " [%s%s %u.%u/s res %u.%u%% avg %u us above %llu below %llu rej %llu tick-kept %u%%]",
			       drv->states[i].name,
			       dev->states_usage[i].disable ? " (off)" : "",
			       IS_RF(r), IS_RF(res), avg, b->above - a->above,
			       b->below - a->below, b->rejected - a->rejected, tk);
	}
	is_out("%s", line);
}

/* row of @cpu in clusters[0..ncl): its cluster, or the last row if unlisted */
static unsigned int is_row_of(const int *clusters, unsigned int ncl,
			      unsigned int cpu)
{
	int id = topology_cluster_id(cpu);
	unsigned int i;

	for (i = 0; i < ncl; i++)
		if (clusters[i] == id)
			return i;
	return ncl - 1;
}

static noinline_for_stack void is_print(const char *gov, u64 ms,
					const struct is_usage *u1)
{
	unsigned int cpu, cl, i, ncl = 0, drops = 0;
	int clusters[IS_MAX_CL];

	irq_lock_sparse();	/* irq_to_desc() for the names below */
	is_out("window %u: %llu ms, governor %s, HZ %u, uptime %lld s, %s",
	       is_runs, ms, gov, HZ, ktime_to_ms(ktime_get_boottime()) / 1000,
	       is_win_manual ? "manual (sysfs run)" : "scheduled (DT)");

	for_each_possible_cpu(cpu) {
		int id = topology_cluster_id(cpu);

		for (i = 0; i < ncl && clusters[i] != id; i++)
			;
		if (i == ncl && ncl < IS_MAX_CL)
			clusters[ncl++] = id;
	}
	for (cl = 0; cl < ncl; cl++) {
		u64 idle_ns = 0, wakes = 0, st_ns[CPUIDLE_STATE_MAX] = { 0 };
		unsigned int ncpu = 0;
		char line[300];
		size_t n;
		u32 p, w;

		for_each_possible_cpu(cpu) {
			if (is_row_of(clusters, ncl, cpu) != cl)
				continue;
			ncpu++;
			is_print_cpu(cpu, u1, ms, &idle_ns, st_ns, &wakes);
		}
		p = IS_P(idle_ns, ms * max(ncpu, 1U));
		w = IS_R(wakes, ms * max(ncpu, 1U));
		n = scnprintf(line, sizeof(line), "cluster%d (%u cpus): idle %u.%u%% wakes %u.%u/s per cpu, residency:",
			      clusters[cl], ncpu, IS_RF(p), IS_RF(w));
		for (i = 0; i < CPUIDLE_STATE_MAX; i++) {
			if (!st_ns[i])
				continue;
			p = IS_P(st_ns[i], ms * max(ncpu, 1U));
			n += scnprintf(line + n, sizeof(line) - n,
				       " state%u %u.%u%%", i, IS_RF(p));
		}
		is_out("%s", line);
	}
	for_each_possible_cpu(cpu)
		is_print_cpu_irqs(cpu, ms);
	irq_unlock_sparse();
	is_print_fns("wake/hrtimer", offsetof(struct is_cpu, hrt), IS_FN_SLOTS,
		     true, ms);
	is_print_fns("timer_list", offsetof(struct is_cpu, tmr), IS_FN_SLOTS,
		     false, ms);
	is_print_fns("work", offsetof(struct is_cpu, wq), IS_FN_SLOTS, false, ms);
	for_each_possible_cpu(cpu)
		drops += per_cpu_ptr(is_pcpu, cpu)->drops;
	is_out("end window %u (table drops %u)", is_runs, drops);
}

/* ---- windows ----------------------------------------------------------- */

/* is_lock held */
/* is_lock held; sets the window type only when the window starts (R1-S2) */
static int is_window_begin(unsigned int ms, const char *gov, bool manual)
{
	int ret;

	if (READ_ONCE(is_active))
		return -EBUSY;
	/* integration-11: a window never overlaps another timed trial */
	if (!crownlte_trial_claim(is_who))
		return -EAGAIN;
	ret = is_alloc();
	if (ret) {
		crownlte_trial_release(is_who);
		return ret;
	}
	if (gov)
		is_switch_governor(gov);
	is_read_usage(is_u0);
	is_t0 = ktime_get();
	WRITE_ONCE(is_active, true);
	ret = is_register();
	if (ret) {
		WRITE_ONCE(is_active, false);
		is_free();
		crownlte_trial_release(is_who);
		pr_err("tracepoints not registered (%d): no window\n", ret);
		return ret;
	}
	is_win_manual = manual;
	mod_delayed_work(system_long_wq, &is_end_work, msecs_to_jiffies(ms));
	return 0;
}

static void is_schedule_next(void);

static void is_end_fn(struct work_struct *w)
{
	struct is_usage *u1;
	const char *gov;
	u64 ms;

	mutex_lock(&is_lock);
	if (!READ_ONCE(is_active))
		goto out;
	WRITE_ONCE(is_active, false);
	is_unregister();
	ms = ktime_ms_delta(ktime_get(), is_t0);
	u1 = kcalloc(nr_cpu_ids * CPUIDLE_STATE_MAX, sizeof(*u1), GFP_KERNEL);
	if (u1) {
		is_read_usage(u1);
		is_runs++;
		is_report_len = 0;
		if (is_report)
			is_report[0] = '\0';
		gov = is_switch_governor(NULL);
		is_print(gov, ms, u1);
		kfree(u1);
	} else {
		pr_err("no memory for the report of window %u\n", is_runs + 1);
	}
	/*
	 * The gap after a DT window runs on the original governor, whether or
	 * not the report could be built (R1-S3).
	 */
	if (!is_win_manual && is_gov_orig[0])
		is_switch_governor(is_gov_orig);
	is_free();
	crownlte_trial_release(is_who);
	if (!is_win_manual)
		is_schedule_next();
out:
	mutex_unlock(&is_lock);
}

/* is_lock held: arm the next DT window, or restore the governor */
static void is_schedule_next(void)
{
	unsigned long delay;
	s64 up = ktime_to_ms(ktime_get_boottime());

	if (is_win_next >= is_nwin) {
		if (is_nwin)
			pr_info("%u scheduled window(s) done, governor %s\n",
				is_nwin, is_switch_governor(NULL));
		return;
	}
	if (!is_win_next)
		delay = is_start_ms > up ? msecs_to_jiffies(is_start_ms - up) : 0;
	else
		delay = msecs_to_jiffies(is_gap_ms);
	mod_delayed_work(system_long_wq, &is_start_work, delay);
}

static void is_start_fn(struct work_struct *w)
{
	unsigned int i;
	int ret;

	mutex_lock(&is_lock);
	if (READ_ONCE(is_active)) {
		/* a manual window runs: try again after it */
		mod_delayed_work(system_long_wq, &is_start_work,
				 msecs_to_jiffies(is_win_ms));
		goto out;
	}
	i = is_win_next++;
	ret = is_window_begin(is_win_ms, is_gov[i], false);
	if (ret == -EAGAIN) {
		/* integration-11: another timed trial runs: this window waits */
		is_win_next--;
		if (!is_trial_waits++)
			pr_info("window %u waits for the %s trial to end\n", i + 1,
				crownlte_trial_holder() ?: "other");
		mod_delayed_work(system_long_wq, &is_start_work,
				 msecs_to_jiffies(IS_TRIAL_WAIT_MS));
		goto out;
	}
	if (ret) {
		if (is_gov_orig[0])
			is_switch_governor(is_gov_orig);
		is_schedule_next();
	} else {
		pr_info("window %u of %u started: %u ms%s%s\n", i + 1, is_nwin,
			is_win_ms, is_gov[i] ? ", governor " : "",
			is_gov[i] ? is_gov[i] : "");
	}
out:
	mutex_unlock(&is_lock);
}

/* ---- sysfs ------------------------------------------------------------- */

static ssize_t run_store(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t count)
{
	unsigned int s;
	int ret;

	ret = kstrtouint(buf, 0, &s);
	if (ret)
		return ret;
	if (s * 1000ULL < IS_WIN_MIN_MS || s * 1000ULL > IS_WIN_MAX_MS)
		return -ERANGE;
	mutex_lock(&is_lock);
	ret = is_window_begin(s * 1000, NULL, true);
	if (!ret)
		pr_info("manual window started: %u s\n", s);
	mutex_unlock(&is_lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(run);

/* the whole last report (longer than a page) */
static ssize_t report_read(struct file *f, struct kobject *kobj,
			   struct bin_attribute *attr, char *buf, loff_t off,
			   size_t count)
{
	ssize_t n;

	mutex_lock(&is_lock);
	n = memory_read_from_buffer(buf, count, &off, is_report, is_report_len);
	mutex_unlock(&is_lock);
	return n;
}
static BIN_ATTR_ADMIN_RO(report, IS_REPORT_SIZE);

static struct attribute *is_attrs[] = {
	&dev_attr_run.attr,
	NULL
};

static struct bin_attribute *is_bin_attrs[] = {
	&bin_attr_report,
	NULL
};

static const struct attribute_group is_group = {
	.attrs = is_attrs,
	.bin_attrs = is_bin_attrs,
};
__ATTRIBUTE_GROUPS(is);

/* ---- probe ------------------------------------------------------------- */

static int is_probe(struct platform_device *pdev)
{
	struct device_node *np = pdev->dev.of_node;
	const char *cur;
	int n, i;

	if (is_dev)
		return -EBUSY;
	is_report = devm_kzalloc(&pdev->dev, IS_REPORT_SIZE, GFP_KERNEL);
	if (!is_report)
		return -ENOMEM;
	is_dev = &pdev->dev;
	INIT_DELAYED_WORK(&is_start_work, is_start_fn);
	INIT_DELAYED_WORK(&is_end_work, is_end_fn);

	of_property_read_u32(np, "samsung,idle-stats-start-ms", &is_start_ms);
	of_property_read_u32(np, "samsung,idle-stats-window-ms", &is_win_ms);
	of_property_read_u32(np, "samsung,idle-stats-gap-ms", &is_gap_ms);
	of_property_read_u32(np, "samsung,idle-stats-windows", &is_nwin);
	is_win_ms = clamp_t(u32, is_win_ms, IS_WIN_MIN_MS, IS_WIN_MAX_MS);
	is_gap_ms = clamp_t(u32, is_gap_ms, 1000, IS_WIN_MAX_MS);
	is_nwin = min_t(u32, is_nwin, IS_MAX_WINDOWS);
	n = of_property_count_strings(np, "samsung,idle-stats-governors");
	for (i = 0; i < n && i < is_nwin; i++)
		of_property_read_string_index(np, "samsung,idle-stats-governors",
					      i, &is_gov[i]);
	mutex_lock(&cpuidle_lock);
	cur = cpuidle_curr_governor ? cpuidle_curr_governor->name : "";
	strscpy(is_gov_orig, cur, sizeof(is_gov_orig));
	mutex_unlock(&cpuidle_lock);

	pr_info("armed: %u window(s) of %u ms from %u ms, %u ms apart, governor %s%s; manual: echo <s> > %s/run\n",
		is_nwin, is_win_ms, is_start_ms, is_gap_ms,
		is_gov_orig[0] ? is_gov_orig : "none",
		n > 0 ? " (DT list switches per window)" : "",
		dev_name(&pdev->dev));
	mutex_lock(&is_lock);
	is_schedule_next();
	mutex_unlock(&is_lock);
	return 0;
}

static const struct of_device_id is_of_match[] = {
	{ .compatible = "samsung,crownlte-idle-stats" },
	{ }
};

static struct platform_driver is_driver = {
	.probe = is_probe,
	.driver = {
		.name = "crownlte-idle-stats",
		.of_match_table = is_of_match,
		.dev_groups = is_groups,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(is_driver);
