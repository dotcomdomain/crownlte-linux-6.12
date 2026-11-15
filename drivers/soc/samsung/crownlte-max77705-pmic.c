// SPDX-License-Identifier: GPL-2.0
/*
 * crownlte (Galaxy Note9) MAX77705 PMIC block (I2C 0x66): haptic motor and
 * notification RGB LED, hardware stage hw1 (Documentation/crownlte/
 * hardware-survey.md, sections "vibration motor" and "notification LED").
 *
 * 4.9 sources: drivers/motor/max77705_haptic.c + sec_haptic.c (timed_output
 * "vibrator", PWM channel 1 on gpp3-1, MCONFIG/MAINCTRL1 bits, SSP motor
 * callback) and drivers/leds/leds-max77705-rgb.c (/sys/class/sec/led:
 * led_blink, led_pattern, led_brightness, led_lowpower, led_r/g/b).
 *
 * Every MAX77705 register write is a NEW PMIC write, so each function sits
 * behind its own owner gate, a DT property in its child node:
 *
 *   haptic { samsung,g-haptic-armed; }   gate G-HAPTIC
 *   rgb    { samsung,g-led-armed; }      gate G-LED
 *
 * Without the property the function registers nothing (no timed_output
 * class, no /sys/class/sec/led) and the driver writes nothing: the probe
 * only reads the PMIC ID and the registers the functions would touch, and
 * prints one "hw1 selftest:" line. All writes go through mx_update(), which
 * takes a function id and refuses unless that function's gate is open and
 * (reg, mask) is on that function's allow-list; every write is read back.
 * The raw SMBus write calls are poisoned after mx_update().
 *
 * Haptic writes (4.9 max77705_haptic_init_reg/_i2c): MAINCTRL1 0x02 bit 7
 * BIASEN set; MCONFIG 0x10 bit 7 MOTOR_LRA set, bit 1 DIVIDER_128 set,
 * bit 6 MOTOR_EN set while vibrating, cleared otherwise. Plus the AP PWM
 * timer 1 (SoC, not PMIC) and the gpg1-7 motor boost enable line driven
 * high (4.9 pinctrl "motor-boost-en"), both only once G-HAPTIC is open.
 *
 * LED writes (4.9 leds-max77705-rgb): LEDEN 0x30, LED1BRT..LED3BRT
 * 0x32..0x34 (red, green, blue; LED0 = white is unused as in 4.9), LEDRMP
 * 0x36, LEDBLNK 0x38. Currents are clamped to 0xff (4.9 truncated larger
 * values to u8; see hardware-survey.md).
 *
 * int13-fix B1: this driver is the ONE owner of 0x66 (its DT client exists
 * from the adapter registration on, so no other driver can create a client
 * there). Others go through include/soc/samsung/crownlte-max77705-pmic.h:
 * the PMIC ID/REV cached at the start of probe (the read-only battery
 * monitor), single reads under io_lock, and, for hw-4's gate G-USBC-IRQ
 * (samsung,g-usbc-irq-armed on the MAX77705 USB-C node), the top-level
 * INTSRC_MASK 0x23 through mx_update() like every other write here.
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/hrtimer.h>
#include <linux/i2c.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pm.h>
#include <linux/pwm.h>
#include <soc/samsung/crownlte-max77705-pmic.h>
#include <linux/slab.h>
#include <linux/ssp_motorcallback.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>
#include <linux/crownlte_sec_class.h>
#include <soc/samsung/crownlte_loglimit.h>

#define MX_REG_PMICID1		0x00
#define MX_REG_PMICREV		0x01
#define MX_REG_MAINCTRL1	0x02
#define MX_REG_MCONFIG		0x10
#define MX_REG_LEDEN		0x30
#define MX_REG_LED0BRT		0x31
#define MX_REG_LEDRMP		0x36
#define MX_REG_LEDBLNK		0x38

#define MX_BIASEN		BIT(7)
#define MX_MOTOR_LRA		BIT(7)
#define MX_MOTOR_EN		BIT(6)
#define MX_DIVIDER_128		BIT(1)

#define MX_MAX_INTENSITY	10000
#define MX_IO_TRIES		3

#define MX_REG_INTSRC_MASK	0x23	/* hw-4 G-USBC-IRQ: top-level mask */

enum mx_func { MX_HAPTIC, MX_LED, MX_USBC_IRQ, MX_NFUNC };

static const char *const mx_gate_name[MX_NFUNC] = { "G-HAPTIC", "G-LED", "G-USBC-IRQ" };

struct mx_allow {
	enum mx_func func;
	u8 reg;
	u8 mask;
};

/* the complete set of MAX77705 writes this driver can ever make */
static const struct mx_allow mx_allow[] = {
	{ MX_HAPTIC, MX_REG_MAINCTRL1, MX_BIASEN },
	{ MX_HAPTIC, MX_REG_MCONFIG, MX_MOTOR_LRA | MX_MOTOR_EN | MX_DIVIDER_128 },
	{ MX_LED, MX_REG_LEDEN, 0xff },
	{ MX_LED, MX_REG_LED0BRT + 1, 0xff },	/* red */
	{ MX_LED, MX_REG_LED0BRT + 2, 0xff },	/* green */
	{ MX_LED, MX_REG_LED0BRT + 3, 0xff },	/* blue */
	{ MX_LED, MX_REG_LEDRMP, 0xff },
	{ MX_LED, MX_REG_LEDBLNK, 0xff },
	/* int13-fix B1: hw-4's interrupt mask setup/restore (exact saved values) */
	{ MX_USBC_IRQ, MX_REG_INTSRC_MASK, 0xff },
};

struct mx_haptic {
	struct mx_pmic *mx;
	struct pwm_device *pwm;
	struct pinctrl *pinctrl;
	struct device *to_dev;		/* /sys/class/timed_output/vibrator */
	struct hrtimer timer;
	struct work_struct off_work;
	struct delayed_work retry_work;	/* EN-off not confirmed: retry */
	struct mutex lock;		/* state below + all haptic I/O */
	u32 period;			/* ns */
	u32 max_duty;			/* ns */
	u32 max_timeout;		/* ms */
	u32 intensity;			/* 0..10000 */
	u32 timeout;			/* ms of the current run */
	ktime_t end;			/* when the current run ends */
	bool on;			/* MOTOR_EN set by us / PWM driving */
	bool off_owed;			/* EN-off not confirmed yet */
	unsigned int retry_ms;
	bool dead;			/* removing/suspended: no new runs */
	/*
	 * Probe failed after this object took ownership of the motor state:
	 * never registered, never runs; it only keeps retrying MOTOR_EN off
	 * (off_owed) and refusing suspend until that is confirmed.
	 */
	bool quarantined;
};

