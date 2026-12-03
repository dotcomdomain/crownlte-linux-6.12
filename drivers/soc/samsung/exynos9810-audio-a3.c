// SPDX-License-Identifier: GPL-2.0
/*
 * Exynos9810 (crownlte) audio stage A3: the Cirrus CS47L93 codec comes up
 * through the mainline madera MFD core on SPI USI01, with its DCVDD rail
 * (S2MPS18 LDO34) switched only through the sealed ACPM exact-rail policy
 * (owner gate G1). See Documentation/crownlte/audio-a3.md.
 *
 * Two platform drivers:
 *
 *  "samsung,exynos9810-codec-dcvdd": the regulator "vdd_codec_1p2" that
 *  the codec node names as DCVDD-supply and CPVDD2-supply. 4.9 had the
 *  full S2MPS18 regulator driver; 6.12 has no PMIC regulator driver and
 *  the ACPM transport refuses PMIC writes. This regulator has exactly two
 *  operations that write: enable = FUNC_UPDATE(type 1, 0x6b, 0xc0, mask
 *  0xc0) and disable = the same with value 0x00, as 4.9 s2m_enable() /
 *  s2m_disable_regmap() for LDO34 (opmode 0xc0, no initial mode). The
 *  transport (acpm_mfd.c, samsung,codec-rail-update) checks vsel 0x28
 *  (1.2 V) and the mode before every request, LDO33 = 0xec before every
 *  "on", rate-limits "on" requests with a backoff (never a per-boot
 *  limit, integration-8), and reads the register back afterwards. The voltage is fixed (no set_voltage,
 *  the vsel field is never sent). The probe waits for the audio A2 gate
 *  (watchdog deadline armed) and for the sealed policy, then reads 0x6a
 *  and 0x6b and registers only if they hold the 4.9 values. Without this
 *  regulator the madera probe defers and the codec stays in reset.
 *  Shutdown turns the rail off if it reads on.
 *
 *  "samsung,exynos9810-audio-a3": a one-shot self-test at
 *  samsung,audio-a3-selftest-ms (a DT opt-in: without the property the
 *  driver stays idle, integration-8). The madera core probe at boot already
 *  powered the codec (LDO34 on #1), released reset, read the ID, applied
 *  the CS47L92/93 register patch and the 32 kHz clock setup, then runtime
 *  suspended it (DCVDD off, LDO34 off). The self-test checks the A2 guard,
 *  reads L33/L34 (codec off), resumes the codec through runtime PM (the
 *  madera resume: reset, LDO34 on, release, boot wait, register cache
 *  sync), reads the ID, revision and the enable bits of every output,
 *  input, clock, FLL, tone generator, charge pump and mic bias straight
 *  from the hardware (cache bypass, reads only), lets the codec suspend
 *  again and checks that LDO34 reads off. It writes nothing itself.
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/mfd/madera/core.h>
#include <linux/mfd/madera/registers.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/atomic.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/reboot.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/of_regulator.h>
#include <linux/spi/spi.h>
#include <linux/workqueue.h>

#include <soc/samsung/acpm_mfd.h>
#include <soc/samsung/crownlte-wdt.h>
#include <soc/samsung/exynos9810-abox-a2.h>
#include <soc/samsung/exynos9810-audio-a3.h>
#include <soc/samsung/exynos9810-diagnostic-restart.h>

#define A3 "audio selftest A3: "

#define A3_START_MIN_MS		20000
#define A3_START_MAX_MS		300000
#define A3_SUSPEND_WAIT_MS	2000
#define CS47L92_SILICON_ID	0x6371	/* CS42L92/CS47L92/CS47L93 (madera-core.c) */
#define A3_DCVDD_UV		1200000
#define A3_DCVDD_OFF_ON_US	20000	/* 4.9 madera_dcvdd_notify(): 20 ms after off */

/* ---- DCVDD (S2MPS18 LDO34) regulator ------------------------------------ */

static int a3_pmic_read(u8 reg, u8 *val)
{
	return exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, reg, val);
}

/* r2 (Sol R1-S1): the transport's outcome, not just the errno */
static int a3_dcvdd_update(u8 value, enum acpm_mfd_rail_outcome *o)
{
	return exynos_acpm_mfd_rail_update(ACPM_MFD_TYPE_PMIC, ACPM_MFD_CODEC_L34_REG,
					   value, ACPM_MFD_CODEC_RAIL_MASK, o);
}

