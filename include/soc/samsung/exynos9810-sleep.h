/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crownlte (Exynos 9810) sleep-1: the daily system sleep ("deep", SoC
 * SYS_SLEEP through PSCI CPU_SUSPEND) and its fallback to s2idle.
 * Driver: drivers/soc/samsung/exynos9810-sleep.c.
 * Design, gates and test plan: Documentation/crownlte/sleep-1.md.
 *
 * Two parts:
 *  1. The decision model (pure C between the e9810-sleep-pure markers, no
 *     kernel API, host-tested by tools/testing/crownlte/e9810-sleep-test.sh):
 *     which "deep" requests are demoted to s2idle, the backoff after late
 *     refusals, the faults that end deep sleep for the boot, the EINT wake
 *     mask check and the WAKEUP_STAT decode.
 *  2. The interfaces other drivers serve to the sleep driver (pinctrl EINT
 *     wake mask, MAX77705 BC status, DPU stop state). Each has a stub when
 *     its driver is not built, so the sleep driver then sees "absent".
 */
#ifndef __SOC_SAMSUNG_EXYNOS9810_SLEEP_H
#define __SOC_SAMSUNG_EXYNOS9810_SLEEP_H

#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/kconfig.h>
#include <linux/types.h>
#endif

/* e9810-sleep-pure-begin */

/*
 * Reasons a "deep" request is demoted to s2idle before anything is
 * suspended (the arbiter, e9810_sleep_decide()). Bit numbers are part of the
 * sysfs/log ABI of this driver: append only.
 */
enum e9810_veto {
	E9810_VETO_USB_HOST,	/* VBUS from a USB host (BC1.2 SDP/CDP): 4.9 never slept */
	E9810_VETO_USB_UNKNOWN,	/* BC status unreadable or no MUIC: treated as a host */
	E9810_VETO_UFS,		/* UFS host unbound, or bound without the link-off opt-in */
	E9810_VETO_DPU,		/* display scanning out and not provably off/restorable (Sol R1-S2/S3) */
	E9810_VETO_TMU,		/* no TMU AP_SUSPEND IPC configured */
	E9810_VETO_EINT,	/* the pinctrl EINT wake mask (PMU 0x60c) is not armed */
	E9810_VETO_FAULT,	/* a latched fault (enum e9810_fault) ended deep sleep */
	E9810_VETO_BACKOFF,	/* late refusals: waiting out the backoff */
	E9810_VETO_USER,	/* deep_allowed = 0 (sysfs) */
	/*
	 * integration-13 (hw-4): the phone is (or is becoming) the USB host,
	 * or sources VBUS (MAX77705 USB-C roles). 4.9 held the dwc3-otg
	 * wakelock in host mode and never slept; the boost also holds the
	 * "max77705-otg" wakeup source.
	 */
	E9810_VETO_OTG_HOST,
	/*
	 * sleep-3 R4 (Sol R4-S6): the display power control is in its suspend
	 * fallback, pd-dpu stuck on after E9810_DP_STUCK_REFUSALS refused
	 * suspends: s2idle (domain kept on) instead of a SYS_SLEEP that would
	 * power-cycle it; the display then lets the s2idle go ahead.
	 */
	E9810_VETO_DISPLAY_DOMAIN,
	E9810_NR_VETO
};

/*
 * Late refusals: a deep sleep that the arbiter allowed but a check after
 * the device suspend (platform .prepare), in syscore suspend or in .enter
 * refused; the suspend is aborted with -EBUSY and nothing reaches the
 * firmware. Append only.
 */
enum e9810_refusal {
	E9810_REF_NONE,
	E9810_REF_USB_PHY,	/* USB PHY not isolated after the dwc3 suspend */
	E9810_REF_UFS_PHY,	/* UFS PHY not isolated after the UFS suspend */
	E9810_REF_DPU,		/* DECON-F not stopped */
	E9810_REF_TMU,		/* no AP_SUSPEND acknowledgement */
	E9810_REF_WAKE,		/* a required EINT wake bit is not enabled */
	E9810_REF_CP,		/* CP_STAT 0 (4.9: "sleep canceled by CP reset") */
	E9810_REF_CORES,	/* a non-boot core still powered */
	E9810_REF_CAL,		/* cal_pm_enter() failed or did not read back */
	E9810_REF_WDT,		/* watchdog not in the configured sleep state */
	E9810_REF_EINT_RB,	/* PMU 0x60c does not hold the armed mask at .enter */
	E9810_REF_STATE,	/* internal: not CPU0 alone with interrupts off */
	E9810_REF_SYSCORE,	/* a later syscore suspend failed (e.g. PMU 0x60c) */
	/*
	 * int13 r1 (Sol R1-S1): the phone became the USB host (or VBUS
	 * source) after the arbitration, before the freeze; dwc3's host
	 * suspend would isolate the PHY, so the PHY check cannot see it.
	 */
	E9810_REF_OTG_HOST,
	/*
	 * sleep-1.md 20: no complete GPIO pad snapshot at .enter (fix2: all
	 * four controllers bound with their banks, every clock on); the CAL
	 * exit would release the pad retention onto reset GPIO registers.
	 */
	E9810_REF_PADS,
	/*
	 * sleep-1.md 20.6 (fix2): no checked restart route
	 * (exynos9810_diagnostic_restart_check()), so a GPIO pad restore that
	 * fails after the firmware call could not end in a restart. fix3:
	 * also a CPU reset disable from SWRESET pending (0x41c, in that check)
	 * or no usable CL0 backstop (s3c2410wdt_crownlte_backstop_check()).
	 */
	E9810_REF_RESTART,
	E9810_NR_REF
};