struct mx_led {
	struct mx_pmic *mx;
	struct device *sec_dev;		/* /sys/class/sec/led */
	struct mutex lock;
	u32 normal_current;
	u32 low_current;
	u32 ratio[4];			/* index RED..BLUE (1..3) used */
	u32 ratio_low[4];
	u8 dynamic_current;
	u8 lowpower;
	unsigned int pattern;
	bool touched;			/* we wrote LED state this boot */
};

struct mx_pmic {
	struct i2c_client *client;
	struct mutex io_lock;		/* read-modify-write of one register */
	bool gate[MX_NFUNC];
	struct mx_haptic *haptic;
	struct mx_led *led;
};

static struct crownlte_loglimit mx_haptic_ll =
	CROWNLTE_LOGLIMIT_INIT("max77705 haptic runs", 32);
static struct crownlte_loglimit mx_led_ll =
	CROWNLTE_LOGLIMIT_INIT("max77705 led updates", 32);

/* ---- register I/O ---- */

static int mx_read(struct mx_pmic *mx, u8 reg, u8 *val)
{
	int i, ret = -EIO;

	for (i = 0; i < MX_IO_TRIES; i++) {
		ret = i2c_smbus_read_byte_data(mx->client, reg);
		if (ret >= 0) {
			*val = ret;
			return 0;
		}
		usleep_range(1000, 2000);
	}
	return ret;
}

static const struct mx_allow *mx_allowed(enum mx_func f, u8 reg)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(mx_allow); i++)
		if (mx_allow[i].func == f && mx_allow[i].reg == reg)
			return &mx_allow[i];
	return NULL;
}

/*
 * The only write path. Read, merge, write only if changed, read back.
 * Returns 0 only when the register reads back with (val & mask).
 */
static int mx_update(struct mx_pmic *mx, enum mx_func f, u8 reg, u8 mask, u8 val)
{
	const struct mx_allow *a = mx_allowed(f, reg);
	u8 old, now;
	int ret, i;

	if (f >= MX_NFUNC || !mx->gate[f]) {
		dev_err_ratelimited(&mx->client->dev,
				    "write 0x%02x refused: gate %s closed\n", reg,
				    f < MX_NFUNC ? mx_gate_name[f] : "?");
		return -EPERM;
	}
	if (!a || (mask & ~a->mask) || !mask) {
		dev_err_ratelimited(&mx->client->dev,
				    "write 0x%02x mask 0x%02x refused: not on the %s list\n",
				    reg, mask, mx_gate_name[f]);
		return -EPERM;
	}

	mutex_lock(&mx->io_lock);
	ret = mx_read(mx, reg, &old);
	if (ret)
		goto out;
	now = (old & ~mask) | (val & mask);
	if (now != old) {
		for (i = 0; i < MX_IO_TRIES; i++) {
			ret = i2c_smbus_write_byte_data(mx->client, reg, now);
			if (!ret)
				break;
			usleep_range(1000, 2000);
		}
		if (ret)
			goto out;
	}
	ret = mx_read(mx, reg, &old);
	if (!ret && (old & mask) != (val & mask))
		ret = -EIO;
out:
	mutex_unlock(&mx->io_lock);
	if (ret)
		dev_err_ratelimited(&mx->client->dev,
				    "write 0x%02x mask 0x%02x val 0x%02x failed: %d\n",
				    reg, mask, val, ret);
	return ret;
}

#pragma GCC poison i2c_smbus_write_byte i2c_smbus_write_byte_data
#pragma GCC poison i2c_smbus_write_word_data i2c_smbus_write_block_data
#pragma GCC poison i2c_smbus_write_i2c_block_data i2c_master_send i2c_transfer

/* ---- int13-fix B1: the 0x66 owner API (crownlte-max77705-pmic.h) ---- */

/*
 * mx_owner: the bound instance (NULL before its probe completed and after
 * remove). The ID/REV cache lives outside it: it is published right after
 * the first reads of probe and stays valid for the boot, so a later probe
 * step that defers or fails never leaves a consumer waiting. Lock order:
 * mx_owner_lock -> mx->io_lock.
 */
static DEFINE_MUTEX(mx_owner_lock);
static struct mx_pmic *mx_owner;
static int mx_id_ret = -EPROBE_DEFER;
static u8 mx_id, mx_rev;

bool crownlte_max77705_pmic_present(void)
{
	struct device_node *np;

	for_each_compatible_node(np, NULL, "samsung,crownlte-max77705-pmic") {
		if (of_device_is_available(np)) {
			of_node_put(np);
			return true;
		}
	}
	return false;
}
EXPORT_SYMBOL_GPL(crownlte_max77705_pmic_present);