/*
 * The guarded end of the trial when LDO34 off is not confirmed: the CL0
 * watchdog final stop (the SoC resets within the watchdog timeout), else
 * the diagnostic emergency restart from a work item (no locks of the
 * regulator/madera caller held there, no device shutdown), else an orderly
 * reboot. As a2_end_left_running(). Once per boot.
 */
static const char a3_fail_why[] = "audio A3: codec DCVDD (LDO34) off not confirmed";
static atomic_t a3_failing = ATOMIC_INIT(0);
static const char *a3_end_why = a3_fail_why;	/* set before the work is queued */

static void a3_fail_work_fn(struct work_struct *w)
{
	int ret = exynos9810_diagnostic_emergency_restart(READ_ONCE(a3_end_why));

	pr_emerg(A3 "diagnostic emergency restart refused (%d): orderly reboot\n", ret);
	orderly_reboot();
}
static DECLARE_WORK(a3_fail_work, a3_fail_work_fn);

/* the end of the boot, once; the caller has logged why */
static void a3_end(const char *why)
{
	int ret;

	if (atomic_xchg(&a3_failing, 1))
		return;
	WRITE_ONCE(a3_end_why, why);
	ret = s3c2410wdt_crownlte_stop_petting(why);
	if (ret >= 0)
		return;
	pr_emerg(A3 "CL0 watchdog final stop not possible (%d): diagnostic emergency restart\n",
		 ret);
	queue_work(system_unbound_wq, &a3_fail_work);
}

static void a3_fail_trial(void)
{
	if (atomic_read(&a3_failing))
		return;
	pr_emerg(A3 "%s: further LDO34 on refused by the transport; ending this boot via the watchdog\n",
		 a3_fail_why);
	a3_end(a3_fail_why);
}

/* audio A4a: a tone whose silence cannot be confirmed ends the boot */
void exynos9810_audio_a3_end_trial(const char *why)
{
	if (atomic_read(&a3_failing))
		return;
	pr_emerg(A3 "%s: ending this boot via the watchdog\n", why);
	a3_end(why);
}

static const char * const a3_outcome_names[] = {
	[ACPM_MFD_RAIL_OK] = "ok",
	[ACPM_MFD_RAIL_BACKOFF] = "on-request backoff, nothing sent",
	[ACPM_MFD_RAIL_REFUSED] = "refused by the policy, nothing sent",
	[ACPM_MFD_RAIL_FAILED] = "failed, rail confirmed off by the transport",
	[ACPM_MFD_RAIL_UNSAFE] = "off NOT confirmed",
};

/*
 * Every LDO34 request result (r2, Sol R1-S1). a3_dcvdd_decide()
 * (acpm_mfd_rail.h, host-tested) looks at the unsafe latch first, then at
 * the transport's outcome; the errno alone never decides. -EBUSY from the
 * ACPM channel (also on an "on" whose off recovery failed) is therefore
 * never mistaken for the backoff, and an unconfirmed off always reaches
 * the final stop.
 */
static int a3_dcvdd_result(struct regulator_dev *rdev, bool on, int ret,
			   enum acpm_mfd_rail_outcome o)
{
	bool unsafe = exynos_acpm_mfd_codec_rail_unsafe();
	bool fail_trial;
	int err = a3_dcvdd_decide(on, ret, o, unsafe, &fail_trial);
	const char *what = (unsigned int)o < ARRAY_SIZE(a3_outcome_names) ?
			   a3_outcome_names[o] : "?";

	if (fail_trial) {
		dev_emerg(rdev_get_dev(rdev), "LDO34 %s: %d (%s), unsafe latch %d: off is not confirmed\n",
			  on ? "on" : "off", ret, what, unsafe);
		a3_fail_trial();
	} else if (o == ACPM_MFD_RAIL_BACKOFF) {
		dev_err_ratelimited(rdev_get_dev(rdev), "LDO34 on: %s\n", what);
	} else if (err) {
		/*
		 * Daily driver: a failed "on" (rail confirmed off) returns
		 * -EAGAIN, so runtime PM keeps the codec suspended without
		 * latching runtime_error and the next use retries through the
		 * rate limit; a refusal keeps the policy's error.
		 */
		dev_err(rdev_get_dev(rdev), "LDO34 %s failed: %d (%s), returning %d\n",
			on ? "on" : "off", ret, what, err);
	}
	return err;
}

