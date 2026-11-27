// SPDX-License-Identifier: GPL-2.0
/*
 * Exercise the driver's suspend, undo and thaw-logging paths with mock MMIO
 * and PSCI. e9810-sleep-test.sh extracts the driver functions into
 * undo-driver.h and arm64 cpu_psci_cpu_boot() into psci-boot.h.
 *
 * deep-b fix2 (Sol R1) adds: the suspend core's own record of a skipped
 * .enter (a counter-only wakeup consumed by the core's check is not a
 * refusal), the stale CPU0 GRP2 clear before arming, the CPU0 disarm
 * read back with its retry and last resort on a cancel and after a firmware
 * return, a CPU not back after the thaw (fault, never a sleep), the PSCI
 * CPU_ON call line before the SMC, no printk from the interrupts-off
 * functions (their lines print before the first CPU_ON), and the trial
 * plan's logging override ending with the plan.
 */
#include <assert.h>
#include <errno.h>
#include <setjmp.h>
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
#define BIT(n) (1U << (n))
#define __printf(a, b) __attribute__((format(printf, a, b)))
#define INTR_GEN_EN(g) (0x100 * (g))
#define INTR_GEN_PEND(g) (INTR_GEN_EN(g) + 8)
#define INTR_GEN_CLEAR(g) (INTR_GEN_EN(g) + 0xc)
#define INTR_GEN_BIT(phy) (1U << ((phy) ^ 4))
#define PMU_CPU_INFORM(p) (0x860 + 4 * (p))
#define PMU_EVENT_INT_EN_GRP2 0x7f08
#define PMU_EINT_WAKEUP_MASK 0x60c
#define PMU_WAKEUP_STAT 0x600
#define PMU_WAKEUP_STAT2 0x640
#define PMU_WAKEUP_MASK4 0x644
#define PMU_FLEXPMU_INFORM 0x880
#define mb() do { } while (0)
#define E9S_BT_UART_SPI 422
#define ALIVE_NR_WAKE_BANKS 4
#define ALIVE_EINT_PEND(b) (0xa00 + 4 * (b))
#define ALIVE_GPA2_DAT 0x064
#define ALIVE_GPQ0_CON 0x0a0
#define ALIVE_GPQ0_DAT 0x0a4
#define E9S_PSCI_FN_CPU_SUSPEND 0xc4000001
#define E9S_WMASK_610_RO (1U << 12)
#define BOOT_BIT INTR_GEN_BIT(0)
#define OFFLINE_BITS (0xff ^ BOOT_BIT)
#define WAKE_MASK 0xd00f7e7e
#define CNTFRQ 26000000U
/* deepret-a TRIAL ONLY (sleep-1.md 26.8): the AP RTC's environment */
typedef long long s64;
#define NSEC_PER_SEC 1000000000LL
#define NSEC_PER_MSEC 1000000LL
#define MSEC_PER_SEC 1000L
#define NOTIFY_DONE 0
struct notifier_block;

static unsigned int bcd2bin(unsigned int v)
{
	return (v & 0xf) + (v >> 4) * 10;
}

static unsigned int bin2bcd(unsigned int v)
{
	return ((v / 10) << 4) | (v % 10);
}

/* ---- printk capture ---------------------------------------------------- */

static char lines[256][640];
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
#define pr_warn(...) mock_log(__VA_ARGS__)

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

/* index of the first line with @s, or nlines */
static unsigned int first(const char *s)
{
	unsigned int i;

	for (i = 0; i < nlines; i++)
		if (strstr(lines[i], s))
			break;
	return i;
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

/* fix3: the proof of the CL0 re-arm, reduced to its faults (and, for
 * sleep-1.md 26.9's wdt crumb and note, what it read back) */
struct crownlte_wdt_proof {
	unsigned int faults;
	u32 pmu_disable, pmu_mask;
	u32 wtcon, wtcnt0, wtcnt1;
	unsigned int waited_us;
};

static unsigned int crownlte_wdt_proof_faults(const struct crownlte_wdt_proof *p)
{
	return p->faults;
}

struct e9s_cycle {
	bool deep, syscore_ready, enter_called, early, slept, smc;
	enum e9810_refusal refusal;
	u32 grp2_en, inform0, m610, grp2_pend, ev_grp2;
	u32 wmask_60c, wakeup_stat, wakeup_stat2, eint_pend[ALIVE_NR_WAKE_BANKS];
	u32 ws_pre[2], ws_zero[2], ws_back[2], ws_late[2];
	u64 cnt0, cnt1;
	int psci_ret, cal_ret;
	bool wdt_armed;
	unsigned int wdt_timeout;
	bool ll, thaw_log;
	int core_step;
	u32 online_before, cpus_missing;
	int pads_saved, pads_restored;
	struct e9810_pad_stat pad_save, pad_rest, pad_late;
	bool pads_restart;
	bool win_on;
	struct e9810_win win;
	u32 win_gpq0_con, win_gpq0_dat, win_gpa2_dat;
	u32 trial_m644, trial_m644_was;
	int wdt_back;
	u32 wdt_found;
	struct crownlte_wdt_proof wdt_proof;
	u32 trial_m610, trial_m610_was;
	bool aprtc_armed, aprtc_back;
	unsigned int aprtc_s;
	u32 aprtc_con, aprtc_sec0, aprtc_alm, aprtc_tick0;
	u32 aprtc_intp, aprtc_sec1, aprtc_tick1;
	int aprtc_off;
	bool aprtc_in_resume;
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
	u32 cnt_deep_req;
	u32 nr_wmask, wmask_off[4], wmask_val[4];
	unsigned long intr_gen, alive;
	u32 wakeup_irqno[32], wakeup2_irqno[32];	/* e9s_report_wakeup() */
	void *gic_domain;
	unsigned long aprtc;		/* sleep-1.md 26.8: 0 = not mapped */
	bool aprtc_owned, aprtc_stuck, aprtc_apb_off;
} e9s = {
	.sleep_mode = 8, .nr_wmask = 4,
	.wmask_off = { 0x610, 0x614, 0x618, 0x644 },
	.wmask_val = { WAKE_MASK, 0xffff00ff, 0xffff00ff, 0 },
	.phycpu = { 0, 1, 2, 3, 4, 5, 6, 7 },
	.cluster_of = { 0, 0, 0, 0, 1, 1, 1, 1 },
};

static struct e9s_hp e9s_hp[NCPU];

static struct {
	u32 inform, en, events, pending, wmask;
	u32 stat, stat2;		/* WAKEUP_STAT / WAKEUP_STAT2 */
	/* sleep-1.md 24: how the two status registers take a write */
	enum { WS_RW, WS_W1C, WS_RO } ws_mode;
	u32 live[2];			/* set again between the clear and .enter */
	unsigned int ws_writes;
	bool in_late;			/* inside e9s_prepare_late() */
	u32 pend1;			/* EINT_PEND word 1 (gpa1) */
	int cal_error, psci_error, exit_error, cpu_on_error, cpu_enable_error;
	unsigned int disarms, psci_calls, exits, earlywakes, cpu_ons, enters;
	unsigned int wake_at, wake_checks, ll_calls, clears, idle_off;
	unsigned int failed_disarms;	/* core-on sequences that leave INFORM0 */
	unsigned int counter_wakeup;	/* checks left that see a counter-only event */
	bool wrong_hint, missing_grp2, wrong_mask, no_finisher, stuck_pending;
	bool plan_done;
	int core_step;
	enum e9810_refusal refusal;
	bool hooks_fault;
	unsigned int faults;
	unsigned int cpu, online;	/* the running CPU, online mask */
	unsigned int online_at_prepare;
	u64 cnt;
	/* sleep-1.md 20, 20.6: the pinctrl pad snapshot and restore */
	struct e9810_pad_stat pad_save, pad_rest;
	int pads_restore_ret;
	bool pads_restore_override;
	unsigned int pad_saves, pad_restores;
	/* fix4 (20.8): the outputs' DAT retry after the release */
	struct e9810_pad_stat pad_late;
	unsigned int dat_retries, mask_writes, masks_at_retry;
	/* fix2: the restart route (.prepare) and the restart (.wake) */
	const char *restart_why;
	int restart_ret;		/* 0: the restart happens (no return) */
	unsigned int restart_checks, restarts, panics;
	/* fix3: the CL0 backstop (.prepare check, re-arm before the restart) */
	const char *backstop_why;
	int rearm_ret;			/* the backstop's s, or -errno */
	unsigned int rearm_faults;
	unsigned int backstop_checks, rearms;
	/* wakewin-a (sleep-1.md 25): the alive pads, a bit raised at a mask write */
	u32 gpq0_con, gpq0_dat, gpa2_dat;
	u32 raise_off, raise_stat, raise_stat2;
	/* TRIAL ONLY (25): the plan's deep retry, WAKEUP_MASK4 */
	bool deep_retry, in_wake;
	u32 m644, m644_at_arm;
	unsigned int m644_writes;
	int m644_ret;			/* fix2: a failed write (nothing stored) */
	u32 m644_stuck;			/* fix2: bits that always read back set */
	/* sleep-1.md 26: the pstore crumbs and CL0 after the firmware return */
	char crumbs[16][200];
	unsigned int ncrumbs, crumb_psci[16];
	bool no_pstore;
	bool wdt_on;			/* CL0 kept armed at .enter */
	int deep_ret;			/* s3c2410wdt_crownlte_deep_return() */
	u32 wdt_found;
	unsigned int deep_returns, deep_return_psci;
	struct crownlte_wdt_proof wdt_proof;	/* what the re-arm read back */
	/* sleep-1.md 26.9: in syscore resume; register reads after the SMC */
	bool in_resume;
	unsigned int flexpmu_reads;	/* PMU 0x880: the back crumb only */
	bool panic_in_cal;		/* a panic at the CAL exit's start */
	int early_error;		/* cal_pm_earlywakeup() */
	unsigned int panic_rtc_access;	/* AP RTC accesses by that panic */
	/* sleep-1.md 26.8 TRIAL ONLY: the AP RTC model and 0x610 */
	bool deep_step, in_panic;
	s64 left_ns;			/* to the plan's PMIC RTC alarm */
	u32 rtccon, rtcalm, intp, almsec, bcdsec, tick;
	bool alm_stuck;			/* RTCALM keeps ALMEN on a write of 0 */
	bool intp_stuck;		/* INTP ALM does not clear */
	bool almsec_ro;			/* ALMSEC ignores writes */
	/*
	 * fix3 (26.10): an enabled alarm (ALMEN, as the access finds it)
	 * matches once, at the alm_match_at-th AP RTC access after the first
	 * INTP read, while ALMSEC is still alm_match_sec: a leftover 0x41
	 * whose minute comes round right then
	 */
	unsigned int alm_match_at, since_sample;
	u32 alm_match_sec;
	bool intp_sampled, alm_matched;
	unsigned int crumbs_at_retry;	/* fix3: crumbs written before the DAT retry */
	unsigned int crumbs_at_deep_return;	/* and before the CL0 re-arm */
	unsigned int crumbs_at_tick;	/* fix4: and before the CURTICCNT read */
	unsigned int rtc_reads, rtc_writes, almsec_writes;
	u32 sleep_stat;			/* WAKEUP_STAT the sleep leaves */
	bool sleep_fire;		/* the AP RTC alarm fires in the sleep */
	u32 sleep_secs, sleep_ticks;	/* the AP RTC's time across the sleep */
	unsigned int m610_writes;
	int m610_ret;
	u32 m610_stuck;			/* bits that always read back set */
	u32 m610_at_arm;
	bool m610_at_arm_seen;
} mock;

#define E9S_MAX_WMASK 8

static __attribute__((format(printf, 3, 4))) int
scnprintf(char *buf, size_t size, const char *fmt, ...)
{
	va_list ap;
	int n;

	if (!size)
		return 0;
	va_start(ap, fmt);
	n = vsnprintf(buf, size, fmt, ap);
	va_end(ap);
	if (n < 0)
		return 0;
	return (size_t)n >= size ? (int)size - 1 : n;
}

static int vscnprintf(char *buf, size_t size, const char *fmt, va_list ap)
{
	int n;

	if (!size)
		return 0;
	n = vsnprintf(buf, size, fmt, ap);
	if (n < 0)
		return 0;
	return (size_t)n >= size ? (int)size - 1 : n;
}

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
	case 0x614:
	case 0x618:
		return 0xffff00ff;
	case 0x644:
		return mock.m644 | mock.m644_stuck;
	case PMU_WAKEUP_STAT:
		return mock.stat;
	case PMU_WAKEUP_STAT2:
		return mock.stat2;
	case PMU_EINT_WAKEUP_MASK:
		return 0;
	case PMU_FLEXPMU_INFORM:
		mock.flexpmu_reads++;
		return 0x2;
	default:
		assert(false);
		return 0;
	}
}

static u32 *ws_reg(u32 off)
{
	assert(off == PMU_WAKEUP_STAT || off == PMU_WAKEUP_STAT2);
	return off == PMU_WAKEUP_STAT ? &mock.stat : &mock.stat2;
}

/*
 * Only the two wake status registers, only from .prepare_late, before the
 * CAL arming and the firmware call (sleep-1.md 24.8). wakewin-a TRIAL ONLY
 * (25): WAKEUP_MASK4 from .prepare_late before the clear, or from .wake.
 */
static int pmu_wr(u32 off, u32 val)
{
	u32 *r;

	if (off == 0x644) {
		assert((mock.in_late && !mock.ws_writes) || mock.in_wake);
		assert(!mock.enters || mock.in_wake);
		mock.m644_writes++;
		if (mock.m644_ret)
			return mock.m644_ret;
		mock.m644 = val;
		return 0;
	}
	/*
	 * sleep-1.md 26.8 TRIAL ONLY: 0x610 from .prepare_late before the clear,
	 * only once the AP RTC alarm reads armed, or from .wake.
	 */
	if (off == 0x610) {
		assert((mock.in_late && !mock.ws_writes &&
			mock.rtcalm == 0x41 && e9s.cyc.aprtc_armed) || mock.in_wake);
		assert(!mock.enters || mock.in_wake);
		mock.m610_writes++;
		if (mock.m610_ret)
			return mock.m610_ret;
		mock.wmask = (val | mock.m610_stuck) & ~E9S_WMASK_610_RO;
		return 0;
	}
	r = ws_reg(off);
	assert(mock.in_late && !mock.enters && !mock.psci_calls);
	mock.ws_writes++;
	if (mock.ws_mode == WS_RW)
		*r = val;
	else if (mock.ws_mode == WS_W1C)
		*r &= ~val;
	return 0;
}

static u32 readl(unsigned long off)
{
	if (off == ALIVE_EINT_PEND(1))
		return mock.pend1;
	if (off == ALIVE_GPQ0_CON)
		return mock.gpq0_con;
	if (off == ALIVE_GPQ0_DAT)
		return mock.gpq0_dat;
	if (off == ALIVE_GPA2_DAT)
		return mock.gpa2_dat;
	if (off >= ALIVE_EINT_PEND(0) && off < ALIVE_EINT_PEND(ALIVE_NR_WAKE_BANKS))
		return 0;
	assert(off == INTR_GEN_EN(2) || off == INTR_GEN_PEND(2));
	return off == INTR_GEN_EN(2) ? mock.en : mock.pending;
}

/* only GRP2_INTR_BID_CLEAR, only CPU0's bit */
static __attribute__((unused)) void writel(u32 val, unsigned long off)
{
	assert(off == INTR_GEN_CLEAR(2) && val == BOOT_BIT);
	mock.clears++;
	if (!mock.stuck_pending)
		mock.pending &= ~val;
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
	/* fix2: a stale CPU0 event is cleared before the GRP2 enable */
	assert(!(mock.pending & BOOT_BIT));
	mock.enters++;
	mock.inform = mock.wrong_hint ? 8 : CPU_INFORM_SLEEP;
	if (!mock.missing_grp2)
		mock.en |= BOOT_BIT;
	mock.events |= BOOT_BIT;
	mock.pending |= BOOT_BIT;
	return mock.cal_error;
}

/* the CAL core-on sequence: hint clear, GRP2 enable/pending/event clear */
static int cal_cpu_enable(unsigned int phy)
{
	if (phy)
		return 0;	/* a secondary's STARTING hook */
	mock.disarms++;
	mock.en &= ~BOOT_BIT;
	mock.pending &= ~BOOT_BIT;
	mock.events &= ~BOOT_BIT;
	if (mock.failed_disarms)
		mock.failed_disarms--;
	else
		mock.inform = 0;
	return mock.cpu_enable_error;
}

static int cal_cluster_enable(unsigned int cluster)
{
	assert(cluster == 1);
	return 0;
}

static void e9s_win_rec(unsigned int pt, unsigned int arg);

/*
 * The driver's mask writes, reduced to 0x610's read back; wakewin-a (25): a
 * window point after each mask and after the IDLE_IP masks, as the driver
 * records them (e9810-sleep-test.sh checks its order), and a bit the PMU
 * raises at one mask write (raise_off).
 */
