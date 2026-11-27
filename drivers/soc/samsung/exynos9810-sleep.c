// SPDX-License-Identifier: GPL-2.0-only
/*
 * Exynos 9810 (crownlte) daily system sleep, stage sleep-1: suspend-to-RAM
 * ("deep") as the 4.9 vendor kernel entered it, with a fallback to s2idle.
 *
 * Design, every gate, the hardware writes and the test plan:
 * Documentation/crownlte/sleep-1.md. Decision model (host-tested):
 * include/soc/samsung/exynos9810-sleep.h.
 *
 * 4.9 flow (K49 drivers/soc/samsung/exynos-pm.c, exynos-powermode.c):
 *  syscore suspend  exynos_prepare_sys_powerdown(SYS_SLEEP): IDLE_IP masks,
 *                   PMU 0x60c (EINT wake mask) + the SYS_SLEEP wakeup masks,
 *                   cal_pm_enter(8) (with the CPU0 GRP2 hand-off to the APM)
 *  .enter           arm_cpuidle_suspend(133) -> PSCI CPU_SUSPEND
 *                   0xc4000001, power_state 0x03000000, entry cpu_resume
 *  syscore resume   cal_pm_exit(8), or cal_pm_earlywakeup(8) when the
 *                   firmware returned to the caller; wakeup reason from
 *                   WAKEUP_STAT / EINT_PEND
 * and the CPU hotplug hooks (cal_cpu_disable/enable, cluster on/off) that
 * every non-boot CPU runs on its way down and up.
 *
 * Differences, all deliberate (sleep-1.md section 4):
 *  - .enter arms SYS_SLEEP after syscore and the final wake checks, with
 *    a stale CPU0 GRP2 event cleared first. A cancellation before PSCI
 *    and every firmware return disarm CPU0's CAL hand-off and read it
 *    back (not disarmed: fault, deep idle off for the boot).
 *  - The CAL exit (with the wake status read and the GPIO pad restore
 *    before it) and then the CL0 re-arm run in .enter right after the
 *    firmware returns, before every syscore resume: 4.9's order (its CAL
 *    exit resumed at arch_initcall, before timekeeping and the drivers),
 *    independent of probe order (sleep-1.md 26.9).
 *  - The return of the non-boot CPUs is logged ("thaw:" lines and the
 *    PSCI CPU_ON call) for a deep cycle that is not a clean sleep and
 *    for every cycle while a trial plan runs, otherwise through the log
 *    limit. A CPU that does not come back is a fault, never a sleep.
 *  - No printk with interrupts off: syscore and .enter lines are printed
 *    from process context before the first CPU_ON (e9s_notes).
 *  - "deep" is only taken when the arbiter (suspend_set_mem_arbiter())
 *    allows it; every other request runs as s2idle, the integration-10
 *    behaviour. It demotes while a USB host is attached (4.9 held the
 *    dwc3-otg wakelock), when UFS, the DPU or the TMU are not set up for a
 *    deep sleep, when the pinctrl EINT wake mask is not armed, after a
 *    latched fault and during the backoff after late refusals.
 *  - Late checks after the device suspend (.prepare), in syscore suspend
 *    and in .enter refuse (-EBUSY, nothing reaches the firmware) unless the
 *    USB and UFS PHYs are isolated, DECON-F stopped, the TMU plugin
 *    acknowledged AP_SUSPEND, the non-boot cores read powered off, the
 *    armed CAL entry read back and PMU 0x60c holds the armed mask with the
 *    required wake bits (the power key) enabled.
 *  - The PMU 0x60c write itself belongs to pinctrl (sensors S3); this
 *    driver never writes it (0x60c ownership rule, sensors-s3.md 2.2).
 *  - No AP RTC alarm (except TRIAL ONLY, below), no self-IPI, no trail,
 *    no diagnostic stages: the s1c diagnostics stay on their own
 *    branch/DTB.
 *
 * Hardware writes (sleep-1.md section 5): PMU wakeup masks 0x610/0x614/
 * 0x618/0x644 and IDLE_IP_MASK0..3 (4.9 SYS_SLEEP values, rewritten after
 * every sleep), the CAL SYS_SLEEP sequences, the CAL CPU/cluster hotplug
 * sequences, PMU 0x408/0x40c bit 24 (watchdog reset routing, cleared after
 * a sleep as 4.9's watchdog syscore resume did) and the GRP2 pending clear
 * of a dying core, and of CPU0 before the entry and in a disarm retry,
 * and the WAKEUP_STAT/WAKEUP_STAT2 clear at a deep .prepare_late (24.8).
 * TRIAL ONLY (a trial plan's deep retry, sleep-1.md 25): the SPI 422 bits of
 * WAKEUP_MASK4 for that one cycle. TRIAL ONLY (every deep cycle of a trial
 * plan, sleep-1.md 26.8): the AP RTC alarm (rtc@141E0000: INTP, ALMSEC,
 * RTCALM; never RTCCON, the time or the tick unit) and 0x610 bit 1 for that
 * one cycle. Nothing else.
 */

#define pr_fmt(fmt) "sleep: " fmt

#include <linux/alarmtimer.h>
#include <linux/bcd.h>
#include <linux/cpu.h>
#include <linux/cpuhotplug.h>
#include <linux/cpumask.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/irqdomain.h>
#include <linux/ktime.h>
#include <linux/mfd/syscon.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/of_platform.h>
#include <linux/panic.h>
#include <linux/panic_notifier.h>
#include <linux/platform_device.h>
#include <linux/pstore.h>
#include <linux/psci.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <linux/sprintf.h>
#include <linux/stdarg.h>
#include <linux/suspend.h>
#include <linux/syscore_ops.h>
#include <linux/sysfs.h>
#include <linux/timekeeping.h>
#include <linux/wakeup_reason.h>

#include <asm/arch_timer.h>
#include <asm/cpu_ops.h>
#include <asm/cputype.h>
#include <asm/smp_plat.h>
#include <asm/suspend.h>

#include <soc/samsung/cal-if.h>
#include <soc/samsung/crownlte-suspend.h>
#include <soc/samsung/crownlte-wdt.h>
#include <soc/samsung/crownlte_loglimit.h>
#include <soc/samsung/exynos9810-diagnostic-restart.h>
#include <soc/samsung/exynos9810-sleep.h>

#include "cal-if/exynos9810/flexpmu_cal_define_exynos9810.h"

#define E9S_NR_PHYCPUS			8
#define E9S_NR_CLUSTERS			2
#define E9S_SYS_SLEEP			8	/* enum sys_powerdown SYS_SLEEP */
#define E9S_PSCI_FN_CPU_SUSPEND		0xc4000001
#define E9S_PSCI_SYS_SLEEP		0x03000000
#define E9S_MAX_WMASK			8
#define E9S_MAX_PHY_PMU			4
#define E9S_XCALL_TIMEOUT_MS		200
#define E9S_DEAD_POLL_MS		2000	/* 4.9 exynos_cpu_callback() */

/* PMU (0x14060000): plain non-secure registers 4.9 reaches the same way */
#define PMU_WDT_AUTO_DISABLE		0x0408	/* bit 24: CL0 watchdog */
#define PMU_WDT_MASK_RESET		0x040c	/* bit 24: CL0 watchdog */
#define PMU_WDT_CL0_BIT			BIT(24)
#define PMU_CP_STAT			0x0038
#define PMU_IDLE_IP_MASK(n)		(0x03f0 + 4 * (n))
#define PMU_NR_IDLE_IP			4
#define E9S_IDLE_IP_MASK_SLEEP		0xffffffff	/* 4.9 init_idle_ip() */
#define PMU_RESET_SEQUENCER_CFG		0x0500	/* bit 0: DFD EDPCSR dump */
#define PMU_WAKEUP_STAT			0x0600
#define PMU_EINT_WAKEUP_MASK		0x060c
#define PMU_WAKEUP_STAT2		0x0640
#define PMU_WAKEUP_MASK4		0x0644	/* masks WAKEUP_STAT2 (4.9 wakeup-mask4) */
#define PMU_CPU_INFORM(p)		(0x0860 + 4 * (p))
#define PMU_FLEXPMU_INFORM		0x0880	/* K49 exynos-pm.c:38, read after the return */
#define PMU_EMBEDDED_G3D_STATUS		0x4044
#define PMU_EVENT_INT_EN_GRP2		0x7f08
#define PMU_CPU_STATUS_ON		0xf
#define PMU_PHY_ENABLE			BIT(0)	/* PHY control: 1 = not isolated */
/* 0x610 bit 12 reads 0 whatever is written (S0 r2 hardware evidence) */
#define E9S_WMASK_610_RO		BIT(12)

static const u16 pmu_cpu_status[E9S_NR_PHYCPUS] = {
	0x2024, 0x202c, 0x2034, 0x203c,		/* CLUSTER0 (LITTLE) CPU0..3 */
	0x2004, 0x200c, 0x2014, 0x201c,		/* CLUSTER1 (BIG) CPU0..3 */
};

/* PMU_INTR_GEN (0x14070000) */
#define INTR_GEN_EN(g)			(0x100 * (g))
#define INTR_GEN_PEND(g)		(0x100 * (g) + 0x8)
#define INTR_GEN_CLEAR(g)		(0x100 * (g) + 0xc)
#define INTR_GEN_BIT(phy)		BIT((phy) ^ 4)	/* LITTLE 4-7, BIG 0-3 */

/* GPIO_ALIVE (0x14050000): EINT_PEND of gpa0..gpa3 (read only here) */
#define ALIVE_EINT_PEND(b)		(0xa00 + 4 * (b))
#define ALIVE_NR_WAKE_BANKS		4
/* sleep-1.md 25: GPIO_ALIVE banks gpa2 (0x60) and gpq0 (0xa0), CON +0, DAT +4 */
#define ALIVE_GPA2_DAT			0x064	/* bit 3: BT_HOST_WAKE */
#define ALIVE_GPQ0_CON			0x0a0	/* BT UART: 0 RXD 1 TXD 2 RTS 3 CTS */
#define ALIVE_GPQ0_DAT			0x0a4
/* uart@10840000, the BT UART (4.9 DT interrupts = <0 422 0>) */
#define E9S_BT_UART_SPI			422

/* GIC-400 distributor (read only here) */
#define GICD_ISPENDR(n)			(0x200 + 4 * (n))
#define GICD_NR_ISPENDR			16

/*
 * deepret-a TRIAL ONLY (sleep-1.md 26.8): the AP (SoC) RTC, K49 DT
 * rtc@141E0000 "samsung,exynos8-rtc", interrupts SPI 31 (alarm) and 32
 * (tick); no driver binds it on 4.9 or 6.12. Upstream rtc-s3c.h layout, 32
 * bit accesses as suspend-s1.md's S1a/S1b used them on this phone.
 */
#define E9S_APRTC_BASE			0x141e0000
#define E9S_APRTC_SIZE			0x100
#define APRTC_INTP			0x30	/* write 1 to clear */
#define APRTC_INTP_ALM			BIT(1)
#define APRTC_RTCCON			0x40	/* read only here */
#define APRTC_RTCCON_CLKRST		BIT(3)
#define APRTC_RTCCON_TICCKSEL(v)	(((v) >> 4) & 0xf)
#define APRTC_RTCALM			0x50
#define APRTC_RTCALM_ALMEN		BIT(6)
#define APRTC_RTCALM_ARM		0x41	/* ALMEN | SECEN: the seconds alone match */
#define APRTC_ALMSEC			0x54
#define APRTC_ALMSEC_NEVER		0x7f	/* BCDSEC is 0x00..0x59: no match */
#define APRTC_BCDSEC			0x70
#define APRTC_CURTICCNT			0x90	/* free-running tick count */
#define APRTC_TICK_HZ			2048	/* TICCKSEL 4 = 32768 / 16 (S1a) */
#define APRTC_TICCKSEL_2048		4
/* PMU WAKEUP_STAT and 0x610: bit 1 is the AP RTC alarm (K49 wakeup_stat_irqno[1] = 31) */
#define E9S_WAKE_APRTC			BIT(1)
#define E9S_WAKE_EINT			BIT(0)
/* fires at least this long after the plan's PMIC RTC alarm */
#define E9S_APRTC_AFTER_S		5
/* a seconds-only alarm matches once a minute: stay well inside it */
#define E9S_APRTC_MAX_S			55

static const char * const veto_name[E9810_NR_VETO] = {
	[E9810_VETO_USB_HOST] = "usb-host",
	[E9810_VETO_USB_UNKNOWN] = "usb-unknown",
	[E9810_VETO_UFS] = "ufs",
	[E9810_VETO_DPU] = "dpu",
	[E9810_VETO_TMU] = "tmu",
	[E9810_VETO_EINT] = "eint-wake-mask",
	[E9810_VETO_FAULT] = "fault",
	[E9810_VETO_BACKOFF] = "backoff",
	[E9810_VETO_USER] = "user",
	[E9810_VETO_OTG_HOST] = "otg-host",
	[E9810_VETO_DISPLAY_DOMAIN] = "display-domain-on",
};

static const char * const ref_name[E9810_NR_REF] = {
	[E9810_REF_NONE] = "none",
	[E9810_REF_USB_PHY] = "usb-phy-not-isolated",
	[E9810_REF_UFS_PHY] = "ufs-phy-not-isolated",
	[E9810_REF_DPU] = "decon-not-stopped",
	[E9810_REF_TMU] = "tmu-no-ap-suspend-ack",
	[E9810_REF_WAKE] = "required-wake-bit-masked",
	[E9810_REF_CP] = "cp-reset",
	[E9810_REF_CORES] = "core-still-powered",
	[E9810_REF_CAL] = "cal-enter",
	[E9810_REF_WDT] = "watchdog-state",
	[E9810_REF_EINT_RB] = "0x60c-not-armed-mask",
	[E9810_REF_STATE] = "not-cpu0-alone",
	[E9810_REF_SYSCORE] = "later-syscore-failed",
	[E9810_REF_OTG_HOST] = "otg-host-after-arbitration",
	[E9810_REF_PADS] = "gpio-pad-snapshot-incomplete",
	[E9810_REF_RESTART] = "no-restart-route",
};

static const char * const fault_name[E9810_NR_FAULT] = {
	[E9810_FAULT_TMU_RESUME] = "tmu-ap-resume",
	[E9810_FAULT_DPU] = "decon-stop-restart",
	[E9810_FAULT_CAL_EXIT] = "cal-exit",
	[E9810_FAULT_PSCI] = "psci-error",
	[E9810_FAULT_CORE] = "core-stayed-on",
	[E9810_FAULT_WDT_ROUTE] = "wdt-routing",
	[E9810_FAULT_HOOKS] = "hotplug-hook",
	[E9810_FAULT_THAW] = "cpu-not-back",
	[E9810_FAULT_DISARM] = "cpu0-disarm",
	[E9810_FAULT_PADS] = "gpio-pads-not-restored",
};

struct e9s_hp {
	u32 down, up;
	int down_ret, up_ret;
	u32 stale_grp2;
	/* CNTPCT of the last bring-up: before CPU_ON, STARTING entry/return */
	u64 prep_cnt, start_in_cnt, start_out_cnt;
};

/* One deep cycle, from .begin to .end (only the suspend task writes it). */
struct e9s_cycle {
	bool deep;			/* .begin saw PM_SUSPEND_MEM */
	enum e9810_refusal refusal;
	bool syscore_ready;		/* our syscore checks passed */
	bool enter_called;
	bool smc;			/* the finisher issued the SMC */
	bool early;			/* firmware returned to the caller */
	bool slept;			/* back through cpu_resume */
	int psci_ret;
	int cal_ret;			/* exit/earlywakeup result */
	u32 wmask_60c;			/* 0x60c at .enter */
	u32 wakeup_stat, wakeup_stat2;
	u32 eint_pend[ALIVE_NR_WAKE_BANKS];
	/*
	 * sleep-1.md 24.8: WAKEUP_STAT/STAT2 around the clear at
	 * .prepare_late; late: read at .enter right before the call
	 */
	u32 ws_pre[2], ws_zero[2], ws_back[2], ws_late[2];
	u32 inform0, grp2_en, m610;
	u32 grp2_pend, ev_grp2;		/* GRP2 pending, PMU 0x7f08 after the entry */
	u64 cnt0, cnt1;			/* CNTPCT around the SMC */
	bool wdt_armed;			/* int16: CL0 watchdog armed at .enter */
	unsigned int wdt_timeout;	/* its timeout then, seconds */
	/* sleep-1.md 26, 26.9: s3c2410wdt_crownlte_deep_return() after the CAL exit */
	int wdt_back;			/* 1 re-armed, 0 kept, -EIO not proven, <0 not done */
	u32 wdt_found;			/* WTCON found then */
	struct crownlte_wdt_proof wdt_proof;	/* its read back (routing, WTCNT twice) */
	bool ll;			/* the log limit allowed the CPU_SUSPEND line */
	bool thaw_log;			/* log the non-boot CPUs' return */
	int core_step;			/* suspend_syscore_step() when .enter was skipped */
	u32 online_before;		/* CPUs online at .prepare (bit per CPU) */
	u32 cpus_missing;		/* of those, not online at .wake */
	/* sleep-1.md 20, 20.6: GPIO pads of the domains SYS_SLEEP resets */
	int pads_saved;			/* banks in the .enter snapshot */
	int pads_restored;		/* banks written back before the CAL exit, or -errno */
	struct e9810_pad_stat pad_save;	/* the snapshot, per controller */
	struct e9810_pad_stat pad_rest;	/* the restore, per controller */
	struct e9810_pad_stat pad_late;	/* 20.8: outputs' DAT after the release */
	bool pads_restart;		/* restore incomplete: restart at .wake */
	/* sleep-1.md 25: the wake status across the entry window, read only */
	bool win_on;			/* .prepare_late to syscore resume or .wake */
	struct e9810_win win;
	u32 win_gpq0_con, win_gpq0_dat, win_gpa2_dat;	/* at the call */
	u32 trial_m644;			/* TRIAL ONLY: WAKEUP_MASK4 bits added */
	u32 trial_m644_was;		/* TRIAL ONLY: WAKEUP_MASK4 before them */
	/* sleep-1.md 26.8, TRIAL ONLY: the AP RTC alarm as a second wake */
	u32 trial_m610;			/* 0x610 bits cleared for this cycle (bit 1) */
	u32 trial_m610_was;		/* 0x610 before that */
	bool aprtc_armed;		/* armed at .prepare_late, not yet taken back */
	bool aprtc_back;		/* taken back: the fields below are valid */
	unsigned int aprtc_s;		/* armed for +s seconds (BCDSEC match) */
	u32 aprtc_con, aprtc_sec0, aprtc_alm, aprtc_tick0;	/* at the arming */
	u32 aprtc_intp, aprtc_sec1, aprtc_tick1;	/* when taken back */
	int aprtc_off;			/* the disarm: 0 verified, -EIO not */
	bool aprtc_in_resume;		/* taken back after the CAL exit */
};

#define E9S_PLAN_MAX		4
#define E9S_PLAN_ATTEMPTS	3

static struct e9s {
	struct device *dev;
	struct regmap *pmu;
	void __iomem *intr_gen, *alive, *gicd;
	void __iomem *decon;		/* DECON-F, read only (Sol R1-S2) */
	struct irq_domain *gic_domain;

	unsigned int phycpu[NR_CPUS];
	unsigned int cluster_of[NR_CPUS];
	struct cpumask cluster_cpus[E9S_NR_CLUSTERS];

