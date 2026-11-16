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
 * BIASEN set; MCONFIG 0x10 bit 7 MOTOR_LRA and bit 1 DIVIDER_128 set at
 * probe/resume; a run sets MOTOR_LRA and MOTOR_EN (bit 6) in one write, a
 * stop clears both in one write (int15: as 4.9). Plus the AP PWM timer 1
 * (SoC, not PMIC) and the gpg1-7 motor boost enable line driven high (4.9
 * pinctrl "motor-boost-en"), both only once G-HAPTIC is open.
 *
 * LED writes (4.9 leds-max77705-rgb): LEDEN 0x30, LED1BRT..LED3BRT
 * 0x32..0x34 (red, green, blue; LED0 = white is unused as in 4.9), LEDRMP
 * 0x36, LEDBLNK 0x38. Currents are clamped to 0xff (4.9 truncated larger
 * values to u8; see hardware-survey.md).
 *
 * int15: optional trial self-tests, each behind its own DT switch in the
 * child node (samsung,haptic-selftest, samsung,led-selftest), run once in
 * probe before the sysfs files exist, through the normal gated paths, with
 * a read-back of every register written; one "int15 selftest:" line each.
 * int15 s1: a FAIL blocks that function for the boot (never registered, no
 * MOTOR_EN set / no LED enabled again) while its cleanup (motor off, LED
 * off at suspend, shutdown, remove) still runs.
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

#define MX_IO_TRIES		3

#define MX_REG_INTSRC_MASK	0x23	/* hw-4 G-USBC-IRQ: top-level mask */

/* ---- pure 4.9 maths, shared with tools/testing/crownlte/max77705-pmic-test.c ---- */
/* HOSTTEST-BEGIN */

#define MX_MAX_INTENSITY	10000		/* 4.9 MAX_INTENSITY */
#define MX_PACKET_MAX		1000		/* 4.9 PACKET_MAX_SIZE */
#define MX_PACKET_FIELDS	4		/* 4.9 VIB_PACKET_MAX */
#define MX_MULTI_FREQ_DIVIDER	78125000	/* 4.9 MULTI_FREQ_DIVIDER */
#define MX_ENGINE_FREQ_MIN	1200		/* 4.9 HAPTIC_ENGINE_FREQ_MIN */
#define MX_ENGINE_FREQ_MAX	3500		/* 4.9 HAPTIC_ENGINE_FREQ_MAX */

enum { MX_WHITE, MX_RED, MX_GREEN, MX_BLUE };
enum { LED_DISABLE, LED_ALWAYS_ON, LED_BLINK };

/* 4.9 struct vib_packet */
struct mx_pac {
	int time;
	int intensity;
	int freq;
	int overdrive;
};

/* 4.9 LEDBLNK_ON/OFF (leds-max77705-rgb.c:63-71), unsigned as 4.9's caller */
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

/* 4.9 max77705_rgb_ramp() LEDRMP value (only ever called with 0/0, 800/800) */
static u8 mx_led_ramp_val(int up, int down)
{
	up = up <= 800 ? up / 100 : ((up - 800) * 2 + 800) / 100;
	down = down <= 800 ? down / 100 : ((down - 800) * 2 + 800) / 100;
	return (u8)(down | (up << 4));
}

/*
 * 4.9 max77705_rgb_set_state() brightness: ratio % then at least 1; then
 * clamped to 0xff (deliberate: 4.9 truncated to u8 in the register write).
 */
static u8 mx_led_ratio_br(unsigned int br, unsigned int ratio)
{
	u64 v;

	if (!br)
		return 0;
	v = (u64)br * ratio / 100;
	if (!v)
		v = 1;
	return v > 0xff ? 0xff : (u8)v;
}

/* 4.9 store_max77705_rgb_blink(): colour byte scaled to the tuning current */
static u8 mx_led_scale(u8 c, u8 cur)
{
	unsigned int v;

	if (!c)
		return 0;
	v = (unsigned int)c * cur / 0xff;
	return v ? v : 1;
}

/*
 * 4.9 store_max77705_rgb_blink() (leds-max77705-rgb.c:682-735): the three
 * colour currents before set_state(): scaled to @cur, then the total
 * (normal ratios) limited to the normal current times the largest ratio,
 * each colour reduced at the same rate (never below 1).
 */
static void mx_led_blink_colors(u32 color, u8 cur, u8 normal_current,
				const u32 *ratio, u8 *c)
{
	unsigned int total = 0, maxbr, maxr;
	int n;

	c[MX_WHITE] = 0;
	c[MX_RED] = mx_led_scale((color >> 16) & 0xff, cur);
	c[MX_GREEN] = mx_led_scale((color >> 8) & 0xff, cur);
	c[MX_BLUE] = mx_led_scale(color & 0xff, cur);

	for (n = MX_RED; n <= MX_BLUE; n++)
		total += c[n] * ratio[n] / 100;
	maxr = max3(ratio[MX_RED], ratio[MX_GREEN], ratio[MX_BLUE]);
	maxbr = normal_current * maxr / 100;
	if (total > maxbr) {
		for (n = MX_RED; n <= MX_BLUE; n++)
			if (c[n])
				c[n] = max(c[n] * maxbr / total, 1U);
	}
}

/*
 * 4.9 sec_haptic_set_intensity() duty (sec_haptic.c:48-71): intensity
 * -10000..10000 maps to period - max_duty .. max_duty, 0 at period/2.
 * Signed maths (deliberate: 4.9's u32 arithmetic wrapped for negative
 * packet intensities other than -10000 and produced a duty > period).
 */
static int mx_haptic_duty_calc(u32 period, u32 max_duty, int intensity, u32 *duty)
{
	s64 half = period / 2;

	if (intensity < -MX_MAX_INTENSITY || intensity > MX_MAX_INTENSITY)
		return -EINVAL;
	if (intensity == MX_MAX_INTENSITY)
		*duty = max_duty;
	else if (intensity == -MX_MAX_INTENSITY)
		*duty = period - max_duty;
	else
		*duty = half + ((s64)max_duty - half) * intensity / MX_MAX_INTENSITY;
	return 0;
}

/*
 * 4.9 haptic_engine_store() parser (sec_haptic.c:388-442): "N t i f o ..."
 * with N = 4 x packets (at most 4000), each field "%6d". 0: nothing taken
 * (bad first field or N too large: 4.9 kept the old packets); 1: @size set
 * and the packets read (4.9 set f_packet_en); -1: a field was missing or
 * bad (4.9 cleared f_packet_en, the packets read so far stay).
 */
static int mx_pac_parse(const char *buf, struct mx_pac *pac, int *size)
{
	int i, tmp, data = 0;
	const char *p;

	if (sscanf(buf, "%6d", &data) != 1)
		return 0;
	if (data > MX_PACKET_MAX * MX_PACKET_FIELDS)
		return 0;
	*size = data / MX_PACKET_FIELDS;
	p = strstr(buf, " ");
	for (i = 0; i < *size; i++) {
		for (tmp = 0; tmp < MX_PACKET_FIELDS; tmp++) {
			if (!p || sscanf(p++, "%6d", &data) != 1)
				return -1;
			switch (tmp) {
			case 0:
				pac[i].time = data;
				break;
			case 1:
				pac[i].intensity = data;
				break;
			case 2:
				pac[i].freq = data;
				break;
			case 3:
				pac[i].overdrive = data;
				break;
			}
			p = strstr(p, " ");
		}
	}
	return 1;
}

