// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung S2MPS18 main PMIC on Exynos9810 (Galaxy Note9 crownlte): MFD core
 * over the ACPM IPC channel 2 PMIC transport.
 *
 * 4.9 reference (vendor kernel running on the phone):
 *   drivers/mfd/s2mps18_core.c        all accessors call exynos_acpm_*_reg()
 *                                     with the dummy I2C address as "type":
 *                                     TOP 0, PMIC 1, RTC 2 (lines 41-43, 52-120)
 *   drivers/soc/samsung/acpm/acpm_mfd.c   cmd[0]/cmd[1] encoding
 *   DT speedy@141C0000/s2mps18mfd@00     acpm-ipc-channel = <2>
 *
 * This driver is read-only by default. It never writes the TOP or PMIC
 * blocks (regulators, IRQ masks, power control) and registers no regulator.
 * The only writes it can issue are to the RTC block, and only when the DT
 * opts in:
 *   samsung,rtc-read-latch    RUDR latch write to RTC UPDATE (0x02) before
 *                             reading time, exactly as 4.9 s2m_rtc_update()
 *   samsung,rtc-write-enable  + time (0x05-0x0b) and alarm 0 (0x0c-0x12)
 *                             registers, WUDR/AUDR commits (set_time, alarms)
 * The same limits are sealed into the transport (acpm_mfd.c), which refuses
 * every other write regardless of caller.
 *
 * samsung,g3d-rail-update (default off) additionally lets the transport
 * pass the two exact 4.9 cal_pd_control() G3D rail requests (FUNC_UPDATE
 * type 3, reg 0x2a, mask 0xc0, value 0xc0 / 0x00; see acpm_mfd.h). They are
 * handled inside the APM firmware (PMU PWR_EMBEDDED_G3D + B6CTRL bits 3:2),
 * not by this driver, and are only issued by the Mali platform code when its
 * own samsung,g3d-power-control property is set.
 *
 * samsung,touch-rail-update (default off) lets the transport pass the four
 * exact touch rail requests (FUNC_UPDATE type 1, mask 0xc0: LDO35 0x6c
 * 0x80/0x00, LDO43 0x74 0xc0/0x00; see acpm_mfd.h). Only the sec_ts_y771
 * touchscreen driver issues them, and only with its own
 * samsung,acpm-touch-power property.
 *
 * samsung,codec-rail-update (default off) lets the transport pass the two
 * exact LDO34 requests of the CS47L93 codec DCVDD rail (FUNC_UPDATE type
 * 1, reg 0x6b, mask 0xc0, value 0xc0 / 0x00; vsel must read 0x28, an "on"
 * also needs LDO33 0x6a = 0xec; see acpm_mfd.h). Only the crownlte audio
 * A3 DCVDD regulator (exynos9810-audio-a3.c) issues them.
 *
 * samsung,rtc-wake-alarm (default off; sleep-1 OWNER GATE S-RTC,
 * Documentation/crownlte/sleep-1.md section 7) makes this RTC the alarm RTC
 * with wake alarms, as 4.9: alarm 0 (0x0c-0x12) with AUDR commits, RUDR
 * latched reads, and the PMIC interrupt on gpa0-1 (level low, wake-capable;
 * 4.9 s2mps18_irq.c) with exactly these mask writes, each read back:
 * INT1M..INT7M = 0xff, INTSRC_MASK = 0xff, then INT2M = 0xfb (RTCA0 only)
 * and INTSRC_MASK = 0xfe (PMIC source); all back to 0xff on any failure and
 * at shutdown. The time registers stay behind samsung,rtc-write-enable.
 *
 * samsung,shub-rail-update (default off) lets the transport pass the two
 * exact LDO37 requests of the BCM47752 sensor hub I/O rail (FUNC_UPDATE
 * type 1, reg 0x6e, mask 0xc0, value 0xc0 / 0x00; vsel must read 0x2c,
 * see acpm_mfd.h). Only the crownlte sensor hub driver issues them, and
 * only with its own samsung,acpm-shub-power property.
 */

#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/mfd/samsung/s2mps18-irqmask.h>
#include <linux/crownlte_trial_wakeup.h>
#include <linux/jiffies.h>
#include <linux/mfd/core.h>
#include <linux/mfd/samsung/s2mps18-acpm.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/rtc.h>
#include <linux/timekeeping.h>
#include <linux/workqueue.h>
#include <soc/samsung/acpm_ipc_ctrl.h>
#include <soc/samsung/acpm_mfd.h>

#define S2MPS18_ACPM_CHANNEL		2
#define S2MPS18_SELFTEST_MS		106000

#define S2MPS18_IRQ_FAIL_MAX		50	/* failed handler reads in a row */
#define S2MPS18_IRQ_FAIL_SLEEP_MS	100

static const struct mfd_cell s2mps18_acpm_cells[] = {
	{ .name = "s2mps18-acpm-rtc", },
};

static int __s2mps18_bulk_read(u8 type, u8 reg, int count, u8 *buf)
{
	int n, ret;

	while (count > 0) {
		n = min(count, 8);
		ret = n == 1 ? exynos_acpm_read_reg(type, reg, buf) :
			       exynos_acpm_bulk_read(type, reg, n, buf);
		if (ret)
			return ret;
		reg += n;
		buf += n;
		count -= n;
	}
	return 0;
}