/* Faults: deep sleep stays off for the rest of the boot. Append only. */
enum e9810_fault {
	E9810_FAULT_TMU_RESUME,	/* an AP_RESUME was not acknowledged */
	E9810_FAULT_DPU,	/* DECON-F did not stop or did not restart */
	E9810_FAULT_CAL_EXIT,	/* cal_pm_exit()/cal_pm_earlywakeup() failed */
	E9810_FAULT_PSCI,	/* CPU_SUSPEND returned an error other than 0/-1 */
	E9810_FAULT_CORE,	/* a core stayed powered after CPU_DEAD */
	E9810_FAULT_WDT_ROUTE,	/* PMU watchdog reset routing did not read back */
	E9810_FAULT_HOOKS,	/* a hotplug CAL hook failed */
	/* deep-b fix2 (Sol R1): */
	E9810_FAULT_THAW,	/* a non-boot CPU was not online after the cycle */
	E9810_FAULT_DISARM,	/* CPU0's SYS_SLEEP hand-off did not read back disarmed */
	/* sleep-1.md 20: the GPIO pads were not fully restored before the CAL exit */
	E9810_FAULT_PADS,
	E9810_NR_FAULT
};

/* Outcome of one suspend cycle, fed back into the model. */
enum e9810_outcome {
	E9810_OUT_S2IDLE,	/* not a deep cycle (demoted or requested) */
	E9810_OUT_SLEPT,	/* back through cpu_resume */
	E9810_OUT_EARLY,	/* firmware returned to the caller (4.9 early wakeup) */
	E9810_OUT_ABORTED,	/* a wakeup event aborted it before the firmware */
	E9810_OUT_REFUSED,	/* a late refusal (enum e9810_refusal) */
	E9810_OUT_THAW_FAULT,	/* deep-b fix2: a CPU did not come back (whatever else) */
};

/*
 * One deep cycle's outcome. A CPU that is not back online (@cpus_missing)
 * overrides everything: the cycle is never counted as slept, and the fault
 * (E9810_FAULT_THAW) ends deep sleep for the boot. Then a refusal, a sleep
 * through cpu_resume, a firmware return, else an abort by a wakeup event.
 */
static inline enum e9810_outcome e9810_cycle_outcome(int deep,
		enum e9810_refusal r, int slept, int smc, unsigned int cpus_missing)
{
	if (!deep)
		return E9810_OUT_S2IDLE;
	if (cpus_missing)
		return E9810_OUT_THAW_FAULT;
	if (r != E9810_REF_NONE)
		return E9810_OUT_REFUSED;
	if (slept)
		return E9810_OUT_SLEPT;
	if (smc)
		return E9810_OUT_EARLY;
	return E9810_OUT_ABORTED;
}

/*
 * deep-b fix2 (Sol R1): CPU0's SYS_SLEEP hand-off to the APM is armed while
 * its INFORM holds a hint or its GRP2 enable or PMU event enable bit
 * (@cpu_bit) is set. A pending GRP2 bit alone is not armed (the APM does
 * not look at a disabled core), but it would be forwarded at the next
 * enable: the driver clears it before arming.
 */
static inline int e9810_cpu0_armed(unsigned int inform, unsigned int grp2_en,
				   unsigned int events, unsigned int cpu_bit)
{
	return inform != 0 || ((grp2_en | events) & cpu_bit) != 0;
}

/*
 * deep-b fix2 (Sol R1-1): why ->enter() was not called although our syscore
 * suspend passed, from the suspend core's own record (enum
 * suspend_syscore_step; this model uses its values 0..3). A wakeup (1) and
 * pm_test "core" (2) are neutral; a syscore suspend that failed after ours
 * (0) is the refusal E9810_REF_SYSCORE (the backoff stops a retry loop).
 * Never decided by asking pm_wakeup_pending() again: a wakeup that only
 * moved the event counters is consumed by the core's check.
 */
#define E9810_CORE_SUSPENDING	0
#define E9810_CORE_WAKEUP	1
#define E9810_CORE_TEST		2
#define E9810_CORE_ENTER	3

static inline enum e9810_refusal e9810_enter_skipped(int core_step)
{
	return core_step == E9810_CORE_WAKEUP || core_step == E9810_CORE_TEST ?
	       E9810_REF_NONE : E9810_REF_SYSCORE;
}

/* Readback failures after a successful SYS_SLEEP CAL enter. */
#define E9810_CAL_BAD_GRP2	(1U << 0)
#define E9810_CAL_BAD_INFORM	(1U << 1)
#define E9810_CAL_BAD_MASK	(1U << 2)

static inline unsigned int e9810_cal_bad_readback(unsigned int grp2,
		unsigned int cpu_bit, unsigned int inform, unsigned int hint,
		unsigned int mask, unsigned int expected, unsigned int read_only)
{
	unsigned int bad = 0;

	if (!(grp2 & cpu_bit))
		bad |= E9810_CAL_BAD_GRP2;
	if (inform != hint)
		bad |= E9810_CAL_BAD_INFORM;
	if ((mask ^ expected) & ~read_only)
		bad |= E9810_CAL_BAD_MASK;
	return bad;
}

/*
 * The return of the non-boot CPUs after a deep cycle ("thaw:" lines, PSCI
 * CPU_ON calls) is logged whatever the cycle log limit says for every cycle
 * while a trial plan runs (@plan_running: steps left, not after the plan is
 * done) and every deep cycle that is not a clean sleep: refused (@r), not
 * back through cpu_resume (@slept 0: no firmware call, early return,
 * aborted), or the CAL exit / CPU0 reset failed (@cal_ok 0). A clean sleep
 * logs it as the log limit allows.
 */