/* HOSTTEST-END */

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
	struct device *sec_dev;		/* /sys/class/sec/motor */
	struct hrtimer timer;
	struct work_struct off_work;
	struct delayed_work retry_work;	/* EN-off not confirmed: retry */
	struct mutex lock;		/* state below + all haptic I/O */
	u32 period;			/* ns */
	u32 max_duty;			/* ns */
	u32 duty;			/* ns, 4.9 ddata->duty (sec/motor) */
	u32 max_timeout;		/* ms */
	u32 intensity;			/* 4.9 u32: 0..10000, packets may store <0 */
	u32 timeout;			/* ms of the current run */
	int force_touch_intensity;	/* 4.9: stored and shown only */
	int multi_frequency;		/* 4.9 DT haptic,multi_frequency */
	int freq_num;
	u32 *mf_period, *mf_duty;	/* max(multi_frequency, 1) entries */
	int ratio, normal_ratio, overdrive_ratio;
	struct mx_pac *pac;		/* 4.9 test_pac[] (haptic_engine) */
	int packet_size, packet_cnt;
	bool f_packet_en, packet_running;
	bool fired;			/* the hrtimer of the current arm expired */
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
	/*
	 * int15 s1: the trial self-test failed. Never registered, MOTOR_EN is
	 * never set and no non-neutral PWM is applied again this boot
	 * (mx_haptic_en_on()/mx_haptic_pwm_run() refuse); only the stop path
	 * (suspend, shutdown, remove, the EN-off retry) still runs.
	 */
	bool blocked;
	/*
	 * int15 s2: the 4.9 register init (BIASEN, LRA, DIVIDER_128) read back
	 * complete. MOTOR_EN is never set while it is not: a failed init (probe,
	 * resume, self-test restore) is retried before the next run and the run
	 * refused if it fails again.
	 */
	bool cfg_ok;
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
	u8 lowpower;			/* 4.9: any u8, low power only when 1 */
	u8 pattern;
	bool touched;			/* we wrote LED state this boot */
	/* int15 s1: self-test FAIL: no sysfs, no LEDEN enable bit, only the off path */
	bool blocked;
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