	/* DT */
	u32 sleep_mode, psci_state;
	u32 nr_wmask, wmask_off[E9S_MAX_WMASK], wmask_val[E9S_MAX_WMASK];
	u32 wakeup_irqno[32];
	u32 wakeup2_irqno[32];		/* WAKEUP_STAT2 bits (sleep-1.md 23) */
	u32 required_wake;		/* 0x60c bits that must be wake-enabled */
	u32 nr_usb_phy, usb_phy_off[E9S_MAX_PHY_PMU];
	u32 ufs_phy_off;
	bool has_ufs_phy;
	bool sleep_with_cp_off;
	bool deep_default;
	u32 dpu_status_off;		/* PMU DPU_STATUS */
	bool display_trial;		/* samsung,deep-display-retention-trial */
	/* int16 unattended sleep test, trial DTBs only (section "trial" below) */
	bool trial_usb_host_ok;		/* samsung,trial-deep-on-usb-host */
	unsigned int plan_n;		/* samsung,trial-sleep-plan steps, 0: none */
	u32 plan_mode[E9S_PLAN_MAX], plan_s[E9S_PLAN_MAX];
	/*
	 * sleep-1.md 26.8, TRIAL ONLY: the AP RTC, mapped only with a plan.
	 * aprtc_owned: an alarm may be armed (set before the first write,
	 * cleared on a verified disarm; the panic notifier disarms while set).
	 * aprtc_stuck: a disarm did not verify, no more arming this boot.
	 * aprtc_apb_off (fix2, Sol R1-3, sleep-1.md 26.9): its APB clock
	 * (CMU_APM, the APBIF_RTC Q-channel the CAL saves and restores) is
	 * not known to be on: set right before every firmware call, cleared
	 * by a CAL exit or earlywakeup that returned 0 and when no call was
	 * made. While set nothing reads or writes the AP RTC (the take-back,
	 * the panic notifier, the arming): a failed CAL exit leaves it so for
	 * the boot, and an armed alarm stays armed (sleep-1.md 26.9).
	 */
	void __iomem *aprtc;
	bool aprtc_owned, aprtc_stuck, aprtc_apb_off;
	struct device_node *ufs_np;	/* NULL: no UFS host in the DT */

	/* policy (arb_lock) */
	struct mutex arb_lock;
	struct e9810_policy pol;
	unsigned int last_vetoes;
	bool user_allowed;
	u32 cnt_deep_req, cnt_demoted, cnt_veto[E9810_NR_VETO];
	u32 cnt_slept, cnt_early, cnt_aborted, cnt_refused, cnt_s2idle;
	u32 cnt_thaw_fault;
	u32 cnt_ref[E9810_NR_REF];
	u64 slept_ticks;		/* CNTPCT ticks spent in sleeps */
	enum e9810_refusal last_refusal;

	/* the cycle in progress and the last finished one (for sysfs) */
	struct e9s_cycle cyc, last;
	bool hooks_ok;
	int dyn_dead_state;
} e9s;

/*
 * hw6: runtime-required EINT wake bits (exynos9810_sleep_wake_require()),
 * on top of the DT's e9s.required_wake. Any context.
 */
static atomic_t e9s_required_dyn = ATOMIC_INIT(0);

static u32 e9s_required(void)
{
	return e9s.required_wake | (u32)atomic_read(&e9s_required_dyn);
}

int exynos9810_sleep_wake_require(int irq, bool on)
{
	unsigned int bit;
	int v;

	if (irq <= 0)
		return -EINVAL;
	for (bit = 0; bit < 32; bit++) {
		v = exynos9810_eint_wake_virq(bit, NULL, NULL);
		if (v == -ENODEV)
			return -ENODEV;
		if (v == irq)
			break;
	}
	if (bit == 32)
		return -ENOENT;
	if (on)
		atomic_or(BIT(bit), &e9s_required_dyn);
	else
		atomic_andnot(BIT(bit), &e9s_required_dyn);
	return bit;
}
EXPORT_SYMBOL_GPL(exynos9810_sleep_wake_require);

/*
 * uart-a fix3 (Sol R2-3, sleep-1.md 20.7): the current or last deep cycle
 * went through SYS_SLEEP (the firmware call returned from the sleep, not
 * an early return). Set in .enter, cleared at the next deep .begin; only
 * the suspend task writes it.
 */
bool exynos9810_sleep_deep_slept(void)
{
	return READ_ONCE(e9s.cyc.slept);
}
EXPORT_SYMBOL_GPL(exynos9810_sleep_deep_slept);

static DEFINE_PER_CPU(struct e9s_hp, e9s_hp);
/* faults seen in any context, folded into e9s.pol under arb_lock */
static atomic_t e9s_pending_faults = ATOMIC_INIT(0);

static struct crownlte_loglimit e9s_ll =
	CROWNLTE_LOGLIMIT_INIT("exynos9810 sleep cycle lines", 32);
/* sleep-1.md 24.8: one line per deep cycle, about as many as e9s_ll's */
static struct crownlte_loglimit e9s_wclr_ll =
	CROWNLTE_LOGLIMIT_INIT("exynos9810 sleep wake status clear lines", 16);
/* sleep-1.md 25: one window line per deep cycle that reached .prepare_late */
static struct crownlte_loglimit e9s_win_ll =
	CROWNLTE_LOGLIMIT_INIT("exynos9810 sleep wake status window lines", 16);

static u32 pmu_rd(u32 off)
{
	u32 v = 0;

	regmap_read(e9s.pmu, off, &v);
	return v;
}

static int pmu_wr(u32 off, u32 val)
{
	return regmap_write(e9s.pmu, off, val);
}

/*
 * wakewin-a (sleep-1.md 25): keep one point of the entry window. Only the
 * suspend task calls these (the CPU-down point runs on it too), any
 * interrupt state; reads only.
 */
static void e9s_win_put(unsigned int pt, unsigned int arg, u32 s0, u32 s1)
{
	struct e9810_win *w = &e9s.cyc.win;

	if (w->n < E9810_WIN_MAX) {
		w->pt[w->n] = pt;
		w->arg[w->n] = arg;
		w->st[w->n][0] = s0;
		w->st[w->n][1] = s1;
	}
	w->n++;
}

static void e9s_win_rec(unsigned int pt, unsigned int arg)
{
	if (READ_ONCE(e9s.cyc.win_on))
		e9s_win_put(pt, arg, pmu_rd(PMU_WAKEUP_STAT),
			    pmu_rd(PMU_WAKEUP_STAT2));
}

static u64 boot_ms(void)
{
	return ktime_to_ms(ktime_get_boottime());
}

/*
 * deep-b fix2 (Sol R1-5): no printk with interrupts off. A synchronous
 * printk flushes every legacy console from the caller; with
 * no_console_suspend a Samsung UART console that stalls would hang CPU0 in
 * its unbounded TX poll (samsung_tty.c). Syscore suspend/resume and .enter
 * format their lines into this buffer (vsnprintf only), and
 * e9s_notes_flush() prints them in order from process context: the first
 * thaw BP prepare (before the first PSCI CPU_ON, so the pstore console has
 * them before the riskiest step), else .wake, else .end. Only the suspend
 * task writes or flushes it, and only CPU0 is online while it writes.
 */
#define E9S_NOTES		16
#define E9S_NOTE_LEN		232

static struct {
	unsigned int n, dropped;
	bool err[E9S_NOTES];
	char text[E9S_NOTES][E9S_NOTE_LEN];
} e9s_notes;

static __printf(2, 3) void e9s_note(bool err, const char *fmt, ...)
{
	va_list ap;

	if (e9s_notes.n >= E9S_NOTES) {
		e9s_notes.dropped++;
		return;
	}
	e9s_notes.err[e9s_notes.n] = err;
	va_start(ap, fmt);
	vsnprintf(e9s_notes.text[e9s_notes.n], E9S_NOTE_LEN, fmt, ap);
	va_end(ap);
	e9s_notes.n++;
}

static void e9s_notes_flush(void)
{
	unsigned int i;

	for (i = 0; i < e9s_notes.n; i++) {
		if (e9s_notes.err[i])
			pr_err("%s", e9s_notes.text[i]);
		else
			pr_info("%s", e9s_notes.text[i]);
	}
	if (e9s_notes.dropped)
		pr_err("%u more lines of this cycle dropped\n",
		       e9s_notes.dropped);
	e9s_notes.n = 0;
	e9s_notes.dropped = 0;
}

/* ------------------------------------------------------------------------ */
/* Bounded cross-CPU calls (probe only)                                     */
/* ------------------------------------------------------------------------ */

struct e9s_xcall {
	call_single_data_t csd;
	void (*fn)(struct e9s_xcall *x);
	u64 val;
	int ret;
	unsigned long done;
};

static void e9s_xcall_run(void *info)
{
	struct e9s_xcall *x = info;

	x->fn(x);
	smp_store_release(&x->done, 1);
}

/* Asynchronous, waited for at most E9S_XCALL_TIMEOUT_MS; leaked on timeout. */
static int e9s_xcall(unsigned int cpu, void (*fn)(struct e9s_xcall *x),
		     u64 *val, int *ret)
{
	struct e9s_xcall *x = kzalloc(sizeof(*x), GFP_KERNEL);
	u64 t0 = ktime_get_ns();
	int err;

	if (!x)
		return -ENOMEM;
	x->fn = fn;
	INIT_CSD(&x->csd, e9s_xcall_run, x);
	err = smp_call_function_single_async(cpu, &x->csd);
	if (err) {
		kfree(x);
		return err;
	}
	while (!smp_load_acquire(&x->done)) {
		if (ktime_get_ns() - t0 > E9S_XCALL_TIMEOUT_MS * NSEC_PER_MSEC) {
			pr_err("cpu%u did not answer a cross-CPU call within %u ms\n",
			       cpu, E9S_XCALL_TIMEOUT_MS);
			return -ETIMEDOUT;
		}
		usleep_range(100, 200);
	}
	if (val)
		*val = x->val;
	if (ret)
		*ret = x->ret;
	kfree(x);
	return 0;
}

/* ------------------------------------------------------------------------ */
/* CPU hotplug hooks (4.9 exynos_hotplug_{in,out}_callback), as suspend S0  */
/* ------------------------------------------------------------------------ */

static void e9s_fault(unsigned int f)
{
	/* any context; folded into the policy at .end (or the next decision) */
	atomic_or(BIT(f), &e9s_pending_faults);
}

static bool e9s_cluster_has_online(unsigned int cpu)
{
	unsigned int c;

	for_each_cpu(c, &e9s.cluster_cpus[e9s.cluster_of[cpu]])
		if (c != cpu && cpu_online(c))
			return true;
	return false;
}

/* STARTING teardown on the dying CPU, interrupts off (S0 e9810_cpu_dying) */
static int e9s_cpu_dying(unsigned int cpu)
{
	struct e9s_hp *hp = this_cpu_ptr(&e9s_hp);
	unsigned int phy = e9s.phycpu[cpu];
	u32 bit = INTR_GEN_BIT(phy);

	if (readl(e9s.intr_gen + INTR_GEN_PEND(2)) & bit) {
		writel(bit, e9s.intr_gen + INTR_GEN_CLEAR(2));
		hp->stale_grp2++;
	}
	hp->down_ret = cal_cpu_disable(phy);
	if (!e9s_cluster_has_online(cpu)) {
		int ret = cal_cluster_disable(e9s.cluster_of[cpu]);

		if (ret && !hp->down_ret)
			hp->down_ret = ret;
	}
	if (hp->down_ret)
		e9s_fault(E9810_FAULT_HOOKS);
	hp->down++;
	return 0;
}

/*
 * The return of the non-boot CPUs is logged for this cycle. Set from
 * .prepare of a deep cycle, decided in syscore resume, cleared by .wake
 * and .end. Also switches the PSCI CPU_ON result line (psci.c).
 */
static bool e9s_thaw_logging(void)
{
	return READ_ONCE(e9s.cyc.thaw_log);
}

static void e9s_thaw_log_set(bool on)
{
	WRITE_ONCE(e9s.cyc.thaw_log, on);
	WRITE_ONCE(psci_cpu_boot_log, on);
}

/* CNTPCT ticks from @t0 to @t1 in us; 0 if @t0 is unset or not before @t1 */
static u64 e9s_ticks_us(u64 t0, u64 t1)
{
	u32 khz = arch_timer_get_cntfrq() / 1000;

	if (!t0 || t1 <= t0 || !khz)
		return 0;
	return div_u64((t1 - t0) * 1000, khz);
}

/*
 * BP prepare, on the control CPU (process context) before the PSCI CPU_ON
 * of @cpu; more hotplug work (irq_lock_sparse(), ...) runs between this
 * line and the call. A hang after "psci: CPUN CPU_ON call" and before
 * "psci: CPUN CPU_ON returned" is in the firmware call; after that and
 * before "thaw: cpuN online", in the secondary's boot (.wake prints its
 * STARTING record only if the control CPU gets there). The first call of a
 * thaw prints the lines the cycle recorded with interrupts off.
 */
static int e9s_cpu_prepare_up(unsigned int cpu)
{
	struct e9s_hp *hp = per_cpu_ptr(&e9s_hp, cpu);
	unsigned int phy = e9s.phycpu[cpu], phy0 = e9s.phycpu[0];
	u32 status = pmu_cpu_status[phy];

	e9s_notes_flush();
	hp->prep_cnt = __arch_counter_get_cntpct();
	hp->start_in_cnt = 0;
	hp->start_out_cnt = 0;
	if (e9s_thaw_logging())
		pr_info("thaw: cpu%u CPU_ON next (phy %u%s): cfg=%#x status=%#x INFORM=%#x; cpu0 INFORM=%#x; GRP2 en/pend=%#x/%#x EVENT_INT_EN_GRP2=%#x\n",
			cpu, phy,
			e9s_cluster_has_online(cpu) ? "" : ", cluster empty",
			pmu_rd(status - 4), pmu_rd(status),
			pmu_rd(PMU_CPU_INFORM(phy)),
			pmu_rd(PMU_CPU_INFORM(phy0)),
			readl(e9s.intr_gen + INTR_GEN_EN(2)),
			readl(e9s.intr_gen + INTR_GEN_PEND(2)),
			pmu_rd(PMU_EVENT_INT_EN_GRP2));
	return 0;
}

/*
 * STARTING startup on the incoming CPU, interrupts off, not online yet: no
 * printk. The timestamps are printed later by an online CPU.
 */
static int e9s_cpu_starting(unsigned int cpu)
{
	struct e9s_hp *hp = this_cpu_ptr(&e9s_hp);
	unsigned int phy = e9s.phycpu[cpu];
	int ret = 0;

	hp->start_in_cnt = __arch_counter_get_cntpct();
	if (!e9s_cluster_has_online(cpu))
		ret = cal_cluster_enable(e9s.cluster_of[cpu]);
	hp->up_ret = cal_cpu_enable(phy);
	if (ret && !hp->up_ret)
		hp->up_ret = ret;
	if (hp->up_ret)
		e9s_fault(E9810_FAULT_HOOKS);
	hp->up++;
	hp->start_out_cnt = __arch_counter_get_cntpct();
	return 0;
}

/* AP_ONLINE_DYN startup, on @cpu itself once it is online (IRQs on). */
static int e9s_cpu_online(unsigned int cpu)
{
	struct e9s_hp *hp = per_cpu_ptr(&e9s_hp, cpu);
	unsigned int phy = e9s.phycpu[cpu];

	if (!e9s_thaw_logging())
		return 0;
	pr_info("thaw: cpu%u online: STARTING CAL ret %d (entered +%llu us, returned +%llu us after CPU_ON next), now +%llu us; INFORM=%#x GRP2 en/pend=%#x/%#x EVENT_INT_EN_GRP2=%#x\n",
		cpu, hp->up_ret, e9s_ticks_us(hp->prep_cnt, hp->start_in_cnt),
		e9s_ticks_us(hp->prep_cnt, hp->start_out_cnt),
		e9s_ticks_us(hp->prep_cnt, __arch_counter_get_cntpct()),
		pmu_rd(PMU_CPU_INFORM(phy)),
		readl(e9s.intr_gen + INTR_GEN_EN(2)),
		readl(e9s.intr_gen + INTR_GEN_PEND(2)),
		pmu_rd(PMU_EVENT_INT_EN_GRP2));
	return 0;
}

/*
 * BP teardown after CPU_DEAD: the PMU must report the core powered off.
 * 4.9 BUG()s after 2 s; here a core that stays on latches a fault (no
 * further deep sleep this boot) and syscore suspend refuses.
 */
static int e9s_cpu_dead(unsigned int cpu)
{
	unsigned int phy = e9s.phycpu[cpu];
	u64 t0 = ktime_get_ns();
	u32 st;

	for (;;) {
		st = pmu_rd(pmu_cpu_status[phy]);
		if (!(st & PMU_CPU_STATUS_ON)) {
			e9s_win_rec(E9810_WIN_CPU, cpu);	/* sleep-1.md 25 */
			return 0;
		}
		if (ktime_get_ns() - t0 > E9S_DEAD_POLL_MS * NSEC_PER_MSEC)
			break;
		usleep_range(50, 100);
	}
	e9s_fault(E9810_FAULT_CORE);
	pr_err("cpu%u (phy %u) still powered %u ms after CPU_DEAD: status=%#x inform=%#x; deep sleep off for this boot\n",
	       cpu, phy, E9S_DEAD_POLL_MS, st, pmu_rd(PMU_CPU_INFORM(phy)));
	return 0;
}

static void e9s_reset_hooks_local(struct e9s_xcall *x)
{
	x->ret = cal_cpu_enable(e9s.phycpu[smp_processor_id()]);
}

static void e9s_read_mpidr(struct e9s_xcall *x)
{
	x->val = read_cpuid_mpidr();
}

/* 4.9 linear_phycpu(): A55 MPIDRs carry the MT bit, Mongoose ones do not. */
static unsigned int e9s_linear_phycpu(u64 mpidr)
{
	unsigned int lvl = (mpidr & MPIDR_MT_BITMASK) ? 1 : 0;

	return (MPIDR_AFFINITY_LEVEL(mpidr, (1 + lvl)) << 2) |
		MPIDR_AFFINITY_LEVEL(mpidr, lvl);
}

/* As suspend S0 e9810_init_topology(); caller holds cpus_read_lock(). */
static const char *e9s_init_topology(void)
{
	unsigned long seen = 0;
	unsigned int cpu;

	if (nr_cpu_ids != E9S_NR_PHYCPUS)
		return "not 8 possible CPUs";
	for_each_possible_cpu(cpu) {
		u64 hwid = cpu_logical_map(cpu), live = 0;
		unsigned int aff0 = MPIDR_AFFINITY_LEVEL(hwid, 0);
		unsigned int aff1 = MPIDR_AFFINITY_LEVEL(hwid, 1);
		unsigned int phy = (aff1 << 2) | aff0;

		if ((hwid & ~0xffffULL) || aff0 > 3 ||
		    aff1 >= E9S_NR_CLUSTERS || (seen & BIT(phy)))
			return "unexpected cpu reg/MPIDR layout";
		seen |= BIT(phy);
		e9s.phycpu[cpu] = phy;
		e9s.cluster_of[cpu] = aff1;
		cpumask_set_cpu(cpu, &e9s.cluster_cpus[aff1]);
		if (!cpu_online(cpu))
			return "a CPU is offline at probe";
		if (e9s_xcall(cpu, e9s_read_mpidr, &live, NULL))
			return "MPIDR read IPI failed or timed out";
		if (e9s_linear_phycpu(live) != phy)
			return "live MPIDR does not match DT reg";
		if (e9s.cluster_of[cpu] != cpu / 4)
			return "logical CPUs are not cpu0-3 LITTLE, cpu4-7 BIG";
	}
	return NULL;
}

