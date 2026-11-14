// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung Galaxy Note9 (crownlte) S Pen digitizer: Wacom W9018 at 0x56 on
 * USI09_I2C. Input-only port of the vendor 4.9 driver
 * (drivers/input/wacom/wacom_i2c.c + wacom_i2c_sec.c, "wacom,w90xx").
 *
 * Kept from 4.9 (same values, same order): input name "sec_e-pen" and its
 * capabilities, the coordinate packet decoding (origin, X invert, X/Y swap,
 * tilt signs, first sample of a hover dropped, release frames), the pen
 * detect (pdct) switch SW_PEN_INSERTED with the 4.9 value (1 = pen OUT of
 * the garage), garage-only survey mode while the input device is closed
 * and over every system suspend (4.9's screen-off state; Android keeps the
 * evdev node open, so open/close does not follow the display here), survey
 * exit on open/resume, wake on the pen IRQ and pdct while suspended, the
 * power on/off/reset delays and the full-scan DSP reset.
 *
 * G-SPEN-FW (refused): there is no firmware update path. No flash code, no
 * boot-loader client (0x09) is created, the FWE line (gpm41-0) is only ever
 * driven low, and no sysfs node can start an update. The only bytes written
 * to the digitizer go through w9018_cmd(), which accepts exactly three
 * one-byte volatile commands that 4.9 also sends in its normal path:
 * 0x2D (survey exit), 0x3B (garage-only survey) and 0xEF (DSP reset).
 * Everything else is a read (29-byte query at probe, 14-byte packets).
 *
 * Omitted (Samsung framework, factory or hardware not used by Lineage):
 * firmware update/checksum/open test, AOP (screen-off memo, AOD double tap,
 * AOT), DeX pad/virtual devices and DeX station table swap commands,
 * keyboard cover, wireless-charging sense modes, BLE charging commands,
 * battery saving / epen_disable_mode, the TSP noise-mode coupling
 * (set_spen_mode: no 6.12 counterpart in sec_ts_y771) and the LCD
 * frequency sync. See /mnt/ssd/hw1/notes-spen.md.
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/pm.h>
#include <linux/pm_wakeup.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/suspend.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>
#include <linux/crownlte_sec_class.h>
#include <linux/crownlte_touch_pen.h>
#include <soc/samsung/crownlte_loglimit.h>

/* The only commands this driver may send (see w9018_cmd()) */
#define W9018_CMD_SURVEY_EXIT		0x2D	/* 4.9 COM_SURVEYEXIT */
#define W9018_CMD_SURVEY_GARAGE		0x3B	/* 4.9 COM_SURVEY_TARGET_GARAGEONLY */
#define W9018_CMD_RESET_DSP		0xEF	/* 4.9 COM_RESET_DSP */

#define W9018_COORD_LEN			14	/* COM_COORD_NUM + 1 */
#define W9018_QUERY_POS			14	/* COM_COORD_NUM + COM_RESERVED_NUM */
#define W9018_QUERY_LEN			29	/* COM_QUERY_BUFFER */
#define W9018_QUERY_HEADER		0x0F

#define W9018_I2C_TRIES			3	/* 4.9 WACOM_I2C_RETRY */
#define W9018_QUERY_TRIES		3	/* 4.9 COM_QUERY_RETRY */
/* 4.9 hsi2c@10910000 samsung,transfer_delay = <50>: udelay(50) per message */
#define W9018_XFER_GAP_US		50

#define W9018_POWER_ON_DELAY_MS		100	/* 4.9 probe: power on, msleep(100) */
#define W9018_RESET_OFF_MS		100	/* 4.9 wacom_reset_hw() */
#define W9018_RESET_ON_MS		200
#define W9018_OFF_TIME_LIMIT_US		10000	/* 4.9 EPEN_OFF_TIME_LIMIT */
#define W9018_SURVEY_DELAY_MS		35	/* 4.9 after a survey enter cmd */
#define W9018_RESUME_DELAY_MS		20	/* 4.9 EPEN_RESUME_DELAY */
#define W9018_FULLSCAN_MS		2000	/* 4.9 fullscan_work delay */
#define W9018_PDCT_FIRST_MS		5000	/* 4.9 init_pen_insert(): HZ * 5 */
#define W9018_WAKE_EVENT_MS		3000	/* 4.9 wake_lock_timeout(3 s) */
/* .suspend: bound for the survey-entry packets to drain before wake accounting */
#define W9018_SURVEY_DRAIN_MS		100
#define W9018_SURVEY_DRAIN_POLL_US	5000

/* storm guards (not in 4.9): IRQ thread runs per second before parking */
#define W9018_IRQ_STORM_PER_S		1000	/* pen reports at 133 Hz */
#define W9018_PDCT_STORM_PER_S		100

/* packet magics (4.9 wacom.h) */
#define W9018_TABLE_SWAP_DATA		0x05
#define W9018_NOISE_HIGH		0x11
#define W9018_NOISE_LOW			0x22
#define W9018_HSYNC_UMAGIC		0x96
#define W9018_HSYNC_LMAGIC		0xCA
#define W9018_FULLSCAN_UMAGIC		0x3A
#define W9018_FULLSCAN_LMAGIC		0x8D

/* Samsung 4.9 uapi KEY_WAKEUP_UNLOCK; code 253 is unassigned in 6.12 */
#define W9018_KEY_WAKEUP_UNLOCK		253

enum w9018_survey {
	W9018_SURVEY_NONE = 0,
	W9018_SURVEY_GARAGE,
};

/* recovery backoff after a failed read / IRQ storm (first = 4.9 resume delay) */
static const unsigned int w9018_backoff_ms[] = {
	20, 500, 1000, 2000, 5000, 10000, 30000, 60000,
};

static struct crownlte_loglimit w9018_ev_ll =
	CROWNLTE_LOGLIMIT_INIT("spen pen events (hover/press/side)", 64);
static struct crownlte_loglimit w9018_pdct_ll =
	CROWNLTE_LOGLIMIT_INIT("spen pen insert/remove", 64);
static struct crownlte_loglimit w9018_state_ll =
	CROWNLTE_LOGLIMIT_INIT("spen open/close/survey mode", 32);
static struct crownlte_loglimit w9018_stat_ll =
	CROWNLTE_LOGLIMIT_INIT("spen status packets", 32);