int crownlte_max77705_pmic_id(u8 *id, u8 *rev)
{
	int ret;

	mutex_lock(&mx_owner_lock);
	ret = mx_id_ret;
	if (!ret) {
		*id = mx_id;
		*rev = mx_rev;
	}
	mutex_unlock(&mx_owner_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(crownlte_max77705_pmic_id);

int crownlte_max77705_pmic_read(u8 reg, u8 *val)
{
	int ret = -EPROBE_DEFER;

	mutex_lock(&mx_owner_lock);
	if (mx_owner) {
		mutex_lock(&mx_owner->io_lock);
		ret = mx_read(mx_owner, reg, val);
		mutex_unlock(&mx_owner->io_lock);
	}
	mutex_unlock(&mx_owner_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(crownlte_max77705_pmic_read);

int crownlte_max77705_pmic_usbc_irq_mask(u8 mask, u8 val, u8 *before, u8 *after)
{
	int ret = -EPROBE_DEFER, r;

	mutex_lock(&mx_owner_lock);
	if (mx_owner) {
		mutex_lock(&mx_owner->io_lock);
		ret = mx_read(mx_owner, MX_REG_INTSRC_MASK, before);
		mutex_unlock(&mx_owner->io_lock);
		if (!ret)
			ret = mx_update(mx_owner, MX_USBC_IRQ, MX_REG_INTSRC_MASK, mask, val);
		mutex_lock(&mx_owner->io_lock);
		r = mx_read(mx_owner, MX_REG_INTSRC_MASK, after);
		mutex_unlock(&mx_owner->io_lock);
		ret = ret ?: r;
	}
	mutex_unlock(&mx_owner_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(crownlte_max77705_pmic_usbc_irq_mask);

/* hw-4's gate G-USBC-IRQ lives on the MAX77705 USB-C node */
static bool mx_usbc_irq_gate(void)
{
	struct device_node *np;
	bool armed = false;

	for_each_compatible_node(np, NULL, "samsung,exynos9810-max77705-muic")
		if (of_device_is_available(np) &&
		    of_property_read_bool(np, "samsung,g-usbc-irq-armed"))
			armed = true;
	return armed;
}

/* ---- haptic ---- */

static int mx_haptic_pwm(struct mx_haptic *h, u32 duty)
{
	struct pwm_state st;

	pwm_init_state(h->pwm, &st);
	st.period = h->period;
	st.duty_cycle = duty;
	st.polarity = PWM_POLARITY_NORMAL;
	/* 4.9: duty == period/2 means no drive: the PWM is disabled */
	st.enabled = duty != h->period / 2;
	return pwm_apply_might_sleep(h->pwm, &st);
}

/* 4.9 sec_haptic_set_intensity() */
static u32 mx_haptic_duty(struct mx_haptic *h, u32 intensity)
{
	u32 half = h->period / 2;

	if (intensity >= MX_MAX_INTENSITY)
		return h->max_duty;
	if (!intensity)
		return half;
	return half + (u32)(((u64)(h->max_duty - half) * intensity) / MX_MAX_INTENSITY);
}

/* 4.9 max77705_haptic_init_reg(): BIASEN, LRA, DIVIDER_128 (EN cleared at probe) */
static int mx_haptic_init_regs(struct mx_haptic *h, bool clear_en)
{
	struct mx_pmic *mx = h->mx;
	int ret;

	ret = mx_update(mx, MX_HAPTIC, MX_REG_MAINCTRL1, MX_BIASEN, MX_BIASEN);
	if (!ret && clear_en)
		ret = mx_update(mx, MX_HAPTIC, MX_REG_MCONFIG, MX_MOTOR_EN, 0);
	if (!ret)
		ret = mx_update(mx, MX_HAPTIC, MX_REG_MCONFIG,
				MX_MOTOR_LRA | MX_DIVIDER_128,
				MX_MOTOR_LRA | MX_DIVIDER_128);
	return ret;
}

/*
 * PWM running at exactly period/2: the zero point of the 4.9 drive model
 * (sec_haptic_set_intensity(): duty = period/2 + (max_duty - period/2) *
 * intensity / 10000, intensity -10000..10000, so the external-PWM drive is
 * bidirectional around 50 %). A stopped PWM leaves TOUT1 at a static level,
 * i.e. 0 % or 100 % duty = full drive in one direction by the same model.
 * See hardware-survey.md 2.3 for why this is the best available fail-safe
 * and what it does not prove.
 */
static int mx_haptic_pwm_neutral(struct mx_haptic *h)
{
	struct pwm_state st;

	pwm_init_state(h->pwm, &st);
	st.period = h->period;
	st.duty_cycle = h->period / 2;
	st.polarity = PWM_POLARITY_NORMAL;
	st.enabled = true;
	return pwm_apply_might_sleep(h->pwm, &st);
}

/*
 * Stop, 4.9 order: MOTOR_EN off, then duty period/2 (PWM off). If the EN
 * clear cannot be confirmed, the PWM keeps running at exactly period/2 and
 * a retry is scheduled until it is confirmed. Called with h->lock held.
 */
static void mx_haptic_stop_locked(struct mx_haptic *h)
{
	int ret;

	setSensorCallback(false, 0);
	ret = mx_update(h->mx, MX_HAPTIC, MX_REG_MCONFIG, MX_MOTOR_EN, 0);
	if (ret) {
		if (mx_haptic_pwm_neutral(h))
			dev_err(&h->mx->client->dev,
				"haptic: MOTOR_EN off and neutral PWM both failed\n");
		h->off_owed = true;
		if (!h->retry_ms)
			h->retry_ms = 100;
		dev_err(&h->mx->client->dev,
			"haptic: MOTOR_EN off not confirmed (%d), neutral PWM, retry in %u ms\n",
			ret, h->retry_ms);
		mod_delayed_work(system_wq, &h->retry_work,
				 msecs_to_jiffies(h->retry_ms));
		h->retry_ms = min(h->retry_ms * 2, 5000U);
		return;
	}
	if (mx_haptic_pwm(h, h->period / 2))
		dev_err(&h->mx->client->dev, "haptic: PWM off failed\n");
	if (h->off_owed && h->quarantined)
		dev_err(&h->mx->client->dev,
			"haptic: MOTOR_EN off confirmed; vibrator stays unregistered this boot\n");
	h->off_owed = false;
	h->retry_ms = 0;
	h->on = false;
}

static void mx_haptic_retry(struct work_struct *work)
{
	struct mx_haptic *h = container_of(to_delayed_work(work),
					   struct mx_haptic, retry_work);

	mutex_lock(&h->lock);
	if (h->off_owed)
		mx_haptic_stop_locked(h);
	mutex_unlock(&h->lock);
}

static enum hrtimer_restart mx_haptic_timer(struct hrtimer *t)
{
	struct mx_haptic *h = container_of(t, struct mx_haptic, timer);

	queue_work(system_highpri_wq, &h->off_work);
	return HRTIMER_NORESTART;
}

static void mx_haptic_off_work(struct work_struct *work)
{
	struct mx_haptic *h = container_of(work, struct mx_haptic, off_work);

	mutex_lock(&h->lock);
	/* a newer run restarted the timer: it owns the stop */
	if (h->on && !hrtimer_active(&h->timer) &&
	    ktime_compare(ktime_get(), h->end) >= 0)
		mx_haptic_stop_locked(h);
	mutex_unlock(&h->lock);
}

/* 4.9 timed_output_enable() */
static int mx_haptic_run(struct mx_haptic *h, u32 ms)
{
	struct device *dev = &h->mx->client->dev;
	int ret;

	mutex_lock(&h->lock);
	hrtimer_cancel(&h->timer);
	if (h->dead || h->quarantined) {
		mutex_unlock(&h->lock);
		return -ESHUTDOWN;
	}
	ms = min(ms, h->max_timeout);
	if (!ms) {
		mx_haptic_stop_locked(h);
		mutex_unlock(&h->lock);
		return 0;
	}

	h->timeout = ms;
	/*
	 * Intensity 0: 4.9 set MOTOR_EN with the PWM stopped (a static TOUT1
	 * level). Run the neutral 50 % PWM instead, the zero point of the 4.9
	 * drive model; this is also the owner's on-hardware check that the
	 * stop fail-safe really is no drive (hardware-survey.md 2.3).
	 */
	if (!h->intensity)
		ret = mx_haptic_pwm_neutral(h);
	else
		ret = mx_haptic_pwm(h, mx_haptic_duty(h, h->intensity));
	if (!ret)
		ret = mx_update(h->mx, MX_HAPTIC, MX_REG_MCONFIG, MX_MOTOR_EN,
				MX_MOTOR_EN);
	if (ret) {
		dev_err(dev, "haptic: start failed (%d), stopping\n", ret);
		h->on = true;	/* make the stop path run fully */
		mx_haptic_stop_locked(h);
		mutex_unlock(&h->lock);
		return ret;
	}
	h->on = true;
	/* MOTOR_EN just confirmed: a pending stop retry is obsolete */
	h->off_owed = false;
	h->retry_ms = 0;
	cancel_delayed_work(&h->retry_work);
	if (h->intensity > 0)
		setSensorCallback(true, ms);
	h->end = ktime_add_ms(ktime_get(), ms);
	hrtimer_start(&h->timer, ms_to_ktime(ms), HRTIMER_MODE_REL);
	if (crownlte_loglimit(&mx_haptic_ll))
		dev_info(dev, "haptic: %u ms, intensity %u, duty %u/%u ns\n", ms,
			 h->intensity, mx_haptic_duty(h, h->intensity), h->period);
	mutex_unlock(&h->lock);
	return 0;
}

static ssize_t enable_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct mx_haptic *h = dev_get_drvdata(dev);
	s64 left = 0;

	if (hrtimer_active(&h->timer))
		left = ktime_to_ms(hrtimer_get_remaining(&h->timer));
	return sysfs_emit(buf, "%lld\n", max_t(s64, left, 0));
}

static ssize_t enable_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct mx_haptic *h = dev_get_drvdata(dev);
	u32 ms;
	int ret = kstrtou32(buf, 0, &ms);

	if (ret)
		return ret;
	ret = mx_haptic_run(h, ms);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(enable);

static ssize_t intensity_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct mx_haptic *h = dev_get_drvdata(dev);

	return sysfs_emit(buf, "intensity: %u\n", READ_ONCE(h->intensity));
}

/* 4.9 intensity_store(): 0..10000, applies to the next run */
static ssize_t intensity_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct mx_haptic *h = dev_get_drvdata(dev);
	u32 v;
	int ret = kstrtou32(buf, 0, &v);

	if (ret)
		return ret;
	if (v > MX_MAX_INTENSITY)
		return -EINVAL;
	mutex_lock(&h->lock);
	h->intensity = v;
	mutex_unlock(&h->lock);
	return count;
}
static DEVICE_ATTR_RW(intensity);

static struct attribute *mx_to_attrs[] = {
	&dev_attr_enable.attr,
	&dev_attr_intensity.attr,
	NULL,
};
ATTRIBUTE_GROUPS(mx_to);

static const struct class mx_timed_output_class = {
	.name = "timed_output",
};

static int mx_haptic_parse(struct device *dev, struct device_node *np,
			   struct mx_haptic *h)
{
	u32 period, duty;
	int ret;

	ret = of_property_read_u32(np, "haptic,max_timeout", &h->max_timeout);
	if (!ret)
		ret = of_property_read_u32_index(np, "haptic,period", 0, &period);
	if (!ret)
		ret = of_property_read_u32_index(np, "haptic,duty", 0, &duty);
	if (ret)
		return dev_err_probe(dev, ret, "haptic: 4.9 properties missing\n");
	/* period 48828 ns, duty 40527 ns on crownlte; refuse nonsense */
	if (period < 10000 || period > 1000000 || duty <= period / 2 ||
	    duty > period || !h->max_timeout || h->max_timeout > 60000)
		return dev_err_probe(dev, -EINVAL,
				     "haptic: bad period %u duty %u timeout %u\n",
				     period, duty, h->max_timeout);
	h->period = period;
	h->max_duty = duty;
	h->intensity = MX_MAX_INTENSITY;	/* 4.9 probe default */
	return 0;
}

static int mx_haptic_probe(struct mx_pmic *mx, struct device_node *np)
{
	struct device *dev = &mx->client->dev;
	struct pinctrl_state *ps;
	struct mx_haptic *h;
	int ret;

	h = devm_kzalloc(dev, sizeof(*h), GFP_KERNEL);
	if (!h)
		return -ENOMEM;
	h->mx = mx;
	mutex_init(&h->lock);
	hrtimer_init(&h->timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	h->timer.function = mx_haptic_timer;
	INIT_WORK(&h->off_work, mx_haptic_off_work);
	INIT_DELAYED_WORK(&h->retry_work, mx_haptic_retry);

	ret = mx_haptic_parse(dev, np, h);
	if (ret)
		return ret;

	h->pwm = devm_pwm_get(dev, "vibrator");
	if (IS_ERR(h->pwm))
		return dev_err_probe(dev, PTR_ERR(h->pwm), "haptic: no PWM\n");

	/* gpp3-1 TOUT1 + gpg1-7 boost enable high, only now that the gate is open */
	h->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(h->pinctrl))
		return dev_err_probe(dev, PTR_ERR(h->pinctrl), "haptic: pinctrl\n");
	ps = pinctrl_lookup_state(h->pinctrl, "haptic");
	if (IS_ERR(ps))
		return dev_err_probe(dev, PTR_ERR(ps), "haptic: no \"haptic\" pin state\n");

	/*
	 * Everything above only looked things up (and may defer). From here on
	 * this object owns the motor state: it is published before the first
	 * hardware change and stays (quarantined, gate kept open for the EN
	 * clear only) until MOTOR_EN off is confirmed, whatever fails.
	 */
	h->quarantined = true;
	mx->haptic = h;

	mutex_lock(&h->lock);
	/* 1. neutral PWM running, 2. pins: the chip input sees exactly 50 % */
	ret = mx_haptic_pwm_neutral(h);
	if (ret)
		dev_err(dev, "haptic: neutral PWM failed: %d\n", ret);
	else {
		ret = pinctrl_select_state(h->pinctrl, ps);
		if (ret)
			dev_err(dev, "haptic: pin state failed: %d\n", ret);
	}
	/* 3. MOTOR_EN off first, whatever happened above (4.9 cleared it at probe) */
	h->on = true;			/* make the stop path run fully */
	mx_haptic_stop_locked(h);	/* on failure: off_owed, neutral PWM, retry */
	if (h->off_owed) {
		mutex_unlock(&h->lock);
		dev_err(dev, "haptic: MOTOR_EN off unconfirmed at probe: quarantined, retrying, suspend refused\n");
		return ret ? ret : -EIO;
	}
	/* MOTOR_EN is confirmed off and the PWM is stopped from here on */
	if (!ret) {
		/* 4. BIASEN, MOTOR_LRA, DIVIDER_128 (4.9 init_reg) */
		ret = mx_haptic_init_regs(h, false);
		if (ret)
			dev_err(dev, "haptic: register init failed: %d\n", ret);
	}
	mutex_unlock(&h->lock);
	if (ret)
		goto release;

	ret = class_register(&mx_timed_output_class);
	if (ret) {
		dev_err(dev, "haptic: timed_output class: %d\n", ret);
		goto release;
	}
	/*
	 * No parent, as 4.9: the vendor SELinux policy labels
	 * /sys/devices/virtual/timed_output/vibrator/<attr> (sysfs_vibrator).
	 */
	h->to_dev = device_create_with_groups(&mx_timed_output_class, NULL,
					      MKDEV(0, 0), h, mx_to_groups,
					      "vibrator");
	if (IS_ERR(h->to_dev)) {
		ret = PTR_ERR(h->to_dev);
		h->to_dev = NULL;
		class_unregister(&mx_timed_output_class);
		dev_err(dev, "haptic: timed_output device: %d\n", ret);
		goto release;
	}
	mutex_lock(&h->lock);
	h->quarantined = false;
	mutex_unlock(&h->lock);
	return 0;

release:
	/*
	 * MOTOR_EN is confirmed off and the PWM stopped: nothing is owed, the
	 * object can be dropped. The pins stay in the 4.9 boot state (TOUT1,
	 * boost enable high), which 4.9 applied unconditionally.
	 */
	mx->haptic = NULL;
	return ret;
}

static void mx_haptic_quiesce(struct mx_haptic *h, bool dead)
{
	mutex_lock(&h->lock);
	h->dead = dead;
	mutex_unlock(&h->lock);
	hrtimer_cancel(&h->timer);
	cancel_work_sync(&h->off_work);
	mutex_lock(&h->lock);
	if (h->on || h->off_owed)
		mx_haptic_stop_locked(h);
	mutex_unlock(&h->lock);
}

static void mx_haptic_remove(struct mx_haptic *h)
{
	if (h->to_dev) {			/* no new stores */
		device_unregister(h->to_dev);
		class_unregister(&mx_timed_output_class);
		h->to_dev = NULL;
	}
	mx_haptic_quiesce(h, true);
	/* the retry work may re-arm itself only while off is owed */
	cancel_delayed_work_sync(&h->retry_work);
	if (h->off_owed)
		dev_err(&h->mx->client->dev,
			"haptic: removed with MOTOR_EN off unconfirmed\n");
}

/* ---- notification LED ---- */

enum { MX_WHITE, MX_RED, MX_GREEN, MX_BLUE };
enum { LED_DISABLE, LED_ALWAYS_ON, LED_BLINK };

/* 4.9 LEDBLNK_ON/OFF */
static u8 mx_blnk_on(unsigned int t)
{
	return t < 100 ? 0 : t < 500 ? t / 100 - 1 : t < 3250 ? (t - 500) / 250 + 4 : 15;
}

static u8 mx_blnk_off(unsigned int t)
{
	return t < 1 ? 0 : t < 500 ? 1 : t < 5000 ? t / 500 :
	       t < 8000 ? (t - 5000) / 1000 + 10 :
	       t < 12000 ? (t - 8000) / 2000 + 13 : 15;
}

static int mx_led_blink(struct mx_led *l, unsigned int on, unsigned int off)
{
	return mx_update(l->mx, MX_LED, MX_REG_LEDBLNK, 0xff,
			 (mx_blnk_on(on) << 4) | mx_blnk_off(off));
}

/* 4.9 max77705_rgb_ramp() */
static int mx_led_ramp(struct mx_led *l, int up, int down)
{
	up = up <= 800 ? up / 100 : ((up - 800) * 2 + 800) / 100;
	down = down <= 800 ? down / 100 : ((down - 800) * 2 + 800) / 100;
	return mx_update(l->mx, MX_LED, MX_REG_LEDRMP, 0xff,
			 (u8)((clamp(down, 0, 15)) | (clamp(up, 0, 15) << 4)));
}

/* 4.9 max77705_rgb_set_state(): ratio, current, then the 2-bit LEDEN state */
static int mx_led_set_state(struct mx_led *l, int n, unsigned int br, u8 state)
{
	int ret;

	if (br) {
		br = br * (l->lowpower ? l->ratio_low[n] : l->ratio[n]) / 100;
		br = clamp(br, 1U, 0xffU);
	}
	if (!br)
		ret = mx_update(l->mx, MX_LED, MX_REG_LEDEN, 3 << (2 * n), 0);
	else
		ret = mx_update(l->mx, MX_LED, MX_REG_LED0BRT + n, 0xff, br);
	if (!ret)
		ret = mx_update(l->mx, MX_LED, MX_REG_LEDEN, 3 << (2 * n),
				state << (2 * n));
	l->touched = true;
	return ret;
}

static int mx_led_reset(struct mx_led *l)
{
	int ret = 0;

	ret |= mx_led_set_state(l, MX_RED, 0, LED_DISABLE);
	ret |= mx_led_set_state(l, MX_GREEN, 0, LED_DISABLE);
	ret |= mx_led_set_state(l, MX_BLUE, 0, LED_DISABLE);
	ret |= mx_led_ramp(l, 0, 0);
	ret |= mx_led_blink(l, 0, 0);
	return ret ? -EIO : 0;
}

static u8 mx_led_scale(u8 c, u8 cur)
{
	unsigned int v;

	if (!c)
		return 0;
	v = (unsigned int)c * cur / 0xff;
	return v ? v : 1;
}

/* 4.9 store_max77705_rgb_blink(): "0x%08x on off" */
static ssize_t led_blink_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct mx_led *l = dev_get_drvdata(dev);
	unsigned int color = 0, on = 0, off = 0, total = 0, maxbr, maxr;
	u8 c[4] = { 0 }, en = 0;
	int n, ret;

	if (sscanf(buf, "0x%8x %5u %5u", &color, &on, &off) < 1)
		return -EINVAL;

	mutex_lock(&l->lock);
	l->dynamic_current = l->lowpower ? l->low_current : l->normal_current;
	ret = mx_led_reset(l);

	c[MX_RED] = mx_led_scale((color >> 16) & 0xff, l->dynamic_current);
	c[MX_GREEN] = mx_led_scale((color >> 8) & 0xff, l->dynamic_current);
	c[MX_BLUE] = mx_led_scale(color & 0xff, l->dynamic_current);

	for (n = MX_RED; n <= MX_BLUE; n++)
		total += c[n] * l->ratio[n] / 100;
	maxr = max3(l->ratio[MX_RED], l->ratio[MX_GREEN], l->ratio[MX_BLUE]);
	maxbr = l->normal_current * maxr / 100;
	/* each color decreases according to the limit at the same rate */
	if (total > maxbr) {
		for (n = MX_RED; n <= MX_BLUE; n++)
			if (c[n])
				c[n] = max(c[n] * maxbr / total, 1U);
	}

	for (n = MX_RED; n <= MX_BLUE; n++) {
		if (!c[n])
			continue;
		ret |= mx_led_set_state(l, n, c[n], LED_DISABLE);
		en |= LED_BLINK << (2 * n);
	}
	ret |= mx_led_blink(l, on, off);
	ret |= mx_update(l->mx, MX_LED, MX_REG_LEDEN, 0xff, en);
	if (ret || crownlte_loglimit(&mx_led_ll))
		dev_info(dev, "led_blink 0x%08x %u %u lowpower %u: %s\n", color,
			 on, off, l->lowpower, ret ? "FAILED" : "ok");
	mutex_unlock(&l->lock);
	return ret ? -EIO : count;
}

static ssize_t led_blink_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct mx_led *l = dev_get_drvdata(dev);
	u8 en = 0;
	int ret = mx_read(l->mx, MX_REG_LEDEN, &en);

	if (ret)
		return ret;
	return sysfs_emit(buf, "%d\n", !!(en & 0xfc));	/* red, green, blue */
}
static DEVICE_ATTR_RW(led_blink);

static ssize_t led_pattern_show(struct device *dev, struct device_attribute *attr,
				char *buf)
{
	struct mx_led *l = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(l->pattern));
}