static const char *e9s_setup_hooks(void)
{
	unsigned int cpu;
	int ret;

	if (pmu_rd(PMU_RESET_SEQUENCER_CFG) & BIT(0))
		return "DFD EDPCSR dump enabled: big_reset_control() not ported";
	for_each_online_cpu(cpu) {
		int r = -EIO;

		if (e9s_xcall(cpu, e9s_reset_hooks_local, NULL, &r) || r)
			return "hook reset (cal_cpu_enable) failed or timed out";
	}
	/* the caller holds cpus_read_lock() */
	ret = cpuhp_setup_state_nocalls_cpuslocked(CPUHP_AP_EXYNOS9810_CPU_POWER_STARTING,
						   "soc/exynos9810-sleep:power",
						   e9s_cpu_starting, e9s_cpu_dying);
	if (ret)
		return "cpuhp STARTING state busy";
	ret = cpuhp_setup_state_nocalls_cpuslocked(CPUHP_BP_PREPARE_DYN,
						   "soc/exynos9810-sleep:prepare",
						   e9s_cpu_prepare_up, e9s_cpu_dead);
	if (ret < 0) {
		cpuhp_remove_state_nocalls_cpuslocked(CPUHP_AP_EXYNOS9810_CPU_POWER_STARTING);
		return "cpuhp dead state failed";
	}
	e9s.dyn_dead_state = ret;
	/* thaw lines only: deep sleep does not depend on this state */
	ret = cpuhp_setup_state_nocalls_cpuslocked(CPUHP_AP_ONLINE_DYN,
						   "soc/exynos9810-sleep:online",
						   e9s_cpu_online, NULL);
	if (ret < 0)
		pr_warn("thaw: no per-CPU online lines (cpuhp online state %d)\n",
			ret);
	e9s.hooks_ok = true;
	return NULL;
}

/* ------------------------------------------------------------------------ */
/* Arbiter: deep or s2idle, before anything is suspended                    */
/* ------------------------------------------------------------------------ */

/*
 * Sol R1-S2: the display hardware itself, independent of the DPU driver
 * (SBoot's adopt-mode scanout runs whether a driver is bound or not). DPU
 * domain off = nothing scans out; fully on = DECON-F GLOBAL_CONTROL decides;
 * partly on (in transition) = counted as scanning, DECON not read. Read
 * only; any context.
 */
static void e9s_display_hw(int *domain_on, int *scanning, u32 *gc_out)
{
	u32 st = pmu_rd(e9s.dpu_status_off) & 0xf, gc = 0;
	int r;

	*domain_on = st != 0;
	*scanning = st != 0;
	if (st == 0xf) {
		/*
		 * sleep-2: through the DPU driver's register gate when it can
		 * power the domain off (a screen off between the status read
		 * and this read); 0 = being powered off, DECON already stopped.
		 */
		r = exynos9810_dpu_decon_gc(&gc);
		if (r == -ENODEV)
			gc = readl(e9s.decon);
		*scanning = r == 0 ? 0 : e9810_decon_scanning(gc);
	}
	if (gc_out)
		*gc_out = gc;
}

/* 1: deep-safe UFS or no UFS host in the DT; 0: not */
static int e9s_ufs_ok(void)
{
	struct platform_device *pdev;
	int ok;

	if (!e9s.ufs_np)
		return 1;
	if (!of_property_read_bool(e9s.ufs_np, "crownlte,deep-sleep-link-off"))
		return 0;
	pdev = of_find_device_by_node(e9s.ufs_np);
	if (!pdev)
		return 0;
	/*
	 * Bound: its system suspend runs; unbound: the boot loader's link.
	 * A prediction only (no device lock: a bind in progress must not
	 * stall the suspend request); .prepare reads the PHY isolation.
	 */
	ok = !!READ_ONCE(pdev->dev.driver);
	put_device(&pdev->dev);
	return ok;
}

static void e9s_gather(struct e9810_inputs *in)
{
	int dom, scan;
	u32 mask;

	in->bc_status = exynos9810_max77705_bc_status();
	in->otg_host = exynos9810_max77705_otg_host();
	/* sleep-3 R4 (Sol R4-S6): display suspend fallback, pd-dpu stuck on */
	in->dpu_fallback = exynos9810_dpu_domain_fallback() > 0;
	in->ufs_ok = e9s_ufs_ok();
	/* Sol R1-S2/S3: hardware read; a running display needs the trial + a bound DPU */
	e9s_display_hw(&dom, &scan, NULL);
	in->dpu_ok = e9810_display_arbiter_ok(dom, scan,
					      exynos9810_dpu_deep_capable(),
					      e9s.display_trial);
	in->tmu_ok = exynos9810_acpm_tmu_suspend_configured();
	in->eint_armed = !exynos9810_eint_wake_query(&mask);
}

static void e9s_fold_faults_locked(void)
{
	unsigned int f = atomic_xchg(&e9s_pending_faults, 0);
	unsigned int i;

	if (!f)
		return;
	f &= ~e9s.pol.faults;
	e9s.pol.faults |= f;
	for (i = 0; i < E9810_NR_FAULT; i++)
		if (f & BIT(i))
			pr_err("fault latched: %s: no further deep sleep this boot (s2idle only)\n",
			       fault_name[i]);
}

static bool e9s_plan_force_s2idle(void);

static suspend_state_t e9s_arbiter(void)
{
	struct e9810_inputs in = { };
	unsigned int v, i;
	u64 now;

	e9s_gather(&in);
	mutex_lock(&e9s.arb_lock);
	e9s_fold_faults_locked();
	in.user_allowed = e9s.user_allowed;
	/* trial plan: an s2idle step is a deep request turned down as "user" */
	if (e9s_plan_force_s2idle())
		in.user_allowed = 0;
	now = boot_ms();
	v = e9810_sleep_vetoes(&e9s.pol, &in, now);
	/* trial only: deep with a USB host attached (the link drops while asleep) */
	if (e9s.trial_usb_host_ok)
		v &= ~(1U << E9810_VETO_USB_HOST);
	e9s.cnt_deep_req++;
	if (v) {
		e9s.cnt_demoted++;
		for (i = 0; i < E9810_NR_VETO; i++)
			if (v & BIT(i))
				e9s.cnt_veto[i]++;
	}
	/* log changes of the veto set, not every request */
	if (v != e9s.last_vetoes) {
		char buf[160];
		int n = 0;

		buf[0] = '\0';
		for (i = 0; i < E9810_NR_VETO; i++)
			if (v & BIT(i))
				n += scnprintf(buf + n, sizeof(buf) - n, "%s%s",
					       n ? "," : "", veto_name[i]);
		pr_info("deep request: %s%s (BC_STATUS %d, OTG host %d, backoff %u ms left)\n",
			v ? "s2idle instead, vetoes " : "deep allowed",
			buf, in.bc_status, in.otg_host,
			e9s.pol.backoff_until_ms > now ?
			(unsigned int)(e9s.pol.backoff_until_ms - now) : 0);
		e9s.last_vetoes = v;
	}
	mutex_unlock(&e9s.arb_lock);
	return v ? PM_SUSPEND_TO_IDLE : PM_SUSPEND_MEM;
}

/* ------------------------------------------------------------------------ */
/* Platform suspend ops                                                     */
/* ------------------------------------------------------------------------ */

static void e9s_refuse(enum e9810_refusal r)
{
	if (e9s.cyc.refusal == E9810_REF_NONE)
		e9s.cyc.refusal = r;
}

/* Called for s2idle too (kernel/power/suspend.c platform_suspend_begin()). */
static int e9s_begin(suspend_state_t state)
{
	memset(&e9s.cyc, 0, sizeof(e9s.cyc));
	e9s.cyc.deep = state == PM_SUSPEND_MEM;
	return 0;
}

/* 1: every PMU PHY control in @off has the enable bit clear (isolated) */
static bool e9s_phys_isolated(const u32 *off, unsigned int n, u32 *bad)
{
	unsigned int i;

	for (i = 0; i < n; i++) {
		u32 v = pmu_rd(off[i]);

		if (v & PMU_PHY_ENABLE) {
			*bad = off[i] << 16 | (v & 0xffff);
			return false;
		}
	}
	return true;
}

/*
 * A deep cycle logs the non-boot CPUs' return unless syscore resume finds
 * a clean sleep: CPUs that come back without syscore resume (a failed
 * disable or a refused syscore suspend) are logged. Before the non-boot
 * CPUs go down: no bring-up runs concurrently.
 */
static void e9s_thaw_begin(void)
{
	unsigned int cpu;

	e9s.cyc.online_before = 0;
	for_each_possible_cpu(cpu) {
		struct e9s_hp *hp = per_cpu_ptr(&e9s_hp, cpu);

		hp->prep_cnt = 0;
		hp->start_in_cnt = 0;
		hp->start_out_cnt = 0;
		if (cpu_online(cpu))
			e9s.cyc.online_before |= BIT(cpu);
	}
	e9s_thaw_log_set(true);
}

static bool e9s_plan_running(void);
static bool e9s_plan_deep_retry(void);
static bool e9s_plan_deep_step(void);
static s64 e9s_plan_alarm_left_ns(void);

/*
 * Syscore resume, before the thaw: every cycle while a trial plan runs
 * (not after it is done) and every deep cycle that is not a clean sleep; a
 * clean sleep as the cycle log limit allowed its CPU_SUSPEND line (.enter).
 */
static void e9s_thaw_log_decide(bool cal_ok)
{
	struct e9s_cycle *c = &e9s.cyc;

	e9s_thaw_log_set(e9810_thaw_log_always(e9s_plan_running(), c->refusal,
					       c->slept, cal_ok) || c->ll);
}

/*
 * fix2 (Sol R1-1, sleep-1.md 20.6): deep only while a failed GPIO pad
 * restore can end in a restart (e9s_pads_restart()): the checked emergency
 * restart of the diagnostic restart driver must be able to run (context
 * published, CAL up, same chip revision, normal boot reasons, DFD dump
 * off). Process context (the check takes a mutex).
 * fix3 (Sol R2-2, 20.7): also no CPU reset disable from SWRESET pending
 * (PMU 0x41c, in the restart check: a SWRESET would reset no CPU and
 * machine_restart() halt), and the CL0 backstop that e9s_pads_restart()
 * arms first must be able to reset (s3c2410wdt_crownlte_backstop_check()),
 * so a restart that does not happen still ends in a reset.
 */
static bool e9s_restart_route_ok(void)
{
	const char *why = exynos9810_diagnostic_restart_check();

	if (!why)
		why = s3c2410wdt_crownlte_backstop_check(NULL);
	if (!why)
		return true;
	pr_err("deep refused: no checked restart route for a failed GPIO pad restore (%s)\n",
	       why);
	e9s_refuse(E9810_REF_RESTART);
	return false;
}

/*
 * After dpm_suspend() (every device's .suspend ran), before the late and
 * noirq phases. Deep only. A refusal aborts the suspend with -EBUSY.
 */
static int e9s_prepare(void)
{
	bool dpu_fault = false;
	u32 bad = 0, reply[4] = { }, gc = 0;
	int dom, scan, otg;

	if (!e9s.cyc.deep)
		return 0;
	e9s_thaw_begin();
	if (!e9s_restart_route_ok())
		return -EBUSY;
	/*
	 * int13 r1 (Sol R1-S1): the arbitration's host snapshot can be stale:
	 * a USB-C poll before the freeze may have requested host mode for a
	 * self-powered device (G-OTG closed: no wakeup source), and dwc3's
	 * host suspend then isolates the PHY. The USB-C work is frozen now:
	 * this read is final for the cycle (syscore re-reads the cache).
	 */
	otg = exynos9810_max77705_otg_host();
	if (e9810_otg_late(otg) != E9810_REF_NONE) {
		pr_err("deep refused: the phone became the USB host after the arbitration (OTG host %d)\n",
		       otg);
		e9s_refuse(E9810_REF_OTG_HOST);
		return -EBUSY;
	}
	if (!e9s_phys_isolated(e9s.usb_phy_off, e9s.nr_usb_phy, &bad)) {
		pr_err("deep refused: USB PHY PMU %#x reads %#x (not isolated after the USB suspend)\n",
		       bad >> 16, bad & 0xffff);
		e9s_refuse(E9810_REF_USB_PHY);
		return -EBUSY;
	}
	if (e9s.has_ufs_phy &&
	    !e9s_phys_isolated(&e9s.ufs_phy_off, 1, &bad)) {
		pr_err("deep refused: UFS PHY PMU %#x reads %#x (not isolated after the UFS suspend)\n",
		       bad >> 16, bad & 0xffff);
		e9s_refuse(E9810_REF_UFS_PHY);
		return -EBUSY;
	}
	exynos9810_dpu_deep_state(&dpu_fault);
	if (dpu_fault)
		e9s_fault(E9810_FAULT_DPU);
	/* Sol R1-S2: the hardware must prove that nothing scans out */
	e9s_display_hw(&dom, &scan, &gc);
	if (!e9810_display_late_ok(dom, scan, e9s.display_trial)) {
		pr_err("deep refused: the display is not proven off: DPU domain on, still scanning out or not in the retention trial (DPU domain %s, GLOBAL_CONTROL %#x)%s\n",
		       dom ? "on" : "off", gc,
		       dpu_fault ? " (DPU stop failed: latched)" : "");
		e9s_refuse(E9810_REF_DPU);
		return -EBUSY;
	}
	if (!exynos9810_acpm_tmu_suspend_acked(reply)) {
		pr_err("deep refused: TMU AP_SUSPEND not acknowledged (reply %08x %08x %08x %08x)\n",
		       reply[0], reply[1], reply[2], reply[3]);
		e9s_refuse(E9810_REF_TMU);
		return -EBUSY;
	}
	return 0;
}

static void e9s_write_sleep_masks(u32 m644_or, u32 m610_clr)
{
	unsigned int i;
	u32 v;

	for (i = 0; i < e9s.nr_wmask; i++) {
		v = e9s.wmask_val[i];
		if (e9s.wmask_off[i] == PMU_WAKEUP_MASK4)
			v |= m644_or;	/* TRIAL ONLY (sleep-1.md 25), else 0 */
		if (!i)		/* 0x610 (e9s_parse() checks it is first) */
			v &= ~m610_clr;	/* TRIAL ONLY (sleep-1.md 26.8), else 0 */
		regmap_write(e9s.pmu, e9s.wmask_off[i], v);
		e9s_win_rec(E9810_WIN_MASK, e9s.wmask_off[i]);	/* sleep-1.md 25 */
	}
	for (i = 0; i < PMU_NR_IDLE_IP; i++)
		regmap_write(e9s.pmu, PMU_IDLE_IP_MASK(i), E9S_IDLE_IP_MASK_SLEEP);
	e9s_win_rec(E9810_WIN_IDLE, 0);
}

/*
 * deep-b fix2 (Sol R1-2): reset CPU0's SYS_SLEEP hand-off with its CAL
 * core-on sequence (INFORM0 cleared; GRP2 enable, pending and PMU event
 * enable bits cleared) and read it back; once more after an explicit GRP2
 * pending clear if the sequence failed or the hand-off still reads armed.
 * Still armed after that: fault cpu0-disarm (no further deep sleep this
 * boot) and deep idle off for the boot (WFI only), so CPU0 never enters
 * C2/CPD with the hand-off possibly armed; the thaw still runs (the
 * secondaries' hotplug state does not depend on it). A failed sequence is
 * also the fault hotplug-hook. Interrupts off: the line is a note, always
 * on a cancel (@quiet false), after a firmware return only when not clean.
 * Returns 0 when disarmed with a good sequence, else the CAL error or -EIO.
 */
static int e9s_cpu0_disarm(unsigned int phy, const char *when, bool quiet)
{
	u32 bit = INTR_GEN_BIT(phy), en, pend, events, inform;
	unsigned int tries = 0;
	bool armed;
	int ret;

	do {
		if (tries++)
			writel(bit, e9s.intr_gen + INTR_GEN_CLEAR(2));
		ret = cal_cpu_enable(phy);
		en = readl(e9s.intr_gen + INTR_GEN_EN(2));
		pend = readl(e9s.intr_gen + INTR_GEN_PEND(2));
		events = pmu_rd(PMU_EVENT_INT_EN_GRP2);
		inform = pmu_rd(PMU_CPU_INFORM(phy));
		armed = e9810_cpu0_armed(inform, en, events, bit);
	} while ((ret || armed) && tries < 2);

	if (ret)
		e9s_fault(E9810_FAULT_HOOKS);
	if (armed) {
		e9s_fault(E9810_FAULT_DISARM);
		exynos9810_cpuidle_disable_deep("CPU0 SYS_SLEEP hand-off not disarmed");
	}
	if (!quiet || ret || armed || tries > 1)
		e9s_note(ret || armed,
			 "deep undo: disarm (%s) ret=%d tries=%u INFORM%u=%#x GRP2 en/pend=%#x/%#x EVENT_INT_EN_GRP2=%#x%s\n",
			 when, ret, tries, phy, inform, en, pend, events,
			 armed ? "; NOT DISARMED: fault latched, deep idle off (WFI only) for this boot" : "");
	return ret ? ret : armed ? -EIO : 0;
}

/*
 * SYS_SLEEP enter writes CPU0's INFORM, arms its GRP2 path and acknowledges
 * a stale GRP1 event. The save table has only read registers. Disarm CPU0
 * using the core-on sequence (e9s_cpu0_disarm()). Secondary CPUs retain
 * their hotplug-off state until PSCI CPU_ON. The first line has CPU0's
 * hand-off as found, before the reset.
 */
static void e9s_cal_cancel(unsigned int phy, const char *why)
{
	e9s_note(false, "deep undo: cancel SYS_SLEEP before CPU_SUSPEND (%s): INFORM%u=%#x GRP2 en/pend=%#x/%#x EVENT_INT_EN_GRP2=%#x 0x610=%#x; disarming CPU0\n",
		 why, phy, pmu_rd(PMU_CPU_INFORM(phy)),
		 readl(e9s.intr_gen + INTR_GEN_EN(2)),
		 readl(e9s.intr_gen + INTR_GEN_PEND(2)),
		 pmu_rd(PMU_EVENT_INT_EN_GRP2), pmu_rd(e9s.wmask_off[0]));
	e9s.cyc.cal_ret = e9s_cpu0_disarm(phy, "cancel", false);
}