#define W9018_LL(ll, dev, fmt, ...)					\
	do {								\
		if (crownlte_loglimit(ll))				\
			dev_info(dev, fmt, ##__VA_ARGS__);		\
		else							\
			dev_dbg(dev, fmt, ##__VA_ARGS__);		\
	} while (0)

struct w9018_storm {
	unsigned long start;
	unsigned int count;
};

struct w9018 {
	struct i2c_client *client;
	struct device *dev;
	struct input_dev *input;
	struct device *sec_dev;
	struct regulator *vddo;
	struct gpio_desc *irq_gpio;
	struct gpio_desc *pdct_gpio;
	struct gpio_desc *fwe_gpio;
	int irq;
	int irq_pdct;

	/* DT / query */
	u32 origin[2];
	int max_x, max_y;		/* IC axes */
	int max_pressure, max_x_tilt, max_y_tilt, max_height;
	bool x_invert, y_invert, xy_switch;
	u16 fw_version;

	/* state, protected by @lock */
	struct mutex lock;
	bool powered;			/* also read locklessly (READ_ONCE) */
	bool want_active;		/* input open (or never closed) */
	bool screen_on;			/* normal mode (wanted, not suspended); lockless reads */
	enum w9018_survey survey_mode;	/* read locklessly */
	bool wake_irq, wake_pdct;	/* enable_irq_wake() done (suspend only) */
	bool ready;			/* probe finished */
	ktime_t off_time;
	bool reset_flag;		/* set from any context: WRITE_ONCE */
	unsigned int fail_streak;	/* recovery backoff index, lockless */
	unsigned int recover_fails;	/* failed IC resets in a row; lockless reads */

	/* IRQ enable bookkeeping, protected by @irq_mutex */
	struct mutex irq_mutex;
	bool irq_off;
	bool pdct_off;
	bool pdct_parked;
	unsigned int pdct_backoff;

	/* input reporting state, protected by @report_lock */
	struct mutex report_lock;
	bool pen_prox, pen_pressed, side_pressed;
	int tool;
	u32 mcount;
	bool fullscan_mode, localscan_mode;
	bool tsp_noise_high;		/* 4.9 wacom_noise_state == WACOM_NOISE_HIGH */
	bool suspending;
	int sw_reported;		/* -1: never reported */
	bool pen_out;

	struct w9018_storm irq_storm;	/* main IRQ thread only */
	struct w9018_storm pdct_storm;	/* pdct IRQ thread only */

	bool pm_suspended;		/* written under @lock, read locklessly */
	bool wake_live;			/* .suspend done: survey packets are wake events */
	bool removing;			/* lockless, set once */

	atomic_t i2c_fail_count;
	atomic_t abnormal_reset_count;
	atomic_t pen_out_count;

	struct delayed_work resume_work;
	struct delayed_work recover_work;
	struct delayed_work fullscan_work;
	struct delayed_work pdct_work;
};

/* ---------------------------------------------------------------- I2C */

static int w9018_xfer(struct w9018 *w, u8 *buf, int len, bool rd)
{
	int ret = -EIO;
	int i;

	for (i = 0; i < W9018_I2C_TRIES; i++) {
		if (!READ_ONCE(w->powered))
			return -ENODEV;

		usleep_range(W9018_XFER_GAP_US, 2 * W9018_XFER_GAP_US);
		ret = rd ? i2c_master_recv(w->client, buf, len) :
			   i2c_master_send(w->client, buf, len);
		if (ret == len)
			return 0;
		if (ret >= 0)
			ret = -EIO;
		atomic_inc(&w->i2c_fail_count);
		if (i + 1 < W9018_I2C_TRIES)
			usleep_range(1000 << i, 2000 << i);
	}
	dev_err_ratelimited(w->dev, "i2c %s of %d bytes failed after %d tries: %d\n",
			    rd ? "read" : "write", len, W9018_I2C_TRIES, ret);
	return ret;
}

static int w9018_read(struct w9018 *w, u8 *buf, int len)
{
	return w9018_xfer(w, buf, len, true);
}

/* G-SPEN-FW: the single write path, three volatile 4.9 normal-path commands */
static int w9018_cmd(struct w9018 *w, u8 cmd)
{
	switch (cmd) {
	case W9018_CMD_SURVEY_EXIT:
	case W9018_CMD_SURVEY_GARAGE:
	case W9018_CMD_RESET_DSP:
		break;
	default:
		dev_err(w->dev, "G-SPEN-FW: command 0x%02x refused\n", cmd);
		return -EPERM;
	}
	return w9018_xfer(w, &cmd, 1, false);
}

/* ---------------------------------------------------------------- IRQs */

static void w9018_irq_set(struct w9018 *w, int irq, bool *off, bool on)
{
	mutex_lock(&w->irq_mutex);
	if (on && *off) {
		*off = false;
		enable_irq(irq);
	} else if (!on && !*off) {
		*off = true;
		disable_irq_nosync(irq);
	}
	mutex_unlock(&w->irq_mutex);
}

/* never called from the IRQ's own thread */
static void w9018_irqs_off_sync(struct w9018 *w)
{
	w9018_irq_set(w, w->irq, &w->irq_off, false);
	w9018_irq_set(w, w->irq_pdct, &w->pdct_off, false);
	synchronize_irq(w->irq);
	synchronize_irq(w->irq_pdct);
}

static void w9018_irqs_on(struct w9018 *w)
{
	if (READ_ONCE(w->removing))
		return;
	w9018_irq_set(w, w->irq, &w->irq_off, true);
	mutex_lock(&w->irq_mutex);
	if (!w->pdct_parked && w->pdct_off) {
		w->pdct_off = false;
		enable_irq(w->irq_pdct);
	}
	mutex_unlock(&w->irq_mutex);
}

/*
 * @lock held. Armed at system suspend once the IC is in garage survey, and
 * disarmed at resume: 4.9 armed it on screen off, and the IRQ wake state only
 * matters while suspended. An IRQ that is parked (storm, read failure) or a
 * line the unpowered IC leaves floating is never armed, so a broken IC cannot
 * keep aborting suspend; the pen IRQ also needs the IC confirmed in survey.
 */
static void w9018_wake_arm(struct w9018 *w, bool arm)
{
	bool irq_ok, pdct_ok;
	int ret;

	if (!arm) {
		if (w->wake_irq)
			disable_irq_wake(w->irq);
		if (w->wake_pdct)
			disable_irq_wake(w->irq_pdct);
		w->wake_irq = false;
		w->wake_pdct = false;
		return;
	}
	if (!device_may_wakeup(w->dev))
		return;
	if (!w->powered) {
		dev_warn_ratelimited(w->dev, "wake: IC unpowered (reset pending), pen wake not armed\n");
		return;
	}

	mutex_lock(&w->irq_mutex);
	irq_ok = !w->irq_off;
	pdct_ok = !w->pdct_off;
	mutex_unlock(&w->irq_mutex);
	irq_ok = irq_ok && !READ_ONCE(w->reset_flag) &&
		 w->survey_mode == W9018_SURVEY_GARAGE;

	if (irq_ok && !w->wake_irq) {
		ret = enable_irq_wake(w->irq);
		if (ret)
			dev_err_ratelimited(w->dev, "wake: enable on pen IRQ %d failed: %d\n",
					    w->irq, ret);
		w->wake_irq = !ret;
	}
	/* 4.9: pdct wakes too because the garage is used */
	if (pdct_ok && !w->wake_pdct) {
		ret = enable_irq_wake(w->irq_pdct);
		if (ret)
			dev_err_ratelimited(w->dev, "wake: enable on pdct IRQ %d failed: %d\n",
					    w->irq_pdct, ret);
		w->wake_pdct = !ret;
	}
	if (!irq_ok || !pdct_ok)
		dev_warn_ratelimited(w->dev, "wake: %s%s not armed (parked or IC not in survey)\n",
				     irq_ok ? "" : "pen IRQ ", pdct_ok ? "" : "pdct");
}

static bool w9018_storm(struct w9018_storm *s, unsigned int limit)
{
	unsigned long now = jiffies;

	if (!s->count || time_after(now, s->start + HZ)) {
		s->start = now;
		s->count = 0;
	}
	return ++s->count > limit;
}

/* ---------------------------------------------------------------- power */

/* @lock held (or probe/remove) */
static int w9018_power(struct w9018 *w, bool on)
{
	int ret;

	if (w->powered == on)
		return 0;

	if (on) {
		if (w->off_time) {
			s64 us = ktime_us_delta(ktime_get(), w->off_time);

			if (us >= 0 && us < W9018_OFF_TIME_LIMIT_US - 500)
				usleep_range(W9018_OFF_TIME_LIMIT_US - us,
					     W9018_OFF_TIME_LIMIT_US - us + 500);
		}
		ret = regulator_enable(w->vddo);
		if (ret) {
			dev_err(w->dev, "power on: vddo enable failed: %d\n", ret);
			return ret;
		}
	} else {
		WRITE_ONCE(w->powered, false);
		ret = regulator_disable(w->vddo);
		if (ret) {
			dev_err(w->dev, "power off: vddo disable failed: %d\n", ret);
			WRITE_ONCE(w->powered, true);
			return ret;
		}
		w->off_time = ktime_get();
	}
	WRITE_ONCE(w->powered, on);
	W9018_LL(&w9018_state_ll, w->dev, "power %s\n", on ? "on" : "off");
	return 0;
}

/* ---------------------------------------------------------------- input */

/* @report_lock held. 4.9 forced_release() (stylus mode) */
static void w9018_release(struct w9018 *w)
{
	struct input_dev *in = w->input;

	if (!w->pen_prox && !w->pen_pressed && !w->side_pressed)
		return;

	input_report_abs(in, ABS_X, 0);
	input_report_abs(in, ABS_Y, 0);
	input_report_key(in, BTN_STYLUS, 0);
	input_report_key(in, BTN_TOUCH, 0);
	input_report_abs(in, ABS_PRESSURE, 0);
	input_sync(in);

	input_report_abs(in, ABS_DISTANCE, 0);
	input_report_key(in, BTN_TOOL_RUBBER, 0);
	input_report_key(in, BTN_TOOL_PEN, 0);
	input_sync(in);

	w->pen_prox = false;
	w->pen_pressed = false;
	w->side_pressed = false;
	w->mcount = 0;
	W9018_LL(&w9018_ev_ll, w->dev, "forced release\n");
}

/* @report_lock held. @inserted: logical pdct level (1 = pen in garage) */
static void w9018_report_pdct(struct w9018 *w, int inserted, bool force)
{
	/* 4.9: input_report_switch(SW_PEN_INSERTED, function_result & PEN_OUT) */
	int val = inserted ? 0 : 1;

	w->pen_out = !inserted;
	if (!force && val == w->sw_reported)
		return;
	if (val)
		atomic_inc(&w->pen_out_count);
	input_report_switch(w->input, SW_PEN_INSERTED, val);
	input_sync(w->input);
	w->sw_reported = val;
	W9018_LL(&w9018_pdct_ll, w->dev, "pen %s (SW_PEN_INSERTED=%d)\n",
		 inserted ? "inserted" : "removed", val);
}

static void w9018_axes(struct w9018 *w, const u8 *d, int *px, int *py)
{
	int x = ((int)d[1] << 8) + d[2];
	int y = ((int)d[3] << 8) + d[4];

	/* 4.9 keeps x/y in s16 */
	x = (s16)x;
	y = (s16)y;
	x -= w->origin[0];
	y -= w->origin[1];
	if (w->x_invert)
		x = w->max_x - x;
	if (w->y_invert)
		y = w->max_y - y;
	if (w->xy_switch)
		swap(x, y);
	*px = (s16)x;
	*py = (s16)y;
}

/* @report_lock held. 4.9 wacom_i2c_coord() without DeX/cover/softkey/TSP */
static void w9018_coord(struct w9018 *w, const u8 *d)
{
	struct input_dev *in = w->input;
	bool rdy = d[0] & 0x80;
	bool tsp = d[12] & 0x01;
	int abs_max_x = w->xy_switch ? w->max_y : w->max_x;
	int abs_max_y = w->xy_switch ? w->max_x : w->max_y;
	bool prox, stylus;
	int x, y, pressure;
	int tilt_x, tilt_y;
	u8 gain;

	if (d[0] == W9018_TABLE_SWAP_DATA && !d[2] && !d[3] && !d[4]) {
		W9018_LL(&w9018_stat_ll, w->dev, "DeX station DP %sconnected (ignored)\n",
			 d[1] ? "" : "dis");
		return;
	}

	if (d[0] == W9018_QUERY_HEADER) {
		if (d[10] == W9018_NOISE_HIGH && d[11] == W9018_NOISE_HIGH) {
			W9018_LL(&w9018_stat_ll, w->dev, "high-noise mode (11 11)\n");
			/* hw2: 4.9 set_spen_mode(EPEN_HIGH_NOISE_MODE) */
			w->tsp_noise_high = true;
			crownlte_touch_spen_mode(CROWNLTE_SPEN_HIGH_NOISE);
		} else if (d[10] == W9018_NOISE_LOW && d[11] == W9018_NOISE_LOW) {
			W9018_LL(&w9018_stat_ll, w->dev, "low-noise mode (22 22)\n");
			w->tsp_noise_high = false;
			crownlte_touch_spen_mode(CROWNLTE_SPEN_GLOBAL_SCAN);
		} else
			W9018_LL(&w9018_stat_ll, w->dev, "status %*ph\n",
				 W9018_COORD_LEN, d);
		return;
	}

	if (tsp && !w->fullscan_mode) {
		w->fullscan_mode = true;
		/* hw2: 4.9 set_spen_mode(EPEN_LOCAL_SCAN_MODE) unless high noise */
		if (!w->tsp_noise_high)
			crownlte_touch_spen_mode(CROWNLTE_SPEN_LOCAL_SCAN);
		if (d[10] == W9018_HSYNC_UMAGIC && d[11] == W9018_HSYNC_LMAGIC) {
			W9018_LL(&w9018_stat_ll, w->dev, "x scan in\n");
		} else if (d[10] == W9018_FULLSCAN_UMAGIC &&
			   d[11] == W9018_FULLSCAN_LMAGIC) {
			W9018_LL(&w9018_stat_ll, w->dev, "full scan in without x scan\n");
			mod_delayed_work(system_freezable_wq, &w->fullscan_work,
					 msecs_to_jiffies(W9018_FULLSCAN_MS));
		}
		/* 4.9 drops this packet (and arms the TSP-only gxscan work) */
		return;
	} else if (tsp && d[10] == W9018_FULLSCAN_UMAGIC &&
		   d[11] == W9018_FULLSCAN_LMAGIC) {
		mod_delayed_work(system_freezable_wq, &w->fullscan_work,
				 msecs_to_jiffies(W9018_FULLSCAN_MS));
	}

	if (!rdy) {
		if (w->pen_prox) {
			input_report_key(in, BTN_STYLUS, 0);
			input_report_key(in, BTN_TOUCH, 0);
			input_report_abs(in, ABS_PRESSURE, 0);
			input_sync(in);

			input_report_abs(in, ABS_DISTANCE, 0);
			input_report_key(in, BTN_TOOL_RUBBER, 0);
			input_report_key(in, BTN_TOOL_PEN, 0);
			input_sync(in);

			W9018_LL(&w9018_ev_ll, w->dev, "%shover out mc:%u\n",
				 w->pen_pressed ? "[R] & " : "", w->mcount);
		} else {
			W9018_LL(&w9018_stat_ll, w->dev, "status data %*ph\n",
				 W9018_COORD_LEN, d);
		}

		if (!tsp) {
			w->fullscan_mode = false;
			cancel_delayed_work(&w->fullscan_work);
			/* hw2: 4.9 "full scan out" -> EPEN_GLOBAL_SCAN_MODE */
			if (!w->tsp_noise_high)
				crownlte_touch_spen_mode(CROWNLTE_SPEN_GLOBAL_SCAN);
		}
		w->pen_prox = false;
		w->pen_pressed = false;
		w->side_pressed = false;
		w->mcount = 0;
		w->localscan_mode = false;
		return;
	}

	if (!w->localscan_mode)
		cancel_delayed_work(&w->fullscan_work);
	w->localscan_mode = true;

	/* hardware soft key: 4.9 DT has wacom,use_virtual_softkey (log only) */
	if (d[12] & 0x80) {
		w9018_release(w);
		W9018_LL(&w9018_ev_ll, w->dev, "soft key packet ignored (virtual soft keys)\n");
		return;
	}

	prox = d[0] & 0x10;
	stylus = d[0] & 0x20;
	pressure = (s16)(((int)d[5] << 8) + d[6]);
	gain = d[7];
	tilt_x = (s8)d[9];
	tilt_y = -(s8)d[8];
	w9018_axes(w, d, &x, &y);

	if (x < 0 || y < 0 || x > abs_max_x || y > abs_max_y) {
		W9018_LL(&w9018_stat_ll, w->dev, "out of range x=%d y=%d dropped\n", x, y);
		return;
	}

	if (!w->pen_prox) {
		/* 4.9: garage used, no pdct check; first sample only sets tool */
		w->pen_prox = true;
		w->tool = (d[0] & 0x40) ? BTN_TOOL_RUBBER : BTN_TOOL_PEN;
		W9018_LL(&w9018_ev_ll, w->dev, "hover in (%s)\n",
			 w->tool == BTN_TOOL_PEN ? "pen" : "rubber");
		return;
	}

	input_report_abs(in, ABS_X, x);
	input_report_abs(in, ABS_Y, y);
	input_report_key(in, BTN_STYLUS, stylus);
	input_report_key(in, BTN_TOUCH, prox);
	input_report_abs(in, ABS_PRESSURE, clamp(pressure, 0, w->max_pressure));
	input_report_abs(in, ABS_DISTANCE, min_t(int, gain, w->max_height));
	input_report_abs(in, ABS_TILT_X, clamp(tilt_x, -w->max_x_tilt, w->max_x_tilt));
	input_report_abs(in, ABS_TILT_Y, clamp(tilt_y, -w->max_y_tilt, w->max_y_tilt));
	input_report_key(in, w->tool, 1);
	input_sync(in);
	w->mcount++;

	if (prox && !w->pen_pressed)
		W9018_LL(&w9018_ev_ll, w->dev, "[P] mc:%u tool:%s\n", w->mcount,
			 w->tool == BTN_TOOL_PEN ? "pen" : "rubber");
	else if (!prox && w->pen_pressed)
		W9018_LL(&w9018_ev_ll, w->dev, "[R] mc:%u [0x%04x]\n", w->mcount,
			 w->fw_version);
	w->pen_pressed = prox;

	if (stylus != w->side_pressed)
		W9018_LL(&w9018_ev_ll, w->dev, "side %s\n", stylus ? "on" : "off");
	w->side_pressed = stylus;
}

/* ---------------------------------------------------------------- recovery */

/*
 * Backoff index: the larger of the read-failure streak (zeroed by any good
 * packet) and the failed-reset streak (zeroed only by a complete reset), so
 * a chip that still answers reads cannot drive a failing reset back to 20 ms.
 */
static void w9018_schedule_recover(struct w9018 *w)
{
	unsigned int streak = READ_ONCE(w->fail_streak);
	unsigned int i = min_t(unsigned int,
			       max(streak, READ_ONCE(w->recover_fails)),
			       ARRAY_SIZE(w9018_backoff_ms) - 1);

	if (READ_ONCE(w->removing))
		return;
	WRITE_ONCE(w->fail_streak, streak + 1);
	mod_delayed_work(system_freezable_wq, &w->recover_work,
			 msecs_to_jiffies(w9018_backoff_ms[i]));
}

/* main IRQ thread only: park the level IRQ and let recover_work reset the IC */
static void w9018_park(struct w9018 *w, const char *why)
{
	unsigned int streak = READ_ONCE(w->fail_streak);

	w9018_irq_set(w, w->irq, &w->irq_off, false);
	WRITE_ONCE(w->reset_flag, true);
	if (streak < 10 || !(streak % 60))
		dev_err(w->dev, "pen IRQ parked (%s), IC reset in %u ms (streak %u)\n",
			why, w9018_backoff_ms[min_t(unsigned int, streak,
					ARRAY_SIZE(w9018_backoff_ms) - 1)], streak);
	w9018_schedule_recover(w);
}

/*
 * @lock held. 4.9 wacom_i2c_set_survey_mode() for NONE / GARAGE_ONLY.
 * On failure the reset flag is set; the caller resets or schedules recovery.
 */
static int w9018_set_survey(struct w9018 *w, enum w9018_survey mode)
{
	u8 cmd = mode == W9018_SURVEY_GARAGE ? W9018_CMD_SURVEY_GARAGE :
					      W9018_CMD_SURVEY_EXIT;
	int ret;

	WRITE_ONCE(w->survey_mode, mode);
	ret = w9018_cmd(w, cmd);
	if (ret) {
		dev_err(w->dev, "survey mode %d (cmd 0x%02x) failed: %d, IC reset pending\n",
			mode, cmd, ret);
		WRITE_ONCE(w->reset_flag, true);
		return ret;
	}
	if (mode != W9018_SURVEY_NONE)
		msleep(W9018_SURVEY_DELAY_MS);
	W9018_LL(&w9018_state_ll, w->dev, "survey mode %s (0x%02x)\n",
		 mode == W9018_SURVEY_GARAGE ? "garage only" : "exit", cmd);
	return 0;
}

/* @lock held: read and drop a pending packet if the IRQ line is asserted */
static void w9018_drain(struct w9018 *w)
{
	u8 d[W9018_COORD_LEN];

	if (gpiod_get_value_cansleep(w->irq_gpio) <= 0)
		return;
	if (!w9018_read(w, d, sizeof(d)))
		W9018_LL(&w9018_stat_ll, w->dev, "pending packet dropped %*ph\n",
			 W9018_COORD_LEN, d);
}

/*
 * @lock held. 4.9 "IC reset" block of wacom_i2c_resume_work() /
 * wacom_sleep_sequence(): IRQs off, power off 100 ms, on, 200 ms; then the
 * mode the current screen state needs, pdct re-read, IRQs back on.
 * Returns 0 only if the IC was really power cycled and, while not in normal
 * mode, accepted the garage survey command. On any failure the reset flag
 * stays set and the caller retries or schedules recovery (bounded backoff).
 */
static int w9018_reset_restore(struct w9018 *w, const char *why)
{
	unsigned int fails;
	int ret, pdct;

	atomic_inc(&w->abnormal_reset_count);
	dev_warn(w->dev, "IC reset (%s), count %d\n", why,
		 atomic_read(&w->abnormal_reset_count));

	w9018_irqs_off_sync(w);
	/* after the sync: a thread that parked meanwhile is not lost */
	WRITE_ONCE(w->reset_flag, false);
	mutex_lock(&w->report_lock);
	w9018_release(w);
	w->fullscan_mode = false;
	w->localscan_mode = false;
	mutex_unlock(&w->report_lock);
	/* hw2: 4.9 reset -> set_spen_mode(EPEN_GLOBAL_SCAN_MODE) */
	crownlte_touch_spen_mode(CROWNLTE_SPEN_GLOBAL_SCAN);

	ret = w9018_power(w, false);
	if (ret) {
		/*
		 * Not cycled: the next power-on would be a no-op, so never call
		 * a possibly hung IC restored. It is still powered in its old
		 * mode: IRQs back on so pdct keeps working until the retry.
		 */
		w9018_irqs_on(w);
		goto fail;
	}
	WRITE_ONCE(w->survey_mode, W9018_SURVEY_NONE);
	msleep(W9018_RESET_OFF_MS);
	ret = w9018_power(w, true);
	if (ret)
		goto fail;	/* IRQs stay off: the line floats unpowered */
	msleep(W9018_RESET_ON_MS);

	pdct = gpiod_get_value_cansleep(w->pdct_gpio);
	if (pdct >= 0) {
		mutex_lock(&w->report_lock);
		w9018_report_pdct(w, pdct, false);
		mutex_unlock(&w->report_lock);
	}

	/* a failed 0x3B leaves the flag set; IRQs still on for pdct */
	if (!w->screen_on)
		ret = w9018_set_survey(w, W9018_SURVEY_GARAGE);
	w9018_drain(w);
	w9018_irqs_on(w);
	if (ret)
		goto fail;
	WRITE_ONCE(w->recover_fails, 0);
	return 0;

fail:
	WRITE_ONCE(w->reset_flag, true);
	fails = w->recover_fails + 1;
	WRITE_ONCE(w->recover_fails, fails);
	if (fails < 10 || !(fails % 60))
		dev_err(w->dev, "IC reset failed: %d (%u in a row)\n", ret, fails);
	return ret;
}

static void w9018_recover_work(struct work_struct *work)
{
	struct w9018 *w = container_of(work, struct w9018, recover_work.work);

	if (READ_ONCE(w->removing))
		return;

	mutex_lock(&w->lock);
	/* suspended: .resume reschedules; flag clear: another path reset it */
	if (!w->ready || w->pm_suspended || !READ_ONCE(w->reset_flag)) {
		mutex_unlock(&w->lock);
		return;
	}
	if (w9018_reset_restore(w, "recovery")) {
		mutex_unlock(&w->lock);
		w9018_schedule_recover(w);
		return;
	}
	mutex_unlock(&w->lock);
}

/* 4.9 wacom_i2c_resume_work(): runs EPEN_RESUME_DELAY after open */
static void w9018_resume_work(struct work_struct *work)
{
	struct w9018 *w = container_of(work, struct w9018, resume_work.work);
	int retry = 1;

	if (READ_ONCE(w->removing))
		return;

	mutex_lock(&w->lock);
	if (!w->screen_on || !w->ready)
		goto out;

	if (!w->powered) {
		if (w9018_power(w, true)) {
			WRITE_ONCE(w->reset_flag, true);
			goto out;
		}
		msleep(W9018_POWER_ON_DELAY_MS);
		w9018_irqs_on(w);
	}
again:
	if (READ_ONCE(w->reset_flag))
		w9018_reset_restore(w, "survey command failure");
	/* also when a reset could not power cycle: the IC kept its old mode */
	if (w->powered && w->survey_mode != W9018_SURVEY_NONE)
		w9018_set_survey(w, W9018_SURVEY_NONE);
	if (READ_ONCE(w->reset_flag) && retry--)
		goto again;
	if (!w->powered)
		goto out;

	w9018_drain(w);
	W9018_LL(&w9018_state_ll, w->dev, "resume: survey %d pdct %d\n",
		 w->survey_mode, gpiod_get_value_cansleep(w->pdct_gpio));
out:
	if (READ_ONCE(w->reset_flag) && !READ_ONCE(w->removing))
		w9018_schedule_recover(w);
	mutex_unlock(&w->lock);
}

/* 4.9 wacom_fullscan_work(): DSP reset if stuck in full scan for 2 s */
static void w9018_fullscan_work(struct work_struct *work)
{
	struct w9018 *w = container_of(work, struct w9018, fullscan_work.work);
	bool stuck;

	if (READ_ONCE(w->removing))
		return;

	mutex_lock(&w->lock);
	mutex_lock(&w->report_lock);
	stuck = w->fullscan_mode;
	w->fullscan_mode = false;
	mutex_unlock(&w->report_lock);
	/* hw2: 4.9 wacom_fullscan_work -> EPEN_GLOBAL_SCAN_MODE */
	if (stuck)
		crownlte_touch_spen_mode(CROWNLTE_SPEN_GLOBAL_SCAN);
	if (stuck && w->powered && w->screen_on) {
		W9018_LL(&w9018_stat_ll, w->dev, "full scan stuck 2 s: DSP reset (0x%02x)\n",
			 W9018_CMD_RESET_DSP);
		if (w9018_cmd(w, W9018_CMD_RESET_DSP)) {
			/* may stay stuck with no packet to notice it: reset */
			dev_err(w->dev, "DSP reset command failed, IC reset pending\n");
			WRITE_ONCE(w->reset_flag, true);
			w9018_schedule_recover(w);
		}
	}
	mutex_unlock(&w->lock);
}

/* pen-insert resync: 5 s after probe (4.9), after resume, after a pdct storm */
static void w9018_pdct_work(struct work_struct *work)
{
	struct w9018 *w = container_of(work, struct w9018, pdct_work.work);
	int pdct;

	if (READ_ONCE(w->removing))
		return;

	mutex_lock(&w->irq_mutex);
	if (w->pdct_parked) {
		w->pdct_parked = false;
		/* with the pen IRQ off an IC reset owns both: it re-enables pdct */
		if (w->pdct_off && !w->irq_off && READ_ONCE(w->powered)) {
			w->pdct_off = false;
			enable_irq(w->irq_pdct);
			dev_info(w->dev, "pdct IRQ re-enabled after storm\n");
		}
	}
	mutex_unlock(&w->irq_mutex);

	pdct = gpiod_get_value_cansleep(w->pdct_gpio);
	if (pdct < 0) {
		dev_err(w->dev, "pdct read failed: %d\n", pdct);
		return;
	}
	mutex_lock(&w->report_lock);
	w9018_report_pdct(w, pdct, false);
	mutex_unlock(&w->report_lock);
}

/* ---------------------------------------------------------------- IRQ threads */

static irqreturn_t w9018_irq_thread(int irq, void *data)
{
	struct w9018 *w = data;
	u8 d[W9018_COORD_LEN];
	/*
	 * Wake accounting is decided before the packet is read (acquire,
	 * pairs with the release in w9018_suspend()): a packet this thread
	 * started on before .suspend published wake_live (a survey-entry
	 * packet) never counts, even if wake_live flips while it runs.
	 */
	bool live = smp_load_acquire(&w->wake_live);
	int ret;

	if (!READ_ONCE(w->powered)) {
		/* the line floats with the IC off: never spin on it */
		w9018_irq_set(w, w->irq, &w->irq_off, false);
		dev_err_ratelimited(w->dev, "pen IRQ with the IC off: parked\n");
		return IRQ_HANDLED;
	}

	if (w9018_storm(&w->irq_storm, W9018_IRQ_STORM_PER_S)) {
		w9018_park(w, "IRQ storm");
		return IRQ_HANDLED;
	}

	ret = w9018_read(w, d, sizeof(d));
	if (ret) {
		mutex_lock(&w->report_lock);
		w9018_release(w);
		mutex_unlock(&w->report_lock);
		w9018_park(w, "packet read failed");
		return IRQ_HANDLED;
	}
	WRITE_ONCE(w->fail_streak, 0);

	if (!READ_ONCE(w->screen_on) && READ_ONCE(w->survey_mode)) {
		/*
		 * 4.9 wacom_get_status_data(): AOP is off, nothing reported.
		 * 4.9 entered survey long before suspend; here .suspend enters
		 * it, so packets of that transition must not abort the suspend.
		 */
		if (live)
			pm_wakeup_event(w->dev, W9018_WAKE_EVENT_MS);
		W9018_LL(&w9018_stat_ll, w->dev, "survey packet %*ph\n",
			 W9018_COORD_LEN, d);
		return IRQ_HANDLED;
	}

	mutex_lock(&w->report_lock);
	if (!w->suspending)
		w9018_coord(w, d);
	mutex_unlock(&w->report_lock);
	return IRQ_HANDLED;
}

static irqreturn_t w9018_pdct_thread(int irq, void *data)
{
	struct w9018 *w = data;
	int pdct;

	if (w9018_storm(&w->pdct_storm, W9018_PDCT_STORM_PER_S)) {
		unsigned int ms;

		mutex_lock(&w->irq_mutex);
		w->pdct_parked = true;
		if (!w->pdct_off) {
			w->pdct_off = true;
			disable_irq_nosync(w->irq_pdct);
		}
		w->pdct_backoff = min(w->pdct_backoff + 1, 6U);
		ms = 1000U << (w->pdct_backoff - 1);	/* 1 s .. 32 s */
		mutex_unlock(&w->irq_mutex);
		dev_err_ratelimited(w->dev, "pdct IRQ storm: parked for %u ms\n", ms);
		if (!READ_ONCE(w->removing))
			mod_delayed_work(system_freezable_wq, &w->pdct_work,
					 msecs_to_jiffies(ms));
		return IRQ_HANDLED;
	}

	pdct = gpiod_get_value_cansleep(w->pdct_gpio);
	if (pdct < 0) {
		dev_err_ratelimited(w->dev, "pdct read failed: %d\n", pdct);
		return IRQ_HANDLED;
	}

	if (!READ_ONCE(w->screen_on) && READ_ONCE(w->pm_suspended))
		pm_wakeup_event(w->dev, W9018_WAKE_EVENT_MS);

	mutex_lock(&w->report_lock);
	w9018_report_pdct(w, pdct, true);
	mutex_unlock(&w->report_lock);

	/* 4.9: screen on but still in survey mode -> back to normal mode */
	if (READ_ONCE(w->screen_on) && READ_ONCE(w->survey_mode) &&
	    !READ_ONCE(w->removing))
		mod_delayed_work(system_freezable_wq, &w->resume_work, 0);

	return IRQ_HANDLED;
}

/* ---------------------------------------------------------------- open/close */

/*
 * @lock held, screen_on already false: garage-only survey (0x3B). As 4.9, a
 * failure gets one IC reset and retry right away; still failing, recovery
 * is scheduled with the bounded backoff.
 */
static void w9018_garage(struct w9018 *w)
{
	int retry = 1;

again:
	/* screen_on is false: a reset that power cycles sends 0x3B itself */
	if (READ_ONCE(w->reset_flag))
		w9018_reset_restore(w, "pending reset before survey");
	/*
	 * Not sent yet (normal mode), or the reset could not power cycle and
	 * the IC kept its old mode. survey_mode is GARAGE once 0x3B was tried
	 * (a failure then also leaves the reset flag set), and still GARAGE if
	 * .resume put us back in normal mode before resume_work sent 0x2D.
	 */
	if (w->powered && w->survey_mode != W9018_SURVEY_GARAGE)
		w9018_set_survey(w, W9018_SURVEY_GARAGE);
	if (READ_ONCE(w->reset_flag) && retry--)
		goto again;
	if (READ_ONCE(w->reset_flag))
		w9018_schedule_recover(w);
}

/* @lock held: 4.9 wacom_sleep_sequence(), non-AOP garage case */
static void w9018_sleep_seq(struct w9018 *w)
{
	/* first, so that the DSP-reset work and pdct resync stay out */
	WRITE_ONCE(w->screen_on, false);
	w9018_garage(w);

	mutex_lock(&w->report_lock);
	w9018_release(w);
	w->fullscan_mode = false;
	mutex_unlock(&w->report_lock);
	/* hw2: 4.9 forced_release_fullscan() -> EPEN_GLOBAL_SCAN_MODE */
	crownlte_touch_spen_mode(CROWNLTE_SPEN_GLOBAL_SCAN);
}

/*
 * @lock held. Normal mode while the input is wanted open and the system is
 * not suspended, garage survey otherwise: 4.9 wacom_wakeup_sequence() /
 * wacom_sleep_sequence(). Open/close before probe finished are recorded in
 * want_active and applied at the end of probe (4.9 dropped them).
 */
static void w9018_apply(struct w9018 *w, const char *why)
{
	bool active = w->want_active && !w->pm_suspended;

	if (!w->ready || READ_ONCE(w->removing) || active == w->screen_on)
		return;
	W9018_LL(&w9018_state_ll, w->dev, "%s: %s, survey %d pen %s resets %d i2c fails %d\n",
		 why, active ? "normal mode" : "garage survey", w->survey_mode,
		 w->pen_out ? "out" : "in", atomic_read(&w->abnormal_reset_count),
		 atomic_read(&w->i2c_fail_count));
	if (active) {
		WRITE_ONCE(w->screen_on, true);
		mod_delayed_work(system_freezable_wq, &w->resume_work,
				 msecs_to_jiffies(W9018_RESUME_DELAY_MS));
	} else {
		w9018_sleep_seq(w);
	}
}

static int w9018_open(struct input_dev *in)
{
	struct w9018 *w = input_get_drvdata(in);

	mutex_lock(&w->lock);
	w->want_active = true;
	w9018_apply(w, "open");
	mutex_unlock(&w->lock);
	return 0;
}

static void w9018_close(struct input_dev *in)
{
	struct w9018 *w = input_get_drvdata(in);

	/* works take @lock: cancel them before taking it */
	cancel_delayed_work_sync(&w->resume_work);
	cancel_delayed_work_sync(&w->fullscan_work);

	mutex_lock(&w->lock);
	w->want_active = false;
	w9018_apply(w, "close");
	mutex_unlock(&w->lock);
}

/* ---------------------------------------------------------------- sysfs */

static ssize_t epen_firm_version_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	struct w9018 *w = dev_get_drvdata(dev);

	/* 4.9: "<ic>\t<file>"; there is no firmware file (G-SPEN-FW) */
	return sysfs_emit(buf, "%04X\t%04X\n", w->fw_version, 0);
}
static DEVICE_ATTR_RO(epen_firm_version);

static ssize_t epen_insert_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct w9018 *w = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(w->pen_out) ? 0 : 1);
}
static DEVICE_ATTR_RO(epen_insert);

