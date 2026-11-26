// SPDX-License-Identifier: GPL-2.0
/*
 * Exercise the driver's suspend, undo and thaw-logging paths with mock MMIO
 * and PSCI. e9810-sleep-test.sh extracts the driver functions into
 * undo-driver.h and arm64 cpu_psci_cpu_boot() into psci-boot.h.
 */
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "pure.h"
#include "../../../drivers/soc/samsung/cal-if/exynos9810/flexpmu_cal_define_exynos9810.h"

typedef uint32_t u32;
typedef unsigned long long u64;
typedef unsigned long phys_addr_t;
#define suspend_state_t int

#define NCPU 8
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
#define CNTFRQ 26000000U

/* ---- printk capture ---------------------------------------------------- */

static char lines[256][384];
static unsigned int nlines;

static void __attribute__((format(printf, 1, 2))) mock_log(const char *fmt, ...)
{
	va_list ap;

	assert(nlines < 256);
	va_start(ap, fmt);
	vsnprintf(lines[nlines++], sizeof(lines[0]), fmt, ap);
	va_end(ap);
}

#define pr_info(...) mock_log(__VA_ARGS__)
#define pr_err(...) mock_log(__VA_ARGS__)

static unsigned int count(const char *s)
{
	unsigned int i, n = 0;

	for (i = 0; i < nlines; i++)
		n += !!strstr(lines[i], s);
	return n;
}

static bool has(const char *s)
{
	return count(s) > 0;
}

static unsigned int nthaw(void)
{
	return count("thaw: ");
}

/* ---- kernel and driver environment ------------------------------------ */

#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define div_u64(a, b) ((a) / (b))
#define for_each_possible_cpu(c) for ((c) = 0; (c) < NCPU; (c)++)
#define num_possible_cpus() NCPU
#define smp_processor_id() 0
#define irqs_disabled() true
#define e9s_required() 0
#define e9s_wdt_routing_fix() ((void)0)
#define e9s_report_wakeup(c) assert((c)->smc)
#define per_cpu_ptr(p, c) (&(*(p))[c])
#define this_cpu_ptr(p) (&(*(p))[mock.cpu])
#define cpu_logical_map(c) (c)
#define __pa_symbol(x) ((phys_addr_t)(uintptr_t)(x))

struct e9s_cycle {
	bool syscore_ready, enter_called, early, slept, smc;
	enum e9810_refusal refusal;
	u32 grp2_en, inform0, m610, grp2_pend, ev_grp2;
	u32 wmask_60c, wakeup_stat, wakeup_stat2, eint_pend[ALIVE_NR_WAKE_BANKS];
	u64 cnt0, cnt1;
	int psci_ret, cal_ret;
	bool wdt_armed;
	unsigned int wdt_timeout;
	bool ll, thaw_log;
};

struct e9s_hp {
	u32 down, up;
	int down_ret, up_ret;
	u32 stale_grp2;
	u64 prep_cnt, start_in_cnt, start_out_cnt;
};

struct crownlte_wdt_state {
	bool enabled, reset, pet_stopped;
	unsigned int timeout;
};

static const unsigned short pmu_cpu_status[NCPU] = {
	0x2024, 0x202c, 0x2034, 0x203c, 0x2004, 0x200c, 0x2014, 0x201c,
};

static struct {
	struct e9s_cycle cyc;
	unsigned int sleep_mode, phycpu[NCPU], cluster_of[NCPU], psci_state;
	unsigned int plan_n;
	u32 wmask_off[1], wmask_val[1];
	unsigned long intr_gen, alive;
} e9s = {
	.sleep_mode = 8, .wmask_off = { 0x610 }, .wmask_val = { WAKE_MASK },
	.phycpu = { 0, 1, 2, 3, 4, 5, 6, 7 },
	.cluster_of = { 0, 0, 0, 0, 1, 1, 1, 1 },
};

static struct e9s_hp e9s_hp[NCPU];