/* 4.9 store_max77705_rgb_pattern() */
static ssize_t led_pattern_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct mx_led *l = dev_get_drvdata(dev);
	unsigned int mode;
	u8 cur;
	int ret;

	if (sscanf(buf, "%1u", &mode) != 1)
		return -EINVAL;
	mutex_lock(&l->lock);
	l->pattern = mode;
	ret = mx_led_reset(l);
	cur = l->dynamic_current = l->lowpower ? l->low_current : l->normal_current;
	switch (mode) {
	case 0:		/* off */
		break;
	case 1:		/* charging */
		ret |= mx_led_set_state(l, MX_RED, cur, LED_ALWAYS_ON);
		break;
	case 2:		/* charging error */
		ret |= mx_led_blink(l, 500, 500);
		ret |= mx_led_set_state(l, MX_RED, cur, LED_BLINK);
		break;
	case 3:		/* missed notification */
		ret |= mx_led_blink(l, 500, 5000);
		ret |= mx_led_set_state(l, MX_BLUE, cur, LED_BLINK);
		break;
	case 4:		/* low battery */
		ret |= mx_led_blink(l, 500, 5000);
		ret |= mx_led_set_state(l, MX_RED, cur, LED_BLINK);
		break;
	case 5:		/* fully charged */
		ret |= mx_led_set_state(l, MX_GREEN, cur, LED_ALWAYS_ON);
		break;
	case 6:		/* powering */
		ret |= mx_led_ramp(l, 800, 800);
		ret |= mx_led_blink(l, 200, 200);
		ret |= mx_led_set_state(l, MX_BLUE, cur, LED_ALWAYS_ON);
		ret |= mx_led_set_state(l, MX_GREEN, cur, LED_BLINK);
		break;
	default:	/* 4.9: unknown patterns leave everything off */
		break;
	}
	mutex_unlock(&l->lock);
	return ret ? -EIO : count;
}
static DEVICE_ATTR_RW(led_pattern);

