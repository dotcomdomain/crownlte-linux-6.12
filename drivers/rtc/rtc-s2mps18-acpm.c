// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung S2MPS18 RTC over the Exynos9810 ACPM PMIC transport.
 *
 * Register layout and sequences follow the 4.9 vendor driver
 * drivers/rtc/rtc-s2mps18.c (s2m_rtc_update, s2m_rtc_read_time,
 * s2m_rtc_set_time, s2m_rtc_read_alarm, s2m_rtc_set_alarm) with the
 * !CONFIG_RTC_DRV_S2MP register map of rtc-s2mp.h (SEC = 0x05).
 *
 * Default (diagnostic DT): read_time only. Nothing is written; time comes from
 * the RTC read buffer, which only refreshes on an RUDR latch. With
 * samsung,rtc-read-latch the RUDR strobe is written before each read (4.9
 * behaviour). set_time and alarm 0 exist only with samsung,rtc-write-enable.
 * Alarm 1 (power-on alarm), WTSR/SMPL, CTRL, CAPSEL and OSCCTRL are never
 * written.
 *
 * crownlte sleep-1, OWNER GATE S-RTC (Documentation/crownlte/sleep-1.md 7):
 * with samsung,rtc-wake-alarm on the PMIC node this is the alarm RTC with
 * wake alarms (alarmtimer / Android AlarmManager): alarm 0 only, every
 * alarm write read back, delivered through the PMIC interrupt (gpa0-1,
 * wake-capable). The time is still written only with rtc-write-enable.
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/mfd/samsung/s2mps18-acpm.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/rtc.h>
#include <soc/samsung/acpm_mfd.h>

struct s2mps18_rtc {
	struct device *dev;
	struct s2mps18_acpm *pmic;
	struct rtc_device *rtc;
	struct mutex lock;		/* multi-IPC RTC sequences */
	bool wake_ok;			/* r9: wake alarms wired (device_init_wakeup ok) */
};

static int s2mps18_rtc_read_time(struct device *dev, struct rtc_time *tm)
{
	struct s2mps18_rtc *info = dev_get_drvdata(dev);
	u8 d[S2MPS18_RTC_NR_TIME];
	bool latched;
	int ret;

	if (!s2mps18_acpm_rtc_mode_ok(info->pmic))
		return -EINVAL;

	mutex_lock(&info->lock);
	ret = s2mps18_acpm_rtc_read_time_regs(info->pmic, d, &latched);
	mutex_unlock(&info->lock);
	if (ret)
		return ret;
	if (!latched)
		dev_warn_once(dev, "time comes from the unlatched RTC read buffer (no samsung,rtc-read-latch): it may be stale\n");

	s2mps18_acpm_rtc_decode(d, tm);
	return rtc_valid_tm(tm);
}

/* 4.9 s2m_tm_to_data() */
static void s2mps18_rtc_encode(const struct rtc_time *tm, u8 *d)
{
	d[0] = tm->tm_sec;
	d[1] = tm->tm_min;
	d[2] = tm->tm_hour | (tm->tm_hour >= 12 ? S2MPS18_RTC_HOUR_PM : 0);
	d[3] = BIT(tm->tm_wday);
	d[4] = tm->tm_mday;
	d[5] = tm->tm_mon + 1;
	d[6] = tm->tm_year - 100;
}

/* 4.9 s2m_rtc_update(): UPDATE = update_reg | strobe, then 1-2 ms. */
static int s2mps18_rtc_strobe(struct s2mps18_rtc *info, u8 strobe)
{
	int ret;

	ret = s2mps18_acpm_rtc_write(info->pmic, S2MPS18_RTC_UPDATE,
				     info->pmic->rtc_update_base | strobe);
	if (!ret)
		usleep_range(1000, 2000);
	return ret;
}