static int mx_read_locked(struct mx_pmic *mx, u8 reg, u8 *val)
{
	int ret;

	mutex_lock(&mx->io_lock);
	ret = mx_read(mx, reg, val);
	mutex_unlock(&mx->io_lock);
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
 * mx_owner_lock -> haptic lock -> mx->io_lock.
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

/* PWM running at @duty (4.9 max77705_haptic_set_pwm() with duty != period/2) */
static int mx_haptic_pwm_run(struct mx_haptic *h, u32 duty)
{
	struct pwm_state st;

	/* s1: after a failed self-test only the neutral (fail-safe) PWM */
	if (h->blocked && duty != h->period / 2)
		return -EPERM;
	pwm_init_state(h->pwm, &st);
	st.period = h->period;
	st.duty_cycle = duty;
	st.polarity = PWM_POLARITY_NORMAL;
	st.enabled = true;
	return pwm_apply_might_sleep(h->pwm, &st);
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
	return mx_haptic_pwm_run(h, h->period / 2);
}

/*
 * 4.9 max77705_haptic_set_pwm(period/2): pwm_config(period/2) then
 * pwm_disable(). The 6.12 PWM apply ignores the duty of a disabled state,
 * so a running PWM first gets the neutral duty (buffer registers, taken at
 * the next reload), then the disable stops it at the end of that period.
 */
static int mx_haptic_pwm_off(struct mx_haptic *h)
{
	struct pwm_state st;
	int ret = 0, r;

	if (pwm_is_enabled(h->pwm))
		ret = mx_haptic_pwm_neutral(h);
	pwm_init_state(h->pwm, &st);
	st.period = h->period;
	st.duty_cycle = h->period / 2;
	st.polarity = PWM_POLARITY_NORMAL;
	st.enabled = false;
	r = pwm_apply_might_sleep(h->pwm, &st);
	return ret ?: r;
}

/* 4.9 max77705_haptic_init_reg(false): BIASEN, MOTOR_LRA, DIVIDER_128, one by one */
static int mx_haptic_init_regs(struct mx_haptic *h)
{
	struct mx_pmic *mx = h->mx;
	int ret;

	ret = mx_update(mx, MX_HAPTIC, MX_REG_MAINCTRL1, MX_BIASEN, MX_BIASEN);
	if (!ret)
		ret = mx_update(mx, MX_HAPTIC, MX_REG_MCONFIG, MX_MOTOR_LRA, MX_MOTOR_LRA);
	if (!ret)
		ret = mx_update(mx, MX_HAPTIC, MX_REG_MCONFIG, MX_DIVIDER_128,
				MX_DIVIDER_128);
	h->cfg_ok = !ret;
	return ret;
}

/*
 * 4.9 sec_haptic_enable(true): max77705_haptic_i2c(true) sets MOTOR_LRA
 * and MOTOR_EN in one write, then the hub callback (sec_haptic.c:73-85).
 * The caller stops on an error. h->lock held.
 */
static int mx_haptic_en_on(struct mx_haptic *h)
{
	int ret;

	/* s1: the one place MOTOR_EN is set; never after a failed self-test */
	if (h->blocked)
		return -EPERM;
	/* s2: never over a failed register init (retried once here) */
	if (!h->cfg_ok && mx_haptic_init_regs(h)) {
		dev_err(&h->mx->client->dev,
			"haptic: register init not confirmed, MOTOR_EN refused\n");
		return -EIO;
	}
	ret = mx_update(h->mx, MX_HAPTIC, MX_REG_MCONFIG,
			MX_MOTOR_LRA | MX_MOTOR_EN, MX_MOTOR_LRA | MX_MOTOR_EN);
	if (ret)
		return ret;
	h->on = true;
	/* MOTOR_EN just confirmed: a pending stop retry is obsolete */
	h->off_owed = false;
	h->retry_ms = 0;
	cancel_delayed_work(&h->retry_work);
	/* 4.9: ddata->intensity is u32, "> 0" is any non-zero intensity */
	if (h->intensity)
		setSensorCallback(true, h->timeout);
	else
		setSensorCallback(false, 0);
	return 0;
}

/*
 * 4.9 sec_haptic_enable(false): max77705_haptic_i2c(false) clears MOTOR_LRA
 * and MOTOR_EN in one write, then the hub callback whatever the write did.
 * 0 once MOTOR_EN reads back off: if only MOTOR_LRA fails to read back
 * clear, EN alone is re-checked (LRA is not part of the fail-safe).
 */
static int mx_haptic_en_off(struct mx_haptic *h)
{
	int ret;

	ret = mx_update(h->mx, MX_HAPTIC, MX_REG_MCONFIG,
			MX_MOTOR_LRA | MX_MOTOR_EN, 0);
	if (ret) {
		ret = mx_update(h->mx, MX_HAPTIC, MX_REG_MCONFIG, MX_MOTOR_EN, 0);
		/* s1: EN confirmed off; LRA once more, best effort (not the fail-safe) */
		if (!ret && mx_update(h->mx, MX_HAPTIC, MX_REG_MCONFIG, MX_MOTOR_LRA, 0))
			dev_err(&h->mx->client->dev,
				"haptic: MOTOR_LRA clear not confirmed, MOTOR_EN off confirmed\n");
	}
	setSensorCallback(false, 0);
	return ret;
}

/*
 * Stop, 4.9 order (sec_haptic_work()/timed_output_enable(0)): MOTOR_LRA
 * and MOTOR_EN off + hub callback, then duty period/2 and PWM off. If the
 * EN clear cannot be confirmed, the PWM keeps running at exactly period/2
 * and a retry is scheduled until it is confirmed. h->lock held.
 */
static void mx_haptic_stop_locked(struct mx_haptic *h)
{
	int ret;

	ret = mx_haptic_en_off(h);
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
	if (mx_haptic_pwm_off(h))
		dev_err(&h->mx->client->dev, "haptic: PWM off failed\n");
	if (h->off_owed && h->quarantined)
		dev_err(&h->mx->client->dev,
			"haptic: MOTOR_EN off confirmed; vibrator stays unregistered this boot\n");
	h->off_owed = false;
	h->retry_ms = 0;
	h->on = false;
	h->packet_running = false;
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

/* (re)start the run timer; a pending expiry of the previous arm is void. h->lock held. */
static void mx_haptic_arm(struct mx_haptic *h, u32 ms)
{
	hrtimer_cancel(&h->timer);
	WRITE_ONCE(h->fired, false);
	hrtimer_start(&h->timer, ms_to_ktime(ms), HRTIMER_MODE_REL);
}

static enum hrtimer_restart mx_haptic_timer(struct hrtimer *t)
{
	struct mx_haptic *h = container_of(t, struct mx_haptic, timer);

	WRITE_ONCE(h->fired, true);
	queue_work(system_highpri_wq, &h->off_work);
	return HRTIMER_NORESTART;
}

/* 4.9 sec_haptic_set_frequency() (sec_haptic.c:27-46). h->lock held. */
static int mx_haptic_set_frequency(struct mx_haptic *h, int num)
{
	if (num >= 0 && num < h->multi_frequency) {
		h->period = h->mf_period[num];
		h->duty = h->max_duty = h->mf_duty[num];
	} else if (num >= MX_ENGINE_FREQ_MIN && num <= MX_ENGINE_FREQ_MAX) {
		h->period = MX_MULTI_FREQ_DIVIDER / num;
		h->duty = h->max_duty = h->period * h->ratio / 100;
	} else {
		dev_err(&h->mx->client->dev, "haptic: frequency %d out of range\n", num);
		return -EINVAL;
	}
	h->intensity = MX_MAX_INTENSITY;
	h->freq_num = num;
	return 0;
}

/*
 * 4.9 sec_haptic_set_intensity() for a packet (sec_haptic.c:48-71): 0 is
 * duty period/2 = PWM off and is not stored; otherwise the intensity and
 * duty are stored and the PWM runs at that duty (a duty of exactly
 * period/2 runs, deliberate: the neutral PWM, never a static level, while
 * MOTOR_EN may be on). h->lock held.
 */
static int mx_haptic_set_intensity(struct mx_haptic *h, int intensity)
{
	u32 duty;
	int ret;

	ret = mx_haptic_duty_calc(h->period, h->max_duty, intensity, &duty);
	if (ret) {
		dev_err(&h->mx->client->dev, "haptic: intensity %d out of range\n",
			intensity);
		return ret;
	}
	if (!intensity)
		return mx_haptic_pwm_off(h);
	h->intensity = intensity;
	h->duty = duty;
	return mx_haptic_pwm_run(h, duty);
}

/* 4.9 packet time: deliberate, clamped to 0..max_timeout (4.9 unbounded) */
static u32 mx_pac_ms(struct mx_haptic *h, const struct mx_pac *p)
{
	return clamp_t(int, p->time, 0, h->max_timeout);
}

/*
 * 4.9 sec_haptic_engine_run_packet() (sec_haptic.c:97-129). An error
 * (PWM, register) is returned and the caller stops (4.9 went on). A zero
 * packet while MOTOR_EN is on stops fully even if no packet started it
 * (deliberate: 4.9 turned the PWM off under a running MOTOR_EN there).
 * h->lock held.
 */
static int mx_haptic_run_packet(struct mx_haptic *h, const struct mx_pac *p)
{
	int ret = 0;

	if (!h->f_packet_en) {
		dev_err(&h->mx->client->dev, "haptic: packet is empty\n");
		return 0;
	}
	h->ratio = p->overdrive ? h->overdrive_ratio : h->normal_ratio;
	mx_haptic_set_frequency(h, p->freq);
	if (p->intensity) {
		ret = mx_haptic_set_intensity(h, p->intensity);
		if (!ret && !h->packet_running)
			ret = mx_haptic_en_on(h);
		if (!ret)
			h->packet_running = true;
	} else {
		if (h->packet_running || h->on) {
			mx_haptic_stop_locked(h);
			if (h->off_owed)
				ret = -EIO;	/* no next packet over an unconfirmed off */
		} else if (mx_haptic_pwm_off(h))
			dev_err(&h->mx->client->dev, "haptic: PWM off failed\n");
		h->packet_running = false;
	}
	if (crownlte_loglimit(&mx_haptic_ll))
		dev_info(&h->mx->client->dev,
			 "haptic: packet %d freq %d intensity %d time %d ratio %d%s\n",
			 h->packet_cnt, p->freq, p->intensity, p->time, h->ratio,
			 ret ? " FAILED" : "");
	return ret;
}

static void mx_haptic_packets_clear(struct mx_haptic *h)
{
	h->f_packet_en = false;
	h->packet_cnt = 0;
	h->packet_size = 0;
}

/* 4.9 sec_haptic_work(): next packet, or stop */
static void mx_haptic_off_work(struct work_struct *work)
{
	struct mx_haptic *h = container_of(work, struct mx_haptic, off_work);

	mutex_lock(&h->lock);
	/* only the expiry of the current arm; a newer run re-armed and owns the stop */
	if (!READ_ONCE(h->fired)) {
		mutex_unlock(&h->lock);
		return;
	}
	WRITE_ONCE(h->fired, false);
	if (h->f_packet_en) {
		h->packet_cnt++;
		if (h->packet_cnt < h->packet_size && !h->dead &&
		    !mx_haptic_run_packet(h, &h->pac[h->packet_cnt])) {
			h->timeout = mx_pac_ms(h, &h->pac[h->packet_cnt]);
			mx_haptic_arm(h, h->timeout);
			mutex_unlock(&h->lock);
			return;
		}
		mx_haptic_packets_clear(h);
	}
	/* 4.9: enable(false) + set_intensity(0) on every expiry */
	mx_haptic_stop_locked(h);
	mutex_unlock(&h->lock);
}

/*
 * A normal (non-packet) run: 4.9 set_intensity(intensity) then
 * enable(true). Intensity 0 (and any duty of exactly period/2): 4.9 set
 * MOTOR_EN with the PWM stopped (a static TOUT1 level); here the neutral
 * 50 % PWM runs instead, the zero point of the 4.9 drive model; this is
 * also the owner's on-hardware check that the stop fail-safe really is no
 * drive (hardware-survey.md 2.3). h->lock held.
 */
static int mx_haptic_drive(struct mx_haptic *h)
{
	u32 duty = h->period / 2;
	int ret = 0;

	if (h->intensity)
		ret = mx_haptic_duty_calc(h->period, h->max_duty, (int)h->intensity, &duty);
	if (!ret && h->intensity)
		h->duty = duty;
	if (!ret)
		ret = mx_haptic_pwm_run(h, duty);
	if (!ret)
		ret = mx_haptic_en_on(h);
	return ret;
}

/* 4.9 timed_output_enable() (sec_haptic.c:131-179) */
static int mx_haptic_run(struct mx_haptic *h, u32 ms)
{
	struct device *dev = &h->mx->client->dev;
	int ret;

	mutex_lock(&h->lock);
	hrtimer_cancel(&h->timer);
	WRITE_ONCE(h->fired, false);
	if (h->dead || h->quarantined) {
		mutex_unlock(&h->lock);
		return -ESHUTDOWN;
	}
	ms = min(ms, h->max_timeout);
	if (!ms) {
		mx_haptic_packets_clear(h);
		mx_haptic_stop_locked(h);
		mutex_unlock(&h->lock);
		return 0;
	}

	if (h->f_packet_en) {
		h->packet_running = false;
		h->timeout = mx_pac_ms(h, &h->pac[0]);
		ret = mx_haptic_run_packet(h, &h->pac[0]);
	} else {
		h->timeout = ms;
		ret = mx_haptic_drive(h);
	}
	if (ret) {
		dev_err(dev, "haptic: start failed (%d), stopping\n", ret);
		mx_haptic_packets_clear(h);
		h->on = true;	/* make the stop path run fully */
		mx_haptic_stop_locked(h);
		mutex_unlock(&h->lock);
		return ret;
	}
	mx_haptic_arm(h, h->timeout);
	if (!h->f_packet_en && crownlte_loglimit(&mx_haptic_ll))
		dev_info(dev, "haptic: %u ms, intensity %u, duty %u/%u ns\n", ms,
			 h->intensity, h->intensity ? h->duty : h->period / 2,
			 h->period);
	mutex_unlock(&h->lock);
	return 0;
}

/* see crownlte-max77705-pmic.h (4.9 haptic_homekey_press/release) */
int crownlte_max77705_haptic_homekey(bool press)
{
	struct mx_haptic *h;
	int ret = -ENODEV;

	mutex_lock(&mx_owner_lock);
	h = mx_owner ? mx_owner->haptic : NULL;
	if (h && h->to_dev) {
		mutex_lock(&h->lock);
		if (h->dead || h->quarantined || h->blocked) {
			ret = -ESHUTDOWN;
		} else if (!h->intensity) {
			/* s1 (deviation): intensity 0 never drives; 4.9 set MOTOR_EN anyway */
			ret = 0;
			if (crownlte_loglimit(&mx_haptic_ll))
				dev_info(&h->mx->client->dev,
					 "haptic: homekey %s at intensity 0: no drive\n",
					 press ? "press" : "release");
		} else {
			/*
			 * s1 (deviation): the PWM at the duty of the normal run
			 * path for the current intensity, then MOTOR_EN (4.9 set
			 * MOTOR_EN with the PWM as it was: stopped when idle).
			 */
			h->timeout = 7;		/* 4.9 HOMEKEY_DURATION */
			ret = mx_haptic_drive(h);
			if (ret) {
				h->on = true;	/* make the stop path run fully */
				mx_haptic_stop_locked(h);
			} else {
				mx_haptic_arm(h, h->timeout);
			}
			if (ret || crownlte_loglimit(&mx_haptic_ll))
				dev_info(&h->mx->client->dev,
					 "haptic: homekey %s, intensity %u, duty %u/%u ns, %u ms%s\n",
					 press ? "press" : "release", h->intensity,
					 h->duty, h->period, h->timeout,
					 ret ? " FAILED" : "");
		}
		mutex_unlock(&h->lock);
	}
	mutex_unlock(&mx_owner_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(crownlte_max77705_haptic_homekey);

static ssize_t enable_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct mx_haptic *h = dev_get_drvdata(dev);
	s64 left = 0;

	if (hrtimer_active(&h->timer))
		left = ktime_to_ms(hrtimer_get_remaining(&h->timer));
	return sysfs_emit(buf, "%lld\n", max_t(s64, left, 0));
}

/*
 * 4.9 enable_store(): kstrtoint, -EINVAL when that fails; clamped to
 * max_timeout. Deliberate: a negative value is refused (-EINVAL); 4.9
 * passed it on as unsigned past the clamp and ran for ~71 minutes.
 */
static ssize_t enable_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct mx_haptic *h = dev_get_drvdata(dev);
	int ms, ret;

	if (kstrtoint(buf, 0, &ms) || ms < 0)
		return -EINVAL;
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

/* 4.9 intensity_store(): kstrtoint, 0..10000, else -EINVAL; next run */
static ssize_t intensity_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct mx_haptic *h = dev_get_drvdata(dev);
	int v;

	if (kstrtoint(buf, 0, &v) || v < 0 || v > MX_MAX_INTENSITY)
		return -EINVAL;
	mutex_lock(&h->lock);
	h->intensity = v;
	mutex_unlock(&h->lock);
	return count;
}
static DEVICE_ATTR_RW(intensity);

static ssize_t force_touch_intensity_show(struct device *dev,
					  struct device_attribute *attr, char *buf)
{
	struct mx_haptic *h = dev_get_drvdata(dev);

	return sysfs_emit(buf, "force touch intensity: %u\n",
			  (unsigned int)READ_ONCE(h->force_touch_intensity));
}

/* 4.9 force_touch_intensity_store(): stored (shown in the homekey log) */
static ssize_t force_touch_intensity_store(struct device *dev,
					   struct device_attribute *attr,
					   const char *buf, size_t count)
{
	struct mx_haptic *h = dev_get_drvdata(dev);
	int v;

	if (kstrtoint(buf, 0, &v) || v < 0 || v > MX_MAX_INTENSITY)
		return -EINVAL;
	WRITE_ONCE(h->force_touch_intensity, v);
	return count;
}
static DEVICE_ATTR_RW(force_touch_intensity);

static ssize_t multi_freq_show(struct device *dev, struct device_attribute *attr,
			       char *buf)
{
	struct mx_haptic *h = dev_get_drvdata(dev);

	return sysfs_emit(buf, "frequency: %d\n", READ_ONCE(h->freq_num));
}

/* 4.9 multi_freq_store(): sets period/duty for the next run (intensity 10000) */
static ssize_t multi_freq_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct mx_haptic *h = dev_get_drvdata(dev);
	int num, ret;

	if (kstrtoint(buf, 0, &num))
		return -EINVAL;
	mutex_lock(&h->lock);
	ret = mx_haptic_set_frequency(h, num);
	mutex_unlock(&h->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(multi_freq);

/* 4.9 haptic_engine_show(): "t,i,f,o," per packet while packets are set */
static ssize_t haptic_engine_show(struct device *dev, struct device_attribute *attr,
				  char *buf)
{
	struct mx_haptic *h = dev_get_drvdata(dev);
	int i, size = 0;

	mutex_lock(&h->lock);
	for (i = 0; i < h->packet_size && h->f_packet_en &&
	     (4 * 30 + size) < PAGE_SIZE; i++)
		size += sysfs_emit_at(buf, size, "%u,%u,%u,%u,",
				      (unsigned int)h->pac[i].time,
				      (unsigned int)h->pac[i].intensity,
				      (unsigned int)h->pac[i].freq,
				      (unsigned int)h->pac[i].overdrive);
	mutex_unlock(&h->lock);
	return size;
}

/* 4.9 haptic_engine_store(): always returns count, as 4.9 */
static ssize_t haptic_engine_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct mx_haptic *h = dev_get_drvdata(dev);
	int ret, size = 0;

	mutex_lock(&h->lock);
	ret = mx_pac_parse(buf, h->pac, &size);
	if (ret) {
		h->packet_size = size;
		h->packet_cnt = 0;
		h->f_packet_en = ret > 0;
		if (ret < 0)
			dev_err(dev, "haptic_engine: packet data error\n");
	} else {
		dev_info(dev, "haptic_engine: ignored (no size, or over 4000)\n");
	}
	mutex_unlock(&h->lock);
	return count;
}
static DEVICE_ATTR_RW(haptic_engine);

static struct attribute *mx_to_attrs[] = {
	&dev_attr_intensity.attr,
	&dev_attr_force_touch_intensity.attr,
	&dev_attr_enable.attr,
	&dev_attr_haptic_engine.attr,
	&dev_attr_multi_freq.attr,
	NULL,
};

/* 4.9: haptic_engine and multi_freq only with haptic,multi_frequency */
static umode_t mx_to_visible(struct kobject *kobj, struct attribute *attr, int n)
{
	struct mx_haptic *h = dev_get_drvdata(kobj_to_dev(kobj));

	if ((attr == &dev_attr_haptic_engine.attr ||
	     attr == &dev_attr_multi_freq.attr) && !h->multi_frequency)
		return 0;
	return attr->mode;
}

static const struct attribute_group mx_to_group = {
	.attrs = mx_to_attrs,
	.is_visible = mx_to_visible,
};

static const struct attribute_group *mx_to_groups[] = {
	&mx_to_group,
	NULL,
};

/* /sys/class/sec/motor (4.9 sec_haptic_attr_group) */
static ssize_t duty_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct mx_haptic *h = dev_get_drvdata(dev);

	return sysfs_emit(buf, "duty: %u\n", READ_ONCE(h->duty));
}

/* 4.9 duty_store(): u16 (a parse error is ignored), next run at intensity 10000 */
static ssize_t duty_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct mx_haptic *h = dev_get_drvdata(dev);
	u16 duty;

	if (kstrtou16(buf, 0, &duty)) {
		dev_err(dev, "fail to get duty.\n");
		return count;
	}
	mutex_lock(&h->lock);
	h->duty = h->max_duty = h->mf_duty[0] = duty;
	h->intensity = MX_MAX_INTENSITY;
	mutex_unlock(&h->lock);
	return count;
}
static DEVICE_ATTR_RW(duty);