static inline int e9810_thaw_log_always(int plan_running,
					enum e9810_refusal r, int slept,
					int cal_ok)
{
	return plan_running || r != E9810_REF_NONE || !slept || !cal_ok;
}

#define E9810_BACKOFF_FIRST_MS		60000U		/* after 2 refusals in a row */
#define E9810_BACKOFF_MAX_MS		3600000U	/* doubling, capped at 1 h */
#define E9810_BACKOFF_AFTER		2U		/* refusals in a row */

struct e9810_policy {
	unsigned int refusals_in_row;
	unsigned long long backoff_until_ms;	/* CLOCK_BOOTTIME ms; 0: none */
	unsigned int backoff_ms;		/* last backoff length */
	unsigned int faults;			/* BIT(enum e9810_fault), latched */
};

/* What the arbiter sees for one request (all read just before it). */
struct e9810_inputs {
	int bc_status;		/* MAX77705 BC_STATUS byte, or -errno (-ENODEV: no MUIC) */
	int ufs_ok;		/* 1 deep-safe UFS (bound + opt-in) or no UFS in the DT, 0 not */
	int dpu_ok;		/* e9810_display_arbiter_ok() */
	int tmu_ok;		/* 1 AP_SUSPEND IPC configured, 0 not */
	int eint_armed;		/* 1 pinctrl armed PMU 0x60c, 0 not */
	int user_allowed;	/* sysfs deep_allowed */
	int otg_host;		/* int13: 1 USB host role / VBUS source, 0 not, -ENODEV no USB-C part */
	int dpu_fallback;	/* sleep-3 R4: exynos9810_dpu_domain_fallback() > 0 */
};

/*
 * Display gate (Sol R1-S2/S3). The hardware is read directly: the DPU power
 * domain (PMU DPU_STATUS 0x4024, 0xf = on) and, only while it is on, DECON-F
 * GLOBAL_CONTROL: DECON_EN_F (bit 0) or RUN_STATUS (bit 4) = scanning out
 * (SBoot leaves adopt-mode scanout running whether a driver is bound or not;
 * 4.9 decon_reg_stop leaves DECON_EN set with EN_F and RUN_STATUS clear).
 */
#define E9810_DECON_EN_F	0x01
#define E9810_DECON_RUN_STATUS	0x10

static inline int e9810_decon_scanning(unsigned int gc)
{
	return !!(gc & (E9810_DECON_EN_F | E9810_DECON_RUN_STATUS));
}

/*
 * Before anything is suspended (sleep-2, Documentation/crownlte/sleep-2.md
 * section 5): deep if the DPU domain is already off, or if a BOUND DPU
 * driver will power it off in its suspend (@drv_capable == 2: the sleep-2
 * screen off at the domain level, 4.9's display off). A powered display,
 * scanning or merely stopped, is not proven restorable after SYS_SLEEP:
 * only the sleep-1 display retention trial (DT
 * samsung,deep-display-retention-trial) accepts it, stopped, or scanning
 * with a bound driver that has the stop opt-in (@drv_capable == 1).
 */
static inline int e9810_display_arbiter_ok(int domain_on, int scanning,
					   int drv_capable, int trial)
{
	if (!domain_on || drv_capable == 2)
		return 1;
	if (!trial)
		return 0;
	return !scanning || drv_capable == 1;
}

/*
 * After the device suspend, again in syscore: the hardware must prove it:
 * the DPU domain off, or (retention trial only) DECON stopped.
 */
static inline int e9810_display_late_ok(int domain_on, int scanning, int trial)
{
	return !domain_on || (trial && !scanning);
}

/* MAX77705 BC_STATUS: VBUSDet bit 7, ChgTyp bits 1:0 (1 SDP, 2 CDP, 3 DCP) */
#define E9810_BC_VBUSDET	0x80
#define E9810_BC_CHGTYP_MASK	0x03

/*
 * 1: a USB host may be attached (4.9 started the gadget and held its
 * wakelock for SDP and CDP); 0: no VBUS or a dedicated charger. VBUS with
 * ChgTyp 0 (detection still running, or an unknown source) counts as a
 * host. -1: unknown (no status).
 */
static inline int e9810_usb_host(int bc)
{
	int typ;

	if (bc < 0)
		return -1;
	if (!(bc & E9810_BC_VBUSDET))
		return 0;
	typ = bc & E9810_BC_CHGTYP_MASK;
	return typ != 3;
}

/*
 * int13 r1 (Sol R1-S1): the late recheck of the host role (.prepare after
 * the freeze, syscore): @otg_host as exynos9810_max77705_otg_host().
 */
static inline enum e9810_refusal e9810_otg_late(int otg_host)
{
	return otg_host > 0 ? E9810_REF_OTG_HOST : E9810_REF_NONE;
}

/* Veto bit mask (BIT(enum e9810_veto)); 0: deep may go ahead. */
static inline unsigned int e9810_sleep_vetoes(const struct e9810_policy *p,
					      const struct e9810_inputs *in,
					      unsigned long long now_ms)
{
	unsigned int v = 0;
	int usb = e9810_usb_host(in->bc_status);

	if (usb > 0)
		v |= 1U << E9810_VETO_USB_HOST;
	else if (usb < 0)
		v |= 1U << E9810_VETO_USB_UNKNOWN;
	if (!in->ufs_ok)
		v |= 1U << E9810_VETO_UFS;
	if (!in->dpu_ok)
		v |= 1U << E9810_VETO_DPU;
	if (!in->tmu_ok)
		v |= 1U << E9810_VETO_TMU;
	if (!in->eint_armed)
		v |= 1U << E9810_VETO_EINT;
	if (p->faults)
		v |= 1U << E9810_VETO_FAULT;
	if (p->backoff_until_ms && now_ms < p->backoff_until_ms)
		v |= 1U << E9810_VETO_BACKOFF;
	if (!in->user_allowed)
		v |= 1U << E9810_VETO_USER;
	if (in->otg_host > 0)
		v |= 1U << E9810_VETO_OTG_HOST;
	if (in->dpu_fallback)
		v |= 1U << E9810_VETO_DISPLAY_DOMAIN;
	return v;
}