static int a3_dcvdd_enable(struct regulator_dev *rdev)
{
	enum acpm_mfd_rail_outcome o;
	int ret = a3_dcvdd_update(ACPM_MFD_CODEC_L34_ON, &o);

	return a3_dcvdd_result(rdev, true, ret, o);
}

static int a3_dcvdd_disable(struct regulator_dev *rdev)
{
	enum acpm_mfd_rail_outcome o;
	int ret = a3_dcvdd_update(ACPM_MFD_CODEC_RAIL_OFF, &o);

	return a3_dcvdd_result(rdev, false, ret, o);
}

static int a3_dcvdd_is_enabled(struct regulator_dev *rdev)
{
	u8 v;
	int ret = a3_pmic_read(ACPM_MFD_CODEC_L34_REG, &v);

	if (ret)
		return ret;
	return !!(v & ACPM_MFD_CODEC_RAIL_MASK);
}

/*
 * audio A4a emergency cut: no later "on" (the transport refuses with
 * -ESHUTDOWN), then the transport's bounded, verified off, as the DCVDD
 * shutdown does. madera is not told; the caller ends the boot.
 */
int exynos9810_audio_a3_codec_force_off(void)
{
	enum acpm_mfd_rail_outcome o;
	int ret;

	exynos_acpm_mfd_codec_rail_close();
	ret = a3_dcvdd_update(ACPM_MFD_CODEC_RAIL_OFF, &o);
	/*
	 * integration-10: an off the transport could not confirm is the
	 * unsafe latch (ACPM_MFD_RAIL_UNSAFE); only then must the caller end
	 * the boot. 0 = off confirmed.
	 */
	if (!ret && o == ACPM_MFD_RAIL_OK)
		return 0;
	return ret ? ret : -EIO;
}

static const struct regulator_ops a3_dcvdd_ops = {
	.enable		= a3_dcvdd_enable,
	.disable	= a3_dcvdd_disable,
	.is_enabled	= a3_dcvdd_is_enabled,
};

static const struct regulator_desc a3_dcvdd_desc = {
	.name		= "vdd_codec_1p2",
	.ops		= &a3_dcvdd_ops,
	.type		= REGULATOR_VOLTAGE,
	.owner		= THIS_MODULE,
	.n_voltages	= 1,
	.fixed_uV	= A3_DCVDD_UV,
	.off_on_delay	= A3_DCVDD_OFF_ON_US,
};

static bool a3_l34_mode_ok(u8 v)
{
	u8 mode = v & ACPM_MFD_CODEC_RAIL_MASK;

	return (v & ACPM_MFD_CODEC_VSEL_MASK) == ACPM_MFD_CODEC_L34_VSEL &&
	       (mode == ACPM_MFD_CODEC_RAIL_OFF || mode == ACPM_MFD_CODEC_L34_ON);
}