static ssize_t period_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct mx_haptic *h = dev_get_drvdata(dev);

	return sysfs_emit(buf, "period: %u\n", READ_ONCE(h->period));
}

/*
 * 4.9 period_store(): u16, a parse error ignored. Deliberate: below
 * 10000 ns (the probe's sanity bound) -EINVAL, so the neutral fail-safe
 * PWM always has a period it can run.
 */
static ssize_t period_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct mx_haptic *h = dev_get_drvdata(dev);
	u16 period;

	if (kstrtou16(buf, 0, &period)) {
		dev_err(dev, "fail to get period.\n");
		return count;
	}
	if (period < 10000)
		return -EINVAL;
	mutex_lock(&h->lock);
	h->period = h->mf_period[0] = period;
	mutex_unlock(&h->lock);
	return count;
}
static DEVICE_ATTR_RW(period);

static struct attribute *mx_motor_attrs[] = {
	&dev_attr_duty.attr,
	&dev_attr_period.attr,
	NULL,
};
ATTRIBUTE_GROUPS(mx_motor);

static const struct class mx_timed_output_class = {
	.name = "timed_output",
};

static int mx_haptic_parse(struct device *dev, struct device_node *np,
			   struct mx_haptic *h)
{
	u32 n = 0, i;
	int ret;

