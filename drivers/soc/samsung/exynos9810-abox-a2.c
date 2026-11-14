// SPDX-License-Identifier: GPL-2.0
/*
 * Exynos9810 (crownlte) audio stage A2: boot the ABOX ("Calliope") audio
 * DSP firmware in volatile DSP RAM, check that it answers, stop it again.
 *
 * This is the minimal boot path of the Samsung 4.9 ABOX driver, not the
 * driver itself (no ASoC, no DMA/UAIF/DSIF, no codec, no amps, no PM QoS):
 *   4.9 sound/soc/samsung/abox/abox.c  samsung_abox_probe() (IOMMU part),
 *       abox_enable(), abox_download_firmware(), abox_cpu_power(),
 *       abox_cpu_enable(), abox_request_dram_on(), abox_irq_handler(),
 *       abox_system_ipc_handler(), __abox_process_ipc(),
 *       abox_cpu_pm_ipc(), abox_disable()
 *   4.9 sound/soc/samsung/abox/abox_gic.c  abox_gic_init_gic(),
 *       abox_gic_irq_handler(), abox_gic_generate_interrupt()
 *   4.9 include/sound/samsung/abox_ipc.h  message layout
 * See Documentation/crownlte/audio-a2.md.
 *
 * Two platform drivers:
 *
 *  "samsung,exynos9810-abox-a2" (the gate, no registers of its own): at
 *  probe it installs and verifies the CL0 watchdog deadline (no-deadline
 *  mode: see a2_gate_probe()), reads the
 *  pd-aud power status in the always-on PMU, then takes the five AUD
 *  clocks through the clock framework (first pd-aud access: CMU_AUD rate
 *  reads, the 4.9 AUDIF rate). Only then does it open the guard
 *  exynos9810_abox_a2_guard() for the ABOX SysMMU and the ABOX node.
 *
 *  "samsung,exynos9810-abox-boot" (the ABOX): at probe it only maps its
 *  windows, allocates the firmware DRAM/IVA buffers and builds its own
 *  IOMMU domain with the fixed firmware IOVAs (no register access: the
 *  SysMMU is runtime-suspended until the self-test). A2b adds the 4.9 VSS
 *  firmware/parameter windows, backed by private zeroed RAM, and a private
 *  1 MiB sink behind any IOVA that faults, so a stray DSP access completes
 *  instead of stalling (Documentation/crownlte/audio-a2b.md). The self-test runs
 *  once per boot at samsung,abox-a2-selftest-ms on a CPU other than CPU0:
 *  firmware from /vendor/firmware (user-helper fallback, ueventd), SysMMU
 *  on, then per boot: ABOX GIC init, SYSREG MISC_CON, firmware copy,
 *  SYSPOWER_CTRL, PMU ABOX CPU power + enable, wait for "Calliope is ready
 *  to sing", ABOX_RESUME, run, ABOX_SUSPEND, wait for WFI, CPU enable and
 *  power off (the 4.9 order of the 8895 secure-boot path). Between two
 *  boots pd-aud is power-cycled through CAL as 4.9 runtime PM does (A2c,
 *  Documentation/crownlte/audio-a2c.md): only a fresh ABOX GIC lets the
 *  firmware take interrupts again after ABOX_SUSPEND. The ABOX CPU is left
 *  powered down (LOCAL_PWR_CFG 0, ENABLE_CPU 0), checked by a final PMU
 *  read. Once turned on, the ABOX SysMMU keeps translating with A2's domain
 *  until the next reset (never bypass; across the pd-aud cycle it is
 *  programmed again before the DSP starts). Without the A5 service system
 *  suspend is then refused; with it (int10 r1) a system suspend stops the
 *  service DSP, powers pd-aud off in the noirq phase and boots the
 *  service again after the resume (a2_pm_*()). A DSP that cannot be
 *  stopped ends the boot in a full-SoC reset: CL0 watchdog, else the
 *  diagnostic restart.
 *
 * Not touched: codec, amps, PMIC, /efs, UAIF/DSIF pins and pad retention,
 * AUD DVFS. pd-aud power only in the A2c cycle between boots (CAL
 * sequence + DTZPC SMC of 4.9); pd-aud ends on, as SBoot left it.
 *
 * Audio stage A5 (samsung,abox-a2-service, Documentation/crownlte/
 * audio-a5.md): after a PASS, one more boot (fresh pd-aud, the same path)
 * is kept running as the ABOX "service" for the ABOX ASoC driver, which
 * reaches the DSP only through the exynos9810_abox_svc_*() calls: IPC
 * (no DSP life-cycle messages), an allow-list of ASoC SFR registers, PCM
 * windows 0x91000000..0x92ffffff in A2's domain, firmware memory reads.
 * Every call refuses while a DSP access may be stalled in the SysMMU, after
 * a firmware fault and after shutdown, which stops the DSP the A2 way.
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/cpu.h>
#include <linux/completion.h>
#include <linux/cpumask.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/dma-map-ops.h>
#include <linux/firmware.h>
#include <linux/hrtimer.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/irqchip/arm-gic.h>
#include <linux/ktime.h>
#include <linux/mfd/syscon.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/reboot.h>
#include <linux/regmap.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <soc/samsung/cal-if.h>
#include <soc/samsung/crownlte-wdt.h>
#include <soc/samsung/crownlte_loglimit.h>
#include <soc/samsung/crownlte-trial.h>
#include <soc/samsung/exynos9810-abox-a2.h>
#include <soc/samsung/exynos9810-diagnostic-restart.h>
#include <soc/samsung/exynos9810-sysmmu-sink.h>

#define A2 "audio selftest A2: "

/*
 * int10 r1 (int8 loglimit rule): the routine lines of the A2 boot path
 * (stop, boot, pd-aud steps, GIC/PMU/clock state) are logged in full for
 * the bring-up and the first A2_PM_LOUD suspend/resume cycles, then at
 * debug level. Failures never go through this.
 */
#define A2_PM_LOUD		8
static bool a2_quiet;
static struct crownlte_loglimit a2_pm_ll =
	CROWNLTE_LOGLIMIT_INIT("audio A5 suspend/resume cycles (ABOX stop, pd-aud off/on, service boot)",
			       A2_PM_LOUD);