static int a3_dcvdd_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct regulator_config config = { };
	struct regulator_dev *rdev;
	u8 l33 = 0, l34 = 0;
	int ret;

	/* the A2 gate armed the CL0 watchdog deadline (bounds the trial) */
	ret = exynos9810_abox_a2_guard(dev);
	if (ret == -EPROBE_DEFER)
		return ret;
	if (ret)
		return dev_err_probe(dev, ret, "DCVDD held back by the audio A2 guard: codec stays in reset\n");

	ret = exynos_acpm_mfd_codec_rail_policy();
	if (ret == -EAGAIN)
		return dev_err_probe(dev, -EPROBE_DEFER, "waiting for the sealed ACPM write policy\n");
	if (ret != 1)
		return dev_err_probe(dev, -EPERM,
				     "ACPM policy refuses LDO34 (no samsung,codec-rail-update, %d): codec stays in reset\n",
				     ret);

	ret = a3_pmic_read(ACPM_MFD_CODEC_L33_REG, &l33);
	if (!ret)
		ret = a3_pmic_read(ACPM_MFD_CODEC_L34_REG, &l34);
	if (ret)
		return dev_err_probe(dev, ret, "L33/L34 read over ACPM failed\n");
	dev_info(dev, "codec rails at probe: L33CTRL 0x6a=%#04x (%s) L34CTRL 0x6b=%#04x (%s)\n",
		 l33, l33 == ACPM_MFD_CODEC_L33_ON ? "1.8 V on" : "NOT 1.8 V on",
		 l34, !a3_l34_mode_ok(l34) ? "UNEXPECTED" :
		 (l34 & ACPM_MFD_CODEC_RAIL_MASK) ? "1.2 V on" : "1.2 V off");
	if (l33 != ACPM_MFD_CODEC_L33_ON || !a3_l34_mode_ok(l34))
		return dev_err_probe(dev, -EPERM,
				     "codec rails not in the 4.9 state: DCVDD not registered, codec stays in reset\n");

	config.dev = dev;
	config.of_node = dev->of_node;
	config.init_data = of_get_regulator_init_data(dev, dev->of_node, &a3_dcvdd_desc);
	if (!config.init_data)
		return dev_err_probe(dev, -EINVAL, "regulator constraints missing in DT\n");
	if (config.init_data->constraints.min_uV != A3_DCVDD_UV ||
	    config.init_data->constraints.max_uV != A3_DCVDD_UV ||
	    config.init_data->constraints.always_on ||
	    config.init_data->constraints.boot_on)
		return dev_err_probe(dev, -EINVAL,
				     "DT constraints must be exactly 1.2 V, not always-on, not boot-on\n");

	rdev = devm_regulator_register(dev, &a3_dcvdd_desc, &config);
	if (IS_ERR(rdev))
		return dev_err_probe(dev, PTR_ERR(rdev), "regulator register failed\n");
	platform_set_drvdata(pdev, rdev);
	dev_info(dev, "codec DCVDD vdd_codec_1p2 (S2MPS18 LDO34, fixed 1.2 V) registered: only update(0x6b, 0xc0/0x00, mask 0xc0) through the ACPM exact-rail policy, on requests at most %u per %u s then backoff\n",
		 ACPM_MFD_CODEC_ON_BURST, ACPM_MFD_CODEC_ON_WINDOW_MS / 1000);
	return 0;
}

static void a3_dcvdd_shutdown(struct platform_device *pdev)
{
	enum acpm_mfd_rail_outcome o;
	int ret;

	if (!platform_get_drvdata(pdev))
		return;	/* never registered: LDO34 never switched */
	/*
	 * Terminal (Sol R3 A3): close the rail first, so no later "on" (e.g.
	 * the A3 self-test resuming the codec during the reboot) can undo the
	 * final off; the A3 driver's own .shutdown also drains its work, in
	 * whichever order the two devices shut down. Then always the
	 * transport's bounded, verified off: it reads first (no write if 0x6b
	 * already reads 0x28), retries read failures and logs an unconfirmed
	 * off. The reboot is already under way.
	 */
	exynos_acpm_mfd_codec_rail_close();
	ret = a3_dcvdd_update(ACPM_MFD_CODEC_RAIL_OFF, &o);
	if (ret)
		dev_emerg(&pdev->dev, "shutdown: codec DCVDD (LDO34) off NOT confirmed (%d)\n", ret);
	else
		dev_info(&pdev->dev, "shutdown: codec DCVDD (LDO34) off confirmed\n");
}

static const struct of_device_id a3_dcvdd_match[] = {
	{ .compatible = "samsung,exynos9810-codec-dcvdd" },
	{ }
};

static struct platform_driver a3_dcvdd_driver = {
	.driver = {
		.name = "exynos9810-codec-dcvdd",
		.of_match_table = a3_dcvdd_match,
		.suppress_bind_attrs = true,
	},
	.probe = a3_dcvdd_probe,
	.shutdown = a3_dcvdd_shutdown,
};

/* ---- the A3 self-test ---------------------------------------------------- */

/*
 * Read-only after the resume; every enable bit of a path that can make sound.
 * Also the before/after check of every audio A4a tone.
 */