	ret = of_property_read_u32(np, "haptic,max_timeout", &h->max_timeout);
	if (ret || !h->max_timeout || h->max_timeout > 60000)
		return dev_err_probe(dev, ret ?: -EINVAL,
				     "haptic: bad haptic,max_timeout\n");
	/* 4.9: optional, 0 = one period/duty pair */
	of_property_read_u32(np, "haptic,multi_frequency", &n);
	if (n > 16)
		return dev_err_probe(dev, -EINVAL, "haptic: multi_frequency %u\n", n);
	h->multi_frequency = n;
	n = max(n, 1U);
	h->mf_period = devm_kcalloc(dev, n, sizeof(u32), GFP_KERNEL);
	h->mf_duty = devm_kcalloc(dev, n, sizeof(u32), GFP_KERNEL);
	h->pac = devm_kcalloc(dev, MX_PACKET_MAX, sizeof(*h->pac), GFP_KERNEL);
	if (!h->mf_period || !h->mf_duty || !h->pac)
		return -ENOMEM;
	ret = of_property_read_u32_array(np, "haptic,period", h->mf_period, n);
	if (!ret)
		ret = of_property_read_u32_array(np, "haptic,duty", h->mf_duty, n);
	if (ret)
		return dev_err_probe(dev, ret, "haptic: haptic,period/duty missing\n");
	/* period 48828 ns, duty 40527 ns (and 6 more pairs) on crownlte; refuse nonsense */
	for (i = 0; i < n; i++)
		if (h->mf_period[i] < 10000 || h->mf_period[i] > 1000000 ||
		    h->mf_duty[i] <= h->mf_period[i] / 2 ||
		    h->mf_duty[i] > h->mf_period[i])
			return dev_err_probe(dev, -EINVAL,
					     "haptic: bad period %u duty %u [%u]\n",
					     h->mf_period[i], h->mf_duty[i], i);
	if (h->multi_frequency) {
		/* 4.9: both required with multi_frequency */
		ret = of_property_read_u32(np, "haptic,normal_ratio", &i);
		if (!ret)
			h->normal_ratio = i;
		if (!ret)
			ret = of_property_read_u32(np, "haptic,overdrive_ratio", &i);
		if (!ret)
			h->overdrive_ratio = i;
		if (ret || h->normal_ratio <= 50 || h->normal_ratio > 100 ||
		    h->overdrive_ratio <= 50 || h->overdrive_ratio > 100)
			return dev_err_probe(dev, ret ?: -EINVAL,
					     "haptic: bad normal/overdrive ratio\n");
	}
	h->period = h->mf_period[0];
	h->duty = h->max_duty = h->mf_duty[0];
	h->intensity = MX_MAX_INTENSITY;	/* 4.9 probe default */
	/* deliberate: 4.9 left ratio 0 until the first packet (duty 0 at 1200-3500) */
	h->ratio = h->normal_ratio;
	return 0;
}

/* ---- int15 trial self-tests ---- */

struct mx_st {
	struct device *dev;
	const char *what;
	const char *step;	/* first failure */
	const char *reg;
	u32 want, got;
};

static bool mx_st_check(struct mx_st *st, const char *step, const char *reg,
			u32 want, u32 got)
{
	if (want == got)
		return true;
	if (!st->step) {
		st->step = step;
		st->reg = reg;
		st->want = want;
		st->got = got;
	}
	dev_err(st->dev, "int15 selftest: %s step=%s reg=%s want=0x%x got=0x%x\n",
		st->what, step, reg, want, got);
	return false;
}

static int mx_st_read(struct mx_st *st, struct mx_pmic *mx, const char *step,
		      const char *name, u8 reg, u8 *v)
{
	int ret = mx_read_locked(mx, reg, v);

	if (ret)
		mx_st_check(st, step, name, 0, (u32)ret);
	return ret;
}

/* the TCNTB/TCMPB pwm-samsung programs for (period, duty) at the read clock */
static int mx_st_pwm_expect(const struct crownlte_pwm_regs *r, u32 period, u32 duty,
			    u32 *tcntb, u32 *tcmpb, u32 *ticks)
{
	u32 presc = r->tcfg0 & 0xff;		/* channels 0-1 */
	u32 mux = (r->tcfg1 >> 4) & 0xf;	/* channel 1 */
	unsigned long tin_rate;
	u32 tin_ns, tcnt, tcmp;

	tin_rate = (r->rate / (presc + 1)) >> mux;
	if (!tin_rate || tin_rate > NSEC_PER_SEC)
		return -ERANGE;
	tin_ns = NSEC_PER_SEC / tin_rate;
	tcnt = period / tin_ns;
	tcmp = duty / tin_ns;
	if (!tcmp)
		tcmp = 1;
	if (tcnt <= 1 || tcmp >= tcnt)
		return -ERANGE;
	tcmp = tcnt - tcmp;
	*tcntb = tcnt - 1;
	*tcmpb = tcmp - 1;
	*ticks = tcnt;
	return 0;
}

#define MX_TCON_START		BIT(0)
#define MX_TCON_MANUAL		BIT(1)
#define MX_TCON_INVERT		BIT(2)
#define MX_TCON_AUTORELOAD	BIT(3)

/*
 * PWM read-back. Running: the core state (enabled, period, duty exactly
 * period/2), START + AUTORELOAD + INVERT (normal polarity), no manual
 * update, TCNTB/TCMPB as pwm-samsung computes them, high ticks exactly
 * half the period, the counter moving. Stopped (4.9 config(period/2) +
 * disable): the core disabled at period/2, AUTORELOAD clear, TCNTB/TCMPB
 * still the neutral values.
 */
static void mx_st_pwm(struct mx_st *st, struct mx_haptic *h, const char *step,
		      bool running, struct crownlte_pwm_regs *r)
{
	u32 tcntb = 0, tcmpb = 0, ticks = 0, bits;
	struct pwm_state ps;
	int ret;

	pwm_get_state(h->pwm, &ps);
	mx_st_check(st, step, "pwm.enabled", running, ps.enabled);
	mx_st_check(st, step, "pwm.period", h->period, (u32)ps.period);
	mx_st_check(st, step, "pwm.duty", h->period / 2, (u32)ps.duty_cycle);
	ret = crownlte_pwm_samsung_regs(h->pwm, r);
	if (ret) {
		mx_st_check(st, step, "PWM-READ", 0, (u32)ret);
		return;
	}
	bits = (r->tcon >> r->tcon_shift) & 0xf;
	if (running)
		mx_st_check(st, step, "TCON1",
			    MX_TCON_START | MX_TCON_AUTORELOAD | MX_TCON_INVERT, bits);
	else
		mx_st_check(st, step, "TCON1.AUTORELOAD|MANUAL|INVERT", MX_TCON_INVERT,
			    bits & (MX_TCON_AUTORELOAD | MX_TCON_MANUAL | MX_TCON_INVERT));
	ret = mx_st_pwm_expect(r, h->period, h->period / 2, &tcntb, &tcmpb, &ticks);
	if (ret) {
		mx_st_check(st, step, "PWM-CLOCK", 0, (u32)ret);
		return;
	}
	mx_st_check(st, step, "TCNTB1", tcntb, r->tcntb);
	mx_st_check(st, step, "TCMPB1", tcmpb, r->tcmpb);
	/* high ticks (TCNTB - TCMPB) of (TCNTB + 1): exactly half */
	mx_st_check(st, step, "TICKS-2xHIGH", r->tcntb + 1, 2 * (r->tcntb - r->tcmpb));
	if (running && r->tcnto[0] == r->tcnto[1])
		mx_st_check(st, step, "TCNTO1-moving", 1, 0);
}

/*
 * G-HAPTIC fail-safe self-test (samsung,haptic-selftest), in probe after
 * the 4.9 register init and before the sysfs files exist: an intensity-0
 * run through the normal run path (enable N), read back MCONFIG (EN, LRA,
 * DIVIDER), MAINCTRL1 BIASEN and the PWM (neutral 50 %, running); then the
 * normal stop path (enable 0): EN and LRA read off, PWM stopped at the
 * neutral duty (as 4.9's stop); then the probe-time init again (LRA,
 * DIVIDER on, EN off), read back. No run with intensity > 0.
 */
