// SPDX-License-Identifier: GPL-2.0
/*
 * Galaxy Note9 (crownlte) Semtech SX9320 grip (SAR) sensor.
 *
 * Port of the 4.9 vendor driver drivers/sensorhub/brcm/sx9320.c with the
 * same userspace interface: input device "grip_sensor" (EV_REL REL_MISC
 * 1 = grip, 2 = release; REL_MAX = flush), its enable/flush attributes
 * and the /sys/class/sensor_event/symlink/grip_sensor link, and the
 * /sys/class/sensors/grip_sensor attributes the vendor rc chowns to
 * system:radio. The register table, its DT overrides, the soft reset,
 * the enable/disable and compensation sequences, the falling-edge IRQ with
 * a 100 ms deferred read, the 3 s wakeup and the suspend nIRQ drain are
 * those of 4.9.
 *
 * Differences from 4.9 (see /mnt/ssd/hw1/notes-grip.md):
 *  - no kernel file I/O: the hall_ic sysfs poll is replaced by an input
 *    handler on SW_LID (closed -> one compensation, as 4.9 on "CLOSE");
 *  - the CCIC/MUIC attach notifiers are replaced by a power-supply
 *    notifier (external supply online change -> one compensation);
 *  - register_write / register_read / readback are not created (arbitrary
 *    register write incl. I2CADDR and soft reset; register dumps);
 *  - the chip is initialised synchronously in (asynchronous) probe, so the
 *    interface only appears for a configured chip;
 *  - I2C retries, nIRQ stuck-low and lost-IRQSTAT recovery, IRQ storm and
 *    I2C-failure back-off, bounded sysfs input, locking.
 *
 * No regulator: 4.9 manages no supply for the chip (always-on rail). An
 * unpowered or absent chip fails the WHOAMI read and the probe fails.
 *
 * hw6 (Documentation/crownlte/hardware-6.md section 2): the state reported
 * while the chip cannot be read (STAT0 unreadable at enable/onoff, IRQ
 * reads failing or an nIRQ storm muting the line). Default as 4.9:
 * release at enable, the last state otherwise. With the DT option
 * samsung,grip-fail-safe-grip or sysfs fail_safe = 1: grip (the SAR
 * back-off stays on); the next good STAT0 read resyncs.
 */

#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm.h>
#include <linux/pm_wakeup.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>
#include <soc/samsung/crownlte_loglimit.h>

/* Samsung sensors class: drivers/sensorhub/brcm/sensors_core.c (SENSORS_SSP_BBD) */
extern struct class *sensors_class;
int sensors_create_symlink(struct input_dev *inputdev);
void sensors_remove_symlink(struct input_dev *inputdev);

#define VENDOR_NAME		"SEMTECH"
#define MODEL_NAME		"SX9320"
#define MODULE_NAME		"grip_sensor"

/* registers (4.9 sx9320_reg.h) */
#define SX9320_IRQSTAT_REG	0x00
#define SX9320_STAT0_REG	0x01
#define SX9320_STAT2_REG	0x03
#define SX9320_IRQ_ENABLE_REG	0x05
#define SX9320_IRQCFG0_REG	0x06
#define SX9320_IRQCFG1_REG	0x07
#define SX9320_GNRLCTRL0_REG	0x10
#define SX9320_GNRLCTRL1_REG	0x11
#define SX9320_AFECTRL0_REG	0x20
#define SX9320_AFECTRL3_REG	0x23
#define SX9320_AFECTRL4_REG	0x24
#define SX9320_AFECTRL6_REG	0x26
#define SX9320_AFECTRL7_REG	0x27
#define SX9320_AFEPH0_REG	0x28
#define SX9320_AFEPH1_REG	0x29
#define SX9320_AFEPH2_REG	0x2a
#define SX9320_AFEPH3_REG	0x2b
#define SX9320_AFECTRL9_REG	0x2d
#define SX9320_PROXCTRL0_REG	0x30
#define SX9320_PROXCTRL1_REG	0x31
#define SX9320_PROXCTRL2_REG	0x32
#define SX9320_PROXCTRL3_REG	0x33
#define SX9320_PROXCTRL4_REG	0x34
#define SX9320_PROXCTRL5_REG	0x35
#define SX9320_PROXCTRL6_REG	0x36
#define SX9320_PROXCTRL7_REG	0x37
#define SX9320_ADVCTRL0_REG	0x40
#define SX9320_REGSENSORSELECT	0x60
#define SX9320_REGUSEMSB	0x61
#define SX9320_REGUSELSB	0x62
#define SX9320_REGAVGMSB	0x63
#define SX9320_REGAVGLSB	0x64
#define SX9320_REGOFFSETMSB	0x67
#define SX9320_REGOFFSETLSB	0x68
#define SX9320_SOFTRESET_REG	0x9f
#define SX9320_WHOAMI_REG	0xfa

#define SX9320_IRQSTAT_TOUCH_FLAG	0x40
#define SX9320_IRQSTAT_RELEASE_FLAG	0x20
#define IRQ_PROCESS_CONDITION	(SX9320_IRQSTAT_TOUCH_FLAG | SX9320_IRQSTAT_RELEASE_FLAG)
#define SX9320_IRQ_ENABLE_VAL	0x70	/* touch | release | compdone (4.9) */
#define SX9320_SOFTRESET	0xde
#define SX9320_COMPENSATE_ALL	0x0f	/* STAT2: compensate PH0..PH3 */
#define PHX_STATUS_REG		0x01	/* STAT0 PH0 prox bit, << phen */

#define SX9320_SMALL_RANGE_VALUE	26500
#define SX9320_LARGE_RANGE_VALUE	53000

#define DIFF_READ_NUM		10
#define GRIP_LOG_TIME		15	/* debug ticks (2 s) between data logs */

#define IDLE			0
#define ACTIVE			1
#define NONE_ENABLE		-1
#define IDLE_STATE		0
#define TOUCH_STATE		1

/* robustness bounds (not in 4.9) */
#define SX9320_I2C_TRIES	3
#define SX9320_INIT_TRIES	3
#define SX9320_STORM_IRQS	64	/* nIRQ edges per second before muting */
#define SX9320_BACKOFF_MIN_MS	5000
#define SX9320_BACKOFF_MAX_MS	60000
#define SX9320_I2C_FAIL_MUTE	5	/* consecutive failed IRQ reads */
#define SX9320_IRQ_REQUEUE_MAX	10	/* back-to-back nIRQ-still-low passes */

struct sx9320_reg {
	u8 reg;
	u8 val;
};

/* 4.9 setup_reg[]; the index comments are the ones 4.9 patches from DT */
static const struct sx9320_reg sx9320_default_regs[] = {
	{ SX9320_GNRLCTRL0_REG,	0x16 },	/* 0: scan period */
	{ SX9320_IRQ_ENABLE_REG, 0x00 },
	{ SX9320_GNRLCTRL1_REG,	0x20 },	/* 2: PHEN all off */
	{ SX9320_AFECTRL0_REG,	0x00 },
	{ SX9320_AFECTRL3_REG,	0x00 },
	{ SX9320_AFECTRL4_REG,	0x44 },	/* 5: sampling freq / resolution ph0/1 */
	{ SX9320_AFECTRL6_REG,	0x00 },
	{ SX9320_AFECTRL7_REG,	0x44 },	/* 7: sampling freq / resolution ph2/3 */
	{ SX9320_AFEPH0_REG,	0x2a },	/* 8..11: CS usage per phase */
	{ SX9320_AFEPH1_REG,	0x2a },
	{ SX9320_AFEPH2_REG,	0x2a },
	{ SX9320_AFEPH3_REG,	0x26 },
	{ SX9320_PROXCTRL0_REG,	0x09 },	/* 12: rawfilt / gain ph0/1 */
	{ SX9320_PROXCTRL1_REG,	0x09 },	/* 13: rawfilt / gain ph2/3 */
	{ SX9320_PROXCTRL2_REG,	0x20 },	/* 14: avgthresh */
	{ SX9320_PROXCTRL3_REG,	0x20 },
	{ SX9320_PROXCTRL4_REG,	0x0c },	/* 16: avgposfilt / avgnegfilt */
	{ SX9320_PROXCTRL5_REG,	0x00 },	/* 17: debouncer / hysteresis */
	{ SX9320_PROXCTRL6_REG,	0x08 },	/* 18: threshold ph0/1 */
	{ SX9320_PROXCTRL7_REG,	0x08 },	/* 19: threshold ph2/3 */
	{ SX9320_ADVCTRL0_REG + 0,  0x00 },
	{ SX9320_ADVCTRL0_REG + 1,  0x00 },
	{ SX9320_ADVCTRL0_REG + 2,  0x00 },
	{ SX9320_ADVCTRL0_REG + 3,  0x00 },
	{ SX9320_ADVCTRL0_REG + 4,  0x00 },
	{ SX9320_ADVCTRL0_REG + 5,  0x05 },
	{ SX9320_ADVCTRL0_REG + 6,  0x00 },
	{ SX9320_ADVCTRL0_REG + 7,  0x00 },
	{ SX9320_ADVCTRL0_REG + 8,  0x00 },
	{ SX9320_ADVCTRL0_REG + 9,  0x00 },
	{ SX9320_ADVCTRL0_REG + 10, 0x00 },
	{ SX9320_ADVCTRL0_REG + 11, 0x00 },
	{ SX9320_ADVCTRL0_REG + 12, 0x00 },
	{ SX9320_ADVCTRL0_REG + 13, 0x00 },
	{ SX9320_ADVCTRL0_REG + 14, 0x80 },
	{ SX9320_ADVCTRL0_REG + 15, 0x0c },
	{ SX9320_ADVCTRL0_REG + 16, 0x00 },
	{ SX9320_ADVCTRL0_REG + 17, 0x00 },
	{ SX9320_ADVCTRL0_REG + 18, 0x00 },
	{ SX9320_ADVCTRL0_REG + 19, 0x00 },
	{ SX9320_ADVCTRL0_REG + 20, 0x00 },
	{ SX9320_IRQCFG0_REG,	0x00 },
	{ SX9320_IRQCFG1_REG,	0x80 },	/* 42 */
	{ SX9320_AFECTRL9_REG,	0x08 },	/* 43: analog gain */
};