static int e9s_cal_arm(unsigned int phy)
{
	struct e9s_cycle *c = &e9s.cyc;
	u32 bit = INTR_GEN_BIT(phy), stale, pend;
	unsigned int bad = 0;
	int ret;

	/*
	 * deep-b fix2 (Sol R1-2): cal_pm_enter() enables CPU0's GRP2
	 * interrupt; a CPU0 event latched earlier would reach the APM at
	 * once, before the read back. Clear it first, as the idle path and the
	 * core-on sequence do (GRP2 is not enabled for CPU0 yet). If it does
	 * not clear, refuse with nothing armed.
	 */
	stale = readl(e9s.intr_gen + INTR_GEN_PEND(2));
	if (stale & bit) {
		writel(bit, e9s.intr_gen + INTR_GEN_CLEAR(2));
		pend = readl(e9s.intr_gen + INTR_GEN_PEND(2));
		e9s_note(pend & bit,
			 "deep: stale CPU0 GRP2 event before the entry: pending %#x, after the clear %#x%s\n",
			 stale, pend, pend & bit ? ": refused, nothing armed" : "");
		if (pend & bit) {
			e9s_refuse(E9810_REF_CAL);
			return -EBUSY;
		}
	}

	/* 4.9 exynos_set_idle_ip_mask() + exynos_set_wakeupmask(SYS_SLEEP) */
	e9s_write_sleep_masks(c->trial_m644, c->trial_m610);
	ret = cal_pm_enter(e9s.sleep_mode);
	e9s_win_rec(E9810_WIN_CAL, 0);
	c->grp2_en = readl(e9s.intr_gen + INTR_GEN_EN(2));
	c->grp2_pend = readl(e9s.intr_gen + INTR_GEN_PEND(2));
	c->ev_grp2 = pmu_rd(PMU_EVENT_INT_EN_GRP2);
	c->inform0 = pmu_rd(PMU_CPU_INFORM(phy));
	c->m610 = pmu_rd(e9s.wmask_off[0]);
	if (!ret)
		bad = e9810_cal_bad_readback(c->grp2_en, INTR_GEN_BIT(phy),
					    c->inform0, CPU_INFORM_SLEEP,
					    c->m610,
					    e9s.wmask_val[0] & ~c->trial_m610,
					    E9S_WMASK_610_RO);
	if (!ret && !bad)
		return 0;

	e9s_note(true, "deep refused: cal_pm_enter(%u) ret=%d readback failures=%#x: GRP2 en/pend=%#x/%#x EVENT_INT_EN_GRP2=%#x INFORM%u=%#x (want %#x) 0x610=%#x (want %#x)\n",
		 e9s.sleep_mode, ret, bad, c->grp2_en, c->grp2_pend, c->ev_grp2,
		 phy, c->inform0, CPU_INFORM_SLEEP, c->m610,
		 e9s.wmask_val[0] & ~c->trial_m610);
	e9s_cal_cancel(phy, "cal-enter");
	e9s_refuse(E9810_REF_CAL);
	return -EBUSY;
}

/*
 * wakeclr-a (sleep-1.md 24): WAKEUP_STAT/WAKEUP_STAT2 read 0x80000000/0x8
 * before every r22 deep entry, the first of the boot included, and each
 * SYS_SLEEP ended at once. 4.9 and its CAL never write either register
 * (exynos-pm.c reads them after the wake; the enter, exit and earlywakeup
 * sequences of flexpmu_cal_system_exynos9810.h do not touch 0x600/0x640),
 * so their state at the entry is whatever an earlier event left. The one
 * kernel clear in tree is mainline Exynos's after a failed entry
 * (arch/arm/mach-exynos/pm.c exynos_pm_central_resume(): write 0). Write
 * 0, and write back what still reads set (in case the register is
 * write-1-to-clear). EINT_PEND is not touched: 4.9 clears an EINT's
 * pending bit only in that EINT's own ack (pinctrl-exynos.c).
 */
static void e9s_wake_status_clear(struct e9s_cycle *c)
{
	static const u32 off[2] = { PMU_WAKEUP_STAT, PMU_WAKEUP_STAT2 };
	unsigned int i;

	for (i = 0; i < 2; i++) {
		c->ws_pre[i] = pmu_rd(off[i]);
		c->ws_zero[i] = c->ws_pre[i];
		c->ws_back[i] = c->ws_pre[i];
		if (!c->ws_pre[i])
			continue;
		pmu_wr(off[i], 0);
		c->ws_zero[i] = pmu_rd(off[i]);
		c->ws_back[i] = c->ws_zero[i];
		if (!c->ws_zero[i])
			continue;
		pmu_wr(off[i], c->ws_zero[i]);
		c->ws_back[i] = pmu_rd(off[i]);
	}
}

/* the index of WAKEUP_MASK4 in samsung,wakeup-mask-offsets, or -1 */
static int e9s_wmask4_index(void)
{
	unsigned int i;

	for (i = 0; i < e9s.nr_wmask; i++)
		if (e9s.wmask_off[i] == PMU_WAKEUP_MASK4)
			return i;
	return -1;
}

/*
 * wakewin-a TRIAL ONLY (sleep-1.md 25): on a trial plan's deep retry (the
 * step's second attempt; no plan in a daily DT, so never there), mask the
 * WAKEUP_STAT2 bits of SPI 422, the BT UART (4.9 extra_wakeup_stat_irqno
 * wakeup_stat4 = <100 98 35 422 422 108>: bits 3 and 4), in WAKEUP_MASK4
 * (0x644, 4.9's wakeup-mask4 for extra_wakeup_stat 0x640), through the
 * same mask write the cycle uses anyway. Written here, before the clear, so
 * the whole window runs with it; the CAL arming writes it again
 * (e9s_write_sleep_masks()), syscore resume writes the DT values, and .wake
 * writes the value saved here back on every path (fix2, Sol R1-3: also
 * when the cycle ends before the CAL arming and the register still holds
 * another value, the boot one). The write's result and its read back are
 * in the TRIAL ONLY line, MISMATCH when either is off. It shows whether
 * SYS_SLEEP then lasts until the plan's RTC alarm.
 * Only the BT UART's PMU inputs are masked: the UART is reset by SYS_SLEEP
 * and cannot take a wake across it, its IRQ is freed at the entry and
 * BT_HOST_WAKE is not a wake source (BT B1), so this one 15 s cycle loses
 * no wake 6.12 has; the RTC alarm (EINT gpa0-1), the power key and the
 * armed CL0 watchdog are not touched.
 */
static void e9s_trial_stat2_mask(struct e9s_cycle *c)
{
	u32 bits = e9810_stat2_bits_of_spi(e9s.wakeup2_irqno, E9S_BT_UART_SPI);
	int i = e9s_wmask4_index();
	u32 want, rb;
	int ret;

	if (!bits || i < 0) {
		pr_warn("exynos9810-sleep: TRIAL ONLY (samsung,trial-sleep-plan): deep retry: SPI %u NOT masked (WAKEUP_STAT2 bits %#x, WAKEUP_MASK4 %s)\n",
			E9S_BT_UART_SPI, bits,
			i < 0 ? "not in samsung,wakeup-mask-offsets" : "listed");
		return;
	}
	c->trial_m644_was = pmu_rd(PMU_WAKEUP_MASK4);
	c->trial_m644 = bits;
	want = e9s.wmask_val[i] | bits;
	ret = pmu_wr(PMU_WAKEUP_MASK4, want);
	rb = pmu_rd(PMU_WAKEUP_MASK4);
	pr_warn("exynos9810-sleep: TRIAL ONLY (samsung,trial-sleep-plan): deep retry: WAKEUP_MASK4 %#x %#x -> %#x for this cycle (WAKEUP_STAT2 bits %#x = SPI %u, the BT UART), write %d, read back %#x%s; %#x is written back at .wake\n",
		PMU_WAKEUP_MASK4, c->trial_m644_was, want, bits, E9S_BT_UART_SPI,
		ret, rb, ret || rb != want ? " MISMATCH" : "", c->trial_m644_was);
}

/* .wake (after every .prepare_late): the saved value back, whatever ran */
static void e9s_trial_stat2_restore(struct e9s_cycle *c)
{
	u32 rb;
	int ret;

	if (!c->trial_m644)
		return;
	ret = pmu_wr(PMU_WAKEUP_MASK4, c->trial_m644_was);
	rb = pmu_rd(PMU_WAKEUP_MASK4);
	c->trial_m644 = 0;
	pr_warn("exynos9810-sleep: TRIAL ONLY (samsung,trial-sleep-plan): WAKEUP_MASK4 %#x back to the saved %#x, write %d, read back %#x%s\n",
		PMU_WAKEUP_MASK4, c->trial_m644_was, ret, rb,
		ret || rb != c->trial_m644_was ? " MISMATCH" : "");
}

/*
 * deepret-a TRIAL ONLY (sleep-1.md 26.8): the AP RTC alarm as a second,
 * later wake input on a trial plan's deep cycles. r24 slept and never came
 * back: either no wake reached the PMU (the EINT/PMIC path) or the resume
 * died. An AP RTC wake does not use gpa0 or the PMIC, so a sleep that ends
 * at its time with WAKEUP_STAT bit 1 had a dead EINT wake and a working
 * resume. Only with a plan (the AP RTC is mapped in e9s_trial_start()).
 */
static u32 aprtc_rd(u32 off)
{
	return readl(e9s.aprtc + off);
}

static void aprtc_wr(u32 off, u32 val)
{
	writel(val, e9s.aprtc + off);
}

/* BCDSEC as the counter keeps it: 0x00..0x59 */
static bool e9s_bcd_sec_ok(u32 v)
{
	return v <= 0x59 && (v & 0xf) <= 9;
}

/*
 * Any context, no printk, no lock (the suspend task alone on CPU0, or the
 * panic notifier): the alarm off, then its pending bit cleared
 * (suspend-s1.md 3.3's order: RTCALM 0 first, so the comparator cannot set
 * INTP again). 0 when both read back clear, and the ownership ends.
 * Otherwise -EIO: the ownership stays (the panic notifier tries again), no
 * arming for the rest of the boot, and an alarm that stays enabled gets
 * ALMSEC 0x7f, which BCDSEC never reaches.
 */
static int e9s_aprtc_off(void)
{
	u32 alm, intp;

	aprtc_wr(APRTC_RTCALM, 0);
	aprtc_wr(APRTC_INTP, APRTC_INTP_ALM);
	alm = aprtc_rd(APRTC_RTCALM) & 0xff;
	intp = aprtc_rd(APRTC_INTP);
	if (!alm && !(intp & APRTC_INTP_ALM)) {
		WRITE_ONCE(e9s.aprtc_owned, false);
		return 0;
	}
	WRITE_ONCE(e9s.aprtc_stuck, true);
	if (alm & APRTC_RTCALM_ALMEN)
		aprtc_wr(APRTC_ALMSEC, APRTC_ALMSEC_NEVER);
	return -EIO;
}

/*
 * A panic between the arming and the take-back (the AP RTC keeps its
 * registers across a warm reset, suspend-s1.md 3.8, and the alarm would
 * match every minute in the next kernel): disarm. fix2 (Sol R1-3): not
 * while its APB clock is not known to be on (a panic between the firmware
 * call and the CAL exit, or after a failed CAL exit): the alarm then stays
 * armed (sleep-1.md 26.9).
 */
static int e9s_aprtc_panic(struct notifier_block *nb, unsigned long ev,
			   void *unused)
{
	if (READ_ONCE(e9s.aprtc_owned) && !READ_ONCE(e9s.aprtc_apb_off))
		e9s_aprtc_off();
	return NOTIFY_DONE;
}

static struct notifier_block e9s_aprtc_panic_nb = {
	.notifier_call = e9s_aprtc_panic,
};

/*
 * The alarm taken back: what the RTC shows (INTP: did it fire; BCDSEC and
 * the tick count: did its 32 kHz clock run through the sleep), then off.
 * No printk: syscore resume calls it with interrupts off right after the
 * CAL exit of a cycle that made the SMC (@in_resume), .wake for a cycle that
 * ended before the firmware call. fix2 (Sol R1-3): with its APB clock not
 * known to be on (the CAL exit failed) it is not touched at all: aprtc_off
 * -EAGAIN, the alarm stays armed and owned (sleep-1.md 26.9).
 */
static void e9s_trial_aprtc_back(struct e9s_cycle *c, bool in_resume)
{
	if (!c->aprtc_armed)
		return;
	if (READ_ONCE(e9s.aprtc_apb_off)) {
		c->aprtc_intp = 0;
		c->aprtc_sec1 = 0;
		c->aprtc_tick1 = c->aprtc_tick0;
		c->aprtc_off = -EAGAIN;
		c->aprtc_armed = false;
		c->aprtc_back = true;
		c->aprtc_in_resume = in_resume;
		return;
	}
	c->aprtc_intp = aprtc_rd(APRTC_INTP);
	c->aprtc_sec1 = aprtc_rd(APRTC_BCDSEC);
	c->aprtc_tick1 = aprtc_rd(APRTC_CURTICCNT);
	c->aprtc_off = e9s_aprtc_off();
	c->aprtc_armed = false;
	c->aprtc_back = true;
	c->aprtc_in_resume = in_resume;
}

/*
 * .prepare_late of every deep cycle of a running trial plan (no plan in a
 * daily DT, so never there), before the wake status clear:
 *  - the AP RTC seconds alarm, E9S_APRTC_AFTER_S or more after the plan's
 *    PMIC RTC alarm (plan step 15 s: about +20 s), so the EINT/PMIC wake
 *    is still the first one tried. Writes RTCALM 0 and INTP (bit 1, write
 *    1 to clear), both read back clear (fix3), then ALMSEC and RTCALM 0x41
 *    (ALMEN | SECEN), as S1b did on this phone with RTCEN 0
 *    (suspend-s1.md 2, 3.3: 2 of 2 alarms on time); never RTCCON, the time
 *    or the tick unit. Not armed, with one line, when the block is not
 *    mapped, its counter is held in reset, its alarm is in use, BCDSEC is
 *    not BCD, an earlier disarm failed, the PMIC alarm is too far out for a
 *    seconds-only match, or the disarm before the arming does not read back;
 *  - then, only if the alarm reads back armed, 0x610 bit 1 (4.9 masks the
 *    AP RTC alarm in SYS_SLEEP: DT49 0xD00F7E7E) clear for this cycle, as
 *    e9s_trial_stat2_mask() does 0x644: the value saved, the write and its
 *    read back in the line, the CAL arming writes it with the masks
 *    (e9s_write_sleep_masks()), syscore resume writes the DT value and
 *    .wake the saved one.
 * The alarm is taken back in syscore resume right after the CAL exit of a
 * cycle that made the SMC, at .wake if the cycle ended before the call, and
 * by the panic notifier.
 */
static void e9s_trial_aprtc_arm(struct e9s_cycle *c)
{
	s64 left = e9s_plan_alarm_left_ns();
	u32 con = 0, alm = 0, intp = 0, sec = 0, want, rb_sec, rb_alm, w610, rb610;
	unsigned long long left_ms = left > 0 ? div_u64(left, NSEC_PER_MSEC) : 0;
	unsigned int s;
	const char *why = NULL;
	int ret;

	s = (left > 0 ? (unsigned int)div_u64(left + NSEC_PER_SEC - 1, NSEC_PER_SEC) : 0) +
	    E9S_APRTC_AFTER_S;
	if (!e9s.aprtc)
		why = "the block is not mapped";
	else if (READ_ONCE(e9s.aprtc_stuck))
		why = "an earlier disarm did not read back";
	else if (READ_ONCE(e9s.aprtc_apb_off))
		why = "its APB clock is not known to be on: a CAL exit failed";
	else if (s > E9S_APRTC_MAX_S)
		why = "the PMIC alarm is too far out for a seconds-only match";
	if (!why) {
		con = aprtc_rd(APRTC_RTCCON);
		alm = aprtc_rd(APRTC_RTCALM) & 0xff;
		intp = aprtc_rd(APRTC_INTP);
		sec = aprtc_rd(APRTC_BCDSEC);
		if (con & APRTC_RTCCON_CLKRST)
			why = "RTCCON CLKRST: the counter is held in reset";
		else if (alm && alm != APRTC_RTCALM_ARM)
			why = "RTCALM is in use";
		else if (!e9s_bcd_sec_ok(sec))
			why = "BCDSEC is not BCD";
	}
	if (why) {
		pr_warn("exynos9810-sleep: TRIAL ONLY (samsung,trial-sleep-plan): deep cycle: AP RTC alarm NOT armed (%s; +%u s, RTCCON %#x RTCALM %#x INTP %#x BCDSEC %#x): the PMIC RTC (EINT) is the only timed wake\n",
			why, s, con, alm, intp, sec);
		return;
	}
	/* owned before the first write (the panic notifier) */
	WRITE_ONCE(e9s.aprtc_owned, true);
	/*
	 * fix3 (Sol R2-1, sleep-1.md 26.10): a 0x41 left by a warm reset keeps
	 * its comparator on, so it can match after the INTP sample above and
	 * leave a pending bit that would read as this cycle's alarm. First the
	 * comparator off, then INTP cleared, both read back (e9s_aprtc_off());
	 * only then the new alarm. Not clear: not armed, the ownership stays
	 * (the panic notifier tries again), no arming for the rest of the boot.
	 */
	if (e9s_aprtc_off()) {
		pr_warn("exynos9810-sleep: TRIAL ONLY (samsung,trial-sleep-plan): deep cycle: AP RTC alarm NOT armed: RTCALM 0 and the INTP clear before the arming did not read back (RTCALM %#x INTP %#x, were %#x %#x): no AP RTC alarm for the rest of this boot, the PMIC RTC (EINT) is the only timed wake MISMATCH\n",
			aprtc_rd(APRTC_RTCALM) & 0xff, aprtc_rd(APRTC_INTP),
			alm, intp);
		return;
	}
	WRITE_ONCE(e9s.aprtc_owned, true);
	want = bin2bcd((bcd2bin(sec) + s) % 60);
	aprtc_wr(APRTC_ALMSEC, want);
	aprtc_wr(APRTC_RTCALM, APRTC_RTCALM_ARM);
	rb_sec = aprtc_rd(APRTC_ALMSEC) & 0x7f;
	rb_alm = aprtc_rd(APRTC_RTCALM) & 0xff;
	c->aprtc_con = con;
	c->aprtc_sec0 = sec;
	c->aprtc_alm = want;
	c->aprtc_s = s;
	c->aprtc_tick0 = aprtc_rd(APRTC_CURTICCNT);
	if (rb_sec != want || rb_alm != APRTC_RTCALM_ARM) {
		ret = e9s_aprtc_off();
		pr_warn("exynos9810-sleep: TRIAL ONLY (samsung,trial-sleep-plan): deep cycle: AP RTC alarm write MISMATCH: ALMSEC %#x read back %#x, RTCALM %#x read back %#x; disarmed, %s; 0x610 not changed\n",
			want, rb_sec, APRTC_RTCALM_ARM, rb_alm,
			ret ? "NOT verified (no AP RTC alarm for the rest of this boot)" :
			"verified");
		return;
	}
	c->aprtc_armed = true;

	c->trial_m610_was = pmu_rd(e9s.wmask_off[0]);
	c->trial_m610 = E9S_WAKE_APRTC;
	w610 = e9s.wmask_val[0] & ~E9S_WAKE_APRTC;
	ret = pmu_wr(e9s.wmask_off[0], w610);
	rb610 = pmu_rd(e9s.wmask_off[0]);
	pr_warn("exynos9810-sleep: TRIAL ONLY (samsung,trial-sleep-plan): deep cycle: AP RTC alarm (rtc@141e0000, SPI 31, WAKEUP_STAT bit 1) armed: BCDSEC %#x + %u s -> ALMSEC %#x, RTCALM %#x, read back (RTCCON %#x INTP %#x); %u-%u s from now, %llu ms or more after the PMIC RTC alarm; 0x610 %#x -> %#x (bit 1 unmasked) for this cycle, write %d, read back %#x%s; taken back after the CAL exit, %#x written back at .wake\n",
		sec, s, want, APRTC_RTCALM_ARM, con, intp, s - 1, s,
		(unsigned long long)(s - 1) * MSEC_PER_SEC - left_ms,
		c->trial_m610_was, w610, ret, rb610,
		ret || ((rb610 ^ w610) & ~E9S_WMASK_610_RO) ? " MISMATCH" : "",
		c->trial_m610_was);
}