int s2mps18_acpm_read(struct s2mps18_acpm *pmic, u8 type, u8 reg, u8 *val)
{
	int ret;

	mutex_lock(&pmic->io_lock);
	ret = exynos_acpm_read_reg(type, reg, val);
	mutex_unlock(&pmic->io_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(s2mps18_acpm_read);

int s2mps18_acpm_bulk_read(struct s2mps18_acpm *pmic, u8 type, u8 reg,
			   int count, u8 *buf)
{
	int ret;

	if (count < 1 || reg + count > 0x100)
		return -EINVAL;
	mutex_lock(&pmic->io_lock);
	ret = __s2mps18_bulk_read(type, reg, count, buf);
	mutex_unlock(&pmic->io_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(s2mps18_acpm_bulk_read);

/* UPDATE strobes this boot may write (the sealed policy says the same). */
static u8 s2mps18_update_strobes(struct s2mps18_acpm *pmic)
{
	u8 strobes = S2MPS18_RTC_UPDATE_RUDR;

	if (pmic->rtc_write)
		strobes |= S2MPS18_RTC_UPDATE_WUDR | S2MPS18_RTC_UPDATE_AUDR;
	if (pmic->rtc_wake)
		strobes |= S2MPS18_RTC_UPDATE_AUDR;
	return strobes;
}

/* Driver-level gate; acpm_mfd.c enforces the same sealed policy again. */
static bool s2mps18_rtc_write_ok(struct s2mps18_acpm *pmic, u8 reg, int count,
				 const u8 *buf)
{
	int i;

	for (i = 0; i < count; i++, reg++) {
		if (reg == S2MPS18_RTC_UPDATE) {
			/*
			 * UPDATE must be exactly the probe-time base (WAKE and
			 * other static bits unchanged) plus permitted strobes:
			 * RUDR with latch, WUDR with write, AUDR with write or
			 * wake alarm. Never FREEZE.
			 */
			if (!pmic->rtc_latch && !pmic->rtc_write && !pmic->rtc_wake)
				return false;
			if ((buf[i] & ~s2mps18_update_strobes(pmic)) !=
			    pmic->rtc_update_base)
				return false;
		} else if (reg >= S2MPS18_RTC_A0SEC && reg <= S2MPS18_RTC_A0YEAR) {
			if (!pmic->rtc_write && !pmic->rtc_wake)
				return false;
		} else if (reg >= S2MPS18_RTC_SEC && reg <= S2MPS18_RTC_YEAR) {
			if (!pmic->rtc_write)
				return false;
		} else {
			return false;
		}
	}
	return true;
}

static int __s2mps18_rtc_write(struct s2mps18_acpm *pmic, u8 reg, int count,
			       const u8 *buf)
{
	int ret;

	if (count < 1 || count > 8 || !s2mps18_rtc_write_ok(pmic, reg, count, buf)) {
		dev_warn_ratelimited(pmic->dev,
				     "refused RTC write reg=%#04x count=%d (latch=%d write=%d)\n",
				     reg, count, pmic->rtc_latch, pmic->rtc_write);
		return -EPERM;
	}
	ret = count == 1 ? exynos_acpm_write_reg(ACPM_MFD_TYPE_RTC, reg, buf[0]) :
		exynos_acpm_bulk_write(ACPM_MFD_TYPE_RTC, reg, count, (u8 *)buf);
	if (!ret)
		atomic_inc(&pmic->writes);
	return ret;
}

int s2mps18_acpm_rtc_write(struct s2mps18_acpm *pmic, u8 reg, u8 val)
{
	int ret;

	mutex_lock(&pmic->io_lock);
	ret = __s2mps18_rtc_write(pmic, reg, 1, &val);
	mutex_unlock(&pmic->io_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(s2mps18_acpm_rtc_write);

int s2mps18_acpm_rtc_bulk_write(struct s2mps18_acpm *pmic, u8 reg, int count,
				const u8 *buf)
{
	int ret;

	mutex_lock(&pmic->io_lock);
	ret = __s2mps18_rtc_write(pmic, reg, count, buf);
	mutex_unlock(&pmic->io_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(s2mps18_acpm_rtc_bulk_write);

bool s2mps18_acpm_rtc_mode_ok(struct s2mps18_acpm *pmic)
{
	return (pmic->rtc_ctrl & S2MPS18_RTC_CTRL_MODEL24) &&
	       !(pmic->rtc_ctrl & S2MPS18_RTC_CTRL_BCD_EN);
}
EXPORT_SYMBOL_GPL(s2mps18_acpm_rtc_mode_ok);

/*
 * 4.9 s2m_rtc_read_time(): write UPDATE = update_reg | RUDR, sleep 1-2 ms,
 * bulk-read SEC..YEAR. Without the latch permission the read buffer is read
 * as is: it holds whatever the last RUDR (sboot or 4.9) latched.
 */
int s2mps18_acpm_rtc_read_time_regs(struct s2mps18_acpm *pmic,
				    u8 data[S2MPS18_RTC_NR_TIME], bool *latched)
{
	u8 v = pmic->rtc_update_base | S2MPS18_RTC_UPDATE_RUDR;
	bool latch = pmic->rtc_latch || pmic->rtc_write || pmic->rtc_wake;
	int ret = 0;

	mutex_lock(&pmic->io_lock);
	if (latch) {
		ret = __s2mps18_rtc_write(pmic, S2MPS18_RTC_UPDATE, 1, &v);
		if (!ret)
			usleep_range(1000, 2000);
	}
	if (!ret)
		ret = __s2mps18_bulk_read(ACPM_MFD_TYPE_RTC, S2MPS18_RTC_SEC,
					  S2MPS18_RTC_NR_TIME, data);
	mutex_unlock(&pmic->io_lock);
	if (latched)
		*latched = latch && !ret;
	return ret;
}
EXPORT_SYMBOL_GPL(s2mps18_acpm_rtc_read_time_regs);

/* 4.9 rtc-s2mps18.c s2m_data_to_tm(): binary, 24 h, one-hot weekday. */
void s2mps18_acpm_rtc_decode(const u8 d[S2MPS18_RTC_NR_TIME], struct rtc_time *tm)
{
	u8 wday = d[3] & 0x7f;

	tm->tm_sec = d[0] & 0x7f;
	tm->tm_min = d[1] & 0x7f;
	tm->tm_hour = d[2] & 0x1f;
	tm->tm_wday = wday ? __fls(wday) : 0;
	tm->tm_mday = d[4] & 0x1f;
	tm->tm_mon = (d[5] & 0x0f) - 1;
	tm->tm_year = (d[6] & 0x7f) + 100;
	tm->tm_yday = 0;
	tm->tm_isdst = 0;
}
EXPORT_SYMBOL_GPL(s2mps18_acpm_rtc_decode);

/*
 * ---- sleep-1 OWNER GATE S-RTC: the PMIC interrupt (4.9 s2mps18_irq.c) ----
 * Only with samsung,rtc-wake-alarm. Every mask write is one of the exact
 * register/value pairs of acpm_mfd_irq_mask_write_ok() (the transport
 * checks the same list again) and is read back. r8: the read-back compares
 * the implemented bits only (INTSRC_MASK 0x07, INT6M 0x7f, the others 0xff;
 * unimplemented bits must read 0): s2mps18_irqmask_readback_ok(). Before r8
 * the 0xff writes to INTSRC_MASK and INT6M could never verify, so the
 * interrupt was never armed and no RTC wake alarm was delivered.
 */
static int s2mps18_mask_write(struct s2mps18_acpm *pmic, u8 type, u8 reg, u8 val)
{
	u8 rb = 0;
	int ret;

	if (!pmic->rtc_wake || !acpm_mfd_irq_mask_write_ok(type, reg, val))
		return -EPERM;
	mutex_lock(&pmic->io_lock);
	ret = exynos_acpm_write_reg(type, reg, val);
	if (!ret) {
		atomic_inc(&pmic->writes);
		ret = exynos_acpm_read_reg(type, reg, &rb);
	}
	mutex_unlock(&pmic->io_lock);
	if (!ret && !s2mps18_irqmask_readback_ok(type == ACPM_MFD_TYPE_TOP, reg, val, rb))
		ret = -EIO;
	if (ret)
		dev_err(pmic->dev, "IRQ mask %s[%#04x] <= %#04x failed (%d, read back %#04x, implemented bits %#04x)\n",
			type == ACPM_MFD_TYPE_TOP ? "TOP" : "PMIC", reg, val, ret, rb,
			s2mps18_irqmask_bits(type == ACPM_MFD_TYPE_TOP, reg));
	else
		dev_dbg(pmic->dev, "IRQ mask %s[%#04x] <= %#04x, read back %#04x\n",
			type == ACPM_MFD_TYPE_TOP ? "TOP" : "PMIC", reg, val, rb);
	return ret;
}

/* Every source masked; best effort, every failure logged. 0 if all held. */
static int s2mps18_mask_all(struct s2mps18_acpm *pmic)
{
	int ret, err = 0;
	u8 reg;

	ret = s2mps18_mask_write(pmic, ACPM_MFD_TYPE_TOP,
				 S2MPS18_TOP_INTSRC_MASK, 0xff);
	if (ret)
		err = ret;
	for (reg = S2MPS18_PMIC_INT1M; reg <= S2MPS18_PMIC_INT7M; reg++) {
		ret = s2mps18_mask_write(pmic, ACPM_MFD_TYPE_PMIC, reg, 0xff);
		if (ret && !err)
			err = ret;
	}
	return err;
}

void s2mps18_acpm_set_alarm_handler(struct s2mps18_acpm *pmic,
				    void (*cb)(void *data), void *data)
{
	unsigned long flags;

	spin_lock_irqsave(&pmic->cb_lock, flags);
	pmic->alarm_cb = cb;
	pmic->alarm_data = data;
	spin_unlock_irqrestore(&pmic->cb_lock, flags);
	/*
	 * Sol R1-S6: the IRQ thread copies the callback under the lock and
	 * calls it outside; when unhooking, wait for a run that may hold the
	 * old one, so the caller can free its data afterwards. Sleeps.
	 */
	if (!cb && pmic->irq > 0)
		synchronize_irq(pmic->irq);
}
EXPORT_SYMBOL_GPL(s2mps18_acpm_set_alarm_handler);

bool s2mps18_acpm_rtc_alarm_ok(struct s2mps18_acpm *pmic)
{
	return pmic->rtc_wake && READ_ONCE(pmic->irq_ok) &&
	       !READ_ONCE(pmic->wake_lost);
}
EXPORT_SYMBOL_GPL(s2mps18_acpm_rtc_alarm_ok);

/*
 * 4.9 s2mps18_irq_thread(): INTSRC, then INT1..INT7 (clear on read: this
 * releases the level-low line). Only RTCA0 is handled; any other unmasked
 * bit cannot happen with the masks above and is only logged. A failed read
 * leaves the line low: the thread then sleeps (oneshot keeps the line
 * masked meanwhile) and after S2MPS18_IRQ_FAIL_MAX failures in a row the
 * interrupt is disabled for the boot (no storm; alarms are no longer
 * delivered, irq_stats says so).
 */
static irqreturn_t s2mps18_irq_thread(int irq, void *data)
{
	struct s2mps18_acpm *pmic = data;
	u8 src = 0, ints[S2MPS18_PMIC_NR_INT] = { };
	void (*cb)(void *data);
	void *cb_data;
	unsigned long flags;
	int ret;
	/*
	 * r11 (Sol R3-S18): the arm this run follows, taken at entry; the
	 * suspend callback synchronize_irq()s before it numbers a new arm, so
	 * a run never straddles two arm numbers.
	 */
	unsigned int arm = READ_ONCE(pmic->arm_seq);
	bool armed = READ_ONCE(pmic->irq_wake_on);
	/*
	 * r12 (Sol R4-S23): did that arm's suspend reach its noirq phase
	 * before this run? Only then can this interrupt be the wake from the
	 * sleep; a run before it (an interrupt pending at the arm, replayed
	 * at enable_irq(), or one during the suspend entry) is ambiguous.
	 */
	bool slept = arm && READ_ONCE(pmic->noirq_arm) == arm;

	ret = s2mps18_acpm_read(pmic, ACPM_MFD_TYPE_TOP, S2MPS18_TOP_INTSRC, &src);
	if (!ret && (src & S2MPS18_TOP_INTSRC_PMIC))
		ret = s2mps18_acpm_bulk_read(pmic, ACPM_MFD_TYPE_PMIC,
					     S2MPS18_PMIC_INT1,
					     S2MPS18_PMIC_NR_INT, ints);
	if (ret || !(src & S2MPS18_TOP_INTSRC_PMIC)) {
		unsigned int n = ++pmic->irq_fail_streak;

		if (n >= S2MPS18_IRQ_FAIL_MAX) {
			disable_irq_nosync(irq);
			WRITE_ONCE(pmic->irq_ok, false);
			dev_err(pmic->dev, "PMIC interrupt: %u handler runs in a row without a PMIC source (last ret %d, INTSRC %#04x): interrupt disabled, RTC wake alarms no longer delivered\n",
				n, ret, src);
		} else {
			dev_warn_ratelimited(pmic->dev, "PMIC interrupt: read ret %d INTSRC %#04x (run %u in a row)\n",
					     ret, src, n);
			msleep(S2MPS18_IRQ_FAIL_SLEEP_MS);
		}
		return IRQ_HANDLED;
	}
	pmic->irq_fail_streak = 0;
	atomic_inc(&pmic->irq_events);
	if ((ints[1] & S2MPS18_INT2_RTCA0) || ints[0] || (ints[1] & ~S2MPS18_INT2_RTCA0) ||
	    ints[2] || ints[3] || ints[4] || ints[5] || ints[6])
		dev_info_ratelimited(pmic->dev, "PMIC interrupt: INTSRC %#04x INT1..7 %*ph%s\n",
				     src, S2MPS18_PMIC_NR_INT, ints,
				     ints[1] & S2MPS18_INT2_RTCA0 ? " (RTC alarm 0)" : "");
	if (ints[1] & S2MPS18_INT2_RTCA0) {
		/*
		 * r10 trial record (Sol R2-S13): not rate-limited, and tied to
		 * the suspend whose arm it follows (#N of the arm line), as this
		 * thread may run after "PM: suspend exit".
		 */
		if (crownlte_trial_wakeup_names_on())
			dev_info(pmic->dev, "crownlte trial: RTC alarm 0 interrupt after PMIC wake arm #%u (wake %s; %s)\n",
				 arm, armed ? "still armed" : "disarmed, after resume",
				 slept ? "after its noirq suspend" :
				 "before its noirq suspend: ambiguous");
		atomic_inc(&pmic->irq_alarms);
		spin_lock_irqsave(&pmic->cb_lock, flags);
		cb = pmic->alarm_cb;
		cb_data = pmic->alarm_data;
		spin_unlock_irqrestore(&pmic->cb_lock, flags);
		if (cb)
			cb(cb_data);
		else
			pm_wakeup_event(pmic->dev, 500);
	}
	return IRQ_HANDLED;
}

/*
 * Sol R1-S7: devres runs this before it frees the IRQ (registered after
 * devm_request_threaded_irq(), LIFO), on a failed probe or an unbind: the
 * PMIC must not keep sources unmasked with nobody to read them.
 */
static void s2mps18_irq_teardown(void *data)
{
	struct s2mps18_acpm *pmic = data;

	WRITE_ONCE(pmic->irq_ok, false);
	disable_irq(pmic->irq);
	s2mps18_mask_all(pmic);
}

/*
 * 4.9 s2mps18_irq_init(): every source masked, the handler requested, then
 * RTCA0 and the PMIC source unmasked. Any failure: all masked again, the
 * IRQ released, no wake alarms (the RTC still reads time).
 */
static void s2mps18_irq_setup(struct platform_device *pdev,
			      struct s2mps18_acpm *pmic)
{
	struct device *dev = &pdev->dev;
	u8 stale[S2MPS18_PMIC_NR_INT] = { };
	const char *why;
	int ret, irq;

	irq = platform_get_irq_optional(pdev, 0);
	if (irq <= 0) {
		why = "no interrupt in the DT (gpa0-1)";
		goto off;
	}
	ret = s2mps18_acpm_read(pmic, ACPM_MFD_TYPE_TOP, S2MPS18_TOP_INTSRC_MASK,
				&pmic->boot_masks[0]);
	if (!ret)
		ret = s2mps18_acpm_bulk_read(pmic, ACPM_MFD_TYPE_PMIC,
					     S2MPS18_PMIC_INT1M, 7,
					     &pmic->boot_masks[1]);
	if (ret) {
		why = "mask read failed";
		goto off;
	}
	dev_info(dev, "PMIC IRQ masks at probe: INTSRC_MASK %#04x INT1M..INT7M %*ph\n",
		 pmic->boot_masks[0], 7, &pmic->boot_masks[1]);
	if (s2mps18_mask_all(pmic)) {
		why = "masking every source did not read back";
		goto masked;
	}
	/* stale events (clear on read), as the first 4.9 handler run would */
	if (!s2mps18_acpm_bulk_read(pmic, ACPM_MFD_TYPE_PMIC, S2MPS18_PMIC_INT1,
				    S2MPS18_PMIC_NR_INT, stale))
		dev_info(dev, "PMIC IRQ stale events cleared: INT1..7 %*ph\n",
			 S2MPS18_PMIC_NR_INT, stale);
	ret = devm_request_threaded_irq(dev, irq, NULL, s2mps18_irq_thread,
					IRQF_ONESHOT, "s2mps18-irq", pmic);
	if (ret) {
		why = "request_threaded_irq failed";
		goto masked;
	}
	pmic->irq = irq;
	if (s2mps18_mask_write(pmic, ACPM_MFD_TYPE_PMIC, S2MPS18_PMIC_INT2M,
			       (u8)~S2MPS18_INT2_RTCA0) ||
	    s2mps18_mask_write(pmic, ACPM_MFD_TYPE_TOP, S2MPS18_TOP_INTSRC_MASK,
			       (u8)~S2MPS18_TOP_INTSRC_PMIC)) {
		devm_free_irq(dev, irq, pmic);
		pmic->irq = 0;
		why = "unmasking RTCA0/PMIC did not read back";
		goto masked;
	}
	ret = devm_add_action_or_reset(dev, s2mps18_irq_teardown, pmic);
	if (ret) {
		/* the teardown ran: IRQ disabled, everything masked */
		devm_free_irq(dev, irq, pmic);
		pmic->irq = 0;
		why = "managed mask cleanup could not be installed";
		goto off;
	}
	/* r9 (Sol R1-S4): no wake capability = not armed, everything undone */
	ret = device_init_wakeup(dev, true);
	if (ret) {
		device_init_wakeup(dev, false);	/* r10 (Sol R2-S12) */
		devm_release_action(dev, s2mps18_irq_teardown, pmic);	/* masks all */
		devm_free_irq(dev, irq, pmic);
		pmic->irq = 0;
		why = "device_init_wakeup failed";
		dev_err(dev, "device_init_wakeup failed (%d)\n", ret);
		goto off;
	}
	WRITE_ONCE(pmic->irq_ok, true);
	dev_info(dev, "PMIC IRQ armed on irq %d (gpa0-1, wake-capable): INT2M 0xfb (RTCA0 only), INTSRC_MASK 0xfe (PMIC source), others 0xff\n",
		 irq);
	return;

masked:
	s2mps18_mask_all(pmic);
off:
	dev_err(dev, "PMIC IRQ not armed: %s; RTC wake alarms not delivered\n", why);
}

/*
 * Sol R2-S1: a failed wake arm (wake_lost) must not block its own recovery:
 * the RTC refuses enabled alarms while it is set, so alarmtimer_suspend()
 * fails before this device's suspend could retry. The RTC's alarm path
 * calls this first: one enable_irq_wake() as a probe, undone at once with
 * disable_irq_wake() (the depth stays balanced; the real arm for a sleep is
 * the suspend callback's), and wake_lost cleared on success. wake_mutex
 * serializes it with the suspend/resume callbacks.
 */
bool s2mps18_acpm_wake_recover(struct s2mps18_acpm *pmic)
{
	bool ok;
	int ret;

	if (!READ_ONCE(pmic->wake_lost))
		return true;
	if (!pmic->rtc_wake || !READ_ONCE(pmic->irq_ok) || pmic->irq <= 0)
		return false;
	mutex_lock(&pmic->wake_mutex);
	if (pmic->wake_lost && !pmic->irq_wake_on) {
		ret = enable_irq_wake(pmic->irq);
		if (!ret) {
			disable_irq_wake(pmic->irq);
			WRITE_ONCE(pmic->wake_lost, false);
			dev_info(pmic->dev, "PMIC IRQ wake arm works again: RTC wake alarms accepted\n");
		} else {
			dev_err_ratelimited(pmic->dev, "PMIC IRQ wake arm still fails (%d): enabled alarms refused\n",
					    ret);
		}
	}
	ok = !pmic->wake_lost;
	mutex_unlock(&pmic->wake_mutex);
	return ok;
}
EXPORT_SYMBOL_GPL(s2mps18_acpm_wake_recover);

static int s2mps18_acpm_suspend(struct device *dev)
{
	struct s2mps18_acpm *pmic = dev_get_drvdata(dev);
	int ret = 0;

	if (!pmic)
		return 0;
	mutex_lock(&pmic->wake_mutex);
	if (READ_ONCE(pmic->irq_ok) && device_may_wakeup(dev) &&
	    !pmic->irq_wake_on) {
		/*
		 * Sol R1-S4: wake requested but not armed = an accepted alarm
		 * might not wake the system: refuse the suspend, and refuse
		 * enabled alarms (s2mps18_acpm_rtc_alarm_ok()) until a retry
		 * (s2mps18_acpm_wake_recover() or the next suspend) works.
		 */
		ret = enable_irq_wake(pmic->irq);
		if (ret) {
			WRITE_ONCE(pmic->wake_lost, true);
			dev_err(dev, "PMIC IRQ wake arm failed (%d): suspend refused; RTC wake alarms refused until it works\n",
				ret);
		} else {
			pmic->irq_wake_on = true;
			WRITE_ONCE(pmic->wake_lost, false);
			/*
			 * r9 trial marker (Sol R1-S3); r10 (S13): numbered; r11
			 * (S18): a handler run still going belongs to the
			 * previous number. r12 (Sol R4-S23): the interrupt is
			 * quiesced across the drain and the publication
			 * (disable_irq() waits for a running handler; one that
			 * arrives meanwhile is replayed at enable_irq() and is
			 * marked by the handler as before the noirq phase).
			 */
			disable_irq(pmic->irq);
			WRITE_ONCE(pmic->arm_seq, pmic->arm_seq + 1);
			enable_irq(pmic->irq);
			if (crownlte_trial_wakeup_names_on())
				dev_info(dev, "crownlte trial: PMIC IRQ wake armed for this suspend #%u (irq %d, gpa0-1)\n",
					 pmic->arm_seq, pmic->irq);
		}
	}
	mutex_unlock(&pmic->wake_mutex);
	return ret;
}

static int s2mps18_acpm_resume(struct device *dev)
{
	struct s2mps18_acpm *pmic = dev_get_drvdata(dev);

	if (!pmic)
		return 0;
	mutex_lock(&pmic->wake_mutex);
	if (pmic->irq_wake_on) {
		disable_irq_wake(pmic->irq);
		pmic->irq_wake_on = false;
	}
	mutex_unlock(&pmic->wake_mutex);
	return 0;
}

/*
 * r12 (Sol R4-S23): the noirq phase of an armed suspend. It runs after
 * suspend_device_irqs() has synchronised every handler, so a handler run
 * that sees this arm number here started after it: the wake interrupt
 * replayed at resume_device_irqs(). Trial records only.
 */
static int s2mps18_acpm_suspend_noirq(struct device *dev)
{
	struct s2mps18_acpm *pmic = dev_get_drvdata(dev);

	if (pmic && pmic->irq_wake_on)
		WRITE_ONCE(pmic->noirq_arm, pmic->arm_seq);
	return 0;
}

static const struct dev_pm_ops s2mps18_acpm_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(s2mps18_acpm_suspend, s2mps18_acpm_resume)
	NOIRQ_SYSTEM_SLEEP_PM_OPS(s2mps18_acpm_suspend_noirq, NULL)
};

/* Leave nothing unmasked behind (4.9 rewrites every mask at its boot). */
static void s2mps18_acpm_shutdown(struct platform_device *pdev)
{
	struct s2mps18_acpm *pmic = platform_get_drvdata(pdev);

	if (!pmic || !pmic->rtc_wake || !pmic->irq)
		return;
	disable_irq(pmic->irq);
	WRITE_ONCE(pmic->irq_ok, false);
	s2mps18_mask_all(pmic);
}

/*
 * ---- DT-gated self-test (diagnostic DT only): reads only ----
 * Scheduled from the driver init, not from probe, so that a failed or
 * deferred probe is still reported at ~106 s (the diagnostic initramfs drops
 * early kernel messages).
 */

static struct s2mps18_acpm *st_pmic;
static const char *st_probe_stage = "probe never ran";
static int st_probe_ret = -ENODEV;
static unsigned int st_errors;

static void st_dump(struct s2mps18_acpm *pmic, const char *blk, u8 type,
		    u8 first, u8 last)
{
	u8 buf[16];
	unsigned int reg, n;
	int ret;

	for (reg = first; reg <= last; reg += n) {
		n = min_t(unsigned int, 16, last - reg + 1);
		ret = s2mps18_acpm_bulk_read(pmic, type, reg, n, buf);
		if (ret) {
			st_errors++;
			pr_info("pmic selftest: %s[%#04x..%#04x] read FAILED %d\n",
				blk, reg, reg + n - 1, ret);
			continue;
		}
		pr_info("pmic selftest: %s[%#04x..%#04x]: %*ph\n",
			blk, reg, reg + n - 1, n, buf);
	}
}

static int st_read_rtc(struct s2mps18_acpm *pmic, const char *tag,
		       time64_t *secs)
{
	u8 d[S2MPS18_RTC_NR_TIME];
	struct rtc_time tm;
	bool latched;
	int ret, valid;

	ret = s2mps18_acpm_rtc_read_time_regs(pmic, d, &latched);
	if (ret) {
		st_errors++;
		pr_info("pmic selftest: rtc %s read FAILED %d\n", tag, ret);
		return ret;
	}
	s2mps18_acpm_rtc_decode(d, &tm);
	valid = rtc_valid_tm(&tm);
	*secs = valid ? 0 : rtc_tm_to_time64(&tm);
	pr_info("pmic selftest: rtc %s raw=%*ph -> %ptR wday=%d latched=%s valid=%s\n",
		tag, S2MPS18_RTC_NR_TIME, d, &tm, tm.tm_wday,
		latched ? "yes" : "no", valid ? "NO" : "yes");
	return valid;
}

static void s2mps18_selftest_fn(struct work_struct *work)
{
	struct s2mps18_acpm *pmic = READ_ONCE(st_pmic);
	time64_t t1 = 0, t2 = 0, now;
	unsigned int writes_before;
	struct rtc_time tm;
	u8 id = 0, v = 0;
	int ret, r1, r2;

	if (!pmic) {
		pr_info("pmic selftest: FAIL driver not bound: %s (ret %d); ACPM PMIC ready=%d ch%d mode=%d (1 = AP-polled)\n",
			st_probe_stage, st_probe_ret, exynos_acpm_mfd_is_ready(),
			S2MPS18_ACPM_CHANNEL,
			acpm_ipc_get_ch_mode(S2MPS18_ACPM_CHANNEL));
		return;
	}

	writes_before = atomic_read(&pmic->writes);
	pr_info("pmic selftest: start uptime=%u ms, ACPM ch%d, latch=%s rtc-write=%s\n",
		jiffies_to_msecs(jiffies - INITIAL_JIFFIES), S2MPS18_ACPM_CHANNEL,
		pmic->rtc_latch ? "on" : "off", pmic->rtc_write ? "on" : "off");

	ret = s2mps18_acpm_read(pmic, ACPM_MFD_TYPE_TOP, S2MPS18_TOP_PMICID, &id);
	if (ret)
		st_errors++;
	pr_info("pmic selftest: chip id TOP[0x00]=%#04x (probe %#04x) %s\n",
		id, pmic->chip_id, ret ? "READ FAILED" :
		id == pmic->chip_id ? "stable" : "CHANGED");

	ret = s2mps18_acpm_read(pmic, ACPM_MFD_TYPE_TOP, S2MPS18_TOP_INTSRC_MASK, &v);
	if (ret)
		st_errors++;
	else
		pr_info("pmic selftest: TOP INTSRC_MASK=%#04x\n", v);

	/* INT1M..INT7M, STATUS1/2, PWRONSRC, OFFSRC, BUCHG, RTCBUF, CTRL1-3 */
	st_dump(pmic, "pmic", ACPM_MFD_TYPE_PMIC, S2MPS18_PMIC_INT1M, S2MPS18_PMIC_CTRL3);
	/* buck CTRL/OUT, ramp, DVS; then LDO CTRL (bits 7:6 = enable mode) */
	st_dump(pmic, "pmic", ACPM_MFD_TYPE_PMIC, S2MPS18_PMIC_B1CTRL, S2MPS18_PMIC_BUCK7_DVS);
	st_dump(pmic, "pmic", ACPM_MFD_TYPE_PMIC, S2MPS18_PMIC_L1CTRL, S2MPS18_PMIC_L45CTRL);
	/* RTC CTRL WTSR_SMPL UPDATE CAPSEL MSEC, alarm 0/1, OSCCTRL */
	st_dump(pmic, "rtc", ACPM_MFD_TYPE_RTC, S2MPS18_RTC_CTRL, S2MPS18_RTC_MSEC);
	st_dump(pmic, "rtc", ACPM_MFD_TYPE_RTC, S2MPS18_RTC_A0SEC, S2MPS18_RTC_OSCCTRL);

	pr_info("pmic selftest: rtc mode CTRL=%#04x (%s) update_base=%#04x\n",
		pmic->rtc_ctrl, s2mps18_acpm_rtc_mode_ok(pmic) ?
		"binary 24h, as 4.9 init" : "NOT binary 24h", pmic->rtc_update_base);

	r1 = st_read_rtc(pmic, "t1", &t1);
	msleep(1000);
	r2 = st_read_rtc(pmic, "t2", &t2);
	if (!r1 && !r2) {
		long long adv = t2 - t1;

		if (pmic->rtc_latch)
			pr_info("pmic selftest: rtc advance %lld s over 1 s: %s\n", adv,
				adv >= 1 && adv <= 2 ? "PASS" : "FAIL");
		else
			pr_info("pmic selftest: rtc advance %lld s over 1 s: %s\n", adv,
				adv == 0 ? "frozen read buffer (expected: no RUDR latch without samsung,rtc-read-latch)" :
				"buffer moved without latch (unexpected)");
		rtc_time64_to_tm(t2, &tm);
		pr_info("pmic selftest: rtc plausibility year=%d: %s\n",
			tm.tm_year + 1900,
			tm.tm_year + 1900 >= 2026 && tm.tm_year + 1900 <= 2099 ?
			"PASS (>= 2026)" : "FAIL");
		now = ktime_get_real_seconds();
		pr_info("pmic selftest: system realtime - rtc = %lld s (system time may itself come from this RTC via hctosys)\n",
			(long long)(now - t2));
	}

	/* The rtc_class path hctosys and /dev/rtc0 use. */
	if (pmic->rtc) {
		memset(&tm, 0, sizeof(tm));
		ret = rtc_read_time(pmic->rtc, &tm);
		if (ret)
			st_errors++;
		pr_info("pmic selftest: %s rtc_read_time ret=%d %ptR\n",
			dev_name(&pmic->rtc->dev), ret, &tm);
	} else {
		st_errors++;
		pr_info("pmic selftest: RTC class device NOT registered\n");
	}

	pr_info("pmic selftest: done errors=%u writes-during-selftest=%u writes-since-probe=%u\n",
		st_errors, atomic_read(&pmic->writes) - writes_before,
		atomic_read(&pmic->writes));
}

static DECLARE_DELAYED_WORK(s2mps18_selftest_work, s2mps18_selftest_fn);

static int st_fail(const char *stage, int err)
{
	st_probe_stage = stage;
	st_probe_ret = err;
	return err;
}

static int s2mps18_acpm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct acpm_mfd_write_policy policy = { .update_reg = S2MPS18_RTC_UPDATE };
	struct s2mps18_acpm *pmic;
	int upd_ret;
	u32 ch;
	u8 v = 0;
	int ret;

	if (of_property_read_u32(np, "acpm-ipc-channel", &ch) ||
	    ch != S2MPS18_ACPM_CHANNEL)
		return dev_err_probe(dev, st_fail("bad acpm-ipc-channel", -EINVAL),
				     "acpm-ipc-channel must be <2>\n");

	/*
	 * acpm_mfd.c reads the response from cfg->cmd after acpm_ipc_send_data()
	 * returns; that only happens when the AP polls the channel. On an
	 * interrupt-mode channel every read would return 0 silently.
	 */
	ret = acpm_ipc_get_ch_mode(ch);
	if (ret < 0 || !exynos_acpm_mfd_is_ready())
		return dev_err_probe(dev, st_fail("ACPM channel not ready (deferred)",
						  -EPROBE_DEFER),
				     "ACPM channel %u not ready (mode %d)\n", ch, ret);
	if (ret != 1)
		return dev_err_probe(dev, st_fail("ACPM channel not AP-polled", -ENODEV),
				     "ACPM channel %u is not AP-polled; refusing\n", ch);

	pmic = devm_kzalloc(dev, sizeof(*pmic), GFP_KERNEL);
	if (!pmic)
		return st_fail("out of memory", -ENOMEM);
	pmic->dev = dev;
	mutex_init(&pmic->io_lock);
	atomic_set(&pmic->writes, 0);
	pmic->rtc_write = of_property_read_bool(np, "samsung,rtc-write-enable");
	pmic->rtc_wake = of_property_read_bool(np, "samsung,rtc-wake-alarm");
	spin_lock_init(&pmic->cb_lock);
	mutex_init(&pmic->wake_mutex);
	atomic_set(&pmic->irq_events, 0);
	atomic_set(&pmic->irq_alarms, 0);
	/* set_time/alarms need latched reads to verify them: write implies latch */
	pmic->rtc_latch = pmic->rtc_write || pmic->rtc_wake ||
			  of_property_read_bool(np, "samsung,rtc-read-latch");

	/*
	 * sleep-1: the UPDATE base is read before the seal (a read needs no
	 * policy), so the exact-value rule can be sealed with it. Without a
	 * base there is no wake alarm.
	 */
	upd_ret = s2mps18_acpm_read(pmic, ACPM_MFD_TYPE_RTC, S2MPS18_RTC_UPDATE, &v);
	pmic->rtc_update_base = v & ~(S2MPS18_RTC_UPDATE_RUDR |
				      S2MPS18_RTC_UPDATE_WUDR |
				      S2MPS18_RTC_UPDATE_FREEZE |
				      S2MPS18_RTC_UPDATE_AUDR);
	if (upd_ret && pmic->rtc_wake) {
		dev_err(dev, "RTC UPDATE read failed (%d): samsung,rtc-wake-alarm not armed\n", upd_ret);
		pmic->rtc_wake = false;
	}

	/*
	 * Seal the transport write policy before anything else can: zero mask
	 * (refuse all) unless the DT opted in. Never TOP/PMIC; never FREEZE;
	 * never alarm 1 (power-on alarm), WTSR/SMPL, CTRL, CAPSEL, OSCCTRL.
	 */
	if (pmic->rtc_latch) {
		policy.rtc_reg_mask |= BIT(S2MPS18_RTC_UPDATE);
		policy.update_forbidden = S2MPS18_RTC_UPDATE_WUDR |
					  S2MPS18_RTC_UPDATE_FREEZE |
					  S2MPS18_RTC_UPDATE_AUDR;
	}
	if (pmic->rtc_write) {
		policy.rtc_reg_mask |= GENMASK(S2MPS18_RTC_A0YEAR, S2MPS18_RTC_SEC);
		policy.update_forbidden = S2MPS18_RTC_UPDATE_FREEZE;
	}
	if (pmic->rtc_wake) {
		/* alarm 0 only: never the time (without rtc-write), never alarm 1 */
		policy.rtc_reg_mask |= BIT(S2MPS18_RTC_UPDATE) |
			GENMASK(S2MPS18_RTC_A0YEAR, S2MPS18_RTC_A0SEC);
		if (!pmic->rtc_write)
			policy.update_forbidden = S2MPS18_RTC_UPDATE_WUDR |
						  S2MPS18_RTC_UPDATE_FREEZE;
		policy.update_exact = true;
		policy.update_base = pmic->rtc_update_base;
		policy.update_strobes = s2mps18_update_strobes(pmic);
		policy.irq_masks = true;
	}
	policy.g3d_rail = of_property_read_bool(np, "samsung,g3d-rail-update");
	policy.touch_rails = of_property_read_bool(np, "samsung,touch-rail-update");
	policy.codec_rail = of_property_read_bool(np, "samsung,codec-rail-update");
	policy.shub_rail = of_property_read_bool(np, "samsung,shub-rail-update");
	/* owner gate G-SD (microSD card rails LDO31/LDO2), absent in hw3 */
	policy.sd_rails = of_property_read_bool(np, "samsung,sd-rail-update");
	/* owner gate G-NFC-PWR (NFC rail LDO38), absent in hw5 */
	policy.nfc_rail = of_property_read_bool(np, "samsung,nfc-rail-update");
	ret = exynos_acpm_mfd_seal_write_policy(&policy);
	if (ret)
		return dev_err_probe(dev, st_fail("write policy seal", ret),
				     "cannot seal PMIC write policy\n");

	ret = s2mps18_acpm_read(pmic, ACPM_MFD_TYPE_TOP, S2MPS18_TOP_PMICID,
				&pmic->chip_id);
	if (ret)
		return dev_err_probe(dev, st_fail("chip id read", ret),
				     "chip id read over ACPM failed\n");

	ret = s2mps18_acpm_read(pmic, ACPM_MFD_TYPE_RTC, S2MPS18_RTC_CTRL,
				&pmic->rtc_ctrl);
	if (!ret)
		ret = upd_ret;
	if (ret)
		return dev_err_probe(dev, st_fail("RTC CTRL/UPDATE read", ret),
				     "RTC CTRL/UPDATE read failed\n");
	/* 4.9 s2m_rtc_init_reg(): keep everything but the self-clearing strobes */

	dev_info(dev, "S2MPS18 chip id %#04x via ACPM ch%u; RTC CTRL=%#04x UPDATE=%#04x; RTC wake alarm %s; RTC latch %s, RTC write %s, G3D rail requests %s, touch rail requests %s, codec LDO34 requests %s, shub LDO37 requests %s; TOP/PMIC writes refused except the S-RTC IRQ masks, no regulators registered\n",
		 pmic->chip_id, ch, pmic->rtc_ctrl, v,
		 pmic->rtc_wake ? "OPTED IN (OWNER GATE S-RTC)" : "off",
		 pmic->rtc_latch ? "on" : "off", pmic->rtc_write ? "on" : "off",
		 policy.g3d_rail ? "allowed" : "refused",
		 policy.touch_rails ? "allowed" : "refused",
		 policy.codec_rail ? "allowed" : "refused",
		 policy.shub_rail ? "allowed" : "refused");

	platform_set_drvdata(pdev, pmic);

	if (pmic->rtc_wake)
		s2mps18_irq_setup(pdev, pmic);

	ret = devm_mfd_add_devices(dev, PLATFORM_DEVID_NONE, s2mps18_acpm_cells,
				   ARRAY_SIZE(s2mps18_acpm_cells), NULL, 0, NULL);
	if (ret)
		return dev_err_probe(dev, st_fail("mfd cells", ret), "mfd cells\n");

	st_fail("bound", 0);
	WRITE_ONCE(st_pmic, pmic);
	return 0;
}

/*
 * integration-8 r1: read-only counters of the LDO34 (codec) and LDO37
 * (sensor hub) exact-rail requests. Routine on/off lines go to debug
 * level after the first 16 per rail, so this is where the totals are.
 */
static ssize_t rail_stats_show(struct device *dev, struct device_attribute *attr,
			       char *buf)
{
	return exynos_acpm_mfd_rail_stats(buf);
}
static DEVICE_ATTR_RO(rail_stats);

/* sleep-1: PMIC interrupt counters (read only) */
static ssize_t irq_stats_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct s2mps18_acpm *pmic = dev_get_drvdata(dev);

	if (!pmic)
		return -ENODEV;
	return sysfs_emit(buf, "wake_alarm %d irq_armed %d wake_lost %d events %d alarms %d fail_streak %u boot_masks %*ph\n",
			  pmic->rtc_wake, READ_ONCE(pmic->irq_ok),
			  READ_ONCE(pmic->wake_lost),
			  atomic_read(&pmic->irq_events),
			  atomic_read(&pmic->irq_alarms),
			  READ_ONCE(pmic->irq_fail_streak), 8, pmic->boot_masks);
}
static DEVICE_ATTR_RO(irq_stats);

static struct attribute *s2mps18_acpm_attrs[] = {
	&dev_attr_rail_stats.attr,
	&dev_attr_irq_stats.attr,
	NULL
};
ATTRIBUTE_GROUPS(s2mps18_acpm);

static const struct of_device_id s2mps18_acpm_of_match[] = {
	{ .compatible = "samsung,exynos9810-s2mps18-acpm" },
	{ }
};
MODULE_DEVICE_TABLE(of, s2mps18_acpm_of_match);

static struct platform_driver s2mps18_acpm_driver = {
	.driver = {
		.name = "s2mps18-acpm",
		.of_match_table = s2mps18_acpm_of_match,
		.dev_groups = s2mps18_acpm_groups,
		.pm = pm_sleep_ptr(&s2mps18_acpm_pm_ops),
		.suppress_bind_attrs = true,
	},
	.probe = s2mps18_acpm_probe,
	.shutdown = s2mps18_acpm_shutdown,
};

static int __init s2mps18_acpm_init(void)
{
	/* 106 s: after cpufreq (100 s) / devfreq (105 s), before the 120 s reboot */
	unsigned long at = msecs_to_jiffies(S2MPS18_SELFTEST_MS);
	unsigned long up = jiffies - INITIAL_JIFFIES;
	struct device_node *np;

	for_each_compatible_node(np, NULL, "samsung,exynos9810-s2mps18-acpm") {
		if (of_device_is_available(np) &&
		    of_property_read_bool(np, "samsung,pmic-selftest")) {
			queue_delayed_work(system_long_wq, &s2mps18_selftest_work,
					   at > up ? at - up : 0);
			pr_info("s2mps18-acpm: pmic selftest scheduled at ~%u s uptime\n",
				S2MPS18_SELFTEST_MS / 1000);
			of_node_put(np);
			break;
		}
	}
	return platform_driver_register(&s2mps18_acpm_driver);
}
device_initcall(s2mps18_acpm_init);

MODULE_DESCRIPTION("Samsung S2MPS18 PMIC core over Exynos9810 ACPM (read-only by default)");
MODULE_LICENSE("GPL");