#define SX9320_NREGS	ARRAY_SIZE(sx9320_default_regs)

static struct crownlte_loglimit sx9320_ll_event =
	CROWNLTE_LOGLIMIT_INIT("sx9320 grip state changes", 20);
static struct crownlte_loglimit sx9320_ll_data =
	CROWNLTE_LOGLIMIT_INIT("sx9320 grip data reads", 10);
static struct crownlte_loglimit sx9320_ll_ctrl =
	CROWNLTE_LOGLIMIT_INIT("sx9320 grip control", 20);
static struct crownlte_loglimit sx9320_ll_resync =
	CROWNLTE_LOGLIMIT_INIT("sx9320 grip state resyncs", 10);

#define sx_routine(ll, dev, fmt, ...)					\
do {									\
	if (crownlte_loglimit(ll))					\
		dev_info(dev, fmt, ##__VA_ARGS__);			\
	else								\
		dev_dbg(dev, fmt, ##__VA_ARGS__);			\
} while (0)

struct sx9320 {
	struct i2c_client *client;
	struct device *dev;
	struct input_dev *input;
	struct device *sdev;		/* /sys/class/sensors/grip_sensor */
	struct gpio_desc *nirq;
	int irq;

	struct mutex lock;		/* chip access and reported state */
	struct mutex ctrl_lock;		/* enable / disable */
	struct mutex irq_lock;		/* irq_* below */
	bool irq_want, irq_muted, irq_on, wake_on, irq_dead;
	unsigned long storm_start;
	unsigned int storm_cnt;
	unsigned int backoff_ms;
	unsigned int i2c_fail;
	unsigned int requeue;

	struct delayed_work irq_work;
	struct delayed_work debug_work;
	struct delayed_work unmute_work;
	struct delayed_work psy_work;
	struct work_struct comp_work;
	struct notifier_block psy_nb;
	bool psy_nb_on;
	int psy_online;
	struct input_handler lid_handler;
	bool lid_on;
	unsigned long lid_closed;	/* bit 0 */

	struct sx9320_reg regs[SX9320_NREGS];

	bool init_done;
	bool stopping;			/* remove / shutdown: no more chip access */
	bool suspended;
	bool skip_data;
	bool rsvd_logged;		/* reserved-bit differences logged once */
	bool irq_en_ok;
	bool enabled;

	u8 normal_th, normal_th_buf;
	u8 phen, gain, again, scan_period, range, sampling_freq, resolution;
	u8 rawfilt, hyst, avgposfilt, avgnegfilt, avgthresh, debouncer;
	u8 afeph[4];
	int again_ch;
	int state;
	int debug_count;
	int diff_avg, diff_cnt, sum_diff;
	int irq_count;
	bool abnormal_mode;
	s32 capmain, useful, useful_avg, diff, max_diff, max_normal_diff;
	s16 avg;
	u16 offset;
	u16 freq;
	int ch1_state, ch2_state;

	/* hw6: report grip while the chip cannot be read (d->lock) */
	bool fail_grip;
	unsigned int fail_safe_reports;
};

/* ---- I2C ---- */

static int sx9320_read(struct sx9320 *d, u8 reg, u8 *val)
{
	int ret = -EIO, i;

	if (d->suspended)
		return -EBUSY;
	for (i = 0; i < SX9320_I2C_TRIES; i++) {
		ret = i2c_smbus_read_byte_data(d->client, reg);
		if (ret >= 0) {
			*val = ret;
			return 0;
		}
		usleep_range(1000, 2000);
	}
	dev_err_ratelimited(d->dev, "read 0x%02x failed: %d\n", reg, ret);
	return ret;
}

static int sx9320_write(struct sx9320 *d, u8 reg, u8 val)
{
	int ret = -EIO, i;

	if (d->suspended)
		return -EBUSY;
	for (i = 0; i < SX9320_I2C_TRIES; i++) {
		ret = i2c_smbus_write_byte_data(d->client, reg, val);
		if (!ret)
			return 0;
		usleep_range(1000, 2000);
	}
	dev_err_ratelimited(d->dev, "write 0x%02x=0x%02x failed: %d\n", reg, val, ret);
	return ret;
}

static int sx9320_nirq(struct sx9320 *d)
{
	return gpiod_get_raw_value_cansleep(d->nirq);	/* 0 = asserted (active low) */
}

static u8 sx9320_read_irqstate(struct sx9320 *d)
{
	u8 val = 0;

	if (sx9320_read(d, SX9320_IRQSTAT_REG, &val))
		return 0;
	return val;
}

static u8 sx9320_thresh_reg(struct sx9320 *d)
{
	return d->phen < 2 ? SX9320_PROXCTRL6_REG : SX9320_PROXCTRL7_REG;
}

static int sx9320_compensate(struct sx9320 *d)
{
	return sx9320_write(d, SX9320_STAT2_REG, SX9320_COMPENSATE_ALL);
}

/* ---- IRQ line state (want && !muted && !dead) ---- */

static void sx9320_irq_sync(struct sx9320 *d)
{
	bool on;

	mutex_lock(&d->irq_lock);
	on = d->irq_want && !d->irq_muted && !d->irq_dead;
	if (on && !d->irq_on)
		enable_irq(d->irq);
	else if (!on && d->irq_on)
		disable_irq_nosync(d->irq);
	d->irq_on = on;

	/* a muted line must not wake (or abort) a suspend either */
	if (on && !d->wake_on) {
		if (!enable_irq_wake(d->irq))
			d->wake_on = true;
		else
			dev_err(d->dev, "enable_irq_wake failed\n");
	} else if (!on && d->wake_on) {
		disable_irq_wake(d->irq);
		d->wake_on = false;
	}
	mutex_unlock(&d->irq_lock);
}

/* mute the IRQ and retry later with doubling back-off (storm or dead bus) */
static void sx9320_irq_backoff(struct sx9320 *d, const char *why)
{
	unsigned int ms;

	mutex_lock(&d->irq_lock);
	if (d->irq_muted || d->irq_dead) {
		mutex_unlock(&d->irq_lock);
		return;
	}
	d->irq_muted = true;
	ms = d->backoff_ms;
	d->backoff_ms = min(d->backoff_ms * 2, (unsigned int)SX9320_BACKOFF_MAX_MS);
	mutex_unlock(&d->irq_lock);
	sx9320_irq_sync(d);
	dev_err(d->dev, "%s: IRQ muted for %u ms\n", why, ms);
	queue_delayed_work(system_freezable_wq, &d->unmute_work, msecs_to_jiffies(ms));
}

/* ---- chip setup ---- */

static void sx9320_set_field(struct sx9320 *d, int idx, int end, int start, u8 val)
{
	u8 mask = GENMASK(end, start);

	d->regs[idx].val = (d->regs[idx].val & ~mask) | ((val << start) & mask);
}

static void sx9320_get_again(struct sx9320 *d)
{
	switch (d->again) {
	case 0x06:
		d->again_ch = 1247;
		break;
	case 0x0b:
		d->again_ch = 768;
		break;
	case 0x0f:
		d->again_ch = 552;
		break;
	case 0x08:
	default:
		d->again_ch = 1000;
	}
}

static void sx9320_initialize_variable(struct sx9320 *d)
{
	int i;

	d->state = IDLE;
	d->skip_data = false;
	d->debug_count = 0;
	d->normal_th_buf = d->normal_th;
	d->ch1_state = IDLE;
	d->init_done = false;
	d->enabled = false;

	for (i = 0; i < SX9320_NREGS; i++)
		d->regs[i] = sx9320_default_regs[i];

	/* sampling freq, resolution, rawfilt, gain depend on the phase */
	if (d->phen < 2) {
		sx9320_set_field(d, 5, 7, 3, d->sampling_freq);
		sx9320_set_field(d, 5, 2, 0, d->resolution);
		sx9320_set_field(d, 12, 2, 0, d->rawfilt);
		sx9320_set_field(d, 12, 5, 3, d->gain);
	} else {
		sx9320_set_field(d, 7, 7, 3, d->sampling_freq);
		sx9320_set_field(d, 7, 2, 0, d->resolution);
		sx9320_set_field(d, 13, 2, 0, d->rawfilt);
		sx9320_set_field(d, 13, 5, 3, d->gain);
	}
	sx9320_set_field(d, 0, 4, 0, d->scan_period);
	sx9320_set_field(d, 43, 3, 0, d->again);
	sx9320_set_field(d, 14, 5, 0, d->avgthresh);
	sx9320_set_field(d, 16, 2, 0, d->avgposfilt);
	sx9320_set_field(d, 16, 5, 3, d->avgnegfilt);
	sx9320_set_field(d, 17, 3, 2, d->debouncer);
	sx9320_set_field(d, 17, 5, 4, d->hyst);
	for (i = 0; i < 4; i++)
		sx9320_set_field(d, 8 + i, 5, 0, d->afeph[i]);

	sx9320_get_again(d);
}

/*
 * Sol R2-S4: bits the verification compares, from the Semtech SX9320
 * datasheet register table (reserved bits excluded); 0xff elsewhere.
 */
static u8 sx9320_reg_mask(u8 reg)
{
	switch (reg) {
	case 0x05: case 0x06: case 0x2b: case 0x34: case 0x35: case 0x4d:
		return 0x7f;
	case 0x20:
		return 0xf0;
	case 0x23: case 0x26:
		return 0x01;
	case 0x28: case 0x29: case 0x2a: case 0x30: case 0x31: case 0x46:
	case 0x50:
		return 0x3f;
	case 0x2d: case 0x45:
		return 0x0f;
	case 0x42:
		return 0x1f;
	default:
		return 0xff;
	}
}

/*
 * true when @val differs from @want in a defined bit; differences only in
 * reserved bits are logged once per device at debug level.
 */
static bool sx9320_verify_bad(struct sx9320 *d, const char *pass, u8 reg,
			      u8 want, u8 val)
{
	u8 mask = sx9320_reg_mask(reg);

	if (((val ^ want) & ~mask & 0xff) && !d->rsvd_logged)
		dev_dbg(d->dev, "%s reg 0x%02x reserved bits differ: expected 0x%02x read 0x%02x (mask 0x%02x)\n",
			pass, reg, want, val, mask);
	return (val ^ want) & mask;
}

/* the value the chip must hold for table entry @i once init has finished */
static u8 sx9320_final_val(struct sx9320 *d, int i)
{
	if (d->regs[i].reg == SX9320_GNRLCTRL1_REG)
		return d->regs[i].val | BIT(d->phen);
	if (d->regs[i].reg == sx9320_thresh_reg(d))
		return d->normal_th;
	return d->regs[i].val;
}

/*
 * 4.9 probe soft reset + init_work (300 ms later): drain nIRQ, write the
 * table (reading each register back), threshold, PHEN | (1 << phen),
 * 20 ms, compensation, 400 ms, clear IRQSTAT. Not 4.9: a readback
 * mismatch fails the attempt (-EIO; *mismatch is the count, set only for
 * that failure, 0 for an I2C error), and the whole table is read back
 * again after the threshold and PHEN writes, so the configuration
 * exposed is the one verified.
 */
static int sx9320_init_chip(struct sx9320 *d, int *mismatch)
{
	int i, cnt = 0, bad = 0, ret;
	u8 val, want;

	*mismatch = 0;
	ret = sx9320_write(d, SX9320_SOFTRESET_REG, SX9320_SOFTRESET);
	if (ret)
		return ret;
	msleep(300);

	while (sx9320_nirq(d) == 0 && cnt++ < 10) {
		sx9320_read_irqstate(d);
		msleep(20);
	}
	if (cnt >= 10)
		dev_err(d->dev, "nIRQ still low after reset (%d)\n", cnt);

	for (i = 0; i < SX9320_NREGS; i++) {
		ret = sx9320_write(d, d->regs[i].reg, d->regs[i].val);
		if (ret)
			return ret;
		ret = sx9320_read(d, d->regs[i].reg, &val);
		if (ret)
			return ret;
		if (sx9320_verify_bad(d, "table", d->regs[i].reg,
				      d->regs[i].val, val)) {
			bad++;
			dev_warn(d->dev, "reg 0x%02x wrote 0x%02x read 0x%02x\n",
				 d->regs[i].reg, d->regs[i].val, val);
		}
	}
	if (bad) {
		*mismatch = bad;
		return -EIO;
	}

	ret = sx9320_write(d, sx9320_thresh_reg(d), d->normal_th);
	if (ret)
		return ret;

	/* sx9320_set_mode(NORMAL) */
	ret = sx9320_write(d, SX9320_GNRLCTRL1_REG, d->regs[2].val | BIT(d->phen));
	if (ret)
		return ret;
	msleep(20);

	/* final configuration (incl. threshold and PHEN) before compensating */
	for (i = 0; i < SX9320_NREGS; i++) {
		ret = sx9320_read(d, d->regs[i].reg, &val);
		if (ret)
			return ret;
		want = sx9320_final_val(d, i);
		if (sx9320_verify_bad(d, "final", d->regs[i].reg, want, val)) {
			bad++;
			dev_warn(d->dev, "final reg 0x%02x expected 0x%02x read 0x%02x\n",
				 d->regs[i].reg, want, val);
		}
	}
	if (bad) {
		*mismatch = bad;
		return -EIO;
	}
	d->rsvd_logged = true;	/* both passes logged their reserved-bit differences */

	ret = sx9320_compensate(d);
	if (ret)
		return ret;
	msleep(400);
	sx9320_read_irqstate(d);
	return 0;
}

/*
 * caller holds d->lock. Returns 0 or the I2C error; the measurement
 * (useful/offset/capmain/avg/diff) is committed only when the sensor
 * select and all six reads succeeded, so a failed read never yields
 * fabricated or mixed values.
 */
static int sx9320_get_data(struct sx9320 *d)
{
	static const u8 mreg[6] = {
		SX9320_REGUSEMSB, SX9320_REGUSELSB,
		SX9320_REGOFFSETMSB, SX9320_REGOFFSETLSB,
		SX9320_REGAVGMSB, SX9320_REGAVGLSB,
	};
	u8 v[6], ms, ls;
	s32 useful, range;
	s64 capmain, div;
	u16 offset;
	s16 avg;
	int i, ret;

	ret = sx9320_write(d, SX9320_REGSENSORSELECT, d->phen);
	for (i = 0; !ret && i < ARRAY_SIZE(mreg); i++)
		ret = sx9320_read(d, mreg[i], &v[i]);
	if (ret) {
		dev_dbg(d->dev, "measurement read failed: %d\n", ret);
		return ret;
	}

	useful = (s32)(s16)(((u16)v[0] << 8) | v[1]);
	offset = ((u16)v[2] << 8) | v[3];
	avg = (s16)(((u16)v[4] << 8) | v[5]);

	ms = (offset >> 7) & 0x7f;
	ls = offset & 0x7f;
	range = d->range == 1 ? SX9320_LARGE_RANGE_VALUE : SX9320_SMALL_RANGE_VALUE;
	/* gain is 1..4 (DT check), again_ch 552..1247: no overflow, div > 0 */
	div = div_s64((s64)(1 << (d->gain - 1)) * d->again_ch * 65536, 1000);
	capmain = (s64)ms * 21234 + (s64)ls * 496 + div64_s64((s64)useful * range, div);

	d->useful = useful;
	d->offset = offset;
	d->capmain = (s32)capmain;
	d->avg = avg;
	d->diff = useful - avg;

	sx_routine(&sx9320_ll_data, d->dev,
		   "Capmain: %d, Useful: %d, avg: %d, diff: %d, Offset: %u\n",
		   d->capmain, d->useful, d->avg, d->diff, d->offset);
	return 0;
}

/* ---- events (caller holds d->lock) ---- */

static void sx9320_send_event(struct sx9320 *d, int state)
{
	d->state = state;
	sx_routine(&sx9320_ll_event, d->dev, "button %s%s\n",
		   state == ACTIVE ? "touched" : "released",
		   d->skip_data ? " (skip grip event)" : "");
	if (d->skip_data)
		return;
	input_report_rel(d->input, REL_MISC, state == ACTIVE ? 1 : 2);
	input_sync(d->input);
}

static bool sx9320_prox(struct sx9320 *d, u8 status)
{
	return status & (PHX_STATUS_REG << d->phen);
}

/*
 * Unconditional report of the chip's current state from a fresh STAT0
 * read (enable, onoff re-enabled); @fallback is reported when STAT0 is
 * unreadable. While delivery is off (onoff 0) the state is tracked and a
 * release is reported, as 4.9.
 */
static void sx9320_check_status(struct sx9320 *d, int fallback, const char *why)
{
	int state = fallback;
	u8 status;

	if (sx9320_read(d, SX9320_STAT0_REG, &status)) {
		/* hw6: the fail-safe reports grip instead (4.9: @fallback) */
		if (d->fail_grip) {
			state = ACTIVE;
			d->fail_safe_reports++;
		}
		dev_err(d->dev, "%s: STAT0 unreadable, reporting %s%s\n", why,
			state == ACTIVE ? "grip" : "release",
			d->fail_grip ? " (fail-safe)" : "");
	} else {
		state = sx9320_prox(d, status) ? ACTIVE : IDLE;
		d->ch1_state = state == ACTIVE ? TOUCH_STATE : IDLE_STATE;
	}

	if (d->skip_data) {
		d->state = state;
		input_report_rel(d->input, REL_MISC, 2);
		input_sync(d->input);
	} else {
		sx9320_send_event(d, state);
	}
}

static void sx9320_touch_process(struct sx9320 *d, u8 status)
{
	/* the event comes from STAT0; only the measurement sample is skipped */
	bool data_ok = !sx9320_get_data(d);

	if (d->abnormal_mode && status) {
		if (data_ok && d->max_diff < d->diff)
			d->max_diff = d->diff;
		d->irq_count++;
	}

	d->ch1_state = sx9320_prox(d, status) ? TOUCH_STATE : IDLE_STATE;

	if (d->state == IDLE) {
		if (sx9320_prox(d, status))
			sx9320_send_event(d, ACTIVE);
	} else {
		if (!sx9320_prox(d, status))
			sx9320_send_event(d, IDLE);
	}
}

/*
 * hw6: the chip stopped reporting (reads failing, nIRQ storm): with the
 * fail-safe on, report grip once so the SAR back-off stays on (4.9 keeps
 * the last state). The unmute re-runs the IRQ work, whose STAT0 check
 * resyncs the reported state.
 */
static void sx9320_fail_safe(struct sx9320 *d, const char *why)
{
	mutex_lock(&d->lock);
	if (d->fail_grip && d->enabled && d->init_done && !d->stopping &&
	    !d->suspended && d->state != ACTIVE) {
		d->fail_safe_reports++;
		dev_warn(d->dev, "%s: fail-safe, reporting grip\n", why);
		sx9320_send_event(d, ACTIVE);
	}
	mutex_unlock(&d->lock);
}

/* ---- works ---- */

static void sx9320_irq_work_func(struct work_struct *work)
{
	struct sx9320 *d = container_of(to_delayed_work(work), struct sx9320, irq_work);
	bool fail = false, again = false, mute = false, enabled;
	unsigned int retry_ms = 0;
	u8 flag = 0, status = 0;

	mutex_lock(&d->lock);
	if (d->stopping || d->suspended || !d->init_done) {
		mutex_unlock(&d->lock);
		return;
	}
	enabled = d->enabled;
	if (sx9320_read(d, SX9320_IRQSTAT_REG, &flag) ||
	    sx9320_read(d, SX9320_STAT0_REG, &status)) {
		fail = true;
	} else if (d->enabled) {
		/*
		 * 4.9 acts on the touch/release IRQSTAT flags only. A cleared
		 * IRQSTAT (menual_calibrate read, suspend drain, lost edge)
		 * would leave the reported state stale: also act when STAT0
		 * disagrees with it.
		 */
		if ((flag & IRQ_PROCESS_CONDITION) ||
		    sx9320_prox(d, status) != (d->state == ACTIVE))
			sx9320_touch_process(d, status);
	}
	again = !fail && sx9320_nirq(d) == 0;
	mutex_unlock(&d->lock);

	mutex_lock(&d->irq_lock);
	if (fail && !enabled) {
		/* disabled: no report to keep in sync, nothing to retry */
		d->requeue = 0;
		d->i2c_fail = 0;
	} else if (fail) {
		/*
		 * IRQSTAT may already be cleared (STAT0 failed after it): no new
		 * edge comes. Retry at 100/200/400/800 ms, then the back-off
		 * (whose unmute re-runs this work with a fresh count).
		 */
		d->requeue = 0;
		if (++d->i2c_fail >= SX9320_I2C_FAIL_MUTE) {
			d->i2c_fail = 0;
			mute = true;
		} else {
			retry_ms = 100U << (d->i2c_fail - 1);
		}
	} else {
		d->i2c_fail = 0;
		if (again && d->requeue < SX9320_IRQ_REQUEUE_MAX)
			d->requeue++;
		else
			again = false;
		if (!again)
			d->requeue = 0;
	}
	mutex_unlock(&d->irq_lock);

	if (mute) {
		sx9320_fail_safe(d, "IRQSTAT/STAT0 reads failing");
		sx9320_irq_backoff(d, "IRQSTAT/STAT0 reads failing");
	}
	else if (retry_ms)
		queue_delayed_work(system_freezable_wq, &d->irq_work, msecs_to_jiffies(retry_ms));
	else if (again)	/* line re-asserted while we read: no new edge will come */
		queue_delayed_work(system_freezable_wq, &d->irq_work, msecs_to_jiffies(20));
}

static void sx9320_unmute_work_func(struct work_struct *work)
{
	struct sx9320 *d = container_of(to_delayed_work(work), struct sx9320, unmute_work);

	mutex_lock(&d->irq_lock);
	d->irq_muted = false;
	d->storm_cnt = 0;
	d->storm_start = jiffies;
	mutex_unlock(&d->irq_lock);
	sx9320_irq_sync(d);
	dev_info(d->dev, "IRQ unmuted\n");
	queue_delayed_work(system_freezable_wq, &d->irq_work, 0);
}

static void sx9320_debug_work_func(struct work_struct *work)
{
	struct sx9320 *d = container_of(to_delayed_work(work), struct sx9320, debug_work);
	bool resync = false, rearm;
	u8 status;

	mutex_lock(&d->lock);
	if (d->stopping || d->suspended) {
		mutex_unlock(&d->lock);
		return;
	}
	/*
	 * eff-2: every step below needs the grip enabled, so a disabled grip
	 * (no RIL client, e.g. no modem) no longer wakes a CPU every 2 s for
	 * nothing; sx9320_set_enable() re-arms the work. 4.9 ran it every
	 * 2 s regardless (sx9320.c:1335, pinned to CPU1).
	 */
	rearm = d->enabled;
	if (d->enabled && d->init_done) {
		if (!d->irq_en_ok && !sx9320_write(d, SX9320_IRQ_ENABLE_REG, SX9320_IRQ_ENABLE_VAL)) {
			d->irq_en_ok = true;
			dev_info(d->dev, "IRQ_ENABLE restored\n");
		}
		/* edge IRQ: a line left low never fires again */
		if (sx9320_nirq(d) == 0)
			resync = true;
		if (d->abnormal_mode) {
			/* a failed read skips the sample (d->diff is the old one) */
			if (!sx9320_get_data(d) && d->max_normal_diff < d->diff)
				d->max_normal_diff = d->diff;
		} else if (d->debug_count >= GRIP_LOG_TIME) {
			sx9320_get_data(d);	/* log only; a failure skips it */
			d->debug_count = 0;
			if (!sx9320_read(d, SX9320_STAT0_REG, &status) &&
			    sx9320_prox(d, status) != (d->state == ACTIVE))
				resync = true;
		} else {
			d->debug_count++;
		}
	}
	mutex_unlock(&d->lock);

	if (resync) {
		sx_routine(&sx9320_ll_resync, d->dev, "state resync (nIRQ low or STAT0 differs)\n");
		queue_delayed_work(system_freezable_wq, &d->irq_work, 0);
	}
	if (rearm)
		queue_delayed_work(system_freezable_power_efficient_wq, &d->debug_work,
				   msecs_to_jiffies(2000));
}

static void sx9320_comp_work_func(struct work_struct *work)
{
	struct sx9320 *d = container_of(work, struct sx9320, comp_work);

	mutex_lock(&d->lock);
	if (d->init_done && !d->stopping && !d->suspended) {
		sx_routine(&sx9320_ll_ctrl, d->dev, "compensation (cover closed / supply change)\n");
		sx9320_compensate(d);
	}
	mutex_unlock(&d->lock);
}

/* 4.9 CCIC/MUIC attach/detach -> compensation; here: external supply online change */
static void sx9320_psy_work_func(struct work_struct *work)
{
	struct sx9320 *d = container_of(to_delayed_work(work), struct sx9320, psy_work);
	int online = power_supply_is_system_supplied();

	if (online < 0 || online == d->psy_online)
		return;
	if (d->psy_online < 0) {	/* first supply seen: a state, not a change */
		d->psy_online = online;
		return;
	}
	d->psy_online = online;
	queue_work(system_freezable_wq, &d->comp_work);
}

static int sx9320_psy_notify(struct notifier_block *nb, unsigned long event, void *ptr)
{
	struct sx9320 *d = container_of(nb, struct sx9320, psy_nb);
	struct power_supply *psy = ptr;

	if (event != PSY_EVENT_PROP_CHANGED || !psy || !psy->desc ||
	    psy->desc->type == POWER_SUPPLY_TYPE_BATTERY)
		return NOTIFY_DONE;
	mod_delayed_work(system_freezable_wq, &d->psy_work, msecs_to_jiffies(300));
	return NOTIFY_DONE;
}

/* 4.9 hall_ic "CLOSE" transition -> one compensation; here: SW_LID */
static void sx9320_lid_event(struct input_handle *handle, unsigned int type,
			     unsigned int code, int value)
{
	struct sx9320 *d = container_of(handle->handler, struct sx9320, lid_handler);

	if (type != EV_SW || code != SW_LID)
		return;
	if (value) {
		if (!test_and_set_bit(0, &d->lid_closed))
			queue_work(system_freezable_wq, &d->comp_work);
	} else {
		clear_bit(0, &d->lid_closed);
	}
}

static int sx9320_lid_connect(struct input_handler *handler, struct input_dev *dev,
			      const struct input_device_id *id)
{
	struct input_handle *handle;
	int ret;

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;
	handle->dev = dev;
	handle->handler = handler;
	handle->name = "sx9320-lid";
	ret = input_register_handle(handle);
	if (ret)
		goto err_free;
	ret = input_open_device(handle);
	if (ret)
		goto err_unreg;
	if (test_bit(SW_LID, dev->sw))
		sx9320_lid_event(handle, EV_SW, SW_LID, 1);
	return 0;

err_unreg:
	input_unregister_handle(handle);
err_free:
	kfree(handle);
	return ret;
}

static void sx9320_lid_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

static const struct input_device_id sx9320_lid_ids[] = {
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT | INPUT_DEVICE_ID_MATCH_SWBIT,
		.evbit = { BIT_MASK(EV_SW) },
		.swbit = { [BIT_WORD(SW_LID)] = BIT_MASK(SW_LID) },
	},
	{ }
};

/* ---- IRQ ---- */

static irqreturn_t sx9320_irq_thread(int irq, void *ptr)
{
	struct sx9320 *d = ptr;
	bool storm = false;
	int level;

	mutex_lock(&d->irq_lock);
	if (time_after(jiffies, d->storm_start + HZ)) {
		d->storm_start = jiffies;
		d->storm_cnt = 0;
	}
	storm = ++d->storm_cnt > SX9320_STORM_IRQS;
	mutex_unlock(&d->irq_lock);
	if (storm) {
		sx9320_fail_safe(d, "nIRQ storm");
		sx9320_irq_backoff(d, "nIRQ storm");
		return IRQ_HANDLED;
	}

	level = sx9320_nirq(d);
	if (level != 1)
		pm_wakeup_event(d->dev, 3000);	/* 4.9 grip_wake_lock 3 s */
	else
		dev_dbg(d->dev, "nirq read high\n");
	/* high: IRQSTAT already read elsewhere; the work resyncs from STAT0 */
	queue_delayed_work(system_freezable_wq, &d->irq_work, msecs_to_jiffies(100));
	return IRQ_HANDLED;
}

/* ---- enable / disable (4.9 sx9320_set_enable), caller holds ctrl_lock ---- */

static void sx9320_set_enable(struct sx9320 *d, bool on)
{
	mutex_lock(&d->lock);
	if (on) {
		d->diff_avg = 0;
		d->diff_cnt = 0;
		d->useful_avg = 0;
		sx9320_get_data(d);	/* log only (4.9); a failure skips it */
		d->enabled = true;
		sx9320_check_status(d, IDLE, "enable");
		mutex_unlock(&d->lock);

		msleep(20);

		mutex_lock(&d->lock);
		/* no pending interrupt: the edge IRQ fires only on the next fall */
		sx9320_read_irqstate(d);
		d->irq_en_ok = !sx9320_write(d, SX9320_IRQ_ENABLE_REG, SX9320_IRQ_ENABLE_VAL);
		if (!d->irq_en_ok)
			dev_err(d->dev, "IRQ_ENABLE write failed; retried by the 2 s work\n");
		mutex_unlock(&d->lock);

		mutex_lock(&d->irq_lock);
		d->irq_want = true;
		d->backoff_ms = SX9320_BACKOFF_MIN_MS;
		mutex_unlock(&d->irq_lock);
		sx9320_irq_sync(d);
		/* catch an assertion between the IRQSTAT read and enable_irq */
		queue_delayed_work(system_freezable_wq, &d->irq_work, msecs_to_jiffies(100));
		/* eff-2: the 2 s work runs only while enabled (a no-op if pending) */
		queue_delayed_work(system_freezable_power_efficient_wq, &d->debug_work,
				   msecs_to_jiffies(2000));
	} else {
		d->enabled = false;
		if (sx9320_write(d, SX9320_IRQ_ENABLE_REG, 0x00))
			dev_err(d->dev, "IRQ_ENABLE clear failed\n");
		mutex_unlock(&d->lock);

		mutex_lock(&d->irq_lock);
		d->irq_want = false;
		mutex_unlock(&d->irq_lock);
		sx9320_irq_sync(d);
	}
	sx_routine(&sx9320_ll_ctrl, d->dev, "%s\n", on ? "enable" : "disable");
}

/* ---- input device attributes (4.9: on the input device) ---- */

static ssize_t enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sx9320 *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(d->enabled));
}