/*
 * Feed one cycle's outcome back. A sleep or an early return resets the
 * refusal streak and the backoff; an abort by a wakeup event is neutral;
 * E9810_BACKOFF_AFTER refusals in a row start a backoff (60 s, doubling
 * up to 1 h at every further refusal after it expires). A fault bit (may
 * be 0) is latched.
 */
static inline void e9810_sleep_record(struct e9810_policy *p,
				      enum e9810_outcome out,
				      unsigned int fault_bits,
				      unsigned long long now_ms)
{
	p->faults |= fault_bits;
	switch (out) {
	case E9810_OUT_SLEPT:
	case E9810_OUT_EARLY:
		p->refusals_in_row = 0;
		p->backoff_ms = 0;
		p->backoff_until_ms = 0;
		break;
	case E9810_OUT_REFUSED:
		if (p->refusals_in_row < 0xffffU)
			p->refusals_in_row++;
		if (p->refusals_in_row >= E9810_BACKOFF_AFTER) {
			if (!p->backoff_ms)
				p->backoff_ms = E9810_BACKOFF_FIRST_MS;
			else if (p->backoff_ms < E9810_BACKOFF_MAX_MS / 2)
				p->backoff_ms *= 2;
			else
				p->backoff_ms = E9810_BACKOFF_MAX_MS;
			p->backoff_until_ms = now_ms + p->backoff_ms;
		}
		break;
	case E9810_OUT_ABORTED:
	case E9810_OUT_S2IDLE:
	case E9810_OUT_THAW_FAULT:	/* its fault bit ends deep sleep */
	default:
		break;
	}
}

/*
 * PMU EINT_WAKEUP_MASK (0x60c, 1 = masked): every @required bit must be
 * clear (wake-enabled), and at least one bit must be clear at all.
 */
static inline int e9810_wake_mask_ok(unsigned int mask, unsigned int required)
{
	return (mask & required) == 0 && mask != 0xffffffffU;
}

/*
 * EINT wake sources of a sleep: pending (EINT_PEND gpa0..gpa3, 8 bits each
 * at bit 8 * bank) and not masked in the 0x60c value of that sleep. The
 * result uses the 0x60c bit numbering (bank * 8 + pin).
 */
static inline unsigned int e9810_eint_wake_bits(const unsigned int pend[4],
						unsigned int wmask)
{
	unsigned int b, bits = 0;

	for (b = 0; b < 4; b++)
		bits |= (pend[b] & 0xffU) << (8 * b);
	return bits & ~wmask;
}

/*
 * WAKEUP_STAT (PMU 0x600) bit -> GIC SPI from the DT table (4.9
 * wakeup_stat_irqno; 0 = none). Bit 0 is the EINT summary (no SPI).
 * Returns the SPI or -1.
 */
static inline int e9810_wakeup_stat_spi(const unsigned int irqno[32],
					unsigned int bit)
{
	if (bit == 0 || bit >= 32 || !irqno[bit])
		return -1;
	return (int)irqno[bit];
}

/*
 * WAKEUP_STAT2 (PMU 0x640) bit -> GIC SPI (4.9 extra_wakeup_stat_irqno
 * wakeup_stat4; 0 = none). Every bit is a source, bit 0 included.
 * Returns the SPI or -1.
 */
static inline int e9810_wakeup_stat2_spi(const unsigned int irqno[32],
					 unsigned int bit)
{
	if (bit >= 32 || !irqno[bit])
		return -1;
	return (int)irqno[bit];
}

/* The highest GIC SPI (INTID 1019). */
#define E9810_GIC_SPI_MAX	987

/*
 * wake31-a fix2 (sleep-1.md 23.7): the optional, diagnostic-only
 * samsung,wakeup-stat2-irqno table, @n cells read into @dt (or the negative
 * error of counting them). 1 to 32 cells, each 0 (none) or an SPI up to
 * E9810_GIC_SPI_MAX, go to @out. Anything else (missing, empty, too long, an
 * SPI out of range) leaves @out all 0, so every WAKEUP_STAT2 bit is logged
 * raw, and returns -1 for the driver's one warning. Never a probe failure.
 */
static inline int e9810_wakeup_stat2_table(unsigned int out[32],
					   const unsigned int *dt, int n)
{
	int i;

	for (i = 0; i < 32; i++)
		out[i] = 0;
	if (n < 1 || n > 32)
		return -1;
	for (i = 0; i < n; i++)
		if (dt[i] > E9810_GIC_SPI_MAX)
			return -1;
	for (i = 0; i < n; i++)
		out[i] = dt[i];
	return 0;
}

/*
 * wakeclr-a (sleep-1.md 24, 24.8): a deep cycle clears the PMU wake status
 * (word 0 WAKEUP_STAT 0x600, word 1 WAKEUP_STAT2 0x640) at .prepare_late,
 * while wake IRQs can still abort the suspend, and .enter reads it right
 * before the firmware call. Per word: @pre as read before the clear, @zero
 * after writing 0, @back after writing @zero back (a write-1-to-clear
 * register; @back = @zero when nothing was written) and @late as read at
 * .enter. The class is the worst over both words:
 *  STUCK   a bit no write cleared is still set (read-only, or held all along)
 *  BACK    a bit a write cleared is set again (a live source, or the same
 *          source's new event since the clear)
 *  NEW     a bit not set before is set at the end (a new event, or a source
 *          that came up between the clear and the call)
 *  CLEARED bits were set before, none is set at the end (a stale latch)
 *  CLEAN   nothing set before or after
 */