const struct exynos9810_audio_a3_reg exynos9810_audio_a3_off_regs[] = {
	{ MADERA_TONE_GENERATOR_1,  MADERA_TONE1_ENA | MADERA_TONE2_ENA, "TONE_GEN_1" },
	{ MADERA_SYSTEM_CLOCK_1,    MADERA_SYSCLK_ENA, "SYSCLK_1" },
	{ MADERA_ASYNC_CLOCK_1,     MADERA_ASYNC_CLK_ENA, "ASYNCCLK_1" },
	{ MADERA_DSP_CLOCK_1,       MADERA_DSP_CLK_ENA, "DSPCLK_1" },
	{ MADERA_OUTPUT_SYSTEM_CLOCK, MADERA_OPCLK_ENA, "OUTPUT_SYSCLK" },
	{ MADERA_FLL1_CONTROL_1,    MADERA_FLL1_ENA, "FLL1_CTRL_1" },
	{ MADERA_FLL2_CONTROL_1,    MADERA_FLL1_ENA, "FLL2_CTRL_1" },	/* same bit 0 */
	{ MADERA_MIC_CHARGE_PUMP_1, MADERA_CPMIC_ENA, "MIC_CP_1" },
	{ MADERA_MIC_BIAS_CTRL_1,   MADERA_MICB1_ENA, "MICB_CTRL_1" },
	{ MADERA_MIC_BIAS_CTRL_2,   MADERA_MICB1_ENA, "MICB_CTRL_2" },
	{ MADERA_MIC_BIAS_CTRL_5,   0x1111, "MICB_CTRL_5" },	/* MICB1A..D_ENA */
	{ MADERA_MIC_BIAS_CTRL_5 + 2, 0x1111, "MICB_CTRL_6" },	/* MICB2A..D_ENA */
	{ MADERA_INPUT_ENABLES,     0xffff, "INPUT_EN" },
	{ MADERA_OUTPUT_ENABLES_1,  0xffff, "OUTPUT_EN_1" },
	{ MADERA_AIF1_TX_ENABLES,   0xffff, "AIF1_TX_EN" },
	{ MADERA_AIF1_RX_ENABLES,   0xffff, "AIF1_RX_EN" },
};
const unsigned int exynos9810_audio_a3_nr_off_regs = ARRAY_SIZE(exynos9810_audio_a3_off_regs);

static bool a3_pass;	/* set once by a PASS, never cleared */
static int a3_perm;	/* int10 r1: a permanent failure (-errno), never cleared */

bool exynos9810_audio_a3_passed(void)
{
	return smp_load_acquire(&a3_pass);
}

int exynos9810_audio_a3_status(void)
{
	int perm = READ_ONCE(a3_perm);

	if (smp_load_acquire(&a3_pass))
		return 1;
	return perm ? perm : 0;
}

/*
 * int10 r1 (Sol R1-S2): a recoverable failure (nothing about the codec or
 * the rail is wrong, it just did not work this time: codec not probed yet,
 * an ACPM/SPI read, the resume, BOOT_DONE, the codec still on before or
 * after) is retried with a backoff of 5 s doubling to 5 min, never given
 * up (owner rule), and only once the codec is confirmed back off (runtime
 * suspended, LDO34 reading off, no unsafe latch); otherwise the next
 * attempt itself refuses at "codec-not-off-before" and backs off again.
 * Permanent: the A2 guard refusal, a policy refusal of the rail (-EPERM,
 * -ESHUTDOWN), a different codec (id, rev-changed), an output enabled
 * (enable-bits-set), an unconfirmed rail (its own final stop).
 */
#define A3_RETRY_MS		5000
#define A3_RETRY_MAX_MS		300000
#define A3_LOUD_TRIES		3	/* the register dump of later attempts at debug level */

struct a3 {
	struct device *dev;
	struct device_node *codec_np;
	u32 start_ms;
	struct delayed_work work;
	struct mutex lock;		/* result */
	char result[320];
	unsigned int tries;		/* attempts so far (the work only) */
};

static unsigned long a3_backoff_ms(unsigned int tries)
{
	unsigned long ms = A3_RETRY_MS;

	while (--tries && ms < A3_RETRY_MAX_MS)
		ms <<= 1;
	return min_t(unsigned long, ms, A3_RETRY_MAX_MS);
}

/* permanent (refusal, wrong codec, output on, rail unconfirmed) or worth a retry */
static bool a3_fail_permanent(const char *fail, int guard_ret, int resume_ret)
{
	static const char * const perm[] = {
		"id", "rev-changed", "enable-bits-set", "rail-unconfirmed",
	};
	unsigned int i;

	if (!strcmp(fail, "guard"))
		return guard_ret != -EPROBE_DEFER;
	if (!strcmp(fail, "resume"))
		return resume_ret == -EPERM || resume_ret == -ESHUTDOWN || resume_ret == -EINVAL;
	for (i = 0; i < ARRAY_SIZE(perm); i++)
		if (!strcmp(fail, perm[i]))
			return true;
	return false;
}

static int a3_read_hw(struct madera *m, unsigned int reg, unsigned int *val)
{
	int ret;

	regcache_cache_bypass(m->regmap, true);
	ret = regmap_read(m->regmap, reg, val);
	regcache_cache_bypass(m->regmap, false);
	return ret;
}