#define a2_info(fmt, ...)						\
do {									\
	if (READ_ONCE(a2_quiet))					\
		pr_debug(fmt, ##__VA_ARGS__);				\
	else								\
		pr_info(fmt, ##__VA_ARGS__);				\
} while (0)

#define a2_dev_info(dev, fmt, ...)					\
do {									\
	if (READ_ONCE(a2_quiet))					\
		dev_dbg(dev, fmt, ##__VA_ARGS__);			\
	else								\
		dev_info(dev, fmt, ##__VA_ARGS__);			\
} while (0)

/*
 * PMU (0x14060000, always on): 4.9 abox.c CONFIG_SOC_EXYNOS9810 block.
 * ABOX CPU power (A2c, Documentation/crownlte/audio-a2c.md):
 *  - ABOX_CPU_CONFIGURATION bit 0 LOCAL_PWR_CFG: power request for the
 *    ABOX CPU (4.9 abox_cpu_power()). Writing 1 with pd-aud on powers the
 *    CPU up (A2b r2: 0 -> 1 turned STATUS 0x20000 into 0x1); 0 powers it
 *    down.
 *  - ABOX_CPU_STATUS bit 0: the CPU is powered (4.9 polls it in
 *    abox_cpu_enable()). Bit 17 (0x20000) has read as set whenever bit 0
 *    was 0; not used.
 *  - ABOX_CPU_OPTION bit 28 ENABLE_CPU: lets the powered CPU run (4.9
 *    abox_cpu_enable()).
 *  - ABOX_CPU_STANDBY (0x3804) bit 28: STANDBYWFI of the ABOX CPU.
 * 4.9 on 9810 leaves LOCAL_PWR_CFG and ENABLE_CPU at 1 after
 * abox_disable() and lets runtime PM power pd-aud off: the CPU then has
 * no power at all. A2 keeps pd-aud on, so the idle state it leaves is
 * LOCAL_PWR_CFG 0 and ENABLE_CPU 0, STATUS bit 0 read back as 0.
 */
#define PMU_AUD_CONFIGURATION		0x4000
#define PMU_AUD_STATUS			0x4004
#define  PMU_AUD_STATUS_ON		0xf
#define PMU_GPIO_MODE_ABOX_SYS_PWR	0x1424
#define PMU_PAD_RETENTION_ABOX_OPTION	0x4170
#define PMU_ABOX_CPU_CONFIGURATION	0x415c
#define  ABOX_CPU_LOCAL_PWR_CFG		BIT(0)
#define PMU_ABOX_CPU_STATUS		0x4160
#define  ABOX_CPU_STATUS_ON		BIT(0)
#define PMU_ABOX_CPU_OPTION		0x4164
#define  ABOX_CPU_OPTION_ENABLE_CPU	BIT(28)
#define PMU_ABOX_CPU_STANDBY		0x3804
#define  ABOX_CPU_STANDBY_WFI		BIT(28)

/*
 * pd-aud through CAL (A2c): 4.9 DT pd-aud@14064000 cal_id and need_smc
 * (DTZPC save/restore SMC 0x82000410 for SYSREG_AUD 0x17C10204). The
 * unmodified 4.9 sequence: off = CMU_AUD save, DTZPC save, AUD_CONFIGURATION
 * 0 + wait STATUS 0; on = AUD_CONFIGURATION 0xf + wait, DTZPC restore,
 * CMU_AUD restore (flexpmu_cal_local_exynos9810.h aud_*).
 */
#define A2_PD_AUD_CAL_ID		0xb1380000
#define A2_PD_AUD_NEED_SMC		0x17c10204
#define A2_PD_AUD_OFF_MS		10

/* ABOX GIC distributor words read for the state lines (IDs 0..159) */
#define A2_GIC_WORDS			5

/* ABOX SFR (4.9 abox.h) */
#define ABOX_VERSION			0x0004
#define ABOX_SYSPOWER_CTRL		0x0010
#define ABOX_SYSPOWER_STATUS		0x0014
#define ABOX_CPU_R(x)			(0x2c00 + (x) * 4)
#define ABOX_CPU_PC			0x2c3c
#define ABOX_CPU_L2C_STATUS		0x2c40
/* SYSREG_AUD */
#define ABOX_SYSREG_MISC_CON		0x032c

/* firmware layout (4.9 abox.h), fixed by the firmware */
#define DRAM_FIRMWARE_SIZE		(SZ_16M + SZ_2M)
#define IOVA_DRAM_FIRMWARE		0x80000000UL
#define IVA_FIRMWARE_SIZE		SZ_512K
#define IOVA_IVA_FIRMWARE		0x90000000UL
#define IOVA_CHIPID			0x10000000UL	/* 4.9: identity */
#define AUDIF_RATE_HZ			24576000

/*
 * VSS windows (A2b, Documentation/crownlte/audio-a2b.md). 4.9 samsung_abox_probe()
 * maps the modem shared memory there: IOVA_VSS_FIRMWARE = shm_get_vss_base(),
 * shm_get_vss_size() (DT shmem,vss_size = 0x700000 when the CP memory map
 * table is not used) and IOVA_VSS_PARAMETER = shm_get_vparam_base(),
 * shm_get_vparam_size() (CP memory map "VPA" entry). The firmware's own MMU
 * table (calliope_sram.bin 0x1af0..0x1b0e) maps 0xA0000000 6 MiB, 0xA0600000
 * 1 MiB and 0xA1000000 2 MiB, and the DRAM firmware clears the word at
 * 0xA0670000 at boot (calliope_dram.bin 0x80002d58, called from SRAM
 * 0x108a). A2b backs both windows with private zeroed RAM of those sizes,
 * never with modem memory: zero is the "VSS not started" state 4.9 also
 * gives the firmware (abox_vss probe writes 0 at VSS + magic_offset
 * 0x600000; ABOX_START_VSS is only sent once the modem is online).
 */
#define IOVA_VSS_FIRMWARE		0xA0000000UL
#define VSS_FIRMWARE_SIZE		(SZ_4M + SZ_2M + SZ_1M)
#define IOVA_VSS_PARAMETER		0xA1000000UL
#define VSS_PARAMETER_SIZE		SZ_2M
/* one private 1 MiB buffer behind every IOVA that faults (A2b) */
#define A2_SINK_SIZE			SZ_1M
#define A2_SINK_LOG			8
#define A2_SINK_BUSY_MAX		1000

/*
 * Chip-ID registers copied into the snapshot page at IOVA_CHIPID: the ones
 * the 4.9 exynos9810 chipid driver reads (PRODUCT_ID, unique ID low/high,
 * revision). The CPU reads them once at probe; the DSP never sees the real
 * chip-ID page. Every other offset of the snapshot page reads 0.
 */
#define CHIPID_PRODUCT_ID		0x00
#define CHIPID_UNIQUE_LO		0x04
#define CHIPID_UNIQUE_HI		0x08
#define CHIPID_REV			0x10
#define CHIPID_WINDOW			0x14
static const u16 a2_chipid_regs[] = {
	CHIPID_PRODUCT_ID, CHIPID_UNIQUE_LO, CHIPID_UNIQUE_HI, CHIPID_REV,
};

/* IPC (4.9 include/sound/samsung/abox_ipc.h) */
#define IPC_SYSTEM			1
enum {
	ABOX_SUSPEND = 1,
	ABOX_RESUME,
	ABOX_BOOT_DONE,
	ABOX_CHANGE_GEAR,
	ABOX_START_L2C_CONTROL,
	ABOX_END_L2C_CONTROL,
	ABOX_REQUEST_SYSCLK,
	ABOX_REQUEST_L2C,
	ABOX_CHANGED_GEAR,
	ABOX_REPORT_LOG = 0x10,
	ABOX_FLUSH_LOG,
	ABOX_REPORT_DUMP = 0x20,
	ABOX_FLUSH_DUMP = 0x22,
	ABOX_REPORT_COMPONENT = 0xc0,
	ABOX_REPORT_COMPONENT_CONTROL = 0xc3,
	ABOX_REPORT_FAULT = 0xfa,
};

/* ABOX_IPC_MSG with the IPC_SYSTEM_MSG member: 764 bytes (tx_ack - tx) */
struct abox_a2_msg {
	u32 ipcid;
	u32 task_id;
	u32 msgtype;
	s32 param1;
	s32 param2;
	s32 param3;
	u8 bundle[740];
};
static_assert(sizeof(struct abox_a2_msg) == 0x2fc);

/* 4.9: CALLIOPE_ENABLE_TIMEOUT_MS, IPC_TIMEOUT_US; boot wait from the design */
#define A2_CPU_ON_TIMEOUT_US		100000
#define A2_BOOT_TIMEOUT_MS		5000
#define A2_BOOT_PASS_MS			2000
#define A2_IPC_TIMEOUT_US		10000
#define A2_WFI_TIMEOUT_US		100000
#define A2_CPU_OFF_TIMEOUT_US		100000
#define A2_MAX_EXT_FW			8
#define A2_LOG_TAIL			768
#define A2_COMPAT_MSG			0x30040	/* SRAM, 4.9 */

/* the gate: deadline window and self-test start */
#define A2_DEADLINE_MIN_MS		121000
#define A2_DEADLINE_MAX_MS		900000
#define A2_START_MIN_MS			20000
#define A2_START_MAX_MS			300000
#define A2_TEST_MARGIN_MS		60000	/* start + margin <= deadline */
#define A2_GUARD_MARGIN_MS		20000
#define A2_WDT_LIVE_TRIES		50

enum { A2_PENDING, A2_ARMED, A2_REFUSED };

enum { CLK_PLL, CLK_CPU, CLK_AUDIF, CLK_DMIC, CLK_BUS, CLK_NUM };
static const char * const a2_clk_names[CLK_NUM] = {
	"pll", "cpu", "audif", "dmic", "bus",
};

static struct {
	struct device_node *np;
	struct regmap *pmu;
	u32 deadline_ms, start_ms;
	bool no_deadline;		/* integration-8: no deadline, no self-test */
	unsigned int cpu;		/* nonzero CPU for the self-test */
	struct hrtimer deadline;
	bool hrtimer_on;
	struct clk *clk[CLK_NUM];
	const char *why;
	int state;
} gate;

/* ---- watchdog deadline (pattern of exynos9810-audio-a1.c / -pm.c) ------- */

static enum hrtimer_restart a2_deadline_fn(struct hrtimer *t)
{
	pr_emerg(A2 "deadline %u ms reached and the system is still up: stopping watchdog petting\n",
		 gate.deadline_ms);
	s3c2410wdt_crownlte_stop_petting("audio A2 deadline");
	return HRTIMER_NORESTART;
}

static bool a2_wdt_state_ok(const struct crownlte_wdt_state *s)
{
	if (!s->enabled || !s->reset || s->pet_stopped)
		return false;
	if (gate.no_deadline)	/* integration-8: running, petted, resetting */
		return true;
	return s->deadline_ns &&
	       s->deadline_ns <= (u64)gate.deadline_ms * NSEC_PER_MSEC;
}

/* NULL if the deadline is in the ping path of a live, petted, resetting WDT */
static const char *a2_wdt_verify(const char *when)
{
	struct crownlte_wdt_state a, b;
	unsigned int i;

	if (!s3c2410wdt_crownlte_state(&a))
		return "no guarded CL0 watchdog";
	if (!a.enabled || !a.reset)
		return "CL0 watchdog not running with the reset enabled";
	if (a.pet_stopped)
		return "CL0 watchdog petting stopped or deadline passed";
	if (!a2_wdt_state_ok(&a))
		return "watchdog deadline not installed";
	for (i = 0; i < A2_WDT_LIVE_TRIES; i++) {
		usleep_range(2000, 3000);
		if (!s3c2410wdt_crownlte_state(&b) || !a2_wdt_state_ok(&b))
			return "CL0 watchdog stopped while being checked";
		if (b.wtcnt != a.wtcnt) {
			if (gate.no_deadline)
				a2_info(A2 "wdt (%s): no deadline (no-deadline gate), running with reset (WTCON=%#x timeout %u s, counter moving)\n",
					when, b.wtcon, b.timeout);
			else
				a2_info(A2 "wdt (%s): deadline %llu ms armed (WTCON=%#x timeout %u s, counter moving)\n",
					when, div_u64(b.deadline_ns, NSEC_PER_MSEC),
					b.wtcon, b.timeout);
			return NULL;
		}
	}
	return "CL0 watchdog counter not moving";
}

/* still armed and at least @margin_ms before the deadline */
static const char *a2_wdt_live(u32 margin_ms)
{
	struct crownlte_wdt_state st;

	if (!s3c2410wdt_crownlte_state(&st) || !a2_wdt_state_ok(&st))
		return gate.no_deadline ? "CL0 watchdog no longer running with the reset enabled" :
					  "CL0 watchdog deadline no longer armed";
	if (gate.no_deadline)
		return NULL;
	if (ktime_get_boottime_ns() + (u64)margin_ms * NSEC_PER_MSEC >= st.deadline_ns)
		return "too close to the watchdog deadline";
	return NULL;
}

/* ---- bounded pd-aud sections (r2, Sol R1-S2; see exynos9810-abox-a2.h) -- */

#define A2_BOUND_CLK_MS		5000	/* gate AUD clock setup: may sleep on clock locks */
/*
 * integration-10, no-deadline gate with the A5 service: the A2 bring-up
 * (SysMMU on, the A2 boots with their pd-aud cycles, the service boot)
 * after the firmware load; each boot is <= 5 s boot wait + 1 s run + the
 * bounded stop. Every A5 service call; the service stop at shutdown.
 */
#define A2_BOUND_BRINGUP_MS	90000
#define A2_BOUND_SVC_MS		1000
#define A2_BOUND_STOP_MS	5000
/*
 * int10 r1: the first reads inside pd-aud (Sol R1-S3), each pd-aud step of
 * system suspend/resume, and the service boot after a resume (<= 5 s boot
 * wait + the pd-aud cycle + the bounded polls).
 */
#define A2_BOUND_READ_MS	1000
#define A2_BOUND_PM_MS		5000
#define A2_BOUND_RESUME_MS	30000
/* int10 r1: the opt-in suspend/resume trial (samsung,abox-a2-pm-test-ms) */
#define A2_PM_TEST_MIN_MS	60000
#define A2_PM_TEST_MAX_MS	900000
#define A2_PM_TEST_POLL_MS	1000
#define A2_PM_TEST_WAIT_MS	120000	/* for the service to run before the cycle */
/* int10 r2 (Sol R2-S2): for the client to be usable after the resume boot */
#define A2_PM_TEST_READY_MS	40000
#define A2_PM_TEST_READY_POLL_MS 100
/* int10 r3: for the resume boot (its own bound is 30 s) */
#define A2_PM_TEST_BOOT_MS	(A2_BOUND_RESUME_MS + 5000)
enum { A2_PMT_WAIT_RUNNING, A2_PMT_WAIT_BOOT, A2_PMT_WAIT_READY, A2_PMT_DONE };


static const char a2_bound_why[] = "audio A2: bounded pd-aud access timed out";

static void a2_bound_restart_fn(struct work_struct *w)
{
	int ret = exynos9810_diagnostic_emergency_restart(a2_bound_why);

	pr_emerg(A2 "diagnostic emergency restart refused (%d): orderly reboot\n", ret);
	orderly_reboot();
}
static DECLARE_WORK(a2_bound_restart_work, a2_bound_restart_fn);

static void a2_bound_fn(struct work_struct *w)
{
	struct exynos9810_a2_bound *b =
		container_of(to_delayed_work(w), struct exynos9810_a2_bound, work);
	/*
	 * r3 (Sol R2-S1): copy the slot before the cmpxchg and never touch it
	 * after: end() waits for this work (cancel_delayed_work_sync()) on both
	 * outcomes, so the slot (devm memory of a failing SysMMU probe) outlives
	 * every access here. Nothing below blocks: the watchdog stop takes a
	 * spinlock, the restart runs from its own static unbound work, which
	 * end() does not wait for.
	 */
	const char *what = b->what;
	unsigned int ms = b->ms;
	int cpu = b->cpu;
	int ret;

	/* completed meanwhile: end() owns the slot, nothing to do */
	if (atomic_cmpxchg(&b->state, EXYNOS9810_A2_BOUND_ARMED,
			   EXYNOS9810_A2_BOUND_FIRED) != EXYNOS9810_A2_BOUND_ARMED)
		return;
	pr_emerg(A2 "bounded pd-aud access \"%s\" on CPU%d not finished after %u ms: ending this boot via the watchdog\n",
		 what, cpu, ms);
	ret = s3c2410wdt_crownlte_stop_petting(a2_bound_why);
	if (ret >= 0)
		return;
	pr_emerg(A2 "CL0 watchdog final stop not possible (%d): diagnostic emergency restart\n",
		 ret);
	/* not from this per-CPU worker: the restart takes the hotplug lock */
	queue_work(system_unbound_wq, &a2_bound_restart_work);
}

/* IPI handler (int10 r1): the timeout goes on this CPU's own timer base */
static void a2_bound_arm(void *info)
{
	struct exynos9810_a2_bound *b = info;

	queue_delayed_work_on(smp_processor_id(), system_highpri_wq, &b->work,
			      msecs_to_jiffies(b->ms));
}

void exynos9810_abox_a2_bound_begin(struct exynos9810_a2_bound *b, const char *what,
				    unsigned int ms)
{
	int cpu;

	if (!b)
		return;
	might_sleep();
	b->active = false;
	if (!READ_ONCE(gate.no_deadline))
		return;		/* the trial gate's deadline bounds every access */
	if (!b->init) {
		INIT_DELAYED_WORK(&b->work, a2_bound_fn);
		b->init = true;
	}
	/* r3: a slot whose timeout fired is never re-armed (the boot is ending) */
	if (atomic_read(&b->state) == EXYNOS9810_A2_BOUND_FIRED)
		return;
	b->what = what;
	b->ms = ms;
	b->active = true;
	atomic_set(&b->state, EXYNOS9810_A2_BOUND_ARMED);
	/*
	 * The timeout runs on another online CPU: a CPU stalled in a bus
	 * access takes no interrupt. The caller stays on its CPU until end().
	 *
	 * int10 r1 (Sol R1-S4): no caller takes the CPU hotplug lock (a
	 * pinned one must not: an offline of its own CPU holds the write lock
	 * and waits in sched_cpu_wait_empty() for it, the A2 fix round 4
	 * audit), and the timeout is never queued from here onto a CPU that
	 * may be going offline. Instead an IPI to the target CPU queues it
	 * there (a2_bound_arm()): while the IPI runs that CPU is online (an
	 * offline flushes the pending IPIs before the CPU leaves,
	 * smpcfd_dying_cpu()), so the timer is on a live timer base and a
	 * later offline migrates it (timers_dead_cpu()); the work then runs
	 * from the disassociated pool. smp_call_function_single() refuses an
	 * offline CPU (-ENXIO): the next one is tried. The IPI waits for the
	 * handler, so the timeout is armed before the guarded section starts.
	 * Only with one CPU online is it queued locally (best effort).
	 */
	b->pinned = current->migration_disabled;
	if (!b->pinned)
		migrate_disable();
	b->cpu = smp_processor_id();
	for_each_online_cpu(cpu) {
		if (cpu == b->cpu)
			continue;
		if (!smp_call_function_single(cpu, a2_bound_arm, b, 1))
			return;
	}
	queue_delayed_work(system_highpri_wq, &b->work, msecs_to_jiffies(ms));
}
EXPORT_SYMBOL_GPL(exynos9810_abox_a2_bound_begin);

void exynos9810_abox_a2_bound_end(struct exynos9810_a2_bound *b)
{
	if (!b || !b->active)
		return;
	b->active = false;
	if (!b->pinned)		/* a pinned caller keeps its own pin */
		migrate_enable();
	if (atomic_cmpxchg(&b->state, EXYNOS9810_A2_BOUND_ARMED,
			   EXYNOS9810_A2_BOUND_DONE) != EXYNOS9810_A2_BOUND_ARMED) {
		/*
		 * r3 (Sol R2-S1): the timeout won. Wait for its worker before
		 * the caller may free or reuse the slot; it runs the watchdog
		 * stop to completion (a spinlock section) and only queues the
		 * restart elsewhere, so this cannot deadlock with the final stop.
		 */
		cancel_delayed_work_sync(&b->work);
		pr_emerg(A2 "bounded pd-aud access \"%s\" finished after its timeout fired: the boot is ending anyway\n",
			 b->what);
		return;		/* stays FIRED: no new section on this slot */
	}
	cancel_delayed_work_sync(&b->work);
	atomic_set(&b->state, EXYNOS9810_A2_BOUND_IDLE);
}
EXPORT_SYMBOL_GPL(exynos9810_abox_a2_bound_end);

/* ---- guard -------------------------------------------------------------- */

int exynos9810_abox_a2_guard(struct device *consumer)
{
	struct device_node *np;
	const char *why;
	bool ok_node;
	int state;

	np = of_parse_phandle(consumer->of_node, "samsung,abox-a2-guard", 0);
	if (!np) {
		dev_err(consumer, "audio A2 guard: no samsung,abox-a2-guard phandle: refused\n");
		return -EINVAL;
	}
	ok_node = of_device_is_compatible(np, "samsung,exynos9810-abox-a2") &&
		  of_device_is_available(np);
	if (!ok_node)
		dev_err(consumer, "audio A2 guard: %pOF is not an enabled A2 gate: refused\n", np);
	of_node_put(np);	/* only compared as a pointer below */
	if (!ok_node)
		return -EINVAL;

	state = smp_load_acquire(&gate.state);
	if (state == A2_PENDING)
		return -EPROBE_DEFER;
	if (state != A2_ARMED || np != gate.np) {
		dev_err(consumer, "audio A2 guard: gate refused (%s): not coming up in this boot\n",
			state != A2_ARMED ? gate.why : "other A2 gate node");
		return -EPERM;
	}
	why = a2_wdt_live(A2_GUARD_MARGIN_MS);
	if (why) {
		dev_err(consumer, "audio A2 guard: %s: refused\n", why);
		return -EPERM;
	}
	if (gate.no_deadline)
		dev_info(consumer, "audio A2 guard: no-deadline gate, CL0 watchdog running with reset, pd-aud on, AUD clocks held: allowed at %llu ms\n",
			 div_u64(ktime_get_boottime_ns(), NSEC_PER_MSEC));
	else
		dev_info(consumer, "audio A2 guard: watchdog deadline %u ms armed, pd-aud on, AUD clocks held: allowed at %llu ms\n",
			 gate.deadline_ms, div_u64(ktime_get_boottime_ns(), NSEC_PER_MSEC));
	return 0;
}
EXPORT_SYMBOL_GPL(exynos9810_abox_a2_guard);

static int a2_gate_refuse(struct device *dev, const char *why)
{
	gate.why = why;
	smp_store_release(&gate.state, A2_REFUSED);
	dev_err(dev, "audio A2 refused (%s): ABOX SysMMU and ABOX stay down for this boot\n", why);
	return 0;	/* bound, guard closed */
}

static void a2_log_rates(struct device *dev, const char *when)
{
	a2_dev_info(dev, "AUD clocks (%s): pll %lu cpu %lu audif %lu dmic %lu bus %lu Hz\n", when,
		 clk_get_rate(gate.clk[CLK_PLL]), clk_get_rate(gate.clk[CLK_CPU]),
		 clk_get_rate(gate.clk[CLK_AUDIF]), clk_get_rate(gate.clk[CLK_DMIC]),
		 clk_get_rate(gate.clk[CLK_BUS]));
}

/* step 3 of the gate probe: NULL, or why the gate refuses */
static const char *a2_gate_clocks(struct device *dev)
{
	int ret;

	a2_log_rates(dev, "before");
	if (!clk_get_rate(gate.clk[CLK_PLL]) || !clk_get_rate(gate.clk[CLK_BUS]))
		return "PLL_AUD or the ABOX bus clock reads 0 Hz";
	ret = clk_set_rate(gate.clk[CLK_AUDIF], AUDIF_RATE_HZ);
	if (ret)
		dev_warn(dev, "AUDIF rate %u Hz not set (%d): left as found\n", AUDIF_RATE_HZ, ret);
	ret = clk_prepare_enable(gate.clk[CLK_CPU]);
	if (ret)
		return "ABOX cpu clock enable failed";
	ret = clk_prepare_enable(gate.clk[CLK_AUDIF]);
	if (ret) {
		clk_disable_unprepare(gate.clk[CLK_CPU]);
		return "AUDIF clock enable failed";
	}
	a2_log_rates(dev, "after");
	return NULL;
}

static struct exynos9810_a2_bound a2_gate_bound;

static int a2_gate_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	u32 aud_cfg, aud_st;
	const char *why;
	int i, ret;

	if (gate.np && gate.np != np)
		return dev_err_probe(dev, -EBUSY, "only one A2 gate is supported\n");
	gate.np = np;

	/*
	 * integration-8 no-deadline gate (daily-driver DTB): neither
	 * samsung,abox-a2-deadline-ms nor samsung,abox-a2-selftest-ms. Then no
	 * deadline is installed and no ABOX boot test runs; the guard instead
	 * requires the CL0 watchdog running, petted and with the reset enabled
	 * (counter moving), so the final stops of A2/A3 (stuck DSP, unproven
	 * pd-aud, unconfirmed LDO34 off) still end the boot in a full-SoC
	 * reset. Every other check below is the same. One of the two
	 * properties without the other is refused, as before.
	 */
	/*
	 * integration-10: no samsung,abox-a2-deadline-ms is the no-deadline
	 * gate. With samsung,abox-a2-selftest-ms it also times the A2 boots
	 * that the A5 service requires (daily DTB: the service needs a passing
	 * A2 verification, audio-a5.md); without it nothing boots the ABOX.
	 */
	gate.no_deadline = !of_property_present(np, "samsung,abox-a2-deadline-ms");
	if (gate.no_deadline && of_property_present(np, "samsung,abox-a2-selftest-ms")) {
		if (of_property_read_u32(np, "samsung,abox-a2-selftest-ms", &gate.start_ms) ||
		    gate.start_ms < A2_START_MIN_MS || gate.start_ms > A2_START_MAX_MS)
			return a2_gate_refuse(dev, "samsung,abox-a2-selftest-ms out of range");
	}
	if (!gate.no_deadline) {
		if (of_property_read_u32(np, "samsung,abox-a2-deadline-ms", &gate.deadline_ms) ||
		    gate.deadline_ms < A2_DEADLINE_MIN_MS || gate.deadline_ms > A2_DEADLINE_MAX_MS)
			return a2_gate_refuse(dev, "samsung,abox-a2-deadline-ms missing or out of range");
		if (of_property_read_u32(np, "samsung,abox-a2-selftest-ms", &gate.start_ms) ||
		    gate.start_ms < A2_START_MIN_MS || gate.start_ms > A2_START_MAX_MS)
			return a2_gate_refuse(dev, "samsung,abox-a2-selftest-ms missing or out of range");
		if (gate.start_ms + A2_TEST_MARGIN_MS > gate.deadline_ms)
			return a2_gate_refuse(dev, "self-test too close to the watchdog deadline");
	}

	gate.cpu = cpumask_next(0, cpu_online_mask);
	if (gate.cpu >= nr_cpu_ids)
		return a2_gate_refuse(dev, "no CPU other than CPU0 online");

	gate.pmu = syscon_regmap_lookup_by_phandle(np, "samsung,pmu-syscon");
	if (gate.pmu == ERR_PTR(-EPROBE_DEFER))
		return dev_err_probe(dev, -EPROBE_DEFER, "PMU syscon\n");
	if (IS_ERR(gate.pmu))
		return a2_gate_refuse(dev, "PMU syscon not found");

	for (i = 0; i < CLK_NUM; i++) {
		gate.clk[i] = devm_clk_get(dev, a2_clk_names[i]);
		if (gate.clk[i] == ERR_PTR(-EPROBE_DEFER))
			return dev_err_probe(dev, -EPROBE_DEFER, "clock %s\n", a2_clk_names[i]);
		if (IS_ERR(gate.clk[i]))
			return a2_gate_refuse(dev, "AUD clock missing in DT");
	}

	/* 1. the deadline goes in before the first pd-aud access */
	if (gate.no_deadline) {
		struct crownlte_wdt_state st;

		/* no deadline: only wait for the guarded watchdog, verified below */
		if (!s3c2410wdt_crownlte_state(&st))
			return dev_err_probe(dev, -EPROBE_DEFER,
					     "waiting for the guarded CL0 watchdog (ABOX held back)\n");
	} else {
		ret = s3c2410wdt_crownlte_set_deadline((u64)gate.deadline_ms * NSEC_PER_MSEC);
		if (ret == -ENODEV)
			return dev_err_probe(dev, -EPROBE_DEFER,
					     "waiting for the guarded CL0 watchdog (ABOX held back)\n");
		if (ret)
			return a2_gate_refuse(dev, "watchdog refused the deadline");
	}
	if (!gate.no_deadline && !gate.hrtimer_on) {
		hrtimer_init(&gate.deadline, CLOCK_BOOTTIME, HRTIMER_MODE_ABS);
		gate.deadline.function = a2_deadline_fn;
		hrtimer_start(&gate.deadline, ms_to_ktime(gate.deadline_ms), HRTIMER_MODE_ABS);
		gate.hrtimer_on = true;
	}
	why = a2_wdt_verify("probe");
	if (why)
		return a2_gate_refuse(dev, why);

	/* 2. pd-aud power status in the always-on PMU (not inside pd-aud) */
	if (regmap_read(gate.pmu, PMU_AUD_CONFIGURATION, &aud_cfg) ||
	    regmap_read(gate.pmu, PMU_AUD_STATUS, &aud_st))
		return a2_gate_refuse(dev, "PMU read failed");
	dev_info(dev, "pd-aud: AUD_CONFIGURATION=%#x AUD_STATUS=%#x (%s)\n", aud_cfg, aud_st,
		 (aud_st & PMU_AUD_STATUS_ON) == PMU_AUD_STATUS_ON ? "on" : "NOT on");
	if ((aud_st & PMU_AUD_STATUS_ON) != PMU_AUD_STATUS_ON)
		return a2_gate_refuse(dev, "pd-aud is not on (A2 never powers it)");

	/*
	 * 3. AUD clocks through the clock framework, as 4.9 abox probe/enable:
	 * prepare all five, set AUDIF to 24.576 MHz, enable cpu and audif.
	 * On this tree "cpu" (GATE_ABOX_DUMMY) is a HWACG Q-channel gate whose
	 * enable is a no-op and enabling the AUDIF divider is a no-op too;
	 * the rate reads go through CAL into CMU_AUD (inside pd-aud).
	 */
	exynos9810_abox_a2_bound_begin(&a2_gate_bound, "A2 gate: AUD clock setup (CMU_AUD)",
				       A2_BOUND_CLK_MS);
	why = a2_gate_clocks(dev);
	exynos9810_abox_a2_bound_end(&a2_gate_bound);
	if (why)
		return a2_gate_refuse(dev, why);

	smp_store_release(&gate.state, A2_ARMED);
	if (gate.no_deadline)
		dev_info(dev, "audio A2 gate open (no-deadline gate): no watchdog deadline; CL0 watchdog running with reset; %s\n",
			 gate.start_ms ? "A2 boots for the A5 service at the bring-up time, bounded" :
					 "no ABOX boot");
	else
		dev_info(dev, "audio A2 gate open: watchdog deadline %u ms, self-test at ~%u ms on CPU%u\n",
			 gate.deadline_ms, gate.start_ms, gate.cpu);
	return 0;
}

/* ---- the ABOX ----------------------------------------------------------- */

struct a2_chunk {
	struct page *page;
	unsigned int order;
};

/* a fixed IOVA window backed by private zeroed chunks (no kernel view) */
struct a2_region {
	const char *name;
	unsigned long iova;
	size_t size;
	struct a2_chunk *chunks;
	unsigned int n;
};

struct abox_a2 {
	struct device *dev;
	void __iomem *sfr, *sysreg, *sram, *gicd, *gicc;
	resource_size_t sram_size;
	u32 tx, rx, tx_ack, rx_ack;
	int irq;
	bool irq_enabled;

	/* firmware buffers: chunks mapped at fixed IOVAs, NC kernel view */
	struct a2_chunk *dram_chunks;
	unsigned int dram_nchunks;
	void *dram;
	struct a2_chunk iva_chunk;
	void *iva;
	struct page *chipid_page;	/* RAM snapshot mapped at IOVA_CHIPID */
	struct a2_region vss, vparam;	/* private zeroed VSS windows (A2b) */
	struct page *sink;		/* 1 MiB, behind every faulting IOVA (A2b) */
	struct iommu_domain *domain;
	bool attached;

	const char *ext_name[A2_MAX_EXT_FW];
	u32 ext_off[A2_MAX_EXT_FW];
	int ext_num;
	const struct firmware *fw_sram, *fw_dram, *fw_iva, *fw_ext[A2_MAX_EXT_FW];

	u32 boots_wanted, run_ms;
	struct delayed_work work;
	struct completion boot_done;
	spinlock_t ipc_lock;

	/* written by the IRQ handlers */
	u32 version;
	bool incompatible;
	u32 log_addr;
	atomic_t ipc_rx, faults_fw, faults_mmu, spi_irqs;
	/* SysMMU fault handling (A2b), written by a2_iommu_fault() */
	atomic_t sinks;			/* IOVAs backed by the sink */
	atomic_t sink_busy;		/* consecutive faults not resolved yet */
	u32 sink_iova[A2_SINK_LOG];
	bool mmu_hold;			/* SysMMU left blocked: DSP access stalled */
	int irq_mask;			/* ABOX IRQ masked by the fault logic: A2_IRQ_*, under irq_lock */
	spinlock_t irq_lock;		/* irq_mask + its disable/enable + sink_busy clear */
	u32 hold_iova;
	int hold_err;

	bool dsp_running;	/* ABOX CPU may run (enabled and not seen off) */
	bool rpm_held;		/* SysMMU translating with our domain: kept until reset */
	bool aborting;
	u32 pmu_cfg0, pmu_opt0;	/* PMU state as found (logged, not restored: A2c) */
	unsigned int pd_cycles;	/* pd-aud power cycles done (A2c) */
	bool cpu_touched;	/* A2 wrote the ABOX CPU power request */
	bool pd_lost;		/* pd-aud not confirmed on: nothing inside it touched again */
	char result[224];

	/*
	 * A5 service (samsung,abox-a2-service, Documentation/crownlte/
	 * audio-a5.md): after a PASS one more boot is kept running for the
	 * ABOX ASoC driver. svc_state is written under svc_lock (and read
	 * with READ_ONCE); svc_client is only used under svc_lock;
	 * svc_mutex serializes IPC senders, SFR updates and the shutdown stop.
	 */
	bool svc_wanted;
	int svc_state;			/* enum abox_svc_state */
	const char *svc_why;		/* static string */
	spinlock_t svc_lock;
	struct abox_svc_client *svc_client;
	struct mutex svc_mutex;
	atomic_t svc_ipc_tx, svc_ipc_fail, svc_rx;

	/* integration-10: bounded sections under the no-deadline gate */
	struct exynos9810_a2_bound bringup_bound;	/* the A2 worker only */
	struct exynos9810_a2_bound svc_bound;		/* under svc_mutex */
	struct exynos9810_a2_bound stop_bound;		/* shutdown */

	/*
	 * int10 r1 (Sol R1-S1): system suspend with the service. The PM
	 * callbacks run one at a time (PM core), the resume boot and the PM
	 * trial run from works the callbacks refuse to overlap.
	 */
	bool ending;		/* a2_end_left_running() ran: the boot is ending */
	bool mmu_lost;		/* SysMMU not confirmed translating after a pd-aud step: no DSP start */
	bool pm_stopped;	/* .suspend left the DSP off: pd-aud may go off in noirq */
	bool pd_down;		/* pd-aud off (confirmed) by suspend_noirq, on again in resume_noirq */
	bool pd_fresh;		/* pd-aud power-cycled (confirmed) since the last DSP start */
	int last_boot;		/* number of the last service boot (logs) */
	struct work_struct resume_work;
	struct exynos9810_a2_bound pm_bound;		/* PM callbacks, resume work */
	u32 pm_test_ms;		/* samsung,abox-a2-pm-test-ms (trial DTB), 0 = none */
	struct delayed_work pm_test_work;
	char pm_test_result[288];
	/*
	 * int10 r3 (Sol R3-S1): the trial is a sequence of short invocations
	 * of pm_test_work (re-armed, never a long sleep inside one item of
	 * the freezable workqueue). Only pm_test_work touches these.
	 */
	int pm_test_phase;		/* A2_PMT_* */
	ktime_t pm_test_t0, pm_test_t1;	/* cycle start, start of the current wait */
	unsigned int pm_test_fails0, pm_test_dirty0, pm_test_sys0;
	int pm_test_ipcf0, pm_test_client;
	bool pm_test_off;
	unsigned int pm_sys_suspends;	/* real system suspends past the commit point (r4) */
	unsigned int pm_test_waits;	/* int11: times the trial waited for another trial */
	ktime_t pm_t0;		/* start of the current cycle */
	spinlock_t pm_lock;	/* the counters below, read by sysfs */
	struct {
		unsigned int suspends;		/* .suspend reached with the service wanted */
		unsigned int resumed;		/* service RUNNING again after a resume boot */
		unsigned int refused_busy;	/* a stream open, bring-up or resume boot busy */
		unsigned int refused_state;	/* SysMMU fault state or pd-aud lost (boot ending) */
		unsigned int stop_dirty;	/* DSP off, but no SUSPEND ack or no WFI */
		unsigned int pd_kept_on;	/* pd-aud stayed on over a suspend (off refused or not confirmed) */
		unsigned int resume_failed;	/* resume boot failed: audio quarantined */
	} pm;
	const char *pm_last;	/* static string */
};

static void a2_dump_gpr(struct abox_a2 *a, const char *why)
{
	int i;

	dev_info(a->dev, "ABOX CPU registers (%s):\n", why);
	for (i = 0; i < 15; i += 3)	/* R0..R14 */
		dev_info(a->dev, "  R%02d %08x R%02d %08x R%02d %08x\n",
			 i, readl(a->sfr + ABOX_CPU_R(i)),
			 i + 1, readl(a->sfr + ABOX_CPU_R(i + 1)),
			 i + 2, readl(a->sfr + ABOX_CPU_R(i + 2)));
	dev_info(a->dev, "  PC %08x L2C_STATUS %08x\n",
		 readl(a->sfr + ABOX_CPU_PC), readl(a->sfr + ABOX_CPU_L2C_STATUS));
}

/*
 * A5 service: from now on every svc call refuses (any context). PENDING,
 * RUNNING or SUSPENDED -> FAILED; OFF stays OFF. @why: static string.
 */
static void a2_svc_fail(struct abox_a2 *a, const char *why)
{
	unsigned long flags;
	bool was;

	spin_lock_irqsave(&a->svc_lock, flags);
	was = a->svc_state == ABOX_SVC_PENDING || a->svc_state == ABOX_SVC_RUNNING ||
	      a->svc_state == ABOX_SVC_SUSPENDED;
	if (was) {
		WRITE_ONCE(a->svc_state, ABOX_SVC_FAILED);
		a->svc_why = why;
		/* terminal: the client stops its streams (Sol R1 A5 S3) */
		if (a->svc_client && a->svc_client->failed)
			a->svc_client->failed(a->svc_client);
	}
	spin_unlock_irqrestore(&a->svc_lock, flags);
	if (was)
		dev_err(a->dev, "audio A5: ABOX service stopped for this boot: %s\n", why);
}

/*
 * ABOX GIC interrupt masking by the SysMMU fault logic (Sol R1 A2b H1, R2).
 * While a DSP access may be stalled in the SysMMU, the CPU must not touch
 * the ABOX GIC or SRAM, so a2_irq() must not run its MMIO. The IRQ is
 * masked with disable_irq_nosync() (never waits for a handler that may be
 * stuck): A2_IRQ_RESOLVE until the pending fault is backed by the sink
 * (then unmasked again), A2_IRQ_HOLD for the rest of the boot.
 * irq_lock serializes every state change with its disable/enable call and
 * with the clear of sink_busy (R2 M1: no unbalanced enable, no lost
 * disable), and RESOLVE is only entered after re-checking under that lock
 * that a fault is still unresolved (R2 M2: a fault resolved just before
 * cannot leave the IRQ masked forever). HOLD is never left.
 */
#define A2_IRQ_OPEN	0
#define A2_IRQ_RESOLVE	1
#define A2_IRQ_HOLD	2

/* true if the IRQ is masked at @level or higher on return */
static bool a2_irq_mask(struct abox_a2 *a, int level)
{
	unsigned long flags;
	bool masked = true;

	spin_lock_irqsave(&a->irq_lock, flags);
	if (a->irq_mask >= level)
		goto out;
	if (level == A2_IRQ_RESOLVE && !READ_ONCE(a->mmu_hold) &&
	    !atomic_read(&a->sink_busy)) {
		masked = false;		/* resolved meanwhile: nothing to mask */
		goto out;
	}
	if (a->irq_mask == A2_IRQ_OPEN && a->irq > 0)	/* not yet requested at probe */
		disable_irq_nosync(a->irq);
	a->irq_mask = level;
out:
	spin_unlock_irqrestore(&a->irq_lock, flags);
	return masked;
}

/* the pending fault is backed by the sink: clear it and unmask a RESOLVE */
static void a2_fault_resolved(struct abox_a2 *a)
{
	unsigned long flags;

	spin_lock_irqsave(&a->irq_lock, flags);
	atomic_set(&a->sink_busy, 0);
	if (a->irq_mask == A2_IRQ_RESOLVE) {
		a->irq_mask = A2_IRQ_OPEN;
		if (a->irq > 0)
			enable_irq(a->irq);
	}
	spin_unlock_irqrestore(&a->irq_lock, flags);
}

static int a2_irq_mask_level(struct abox_a2 *a)
{
	unsigned long flags;
	int level;

	spin_lock_irqsave(&a->irq_lock, flags);
	level = a->irq_mask;
	spin_unlock_irqrestore(&a->irq_lock, flags);
	return level;
}

/*
 * SysMMU fault (A2b). Called from the ABOX SysMMU IRQ with the SysMMU
 * blocked and the faulting DSP access stalled. On this SoC an unblock walks
 * the same access again, so returning "handled" without a mapping only
 * restarts it into the next fault (fix4: an endless fault train at
 * 0xa0670000, and the console stalled on the per-fault reports). Instead:
 *  - the IOVA is backed by A2's private 1 MiB sink and the access completes
 *    there (EXYNOS_SYSMMU_FAULT_SINK); each 1 MiB section (or 4 KiB page in
 *    an existing lv2 table) faults at most once;
 *  - if the page table is being changed, the access is walked again and the
 *    next fault retries, up to A2_SINK_BUSY_MAX times;
 *  - otherwise (entry not empty, retries used up) the SysMMU is left blocked
 *    with its IRQ masked (EXYNOS_SYSMMU_FAULT_HOLD): nothing of the ABOX
 *    reaches memory any more, and A2 does not touch the ABOX again in this
 *    boot (a2_bus_suspect()); the boot then ends via the watchdog.
 * Containment is unchanged: the DSP only ever reaches A2's own pages.
 * Messages: the first 2 faults, then one line per sink for the first
 * A2_SINK_LOG sinks; the totals are in the result line. No ABOX register is
 * read here (Sol R1 A2b H2): this runs with the SysMMU blocked, and an ABOX
 * SFR read that stalls behind the faulting access would never return, so
 * the sink, the unblock and the hold would never happen.
 * On a hold the ABOX GIC IRQ is masked for good and the watchdog final stop
 * is done right here, so the reset does not depend on the A2 worker.
 */
static int a2_iommu_fault(struct iommu_domain *domain, struct device *dev,
			  unsigned long iova, int flags, void *token)
{
	struct abox_a2 *a = token;
	int n = atomic_inc_return(&a->faults_mmu);
	int ret, s;

	if (n <= 2) {
		dev_err(dev, "abox_iommu_fault_handler: IOVA %#lx %s (fault #%d)\n", iova,
			flags & IOMMU_FAULT_WRITE ? "write" : "read", n);
	}
	if (READ_ONCE(a->mmu_hold))
		return EXYNOS_SYSMMU_FAULT_HOLD;

	ret = exynos_iommu_map_fault_sink(domain, iova, page_to_phys(a->sink));
	if (!ret) {
		a2_fault_resolved(a);
		s = atomic_inc_return(&a->sinks);
		if (s <= A2_SINK_LOG) {
			a->sink_iova[s - 1] = iova;
			dev_err(dev, "audio A2: IOVA %#lx (fault #%d, %s) is not an A2 window: backed by the private 1 MiB sink (sink #%d), the stalled access completes there\n",
				iova, n, flags & IOMMU_FAULT_WRITE ? "write" : "read", s);
		}
		return EXYNOS_SYSMMU_FAULT_SINK;
	}
	if (ret == -EBUSY && atomic_inc_return(&a->sink_busy) < A2_SINK_BUSY_MAX)
		return 0;	/* walked again; the next fault retries */

	a->hold_iova = iova;
	a->hold_err = ret;
	WRITE_ONCE(a->mmu_hold, true);
	a2_irq_mask(a, A2_IRQ_HOLD);
	a2_svc_fail(a, "SysMMU hold");
	dev_emerg(dev, "audio A2: fault #%d at IOVA %#lx cannot be backed by the sink (%d): SysMMU held blocked, ABOX GIC IRQ masked, no further ABOX access in this boot\n",
		  n, iova, ret);
	s = s3c2410wdt_crownlte_stop_petting("audio A2: SysMMU hold");
	dev_emerg(dev, "audio A2: watchdog final stop on hold: %s (%d)\n",
		  s >= 0 ? "done, reset follows" : "NOT possible, the A2 worker ends the boot", s);
	return EXYNOS_SYSMMU_FAULT_HOLD;
}

/*
 * Non-NULL if a DSP access may be stalled in the SysMMU right now. Then the
 * CPU does not touch the ABOX (SRAM, GIC, SFR) or the ABOX CPU power: fix4
 * logged nothing more after the first ABOX SRAM write of the stop path
 * (ABOX_SUSPEND) while the fault train ran, and the boot ended in a
 * watchdog reset.
 */
static const char *a2_bus_suspect(struct abox_a2 *a)
{
	if (READ_ONCE(a->mmu_hold))
		return "the SysMMU holds a stalled DSP access";
	if (atomic_read(&a->sink_busy))
		return "a SysMMU fault is still unresolved";
	return NULL;
}

static void a2_system_msg(struct abox_a2 *a, const struct abox_a2_msg *m)
{
	char v[4];

	switch (m->msgtype) {
	case ABOX_BOOT_DONE:
		/* 4.9 abox_is_calliope_incompatible(): param3 of the msg at 0x30040 */
		if (a->sram_size >= A2_COMPAT_MSG + 24 &&
		    (readl(a->sram + A2_COMPAT_MSG + 20) >> 24) == 'A') {
			WRITE_ONCE(a->incompatible, true);
			dev_err(a->dev, "Calliope is not compatible with the driver\n");
		}
		WRITE_ONCE(a->version, (u32)m->param3);
		memcpy(v, &m->param3, sizeof(v));
		a2_dev_info(a->dev, "Calliope is ready to sing (version:%c%c%c%c)\n",
			 v[3], v[2], v[1], v[0]);
		complete(&a->boot_done);
		break;
	case ABOX_REPORT_LOG:
		WRITE_ONCE(a->log_addr, (u32)m->param2);
		a2_dev_info(a->dev, "firmware log buffer %d at %#x\n", m->param1, (u32)m->param2);
		break;
	case ABOX_REPORT_FAULT:
		atomic_inc(&a->faults_fw);
		dev_err(a->dev, "fault %d (%#x, %#x, %#x) reported from calliope (1 data abort, 2 prefetch abort, 3 os error, 4 vss error, 5 undefined)\n",
			m->param1, m->param1, m->param2, m->param3);
		/* a crashed firmware takes no more PCM IPC (4.9: failsafe reset) */
		if (READ_ONCE(a->svc_state) == ABOX_SVC_RUNNING)
			a2_svc_fail(a, "firmware fault");
		break;
	default:
		dev_info_ratelimited(a->dev, "system message %#x (%d, %d, %d) not handled in A2\n",
				     m->msgtype, m->param1, m->param2, m->param3);
		break;
	}
}

/* A5: hand a non-A2 message to the service client; false if there is none */
static bool a2_svc_rx(struct abox_a2 *a, const struct abox_a2_msg *m)
{
	struct abox_svc_client *c;
	bool done = false;

	spin_lock(&a->svc_lock);	/* hard IRQ: interrupts already off */
	c = a->svc_client;
	/* PENDING too: the firmware reports its components right after boot done */
	if (c && (a->svc_state == ABOX_SVC_RUNNING || a->svc_state == ABOX_SVC_PENDING)) {
		atomic_inc(&a->svc_rx);
		c->rx(c, m);
		done = true;
	}
	spin_unlock(&a->svc_lock);
	return done;
}

/* 4.9 abox_gic_irq_handler() + abox_irq_handler(), system messages only */
static irqreturn_t a2_irq(int irq, void *data)
{
	struct abox_a2 *a = data;
	struct abox_a2_msg m;
	irqreturn_t ret = IRQ_NONE;
	unsigned int loops;
	u32 iar, nr;

	for (loops = 0; loops < 64; loops++) {
		/* no ABOX MMIO while a DSP access may be stalled (Sol R1 A2b H1) */
		if (a2_bus_suspect(a)) {
			if (a2_irq_mask(a, READ_ONCE(a->mmu_hold) ? A2_IRQ_HOLD : A2_IRQ_RESOLVE))
				return IRQ_HANDLED;
			continue;	/* resolved meanwhile: check again */
		}
		iar = readl(a->gicc + GIC_CPU_INTACK);
		nr = iar & GICC_IAR_INT_ID_MASK;
		if (nr < 16) {
			writel(iar, a->gicc + GIC_CPU_EOI);
			writel(iar, a->gicc + GIC_CPU_DEACTIVATE);
			memcpy_fromio(&m, a->sram + a->rx, sizeof(m));
			writel(0, a->sram + a->rx_ack);
			atomic_inc(&a->ipc_rx);
			if (m.ipcid == IPC_SYSTEM &&
			    m.msgtype != ABOX_REPORT_COMPONENT &&
			    m.msgtype != ABOX_REPORT_COMPONENT_CONTROL)
				a2_system_msg(a, &m);
			else if (!a2_svc_rx(a, &m))
				dev_info_ratelimited(a->dev, "IPC %u (msgtype %#x) from calliope (SGI %u) not handled in A2\n",
						     m.ipcid, m.msgtype, nr);
			ret = IRQ_HANDLED;
		} else if (nr < 1021) {
			writel(iar, a->gicc + GIC_CPU_EOI);
			atomic_inc(&a->spi_irqs);
			ret = IRQ_HANDLED;
		} else {
			break;	/* spurious: nothing pending */
		}
	}
	return ret;
}

/* 4.9 abox_gic_init_gic() (GIC_IS_SECURE_FREE) */
static void a2_gic_init(struct abox_a2 *a)
{
	int i;

	writel(0xff, a->gicc + GIC_CPU_PRIMASK);
	writel(0x3, a->gicd + GIC_DIST_CTRL);
	for (i = 0; i < 40; i++)
		writel(0x10101010, a->gicd + GIC_DIST_PRI + i * 4);
	writel(0x3, a->gicc + GIC_CPU_CTRL);
}

/*
 * A2c: read-only view of the ABOX GIC distributor (IDs 0..159). Word 0
 * (SGIs/PPIs) is the AP's own bank (CPU interface 2); the DSP's bank
 * (interface 0), where ABOX_SUSPEND leaves SGI 1 active, is not visible
 * from the AP. Words 1..4 (SPIs) are global; the DSP tick is SPI ID 34.
 */
static void a2_gic_state(struct abox_a2 *a, const char *when)
{
	u32 act[A2_GIC_WORDS], pend[A2_GIC_WORDS], en[A2_GIC_WORDS];
	int i;

	for (i = 0; i < A2_GIC_WORDS; i++) {
		act[i] = readl(a->gicd + GIC_DIST_ACTIVE_SET + i * 4);
		pend[i] = readl(a->gicd + GIC_DIST_PENDING_SET + i * 4);
		en[i] = readl(a->gicd + GIC_DIST_ENABLE_SET + i * 4);
	}
	a2_info(A2 "gic (%s): CTLR=%#x active %08x %08x %08x %08x %08x pending %08x %08x %08x %08x %08x enabled %08x %08x %08x %08x %08x\n",
		when, readl(a->gicd + GIC_DIST_CTRL), act[0], act[1], act[2], act[3], act[4],
		pend[0], pend[1], pend[2], pend[3], pend[4], en[0], en[1], en[2], en[3], en[4]);
}

/*
 * 4.9 __abox_process_ipc(), one try, no failsafe: the whole message to the
 * SRAM mailbox, tx_ack = 1, SGI (4.9 hw_irq = ipcid) to the DSP, then poll
 * tx_ack for up to 10 ms. A5 sends any message type through this.
 */
static int a2_ipc_send_msg(struct abox_a2 *a, const struct abox_a2_msg *m)
{
	unsigned long flags;
	int i, ret = 0;

	spin_lock_irqsave(&a->ipc_lock, flags);
	memcpy_toio(a->sram + a->tx, m, sizeof(*m));
	writel(1, a->sram + a->tx_ack);
	writel((1 << 16) | (m->ipcid & 0xf), a->gicd + GIC_DIST_SOFTINT);
	for (i = A2_IPC_TIMEOUT_US; i && readl(a->sram + a->tx_ack); i--)
		udelay(1);
	if (readl(a->sram + a->tx_ack)) {
		writel(0, a->sram + a->tx_ack);
		ret = -ETIMEDOUT;
	}
	spin_unlock_irqrestore(&a->ipc_lock, flags);
	return ret;
}

static int a2_ipc_send(struct abox_a2 *a, u32 msgtype)
{
	struct abox_a2_msg m = { .ipcid = IPC_SYSTEM, .msgtype = msgtype };

	return a2_ipc_send_msg(a, &m);
}

static void a2_pmu_snapshot(struct abox_a2 *a, const char *when)
{
	u32 st = 0, cfg = 0, cst = 0, opt = 0, sb = 0, pr = 0, gm = 0;

	regmap_read(gate.pmu, PMU_AUD_STATUS, &st);
	regmap_read(gate.pmu, PMU_ABOX_CPU_CONFIGURATION, &cfg);
	regmap_read(gate.pmu, PMU_ABOX_CPU_STATUS, &cst);
	regmap_read(gate.pmu, PMU_ABOX_CPU_OPTION, &opt);
	regmap_read(gate.pmu, PMU_ABOX_CPU_STANDBY, &sb);
	regmap_read(gate.pmu, PMU_PAD_RETENTION_ABOX_OPTION, &pr);
	regmap_read(gate.pmu, PMU_GPIO_MODE_ABOX_SYS_PWR, &gm);
	a2_info(A2 "pmu (%s): AUD_STATUS=%#x ABOX_CPU_CONFIGURATION=%#x ABOX_CPU_STATUS=%#x ABOX_CPU_OPTION=%#x ABOX_CPU_STANDBY=%#x PAD_RETENTION_ABOX_OPTION=%#x GPIO_MODE_ABOX_SYS_PWR=%#x\n",
		when, st, cfg, cst, opt, sb, pr, gm);
}

static const struct firmware *a2_fw(struct abox_a2 *a, const char *name, bool must)
{
	const struct firmware *fw;
	int ret;

	ret = request_firmware(&fw, name, a->dev);
	if (ret) {
		if (must)
			dev_err(a->dev, "%s request failed (%d)\n", name, ret);
		else
			dev_warn(a->dev, "%s request failed (%d): not loaded\n", name, ret);
		return NULL;
	}
	dev_info(a->dev, "%s is loaded (%zu bytes)\n", name, fw->size);
	return fw;
}

static int a2_request_firmware(struct abox_a2 *a)
{
	int i;

	a->fw_sram = a2_fw(a, "calliope_sram.bin", true);
	if (!a->fw_sram)
		return -ENOENT;
	if (a->fw_sram->size > a->tx) {
		dev_err(a->dev, "calliope_sram.bin (%zu) overlaps the IPC area at %#x\n",
			a->fw_sram->size, a->tx);
		return -EFBIG;
	}
	dev_info(a->dev, "SRAM firmware loaded\n");
	a->fw_dram = a2_fw(a, "calliope_dram.bin", true);
	if (!a->fw_dram)
		return -ENOENT;
	if (a->fw_dram->size > DRAM_FIRMWARE_SIZE)
		return -EFBIG;
	a->fw_iva = a2_fw(a, "calliope_iva.bin", true);
	if (!a->fw_iva)
		return -ENOENT;
	if (a->fw_iva->size > IVA_FIRMWARE_SIZE)
		return -EFBIG;
	for (i = 0; i < a->ext_num; i++) {
		a->fw_ext[i] = a2_fw(a, a->ext_name[i], false);
		if (a->fw_ext[i] && a->ext_off[i] + a->fw_ext[i]->size > DRAM_FIRMWARE_SIZE) {
			dev_err(a->dev, "%s does not fit at DRAM offset %#x: not loaded\n",
				a->ext_name[i], a->ext_off[i]);
			release_firmware(a->fw_ext[i]);
			a->fw_ext[i] = NULL;
		}
	}
	return 0;
}

static void a2_release_firmware(struct abox_a2 *a)
{
	int i;

	release_firmware(a->fw_sram);
	release_firmware(a->fw_dram);
	release_firmware(a->fw_iva);
	for (i = 0; i < a->ext_num; i++)
		release_firmware(a->fw_ext[i]);
}

/* 4.9 abox_download_firmware() + abox_download_extra_firmware() (area 1) */
static int a2_download(struct abox_a2 *a)
{
	int i, n = 0;

	memcpy_toio(a->sram, a->fw_sram->data, a->fw_sram->size);
	memset_io(a->sram + a->fw_sram->size, 0, a->sram_size - a->fw_sram->size);
	memcpy(a->dram, a->fw_dram->data, a->fw_dram->size);
	memset(a->dram + a->fw_dram->size, 0, DRAM_FIRMWARE_SIZE - a->fw_dram->size);
	memcpy(a->iva, a->fw_iva->data, a->fw_iva->size);
	memset(a->iva + a->fw_iva->size, 0, IVA_FIRMWARE_SIZE - a->fw_iva->size);
	for (i = 0; i < a->ext_num; i++) {
		if (!a->fw_ext[i])
			continue;
		memcpy(a->dram + a->ext_off[i], a->fw_ext[i]->data, a->fw_ext[i]->size);
		n++;
	}
	wmb();	/* the NC buffers and SRAM are written before the CPU starts */
	return n;
}

/* firmware log ring (struct ABOX_LOG_BUFFER), DRAM only, printable tail */
static void a2_log_tail(struct abox_a2 *a)
{
	u32 addr = READ_ONCE(a->log_addr), off, wr, size, start, len, i, j;
	char *buf, *p;

	if (!addr)
		return;
	if (addr < IOVA_DRAM_FIRMWARE || addr - IOVA_DRAM_FIRMWARE > DRAM_FIRMWARE_SIZE - 12) {
		dev_info(a->dev, "firmware log at %#x is outside the DRAM image: not read\n", addr);
		return;
	}
	off = addr - IOVA_DRAM_FIRMWARE;
	wr = readl(a->dram + off);	/* index_writer (NC memory) */
	size = readl(a->dram + off + 8);
	if (!size || size > DRAM_FIRMWARE_SIZE - off - 12 || wr > size) {
		dev_info(a->dev, "firmware log header implausible (writer %u size %u)\n", wr, size);
		return;
	}
	start = wr > A2_LOG_TAIL ? wr - A2_LOG_TAIL : 0;
	len = wr - start;
	buf = kzalloc(len + 1, GFP_KERNEL);
	if (!buf || !len) {
		kfree(buf);
		return;
	}
	memcpy(buf, a->dram + off + 12 + start, len);
	for (i = 0; i < len; i++)
		if (buf[i] != '\n' && (buf[i] < 0x20 || buf[i] > 0x7e))
			buf[i] = '.';
	a2_dev_info(a->dev, "firmware log tail (writer %u of %u):\n", wr, size);
	for (p = buf, j = 0; p && *p && j < 24; j++) {
		char *nl = strchr(p, '\n');

		if (nl)
			*nl = 0;
		if (*p)
			a2_dev_info(a->dev, "  calliope: %s\n", p);
		p = nl ? nl + 1 : NULL;
	}
	kfree(buf);
}

enum a2_stop_result {
	A2_STOP_CLEAN,		/* SUSPEND acked, WFI seen, CPU off confirmed */
	A2_STOP_OFF_DIRTY,	/* CPU off confirmed, but no SUSPEND ack or no WFI */
	A2_STOP_UNCONFIRMED,	/* CPU off not confirmed: the DSP may still run */
};

/*
 * CPU enable/power clear of the 4.9 8895 path, then poll status off. Only
 * once the CPU reads off is the DRAM request (SYSPOWER_CTRL) withdrawn and
 * the DSP counted as stopped. Nothing else is given back here: the SysMMU
 * keeps translating with A2's domain and the buffers stay until the next
 * reset in every case (a2_work_fn()).
 */
static int a2_cpu_off(struct abox_a2 *a, const char *who, u32 *st)
{
	int ret;

	a2_info(A2 "%s: PMU ABOX_CPU_OPTION ENABLE_CPU=0, ABOX_CPU_CONFIGURATION LOCAL_PWR_CFG=0, then poll ABOX_CPU_STATUS off (up to %u ms)\n",
		who, A2_CPU_OFF_TIMEOUT_US / 1000);
	regmap_update_bits(gate.pmu, PMU_ABOX_CPU_OPTION, ABOX_CPU_OPTION_ENABLE_CPU, 0);
	regmap_update_bits(gate.pmu, PMU_ABOX_CPU_CONFIGURATION, ABOX_CPU_LOCAL_PWR_CFG, 0);
	ret = regmap_read_poll_timeout(gate.pmu, PMU_ABOX_CPU_STATUS, *st,
				       !(*st & ABOX_CPU_STATUS_ON), 100, A2_CPU_OFF_TIMEOUT_US);
	if (ret)
		return ret;
	a2_info(A2 "%s: ABOX CPU reads off (STATUS=%#x): SYSPOWER_CTRL=0 (DRAM request off)\n",
		who, *st);
	writel(0, a->sfr + ABOX_SYSPOWER_CTRL);	/* 4.9 abox_request_dram_on(false) */
	WRITE_ONCE(a->dsp_running, false);
	return 0;
}

/*
 * Stop the DSP: 4.9 abox_cpu_pm_ipc(SUSPEND) + WFI poll, then
 * a2_cpu_off(). The SUSPEND ack, the WFI poll and the CPU-off poll are
 * three separate results; only all three together are a clean stop. If
 * the CPU does not read off, the DRAM request is kept too and the caller
 * ends the boot via a2_end_left_running(). Every step is logged before it
 * runs, so the last line in pstore names the step a hang happened in.
 * If a DSP access may be stalled in the SysMMU (a2_bus_suspect()), nothing
 * is touched: no ABOX SRAM/GIC write, no ABOX CPU power-off while a
 * transaction is outstanding. The DSP then counts as left running, and the
 * boot ends in the reset fallback with the containment kept.
 */
static enum a2_stop_result a2_stop(struct abox_a2 *a, int n)
{
	char who[16];
	const char *why;
	u32 sb = 0, st = 0;
	int ipc, wfi, off;

	snprintf(who, sizeof(who), "boot %d: stop", n);
	why = a2_bus_suspect(a);
	if (why) {
		pr_emerg(A2 "%s: %s: ABOX and ABOX CPU power not touched, the DSP counts as left running\n",
			 who, why);
		return A2_STOP_UNCONFIRMED;
	}
	a2_info(A2 "%s: step 1: ABOX_SUSPEND ipc (SRAM mailbox, ABOX GIC SGI, ack poll up to %u ms)\n",
		who, A2_IPC_TIMEOUT_US / 1000);
	ipc = a2_ipc_send(a, ABOX_SUSPEND);
	a2_info(A2 "%s: step 2: ABOX_SUSPEND ipc %s; poll PMU ABOX_CPU_STANDBY WFI (up to %u ms)\n",
		who, ipc ? "NOT acked" : "acked", A2_WFI_TIMEOUT_US / 1000);
	wfi = regmap_read_poll_timeout(gate.pmu, PMU_ABOX_CPU_STANDBY, sb,
				       sb & ABOX_CPU_STANDBY_WFI, 100, A2_WFI_TIMEOUT_US);
	a2_info(A2 "boot %d: ABOX_SUSPEND ipc %s, WFI %s (STANDBY=%#x)\n", n,
		ipc ? "NOT acked" : "acked", wfi ? "NOT seen" : "seen", sb);
	if (wfi) {
		why = a2_bus_suspect(a);
		if (why)
			pr_err(A2 "%s: register dump skipped: %s\n", who, why);
		else
			a2_dump_gpr(a, "no WFI after ABOX_SUSPEND");
	}

	why = a2_bus_suspect(a);
	if (why) {
		pr_emerg(A2 "%s: step 3 skipped: %s: ABOX CPU power not touched, the DSP counts as left running\n",
			 who, why);
		return A2_STOP_UNCONFIRMED;
	}
	a2_info(A2 "%s: step 3: ABOX CPU off\n", who);
	off = a2_cpu_off(a, who, &st);
	if (off) {
		pr_err(A2 "boot %d: ABOX CPU still on after enable/power off (STATUS=%#x): DRAM request (SYSPOWER_CTRL) kept\n",
		       n, st);
		return A2_STOP_UNCONFIRMED;
	}
	a2_info(A2 "boot %d: ABOX CPU off (STATUS=%#x)%s\n", n, st,
		ipc || wfi ? ", stop not clean (no SUSPEND ack or no WFI)" : "");
	return ipc || wfi ? A2_STOP_OFF_DIRTY : A2_STOP_CLEAN;
}

/*
 * The ABOX CPU did not read off after a stop. The DSP may still execute
 * and DMA, so this boot keeps everything it may use: the DRAM request
 * (SYSPOWER_CTRL = 1), the AUD clocks (held by the gate), and, as after
 * every test that turned the SysMMU on, the firmware buffers, the chip-ID
 * snapshot and the runtime-PM reference that keeps the SysMMU translating
 * with A2's domain; system suspend is refused (a2_pm_check()). The boot
 * then ends in a full-SoC reset, with the containment kept until it:
 *  1. the CL0 watchdog: petting stops for good, so the SoC resets within
 *     the watchdog timeout (the counter is reloaded once, so the logs reach
 *     pstore);
 *  2. if the guarded watchdog cannot do that (gone or not running): the
 *     diagnostic restart's PMU SWRESET, the same sequence as the vehicle's
 *     default restart(2) but without device shutdown, run at once on the
 *     reboot CPU. Its prerequisites were checked before the first boot and
 *     again before each boot (a2_work_fn());
 *  3. only if that refuses as well: an orderly reboot (unbounded: it needs
 *     user space), which ends in the same diagnostic restart.
 * Called by a2_work_fn() only after its migration pin ended: step 2 takes
 * the CPU hotplug read lock, and a pinned caller would deadlock against an
 * offline of its own CPU (that offline holds the hotplug write lock and
 * waits in sched_cpu_wait_empty() for the pinned caller to unpin).
 */
static void a2_end_left_running(struct abox_a2 *a)
{
	bool lost = READ_ONCE(a->pd_lost);
	const char *why = lost ? "audio A2: pd-aud state not proven" :
				 "audio A2: ABOX CPU not stopped";
	int ret;

	WRITE_ONCE(a->ending, true);	/* int10 r1: no system suspend from here on */
	if (READ_ONCE(a->mmu_hold))
		pr_emerg(A2 "SysMMU held blocked since the fault at IOVA %#x (%d): ABOX not touched since then\n",
			 a->hold_iova, a->hold_err);
	if (lost)
		pr_emerg(A2 "pd-aud power state not proven after the cycle: nothing inside pd-aud touched since, IRQs masked, system suspend refused; ending this boot via the watchdog\n");
	else
		pr_emerg(A2 "ABOX CPU could not be stopped: DRAM request, AUD clocks, buffers and SysMMU translation kept, system suspend refused; ending this boot via the watchdog\n");
	ret = s3c2410wdt_crownlte_stop_petting(why);
	if (ret >= 0)
		return;
	pr_emerg(A2 "CL0 watchdog final stop not possible (%d): diagnostic emergency restart (PMU SWRESET, no device shutdown)\n",
		 ret);
	ret = exynos9810_diagnostic_emergency_restart(why);
	pr_emerg(A2 "diagnostic emergency restart refused (%d): orderly reboot, containment kept\n",
		 ret);
	orderly_reboot();
}

/*
 * Start one firmware boot, 4.9 abox_enable() order, up to ABOX_RESUME.
 * 0 = booted and resumed, the DSP runs; -EPROTO = booted, but ABOX_RESUME
 * not acked, the DSP runs; any other error = the DSP was stopped
 * (a2_stop(), which may leave it running: see a->dsp_running).
 */
static int a2_boot_start(struct abox_a2 *a, int n, unsigned int *boot_ms)
{
	ktime_t t0;
	long left;
	u32 v;
	int ret, ext;

	reinit_completion(&a->boot_done);
	WRITE_ONCE(a->version, 0);

	if (a2_bus_suspect(a) || a2_irq_mask_level(a) == A2_IRQ_HOLD) {
		pr_err(A2 "boot %d: not started: SysMMU fault state\n", n);
		return -EIO;
	}
	if (!a->irq_enabled) {
		enable_irq(a->irq);
		a->irq_enabled = true;
	}
	a2_gic_init(a);
	writel(0x1, a->sysreg + ABOX_SYSREG_MISC_CON);
	ext = a2_download(a);
	a2_info(A2 "boot %d: SRAM %zu + DRAM %zu + IVA %zu bytes copied, ext firmware %d/%d\n",
		n, a->fw_sram->size, a->fw_dram->size, a->fw_iva->size, ext, a->ext_num);
	if (READ_ONCE(a->aborting))
		return -EINTR;

	writel(1, a->sfr + ABOX_SYSPOWER_CTRL);	/* 4.9 abox_request_dram_on(true) */
	t0 = ktime_get();
	a->pd_fresh = false;	/* int10 r1: this start needs a fresh pd-aud before the next */
	WRITE_ONCE(a->dsp_running, true);
	a->cpu_touched = true;
	regmap_update_bits(gate.pmu, PMU_ABOX_CPU_CONFIGURATION, ABOX_CPU_LOCAL_PWR_CFG,
			   ABOX_CPU_LOCAL_PWR_CFG);
	regmap_update_bits(gate.pmu, PMU_ABOX_CPU_OPTION, ABOX_CPU_OPTION_ENABLE_CPU,
			   ABOX_CPU_OPTION_ENABLE_CPU);
	ret = regmap_read_poll_timeout(gate.pmu, PMU_ABOX_CPU_STATUS, v,
				       v & ABOX_CPU_STATUS_ON, 10, A2_CPU_ON_TIMEOUT_US);
	if (ret) {
		pr_err(A2 "boot %d: abox cpu enable timeout (STATUS=%#x)\n", n, v);
		a2_stop(a, n);
		return -ETIME;
	}
	a2_info(A2 "boot %d: abox_cpu_enable(1): STATUS=%#x after %lld us\n", n, v,
		ktime_us_delta(ktime_get(), t0));

	left = wait_for_completion_timeout(&a->boot_done, msecs_to_jiffies(A2_BOOT_TIMEOUT_MS));
	*boot_ms = ktime_ms_delta(ktime_get(), t0);
	if (!left) {
		const char *why = a2_bus_suspect(a);

		pr_err(A2 "boot %d: no \"ready to sing\" within %u ms (ipc rx %d, gic spi %d, sysmmu faults %d, sinks %d)\n",
		       n, A2_BOOT_TIMEOUT_MS, atomic_read(&a->ipc_rx), atomic_read(&a->spi_irqs),
		       atomic_read(&a->faults_mmu), atomic_read(&a->sinks));
		if (why) {
			pr_err(A2 "boot %d: register dump skipped: %s\n", n, why);
		} else {
			a2_info(A2 "boot %d: reading the ABOX CPU registers (SFR)\n", n);
			a2_dump_gpr(a, "no boot done");
		}
		a2_info(A2 "boot %d: firmware log tail (A2 DRAM buffer, no ABOX access)\n", n);
		a2_log_tail(a);
		a2_stop(a, n);
		return -ETIMEDOUT;
	}
	a2_info(A2 "boot %d: ready to sing after %u ms (sysmmu faults %d, sinks %d)\n", n,
		*boot_ms, atomic_read(&a->faults_mmu), atomic_read(&a->sinks));
	if (a2_bus_suspect(a)) {
		a2_stop(a, n);	/* logs why and touches nothing */
		return -EIO;
	}
	a2_info(A2 "boot %d: SFR VERSION=%#x; sending ABOX_RESUME\n", n,
		readl(a->sfr + ABOX_VERSION));

	/* 4.9 abox_boot_done_work_func(): ABOX_RESUME (no restore of mixer data) */
	ret = a2_ipc_send(a, ABOX_RESUME);
	a2_info(A2 "boot %d: ABOX_RESUME ipc %s\n", n, ret ? "NOT acked" : "acked");
	return ret ? -EPROTO : 0;
}

/* one firmware boot, 4.9 abox_enable() order; 0 = booted, answered, stopped */
static int a2_boot_once(struct abox_a2 *a, int n, unsigned int *boot_ms)
{
	int ret = a2_boot_start(a, n, boot_ms);

	if (ret && ret != -EPROTO)
		return ret;	/* a2_boot_start() already stopped the DSP */
	a2_info(A2 "boot %d: DSP runs %u ms\n", n, a->run_ms);
	msleep(a->run_ms);
	a2_log_tail(a);

	if (a2_stop(a, n) != A2_STOP_CLEAN)
		return -EIO;
	return ret ? -EPROTO : 0;
}

static int a2_pd_aud_cycle(struct abox_a2 *a, int n, const char **why);

/*
 * A5 service boot (samsung,abox-a2-service), only after a PASS: the same
 * path as an A2 boot (fresh pd-aud as 4.9 runtime PM, GIC init, firmware
 * copy, CPU on, "ready to sing", ABOX_RESUME), but the DSP is not stopped
 * afterwards: it keeps running for the ABOX ASoC driver until shutdown or
 * the watchdog deadline ends the boot. Runs in the A2 worker, still pinned
 * (same lock audit as the boots). Returns true if the DSP may still run
 * after a failure (the caller ends the boot via a2_end_left_running()).
 *
 * int10 r1: also the service boot after a system resume (a2_resume_work_fn(),
 * pinned and bounded the same way). If pd-aud was power-cycled since the
 * last DSP start (resume_noirq brought it back after a confirmed off), the
 * ABOX is already fresh and no extra cycle is run; otherwise (pd-aud stayed
 * on over the suspend) the full A2c cycle runs first, as at the bring-up.
 */
static bool a2_service_start(struct abox_a2 *a, int n)
{
	unsigned int boot_ms = 0;
	const char *why = NULL;
	unsigned long flags;
	char v[4];
	u32 ver;
	int ret;

	a->last_boot = n;
	a2_info(A2 "A5 service: boot %d (kept running for the ABOX ASoC driver)\n", n);
	why = a2_wdt_live(A2_GUARD_MARGIN_MS);
	if (!why)
		why = exynos9810_diagnostic_restart_check();
	if (!why)
		why = a2_bus_suspect(a);
	if (!why && a->mmu_lost)
		why = "SysMMU not confirmed translating since a pd-aud step";
	if (why) {
		pr_err(A2 "A5 service: boot %d not started: %s\n", n, why);
		a2_svc_fail(a, "service boot not started (wdt, restart or SysMMU state)");
		return false;
	}
	if (a->pd_fresh) {
		a2_info(A2 "A5 service: boot %d: pd-aud power-cycled since the last DSP start: no extra cycle\n",
			n);
	} else if (a2_pd_aud_cycle(a, n - 1, &why)) {
		pr_err(A2 "A5 service: pd-aud cycle failed: %s\n", why);
		a2_svc_fail(a, "service pd-aud cycle failed");
		return READ_ONCE(a->pd_lost);
	}
	ret = a2_boot_start(a, n, &boot_ms);
	if (!ret && READ_ONCE(a->incompatible))
		ret = -EPROTONOSUPPORT;
	if (!ret && (a2_bus_suspect(a) || atomic_read(&a->faults_fw)))
		ret = -EIO;
	if (ret) {
		pr_err(A2 "A5 service: boot %d failed (%d)\n", n, ret);
		a2_svc_fail(a, "service boot failed");
		/* -EPROTO, an incompatible or faulted firmware: still running */
		if (READ_ONCE(a->dsp_running) && !a2_bus_suspect(a))
			a2_stop(a, n);
		if (a->irq_enabled) {
			if (a2_bus_suspect(a) || a2_irq_mask_level(a) != A2_IRQ_OPEN) {
				a2_irq_mask(a, A2_IRQ_HOLD);
			} else {
				disable_irq(a->irq);
			}
			a->irq_enabled = false;
		}
		return READ_ONCE(a->dsp_running) || READ_ONCE(a->pd_lost);
	}

	spin_lock_irqsave(&a->svc_lock, flags);
	if (a->svc_state == ABOX_SVC_PENDING) {
		WRITE_ONCE(a->svc_state, ABOX_SVC_RUNNING);
		a->svc_why = "running";
		/* A5b: the ASoC side syncs its cached registers and config */
		if (a->svc_client && a->svc_client->started)
			a->svc_client->started(a->svc_client);
	}
	spin_unlock_irqrestore(&a->svc_lock, flags);
	ver = READ_ONCE(a->version);
	memcpy(v, &ver, sizeof(v));
	a2_info(A2 "A5 service: ABOX firmware %c%c%c%c running after %u ms (state %d); DSP kept running until shutdown or the watchdog deadline\n",
		v[3], v[2], v[1], v[0], boot_ms, READ_ONCE(a->svc_state));
	return false;
}

static bool a2_pd_aud_on(u32 *st)
{
	*st = 0;
	return !regmap_read(gate.pmu, PMU_AUD_STATUS, st) &&
	       (*st & PMU_AUD_STATUS_ON) == PMU_AUD_STATUS_ON &&
	       cal_pd_status(A2_PD_AUD_CAL_ID) == 1;
}

static bool a2_pd_aud_off(u32 *st)
{
	*st = 0;
	return !regmap_read(gate.pmu, PMU_AUD_STATUS, st) && !(*st & PMU_AUD_STATUS_ON) &&
	       cal_pd_status(A2_PD_AUD_CAL_ID) == 0;
}

/*
 * A2c: what 4.9 does between a DSP stop and the next start on 9810.
 * abox_disable() leaves the ABOX CPU powered and enabled in the PMU (the
 * PMU power clear of abox_enable() is only on the 8895 secure-GIC path)
 * and runtime PM then powers pd-aud off (exynos_pd_power_down_ok_aud():
 * as soon as abox_is_on() is false); abox_enable() starts again in a
 * freshly reset ABOX. A2 boot 2 without it (A2b r2): the DSP took
 * ABOX_SUSPEND inside its SGI 1 handler (calliope_sram.bin 0x3020, WFI at
 * 0x313c, EOI only after the handler returns at 0x2dc4), so SGI 1 stayed
 * active in the DSP's bank of the ABOX GIC, which the ABOX CPU power
 * cycle does not reset. The next firmware sets every priority to 0x7f
 * (0xe94/0xfc2) and never clears active state: neither its tick (SPI 34)
 * nor any IPC could be taken, and it idled in WFI (PC 0x226a, after
 * 0x2264) once its first sleep began. The AP cannot clear that bank
 * (its GIC accesses are CPU interface 2).
 *
 * Runs only after a clean stop (SUSPEND acked, WFI, CPU off confirmed,
 * DRAM request withdrawn) with no SysMMU fault state. The SysMMU is not
 * released: its IRQ is masked and its registers are written again after
 * the power-on (exynos_iommu_a2_pd_on_restore()), no bypass write in
 * between; while pd-aud is off no ABOX master has power.
 *
 * int10 r1 (Sol R1-S1): split in two halves, so that system suspend can
 * power pd-aud off in its noirq phase and on again in resume_noirq (the
 * AUD pinctrl, inside pd-aud, saves and restores its registers in the
 * late/early phases around them). a2_pd_aud_cycle() is the two halves
 * with the A2c off time between, exactly the A2c sequence as before.
 *
 * a2_pd_aud_down(), steps 1-2. 0: pd-aud off confirmed (a->pd_down set);
 * 1: the off was requested from CAL but not confirmed: the caller must
 * run a2_pd_aud_up(off_failed = true) at once, before anything else
 * touches pd-aud (Sol R1 A2c H1); <0: refused, pd-aud not touched (the
 * ABOX IRQ may be off; the SysMMU translates as before, unless *why is
 * "sysmmu-restore").
 */
static int a2_pd_aud_down(struct abox_a2 *a, int n, const char **why)
{
	u32 st, cst = 0, opt = 0, cfg = 0;
	ktime_t t;
	int ret, ret2;

	if (a2_bus_suspect(a) || a2_irq_mask_level(a) != A2_IRQ_OPEN) {
		*why = "pd-aud-cycle (sysmmu fault state)";
		return -EIO;
	}
	if (READ_ONCE(a->dsp_running) ||
	    regmap_read(gate.pmu, PMU_ABOX_CPU_STATUS, &cst) ||
	    regmap_read(gate.pmu, PMU_ABOX_CPU_OPTION, &opt) ||
	    regmap_read(gate.pmu, PMU_ABOX_CPU_CONFIGURATION, &cfg) ||
	    (cst & ABOX_CPU_STATUS_ON) || (opt & ABOX_CPU_OPTION_ENABLE_CPU) ||
	    (cfg & ABOX_CPU_LOCAL_PWR_CFG)) {
		pr_err(A2 "boot %d: pd-aud cycle refused: ABOX CPU not off (STATUS=%#x OPTION=%#x CONFIGURATION=%#x)\n",
		       n, cst, opt, cfg);
		*why = "pd-aud-cycle (abox cpu not off)";
		return -EIO;
	}
	if (!a2_pd_aud_on(&st)) {
		pr_err(A2 "boot %d: pd-aud cycle refused: pd-aud not on (AUD_STATUS=%#x, CAL %d)\n",
		       n, st, cal_pd_status(A2_PD_AUD_CAL_ID));
		*why = "pd-aud-cycle (pd-aud state)";
		return -EIO;
	}
	a2_gic_state(a, "before the pd-aud cycle");

	a2_info(A2 "boot %d: pd-aud cycle step 1: ABOX GIC interrupt off (Linux side), SysMMU IRQ masked\n",
		n);
	if (a->irq_enabled) {
		disable_irq(a->irq);
		a->irq_enabled = false;
	}
	ret = exynos_iommu_a2_pd_off_prepare(a->dev);
	if (ret) {
		pr_err(A2 "boot %d: SysMMU not ready for the pd-aud cycle (%d): pd-aud not touched\n",
		       n, ret);
		*why = "pd-aud-cycle (sysmmu)";
		return ret < 0 ? ret : -EIO;
	}
	ret = cal_pd_set_smc_id(A2_PD_AUD_CAL_ID, A2_PD_AUD_NEED_SMC);
	if (ret) {
		pr_err(A2 "boot %d: cal_pd_set_smc_id(%#x, %#x) failed (%d): pd-aud not touched\n",
		       n, A2_PD_AUD_CAL_ID, A2_PD_AUD_NEED_SMC, ret);
		ret2 = exynos_iommu_a2_pd_on_restore(a->dev);	/* never lost */
		*why = ret2 ? "sysmmu-restore" : "pd-aud-cycle (cal smc id)";
		if (ret2)
			a->mmu_lost = true;
		return -EIO;
	}

	a2_info(A2 "boot %d: pd-aud cycle step 2: cal_pd_control(%#x, 0) (CMU_AUD save, DTZPC save SMC %#x, AUD_CONFIGURATION 0)\n",
		n, A2_PD_AUD_CAL_ID, A2_PD_AUD_NEED_SMC);
	t = ktime_get();
	ret = cal_pd_control(A2_PD_AUD_CAL_ID, 0);
	if (ret || !a2_pd_aud_off(&st)) {
		pr_err(A2 "boot %d: pd-aud off failed (%d, AUD_STATUS=%#x after %lld us)\n",
		       n, ret, st, ktime_us_delta(ktime_get(), t));
		*why = "pd-aud-off";
		/*
		 * CAL writes AUD_CONFIGURATION 0 before its STATUS wait, so
		 * the power-off may still complete even if STATUS reads on
		 * now. Nothing inside pd-aud is accessed until the full 4.9
		 * power-on (a2_pd_aud_up(), which cancels the request and
		 * restores DTZPC and CMU_AUD) has completed (Sol R1 A2c H1).
		 */
		return 1;
	}
	a2_info(A2 "boot %d: pd-aud off (AUD_STATUS=%#x after %lld us); ABOX, its GIC and SysMMU unpowered\n",
		n, st, ktime_us_delta(ktime_get(), t));
	a->pd_cycles++;
	a->pd_down = true;
	return 0;
}

/*
 * a2_pd_aud_up(), steps 3-4: the full 4.9 power-on, then the SysMMU
 * programmed again. @off_failed: a2_pd_aud_down() returned 1 (the power-on
 * still runs; the result is then -EIO even if everything came back). 0 =
 * pd-aud on, the SysMMU translating, the ABOX fresh (a->pd_fresh);
 * otherwise *why says what failed, and a->pd_lost if pd-aud is not
 * confirmed on (then nothing inside pd-aud is touched again in this boot).
 */
static int a2_pd_aud_up(struct abox_a2 *a, int n, bool off_failed, const char **why)
{
	u32 st, cst = 0;
	ktime_t t;
	int ret;
	bool on;

	a2_info(A2 "boot %d: pd-aud cycle step 3: cal_pd_control(%#x, 1) (AUD_CONFIGURATION 0xf, DTZPC restore SMC, CMU_AUD restore)\n",
		n, A2_PD_AUD_CAL_ID);
	t = ktime_get();
	ret = cal_pd_control(A2_PD_AUD_CAL_ID, 1);
	on = a2_pd_aud_on(&st);	/* always read: the log shows the real AUD_STATUS */
	if (ret || !on) {
		/*
		 * Power, DTZPC restore and CMU_AUD restore are only proven by
		 * a power-on that completed without error. Otherwise the domain
		 * counts as inaccessible: no further MMIO inside pd-aud (not
		 * even the SysMMU), its IRQs stay masked, and the boot ends via
		 * the reset fallback (Sol R1 A2c H2).
		 */
		pr_emerg(A2 "boot %d: pd-aud power-on not completed (%d, AUD_STATUS=%#x, CAL %d): DTZPC/CMU_AUD restore not proven, nothing inside pd-aud is touched again; the boot ends via the reset fallback\n",
			 n, ret, st, cal_pd_status(A2_PD_AUD_CAL_ID));
		WRITE_ONCE(a->pd_lost, true);
		*why = "pd-aud-lost";
		return -EIO;
	}
	a->pd_down = false;
	a2_info(A2 "boot %d: pd-aud on (AUD_STATUS=%#x after %lld us)\n", n, st,
		ktime_us_delta(ktime_get(), t));
	if (off_failed) {
		/* the power-off failed, but the full power-on completed: translate again */
		if (exynos_iommu_a2_pd_on_restore(a->dev)) {
			*why = "sysmmu-restore";
			a->mmu_lost = true;
		}
		return -EIO;
	}
	a2_pmu_snapshot(a, "after the pd-aud cycle");
	if (regmap_read(gate.pmu, PMU_ABOX_CPU_STATUS, &cst) || (cst & ABOX_CPU_STATUS_ON)) {
		pr_err(A2 "boot %d: ABOX CPU reads on after the pd-aud cycle (STATUS=%#x)\n", n, cst);
		if (exynos_iommu_a2_pd_on_restore(a->dev)) {
			*why = "sysmmu-restore";
			a->mmu_lost = true;
		} else {
			*why = "pd-aud-cycle (abox cpu on)";
		}
		return -EIO;
	}

	a2_info(A2 "boot %d: pd-aud cycle step 4: ABOX SysMMU programmed again with the A2 domain\n", n);
	ret = exynos_iommu_a2_pd_on_restore(a->dev);
	if (ret) {
		pr_err(A2 "boot %d: SysMMU not translating after the pd-aud cycle (%d): no further boot\n",
		       n, ret);
		*why = "sysmmu-restore";
		a->mmu_lost = true;
		return ret;
	}
	a->pd_fresh = true;
	a2_log_rates(a->dev, "after the pd-aud cycle");
	a2_gic_state(a, "after the pd-aud cycle");
	return 0;
}

/* the A2c cycle: 0 = pd-aud on again and the SysMMU translating */
static int a2_pd_aud_cycle(struct abox_a2 *a, int n, const char **why)
{
	int ret = a2_pd_aud_down(a, n, why);

	if (ret < 0)
		return ret;
	if (!ret)
		msleep(A2_PD_AUD_OFF_MS);
	return a2_pd_aud_up(a, n, ret == 1, why);
}

static void a2_finish(struct abox_a2 *a, bool pass, const char *fails, int boots,
		      unsigned int boot_ms_max)
{
	char v[4];
	u32 ver = READ_ONCE(a->version), st = 0, opt = 0;
	const char *dsp;

	/*
	 * dsp= is a final PMU read (A2c), not the driver's own view: "off"
	 * only if STATUS bit 0 and ENABLE_CPU both read 0 now. A2b r2 printed
	 * dsp=off although its last PMU write had powered the CPU up again.
	 */
	if (regmap_read(gate.pmu, PMU_ABOX_CPU_STATUS, &st) ||
	    regmap_read(gate.pmu, PMU_ABOX_CPU_OPTION, &opt))
		dsp = "UNREAD";
	else if (READ_ONCE(a->dsp_running))
		dsp = "LEFT-RUNNING";
	else if ((st & ABOX_CPU_STATUS_ON) || (opt & ABOX_CPU_OPTION_ENABLE_CPU))
		dsp = "ON";
	else
		dsp = "off";
	if (pass && strcmp(dsp, "off")) {
		pass = false;
		fails = "dsp-not-off-at-end";
	}

	memcpy(v, &ver, sizeof(v));
	snprintf(a->result, sizeof(a->result),
		 "%s boots=%d version=%c%c%c%c boot_ms_max=%u faults=%d sinks=%d fw_faults=%d ipc_rx=%d pd_cycles=%u dsp=%s(STATUS=%#x OPTION=%#x)%s%s",
		 pass ? "PASS" : "FAIL", boots,
		 ver ? v[3] : '-', ver ? v[2] : '-', ver ? v[1] : '-', ver ? v[0] : '-',
		 boot_ms_max, atomic_read(&a->faults_mmu), atomic_read(&a->sinks),
		 atomic_read(&a->faults_fw), atomic_read(&a->ipc_rx), a->pd_cycles,
		 dsp, st, opt, fails ? " fails: " : "", fails ? fails : "");
	if (pass)
		a2_info(A2 "%s\n", a->result);
	else
		pr_err(A2 "%s\n", a->result);
}

static void a2_work_fn(struct work_struct *w)
{
	struct abox_a2 *a = container_of(to_delayed_work(w), struct abox_a2, work);
	unsigned int boot_ms = 0, boot_ms_max = 0;
	const char *why, *fails = NULL;
	u32 st, cst, opt, cfg, sbsp, sfr_ver, sfr_pwr, misc, pc;
	bool left_running = false, pass;
	int i, ret, boots = 0;

	/*
	 * Pinned to gate.cpu (the ABOX IRQ affinity) up to the out label, on
	 * every path, never across the reset fallback. While pinned, an
	 * offline of gate.cpu waits for this worker (sched_cpu_wait_empty()
	 * under the hotplug write lock), so nothing below may wait for a CPU
	 * hotplug operation: no cpus_read_lock(), and no lock or event whose
	 * owner may wait for one. Taken while pinned (fix round 4 audit):
	 * watchdog state reads (MMIO, wdt spinlock); the diagnostic restart
	 * check (context mutex: its other holders, the restart preparation
	 * and the emergency work, take no hotplug lock under it, and the
	 * emergency work only runs after the pin ended); PMU regmap
	 * (spinlock); request_firmware() (loader mutexes, user-helper wait
	 * bounded by its timeout); runtime PM of the SysMMU (owner rpm_lock,
	 * clock prepare/enable locks); enable_irq()/disable_irq(); the IPC
	 * spinlock; sleeps, a bounded completion wait and bounded polls.
	 * A2c adds: CAL pd control (PMUCAL sequences with ~1 ms bounded
	 * waits, no lock; the DTZPC SMC), the CAL clock rate reads, and the
	 * SysMMU pd helpers (owner rpm_lock as above, instance spinlock,
	 * disable_irq() of the SysMMU IRQ, whose handler cannot be stalled:
	 * they refuse a held SysMMU). A
	 * hotplug operation on gate.cpu meanwhile is delayed by at most the
	 * test, never blocked by it.
	 */
	migrate_disable();
	a2_info(A2 "start uptime=%llu ms on CPU%d (pinned), boots wanted %u, run %u ms each\n",
		div_u64(ktime_get_boottime_ns(), NSEC_PER_MSEC), smp_processor_id(),
		a->boots_wanted, a->run_ms);
	if (smp_processor_id() == 0) {
		a2_finish(a, false, "cpu0 (nothing touched)", 0, 0);
		goto out;
	}
	why = a2_wdt_live(A2_TEST_MARGIN_MS / 2);
	if (!why)
		why = a2_wdt_verify("self-test");
	if (why) {
		pr_err(A2 "%s: nothing touched\n", why);
		a2_finish(a, false, "wdt", 0, 0);
		goto out;
	}
	/* the reset fallback of a2_end_left_running() must be available */
	why = exynos9810_diagnostic_restart_check();
	if (why) {
		pr_err(A2 "diagnostic restart (reset fallback) not ready: %s: nothing touched\n",
		       why);
		a2_finish(a, false, "restart (nothing touched)", 0, 0);
		goto out;
	}
	a2_info(A2 "reset fallback: diagnostic restart ready (PMU SWRESET)\n");

	/* PMU first (always on), then the first reads inside pd-aud */
	a2_pmu_snapshot(a, "before");
	if (regmap_read(gate.pmu, PMU_AUD_STATUS, &st) ||
	    regmap_read(gate.pmu, PMU_ABOX_CPU_CONFIGURATION, &cfg) ||
	    regmap_read(gate.pmu, PMU_ABOX_CPU_STATUS, &cst) ||
	    regmap_read(gate.pmu, PMU_ABOX_CPU_OPTION, &opt)) {
		a2_finish(a, false, "pmu-read", 0, 0);
		goto out;
	}
	if ((st & PMU_AUD_STATUS_ON) != PMU_AUD_STATUS_ON) {
		a2_finish(a, false, "pd-aud-off (nothing inside pd-aud touched)", 0, 0);
		goto out;
	}
	if ((cst & ABOX_CPU_STATUS_ON) || (opt & ABOX_CPU_OPTION_ENABLE_CPU)) {
		a2_finish(a, false, "abox-cpu-already-on (nothing written)", 0, 0);
		goto out;
	}
	a->pmu_cfg0 = cfg;
	a->pmu_opt0 = opt;
	/*
	 * int10 r1 (Sol R1-S3): the first reads inside pd-aud (ABOX SFR,
	 * SYSREG_AUD) get their own bound; the firmware load below
	 * (ueventd) stays outside every bound. The values are read into
	 * locals inside the bound and logged after it.
	 */
	exynos9810_abox_a2_bound_begin(&a->bringup_bound, "A2 first reads inside pd-aud (ABOX SFR, SYSREG_AUD)",
				       A2_BOUND_READ_MS);
	sbsp = readl(a->sfr + ABOX_SYSPOWER_STATUS);
	sfr_ver = readl(a->sfr + ABOX_VERSION);
	sfr_pwr = readl(a->sfr + ABOX_SYSPOWER_CTRL);
	misc = readl(a->sysreg + ABOX_SYSREG_MISC_CON);
	pc = readl(a->sfr + ABOX_CPU_PC);
	exynos9810_abox_a2_bound_end(&a->bringup_bound);
	a2_info(A2 "abox: SFR VERSION=%#x SYSPOWER_CTRL=%#x SYSPOWER_STATUS=%#x SYSREG MISC_CON=%#x CPU PC=%#x\n",
		sfr_ver, sfr_pwr, sbsp, misc, pc);

	/* firmware before the first write (user-helper fallback: ueventd) */
	ret = a2_request_firmware(a);
	if (ret) {
		a2_finish(a, false, "firmware (nothing written)", 0, 0);
		goto out;
	}

	/*
	 * integration-10: from here to the exit everything touches pd-aud
	 * (SysMMU, GIC, SRAM, the pd-aud cycles, the service boot): one bound
	 * under the no-deadline gate (a no-op with the trial deadline). The
	 * firmware load above (ueventd) is not inside it.
	 */
	exynos9810_abox_a2_bound_begin(&a->bringup_bound, "A2 bring-up (boots + A5 service boot)",
				       A2_BOUND_BRINGUP_MS);
	/* SysMMU on (supplier of this device, enabled with our domain) */
	ret = pm_runtime_resume_and_get(a->dev);
	if (ret) {
		dev_err(a->dev, "runtime resume (SysMMU) failed: %d\n", ret);
		a2_finish(a, false, "sysmmu-resume (nothing written)", 0, 0);
		goto out;
	}
	a->rpm_held = true;

	for (i = 1; i <= a->boots_wanted; i++) {
		if (READ_ONCE(a->aborting)) {
			fails = "aborted (shutdown)";
			break;
		}
		why = a2_wdt_live(A2_GUARD_MARGIN_MS);
		if (why) {
			pr_err(A2 "boot %d not started: %s\n", i, why);
			fails = "wdt";
			break;
		}
		why = exynos9810_diagnostic_restart_check();
		if (why) {
			pr_err(A2 "boot %d not started: diagnostic restart not ready: %s\n", i, why);
			fails = "restart";
			break;
		}
		why = a2_bus_suspect(a);
		if (why) {
			pr_err(A2 "boot %d not started: %s\n", i, why);
			fails = "sysmmu-hold";
			break;
		}
		/* A2c: a fresh ABOX for every boot after the first, as in 4.9 */
		if (i > 1 && a2_pd_aud_cycle(a, i - 1, &fails))
			break;
		ret = a2_boot_once(a, i, &boot_ms);
		boot_ms_max = max(boot_ms_max, boot_ms);
		if (ret) {
			fails = ret == -ETIME ? "cpu-enable-timeout" :
				ret == -ETIMEDOUT ? "no-ready-to-sing" :
				ret == -EIO ? (READ_ONCE(a->dsp_running) ?
					       "stop-unconfirmed" : "stop") :
				ret == -EPROTO ? "resume-ipc" : "aborted";
			break;
		}
		boots++;
	}

	if (a->irq_enabled) {
		if (a2_bus_suspect(a) || a2_irq_mask_level(a) != A2_IRQ_OPEN) {
			/*
			 * A handler may be stuck behind a stalled access: no
			 * synchronize (disable_irq() would wait for it forever).
			 */
			a2_info(A2 "end: ABOX GIC interrupt off (Linux side, no wait: SysMMU fault state)\n");
			a2_irq_mask(a, A2_IRQ_HOLD);
		} else {
			a2_info(A2 "end: ABOX GIC interrupt off (Linux side)\n");
			disable_irq(a->irq);
		}
		a->irq_enabled = false;
	}
	left_running = READ_ONCE(a->dsp_running);
	if (!left_running && !a->cpu_touched) {
		a2_info(A2 "end: ABOX CPU never powered by A2: PMU not written\n");
	} else if (!left_running) {
		/*
		 * A2c: the ABOX CPU stays powered down. The "as found" value
		 * (LOCAL_PWR_CFG 1 with STATUS off, SBoot's state) is not
		 * written back: with pd-aud on, LOCAL_PWR_CFG 1 is a power-on
		 * request (A2b r2: STATUS 0x20000 -> 0x1, STANDBY WFI gone).
		 * Every stopped boot already left 0/0; this only makes sure,
		 * and a2_finish() reads the result back.
		 */
		a2_info(A2 "end: ABOX CPU left powered down (as found: CONFIGURATION=%#x OPTION=%#x, not written back): ENABLE_CPU=0, LOCAL_PWR_CFG=0\n",
			a->pmu_cfg0, a->pmu_opt0);
		regmap_update_bits(gate.pmu, PMU_ABOX_CPU_OPTION, ABOX_CPU_OPTION_ENABLE_CPU, 0);
		regmap_update_bits(gate.pmu, PMU_ABOX_CPU_CONFIGURATION, ABOX_CPU_LOCAL_PWR_CFG, 0);
		if (regmap_read_poll_timeout(gate.pmu, PMU_ABOX_CPU_STATUS, cst,
					     !(cst & ABOX_CPU_STATUS_ON), 100, A2_CPU_OFF_TIMEOUT_US))
			pr_err(A2 "end: ABOX CPU STATUS=%#x after %u ms\n", cst,
			       A2_CPU_OFF_TIMEOUT_US / 1000);
	} else if (!fails) {
		fails = "stop-unconfirmed";	/* cannot happen: every unconfirmed stop fails */
	}
	if (atomic_read(&a->sinks)) {
		int s = atomic_read(&a->sinks);

		pr_err(A2 "SysMMU: %d faults, %d IOVA(s) backed by the sink; first: %#x %#x %#x %#x %#x %#x %#x %#x\n",
		       atomic_read(&a->faults_mmu), s, a->sink_iova[0], a->sink_iova[1],
		       a->sink_iova[2], a->sink_iova[3], a->sink_iova[4], a->sink_iova[5],
		       a->sink_iova[6], a->sink_iova[7]);
	}
	if (READ_ONCE(a->mmu_hold))
		fails = "sysmmu-hold";	/* the reason the stop was not attempted */
	/*
	 * The runtime-PM reference is never dropped in this boot. Dropping it
	 * would let the SysMMU runtime-suspend and write CTRL_DISABLE, which
	 * is bypass, and CPU off (PMU STATUS) does not prove that no ABOX DMA
	 * engine is still active. So the SysMMU keeps translating with A2's
	 * domain (DRAM/IVA/VSS buffers, chip-ID page, the sink; any other IOVA
	 * faults once and is then backed by the sink), the domain stays
	 * attached and the buffers allocated until the next reset. int10 r1:
	 * system suspend keeps all of that (the SysMMU is never system-
	 * suspended, its registers are programmed again after pd-aud comes
	 * back, as across the A2c cycle); without the service, a2_pm_suspend()
	 * still refuses it for the rest of the boot.
	 */
	dev_info(a->dev, "audio A2: SysMMU kept %s with the A2 domain until the next reset (runtime PM held, buffers kept)\n",
		 READ_ONCE(a->mmu_hold) ? "blocked" :
		 READ_ONCE(a->pd_lost) ? "attached but unpowered (pd-aud not on, IRQ masked)" :
		 fails && !strcmp(fails, "sysmmu-restore") ?
		 "attached, NOT confirmed translating (IRQ masked, no DSP start)" : "translating");
	a2_pmu_snapshot(a, "after");

	if (!fails && atomic_read(&a->faults_mmu))
		fails = "sysmmu-faults";
	if (!fails && atomic_read(&a->faults_fw))
		fails = "firmware-fault";
	/* AUD runs at its boot DVFS level (4.9 raised the gear first): note only */
	if (boot_ms_max > A2_BOOT_PASS_MS)
		pr_warn(A2 "slowest boot %u ms is over the %u ms design target (AUD not raised)\n",
			boot_ms_max, A2_BOOT_PASS_MS);
	if (!fails && READ_ONCE(a->incompatible))
		fails = "incompatible";
	pass = !fails && !left_running && boots == a->boots_wanted;
	a2_finish(a, pass, fails, boots, boot_ms_max);
	if (pass && a->svc_wanted)
		left_running = a2_service_start(a, boots + 1);
out:
	/*
	 * The one exit, so the pin ends exactly once on every path, after
	 * the last access that had to run on gate.cpu (the final PMU
	 * snapshot) and before the reset fallback, which takes the CPU
	 * hotplug read lock (fix round 4). left_running is false on every
	 * early exit.
	 */
	exynos9810_abox_a2_bound_end(&a->bringup_bound);	/* no-op if not begun */
	migrate_enable();
	/* A5: no service unless the PASS above started it */
	if (READ_ONCE(a->svc_state) == ABOX_SVC_PENDING)
		a2_svc_fail(a, "A2 self-test did not pass");
	/*
	 * CPU-side copies, the DSP never sees them; NULL (never requested) is
	 * a no-op. int10 r1: a running service keeps them, the service boots
	 * again from them after every system resume (4.9 abox_enable()
	 * downloads the cached images again).
	 */
	if (READ_ONCE(a->svc_state) == ABOX_SVC_RUNNING)
		a2_info(A2 "firmware images kept in memory for the service boot after a system resume\n");
	else
		a2_release_firmware(a);
	if (left_running || READ_ONCE(a->pd_lost))
		a2_end_left_running(a);
}

/* -- ABOX probe: map, allocate, IOMMU domain; no register access -- */

static void a2_free_buffers(void *data)
{
	struct abox_a2 *a = data;
	unsigned int i;

	if (a->dram)
		vunmap(a->dram);
	if (a->iva)
		vunmap(a->iva);
	for (i = 0; i < a->dram_nchunks; i++)
		if (a->dram_chunks[i].page)
			__free_pages(a->dram_chunks[i].page, a->dram_chunks[i].order);
	if (a->iva_chunk.page)
		__free_pages(a->iva_chunk.page, a->iva_chunk.order);
	if (a->chipid_page)
		__free_page(a->chipid_page);
	for (i = 0; a->vss.chunks && i < a->vss.n; i++)
		__free_pages(a->vss.chunks[i].page, a->vss.chunks[i].order);
	kfree(a->vss.chunks);
	for (i = 0; a->vparam.chunks && i < a->vparam.n; i++)
		__free_pages(a->vparam.chunks[i].page, a->vparam.chunks[i].order);
	kfree(a->vparam.chunks);
	if (a->sink)
		__free_pages(a->sink, get_order(A2_SINK_SIZE));
}

/*
 * Private zeroed chunks for a fixed IOVA window: 1 MiB (SysMMU sections),
 * falling back to 64 KiB. No kernel view; the cacheable linear alias is
 * cleaned so that the zeros are in memory before the DSP (not coherent)
 * reads them.
 */
static int a2_alloc_region(struct abox_a2 *a, struct a2_region *r, const char *name,
			   unsigned long iova, size_t size)
{
	unsigned int order = get_order(SZ_1M);
	size_t done = 0;

	r->name = name;
	r->iova = iova;
	r->size = size;
	/* not devm: a2_free_buffers() (registered earlier) runs after it */
	r->chunks = kcalloc(size / SZ_64K, sizeof(*r->chunks), GFP_KERNEL);
	if (!r->chunks)
		return -ENOMEM;
	while (done < size) {
		struct page *p = NULL;

		if (size - done >= SZ_1M || order != get_order(SZ_1M))
			p = alloc_pages(GFP_KERNEL | __GFP_ZERO | __GFP_NOWARN, order);
		if (!p) {
			if (order == get_order(SZ_64K))
				return -ENOMEM;
			order = get_order(SZ_64K);
			continue;
		}
		arch_dma_prep_coherent(p, PAGE_SIZE << order);
		r->chunks[r->n].page = p;
		r->chunks[r->n++].order = order;
		done += PAGE_SIZE << order;
	}
	return 0;
}

static int a2_map_region(struct abox_a2 *a, struct a2_region *r)
{
	unsigned long iova = r->iova;
	unsigned int i;
	int ret;

	for (i = 0; i < r->n; i++) {
		size_t sz = PAGE_SIZE << r->chunks[i].order;

		ret = iommu_map(a->domain, iova, page_to_phys(r->chunks[i].page), sz,
				IOMMU_READ | IOMMU_WRITE, GFP_KERNEL);
		if (ret)
			return ret;
		iova += sz;
	}
	return 0;
}

/*
 * The firmware expects the chip-ID block at IOVA 0x10000000 (4.9 mapped
 * the real register page there, identity). The 9810 SysMMU page tables
 * carry no protection bits (SYSMMU_NO_PROT), so a read-only mapping would
 * still let the DSP write. A2 therefore maps a private RAM page instead:
 * the CPU reads the chip-ID registers once (the window described in the
 * DT, outside pd-aud, already read by exynos-chipid at boot) and copies
 * them to the same offsets; the rest of the page is zero. Whatever the DSP
 * writes there only lands in this page.
 */
static int a2_chipid_snapshot(struct abox_a2 *a)
{
	struct device_node *np;
	void __iomem *base;
	struct resource r;
	u32 *snap;
	unsigned int i;
	int ret;

	np = of_find_compatible_node(NULL, NULL, "samsung,exynos9810-chipid");
	if (!np)
		return -ENODEV;
	ret = of_address_to_resource(np, 0, &r);
	of_node_put(np);
	if (ret)
		return ret;
	if (r.start != IOVA_CHIPID || resource_size(&r) < CHIPID_WINDOW)
		return -EINVAL;

	a->chipid_page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!a->chipid_page)
		return -ENOMEM;
	base = ioremap(r.start, CHIPID_WINDOW);
	if (!base)
		return -ENOMEM;
	snap = page_address(a->chipid_page);
	for (i = 0; i < ARRAY_SIZE(a2_chipid_regs); i++)
		snap[a2_chipid_regs[i] / 4] = readl(base + a2_chipid_regs[i]);
	iounmap(base);
	/* the SysMMU walk and the DSP are not coherent with the CPU caches */
	arch_dma_prep_coherent(a->chipid_page, PAGE_SIZE);
	dev_info(a->dev, "chip-id snapshot: PRODUCT_ID=%#x REV=%#x (+ unique ID words) copied to a private page\n",
		 snap[CHIPID_PRODUCT_ID / 4], snap[CHIPID_REV / 4]);
	return 0;
}

/* NC kernel view of @n chunks; the cacheable linear alias is cleaned first */
static void *a2_vmap_chunks(struct a2_chunk *c, unsigned int n, size_t total)
{
	unsigned int i, j, k = 0, npages = total >> PAGE_SHIFT;
	struct page **pages;
	void *va;

	pages = kvcalloc(npages, sizeof(*pages), GFP_KERNEL);
	if (!pages)
		return NULL;
	for (i = 0; i < n; i++) {
		arch_dma_prep_coherent(c[i].page, PAGE_SIZE << c[i].order);
		for (j = 0; j < (1U << c[i].order) && k < npages; j++)
			pages[k++] = c[i].page + j;
	}
	va = vmap(pages, npages, VM_MAP, pgprot_writecombine(PAGE_KERNEL));
	kvfree(pages);
	return va;
}

static int a2_alloc_buffers(struct abox_a2 *a)
{
	unsigned int order = get_order(SZ_1M);
	size_t done = 0;
	int ret;

	a->dram_chunks = devm_kcalloc(a->dev, DRAM_FIRMWARE_SIZE / SZ_64K,
				      sizeof(*a->dram_chunks), GFP_KERNEL);
	if (!a->dram_chunks)
		return -ENOMEM;
	ret = devm_add_action(a->dev, a2_free_buffers, a);
	if (ret)
		return ret;
	/* 1 MiB chunks (SysMMU sections), falling back to 64 KiB */
	while (done < DRAM_FIRMWARE_SIZE) {
		struct page *p = alloc_pages(GFP_KERNEL | __GFP_ZERO | __GFP_NOWARN, order);

		if (!p) {
			if (order == get_order(SZ_64K))
				return -ENOMEM;
			order = get_order(SZ_64K);
			continue;
		}
		a->dram_chunks[a->dram_nchunks].page = p;
		a->dram_chunks[a->dram_nchunks++].order = order;
		done += PAGE_SIZE << order;
	}
	a->iva_chunk.order = get_order(IVA_FIRMWARE_SIZE);
	a->iva_chunk.page = alloc_pages(GFP_KERNEL | __GFP_ZERO, a->iva_chunk.order);
	if (!a->iva_chunk.page)
		return -ENOMEM;

	a->dram = a2_vmap_chunks(a->dram_chunks, a->dram_nchunks, DRAM_FIRMWARE_SIZE);
	a->iva = a2_vmap_chunks(&a->iva_chunk, 1, IVA_FIRMWARE_SIZE);
	if (!a->dram || !a->iva)
		return -ENOMEM;
	ret = a2_chipid_snapshot(a);
	if (ret)
		return dev_err_probe(a->dev, ret, "chip-id snapshot\n");
	ret = a2_alloc_region(a, &a->vss, "vss firmware", IOVA_VSS_FIRMWARE, VSS_FIRMWARE_SIZE);
	if (ret)
		return ret;
	ret = a2_alloc_region(a, &a->vparam, "vss parameter", IOVA_VSS_PARAMETER,
			      VSS_PARAMETER_SIZE);
	if (ret)
		return ret;
	/* buddy blocks are aligned to their size: a 1 MiB block is a section */
	a->sink = alloc_pages(GFP_KERNEL | __GFP_ZERO, get_order(A2_SINK_SIZE));
	if (!a->sink)
		return -ENOMEM;
	arch_dma_prep_coherent(a->sink, A2_SINK_SIZE);
	dev_info(a->dev, "dram firmware (%#x) alloc: %u chunks, iva firmware (%#x) alloc, vss firmware (%#x) %u chunks, vss parameter (%#x) %u chunks, fault sink (%#x) alloc: all private, zeroed\n",
		 DRAM_FIRMWARE_SIZE, a->dram_nchunks, IVA_FIRMWARE_SIZE, VSS_FIRMWARE_SIZE,
		 a->vss.n, VSS_PARAMETER_SIZE, a->vparam.n, A2_SINK_SIZE);
	return 0;
}

static void a2_iommu_release(void *data)
{
	struct abox_a2 *a = data;

	if (a->attached)
		iommu_detach_device(a->domain, a->dev);
	iommu_domain_free(a->domain);
}

static int a2_iommu_setup(struct abox_a2 *a)
{
	unsigned long iova = IOVA_DRAM_FIRMWARE;
	unsigned int i;
	int ret;

	a->domain = iommu_paging_domain_alloc(a->dev);
	if (IS_ERR(a->domain))
		return PTR_ERR(a->domain);
	ret = devm_add_action_or_reset(a->dev, a2_iommu_release, a);
	if (ret)
		return ret;
	iommu_set_fault_handler(a->domain, a2_iommu_fault, a);

	for (i = 0; i < a->dram_nchunks; i++) {
		size_t sz = PAGE_SIZE << a->dram_chunks[i].order;

		ret = iommu_map(a->domain, iova, page_to_phys(a->dram_chunks[i].page), sz,
				IOMMU_READ | IOMMU_WRITE, GFP_KERNEL);
		if (ret)
			return ret;
		iova += sz;
	}
	ret = iommu_map(a->domain, IOVA_IVA_FIRMWARE, page_to_phys(a->iva_chunk.page),
			IVA_FIRMWARE_SIZE, IOMMU_READ | IOMMU_WRITE, GFP_KERNEL);
	if (ret)
		return ret;
	/*
	 * 4.9 mapped the real chip-ID page here; A2 maps its RAM snapshot
	 * (a2_chipid_snapshot()). IOMMU_READ is not enforced by this SysMMU.
	 */
	ret = iommu_map(a->domain, IOVA_CHIPID, page_to_phys(a->chipid_page), PAGE_SIZE,
			IOMMU_READ, GFP_KERNEL);
	if (ret)
		return ret;
	/* 4.9 VSS firmware / parameter windows: private zeroed RAM (A2b) */
	ret = a2_map_region(a, &a->vss);
	if (ret)
		return ret;
	ret = a2_map_region(a, &a->vparam);
	if (ret)
		return ret;

	ret = iommu_attach_device(a->domain, a->dev);
	if (ret)
		return ret;
	a->attached = true;
	/*
	 * Not mapped: the 4.9 dump window (0xD0000000, abox_debug reserved
	 * memory) has no entry in the firmware's own MMU table, and the PCM
	 * buffer windows (0x91000000..0x94ffffff) are mapped by 4.9 only
	 * when a stream opens. A DSP access there faults once and is then
	 * backed by the sink (a2_iommu_fault()).
	 */
	dev_info(a->dev, "own IOMMU domain: DRAM firmware at %#lx (%u chunks), IVA at %#lx, chip-id snapshot (RAM) at %#lx, VSS firmware (RAM) at %#lx, VSS parameter (RAM) at %#lx; dump/PCM windows not mapped; faulting IOVAs go to a private 1 MiB sink\n",
		 IOVA_DRAM_FIRMWARE, a->dram_nchunks, IOVA_IVA_FIRMWARE, IOVA_CHIPID,
		 IOVA_VSS_FIRMWARE, IOVA_VSS_PARAMETER);
	return 0;
}

static ssize_t calliope_version_show(struct device *dev, struct device_attribute *attr,
				     char *buf)
{
	struct abox_a2 *a = dev_get_drvdata(dev);
	u32 v = READ_ONCE(a->version);
	char c[4];

	memcpy(c, &v, sizeof(c));
	return sysfs_emit(buf, "%c%c%c%c\n", c[3], c[2], c[1], c[0]);
}
static DEVICE_ATTR_RO(calliope_version);

static ssize_t a2_result_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct abox_a2 *a = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", a->result[0] ? a->result : "pending");
}
static DEVICE_ATTR_RO(a2_result);

static const char * const a2_svc_names[] = {
	[ABOX_SVC_OFF] = "off", [ABOX_SVC_PENDING] = "pending",
	[ABOX_SVC_RUNNING] = "running", [ABOX_SVC_FAILED] = "failed",
	[ABOX_SVC_SUSPENDED] = "suspended",
};

static ssize_t a5_service_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct abox_a2 *a = dev_get_drvdata(dev);
	const char *why;
	unsigned long flags;
	int st;

	spin_lock_irqsave(&a->svc_lock, flags);
	st = a->svc_state;
	why = a->svc_why;
	spin_unlock_irqrestore(&a->svc_lock, flags);
	return sysfs_emit(buf, "%s (%s) ipc_tx=%d ipc_fail=%d rx=%d\n", a2_svc_names[st],
			  why ? why : "-", atomic_read(&a->svc_ipc_tx),
			  atomic_read(&a->svc_ipc_fail), atomic_read(&a->svc_rx));
}
static DEVICE_ATTR_RO(a5_service);