#define W9018_COUNTER_ATTR(_name, _field)				\
static ssize_t _name##_show(struct device *dev,				\
			    struct device_attribute *attr, char *buf)	\
{									\
	struct w9018 *w = dev_get_drvdata(dev);				\
									\
	return sysfs_emit(buf, "%d\n", atomic_read(&w->_field));	\
}									\
static ssize_t _name##_store(struct device *dev,			\
			     struct device_attribute *attr,		\
			     const char *buf, size_t count)		\
{									\
	struct w9018 *w = dev_get_drvdata(dev);				\
									\
	atomic_set(&w->_field, 0);					\
	return count;							\
}									\
static DEVICE_ATTR(_name, 0664, _name##_show, _name##_store)

W9018_COUNTER_ATTR(pen_out_count, pen_out_count);
W9018_COUNTER_ATTR(abnormal_reset_count, abnormal_reset_count);
W9018_COUNTER_ATTR(i2c_fail_count, i2c_fail_count);

static struct attribute *w9018_sec_attrs[] = {
	&dev_attr_epen_firm_version.attr,
	&dev_attr_epen_insert.attr,
	&dev_attr_pen_out_count.attr,
	&dev_attr_abnormal_reset_count.attr,
	&dev_attr_i2c_fail_count.attr,
	NULL,
};

static const struct attribute_group w9018_sec_group = {
	.attrs = w9018_sec_attrs,
};

static const struct attribute_group *w9018_sec_groups[] = {
	&w9018_sec_group,
	NULL,
};

/* ---------------------------------------------------------------- probe */

static int w9018_query(struct w9018 *w)
{
	u8 data[W9018_QUERY_LEN];
	const u8 *q = data + W9018_QUERY_POS;
	int ret = -EIO;
	int i, max_x, max_y, pressure;

	for (i = 0; i < W9018_QUERY_TRIES; i++) {
		if (i)
			usleep_range(10000, 20000);
		ret = w9018_read(w, data, sizeof(data));
		if (ret)
			continue;
		if (q[0] == W9018_QUERY_HEADER)
			break;
		dev_warn(w->dev, "query %d: header 0x%02x, expected 0x%02x\n",
			 i, q[0], W9018_QUERY_HEADER);
		ret = -EPROTO;
	}
	if (ret)
		return ret;

	dev_info(w->dev, "query %*ph\n", 15, q);
	w->fw_version = ((u16)q[7] << 8) | q[8];
	max_x = ((int)q[1] << 8) | q[2];
	max_y = ((int)q[3] << 8) | q[4];
	pressure = ((int)q[5] << 8) | q[6];

	/* 4.9 takes the IC's values (wacom,use_dt_coord is not set) */
	if (max_x > 0 && max_y > 0 && max_x <= S16_MAX && max_y <= S16_MAX) {
		if (max_x != w->max_x || max_y != w->max_y)
			dev_info(w->dev, "IC max %dx%d (DT %dx%d), using the IC's\n",
				 max_x, max_y, w->max_x, w->max_y);
		w->max_x = max_x;
		w->max_y = max_y;
	} else {
		dev_warn(w->dev, "IC max %dx%d invalid, keeping DT %dx%d\n",
			 max_x, max_y, w->max_x, w->max_y);
	}
	if (pressure > 0 && pressure <= S16_MAX)
		w->max_pressure = pressure;
	else
		dev_warn(w->dev, "IC pressure %d invalid, keeping DT %d\n",
			 pressure, w->max_pressure);
	if (q[11] && q[11] <= 127)
		w->max_x_tilt = q[11];
	if (q[12] && q[12] <= 127)
		w->max_y_tilt = q[12];
	if (q[13])
		w->max_height = q[13];

	dev_info(w->dev, "fw 0x%04X mpu 0x%02x bl 0x%02x max %dx%d pressure %d tilt %d/%d height %d\n",
		 w->fw_version, q[9], q[10], w->max_x, w->max_y,
		 w->max_pressure, w->max_x_tilt, w->max_y_tilt, w->max_height);
	return 0;
}

static int w9018_parse_dt(struct w9018 *w)
{
	struct device_node *np = w->dev->of_node;
	u32 v[3];

	if (of_property_read_u32_array(np, "samsung,max-coords", v, 2))
		return -EINVAL;
	w->max_x = v[0];
	w->max_y = v[1];
	if (of_property_read_u32(np, "samsung,max-pressure", v))
		return -EINVAL;
	w->max_pressure = v[0];
	if (of_property_read_u32_array(np, "samsung,max-tilt", v, 2))
		return -EINVAL;
	w->max_x_tilt = v[0];
	w->max_y_tilt = v[1];
	if (of_property_read_u32(np, "samsung,max-height", v))
		return -EINVAL;
	w->max_height = v[0];
	if (of_property_read_u32_array(np, "samsung,origin", w->origin, 2))
		return -EINVAL;
	if (of_property_read_u32_array(np, "samsung,invert", v, 3))
		return -EINVAL;
	w->x_invert = v[0];
	w->y_invert = v[1];
	w->xy_switch = v[2];

	if (w->max_x <= 0 || w->max_y <= 0 || w->max_x > S16_MAX ||
	    w->max_y > S16_MAX || w->max_pressure <= 0 ||
	    w->max_pressure > S16_MAX || w->max_x_tilt > 127 ||
	    w->max_y_tilt > 127 || w->max_height > 255 ||
	    w->origin[0] > S16_MAX || w->origin[1] > S16_MAX)
		return -ERANGE;
	return 0;
}

static void w9018_setup_input(struct w9018 *w)
{
	struct input_dev *in = w->input;
	int abs_max_x = w->xy_switch ? w->max_y : w->max_x;
	int abs_max_y = w->xy_switch ? w->max_x : w->max_y;

	in->name = "sec_e-pen";
	in->id.bustype = BUS_I2C;
	in->open = w9018_open;
	in->close = w9018_close;

	/* 4.9 wacom_i2c_set_input_values(DEX_MODE_STYLUS), same order */
	input_set_capability(in, EV_KEY, BTN_TOOL_PEN);
	input_set_capability(in, EV_KEY, BTN_TOOL_RUBBER);
	input_set_abs_params(in, ABS_PRESSURE, 0, w->max_pressure, 0, 0);
	input_set_abs_params(in, ABS_DISTANCE, 0, w->max_height, 0, 0);
	input_set_abs_params(in, ABS_TILT_X, -w->max_x_tilt, w->max_x_tilt, 0, 0);
	input_set_abs_params(in, ABS_TILT_Y, -w->max_y_tilt, w->max_y_tilt, 0, 0);
	/* AOP keys: declared as in 4.9, never sent (AOP omitted) */
	input_set_capability(in, EV_KEY, W9018_KEY_WAKEUP_UNLOCK);
	input_set_capability(in, EV_KEY, KEY_HOMEPAGE);
	input_set_capability(in, EV_SW, SW_PEN_INSERTED);
	input_set_capability(in, EV_KEY, BTN_TOUCH);
	input_set_capability(in, EV_KEY, BTN_STYLUS);
	input_set_abs_params(in, ABS_X, 0, abs_max_x, 4, 0);
	input_set_abs_params(in, ABS_Y, 0, abs_max_y, 4, 0);

	input_set_drvdata(in, w);
}

static void w9018_power_off_action(void *data)
{
	struct w9018 *w = data;

	w9018_power(w, false);
}

/* first devm action to run on unbind or a late probe failure */
static void w9018_quiesce(void *data)
{
	struct w9018 *w = data;

	WRITE_ONCE(w->removing, true);
	cancel_delayed_work_sync(&w->resume_work);
	cancel_delayed_work_sync(&w->recover_work);
	cancel_delayed_work_sync(&w->fullscan_work);
	cancel_delayed_work_sync(&w->pdct_work);
	w9018_irqs_off_sync(w);
	/* the threads may have queued work before they stopped */
	cancel_delayed_work_sync(&w->resume_work);
	cancel_delayed_work_sync(&w->recover_work);
	cancel_delayed_work_sync(&w->fullscan_work);
	cancel_delayed_work_sync(&w->pdct_work);

	mutex_lock(&w->lock);
	w9018_wake_arm(w, false);
	w->ready = false;
	mutex_unlock(&w->lock);

	mutex_lock(&w->report_lock);
	w9018_release(w);
	mutex_unlock(&w->report_lock);
}

static void w9018_wakeup_off_action(void *data)
{
	device_init_wakeup(data, false);
}

static void w9018_sec_destroy_action(void *data)
{
	struct w9018 *w = data;

	sysfs_remove_link(&w->sec_dev->kobj, "input");
	crownlte_sec_device_destroy(w->sec_dev);
}

#define W9018_FAIL(w, stage, err)					\
({									\
	int __e = (err);						\
	if (__e != -EPROBE_DEFER)					\
		dev_err((w)->dev, "hw1 selftest: spen FAIL stage=%s err=%d\n", \
			stage, __e);					\
	dev_err_probe((w)->dev, __e, "probe stage %s\n", stage);	\
})

static int w9018_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct w9018 *w;
	int ret, pdct;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return dev_err_probe(dev, -ENODEV, "adapter lacks plain I2C\n");

	w = devm_kzalloc(dev, sizeof(*w), GFP_KERNEL);
	if (!w)
		return -ENOMEM;
	w->client = client;
	w->dev = dev;
	w->sw_reported = -1;
	w->pen_out = true;	/* 4.9: function_result = EPEN_EVENT_PEN_OUT */
	w->screen_on = true;	/* 4.9 probe: screen_on = true */
	w->want_active = true;	/* normal mode until the first close */
	mutex_init(&w->lock);
	mutex_init(&w->irq_mutex);
	mutex_init(&w->report_lock);
	INIT_DELAYED_WORK(&w->resume_work, w9018_resume_work);
	INIT_DELAYED_WORK(&w->recover_work, w9018_recover_work);
	INIT_DELAYED_WORK(&w->fullscan_work, w9018_fullscan_work);
	INIT_DELAYED_WORK(&w->pdct_work, w9018_pdct_work);
	i2c_set_clientdata(client, w);

	ret = w9018_parse_dt(w);
	if (ret)
		return W9018_FAIL(w, "dt", ret);

	/* G-SPEN-FW: FWE (boot-loader select) is only ever driven low */
	w->fwe_gpio = devm_gpiod_get_optional(dev, "fwe", GPIOD_ASIS);
	if (IS_ERR(w->fwe_gpio))
		return W9018_FAIL(w, "fwe-gpio", PTR_ERR(w->fwe_gpio));
	if (w->fwe_gpio) {
		ret = gpiod_direction_output_raw(w->fwe_gpio, 0);
		if (ret)
			return W9018_FAIL(w, "fwe-low", ret);
	} else {
		dev_warn(dev, "no fwe-gpios: FWE left as the boot loader set it\n");
	}

	/* as-is: the pins stay in EINT function (pinctrl), reads only */
	w->irq_gpio = devm_gpiod_get(dev, "irq", GPIOD_ASIS);
	if (IS_ERR(w->irq_gpio))
		return W9018_FAIL(w, "irq-gpio", PTR_ERR(w->irq_gpio));
	w->pdct_gpio = devm_gpiod_get(dev, "pdct", GPIOD_ASIS);
	if (IS_ERR(w->pdct_gpio))
		return W9018_FAIL(w, "pdct-gpio", PTR_ERR(w->pdct_gpio));

	w->irq = of_irq_get_byname(dev->of_node, "irq");
	if (w->irq <= 0)
		return W9018_FAIL(w, "irq", w->irq ? w->irq : -ENXIO);
	w->irq_pdct = of_irq_get_byname(dev->of_node, "pdct");
	if (w->irq_pdct <= 0)
		return W9018_FAIL(w, "pdct-irq", w->irq_pdct ? w->irq_pdct : -ENXIO);

	w->vddo = devm_regulator_get(dev, "vddo");
	if (IS_ERR(w->vddo))
		return W9018_FAIL(w, "regulator", PTR_ERR(w->vddo));

	/* 4.9 probe: power on (vddo is boot-on, so normally no edge), 100 ms */
	ret = w9018_power(w, true);
	if (ret)
		return W9018_FAIL(w, "power", ret);
	ret = devm_add_action_or_reset(dev, w9018_power_off_action, w);
	if (ret)
		return W9018_FAIL(w, "power", ret);
	msleep(W9018_POWER_ON_DELAY_MS);

	ret = w9018_query(w);
	if (ret) {
		/* one 4.9 IC reset (power cycle) before giving up */
		dev_warn(dev, "query failed (%d): power cycle and retry\n", ret);
		atomic_inc(&w->abnormal_reset_count);
		ret = w9018_power(w, false);
		if (ret)
			dev_warn(dev, "power cycle not done (%d): query retried as is\n",
				 ret);
		msleep(W9018_RESET_OFF_MS);
		ret = w9018_power(w, true);
		if (ret)
			return W9018_FAIL(w, "power", ret);
		msleep(W9018_RESET_ON_MS);
		ret = w9018_query(w);
		if (ret)
			return W9018_FAIL(w, "query", ret);
	}

	w->input = devm_input_allocate_device(dev);
	if (!w->input)
		return W9018_FAIL(w, "input", -ENOMEM);
	w9018_setup_input(w);

	/* both IRQs start disabled; enabled together once everything exists */
	w->irq_off = true;
	w->pdct_off = true;
	ret = devm_request_threaded_irq(dev, w->irq, NULL, w9018_irq_thread,
					IRQF_TRIGGER_LOW | IRQF_ONESHOT |
					IRQF_NO_AUTOEN, "sec_epen_irq", w);
	if (ret)
		return W9018_FAIL(w, "irq", ret);
	ret = devm_request_threaded_irq(dev, w->irq_pdct, NULL, w9018_pdct_thread,
					IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING |
					IRQF_ONESHOT | IRQF_NO_AUTOEN,
					"sec_epen_pdct", w);
	if (ret)
		return W9018_FAIL(w, "pdct-irq", ret);
	ret = devm_add_action_or_reset(dev, w9018_quiesce, w);
	if (ret)
		return W9018_FAIL(w, "irq", ret);

	ret = input_register_device(w->input);
	if (ret)
		return W9018_FAIL(w, "input", ret);

	pdct = gpiod_get_value_cansleep(w->pdct_gpio);
	if (pdct < 0)
		return W9018_FAIL(w, "pdct", pdct);
	mutex_lock(&w->report_lock);
	w9018_report_pdct(w, pdct, true);
	mutex_unlock(&w->report_lock);

	w->sec_dev = crownlte_sec_device_create(NULL, w, w9018_sec_groups,
						"sec_epen");
	if (IS_ERR(w->sec_dev)) {
		dev_warn(dev, "/sys/class/sec/sec_epen not created: %ld\n",
			 PTR_ERR(w->sec_dev));
		w->sec_dev = NULL;
	} else {
		if (sysfs_create_link(&w->sec_dev->kobj, &w->input->dev.kobj,
				      "input"))
			dev_warn(dev, "sec_epen/input link not created\n");
		ret = devm_add_action_or_reset(dev, w9018_sec_destroy_action, w);
		if (ret)
			return W9018_FAIL(w, "sec", ret);
	}

	/* 4.9: device_init_wakeup(true); IRQ wake only armed while closed */
	device_init_wakeup(dev, true);
	ret = devm_add_action_or_reset(dev, w9018_wakeup_off_action, dev);
	if (ret)
		return W9018_FAIL(w, "wakeup", ret);

	mutex_lock(&w->lock);
	w9018_drain(w);
	w->ready = true;
	w9018_irqs_on(w);
	w9018_apply(w, "probe");	/* a close that came before ready */
	mutex_unlock(&w->lock);

	/* 4.9 init_pen_insert(): re-read the pen state 5 s later */
	mod_delayed_work(system_freezable_wq, &w->pdct_work,
			 msecs_to_jiffies(W9018_PDCT_FIRST_MS));

	dev_info(dev, "hw1 selftest: spen PASS fw=0x%04X max_x=%d max_y=%d pressure=%d pdct=%s\n",
		 w->fw_version, w->max_x, w->max_y, w->max_pressure,
		 pdct ? "inserted" : "removed");
	return 0;
}