static int s2mps18_rtc_set_time(struct device *dev, struct rtc_time *tm)
{
	struct s2mps18_rtc *info = dev_get_drvdata(dev);
	u8 d[S2MPS18_RTC_NR_TIME];
	int ret;

	if (tm->tm_year < 100 || tm->tm_year > 199)
		return -EINVAL;
	s2mps18_rtc_encode(tm, d);
	dev_info(dev, "set_time %ptR\n", tm);

	mutex_lock(&info->lock);
	ret = s2mps18_acpm_rtc_bulk_write(info->pmic, S2MPS18_RTC_SEC,
					  S2MPS18_RTC_NR_TIME, d);
	if (!ret)
		ret = s2mps18_rtc_strobe(info, S2MPS18_RTC_UPDATE_WUDR);
	mutex_unlock(&info->lock);
	return ret;
}

static int s2mps18_rtc_read_a0(struct s2mps18_rtc *info, u8 *d)
{
	int ret;

	ret = s2mps18_rtc_strobe(info, S2MPS18_RTC_UPDATE_RUDR);
	if (!ret)
		ret = s2mps18_acpm_bulk_read(info->pmic, ACPM_MFD_TYPE_RTC,
					     S2MPS18_RTC_A0SEC,
					     S2MPS18_RTC_NR_TIME, d);
	return ret;
}

/*
 * Alarm 0 write + AUDR commit, then (sleep-1) read back through an RUDR
 * latch: a mismatch is -EIO, and the caller disables the alarm.
 */
static int s2mps18_rtc_write_a0(struct s2mps18_rtc *info, const u8 *d)
{
	u8 rb[S2MPS18_RTC_NR_TIME];
	int ret;

	ret = s2mps18_acpm_rtc_bulk_write(info->pmic, S2MPS18_RTC_A0SEC,
					  S2MPS18_RTC_NR_TIME, d);
	if (!ret)
		ret = s2mps18_rtc_strobe(info, S2MPS18_RTC_UPDATE_AUDR);
	if (!ret && info->pmic->rtc_wake) {
		ret = s2mps18_rtc_read_a0(info, rb);
		if (!ret && memcmp(rb, d, sizeof(rb))) {
			dev_err(info->dev, "alarm 0 read back %*ph, wrote %*ph\n",
				S2MPS18_RTC_NR_TIME, rb, S2MPS18_RTC_NR_TIME, d);
			ret = -EIO;
		}
	}
	return ret;
}

/* After a failed alarm write: alarm 0 enables off (best effort, logged). */
static void s2mps18_rtc_a0_disable(struct s2mps18_rtc *info, const u8 *d)
{
	u8 off[S2MPS18_RTC_NR_TIME];
	int i, ret;

	for (i = 0; i < S2MPS18_RTC_NR_TIME; i++)
		off[i] = d[i] & ~S2MPS18_RTC_ALARM_EN;
	ret = s2mps18_rtc_write_a0(info, off);
	if (ret)
		dev_err(info->dev, "alarm 0 disable after a failed write failed too (%d)\n",
			ret);
}

static int s2mps18_rtc_read_alarm(struct device *dev, struct rtc_wkalrm *alrm)
{
	struct s2mps18_rtc *info = dev_get_drvdata(dev);
	u8 d[S2MPS18_RTC_NR_TIME], status2;
	int ret;

	mutex_lock(&info->lock);
	ret = s2mps18_rtc_read_a0(info, d);
	if (!ret)
		ret = s2mps18_acpm_read(info->pmic, ACPM_MFD_TYPE_PMIC,
					S2MPS18_PMIC_STATUS2, &status2);
	mutex_unlock(&info->lock);
	if (ret)
		return ret;

	s2mps18_acpm_rtc_decode(d, &alrm->time);
	alrm->enabled = !!(d[0] & S2MPS18_RTC_ALARM_EN);
	alrm->pending = !!(status2 & S2MPS18_PMIC_STATUS2_RTCA0E);
	return 0;
}

/*
 * Sol R1-S4: with wake alarms opted in, an enabled alarm is accepted only
 * while the PMIC interrupt can wake the system (armed, last wake arm OK).
 * Sol R2-S1: after a failed arm, retry it here first (balanced, clears the
 * latch on success), so a transient failure cannot keep refusing the alarm
 * that alarmtimer_suspend() programs before the PMIC suspend could retry.
 */
static bool s2mps18_rtc_wake_ok(struct s2mps18_rtc *info)
{
	if (!info->pmic->rtc_wake)
		return true;
	s2mps18_acpm_wake_recover(info->pmic);
	if (s2mps18_acpm_rtc_alarm_ok(info->pmic))
		return true;
	dev_err_ratelimited(info->dev, "enabled alarm refused: the PMIC interrupt cannot wake the system (not armed, disabled after failures, or wake arm failed)\n");
	return false;
}