static ssize_t enable_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t size)
{
	struct sx9320 *d = dev_get_drvdata(dev);
	u8 enable;
	int ret;

	ret = kstrtou8(buf, 2, &enable);
	if (ret)
		return ret;
	if (enable > 1)
		return -EINVAL;

	mutex_lock(&d->ctrl_lock);
	if (d->stopping) {
		mutex_unlock(&d->ctrl_lock);
		return -ENODEV;
	}
	if (d->enabled != enable)
		sx9320_set_enable(d, enable);
	mutex_unlock(&d->ctrl_lock);
	return size;
}

static ssize_t flush_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t size)
{
	struct sx9320 *d = dev_get_drvdata(dev);
	u8 v;

	if (kstrtou8(buf, 2, &v))
		return -EINVAL;
	if (v == 1) {
		mutex_lock(&d->lock);
		input_report_rel(d->input, REL_MAX, 1);
		input_sync(d->input);
		mutex_unlock(&d->lock);
	}
	return size;
}

static DEVICE_ATTR(enable, 0664, enable_show, enable_store);
static DEVICE_ATTR(flush, 0220, NULL, flush_store);

static struct attribute *sx9320_input_attrs[] = {
	&dev_attr_enable.attr,
	&dev_attr_flush.attr,
	NULL
};