static int mx_haptic_selftest(struct mx_haptic *h)
{
	struct mx_st st = { .dev = &h->mx->client->dev, .what = "haptic" };
	struct crownlte_pwm_regs rr = { 0 }, rs = { 0 };
	struct mx_pmic *mx = h->mx;
	u8 mc_run = 0, m1_run = 0, mc_stop = 0, m1_stop = 0, mc_end = 0;
	u32 saved;
	int ret;

	mutex_lock(&h->lock);
	saved = h->intensity;
	h->intensity = 0;
	h->quarantined = false;		/* nothing else can reach it yet */
	mutex_unlock(&h->lock);

	ret = mx_haptic_run(h, 500);	/* 4.9 enable_store(500), intensity 0 */
	if (ret) {
		mx_st_check(&st, "run", "enable", 0, (u32)ret);
	} else {
		if (!mx_st_read(&st, mx, "run", "MCONFIG", MX_REG_MCONFIG, &mc_run))
			mx_st_check(&st, "run", "MCONFIG.EN|LRA|DIV",
				    MX_MOTOR_EN | MX_MOTOR_LRA | MX_DIVIDER_128,
				    mc_run & (MX_MOTOR_EN | MX_MOTOR_LRA | MX_DIVIDER_128));
		if (!mx_st_read(&st, mx, "run", "MAINCTRL1", MX_REG_MAINCTRL1, &m1_run))
			mx_st_check(&st, "run", "MAINCTRL1.BIASEN", MX_BIASEN,
				    m1_run & MX_BIASEN);
		mx_st_pwm(&st, h, "run", true, &rr);
	}

	ret = mx_haptic_run(h, 0);	/* 4.9 enable_store(0): the stop path */
	if (ret || h->off_owed)
		mx_st_check(&st, "stop", "enable0", 0, ret ? (u32)ret : 1);
	if (!mx_st_read(&st, mx, "stop", "MCONFIG", MX_REG_MCONFIG, &mc_stop))
		mx_st_check(&st, "stop", "MCONFIG.EN|LRA|DIV", MX_DIVIDER_128,
			    mc_stop & (MX_MOTOR_EN | MX_MOTOR_LRA | MX_DIVIDER_128));
	if (!mx_st_read(&st, mx, "stop", "MAINCTRL1", MX_REG_MAINCTRL1, &m1_stop))
		mx_st_check(&st, "stop", "MAINCTRL1.BIASEN", MX_BIASEN, m1_stop & MX_BIASEN);
	mx_st_pwm(&st, h, "stop", false, &rs);

	mutex_lock(&h->lock);
	h->intensity = saved;
	h->quarantined = true;		/* the probe registers it, or not */
	ret = h->off_owed ? -EIO : mx_haptic_init_regs(h);
	mutex_unlock(&h->lock);
	if (ret)
		mx_st_check(&st, "restore", "init", 0, (u32)ret);
	if (!mx_st_read(&st, mx, "restore", "MCONFIG", MX_REG_MCONFIG, &mc_end))
		mx_st_check(&st, "restore", "MCONFIG.EN|LRA|DIV",
			    MX_MOTOR_LRA | MX_DIVIDER_128,
			    mc_end & (MX_MOTOR_EN | MX_MOTOR_LRA | MX_DIVIDER_128));

	dev_info(st.dev,
		 "int15 selftest: haptic detail run mconfig=0x%02x mainctrl1=0x%02x tcon=0x%08x tcfg0=0x%x tcfg1=0x%x tcntb=%u tcmpb=%u tcnto=%u->%u clk=%lu; stop mconfig=0x%02x mainctrl1=0x%02x tcon=0x%08x tcntb=%u tcmpb=%u tcnto=%u; end mconfig=0x%02x period=%u\n",
		 mc_run, m1_run, rr.tcon, rr.tcfg0, rr.tcfg1, rr.tcntb, rr.tcmpb,
		 rr.tcnto[0], rr.tcnto[1], rr.rate, mc_stop, m1_stop, rs.tcon,
		 rs.tcntb, rs.tcmpb, rs.tcnto[1], mc_end, h->period);
	if (st.step) {
		dev_err(st.dev, "int15 selftest: haptic FAIL step=%s reg=%s want=0x%x got=0x%x\n",
			st.step, st.reg, st.want, st.got);
		return -EIO;
	}
	dev_info(st.dev,
		 "int15 selftest: haptic PASS intensity0-run: EN+LRA+DIV on, BIASEN, PWM %u/%u ticks running; stop: EN+LRA off, PWM stopped at %u/%u; init restored mconfig=0x%02x\n",
		 rr.tcntb - rr.tcmpb, rr.tcntb + 1, rs.tcntb - rs.tcmpb, rs.tcntb + 1,
		 mc_end);
	return 0;
}

static int mx_haptic_probe(struct mx_pmic *mx, struct device_node *np, bool selftest)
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
	/* 3. MOTOR_EN (and LRA) off first, whatever happened above (4.9 cleared EN at probe) */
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
		ret = mx_haptic_init_regs(h);
		if (ret)
			dev_err(dev, "haptic: register init failed: %d\n", ret);
	}
	mutex_unlock(&h->lock);
	if (ret)
		goto release;

	if (selftest) {
		ret = mx_haptic_selftest(h);
		if (ret || h->off_owed) {
			/*
			 * s1: blocked for the boot, kept (quarantined) for its
			 * cleanup: one more full stop now, and again at suspend,
			 * shutdown and remove; the EN-off retry if owed.
			 */
			mutex_lock(&h->lock);
			h->blocked = true;
			h->quarantined = true;
			mx_haptic_packets_clear(h);
			h->on = true;
			mx_haptic_stop_locked(h);
			mutex_unlock(&h->lock);
			dev_err(dev, "haptic: self-test failed: blocked for this boot%s\n",
				h->off_owed ? ", MOTOR_EN off unconfirmed: retrying, suspend refused" : "");
			return -EIO;
		}
	}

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
	/* 4.9 sec_device_create("motor"): duty, period */
	h->sec_dev = crownlte_sec_device_create(NULL, h, mx_motor_groups, "motor");
	if (IS_ERR(h->sec_dev)) {
		ret = PTR_ERR(h->sec_dev);
		h->sec_dev = NULL;
		device_unregister(h->to_dev);
		h->to_dev = NULL;
		class_unregister(&mx_timed_output_class);
		dev_err(dev, "haptic: sec motor device: %d\n", ret);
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
	/* a stop here is 4.9's enable 0: the packet sequence is dropped */
	mx_haptic_packets_clear(h);
	if (h->on || h->off_owed || h->blocked)
		mx_haptic_stop_locked(h);
	mutex_unlock(&h->lock);
}

static void mx_haptic_remove(struct mx_haptic *h)
{
	if (h->sec_dev) {
		crownlte_sec_device_destroy(h->sec_dev);
		h->sec_dev = NULL;
	}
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

static int mx_led_blink(struct mx_led *l, unsigned int on, unsigned int off)
{
	return mx_update(l->mx, MX_LED, MX_REG_LEDBLNK, 0xff,
			 (mx_blnk_on(on) << 4) | mx_blnk_off(off));
}

/* 4.9 max77705_rgb_ramp() */
static int mx_led_ramp(struct mx_led *l, int up, int down)
{
	return mx_update(l->mx, MX_LED, MX_REG_LEDRMP, 0xff, mx_led_ramp_val(up, down));
}

/*
 * 4.9 max77705_rgb_set_state(): ratio (the low-power ones when led_lowpower
 * is exactly 1), current (or the LEDEN bits cleared for 0), then the 2-bit
 * LEDEN state. A failed current write skips the LEDEN write (deliberate:
 * 4.9 went on and enabled the LED at an unknown current).
 */
/* every LEDEN write; s1: no enable bit after a failed self-test */
static int mx_led_leden(struct mx_led *l, u8 mask, u8 val)
{
	if (l->blocked && (val & mask))
		return -EPERM;
	return mx_update(l->mx, MX_LED, MX_REG_LEDEN, mask, val);
}

static int mx_led_set_state(struct mx_led *l, int n, unsigned int br, u8 state)
{
	u8 v = mx_led_ratio_br(br, l->lowpower == 1 ? l->ratio_low[n] : l->ratio[n]);
	int ret;

	if (!v)
		ret = mx_led_leden(l, 3 << (2 * n), 0);
	else
		ret = mx_update(l->mx, MX_LED, MX_REG_LED0BRT + n, 0xff, v);
	if (!ret)
		ret = mx_led_leden(l, 3 << (2 * n), state << (2 * n));
	l->touched = true;
	return ret;
}

/* 4.9 max77705_rgb_reset() */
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

/*
 * s2: a blocked LED (failed self-test) owns whatever it found lit: the 4.9
 * reset, then all of LEDEN (incl. the unused LED0 bits) cleared.
 */
static int mx_led_all_off(struct mx_led *l)
{
	int ret = mx_led_reset(l);

	return mx_led_leden(l, 0xff, 0) ?: ret;
}

/* 4.9 store_max77705_rgb_blink() after the parse (leds-max77705-rgb.c:674-763). l->lock held. */
static int mx_led_do_blink(struct mx_led *l, u32 color, unsigned int on,
			   unsigned int off)
{
	u8 c[4], en = 0;
	int n, ret;

	l->dynamic_current = l->lowpower == 1 ? l->low_current : l->normal_current;
	ret = mx_led_reset(l);
	mx_led_blink_colors(color, l->dynamic_current, l->normal_current, l->ratio, c);
	for (n = MX_RED; n <= MX_BLUE; n++) {
		if (!c[n])
			continue;
		ret |= mx_led_set_state(l, n, c[n], LED_DISABLE);
		en |= LED_BLINK << (2 * n);
	}
	ret |= mx_led_blink(l, on, off);
	/* s2: never enable over a failed configuration write; off instead */
	if (!ret)
		ret = mx_led_leden(l, 0xff, en);
	if (ret) {
		mx_led_reset(l);
		return -EIO;
	}
	return 0;
}

/*
 * 4.9 store_max77705_rgb_blink(): "0x%8x %5d %5d" (signed times, used as
 * unsigned: a negative time is the longest code); no field parsed ->
 * logged, count returned, nothing changed. -EIO on an I2C failure
 * (deliberate: 4.9 returned count; the light HAL ignores the result).
 */
static ssize_t led_blink_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct mx_led *l = dev_get_drvdata(dev);
	unsigned int color = 0;
	int on = 0, off = 0, ret;

	if (sscanf(buf, "0x%8x %5d %5d", &color, &on, &off) == 0) {
		dev_err(dev, "fail to get led_blink value.\n");
		return count;
	}
	mutex_lock(&l->lock);
	ret = mx_led_do_blink(l, color, on, off);
	if (ret || crownlte_loglimit(&mx_led_ll))
		dev_info(dev, "led_blink 0x%08x %d %d lowpower %u: %s\n", color,
			 on, off, l->lowpower, ret ? "FAILED" : "ok");
	mutex_unlock(&l->lock);
	return ret ? -EIO : count;
}