enum e9810_wake_clear {
	E9810_WCLR_CLEAN,
	E9810_WCLR_CLEARED,
	E9810_WCLR_NEW,
	E9810_WCLR_BACK,
	E9810_WCLR_STUCK,
};

static inline enum e9810_wake_clear
e9810_wake_clear_class(const unsigned int pre[2], const unsigned int zero[2],
		       const unsigned int back[2], const unsigned int late[2])
{
	enum e9810_wake_clear k = E9810_WCLR_CLEAN, w;
	unsigned int i;

	for (i = 0; i < 2; i++) {
		if (late[i] & pre[i] & zero[i] & back[i])
			w = E9810_WCLR_STUCK;
		else if (late[i] & pre[i])
			w = E9810_WCLR_BACK;
		else if (late[i])
			w = E9810_WCLR_NEW;
		else if (pre[i])
			w = E9810_WCLR_CLEARED;
		else
			w = E9810_WCLR_CLEAN;
		if (w > k)
			k = w;
	}
	return k;
}

/*
 * wakewin-a (sleep-1.md 25): r23 found WAKEUP_STAT2 bit 3 (and WAKEUP_STAT
 * bit 31) clear at .prepare_late and set at the firmware call. A deep entry
 * now reads both words at each point below, in this order, and .wake prints
 * one line. Read only.
 *  CLEAR    .prepare_late, after the clear
 *  CPU      after a non-boot CPU is down (its CAL disable and power off;
 *           the last one of a cluster also took the cluster down); @arg cpu
 *  SYSCORE  the first syscore suspend (this driver's), CPU interrupts off
 *  ENTER    .enter, after every other syscore suspend
 *  PADS     after the GPIO pad snapshot
 *  MASK     after one wake mask write; @arg its PMU offset
 *  IDLE     after the IDLE_IP mask writes
 *  CAL      after cal_pm_enter()
 *  CALL     the value .enter read right before the call (ws_late)
 */
enum e9810_win_pt {
	E9810_WIN_CLEAR,
	E9810_WIN_CPU,
	E9810_WIN_SYSCORE,
	E9810_WIN_ENTER,
	E9810_WIN_PADS,
	E9810_WIN_MASK,
	E9810_WIN_IDLE,
	E9810_WIN_CAL,
	E9810_WIN_CALL,
};

#define E9810_WIN_MAX	24	/* 18 points in a deep entry with 8 CPUs */

struct e9810_win {
	unsigned int n;			/* points read; above E9810_WIN_MAX not kept */
	unsigned char pt[E9810_WIN_MAX];
	unsigned int arg[E9810_WIN_MAX];
	unsigned int st[E9810_WIN_MAX][2];	/* WAKEUP_STAT, WAKEUP_STAT2 */
};

/*
 * Point @i is printed when it is the first or the last kept point, or when
 * its status differs from the previous point's: the line names the step
 * after which each change was first seen.
 */
static inline int e9810_win_show(const struct e9810_win *w, unsigned int i)
{
	unsigned int kept = w->n < E9810_WIN_MAX ? w->n : E9810_WIN_MAX;

	if (i >= kept)
		return 0;
	if (i == 0 || i == kept - 1)
		return 1;
	return w->st[i][0] != w->st[i - 1][0] || w->st[i][1] != w->st[i - 1][1];
}

/*
 * wakewin-a TRIAL ONLY (sleep-1.md 25): the WAKEUP_STAT2 bits whose 4.9
 * extra_wakeup_stat_irqno entry is @spi (0 when none, or @spi is 0).
 */
static inline unsigned int e9810_stat2_bits_of_spi(const unsigned int irqno[32],
						   unsigned int spi)
{
	unsigned int bit, bits = 0;

	for (bit = 0; spi && bit < 32; bit++)
		if (irqno[bit] == spi)
			bits |= 1U << bit;
	return bits;
}

/*
 * int16 trial sleep plan (DT samsung,trial-sleep-plan; trial DTBs only, never
 * the daily): the verdict of one attempt of a plan step. The driver arms a
 * CLOCK_BOOTTIME_ALARM (the S-RTC wakes the system) for the step's time at
 * PM_SUSPEND_PREPARE and observes at PM_POST_SUSPEND:
 *  - the platform outcome deltas of that suspend (each cycle counts as
 *    exactly one of s2idle / slept / early / aborted / refused / thaw
 *    fault);
 *  - the time timekeeping was suspended (growth of BOOTTIME - MONOTONIC);
 *  - when it was back, relative to the alarm's expiry (negative: before);
 *  - whether the first wake IRQ was the S2MPS18 PMIC's (the RTC alarm's
 *    interrupt chain);
 *  - deep: whether the CL0 watchdog was armed at entry and its timeout.
 * A cycle after which a CPU did not come back is a FAIL whatever the step.
 * A step that is not this attempt's sleep (no platform cycle, a different
 * mode, woken before the alarm by another source) is retried; a sleep of the
 * planned kind that the alarm did not end is a FAIL; a sleep of the planned
 * kind ended at the alarm but with incomplete evidence is INCONCLUSIVE.
 */
enum e9810_plan_mode {
	E9810_PLAN_S2IDLE = 0,
	E9810_PLAN_DEEP = 1,
};

enum e9810_plan_result {
	E9810_PLAN_PASS,
	E9810_PLAN_RETRY,
	E9810_PLAN_INCONCLUSIVE,
	E9810_PLAN_FAIL,
};