static void w9018_shutdown(struct i2c_client *client)
{
	struct w9018 *w = i2c_get_clientdata(client);

	if (!w)
		return;
	/* 4.9: IRQs off, power off */
	w9018_quiesce(w);
	mutex_lock(&w->lock);
	w9018_power(w, false);
	mutex_unlock(&w->lock);
}

/*
 * System suspend = 4.9 screen off, whatever the open count: Android keeps the
 * evdev node open across display off, so close never runs. Garage survey
 * (0x3B) and the pen/pdct wake, then .resume restores what the open count
 * wants. Never fails the suspend: a broken IC is left to recovery, which
 * runs after resume (the works are freezable and recover_work also checks
 * pm_suspended). IRQ threads keep running until the noirq phase; they read
 * screen_on/survey_mode/pm_suspended locklessly and never take @lock.
 */
/*
 * @lock held (the IRQ threads never take it), in .suspend after the survey
 * entry: let the pen IRQ thread consume the survey-entry packets (bounded
 * by W9018_SURVEY_DRAIN_MS while the line stays asserted), then wait for a
 * thread still running. Skipped wait when the IC is off or the IRQ parked
 * (the line means nothing then); synchronize_irq() always runs.
 */
static void w9018_survey_settle(struct w9018 *w)
{
	unsigned int waited_us = 0;

	if (READ_ONCE(w->powered) && !READ_ONCE(w->irq_off)) {
		while (gpiod_get_value_cansleep(w->irq_gpio) > 0 &&
		       waited_us < W9018_SURVEY_DRAIN_MS * USEC_PER_MSEC) {
			usleep_range(W9018_SURVEY_DRAIN_POLL_US,
				     W9018_SURVEY_DRAIN_POLL_US + 1000);
			waited_us += W9018_SURVEY_DRAIN_POLL_US;
		}
		if (waited_us >= W9018_SURVEY_DRAIN_MS * USEC_PER_MSEC)
			W9018_LL(&w9018_state_ll, w->dev,
				 "suspend: pen IRQ still asserted after %u ms (pen present)\n",
				 W9018_SURVEY_DRAIN_MS);
	}
	synchronize_irq(w->irq);
}