/*
 * .wake (after every .prepare_late): an alarm still armed (the cycle ended
 * before the firmware call) is taken back; one line says what the AP RTC
 * saw and which wake input ended a real sleep (WAKEUP_STAT read at syscore
 * resume: bit 0 EINT, the PMIC RTC or a key; bit 1 the AP RTC); then the
 * saved 0x610 goes back, whatever ran.
 */
static void e9s_trial_aprtc_wake(struct e9s_cycle *c)
{
	u32 rb, ws = c->wakeup_stat, ticks;
	const char *by;
	long long ms;
	int ret;

	e9s_trial_aprtc_back(c, false);
	if (c->aprtc_back && c->aprtc_off == -EAGAIN) {
		/* fix2 (Sol R1-3, sleep-1.md 26.9): not touched */
		pr_warn("exynos9810-sleep: TRIAL ONLY (samsung,trial-sleep-plan): deep cycle: AP RTC alarm (+%u s, ALMSEC %#x) NOT taken back: its APB clock is not known to be on (CAL %s %d), so it stays armed (once a minute until a trial boot arms it again or a PINRESET; 0x610 bit 1 masked again below, SPI 31 has no handler); WAKEUP_STAT %#x MISMATCH\n",
			c->aprtc_s, c->aprtc_alm, c->early ? "earlywakeup" : "exit",
			c->cal_ret, c->wakeup_stat);
		c->aprtc_back = false;
	} else if (c->aprtc_back) {
		ticks = c->aprtc_tick1 - c->aprtc_tick0;
		ms = APRTC_RTCCON_TICCKSEL(c->aprtc_con) == APRTC_TICCKSEL_2048 ?
		     (long long)ticks * MSEC_PER_SEC / APRTC_TICK_HZ : -1;
		if (!c->slept)
			by = "no sleep (no firmware call, an early return or refused)";
		else if ((ws & E9S_WAKE_EINT) && (ws & E9S_WAKE_APRTC))
			by = "woken by EINT (bit 0) and the AP RTC (bit 1) both";
		else if (ws & E9S_WAKE_APRTC)
			by = "woken by the AP RTC alarm (bit 1): no EINT/PMIC wake";
		else if (ws & E9S_WAKE_EINT)
			by = "woken by EINT (bit 0: the PMIC RTC or a key)";
		else
			by = "woken by neither bit 0 nor bit 1";
		pr_warn("exynos9810-sleep: TRIAL ONLY (samsung,trial-sleep-plan): deep cycle: AP RTC alarm (+%u s, ALMSEC %#x) taken back %s: INTP %#x (%s), BCDSEC %#x -> %#x, ticks +%u (%lld ms), WAKEUP_STAT %#x: %s; disarm %s\n",
			c->aprtc_s, c->aprtc_alm,
			c->aprtc_in_resume ? "after the CAL exit" : "at .wake",
			c->aprtc_intp,
			c->aprtc_intp & APRTC_INTP_ALM ? "fired" : "not fired",
			c->aprtc_sec0, c->aprtc_sec1, ticks, ms, ws, by,
			c->aprtc_off ? "NOT verified: ALMSEC inhibited, no AP RTC alarm for the rest of this boot MISMATCH" :
			"read back clear");
		c->aprtc_back = false;
	}
	if (!c->trial_m610)
		return;
	ret = pmu_wr(e9s.wmask_off[0], c->trial_m610_was);
	rb = pmu_rd(e9s.wmask_off[0]);
	c->trial_m610 = 0;
	pr_warn("exynos9810-sleep: TRIAL ONLY (samsung,trial-sleep-plan): 0x610 back to the saved %#x, write %d, read back %#x%s\n",
		c->trial_m610_was, ret, rb,
		ret || ((rb ^ c->trial_m610_was) & ~E9S_WMASK_610_RO) ? " MISMATCH" : "");
}

/*
 * fix2 (Sol R1, sleep-1.md 24.8): .prepare_late, deep only. The suspend
 * core calls it after dpm_suspend_noirq() (every device's noirq suspend,
 * the USI deep stop included) and before the non-boot CPUs go down, CPU
 * interrupts are disabled and the final pm_wakeup_pending() check runs
 * (kernel/power/suspend.c suspend_enter(), platform_suspend_prepare_noirq()).
 * So no real wake is lost: an edge after the clear either raises its
 * wake-armed IRQ (pm_system_irq_wakeup(); the CPU freeze, the core's final
 * check or .enter's checks then abort) or latches once CPU interrupts are
 * off, and nothing writes the status after this. .enter only reads it.
 * The status bits erased here are events from before this point: one with
 * a wake-armed Linux IRQ already reached Linux (its IRQ or wakeup event),
 * and the rest have no wake-armed Linux IRQ on 6.12 (sleep-1.md 24.8).
 * Interrupts on: a plain line, bounded by its own log limit.
 */
static int e9s_prepare_late(void)
{
	struct e9s_cycle *c = &e9s.cyc;

	if (!c->deep)
		return 0;
	if (e9s_plan_deep_retry())
		e9s_trial_stat2_mask(c);	/* TRIAL ONLY, sleep-1.md 25 */
	if (e9s_plan_deep_step())
		e9s_trial_aprtc_arm(c);		/* TRIAL ONLY, sleep-1.md 26.8 */
	e9s_wake_status_clear(c);
	/* sleep-1.md 25: the window starts with the cleared status */
	WRITE_ONCE(c->win_on, true);
	e9s_win_put(E9810_WIN_CLEAR, 0, c->ws_back[0], c->ws_back[1]);
	if (crownlte_loglimit(&e9s_wclr_ll))
		pr_info("deep: wake status clear: %#x/%#x, write 0 -> %#x/%#x, write back -> %#x/%#x\n",
			c->ws_pre[0], c->ws_pre[1], c->ws_zero[0],
			c->ws_zero[1], c->ws_back[0], c->ws_back[1]);
	return 0;
}

static const char * const e9s_wake_clear_name[] = {
	[E9810_WCLR_CLEAN] = "clean",
	[E9810_WCLR_CLEARED] = "cleared: stale latch",
	[E9810_WCLR_NEW] = "new bits: an event since the clear",
	[E9810_WCLR_BACK] = "set again: live source",
	[E9810_WCLR_STUCK] = "not cleared: read-only or held",
};

/*
 * sleep-1.md 26, TRIAL ONLY (while a trial plan runs): breadcrumbs of a deep
 * cycle, written straight into the pstore console record with
 * pstore_console_crumb(): no printk, since they run with interrupts off,
 * right before the SMC and right after it. The record survives SYS_SLEEP
 * (DRAM in self-refresh) and the owner's forced restart (r17, r24: the
 * 6.12 console tail read by 4.9 as pmsg-ramoops-0), so the last crumb read
 * on the next normal boot says how far the entry or the resume got. At most
 * twelve short lines per deep cycle; nothing without a plan (daily DTs).
 */
static __printf(2, 3) void e9s_crumb(const char *step, const char *fmt, ...)
{
	char buf[192];
	va_list ap;
	int n;

	if (!e9s_plan_running())
		return;
	n = scnprintf(buf, sizeof(buf), "crumb: deep %u %s cnt=%llx ",
		      e9s.cnt_deep_req, step, __arch_counter_get_cntpct());
	va_start(ap, fmt);
	n += vscnprintf(buf + n, sizeof(buf) - n, fmt, ap);
	va_end(ap);
	if (n && buf[n - 1] != '\n') {	/* truncated: end the line */
		if (n < (int)sizeof(buf) - 1)
			n++;
		buf[n - 1] = '\n';
	}
	pstore_console_crumb(buf, n);
	mb();	/* out of the write buffer before the SMC or a stall */
}

/*
 * fix2 (Sol R1, sleep-1.md 26.9): the CAL exit where 4.9 had it, first on
 * the deep resume path. 4.9 registers the syscore ops whose resume runs
 * the CAL exit (exynos_wakeup_sys_powerdown()) at arch_initcall (K49
 * exynos-pm.c:626, :640): before timekeeping, sched_clock, irq_pm (all
 * device_initcall) and every driver's ops, its CL0 watchdog's syscore
 * resume (K49 s3c2410_wdt.c:1051-1085) after it. 6.12 runs syscore
 * resumes in registration order (drivers/base/syscore.c syscore_resume()),
 * and this driver registers at probe: the CAL exit came after cpu_pm,
 * timekeeping (the MCT broadcast's tick_resume), sched_clock, irq_pm and
 * pinctrl's EINT wake, which touch blocks whose CMU state the CAL restores
 * (flexpmu save_sleep: QCH_CON_MCT, QCH_CON_GIC, QCH_CON_WDT_CLUSTER0).
 * Now .enter calls this right after the firmware returns, before any
 * syscore resume; the order no longer depends on probe order, and the
 * suspend side is unchanged. Before it only sysregs, DRAM (the crumbs),
 * the PMU and INTR_GEN (the exit sequence itself writes both before its
 * restore) and the ALIVE, FSYS0, FSYS1, PERIC0 and PERIC1 GPIO blocks (the
 * wake status and the pad restore; 4.9's pinctrl syscore resume,
 * postcore_initcall, touched the same ones before its CAL exit).
 * Order: the wake status, the pad restore (sleep-1.md 20: while the
 * retention still holds the pads), the CAL exit or earlywakeup, the
 * outputs' DAT retry (20.8), the dat crumb (26.10: with the AP RTC armed, its
 * one read, after the CAL exit gave its clock back). CPU0 alone, interrupts
 * off, timekeeping still suspended: udelay() and clk_enable() only, no
 * printk (notes, crumbs).
 */
static void e9s_deep_exit(struct e9s_cycle *c)
{
	unsigned int b, left = 0;
	bool pads_ok, tick;
	int ret;

	/* Capture the wake status before the CAL exit sequence. */
	c->wakeup_stat = pmu_rd(PMU_WAKEUP_STAT);
	c->wakeup_stat2 = pmu_rd(PMU_WAKEUP_STAT2);
	for (b = 0; b < ALIVE_NR_WAKE_BANKS; b++)
		c->eint_pend[b] = readl(e9s.alive + ALIVE_EINT_PEND(b));

	/*
	 * sleep-1.md 20: the pads first, while the retention still holds
	 * them; cal_pm_exit() releases it (TOP, SPI, BOOTLDO, PCIE, UART).
	 * An early return restores too (the values are what the registers
	 * hold if nothing was lost). fix2 (Sol R1-1, 20.6): the restore
	 * retries clocks and registers and never skips a controller; still
	 * incomplete: a fault, and .wake restarts the phone before any device
	 * resumes. The CAL exit runs either way: it is the only proven exit,
	 * a restart needs the SoC back, and a release left latched has never
	 * been through a SWRESET and a boot. fix3 (Sol R2-1, 20.7): GPIO
	 * outputs whose DAT does not read back after the rewrites are counted
	 * (dat_mismatch), not a fault; fix4 (20.8): they are retried right
	 * after the CAL call, below.
	 */
	c->pads_restored = samsung_pinctrl_sys_sleep_restore(&c->pad_rest);
	pads_ok = e9810_pads_restore_ok(&c->pad_save, c->pads_restored,
					&c->pad_rest);
	if (!pads_ok) {
		e9s_fault(E9810_FAULT_PADS);
		c->pads_restart = true;
	}
	if (!pads_ok || c->ll || c->pad_rest.retries || c->pad_rest.dat_mismatch)
		e9s_note(!pads_ok, "deep: GPIO pads %s before the CAL %s: %d of %d banks (FSYS0 %u FSYS1 %u PERIC0 %u PERIC1 %u), clock failed %#x, %u registers wrong, %u retries, %u banks with output DAT not read back\n",
			 pads_ok ? "restored" : "NOT restored",
			 c->early ? "earlywakeup" : "exit (pad retention release)",
			 c->pads_restored, c->pads_saved,
			 c->pad_rest.banks[E9810_PADS_FSYS0],
			 c->pad_rest.banks[E9810_PADS_FSYS1],
			 c->pad_rest.banks[E9810_PADS_PERIC0],
			 c->pad_rest.banks[E9810_PADS_PERIC1],
			 c->pad_rest.clk_failed, c->pad_rest.mismatch,
			 c->pad_rest.retries, c->pad_rest.dat_mismatch);
	if (c->early)
		e9s_note(false, "deep undo: CPU_SUSPEND returned %d, running CAL earlywakeup\n",
			 c->psci_ret);
	e9s_crumb("pads", "restored %d of %d ok=%d\n", c->pads_restored,
		  c->pads_saved, pads_ok);
	ret = c->early ? cal_pm_earlywakeup(e9s.sleep_mode) :
			 cal_pm_exit(e9s.sleep_mode);
	c->cal_ret = ret;
	/* fix3 (Sol R2-3, 26.10): retry = the banks the DAT retry rewrites next */
	e9s_crumb("cal", "%s=%d retry=%u\n", c->early ? "earlywakeup" : "exit",
		  ret, pads_ok ? c->pad_rest.dat_mismatch : 0);
	if (ret)
		e9s_fault(E9810_FAULT_CAL_EXIT);
	else
		WRITE_ONCE(e9s.aprtc_apb_off, false);	/* CMU_APM restored (26.9) */
	/*
	 * fix4 (Sol R3-1/R3-2, sleep-1.md 20.8): outputs whose DAT did not
	 * read back while the pads were latched (all rewrites lost, e.g.
	 * WL_REG_ON) are rewritten now that the retention is released, those
	 * bits only, before any device resumes (RC0 trains in resume_noirq);
	 * resume_early no longer writes these controllers after a complete
	 * restore. Still different: counted here, one line per bank at
	 * resume_early, no restart (a pad the board holds, or a hardware fault
	 * that RC0's own link failure handling then meets; the phone stays
	 * up). An incomplete restore restarts at .wake: nothing to retry.
	 */
	if (pads_ok && c->pad_rest.dat_mismatch) {
		samsung_pinctrl_sys_sleep_dat_retry(&c->pad_late);
		left = c->pad_late.dat_mismatch;
		e9s_note(c->pad_late.dat_mismatch != 0,
			 "deep: GPIO outputs' DAT after the pad retention release: %u of %u banks still not read back, %u retries, clock failed %#x\n",
			 c->pad_late.dat_mismatch, c->pad_rest.dat_mismatch,
			 c->pad_late.retries, c->pad_late.clk_failed);
	}
	/*
	 * fix3 (Sol R2-3, R2-2, sleep-1.md 26.10): the end of the CAL exit, so
	 * a last `cal` is the DAT retry and a last `dat` what follows (the CL0
	 * re-arm). With the AP RTC armed and its APB clock back (the CAL exit
	 * or earlywakeup returned 0, 26.9), its tick count since the arming:
	 * the elapsed sleep at 2048/s (arm,no-tick-in-suspend: `ret`'s dt is
	 * not), one read.
	 * fix4 (Sol R3-1/R3-3, sleep-1.md 26.11): `dat` before that read and
	 * saying whether it follows (aprtc=read), so a last `dat` is the read
	 * or, with aprtc=skip, the CL0 re-arm; its result in `tick`, with
	 * RTCCON's TICCKSEL (only 4 is 2048/s).
	 */
	tick = c->aprtc_armed && !READ_ONCE(e9s.aprtc_apb_off);
	e9s_crumb("dat", "left=%u aprtc=%s\n", left, tick ? "read" : "skip");
	if (tick)
		e9s_crumb("tick", "aprtc=+%x ticcksel=%u\n",
			  aprtc_rd(APRTC_CURTICCNT) - c->aprtc_tick0,
			  APRTC_RTCCON_TICCKSEL(c->aprtc_con));
}

/* The finisher: 4.9 psci_suspend_customized_finisher(), no printk (RCU idle). */
static int e9s_finisher(unsigned long arg)
{
	int r;

	e9s.cyc.smc = true;
	r = psci_ops.cpu_suspend(e9s.psci_state, __pa_symbol(cpu_resume));
	e9s.cyc.psci_ret = r;
	return r;	/* cpu_suspend() turns a 0 into -EOPNOTSUPP */
}

/*
 * CPU0 alone, interrupts off, after every syscore suspend (pinctrl has
 * written PMU 0x60c by now). Final checks, then the firmware call.
 */