#define E9810_PLAN_EARLY_MS	2000	/* back this much before the alarm (RTC seconds resolution): woken by another source */
#define E9810_PLAN_LATE_MS	10000	/* back later than this after the alarm: the alarm did not wake */
#define E9810_PLAN_SHORT_MS	5000	/* suspended at least the planned time minus this */

struct e9810_plan_obs {
	int mode;			/* enum e9810_plan_mode requested */
	unsigned int plan_ms;		/* the alarm, relative to PM_SUSPEND_PREPARE */
	unsigned int d_s2idle, d_slept, d_early, d_aborted, d_refused;
	unsigned int d_thaw_fault;	/* deep-b fix2: a CPU did not come back */
	long long suspended_ms;
	long long wake_offset_ms;	/* back (PM_POST_SUSPEND) - alarm expiry */
	int wake_irq_pmic;		/* first wake IRQ: S2MPS18 */
	int wdt_armed;			/* deep: CL0 watchdog armed at entry */
	unsigned int wdt_timeout_s;
};

static inline enum e9810_plan_result
e9810_plan_verdict(const struct e9810_plan_obs *o, const char **why)
{
	unsigned int deep_out = o->d_slept + o->d_early + o->d_aborted +
				o->d_refused + o->d_thaw_fault;

	*why = "";
	if (o->d_s2idle + deep_out == 0) {
		*why = "no-platform-cycle";
		return E9810_PLAN_RETRY;
	}
	if (o->d_thaw_fault) {
		*why = "cpu-not-back";
		return E9810_PLAN_FAIL;
	}
	if (o->d_s2idle + deep_out != 1) {
		*why = "merged-cycles";
		return E9810_PLAN_RETRY;
	}
	if (o->mode == E9810_PLAN_S2IDLE && !o->d_s2idle) {
		*why = "not-s2idle";
		return E9810_PLAN_RETRY;
	}
	if (o->mode == E9810_PLAN_DEEP && !o->d_slept) {
		*why = o->d_s2idle ? "deep-demoted-to-s2idle" :
		       o->d_refused ? "deep-refused" :
		       o->d_early ? "deep-early-return" : "deep-aborted";
		return E9810_PLAN_RETRY;
	}
	if (o->wake_offset_ms < -(long long)E9810_PLAN_EARLY_MS) {
		*why = "woken-before-the-alarm";
		return E9810_PLAN_RETRY;
	}
	if (o->wake_offset_ms > E9810_PLAN_LATE_MS) {
		*why = "alarm-did-not-wake";
		return E9810_PLAN_FAIL;
	}
	if (o->suspended_ms + E9810_PLAN_SHORT_MS < (long long)o->plan_ms) {
		*why = "suspended-time-short";
		return E9810_PLAN_INCONCLUSIVE;
	}
	if (!o->wake_irq_pmic) {
		*why = "wake-irq-not-s2mps18";
		return E9810_PLAN_INCONCLUSIVE;
	}
	if (o->mode == E9810_PLAN_DEEP &&
	    (!o->wdt_armed ||
	     (long long)o->wdt_timeout_s * 1000 >= o->suspended_ms)) {
		*why = "watchdog-not-tested";
		return E9810_PLAN_INCONCLUSIVE;
	}
	return E9810_PLAN_PASS;
}

/*
 * sleep-1.md 20, 20.6: the pin controllers whose pad registers SYS_SLEEP
 * resets, in slot order (pinctrl-exynos-arm64.c names each one's slot),
 * and the banks with a power-down config each brings: 17 in all.
 */
enum e9810_pad_ctrl {
	E9810_PADS_FSYS0,	/* gpf0 */
	E9810_PADS_FSYS1,	/* gpf1 gpf2 */
	E9810_PADS_PERIC0,	/* gpp0-gpp3 gpg0-gpg2 */
	E9810_PADS_PERIC1,	/* gpp4-gpp6 gpc0 gpc1 gpd0 gpg3 */
	E9810_NR_PADS
};

#define E9810_PAD_BANKS		17
/* clock enables per controller, and writes per register, in one pass */
#define E9810_PAD_TRIES		3
/* fix3 (Sol R2-1): rewrites of a bank's DAT for its GPIO outputs */
#define E9810_PAD_DAT_REWRITES	3

static inline unsigned int e9810_pad_banks(unsigned int slot)
{
	switch (slot) {
	case E9810_PADS_FSYS0:
		return 1;
	case E9810_PADS_FSYS1:
		return 2;
	case E9810_PADS_PERIC0:
	case E9810_PADS_PERIC1:
		return 7;
	default:
		return 0;
	}
}

/* What one pad save or restore did, per controller slot. */
struct e9810_pad_stat {
	unsigned int banks[E9810_NR_PADS];	/* 0: not bound, or its clock failed */
	unsigned int clk_failed;	/* bit per slot: no clock after the tries */
	unsigned int mismatch;		/* registers still wrong after the tries */
	unsigned int retries;		/* clock enables and writes repeated */
	/*
	 * fix3 (Sol R2-1): banks whose GPIO output pins' DAT still differs
	 * after the rewrites. Not a fault (a board pull can hold an output's
	 * pad at the other level on a healthy phone). fix4 (Sol R3, sleep-1.md
	 * 20.8): those pins are retried right after the pad retention release
	 * (samsung_pinctrl_sys_sleep_dat_retry(), its own stat: banks retried,
	 * and here the banks that still differ); what is left is logged at
	 * resume_early (bank, pins), never restored there, never a restart.
	 */
	unsigned int dat_mismatch;
};

/*
 * fix2 (Sol R1-2): a snapshot is complete only with every controller
 * bound and saved with exactly its banks; one failed probe or clock leaves
 * a partial snapshot, which is refused (E9810_REF_PADS).
 */