static int w9018_suspend(struct device *dev)
{
	struct w9018 *w = dev_get_drvdata(dev);

	/* works take @lock (normally frozen already): cancel before taking it */
	cancel_delayed_work_sync(&w->resume_work);
	cancel_delayed_work_sync(&w->fullscan_work);

	mutex_lock(&w->lock);
	WRITE_ONCE(w->pm_suspended, true);
	/* no stuck touch or button over a suspend; coordinates ignored now */
	mutex_lock(&w->report_lock);
	w->suspending = true;
	w9018_release(w);
	mutex_unlock(&w->report_lock);

	if (w->ready && !READ_ONCE(w->removing)) {
		if (w->screen_on)
			w9018_apply(w, "suspend");
		else if (READ_ONCE(w->reset_flag))
			/* closed earlier, but the 0x3B (or a reset) failed */
			w9018_garage(w);
		w9018_wake_arm(w, true);
		/*
		 * Sol R2-S1: drain the survey-entry packets, then wait for a
		 * pen IRQ thread still running, and only then publish
		 * wake_live (release; each thread samples it with acquire
		 * before its read). A pen that keeps the line asserted past
		 * the bound is a real event: its next packet counts. Pen-detect
		 * wake events are not affected (their thread always counts).
		 */
		w9018_survey_settle(w);
		smp_store_release(&w->wake_live, true);
		W9018_LL(&w9018_state_ll, w->dev, "suspend: survey %d wake pen %d pdct %d reset %d\n",
			 w->survey_mode, w->wake_irq, w->wake_pdct,
			 READ_ONCE(w->reset_flag));
	}
	mutex_unlock(&w->lock);
	return 0;
}