/* ---- A5 service API (include/soc/samsung/exynos9810-abox-a2.h) ---------- */

static struct platform_driver a2_abox_driver;

static struct abox_a2 *a2_svc_get(struct device *abox)
{
	if (!abox || abox->driver != &a2_abox_driver.driver)
		return NULL;
	return dev_get_drvdata(abox);
}

/* the client may touch the ABOX now: service running, no stalled DSP access */
static int a2_svc_usable(struct abox_a2 *a)
{
	if (READ_ONCE(a->svc_state) != ABOX_SVC_RUNNING)
		return -ENODEV;
	if (a2_bus_suspect(a) || a2_irq_mask_level(a) != A2_IRQ_OPEN || READ_ONCE(a->pd_lost))
		return -EIO;
	return 0;
}

enum abox_svc_state exynos9810_abox_svc_state(struct device *abox, const char **why)
{
	struct abox_a2 *a = a2_svc_get(abox);
	unsigned long flags;
	int st;

	if (!a) {
		if (why)
			*why = "no ABOX boot driver";
		return ABOX_SVC_FAILED;
	}
	spin_lock_irqsave(&a->svc_lock, flags);
	st = a->svc_state;
	if (why)
		*why = a->svc_why ? a->svc_why : "-";
	spin_unlock_irqrestore(&a->svc_lock, flags);
	return st;
}
EXPORT_SYMBOL_GPL(exynos9810_abox_svc_state);