static inline int e9810_pads_snapshot_ok(const struct e9810_pad_stat *s)
{
	unsigned int i;

	for (i = 0; i < E9810_NR_PADS; i++)
		if (s->banks[i] != e9810_pad_banks(i))
			return 0;
	return !s->clk_failed;
}

/*
 * The restore in syscore resume, before the CAL exit releases the pad
 * retention: complete only for a complete snapshot (@saved) that came back
 * whole: @restored (the restore's return: banks, or -errno) all of it,
 * each controller all its banks, no clock failure, every register read
 * back. Anything else is a fault and ends in a restart before any device
 * resumes (fix2, Sol R1-1). An output's DAT that does not read back
 * (dat_mismatch) is not part of it (fix3, Sol R2-1).
 */
static inline int e9810_pads_restore_ok(const struct e9810_pad_stat *saved,
					int restored,
					const struct e9810_pad_stat *r)
{
	unsigned int i;

	if (!e9810_pads_snapshot_ok(saved) || restored != E9810_PAD_BANKS ||
	    r->clk_failed || r->mismatch)
		return 0;
	for (i = 0; i < E9810_NR_PADS; i++)
		if (r->banks[i] != saved->banks[i])
			return 0;
	return 1;
}

/* e9810-sleep-pure-end */

#ifdef __KERNEL__

#if IS_ENABLED(CONFIG_PINCTRL_SAMSUNG)
/*
 * sleep-1.md 20, 20.6 (pinctrl-samsung.c): the pad registers of the
 * controllers SYS_SLEEP resets, saved in .enter and written back in
 * syscore resume before the CAL exit. Interrupts off, CPU0 alone; neither
 * skips a controller after another one's error. Save: the banks saved
 * (@st per slot). Restore: the banks restored (@st per slot), -ENODATA
 * without a snapshot.
 * samsung_pinctrl_sys_sleep_dat_retry() (fix4, 20.8): interrupts off,
 * CPU0 alone, right after the CAL exit (or earlywakeup) and before any
 * device resumes: the output pins whose DAT did not read back in this
 * cycle's restore, rewritten again (those bits only, bounded). Return: the
 * banks whose outputs' DAT still differs (@st: banks retried per slot,
 * clocks that failed, rewrites).
 * samsung_pinctrl_sys_sleep_pin(): read-only, process context: one pin's
 * CON, DAT and PUD fields, only after a restore ran in this cycle
 * (-ENODATA otherwise), -ENODEV for a bank or pin not in those controllers.
 */
int samsung_pinctrl_sys_sleep_save(struct e9810_pad_stat *st);
int samsung_pinctrl_sys_sleep_restore(struct e9810_pad_stat *st);
int samsung_pinctrl_sys_sleep_dat_retry(struct e9810_pad_stat *st);
int samsung_pinctrl_sys_sleep_pin(const char *bank, unsigned int pin,
				  u32 *con, u32 *dat, u32 *pud);
#else
static inline int samsung_pinctrl_sys_sleep_save(struct e9810_pad_stat *st)
{
	*st = (struct e9810_pad_stat){ };
	return 0;
}

static inline int samsung_pinctrl_sys_sleep_restore(struct e9810_pad_stat *st)
{
	*st = (struct e9810_pad_stat){ };
	return -ENODEV;
}

static inline int samsung_pinctrl_sys_sleep_dat_retry(struct e9810_pad_stat *st)
{
	*st = (struct e9810_pad_stat){ };
	return 0;
}

static inline int samsung_pinctrl_sys_sleep_pin(const char *bank,
						unsigned int pin, u32 *con,
						u32 *dat, u32 *pud)
{
	return -ENODEV;
}
#endif

#if IS_ENABLED(CONFIG_PINCTRL_EXYNOS)
/*
 * The armed ALIVE controller's EINT wake mask (PMU 0x60c layout, 1 =
 * masked) as its syscore suspend will write it. 0, or -ENODEV when no
 * controller is armed (samsung,eint-wakeup-mask-offset). Any context.
 */
int exynos9810_eint_wake_query(u32 *mask);
/*
 * Linux IRQ of wake bit @bit (0x60c numbering) if that EINT is mapped,
 * 0 if not mapped, -ENODEV/-ENOENT if no armed controller or no bank owns
 * the bit. @bank/@pin (may be NULL) get the bank name and pin. Any context.
 */
int exynos9810_eint_wake_virq(unsigned int bit, const char **bank,
			      unsigned int *pin);
#else
static inline int exynos9810_eint_wake_query(u32 *mask)
{
	return -ENODEV;
}

static inline int exynos9810_eint_wake_virq(unsigned int bit, const char **bank,
					    unsigned int *pin)
{
	return -ENODEV;
}
#endif

#if IS_REACHABLE(CONFIG_EXYNOS9810_DIAGNOSTIC_MUIC)
/*
 * A fresh read of the MAX77705 USBC BC_STATUS register (0x08): the byte,
 * or -errno; -ENODEV until the MUIC driver is bound. Sleeps (I2C).
 */
int exynos9810_max77705_bc_status(void);
/*
 * integration-13: 1 while the MAX77705 USB-C roles make the phone the USB
 * host (or VBUS source), 0 not, -ENODEV without them. Sleeps (mutex).
 */
int exynos9810_max77705_otg_host(void);
/*
 * int13 r1: the same state as last published by the USB-C machine (after
 * every poll and at teardown; without dwc3's own report), lock-free for
 * syscore (interrupts off). 1 host, 0 not, -ENODEV no USB-C part.
 */
int exynos9810_max77705_otg_host_cached(void);
#else
static inline int exynos9810_max77705_bc_status(void)
{
	return -ENODEV;
}