static void e9s_write_sleep_masks(u32 m644_or, u32 m610_clr)
{
	unsigned int i;

	mock.mask_writes++;
	mock.m644 = m644_or;		/* the DT value is 0 */
	mock.wmask = WAKE_MASK & ~m610_clr & ~E9S_WMASK_610_RO;
	if (mock.enters == 0 && !mock.psci_calls) {
		mock.m644_at_arm = mock.m644;
		mock.m610_at_arm = mock.wmask;
		mock.m610_at_arm_seen = true;
	}
	if (mock.wrong_mask)
		mock.wmask ^= 1U;
	for (i = 0; i < e9s.nr_wmask; i++) {
		if (e9s.wmask_off[i] == mock.raise_off) {
			mock.stat |= mock.raise_stat;
			mock.stat2 |= mock.raise_stat2;
		}
		e9s_win_rec(E9810_WIN_MASK, e9s.wmask_off[i]);
	}
	e9s_win_rec(E9810_WIN_IDLE, 0);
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

static __attribute__((unused)) void exynos9810_cpuidle_disable_deep(const char *why)
{
	assert(strstr(why, "CPU0"));
	mock.idle_off++;
}

static __attribute__((unused)) int suspend_syscore_step(void)
{
	return mock.core_step;
}

static __attribute__((unused)) bool e9s_plan_running(void)
{
	return e9s.plan_n && !mock.plan_done;
}

static bool e9s_plan_deep_retry(void)
{
	return mock.deep_retry;
}

/* sleep-1.md 26.8: any deep step of a running plan; its PMIC alarm */
static bool e9s_plan_deep_step(void)
{
	return mock.deep_step;
}

static s64 e9s_plan_alarm_left_ns(void)
{
	return mock.left_ns;
}

/*
 * sleep-1.md 26.8: the AP RTC. Never touched without its mapping (no plan:
 * every daily DT); written only at .prepare_late, after the CAL exit of a
 * cycle that made the SMC (syscore resume's take-back), at .wake or from the
 * panic notifier; and only INTP (write 1 to clear the alarm bit), RTCALM (0
 * or 0x41) and ALMSEC. After the SMC, never before the CAL exit or
 * earlywakeup (CMU_APM is restored there).
 */
static void aprtc_when(void)
{
	assert(e9s.aprtc);
	assert(!mock.psci_calls || mock.in_wake || mock.in_panic ||
	       mock.exits || mock.earlywakes);
	/* fix2 (26.9, Sol R1-3): only with its APB clock known on */
	assert(!e9s.aprtc_apb_off);
	if (mock.alm_match_at && mock.intp_sampled && !mock.alm_matched &&
	    ++mock.since_sample == mock.alm_match_at && (mock.rtcalm & 0x1) &&
	    mock.almsec == mock.alm_match_sec) {
		mock.intp |= 0x2;
		mock.alm_matched = true;
	}
}

static u32 aprtc_rd(u32 off)
{
	aprtc_when();
	mock.rtc_reads++;
	switch (off) {
	case 0x30:
		mock.intp_sampled = true;
		return mock.intp;
	case 0x40:
		return mock.rtccon;
	case 0x50:
		return mock.rtcalm;
	case 0x54:
		return mock.almsec;
	case 0x70:
		return mock.bcdsec;
	case 0x90:
		if (mock.psci_calls && !mock.deep_returns && !mock.in_resume)
			mock.crumbs_at_tick = mock.ncrumbs;	/* the CAL exit's */
		return mock.tick;
	default:
		assert(false);
		return 0;
	}
}

static void aprtc_wr(u32 off, u32 val)
{
	aprtc_when();
	assert(mock.in_late || mock.in_wake || mock.in_panic || mock.psci_calls);
	mock.rtc_writes++;
	switch (off) {
	case 0x30:
		assert(val == 0x2);
		if (!mock.intp_stuck)
			mock.intp &= ~val;
		break;
	case 0x50:
		assert(val == 0 || val == 0x41);
		if (!(val == 0 && mock.alm_stuck))
			mock.rtcalm = val;
		break;
	case 0x54:
		assert(val <= 0x59 || val == 0x7f);
		mock.almsec_writes++;
		if (!mock.almsec_ro)
			mock.almsec = val;
		break;
	default:
		assert(false);	/* never RTCCON, the time or the tick unit */
	}
}

static int e9s_ll;
static int e9s_wclr_ll;
static int e9s_win_ll;

static bool crownlte_loglimit(int *limit)
{
	mock.ll_calls++;
	return *limit != 0;
}

static bool s3c2410wdt_crownlte_state(struct crownlte_wdt_state *w)
{
	if (mock.wdt_on) {
		w->enabled = w->reset = true;
		w->timeout = 80;
	}
	return w->enabled;
}

/*
 * sleep-1.md 26: the CL0 re-arm after the firmware return; fix2 (26.9,
 * Sol R1-1): after the CAL exit or earlywakeup, before any syscore resume
 */
static int s3c2410wdt_crownlte_deep_return(u32 *found,
					   struct crownlte_wdt_proof *proof)
{
	assert(mock.exits + mock.earlywakes == 1 && !mock.in_resume);
	mock.deep_returns++;
	mock.deep_return_psci = mock.psci_calls;
	mock.crumbs_at_deep_return = mock.ncrumbs;
	*found = mock.wdt_found;
	*proof = mock.wdt_proof;
	return mock.deep_ret;
}

/* sleep-1.md 26: the pstore console record, written without printk */
static int pstore_console_crumb(const char *s, size_t len)
{
	if (mock.no_pstore)
		return -ENODEV;
	assert(mock.ncrumbs < 16 && len && len < sizeof(mock.crumbs[0]));
	assert(s[len - 1] == '\n' && !memchr(s, '\n', len - 1));
	memcpy(mock.crumbs[mock.ncrumbs], s, len);
	mock.crumbs[mock.ncrumbs][len] = 0;
	mock.crumb_psci[mock.ncrumbs++] = mock.psci_calls;
	return (int)len;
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

/*
 * wakeup.c: a counter-only event is seen by one check (events_check_enabled
 * is then cleared); pm_abort_suspend (wake_at) by the check it is set for.
 */
static bool pm_wakeup_pending(void)
{
	++mock.wake_checks;
	if (mock.counter_wakeup) {
		mock.counter_wakeup = 0;
		return true;
	}
	return mock.wake_checks == mock.wake_at;
}

static int e9s_finisher(unsigned long arg)
{
	assert(arg == 0);
	mock.psci_calls++;
	e9s.cyc.smc = true;
	e9s.cyc.psci_ret = mock.psci_error;
	/* sleep-1.md 26.8: what the sleep leaves in the PMU and the AP RTC */
	mock.stat |= mock.sleep_stat;
	if (mock.sleep_fire && (mock.rtcalm & 0x40))
		mock.intp |= 0x2;
	mock.bcdsec = bin2bcd((bcd2bin(mock.bcdsec) + mock.sleep_secs) % 60);
	mock.tick += mock.sleep_ticks;
	return mock.psci_error;
}

static int cpu_suspend(unsigned long arg, int (*finisher)(unsigned long))
{
	if (mock.no_finisher)
		return -EOPNOTSUPP;
	return finisher(arg);
}

/*
 * fix2 (sleep-1.md 26.9): the CAL exit runs in .enter right after the
 * firmware returns, before any syscore resume; the AP RTC's APB clock is
 * not known on until it returns 0. @panic_in_cal: a panic right there.
 */
static int e9s_aprtc_panic(struct notifier_block *nb, unsigned long ev,
			   void *unused);

static void cal_exit_start(void)
{
	unsigned int n = mock.rtc_reads + mock.rtc_writes;

	assert(!mock.in_resume && mock.psci_calls == 1);
	assert(!mock.exits && !mock.earlywakes && !mock.deep_returns);
	assert(e9s.aprtc_apb_off);
	if (!mock.panic_in_cal)
		return;
	mock.in_panic = true;
	assert(e9s_aprtc_panic(NULL, 0, NULL) == NOTIFY_DONE);
	mock.in_panic = false;
	mock.panic_rtc_access += mock.rtc_reads + mock.rtc_writes - n;
}

static int cal_pm_exit(unsigned int mode)
{
	assert(mode == e9s.sleep_mode);
	cal_exit_start();
	mock.exits++;
	return mock.exit_error;
}

static int cal_pm_earlywakeup(unsigned int mode)
{
	assert(mode == e9s.sleep_mode);
	cal_exit_start();
	mock.earlywakes++;
	return mock.early_error;
}

/*
 * sleep-1.md 20: the snapshot is taken in .enter before the CAL arm, the
 * restore runs in syscore resume before the CAL exit (or earlywakeup)
 * that releases the pad retention. Both return the banks they handled.
 */
static int pad_sum(const struct e9810_pad_stat *st)
{
	unsigned int i;
	int n = 0;

	for (i = 0; i < E9810_NR_PADS; i++)
		n += st->banks[i];
	return n;
}

static int samsung_pinctrl_sys_sleep_save(struct e9810_pad_stat *st)
{
	assert(!mock.enters && !mock.psci_calls);
	mock.pad_saves++;
	*st = mock.pad_save;
	return pad_sum(st);
}

static int samsung_pinctrl_sys_sleep_restore(struct e9810_pad_stat *st)
{
	assert(mock.psci_calls == 1 && !mock.exits && !mock.earlywakes);
	assert(mock.pad_saves == 1 && !mock.in_resume);	/* 26.9: in .enter */
	mock.pad_restores++;
	*st = mock.pad_rest;
	return mock.pads_restore_override ? mock.pads_restore_ret :
					    pad_sum(st);
}

/* fix4: once, right after the CAL exit (or earlywakeup), before the thaw */
static int samsung_pinctrl_sys_sleep_dat_retry(struct e9810_pad_stat *st)
{
	assert(mock.pad_restores == 1 && mock.exits + mock.earlywakes == 1);
	assert(!mock.dat_retries && !e9s.cyc.pads_restart);
	mock.dat_retries++;
	mock.masks_at_retry = mock.mask_writes;
	mock.crumbs_at_retry = mock.ncrumbs;
	*st = mock.pad_late;
	return st->dat_mismatch;
}

/*
 * fix2 (sleep-1.md 20.6): the diagnostic restart driver. A restart that
 * happens and panic() never return: both leave through restart_jmp.
 */
static jmp_buf restart_jmp;

static const char *exynos9810_diagnostic_restart_check(void)
{
	mock.restart_checks++;
	return mock.restart_why;
}

static int exynos9810_diagnostic_emergency_restart(const char *reason)
{
	assert(!strcmp(reason, "GPIO pads not restored after deep sleep"));
	/* from .wake, after the cycle's notes and the thaw report */
	assert(!e9s.cyc.thaw_log);
	assert(e9s.cyc.pads_restart && !mock.panics);
	/* fix3: CL0 is the backstop before the restart is tried */
	assert(mock.rearms == 1);
	mock.restarts++;
	if (!mock.restart_ret)
		longjmp(restart_jmp, 1);
	return mock.restart_ret;
}

static const char *s3c2410wdt_crownlte_backstop_check(unsigned int *timeout)
{
	assert(!timeout);
	/* after the restart route's own check passed */
	assert(mock.restart_checks == mock.backstop_checks + 1);
	mock.backstop_checks++;
	return mock.backstop_why;
}

static int s3c2410wdt_crownlte_stop_petting_rearm(const char *why,
						  struct crownlte_wdt_proof *proof)
{
	assert(!strcmp(why, "GPIO pads not restored"));
	assert(e9s.cyc.pads_restart && !mock.restarts && !mock.panics);
	assert(!e9s.cyc.thaw_log);
	mock.rearms++;
	proof->faults = mock.rearm_ret == -EIO ? mock.rearm_faults : 0;
	return mock.rearm_ret;
}

static void __attribute__((format(printf, 1, 2), noreturn))
mock_panic(const char *fmt, ...)
{
	va_list ap;

	assert(nlines < 256 && mock.restarts == 1);
	va_start(ap, fmt);
	vsnprintf(lines[nlines++], sizeof(lines[0]), fmt, ap);
	va_end(ap);
	mock.panics++;
	longjmp(restart_jmp, 1);
}

#define panic(...) mock_panic(__VA_ARGS__)
#define pr_emerg(...) mock_log(__VA_ARGS__)

static unsigned int calls_line;	/* "CPU_ON call" printed for this SMC */

static int mock_cpu_on(unsigned long mpidr, unsigned long entry)
{
	char want[32];

	assert(mpidr > 0 && mpidr < NCPU && entry);
	/* fix2 (Sol R1-4): the call line is the last line before the SMC */
	snprintf(want, sizeof(want), "CPU%lu CPU_ON call", mpidr);
	calls_line = nlines && strstr(lines[nlines - 1], want);
	mock.cpu_ons++;
	return mock.cpu_on_error;
}

static struct {
	int (*cpu_on)(unsigned long mpidr, unsigned long entry);
} psci_ops = { .cpu_on = mock_cpu_on };

static char secondary_entry[1];

#include "psci-boot.h"
#include "undo-driver.h"

/* wake31-a fix3 (sleep-1.md 23.8): e9s_report_wakeup()'s environment */
static int wake_irqs[8];
static unsigned int nwake_irqs, nabnormal;
static void log_irq_wakeup_reason(int irq)
{
	assert(nwake_irqs < 8);
	wake_irqs[nwake_irqs++] = irq;
}
static void log_abnormal_wakeup_reason(const char *fmt, ...)
{
	(void)fmt;
	nabnormal++;
}
/* only SPI 422 (UART_BT, 4.9 wakeup_stat4 bits 3 and 4) has an IRQ: 80 */
static int irq_find_mapping(void *d, unsigned int hwirq)
{
	(void)d;
	return hwirq == 32 + 422 ? 80 : 0;
}
static int exynos9810_eint_wake_virq(unsigned int bit, const char **bank,
				     unsigned int *pin)
{
	(void)bit; (void)bank; (void)pin;
	return 0;
}

#include "report-wakeup.h"

/* ---- scenarios --------------------------------------------------------- */

static void reset(void)
{
	mock = (typeof(mock)){
		.en = OFFLINE_BITS, .events = OFFLINE_BITS, .pending = OFFLINE_BITS,
		.online = 1, .online_at_prepare = 0xff, .cnt = 1000000,
		/* all four controllers bound with their banks (17) */
		.pad_save = { .banks = { 1, 2, 7, 7 } },
		.pad_rest = { .banks = { 1, 2, 7, 7 } },
		.rearm_ret = 60,
	};
	e9s.cyc = (struct e9s_cycle){ .deep = true, .syscore_ready = true };
	e9s.plan_n = 0;
	e9s.aprtc = 0;
	e9s.aprtc_owned = false;
	e9s.aprtc_stuck = false;
	e9s.aprtc_apb_off = false;
	e9s_ll = 0;
	e9s_wclr_ll = 0;
	e9s_win_ll = 0;
	psci_cpu_boot_log = false;
	memset(e9s_hp, 0, sizeof(e9s_hp));
	e9s_notes.n = 0;
	e9s_notes.dropped = 0;
	nlines = 0;
}

/*
 * sleep-1.md 24.8: .prepare_late (interrupts on, may print), the only
 * place that writes the wake status; then what a live source or an event
 * latches between the clear and .enter.
 */
static void prepare_late(void)
{
	mock.in_late = true;
	assert(e9s_prepare_late() == 0);
	mock.in_late = false;
	mock.stat |= mock.live[0];
	mock.stat2 |= mock.live[1];
}

/* The interrupts-off functions print nothing (Sol R1-5). */
static int enter_irqoff(void)
{
	unsigned int n = nlines;
	int ret = e9s_enter(0);

	assert(nlines == n);
	return ret;
}

static void resume_irqoff(void)
{
	unsigned int n = nlines;

	mock.in_resume = true;
	e9s_syscore_resume();
	mock.in_resume = false;
	assert(nlines == n);
}

static int arm_irqoff(void)
{
	unsigned int n = nlines;
	int ret = e9s_cal_arm(0);

	assert(nlines == n);
	return ret;
}

static void check_disarm(void)
{
	assert(mock.disarms == 1 && !e9s.cyc.cal_ret && !mock.hooks_fault);
	assert(!mock.inform && mock.en == OFFLINE_BITS);
	assert(mock.events == OFFLINE_BITS && mock.pending == OFFLINE_BITS);
	assert(!(mock.faults & BIT(E9810_FAULT_DISARM)) && !mock.idle_off);
}

static void check_refusal(void)
{
	assert(arm_irqoff() == -EBUSY);
	assert(mock.refusal == E9810_REF_CAL);
	check_disarm();
	e9s_notes_flush();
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
	assert(count("deep undo: disarm (cancel) ret=0 tries=1 INFORM0=0 GRP2 en/pend=0xef/0xef EVENT_INT_EN_GRP2=0xef\n") == 1);
	assert(first(want) < first("deep undo: disarm (cancel)"));
}

/*
 * The thaw on the control CPU: per secondary BP prepare, the arm64 PSCI
 * boot, STARTING on the secondary (IRQs off: must not print), then
 * AP_ONLINE_DYN on it once online; then .wake. @fail_cpu: 0 none; @how 1:
 * STARTING never reached, 2: STARTING ran but the CPU never came online,
 * 3: STARTING entered and its CAL hooks never returned (the record such a
 * hang leaves), 4: no bring-up reached its BP prepare.
 */
static void thaw(unsigned int fail_cpu, int how)
{
	unsigned int cpu, n;

	for (cpu = 1; cpu < NCPU; cpu++) {
		if (cpu == fail_cpu && how == 4)
			continue;
		e9s_cpu_prepare_up(cpu);
		assert(cpu_psci_cpu_boot(cpu) == mock.cpu_on_error);
		assert(calls_line == !!psci_cpu_boot_log);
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
	assert(!e9s_notes.n);
}

static enum e9810_outcome outcome(void)
{
	struct e9s_cycle *c = &e9s.cyc;

	return e9810_cycle_outcome(1, c->refusal, c->slept, c->smc,
				   c->cpus_missing);
}

static void check_thaw_logged(void)
{
	char want[64];
	unsigned int cpu;

	for (cpu = 1; cpu < NCPU; cpu++) {
		snprintf(want, sizeof(want), "thaw: cpu%u CPU_ON next (phy %u", cpu, cpu);
		assert(count(want) == 1);
		snprintf(want, sizeof(want), "CPU%u CPU_ON call\n", cpu);
		assert(count(want) == 1);
		snprintf(want, sizeof(want), "CPU%u CPU_ON returned 0", cpu);
		assert(count(want) == 1);
	}
	assert(count("CPU_ON next (phy 4, cluster empty)") == 1);
	assert(count("CPU_ON next (phy 1, cluster empty)") == 0);
	assert(count("thaw: cpu") == 2 * (NCPU - 1) && !has("NOT online"));
	assert(count("thaw: done, 8 of 8 CPUs online\n") == 1 && count("thaw: done") == 1);
	assert(!e9s.cyc.cpus_missing && !(mock.faults & BIT(E9810_FAULT_THAW)));
}

static void check_thaw_silent(void)
{
	assert(nthaw() == 0 && !has("CPU_ON returned") && !has("CPU_ON call"));
}

/* A deep cycle from .prepare through syscore resume, then the thaw. */
static void cycle(int expect_enter, bool syscore_resume)
{
	mock.online = mock.online_at_prepare;
	e9s_thaw_begin();
	assert(e9s.cyc.thaw_log && psci_cpu_boot_log);
	assert(e9s.cyc.online_before == mock.online_at_prepare);
	mock.online = 1;	/* the CPU freeze */
	if (expect_enter != 1)
		assert(enter_irqoff() == expect_enter);
	if (syscore_resume)
		resume_irqoff();
}

/*
 * The suspend core after syscore_suspend() (suspend.c suspend_enter()):
 * the wakeup check, its record, ->enter() unless woken or pm_test, then
 * syscore resume. @later_fails: a syscore suspend after ours failed (the
 * core then resumes ours from syscore_suspend()'s error path).
 */
static void core_after_syscore(bool later_fails, bool core_test)
{
	bool wakeup;
	unsigned int checks;

	mock.core_step = E9810_CORE_SUSPENDING;
	if (later_fails) {
		resume_irqoff();
		return;
	}
	wakeup = pm_wakeup_pending();
	mock.core_step = wakeup ? E9810_CORE_WAKEUP :
			 core_test ? E9810_CORE_TEST : E9810_CORE_ENTER;
	if (!wakeup && !core_test)
		e9s_enter(0);
	checks = mock.wake_checks;
	resume_irqoff();
	/* Sol R1-1: the resume never asks pm_wakeup_pending() again */
	assert(mock.wake_checks == checks);
}

static unsigned int undo_scenarios;

/*
 * sleep-1.md 20, 20.6: the GPIO pad snapshot gates the CAL arm (all four
 * controllers with their banks), its restore precedes the CAL exit
 * (asserted in the mock), and anything short of a full restore is a fault
 * while the exit still runs, then a restart from .wake before any device
 * resumes (and a panic if the restart route refuses).
 */
static const char pad_line_ok[] =
	"deep: GPIO pads restored before the CAL exit (pad retention release): 17 of 17 banks (FSYS0 1 FSYS1 2 PERIC0 7 PERIC1 7), clock failed 0, 0 registers wrong, 0 retries, 0 banks with output DAT not read back\n";

/* .wake; true if it ended in the restart (or the panic), which never return */
/* fix4: the level of the buffered note starting with @s: 1 err, 0 info, -1 none */
static int note_err(const char *s)
{
	unsigned int i;

	for (i = 0; i < e9s_notes.n; i++)
		if (!strncmp(e9s_notes.text[i], s, strlen(s)))
			return e9s_notes.err[i];
	return -1;
}

static bool wake_restarts(void)
{
	unsigned int n = nlines;

	if (setjmp(restart_jmp))
		return true;
	e9s_wake();
	assert(nlines >= n);
	return false;
}

static void check_restart(bool refused)
{
	assert(wake_restarts());
	assert(mock.restarts == 1 && mock.panics == refused);
	assert(!e9s_notes.n);
	assert(count("deep: GPIO pads NOT restored (") == 1);
	assert(has("): restarting before any device resumes\n"));
	/* fix3: the CL0 backstop first (asserted in the restart mock), logged */
	assert(mock.rearms == 1);
	if (mock.rearm_ret == 60)
		assert(count("deep: CL0 backstop proven: a reset within 60 s if the restart does not happen\n") == 1);
	assert(first("deep: GPIO pads NOT restored (") < first("deep: CL0 backstop"));
	/* the syscore note came out first (flushed by .wake) */
	assert(first("deep: GPIO pads NOT restored before the CAL") <
	       first("deep: GPIO pads NOT restored ("));
	if (refused)
		assert(count("sleep: GPIO pads not restored after deep sleep, emergency restart refused (-5)\n") == 1);
	else
		assert(!has("emergency restart refused"));
}

static void test_pads(void)
{
	unsigned int i;

	/* logged (trial plan or log limit): the line before the exit's lines */
	reset();
	e9s_ll = 1;
	assert(enter_irqoff() == 0 && e9s.cyc.slept);
	resume_irqoff();
	assert(mock.pad_restores == 1 && mock.exits == 1 && !mock.faults);
	assert(!e9s.cyc.pads_restart && !mock.dat_retries);
	assert(!wake_restarts() && !mock.restarts && !mock.panics);
	assert(count(pad_line_ok) == 1 && !has("deep: GPIO outputs' DAT"));
	assert(first("deep: GPIO pads") > first("deep: CPU_SUSPEND"));
	undo_scenarios++;

	reset();
	e9s_ll = 1;
	mock.psci_error = -EOPNOTSUPP;
	assert(enter_irqoff() == 0 && e9s.cyc.early);
	resume_irqoff();
	assert(mock.pad_restores == 1 && mock.earlywakes == 1 && !mock.faults);
	e9s_notes_flush();
	assert(count("deep: GPIO pads restored before the CAL earlywakeup: 17 of 17 banks (FSYS0 1 FSYS1 2 PERIC0 7 PERIC1 7), clock failed 0, 0 registers wrong, 0 retries, 0 banks with output DAT not read back\n") == 1);
	assert(first("deep: GPIO pads") < first("deep undo: CPU_SUSPEND returned"));
	undo_scenarios++;

	/* retries that worked: complete, logged (not an error), no restart */
	reset();
	mock.pad_rest.retries = 3;
	assert(enter_irqoff() == 0);
	resume_irqoff();
	assert(!mock.faults && !e9s.cyc.pads_restart && mock.exits == 1);
	assert(!wake_restarts() && !mock.restarts);
	assert(count("deep: GPIO pads restored before the CAL exit (pad retention release): 17 of 17 banks (FSYS0 1 FSYS1 2 PERIC0 7 PERIC1 7), clock failed 0, 0 registers wrong, 3 retries, 0 banks with output DAT not read back\n") == 1);
	undo_scenarios++;

	/*
	 * fix3 (Sol R2-1): outputs whose DAT did not read back: counted and
	 * logged, not a fault, no restart; logged even without a retry or the
	 * log limit. fix4 (Sol R3, 20.8): retried once right after the CAL
	 * exit; taken there: an info note after the restore's, nothing left
	 */
	reset();
	mock.pad_rest.retries = 6;
	mock.pad_rest.dat_mismatch = 2;
	mock.pad_late.banks[E9810_PADS_PERIC0] = 2;
	mock.pad_late.retries = 2;
	assert(enter_irqoff() == 0);
	resume_irqoff();
	assert(!mock.faults && !e9s.cyc.pads_restart && mock.exits == 1);
	assert(mock.dat_retries == 1);
	/* before syscore resume writes the masks again */
	assert(mock.mask_writes == mock.masks_at_retry + 1);
	assert(note_err("deep: GPIO outputs' DAT after the pad retention release:") == 0);
	assert(!wake_restarts() && !mock.restarts && !mock.rearms && !mock.panics);
	assert(count("deep: GPIO pads restored before the CAL exit (pad retention release): 17 of 17 banks (FSYS0 1 FSYS1 2 PERIC0 7 PERIC1 7), clock failed 0, 0 registers wrong, 6 retries, 2 banks with output DAT not read back\n") == 1);
	assert(count("deep: GPIO outputs' DAT after the pad retention release: 0 of 2 banks still not read back, 2 retries, clock failed 0\n") == 1);
	assert(first("deep: GPIO pads restored before") < first("deep: GPIO outputs' DAT"));
	undo_scenarios++;
	/* still different after the retry: an error note, still no fault, no restart */
	reset();
	mock.pad_rest.dat_mismatch = 1;
	mock.pad_late.banks[E9810_PADS_FSYS1] = 1;
	mock.pad_late.dat_mismatch = 1;
	mock.pad_late.retries = 3;
	assert(enter_irqoff() == 0);
	resume_irqoff();
	assert(!mock.faults && !e9s.cyc.pads_restart && mock.dat_retries == 1);
	assert(note_err("deep: GPIO outputs' DAT after the pad retention release:") == 1);
	assert(!wake_restarts() && !mock.restarts && !mock.rearms && !mock.panics);
	assert(count("clock failed 0, 0 registers wrong, 0 retries, 1 banks with output DAT not read back\n") == 1);
	assert(count("deep: GPIO outputs' DAT after the pad retention release: 1 of 1 banks still not read back, 3 retries, clock failed 0\n") == 1);
	undo_scenarios++;
	/* the retry's clock failed: counted the same way */
	reset();
	mock.pad_rest.dat_mismatch = 1;
	mock.pad_late.clk_failed = BIT(E9810_PADS_PERIC0);
	mock.pad_late.dat_mismatch = 1;
	mock.pad_late.retries = 2;
	assert(enter_irqoff() == 0);
	resume_irqoff();
	assert(!mock.faults && !e9s.cyc.pads_restart && mock.dat_retries == 1);
	assert(!wake_restarts() && !mock.restarts);
	assert(count("deep: GPIO outputs' DAT after the pad retention release: 1 of 1 banks still not read back, 2 retries, clock failed 0x4\n") == 1);
	undo_scenarios++;
	/* an early return: retried after the CAL earlywakeup */
	reset();
	mock.psci_error = -EOPNOTSUPP;
	mock.pad_rest.dat_mismatch = 1;
	assert(enter_irqoff() == 0 && e9s.cyc.early);
	resume_irqoff();
	assert(mock.earlywakes == 1 && mock.dat_retries == 1 && !mock.faults);
	e9s_notes_flush();
	assert(count("deep: GPIO outputs' DAT after the pad retention release: 0 of 1 banks still not read back, 0 retries, clock failed 0\n") == 1);
	assert(first("deep undo: CPU_SUSPEND returned") < first("deep: GPIO outputs' DAT"));
	undo_scenarios++;
	/* a failed CAL exit (a fault of its own): the retry still runs */
	reset();
	mock.exit_error = -EIO;
	mock.pad_rest.dat_mismatch = 1;
	assert(enter_irqoff() == 0);
	resume_irqoff();
	assert(mock.dat_retries == 1 && (mock.faults & BIT(E9810_FAULT_CAL_EXIT)));
	assert(!(mock.faults & BIT(E9810_FAULT_PADS)) && !e9s.cyc.pads_restart);
	e9s_notes_flush();
	undo_scenarios++;
	/* an incomplete restore restarts at .wake: nothing retried */
	reset();
	mock.pad_rest.mismatch = 1;
	mock.pad_rest.dat_mismatch = 1;
	assert(enter_irqoff() == 0);
	resume_irqoff();
	assert(e9s.cyc.pads_restart && !mock.dat_retries);
	assert(note_err("deep: GPIO outputs' DAT") == -1);
	check_restart(false);
	undo_scenarios++;

	/*
	 * fix2 item 2: an incomplete snapshot (a controller not bound, a bank
	 * short or more, a clock that failed, nothing at all) is refused
	 * before the CAL arm; nothing to restore.
	 */
	for (i = 0; i < 4 * E9810_NR_PADS + 1; i++) {
		unsigned int slot = i / 4;
		char want[256];
		int saved;

		reset();
		if (slot == E9810_NR_PADS)
			mock.pad_save = (struct e9810_pad_stat){ };
		else if (i % 4 == 0)
			mock.pad_save.banks[slot] = 0;
		else if (i % 4 == 1)
			mock.pad_save.banks[slot]--;
		else if (i % 4 == 2)
			mock.pad_save.banks[slot]++;
		else
			mock.pad_save.clk_failed = BIT(slot), mock.pad_save.banks[slot] = 0;
		saved = pad_sum(&mock.pad_save);
		assert(enter_irqoff() == -EBUSY);
		assert(mock.refusal == E9810_REF_PADS && e9s.cyc.refusal == E9810_REF_PADS);
		assert(!mock.enters && !mock.psci_calls && !mock.disarms);
		resume_irqoff();
		assert(!mock.pad_restores && !mock.exits && !mock.earlywakes);
		assert(!mock.faults && !e9s.cyc.pads_restart);
		assert(!wake_restarts() && !mock.restarts);
		snprintf(want, sizeof(want),
			 "deep refused: GPIO pad snapshot incomplete (%d of 17 banks: FSYS0 %u FSYS1 %u PERIC0 %u PERIC1 %u, clock failed %#x): the pad retention release would run on reset GPIO registers\n",
			 saved, mock.pad_save.banks[0], mock.pad_save.banks[1],
			 mock.pad_save.banks[2], mock.pad_save.banks[3],
			 mock.pad_save.clk_failed);
		assert(count(want) == 1);
		undo_scenarios++;
	}

	/* a register that does not read back: fault, exit runs, restart at .wake */
	reset();
	mock.pad_rest.mismatch = 2;
	mock.pad_rest.retries = 4;
	assert(enter_irqoff() == 0);
	resume_irqoff();
	assert(mock.faults == BIT(E9810_FAULT_PADS) && mock.exits == 1);
	assert(e9s.cyc.pads_restart && !mock.dat_retries);
	check_disarm();
	check_restart(false);
	assert(count("deep: GPIO pads NOT restored before the CAL exit (pad retention release): 17 of 17 banks (FSYS0 1 FSYS1 2 PERIC0 7 PERIC1 7), clock failed 0, 2 registers wrong, 4 retries, 0 banks with output DAT not read back\n") == 1);
	assert(count("deep: GPIO pads NOT restored (17 of 17 banks, clock failed 0, 2 registers wrong): restarting before any device resumes\n") == 1);
	undo_scenarios++;

	/*
	 * a controller's clock failed in the restore (the others restored):
	 * fault, restart; and the same with the restart route refusing: panic
	 */
	for (i = 0; i < 2 * E9810_NR_PADS; i++) {
		unsigned int slot = i % E9810_NR_PADS;
		char want[256];

		reset();
		mock.pad_rest.banks[slot] = 0;
		mock.pad_rest.clk_failed = BIT(slot);
		mock.pad_rest.retries = 2;
		mock.restart_ret = i >= E9810_NR_PADS ? -EIO : 0;
		assert(enter_irqoff() == 0);
		resume_irqoff();
		assert(mock.faults == BIT(E9810_FAULT_PADS) && mock.exits == 1);
		check_restart(i >= E9810_NR_PADS);
		snprintf(want, sizeof(want),
			 "deep: GPIO pads NOT restored before the CAL exit (pad retention release): %u of 17 banks",
			 17 - e9810_pad_banks(slot));
		assert(count(want) == 1);
		snprintf(want, sizeof(want), "clock failed %#x, 0 registers wrong, 2 retries, 0 banks with output DAT not read back\n",
			 BIT(slot));
		assert(count(want) == 1);
		undo_scenarios++;
	}

	/* a bank short in the count only (forged total), and no snapshot */
	reset();
	mock.pads_restore_override = true;
	mock.pads_restore_ret = 16;
	assert(enter_irqoff() == 0);
	resume_irqoff();
	assert(mock.faults == BIT(E9810_FAULT_PADS) && mock.exits == 1);
	check_restart(false);
	assert(has("deep: GPIO pads NOT restored before the CAL exit (pad retention release): 16 of 17 banks"));
	undo_scenarios++;

	reset();
	mock.pads_restore_override = true;
	mock.pads_restore_ret = -ENODATA;
	mock.pad_rest = (struct e9810_pad_stat){ };
	mock.psci_error = -EOPNOTSUPP;
	assert(enter_irqoff() == 0 && e9s.cyc.early);
	resume_irqoff();
	assert(mock.faults == BIT(E9810_FAULT_PADS) && mock.earlywakes == 1);
	check_restart(false);
	assert(has("deep: GPIO pads NOT restored before the CAL earlywakeup: -61 of 17 banks"));
	undo_scenarios++;

	/* a missing CPU too: still reported first, then the restart */
	reset();
	mock.pad_rest.mismatch = 1;
	mock.online_at_prepare = 0xff;
	cycle(0, true);
	assert(e9s.cyc.pads_restart);
	mock.online = 1;	/* no secondary came back */
	check_restart(false);
	assert(e9s.cyc.cpus_missing == 0xfe);
	assert(first("thaw: done, 1 of 8 CPUs online: INCOMPLETE") <
	       first("deep: GPIO pads NOT restored ("));
	undo_scenarios++;

	/* a cancel after the snapshot (no SMC): registers kept, no restore */
	reset();
	mock.wake_at = 2;
	assert(enter_irqoff() == -EBUSY);
	resume_irqoff();
	assert(mock.pad_saves == 1 && !mock.pad_restores && !mock.faults);
	assert(!wake_restarts() && !mock.restarts);
	undo_scenarios++;

	/* fix2: deep only with a checked restart route (.prepare) */
	reset();
	assert(e9s_restart_route_ok() && mock.restart_checks == 1 && !nlines);
	assert(e9s.cyc.refusal == E9810_REF_NONE);
	mock.restart_why = "DFD dump enabled";
	assert(!e9s_restart_route_ok() && mock.restart_checks == 2);
	assert(e9s.cyc.refusal == E9810_REF_RESTART);
	assert(count("deep refused: no checked restart route for a failed GPIO pad restore (DFD dump enabled)\n") == 1);
	assert(mock.backstop_checks == 1);	/* not asked after a refusal */
	undo_scenarios++;

	/*
	 * fix3 (Sol R2-2): the route also needs a CL0 backstop that can
	 * reset (0x41c is in the restart check itself: poweroff-test.py)
	 */
	reset();
	mock.backstop_why = "0x414 CPU reset disable from WDT reset pending";
	assert(!e9s_restart_route_ok());
	assert(mock.restart_checks == 1 && mock.backstop_checks == 1);
	assert(e9s.cyc.refusal == E9810_REF_RESTART);
	assert(count("deep refused: no checked restart route for a failed GPIO pad restore (0x414 CPU reset disable from WDT reset pending)\n") == 1);
	undo_scenarios++;
	reset();
	mock.backstop_why = "no guarded CL0 watchdog";
	assert(!e9s_restart_route_ok() && e9s.cyc.refusal == E9810_REF_RESTART);
	assert(has("(no guarded CL0 watchdog)\n"));
	undo_scenarios++;

	/*
	 * fix3: the re-arm's proof fails (or no instance): the restart is
	 * still tried, and the panic fallback still follows its refusal
	 */
	for (i = 0; i < 4; i++) {
		reset();
		mock.pad_rest.mismatch = 1;
		mock.rearm_ret = i & 1 ? -ENODEV : -EIO;
		mock.rearm_faults = 0x20;
		mock.restart_ret = i >= 2 ? -EIO : 0;
		assert(enter_irqoff() == 0);
		resume_irqoff();
		check_restart(i >= 2);
		assert(count(i & 1 ? "deep: CL0 backstop NOT proven (-19, faults 0): restarting anyway\n" :
				     "deep: CL0 backstop NOT proven (-5, faults 0x20): restarting anyway\n") == 1);
		assert(!has("CL0 backstop proven"));
		undo_scenarios++;
	}
}

static void test_undo(void)
{
	reset();
	assert(arm_irqoff() == 0);
	assert(e9s.cyc.inform0 == 4 && e9s.cyc.grp2_en == 0xff);
	assert(e9s.cyc.grp2_pend == 0xff && e9s.cyc.ev_grp2 == 0xff);
	assert(e9s.cyc.m610 == 0xd00f6e7e);
	assert(!mock.disarms && !mock.clears);
	e9s_cal_cancel(0, "test");
	check_disarm();
	assert(!nlines);
	e9s_notes_flush();
	check_cancel_lines("test", "0x4");
	assert(!mock.refusal && mock.wmask == 0xd00f6e7e);
	undo_scenarios++;

	reset();
	mock.wrong_hint = true;
	check_refusal();
	assert(count("deep refused: cal_pm_enter(8) ret=0 readback failures=0x2: GRP2 en/pend=0xff/0xff EVENT_INT_EN_GRP2=0xff INFORM0=0x8 (want 0x4) 0x610=0xd00f6e7e (want 0xd00f7e7e)") == 1);
	check_cancel_lines("cal-enter", "0x8");
	assert(first("deep refused: cal_pm_enter") < first("deep undo: cancel"));
	undo_scenarios++;

	reset();
	mock.missing_grp2 = true;
	check_refusal();
	assert(has("readback failures=0x1: GRP2 en/pend=0xef/0xff"));
	undo_scenarios++;

	reset();
	mock.wrong_mask = true;
	check_refusal();
	assert(has("readback failures=0x4:"));
	undo_scenarios++;

	reset();
	mock.cal_error = -EIO;
	check_refusal();
	assert(has("deep refused: cal_pm_enter(8) ret=-5 readback failures=0:"));
	undo_scenarios++;

	reset();
	mock.cal_error = -EINVAL;
	check_refusal();
	undo_scenarios++;

	/* .enter's own wakeup check before arming: neutral, nothing armed */
	reset();
	mock.wake_at = 1;
	assert(enter_irqoff() == -EBUSY);
	resume_irqoff();
	assert(!mock.disarms && !mock.psci_calls && !mock.exits && !mock.earlywakes);
	assert(!mock.refusal && !mock.wmask && !mock.enters);
	e9s_notes_flush();
	assert(!has("deep undo: cancel"));
	assert(count("deep undo: no CPU_SUSPEND, syscore resume complete (.enter returned without the SMC)") == 1);
	undo_scenarios++;

	reset();
	mock.wake_at = 2;
	assert(enter_irqoff() == -EBUSY);
	resume_irqoff();
	check_disarm();
	assert(!mock.psci_calls && !mock.exits && !mock.earlywakes && !mock.refusal);
	e9s_notes_flush();
	check_cancel_lines("wakeup pending", "0x4");
	undo_scenarios++;

	reset();
	mock.wrong_hint = true;
	assert(enter_irqoff() == -EBUSY);
	resume_irqoff();
	check_disarm();
	assert(!mock.psci_calls && !mock.exits && !mock.earlywakes);
	assert(mock.refusal == E9810_REF_CAL);
	undo_scenarios++;

	reset();
	mock.no_finisher = true;
	assert(enter_irqoff() == -EBUSY);
	resume_irqoff();
	check_disarm();
	assert(!mock.psci_calls && mock.refusal == E9810_REF_CAL);
	e9s_notes_flush();
	check_cancel_lines("no firmware call", "0x4");
	undo_scenarios++;

	/* early return: earlywakeup, CPU0 reset verified, quiet when clean */
	reset();
	mock.psci_error = -EOPNOTSUPP;
	assert(enter_irqoff() == 0 && e9s.cyc.early);
	resume_irqoff();
	assert(mock.psci_calls == 1 && mock.earlywakes == 1 && !mock.exits);
	assert(mock.pad_saves == 1 && mock.pad_restores == 1);
	assert(!(mock.faults & BIT(E9810_FAULT_PADS)));
	check_disarm();
	e9s_notes_flush();
	assert(count("deep undo: CAL earlywakeup=0 CPU0 reset=0") == 1);
	assert(!has("deep undo: disarm"));
	assert(!has("GPIO pads"));	/* quiet when clean and not logged */
	undo_scenarios++;

	reset();
	assert(enter_irqoff() == 0 && e9s.cyc.slept);
	resume_irqoff();
	assert(mock.psci_calls == 1 && mock.exits == 1 && !mock.earlywakes);
	assert(mock.pad_saves == 1 && mock.pad_restores == 1 && !mock.faults);
	check_disarm();
	e9s_notes_flush();
	assert(!has("deep undo:"));
	assert(!has("GPIO pads"));
	undo_scenarios++;

	test_pads();
}

/* Sol R1-1: why .enter did not run, from the suspend core's record. */
static void test_enter_skipped(void)
{
	/* the exact R1 sequence: a counter-only wakeup after syscore suspend */
	reset();
	mock.counter_wakeup = 1;
	core_after_syscore(false, false);
	assert(!e9s.cyc.enter_called && e9s.cyc.core_step == E9810_CORE_WAKEUP);
	assert(e9s.cyc.refusal == E9810_REF_NONE && !mock.refusal);
	assert(outcome() == E9810_OUT_ABORTED);
	assert(!mock.disarms && !mock.enters && !mock.psci_calls);
	e9s_notes_flush();
	assert(count("deep undo: no CPU_SUSPEND, syscore resume complete (.enter skipped: wakeup pending)") == 1);
	undo_scenarios++;

	/* a pm_abort_suspend wakeup seen by the core: also neutral */
	reset();
	mock.wake_at = 1;
	core_after_syscore(false, false);
	assert(e9s.cyc.refusal == E9810_REF_NONE && outcome() == E9810_OUT_ABORTED);
	undo_scenarios++;

	/* a later syscore suspend failed: refusal (backoff) */
	reset();
	core_after_syscore(true, false);
	assert(e9s.cyc.refusal == E9810_REF_SYSCORE && outcome() == E9810_OUT_REFUSED);
	assert(!mock.wake_checks && !mock.disarms && !mock.enters);
	e9s_notes_flush();
	assert(count("(.enter skipped: a later syscore suspend failed)") == 1);
	undo_scenarios++;

	/* pm_test core: neutral */
	reset();
	core_after_syscore(false, true);
	assert(e9s.cyc.refusal == E9810_REF_NONE && outcome() == E9810_OUT_ABORTED);
	e9s_notes_flush();
	assert(count("(.enter skipped: pm_test core)") == 1);
	undo_scenarios++;

	/* no wakeup: .enter runs and sleeps; the record is not consulted */
	reset();
	core_after_syscore(false, false);
	assert(e9s.cyc.enter_called && e9s.cyc.slept && outcome() == E9810_OUT_SLEPT);
	undo_scenarios++;
}

/* Sol R1-2: stale CPU0 GRP2 event, disarm read back, retry, last resort. */
static void test_disarm(void)
{
	/* a stale CPU0 event is cleared before the entry; the entry goes on */
	reset();
	mock.pending |= BOOT_BIT;
	assert(arm_irqoff() == 0);
	assert(mock.clears == 1 && mock.enters == 1 && !mock.refusal);
	e9s_notes_flush();
	assert(count("deep: stale CPU0 GRP2 event before the entry: pending 0xff, after the clear 0xef\n") == 1);
	undo_scenarios++;

	/* it does not clear: refused, nothing armed, nothing to cancel */
	reset();
	mock.pending |= BOOT_BIT;
	mock.stuck_pending = true;
	assert(arm_irqoff() == -EBUSY);
	assert(mock.refusal == E9810_REF_CAL && !mock.enters && !mock.disarms);
	assert(!mock.wmask && !mock.inform);
	e9s_notes_flush();
	assert(count("deep: stale CPU0 GRP2 event before the entry: pending 0xff, after the clear 0xff: refused, nothing armed") == 1);
	assert(!has("deep undo:"));
	undo_scenarios++;

	/* the same through .enter: a cal-enter refusal, logged thaw */
	reset();
	mock.pending |= BOOT_BIT;
	mock.stuck_pending = true;
	cycle(-EBUSY, true);
	assert(e9s.cyc.refusal == E9810_REF_CAL && !mock.enters);
	thaw(0, 0);
	check_thaw_logged();
	assert(first("deep: stale CPU0") < first("thaw: cpu1 CPU_ON next"));
	undo_scenarios++;

	/* a cancel whose first reset does not take: the retry does */
	reset();
	assert(arm_irqoff() == 0);
	mock.failed_disarms = 1;
	e9s_cal_cancel(0, "test");
	assert(mock.disarms == 2 && mock.clears == 1 && !e9s.cyc.cal_ret);
	assert(!mock.faults && !mock.idle_off && !mock.inform);
	e9s_notes_flush();
	assert(count("deep undo: disarm (cancel) ret=0 tries=2 INFORM0=0 GRP2 en/pend=0xef/0xef EVENT_INT_EN_GRP2=0xef\n") == 1);
	undo_scenarios++;

	/* never takes: fault, deep idle off, said so; the thaw still runs */
	reset();
	mock.wake_at = 2;
	mock.failed_disarms = 5;
	cycle(-EBUSY, true);
	assert(mock.disarms == 2 && e9s.cyc.cal_ret == -EIO);
	assert(mock.faults == BIT(E9810_FAULT_DISARM) && mock.idle_off == 1);
	thaw(0, 0);
	check_thaw_logged();
	assert(count("deep undo: disarm (cancel) ret=0 tries=2 INFORM0=0x4 GRP2 en/pend=0xef/0xef EVENT_INT_EN_GRP2=0xef; NOT DISARMED: fault latched, deep idle off (WFI only) for this boot") == 1);
	assert(first("NOT DISARMED") < first("thaw: cpu1 CPU_ON next"));
	undo_scenarios++;

	/* after a sleep: same check, retry, last resort, logged thaw */
	reset();
	cycle(0, false);
	mock.failed_disarms = 5;
	resume_irqoff();
	assert(mock.exits == 1 && mock.disarms == 2 && mock.idle_off == 1);
	assert(mock.faults == BIT(E9810_FAULT_DISARM));
	assert(e9s.cyc.thaw_log && psci_cpu_boot_log);
	thaw(0, 0);
	check_thaw_logged();
	assert(count("deep undo: disarm (resume) ret=0 tries=2 INFORM0=0x4") == 1);
	undo_scenarios++;

	/* after an early return, retry succeeds: printed, no fault */
	reset();
	mock.psci_error = -EOPNOTSUPP;
	cycle(0, false);
	mock.failed_disarms = 1;
	resume_irqoff();
	assert(mock.disarms == 2 && !mock.faults && !mock.idle_off);
	e9s_notes_flush();
	assert(count("deep undo: disarm (early return) ret=0 tries=2 INFORM0=0 ") == 1);
	assert(count("deep undo: CAL earlywakeup=0 CPU0 reset=0") == 1);
	undo_scenarios++;

	/* the CAL sequence fails: retried, hotplug-hook fault */
	reset();
	cycle(0, false);
	mock.cpu_enable_error = -ETIMEDOUT;
	resume_irqoff();
	assert(mock.disarms == 2 && mock.hooks_fault && !mock.idle_off);
	assert(!(mock.faults & BIT(E9810_FAULT_DISARM)));
	e9s_notes_flush();
	assert(count("deep undo: disarm (resume) ret=-110 tries=2 INFORM0=0 ") == 1);
	undo_scenarios++;

	/* pending alone after the reset is not armed (APM ignores a disabled core) */
	assert(!e9810_cpu0_armed(0, 0xef, 0xef, BOOT_BIT));
	assert(e9810_cpu0_armed(4, 0xef, 0xef, BOOT_BIT));
	assert(e9810_cpu0_armed(0, 0xff, 0xef, BOOT_BIT));
	assert(e9810_cpu0_armed(0, 0xef, 0xff, BOOT_BIT));
}

/* Which thaw lines print when (sleep-1.md section 17). */
static void test_thaw_log(void)
{
	unsigned int scenarios = 0;

	/* clean sleep, no plan, log limit spent: silent, one limit event */
	reset();
	cycle(0, true);
	assert(e9s.cyc.slept && !e9s.cyc.thaw_log && !psci_cpu_boot_log);
	assert(mock.ll_calls == 1 && !e9s_notes.n);
	thaw(0, 0);
	check_thaw_silent();
	assert(mock.online == 0xff && !nlines && outcome() == E9810_OUT_SLEPT);
	scenarios++;

	/*
	 * clean sleep, log limit allows the CPU_SUSPEND line: logged too,
	 * with the GPIO pad restore line (sleep-1.md 20)
	 */
	reset();
	e9s_ll = 1;
	e9s_wclr_ll = 1;
	mock.stat = 0x80000000;
	mock.stat2 = 0x8;
	prepare_late();
	assert(mock.ll_calls == 1 && nlines == 1);
	cycle(0, true);
	assert(mock.ll_calls == 2 && nlines == 1 && e9s_notes.n == 3);
	thaw(0, 0);
	check_thaw_logged();
	assert(count("deep: CPU_SUSPEND") == 1);
	assert(first("deep: CPU_SUSPEND") < first("thaw: cpu1 CPU_ON next"));
	/*
	 * sleep-1.md 24.8: the clear at .prepare_late, printed there; 23: the
	 * other masks and the status right before the call, classified
	 */
	assert(count("deep: wake status clear: 0x80000000/0x8, write 0 -> 0/0, write back -> 0/0\n") == 1);
	assert(first("deep: wake status clear:") < first("deep: CPU_SUSPEND"));
	assert(count("deep: before the entry: 0x614=0xffff00ff 0x618=0xffff00ff 0x644=0; WAKEUP_STAT=0/0 (cleared: stale latch) EINT_PEND=0 0 0 0\n") == 1);
	assert(first("deep: before the entry:") == first("deep: CPU_SUSPEND") + 1);
	assert(count("deep: GPIO pads restored before the CAL exit") == 1);
	assert(first("deep: GPIO pads") < first("thaw: cpu1 CPU_ON next"));
	scenarios++;

	/* clean sleep while a trial plan runs: logged, whatever the limit */
	reset();
	e9s.plan_n = 2;
	cycle(0, true);
	thaw(0, 0);
	check_thaw_logged();
	scenarios++;

	/* Sol R1: the plan is done: back to the limit (silent here) */
	reset();
	e9s.plan_n = 2;
	mock.plan_done = true;
	cycle(0, true);
	thaw(0, 0);
	check_thaw_silent();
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
	assert(outcome() == E9810_OUT_EARLY);
	scenarios++;

	/* r16 shape: the CAL entry refused and cancelled before PSCI: logged */
	reset();
	mock.wrong_hint = true;
	cycle(-EBUSY, true);
	assert(!nlines);
	thaw(0, 0);
	check_cancel_lines("cal-enter", "0x8");
	check_thaw_logged();
	assert(!mock.ll_calls);
	/* the interrupts-off lines print before the first CPU_ON, in order */
	assert(first("deep refused: cal_pm_enter") < first("deep undo: cancel"));
	assert(first("deep undo: disarm") < first("deep undo: no CPU_SUSPEND"));
	assert(first("deep undo: no CPU_SUSPEND") < first("thaw: cpu1 CPU_ON next"));
	assert(outcome() == E9810_OUT_REFUSED);
	scenarios++;

	/* wakeup after arming: cancelled, logged */
	reset();
	mock.wake_at = 2;
	cycle(-EBUSY, true);
	thaw(0, 0);
	check_thaw_logged();
	assert(outcome() == E9810_OUT_ABORTED);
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

	/* .enter skipped by a counter-only wakeup: neutral, logged */
	reset();
	mock.core_step = E9810_CORE_WAKEUP;
	cycle(1, true);
	assert(e9s.cyc.refusal == E9810_REF_NONE);
	thaw(0, 0);
	check_thaw_logged();
	assert(outcome() == E9810_OUT_ABORTED);
	scenarios++;

	/* our syscore suspend refused (no syscore resume), or no syscore: logged */
	reset();
	cycle(1, false);
	thaw(0, 0);
	check_thaw_logged();
	assert(!mock.ll_calls);
	scenarios++;

	/* Sol R1-3: a CPU that never reached STARTING: fault, never a sleep */
	reset();
	cycle(0, true);
	thaw(5, 1);
	assert(count("thaw: cpu5 NOT online: STARTING not reached; status=0 INFORM=0") == 1);
	assert(count("thaw: done, 7 of 8 CPUs online: INCOMPLETE (missing 0x20): fault cpu-not-back, no further deep sleep this boot") == 1);
	assert(nthaw() == 2 && !has("CPU_ON next") && !has("CPU_ON returned"));
	assert(e9s.cyc.slept && e9s.cyc.cpus_missing == 0x20);
	assert(mock.faults == BIT(E9810_FAULT_THAW));
	assert(outcome() == E9810_OUT_THAW_FAULT);
	scenarios++;

	/* CPU_ON rejected by EL3 for every CPU: all missing, fault */
	reset();
	mock.psci_error = -EOPNOTSUPP;
	cycle(0, true);
	mock.cpu_on_error = -EINVAL;
	{
		unsigned int cpu;

		for (cpu = 1; cpu < NCPU; cpu++) {
			e9s_cpu_prepare_up(cpu);
			assert(cpu_psci_cpu_boot(cpu) == -EINVAL);
		}
	}
	e9s_wake();
	assert(e9s.cyc.cpus_missing == 0xfe && outcome() == E9810_OUT_THAW_FAULT);
	assert(count("CPU_ON returned -22") == NCPU - 1);
	assert(count("thaw: done, 1 of 8 CPUs online: INCOMPLETE (missing 0xfe)") == 1);
	scenarios++;

	/* no bring-up reached a CPU's BP prepare: still reported, fault */
	reset();
	cycle(0, true);
	thaw(3, 4);
	assert(count("thaw: cpu3 NOT online: no bring-up reached its CPU_ON prepare; status=0 INFORM=0") == 1);
	assert(e9s.cyc.cpus_missing == 0x08 && outcome() == E9810_OUT_THAW_FAULT);
	scenarios++;

	/* STARTING ran (recorded, not printed) but no online: reported */
	reset();
	mock.psci_error = -EOPNOTSUPP;
	cycle(0, true);
	thaw(2, 2);
	assert(count("thaw: cpu2 NOT online: STARTING CAL ret 0 (returned +") == 1);
	assert(!has("thaw: cpu2 online"));
	assert(count("thaw: done, 7 of 8 CPUs online: INCOMPLETE (missing 0x4)") == 1);
	assert(outcome() == E9810_OUT_THAW_FAULT);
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
	mock.online_at_prepare = 0x01;
	cycle(0, true);
	e9s_wake();
	check_thaw_silent();
	assert(!e9s.cyc.cpus_missing && outcome() == E9810_OUT_SLEPT);
	scenarios++;

	/* a failing CPU_ON: printed by psci.c only during a logged thaw */
	reset();
	mock.wrong_hint = true;
	mock.cpu_on_error = -EINVAL;
	cycle(-EBUSY, true);
	e9s_cpu_prepare_up(3);
	assert(cpu_psci_cpu_boot(3) == -EINVAL);
	assert(has("CPU3 CPU_ON call") && calls_line);
	assert(has("CPU3 CPU_ON returned -22") && has("failed to boot CPU3 (-22)"));
	assert(first("CPU3 CPU_ON call") < first("CPU3 CPU_ON returned"));
	reset();
	mock.cpu_on_error = -EINVAL;
	assert(cpu_psci_cpu_boot(3) == -EINVAL);
	assert(!has("CPU_ON returned") && !has("CPU_ON call") && !calls_line);
	assert(has("failed to boot CPU3 (-22)"));
	scenarios++;

	printf("e9810-sleep-undo-test: %u thaw-log scenarios passed\n", scenarios);
}

/*
 * wakeclr-a fix2 (sleep-1.md 24.8): WAKEUP_STAT/STAT2 are cleared at
 * .prepare_late, before the CAL arming (pmu_wr() checks it is the only
 * writer), with or without the lines; .enter reads them right before the
 * call and writes nothing.
 */
static void wake_clear_cycle(u32 stat, u32 stat2, int mode, u32 live0,
			     u32 live1, const char *want_clear,
			     const char *want_before)
{
	unsigned int writes;

	reset();
	e9s_ll = 1;
	e9s_wclr_ll = 1;
	mock.stat = stat;
	mock.stat2 = stat2;
	mock.ws_mode = mode;
	mock.live[0] = live0;
	mock.live[1] = live1;
	mock.pend1 = 0x20;
	prepare_late();
	writes = mock.ws_writes;
	cycle(0, true);
	assert(e9s.cyc.slept && mock.psci_calls == 1);
	assert(mock.ws_writes == writes);
	e9s_notes_flush();
	assert(count(want_clear) == 1 && count("deep: wake status clear") == 1);
	assert(count(want_before) == 1);
	assert(first("deep: wake status clear:") < first("deep: CPU_SUSPEND"));
}

static void test_wake_clear(void)
{
	unsigned int scenarios = 0;

	/* nothing set: no write */
	wake_clear_cycle(0, 0, WS_RW, 0, 0,
			 "deep: wake status clear: 0/0, write 0 -> 0/0, write back -> 0/0\n",
			 "; WAKEUP_STAT=0/0 (clean) EINT_PEND=0 0x20 0 0\n");
	assert(!mock.ws_writes);
	scenarios++;

	/* r22's state, a register that clears on a write of 0: one write each */
	wake_clear_cycle(0x80000000, 0x8, WS_RW, 0, 0,
			 "deep: wake status clear: 0x80000000/0x8, write 0 -> 0/0, write back -> 0/0\n",
			 "; WAKEUP_STAT=0/0 (cleared: stale latch) EINT_PEND=0 0x20 0 0\n");
	assert(mock.ws_writes == 2 && !mock.stat && !mock.stat2);
	scenarios++;

	/* write-1-to-clear: the write back clears */
	wake_clear_cycle(0x80000000, 0x8, WS_W1C, 0, 0,
			 "deep: wake status clear: 0x80000000/0x8, write 0 -> 0x80000000/0x8, write back -> 0/0\n",
			 "; WAKEUP_STAT=0/0 (cleared: stale latch) ");
	assert(mock.ws_writes == 4 && !mock.stat && !mock.stat2);
	scenarios++;

	/* a live STAT2 bit 3: cleared, set again before the call */
	wake_clear_cycle(0x80000000, 0x8, WS_RW, 0, 0x8,
			 "deep: wake status clear: 0x80000000/0x8, write 0 -> 0/0, write back -> 0/0\n",
			 "; WAKEUP_STAT=0/0x8 (set again: live source) ");
	scenarios++;

	/* the same with write-1-to-clear */
	wake_clear_cycle(0x80000000, 0x8, WS_W1C, 0x80000000, 0x8,
			 "deep: wake status clear: 0x80000000/0x8, write 0 -> 0x80000000/0x8, write back -> 0/0\n",
			 "; WAKEUP_STAT=0x80000000/0x8 (set again: live source) ");
	scenarios++;

	/* nothing clears it */
	wake_clear_cycle(0x80000000, 0x8, WS_RO, 0, 0,
			 "deep: wake status clear: 0x80000000/0x8, write 0 -> 0x80000000/0x8, write back -> 0x80000000/0x8\n",
			 "; WAKEUP_STAT=0x80000000/0x8 (not cleared: read-only or held) ");
	assert(mock.ws_writes == 4);
	scenarios++;

	/* clean at the clear, an EINT latched after it: kept for the call */
	wake_clear_cycle(0, 0, WS_RW, 0x1, 0,
			 "deep: wake status clear: 0/0, write 0 -> 0/0, write back -> 0/0\n",
			 "; WAKEUP_STAT=0x1/0 (new bits: an event since the clear) ");
	assert(!mock.ws_writes && mock.stat == 0x1);
	scenarios++;

	/* both log limits spent: still cleared, no line */
	reset();
	mock.stat = 0x80000000;
	mock.stat2 = 0x8;
	prepare_late();
	cycle(0, true);
	assert(e9s.cyc.slept && !e9s.cyc.ll && mock.ws_writes == 2);
	assert(!mock.stat && !mock.stat2 && mock.ll_calls == 2);
	assert(e9s.cyc.ws_pre[1] == 0x8 && !e9s.cyc.ws_late[1]);
	e9s_notes_flush();
	assert(!count("deep: wake status clear") && !count("deep: before the entry"));
	scenarios++;

	/* not a deep cycle (s2idle): no write, no line */
	reset();
	e9s.cyc.deep = false;
	e9s_wclr_ll = 1;
	mock.stat = 0x80000000;
	mock.stat2 = 0x8;
	prepare_late();
	assert(!mock.ws_writes && !nlines && !mock.ll_calls && mock.stat2 == 0x8);
	scenarios++;

	/*
	 * Sol R1: a power key press after the clear, CPU interrupts still on:
	 * its EINT latches (WAKEUP_STAT bit 0) and its wake-armed IRQ calls
	 * pm_system_irq_wakeup(), so the core's final check after syscore
	 * suspend aborts: no CAL arming, no call, and the latch is not erased.
	 */
	reset();
	mock.stat = 0x80000000;
	mock.stat2 = 0x8;
	prepare_late();
	assert(mock.ws_writes == 2 && !mock.stat && !mock.stat2);
	mock.stat |= 0x1;
	mock.wake_at = mock.wake_checks + 1;
	core_after_syscore(false, false);
	assert(!e9s.cyc.enter_called && e9s.cyc.core_step == E9810_CORE_WAKEUP);
	assert(outcome() == E9810_OUT_ABORTED && !mock.enters && !mock.psci_calls);
	assert(mock.ws_writes == 2 && mock.stat == 0x1);
	scenarios++;

	/* the same press seen by .enter's last check: cancelled, not erased */
	reset();
	prepare_late();
	mock.stat |= 0x1;
	mock.wake_at = mock.wake_checks + 2;
	assert(enter_irqoff() == -EBUSY);
	resume_irqoff();
	check_disarm();
	assert(!mock.ws_writes && !mock.psci_calls && mock.stat == 0x1);
	scenarios++;

	printf("e9810-sleep-undo-test: %u wake status clear scenarios passed\n",
	       scenarios);
}

/*
 * wakewin-a (sleep-1.md 25): the window from the clear at .prepare_late to
 * the call. The suspend core's steps between them that this test does not
 * run are recorded as the driver's hooks record them: a CPU-down point per
 * non-boot CPU (e9s_cpu_dead()) and the first syscore suspend.
 */
static void window_to_syscore(unsigned int raise_cpu, u32 s0, u32 s1)
{
	unsigned int cpu;

	prepare_late();
	for (cpu = 1; cpu < NCPU; cpu++) {
		if (cpu == raise_cpu) {
			mock.stat |= s0;
			mock.stat2 |= s1;
		}
		e9s_win_rec(E9810_WIN_CPU, cpu);
	}
	e9s_win_rec(E9810_WIN_SYSCORE, 0);
}

static const char *win_line(void)
{
	unsigned int i = first("deep: wake status window");

	assert(i < nlines && count("deep: wake status window") == 1);
	return lines[i];
}

static void test_window(void)
{
	unsigned int scenarios = 0;

	/* r23 try 1: clean at the clear, both bits set by the call (here cpu3) */
	reset();
	e9s_win_ll = 1;
	mock.gpq0_con = 0x2222;
	mock.gpq0_dat = 0xd;
	mock.gpa2_dat = 0x8;
	window_to_syscore(3, 0x80000000, 0x8);
	cycle(0, true);
	assert(e9s.cyc.slept && e9s.cyc.win.n == 18 && !e9s.cyc.win_on);
	/* syscore resume's mask rewrite is after the window: not recorded */
	assert(mock.mask_writes == 2);
	e9s_wake();
	/* after the thaw report */
	assert(first("thaw: done") < first("deep: wake status window"));
	assert(!strcmp(win_line(),
		       "deep: wake status window (18 points): clear 0/0, cpu3 0x80000000/0x8, call 0x80000000/0x8; at the call gpq0 CON 0x2222 DAT 0xd, gpa2 DAT 0x8\n"));
	{
		static const unsigned char order[18] = {
			E9810_WIN_CLEAR, E9810_WIN_CPU, E9810_WIN_CPU, E9810_WIN_CPU,
			E9810_WIN_CPU, E9810_WIN_CPU, E9810_WIN_CPU, E9810_WIN_CPU,
			E9810_WIN_SYSCORE, E9810_WIN_ENTER, E9810_WIN_PADS,
			E9810_WIN_MASK, E9810_WIN_MASK, E9810_WIN_MASK, E9810_WIN_MASK,
			E9810_WIN_IDLE, E9810_WIN_CAL, E9810_WIN_CALL,
		};
		unsigned int i;

		for (i = 0; i < 18; i++)
			assert(e9s.cyc.win.pt[i] == order[i]);
		assert(e9s.cyc.win.arg[11] == 0x610 && e9s.cyc.win.arg[14] == 0x644);
		assert(e9s.cyc.win.st[17][1] == e9s.cyc.ws_late[1]);
	}
	/* a CPU going down after the cycle (user hotplug) is not recorded */
	e9s_win_rec(E9810_WIN_CPU, 5);
	assert(e9s.cyc.win.n == 18);
	scenarios++;

	/* r23 try 2's shape: a stale latch cleared, set again at one mask write */
	reset();
	e9s_win_ll = 1;
	mock.stat = 0x80000000;
	mock.stat2 = 0x8;
	mock.raise_off = 0x644;
	mock.raise_stat = 0x80000000;
	mock.raise_stat2 = 0x8;
	window_to_syscore(0, 0, 0);
	cycle(0, true);
	e9s_wake();
	assert(!strcmp(win_line(),
		       "deep: wake status window (18 points): clear 0/0, 0x644 0x80000000/0x8, call 0x80000000/0x8; at the call gpq0 CON 0 DAT 0, gpa2 DAT 0\n"));
	scenarios++;

	/* a bit that comes and goes: every change is named */
	reset();
	e9s_win_ll = 1;
	window_to_syscore(2, 0, 0x8);
	mock.stat2 = 0;
	mock.raise_off = 0x618;
	mock.raise_stat2 = 0x10;
	cycle(0, true);
	e9s_wake();
	assert(!strcmp(win_line(),
		       "deep: wake status window (18 points): clear 0/0, cpu2 0/0x8, enter 0/0, 0x618 0/0x10, call 0/0x10; at the call gpq0 CON 0 DAT 0, gpa2 DAT 0\n"));
	scenarios++;

	/* aborted at the core's final check: no .enter, no call */
	reset();
	e9s_win_ll = 1;
	window_to_syscore(0, 0, 0);
	mock.wake_at = mock.wake_checks + 1;
	core_after_syscore(false, false);
	assert(!e9s.cyc.enter_called && !e9s.cyc.win_on);
	e9s_wake();
	assert(!strcmp(win_line(),
		       "deep: wake status window (9 points): clear 0/0, syscore 0/0; no firmware call\n"));
	scenarios++;

	/*
	 * the CPU freeze failed after one CPU went down: no syscore, so .wake
	 * closes the window; a later hotplug is not recorded
	 */
	reset();
	e9s_win_ll = 1;
	prepare_late();
	e9s_win_rec(E9810_WIN_CPU, 1);
	e9s_wake();
	assert(!strcmp(win_line(),
		       "deep: wake status window (2 points): clear 0/0, cpu1 0/0; no firmware call\n"));
	assert(!e9s.cyc.win_on);
	e9s_win_rec(E9810_WIN_CPU, 2);
	assert(e9s.cyc.win.n == 2);
	scenarios++;

	/* the log limit spent: recorded, no line, the window closed */
	reset();
	window_to_syscore(0, 0, 0);
	cycle(0, true);
	e9s_wake();
	assert(!has("deep: wake status window") && e9s.cyc.win.n == 18 &&
	       !e9s.cyc.win_on && mock.ll_calls == 3);
	scenarios++;

	/* s2idle: no window, no limit spent */
	reset();
	e9s.cyc.deep = false;
	e9s_win_ll = 1;
	prepare_late();
	e9s_win_rec(E9810_WIN_CPU, 1);
	e9s_wake();
	assert(!e9s.cyc.win.n && !e9s.cyc.win_on && !mock.ll_calls && !nlines);
	scenarios++;

	printf("e9810-sleep-undo-test: %u wake status window scenarios passed\n",
	       scenarios);
}

static void wake_trial(void)
{
	mock.in_wake = true;
	e9s_wake();
	mock.in_wake = false;
}

static const char trial_on[] =
	"exynos9810-sleep: TRIAL ONLY (samsung,trial-sleep-plan): deep retry: WAKEUP_MASK4 0x644 0 -> 0x18 for this cycle (WAKEUP_STAT2 bits 0x18 = SPI 422, the BT UART), write 0, read back 0x18; 0 is written back at .wake\n";
static const char trial_off[] =
	"exynos9810-sleep: TRIAL ONLY (samsung,trial-sleep-plan): WAKEUP_MASK4 0x644 back to the saved 0, write 0, read back 0\n";

/*
 * wakewin-a TRIAL ONLY (sleep-1.md 25): on a plan's deep retry the SPI 422
 * bits of WAKEUP_MASK4 are set before the clear, armed with the masks, and
 * the DT value is back after the cycle, whichever way it ends.
 */
static void test_trial_mask(void)
{
	static const u32 k49[6] = { 100, 98, 35, 422, 422, 108 };
	unsigned int scenarios = 0, i;

	for (i = 0; i < 32; i++)
		e9s.wakeup2_irqno[i] = i < 6 ? k49[i] : 0;

	/* the retry: masked before the clear and at the arming, back after */
	reset();
	mock.deep_retry = true;
	mock.stat2 = 0x8;
	prepare_late();
	assert(mock.m644 == 0x18 && e9s.cyc.trial_m644 == 0x18);
	assert(mock.m644_writes == 1 && mock.ws_writes == 1 && !mock.stat2);
	assert(count(trial_on) == 1 && first(trial_on) < first("deep: wake status clear"));
	cycle(0, true);
	assert(e9s.cyc.slept && mock.m644_at_arm == 0x18);
	assert(!mock.m644 && e9s.cyc.trial_m644 == 0x18);	/* syscore resume */
	wake_trial();
	assert(!mock.m644 && !e9s.cyc.trial_m644 && mock.m644_writes == 2);
	assert(count(trial_off) == 1);
	scenarios++;

	/* aborted before syscore suspend (the CPU freeze): .wake restores */
	reset();
	mock.deep_retry = true;
	prepare_late();
	assert(mock.m644 == 0x18);
	wake_trial();
	assert(!mock.m644 && !e9s.cyc.trial_m644 && count(trial_off) == 1);
	scenarios++;

	/* not the retry: nothing written, nothing printed */
	reset();
	e9s_wclr_ll = 1;
	prepare_late();
	cycle(0, true);
	assert(!mock.m644_at_arm);
	wake_trial();
	assert(!mock.m644_writes && !has("TRIAL ONLY"));
	scenarios++;

	/* s2idle on a deep retry step cannot happen, and would mask nothing */
	reset();
	mock.deep_retry = true;
	e9s.cyc.deep = false;
	prepare_late();
	wake_trial();
	assert(!mock.m644_writes && !has("TRIAL ONLY"));
	scenarios++;

	/* no WAKEUP_STAT2 table: not masked, said so, nothing to restore */
	reset();
	memset(e9s.wakeup2_irqno, 0, sizeof(e9s.wakeup2_irqno));
	mock.deep_retry = true;
	prepare_late();
	cycle(0, true);
	wake_trial();
	assert(!mock.m644_writes && !e9s.cyc.trial_m644);
	assert(count("deep retry: SPI 422 NOT masked (WAKEUP_STAT2 bits 0, WAKEUP_MASK4 listed)\n") == 1);
	scenarios++;
	for (i = 0; i < 32; i++)
		e9s.wakeup2_irqno[i] = i < 6 ? k49[i] : 0;

	/*
	 * fix2 (Sol R1-3): the register holds another value than the DT's
	 * (the boot one, try 1 ended before the CAL arming). An abort before
	 * the arming, then a full cycle: the saved value comes back both times.
	 */
	reset();
	mock.deep_retry = true;
	mock.m644 = 0x100;
	prepare_late();
	assert(mock.m644 == 0x18 && e9s.cyc.trial_m644_was == 0x100);
	wake_trial();
	assert(mock.m644 == 0x100 && !e9s.cyc.trial_m644 && mock.m644_writes == 2);
	assert(count("WAKEUP_MASK4 0x644 0x100 -> 0x18 for this cycle (WAKEUP_STAT2 bits 0x18 = SPI 422, the BT UART), write 0, read back 0x18; 0x100 is written back at .wake\n") == 1);
	assert(count("WAKEUP_MASK4 0x644 back to the saved 0x100, write 0, read back 0x100\n") == 1);
	assert(!has("MISMATCH"));
	scenarios++;
	reset();
	mock.deep_retry = true;
	mock.m644 = 0x100;
	prepare_late();
	cycle(0, true);
	assert(e9s.cyc.slept && mock.m644_at_arm == 0x18 && !mock.m644);
	wake_trial();
	assert(mock.m644 == 0x100 && !e9s.cyc.trial_m644);
	assert(count("back to the saved 0x100, write 0, read back 0x100\n") == 1);
	scenarios++;

	/* fix2: a failed write, both ways: MISMATCH, one line each, still undone */
	reset();
	mock.deep_retry = true;
	mock.m644_ret = -EIO;
	prepare_late();
	assert(!mock.m644 && e9s.cyc.trial_m644 == 0x18);
	assert(count("-> 0x18 for this cycle (WAKEUP_STAT2 bits 0x18 = SPI 422, the BT UART), write -5, read back 0 MISMATCH; 0 is written back at .wake\n") == 1);
	wake_trial();
	assert(!e9s.cyc.trial_m644 && mock.m644_writes == 2);
	assert(count("WAKEUP_MASK4 0x644 back to the saved 0, write -5, read back 0 MISMATCH\n") == 1);
	assert(count("MISMATCH") == 2);
	scenarios++;

	/* fix2: the write returns 0 but a bit does not read back as written */
	reset();
	mock.deep_retry = true;
	mock.m644_stuck = 0x1;
	prepare_late();
	assert(count("WAKEUP_MASK4 0x644 0x1 -> 0x18 for this cycle (WAKEUP_STAT2 bits 0x18 = SPI 422, the BT UART), write 0, read back 0x19 MISMATCH; 0x1 is written back at .wake\n") == 1);
	wake_trial();
	assert(count("back to the saved 0x1, write 0, read back 0x1\n") == 1);
	assert(count("MISMATCH") == 1);
	scenarios++;

	printf("e9810-sleep-undo-test: %u trial mask scenarios passed\n", scenarios);
}

/* Sol R1-5: the note buffer keeps order and says what it dropped. */
static void test_notes(void)
{
	unsigned int i;

	reset();
	for (i = 0; i < 17; i++)
		e9s_note(i & 1, "note %u\n", i);
	assert(!nlines);
	e9s_notes_flush();
	assert(nlines == 17 && !strcmp(lines[0], "note 0\n"));
	assert(!strcmp(lines[15], "note 15\n"));
	assert(!strcmp(lines[16], "1 more lines of this cycle dropped\n"));
	e9s_notes_flush();
	assert(nlines == 17);
	printf("e9810-sleep-undo-test: note buffer passed\n");
}

/*
 * wake31-a fix3 (sleep-1.md 23.8, Sol R2-3): the WAKEUP_STAT2 bits without
 * a Linux IRQ make one note (the status and the mask), not one note per
 * bit, so 32 set bits cannot fill the 16-entry buffer.
 */
static void test_report_wakeup(void)
{
	static const u32 k49[6] = { 100, 98, 35, 422, 422, 108 };
	struct e9s_cycle c = { 0 };
	unsigned int i;

	reset();
	for (i = 0; i < 6; i++)
		e9s.wakeup2_irqno[i] = k49[i];
	e9s.gic_domain = &e9s;
	nwake_irqs = nabnormal = 0;
	c.wakeup_stat2 = 0xffffffff;
	real_report_wakeup(&c);
	assert(nwake_irqs == 2 && wake_irqs[0] == 80 && wake_irqs[1] == 80 && !nabnormal);
	assert(e9s_notes.n == 1 && !e9s_notes.dropped);
	e9s_notes_flush();
	assert(nlines == 1 &&
	       !strcmp(lines[0], "wakeup: WAKEUP_STAT2 0xffffffff: bits 0xffffffe7 have no Linux IRQ\n"));

	/* no table (a bad property): every bit raw, and the abnormal reason */
	reset();
	memset(e9s.wakeup2_irqno, 0, sizeof(e9s.wakeup2_irqno));
	nwake_irqs = nabnormal = 0;
	c.wakeup_stat2 = 0x8;
	real_report_wakeup(&c);
	assert(!nwake_irqs && nabnormal == 1 && e9s_notes.n == 1);
	e9s_notes_flush();
	assert(nlines == 1 &&
	       !strcmp(lines[0], "wakeup: WAKEUP_STAT2 0x8: bits 0x8 have no Linux IRQ\n"));

	/* WAKEUP_STAT2 clear: no STAT2 note (WAKEUP_STAT keeps its per-bit note) */
	reset();
	nwake_irqs = nabnormal = 0;
	c.wakeup_stat = 0x80000000;
	c.wakeup_stat2 = 0;
	real_report_wakeup(&c);
	e9s_notes_flush();
	assert(nlines == 1 && strstr(lines[0], "wakeup: WAKEUP_STAT bit 31 (SPI -1"));

	/* an early return logs nothing */
	reset();
	nwake_irqs = nabnormal = 0;
	c.early = true;
	c.wakeup_stat2 = 0xffffffff;
	real_report_wakeup(&c);
	assert(!e9s_notes.n && !nwake_irqs && !nabnormal);
	e9s.gic_domain = NULL;
	printf("e9810-sleep-undo-test: wakeup report passed\n");
}

/*
 * sleep-1.md 26: the crumbs of a deep cycle (trial plan only) and the CL0
 * re-arm right after the firmware return (every deep cycle with CL0 armed).
 */
static unsigned int crumb_steps(const char *want)
{
	char buf[128] = "";
	unsigned int i;
	size_t n = 0;

	for (i = 0; i < mock.ncrumbs; i++) {
		const char *p = mock.crumbs[i] + strlen("crumb: deep 7 ");
		size_t k = strcspn(p, " ");
		const char *c = strstr(mock.crumbs[i], " cnt=");
		size_t h;

		assert(!strncmp(mock.crumbs[i], "crumb: deep 7 ", 14));
		/* "crumb: deep <n> <step> cnt=<hex> <fields>" */
		assert(c == p + k);
		c += 5;
		h = strspn(c, "0123456789abcdef");
		assert(h && c[h] == ' ' && c[h + 1] != '\n');
		n += snprintf(buf + n, sizeof(buf) - n, "%s%.*s", i ? "," : "",
			      (int)k, p);
	}
	return !strcmp(buf, want);
}

static void crumb_cycle(void)
{
	e9s.plan_n = 2;
	e9s.cnt_deep_req = 7;
	mock.wdt_on = true;
	cycle(0, true);
	e9s_notes_flush();
}

static void test_crumbs(void)
{
	static const struct crownlte_wdt_proof rearmed = {
		.wtcon = 0x8121, .wtcnt0 = 0x9c3f, .wtcnt1 = 0x9c3e, .waited_us = 1220,
	};
	static const char cl0[] =
		"deep: CL0 watchdog after the firmware return and the CAL exit: WTCON ";
	unsigned int scenarios = 0, i;

	/* a real SYS_SLEEP: CL0 came back reset, re-armed after the CAL exit */
	reset();
	mock.deep_ret = 1;
	mock.wdt_found = 0x8021;
	mock.wdt_proof = rearmed;
	e9s.plan_n = 2;
	e9s.cnt_deep_req = 7;
	mock.wdt_on = true;
	cycle(0, true);
	assert(note_err(cl0) == 0);	/* an info line */
	e9s_notes_flush();
	assert(e9s.cyc.slept && e9s.cyc.wdt_back == 1);
	assert(crumb_steps("enter,smc,ret,back,pads,cal,dat,wdt,sys,done"));
	/* smc is the last crumb before the SMC, ret the first after it */
	assert(mock.psci_calls == 1);
	assert(mock.crumb_psci[0] == 0 && mock.crumb_psci[1] == 0);
	for (i = 2; i < mock.ncrumbs; i++)
		assert(mock.crumb_psci[i] == 1);
	assert(mock.deep_returns == 1 && mock.deep_return_psci == 1);
	assert(mock.exits == 1 && mock.flexpmu_reads == 1);
	assert(strstr(mock.crumbs[1], " smc cnt=") &&
	       strstr(mock.crumbs[1], "0x60c=0 0x610=d00f6e7e") &&
	       strstr(mock.crumbs[1], "wdt=80s\n"));
	/* fix2 (26.9, Sol R1-2): ret holds RAM values only, back the PMU's */
	assert(strstr(mock.crumbs[2], " ret cnt=") &&
	       strstr(mock.crumbs[2], "ret=0 psci=0 smc=1 dt=") &&
	       !strstr(mock.crumbs[2], "stat="));
	assert(strstr(mock.crumbs[3], " back cnt=") && strstr(mock.crumbs[3], " stat=") &&
	       strstr(mock.crumbs[3], " INFORM=") &&
	       strstr(mock.crumbs[3], "FLEXPMU_INFORM=2\n"));
	assert(strstr(mock.crumbs[5], " cal cnt=") && strstr(mock.crumbs[5], "exit=0 retry=0\n"));
	/* fix3 (26.10): the end of the CAL exit, no AP RTC armed */
	assert(strstr(mock.crumbs[6], " dat cnt=") && strstr(mock.crumbs[6], " left=0 aprtc=skip\n"));
	assert(!mock.dat_retries);
	assert(strstr(mock.crumbs[7], "deep_return=1 found=8021 wtcon=8121 cnt=9c3f->9c3e/1220us pmu=0/0\n"));
	assert(count("deep: CL0 watchdog after the firmware return and the CAL exit: WTCON 0x8021, lost in SYS_SLEEP, re-armed with the suspend's setup (faults 0: WTCON 0x8121 WTCNT 0x9c3f -> 0x9c3e in 1220 us, PMU 0/0)\n") == 1);
	scenarios++;

	/* an early return: the counter proven running, nothing written, no line */
	reset();
	mock.psci_error = -95;
	mock.wdt_proof = rearmed;
	crumb_cycle();
	assert(e9s.cyc.early && !e9s.cyc.slept && e9s.cyc.wdt_back == 0);
	assert(crumb_steps("enter,smc,ret,back,pads,cal,dat,wdt,sys,done"));
	assert(strstr(mock.crumbs[2], "ret=-95 psci=-95 smc=1"));
	assert(strstr(mock.crumbs[5], "earlywakeup=0 retry=0\n"));
	assert(strstr(mock.crumbs[6], " left=0 aprtc=skip\n"));
	assert(strstr(mock.crumbs[7], "deep_return=0 found=0 wtcon=8121"));
	assert(mock.earlywakes == 1 && mock.deep_returns == 1 && !has(cl0));
	scenarios++;

	/* the recovery owns CL0 (or no reload allowed): an error note */
	reset();
	mock.deep_ret = -EBUSY;
	mock.wdt_found = 0;
	crumb_cycle();
	assert(count("deep: CL0 watchdog after the firmware return and the CAL exit: WTCON 0, not re-armed here (the sleep watch's recovery owns it, or no reload allowed) (faults 0: WTCON 0 WTCNT 0 -> 0 in 0 us, PMU 0/0)\n") == 1);
	scenarios++;

	/* fix2 (Sol R1-4): re-armed, the proof still fails: an error note */
	reset();
	mock.deep_ret = -EIO;
	mock.wdt_found = 0x8021;
	mock.wdt_proof = rearmed;
	mock.wdt_proof.faults = 0x20;
	mock.wdt_proof.wtcnt1 = 0x9c3f;
	mock.wdt_proof.waited_us = 50000;
	e9s.plan_n = 2;
	e9s.cnt_deep_req = 7;
	mock.wdt_on = true;
	cycle(0, true);
	assert(note_err(cl0) == 1);	/* an error line */
	e9s_notes_flush();
	assert(e9s.cyc.wdt_back == -EIO);
	assert(strstr(mock.crumbs[7], "deep_return=-5 found=8021 wtcon=8121 cnt=9c3f->9c3f/50000us pmu=0/0\n"));
	assert(count("deep: CL0 watchdog after the firmware return and the CAL exit: WTCON 0x8021, re-armed but NOT proven counting with its reset routed (faults 0x20: WTCON 0x8121 WTCNT 0x9c3f -> 0x9c3f in 50000 us, PMU 0/0)\n") == 1);
	scenarios++;

	/* fix2 (Sol R1-1): a failed CAL exit; CL0 is still re-armed after it */
	reset();
	mock.exit_error = -110;
	mock.deep_ret = 1;
	crumb_cycle();
	assert(crumb_steps("enter,smc,ret,back,pads,cal,dat,wdt,sys,done"));
	assert(strstr(mock.crumbs[5], "exit=-110 retry=0\n") && mock.deep_returns == 1);
	assert(strstr(mock.crumbs[6], " dat cnt=") && strstr(mock.crumbs[6], " left=0 aprtc=skip\n"));
	assert(mock.faults & BIT(E9810_FAULT_CAL_EXIT));
	scenarios++;

	/*
	 * fix3 (Sol R2-3, 26.10): the DAT retry runs with cal the last crumb
	 * (cal says how many banks it rewrites), dat after it says how many
	 * are left: a last cal is the retry, a last dat the CL0 re-arm
	 */
	reset();
	mock.deep_ret = 1;
	mock.pad_rest.dat_mismatch = 2;
	mock.pad_late.banks[E9810_PADS_PERIC0] = 1;
	mock.pad_late.dat_mismatch = 1;
	crumb_cycle();
	assert(mock.dat_retries == 1 && mock.crumbs_at_retry == 6);
	assert(crumb_steps("enter,smc,ret,back,pads,cal,dat,wdt,sys,done"));
	assert(strstr(mock.crumbs[5], " cal cnt=") && strstr(mock.crumbs[5], " exit=0 retry=2\n"));
	assert(strstr(mock.crumbs[6], " dat cnt=") && strstr(mock.crumbs[6], " left=1 aprtc=skip\n"));
	assert(mock.crumbs_at_deep_return == 7);	/* CL0 after dat */
	scenarios++;
	/* all taken by the retry */
	reset();
	mock.deep_ret = 1;
	mock.pad_rest.dat_mismatch = 2;
	mock.pad_late.banks[E9810_PADS_PERIC0] = 2;
	crumb_cycle();
	assert(mock.dat_retries == 1 && mock.crumbs_at_retry == 6);
	assert(strstr(mock.crumbs[5], " exit=0 retry=2\n") && strstr(mock.crumbs[6], " left=0 aprtc=skip\n"));
	scenarios++;
	/* an incomplete restore: no retry (the restart at .wake), retry=0 */
	reset();
	e9s.plan_n = 2;
	e9s.cnt_deep_req = 7;
	mock.pads_restore_override = true;
	mock.pads_restore_ret = 16;
	mock.pad_rest.dat_mismatch = 2;
	assert(enter_irqoff() == 0);
	resume_irqoff();
	assert(mock.faults == BIT(E9810_FAULT_PADS) && !mock.dat_retries);
	assert(crumb_steps("enter,smc,ret,back,pads,cal,dat,sys,done"));
	assert(strstr(mock.crumbs[4], " ok=0\n") && strstr(mock.crumbs[5], " exit=0 retry=0\n"));
	assert(strstr(mock.crumbs[6], " left=0 aprtc=skip\n"));
	scenarios++;

	/* CL0 not armed at .enter: no re-arm, no wdt crumb */
	reset();
	e9s.plan_n = 2;
	e9s.cnt_deep_req = 7;
	cycle(0, true);
	assert(!mock.deep_returns && e9s.cyc.wdt_back == -EPERM);
	assert(crumb_steps("enter,smc,ret,back,pads,cal,dat,sys,done"));
	scenarios++;

	/*
	 * no plan (every daily DT): no crumb, no back crumb register read
	 * (fix2, Sol R1-2); the CAL exit and then the re-arm still run
	 */
	reset();
	mock.wdt_on = true;
	mock.deep_ret = 1;
	cycle(0, true);
	assert(!mock.ncrumbs && mock.deep_returns == 1 && e9s.cyc.wdt_back == 1);
	assert(!mock.flexpmu_reads && mock.exits == 1);
	scenarios++;

	/* the plan's last step done: no crumb either */
	reset();
	mock.plan_done = true;
	crumb_cycle();
	assert(!mock.ncrumbs && !mock.flexpmu_reads);
	scenarios++;

	/* refused before the SMC: the enter crumb only, no re-arm */
	reset();
	e9s.cyc.syscore_ready = false;
	e9s.plan_n = 2;
	e9s.cnt_deep_req = 7;
	mock.wdt_on = true;
	mock.online = 1;
	assert(enter_irqoff() == -EBUSY);
	assert(crumb_steps("enter") && !mock.deep_returns && !mock.psci_calls);
	assert(!e9s.aprtc_apb_off);
	scenarios++;

	/* no firmware call: ret says smc=0; no CAL exit, no re-arm */
	reset();
	mock.no_finisher = true;
	e9s.plan_n = 2;
	e9s.cnt_deep_req = 7;
	mock.wdt_on = true;
	cycle(-EBUSY, true);
	e9s_notes_flush();
	assert(!e9s.cyc.smc && !mock.deep_returns && !mock.exits && !mock.earlywakes);
	assert(crumb_steps("enter,smc,ret,back"));
	assert(strstr(mock.crumbs[2], "ret=-95 psci=0 smc=0 dt="));
	assert(!e9s.aprtc_apb_off);
	scenarios++;

	/* no pstore console: the cycle is the same */
	reset();
	mock.no_pstore = true;
	mock.deep_ret = 1;
	crumb_cycle();
	assert(e9s.cyc.slept && !mock.ncrumbs && mock.deep_returns == 1);
	scenarios++;

	/* a line longer than the buffer still ends with its newline */
	reset();
	e9s.plan_n = 2;
	e9s.cnt_deep_req = 7;
	{
		char big[400];

		memset(big, 'x', sizeof(big) - 1);
		big[sizeof(big) - 1] = 0;
		e9s_crumb("long", "%s\n", big);
		e9s_crumb("short", "%s", "no newline given");
	}
	assert(mock.ncrumbs == 2 && strlen(mock.crumbs[0]) == 191);
	assert(!strcmp(mock.crumbs[1] + strlen(mock.crumbs[1]) - 17,
		       "no newline given\n"));
	scenarios++;

	printf("e9810-sleep-undo-test: %u crumb scenarios passed\n", scenarios);
}

/* ---- sleep-1.md 26.8 TRIAL ONLY: the AP RTC alarm as a second wake ------ */

#define TRIAL "exynos9810-sleep: TRIAL ONLY (samsung,trial-sleep-plan): "
#define M610_DT (WAKE_MASK & ~E9S_WMASK_610_RO)		/* 0xd00f6e7e */
#define M610_RTC ((WAKE_MASK & ~2U) & ~E9S_WMASK_610_RO)	/* 0xd00f6e7c */

static const char rtc_armed[] =
	TRIAL "deep cycle: AP RTC alarm (rtc@141e0000, SPI 31, WAKEUP_STAT bit 1) armed: BCDSEC 0x50 + 20 s -> ALMSEC 0x10, RTCALM 0x41, read back (RTCCON 0x140 INTP 0); 19-20 s from now, 4200 ms or more after the PMIC RTC alarm; 0x610 0xd00f6e7e -> 0xd00f7e7c (bit 1 unmasked) for this cycle, write 0, read back 0xd00f6e7c; taken back after the CAL exit, 0xd00f6e7e written back at .wake\n";
static const char rtc_610_back[] =
	TRIAL "0x610 back to the saved 0xd00f6e7e, write 0, read back 0xd00f6e7e\n";

/* a trial plan's deep step, the AP RTC mapped, 14.8 s to the PMIC alarm */
static void rtc_setup(void)
{
	reset();
	e9s.aprtc = 0x141e0000;
	e9s.plan_n = 2;
	e9s.cnt_deep_req = 7;
	e9s_wclr_ll = 1;
	mock.deep_step = true;
	mock.left_ns = 14800000000LL;
	mock.rtccon = 0x140;
	mock.bcdsec = 0x50;
	mock.tick = 0x1000;
	mock.wmask = M610_DT;
	mock.wdt_on = true;
	mock.deep_ret = 1;
	mock.wdt_found = 0x8021;
}

static void rtc_wake(void)
{
	mock.online = 0xff;
	wake_trial();
}

/* the alarm is off, its bit clear, nothing owned, 0x610 as @m610 */
static void rtc_clean(u32 m610)
{
	assert(!mock.rtcalm && !(mock.intp & 2) && !e9s.aprtc_owned);
	assert(!e9s.aprtc_stuck && !e9s.cyc.aprtc_armed && !e9s.cyc.trial_m610);
	assert(mock.wmask == m610);
}

/* armed at .prepare_late, before the wake status clear */
static void rtc_arm_ok(void)
{
	prepare_late();
	assert(mock.rtcalm == 0x41 && mock.almsec == 0x10 && !mock.intp);
	assert(e9s.aprtc_owned && e9s.cyc.aprtc_armed && e9s.cyc.aprtc_s == 20);
	assert(e9s.cyc.trial_m610 == 2 && e9s.cyc.trial_m610_was == M610_DT);
	assert(mock.wmask == M610_RTC && mock.m610_writes == 1);
	assert(count(rtc_armed) == 1 && first(rtc_armed) < first("deep: wake status clear"));
	/* fix3 (26.10): RTCALM 0, INTP, ALMSEC, RTCALM 0x41 */
	assert(mock.rtc_writes == 4 && mock.almsec_writes == 1);
}

/* a real sleep of @secs on the AP RTC that leaves @stat; @fire: its alarm */
static void rtc_sleep(u32 stat, bool fire, unsigned int secs)
{
	mock.sleep_stat = stat;
	mock.sleep_fire = fire;
	mock.sleep_secs = secs;
	mock.sleep_ticks = secs * 2048;
	cycle(0, true);
	e9s_notes_flush();
	assert(e9s.cyc.slept && mock.psci_calls == 1);
	/* the CAL arming checked 0x610 with bit 1 clear, and took it */
	assert(mock.m610_at_arm_seen && mock.m610_at_arm == M610_RTC);
	assert(e9s.cyc.refusal == E9810_REF_NONE);
	/* taken back after the CAL exit: off, owned no more, the rtc crumb after cal */
	assert(!e9s.cyc.aprtc_armed && e9s.cyc.aprtc_back && e9s.cyc.aprtc_in_resume);
	assert(mock.alm_stuck || mock.intp_stuck ||
	       (!mock.rtcalm && !(mock.intp & 2) && !e9s.aprtc_owned));
	assert(crumb_steps("enter,smc,ret,back,pads,cal,dat,tick,wdt,sys,rtc,done"));
	/* syscore resume wrote the DT value; .wake the saved one */
	assert(mock.wmask == M610_DT && e9s.cyc.trial_m610 == 2);
}

static void test_aprtc(void)
{
	unsigned int scenarios = 0;
	char want[640];

	/* no plan (every daily DT): not mapped, never asked, nothing touched */
	reset();
	e9s_wclr_ll = 1;
	mock.wmask = M610_DT;
	prepare_late();
	cycle(0, true);
	rtc_wake();
	assert(!mock.rtc_reads && !mock.rtc_writes && !mock.m610_writes);
	assert(mock.m610_at_arm == M610_DT && !has("AP RTC") && !has("0x610 back"));
	scenarios++;

	/* a plan's s2idle step (or the deep step of a plan without a mapping) */
	rtc_setup();
	mock.deep_step = false;
	prepare_late();
	cycle(0, true);
	rtc_wake();
	assert(!mock.rtc_reads && !mock.rtc_writes && !mock.m610_writes);
	assert(!has("AP RTC"));
	scenarios++;
	rtc_setup();
	e9s.cyc.deep = false;
	prepare_late();
	rtc_wake();
	assert(!mock.rtc_reads && !mock.m610_writes && !has("AP RTC"));
	scenarios++;
	rtc_setup();
	e9s.aprtc = 0;
	prepare_late();
	assert(!mock.rtc_reads && !mock.m610_writes);
	assert(count(TRIAL "deep cycle: AP RTC alarm NOT armed (the block is not mapped; +20 s, RTCCON 0 RTCALM 0 INTP 0 BCDSEC 0): the PMIC RTC (EINT) is the only timed wake\n") == 1);
	cycle(0, true);
	rtc_wake();
	assert(mock.m610_at_arm == M610_DT && mock.wmask == M610_DT);
	scenarios++;

	/* a real sleep woken by the PMIC RTC (EINT): the AP RTC never fired */
	rtc_setup();
	rtc_arm_ok();
	rtc_sleep(0x1, false, 15);
	assert(strstr(mock.crumbs[10], " rtc cnt=") &&
	       strstr(mock.crumbs[10], "INTP=0 sec=50->5 alm=10 tick=+7800 off=0\n"));
	/* fix3 (26.10): the same ticks, read at the end of the CAL exit */
	assert(strstr(mock.crumbs[6], " dat cnt=") &&
	       strstr(mock.crumbs[6], " left=0 aprtc=read\n"));
	/* fix4 (26.11): the read after `dat`, its ticks and TICCKSEL in `tick`, then CL0 */
	assert(mock.crumbs_at_tick == 7 && mock.crumbs_at_deep_return == 8);
	assert(strstr(mock.crumbs[7], " tick cnt=") &&
	       strstr(mock.crumbs[7], " aprtc=+7800 ticcksel=4\n"));
	rtc_wake();
	assert(count(TRIAL "deep cycle: AP RTC alarm (+20 s, ALMSEC 0x10) taken back after the CAL exit: INTP 0 (not fired), BCDSEC 0x50 -> 0x5, ticks +30720 (15000 ms), WAKEUP_STAT 0x1: woken by EINT (bit 0: the PMIC RTC or a key); disarm read back clear\n") == 1);
	assert(count(rtc_610_back) == 1 && first("taken back after the CAL exit:") < first(rtc_610_back));
	rtc_clean(M610_DT);
	assert(mock.m610_writes == 2 && !has("MISMATCH"));
	scenarios++;

	/* woken by the AP RTC alone: the EINT/PMIC wake did not come */
	rtc_setup();
	rtc_arm_ok();
	rtc_sleep(0x2, true, 20);
	assert(strstr(mock.crumbs[10], "INTP=2 sec=50->10 alm=10 tick=+a000 off=0\n"));
	assert(strstr(mock.crumbs[6], " left=0 aprtc=read\n") &&
	       strstr(mock.crumbs[7], " tick cnt=") &&
	       strstr(mock.crumbs[7], " aprtc=+a000 ticcksel=4\n"));
	rtc_wake();
	assert(count("taken back after the CAL exit: INTP 0x2 (fired), BCDSEC 0x50 -> 0x10, ticks +40960 (20000 ms), WAKEUP_STAT 0x2: woken by the AP RTC alarm (bit 1): no EINT/PMIC wake; disarm read back clear\n") == 1);
	rtc_clean(M610_DT);
	scenarios++;

	/* both bits, and neither */
	rtc_setup();
	rtc_arm_ok();
	rtc_sleep(0x3, true, 20);
	rtc_wake();
	assert(count("WAKEUP_STAT 0x3: woken by EINT (bit 0) and the AP RTC (bit 1) both; disarm read back clear\n") == 1);
	rtc_clean(M610_DT);
	scenarios++;
	rtc_setup();
	rtc_arm_ok();
	rtc_sleep(0x80000000, false, 3);
	rtc_wake();
	assert(count("WAKEUP_STAT 0x80000000: woken by neither bit 0 nor bit 1; disarm read back clear\n") == 1);
	rtc_clean(M610_DT);
	scenarios++;

	/* an early return: taken back after the CAL exit, no sleep */
	rtc_setup();
	mock.psci_error = -95;
	rtc_arm_ok();
	cycle(0, true);
	e9s_notes_flush();
	assert(e9s.cyc.early && e9s.cyc.aprtc_in_resume && !mock.rtcalm);
	assert(crumb_steps("enter,smc,ret,back,pads,cal,dat,tick,wdt,sys,rtc,done"));
	assert(strstr(mock.crumbs[6], " left=0 aprtc=read\n") &&
	       strstr(mock.crumbs[7], " aprtc=+0 ticcksel=4\n"));
	rtc_wake();
	assert(count("taken back after the CAL exit: INTP 0 (not fired), BCDSEC 0x50 -> 0x50, ticks +0 (0 ms), WAKEUP_STAT 0: no sleep (no firmware call, an early return or refused); disarm read back clear\n") == 1);
	rtc_clean(M610_DT);
	scenarios++;

	/* refused in .enter before the call: taken back at .wake */
	rtc_setup();
	rtc_arm_ok();
	e9s.cyc.syscore_ready = false;
	mock.online = 1;
	assert(enter_irqoff() == -EBUSY);
	assert(e9s.cyc.aprtc_armed && mock.rtcalm == 0x41 && crumb_steps("enter"));
	rtc_wake();
	assert(count("taken back at .wake: INTP 0 (not fired), BCDSEC 0x50 -> 0x50, ticks +0 (0 ms), WAKEUP_STAT 0: no sleep") == 1);
	assert(count(rtc_610_back) == 1);
	rtc_clean(M610_DT);
	scenarios++;

	/* no firmware call (cpu_suspend() without the finisher): at .wake */
	rtc_setup();
	mock.no_finisher = true;
	rtc_arm_ok();
	cycle(-EBUSY, true);
	e9s_notes_flush();
	assert(e9s.cyc.aprtc_armed && crumb_steps("enter,smc,ret,back"));
	rtc_wake();
	assert(count("taken back at .wake:") == 1 && count(rtc_610_back) == 1);
	rtc_clean(M610_DT);
	scenarios++;

	/* aborted before syscore suspend (the CPU freeze): .wake */
	rtc_setup();
	rtc_arm_ok();
	rtc_wake();
	assert(count("taken back at .wake:") == 1 && count(rtc_610_back) == 1);
	rtc_clean(M610_DT);
	assert(!mock.enters && !mock.psci_calls);
	scenarios++;

	/* not armed: RTCALM in use, the counter held, BCDSEC not BCD */
	{
		static const struct { u32 con, alm, sec; const char *why; } no[] = {
			{ 0x140, 0x45, 0x50, "RTCALM is in use; +20 s, RTCCON 0x140 RTCALM 0x45 INTP 0 BCDSEC 0x50" },
			{ 0x140, 0x01, 0x50, "RTCALM is in use; +20 s, RTCCON 0x140 RTCALM 0x1 INTP 0 BCDSEC 0x50" },
			{ 0x148, 0, 0x50, "RTCCON CLKRST: the counter is held in reset; +20 s, RTCCON 0x148 RTCALM 0 INTP 0 BCDSEC 0x50" },
			{ 0x140, 0, 0x5a, "BCDSEC is not BCD; +20 s, RTCCON 0x140 RTCALM 0 INTP 0 BCDSEC 0x5a" },
			{ 0x140, 0, 0x4a, "BCDSEC is not BCD; +20 s, RTCCON 0x140 RTCALM 0 INTP 0 BCDSEC 0x4a" },
			{ 0x140, 0, 0x60, "BCDSEC is not BCD; +20 s, RTCCON 0x140 RTCALM 0 INTP 0 BCDSEC 0x60" },
		};
		unsigned int i;

		for (i = 0; i < sizeof(no) / sizeof(no[0]); i++) {
			rtc_setup();
			mock.rtccon = no[i].con;
			mock.rtcalm = no[i].alm;
			mock.bcdsec = no[i].sec;
			prepare_late();
			snprintf(want, sizeof(want), TRIAL "deep cycle: AP RTC alarm NOT armed (%s): the PMIC RTC (EINT) is the only timed wake\n",
				 no[i].why);
			assert(count(want) == 1);
			assert(!mock.rtc_writes && !mock.m610_writes && !e9s.aprtc_owned);
			cycle(0, true);
			rtc_wake();
			assert(mock.m610_at_arm == M610_DT && mock.rtcalm == no[i].alm);
			assert(!mock.rtc_writes && !has("taken back") && !has("0x610 back"));
			scenarios++;
		}
	}

	/* the PMIC alarm too far out for a seconds-only match: not even read */
	rtc_setup();
	mock.left_ns = 50100000000LL;
	prepare_late();
	assert(!mock.rtc_reads && !mock.m610_writes);
	assert(count("AP RTC alarm NOT armed (the PMIC alarm is too far out for a seconds-only match; +56 s, RTCCON 0 RTCALM 0 INTP 0 BCDSEC 0)") == 1);
	scenarios++;
	/* 50 s is the last one armed (+55 s); the alarm already due: +5 s */
	rtc_setup();
	mock.left_ns = 50000000000LL;
	prepare_late();
	assert(e9s.cyc.aprtc_s == 55 && mock.almsec == 0x45);
	assert(count("BCDSEC 0x50 + 55 s -> ALMSEC 0x45, RTCALM 0x41, read back (RTCCON 0x140 INTP 0); 54-55 s from now, 4000 ms or more after the PMIC RTC alarm;") == 1);
	rtc_wake();
	rtc_clean(M610_DT);
	scenarios++;
	rtc_setup();
	mock.left_ns = -3000000000LL;
	prepare_late();
	assert(e9s.cyc.aprtc_s == 5 && mock.almsec == 0x55);
	assert(count("BCDSEC 0x50 + 5 s -> ALMSEC 0x55, RTCALM 0x41, read back (RTCCON 0x140 INTP 0); 4-5 s from now, 4000 ms or more after the PMIC RTC alarm;") == 1);
	rtc_wake();
	scenarios++;
	/* a whole number of seconds, and the minute wrap */
	rtc_setup();
	mock.left_ns = 15000000000LL;
	mock.bcdsec = 0x45;
	prepare_late();
	assert(e9s.cyc.aprtc_s == 20 && mock.almsec == 0x05);
	assert(count("BCDSEC 0x45 + 20 s -> ALMSEC 0x5, RTCALM 0x41, read back (RTCCON 0x140 INTP 0); 19-20 s from now, 4000 ms or more after the PMIC RTC alarm;") == 1);
	rtc_wake();
	scenarios++;

	/* an alarm left by an earlier trial boot (0x41) and a stale INTP bit */
	rtc_setup();
	mock.rtcalm = 0x41;
	mock.almsec = 0x33;
	mock.intp = 0x2;
	prepare_late();
	assert(mock.rtcalm == 0x41 && mock.almsec == 0x10 && !(mock.intp & 2));
	assert(count("BCDSEC 0x50 + 20 s -> ALMSEC 0x10, RTCALM 0x41, read back (RTCCON 0x140 INTP 0x2);") == 1);
	rtc_wake();
	rtc_clean(M610_DT);
	scenarios++;

	/*
	 * fix3 (Sol R2-1, 26.10): that leftover's comparator matches after the
	 * INTP sample (its minute came round right then). Off first, INTP
	 * cleared and read back, then armed: no stale bit reads as this
	 * cycle's alarm, and the take-back sees it not fired
	 */
	{
		unsigned int at, matched = 0;

		/* at every access up to the arming's last; 1: the BCDSEC read */
		for (at = 1; at <= 10; at++) {
			rtc_setup();
			mock.rtcalm = 0x41;
			mock.almsec = 0x51;
			mock.alm_match_at = at;
			mock.alm_match_sec = 0x51;
			prepare_late();
			matched += mock.alm_matched;
			assert(at > 2 || mock.alm_matched);	/* BCDSEC, RTCALM 0 */
			assert(mock.rtcalm == 0x41 && mock.almsec == 0x10);
			assert(!(mock.intp & 2) && e9s.cyc.aprtc_armed && e9s.aprtc_owned);
			assert(count("BCDSEC 0x50 + 20 s -> ALMSEC 0x10, RTCALM 0x41, read back (RTCCON 0x140 INTP 0);") == 1);
			assert(!has("NOT armed") && mock.m610_writes == 1);
			rtc_sleep(0x1, false, 15);
			assert(strstr(mock.crumbs[10], "INTP=0 sec=50->5 alm=10 tick=+7800 off=0\n"));
			rtc_wake();
			assert(count("taken back after the CAL exit: INTP 0 (not fired),") == 1);
			rtc_clean(M610_DT);
		}
		assert(matched == 2);	/* off from the third access on */
		scenarios++;
	}

	/*
	 * a stale pending bit that does not clear: not armed, one line, 0x610
	 * not touched, still owned (the panic notifier tries again), and no
	 * later cycle of this boot arms it
	 */
	rtc_setup();
	mock.intp = 0x2;
	mock.intp_stuck = true;
	prepare_late();
	assert(count(TRIAL "deep cycle: AP RTC alarm NOT armed: RTCALM 0 and the INTP clear before the arming did not read back (RTCALM 0 INTP 0x2, were 0 0x2): no AP RTC alarm for the rest of this boot, the PMIC RTC (EINT) is the only timed wake MISMATCH\n") == 1);
	assert(count("AP RTC alarm") == 1);
	assert(!e9s.cyc.aprtc_armed && e9s.aprtc_owned && e9s.aprtc_stuck);
	assert(!mock.rtcalm && !mock.almsec_writes && !mock.m610_writes);
	cycle(0, true);
	rtc_wake();
	assert(mock.m610_at_arm == M610_DT && mock.wmask == M610_DT);
	assert(!has("taken back") && !has("0x610 back"));
	mock.rtc_writes = 0;
	mock.in_panic = true;
	assert(e9s_aprtc_panic(NULL, 0, NULL) == NOTIFY_DONE);
	mock.in_panic = false;
	assert(mock.rtc_writes == 2 && e9s.aprtc_owned);
	rtc_setup();
	e9s.aprtc_stuck = true;
	prepare_late();
	assert(!mock.rtc_reads && !mock.rtc_writes && !mock.m610_writes);
	assert(count("AP RTC alarm NOT armed (an earlier disarm did not read back;") == 1);
	scenarios++;

	/* a leftover whose comparator does not go off: ALMSEC 0x7f, not armed */
	rtc_setup();
	mock.rtcalm = 0x41;
	mock.almsec = 0x33;
	mock.alm_stuck = true;
	prepare_late();
	assert(count(TRIAL "deep cycle: AP RTC alarm NOT armed: RTCALM 0 and the INTP clear before the arming did not read back (RTCALM 0x41 INTP 0, were 0x41 0): no AP RTC alarm for the rest of this boot, the PMIC RTC (EINT) is the only timed wake MISMATCH\n") == 1);
	assert(!e9s.cyc.aprtc_armed && e9s.aprtc_owned && e9s.aprtc_stuck);
	assert(mock.almsec == 0x7f && mock.almsec_writes == 1 && !mock.m610_writes);
	cycle(0, true);
	rtc_wake();
	assert(mock.m610_at_arm == M610_DT && !has("taken back"));
	scenarios++;

	/* ALMSEC does not take the write: off at once, 0x610 not touched */
	rtc_setup();
	mock.almsec_ro = true;
	prepare_late();
	assert(count(TRIAL "deep cycle: AP RTC alarm write MISMATCH: ALMSEC 0x10 read back 0, RTCALM 0x41 read back 0x41; disarmed, verified; 0x610 not changed\n") == 1);
	assert(!mock.m610_writes && !e9s.cyc.aprtc_armed && !e9s.aprtc_owned);
	cycle(0, true);
	rtc_wake();
	assert(mock.m610_at_arm == M610_DT && !has("taken back"));
	rtc_clean(M610_DT);
	scenarios++;

	/* the disarm does not take (ALMEN stays): inhibited, stuck, still owned */
	rtc_setup();
	rtc_arm_ok();
	mock.alm_stuck = true;
	rtc_sleep(0x1, false, 15);
	assert(strstr(mock.crumbs[10], "off=-5\n"));
	assert(e9s.aprtc_stuck && e9s.aprtc_owned && mock.almsec == 0x7f);
	rtc_wake();
	assert(count("WAKEUP_STAT 0x1: woken by EINT (bit 0: the PMIC RTC or a key); disarm NOT verified: ALMSEC inhibited, no AP RTC alarm for the rest of this boot MISMATCH\n") == 1);
	assert(count(rtc_610_back) == 1 && mock.wmask == M610_DT);
	/* the panic notifier tries again while owned */
	mock.rtc_writes = 0;
	mock.in_panic = true;
	assert(e9s_aprtc_panic(NULL, 0, NULL) == NOTIFY_DONE);
	mock.in_panic = false;
	assert(mock.rtc_writes == 3 && e9s.aprtc_owned);
	/* and no later cycle of this boot arms it */
	rtc_setup();
	e9s.aprtc_stuck = true;
	prepare_late();
	assert(!mock.rtc_reads && !mock.rtc_writes && !mock.m610_writes);
	assert(count("AP RTC alarm NOT armed (an earlier disarm did not read back; +20 s,") == 1);
	scenarios++;

	/* INTP does not clear: stuck too, ALMSEC left alone (ALMEN is off) */
	rtc_setup();
	rtc_arm_ok();
	mock.intp_stuck = true;
	rtc_sleep(0x2, true, 20);
	assert(e9s.aprtc_stuck && e9s.aprtc_owned && !mock.rtcalm && mock.almsec == 0x10);
	rtc_wake();
	assert(count("INTP 0x2 (fired), BCDSEC 0x50 -> 0x10, ticks +40960 (20000 ms), WAKEUP_STAT 0x2: woken by the AP RTC alarm (bit 1): no EINT/PMIC wake; disarm NOT verified") == 1);
	scenarios++;

	/* the panic notifier: nothing owned, nothing touched; owned: off */
	rtc_setup();
	mock.in_panic = true;
	assert(e9s_aprtc_panic(NULL, 0, NULL) == NOTIFY_DONE);
	mock.in_panic = false;
	assert(!mock.rtc_reads && !mock.rtc_writes);
	rtc_arm_ok();
	mock.in_panic = true;
	assert(e9s_aprtc_panic(NULL, 0, NULL) == NOTIFY_DONE);
	mock.in_panic = false;
	assert(!mock.rtcalm && !e9s.aprtc_owned && !e9s.aprtc_stuck);
	scenarios++;

	/* 0x610: a failed write, a bit that reads back set, another saved value */
	rtc_setup();
	mock.m610_ret = -EIO;
	prepare_late();
	assert(count("0x610 0xd00f6e7e -> 0xd00f7e7c (bit 1 unmasked) for this cycle, write -5, read back 0xd00f6e7e MISMATCH; taken back after the CAL exit, 0xd00f6e7e written back at .wake\n") == 1);
	rtc_wake();
	assert(count(TRIAL "0x610 back to the saved 0xd00f6e7e, write -5, read back 0xd00f6e7e MISMATCH\n") == 1);
	assert(!e9s.cyc.trial_m610 && !mock.rtcalm && !e9s.aprtc_owned);
	scenarios++;
	/* a failed write whose read back still matches: MISMATCH from the result */
	rtc_setup();
	mock.wmask = M610_RTC;
	mock.m610_ret = -EIO;
	prepare_late();
	assert(count("0x610 0xd00f6e7c -> 0xd00f7e7c (bit 1 unmasked) for this cycle, write -5, read back 0xd00f6e7c MISMATCH;") == 1);
	rtc_wake();
	assert(count(TRIAL "0x610 back to the saved 0xd00f6e7c, write -5, read back 0xd00f6e7c MISMATCH\n") == 1);
	scenarios++;
	rtc_setup();
	mock.m610_stuck = 0x1;
	prepare_late();
	assert(count("write 0, read back 0xd00f6e7d MISMATCH;") == 1);
	rtc_wake();
	assert(count(TRIAL "0x610 back to the saved 0xd00f6e7e, write 0, read back 0xd00f6e7f MISMATCH\n") == 1);
	scenarios++;
	rtc_setup();
	mock.wmask = 0;		/* the boot value: no deep cycle yet */
	prepare_late();
	assert(count("0x610 0 -> 0xd00f7e7c (bit 1 unmasked) for this cycle, write 0, read back 0xd00f6e7c; taken back after the CAL exit, 0 written back at .wake\n") == 1);
	rtc_sleep(0x1, false, 15);
	rtc_wake();
	assert(count(TRIAL "0x610 back to the saved 0, write 0, read back 0\n") == 1);
	rtc_clean(0);
	scenarios++;

	/* a tick clock other than 2048 Hz: no milliseconds from the ticks */
	rtc_setup();
	mock.rtccon = 0x100;
	prepare_late();
	rtc_sleep(0x1, false, 15);
	rtc_wake();
	assert(count("ticks +30720 (-1 ms), WAKEUP_STAT 0x1") == 1);
	/* fix4 (26.11, Sol R3-3): `tick` says the rate is not 2048/s */
	assert(strstr(mock.crumbs[6], " left=0 aprtc=read\n") &&
	       strstr(mock.crumbs[7], " tick cnt=") &&
	       strstr(mock.crumbs[7], " aprtc=+7800 ticcksel=0\n"));
	scenarios++;

	/* with the deep retry's 0x644 mask in the same cycle: both, both back */
	rtc_setup();
	mock.deep_retry = true;
	{
		static const u32 k49[6] = { 100, 98, 35, 422, 422, 108 };
		unsigned int i;

		for (i = 0; i < 32; i++)
			e9s.wakeup2_irqno[i] = i < 6 ? k49[i] : 0;
	}
	rtc_arm_ok();
	assert(mock.m644 == 0x18);
	rtc_sleep(0x2, true, 20);
	assert(mock.m644_at_arm == 0x18);
	rtc_wake();
	assert(count(trial_off) == 1 && count(rtc_610_back) == 1);
	assert(first(trial_off) < first("taken back after the CAL exit:"));
	rtc_clean(M610_DT);
	assert(!mock.m644);
	scenarios++;

	/*
	 * fix2 (Sol R1-3, 26.9): the APB clock flag goes on right before the
	 * call and off with a good CAL exit; a panic at the CAL exit's start
	 * (the clock not back yet) does not touch the AP RTC, the resume then
	 * takes it back as usual
	 */
	rtc_setup();
	rtc_arm_ok();
	assert(!e9s.aprtc_apb_off);
	mock.panic_in_cal = true;
	rtc_sleep(0x1, false, 15);
	assert(!mock.panic_rtc_access && !e9s.aprtc_apb_off);
	rtc_wake();
	rtc_clean(M610_DT);
	scenarios++;

	/* a failed CAL exit: no AP RTC access at all, the alarm stays armed */
	{
		static const int early[2] = { 0, -95 };
		unsigned int k;

		for (k = 0; k < 2; k++) {
			unsigned int r, w;

			rtc_setup();
			rtc_arm_ok();
			mock.psci_error = early[k];
			if (k)
				mock.early_error = -110;
			else
				mock.exit_error = -110;
			mock.sleep_stat = 0x1;
			mock.sleep_secs = 15;
			mock.sleep_ticks = 15 * 2048;
			r = mock.rtc_reads;
			w = mock.rtc_writes;
			cycle(0, true);
			e9s_notes_flush();
			assert(mock.rtc_reads == r && mock.rtc_writes == w);
			assert(e9s.aprtc_apb_off && e9s.aprtc_owned && mock.rtcalm == 0x41);
			assert(!e9s.cyc.aprtc_armed && e9s.cyc.aprtc_off == -EAGAIN);
			assert(mock.faults & BIT(E9810_FAULT_CAL_EXIT));
			assert(crumb_steps("enter,smc,ret,back,pads,cal,dat,wdt,sys,rtc,done"));
			assert(strstr(mock.crumbs[9], "INTP=0 sec=50->0 alm=10 tick=+0 off=-11\n"));
			assert(strstr(mock.crumbs[6], " dat cnt=") && strstr(mock.crumbs[6], " left=0 aprtc=skip\n"));
			/* the panic notifier leaves it alone too */
			mock.in_panic = true;
			assert(e9s_aprtc_panic(NULL, 0, NULL) == NOTIFY_DONE);
			mock.in_panic = false;
			assert(mock.rtc_reads == r && mock.rtc_writes == w);
			rtc_wake();
			snprintf(want, sizeof(want), TRIAL "deep cycle: AP RTC alarm (+20 s, ALMSEC 0x10) NOT taken back: its APB clock is not known to be on (CAL %s -110), so it stays armed (once a minute until a trial boot arms it again or a PINRESET; 0x610 bit 1 masked again below, SPI 31 has no handler); WAKEUP_STAT %s MISMATCH\n",
				 k ? "earlywakeup" : "exit", "0x1");
			assert(count(want) == 1 && !has("taken back after the CAL exit:"));
			/* 0x610 still goes back (the PMU is not the AP RTC) */
			assert(count(rtc_610_back) == 1 && mock.wmask == M610_DT);
			assert(mock.rtc_reads == r && mock.rtc_writes == w);
			/* and no later cycle of this boot arms it */
			e9s.cyc = (struct e9s_cycle){ .deep = true, .syscore_ready = true };
			mock.enters = mock.psci_calls = mock.ws_writes = 0;
			prepare_late();
			assert(mock.rtc_reads == r && mock.rtc_writes == w && mock.m610_writes == 2);
			assert(count(TRIAL "deep cycle: AP RTC alarm NOT armed (its APB clock is not known to be on: a CAL exit failed; +20 s,") == 1);
			scenarios++;
		}
	}

	printf("e9810-sleep-undo-test: %u AP RTC scenarios passed\n", scenarios);
}

int main(void)
{
	test_undo();
	test_enter_skipped();
	test_disarm();
	printf("e9810-sleep-undo-test: %u undo scenarios passed\n", undo_scenarios);
	test_thaw_log();
	test_notes();
	test_report_wakeup();
	test_wake_clear();
	test_window();
	test_trial_mask();
	test_crumbs();
	test_aprtc();
	return 0;
}