static const struct attribute_group sx9320_input_group = {
	.attrs = sx9320_input_attrs,
};

/* ---- /sys/class/sensors/grip_sensor (4.9 sensor_attrs) ---- */

static ssize_t menual_calibrate_show(struct device *dev, struct device_attribute *attr,
				     char *buf)
{
	struct sx9320 *d = dev_get_drvdata(dev);
	u8 val = 0;
	int ret;

	mutex_lock(&d->lock);
	ret = sx9320_read(d, SX9320_IRQSTAT_REG, &val);	/* read-to-clear, as 4.9 */
	mutex_unlock(&d->lock);
	/* a cleared touch/release flag (possibly also on a failed transfer): resync */
	if (READ_ONCE(d->enabled))
		queue_delayed_work(system_freezable_wq, &d->irq_work, 0);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%d\n", val);
}

static ssize_t menual_calibrate_store(struct device *dev, struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct sx9320 *d = dev_get_drvdata(dev);
	unsigned long val;
	int ret = 0;

	if (kstrtoul(buf, 10, &val))
		return -EINVAL;
	if (val) {
		mutex_lock(&d->lock);
		ret = sx9320_compensate(d);
		mutex_unlock(&d->lock);
	}
	return ret ? ret : count;
}

static ssize_t reset_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sx9320 *d = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&d->lock);
	ret = sx9320_compensate(d);
	mutex_unlock(&d->lock);
	if (ret)
		return ret;
	msleep(400);
	mutex_lock(&d->lock);
	ret = sx9320_get_data(d);
	mutex_unlock(&d->lock);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%d\n", 0);
}