int exynos9810_abox_svc_attach(struct device *abox, struct abox_svc_client *c)
{
	struct abox_a2 *a = a2_svc_get(abox);
	unsigned long flags;
	int ret = 0;

	if (!a || !c || !c->rx)
		return -EINVAL;
	if (!a->svc_wanted)
		return -ENODEV;
	spin_lock_irqsave(&a->svc_lock, flags);
	if (a->svc_client)
		ret = -EBUSY;
	else
		a->svc_client = c;
	spin_unlock_irqrestore(&a->svc_lock, flags);
	return ret;
}
EXPORT_SYMBOL_GPL(exynos9810_abox_svc_attach);

/* on return no rx callback of @c runs or will run */
void exynos9810_abox_svc_detach(struct device *abox, struct abox_svc_client *c)
{
	struct abox_a2 *a = a2_svc_get(abox);
	unsigned long flags;

	if (!a)
		return;
	spin_lock_irqsave(&a->svc_lock, flags);
	if (a->svc_client == c)
		a->svc_client = NULL;
	spin_unlock_irqrestore(&a->svc_lock, flags);
}
EXPORT_SYMBOL_GPL(exynos9810_abox_svc_detach);

/*
 * The DSP life cycle stays with A2: of the system messages a client may
 * only send the ones the 4.9 ASoC side sends at run time (mode, sound type,
 * component controls), never SUSPEND/RESUME, gears, VSS, L2C or debug.
 */
