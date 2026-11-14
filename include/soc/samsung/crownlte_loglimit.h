/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte (integration-8 r1): bounded routine logging on hot paths. The
 * phone is a daily driver: a line per codec power cycle, rfkill toggle or
 * sensor enable would push everything useful out of the kernel log.
 *
 * A routine (successful) event is logged at its normal level for the first
 * `first` events of the boot, then at debug level (pr_debug/dev_debug: not
 * in the log without dynamic debug). From the first quiet event on, a
 * one-line summary with the event count is printed at info, at most once
 * per hour and only while events keep coming. Failures, refusals, backoffs
 * and faults must not go through this helper: callers always log those.
 * Lock-free (atomics), callable from any context that may printk, including
 * syscore suspend/resume with interrupts off (integration-9: the S3 EINT
 * wake lines): the summary clock is ktime_get_mono_fast_ns(), which never
 * warns while timekeeping is suspended. "Hourly" is then an hour of time
 * awake (CLOCK_MONOTONIC), which is what a log flood needs.
 */
#ifndef __CROWNLTE_LOGLIMIT_H
#define __CROWNLTE_LOGLIMIT_H

#include <linux/atomic.h>
#include <linux/ktime.h>
#include <linux/timekeeping.h>
#include <linux/printk.h>
#include <linux/time64.h>

#define CROWNLTE_LOGLIMIT_SUMMARY_NS	(3600LL * NSEC_PER_SEC)

struct crownlte_loglimit {
	const char *name;
	unsigned int first;
	atomic_t events;
	atomic64_t next_summary_ns;	/* monotonic, excludes suspended time; 0: the next quiet event prints */
};

#define CROWNLTE_LOGLIMIT_INIT(_name, _first)				\
	{ .name = (_name), .first = (_first), .events = ATOMIC_INIT(0),	\
	  .next_summary_ns = ATOMIC64_INIT(0) }

/*
 * Count one routine event. true: log it at its normal level. false: log it
 * at debug level (the summary, if due, has been printed).
 */
static inline bool crownlte_loglimit(struct crownlte_loglimit *l)
{
	unsigned int n = (unsigned int)atomic_inc_return(&l->events);
	s64 now, next;

	if (n <= l->first)
		return true;
	now = ktime_get_mono_fast_ns();
	next = atomic64_read(&l->next_summary_ns);
	if (now >= next &&
	    atomic64_cmpxchg(&l->next_summary_ns, next,
			     now + CROWNLTE_LOGLIMIT_SUMMARY_NS) == next)
		pr_info("crownlte: %s: %u since boot (the first %u logged, later ones at debug level; this summary at most hourly)\n",
			l->name, n, l->first);
	return false;
}

#endif /* __CROWNLTE_LOGLIMIT_H */