static ssize_t led_brightness_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct mx_led *l = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(l->dynamic_current));
}

static ssize_t led_brightness_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct mx_led *l = dev_get_drvdata(dev);
	u8 v;
	int ret = kstrtou8(buf, 0, &v);

	if (ret)
		return ret;
	mutex_lock(&l->lock);
	l->lowpower = 0;
	l->dynamic_current = v;
	mutex_unlock(&l->lock);
	return count;
}
static DEVICE_ATTR_RW(led_brightness);

static ssize_t led_lowpower_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct mx_led *l = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(l->lowpower));
}

static ssize_t led_lowpower_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct mx_led *l = dev_get_drvdata(dev);
	u8 v;
	int ret = kstrtou8(buf, 0, &v);

	if (ret)
		return ret;
	if (v > 1)
		return -EINVAL;
	mutex_lock(&l->lock);
	l->lowpower = v;
	mutex_unlock(&l->lock);
	return count;
}
static DEVICE_ATTR_RW(led_lowpower);

static ssize_t mx_led_single(struct device *dev, const char *buf, size_t count,
			     int n)
{
	struct mx_led *l = dev_get_drvdata(dev);
	unsigned int v;
	int ret = kstrtouint(buf, 0, &v);

	if (ret)
		return ret;
	mutex_lock(&l->lock);
	ret = mx_led_set_state(l, n, min(v, 0xffU), v ? LED_ALWAYS_ON : LED_DISABLE);
	mutex_unlock(&l->lock);
	return ret ? -EIO : count;
}