static bool a2_svc_msg_allowed(const struct abox_a2_msg *m)
{
	if (m->ipcid == 0 || m->ipcid > 0xf)
		return false;
	if (m->ipcid != IPC_SYSTEM)
		return true;
	switch (m->msgtype) {
	case 0x50:	/* ABOX_SET_MODE */
	case 0x60:	/* ABOX_SET_TYPE */
	case 0xc1:	/* ABOX_UPDATE_COMPONENT_CONTROL */
	case 0xc2:	/* ABOX_REQUEST_COMPONENT_CONTROL */
		return true;
	default:
		return false;
	}
}

int exynos9810_abox_svc_ipc(struct device *abox, const void *msg, size_t len)
{
	struct abox_a2 *a = a2_svc_get(abox);
	struct abox_a2_msg m = { };
	int ret;

	if (!a)
		return -ENODEV;
	if (!msg || len < 12 || len > sizeof(m))
		return -EINVAL;
	memcpy(&m, msg, len);
	if (!a2_svc_msg_allowed(&m)) {
		dev_err_ratelimited(a->dev, "audio A5: IPC %u msgtype %#x refused (DSP life cycle stays with A2)\n",
				    m.ipcid, m.msgtype);
		return -EPERM;
	}
	mutex_lock(&a->svc_mutex);
	ret = a2_svc_usable(a);
	if (!ret) {
		atomic_inc(&a->svc_ipc_tx);
		exynos9810_abox_a2_bound_begin(&a->svc_bound, "A5 service IPC", A2_BOUND_SVC_MS);
		ret = a2_ipc_send_msg(a, &m);
		exynos9810_abox_a2_bound_end(&a->svc_bound);
		if (ret) {
			atomic_inc(&a->svc_ipc_fail);
			dev_warn_ratelimited(a->dev, "audio A5: IPC %u msgtype %#x not acked within %u us\n",
					     m.ipcid, m.msgtype, A2_IPC_TIMEOUT_US);
		}
	}
	mutex_unlock(&a->svc_mutex);
	return ret;
}
EXPORT_SYMBOL_GPL(exynos9810_abox_svc_ipc);

