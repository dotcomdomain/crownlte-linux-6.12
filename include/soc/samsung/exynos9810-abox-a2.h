/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte audio stage A2 guard (drivers/soc/samsung/exynos9810-abox-a2.c).
 *
 * A device whose DT node has samsung,abox-a2-guard = <&abox_a2> (the ABOX
 * SysMMU, the ABOX itself) calls exynos9810_abox_a2_guard() first thing in
 * its probe, before it touches a register inside pd-aud. 0: the A2 gate
 * armed and verified the CL0 watchdog deadline (no-deadline gate,
 * integration-8: verified the CL0 watchdog running with the reset
 * enabled), saw pd-aud on in the PMU
 * and took the AUD clocks through the clock framework; -EPROBE_DEFER: the
 * gate has not got that far yet; any other error: the gate refused, the
 * device must not come up in this boot. Without the A2 driver the stub
 * refuses, so a guarded device never comes up unguarded.
 */
#ifndef __SOC_SAMSUNG_EXYNOS9810_ABOX_A2_H
#define __SOC_SAMSUNG_EXYNOS9810_ABOX_A2_H

#include <linux/atomic.h>
#include <linux/errno.h>
#include <linux/workqueue.h>

struct device;

/*
 * integration-8 r2 (Sol R1-S2): a bounded pd-aud access section. Under the
 * no-deadline gate nothing else bounds an access inside pd-aud (CMU_AUD
 * clock reads/enables, SysMMU registers): a bus stall on one CPU leaves the
 * watchdog petted from the others. begin() arms a timeout on another online
 * CPU and keeps the caller on its CPU (migrate_disable()) until end(); if
 * end() has not run when it expires, the boot ends through the existing
 * final stop (CL0 watchdog stop, else the diagnostic restart, else an
 * orderly reboot). One atomic state decides between end() and the timeout
 * (ARMED -> DONE or ARMED -> FIRED), so it never fires after a completed
 * section; end() also cancels the timeout synchronously. Process context
 * only; the caller serialises the use of one slot. With the trial gate
 * (its deadline bounds everything) both are no-ops.
 */
enum {
	EXYNOS9810_A2_BOUND_IDLE,
	EXYNOS9810_A2_BOUND_ARMED,
	EXYNOS9810_A2_BOUND_DONE,
	EXYNOS9810_A2_BOUND_FIRED,
};

struct exynos9810_a2_bound {
	struct delayed_work work;
	atomic_t state;
	const char *what;
	unsigned int ms;
	int cpu;		/* the guarded section's CPU */
	bool init, active;
};

#ifdef CONFIG_EXYNOS9810_ABOX_A2
int exynos9810_abox_a2_guard(struct device *consumer);
void exynos9810_abox_a2_bound_begin(struct exynos9810_a2_bound *b, const char *what,
				    unsigned int ms);
void exynos9810_abox_a2_bound_end(struct exynos9810_a2_bound *b);
#else
static inline int exynos9810_abox_a2_guard(struct device *consumer)
{
	return -ENODEV;
}
static inline void exynos9810_abox_a2_bound_begin(struct exynos9810_a2_bound *b,
						  const char *what, unsigned int ms)
{
}
static inline void exynos9810_abox_a2_bound_end(struct exynos9810_a2_bound *b)
{
}
#endif

#endif /* __SOC_SAMSUNG_EXYNOS9810_ABOX_A2_H */
