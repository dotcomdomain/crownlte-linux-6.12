// SPDX-License-Identifier: GPL-2.0
/* Exercise the driver's suspend and undo paths with mock MMIO and PSCI. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "pure.h"
#include "../../../drivers/soc/samsung/cal-if/exynos9810/flexpmu_cal_define_exynos9810.h"

typedef uint32_t u32;
#define suspend_state_t int

#define INTR_GEN_EN(g) (0x100 * (g))
#define INTR_GEN_PEND(g) (INTR_GEN_EN(g) + 8)
#define INTR_GEN_BIT(phy) (1U << ((phy) ^ 4))
#define PMU_CPU_INFORM(p) (0x860 + 4 * (p))
#define PMU_EVENT_INT_EN_GRP2 0x7f08
#define PMU_EINT_WAKEUP_MASK 0x60c
#define PMU_WAKEUP_STAT 0x600
#define PMU_WAKEUP_STAT2 0x640
#define ALIVE_NR_WAKE_BANKS 4
#define ALIVE_EINT_PEND(b) (0xa00 + 4 * (b))
#define E9S_PSCI_FN_CPU_SUSPEND 0xc4000001
#define E9S_WMASK_610_RO (1U << 12)
#define BOOT_BIT INTR_GEN_BIT(0)
#define OFFLINE_BITS (0xff ^ BOOT_BIT)
#define WAKE_MASK 0xd00f7e7e
#define pr_info(...) do { if (false) printf(__VA_ARGS__); } while (0)
#define pr_err(...) pr_info(__VA_ARGS__)

struct e9s_cycle {
	bool syscore_ready, enter_called, early, slept, smc;
	u32 grp2_en, inform0, m610;
	u32 wmask_60c, wakeup_stat, wakeup_stat2, eint_pend[ALIVE_NR_WAKE_BANKS];
	uint64_t cnt0, cnt1;
	int psci_ret, cal_ret;
	bool wdt_armed;
	unsigned int wdt_timeout;
};

struct crownlte_wdt_state {
	bool enabled, reset, pet_stopped;
	unsigned int timeout;
};

static struct {
	struct e9s_cycle cyc;
	unsigned int sleep_mode, phycpu[1], psci_state;
	u32 wmask_off[1], wmask_val[1];
	unsigned long intr_gen, alive;
} e9s = {
	.sleep_mode = 8, .wmask_off = { 0x610 }, .wmask_val = { WAKE_MASK },
};

static struct {
	u32 inform, en, events, pending, wmask;
	int cal_error, psci_error;
	unsigned int disarms, psci_calls, exits, earlywakes;
	unsigned int wake_at, wake_checks;
	bool wrong_hint, missing_grp2, wrong_mask, failed_disarm;
	enum e9810_refusal refusal;
	bool hooks_fault;
} mock;

static u32 pmu_rd(u32 off)
{
	switch (off) {
	case PMU_CPU_INFORM(0):
		return mock.inform;
	case PMU_EVENT_INT_EN_GRP2:
		return mock.events;
	case 0x610:
		return mock.wmask;
	case PMU_EINT_WAKEUP_MASK:
	case PMU_WAKEUP_STAT:
	case PMU_WAKEUP_STAT2:
		return 0;
	default:
		assert(false);
		return 0;
	}
}

static u32 readl(unsigned long off)
{
	if (off >= ALIVE_EINT_PEND(0) && off < ALIVE_EINT_PEND(ALIVE_NR_WAKE_BANKS))
		return 0;
	assert(off == INTR_GEN_EN(2) || off == INTR_GEN_PEND(2));
	return off == INTR_GEN_EN(2) ? mock.en : mock.pending;
}

static int cal_pm_enter(unsigned int mode)
{
	assert(mode == e9s.sleep_mode);
	mock.inform = mock.wrong_hint ? 8 : CPU_INFORM_SLEEP;
	if (!mock.missing_grp2)
		mock.en |= BOOT_BIT;
	mock.events |= BOOT_BIT;
	mock.pending |= BOOT_BIT;
	return mock.cal_error;
}

static int cal_cpu_enable(unsigned int phy)
{
	assert(phy == 0);
	mock.disarms++;
	mock.en &= ~BOOT_BIT;
	mock.pending &= ~BOOT_BIT;
	mock.events &= ~BOOT_BIT;
	if (!mock.failed_disarm)
		mock.inform = 0;
	return 0;
}

static void e9s_write_sleep_masks(void)
{
	mock.wmask = WAKE_MASK & ~E9S_WMASK_610_RO;
	if (mock.wrong_mask)
		mock.wmask ^= 1U;
}

static void e9s_fault(unsigned int fault)
{
	assert(fault == E9810_FAULT_HOOKS);
	mock.hooks_fault = true;
}

static void e9s_refuse(enum e9810_refusal refusal)
{
	mock.refusal = refusal;
}

#define num_online_cpus() 1
#define smp_processor_id() 0
#define irqs_disabled() true
#define __arch_counter_get_cntpct() 0
#define e9s_required() 0
#define e9s_wdt_routing_fix() ((void)0)
#define e9s_report_wakeup(c) assert((c)->smc)

static const int e9s_ll;

static bool crownlte_loglimit(const int *limit)
{
	return *limit != 0;
}

static bool s3c2410wdt_crownlte_state(struct crownlte_wdt_state *w)
{
	return w->enabled;
}

static int s3c2410wdt_crownlte_ping(void)
{
	return 0;
}

static int exynos9810_eint_wake_query(u32 *mask)
{
	*mask = 0;
	return 0;
}

static bool pm_wakeup_pending(void)
{
	return ++mock.wake_checks == mock.wake_at;
}

static int e9s_finisher(unsigned long arg)
{
	assert(arg == 0);
	mock.psci_calls++;
	e9s.cyc.smc = true;
	e9s.cyc.psci_ret = mock.psci_error;
	return mock.psci_error;
}

static int cpu_suspend(unsigned long arg, int (*finisher)(unsigned long))
{
	return finisher(arg);
}

static int cal_pm_exit(unsigned int mode)
{
	assert(mode == e9s.sleep_mode);
	mock.exits++;
	return 0;
}

static int cal_pm_earlywakeup(unsigned int mode)
{
	assert(mode == e9s.sleep_mode);
	mock.earlywakes++;
	return 0;
}

#include "undo-driver.h"

static void reset(void)
{
	mock = (typeof(mock)){
		.en = OFFLINE_BITS, .events = OFFLINE_BITS, .pending = OFFLINE_BITS,
	};
	e9s.cyc = (struct e9s_cycle){ .syscore_ready = true };
}

static void check_disarm(void)
{
	assert(mock.disarms == 1 && !e9s.cyc.cal_ret && !mock.hooks_fault);
	assert(!mock.inform && mock.en == OFFLINE_BITS);
	assert(mock.events == OFFLINE_BITS && mock.pending == OFFLINE_BITS);
}

static void check_refusal(void)
{
	assert(e9s_cal_arm(0) == -EBUSY);
	assert(mock.refusal == E9810_REF_CAL);
	check_disarm();
}

int main(void)
{
	reset();
	assert(e9s_cal_arm(0) == 0);
	assert(e9s.cyc.inform0 == 4 && e9s.cyc.grp2_en == 0xff);
	assert(e9s.cyc.m610 == 0xd00f6e7e);
	assert(!mock.disarms);
	e9s_cal_cancel(0);
	check_disarm();
	assert(!mock.refusal && mock.wmask == 0xd00f6e7e);

	reset();
	mock.wrong_hint = true;
	check_refusal();

	reset();
	mock.missing_grp2 = true;
	check_refusal();

	reset();
	mock.wrong_mask = true;
	check_refusal();

	reset();
	mock.cal_error = -EIO;
	check_refusal();

	reset();
	mock.cal_error = -EINVAL;
	check_refusal();

	reset();
	assert(e9s_cal_arm(0) == 0);
	mock.failed_disarm = true;
	e9s_cal_cancel(0);
	assert(e9s.cyc.cal_ret == -EIO && mock.hooks_fault);

	reset();
	mock.wake_at = 1;
	assert(e9s_enter(0) == -EBUSY);
	e9s_syscore_resume();
	assert(!mock.disarms && !mock.psci_calls && !mock.exits && !mock.earlywakes);
	assert(!mock.refusal && !mock.wmask);

	reset();
	mock.wake_at = 2;
	assert(e9s_enter(0) == -EBUSY);
	e9s_syscore_resume();
	check_disarm();
	assert(!mock.psci_calls && !mock.exits && !mock.earlywakes && !mock.refusal);

	reset();
	mock.wrong_hint = true;
	assert(e9s_enter(0) == -EBUSY);
	e9s_syscore_resume();
	check_disarm();
	assert(!mock.psci_calls && !mock.exits && !mock.earlywakes);
	assert(mock.refusal == E9810_REF_CAL);

	reset();
	e9s_syscore_resume();
	assert(!mock.disarms && !mock.psci_calls && !mock.exits && !mock.earlywakes);
	assert(mock.refusal == E9810_REF_SYSCORE);

	reset();
	mock.psci_error = -EOPNOTSUPP;
	assert(e9s_enter(0) == 0 && e9s.cyc.early);
	e9s_syscore_resume();
	assert(mock.psci_calls == 1 && mock.earlywakes == 1 && !mock.exits);
	check_disarm();

	reset();
	assert(e9s_enter(0) == 0 && e9s.cyc.slept);
	e9s_syscore_resume();
	assert(mock.psci_calls == 1 && mock.exits == 1 && !mock.earlywakes);
	check_disarm();

	puts("e9810-sleep-undo-test: 13 scenarios passed");
	return 0;
}