static ssize_t led_r_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	return mx_led_single(dev, buf, count, MX_RED);
}
static DEVICE_ATTR_WO(led_r);

static ssize_t led_g_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	return mx_led_single(dev, buf, count, MX_GREEN);
}
static DEVICE_ATTR_WO(led_g);

static ssize_t led_b_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	return mx_led_single(dev, buf, count, MX_BLUE);
}
static DEVICE_ATTR_WO(led_b);

static struct attribute *mx_led_attrs[] = {
	&dev_attr_led_blink.attr,
	&dev_attr_led_pattern.attr,
	&dev_attr_led_brightness.attr,
	&dev_attr_led_lowpower.attr,
	&dev_attr_led_r.attr,
	&dev_attr_led_g.attr,
	&dev_attr_led_b.attr,
	NULL,
};
ATTRIBUTE_GROUPS(mx_led);

/* 4.9 get_lcd_info("window_color") = (lcdtype >> 16) & 0xf, 0 without a panel id */
static unsigned int mx_window_color(void)
{
	const char *p = saved_command_line ? strstr(saved_command_line, "lcdtype=") : NULL;
	unsigned long id;
	char tmp[16];
	size_t n;

	if (!p)
		return 0;
	p += strlen("lcdtype=");
	n = strcspn(p, " ");
	if (!n || n >= sizeof(tmp))
		return 0;
	memcpy(tmp, p, n);
	tmp[n] = '\0';
	if (kstrtoul(tmp, 0, &id))
		return 0;
	return (id >> 16) & 0xf;
}