/* SFR registers the ABOX ASoC driver may write (4.9 abox_writeable_reg() minus A2's own) */
static bool a2_svc_sfr_writable(u32 off)
{
	switch (off) {
	case 0x0038:			/* QCHANNEL_DISABLE */
	case 0x0040 ... 0x0048:		/* ROUTE_CTRL0..2 */
	case 0x0200 ... 0x020c:		/* SPUS_CTRL0..3 */
	case 0x0280 ... 0x0284:		/* SPUS_CTRL_SIFS_CNT0/1 */
	case 0x0300 ... 0x030c:		/* SPUM_CTRL0..3 */
	case 0x0500 ... 0x0504:		/* UAIF0 CTRL0/1 */
	case 0x0510 ... 0x0514:		/* UAIF1 CTRL0/1 */
	case 0x0520 ... 0x0524:		/* UAIF2 CTRL0/1 */
	case 0x0530 ... 0x0534:		/* UAIF3 CTRL0/1 */
	case 0x0540 ... 0x0544:		/* UAIF4 CTRL0/1 */
	case 0x0550:			/* DSIF_CTRL */
	case 0x1318:			/* RDMA3 VOL_FACTOR ("RDMA VOL FACTOR3") */
		return true;
	default:
		return false;
	}
}

int exynos9810_abox_svc_sfr_read(struct device *abox, u32 off, u32 *val)
{
	struct abox_a2 *a = a2_svc_get(abox);
	int ret;

	if (!a)
		return -ENODEV;
	if (off >= 0x3000 || (off & 3))
		return -EINVAL;
	mutex_lock(&a->svc_mutex);
	ret = a2_svc_usable(a);
	if (!ret) {
		exynos9810_abox_a2_bound_begin(&a->svc_bound, "A5 service SFR read", A2_BOUND_SVC_MS);
		*val = readl(a->sfr + off);
		exynos9810_abox_a2_bound_end(&a->svc_bound);
	}
	mutex_unlock(&a->svc_mutex);
	return ret;
}
EXPORT_SYMBOL_GPL(exynos9810_abox_svc_sfr_read);

int exynos9810_abox_svc_sfr_update(struct device *abox, u32 off, u32 mask, u32 val)
{
	struct abox_a2 *a = a2_svc_get(abox);
	u32 old, new;
	int ret;

	if (!a)
		return -ENODEV;
	if ((off & 3) || !a2_svc_sfr_writable(off)) {
		dev_err_ratelimited(a->dev, "audio A5: SFR write %#x refused (not an ASoC register)\n",
				    off);
		return -EPERM;
	}
	mutex_lock(&a->svc_mutex);
	ret = a2_svc_usable(a);
	if (!ret) {
		exynos9810_abox_a2_bound_begin(&a->svc_bound, "A5 service SFR update", A2_BOUND_SVC_MS);
		old = readl(a->sfr + off);
		new = (old & ~mask) | (val & mask);
		if (new != old)
			writel(new, a->sfr + off);
		exynos9810_abox_a2_bound_end(&a->svc_bound);
	}
	mutex_unlock(&a->svc_mutex);
	return ret;
}
EXPORT_SYMBOL_GPL(exynos9810_abox_svc_sfr_update);