/* the IRQ that ended this suspend (no stub without CONFIG_PM_SLEEP) */
static unsigned int w9018_wakeup_irq(void)
{
#ifdef CONFIG_PM_SLEEP
	return pm_wakeup_irq();
#else
	return 0;
#endif
}

static int w9018_resume(struct device *dev)
{
	struct w9018 *w = dev_get_drvdata(dev);
	unsigned int wirq = w9018_wakeup_irq();
	bool woke;

	mutex_lock(&w->lock);
	WRITE_ONCE(w->wake_live, false);
	woke = (w->wake_irq && wirq == (unsigned int)w->irq) ||
	       (w->wake_pdct && wirq == (unsigned int)w->irq_pdct);
	w9018_wake_arm(w, false);
	mutex_lock(&w->report_lock);
	w->suspending = false;
	mutex_unlock(&w->report_lock);
	WRITE_ONCE(w->pm_suspended, false);

	if (woke) {
		/* 4.9 wake_lock_timeout(3 s): the thread may run after this */
		pm_wakeup_event(dev, W9018_WAKE_EVENT_MS);
		W9018_LL(&w9018_pdct_ll, dev, "woke the system (IRQ %u)\n", wirq);
	}
	if (w->ready && !READ_ONCE(w->removing)) {
		/* open: survey exit 20 ms later (resume_work); closed: stay */
		w9018_apply(w, "resume");
		/* recover_work skipped while suspended, or failed in .suspend */
		if (READ_ONCE(w->reset_flag) &&
		    !delayed_work_pending(&w->recover_work))
			w9018_schedule_recover(w);
	}
	mutex_unlock(&w->lock);

	/* the pen may have moved while edges were not delivered */
	if (!READ_ONCE(w->removing))
		mod_delayed_work(system_freezable_wq, &w->pdct_work, 0);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(w9018_pm_ops, w9018_suspend, w9018_resume);

static const struct of_device_id w9018_of_match[] = {
	{ .compatible = "samsung,crownlte-w9018" },
	{ }
};
MODULE_DEVICE_TABLE(of, w9018_of_match);

static const struct i2c_device_id w9018_id[] = {
	{ "crownlte-w9018" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, w9018_id);

static struct i2c_driver w9018_driver = {
	.driver = {
		.name = "crownlte-w9018",
		.of_match_table = w9018_of_match,
		.pm = pm_sleep_ptr(&w9018_pm_ops),
	},
	.probe = w9018_probe,
	.shutdown = w9018_shutdown,
	.id_table = w9018_id,
};
module_i2c_driver(w9018_driver);

MODULE_DESCRIPTION("crownlte S Pen digitizer (Wacom W9018), input only, no firmware update");
MODULE_LICENSE("GPL");