static int mx_led_prop(struct device_node *np, const char *base,
		       const char *sfx, u32 *v)
{
	char name[48];

	snprintf(name, sizeof(name), "%s%s", base, sfx);
	return of_property_read_u32(np, name, v);
}

static int mx_led_probe(struct mx_pmic *mx, struct device_node *np)
{
	static const char *const sfx[] = { "_uu", "_bk", "_wh", "_gd", "_sv",
					   "_gr", "_bl", "_pg" };
	struct device *dev = &mx->client->dev;
	unsigned int wc = mx_window_color();
	const char *s = wc < ARRAY_SIZE(sfx) ? sfx[wc] : "";
	u32 type = 0;
	struct mx_led *l;
	int ret = 0;

	l = devm_kzalloc(dev, sizeof(*l), GFP_KERNEL);
	if (!l)
		return -ENOMEM;
	l->mx = mx;
	mutex_init(&l->lock);

	/* 4.9 defaults when a property is missing */
	l->normal_current = 0x14;
	l->low_current = 0x05;
	l->ratio[MX_RED] = l->ratio[MX_GREEN] = l->ratio[MX_BLUE] = 100;
	l->ratio_low[MX_RED] = l->ratio_low[MX_GREEN] = l->ratio_low[MX_BLUE] = 20;

	of_property_read_u32(np, "led_device_type", &type);
	if (type != 0)
		s = "";	/* 4.9: the window colour suffix only for type 0 */
	mx_led_prop(np, "normal_powermode_current", s, &l->normal_current);
	mx_led_prop(np, "low_powermode_current", s, &l->low_current);
	mx_led_prop(np, "br_ratio_r", s, &l->ratio[MX_RED]);
	mx_led_prop(np, "br_ratio_g", s, &l->ratio[MX_GREEN]);
	mx_led_prop(np, "br_ratio_b", s, &l->ratio[MX_BLUE]);
	mx_led_prop(np, "br_ratio_r_low", s, &l->ratio_low[MX_RED]);
	mx_led_prop(np, "br_ratio_g_low", s, &l->ratio_low[MX_GREEN]);
	mx_led_prop(np, "br_ratio_b_low", s, &l->ratio_low[MX_BLUE]);
	/* u8 currents as 4.9; ratios above 1000 % make no sense here */
	if (l->normal_current > 0xff || l->low_current > 0xff ||
	    l->ratio[MX_RED] > 1000 || l->ratio[MX_GREEN] > 1000 ||
	    l->ratio[MX_BLUE] > 1000 || l->ratio_low[MX_RED] > 1000 ||
	    l->ratio_low[MX_GREEN] > 1000 || l->ratio_low[MX_BLUE] > 1000)
		return dev_err_probe(dev, -EINVAL, "led: tuning values out of range\n");
	l->dynamic_current = l->normal_current;

	/* no parent: the vendor policy labels /sys/devices/virtual/sec/led/led_blink */
	l->sec_dev = crownlte_sec_device_create(NULL, l, mx_led_groups, "led");
	if (IS_ERR(l->sec_dev))
		return dev_err_probe(dev, PTR_ERR(l->sec_dev), "led: sec device\n");
	dev_info(dev, "led: window colour %u (%s), current %u/%u, ratio %u/%u/%u\n",
		 wc, *s ? s : "none", l->normal_current, l->low_current,
		 l->ratio[MX_RED], l->ratio[MX_GREEN], l->ratio[MX_BLUE]);
	mx->led = l;
	return ret;
}

static void mx_led_off(struct mx_led *l)
{
	mutex_lock(&l->lock);
	if (l->touched && mx_led_reset(l))
		dev_err(&l->mx->client->dev, "led: off at shutdown failed\n");
	mutex_unlock(&l->lock);
}

/* ---- device ---- */

static void mx_selftest(struct mx_pmic *mx, int hret, int lret)
{
	struct device *dev = &mx->client->dev;
	u8 id = 0, rev = 0, mc1 = 0, mcfg = 0, leden = 0;
	int ret;

	ret = mx_read(mx, MX_REG_PMICID1, &id);
	if (!ret)
		ret = mx_read(mx, MX_REG_PMICREV, &rev);
	if (!ret)
		ret = mx_read(mx, MX_REG_MAINCTRL1, &mc1);
	if (!ret)
		ret = mx_read(mx, MX_REG_MCONFIG, &mcfg);
	if (!ret)
		ret = mx_read(mx, MX_REG_LEDEN, &leden);
	if (ret) {
		dev_err(dev, "hw1 selftest: max77705-pmic FAIL stage=read err=%d\n", ret);
		return;
	}
	dev_info(dev,
		 "hw1 selftest: max77705-pmic %s id=0x%02x rev=0x%02x mainctrl1=0x%02x mconfig=0x%02x leden=0x%02x haptic=%s led=%s\n",
		 (hret || lret) ? "FAIL" : "PASS", id, rev, mc1, mcfg, leden,
		 !mx->gate[MX_HAPTIC] ? (hret ? "error" : "gate-closed") :
		 mx->haptic && mx->haptic->quarantined ? "quarantined-off-owed" :
		 hret ? "error" : "armed",
		 !mx->gate[MX_LED] ? "gate-closed" : lret ? "error" : "armed");
}