static ssize_t name_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", MODEL_NAME);
}

static ssize_t vendor_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", VENDOR_NAME);
}

static ssize_t mode_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "1\n");
}

static ssize_t raw_data_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sx9320 *d = dev_get_drvdata(dev);
	ssize_t n;
	int ret;

	mutex_lock(&d->lock);
	ret = sx9320_get_data(d);
	if (ret) {	/* no fabricated sample, running average untouched */
		mutex_unlock(&d->lock);
		return ret;
	}
	if (d->diff_cnt == 0)
		d->sum_diff = d->diff;
	else
		d->sum_diff += d->diff;
	if (++d->diff_cnt >= DIFF_READ_NUM) {
		d->diff_avg = d->sum_diff / DIFF_READ_NUM;
		d->useful_avg = d->sum_diff / DIFF_READ_NUM;
		d->diff_cnt = 0;
	}
	n = sysfs_emit(buf, "%d,%d,%u,%d,%d\n", d->capmain, d->useful, d->offset,
		       d->diff, d->avg);
	mutex_unlock(&d->lock);
	return n;
}

static ssize_t diff_avg_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sx9320 *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(d->diff_avg));
}

static ssize_t useful_avg_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sx9320 *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(d->useful_avg));
}

static ssize_t threshold_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "0\n");	/* 4.9: "for init touch" */
}

static ssize_t threshold_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	return count;
}