static int e9s_enter(suspend_state_t state)
{
	struct e9s_cycle *c = &e9s.cyc;
	struct crownlte_wdt_state w = { };
	unsigned int phy;
	u32 armed_mask = 0;
	int ret;

	c->enter_called = true;
	e9s_win_rec(E9810_WIN_ENTER, 0);	/* sleep-1.md 25 */
	e9s_crumb("enter", "syscore suspend done\n");	/* sleep-1.md 26 */
	if (!c->syscore_ready) {
		e9s_refuse(E9810_REF_CAL);
		return -EBUSY;
	}
	if (num_online_cpus() != 1 || smp_processor_id() != 0 ||
	    !irqs_disabled()) {
		e9s_refuse(E9810_REF_STATE);
		return -EBUSY;
	}
	c->wmask_60c = pmu_rd(PMU_EINT_WAKEUP_MASK);
	if (exynos9810_eint_wake_query(&armed_mask) ||
	    c->wmask_60c != armed_mask) {
		e9s_refuse(E9810_REF_EINT_RB);
		return -EBUSY;
	}
	if (!e9810_wake_mask_ok(c->wmask_60c, e9s_required())) {
		e9s_refuse(E9810_REF_WAKE);
		return -EBUSY;
	}
	/*
	 * Watchdog: either stopped by its suspend (default) or kept armed for
	 * this deep sleep (samsung,keep-armed-in-deep-suspend). If armed it
	 * must still have its reset and be petted; pet it right before the
	 * call (4.9 s3c2410wdt syscore suspend pets too).
	 */
	if (s3c2410wdt_crownlte_state(&w) && w.enabled &&
	    (!w.reset || w.pet_stopped || s3c2410wdt_crownlte_ping())) {
		e9s_refuse(E9810_REF_WDT);
		return -EBUSY;
	}

	if (pm_wakeup_pending())
		return -EBUSY;

	/*
	 * sleep-1.md 20: the pad registers of FSYS0/FSYS1/PERIC0/PERIC1 as
	 * the pads latch them (every device suspend callback has run); syscore
	 * resume writes them back before the CAL exit releases the pad
	 * retention. fix2 (Sol R1-2): all four controllers bound, each with its
	 * banks (17), every clock on, or no deep sleep: the release would land
	 * on reset GPIO registers (codec and BT expander reset, Wi-Fi off).
	 */
	c->pads_saved = samsung_pinctrl_sys_sleep_save(&c->pad_save);
	e9s_win_rec(E9810_WIN_PADS, 0);
	if (!e9810_pads_snapshot_ok(&c->pad_save)) {
		e9s_note(true, "deep refused: GPIO pad snapshot incomplete (%d of %u banks: FSYS0 %u FSYS1 %u PERIC0 %u PERIC1 %u, clock failed %#x): the pad retention release would run on reset GPIO registers\n",
			 c->pads_saved, E9810_PAD_BANKS,
			 c->pad_save.banks[E9810_PADS_FSYS0],
			 c->pad_save.banks[E9810_PADS_FSYS1],
			 c->pad_save.banks[E9810_PADS_PERIC0],
			 c->pad_save.banks[E9810_PADS_PERIC1],
			 c->pad_save.clk_failed);
		e9s_refuse(E9810_REF_PADS);
		return -EBUSY;
	}

	phy = e9s.phycpu[smp_processor_id()];
	ret = e9s_cal_arm(phy);
	if (ret)
		return ret;
	if (pm_wakeup_pending()) {
		e9s_cal_cancel(phy, "wakeup pending");
		return -EBUSY;
	}
	/* sleep-1.md 24.8: read only; the clear ran at .prepare_late */
	c->ws_late[0] = pmu_rd(PMU_WAKEUP_STAT);
	c->ws_late[1] = pmu_rd(PMU_WAKEUP_STAT2);
	/* sleep-1.md 25: the last point, and the BT UART and host-wake pads */
	e9s_win_put(E9810_WIN_CALL, 0, c->ws_late[0], c->ws_late[1]);
	c->win_gpq0_con = readl(e9s.alive + ALIVE_GPQ0_CON);
	c->win_gpq0_dat = readl(e9s.alive + ALIVE_GPQ0_DAT);
	c->win_gpa2_dat = readl(e9s.alive + ALIVE_GPA2_DAT);

	/* printed after the return (a note): see e9s_notes */
	c->ll = crownlte_loglimit(&e9s_ll);
	if (c->ll) {
		char masks[E9S_MAX_WMASK * 18] = "";
		unsigned int i, len = 0;

		e9s_note(false, "deep: CPU_SUSPEND fn=%#x state=%#x 0x60c=%#x (required %#x) 0x610=%#x INFORM=%#x GRP2 en=%#x wdt %s%us\n",
			 E9S_PSCI_FN_CPU_SUSPEND, e9s.psci_state, c->wmask_60c,
			 e9s_required(), c->m610, c->inform0, c->grp2_en,
			 w.enabled ? "armed " : "stopped ", w.enabled ? w.timeout : 0);
		/*
		 * sleep-1.md 23: the other wake masks as read back, and what
		 * is already pending, right before the call.
		 */
		for (i = 1; i < e9s.nr_wmask; i++)
			len += scnprintf(masks + len, sizeof(masks) - len,
					 " %#x=%#x", e9s.wmask_off[i],
					 pmu_rd(e9s.wmask_off[i]));
		/* 24.8: the status since the .prepare_late clear, classified */
		e9s_note(false, "deep: before the entry:%s; WAKEUP_STAT=%#x/%#x (%s) EINT_PEND=%#x %#x %#x %#x\n",
			 masks, c->ws_late[0], c->ws_late[1],
			 e9s_wake_clear_name[e9810_wake_clear_class(c->ws_pre,
				c->ws_zero, c->ws_back, c->ws_late)],
			 readl(e9s.alive + ALIVE_EINT_PEND(0)),
			 readl(e9s.alive + ALIVE_EINT_PEND(1)),
			 readl(e9s.alive + ALIVE_EINT_PEND(2)),
			 readl(e9s.alive + ALIVE_EINT_PEND(3)));
	}

	c->wdt_armed = w.enabled;
	c->wdt_timeout = w.timeout;
	/* sleep-1.md 26.9: the AP RTC's APB clock may go off from here on */
	WRITE_ONCE(e9s.aprtc_apb_off, true);
	/* sleep-1.md 26: the last crumb before the firmware call */
	e9s_crumb("smc", "0x60c=%x 0x610=%x stat=%x/%x INFORM=%x wdt=%us\n",
		  c->wmask_60c, c->m610, c->ws_late[0], c->ws_late[1],
		  c->inform0, w.enabled ? w.timeout : 0);
	c->cnt0 = __arch_counter_get_cntpct();
	ret = cpu_suspend(0, e9s_finisher);
	c->cnt1 = __arch_counter_get_cntpct();
	/*
	 * sleep-1.md 26, 26.9 (fix2, Sol R1-2): the first kernel code after
	 * the return. The ret crumb first: RAM only (the cycle, CNTPCT, the
	 * pstore record in DRAM), no MMIO. Then, while a trial plan runs only,
	 * the back crumb's PMU reads (the wake source as the firmware left
	 * it); a daily DT reads nothing here.
	 */
	e9s_crumb("ret", "ret=%d psci=%d smc=%d dt=%llx\n",
		  ret, c->psci_ret, c->smc, c->cnt1 - c->cnt0);
	if (e9s_plan_running())
		e9s_crumb("back", "stat=%x/%x INFORM=%x FLEXPMU_INFORM=%x\n",
			  pmu_rd(PMU_WAKEUP_STAT), pmu_rd(PMU_WAKEUP_STAT2),
			  pmu_rd(PMU_CPU_INFORM(phy)), pmu_rd(PMU_FLEXPMU_INFORM));
	c->wdt_back = -EPERM;
	if (!c->smc) {
		WRITE_ONCE(e9s.aprtc_apb_off, false);	/* no call, nothing went off */
		e9s_cal_cancel(phy, "no firmware call");
		e9s_refuse(E9810_REF_CAL);
		return -EBUSY;
	}

	if (!ret) {
		c->slept = true;
	} else {
		c->early = true;
		/*
		 * 4.9 treats any return as an early wakeup ("return to
		 * originator"). PSCI 0 and NOT_SUPPORTED (-1 -> -EOPNOTSUPP,
		 * this EL3's early return, suspend-s1.md 3.6) are that; any
		 * other PSCI error is a refusal we never saw on 4.9: latched.
		 */
		if (c->psci_ret && c->psci_ret != -EOPNOTSUPP)
			e9s_fault(E9810_FAULT_PSCI);
	}
	/* fix2 (Sol R1, 26.9): the CAL exit before any syscore resume, as 4.9 */
	e9s_deep_exit(c);
	/*
	 * Then CL0, as 4.9's watchdog syscore resume came after its CAL exit
	 * (the CAL restores CMU_PERIS, the block's Q-channel): a SYS_SLEEP
	 * that reset the block leaves no watchdog until the device resume;
	 * put the kept-armed setup back now, so a hang in the rest of the
	 * resume ends in a reset. Also after a failed CAL exit: the device
	 * resume would touch the block anyway, and this is the only reset.
	 */
	if (c->wdt_armed) {
		c->wdt_back = s3c2410wdt_crownlte_deep_return(&c->wdt_found,
							      &c->wdt_proof);
		e9s_crumb("wdt", "deep_return=%d found=%x wtcon=%x cnt=%x->%x/%uus pmu=%x/%x\n",
			  c->wdt_back, c->wdt_found, c->wdt_proof.wtcon,
			  c->wdt_proof.wtcnt0, c->wdt_proof.wtcnt1,
			  c->wdt_proof.waited_us, c->wdt_proof.pmu_disable,
			  c->wdt_proof.pmu_mask);
	}
	return 0;
}

/*
 * fix2 (Sol R1-1, sleep-1.md 20.6): the pad restore before the CAL exit
 * was incomplete, so pads of FSYS0/FSYS1/PERIC0/PERIC1 now run on reset
 * or unverified GPIO registers (r18: codec and BT expander reset, Wi-Fi
 * off, the UART storm). The phone must not resume on them: restart here,
 * in .wake, before any device resumes. Device interrupts are still off
 * (resume_device_irqs() follows the noirq phase), the file systems were
 * synced when this suspend started (no CONFIG_SUSPEND_SKIP_SYNC) and user
 * space is frozen, so a restart without device shutdown loses no more
 * than one with it, and runs nothing against the wrong pins. The route is
 * the diagnostic restart driver's checked emergency restart (normal boot
 * reasons, ACPM STOP, then the restart guard's PMU SWRESET: a normal
 * boot), checked available at .prepare (E9810_REF_RESTART). It waits up
 * to 10 s for system_transition_mutex, which this suspend holds, then
 * goes on. If it refuses anyway: panic(). On the daily DT that is
 * panic=30, whose emergency_restart() the guard refuses (no preparation),
 * so the CL0 backstop armed first (below) resets.
 * fix3 (Sol R2-2, 20.7): a restart that writes SWRESET but does not reset
 * halts in machine_restart() and never reaches the panic. So CL0 first
 * becomes the backstop, as the trial watch's recovery does it
 * (s3c2410wdt_crownlte_stop_petting_rearm(): petting stopped for good,
 * the backstop count loaded, reset routing on, proven counting); checked
 * possible at .prepare. The restart (about 10 s: it waits for
 * system_transition_mutex) comes well before the backstop's 60 s; if the
 * proof fails, the restart is still tried.
 */
static void e9s_pads_restart(struct e9s_cycle *c)
{
	struct crownlte_wdt_proof proof;
	int ret;

	pr_emerg("deep: GPIO pads NOT restored (%d of %d banks, clock failed %#x, %u registers wrong): restarting before any device resumes\n",
		 c->pads_restored, c->pads_saved, c->pad_rest.clk_failed,
		 c->pad_rest.mismatch);
	ret = s3c2410wdt_crownlte_stop_petting_rearm("GPIO pads not restored", &proof);
	if (ret < 0)
		pr_emerg("deep: CL0 backstop NOT proven (%d, faults %#x): restarting anyway\n",
			 ret, ret == -ENODEV ? 0 : crownlte_wdt_proof_faults(&proof));
	else
		pr_emerg("deep: CL0 backstop proven: a reset within %d s if the restart does not happen\n",
			 ret);
	ret = exynos9810_diagnostic_emergency_restart("GPIO pads not restored after deep sleep");
	panic("sleep: GPIO pads not restored after deep sleep, emergency restart refused (%d)\n",
	      ret);
}

static const char * const e9s_win_name[] = {
	[E9810_WIN_CLEAR] = "clear",
	[E9810_WIN_CPU] = "cpu",
	[E9810_WIN_SYSCORE] = "syscore",
	[E9810_WIN_ENTER] = "enter",
	[E9810_WIN_PADS] = "pads",
	[E9810_WIN_MASK] = "",		/* the mask's PMU offset */
	[E9810_WIN_IDLE] = "idle-ip",
	[E9810_WIN_CAL] = "cal",
	[E9810_WIN_CALL] = "call",
};

/*
 * wakewin-a (sleep-1.md 25): one line per deep cycle that reached
 * .prepare_late, printed here with interrupts on (it is long for a note):
 * the first and the last point, and every point whose status differs from
 * the one before it, so each change is named by the step after which it was
 * first read. "call" carries the alive pads the PMU sees at the call: gpq0
 * (the BT UART: RXD 0, TXD 1, RTS 2, CTS 3) and gpa2-3 (BT_HOST_WAKE),
 * raw: no source here says whether DAT follows a pad in its UART function
 * (CON 2), so CON is printed with it.
 */
static void e9s_win_report(struct e9s_cycle *c)
{
	static char buf[32 * E9810_WIN_MAX];
	const struct e9810_win *w = &c->win;
	unsigned int i, len = 0;
	bool call = false;

	WRITE_ONCE(c->win_on, false);
	if (!w->n || !crownlte_loglimit(&e9s_win_ll))
		return;
	for (i = 0; i < E9810_WIN_MAX; i++) {
		if (!e9810_win_show(w, i))
			continue;
		if (w->pt[i] == E9810_WIN_CALL)
			call = true;
		len += scnprintf(buf + len, sizeof(buf) - len, "%s%s", len ? ", " : "",
				 e9s_win_name[w->pt[i]]);
		if (w->pt[i] == E9810_WIN_CPU)
			len += scnprintf(buf + len, sizeof(buf) - len, "%u",
					 w->arg[i]);
		else if (w->pt[i] == E9810_WIN_MASK)
			len += scnprintf(buf + len, sizeof(buf) - len, "%#x",
					 w->arg[i]);
		len += scnprintf(buf + len, sizeof(buf) - len, " %#x/%#x",
				 w->st[i][0], w->st[i][1]);
	}
	if (call)
		pr_info("deep: wake status window (%u points): %s; at the call gpq0 CON %#x DAT %#x, gpa2 DAT %#x\n",
			w->n, buf, c->win_gpq0_con, c->win_gpq0_dat, c->win_gpa2_dat);
	else
		pr_info("deep: wake status window (%u points): %s; no firmware call\n",
			w->n, buf);
}

/*
 * platform_resume_noirq(): after "Enabling non-boot CPUs" in every deep
 * cycle that took them down. A CPU online at .prepare and not online now
 * is always reported, with what its STARTING hook recorded; deep-b fix2
 * (Sol R1-3): such a cycle is a fault (cpu-not-back: no further deep sleep
 * this boot) and never counts as a sleep (e9810_cycle_outcome()).
 */
static void e9s_wake(void)
{
	struct e9s_cycle *c = &e9s.cyc;
	unsigned int cpu;

	e9s_notes_flush();
	c->cpus_missing = 0;
	for_each_possible_cpu(cpu) {
		struct e9s_hp *hp = per_cpu_ptr(&e9s_hp, cpu);
		unsigned int phy = e9s.phycpu[cpu];
		u32 st, inf;

		if (cpu_online(cpu) || !(c->online_before & BIT(cpu)))
			continue;
		c->cpus_missing |= BIT(cpu);
		st = pmu_rd(pmu_cpu_status[phy]);
		inf = pmu_rd(PMU_CPU_INFORM(phy));
		if (!hp->prep_cnt)
			pr_err("thaw: cpu%u NOT online: no bring-up reached its CPU_ON prepare; status=%#x INFORM=%#x\n",
			       cpu, st, inf);
		else if (!hp->start_in_cnt)
			pr_err("thaw: cpu%u NOT online: STARTING not reached; status=%#x INFORM=%#x\n",
			       cpu, st, inf);
		else if (!hp->start_out_cnt)
			pr_err("thaw: cpu%u NOT online: STARTING entered +%llu us after CPU_ON next, CAL hooks did not return; status=%#x INFORM=%#x\n",
			       cpu, e9s_ticks_us(hp->prep_cnt, hp->start_in_cnt),
			       st, inf);
		else
			pr_err("thaw: cpu%u NOT online: STARTING CAL ret %d (returned +%llu us after CPU_ON next); status=%#x INFORM=%#x\n",
			       cpu, hp->up_ret,
			       e9s_ticks_us(hp->prep_cnt, hp->start_out_cnt),
			       st, inf);
	}
	if (c->cpus_missing) {
		e9s_fault(E9810_FAULT_THAW);
		pr_err("thaw: done, %u of %u CPUs online: INCOMPLETE (missing %#x): fault cpu-not-back, no further deep sleep this boot\n",
		       num_online_cpus(), num_possible_cpus(), c->cpus_missing);
	} else if (e9s_thaw_logging()) {
		pr_info("thaw: done, %u of %u CPUs online\n", num_online_cpus(),
			num_possible_cpus());
	}
	e9s_thaw_log_set(false);
	e9s_win_report(c);
	e9s_trial_stat2_restore(c);
	e9s_trial_aprtc_wake(c);	/* TRIAL ONLY, sleep-1.md 26.8 */
	if (c->pads_restart)
		e9s_pads_restart(c);
}

/* ------------------------------------------------------------------------ */
/* Syscore (deep only: s2idle never runs syscore)                           */
/* ------------------------------------------------------------------------ */

/* Registered last, so it runs first: CPU0 alone, interrupts off. */
static int e9s_syscore_suspend(void)
{
	struct e9s_cycle *c = &e9s.cyc;
	unsigned int cpu, phy0 = e9s.phycpu[smp_processor_id()];
	u32 cp, st, bad = 0, gc = 0;
	int ret, dom, scan;

	if (!c->deep)
		return 0;	/* defensive: syscore only runs for deep */
	e9s_win_rec(E9810_WIN_SYSCORE, 0);	/* sleep-1.md 25 */

	cp = pmu_rd(PMU_CP_STAT);
	if (!cp && !e9s.sleep_with_cp_off) {
		e9s_note(true, "deep refused: sleep canceled by CP reset (CP_STAT 0)\n");
		e9s_refuse(E9810_REF_CP);
		return -EBUSY;
	}
	for_each_possible_cpu(cpu) {
		if (e9s.phycpu[cpu] == phy0)
			continue;
		st = pmu_rd(pmu_cpu_status[e9s.phycpu[cpu]]);
		if (st & PMU_CPU_STATUS_ON) {
			e9s_note(true, "deep refused: cpu%u still powered (status %#x)\n",
				 cpu, st);
			e9s_refuse(E9810_REF_CORES);
			return -EBUSY;
		}
	}
	e9s_display_hw(&dom, &scan, &gc);
	if (!e9810_display_late_ok(dom, scan, e9s.display_trial)) {
		e9s_note(true, "deep refused: the display is not proven off at syscore (domain %s, GLOBAL_CONTROL %#x)\n",
			 dom ? "on" : "off", gc);
		e9s_refuse(E9810_REF_DPU);
		return -EBUSY;
	}
	/* re-read the PHYs: nothing after .prepare may have powered them */
	if (!e9s_phys_isolated(e9s.usb_phy_off, e9s.nr_usb_phy, &bad) ||
	    (e9s.has_ufs_phy &&
	     !e9s_phys_isolated(&e9s.ufs_phy_off, 1, &bad))) {
		e9s_note(true, "deep refused: PHY PMU %#x reads %#x at syscore\n",
			 bad >> 16, bad & 0xffff);
		e9s_refuse(bad >> 16 == e9s.ufs_phy_off && e9s.has_ufs_phy ?
			   E9810_REF_UFS_PHY : E9810_REF_USB_PHY);
		return -EBUSY;
	}
	/* int13 r1: the host role once more, lock-free (interrupts off) */
	ret = exynos9810_max77705_otg_host_cached();
	if (e9810_otg_late(ret) != E9810_REF_NONE) {
		e9s_note(true, "deep refused: the phone is the USB host at syscore\n");
		e9s_refuse(E9810_REF_OTG_HOST);
		return -EBUSY;
	}

	c->syscore_ready = true;
	return 0;
}

/* 4.9 s3c2410wdt syscore resume: CL0 watchdog reset routing back on. */
static void e9s_wdt_routing_fix(void)
{
	u32 a, b;

	regmap_update_bits(e9s.pmu, PMU_WDT_AUTO_DISABLE, PMU_WDT_CL0_BIT, 0);
	regmap_update_bits(e9s.pmu, PMU_WDT_MASK_RESET, PMU_WDT_CL0_BIT, 0);
	a = pmu_rd(PMU_WDT_AUTO_DISABLE);
	b = pmu_rd(PMU_WDT_MASK_RESET);
	if ((a | b) & PMU_WDT_CL0_BIT) {
		e9s_fault(E9810_FAULT_WDT_ROUTE);
		e9s_note(true, "watchdog reset routing did not read back clear: 0x408=%#x 0x40c=%#x\n",
			 a, b);
	}
}

/*
 * 4.9 exynos_show_wakeup_reason(): WAKEUP_STAT bit 0 = an EINT (pending in
 * EINT_PEND and not masked in that sleep's 0x60c), other bits = SPIs from
 * the DT table, then WAKEUP_STAT2 (4.9 extra_wakeup_stat) from its own
 * table. Mapped IRQs go to the wakeup_reason log (the IRQ core adds
 * the same IRQ again when the wake-armed handler runs; the list keeps one).
 * Only when nothing maps is an "abnormal" reason logged, since that one
 * blocks later IRQ reasons for this resume. An early return logs nothing:
 * the interrupt that ended the WFI fires right after and the IRQ core
 * records it.
 */