static int mx_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct device_node *hnp, *lnp;
	struct mx_pmic *mx;
	int hret = 0, lret = 0;
	u8 id, rev = 0;
	int ret;

	mx = devm_kzalloc(dev, sizeof(*mx), GFP_KERNEL);
	if (!mx) {
		/* int13-fix r1 (Sol R1-S1): a consumer must not wait on this */
		mutex_lock(&mx_owner_lock);
		mx_id_ret = -ENOMEM;
		mutex_unlock(&mx_owner_lock);
		return -ENOMEM;
	}
	mx->client = client;
	mutex_init(&mx->io_lock);
	i2c_set_clientdata(client, mx);

	ret = mx_read(mx, MX_REG_PMICID1, &id);
	if (!ret)
		ret = mx_read(mx, MX_REG_PMICREV, &rev);
	/*
	 * int13-fix B1: publish the ID/REV (or the error) for the other 0x66
	 * users before anything that can defer or fail; a consumer never
	 * waits on a later step of this probe.
	 */
	mutex_lock(&mx_owner_lock);
	mx_id_ret = ret;
	mx_id = id;
	mx_rev = rev;
	mutex_unlock(&mx_owner_lock);
	if (ret)
		return dev_err_probe(dev, ret, "hw1 selftest: max77705-pmic FAIL stage=id\n");
	mx->gate[MX_USBC_IRQ] = mx_usbc_irq_gate();

	hnp = of_get_child_by_name(dev->of_node, "haptic");
	lnp = of_get_child_by_name(dev->of_node, "rgb");
	mx->gate[MX_HAPTIC] = hnp && of_device_is_available(hnp) &&
			      of_property_read_bool(hnp, "samsung,g-haptic-armed");
	mx->gate[MX_LED] = lnp && of_device_is_available(lnp) &&
			   of_property_read_bool(lnp, "samsung,g-led-armed");

	if (mx->gate[MX_HAPTIC]) {
		hret = mx_haptic_probe(mx, hnp);
		/* only lookups (PWM, pins) can defer; they come before any write */
		if (hret == -EPROBE_DEFER && !mx->haptic)
			goto defer;
		if (hret) {
			dev_err(dev, "haptic: not registered (%d)\n", hret);
			/*
			 * Nothing may stay half-armed: close the gate unless a
			 * quarantined haptic still owes the MOTOR_EN off (its
			 * retry needs the gate for that one write).
			 */
			if (!mx->haptic)
				mx->gate[MX_HAPTIC] = false;
		}
	} else {
		dev_info(dev, "haptic: gate G-HAPTIC closed, nothing registered or written\n");
	}
	if (mx->gate[MX_LED]) {
		lret = mx_led_probe(mx, lnp);
		/* never defer once the haptic may own hardware state */
		if (lret) {
			dev_err(dev, "led: not registered (%d)\n", lret);
			mx->gate[MX_LED] = false;
		}
	} else {
		dev_info(dev, "led: gate G-LED closed, nothing registered or written\n");
	}
	of_node_put(hnp);
	of_node_put(lnp);
	mx_selftest(mx, hret, lret);
	mutex_lock(&mx_owner_lock);
	mx_owner = mx;
	mutex_unlock(&mx_owner_lock);
	dev_info(dev, "0x66 owner: PMIC id 0x%02x rev 0x%02x shared read-only with the battery monitor; G-USBC-IRQ top-level mask %s\n",
		 id, rev, mx->gate[MX_USBC_IRQ] ? "OPEN (INTSRC_MASK 0x23 only)" : "closed");
	return 0;

defer:
	of_node_put(hnp);
	of_node_put(lnp);
	return -EPROBE_DEFER;
}

static void mx_remove(struct i2c_client *client)
{
	struct mx_pmic *mx = i2c_get_clientdata(client);

	/* no API call reaches this instance after this (the ID cache stays) */
	mutex_lock(&mx_owner_lock);
	mx_owner = NULL;
	mutex_unlock(&mx_owner_lock);

	if (mx->led) {
		crownlte_sec_device_destroy(mx->led->sec_dev);
		mx_led_off(mx->led);
	}
	if (mx->haptic)
		mx_haptic_remove(mx->haptic);
}

static void mx_shutdown(struct i2c_client *client)
{
	struct mx_pmic *mx = i2c_get_clientdata(client);

	if (mx->haptic)
		mx_haptic_quiesce(mx->haptic, true);
	if (mx->led)
		mx_led_off(mx->led);
}

/* 4.9: suspend stops the motor; resume re-applies BIASEN/LRA/DIVIDER */
static int mx_suspend(struct device *dev)
{
	struct mx_pmic *mx = dev_get_drvdata(dev);
	struct mx_haptic *h = mx->haptic;

	if (!h)
		return 0;
	mx_haptic_quiesce(h, true);
	if (h->off_owed) {
		dev_err(dev, "haptic: refusing suspend, MOTOR_EN off unconfirmed\n");
		mutex_lock(&h->lock);
		h->dead = false;	/* quarantine still blocks runs */
		mutex_unlock(&h->lock);
		return -EBUSY;
	}
	return 0;
}

static int mx_resume(struct device *dev)
{
	struct mx_pmic *mx = dev_get_drvdata(dev);
	struct mx_haptic *h = mx->haptic;

	if (!h)
		return 0;
	mutex_lock(&h->lock);
	/* a quarantined haptic is never configured, only kept off */
	if (!h->quarantined && mx_haptic_init_regs(h, false))
		dev_err(dev, "haptic: register re-init after resume failed\n");
	h->dead = false;
	mutex_unlock(&h->lock);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(mx_pm_ops, mx_suspend, mx_resume);

static const struct of_device_id mx_of_match[] = {
	{ .compatible = "samsung,crownlte-max77705-pmic" },
	{ }
};
MODULE_DEVICE_TABLE(of, mx_of_match);

static struct i2c_driver mx_driver = {
	.driver = {
		.name = "crownlte-max77705-pmic",
		.of_match_table = mx_of_match,
		.pm = pm_sleep_ptr(&mx_pm_ops),
		.suppress_bind_attrs = true,
	},
	.probe = mx_probe,
	.remove = mx_remove,
	.shutdown = mx_shutdown,
};
module_i2c_driver(mx_driver);

MODULE_DESCRIPTION("crownlte MAX77705 PMIC block: haptic and RGB LED (gated)");
MODULE_LICENSE("GPL");