static ssize_t normal_threshold_show(struct device *dev, struct device_attribute *attr,
				     char *buf)
{
	struct sx9320 *d = dev_get_drvdata(dev);
	u16 thresh = d->normal_th, hyst = 0;

	thresh = thresh * thresh / 2;
	switch (d->hyst) {
	case 0x01:	/* 6% */
		hyst = thresh >> 4;
		break;
	case 0x02:	/* 12% */
		hyst = thresh >> 3;
		break;
	case 0x03:	/* 25% */
		hyst = thresh >> 2;
		break;
	}
	return sysfs_emit(buf, "%d,%d\n", thresh + hyst, thresh - hyst);
}

static ssize_t normal_threshold_store(struct device *dev, struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct sx9320 *d = dev_get_drvdata(dev);
	u8 val;
	int ret;

	if (kstrtou8(buf, 10, &val))
		return -EINVAL;
	mutex_lock(&d->lock);
	/* 4.9 always wrote PROXCTRL7; the phase's register (same for phen 3) */
	ret = sx9320_write(d, sx9320_thresh_reg(d), val);
	if (!ret)
		d->normal_th_buf = d->normal_th = val;
	mutex_unlock(&d->lock);
	if (ret)
		return ret;
	sx_routine(&sx9320_ll_ctrl, d->dev, "normal threshold %u\n", val);
	return count;
}

static ssize_t onoff_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sx9320 *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", !READ_ONCE(d->skip_data));
}

static ssize_t onoff_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct sx9320 *d = dev_get_drvdata(dev);
	u8 val;

	if (kstrtou8(buf, 2, &val))
		return -EINVAL;
	mutex_lock(&d->lock);
	if (val == 0) {
		d->skip_data = true;
		if (d->enabled) {
			d->state = IDLE;
			input_report_rel(d->input, REL_MISC, 2);
			input_sync(d->input);
		}
	} else if (d->skip_data) {
		d->skip_data = false;
		/*
		 * events were suppressed (d->state kept tracking the chip
		 * silently): report the current state now, or a grip that
		 * started while off would never be reported (the resyncs see
		 * matching states). Fresh STAT0; unreadable -> d->state.
		 */
		if (d->enabled)
			sx9320_check_status(d, d->state, "onoff");
	}
	mutex_unlock(&d->lock);
	sx_routine(&sx9320_ll_ctrl, d->dev, "onoff %u\n", val);
	return count;
}

static ssize_t calibration_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "2,0,0\n");
}

static ssize_t calibration_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	return count;
}

static ssize_t freq_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sx9320 *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(d->freq));
}

static ssize_t freq_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct sx9320 *d = dev_get_drvdata(dev);
	int idx = d->phen < 2 ? 5 : 7;
	u8 val;
	int ret;

	if (kstrtou8(buf, 10, &val) || val > 31)
		return -EINVAL;
	mutex_lock(&d->lock);
	/*
	 * 4.9 wrote (val << 3) | (setup_reg[4] & 7) to AFECTRL4: the low bits
	 * of AFECTRL3, and the ph0/1 register whatever the phase. Here: the
	 * phase's sampling register, keeping its resolution bits.
	 */
	ret = sx9320_write(d, d->regs[idx].reg, (val << 3) | (d->regs[idx].val & 0x07));
	if (!ret)
		d->freq = val;
	mutex_unlock(&d->lock);
	return ret ? ret : count;
}

static ssize_t ch_state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sx9320 *d = dev_get_drvdata(dev);

	if (READ_ONCE(d->skip_data) || !READ_ONCE(d->enabled))
		return sysfs_emit(buf, "%d,%d\n", NONE_ENABLE, NONE_ENABLE);
	return sysfs_emit(buf, "%d,%d\n", READ_ONCE(d->ch1_state), READ_ONCE(d->ch2_state));
}

static ssize_t grip_flush_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct sx9320 *d = dev_get_drvdata(dev);
	u8 handle;

	if (kstrtou8(buf, 10, &handle))
		return -EINVAL;
	mutex_lock(&d->lock);
	input_report_rel(d->input, REL_MAX, handle);
	input_sync(d->input);
	mutex_unlock(&d->lock);
	return count;
}

static ssize_t avg_negfilt_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sx9320 *d = dev_get_drvdata(dev);

	if (d->avgnegfilt == 7)
		return sysfs_emit(buf, "1\n");
	if (d->avgnegfilt > 0)
		return sysfs_emit(buf, "1-1/%d\n", 1 << d->avgnegfilt);
	return sysfs_emit(buf, "0\n");
}

static ssize_t avg_posfilt_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	static const char * const t[8] = { "0", "1-1/16", "1-1/64", "1-1/128",
		"1-1/256", "1-1/512", "1-1/1024", "1" };
	struct sx9320 *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", t[d->avgposfilt & 7]);
}

static ssize_t avg_thresh_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sx9320 *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", 512 * d->avgthresh);
}

static ssize_t rawfilt_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sx9320 *d = dev_get_drvdata(dev);

	if (d->rawfilt > 0 && d->rawfilt < 8)
		return sysfs_emit(buf, "1-1/%d\n", 1 << d->rawfilt);
	if (d->rawfilt == 0)
		return sysfs_emit(buf, "0\n");
	return sysfs_emit(buf, "not set\n");
}

static ssize_t sampling_freq_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	static const char * const t[32] = {
		"250", "200", "166.67", "142.86", "125", "111.11", "100",
		"90.91", "83.33", "76.92", "71.43", "66.67", "62.50", "58.82",
		"55.56", "52.63", "50", "45.45", "41.67", "38.46", "35.71",
		"31.25", "27.78", "25", "20.83", "17.86", "13.89", "11.36",
		"8.33", "6.58", "5.43", "4.63" };
	struct sx9320 *d = dev_get_drvdata(dev);

	if (d->sampling_freq > 31)
		return sysfs_emit(buf, "not set\n");
	return sysfs_emit(buf, "%skHz\n", t[d->sampling_freq]);
}

static ssize_t scan_period_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	static const char * const t[30] = {
		"Min", "2ms", "4ms", "6ms", "8ms", "10ms", "14ms", "18ms",
		"22ms", "26ms", "30ms", "34ms", "38ms", "42ms", "46ms", "50ms",
		"56ms", "62ms", "68ms", "74ms", "80ms", "90ms", "100ms",
		"200ms", "300ms", "400ms", "600ms", "800ms", "1s", "2s" };
	struct sx9320 *d = dev_get_drvdata(dev);

	if (d->scan_period > 29)
		return sysfs_emit(buf, "not set\n");
	return sysfs_emit(buf, "%s\n", t[d->scan_period]);
}

static ssize_t gain_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	static const char * const t[5] = { "Reserved", "x1", "x2", "x4", "x8" };
	struct sx9320 *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", d->gain <= 4 ? t[d->gain] : "Reserved");
}

static ssize_t range_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sx9320 *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", d->range == 1 ? "Large" : "Small");
}

static ssize_t analog_gain_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sx9320 *d = dev_get_drvdata(dev);

	switch (d->again_ch) {
	case 1247:
		return sysfs_emit(buf, "x1.247\n");
	case 1000:
		return sysfs_emit(buf, "x1\n");
	case 768:
		return sysfs_emit(buf, "x0.768\n");
	case 552:
		return sysfs_emit(buf, "x0.552\n");
	}
	return sysfs_emit(buf, "not set\n");
}

static ssize_t phase_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sx9320 *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", d->phen);
}

static ssize_t hysteresis_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	static const char * const t[4] = { "None", "+/-6%", "+/-12%", "+/-25%" };
	struct sx9320 *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", t[d->hyst & 3]);
}

static ssize_t irq_count_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sx9320 *d = dev_get_drvdata(dev);
	int result = 0, cnt;
	s32 max_diff;
	ssize_t n;

	mutex_lock(&d->lock);
	cnt = d->irq_count;
	if (cnt) {
		result = -1;
		max_diff = d->max_diff;
	} else {
		max_diff = d->max_normal_diff;
	}
	n = sysfs_emit(buf, "%d,%d,%d\n", result, cnt, max_diff);
	mutex_unlock(&d->lock);
	return n;
}

static ssize_t irq_count_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct sx9320 *d = dev_get_drvdata(dev);
	u8 onoff;

	if (kstrtou8(buf, 10, &onoff) || onoff > 1)
		return -EINVAL;
	mutex_lock(&d->lock);
	if (onoff == 0) {
		d->abnormal_mode = false;
	} else {
		d->abnormal_mode = true;
		d->irq_count = 0;
		d->max_diff = 0;
		d->max_normal_diff = 0;
	}
	mutex_unlock(&d->lock);
	return count;
}