static void e9s_report_wakeup(struct e9s_cycle *c)
{
	unsigned int bits = 0, bit, pin, mapped = 0;
	u32 unmapped2 = 0;
	const char *bank;
	int irq, spi;

	if (c->early)
		return;
	if (c->wakeup_stat & BIT(0))
		bits = e9810_eint_wake_bits(c->eint_pend, c->wmask_60c);
	for (bit = 0; bit < 32; bit++) {
		if (!(bits & BIT(bit)))
			continue;
		bank = "?";
		pin = 0;
		irq = exynos9810_eint_wake_virq(bit, &bank, &pin);
		if (irq > 0) {
			log_irq_wakeup_reason(irq);
			mapped++;
		} else {
			e9s_note(false, "wakeup: EINT %s-%u (wake bit %u, no Linux IRQ)\n",
				 bank, pin, bit);
		}
	}
	for (bit = 1; bit < 32; bit++) {
		if (!(c->wakeup_stat & BIT(bit)))
			continue;
		spi = e9810_wakeup_stat_spi(e9s.wakeup_irqno, bit);
		irq = spi >= 0 && e9s.gic_domain ?
		      irq_find_mapping(e9s.gic_domain, spi + 32) : 0;
		if (irq > 0) {
			log_irq_wakeup_reason(irq);
			mapped++;
		} else {
			e9s_note(false, "wakeup: WAKEUP_STAT bit %u (SPI %d, no Linux IRQ)\n",
				 bit, spi);
		}
	}
	for (bit = 0; bit < 32; bit++) {
		if (!(c->wakeup_stat2 & BIT(bit)))
			continue;
		spi = e9810_wakeup_stat2_spi(e9s.wakeup2_irqno, bit);
		irq = spi >= 0 && e9s.gic_domain ?
		      irq_find_mapping(e9s.gic_domain, spi + 32) : 0;
		if (irq > 0) {
			log_irq_wakeup_reason(irq);
			mapped++;
		} else {
			unmapped2 |= BIT(bit);
		}
	}
	/* fix3 (sleep-1.md 23.8): one note, not one per bit (16 notes) */
	if (unmapped2)
		e9s_note(false, "wakeup: WAKEUP_STAT2 %#x: bits %#x have no Linux IRQ\n",
			 c->wakeup_stat2, unmapped2);
	if (!mapped)
		log_abnormal_wakeup_reason("deep sleep: WAKEUP_STAT %#x/%#x EINT_PEND %#x %#x %#x %#x 0x60c %#x",
					   c->wakeup_stat, c->wakeup_stat2,
					   c->eint_pend[0], c->eint_pend[1],
					   c->eint_pend[2], c->eint_pend[3],
					   c->wmask_60c);
}

static void e9s_syscore_resume(void)
{
	struct e9s_cycle *c = &e9s.cyc;
	unsigned int phy0 = e9s.phycpu[smp_processor_id()];
	int ret2;

	WRITE_ONCE(c->win_on, false);	/* sleep-1.md 25: the window has ended */
	if (!c->syscore_ready)
		return;
	c->syscore_ready = false;

	/*
	 * .enter skipped: deep-b fix2 (Sol R1-1) asks the suspend core what
	 * it did (a wakeup or pm_test: neutral; a later syscore suspend
	 * failed: refusal with backoff). Never pm_wakeup_pending() again: the
	 * core's check consumed a wakeup that only moved the counters.
	 */
	if (!c->enter_called) {
		enum e9810_refusal r;

		c->core_step = suspend_syscore_step();
		r = e9810_enter_skipped(c->core_step);
		if (r != E9810_REF_NONE)
			e9s_refuse(r);
	}

	if (!c->smc) {
		e9s_note(false, "deep undo: no CPU_SUSPEND, syscore resume complete (.enter %s)\n",
			 c->enter_called ? "returned without the SMC" :
			 c->core_step == E9810_CORE_WAKEUP ? "skipped: wakeup pending" :
			 c->core_step == E9810_CORE_TEST ? "skipped: pm_test core" :
			 "skipped: a later syscore suspend failed");
		e9s_thaw_log_decide(!c->cal_ret);
		return;
	}
	/*
	 * sleep-1.md 26.9: the CAL exit and CL0 ran in .enter
	 * (e9s_deep_exit()); the other syscore resumes (cpu_pm, timekeeping
	 * with the MCT broadcast, sched_clock, irq_pm, pinctrl) returned.
	 */
	e9s_crumb("sys", "syscore resume\n");
	if (c->wdt_back == 1 || c->wdt_back == -EBUSY || c->wdt_back == -EIO)
		e9s_note(c->wdt_back != 1,
			 "deep: CL0 watchdog after the firmware return and the CAL exit: WTCON %#x, %s (faults %#x: WTCON %#x WTCNT %#x -> %#x in %u us, PMU %#x/%#x)\n",
			 c->wdt_found, c->wdt_back == 1 ?
			 "lost in SYS_SLEEP, re-armed with the suspend's setup" :
			 c->wdt_back == -EIO ?
			 "re-armed but NOT proven counting with its reset routed" :
			 "not re-armed here (the sleep watch's recovery owns it, or no reload allowed)",
			 c->wdt_back == -EBUSY ? 0 :
			 crownlte_wdt_proof_faults(&c->wdt_proof),
			 c->wdt_proof.wtcon, c->wdt_proof.wtcnt0,
			 c->wdt_proof.wtcnt1, c->wdt_proof.waited_us,
			 c->wdt_proof.pmu_disable, c->wdt_proof.pmu_mask);
	/*
	 * sleep-1.md 26.8, TRIAL ONLY: the AP RTC alarm taken back once the
	 * CAL exit (or earlywakeup) has run: it restores CMU_APM, whose
	 * APBIF_RTC Q-channel is in the SYS_SLEEP save list (K49
	 * flexpmu_cal_system_exynos9810.h:1154), so the AP RTC is not touched
	 * earlier in the resume than 4.9 touched its APM block; not at all
	 * after a failed CAL exit (26.9). Reported at .wake.
	 */
	if (c->aprtc_armed) {
		e9s_trial_aprtc_back(c, true);
		e9s_crumb("rtc", "INTP=%x sec=%x->%x alm=%x tick=+%x off=%d\n",
			  c->aprtc_intp, c->aprtc_sec0, c->aprtc_sec1,
			  c->aprtc_alm, c->aprtc_tick1 - c->aprtc_tick0,
			  c->aprtc_off);
	}
	e9s_write_sleep_masks(0, 0);	/* TRIAL ONLY 0x644/0x610: saved values at .wake */
	/* deep-b fix2 (Sol R1-2): verified before the thaw and idle resume */
	ret2 = e9s_cpu0_disarm(phy0, c->early ? "early return" : "resume", true);
	e9s_wdt_routing_fix();
	s3c2410wdt_crownlte_ping();
	if (c->early)
		e9s_note(false, "deep undo: CAL earlywakeup=%d CPU0 reset=%d\n",
			 c->cal_ret, ret2);
	e9s_report_wakeup(c);
	e9s_thaw_log_decide(!c->cal_ret && !ret2);
	e9s_crumb("done", "disarm=%d; next: Enabling non-boot CPUs\n", ret2);
}

static struct syscore_ops e9s_syscore_ops = {
	.suspend	= e9s_syscore_suspend,
	.resume		= e9s_syscore_resume,
};

/* Called for s2idle too. Classifies the cycle and feeds the model. */
static void e9s_end(void)
{
	struct e9s_cycle *c = &e9s.cyc;
	enum e9810_outcome out;
	bool tmu_ok;
	u64 ms = 0;

	e9s_notes_flush();
	e9s_thaw_log_set(false);	/* .wake does not run after every failure */
	if (c->deep) {
		bool dpu_fault = false;

		tmu_ok = exynos9810_acpm_tmu_resume_status(NULL, NULL, NULL);
		if (!tmu_ok && exynos9810_acpm_tmu_suspend_configured())
			e9s_fault(E9810_FAULT_TMU_RESUME);
		/* Sol R1-S3: a display not restored is a fault, never a success */
		exynos9810_dpu_deep_state(&dpu_fault);
		if (dpu_fault) {
			e9s_fault(E9810_FAULT_DPU);
			pr_err("deep cycle: the display was NOT restored (see the DPU deep resume line)\n");
		}
	}

	mutex_lock(&e9s.arb_lock);
	out = e9810_cycle_outcome(c->deep, c->refusal, c->slept, c->smc,
				  c->cpus_missing);
	switch (out) {
	case E9810_OUT_S2IDLE:
		e9s.cnt_s2idle++;
		break;
	case E9810_OUT_THAW_FAULT:
		e9s.cnt_thaw_fault++;
		break;
	case E9810_OUT_REFUSED:
		e9s.cnt_refused++;
		e9s.cnt_ref[c->refusal]++;
		e9s.last_refusal = c->refusal;
		break;
	case E9810_OUT_SLEPT:
		e9s.cnt_slept++;
		e9s.slept_ticks += c->cnt1 - c->cnt0;
		break;
	case E9810_OUT_EARLY:
		e9s.cnt_early++;
		break;
	default:
		e9s.cnt_aborted++;
		break;
	}
	e9s_fold_faults_locked();
	e9810_sleep_record(&e9s.pol, out, 0, boot_ms());
	e9s.last = *c;
	mutex_unlock(&e9s.arb_lock);

	if (!c->deep)
		return;
	if (c->cnt1 > c->cnt0)
		ms = div_u64((c->cnt1 - c->cnt0) * 1000, arch_timer_get_cntfrq());
	if (out == E9810_OUT_REFUSED || out == E9810_OUT_EARLY ||
	    out == E9810_OUT_THAW_FAULT || crownlte_loglimit(&e9s_ll))
		pr_info("deep cycle: %s%s%s psci=%d cal=%d WAKEUP_STAT=%#x/%#x EINT_PEND=%#x %#x %#x %#x 0x60c=%#x %llu ms\n",
			out == E9810_OUT_SLEPT ? "slept" :
			out == E9810_OUT_EARLY ? "early return" :
			out == E9810_OUT_ABORTED ? "aborted by a wakeup event" :
			out == E9810_OUT_THAW_FAULT ? "CPU not back after: " :
			"refused: ",
			out == E9810_OUT_REFUSED ? ref_name[c->refusal] :
			out != E9810_OUT_THAW_FAULT ? "" :
			c->refusal != E9810_REF_NONE ? ref_name[c->refusal] :
			c->slept ? "slept" : c->smc ? "early return" : "abort",
			e9s.pol.backoff_until_ms ? " (backoff armed)" : "",
			c->psci_ret, c->cal_ret, c->wakeup_stat,
			c->wakeup_stat2, c->eint_pend[0], c->eint_pend[1],
			c->eint_pend[2], c->eint_pend[3], c->wmask_60c, ms);
}

/* ------------------------------------------------------------------------ */
/* int16 unattended sleep test (trial DTBs only, never the daily DTB)       */
/* ------------------------------------------------------------------------ */

/*
 * samsung,trial-sleep-plan = <mode seconds>...: up to four steps, mode 0 =
 * s2idle, 1 = deep. Each step is one suspend that Android starts by itself
 * after the screen goes off: at PM_SUSPEND_PREPARE a CLOCK_BOOTTIME_ALARM is
 * armed (the alarmtimer programs the wake alarm RTC, the S-RTC) and an s2idle
 * step turns the deep request down (as the "user" veto); at PM_POST_SUSPEND
 * one line gives that attempt's evidence and e9810_plan_verdict(). A step
 * whose attempt was not its sleep is tried again (three platform cycles at
 * most); then the next step. After the last step every later suspend prints
 * the summary again (the trial's pstore console keeps the end of the log).
 * samsung,trial-deep-on-usb-host lifts the usb-host veto alone (every other
 * veto and the late checks, the USB PHY isolation included, stay).
 */
static struct e9s_plan {
	struct alarm alarm;
	bool armed, active, done;
	unsigned int step, attempt, nocycle;
	enum e9810_plan_result res[E9S_PLAN_MAX];
	const char *why[E9S_PLAN_MAX];
	u32 c_s2idle, c_slept, c_early, c_aborted, c_refused, c_thaw_fault;
	s64 gap0_ns, expiry_ns;
	int fired;
	bool rtc_logged, rtc_seen;
} e9s_plan;

static const char * const e9s_plan_res_name[] = {
	[E9810_PLAN_PASS] = "PASS",
	[E9810_PLAN_RETRY] = "RETRY",
	[E9810_PLAN_INCONCLUSIVE] = "INCONCLUSIVE",
	[E9810_PLAN_FAIL] = "FAIL",
};

static enum alarmtimer_restart e9s_plan_fired(struct alarm *a, ktime_t now)
{
	WRITE_ONCE(e9s_plan.fired, 1);
	return ALARMTIMER_NORESTART;
}

/*
 * deep-b fix2 (Sol R1): the plan's thaw logging override lasts while steps
 * are left (it covers the last step's own cycle: the step ends at its
 * PM_POST_SUSPEND), not for the rest of the boot.
 */
static bool e9s_plan_running(void)
{
	return e9s_plan.active && !e9s_plan.done;
}

/* The arbiter runs in pm_suspend(), before PM_SUSPEND_PREPARE. */
static bool e9s_plan_force_s2idle(void)
{
	return e9s_plan.active && !e9s_plan.done &&
	       e9s.plan_mode[e9s_plan.step] == E9810_PLAN_S2IDLE;
}

/* sleep-1.md 25: the second attempt of a deep step (attempt counts finished ones) */
static bool e9s_plan_deep_retry(void)
{
	return e9s_plan_running() &&
	       e9s.plan_mode[e9s_plan.step] == E9810_PLAN_DEEP &&
	       e9s_plan.attempt == 1;
}

/* sleep-1.md 26.8: any attempt of a deep step, its PMIC RTC alarm started */
static bool e9s_plan_deep_step(void)
{
	return e9s_plan_running() && e9s_plan.armed &&
	       e9s.plan_mode[e9s_plan.step] == E9810_PLAN_DEEP;
}

/* sleep-1.md 26.8: time left to the step's PMIC RTC alarm (boottime) */
static s64 e9s_plan_alarm_left_ns(void)
{
	return e9s_plan.expiry_ns - ktime_get_boottime_ns();
}

static s64 e9s_gap_ns(void)
{
	return ktime_get_boottime_ns() - ktime_get_ns();
}

static void e9s_irq_name(unsigned int irq, char *buf, size_t len)
{
	struct irq_desc *desc = irq ? irq_to_desc(irq) : NULL;
	unsigned long flags;

	strscpy(buf, irq ? "(unnamed)" : "none", len);
	if (!desc)
		return;
	raw_spin_lock_irqsave(&desc->lock, flags);
	if (desc->action && desc->action->name)
		strscpy(buf, desc->action->name, len);
	raw_spin_unlock_irqrestore(&desc->lock, flags);
}

static void e9s_plan_summary(const char *when)
{
	struct e9s_plan *p = &e9s_plan;
	enum e9810_plan_result all = E9810_PLAN_PASS;
	char buf[192];
	int n = 0;
	unsigned int i;

	buf[0] = '\0';
	for (i = 0; i < e9s.plan_n; i++) {
		if (p->res[i] == E9810_PLAN_FAIL)
			all = E9810_PLAN_FAIL;
		else if (p->res[i] != E9810_PLAN_PASS && all != E9810_PLAN_FAIL)
			all = E9810_PLAN_INCONCLUSIVE;
		n += scnprintf(buf + n, sizeof(buf) - n, "%s step%u %s %us %s%s%s",
			       i ? "," : "", i + 1,
			       e9s.plan_mode[i] ? "deep" : "s2idle", e9s.plan_s[i],
			       e9s_plan_res_name[p->res[i]],
			       p->why[i][0] ? ":" : "", p->why[i]);
	}
	pr_info("trial plan: %s: verdict=%s:%s (cycles without a platform outcome %u)\n",
		when, e9s_plan_res_name[all], buf, p->nocycle);
}

static void e9s_plan_prepare(void)
{
	struct e9s_plan *p = &e9s_plan;
	u32 ms;

	/*
	 * fix5: CL0 counts through s2idle (samsung,keep-armed-in-plan-s2idle)
	 * only while the plan runs, where every step has its wake alarm;
	 * after it, s2idle stops CL0 as in the daily kernel, so a healthy
	 * s2idle without an alarm due is not reset. Told before every cycle.
	 */
	s3c2410wdt_crownlte_plan_s2idle(e9s_plan_running());
	if (p->done) {
		e9s_plan_summary("done");
		return;
	}
	mutex_lock(&e9s.arb_lock);
	p->c_s2idle = e9s.cnt_s2idle;
	p->c_slept = e9s.cnt_slept;
	p->c_early = e9s.cnt_early;
	p->c_aborted = e9s.cnt_aborted;
	p->c_refused = e9s.cnt_refused;
	p->c_thaw_fault = e9s.cnt_thaw_fault;
	mutex_unlock(&e9s.arb_lock);
	/*
	 * r8: the probe line runs before the RTC registers (it always read "NOT
	 * present yet"); say at the first step, and on any change, whether the
	 * alarmtimer has its wake RTC now, when the step alarm needs it.
	 */
	{
		bool rtc = alarmtimer_get_rtcdev() != NULL;

		if (!p->rtc_logged || p->rtc_seen != rtc) {
			p->rtc_logged = true;
			p->rtc_seen = rtc;
			if (rtc)
				pr_warn("exynos9810-sleep: TRIAL ONLY (samsung,trial-sleep-plan): trial plan: wake alarm RTC present (step %u)\n",
					p->step + 1);
			else
				pr_warn("exynos9810-sleep: TRIAL ONLY (samsung,trial-sleep-plan): trial plan: wake alarm RTC NOT present (step %u): the step alarm cannot wake the system\n",
					p->step + 1);
		}
	}
	ms = e9s.plan_s[p->step] * 1000;
	WRITE_ONCE(p->fired, 0);
	p->gap0_ns = e9s_gap_ns();
	p->expiry_ns = ktime_get_boottime_ns() + (s64)ms * NSEC_PER_MSEC;
	alarm_start(&p->alarm, ns_to_ktime(p->expiry_ns));
	p->armed = true;
}