static u64 a3_boot_ms(void)
{
	return div_u64(ktime_get_boottime_ns(), NSEC_PER_MSEC);
}

static void a3_set_result(struct a3 *a, const char *s)
{
	mutex_lock(&a->lock);
	strscpy(a->result, s, sizeof(a->result));
	mutex_unlock(&a->lock);
}

/* Bound madera SPI device for @np, with a reference, or NULL. */
static struct device *a3_find_codec(struct device_node *np)
{
	return bus_find_device_by_of_node(&spi_bus_type, np);
}

static void a3_work_fn(struct work_struct *w)
{
	struct a3 *a = container_of(to_delayed_work(w), struct a3, work);
	unsigned int id = 0, rev = 0, raw1 = 0, val, bad = 0, on_count, on_before = 0, i;
	u8 l33 = 0, l34_pre = 0, l34_on = 0, l34_post = 0;
	char offs[160] = "", res[320];
	const char *fail = NULL;
	struct device *cdev;
	struct madera *m = NULL;
	unsigned long end;
	bool resumed = false, suspended = false, checked = false, unsafe, loud;
	int ret, n = 0, guard_ret = 0, resume_ret = 0;
	unsigned int try = ++a->tries;

	/* int10 r1: the first attempts in full, later ones (retries) at debug level */
	loud = try <= A3_LOUD_TRIES;
	if (loud)
		pr_info(A3 "start at %llu ms boot time (attempt %u)\n", a3_boot_ms(), try);
	else
		pr_debug(A3 "start at %llu ms boot time (attempt %u)\n", a3_boot_ms(), try);

	ret = exynos9810_abox_a2_guard(a->dev);
	if (ret) {
		guard_ret = ret;
		fail = "guard";
		goto out;
	}

	cdev = a3_find_codec(a->codec_np);
	if (!cdev) {
		fail = "no-codec-device";
		goto out;
	}
	device_lock(cdev);
	if (cdev->driver && !strcmp(cdev->driver->name, "madera"))
		m = dev_get_drvdata(cdev);
	if (!m) {
		fail = "codec-not-bound";
		goto unlock;
	}
	if (loud)
		pr_info(A3 "codec %s: %s silicon revision %u (madera probe at boot)\n",
			dev_name(cdev), m->type_name, m->rev);

	if (a3_pmic_read(ACPM_MFD_CODEC_L33_REG, &l33) ||
	    a3_pmic_read(ACPM_MFD_CODEC_L34_REG, &l34_pre)) {
		fail = "pmic-read";
		goto unlock;
	}
	on_before = exynos_acpm_mfd_codec_rail_on_count();
	if (loud)
		pr_info(A3 "before: L33 0x6a=%#04x L34 0x6b=%#04x runtime %s, LDO34 on requests so far %u\n",
			l33, l34_pre, pm_runtime_suspended(cdev) ? "suspended" : "ACTIVE",
			on_before);
	if (!pm_runtime_suspended(cdev) || l34_pre != ACPM_MFD_CODEC_L34_VSEL) {
		fail = "codec-not-off-before";
		goto unlock;
	}

	/* madera_runtime_resume(): reset, LDO34 on, release, boot, cache sync */
	ret = pm_runtime_resume_and_get(cdev);
	if (ret) {
		pr_err(A3 "runtime resume of the codec failed: %d\n", ret);
		resume_ret = ret;
		fail = "resume";
		goto unlock;
	}
	resumed = true;

	if (a3_pmic_read(ACPM_MFD_CODEC_L34_REG, &l34_on) ||
	    l34_on != (ACPM_MFD_CODEC_L34_VSEL | ACPM_MFD_CODEC_L34_ON)) {
		fail = "dcvdd-not-on";
		goto put;
	}
	if (a3_read_hw(m, MADERA_SOFTWARE_RESET, &id) ||
	    a3_read_hw(m, MADERA_HARDWARE_REVISION, &rev) ||
	    a3_read_hw(m, MADERA_IRQ1_RAW_STATUS_1, &raw1)) {
		fail = "spi-read";
		goto put;
	}
	rev &= MADERA_HW_REVISION_MASK;
	if (loud)
		pr_info(A3 "id %#06x rev %u IRQ1_RAW_STATUS_1 %#06x (BOOT_DONE %s)\n", id, rev, raw1,
			raw1 & MADERA_BOOT_DONE_STS1 ? "set" : "NOT set");
	if (id != CS47L92_SILICON_ID) {
		fail = "id";
		goto put;
	}
	if (rev != m->rev) {
		fail = "rev-changed";
		goto put;
	}
	if (!(raw1 & MADERA_BOOT_DONE_STS1)) {
		fail = "boot-done";
		goto put;
	}

	for (i = 0; i < exynos9810_audio_a3_nr_off_regs; i++) {
		const struct exynos9810_audio_a3_reg *r = &exynos9810_audio_a3_off_regs[i];

		if (a3_read_hw(m, r->reg, &val)) {
			fail = "spi-read";
			goto put;
		}
		if (loud || (val & r->must_be_zero))
			pr_info(A3 "R%#06x %-13s = %#06x (enable bits %#06x: %s)\n", r->reg, r->name,
				val, r->must_be_zero, val & r->must_be_zero ? "SET" : "clear");
		if (val & r->must_be_zero) {
			bad++;
			n += scnprintf(offs + n, sizeof(offs) - n, "%s%s=%#x",
				       n ? "," : "", r->name, val);
		}
	}
	/* probe writes, read back (4.9 values): 32 kHz clock from MCLK2, patch tail */
	if (loud && !a3_read_hw(m, MADERA_CLOCK_32K_1, &val))
		pr_info(A3 "R%#06x CLOCK_32K_1   = %#06x (probe write: CLK_32K_ENA | MCLK2)\n",
			MADERA_CLOCK_32K_1, val);
	checked = true;
	if (bad)
		fail = "enable-bits-set";

put:
	pm_runtime_mark_last_busy(cdev);
	pm_runtime_put_autosuspend(cdev);
	/* the madera autosuspend delay is 100 ms; DCVDD then goes off */
	end = jiffies + msecs_to_jiffies(A3_SUSPEND_WAIT_MS);
	while (!(suspended = pm_runtime_suspended(cdev)) && time_before(jiffies, end))
		msleep(50);
	if (a3_pmic_read(ACPM_MFD_CODEC_L34_REG, &l34_post) && !fail)
		fail = "pmic-read";
	if (!fail && (!suspended || l34_post != ACPM_MFD_CODEC_L34_VSEL))
		fail = "dcvdd-not-off-after";
unlock:
	device_unlock(cdev);
	put_device(cdev);
out:
	on_count = exynos_acpm_mfd_codec_rail_on_count();
	unsafe = exynos_acpm_mfd_codec_rail_unsafe();
	if (!fail && unsafe)
		fail = "rail-unconfirmed";
	/* the self-test resumes the codec exactly once: one more on than before it */
	if (!fail && on_count != on_before + 1)
		fail = "ldo34-on-count";
	snprintf(res, sizeof(res),
		 "%s dcvdd=%s l33=%#04x l34=%#04x/%#04x/%#04x id=%#06x rev=%u outputs=%s ldo34_on=%u rail_unconfirmed=%d resumed=%d suspended_after=%d attempt=%u%s%s%s",
		 fail ? "FAIL" : "PASS", l34_on & ACPM_MFD_CODEC_L34_ON ? "on->off" : "never-on",
		 l33, l34_pre, l34_on, l34_post, id, rev,
		 bad ? "ON" : (checked ? "off" : "unread"),
		 on_count, unsafe, resumed, suspended, try,
		 fail ? " fails: " : "", fail ? fail : "", bad ? " " : "");
	if (bad)
		strlcat(res, offs, sizeof(res));
	if (!fail) {
		a3_set_result(a, res);
		smp_store_release(&a3_pass, true);	/* audio A4a may start */
		pr_info(A3 "%s\n", res);
		return;
	}
	/* a failure is never log-limited */
	if (a3_fail_permanent(fail, guard_ret, resume_ret)) {
		WRITE_ONCE(a3_perm, guard_ret && guard_ret != -EPROBE_DEFER ? guard_ret :
			   resume_ret ? resume_ret : -EPERM);
		strlcat(res, " (permanent: no retry)", sizeof(res));
		a3_set_result(a, res);
		pr_err(A3 "%s\n", res);
		return;
	}
	/*
	 * Recoverable: retried. The codec was let go above (put, suspend
	 * wait, LDO34 read back); the next attempt starts only from a
	 * confirmed off ("codec-not-off-before" otherwise, backed off again).
	 */
	snprintf(res + strlen(res), sizeof(res) - strlen(res), " (retry in %lu ms)",
		 a3_backoff_ms(try));
	a3_set_result(a, res);
	pr_err(A3 "%s\n", res);
	queue_delayed_work(system_freezable_wq, &a->work, msecs_to_jiffies(a3_backoff_ms(try)));
}