#define A2_SVC_PCM_IOVA_START	0x91000000UL	/* 4.9 IOVA_RDMA_BUFFER_BASE */
#define A2_SVC_PCM_IOVA_END	0x93000000UL	/* end of IOVA_WDMA_BUFFER_BASE + 16 MiB */

static bool a2_svc_pcm_window(unsigned long iova, size_t size)
{
	/* iova < END first: END - iova must not wrap (Sol R1 A5 S6) */
	return size && PAGE_ALIGNED(iova) && PAGE_ALIGNED(size) &&
	       iova >= A2_SVC_PCM_IOVA_START && iova < A2_SVC_PCM_IOVA_END &&
	       size <= A2_SVC_PCM_IOVA_END - iova;
}

int exynos9810_abox_svc_map(struct device *abox, unsigned long iova, phys_addr_t pa,
			    size_t size)
{
	struct abox_a2 *a = a2_svc_get(abox);
	int ret;

	if (!a || !a->svc_wanted)
		return -ENODEV;
	if (!a2_svc_pcm_window(iova, size) || !PAGE_ALIGNED(pa))
		return -EINVAL;
	mutex_lock(&a->svc_mutex);
	if (READ_ONCE(a->mmu_hold) || READ_ONCE(a->pd_lost)) {
		ret = -EIO;
	} else {
		/* the SysMMU TLB maintenance is inside pd-aud */
		exynos9810_abox_a2_bound_begin(&a->svc_bound, "A5 service PCM map", A2_BOUND_SVC_MS);
		ret = iommu_map(a->domain, iova, pa, size, IOMMU_READ | IOMMU_WRITE, GFP_KERNEL);
		exynos9810_abox_a2_bound_end(&a->svc_bound);
	}
	mutex_unlock(&a->svc_mutex);
	if (ret)
		dev_err(a->dev, "audio A5: PCM window %#lx (+%#zx) not mapped: %d%s\n", iova, size,
			ret, ret == -EEXIST ? " (already backed by the fault sink?)" : "");
	return ret;
}
EXPORT_SYMBOL_GPL(exynos9810_abox_svc_map);

void exynos9810_abox_svc_unmap(struct device *abox, unsigned long iova, size_t size)
{
	struct abox_a2 *a = a2_svc_get(abox);

	if (!a || !a2_svc_pcm_window(iova, size))
		return;
	mutex_lock(&a->svc_mutex);
	if (!READ_ONCE(a->mmu_hold) && !READ_ONCE(a->pd_lost)) {
		size_t done;

		exynos9810_abox_a2_bound_begin(&a->svc_bound, "A5 service PCM unmap", A2_BOUND_SVC_MS);
		done = iommu_unmap(a->domain, iova, size);
		exynos9810_abox_a2_bound_end(&a->svc_bound);
		if (done != size)
			dev_err(a->dev, "audio A5: PCM window %#lx (+%#zx) not fully unmapped\n",
				iova, size);
	}
	mutex_unlock(&a->svc_mutex);
}
EXPORT_SYMBOL_GPL(exynos9810_abox_svc_unmap);

int exynos9810_abox_svc_fw_read(struct device *abox, u32 addr, void *dst, size_t len)
{
	struct abox_a2 *a = a2_svc_get(abox);
	u64 end = (u64)addr + len;
	int ret = 0;

	if (!a)
		return -ENODEV;
	if (!len)
		return 0;
	if (addr >= IOVA_DRAM_FIRMWARE && end <= IOVA_DRAM_FIRMWARE + DRAM_FIRMWARE_SIZE) {
		memcpy(dst, a->dram + (addr - IOVA_DRAM_FIRMWARE), len);	/* NC view */
		return 0;
	}
	if (end > a->sram_size)
		return -EINVAL;
	mutex_lock(&a->svc_mutex);
	ret = a2_svc_usable(a);
	if (!ret) {
		exynos9810_abox_a2_bound_begin(&a->svc_bound, "A5 service SRAM read", A2_BOUND_SVC_MS);
		memcpy_fromio(dst, a->sram + addr, len);
		exynos9810_abox_a2_bound_end(&a->svc_bound);
	}
	mutex_unlock(&a->svc_mutex);
	return ret;
}
EXPORT_SYMBOL_GPL(exynos9810_abox_svc_fw_read);

static void a2_resume_work_fn(struct work_struct *w);
static void a2_pm_test_fn(struct work_struct *w);

static int a2_abox_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct resource *res;
	struct abox_a2 *a;
	s64 now, delay;
	int ret, i;

	ret = exynos9810_abox_a2_guard(dev);
	if (ret)
		return ret;
	/* the guard passed, so the gate state (and no_deadline) is final */
	if (gate.no_deadline &&
	    (!gate.start_ms || !of_property_read_bool(np, "samsung,abox-a2-service"))) {
		dev_info(dev, "audio A2: no-deadline gate without the A5 service bring-up (samsung,abox-a2-selftest-ms on the gate, samsung,abox-a2-service here): ABOX stays off\n");
		return -ENODEV;
	}

	a = devm_kzalloc(dev, sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;
	spin_lock_init(&a->irq_lock);
	a->dev = dev;
	platform_set_drvdata(pdev, a);
	init_completion(&a->boot_done);
	spin_lock_init(&a->ipc_lock);
	INIT_DELAYED_WORK(&a->work, a2_work_fn);
	spin_lock_init(&a->svc_lock);
	mutex_init(&a->svc_mutex);
	spin_lock_init(&a->pm_lock);
	INIT_WORK(&a->resume_work, a2_resume_work_fn);
	INIT_DELAYED_WORK(&a->pm_test_work, a2_pm_test_fn);
	a->svc_wanted = of_property_read_bool(np, "samsung,abox-a2-service");
	/* int10 r1: the suspend/resume trial (trial DTB only); out of range = refused */
	if (of_property_present(np, "samsung,abox-a2-pm-test-ms") &&
	    (!a->svc_wanted ||
	     of_property_read_u32(np, "samsung,abox-a2-pm-test-ms", &a->pm_test_ms) ||
	     a->pm_test_ms < A2_PM_TEST_MIN_MS || a->pm_test_ms > A2_PM_TEST_MAX_MS))
		return dev_err_probe(dev, -EINVAL,
				     "samsung,abox-a2-pm-test-ms needs samsung,abox-a2-service and %u..%u ms\n",
				     A2_PM_TEST_MIN_MS, A2_PM_TEST_MAX_MS);
	a->svc_state = a->svc_wanted ? ABOX_SVC_PENDING : ABOX_SVC_OFF;
	a->svc_why = a->svc_wanted ? "A2 self-test pending" : "not requested";

	a->sfr = devm_platform_ioremap_resource_byname(pdev, "sfr");
	a->sysreg = devm_platform_ioremap_resource_byname(pdev, "sysreg");
	a->gicd = devm_platform_ioremap_resource_byname(pdev, "gicd");
	a->gicc = devm_platform_ioremap_resource_byname(pdev, "gicc");
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "sram");
	a->sram = devm_ioremap_resource(dev, res);
	if (IS_ERR(a->sfr) || IS_ERR(a->sysreg) || IS_ERR(a->gicd) || IS_ERR(a->gicc) ||
	    IS_ERR(a->sram))
		return dev_err_probe(dev, -EINVAL, "reg windows\n");
	a->sram_size = resource_size(res);
	if (resource_size(platform_get_resource_byname(pdev, IORESOURCE_MEM, "gicc")) <
	    GIC_CPU_DEACTIVATE + 4)
		return dev_err_probe(dev, -EINVAL, "gicc window too small\n");

	if (of_property_read_u32(np, "samsung,ipc-tx-offset", &a->tx) ||
	    of_property_read_u32(np, "samsung,ipc-rx-offset", &a->rx) ||
	    of_property_read_u32(np, "samsung,ipc-tx-ack-offset", &a->tx_ack) ||
	    of_property_read_u32(np, "samsung,ipc-rx-ack-offset", &a->rx_ack))
		return dev_err_probe(dev, -EINVAL, "IPC offsets\n");
	if (a->tx + sizeof(struct abox_a2_msg) > a->tx_ack ||
	    a->rx + sizeof(struct abox_a2_msg) > a->rx_ack ||
	    a->tx_ack + 4 > a->sram_size || a->rx_ack + 4 > a->sram_size)
		return dev_err_probe(dev, -EINVAL, "IPC offsets do not fit the SRAM\n");

	if (of_property_read_u32(np, "samsung,abox-a2-boots", &a->boots_wanted) ||
	    a->boots_wanted < 1 || a->boots_wanted > 2)
		a->boots_wanted = 2;
	if (of_property_read_u32(np, "samsung,abox-a2-run-ms", &a->run_ms) ||
	    a->run_ms < 100 || a->run_ms > 5000)
		a->run_ms = 1000;

	a->ext_num = of_property_read_string_array(np, "samsung,ext-firmware-names",
						   a->ext_name, A2_MAX_EXT_FW);
	if (a->ext_num < 0)
		a->ext_num = 0;
	if (a->ext_num &&
	    of_property_read_u32_array(np, "samsung,ext-firmware-offsets", a->ext_off,
				       a->ext_num))
		return dev_err_probe(dev, -EINVAL, "ext firmware offsets\n");
	for (i = 0; i < a->ext_num; i++)
		if (a->ext_off[i] >= DRAM_FIRMWARE_SIZE)
			return dev_err_probe(dev, -EINVAL, "ext firmware offset %#x\n",
					     a->ext_off[i]);

	a->irq = platform_get_irq(pdev, 0);
	if (a->irq < 0)
		return a->irq;
	ret = devm_request_irq(dev, a->irq, a2_irq, IRQF_NO_AUTOEN, dev_name(dev), a);
	if (ret)
		return ret;
	if (irq_set_affinity(a->irq, cpumask_of(gate.cpu)))
		dev_warn(dev, "ABOX GIC irq not moved to CPU%u\n", gate.cpu);

	ret = a2_alloc_buffers(a);
	if (ret)
		return dev_err_probe(dev, ret, "firmware buffers\n");
	ret = a2_iommu_setup(a);
	if (ret)
		return dev_err_probe(dev, ret, "IOMMU domain\n");
	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	now = div_u64(ktime_get_boottime_ns(), NSEC_PER_MSEC);
	delay = gate.start_ms > now ? gate.start_ms - now : 0;
	queue_delayed_work_on(gate.cpu, system_long_wq, &a->work, msecs_to_jiffies(delay));
	dev_info(dev, "audio A2 ABOX boot test scheduled at ~%u ms on CPU%u (%u boots, %d ext firmware files%s); nothing inside pd-aud touched yet\n",
		 gate.start_ms, gate.cpu, a->boots_wanted, a->ext_num,
		 a->svc_wanted ? ", then the A5 service boot" : "");
	if (a->pm_test_ms) {
		delay = a->pm_test_ms > now ? a->pm_test_ms - now : 0;
		queue_delayed_work(system_freezable_wq, &a->pm_test_work, msecs_to_jiffies(delay));
		dev_info(dev, "audio selftest PM: one audio suspend/resume cycle armed at ~%u ms (once the service runs)\n",
			 a->pm_test_ms);
	}
	return 0;
}

/*
 * ---- system suspend with the A5 service (int10 r1, Sol R1-S1) ----------
 *
 * 4.9 (sound/soc/samsung/abox/abox.c): abox_pm_notifier() at
 * PM_SUSPEND_PREPARE runtime-suspends the ABOX (abox_disable(): component
 * values cached, ABOX_SUSPEND, WFI poll, register cache saved, GIC IRQ
 * off) and aborts the suspend if that is refused, which it is while any
 * PCM is open (rdma/wdma hold the ABOX runtime PM); runtime PM then powers
 * pd-aud off (CAL + DTZPC SMC). The next use boots the firmware again
 * (abox_enable(): register cache sync, GIC init, firmware download, CPU
 * on; abox_restore_data() after BOOT_DONE). The ABOX SysMMU is
 * "sysmmu,no-suspend" (never system-suspended).
 *
 * Here, with the service running:
 *  .prepare        refuses while a stream/UAIF is open (the client's check),
 *                  or while the A2 bring-up or a resume boot is pending or
 *                  running, or in a SysMMU fault state / with pd-aud lost
 *                  (the boot is ending then). Nothing changes.
 *  .suspend        the client commits (opens refused, registers cached,
 *                  firmware values kept), the service goes SUSPENDED under
 *                  svc_mutex (no svc call in flight, every later one
 *                  refused), the DSP is stopped the A2 way (ABOX_SUSPEND,
 *                  WFI, CPU off confirmed; bounded) and the ABOX IRQ goes
 *                  off. A stop that cannot be confirmed keeps the A2 rule:
 *                  the boot ends via the reset fallback.
 *  .suspend_noirq  pd-aud off (a2_pd_aud_down(), bounded): the SysMMU IRQ
 *                  masked, no bypass write, CAL off with the DTZPC SMC. Not
 *                  confirmed: on again at once (pd-aud stays on over the
 *                  sleep, the resume boot runs the full A2c cycle). Not
 *                  in .suspend: the AUD pinctrl (inside pd-aud) saves its
 *                  registers in suspend_late.
 *  .resume_noirq   pd-aud on (a2_pd_aud_up(), bounded): CAL on, DTZPC and
 *                  CMU_AUD restored, the SysMMU programmed again with A2's
 *                  domain, before the AUD pinctrl restores its registers in
 *                  resume_early. A power-on that cannot be confirmed ends
 *                  the boot (pd_lost, the A2c rule): the pinctrl restore
 *                  would otherwise touch an unpowered domain.
 *  .resume         SUSPENDED -> PENDING; the resume boot is queued on the
 *                  freezable workqueue, so it runs after every device has
 *                  resumed (CL0 watchdog included): a2_service_start()
 *                  (wdt/restart checks, the A2c cycle only if pd-aud stayed
 *                  on, firmware download from the kept images, CPU on,
 *                  "ready to sing", ABOX_RESUME), then started(): the
 *                  client syncs its register cache and replays its config
 *                  and firmware values; PCM opens are refused until then.
 *                  A failed resume boot is the A5 service failure (FAILED:
 *                  streams disconnected, opens refused; the card cuts the
 *                  codec, audio-only quarantine), never a hang; a DSP that
 *                  may still run or pd-aud lost ends the boot (A2 rule).
 * The same callbacks run for s2idle and deep sleep. Without the service
 * (A2-only trial DTBs) the old rule stays: suspend refused once the SysMMU
 * was turned on.
 */
static void a2_pm_count(struct abox_a2 *a, unsigned int *ctr, const char *last)
{
	unsigned long flags;

	spin_lock_irqsave(&a->pm_lock, flags);
	if (ctr)
		(*ctr)++;
	if (last)
		a->pm_last = last;
	spin_unlock_irqrestore(&a->pm_lock, flags);
}

/* A2-only (no service): the SysMMU containment cannot follow a system suspend */
static int a2_pm_suspend_legacy(struct abox_a2 *a)
{
	if (READ_ONCE(a->dsp_running) || a->rpm_held || delayed_work_pending(&a->work) ||
	    work_busy(&a->work.work)) {
		dev_warn(a->dev, "audio A2: ABOX test pending or running, or SysMMU containment held: system suspend refused\n");
		return -EBUSY;
	}
	return 0;
}

/* the service client, if it has a suspend callback (attached for the call) */
static struct abox_svc_client *a2_pm_client(struct abox_a2 *a)
{
	struct abox_svc_client *c;
	unsigned long flags;

	spin_lock_irqsave(&a->svc_lock, flags);
	c = a->svc_client && a->svc_client->suspend ? a->svc_client : NULL;
	spin_unlock_irqrestore(&a->svc_lock, flags);
	return c;
}

/* the service client, if it reports its readiness (int10 r2, the PM trial) */
static struct abox_svc_client *a2_pm_ready_client(struct abox_a2 *a)
{
	struct abox_svc_client *c;
	unsigned long flags;

	spin_lock_irqsave(&a->svc_lock, flags);
	c = a->svc_client && a->svc_client->ready ? a->svc_client : NULL;
	spin_unlock_irqrestore(&a->svc_lock, flags);
	return c;
}

/* 0, or why a system suspend must wait (-EBUSY); counted and logged */
static int a2_pm_check(struct abox_a2 *a, bool client)
{
	struct abox_svc_client *c;
	const char *why = NULL;
	unsigned int *ctr = &a->pm.refused_busy;

	if (delayed_work_pending(&a->work) || work_busy(&a->work.work))
		why = "A2 bring-up (boots + service boot) pending or running";
	else if (work_pending(&a->resume_work) || work_busy(&a->resume_work))
		why = "service boot after the last resume not finished";
	/* the PM trial runs on the freezable workqueue: never during a system suspend */
	if (!why && (READ_ONCE(a->mmu_hold) || READ_ONCE(a->pd_lost) ||
		     READ_ONCE(a->ending) || atomic_read(&a->sink_busy))) {
		why = "SysMMU fault state or pd-aud lost (the boot is ending)";
		ctr = &a->pm.refused_state;
	}
	if (!why && client && READ_ONCE(a->svc_state) == ABOX_SVC_RUNNING) {
		c = a2_pm_client(a);
		if (c && c->suspend(c, true))
			why = "a PCM stream or UAIF is open (4.9: abox_pm_notifier refuses too)";
	}
	if (!why)
		return 0;
	a2_pm_count(a, ctr, why);
	/* a refusal is not routine: never limited (the PM core retries) */
	dev_warn(a->dev, "audio A5: system suspend refused: %s\n", why);
	return -EBUSY;
}

static int a2_pm_prepare(struct device *dev)
{
	struct abox_a2 *a = dev_get_drvdata(dev);

	if (!a->svc_wanted)
		return a2_pm_suspend_legacy(a);
	return a2_pm_check(a, true);
}

/* the ABOX IRQ off, as at the end of a failed service boot */
static void a2_irq_off(struct abox_a2 *a)
{
	if (!a->irq_enabled)
		return;
	if (a2_bus_suspect(a) || a2_irq_mask_level(a) != A2_IRQ_OPEN)
		a2_irq_mask(a, A2_IRQ_HOLD);	/* no synchronize: a handler may be stuck */
	else
		disable_irq(a->irq);
	a->irq_enabled = false;
}

/* @sys: called by the PM core (a real system suspend), not by the PM trial */
static int a2_pm_suspend(struct device *dev, bool sys)
{
	struct abox_a2 *a = dev_get_drvdata(dev);
	struct abox_svc_client *c;
	enum a2_stop_result r = A2_STOP_CLEAN;
	unsigned long flags;
	bool running = false;
	int ret;

	if (!a->svc_wanted)
		return a2_pm_suspend_legacy(a);
	a->pm_stopped = false;
	a->pd_down = false;
	ret = a2_pm_check(a, false);	/* the client commits (and re-checks) below */
	if (ret)
		return ret;
	WRITE_ONCE(a2_quiet, !crownlte_loglimit(&a2_pm_ll));
	a->pm_t0 = ktime_get();
	if (READ_ONCE(a->svc_state) == ABOX_SVC_RUNNING) {
		c = a2_pm_client(a);
		if (c && c->suspend(c, false)) {
			a2_pm_count(a, &a->pm.refused_busy, "a PCM stream or UAIF is open");
			dev_warn(dev, "audio A5: system suspend refused: a PCM stream or UAIF is open\n");
			WRITE_ONCE(a2_quiet, false);
			return -EBUSY;
		}
	}
	a2_pm_count(a, &a->pm.suspends, NULL);
	/*
	 * int10 r4 (Sol R4-S1): the commit point. A real suspend is counted
	 * for the PM trial only here, after every refusal above, so a refused
	 * one never invalidates the trial; one that fails later still counts.
	 */
	if (sys)
		WRITE_ONCE(a->pm_sys_suspends, a->pm_sys_suspends + 1);

	/* no svc call in flight from here on, every later one refused */
	mutex_lock(&a->svc_mutex);
	spin_lock_irqsave(&a->svc_lock, flags);
	if (a->svc_state == ABOX_SVC_RUNNING) {
		WRITE_ONCE(a->svc_state, ABOX_SVC_SUSPENDED);
		a->svc_why = "system suspend: DSP stopped, boots again at resume";
		running = true;
	}
	spin_unlock_irqrestore(&a->svc_lock, flags);
	if (!a->rpm_held) {
		/* the A2 bring-up never turned the SysMMU on: nothing inside pd-aud to stop */
		mutex_unlock(&a->svc_mutex);
		a2_pm_count(a, NULL, "suspended (ABOX never started in this boot)");
		return 0;
	}
	if (READ_ONCE(a->dsp_running)) {
		exynos9810_abox_a2_bound_begin(&a->pm_bound, "A5 service stop at system suspend",
					       A2_BOUND_STOP_MS);
		r = a2_stop(a, a->last_boot);
		exynos9810_abox_a2_bound_end(&a->pm_bound);
	}
	a2_irq_off(a);
	if (r == A2_STOP_UNCONFIRMED) {
		a2_svc_fail(a, "DSP stop at system suspend not confirmed");
		mutex_unlock(&a->svc_mutex);
		a2_pm_count(a, &a->pm.resume_failed, "DSP stop at suspend not confirmed: the boot ends");
		WRITE_ONCE(a2_quiet, false);
		/* the A2 rule: a DSP that may still run ends the boot (reset fallback) */
		a2_end_left_running(a);
		return -EIO;
	}
	mutex_unlock(&a->svc_mutex);
	a->pm_stopped = true;
	if (r == A2_STOP_OFF_DIRTY) {
		/* CPU off confirmed, the stop was not clean: not routine, never limited */
		a2_pm_count(a, &a->pm.stop_dirty, NULL);
		dev_warn(dev, "audio A5: system suspend: %s, DSP off confirmed but no SUSPEND ack or no WFI, ABOX IRQ off\n",
			 running ? "service suspended" : "service not running");
		return 0;
	}
	a2_dev_info(dev, "audio A5: system suspend: %s, DSP stopped (clean), ABOX IRQ off\n",
		    running ? "service suspended" : "service not running");
	return 0;
}