static void e9s_plan_post(void)
{
	struct e9s_plan *p = &e9s_plan;
	struct e9810_plan_obs o = { };
	enum e9810_plan_result r;
	unsigned int irq = pm_wakeup_irq();
	const char *why;
	char name[48];
	bool next = false;

	if (p->done || !p->armed)
		return;
	p->armed = false;
	alarm_try_to_cancel(&p->alarm);
	o.mode = e9s.plan_mode[p->step];
	o.plan_ms = e9s.plan_s[p->step] * 1000;
	mutex_lock(&e9s.arb_lock);
	o.d_s2idle = e9s.cnt_s2idle - p->c_s2idle;
	o.d_slept = e9s.cnt_slept - p->c_slept;
	o.d_early = e9s.cnt_early - p->c_early;
	o.d_aborted = e9s.cnt_aborted - p->c_aborted;
	o.d_refused = e9s.cnt_refused - p->c_refused;
	o.d_thaw_fault = e9s.cnt_thaw_fault - p->c_thaw_fault;
	o.wdt_armed = e9s.last.deep && e9s.last.wdt_armed;
	o.wdt_timeout_s = e9s.last.wdt_timeout;
	mutex_unlock(&e9s.arb_lock);
	o.suspended_ms = div_s64(e9s_gap_ns() - p->gap0_ns, NSEC_PER_MSEC);
	o.wake_offset_ms = div_s64(ktime_get_boottime_ns() - p->expiry_ns, NSEC_PER_MSEC);
	e9s_irq_name(irq, name, sizeof(name));
	o.wake_irq_pmic = irq && !strcmp(name, "s2mps18-irq");
	r = e9810_plan_verdict(&o, &why);
	if (r == E9810_PLAN_RETRY && !strcmp(why, "no-platform-cycle")) {
		p->nocycle++;		/* the freeze or a device failed: not an attempt */
		return;
	}
	p->attempt++;
	pr_info("trial plan: step %u/%u attempt %u: want %s %u s: s2idle+%u slept+%u early+%u aborted+%u refused+%u thaw-fault+%u suspended %lld ms back %+lld ms from the alarm (fired %d) wake irq %u %s wdt %s %u s: %s%s%s\n",
		p->step + 1, e9s.plan_n, p->attempt, o.mode ? "deep" : "s2idle",
		e9s.plan_s[p->step], o.d_s2idle, o.d_slept, o.d_early, o.d_aborted,
		o.d_refused, o.d_thaw_fault, o.suspended_ms, o.wake_offset_ms,
		READ_ONCE(p->fired),
		irq, name, o.wdt_armed ? "armed" : "not armed", o.wdt_timeout_s,
		e9s_plan_res_name[r], why[0] ? ": " : "", why);
	if (r != E9810_PLAN_RETRY) {
		p->res[p->step] = r;
		p->why[p->step] = why;
		next = true;
	} else if (p->attempt >= E9S_PLAN_ATTEMPTS) {
		p->res[p->step] = E9810_PLAN_INCONCLUSIVE;
		p->why[p->step] = why;	/* the last attempt's reason */
		next = true;
	}
	if (!next)
		return;
	p->step++;
	p->attempt = 0;
	if (p->step >= e9s.plan_n) {
		p->done = true;
		s3c2410wdt_crownlte_plan_s2idle(false);
		e9s_plan_summary("done");
	}
}

static int e9s_plan_pm(struct notifier_block *nb, unsigned long ev, void *unused)
{
	if (ev == PM_SUSPEND_PREPARE)
		e9s_plan_prepare();
	else if (ev == PM_POST_SUSPEND)
		e9s_plan_post();
	return NOTIFY_DONE;
}

static struct notifier_block e9s_plan_nb = {
	.notifier_call = e9s_plan_pm,
};

static int e9s_plan_parse(struct device *dev, struct device_node *np)
{
	u32 v[2 * E9S_PLAN_MAX];
	int n, i;

	e9s.trial_usb_host_ok = of_property_read_bool(np, "samsung,trial-deep-on-usb-host");
	n = of_property_count_u32_elems(np, "samsung,trial-sleep-plan");
	if (n == -EINVAL)
		return 0;		/* no plan */
	if (n <= 0 || n % 2 || n > 2 * E9S_PLAN_MAX ||
	    of_property_read_u32_array(np, "samsung,trial-sleep-plan", v, n))
		return -EINVAL;
	for (i = 0; i < n / 2; i++) {
		if (v[2 * i] > E9810_PLAN_DEEP || v[2 * i + 1] < 10 || v[2 * i + 1] > 600)
			return -EINVAL;
		e9s.plan_mode[i] = v[2 * i];
		e9s.plan_s[i] = v[2 * i + 1];
	}
	e9s.plan_n = n / 2;
	return 0;
}

/*
 * sleep-1.md 26.8: the AP RTC, for the deep cycles' second wake input.
 * Called only by e9s_trial_start() once a plan is set up, so a DT without a
 * plan (every daily DT) never maps it. Its state at boot, read only.
 */
static void e9s_trial_aprtc_map(struct device *dev)
{
	e9s.aprtc = devm_ioremap(dev, E9S_APRTC_BASE, E9S_APRTC_SIZE);
	if (!e9s.aprtc) {
		dev_warn(dev, "TRIAL ONLY (samsung,trial-sleep-plan): AP RTC %#x not mapped: no second wake input\n",
			 E9S_APRTC_BASE);
		return;
	}
	atomic_notifier_chain_register(&panic_notifier_list, &e9s_aprtc_panic_nb);
	dev_warn(dev, "TRIAL ONLY (samsung,trial-sleep-plan): AP RTC %#x for the deep cycles (alarm %u s or more after the PMIC RTC alarm, 0x610 bit 1): at boot RTCCON %#x RTCALM %#x INTP %#x BCDSEC %#x\n",
		 E9S_APRTC_BASE, E9S_APRTC_AFTER_S,
		 aprtc_rd(APRTC_RTCCON), aprtc_rd(APRTC_RTCALM),
		 aprtc_rd(APRTC_INTP), aprtc_rd(APRTC_BCDSEC));
}

static void e9s_trial_start(struct device *dev)
{
	char buf[96];
	unsigned int i;
	int ret, n = 0;

	if (e9s.trial_usb_host_ok)
		dev_warn(dev, "TRIAL ONLY (samsung,trial-deep-on-usb-host): deep sleep with a USB host attached; the USB link drops while asleep\n");
	if (!e9s.plan_n)
		return;
	for (i = 0; i < e9s.plan_n; i++) {
		e9s_plan.res[i] = E9810_PLAN_INCONCLUSIVE;
		e9s_plan.why[i] = "not-run";
	}
	alarm_init(&e9s_plan.alarm, ALARM_BOOTTIME, e9s_plan_fired);
	ret = register_pm_notifier(&e9s_plan_nb);
	if (ret) {
		dev_err(dev, "trial plan: no PM notifier (%d): plan not run\n", ret);
		return;
	}
	e9s_trial_aprtc_map(dev);	/* sleep-1.md 26.8 */
	e9s_plan.active = true;
	for (i = 0; i < e9s.plan_n; i++)
		n += scnprintf(buf + n, sizeof(buf) - n, "%s%s %u s", i ? ", then " : "",
			       e9s.plan_mode[i] ? "deep" : "s2idle", e9s.plan_s[i]);
	dev_warn(dev, "TRIAL ONLY (samsung,trial-sleep-plan): %u steps: %s; default mem_sleep %s; wake alarm RTC %s\n",
		 e9s.plan_n, buf,
		 e9s.deep_default ? "deep" : "s2idle (deep steps cannot run)",
		 alarmtimer_get_rtcdev() ? "present" : "NOT present yet (the alarm needs it at each step)");
}

static const struct platform_suspend_ops e9s_ops = {
	.valid		= suspend_valid_only_mem,
	.begin		= e9s_begin,
	.prepare	= e9s_prepare,
	.prepare_late	= e9s_prepare_late,
	.enter		= e9s_enter,
	.wake		= e9s_wake,
	.end		= e9s_end,
};

/* ------------------------------------------------------------------------ */
/* sysfs                                                                    */
/* ------------------------------------------------------------------------ */

static ssize_t status_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	unsigned int i;
	int n = 0;
	u64 ms;

	mutex_lock(&e9s.arb_lock);
	e9s_fold_faults_locked();
	ms = div_u64(e9s.slept_ticks * 1000, arch_timer_get_cntfrq());
	n += sysfs_emit_at(buf, n, "deep_requests %u demoted %u s2idle %u slept %u early %u aborted %u refused %u slept_ms %llu thaw_faults %u\n",
			   e9s.cnt_deep_req, e9s.cnt_demoted, e9s.cnt_s2idle,
			   e9s.cnt_slept, e9s.cnt_early, e9s.cnt_aborted,
			   e9s.cnt_refused, ms, e9s.cnt_thaw_fault);
	{
		int dom, scan;
		u32 gc;

		e9s_display_hw(&dom, &scan, &gc);
		n += sysfs_emit_at(buf, n, "display domain_on %d scanning %d gc %#x retention_trial %d\n",
				   dom, scan, gc, e9s.display_trial);
	}
	n += sysfs_emit_at(buf, n, "vetoes_now");
	for (i = 0; i < E9810_NR_VETO; i++)
		if (e9s.last_vetoes & BIT(i))
			n += sysfs_emit_at(buf, n, " %s", veto_name[i]);
	n += sysfs_emit_at(buf, n, "\nveto_counts");
	for (i = 0; i < E9810_NR_VETO; i++)
		n += sysfs_emit_at(buf, n, " %s=%u", veto_name[i], e9s.cnt_veto[i]);
	n += sysfs_emit_at(buf, n, "\nrefusal_counts");
	for (i = 1; i < E9810_NR_REF; i++)
		n += sysfs_emit_at(buf, n, " %s=%u", ref_name[i], e9s.cnt_ref[i]);
	n += sysfs_emit_at(buf, n, "\nlast_refusal %s refusals_in_row %u backoff_ms %u\nfaults",
			   ref_name[e9s.last_refusal], e9s.pol.refusals_in_row,
			   e9s.pol.backoff_ms);
	for (i = 0; i < E9810_NR_FAULT; i++)
		if (e9s.pol.faults & BIT(i))
			n += sysfs_emit_at(buf, n, " %s", fault_name[i]);
	n += sysfs_emit_at(buf, n, "\nlast_deep psci %d cal %d wakeup_stat %#x/%#x eint_pend %#x %#x %#x %#x 0x60c %#x\n",
			   e9s.last.psci_ret, e9s.last.cal_ret,
			   e9s.last.wakeup_stat, e9s.last.wakeup_stat2,
			   e9s.last.eint_pend[0], e9s.last.eint_pend[1],
			   e9s.last.eint_pend[2], e9s.last.eint_pend[3],
			   e9s.last.wmask_60c);
	mutex_unlock(&e9s.arb_lock);
	return n;
}
static DEVICE_ATTR_RO(status);

static ssize_t deep_allowed_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", READ_ONCE(e9s.user_allowed));
}

static ssize_t deep_allowed_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	bool v;
	int ret = kstrtobool(buf, &v);

	if (ret)
		return ret;
	mutex_lock(&e9s.arb_lock);
	e9s.user_allowed = v;
	mutex_unlock(&e9s.arb_lock);
	return count;
}
static DEVICE_ATTR_RW(deep_allowed);

static struct attribute *e9s_attrs[] = {
	&dev_attr_status.attr,
	&dev_attr_deep_allowed.attr,
	NULL
};
ATTRIBUTE_GROUPS(e9s);

/* ------------------------------------------------------------------------ */
/* Probe                                                                    */
/* ------------------------------------------------------------------------ */

static int e9s_fail(struct device *dev, int err, const char *why)
{
	dev_err(dev, "not armed (s2idle only, the integration-10 behaviour): %s (%d)\n",
		why, err);
	return err;
}

static int e9s_parse(struct device *dev, struct device_node *np)
{
	struct device_node *psci;
	const char *def = NULL;
	u32 fn = 0, stat2[32] = { };
	int n, ret;

	if (of_property_read_u32(np, "samsung,sleep-mode-idx", &e9s.sleep_mode) ||
	    e9s.sleep_mode != E9S_SYS_SLEEP)
		return -EINVAL;
	if (of_property_read_u32(np, "samsung,sleep-psci-state", &e9s.psci_state) ||
	    e9s.psci_state != E9S_PSCI_SYS_SLEEP)
		return -EINVAL;
	psci = of_find_compatible_node(NULL, NULL, "arm,psci");
	if (psci) {
		of_property_read_u32(psci, "cpu_suspend", &fn);
		of_node_put(psci);
	}
	if (fn != E9S_PSCI_FN_CPU_SUSPEND || !psci_ops.cpu_suspend ||
	    get_psci_0_1_function_ids().cpu_suspend != E9S_PSCI_FN_CPU_SUSPEND)
		return -EINVAL;

	n = of_property_count_u32_elems(np, "samsung,wakeup-mask-offsets");
	if (n <= 0 || n > E9S_MAX_WMASK ||
	    of_property_count_u32_elems(np, "samsung,wakeup-masks") != n)
		return -EINVAL;
	e9s.nr_wmask = n;
	of_property_read_u32_array(np, "samsung,wakeup-mask-offsets",
				   e9s.wmask_off, n);
	of_property_read_u32_array(np, "samsung,wakeup-masks", e9s.wmask_val, n);
	/* 0x610 first: its armed value is checked after cal_pm_enter() */
	if (e9s.wmask_off[0] != 0x610)
		return -EINVAL;

	/* optional: without it non-EINT reasons log as "WAKEUP_STAT bit N" */
	n = of_property_count_u32_elems(np, "samsung,wakeup-stat-irqno");
	if (n == 32)
		of_property_read_u32_array(np, "samsung,wakeup-stat-irqno",
					   e9s.wakeup_irqno, 32);
	else if (n > 0)
		return -EINVAL;

	/*
	 * Diagnostic only (sleep-1.md 23, 23.7): 4.9 extra_wakeup_stat_irqno
	 * wakeup_stat4. Missing or invalid: one warning, and every WAKEUP_STAT2
	 * bit is logged raw. Never a probe failure.
	 */
	n = of_property_count_u32_elems(np, "samsung,wakeup-stat2-irqno");
	if (n > 0 && n <= 32 &&
	    of_property_read_u32_array(np, "samsung,wakeup-stat2-irqno",
				       stat2, n))
		n = -EIO;
	if (e9810_wakeup_stat2_table(e9s.wakeup2_irqno, stat2, n))
		dev_warn_once(dev, "samsung,wakeup-stat2-irqno missing or invalid (%d): WAKEUP_STAT2 bits are logged raw\n",
			      n);

	if (of_property_read_u32(np, "samsung,required-eint-wake-bits",
				 &e9s.required_wake))
		return -EINVAL;	/* the phone must be wakeable by something known */

	n = of_property_count_u32_elems(np, "samsung,usb-phy-pmu-offsets");
	if (n < 0)
		n = 0;
	if (n > E9S_MAX_PHY_PMU)
		return -EINVAL;
	e9s.nr_usb_phy = n;
	if (n)
		of_property_read_u32_array(np, "samsung,usb-phy-pmu-offsets",
					   e9s.usb_phy_off, n);
	e9s.has_ufs_phy = !of_property_read_u32(np, "samsung,ufs-phy-pmu-offset",
						&e9s.ufs_phy_off);
	e9s.ufs_np = of_parse_phandle(np, "samsung,ufs-host", 0);
	if (e9s.ufs_np && !e9s.has_ufs_phy)
		return -EINVAL;

	e9s.sleep_with_cp_off = of_property_read_bool(np, "samsung,sleep-with-cp-off");
	/* Sol R1-S2: the display is gated on its own hardware state */
	if (of_property_read_u32(np, "samsung,dpu-pmu-status", &e9s.dpu_status_off))
		return -EINVAL;
	e9s.display_trial = of_property_read_bool(np,
						  "samsung,deep-display-retention-trial");
	ret = e9s_plan_parse(dev, np);
	if (ret)
		return ret;
	of_property_read_string(np, "samsung,mem-sleep-default", &def);
	if (def && strcmp(def, "deep") && strcmp(def, "s2idle"))
		return -EINVAL;
	e9s.deep_default = def && !strcmp(def, "deep");
	return 0;
}

static void __iomem *e9s_map(struct platform_device *pdev, const char *name)
{
	struct resource *r = platform_get_resource_byname(pdev, IORESOURCE_MEM,
							  name);

	return r ? devm_ioremap(&pdev->dev, r->start, resource_size(r)) : NULL;
}

static int e9s_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node, *diag, *gic;
	const char *why;
	u32 mask = 0;
	int ret;

	/* the model's copy of enum suspend_syscore_step (e9810_enter_skipped()) */
	BUILD_BUG_ON(SUSPEND_SYSCORE_SUSPENDING != E9810_CORE_SUSPENDING ||
		     SUSPEND_SYSCORE_WAKEUP != E9810_CORE_WAKEUP ||
		     SUSPEND_SYSCORE_TEST != E9810_CORE_TEST ||
		     SUSPEND_SYSCORE_ENTER != E9810_CORE_ENTER);

	e9s.dev = dev;
	mutex_init(&e9s.arb_lock);
	e9s.user_allowed = true;

	/* The S0/S1 suspend diagnostics own the suspend ops in their DTBs. */
	diag = of_find_compatible_node(NULL, NULL, "samsung,exynos9810-pm");
	if (diag && of_device_is_available(diag)) {
		of_node_put(diag);
		return e9s_fail(dev, -EBUSY,
				"the exynos9810-pm suspend diagnostics are enabled in this DTB");
	}
	of_node_put(diag);

	ret = e9s_parse(dev, np);
	if (ret)
		return e9s_fail(dev, ret, "bad DT properties (mode 8, psci 0xc4000001/0x03000000, masks, required wake bits)");
	e9s.pmu = syscon_regmap_lookup_by_phandle(np, "samsung,pmu-syscon");
	if (IS_ERR(e9s.pmu))
		return e9s_fail(dev, PTR_ERR(e9s.pmu), "no PMU syscon");
	e9s.intr_gen = e9s_map(pdev, "intr-gen");
	e9s.alive = e9s_map(pdev, "gpio-alive");
	e9s.gicd = e9s_map(pdev, "gicd");
	e9s.decon = e9s_map(pdev, "decon");
	if (!e9s.intr_gen || !e9s.alive || !e9s.gicd || !e9s.decon)
		return e9s_fail(dev, -ENOMEM, "register maps");
	if (!cal_if_is_initialized())
		return dev_err_probe(dev, -EPROBE_DEFER, "CAL not ready\n");
	if (exynos9810_eint_wake_query(&mask))
		return e9s_fail(dev, -ENODEV,
				"the pinctrl EINT wake mask (samsung,eint-wakeup-mask-offset = <0x60c>) is not armed");
	gic = of_irq_find_parent(np);
	if (gic) {
		e9s.gic_domain = irq_find_host(gic);
		of_node_put(gic);
	}

	cpus_read_lock();
	why = e9s_init_topology();
	if (!why)
		why = e9s_setup_hooks();
	cpus_read_unlock();
	if (why)
		return e9s_fail(dev, -ENODEV, why);

	register_syscore_ops(&e9s_syscore_ops);
	suspend_set_ops_mem_default(&e9s_ops, e9s.deep_default);
	suspend_set_mem_arbiter(e9s_arbiter);
	e9s_trial_start(dev);

	dev_info(dev, "armed: deep = SYS_SLEEP (mode %u, PSCI %#x state %#x), default mem_sleep %s; masks 0x610=%#x; required EINT wake bits %#x (0x60c armed by pinctrl, now %#x); USB PHYs %u%s; UFS %s; G3D status %#x; s2idle whenever the arbiter vetoes\n",
		 e9s.sleep_mode, E9S_PSCI_FN_CPU_SUSPEND, e9s.psci_state,
		 e9s.deep_default ? "deep" : "s2idle", e9s.wmask_val[0],
		 e9s.required_wake, mask, e9s.nr_usb_phy,
		 e9s.nr_usb_phy ? "" : " (none checked)",
		 e9s.ufs_np ? "gated" : "not in the DT",
		 pmu_rd(PMU_EMBEDDED_G3D_STATUS));
	dev_info(dev, "display: deep only with the DPU domain off (sleep-2 screen off powers it off)%s\n",
		 e9s.display_trial ?
		 ", or stopped/with the DPU stop opt-in in the DISPLAY RETENTION TRIAL (the display may stay dead until reboot after a deep sleep)" :
		 "");
	return 0;
}

static const struct of_device_id e9s_of_match[] = {
	{ .compatible = "samsung,exynos9810-sleep" },
	{ }
};

static struct platform_driver e9s_driver = {
	.driver = {
		.name = "exynos9810-sleep",
		.of_match_table = e9s_of_match,
		.dev_groups = e9s_groups,
		.suppress_bind_attrs = true,
	},
	.probe = e9s_probe,
};
builtin_platform_driver(e9s_driver);