static ssize_t a3_result_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct a3 *a = dev_get_drvdata(dev);
	ssize_t n;

	mutex_lock(&a->lock);
	n = sysfs_emit(buf, "%s\n", a->result[0] ? a->result : "pending");
	mutex_unlock(&a->lock);
	return n;
}
static DEVICE_ATTR_RO(a3_result);

static struct attribute *a3_attrs[] = {
	&dev_attr_a3_result.attr,
	NULL
};
ATTRIBUTE_GROUPS(a3);

static void a3_cancel(void *data)
{
	struct a3 *a = data;

	cancel_delayed_work_sync(&a->work);
}

static void a3_node_put(void *data)
{
	of_node_put(data);
}

static int a3_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct a3 *a;
	unsigned long delay;
	u64 now_ms;
	int ret;

	/* integration-8: the self-test is a DT opt-in; without it, stay idle */
	if (!of_property_present(dev->of_node, "samsung,audio-a3-selftest-ms")) {
		dev_info(dev, "audio A3 self-test not armed (no samsung,audio-a3-selftest-ms): idle\n");
		return -ENODEV;
	}

	a = devm_kzalloc(dev, sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;
	a->dev = dev;
	mutex_init(&a->lock);

	if (of_property_read_u32(dev->of_node, "samsung,audio-a3-selftest-ms", &a->start_ms) ||
	    a->start_ms < A3_START_MIN_MS || a->start_ms > A3_START_MAX_MS)
		return dev_err_probe(dev, -EINVAL, "samsung,audio-a3-selftest-ms missing or out of range\n");
	a->codec_np = of_parse_phandle(dev->of_node, "samsung,codec", 0);
	if (!a->codec_np)
		return dev_err_probe(dev, -EINVAL, "samsung,codec phandle missing\n");
	ret = devm_add_action_or_reset(dev, a3_node_put, a->codec_np);
	if (ret)
		return ret;
	if (!of_device_is_compatible(a->codec_np, "cirrus,cs47l93"))
		return dev_err_probe(dev, -EINVAL, "samsung,codec is not a cirrus,cs47l93 node\n");

	INIT_DELAYED_WORK(&a->work, a3_work_fn);
	ret = devm_add_action_or_reset(dev, a3_cancel, a);
	if (ret)
		return ret;
	platform_set_drvdata(pdev, a);

	now_ms = a3_boot_ms();
	delay = a->start_ms > now_ms ? msecs_to_jiffies(a->start_ms - (u32)now_ms) : 0;
	/* int10 r1: freezable, so a retry never runs while devices are suspended */
	queue_delayed_work(system_freezable_wq, &a->work, delay);
	dev_info(dev, "audio A3 self-test armed for ~%u ms (codec %pOF); reads only, LDO34 through the ACPM policy\n",
		 a->start_ms, a->codec_np);
	return 0;
}

static const struct of_device_id a3_match[] = {
	{ .compatible = "samsung,exynos9810-audio-a3" },
	{ }
};

/* drain the self-test before the reboot (Sol R3 A3); the rail is closed by the DCVDD shutdown */
static void a3_shutdown(struct platform_device *pdev)
{
	struct a3 *a = platform_get_drvdata(pdev);

	if (a)
		cancel_delayed_work_sync(&a->work);
}

static struct platform_driver a3_driver = {
	.driver = {
		.name = "exynos9810-audio-a3",
		.of_match_table = a3_match,
		.dev_groups = a3_groups,
		.suppress_bind_attrs = true,
	},
	.probe = a3_probe,
	.shutdown = a3_shutdown,
};

static int __init a3_init(void)
{
	int ret = platform_driver_register(&a3_dcvdd_driver);

	if (ret)
		return ret;
	ret = platform_driver_register(&a3_driver);
	if (ret)
		platform_driver_unregister(&a3_dcvdd_driver);
	return ret;
}
device_initcall(a3_init);

MODULE_DESCRIPTION("crownlte audio stage A3: codec DCVDD rail and probe self-test");
MODULE_LICENSE("GPL");