static int a2_pm_suspend_noirq(struct device *dev)
{
	struct abox_a2 *a = dev_get_drvdata(dev);
	const char *why = NULL;
	int ret;

	if (!a->svc_wanted || !a->pm_stopped || READ_ONCE(a->pd_lost) ||
	    READ_ONCE(a->mmu_hold))
		return 0;
	if (a->mmu_lost) {
		/* reported when it happened; nothing to gain from a power-off now */
		dev_dbg(dev, "audio A5: pd-aud stays on over this suspend (SysMMU not confirmed translating since an earlier pd-aud step)\n");
		a2_pm_count(a, &a->pm.pd_kept_on, NULL);
		return 0;
	}
	exynos9810_abox_a2_bound_begin(&a->pm_bound, "pd-aud off at suspend_noirq", A2_BOUND_PM_MS);
	ret = a2_pd_aud_down(a, a->last_boot, &why);
	if (ret == 1)
		a2_pd_aud_up(a, a->last_boot, true, &why);	/* at once (Sol R1 A2c H1) */
	exynos9810_abox_a2_bound_end(&a->pm_bound);
	if (READ_ONCE(a->pd_lost)) {
		a2_svc_fail(a, "pd-aud lost at system suspend");
		a2_pm_count(a, &a->pm.resume_failed, "pd-aud lost at suspend: the boot ends");
		WRITE_ONCE(a2_quiet, false);
		a2_end_left_running(a);
		return -EIO;
	}
	if (ret) {
		/* pd-aud on (or never off): the sleep goes on, the resume boot cycles it */
		a2_pm_count(a, &a->pm.pd_kept_on, NULL);
		dev_err(dev, "audio A5: pd-aud stays on over this suspend (%s, %d)\n",
			why ? why : "?", ret);
	}
	return 0;
}

static int a2_pm_resume_noirq(struct device *dev)
{
	struct abox_a2 *a = dev_get_drvdata(dev);
	const char *why = NULL;
	int ret;

	if (!a->svc_wanted || !a->pd_down)
		return 0;
	exynos9810_abox_a2_bound_begin(&a->pm_bound, "pd-aud on at resume_noirq", A2_BOUND_PM_MS);
	ret = a2_pd_aud_up(a, a->last_boot, false, &why);
	exynos9810_abox_a2_bound_end(&a->pm_bound);
	if (READ_ONCE(a->pd_lost)) {
		a2_svc_fail(a, "pd-aud lost at system resume");
		a2_pm_count(a, &a->pm.resume_failed, "pd-aud lost at resume: the boot ends");
		WRITE_ONCE(a2_quiet, false);
		/* now, before the AUD pinctrl restore touches the unpowered domain */
		a2_end_left_running(a);
	} else if (ret) {
		/* SysMMU not confirmed translating: no DSP start, the resume boot refuses */
		dev_err(dev, "audio A5: pd-aud on at resume, but %s (%d)\n", why ? why : "?", ret);
	}
	return 0;
}

/* the resume boot's CPU: the gate CPU (the ABOX IRQ affinity) if online */
static int a2_pm_cpu(void)
{
	unsigned int cpu = gate.cpu;

	if (!cpu_online(cpu))
		cpu = cpumask_any_but(cpu_online_mask, 0);
	return cpu < nr_cpu_ids ? cpu : WORK_CPU_UNBOUND;
}

static int a2_pm_resume(struct device *dev)
{
	struct abox_a2 *a = dev_get_drvdata(dev);
	unsigned long flags;
	bool boot = false;

	if (!a->svc_wanted)
		return 0;
	a->pm_stopped = false;
	spin_lock_irqsave(&a->svc_lock, flags);
	if (a->svc_state == ABOX_SVC_SUSPENDED) {
		WRITE_ONCE(a->svc_state, ABOX_SVC_PENDING);
		a->svc_why = "system resume: service boot pending";
		boot = true;
	}
	spin_unlock_irqrestore(&a->svc_lock, flags);
	/* freezable: runs once every device has resumed and the freezer thawed */
	if (boot)
		queue_work_on(a2_pm_cpu(), system_freezable_wq, &a->resume_work);
	else
		WRITE_ONCE(a2_quiet, false);
	return 0;
}

static void a2_resume_work_fn(struct work_struct *w)
{
	struct abox_a2 *a = container_of(w, struct abox_a2, resume_work);
	const char *why = NULL;
	bool left, fresh = a->pd_fresh;
	s64 ms;

	if (cpu_online(gate.cpu) && irq_set_affinity(a->irq, cpumask_of(gate.cpu)))
		dev_warn(a->dev, "ABOX GIC irq not moved back to CPU%u\n", gate.cpu);
	/* pinned and bounded as the bring-up (same lock audit, a2_work_fn()) */
	migrate_disable();
	exynos9810_abox_a2_bound_begin(&a->pm_bound, "A5 service boot after system resume",
				       A2_BOUND_RESUME_MS);
	left = a2_service_start(a, a->last_boot + 1);
	exynos9810_abox_a2_bound_end(&a->pm_bound);
	migrate_enable();
	ms = ktime_ms_delta(ktime_get(), a->pm_t0);
	if (exynos9810_abox_svc_state(a->dev, &why) == ABOX_SVC_RUNNING) {
		a2_pm_count(a, &a->pm.resumed, "resumed: service running");
		a2_dev_info(a->dev, "audio A5: ABOX service running again after system resume (boot %d, %lld ms since the suspend began, pd-aud %s)\n",
			    a->last_boot, ms, fresh ? "off over the sleep" :
			    "kept on over the sleep, A2c cycle before the boot");
	} else {
		a2_pm_count(a, &a->pm.resume_failed, "resume boot failed: audio quarantined");
		dev_err(a->dev, "audio A5: ABOX service not back after system resume (%s): audio-only quarantine (streams refused, the card cuts the codec), system suspend still allowed\n",
			why);
	}
	WRITE_ONCE(a2_quiet, false);
	if (left || READ_ONCE(a->pd_lost))
		a2_end_left_running(a);
}

/*
 * Opt-in trial (samsung,abox-a2-pm-test-ms in the ABOX node, trial DTB only):
 * one suspend/resume cycle of the audio stack through the same callbacks,
 * outside a system suspend, once the service runs: prepare, suspend,
 * suspend_noirq (pd-aud off), the A2c off time, resume_noirq (pd-aud on),
 * resume; then the resume boot, and (int10 r2, Sol R2-S2) the client's
 * readiness (register sync and replay done) for up to A2_PM_TEST_READY_MS:
 * PASS only with PCM usable again. Result: "audio selftest PM:" and the
 * audio_pm attribute.
 *
 * int10 r3 (Sol R3-S1): pm_test_work is on the freezable workqueue, whose
 * in-flight items the freezer waits for (20 s, then the suspend aborts).
 * So the trial is a sequence of short invocations, re-armed every
 * A2_PMT_*_POLL_MS with a persistent deadline, never a sleep longer than
 * the A2c off time inside one item: WAIT_RUNNING (the service before the
 * cycle), the cycle itself (one invocation: the same bounded steps as a
 * system suspend, normally well under a second), WAIT_BOOT (the resume
 * boot, A2_PM_TEST_BOOT_MS), WAIT_READY (the client, A2_PM_TEST_READY_MS).
 * Between two invocations the item is only a timer, which does not hold
 * the freezer. A real system suspend in between (pm_sys_suspends moved, r4: at its commit point:
 * the PM core ran the ABOX .suspend) changes the state the trial measures:
 * the trial ends as "INVALID ... real suspend intervened", neither PASS
 * nor FAIL. A real suspend that the ABOX refused or never reached changes
 * nothing and does not invalidate it.
 */
/* integration-11: one timed trial at a time (crownlte-trial.h) */
static const char a2_pm_trial_who[] = "audio PM";

/* the trial is over: give the token back (no-op if it never had it) */
static void a2_pm_test_end(struct abox_a2 *a)
{
	a->pm_test_phase = A2_PMT_DONE;
	crownlte_trial_release(a2_pm_trial_who);
}

static void a2_pm_test_report(struct abox_a2 *a, const char *fail, const char *why)
{
	snprintf(a->pm_test_result, sizeof(a->pm_test_result),
		 "%s cycle_ms=%lld state=%s client_ready_ms=%lld client=%d pd_off=%s stop=%s ipc_fail_delta=%d suspends=%u resumed=%u%s%s",
		 fail ? "FAIL" : "PASS", ktime_ms_delta(ktime_get(), a->pm_test_t0), why,
		 a->pm_test_phase == A2_PMT_WAIT_READY ?
		 ktime_ms_delta(ktime_get(), a->pm_test_t1) : -1LL,
		 a->pm_test_client, a->pm_test_off ? "confirmed" : "NOT-confirmed",
		 a->pm.stop_dirty != a->pm_test_dirty0 ? "dirty" : "clean",
		 atomic_read(&a->svc_ipc_fail) - a->pm_test_ipcf0, a->pm.suspends, a->pm.resumed,
		 fail ? " fails: " : "", fail ? fail : "");
	a2_pm_test_end(a);
	if (fail)
		pr_err("audio selftest PM: %s\n", a->pm_test_result);
	else
		pr_info("audio selftest PM: %s\n", a->pm_test_result);
}

/* true (and the trial ended) if a real system suspend ran the ABOX .suspend */
static bool a2_pm_test_invalidated(struct abox_a2 *a)
{
	if (READ_ONCE(a->pm_sys_suspends) == a->pm_test_sys0)
		return false;
	snprintf(a->pm_test_result, sizeof(a->pm_test_result),
		 "INVALID trial invalidated: real suspend intervened (%u system suspend(s) during the cycle, phase %d after %lld ms): no verdict",
		 READ_ONCE(a->pm_sys_suspends) - a->pm_test_sys0, a->pm_test_phase,
		 ktime_ms_delta(ktime_get(), a->pm_test_t0));
	a2_pm_test_end(a);
	pr_warn("audio selftest PM: %s\n", a->pm_test_result);
	return true;
}

static void a2_pm_test_rearm(struct abox_a2 *a, unsigned int ms)
{
	queue_delayed_work(system_freezable_wq, &a->pm_test_work, msecs_to_jiffies(ms));
}

/* the cycle itself, one invocation: 0 = resumed, the resume boot queued */
static int a2_pm_test_cycle(struct abox_a2 *a)
{
	int ret;

	a->pm_test_fails0 = a->pm.resume_failed;
	a->pm_test_dirty0 = a->pm.stop_dirty;
	a->pm_test_ipcf0 = atomic_read(&a->svc_ipc_fail);
	a->pm_test_sys0 = READ_ONCE(a->pm_sys_suspends);
	a->pm_test_client = 0;
	a->pm_test_t0 = ktime_get();
	pr_info("audio selftest PM: one audio suspend/resume cycle (service running, %u cycles so far)\n",
		a->pm.suspends);
	ret = a2_pm_check(a, true);
	if (ret) {
		snprintf(a->pm_test_result, sizeof(a->pm_test_result),
			 "SKIP suspend refused at prepare (%d): %s", ret, a->pm_last);
		a2_pm_test_end(a);
		pr_warn("audio selftest PM: %s\n", a->pm_test_result);
		return ret;
	}
	ret = a2_pm_suspend(a->dev, false);
	if (ret) {
		snprintf(a->pm_test_result, sizeof(a->pm_test_result),
			 "FAIL suspend (%d): %s", ret, a->pm_last);
		a2_pm_test_end(a);
		pr_err("audio selftest PM: %s\n", a->pm_test_result);
		return ret;
	}
	a2_pm_suspend_noirq(a->dev);
	a->pm_test_off = a->pd_down;
	pr_info("audio selftest PM: suspended: DSP %s, pd-aud %s, pd-aud power %s\n",
		READ_ONCE(a->dsp_running) ? "RUNNING" : "off",
		a->pm_test_off ? "off (confirmed)" : "on",
		READ_ONCE(a->pd_lost) ? "LOST" : "proven");
	if (a->pm_test_off)
		msleep(A2_PD_AUD_OFF_MS);	/* the A2c off time: 10 ms */
	a2_pm_resume_noirq(a->dev);
	a2_pm_resume(a->dev);		/* queues the resume boot (freezable) */
	return 0;
}

static void a2_pm_test_fn(struct work_struct *w)
{
	struct abox_a2 *a = container_of(to_delayed_work(w), struct abox_a2, pm_test_work);
	struct abox_svc_client *c;
	const char *why = NULL, *fail = NULL;
	enum abox_svc_state st;

	switch (a->pm_test_phase) {
	case A2_PMT_WAIT_RUNNING:
		st = exynos9810_abox_svc_state(a->dev, &why);
		if (st == ABOX_SVC_PENDING &&
		    ktime_to_ms(ktime_get_boottime()) < (s64)a->pm_test_ms + A2_PM_TEST_WAIT_MS) {
			a2_pm_test_rearm(a, A2_PM_TEST_POLL_MS);
			return;
		}
		if (st != ABOX_SVC_RUNNING) {
			snprintf(a->pm_test_result, sizeof(a->pm_test_result),
				 "FAIL service not running before the cycle (state %d: %s)", st, why);
			a2_pm_test_end(a);
			pr_err("audio selftest PM: %s\n", a->pm_test_result);
			return;
		}
		/* integration-11: not while another timed trial runs; tried again */
		if (!crownlte_trial_claim(a2_pm_trial_who)) {
			if (!a->pm_test_waits++)
				pr_info("audio selftest PM: waits for the %s trial to end\n",
					crownlte_trial_holder() ?: "other");
			a2_pm_test_rearm(a, A2_PM_TEST_POLL_MS);
			return;
		}
		if (a2_pm_test_cycle(a))
			return;
		a->pm_test_phase = A2_PMT_WAIT_BOOT;
		a->pm_test_t1 = ktime_get();
		a2_pm_test_rearm(a, A2_PM_TEST_READY_POLL_MS);
		return;

	case A2_PMT_WAIT_BOOT:
		if (a2_pm_test_invalidated(a))
			return;
		if (work_pending(&a->resume_work) || work_busy(&a->resume_work)) {
			if (ktime_ms_delta(ktime_get(), a->pm_test_t1) < A2_PM_TEST_BOOT_MS) {
				a2_pm_test_rearm(a, A2_PM_TEST_READY_POLL_MS);
				return;
			}
			a2_pm_test_report(a, "resume boot not finished within its bound", "pending");
			return;
		}
		st = exynos9810_abox_svc_state(a->dev, &why);
		if (st != ABOX_SVC_RUNNING)
			fail = "service not running after the resume boot";
		else if (a->pm.resume_failed != a->pm_test_fails0)
			fail = "resume failure counted";
		else if (READ_ONCE(a->pd_lost) || READ_ONCE(a->mmu_hold))
			fail = "pd-aud lost or SysMMU hold";
		else if (!a->pm_test_off)
			fail = "pd-aud off not confirmed";
		if (fail) {
			a2_pm_test_report(a, fail, why);
			return;
		}
		/*
		 * int10 r2 (Sol R2-S2): RUNNING is only the DSP; PCM is usable
		 * once the client synced and replayed after started() (its own
		 * work, which may be pending or backing off). Wait for that.
		 */
		a->pm_test_phase = A2_PMT_WAIT_READY;
		a->pm_test_t1 = ktime_get();
		fallthrough;

	case A2_PMT_WAIT_READY:
		if (a2_pm_test_invalidated(a))
			return;
		st = exynos9810_abox_svc_state(a->dev, &why);
		c = a2_pm_ready_client(a);
		if (!c) {
			a2_pm_test_report(a, "no ASoC client (or no readiness callback) attached", why);
			return;
		}
		a->pm_test_client = c->ready(c);
		if (a->pm_test_client == 1) {
			a2_pm_test_report(a, NULL, why);
			return;
		}
		if (a->pm_test_client == -ESHUTDOWN) {
			a2_pm_test_report(a, "client failed or audio quarantined after the resume", why);
			return;
		}
		if (ktime_ms_delta(ktime_get(), a->pm_test_t1) >= A2_PM_TEST_READY_MS) {
			a2_pm_test_report(a, a->pm_test_client ?
					  "client not usable: register sync / replay failing" :
					  "client not usable: register sync / replay still pending", why);
			return;
		}
		a2_pm_test_rearm(a, A2_PM_TEST_READY_POLL_MS);
		return;

	default:
		return;
	}
}

static ssize_t audio_pm_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct abox_a2 *a = dev_get_drvdata(dev);
	unsigned long flags;
	unsigned int s, r, rb, rs, sd, pk, rf;
	const char *last;

	spin_lock_irqsave(&a->pm_lock, flags);
	s = a->pm.suspends;
	r = a->pm.resumed;
	rb = a->pm.refused_busy;
	rs = a->pm.refused_state;
	sd = a->pm.stop_dirty;
	pk = a->pm.pd_kept_on;
	rf = a->pm.resume_failed;
	last = a->pm_last;
	spin_unlock_irqrestore(&a->pm_lock, flags);
	return sysfs_emit(buf, "suspends=%u resumed=%u refused_busy=%u refused_state=%u stop_dirty=%u pd_kept_on=%u failed=%u pd_cycles=%u last=%s trial=%s\n",
			  s, r, rb, rs, sd, pk, rf, a->pd_cycles, last ? last : "-",
			  a->pm_test_result[0] ? a->pm_test_result :
			  (a->pm_test_ms ? "pending" : "off"));
}
static DEVICE_ATTR_RO(audio_pm);

static struct attribute *a2_attrs[] = {
	&dev_attr_calliope_version.attr,
	&dev_attr_a2_result.attr,
	&dev_attr_a5_service.attr,
	&dev_attr_audio_pm.attr,
	NULL
};
ATTRIBUTE_GROUPS(a2);

/*
 * Device shutdown (restart(2) or power off). The DSP can only still run if
 * the test left it running, and a2_end_left_running() is then already
 * ending the boot. Power the ABOX CPU off as a2_stop() does and confirm
 * it, but give nothing back either way: the SysMMU keeps translating with
 * A2's domain (the runtime-PM reference is never dropped, the SysMMU
 * driver has no shutdown hook) and the buffers stay allocated until the
 * reset or power off that follows. An unconfirmed stop also keeps the
 * DRAM request.
 */
static void a2_abox_shutdown(struct platform_device *pdev)
{
	struct abox_a2 *a = platform_get_drvdata(pdev);
	u32 st = 0;

	bool svc;

	if (!a)
		return;
	WRITE_ONCE(a->aborting, true);
	cancel_delayed_work_sync(&a->work);
	/* int10 r1: the PM trial and a resume boot finish first (both bounded) */
	cancel_delayed_work_sync(&a->pm_test_work);
	cancel_work_sync(&a->resume_work);
	/* A5: no client access from here on (waits for an IPC in flight) */
	mutex_lock(&a->svc_mutex);
	svc = READ_ONCE(a->svc_state) == ABOX_SVC_RUNNING;
	a2_svc_fail(a, "shutdown");
	mutex_unlock(&a->svc_mutex);
	if (!READ_ONCE(a->dsp_running))
		return;
	if (a2_bus_suspect(a)) {
		dev_emerg(&pdev->dev, "audio A2: %s at shutdown: ABOX CPU power not touched, containment kept until the reset\n",
			  a2_bus_suspect(a));
		return;
	}
	if (svc) {
		enum a2_stop_result r;

		/* the A5 service DSP: the full A2 stop (SUSPEND, WFI, CPU off) */
		exynos9810_abox_a2_bound_begin(&a->stop_bound, "A5 service stop at shutdown",
					       A2_BOUND_STOP_MS);
		r = a2_stop(a, 0);
		exynos9810_abox_a2_bound_end(&a->stop_bound);
		if (r == A2_STOP_UNCONFIRMED)
			dev_emerg(&pdev->dev, "audio A5: ABOX CPU not confirmed off at shutdown: DRAM request and SysMMU translation kept until the reset\n");
		else
			dev_info(&pdev->dev, "audio A5: ABOX service DSP stopped at shutdown; SysMMU translation kept until the reset\n");
		return;
	}
	if (a2_cpu_off(a, "shutdown", &st))
		dev_emerg(&pdev->dev, "audio A2: ABOX CPU still on at shutdown (STATUS=%#x): DRAM request and SysMMU translation kept until the reset\n",
			  st);
	else
		dev_info(&pdev->dev, "audio A2: ABOX CPU off at shutdown (STATUS=%#x); SysMMU translation kept until the reset\n",
			 st);
}

/* int10 r3/r4: the PM core's .suspend (a real system suspend), counted at its commit */
static int a2_pm_sys_suspend(struct device *dev)
{
	return a2_pm_suspend(dev, true);
}

static const struct dev_pm_ops a2_abox_pm = {
	.prepare = a2_pm_prepare,
	SYSTEM_SLEEP_PM_OPS(a2_pm_sys_suspend, a2_pm_resume)
	NOIRQ_SYSTEM_SLEEP_PM_OPS(a2_pm_suspend_noirq, a2_pm_resume_noirq)
};

static const struct of_device_id a2_gate_match[] = {
	{ .compatible = "samsung,exynos9810-abox-a2" },
	{ }
};

static struct platform_driver a2_gate_driver = {
	.driver = {
		.name = "exynos9810-abox-a2",
		.of_match_table = a2_gate_match,
		.suppress_bind_attrs = true,
	},
	.probe = a2_gate_probe,
};

static const struct of_device_id a2_abox_match[] = {
	{ .compatible = "samsung,exynos9810-abox-boot" },
	{ }
};

static struct platform_driver a2_abox_driver = {
	.driver = {
		.name = "exynos9810-abox-boot",
		.of_match_table = a2_abox_match,
		.suppress_bind_attrs = true,
		.dev_groups = a2_groups,
		.pm = pm_sleep_ptr(&a2_abox_pm),
	},
	.probe = a2_abox_probe,
	.shutdown = a2_abox_shutdown,
	.driver_managed_dma = true,	/* own unmanaged IOMMU domain */
};

static int __init a2_init(void)
{
	int ret = platform_driver_register(&a2_gate_driver);

	if (ret)
		return ret;
	return platform_driver_register(&a2_abox_driver);
}
device_initcall(a2_init);