/* 4.9 max77705_rgb_get(): 0 when off or unreadable, else the current */
static u8 mx_led_get(struct mx_led *l, int n)
{
	u8 v = 0;

	if (mx_read_locked(l->mx, MX_REG_LEDEN, &v) || !(v & (3 << (2 * n))))
		return 0;
	if (mx_read_locked(l->mx, MX_REG_LED0BRT + n, &v))
		return 0;
	return v;
}

/* 4.9 show_max77705_rgb_blink(): 1 when any colour is enabled with a current */
static ssize_t led_blink_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct mx_led *l = dev_get_drvdata(dev);
	u8 r = mx_led_get(l, MX_RED), g = mx_led_get(l, MX_GREEN), b = mx_led_get(l, MX_BLUE);

	return sysfs_emit(buf, "%d\n", !!(r | g | b));
}
static DEVICE_ATTR(led_blink, 0660, led_blink_show, led_blink_store);

static ssize_t led_pattern_show(struct device *dev, struct device_attribute *attr,
				char *buf)
{
	struct mx_led *l = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(l->pattern));
}

/*
 * 4.9 store_max77705_rgb_pattern(): one digit; nothing parsed -> logged,
 * count; 0 = all off (the current is not reloaded); 7-9 = all off with the
 * current reloaded. -EIO on an I2C failure (deliberate, see led_blink).
 */
static ssize_t led_pattern_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct mx_led *l = dev_get_drvdata(dev);
	int mode = 0, ret;
	u8 cur;

	if (sscanf(buf, "%1d", &mode) == 0) {
		dev_err(dev, "fail to get led_pattern mode.\n");
		return count;
	}
	mutex_lock(&l->lock);
	l->pattern = mode;
	ret = mx_led_reset(l);
	/* s2: every step only after the previous one read back (4.9 order) */
	if (mode == 0 || ret)
		goto out;
	cur = l->dynamic_current = l->lowpower == 1 ? l->low_current : l->normal_current;
	switch (mode) {
	case 1:		/* charging */
		ret = mx_led_set_state(l, MX_RED, cur, LED_ALWAYS_ON);
		break;
	case 2:		/* charging error */
		ret = mx_led_blink(l, 500, 500);
		if (!ret)
			ret = mx_led_set_state(l, MX_RED, cur, LED_BLINK);
		break;
	case 3:		/* missed notification */
		ret = mx_led_blink(l, 500, 5000);
		if (!ret)
			ret = mx_led_set_state(l, MX_BLUE, cur, LED_BLINK);
		break;
	case 4:		/* low battery */
		ret = mx_led_blink(l, 500, 5000);
		if (!ret)
			ret = mx_led_set_state(l, MX_RED, cur, LED_BLINK);
		break;
	case 5:		/* fully charged */
		ret = mx_led_set_state(l, MX_GREEN, cur, LED_ALWAYS_ON);
		break;
	case 6:		/* powering */
		ret = mx_led_ramp(l, 800, 800);
		if (!ret)
			ret = mx_led_blink(l, 200, 200);
		if (!ret)
			ret = mx_led_set_state(l, MX_BLUE, cur, LED_ALWAYS_ON);
		if (!ret)
			ret = mx_led_set_state(l, MX_GREEN, cur, LED_BLINK);
		break;
	default:	/* 4.9: unknown patterns leave everything off */
		break;
	}
	/* s2: a failed step: off, never half a pattern */
	if (ret)
		mx_led_reset(l);
out:
	mutex_unlock(&l->lock);
	return ret ? -EIO : count;
}
static DEVICE_ATTR(led_pattern, 0660, led_pattern_show, led_pattern_store);

static ssize_t led_brightness_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct mx_led *l = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(l->dynamic_current));
}

/* 4.9: u8, a parse error ignored (count); leaves low-power mode */
static ssize_t led_brightness_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct mx_led *l = dev_get_drvdata(dev);
	u8 v;

	if (kstrtou8(buf, 0, &v)) {
		dev_err(dev, "fail to get led_brightness.\n");
		return count;
	}
	mutex_lock(&l->lock);
	l->lowpower = 0;
	l->dynamic_current = v;
	mutex_unlock(&l->lock);
	return count;
}
static DEVICE_ATTR(led_brightness, 0660, led_brightness_show, led_brightness_store);

static ssize_t led_lowpower_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct mx_led *l = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(l->lowpower));
}

/* 4.9: any u8 is stored (low power only when it is 1); parse error ignored */
static ssize_t led_lowpower_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct mx_led *l = dev_get_drvdata(dev);
	u8 v;

	if (kstrtou8(buf, 0, &v)) {
		dev_err(dev, "fail to get led_lowpower.\n");
		return count;
	}
	mutex_lock(&l->lock);
	l->lowpower = v;
	mutex_unlock(&l->lock);
	return count;
}
static DEVICE_ATTR(led_lowpower, 0660, led_lowpower_show, led_lowpower_store);

/* 4.9 store_led_r/g/b(): the full value through the ratio, then the clamp */
static ssize_t mx_led_single(struct device *dev, const char *buf, size_t count,
			     int n)
{
	struct mx_led *l = dev_get_drvdata(dev);
	unsigned int v;
	int ret;

	if (kstrtouint(buf, 0, &v)) {
		dev_err(dev, "fail to get brightness.\n");
		return count;
	}
	mutex_lock(&l->lock);
	ret = mx_led_set_state(l, n, v, v ? LED_ALWAYS_ON : LED_DISABLE);
	/* s2: a failed enable leaves that colour off */
	if (ret && v)
		mx_led_set_state(l, n, 0, LED_DISABLE);
	mutex_unlock(&l->lock);
	return ret ? -EIO : count;
}

static ssize_t led_r_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	return mx_led_single(dev, buf, count, MX_RED);
}
static DEVICE_ATTR(led_r, 0220, NULL, led_r_store);

static ssize_t led_g_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	return mx_led_single(dev, buf, count, MX_GREEN);
}
static DEVICE_ATTR(led_g, 0220, NULL, led_g_store);

static ssize_t led_b_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	return mx_led_single(dev, buf, count, MX_BLUE);
}
static DEVICE_ATTR(led_b, 0220, NULL, led_b_store);