static DEVICE_ATTR(menual_calibrate, 0664, menual_calibrate_show, menual_calibrate_store);
static DEVICE_ATTR_RO(reset);
static DEVICE_ATTR_RO(name);
static DEVICE_ATTR_RO(vendor);
static DEVICE_ATTR_RO(mode);
static DEVICE_ATTR_RO(raw_data);
static DEVICE_ATTR_RO(diff_avg);
static DEVICE_ATTR_RO(useful_avg);
static DEVICE_ATTR(calibration, 0664, calibration_show, calibration_store);
static DEVICE_ATTR(onoff, 0664, onoff_show, onoff_store);
static DEVICE_ATTR(threshold, 0664, threshold_show, threshold_store);
static DEVICE_ATTR(normal_threshold, 0664, normal_threshold_show, normal_threshold_store);
static DEVICE_ATTR(freq, 0664, freq_show, freq_store);
static DEVICE_ATTR_RO(ch_state);
static DEVICE_ATTR(grip_flush, 0220, NULL, grip_flush_store);
static DEVICE_ATTR_RO(avg_negfilt);
static DEVICE_ATTR_RO(avg_posfilt);
static DEVICE_ATTR_RO(avg_thresh);
static DEVICE_ATTR_RO(rawfilt);
static DEVICE_ATTR_RO(sampling_freq);
static DEVICE_ATTR_RO(scan_period);
static DEVICE_ATTR_RO(gain);
static DEVICE_ATTR_RO(range);
static DEVICE_ATTR_RO(analog_gain);
static DEVICE_ATTR_RO(phase);
static DEVICE_ATTR_RO(hysteresis);
static DEVICE_ATTR(irq_count, 0664, irq_count_show, irq_count_store);

/*
 * hw6: fail_safe (0644, root): 0 = 4.9 (release at enable, else the last
 * state while the chip cannot be read), 1 = report grip then. Default from
 * DT samsung,grip-fail-safe-grip.
 */
static ssize_t fail_safe_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sx9320 *d = dev_get_drvdata(dev);
	bool v;

	mutex_lock(&d->lock);
	v = d->fail_grip;
	mutex_unlock(&d->lock);
	return sysfs_emit(buf, "%d\n", v);
}

static ssize_t fail_safe_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct sx9320 *d = dev_get_drvdata(dev);
	bool v, muted;
	int ret = kstrtobool(buf, &v);

	if (ret)
		return ret;
	mutex_lock(&d->lock);
	d->fail_grip = v;
	mutex_unlock(&d->lock);
	dev_info(d->dev, "fail-safe %s\n", v ? "grip" : "off (4.9)");
	mutex_lock(&d->irq_lock);
	muted = d->irq_muted;
	mutex_unlock(&d->irq_lock);
	if (v && muted)
		sx9320_fail_safe(d, "IRQ muted");
	return count;
}
static DEVICE_ATTR(fail_safe, 0644, fail_safe_show, fail_safe_store);

static struct attribute *sx9320_sensor_attrs[] = {
	&dev_attr_menual_calibrate.attr,
	&dev_attr_reset.attr,
	&dev_attr_name.attr,
	&dev_attr_vendor.attr,
	&dev_attr_mode.attr,
	&dev_attr_diff_avg.attr,
	&dev_attr_useful_avg.attr,
	&dev_attr_raw_data.attr,
	&dev_attr_threshold.attr,
	&dev_attr_normal_threshold.attr,
	&dev_attr_onoff.attr,
	&dev_attr_calibration.attr,
	&dev_attr_freq.attr,
	&dev_attr_ch_state.attr,
	&dev_attr_grip_flush.attr,
	&dev_attr_avg_negfilt.attr,
	&dev_attr_avg_posfilt.attr,
	&dev_attr_avg_thresh.attr,
	&dev_attr_rawfilt.attr,
	&dev_attr_sampling_freq.attr,
	&dev_attr_scan_period.attr,
	&dev_attr_gain.attr,
	&dev_attr_range.attr,
	&dev_attr_analog_gain.attr,
	&dev_attr_phase.attr,
	&dev_attr_hysteresis.attr,
	&dev_attr_irq_count.attr,
	&dev_attr_fail_safe.attr,
	NULL
};
ATTRIBUTE_GROUPS(sx9320_sensor);

/* ---- DT ---- */

static int sx9320_dt_u8(struct sx9320 *d, const char *prop, u8 *val, u32 max, bool required)
{
	u32 v;
	int ret = of_property_read_u32(d->dev->of_node, prop, &v);

	if (ret) {
		if (required)
			dev_err(d->dev, "%s missing (%d)\n", prop, ret);
		return required ? ret : 1;
	}
	if (v > max) {
		dev_err(d->dev, "%s = %u out of range (max %u)\n", prop, v, max);
		return -EINVAL;
	}
	*val = v;
	return 0;
}

static int sx9320_parse_dt(struct sx9320 *d)
{
	static const struct { const char *p; size_t off; u32 max; } t[] = {
		{ "sx9320,phen",	  offsetof(struct sx9320, phen),	  3 },
		{ "sx9320,gain",	  offsetof(struct sx9320, gain),	  4 },
		{ "sx9320,again",	  offsetof(struct sx9320, again),	  15 },
		{ "sx9320,scan_period",	  offsetof(struct sx9320, scan_period),	  31 },
		{ "sx9320,range",	  offsetof(struct sx9320, range),	  1 },
		{ "sx9320,sampling_freq", offsetof(struct sx9320, sampling_freq), 31 },
		{ "sx9320,resolution",	  offsetof(struct sx9320, resolution),	  7 },
		{ "sx9320,rawfilt",	  offsetof(struct sx9320, rawfilt),	  7 },
		{ "sx9320,hyst",	  offsetof(struct sx9320, hyst),	  3 },
		{ "sx9320,avgposfilt",	  offsetof(struct sx9320, avgposfilt),	  7 },
		{ "sx9320,avgnegfilt",	  offsetof(struct sx9320, avgnegfilt),	  7 },
		{ "sx9320,avgthresh",	  offsetof(struct sx9320, avgthresh),	  63 },
		{ "sx9320,debouncer",	  offsetof(struct sx9320, debouncer),	  3 },
		{ "sx9320,normal_thd",	  offsetof(struct sx9320, normal_th),	  255 },
	};
	static const char * const afeph[4] = {
		"sx9320,afeph0", "sx9320,afeph1", "sx9320,afeph2", "sx9320,afeph3" };
	int i, ret;

	/* 4.9 left a missing property at 0; every one is required here */
	for (i = 0; i < ARRAY_SIZE(t); i++) {
		ret = sx9320_dt_u8(d, t[i].p, (u8 *)d + t[i].off, t[i].max, true);
		if (ret)
			return ret;
	}
	if (d->gain < 1) {
		dev_err(d->dev, "sx9320,gain 0 is reserved\n");
		return -EINVAL;
	}
	for (i = 0; i < 4; i++) {
		ret = sx9320_dt_u8(d, afeph[i], &d->afeph[i], 63, false);
		if (ret < 0)
			return ret;
		if (ret)	/* 4.9 default: the table value */
			d->afeph[i] = sx9320_default_regs[8 + i].val & 0x3f;
	}
	return 0;
}

/* ---- probe / remove ---- */

static void sx9320_selftest_fail(struct device *dev, const char *stage, int err)
{
	dev_err(dev, "hw1 selftest: grip FAIL stage=%s err=%d\n", stage, err);
}

