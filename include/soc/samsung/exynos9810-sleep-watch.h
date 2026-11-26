/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * crownlte TRIAL ONLY system sleep watch
 * (drivers/soc/samsung/exynos9810-sleep-watch.c): its pure parts, built by
 * the driver and by the host test tools/testing/crownlte/
 * e9810-sleep-watch-test.sh. Documentation/crownlte/sleep-1.md section 19.
 *
 * The block between the pure-begin and pure-end markers must compile on
 * its own after <stdbool.h> and <string.h> (host) or the kernel headers.
 */
#ifndef __SOC_SAMSUNG_EXYNOS9810_SLEEP_WATCH_H
#define __SOC_SAMSUNG_EXYNOS9810_SLEEP_WATCH_H

#ifdef __KERNEL__
#include <linux/string.h>
#include <linux/types.h>
#endif

/* e9810-sleep-watch-pure-begin */

/* The PM core's device phases, in the order one cycle runs them. */
enum e9sw_phase {
	E9SW_PH_NONE,
	E9SW_PH_PREPARE,
	E9SW_PH_SUSPEND,
	E9SW_PH_SUSPEND_LATE,
	E9SW_PH_SUSPEND_NOIRQ,
	E9SW_PH_RESUME_NOIRQ,
	E9SW_PH_RESUME_EARLY,
	E9SW_PH_RESUME,
	E9SW_PH_COMPLETE,
	E9SW_NR_PH,
};

/* The suspend_resume tracepoint action that starts and ends a phase. */
static inline const char *e9sw_phase_action(enum e9sw_phase p)
{
	switch (p) {
	case E9SW_PH_PREPARE:		return "dpm_prepare";
	case E9SW_PH_SUSPEND:		return "dpm_suspend";
	case E9SW_PH_SUSPEND_LATE:	return "dpm_suspend_late";
	case E9SW_PH_SUSPEND_NOIRQ:	return "dpm_suspend_noirq";
	case E9SW_PH_RESUME_NOIRQ:	return "dpm_resume_noirq";
	case E9SW_PH_RESUME_EARLY:	return "dpm_resume_early";
	case E9SW_PH_RESUME:		return "dpm_resume";
	case E9SW_PH_COMPLETE:		return "dpm_complete";
	default:			return NULL;
	}
}

/* Short name for log lines. */
static inline const char *e9sw_phase_name(enum e9sw_phase p)
{
	switch (p) {
	case E9SW_PH_PREPARE:		return "prepare";
	case E9SW_PH_SUSPEND:		return "suspend";
	case E9SW_PH_SUSPEND_LATE:	return "suspend_late";
	case E9SW_PH_SUSPEND_NOIRQ:	return "suspend_noirq";
	case E9SW_PH_RESUME_NOIRQ:	return "resume_noirq";
	case E9SW_PH_RESUME_EARLY:	return "resume_early";
	case E9SW_PH_RESUME:		return "resume";
	case E9SW_PH_COMPLETE:		return "complete";
	default:			return "-";
	}
}

/*
 * Phase of a suspend_resume action; E9SW_PH_NONE for every other action
 * (machine_suspend, CPU_OFF, freeze_processes, ...), so the watch never
 * acts on the tracepoints the core fires with interrupts off.
 */
static inline enum e9sw_phase e9sw_phase_of(const char *action)
{
	int p;

	if (!action)
		return E9SW_PH_NONE;
	for (p = E9SW_PH_PREPARE; p < E9SW_NR_PH; p++)
		if (!strcmp(action, e9sw_phase_action((enum e9sw_phase)p)))
			return (enum e9sw_phase)p;
	return E9SW_PH_NONE;
}

/* On the way back: the resume phases and complete. */
static inline bool e9sw_phase_back(enum e9sw_phase p)
{
	return p >= E9SW_PH_RESUME_NOIRQ && p <= E9SW_PH_COMPLETE;
}

/*
 * Progress line for one finished device PM callback: only in a deep cycle,
 * only on the way back, only when it took at least E9SW_SLOW_NS or failed;
 * at most E9SW_SLOW_LINES per cycle (the rest is counted).
 */
#define E9SW_SLOW_NS		2000000ULL
#define E9SW_SLOW_LINES		24

enum e9sw_line {
	E9SW_LINE_NONE,		/* not reported */
	E9SW_LINE_PRINT,	/* print it */
	E9SW_LINE_DROP,		/* reportable, over the cycle's line budget */
};

static inline enum e9sw_line e9sw_cb_line(bool deep, enum e9sw_phase p,
					  unsigned long long dt_ns, int err,
					  unsigned int printed)
{
	if (!deep || !e9sw_phase_back(p))
		return E9SW_LINE_NONE;
	if (dt_ns < E9SW_SLOW_NS && !err)
		return E9SW_LINE_NONE;
	return printed < E9SW_SLOW_LINES ? E9SW_LINE_PRINT : E9SW_LINE_DROP;
}

/* The awake-time budget of one cycle, from the trial DT. */
#define E9SW_BUDGET_MIN_MS	2000U
#define E9SW_BUDGET_MAX_MS	120000U

static inline bool e9sw_budget_ok(unsigned int ms)
{
	return ms >= E9SW_BUDGET_MIN_MS && ms <= E9SW_BUDGET_MAX_MS;
}

/*
 * Most frequent interrupts: @t[0..n) sorted by count, descending, unused
 * entries irq -1 count 0. A zero count is never entered; on equal counts
 * the entry added first stays first.
 */
struct e9sw_top {
	int irq;
	unsigned int count;
};

static inline void e9sw_top_init(struct e9sw_top *t, unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++) {
		t[i].irq = -1;
		t[i].count = 0;
	}
}

static inline void e9sw_top_add(struct e9sw_top *t, unsigned int n, int irq,
				unsigned int count)
{
	unsigned int i, j;

	if (!count)
		return;
	for (i = 0; i < n; i++)
		if (count > t[i].count)
			break;
	if (i == n)
		return;
	for (j = n - 1; j > i; j--)
		t[j] = t[j - 1];
	t[i].irq = irq;
	t[i].count = count;
}

/* kstat counters are 32 bits; a wrap since the snapshot still subtracts. */
static inline unsigned int e9sw_delta(unsigned int now, unsigned int then)
{
	return now - then;
}

/* GIC-400 GICD_TYPER: INTIDs the distributor implements (max 1020). */
static inline unsigned int e9sw_gic_lines(unsigned int typer)
{
	unsigned int n = 32 * ((typer & 0x1f) + 1);

	return n > 1020 ? 1020 : n;
}

/*
 * One distributor word of 32 INTIDs: the ones that can be signalled to a
 * CPU interface right now (pending and enabled), or the active ones.
 */
static inline unsigned int e9sw_gic_bits(unsigned int en, unsigned int pend,
					 unsigned int act, bool active)
{
	return active ? act : (pend & en);
}

/* e9810-sleep-watch-pure-end */

#ifdef __KERNEL__
#include <linux/kconfig.h>

/*
 * For the restart guard: the panic being restarted is the watch's own stall
 * panic, called on @cpu. Any context.
 */
#if IS_ENABLED(CONFIG_EXYNOS9810_SLEEP)
bool exynos9810_sleep_watch_panicked(unsigned int cpu);
#else
static inline bool exynos9810_sleep_watch_panicked(unsigned int cpu)
{
	return false;
}
#endif
#endif /* __KERNEL__ */

#endif /* __SOC_SAMSUNG_EXYNOS9810_SLEEP_WATCH_H */