static struct attribute *mx_led_attrs[] = {
	&dev_attr_led_r.attr,
	&dev_attr_led_g.attr,
	&dev_attr_led_b.attr,
	&dev_attr_led_pattern.attr,
	&dev_attr_led_blink.attr,
	&dev_attr_led_brightness.attr,
	&dev_attr_led_lowpower.attr,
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

/*
 * G-LED self-test (samsung,led-selftest), in probe before /sys/class/sec/led
 * exists: the led_blink path with "0x00000001 500 500" (blue, the lowest
 * current code, blinking), read back LEDEN, LED3BRT, LEDRMP, LEDBLNK; then
 * the off path (4.9 max77705_rgb_reset, led_pattern 0): LEDEN, LEDRMP and
 * LEDBLNK read back 0 and LED3BRT as 4.9's off leaves it (unchanged); then
 * LED3BRT back to its value from before the test. The LED is lit for the
 * few ms of the read-back only.
 */
static int mx_led_selftest(struct mx_led *l)
{
	struct mx_st st = { .dev = &l->mx->client->dev, .what = "led" };
	struct mx_pmic *mx = l->mx;
	u8 c[4], pre[4] = { 0 }, run[4] = { 0 }, off[4] = { 0 }, bmax;
	static const u8 regs[4] = { MX_REG_LEDEN, MX_REG_LED0BRT + MX_BLUE,
				    MX_REG_LEDRMP, MX_REG_LEDBLNK };
	static const char *const names[4] = { "LEDEN", "LED3BRT", "LEDRMP", "LEDBLNK" };
	int i, ret;

	for (i = 0; i < 4; i++)
		if (mx_st_read(&st, mx, "pre", names[i], regs[i], &pre[i]))
			break;
	if (st.step)
		goto out;

	/* expected values from the 4.9 maths */
	mx_led_blink_colors(0x00000001, l->normal_current, l->normal_current, l->ratio, c);
	bmax = mx_led_ratio_br(c[MX_BLUE], l->ratio[MX_BLUE]);

	mutex_lock(&l->lock);
	ret = mx_led_do_blink(l, 0x00000001, 500, 500);
	mutex_unlock(&l->lock);
	if (ret)
		mx_st_check(&st, "blink", "write", 0, (u32)ret);
	for (i = 0; i < 4; i++)
		mx_st_read(&st, mx, "blink", names[i], regs[i], &run[i]);
	mx_st_check(&st, "blink", "LEDEN", LED_BLINK << (2 * MX_BLUE), run[0]);
	mx_st_check(&st, "blink", "LED3BRT", bmax, run[1]);
	mx_st_check(&st, "blink", "LEDRMP", 0, run[2]);
	mx_st_check(&st, "blink", "LEDBLNK", (mx_blnk_on(500) << 4) | mx_blnk_off(500),
		    run[3]);

	mutex_lock(&l->lock);
	ret = mx_led_reset(l);
	mutex_unlock(&l->lock);
	if (ret)
		mx_st_check(&st, "off", "write", 0, (u32)ret);
	for (i = 0; i < 4; i++)
		mx_st_read(&st, mx, "off", names[i], regs[i], &off[i]);
	mx_st_check(&st, "off", "LEDEN", 0, off[0]);
	mx_st_check(&st, "off", "LED3BRT", bmax, off[1]);
	mx_st_check(&st, "off", "LEDRMP", 0, off[2]);
	mx_st_check(&st, "off", "LEDBLNK", 0, off[3]);

	/* the current register back to its pre-test value (not lit: LEDEN is 0) */
	if (!(off[0] & (3 << (2 * MX_BLUE)))) {
		ret = mx_update(mx, MX_LED, MX_REG_LED0BRT + MX_BLUE, 0xff, pre[1]);
		if (ret)
			mx_st_check(&st, "restore", "LED3BRT", 0, (u32)ret);
	}
out:
	dev_info(st.dev,
		 "int15 selftest: led detail pre leden=0x%02x led3brt=0x%02x ledrmp=0x%02x ledblnk=0x%02x; blink 0x%02x 0x%02x 0x%02x 0x%02x; off 0x%02x 0x%02x 0x%02x 0x%02x\n",
		 pre[0], pre[1], pre[2], pre[3], run[0], run[1], run[2], run[3],
		 off[0], off[1], off[2], off[3]);
	if (st.step) {
		/* the caller blocks the LED and turns it off (never left lit) */
		dev_err(st.dev, "int15 selftest: led FAIL step=%s reg=%s want=0x%x got=0x%x\n",
			st.step, st.reg, st.want, st.got);
		return -EIO;
	}
	dev_info(st.dev,
		 "int15 selftest: led PASS blink: LEDEN=0x%02x LED3BRT=0x%02x LEDBLNK=0x%02x; off: LEDEN=0x00 LEDRMP=0x00 LEDBLNK=0x00 LED3BRT=0x%02x; LED3BRT restored 0x%02x\n",
		 run[0], run[1], run[3], off[1], pre[1]);
	return 0;
}

static int mx_led_probe(struct mx_pmic *mx, struct device_node *np, bool selftest)
{
	static const char *const sfx[] = { "_uu", "_bk", "_wh", "_gd", "_sv",
					   "_gr", "_bl", "_pg" };
	struct device *dev = &mx->client->dev;
	unsigned int wc = mx_window_color();
	const char *s = wc < ARRAY_SIZE(sfx) ? sfx[wc] : "";
	u32 type = 0;
	struct mx_led *l;
	int ret;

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
	if ((u8)type != 0)
		s = "";	/* 4.9 (u8 led_device_type): the window colour suffix only for type 0 */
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

	if (selftest) {
		ret = mx_led_selftest(l);
		if (ret) {
			/* s1: blocked for the boot, kept for the off path (shutdown, remove) */
			mutex_lock(&l->lock);
			l->blocked = true;
			if (mx_led_all_off(l))
				dev_err(dev, "led: off after the failed self-test failed, retried at shutdown\n");
			mutex_unlock(&l->lock);
			mx->led = l;
			dev_err(dev, "led: self-test failed: blocked for this boot\n");
			return ret;
		}
	}

	/* no parent: the vendor policy labels /sys/devices/virtual/sec/led/led_blink */
	l->sec_dev = crownlte_sec_device_create(NULL, l, mx_led_groups, "led");
	if (IS_ERR(l->sec_dev))
		return dev_err_probe(dev, PTR_ERR(l->sec_dev), "led: sec device\n");
	dev_info(dev, "led: window colour %u (%s), current %u/%u, ratio %u/%u/%u\n",
		 wc, *s ? s : "none", l->normal_current, l->low_current,
		 l->ratio[MX_RED], l->ratio[MX_GREEN], l->ratio[MX_BLUE]);
	mx->led = l;
	return 0;
}

/* 4.9 max77705_rgb_shutdown() always resets; remove only what we lit */
static void mx_led_off(struct mx_led *l, bool always)
{
	mutex_lock(&l->lock);
	if (l->blocked) {
		if (mx_led_all_off(l))	/* s2: what a blocked LED found lit */
			dev_err(&l->mx->client->dev, "led: off failed\n");
	} else if ((always || l->touched) && mx_led_reset(l)) {
		dev_err(&l->mx->client->dev, "led: off failed\n");
	}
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
		 mx->haptic && mx->haptic->blocked ? "selftest-failed" :
		 mx->haptic && mx->haptic->quarantined ? "quarantined-off-owed" :
		 hret ? "error" : "armed",
		 !mx->gate[MX_LED] ? "gate-closed" :
		 mx->led && mx->led->blocked ? "selftest-failed" :
		 lret ? "error" : "armed");
}

static int mx_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct device_node *hnp, *lnp;
	bool hst, lst;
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
	/* int15 trial self-test switches (never in the daily DTB) */
	hst = hnp && of_property_read_bool(hnp, "samsung,haptic-selftest");
	lst = lnp && of_property_read_bool(lnp, "samsung,led-selftest");

	if (mx->gate[MX_HAPTIC]) {
		hret = mx_haptic_probe(mx, hnp, hst);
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
		if (hst)
			dev_info(dev, "int15 selftest: haptic SKIP gate G-HAPTIC closed\n");
	}
	if (mx->gate[MX_LED]) {
		lret = mx_led_probe(mx, lnp, lst);
		/* never defer once the haptic may own hardware state */
		if (lret) {
			dev_err(dev, "led: not registered (%d)\n", lret);
			/* a blocked LED keeps the gate for its off path only */
			if (!mx->led)
				mx->gate[MX_LED] = false;
		}
	} else {
		dev_info(dev, "led: gate G-LED closed, nothing registered or written\n");
		if (lst)
			dev_info(dev, "int15 selftest: led SKIP gate G-LED closed\n");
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
		mx_led_off(mx->led, false);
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
		mx_led_off(mx->led, true);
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
	if (!h->quarantined && mx_haptic_init_regs(h))
		dev_err(dev, "haptic: register re-init after resume failed, retried before the next run\n");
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