static int sx9320_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	const char *stage = "alloc";
	struct sx9320 *d;
	int ret, mismatch = 0, i;
	u8 whoami = 0, status = 0;

	d = devm_kzalloc(dev, sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	d->client = client;
	d->dev = dev;
	i2c_set_clientdata(client, d);
	mutex_init(&d->lock);
	mutex_init(&d->ctrl_lock);
	mutex_init(&d->irq_lock);
	INIT_DELAYED_WORK(&d->irq_work, sx9320_irq_work_func);
	INIT_DELAYED_WORK(&d->debug_work, sx9320_debug_work_func);
	INIT_DELAYED_WORK(&d->unmute_work, sx9320_unmute_work_func);
	INIT_DELAYED_WORK(&d->psy_work, sx9320_psy_work_func);
	INIT_WORK(&d->comp_work, sx9320_comp_work_func);
	d->backoff_ms = SX9320_BACKOFF_MIN_MS;
	d->storm_start = jiffies;
	d->psy_online = -1;

	if (IS_ERR_OR_NULL(sensors_class)) {
		stage = "sensors_class";
		ret = -ENODEV;
		goto fail;
	}
	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_BYTE_DATA)) {
		stage = "i2c_func";
		ret = -EIO;
		goto fail;
	}
	ret = sx9320_parse_dt(d);
	if (ret) {
		stage = "dt";
		goto fail;
	}
	sx9320_initialize_variable(d);
	/*
	 * hw6 r1 (Sol S7): the fail-safe policy before the input device and
	 * the sysfs files exist, so an early enable already reports by it and
	 * an early fail_safe write is not overwritten by the probe.
	 */
	d->fail_grip = of_property_read_bool(dev->of_node, "samsung,grip-fail-safe-grip");

	d->nirq = devm_gpiod_get(dev, "sx9320,nirq", GPIOD_IN);
	if (IS_ERR(d->nirq)) {
		ret = PTR_ERR(d->nirq);
		stage = "gpio";
		goto fail;
	}
	d->irq = gpiod_to_irq(d->nirq);
	if (d->irq <= 0) {
		ret = d->irq ? d->irq : -EINVAL;
		stage = "irq_map";
		goto fail;
	}

	ret = sx9320_read(d, SX9320_WHOAMI_REG, &whoami);
	if (ret) {
		stage = "whoami";	/* absent, unpowered or bus down */
		goto fail;
	}
	if (whoami != 0x20 && whoami != 0x21) {
		dev_err(dev, "invalid whoami 0x%02x\n", whoami);
		stage = "whoami";
		ret = -ENODEV;
		goto fail;
	}

	for (i = 0; i < SX9320_INIT_TRIES; i++) {
		ret = sx9320_init_chip(d, &mismatch);
		if (!ret)
			break;
		dev_err(dev, "chip init attempt %d failed: %d (%d readback mismatches)\n",
			i + 1, ret, mismatch);
	}
	if (ret) {
		/* last attempt failed on a config readback mismatch, or on I2C */
		stage = mismatch ? "verify" : "init";
		goto fail_sleep;
	}
	d->init_done = true;

	d->input = input_allocate_device();
	if (!d->input) {
		ret = -ENOMEM;
		stage = "input";
		goto fail_sleep;
	}
	d->input->name = MODULE_NAME;
	d->input->id.bustype = BUS_I2C;
	input_set_capability(d->input, EV_REL, REL_MISC);
	input_set_capability(d->input, EV_REL, REL_MAX);
	input_set_drvdata(d->input, d);
	ret = input_register_device(d->input);
	if (ret) {
		input_free_device(d->input);
		stage = "input";
		goto fail_sleep;
	}

	ret = request_threaded_irq(d->irq, NULL, sx9320_irq_thread,
				   IRQF_TRIGGER_FALLING | IRQF_ONESHOT | IRQF_NO_AUTOEN,
				   "sx9320_irq", d);
	if (ret) {
		stage = "irq";
		goto fail_input;
	}
	device_init_wakeup(dev, true);

	ret = sensors_create_symlink(d->input);
	if (ret) {
		stage = "symlink";
		goto fail_irq;
	}
	ret = sysfs_create_group(&d->input->dev.kobj, &sx9320_input_group);
	if (ret) {
		stage = "input_sysfs";
		goto fail_symlink;
	}
	d->sdev = device_create_with_groups(sensors_class, NULL, 0, d,
					    sx9320_sensor_groups, MODULE_NAME);
	if (IS_ERR(d->sdev)) {
		ret = PTR_ERR(d->sdev);
		d->sdev = NULL;
		stage = "sensors_dev";
		goto fail_group;
	}

	d->lid_handler.event = sx9320_lid_event;
	d->lid_handler.connect = sx9320_lid_connect;
	d->lid_handler.disconnect = sx9320_lid_disconnect;
	d->lid_handler.name = "sx9320-lid";
	d->lid_handler.id_table = sx9320_lid_ids;
	if (input_register_handler(&d->lid_handler))
		dev_err(dev, "SW_LID handler not registered: no cover-close compensation\n");
	else
		d->lid_on = true;

	d->psy_online = power_supply_is_system_supplied();
	d->psy_nb.notifier_call = sx9320_psy_notify;
	if (power_supply_reg_notifier(&d->psy_nb))
		dev_err(dev, "power-supply notifier not registered: no attach compensation\n");
	else
		d->psy_nb_on = true;

	queue_delayed_work(system_freezable_power_efficient_wq, &d->debug_work,
			   msecs_to_jiffies(20000));

	mutex_lock(&d->lock);
	sx9320_read(d, SX9320_STAT0_REG, &status);
	mutex_unlock(&d->lock);
	dev_info(dev, "hw6: grip fail-safe %s (sysfs fail_safe)\n",
		 d->fail_grip ? "on: grip reported while the chip cannot be read" :
				"off: as 4.9 (release at enable, else the last state)");
	dev_info(dev, "hw1 selftest: grip PASS whoami=0x%02x irq=%d nirq=%d phen=%u thd=%u verify=%d/%zu stat0=0x%02x psy=%d lid=%d\n",
		 whoami, d->irq, sx9320_nirq(d), d->phen, d->normal_th,
		 (int)SX9320_NREGS - mismatch, SX9320_NREGS, status, d->psy_online,
		 d->lid_on);
	return 0;

fail_group:
	sysfs_remove_group(&d->input->dev.kobj, &sx9320_input_group);
fail_symlink:
	sensors_remove_symlink(d->input);
fail_irq:
	device_init_wakeup(dev, false);
	free_irq(d->irq, d);
fail_input:
	input_unregister_device(d->input);
fail_sleep:
	/* PHEN off (4.9 SLEEP mode) so a half-configured chip does not scan */
	sx9320_write(d, SX9320_IRQ_ENABLE_REG, 0x00);
	sx9320_write(d, SX9320_GNRLCTRL1_REG, d->regs[2].val);
fail:
	sx9320_selftest_fail(dev, stage, ret);
	mutex_destroy(&d->irq_lock);
	mutex_destroy(&d->ctrl_lock);
	mutex_destroy(&d->lock);
	return ret;
}

/* remove/shutdown: chip to SLEEP, IRQ off, every work stopped */
static void sx9320_stop(struct sx9320 *d)
{
	mutex_lock(&d->ctrl_lock);
	if (d->enabled)
		sx9320_set_enable(d, false);
	mutex_lock(&d->lock);
	d->stopping = true;
	sx9320_write(d, SX9320_GNRLCTRL1_REG, d->regs[2].val);	/* 4.9 set_mode(SLEEP) */
	mutex_unlock(&d->lock);
	mutex_unlock(&d->ctrl_lock);

	mutex_lock(&d->irq_lock);
	d->irq_dead = true;
	d->irq_want = false;
	mutex_unlock(&d->irq_lock);
	sx9320_irq_sync(d);
	synchronize_irq(d->irq);
	cancel_delayed_work_sync(&d->unmute_work);
	cancel_delayed_work_sync(&d->debug_work);
	cancel_delayed_work_sync(&d->psy_work);
	cancel_work_sync(&d->comp_work);
	cancel_delayed_work_sync(&d->irq_work);
}

static void sx9320_remove(struct i2c_client *client)
{
	struct sx9320 *d = i2c_get_clientdata(client);

	/* userspace and event sources first: no sysfs op or work restarts the chip */
	device_unregister(d->sdev);
	sysfs_remove_group(&d->input->dev.kobj, &sx9320_input_group);
	sensors_remove_symlink(d->input);
	if (d->lid_on)
		input_unregister_handler(&d->lid_handler);
	if (d->psy_nb_on)
		power_supply_unreg_notifier(&d->psy_nb);

	sx9320_stop(d);
	free_irq(d->irq, d);
	device_init_wakeup(&client->dev, false);
	cancel_delayed_work_sync(&d->irq_work);	/* queued by a last thread run */
	input_unregister_device(d->input);
	mutex_destroy(&d->irq_lock);
	mutex_destroy(&d->ctrl_lock);
	mutex_destroy(&d->lock);
}

static void sx9320_shutdown(struct i2c_client *client)
{
	struct sx9320 *d = i2c_get_clientdata(client);

	if (d)
		sx9320_stop(d);
}

static int sx9320_suspend(struct device *dev)
{
	struct sx9320 *d = dev_get_drvdata(dev);
	int cnt = 0;

	cancel_delayed_work_sync(&d->debug_work);

	mutex_lock(&d->lock);
	/* 4.9: release nIRQ before sleeping (the edge would otherwise be lost) */
	while (sx9320_nirq(d) == 0 && cnt++ < 3) {
		sx9320_read_irqstate(d);
		msleep(20);
	}
	if (cnt >= 3)
		dev_err(dev, "suspend: nIRQ still low (%d)\n", cnt);
	d->suspended = true;
	mutex_unlock(&d->lock);
	return 0;
}

static int sx9320_resume(struct device *dev)
{
	struct sx9320 *d = dev_get_drvdata(dev);
	bool enabled;

	mutex_lock(&d->lock);
	d->suspended = false;
	enabled = d->enabled && !d->stopping;
	mutex_unlock(&d->lock);

	queue_delayed_work(system_freezable_power_efficient_wq, &d->debug_work,
			   msecs_to_jiffies(1000));
	/* the suspend drain may have cleared a touch/release flag: resync */
	if (enabled)
		queue_delayed_work(system_freezable_wq, &d->irq_work, 0);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(sx9320_pm_ops, sx9320_suspend, sx9320_resume);

static const struct of_device_id sx9320_of_match[] = {
	{ .compatible = "sx9320" },	/* the 4.9 compatible */
	{ }
};
MODULE_DEVICE_TABLE(of, sx9320_of_match);

static const struct i2c_device_id sx9320_id[] = {
	{ "sx9320" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, sx9320_id);

static struct i2c_driver sx9320_driver = {
	.driver = {
		.name = MODEL_NAME,
		.of_match_table = sx9320_of_match,
		.pm = pm_sleep_ptr(&sx9320_pm_ops),
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.probe = sx9320_probe,
	.remove = sx9320_remove,
	.shutdown = sx9320_shutdown,
	.id_table = sx9320_id,
};
module_i2c_driver(sx9320_driver);

MODULE_DESCRIPTION("Galaxy Note9 Semtech SX9320 grip (SAR) sensor");
MODULE_LICENSE("GPL");