/* 4.9 s2m_rtc_set_alarm() with alarm_check: disable, commit, then enable. */
static int s2mps18_rtc_set_alarm(struct device *dev, struct rtc_wkalrm *alrm)
{
	struct s2mps18_rtc *info = dev_get_drvdata(dev);
	u8 d[S2MPS18_RTC_NR_TIME];
	int i, ret;

	if (alrm->time.tm_year < 100 || alrm->time.tm_year > 199)
		return -EINVAL;
	if (alrm->enabled && !s2mps18_rtc_wake_ok(info))
		return -EIO;
	s2mps18_rtc_encode(&alrm->time, d);
	dev_info(dev, "set_alarm %ptR enabled=%d\n", &alrm->time, alrm->enabled);

	mutex_lock(&info->lock);
	ret = s2mps18_rtc_write_a0(info, d);
	if (!ret && alrm->enabled) {
		for (i = 0; i < S2MPS18_RTC_NR_TIME; i++)
			d[i] |= S2MPS18_RTC_ALARM_EN;
		ret = s2mps18_rtc_write_a0(info, d);
	}
	if (ret && info->pmic->rtc_wake)
		s2mps18_rtc_a0_disable(info, d);
	mutex_unlock(&info->lock);
	return ret;
}

static int s2mps18_rtc_alarm_irq_enable(struct device *dev, unsigned int enabled)
{
	struct s2mps18_rtc *info = dev_get_drvdata(dev);
	u8 d[S2MPS18_RTC_NR_TIME];
	int i, ret;

	if (enabled && !s2mps18_rtc_wake_ok(info))
		return -EIO;

	mutex_lock(&info->lock);
	ret = s2mps18_rtc_read_a0(info, d);
	if (!ret) {
		for (i = 0; i < S2MPS18_RTC_NR_TIME; i++) {
			if (enabled)
				d[i] |= S2MPS18_RTC_ALARM_EN;
			else
				d[i] &= ~S2MPS18_RTC_ALARM_EN;
		}
		ret = s2mps18_rtc_write_a0(info, d);
		if (ret && enabled && info->pmic->rtc_wake)
			s2mps18_rtc_a0_disable(info, d);
	}
	mutex_unlock(&info->lock);
	return ret;
}

static const struct rtc_class_ops s2mps18_rtc_ro_ops = {
	.read_time = s2mps18_rtc_read_time,
};

/* sleep-1 wake alarms without time writes (no rtc-write-enable) */
static const struct rtc_class_ops s2mps18_rtc_alarm_ops = {
	.read_time = s2mps18_rtc_read_time,
	.read_alarm = s2mps18_rtc_read_alarm,
	.set_alarm = s2mps18_rtc_set_alarm,
	.alarm_irq_enable = s2mps18_rtc_alarm_irq_enable,
};

/* From the PMIC interrupt thread: 4.9 s2m_rtc_alarm_irq() */
static void s2mps18_rtc_alarm_event(void *data)
{
	struct s2mps18_rtc *info = data;

	pm_wakeup_event(info->dev, 500);
	rtc_update_irq(info->rtc, 1, RTC_IRQF | RTC_AF);
}

/* Sol R1-S6: clears the handler and waits for a running IRQ thread. */
static void s2mps18_rtc_alarm_unhook(void *data)
{
	struct s2mps18_rtc *info = data;

	s2mps18_acpm_set_alarm_handler(info->pmic, NULL, NULL);
}

static const struct rtc_class_ops s2mps18_rtc_rw_ops = {
	.read_time = s2mps18_rtc_read_time,
	.set_time = s2mps18_rtc_set_time,
	.read_alarm = s2mps18_rtc_read_alarm,
	.set_alarm = s2mps18_rtc_set_alarm,
	.alarm_irq_enable = s2mps18_rtc_alarm_irq_enable,
};