static struct {
	u32 inform, en, events, pending, wmask;
	int cal_error, psci_error, exit_error, cpu_on_error;
	unsigned int disarms, psci_calls, exits, earlywakes, cpu_ons;
	unsigned int wake_at, wake_checks, ll_calls;
	bool wrong_hint, missing_grp2, wrong_mask, failed_disarm, no_finisher;
	enum e9810_refusal refusal;
	bool hooks_fault;
	unsigned int faults;
	unsigned int cpu, online;	/* the running CPU, online mask */
	u64 cnt;
} mock;

static u32 pmu_rd(u32 off)
{
	unsigned int p;

	for (p = 0; p < NCPU; p++) {
		if (off == PMU_CPU_INFORM(p))
			return p ? 0 : mock.inform;
		if (off == pmu_cpu_status[p])
			return (mock.online >> p) & 1 ? 0xf : 0;
		if (off == pmu_cpu_status[p] - 4u)
			return 0;
	}
	switch (off) {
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

static u64 __arch_counter_get_cntpct(void)
{
	return mock.cnt += 26;	/* 1 us per read */
}

static u32 arch_timer_get_cntfrq(void)
{
	return CNTFRQ;
}

static bool cpu_online(unsigned int cpu)
{
	return (mock.online >> cpu) & 1;
}

static unsigned int num_online_cpus(void)
{
	return (unsigned int)__builtin_popcount(mock.online);
}

static bool e9s_cluster_has_online(unsigned int cpu)
{
	unsigned int c;

	for (c = 0; c < NCPU; c++)
		if (c != cpu && c / 4 == cpu / 4 && cpu_online(c))
			return true;
	return false;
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
	if (phy)
		return 0;	/* a secondary's STARTING hook */
	mock.disarms++;
	mock.en &= ~BOOT_BIT;
	mock.pending &= ~BOOT_BIT;
	mock.events &= ~BOOT_BIT;
	if (!mock.failed_disarm)
		mock.inform = 0;
	return 0;
}

static int cal_cluster_enable(unsigned int cluster)
{
	assert(cluster == 1);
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
	mock.faults |= 1U << fault;
	if (fault == E9810_FAULT_HOOKS)
		mock.hooks_fault = true;
}

static void e9s_refuse(enum e9810_refusal refusal)
{
	if (e9s.cyc.refusal == E9810_REF_NONE)
		e9s.cyc.refusal = refusal;
	mock.refusal = refusal;
}

static int e9s_ll;

static bool crownlte_loglimit(int *limit)
{
	mock.ll_calls++;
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
	if (mock.no_finisher)
		return -EOPNOTSUPP;
	return finisher(arg);
}

static int cal_pm_exit(unsigned int mode)
{
	assert(mode == e9s.sleep_mode);
	mock.exits++;
	return mock.exit_error;
}

static int cal_pm_earlywakeup(unsigned int mode)
{
	assert(mode == e9s.sleep_mode);
	mock.earlywakes++;
	return 0;
}

static int mock_cpu_on(unsigned long mpidr, unsigned long entry)
{
	assert(mpidr > 0 && mpidr < NCPU && entry);
	mock.cpu_ons++;
	return mock.cpu_on_error;
}

static struct {
	int (*cpu_on)(unsigned long mpidr, unsigned long entry);
} psci_ops = { .cpu_on = mock_cpu_on };

static char secondary_entry[1];

#include "psci-boot.h"
#include "undo-driver.h"

/* ---- scenarios --------------------------------------------------------- */

static void reset(void)
{
	mock = (typeof(mock)){
		.en = OFFLINE_BITS, .events = OFFLINE_BITS, .pending = OFFLINE_BITS,
		.online = 1, .cnt = 1000000,
	};
	e9s.cyc = (struct e9s_cycle){ .syscore_ready = true };
	e9s.plan_n = 0;
	e9s_ll = 0;
	psci_cpu_boot_log = false;
	memset(e9s_hp, 0, sizeof(e9s_hp));
	nlines = 0;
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

/*
 * The cancel line carries CPU0's hand-off as cal_pm_enter() left it (GRP2
 * en/pend 0xff, EVENT_INT_EN_GRP2 0xff), the disarm line the reset (0xef).
 */
static void check_cancel_lines(const char *why, const char *inform)
{
	char want[160];

	snprintf(want, sizeof(want),
		 "deep undo: cancel SYS_SLEEP before CPU_SUSPEND (%s): INFORM0=%s GRP2 en/pend=0xff/0xff EVENT_INT_EN_GRP2=0xff 0x610=0xd00f6e7e",
		 why, inform);
	assert(count(want) == 1);
	assert(count("deep undo: disarm ret=0 INFORM0=0 GRP2 en/pend=0xef/0xef EVENT_INT_EN_GRP2=0xef") == 1);
}

/*
 * The thaw on the control CPU: per secondary BP prepare, the arm64 PSCI
 * boot, STARTING on the secondary (IRQs off: must not print), then
 * AP_ONLINE_DYN on it once online; then .wake. @fail_cpu: 0 none; @how 1:
 * STARTING never reached, 2: STARTING ran but the CPU never came online,
 * 3: STARTING entered and its CAL hooks never returned (the record such a
 * hang leaves).
 */
static void thaw(unsigned int fail_cpu, int how)
{
	unsigned int cpu, n;

	for (cpu = 1; cpu < NCPU; cpu++) {
		e9s_cpu_prepare_up(cpu);
		assert(cpu_psci_cpu_boot(cpu) == mock.cpu_on_error);
		if (cpu == fail_cpu && how == 1)
			continue;
		mock.cpu = cpu;
		n = nlines;
		e9s_cpu_starting(cpu);
		assert(nlines == n);	/* no printk from a CPU not yet online */
		if (cpu == fail_cpu && how >= 2) {
			if (how == 3)
				e9s_hp[cpu].start_out_cnt = 0;
			mock.cpu = 0;
			continue;
		}
		mock.online |= 1U << cpu;
		e9s_cpu_online(cpu);
		mock.cpu = 0;
	}
	e9s_wake();
	assert(!e9s.cyc.thaw_log && !psci_cpu_boot_log);
}

static void check_thaw_logged(void)
{
	char want[64];
	unsigned int cpu;

	for (cpu = 1; cpu < NCPU; cpu++) {
		snprintf(want, sizeof(want), "thaw: cpu%u CPU_ON next (phy %u", cpu, cpu);
		assert(count(want) == 1);
		snprintf(want, sizeof(want), "CPU%u CPU_ON returned 0", cpu);
		assert(count(want) == 1);
	}
	assert(count("CPU_ON next (phy 4, cluster empty)") == 1);
	assert(count("CPU_ON next (phy 1, cluster empty)") == 0);
	assert(count("thaw: cpu") == 2 * (NCPU - 1) && !has("NOT online"));
	assert(count("thaw: done, 8 of 8 CPUs online") == 1 && count("thaw: done") == 1);
}

static void check_thaw_silent(void)
{
	assert(nthaw() == 0 && !has("CPU_ON returned"));
}

/* A deep cycle from .prepare through syscore resume, then the thaw. */
static void cycle(int expect_enter, bool syscore_resume)
{
	e9s_thaw_begin();
	assert(e9s.cyc.thaw_log && psci_cpu_boot_log);
	if (expect_enter != 1)
		assert(e9s_enter(0) == expect_enter);
	if (syscore_resume)
		e9s_syscore_resume();
}

static void test_undo(void)
{
	reset();
	assert(e9s_cal_arm(0) == 0);
	assert(e9s.cyc.inform0 == 4 && e9s.cyc.grp2_en == 0xff);
	assert(e9s.cyc.grp2_pend == 0xff && e9s.cyc.ev_grp2 == 0xff);
	assert(e9s.cyc.m610 == 0xd00f6e7e);
	assert(!mock.disarms);
	e9s_cal_cancel(0, "test");
	check_disarm();
	check_cancel_lines("test", "0x4");
	assert(!mock.refusal && mock.wmask == 0xd00f6e7e);

	reset();
	mock.wrong_hint = true;
	check_refusal();
	assert(count("deep refused: cal_pm_enter(8) ret=0 readback failures=0x2: GRP2 en/pend=0xff/0xff EVENT_INT_EN_GRP2=0xff INFORM0=0x8 (want 0x4) 0x610=0xd00f6e7e (want 0xd00f7e7e)") == 1);
	check_cancel_lines("cal-enter", "0x8");

	reset();
	mock.missing_grp2 = true;
	check_refusal();
	assert(has("readback failures=0x1: GRP2 en/pend=0xef/0xff"));

	reset();
	mock.wrong_mask = true;
	check_refusal();
	assert(has("readback failures=0x4:"));

	reset();
	mock.cal_error = -EIO;
	check_refusal();
	assert(has("deep refused: cal_pm_enter(8) ret=-5 readback failures=0:"));

	reset();
	mock.cal_error = -EINVAL;
	check_refusal();

	reset();
	assert(e9s_cal_arm(0) == 0);
	mock.failed_disarm = true;
	e9s_cal_cancel(0, "test");
	assert(e9s.cyc.cal_ret == -EIO && mock.hooks_fault);
	assert(has("deep undo: disarm ret=-5 INFORM0=0x4"));

	reset();
	mock.wake_at = 1;
	assert(e9s_enter(0) == -EBUSY);
	e9s_syscore_resume();
	assert(!mock.disarms && !mock.psci_calls && !mock.exits && !mock.earlywakes);
	assert(!mock.refusal && !mock.wmask && !has("deep undo: cancel"));

	reset();
	mock.wake_at = 2;
	assert(e9s_enter(0) == -EBUSY);
	e9s_syscore_resume();
	check_disarm();
	assert(!mock.psci_calls && !mock.exits && !mock.earlywakes && !mock.refusal);
	check_cancel_lines("wakeup pending", "0x4");

	reset();
	mock.wrong_hint = true;
	assert(e9s_enter(0) == -EBUSY);
	e9s_syscore_resume();
	check_disarm();
	assert(!mock.psci_calls && !mock.exits && !mock.earlywakes);
	assert(mock.refusal == E9810_REF_CAL);

	reset();
	mock.no_finisher = true;
	assert(e9s_enter(0) == -EBUSY);
	e9s_syscore_resume();
	check_disarm();
	assert(!mock.psci_calls && mock.refusal == E9810_REF_CAL);
	check_cancel_lines("no firmware call", "0x4");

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
	assert(!has("deep undo:"));
}

/* Which thaw lines print when (sleep-1.md section 17). */
static void test_thaw_log(void)
{
	unsigned int scenarios = 0;

	/* clean sleep, no plan, log limit spent: silent, one limit event */
	reset();
	cycle(0, true);
	assert(e9s.cyc.slept && !e9s.cyc.thaw_log && !psci_cpu_boot_log);
	assert(mock.ll_calls == 1 && !has("deep: CPU_SUSPEND"));
	thaw(0, 0);
	check_thaw_silent();
	assert(mock.online == 0xff);
	scenarios++;

	/* clean sleep, log limit allows the CPU_SUSPEND line: logged too */
	reset();
	e9s_ll = 1;
	cycle(0, true);
	assert(mock.ll_calls == 1 && has("deep: CPU_SUSPEND"));
	thaw(0, 0);
	check_thaw_logged();
	scenarios++;

	/* clean sleep with a trial plan: logged, whatever the limit */
	reset();
	e9s.plan_n = 2;
	cycle(0, true);
	thaw(0, 0);
	check_thaw_logged();
	scenarios++;

	/* clean sleep but the CAL exit failed: logged */
	reset();
	mock.exit_error = -EIO;
	cycle(0, true);
	assert(mock.faults & (1U << E9810_FAULT_CAL_EXIT));
	thaw(0, 0);
	check_thaw_logged();
	scenarios++;

	/* early return (EL3 -1): logged */
	reset();
	mock.psci_error = -EOPNOTSUPP;
	cycle(0, true);
	assert(e9s.cyc.early);
	thaw(0, 0);
	check_thaw_logged();
	scenarios++;

	/* r16 shape: the CAL entry refused and cancelled before PSCI: logged */
	reset();
	mock.wrong_hint = true;
	cycle(-EBUSY, true);
	check_cancel_lines("cal-enter", "0x8");
	thaw(0, 0);
	check_thaw_logged();
	assert(!mock.ll_calls);
	scenarios++;

	/* wakeup after arming: cancelled, logged */
	reset();
	mock.wake_at = 2;
	cycle(-EBUSY, true);
	thaw(0, 0);
	check_thaw_logged();
	scenarios++;

	/* wakeup before arming (aborted, nothing armed): logged */
	reset();
	mock.wake_at = 1;
	cycle(-EBUSY, true);
	thaw(0, 0);
	check_thaw_logged();
	scenarios++;

	/* .enter gate refusal (0x60c, power key, watchdog are alike) */
	reset();
	mock.no_finisher = true;
	cycle(-EBUSY, true);
	thaw(0, 0);
	check_thaw_logged();
	scenarios++;

	/* .enter skipped, a later syscore suspend failed: logged */
	reset();
	cycle(1, true);
	assert(e9s.cyc.refusal == E9810_REF_SYSCORE);
	thaw(0, 0);
	check_thaw_logged();
	scenarios++;

	/* our syscore suspend refused (no syscore resume), or no syscore: logged */
	reset();
	cycle(1, false);
	thaw(0, 0);
	check_thaw_logged();
	assert(!mock.ll_calls);
	scenarios++;

	/* a CPU that never reached STARTING: reported, even on a quiet cycle */
	reset();
	cycle(0, true);
	thaw(5, 1);
	assert(count("thaw: cpu5 NOT online: STARTING not reached; status=0 INFORM=0") == 1);
	assert(count("thaw: done, 7 of 8 CPUs online") == 1 && nthaw() == 2);
	assert(!has("CPU_ON next") && !has("CPU_ON returned"));
	scenarios++;

	/* STARTING ran (recorded, not printed) but no online: reported */
	reset();
	mock.psci_error = -EOPNOTSUPP;
	cycle(0, true);
	thaw(2, 2);
	assert(count("thaw: cpu2 NOT online: STARTING CAL ret 0 (returned +") == 1);
	assert(!has("thaw: cpu2 online"));
	assert(count("thaw: done, 7 of 8 CPUs online") == 1);
	scenarios++;

	/* STARTING entered and its CAL hooks never returned: reported */
	reset();
	e9s.plan_n = 1;
	cycle(0, true);
	thaw(6, 3);
	assert(count("thaw: cpu6 NOT online: STARTING entered +1 us after CPU_ON next, CAL hooks did not return; status=0 INFORM=0") == 1);
	assert(count("thaw: cpu6 CPU_ON next") == 1 && !has("thaw: cpu6 online"));
	assert(count("thaw: done, 7 of 8 CPUs online") == 1);
	scenarios++;

	/* the online line times the STARTING hook from the CPU_ON line */
	reset();
	e9s.plan_n = 1;
	cycle(0, true);
	thaw(0, 0);
	assert(count("thaw: cpu7 online: STARTING CAL ret 0 (entered +") == 1);
	assert(count("thaw: cpu1 online: STARTING CAL ret 0 (entered +1 us, returned +2 us after CPU_ON next), now +3 us") == 1);
	scenarios++;

	/* a CPU offline before the cycle (no bring-up): not reported */
	reset();
	cycle(0, true);
	e9s_wake();
	check_thaw_silent();
	scenarios++;

	/* a failing CPU_ON: printed by psci.c only during a logged thaw */
	reset();
	mock.wrong_hint = true;
	mock.cpu_on_error = -EINVAL;
	cycle(-EBUSY, true);
	e9s_cpu_prepare_up(3);
	assert(cpu_psci_cpu_boot(3) == -EINVAL);
	assert(has("CPU3 CPU_ON returned -22") && has("failed to boot CPU3 (-22)"));
	reset();
	mock.cpu_on_error = -EINVAL;
	assert(cpu_psci_cpu_boot(3) == -EINVAL);
	assert(!has("CPU_ON returned") && has("failed to boot CPU3 (-22)"));
	scenarios++;

	printf("e9810-sleep-undo-test: %u thaw-log scenarios passed\n", scenarios);
}

int main(void)
{
	test_undo();
	puts("e9810-sleep-undo-test: 14 undo scenarios passed");
	test_thaw_log();
	return 0;
}