static inline int exynos9810_max77705_otg_host(void)
{
	return -ENODEV;
}

static inline int exynos9810_max77705_otg_host_cached(void)
{
	return -ENODEV;
}
#endif

/*
 * hw6 (Documentation/crownlte/hardware-6.md section 1.4): a wake IRQ armed
 * at runtime (the touchscreen's low-power gestures) joins the required
 * EINT wake bits (DT samsung,required-eint-wake-bits): while it is added, a
 * deep sleep whose PMU 0x60c holds its bit masked is refused
 * (E9810_REF_WAKE), as for the power key. @irq must be an EINT of the armed
 * ALIVE controller. Returns the 0x60c bit, -EINVAL bad IRQ, -ENOENT not an
 * EINT with a bit, -ENODEV no armed controller. Any context.
 */
#if IS_REACHABLE(CONFIG_EXYNOS9810_SLEEP)
int exynos9810_sleep_wake_require(int irq, bool on);
#else
static inline int exynos9810_sleep_wake_require(int irq, bool on)
{
	return -ENODEV;
}
#endif

/*
 * uart-a fix3 (sleep-1.md 20.7): the current or last deep cycle went
 * through SYS_SLEEP (not refused, not an early PSCI return). It stays set
 * after that cycle until the next deep one begins, so a caller pairs it
 * with a per-cycle fact (samsung_pinctrl_sys_sleep_pin(): a pad restore
 * ran in this cycle). Any context.
 */
#if IS_REACHABLE(CONFIG_EXYNOS9810_SLEEP)
bool exynos9810_sleep_deep_slept(void);
#else
static inline bool exynos9810_sleep_deep_slept(void)
{
	return false;
}
#endif

struct device;

/*
 * wake31-a fix3 (sleep-1.md 23.8, exynos-usi.c): each suspend_noirq of an
 * Exynos9810 UART tells its USIv2 wrapper (@child's parent) whether the
 * wrapper may stop the block's clock request in this suspend: true for a
 * deep (mem) suspend of a port that is not a console (the UART masks it and
 * clears its UCON RX/TX IRQ modes first). A console port says false and is
 * left alone. The wrapper stops only after a true report of the same
 * suspend. Any other parent: nothing.
 */
#if IS_REACHABLE(CONFIG_EXYNOS_USI)
void exynos9810_usi_uart_may_stop(struct device *child, bool may_stop);
#else
static inline void exynos9810_usi_uart_may_stop(struct device *child,
						bool may_stop)
{
}
#endif

/*
 * sleep-2 display power: notifier events (after the screen went off / on;
 * 4.9 sent FB_EVENT_BLANK the same way), for the touchscreen.
 */
#define EXYNOS9810_DISPLAY_OFF	1
#define EXYNOS9810_DISPLAY_ON	2

#if IS_ENABLED(CONFIG_FB_EXYNOS9810_DPU)
struct notifier_block;
/* calls @nb with the current state (ON/OFF) before it returns, serialised with events */
int exynos9810_display_register_notifier(struct notifier_block *nb);
int exynos9810_display_unregister_notifier(struct notifier_block *nb);
/* 1 on, 0 off or failed (dark), -ENODEV no display power control */
int exynos9810_display_is_on(void);
/*
 * DECON-F for the sleep driver (DT samsung,stop-on-deep-suspend on the
 * decon node): exynos9810_dpu_deep_capable() 1 with the opt-in, 0 without,
 * -ENODEV no bound DPU; 2 with the sleep-2 display power control at the
 * domain level (the screen off powers pd-dpu off). exynos9810_dpu_deep_state() 1 stopped for this deep
 * sleep, 0 not stopped, -ENODEV no bound DPU; @fault (may be NULL) is set
 * when a stop or a restart failed (latched).
 */
int exynos9810_dpu_deep_capable(void);
/* sleep-3 R4: 1 display suspend fallback (deep vetoed), 0 not, -ENODEV no bound DPU */
int exynos9810_dpu_domain_fallback(void);
int exynos9810_dpu_deep_state(bool *fault);
/* sleep-2: DECON-F GLOBAL_CONTROL under the DPU register gate (decon_drv.c) */
int exynos9810_dpu_decon_gc(u32 *gc);
#else
struct notifier_block;
static inline int exynos9810_display_register_notifier(struct notifier_block *nb)
{
	return -ENODEV;
}

static inline int exynos9810_display_unregister_notifier(struct notifier_block *nb)
{
	return -ENODEV;
}

static inline int exynos9810_display_is_on(void)
{
	return -ENODEV;
}

static inline int exynos9810_dpu_deep_capable(void)
{
	return -ENODEV;
}

static inline int exynos9810_dpu_domain_fallback(void)
{
	return -ENODEV;
}

static inline int exynos9810_dpu_deep_state(bool *fault)
{
	if (fault)
		*fault = false;
	return -ENODEV;
}

static inline int exynos9810_dpu_decon_gc(u32 *gc)
{
	*gc = 0;
	return -ENODEV;
}
#endif

#if IS_ENABLED(CONFIG_ARM_EXYNOS9810_CPUIDLE)
/*
 * deep-b fix2 (Sol R1-2): deep idle (C2/CPD) off for the rest of the boot,
 * WFI only, when CPU0's SYS_SLEEP hand-off cannot be shown disarmed. Any
 * context (no plain printk; the reason is printed deferred).
 */
void exynos9810_cpuidle_disable_deep(const char *why);
#else
static inline void exynos9810_cpuidle_disable_deep(const char *why)
{
}
#endif

#endif /* __KERNEL__ */

#endif /* __SOC_SAMSUNG_EXYNOS9810_SLEEP_H */