static int s2mps18_rtc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct s2mps18_acpm *pmic = dev_get_drvdata(dev->parent);
	struct s2mps18_rtc *info;
	int ret;

	if (!pmic)
		return -EPROBE_DEFER;

	info = devm_kzalloc(dev, sizeof(*info), GFP_KERNEL);
	if (!info)
		return -ENOMEM;
	info->dev = dev;
	info->pmic = pmic;
	mutex_init(&info->lock);
	platform_set_drvdata(pdev, info);

	if (!s2mps18_acpm_rtc_mode_ok(pmic))
		dev_warn(dev, "RTC CTRL=%#04x is not binary 24 h (4.9 would reinitialise it): reads will fail\n",
			 pmic->rtc_ctrl);

	info->rtc = devm_rtc_allocate_device(dev);
	if (IS_ERR(info->rtc))
		return PTR_ERR(info->rtc);

	info->rtc->ops = pmic->rtc_write ? &s2mps18_rtc_rw_ops :
			 pmic->rtc_wake ? &s2mps18_rtc_alarm_ops :
			 &s2mps18_rtc_ro_ops;
	info->rtc->range_min = RTC_TIMESTAMP_BEGIN_2000;
	info->rtc->range_max = RTC_TIMESTAMP_END_2099;
	clear_bit(RTC_FEATURE_UPDATE_INTERRUPT, info->rtc->features);
	if (!pmic->rtc_write && !pmic->rtc_wake)
		clear_bit(RTC_FEATURE_ALARM, info->rtc->features);

	/*
	 * sleep-1: alarms that wake the system need the PMIC interrupt. The
	 * alarmtimer only uses an RTC whose parent may wake, so the cell is
	 * wake-capable only when the interrupt is armed.
	 */
	if (pmic->rtc_wake && s2mps18_acpm_rtc_alarm_ok(pmic)) {
		s2mps18_acpm_set_alarm_handler(pmic, s2mps18_rtc_alarm_event, info);
		ret = devm_add_action_or_reset(dev, s2mps18_rtc_alarm_unhook, info);
		if (ret)
			return ret;
		/* r9 (Sol R1-S4): keep the RTC for time reads, never claim wired alarms */
		ret = device_init_wakeup(dev, true);
		if (ret) {
			/*
			 * r10 (Sol R2-S12): no alarm feature, the callback
			 * unhooked, no wake capability; time reads (and
			 * opted-in time writes) stay.
			 */
			dev_err(dev, "device_init_wakeup failed (%d): no wake alarms from this RTC\n", ret);
			device_init_wakeup(dev, false);
			devm_release_action(dev, s2mps18_rtc_alarm_unhook, info);
			clear_bit(RTC_FEATURE_ALARM, info->rtc->features);
			info->wake_ok = false;
		} else {
			info->wake_ok = true;
		}
	} else if (pmic->rtc_wake) {
		dev_err(dev, "wake alarm opted in but the PMIC interrupt is not armed: alarms are set but not delivered\n");
	}

	ret = devm_rtc_register_device(info->rtc);
	if (ret)
		return ret;
	/* For the core's self-test; both drivers are built in and unbind-proof. */
	WRITE_ONCE(pmic->rtc, info->rtc);

	dev_info(dev, "%s: read_time%s%s\n", dev_name(&info->rtc->dev),
		 pmic->rtc_write ? " + set_time + alarm 0" :
		 pmic->rtc_wake ? " + alarm 0 (no set_time)" :
		 pmic->rtc_latch ? " only, RUDR latch on" :
		 " only, no writes (buffer not latched)",
		 !pmic->rtc_write && !pmic->rtc_wake ? "" :
		 s2mps18_acpm_rtc_alarm_ok(pmic) && info->wake_ok ?
		 ", wake alarms through the PMIC interrupt (OWNER GATE S-RTC)" :
		 ", alarm IRQ NOT wired: alarms are not delivered");
	return 0;
}

static struct platform_driver s2mps18_rtc_driver = {
	.driver = {
		.name = "s2mps18-acpm-rtc",
		.suppress_bind_attrs = true,
	},
	.probe = s2mps18_rtc_probe,
};
builtin_platform_driver(s2mps18_rtc_driver);

MODULE_DESCRIPTION("Samsung S2MPS18 RTC over Exynos9810 ACPM");
MODULE_LICENSE("GPL");
