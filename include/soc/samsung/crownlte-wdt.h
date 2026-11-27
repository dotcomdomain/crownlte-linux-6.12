/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte (Exynos 9810) CL0 watchdog hooks for the suspend driver and the
 * C2 lost-core chain (drivers/cpuidle/cpuidle-exynos9810.c). Served by
 * drivers/watchdog/s3c2410_wdt.c for its SBOOT-guarded instance only
 * (samsung,exynos9810-wdt); see Documentation/crownlte/suspend-s0.md.
 *
 * s3c2410wdt_crownlte_stop_petting() is THE final stop, shared by both:
 * irreversible and idempotent under the driver lock, at most one last
 * reload (only while reloading is still allowed), then one latched stopped
 * state that every reload, prescaler, stop, PMU-mask and resume path checks.
 *
 * s3c2410wdt_crownlte_stop_petting_rearm() (the trial sleep watch, and the
 * sleep driver's restart after a failed GPIO pad restore, uart-a fix3) is
 * the same final stop, made to end in a reset whatever state the counter
 * is in,
 * and proven: see struct crownlte_wdt_proof. It takes CL0 for good first
 * (no later suspend, resume, start, stop or timeout path stops, masks or
 * retimes it, in any order) and never blocks: a bounded trylock, the PMU by
 * direct MMIO, never the regmap lock. The block between the pure
 * markers also builds on the host (tools/testing/crownlte/
 * crownlte-wdt-rearm-test.sh) after <stdbool.h> and u32/u64 typedefs.
 *
 * s3c2410wdt_crownlte_hold_setup() / _sleep_hold() / _hold_pet() (trial
 * sleep watch only): its window from dpm_prepare to the end of
 * dpm_complete, in which the watchdog core and user space can no longer
 * reload, start, stop or retime CL0, CL0 runs on a count longer than the
 * watch's budget, and only PM progress (the watch), the suspend driver's
 * pings and the driver's own suspend/resume reload it. After the window
 * CL0 stays on its count until the next reload (fix5).
 *
 * s3c2410wdt_crownlte_backstop_check() (uart-a fix3, the sleep driver's
 * .prepare): read-only, process context. NULL if that re-arm can end in a
 * CL0 reset SBOOT boots normally from: the guarded instance, a backstop
 * count, the PMU routing privately mapped (the proof reads it), and every
 * reset-disable bit SBOOT's guard armed on still clear (WDT-reset CPU
 * disable 0x414, the per-CPU and non-CPU disables, DFD dump-GPR); else why
 * not. INFORM2/INFORM3 are the restart route's check. @timeout (may be
 * NULL): the backstop the re-arm loads, in seconds.
 *
 * s3c2410wdt_crownlte_plan_s2idle() (the sleep driver's trial plan, fix5):
 * with samsung,keep-armed-in-plan-s2idle, s2idle keeps CL0 armed only while
 * the plan runs.
 *
 * s3c2410wdt_crownlte_deep_return() (the sleep driver's .enter, after the
 * firmware returns and the CAL exit, sleep-1.md 26, 26.9): a kept-armed
 * counter that SYS_SLEEP reset is loaded again with the suspend's setup, as
 * 4.9's syscore resume did after every sleep; nothing is written if it is
 * proven to run as set up (WTCON, WTDAT, the PMU routing, WTCNT counting).
 */
#ifndef __SOC_SAMSUNG_CROWNLTE_WDT_H
#define __SOC_SAMSUNG_CROWNLTE_WDT_H

#include <linux/errno.h>
#include <linux/kconfig.h>
#include <linux/types.h>

/* crownlte-wdt-pure-begin */

/*
 * What s3c2410wdt_crownlte_stop_petting_rearm() read back to prove that the
 * CL0 watchdog will reset the SoC: the PMU reset routing (Exynos9810 0x408
 * AUTOMATIC_WDT_RESET_DISABLE and 0x40c MASK_WDT_RESET_REQUEST, bit 24),
 * WTCON, and WTCNT read twice (it must count down; WTCON alone does not show
 * a gated counter clock).
 */
struct crownlte_wdt_proof {
	int pmu_err;			/* a PMU read failed (0: both read) */
	u32 pmu_disable, pmu_mask;	/* 0x408, 0x40c */
	u32 pmu_bit;			/* BIT(mask_bit) */
	bool mask_inv;			/* bit set = reset allowed (newer SoCs) */
	u32 wtcon, wtcnt0, wtcnt1;	/* WTCNT: first and second read */
	unsigned int waited_us;		/* between the two WTCNT reads */
	unsigned int timeout;		/* s, of the count last loaded */
	const char *rearmed;		/* why the counter was switched on, or NULL */
};

#define CROWNLTE_WTCON_RSTEN		(1u << 0)
#define CROWNLTE_WTCON_ENABLE		(1u << 5)

/* Faults (bits); 0: the CL0 reset is proven to be coming. */
#define CROWNLTE_WDT_PMU_READ		(1u << 0)	/* routing unreadable */
#define CROWNLTE_WDT_PMU_DISABLED	(1u << 1)	/* 0x408 bit set */
#define CROWNLTE_WDT_PMU_MASKED		(1u << 2)	/* 0x40c masks the request */
#define CROWNLTE_WDT_OFF		(1u << 3)	/* WTCON enable clear */
#define CROWNLTE_WDT_NO_RESET		(1u << 4)	/* WTCON reset enable clear */
#define CROWNLTE_WDT_NOT_COUNTING	(1u << 5)	/* WTCNT did not go down */

static inline unsigned int crownlte_wdt_proof_faults(const struct crownlte_wdt_proof *p)
{
	unsigned int f = 0;

	if (p->pmu_err) {
		f |= CROWNLTE_WDT_PMU_READ;
	} else {
		if (p->pmu_disable & p->pmu_bit)
			f |= CROWNLTE_WDT_PMU_DISABLED;
		if (!!(p->pmu_mask & p->pmu_bit) != p->mask_inv)
			f |= CROWNLTE_WDT_PMU_MASKED;
	}
	if (!(p->wtcon & CROWNLTE_WTCON_ENABLE))
		f |= CROWNLTE_WDT_OFF;
	if (!(p->wtcon & CROWNLTE_WTCON_RSTEN))
		f |= CROWNLTE_WDT_NO_RESET;
	if (!(p->wtcnt1 < p->wtcnt0))
		f |= CROWNLTE_WDT_NOT_COUNTING;
	return f;
}

/* crownlte-wdt-pure-end */

struct crownlte_wdt_state {
	u32 wtcon, wtdat, wtcnt;
	unsigned int timeout;		/* seconds, current setting */
	bool enabled, reset;		/* WTCON enable / reset enable */
	bool keep_armed_suspend;	/* DT samsung,keep-armed-in-suspend */
	bool pet_stopped;		/* no longer petted (restart/selftest/stop/deadline) */
	u64 deadline_ns;		/* CLOCK_BOOTTIME reload deadline, 0: none */
};

#if IS_REACHABLE(CONFIG_S3C2410_WATCHDOG)
int s3c2410wdt_crownlte_ping(void);
int s3c2410wdt_crownlte_deep_return(u32 *found, struct crownlte_wdt_proof *proof);
int s3c2410wdt_crownlte_stop_petting(const char *why);
int s3c2410wdt_crownlte_stop_petting_rearm(const char *why,
					   struct crownlte_wdt_proof *proof);
int s3c2410wdt_crownlte_set_deadline(u64 boot_ns);
bool s3c2410wdt_crownlte_state(struct crownlte_wdt_state *st);
int s3c2410wdt_crownlte_hold_setup(unsigned int timeout);
int s3c2410wdt_crownlte_sleep_hold(bool on);
int s3c2410wdt_crownlte_hold_pet(void);
int s3c2410wdt_crownlte_plan_s2idle(bool running);
const char *s3c2410wdt_crownlte_backstop_check(unsigned int *timeout);
#else
static inline int s3c2410wdt_crownlte_ping(void)
{
	return -ENODEV;
}

static inline int s3c2410wdt_crownlte_deep_return(u32 *found,
						  struct crownlte_wdt_proof *proof)
{
	if (found)
		*found = 0;
	if (proof)
		*proof = (struct crownlte_wdt_proof){ };
	return -ENODEV;
}

static inline int s3c2410wdt_crownlte_stop_petting(const char *why)
{
	return -ENODEV;
}

static inline int s3c2410wdt_crownlte_stop_petting_rearm(const char *why,
							 struct crownlte_wdt_proof *proof)
{
	return -ENODEV;
}

static inline int s3c2410wdt_crownlte_set_deadline(u64 boot_ns)
{
	return -ENODEV;
}

static inline bool s3c2410wdt_crownlte_state(struct crownlte_wdt_state *st)
{
	return false;
}

static inline int s3c2410wdt_crownlte_hold_setup(unsigned int timeout)
{
	return -ENODEV;
}

static inline int s3c2410wdt_crownlte_sleep_hold(bool on)
{
	return -ENODEV;
}

static inline int s3c2410wdt_crownlte_hold_pet(void)
{
	return -ENODEV;
}

static inline int s3c2410wdt_crownlte_plan_s2idle(bool running)
{
	return -ENODEV;
}

static inline const char *s3c2410wdt_crownlte_backstop_check(unsigned int *timeout)
{
	return "no CL0 watchdog driver";
}
#endif

#endif /* __SOC_SAMSUNG_CROWNLTE_WDT_H */
