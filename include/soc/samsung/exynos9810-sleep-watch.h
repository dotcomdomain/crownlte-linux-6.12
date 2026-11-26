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

/*
 * The suspend_resume action around s2idle_enter() (val PM_SUSPEND_TO_IDLE,
 * interrupts on) and around a deep platform enter (interrupts off: the
 * driver ignores that one).
 */
static inline bool e9sw_sleep_action(const char *action)
{
	return action && !strcmp(action, "machine_suspend");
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

/*
 * When a cycle counts as stuck (Documentation/crownlte/sleep-1.md 19.5).
 *
 * Only awake time counts: CLOCK_MONOTONIC ns outside s2idle_enter() (the
 * PM core's machine_suspend window of an s2idle cycle, where the platform
 * legitimately waits for its wake event and CLOCK_MONOTONIC keeps running
 * if a CPU fell back to ordinary idle: tick_freeze() suspends timekeeping
 * only once every online CPU froze). A deep cycle's firmware sleep needs no
 * exclusion: syscore suspends timekeeping around it.
 *
 * Stuck: the trial DT budget of awake time without PM progress (a device
 * phase or device PM callback starting or ending, s2idle_enter()
 * returning), or E9SW_CAP_MS of awake time in all, progress or not (a
 * livelock that keeps completing callbacks; a healthy cycle needs < 1 s,
 * a slow but recoverable one, UFS error recovery in resume, can take
 * minutes: 3 x 10 s START STOP UNIT, up to 5 host resets). Before acting
 * the watch re-checks, the stage-2 delay after its report, that there was
 * no progress since (e9sw_still_stuck()).
 */
#define E9SW_BUDGET_MIN_MS	2000U
#define E9SW_CAP_MS		180000U
#define E9SW_BUDGET_MAX_MS	(E9SW_CAP_MS / 2)

static inline bool e9sw_budget_ok(unsigned int ms)
{
	return ms >= E9SW_BUDGET_MIN_MS && ms <= E9SW_BUDGET_MAX_MS;
}

struct e9sw_clock {
	unsigned long long awake_ns;	/* finished awake segments */
	unsigned long long seg_t0;	/* start of the current one */
	unsigned long long quiet_ns;	/* awake time of the last progress */
	bool asleep;			/* inside s2idle_enter() */
};

/* Awake time of the cycle at CLOCK_MONOTONIC @now (ns). */
static inline unsigned long long e9sw_awake(const struct e9sw_clock *c,
					    unsigned long long now)
{
	if (c->asleep || now < c->seg_t0)
		return c->awake_ns;
	return c->awake_ns + (now - c->seg_t0);
}

/* dpm_prepare starts: awake, progress now. */
static inline void e9sw_clk_start(struct e9sw_clock *c, unsigned long long now)
{
	c->awake_ns = 0;
	c->seg_t0 = now;
	c->quiet_ns = 0;
	c->asleep = false;
}

/* A PM progress event. */
static inline void e9sw_clk_progress(struct e9sw_clock *c,
				     unsigned long long now)
{
	c->quiet_ns = e9sw_awake(c, now);
}

/* s2idle_enter() starts: the awake segment ends. */
static inline void e9sw_clk_sleep(struct e9sw_clock *c, unsigned long long now)
{
	if (c->asleep)
		return;
	c->awake_ns = e9sw_awake(c, now);
	c->asleep = true;
}

/* s2idle_enter() returns: a new awake segment, and progress. */
static inline void e9sw_clk_wake(struct e9sw_clock *c, unsigned long long now)
{
	if (c->asleep) {
		c->asleep = false;
		c->seg_t0 = now;
	}
	e9sw_clk_progress(c, now);
}

enum e9sw_verdict {
	E9SW_WAIT,		/* not stuck; check again in *next_ns */
	E9SW_STALL,		/* budget of awake time without progress */
	E9SW_OVERLONG,		/* E9SW_CAP_MS of awake time in all */
};

/*
 * The verdict at @now. E9SW_WAIT: *@next_ns of awake time from now until
 * it can change (no progress meanwhile). While asleep the awake time
 * stands still: the caller does not check then.
 */
static inline enum e9sw_verdict e9sw_verdict(const struct e9sw_clock *c,
					     unsigned long long now,
					     unsigned long long budget_ns,
					     unsigned long long cap_ns,
					     unsigned long long *next_ns)
{
	unsigned long long a = e9sw_awake(c, now), q = c->quiet_ns, due;

	if (a >= cap_ns)
		return E9SW_OVERLONG;
	/* a stamp from a CPU whose clock read was later counts as now */
	if (q <= a && a - q >= budget_ns)
		return E9SW_STALL;
	due = q + budget_ns < cap_ns ? q + budget_ns : cap_ns;
	*next_ns = due - a;
	return E9SW_WAIT;
}

/*
 * Stage 2: act only on a cap, or if no PM progress (@seq: a counter of
 * progress events) since the report; otherwise the report is withdrawn.
 */
static inline bool e9sw_still_stuck(unsigned int seq_report,
				    unsigned int seq_now, bool overlong)
{
	return overlong || seq_report == seq_now;
}

/*
 * The restart guard's SWRESET exception belongs to the watch's own stall
 * panic only: the panic notifier on @cpu binds it when that CPU is the one
 * the watch called panic() on (@pending: that CPU + 1, 0: none) and the
 * panic message is exactly the one the watch formatted (@own, carrying this
 * boot's random token). A fatal SError or any other panic on the same CPU
 * after the watch's marker, or a nested panic, has another message.
 */
static inline bool e9sw_panic_binds(int pending, unsigned int cpu,
				    const char *msg, const char *own)
{
	return pending == (int)cpu + 1 && msg && own && own[0] &&
	       !strcmp(msg, own);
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
 * For the restart guard: the panic being restarted on @cpu is the watch's
 * own stall panic, bound by its panic notifier (e9sw_panic_binds()). Any
 * context.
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
