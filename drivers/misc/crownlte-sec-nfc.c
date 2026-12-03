// SPDX-License-Identifier: GPL-2.0
/*
 * crownlte hw5: Samsung S.LSI NFC controller (S3NRN82) as /dev/sec-nfc,
 * port of the 4.9 drivers/nfc/sec_nfc.c (Documentation/crownlte/hardware-5.md).
 *
 * ABI (4.9 sec_nfc.h, as the vendor HAL nfc_nci_sec.so uses it: open,
 * read/write/poll of NCI frames over I2C, ioctls SET_MODE 0x40045301 with
 * 0 off / 1 normal ("firmware") / 2 bootloader, SLEEP 0x40045302 and
 * WAKEUP 0x40045303; SET_NPT_MODE 0x40045304 and DEBUG 0x5363 kept as 4.9).
 *
 * Hardware (4.9 DT sec-nfc@27 on hsi2c@108E0000 = USI08):
 *  - I2C 0x27 on USI08; IRQ gpa1-2 rising (data ready);
 *  - VEN = PCAL6524 P1_3, FIRM = P1_1, through the expander owner
 *    (crownlte-pcal6524.c; Bluetooth is the other consumer). 4.9 levels:
 *    VEN 0 = powered (SEC_NFC_PW_ON = 0), 1 = off; FIRM 1 = high;
 *  - CLK_REQ gpa2-6 both edges: the chip requests OSC_NFC (CLKOUT1) and the
 *    clock follows it while the chip is powered;
 *  - VDD_NFC_1P8 = S2MPS18 LDO38 (see the rail section below).
 *
 * FIRM is also the wake line (4.9 pdata->wake = pdata->firm): WAKEUP drives
 * it high, SLEEP low (outside bootloader mode), as 4.9. Every VEN rise is
 * preceded by VEN off and FIRM low (FIRM high only for bootloader mode), so
 * the chip samples FIRM low = normal boot whatever the last WAKEUP left.
 *
 * Gate G-NFC-FW (DT samsung,g-nfc-fw-armed, absent): SET_MODE bootloader
 * (FIRM high at the VEN rise) and SET_NPT_MODE ON are refused with -EPERM
 * and logged; with them the HAL could rewrite the chip firmware.
 *
 * Owner gate G-NFC-BL (DT samsung,g-nfc-bl-armed; open in the int14 daily
 * DTB from r6 and in the -nfcbl trial DTBs, closed in the other trial
 * DTBs): a command-1-only
 * bootloader session. SET_MODE bootloader is allowed; in that session one
 * write is forwarded, the HAL's "get bootloader information" (command 1,
 * crownlte-sec-nfc-bl.h), the exact packet the same HAL sends at every NFC
 * start on 4.9, and every other write (all update, erase and write
 * commands the HAL knows) is refused before it reaches the chip, which is
 * then forced back to normal mode (VEN off, FIRM low, VEN on). What command
 * 1 does inside the bootloader is not known. The session ends on SET_MODE
 * normal/off, on a refusal, or at SEC_NFC_BL_SESSION_MS: nothing is
 * forwarded after that deadline (checked right before each transfer); the
 * forced normal mode at the deadline runs from a work item and so waits for
 * scheduling and nfc->mutex. With G-NFC-FW open the filter does not apply
 * (4.9 behaviour).
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm_wakeup.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include <soc/samsung/acpm_ipc_ctrl.h>
#include <soc/samsung/acpm_mfd.h>
#include <soc/samsung/crownlte_pcal6524.h>
#include <soc/samsung/crownlte_loglimit.h>
#include <soc/samsung/crownlte-trial.h>

#include "crownlte-sec-nfc-bl.h"
#include "crownlte-sec-nfc-poll.h"
#include "crownlte-sec-nfc-seq.h"

/*
 * integration-13 (owner loglimit rule): the routine lines of every NFC
 * start/stop (the HAL switches modes at each NFC on/off); failures, the
 * gate refusals and the self-test are never limited.
 */
static struct crownlte_loglimit sec_nfc_mode_ll =
	CROWNLTE_LOGLIMIT_INIT("sec-nfc mode changes / G-NFC-BL command 1", 32);
static const char sec_nfc_trial_who[] = "hw5 nfc self-test";

#define SEC_NFC_DRIVER_NAME	"sec-nfc"
#define SEC_NFC_MAX_BUFFER_SIZE	512
#define SEC_NFC_MSG_MAX_SIZE	(256 + 4)
#define SEC_NFC_VEN_WAIT_TIME	20	/* 4.9, CONFIG_SEC_NFC_MARGINTIME off */
/* G-NFC-BL: the HAL's command-1 exchange takes milliseconds */
#define SEC_NFC_BL_SESSION_MS	3000

/* ioctl ABI: 4.9 drivers/nfc/sec_nfc.h */
#define SEC_NFC_MAGIC		'S'
#define SEC_NFC_GET_MODE	_IOW(SEC_NFC_MAGIC, 0, unsigned int)
#define SEC_NFC_SET_MODE	_IOW(SEC_NFC_MAGIC, 1, unsigned int)
#define SEC_NFC_SLEEP		_IOW(SEC_NFC_MAGIC, 2, unsigned int)
#define SEC_NFC_WAKEUP		_IOW(SEC_NFC_MAGIC, 3, unsigned int)
#define SEC_NFC_SET_NPT_MODE	_IOW(SEC_NFC_MAGIC, 4, unsigned int)
#define SEC_NFC_DEBUG		_IO(SEC_NFC_MAGIC, 99)

enum sec_nfc_mode {
	SEC_NFC_MODE_OFF = 0,
	SEC_NFC_MODE_FIRMWARE,
	SEC_NFC_MODE_BOOTLOADER,
	SEC_NFC_MODE_COUNT,
};

#define SEC_NFC_NPT_CMD_ON	0x7e
#define SEC_NFC_NPT_CMD_OFF	0x7f

/* 4.9 pin levels */
#define VEN_ON		0	/* SEC_NFC_PW_ON */
#define VEN_OFF		1	/* SEC_NFC_PW_OFF */
#define FIRM_LOW	0	/* SEC_NFC_FW_OFF / SEC_NFC_WAKE_SLEEP */
#define FIRM_HIGH	1	/* SEC_NFC_FW_ON / SEC_NFC_WAKE_UP */

enum sec_nfc_irq {
	SEC_NFC_SKIP = -1,
	SEC_NFC_NONE,
	SEC_NFC_INT,
	SEC_NFC_READ_TIMES,
};

enum nfc_rail {
	RAIL_UNKNOWN,
	RAIL_ON,		/* found on (bootloader), or on with mode 0b11 */
	RAIL_ON_OURS,		/* switched on by us through G-NFC-PWR */
	RAIL_OFF,
};

struct sec_nfc {
	struct device *dev;
	struct i2c_client *client;
	struct miscdevice misc;
	struct mutex mutex;		/* 4.9 info->mutex: mode, ioctl, I/O */
	enum sec_nfc_mode mode;
	bool ven_unknown;		/* the last VEN off was not validated: may be powered */
	bool firm_unknown;		/* the last FIRM write was not validated (R2-S4) */
	bool opened;			/* exclusive open reservation (r1 S7) */
	bool registered;

	struct mutex read_mutex;	/* 4.9 i2c_info.read_mutex */
	int read_irq;
	wait_queue_head_t read_wait;
	u8 *buf;

	struct crownlte_exp *exp;
	u32 pin_ven, pin_firm;

	struct gpio_desc *irq_gpio;
	struct gpio_desc *clk_req;
	int clk_irq;
	struct clk *clk;
	struct mutex clk_lock;		/* clk_state, against the CLK_REQ thread */
	bool clk_ctl, clk_state;

	struct wakeup_source *ws;	/* 4.9 nfc_wake_lock */
	bool ws_held;
	bool irq_wake;

	bool fw_armed;			/* gate G-NFC-FW */
	bool bl_armed;			/* gate G-NFC-BL */
	struct sec_nfc_bl bl;		/* G-NFC-BL session, nfc->mutex */
	unsigned long bl_deadline;	/* jiffies */
	struct delayed_work bl_work;	/* session timeout */
	enum nfc_rail rail;
	u8 l38;

	/*
	 * hw7: the self-test's pin/NCI timeline (only while it runs, under
	 * nfc->mutex), checked by sec_nfc_seq_check() against 4.9 + HAL.
	 */
	struct sec_nfc_seq_ev *seq;
	int seq_n;
	bool seq_overflow;
	ktime_t seq_t0;
};

/* ---- pins (through the expander owner) ---- */

/*
 * Every pin operation goes to the owner, which decides (r1 S3): a pin it
 * refused at probe or an unsafe expander fails permanently (-EPERM/-EIO),
 * a transient transfer error is retried by the next request (after the
 * owner's backoff, -EBUSY meanwhile).
 */
/* hw7: one self-test timeline event, at the end of the write (the pin then validated) */
static void sec_nfc_seq_rec(struct sec_nfc *nfc, u8 op)
{
	if (!nfc->seq)
		return;
	if (nfc->seq_n >= SEC_NFC_SEQ_MAX) {
		nfc->seq_overflow = true;
		return;
	}
	nfc->seq[nfc->seq_n].op = op;
	nfc->seq[nfc->seq_n].ms = (u32)ktime_ms_delta(ktime_get(), nfc->seq_t0);
	nfc->seq_n++;
}

static int nfc_pin(struct sec_nfc *nfc, u32 pin, int level, const char *name)
{
	int ret;

	ret = crownlte_exp_set(nfc->exp, pin, level, CROWNLTE_EXP_DIR_OUTPUT,
			       NULL, NULL, NULL);
	if (ret)
		dev_err_ratelimited(nfc->dev, "%s <- %d failed: %d\n", name, level, ret);
	else if (pin == nfc->pin_ven)
		sec_nfc_seq_rec(nfc, level == VEN_ON ? SEC_NFC_SEQ_VEN_ON : SEC_NFC_SEQ_VEN_OFF);
	else
		sec_nfc_seq_rec(nfc, level == FIRM_HIGH ? SEC_NFC_SEQ_FIRM_HIGH : SEC_NFC_SEQ_FIRM_LOW);
	return ret;
}

#define nfc_ven(n, l)	nfc_pin(n, (n)->pin_ven, l, "VEN")

/*
 * FIRM: the result of every write is tracked (R2-S4): a failed one leaves
 * firm_unknown set until a later FIRM write is validated, so an
 * unconfirmed FIRM low keeps the power-off retry armed like an unconfirmed
 * VEN off.
 */
static int nfc_firm(struct sec_nfc *nfc, int level)
{
	int ret = nfc_pin(nfc, nfc->pin_firm, level, "FIRM");

	nfc->firm_unknown = ret != 0;
	return ret;
}

/* off is complete only when both VEN off and FIRM low were validated */
static bool sec_nfc_off_unconfirmed(struct sec_nfc *nfc)
{
	return nfc->ven_unknown || nfc->firm_unknown;
}

/* both pins usable now (not refused by the owner, expander not unsafe) */
static bool sec_nfc_pins_usable(struct sec_nfc *nfc)
{
	struct crownlte_exp_pin_info v, f;

	crownlte_exp_pin_info(nfc->exp, nfc->pin_ven, &v);
	crownlte_exp_pin_info(nfc->exp, nfc->pin_firm, &f);
	return v.usable && f.usable;
}

/* ---- OSC_NFC on CLK_REQ (4.9 sec_nfc_clk_irq_thread) ---- */

/* follow CLK_REQ: the clock is on while the powered chip requests it */
static void sec_nfc_clk_follow(struct sec_nfc *nfc)
{
	bool value;

	mutex_lock(&nfc->clk_lock);
	value = nfc->clk_ctl && gpiod_get_value_cansleep(nfc->clk_req) > 0;
	if (value && !nfc->clk_state) {
		if (clk_prepare_enable(nfc->clk))
			dev_err_ratelimited(nfc->dev, "OSC_NFC enable failed\n");
		else
			nfc->clk_state = true;
	} else if (!value && nfc->clk_state) {
		clk_disable_unprepare(nfc->clk);
		nfc->clk_state = false;
	}
	mutex_unlock(&nfc->clk_lock);
}

static irqreturn_t sec_nfc_clk_irq_thread(int irq, void *dev_id)
{
	sec_nfc_clk_follow(dev_id);
	return IRQ_HANDLED;
}

static void sec_nfc_clk_ctl_enable(struct sec_nfc *nfc)
{
	if (nfc->clk_ctl)
		return;
	mutex_lock(&nfc->clk_lock);
	nfc->clk_ctl = true;
	mutex_unlock(&nfc->clk_lock);
	enable_irq(nfc->clk_irq);
	/* a request raised before the edge interrupt was enabled (4.9 missed it) */
	sec_nfc_clk_follow(nfc);
}

static void sec_nfc_clk_ctl_disable(struct sec_nfc *nfc)
{
	if (!nfc->clk_ctl)
		return;
	disable_irq(nfc->clk_irq);	/* waits for a running thread: not under clk_lock */
	mutex_lock(&nfc->clk_lock);
	nfc->clk_ctl = false;
	mutex_unlock(&nfc->clk_lock);
	sec_nfc_clk_follow(nfc);	/* clock off */
}

static void sec_nfc_irq_wake(struct sec_nfc *nfc, bool on)
{
	if (on == nfc->irq_wake)
		return;
	if (on)
		nfc->irq_wake = !enable_irq_wake(nfc->client->irq);
	else {
		disable_irq_wake(nfc->client->irq);
		nfc->irq_wake = false;
	}
}

static void sec_nfc_ws(struct sec_nfc *nfc, bool hold)
{
	if (hold == nfc->ws_held)
		return;
	if (hold)
		__pm_stay_awake(nfc->ws);
	else
		__pm_relax(nfc->ws);
	nfc->ws_held = hold;
}

/* ---- data-ready interrupt (4.9 sec_nfc_irq_thread_fn) ---- */

static irqreturn_t sec_nfc_irq_thread_fn(int irq, void *dev_id)
{
	struct sec_nfc *nfc = dev_id;

	if (gpiod_get_value_cansleep(nfc->irq_gpio) == 0)
		return IRQ_HANDLED;
	mutex_lock(&nfc->read_mutex);
	/* skip interrupts during power switching, released by the first write */
	if (nfc->read_irq == SEC_NFC_SKIP) {
		mutex_unlock(&nfc->read_mutex);
		return IRQ_HANDLED;
	}
	nfc->read_irq += SEC_NFC_READ_TIMES;
	mutex_unlock(&nfc->read_mutex);
	wake_up_interruptible(&nfc->read_wait);
	pm_wakeup_ws_event(nfc->ws, 2000, false);	/* 4.9 wake_lock_timeout 2 s */
	return IRQ_HANDLED;
}

/* ---- power modes (4.9 sec_nfc_set_mode), nfc->mutex held ---- */

/*
 * G-NFC-BL: the chip leaves bootloader mode, the session ends. The timeout
 * work takes nfc->mutex, so it is only cancelled here (not synced); a run
 * that already started finds the session over and does nothing.
 */
static void sec_nfc_bl_stop(struct sec_nfc *nfc)
{
	if (!nfc->bl.active)
		return;
	sec_nfc_bl_end(&nfc->bl);
	cancel_delayed_work(&nfc->bl_work);
}

/*
 * Off: VEN off, FIRM low, clock control and IRQ wake off. Mode OFF is
 * recorded either way, but a VEN off that was not validated leaves
 * ven_unknown set (the chip may still be powered), and a FIRM low that was
 * not validated leaves firm_unknown set (R2-S4): while either is set every
 * later SET_MODE
 * OFF, NPT OFF, close, remove or shutdown retries it (r1 S4). Returns the
 * VEN error, else the FIRM error.
 */
static int sec_nfc_power_off_locked(struct sec_nfc *nfc)
{
	int ret, rf;

	ret = nfc_ven(nfc, VEN_OFF);
	nfc->ven_unknown = ret != 0;
	rf = nfc_firm(nfc, FIRM_LOW);
	sec_nfc_clk_ctl_disable(nfc);
	sec_nfc_irq_wake(nfc, false);
	sec_nfc_bl_stop(nfc);
	nfc->mode = SEC_NFC_MODE_OFF;
	if (ret)
		dev_err(nfc->dev, "power off: VEN off not confirmed (%d): power state unknown, retried by the next power off\n",
			ret);
	return ret ?: rf;
}

static int sec_nfc_set_mode(struct sec_nfc *nfc, enum sec_nfc_mode mode)
{
	int ret;

	if (nfc->mode == mode &&
	    !(mode == SEC_NFC_MODE_OFF && sec_nfc_off_unconfirmed(nfc)))
		return 0;
	if (mode == SEC_NFC_MODE_BOOTLOADER && !nfc->fw_armed && !nfc->bl_armed) {
		dev_err_ratelimited(nfc->dev, "SET_MODE bootloader refused: gates G-NFC-FW and G-NFC-BL closed; chip stays %s\n",
				    nfc->mode == SEC_NFC_MODE_OFF ? "off" : "in normal mode");
		return -EPERM;
	}
	if (mode != SEC_NFC_MODE_OFF && nfc->rail == RAIL_OFF) {
		dev_err_ratelimited(nfc->dev, "power on refused: VDD_NFC_1P8 (LDO38) is off\n");
		return -ENODEV;
	}

	/* the mode changes: a G-NFC-BL session ends before the first pin moves */
	sec_nfc_bl_stop(nfc);

	mutex_lock(&nfc->read_mutex);
	nfc->read_irq = SEC_NFC_SKIP;
	mutex_unlock(&nfc->read_mutex);

	/* VEN off, FIRM low first: every VEN rise samples a known FIRM */
	ret = nfc_ven(nfc, VEN_OFF);
	if (!ret) {
		nfc->ven_unknown = false;
		ret = nfc_firm(nfc, FIRM_LOW);
	}
	if (!ret && mode == SEC_NFC_MODE_BOOTLOADER)
		ret = nfc_firm(nfc, FIRM_HIGH);
	if (ret) {
		/* never raise VEN with FIRM unknown */
		sec_nfc_power_off_locked(nfc);
		sec_nfc_ws(nfc, false);
		return ret;
	}
	if (mode != SEC_NFC_MODE_OFF) {
		msleep(SEC_NFC_VEN_WAIT_TIME);
		ret = nfc_ven(nfc, VEN_ON);
		if (ret) {
			/* the VEN write may have landed: off again, validated */
			sec_nfc_power_off_locked(nfc);
			sec_nfc_ws(nfc, false);
			return ret;
		}
		sec_nfc_clk_ctl_enable(nfc);
		sec_nfc_irq_wake(nfc, true);
		msleep(SEC_NFC_VEN_WAIT_TIME / 2);
	} else {
		sec_nfc_clk_ctl_disable(nfc);
		sec_nfc_irq_wake(nfc, false);
	}
	sec_nfc_ws(nfc, false);		/* 4.9: wake_unlock */
	nfc->mode = mode;
	if (mode == SEC_NFC_MODE_BOOTLOADER && !nfc->fw_armed) {
		/* G-NFC-BL: a command-1-only session, bounded in time */
		sec_nfc_bl_start(&nfc->bl);
		nfc->bl_deadline = jiffies + msecs_to_jiffies(SEC_NFC_BL_SESSION_MS);
		mod_delayed_work(system_wq, &nfc->bl_work,
				 msecs_to_jiffies(SEC_NFC_BL_SESSION_MS));
		if (crownlte_loglimit(&sec_nfc_mode_ll))
			dev_info(nfc->dev, "NFC mode is : %d (G-NFC-BL: command 1 only, %u ms)\n",
				 mode, SEC_NFC_BL_SESSION_MS);
		return 0;
	}
	if (crownlte_loglimit(&sec_nfc_mode_ll))
		dev_info(nfc->dev, "NFC mode is : %d\n", mode);
	return 0;
}

/*
 * G-NFC-BL: a refused write or an expired session. Nothing of the refused
 * write reached the chip; the chip is forced back to normal mode (VEN off,
 * FIRM low, VEN on: the bootloader never sees another packet, nothing is
 * left half-done) and writes stay refused until the next SET_MODE.
 */
static void sec_nfc_bl_force_normal(struct sec_nfc *nfc)
{
	int ret = sec_nfc_set_mode(nfc, SEC_NFC_MODE_FIRMWARE);

	/* a refusal before any pin moved would stay in bootloader mode: off then */
	if (ret && nfc->mode != SEC_NFC_MODE_OFF)
		sec_nfc_power_off_locked(nfc);
	if (ret)
		dev_err(nfc->dev, "G-NFC-BL: normal mode after the bootloader session failed (%d): chip switched off%s\n",
			ret, sec_nfc_off_unconfirmed(nfc) ? " (not confirmed, retried by the next power off)" : "");
}

static void sec_nfc_bl_timeout(struct work_struct *work)
{
	struct sec_nfc *nfc = container_of(to_delayed_work(work), struct sec_nfc, bl_work);
	long left;

	mutex_lock(&nfc->mutex);
	if (nfc->bl.active && nfc->mode == SEC_NFC_MODE_BOOTLOADER) {
		left = (long)(nfc->bl_deadline - jiffies);
		if (left > 0) {
			mod_delayed_work(system_wq, &nfc->bl_work, left);
		} else {
			dev_err(nfc->dev, "G-NFC-BL: bootloader session timed out after %u ms (command 1 %s): forced to normal mode\n",
				SEC_NFC_BL_SESSION_MS, nfc->bl.info_done ? "done" : "not sent");
			sec_nfc_bl_expire(&nfc->bl);
			sec_nfc_bl_force_normal(nfc);
		}
	}
	mutex_unlock(&nfc->mutex);
}

/*
 * G-NFC-BL: a write refused by sec_nfc_bl_write(); n is the number of bytes
 * read from the caller (0: none), of which the header is logged.
 */
static void sec_nfc_bl_refused(struct sec_nfc *nfc, enum sec_nfc_bl_verdict v,
			       size_t asked, size_t n)
{
	if (v == SEC_NFC_BL_REFUSE_LATCHED) {
		/* the HAL's write retries: the chip was already forced to normal mode */
		dev_err_ratelimited(nfc->dev, "G-NFC-BL: write of %zu bytes refused: bootloader session refused or timed out, cleared by the next SET_MODE\n",
				    asked);
		return;
	}
	dev_err(nfc->dev, "G-NFC-BL: bootloader write of %zu bytes refused (%s), header %*ph: not sent to the chip; forcing normal mode (G-NFC-FW closed)\n",
		asked, sec_nfc_bl_why(v), (int)min_t(size_t, n, SEC_NFC_BL_HDR_LEN), nfc->buf);
	cancel_delayed_work(&nfc->bl_work);
	sec_nfc_bl_force_normal(nfc);
}

/*
 * G-NFC-BL command 1: exactly one bus transfer attempt per send (R3-S1).
 * The core repeats a transfer that lost arbitration (-EAGAIN) up to
 * adapter->retries times (3 on this HSI2C); with the bus locked the
 * retries are off for this one transfer, so 3 sends are at most 3
 * attempts. Every adapter user reads ->retries under the same lock.
 *
 * R4: the session deadline is checked again here, with read_mutex and the
 * bus lock held, immediately before __i2c_transfer(): past it nothing is
 * sent, *late is set and the caller refuses the write after releasing both
 * locks. Between this check and the controller starting the transfer
 * the thread does not sleep and takes no mutex, but the window still
 * includes spinlock contention (the clock enable lock in clk_enable(),
 * the HSI2C driver lock before MASTER_RUN), execution time, preemption
 * and interrupts.
 */
static int sec_nfc_send_once(struct sec_nfc *nfc, size_t count, bool *late)
{
	struct i2c_adapter *adap = nfc->client->adapter;
	struct i2c_msg msg = {
		.addr = nfc->client->addr,
		.flags = nfc->client->flags & I2C_M_TEN,
		.len = count,
		.buf = nfc->buf,
	};
	int retries, ret;

	i2c_lock_bus(adap, I2C_LOCK_SEGMENT);
	*late = time_after_eq(jiffies, nfc->bl_deadline);
	if (*late) {
		i2c_unlock_bus(adap, I2C_LOCK_SEGMENT);
		return -EPERM;
	}
	retries = adap->retries;
	adap->retries = 0;
	ret = __i2c_transfer(adap, &msg, 1);
	adap->retries = retries;
	i2c_unlock_bus(adap, I2C_LOCK_SEGMENT);
	if (ret == 1)
		return count;
	return ret < 0 ? ret : -EIO;
}

/* ---- file operations (4.9 semantics) ---- */

static struct sec_nfc *file_nfc(struct file *file)
{
	return container_of(file->private_data, struct sec_nfc, misc);
}

static ssize_t sec_nfc_read(struct file *file, char __user *buf, size_t count,
			    loff_t *ppos)
{
	struct sec_nfc *nfc = file_nfc(file);
	int irq, ret = 0;

	mutex_lock(&nfc->mutex);
	if (nfc->mode == SEC_NFC_MODE_OFF) {
		ret = -ENODEV;
		goto out;
	}
	mutex_lock(&nfc->read_mutex);
	if (count == 0) {
		if (nfc->read_irq >= SEC_NFC_INT)
			nfc->read_irq--;
		mutex_unlock(&nfc->read_mutex);
		goto out;
	}
	irq = nfc->read_irq;
	mutex_unlock(&nfc->read_mutex);
	if (irq == SEC_NFC_NONE && (file->f_flags & O_NONBLOCK)) {
		ret = -EAGAIN;
		goto out;
	}
	if (count > SEC_NFC_MAX_BUFFER_SIZE)
		count = SEC_NFC_MAX_BUFFER_SIZE;
	if (count > SEC_NFC_MSG_MAX_SIZE) {
		ret = -EINVAL;
		goto out;
	}
	mutex_lock(&nfc->read_mutex);
	memset(nfc->buf, 0, count);
	ret = i2c_master_recv(nfc->client, nfc->buf, count);
	if (ret == -EREMOTEIO) {
		ret = -ERESTART;
		goto read_error;
	} else if (ret != (int)count) {
		dev_err(nfc->dev, "read failed: return: %d count: %zu\n", ret, count);
		goto read_error;
	}
	if (nfc->read_irq >= SEC_NFC_INT)
		nfc->read_irq--;
	if (nfc->read_irq == SEC_NFC_READ_TIMES)
		wake_up_interruptible(&nfc->read_wait);
	mutex_unlock(&nfc->read_mutex);
	if (copy_to_user(buf, nfc->buf, ret))
		ret = -EFAULT;
	goto out;
read_error:
	nfc->read_irq = SEC_NFC_NONE;
	mutex_unlock(&nfc->read_mutex);
out:
	mutex_unlock(&nfc->mutex);
	return ret;
}

static ssize_t sec_nfc_write(struct file *file, const char __user *buf,
			     size_t count, loff_t *ppos)
{
	struct sec_nfc *nfc = file_nfc(file);
	enum sec_nfc_bl_verdict v = SEC_NFC_BL_FORWARD;
	size_t asked = count;
	bool bl_info, late = false;
	int ret = 0;

	mutex_lock(&nfc->mutex);
	if (nfc->mode == SEC_NFC_MODE_OFF) {
		ret = -ENODEV;
		goto out;
	}
	if (count > SEC_NFC_MAX_BUFFER_SIZE)
		count = SEC_NFC_MAX_BUFFER_SIZE;
	if (count > SEC_NFC_MSG_MAX_SIZE)
		ret = -EINVAL;
	else if (copy_from_user(nfc->buf, buf, count))
		ret = -EFAULT;
	bl_info = nfc->bl.active;
	if (sec_nfc_bl_filtering(&nfc->bl)) {
		/*
		 * G-NFC-BL: every write is judged, an oversized or unreadable
		 * one too; after the copy (which may sleep) and right before
		 * the transfer, so nothing is forwarded past the deadline (R3-S2)
		 */
		v = sec_nfc_bl_write(&nfc->bl, nfc->buf, ret ? 0 : count,
				     time_after_eq(jiffies, nfc->bl_deadline));
		if (v != SEC_NFC_BL_FORWARD) {
			sec_nfc_bl_refused(nfc, v, asked, ret ? 0 : count);
			ret = -EPERM;
			goto out;
		}
	}
	if (ret)
		goto out;
	mutex_lock(&nfc->read_mutex);
	if (bl_info)
		ret = sec_nfc_send_once(nfc, count, &late);
	else
		ret = i2c_master_send(nfc->client, nfc->buf, count);
	if (!late && nfc->read_irq == SEC_NFC_SKIP)
		nfc->read_irq = SEC_NFC_NONE;
	mutex_unlock(&nfc->read_mutex);
	if (late) {
		/* R4: deadline passed while waiting for the locks; nothing was sent */
		v = sec_nfc_bl_send_expired(&nfc->bl);
		sec_nfc_bl_refused(nfc, v, asked, count);
		ret = -EPERM;
		goto out;
	}
	if (ret == -EREMOTEIO)
		ret = -ERESTART;
	else if (ret >= 0 && ret != (int)count)
		ret = -EREMOTEIO;
	if (bl_info) {
		/* the command 1 of this session; a failed send may be repeated, 3 sends at most */
		sec_nfc_bl_sent(&nfc->bl, ret == (int)count);
		if (ret != (int)count || crownlte_loglimit(&sec_nfc_mode_ll))
			dev_info(nfc->dev, "G-NFC-BL: command 1 (get bootloader information) forwarded: %d\n", ret);
	}
	if (ret < 0)
		dev_err(nfc->dev, "write failed: %d count: %zu\n", ret, count);
out:
	mutex_unlock(&nfc->mutex);
	return ret;
}

static __poll_t sec_nfc_poll(struct file *file, poll_table *wait)
{
	struct sec_nfc *nfc = file_nfc(file);
	bool off, pending = false;

	/*
	 * int14 r6: registered whatever the mode, so a select() that waits
	 * while the chip is off is woken by the interrupt after a later
	 * SET_MODE; chip off = nothing ready (crownlte-sec-nfc-poll.h: the
	 * HAL's read thread spun on read() = -ENODEV with 4.9's mask).
	 */
	poll_wait(file, &nfc->read_wait, wait);
	mutex_lock(&nfc->mutex);
	off = nfc->mode == SEC_NFC_MODE_OFF;
	if (!off) {
		mutex_lock(&nfc->read_mutex);
		/* r1 S5: data pending whenever the count reached READ_TIMES (or more) */
		pending = nfc->read_irq >= SEC_NFC_READ_TIMES;
		mutex_unlock(&nfc->read_mutex);
	}
	mutex_unlock(&nfc->mutex);
	return sec_nfc_poll_mask(off, pending);
}

static void sec_nfc_state_print(struct sec_nfc *nfc)
{
	struct crownlte_exp_pin_info v, f;

	crownlte_exp_pin_info(nfc->exp, nfc->pin_ven, &v);
	crownlte_exp_pin_info(nfc->exp, nfc->pin_firm, &f);
	dev_info(nfc->dev, "state: mode %d, VEN out=%d%s, FIRM out=%d%s, irq %d, clk_req %d, clk_state %d, rail %d (0x6f=%#04x), G-NFC-BL session %d latched %d info %d/%u\n",
		 nfc->mode, v.out, v.usable ? "" : " (unusable)", f.out,
		 f.usable ? "" : " (unusable)",
		 gpiod_get_value_cansleep(nfc->irq_gpio),
		 nfc->clk_req ? gpiod_get_value_cansleep(nfc->clk_req) : -1,
		 nfc->clk_state, nfc->rail, nfc->l38, nfc->bl.active,
		 nfc->bl.latched, nfc->bl.info_done, nfc->bl.info_tries);
}

static long sec_nfc_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct sec_nfc *nfc = file_nfc(file);
	unsigned int new = (unsigned int)arg;
	int ret = 0;

	mutex_lock(&nfc->mutex);
	switch (cmd) {
	case SEC_NFC_DEBUG:
		sec_nfc_state_print(nfc);
		break;
	case SEC_NFC_SET_MODE:
		if (new >= SEC_NFC_MODE_COUNT) {
			ret = -EFAULT;	/* 4.9 */
			break;
		}
		/* G-NFC-BL: a mode request ends a refused session's latch */
		sec_nfc_bl_mode_request(&nfc->bl);
		/*
		 * same mode: no-op, except OFF retries an unconfirmed VEN off;
		 * bootloader while in a session continues that session
		 */
		ret = sec_nfc_set_mode(nfc, new);
		break;
	case SEC_NFC_SLEEP:
		if (nfc->mode != SEC_NFC_MODE_BOOTLOADER) {
			sec_nfc_ws(nfc, false);
			ret = nfc_firm(nfc, FIRM_LOW);
		}
		break;
	case SEC_NFC_WAKEUP:
		if (nfc->mode != SEC_NFC_MODE_BOOTLOADER) {
			ret = nfc_firm(nfc, FIRM_HIGH);
			sec_nfc_ws(nfc, true);
		}
		break;
	case SEC_NFC_SET_NPT_MODE:
		if (new == SEC_NFC_NPT_CMD_ON) {
			if (!nfc->fw_armed) {
				dev_err_ratelimited(nfc->dev, "SET_NPT_MODE ON refused: gate G-NFC-FW closed\n");
				ret = -EPERM;
				break;
			}
			/* 4.9 NPT on: VEN on, clock, FIRM high 20 ms later */
			nfc->mode = SEC_NFC_MODE_FIRMWARE;
			mutex_lock(&nfc->read_mutex);
			nfc->read_irq = SEC_NFC_SKIP;
			mutex_unlock(&nfc->read_mutex);
			ret = nfc_ven(nfc, VEN_ON);
			if (!ret) {
				sec_nfc_clk_ctl_enable(nfc);
				msleep(20);
				ret = nfc_firm(nfc, FIRM_HIGH);
			}
			if (ret)
				sec_nfc_power_off_locked(nfc);
			else
				sec_nfc_irq_wake(nfc, true);
		} else if (new == SEC_NFC_NPT_CMD_OFF) {
			ret = sec_nfc_power_off_locked(nfc);
		}
		break;
	default:
		ret = -ENOIOCTLCMD;
		break;
	}
	mutex_unlock(&nfc->mutex);
	return ret;
}

static int sec_nfc_open(struct inode *inode, struct file *file)
{
	struct sec_nfc *nfc = file_nfc(file);
	int ret = 0;

	/*
	 * r1 S7: one open at a time, independent of the power mode (4.9
	 * refused only while powered, so two opens while off both succeeded
	 * and either close powered down the other's session).
	 */
	mutex_lock(&nfc->mutex);
	if (nfc->opened) {
		dev_err(nfc->dev, "open() nfc is busy\n");
		ret = -EBUSY;
	} else {
		nfc->opened = true;
		sec_nfc_bl_mode_request(&nfc->bl);
		/* 4.9 open: set_mode(OFF); here it also retries an unconfirmed VEN off */
		sec_nfc_set_mode(nfc, SEC_NFC_MODE_OFF);
	}
	mutex_unlock(&nfc->mutex);
	return ret;
}

static int sec_nfc_close(struct inode *inode, struct file *file)
{
	struct sec_nfc *nfc = file_nfc(file);

	mutex_lock(&nfc->mutex);
	/* a failure stays in ven_unknown/firm_unknown, retried by the next power off */
	sec_nfc_set_mode(nfc, SEC_NFC_MODE_OFF);
	sec_nfc_bl_mode_request(&nfc->bl);
	sec_nfc_ws(nfc, false);
	nfc->opened = false;
	mutex_unlock(&nfc->mutex);
	return 0;
}

static const struct file_operations sec_nfc_fops = {
	.owner		= THIS_MODULE,
	.read		= sec_nfc_read,
	.write		= sec_nfc_write,
	.poll		= sec_nfc_poll,
	.open		= sec_nfc_open,
	.release	= sec_nfc_close,
	.unlocked_ioctl	= sec_nfc_ioctl,
	.llseek		= noop_llseek,
};

/* ---- the rail: S2MPS18 LDO38 VDD_NFC_1P8 (gate G-NFC-PWR) ---- */

static int sec_nfc_rail(struct sec_nfc *nfc)
{
	int policy, ret;
	u8 v;

	policy = exynos_acpm_mfd_nfc_rail_policy();
	if (policy == -EAGAIN)
		return -EPROBE_DEFER;	/* the S2MPS18 node seals the policy */
	ret = exynos_acpm_read_reg(ACPM_MFD_TYPE_PMIC, ACPM_MFD_NFC_L38_REG, &v);
	if (ret) {
		dev_err(nfc->dev, "VDD_NFC_1P8 (LDO38 0x6f) unreadable: %d\n", ret);
		nfc->rail = RAIL_UNKNOWN;
		return 0;
	}
	nfc->l38 = v;
	if ((v & ACPM_MFD_NFC_VSEL_MASK) != ACPM_MFD_NFC_L38_VSEL) {
		dev_err(nfc->dev, "VDD_NFC_1P8 (LDO38 0x6f=%#04x) not at 1.8 V: treated as unusable\n", v);
		nfc->rail = RAIL_OFF;
		return 0;
	}
	switch (v & ACPM_MFD_NFC_RAIL_MASK) {
	case 0x80:
	case 0xc0:
		nfc->rail = RAIL_ON;
		dev_info(nfc->dev, "VDD_NFC_1P8 (LDO38 0x6f=%#04x) already on: no PMIC write\n", v);
		return 0;
	case 0x00:
		break;
	default:
		dev_err(nfc->dev, "VDD_NFC_1P8 (LDO38 0x6f=%#04x) in an unexpected mode: no write\n", v);
		nfc->rail = RAIL_UNKNOWN;
		return 0;
	}
	if (policy != 1) {
		nfc->rail = RAIL_OFF;
		dev_err(nfc->dev, "VDD_NFC_1P8 (LDO38 0x6f=%#04x) is off and gate G-NFC-PWR is closed: NFC unpowered\n", v);
		return 0;
	}
	/* 4.9 sec_nfc_regulator_onoff(ON) at probe: opmode 0b10 */
	ret = exynos_acpm_mfd_rail_update(ACPM_MFD_TYPE_PMIC, ACPM_MFD_NFC_L38_REG,
					  ACPM_MFD_NFC_RAIL_ON, ACPM_MFD_NFC_RAIL_MASK, NULL);
	if (ret) {
		dev_err(nfc->dev, "VDD_NFC_1P8 on failed: %d\n", ret);
		nfc->rail = RAIL_UNKNOWN;
		return 0;
	}
	usleep_range(1000, 1100);	/* 4.9 */
	nfc->rail = RAIL_ON_OURS;
	return 0;
}

/* ---- self-test (DT samsung,nfc-selftest): NCI in normal mode only ---- */

/* one NCI packet: wait for data ready, then the header, then the payload */
static int st_recv(struct sec_nfc *nfc, u8 *rsp, int rsp_max)
{
	int ret, n;

	if (!wait_event_timeout(nfc->read_wait, READ_ONCE(nfc->read_irq) >= SEC_NFC_INT,
				msecs_to_jiffies(500)))
		return -ETIMEDOUT;
	mutex_lock(&nfc->read_mutex);
	nfc->read_irq = SEC_NFC_NONE;
	mutex_unlock(&nfc->read_mutex);
	ret = i2c_master_recv(nfc->client, rsp, 3);
	if (ret != 3)
		return ret < 0 ? ret : -EIO;
	n = rsp[2];
	if (n > rsp_max - 3)
		return -EMSGSIZE;
	if (n) {
		ret = i2c_master_recv(nfc->client, rsp + 3, n);
		if (ret != n)
			return ret < 0 ? ret : -EIO;
	}
	return n + 3;
}

/* send a command and return its response, skipping notifications (0x6x) */
static int st_xfer_wait(struct sec_nfc *nfc, const u8 *cmd, int len, u8 *rsp,
			int rsp_max)
{
	int ret, tries = 4;

	mutex_lock(&nfc->read_mutex);
	nfc->read_irq = SEC_NFC_NONE;
	mutex_unlock(&nfc->read_mutex);
	sec_nfc_seq_rec(nfc, SEC_NFC_SEQ_NCI);
	ret = i2c_master_send(nfc->client, cmd, len);
	if (ret != len)
		return ret < 0 ? ret : -EIO;
	do {
		ret = st_recv(nfc, rsp, rsp_max);
	} while (ret >= 3 && (rsp[0] & 0xe0) == 0x60 && --tries);
	return ret;
}

/*
 * hw7: the self-test result. Every line carries the CORE_RESET_RSP and
 * CORE_INIT_RSP bytes read (the owner's G-NFC-BL decision needs the chip
 * firmware version: the first 3 of the last 4 CORE_INIT_RSP payload bytes,
 * 4.9: 45 00 51 02) and the timeline verdict.
 */
static void sec_nfc_st_report(struct sec_nfc *nfc, const char *stage, int n1, const u8 *r1,
			      int n2, const u8 *r2, int seq, int seq_at)
{
	const u8 *img = sec_nfc_image_version;
	u8 v[3];
	char ver[192];

	/*
	 * hw7 r1 (Sol R1-S1): two verdicts. The exact match is the owner's
	 * G-NFC-BL rule; the HAL comparison (middle byte masked, as the HAL's
	 * check_update for a firmware image) predicts whether the HAL would
	 * try to update the chip.
	 */
	if (!sec_nfc_init_fw_version(r2, n2, v))
		snprintf(ver, sizeof(ver),
			 "chip firmware %02x.%02x.%02x; vendor image %02x.%02x.%02x: exact match %s; HAL comparison (middle byte masked) %s",
			 v[0], v[1], v[2], img[0], img[1], img[2],
			 sec_nfc_fw_exact(v, img) ? "yes" : "NO",
			 sec_nfc_fw_hal_equal(v, img) ? "equal -> no update expected" :
			 "DIFFERS -> the HAL would update the chip");
	else
		snprintf(ver, sizeof(ver), "chip firmware version not read");
	if (!stage)
		dev_info(nfc->dev, "hw5 selftest: nfc PASS NCI version %#04x, CORE_RESET_RSP %*ph, CORE_INIT_RSP %*ph: %s; sequence %s\n",
			 n1 >= 5 ? r1[4] : 0, n1, r1, n2, r2, ver, sec_nfc_seq_why(seq));
	else
		dev_err(nfc->dev, "hw5 selftest: nfc FAIL %s: CORE_RESET_RSP %d %*ph, CORE_INIT_RSP %d %*ph: %s; sequence %s (event %d)\n",
			stage, n1, n1 > 0 ? n1 : 0, r1, n2, n2 > 0 ? n2 : 0, r2, ver,
			sec_nfc_seq_why(seq), seq_at);
}

/*
 * NCI CORE_RESET + CORE_INIT in normal mode, as 4.9 + the vendor HAL
 * (crownlte-sec-nfc-seq.h): sec_nfc_set_mode(1) (VEN off, FIRM low, 20 ms,
 * VEN on, 10 ms), then the HAL's device_wakeup(): FIRM (the wake pin) high
 * and WAKEUP_DELAY 20 ms; only then the NCI writes (hw7: without the wake
 * the sleeping chip NACKs its address, the hw5 FAIL "CORE_RESET: -6");
 * then the HAL's device_sleep() (FIRM low) and set_mode(0). Never
 * bootloader mode: FIRM is low at the VEN rise and goes high >= 10 ms after
 * it, as 4.9. The timeline is recorded and checked.
 */
static void sec_nfc_selftest(struct sec_nfc *nfc)
{
	static const u8 core_reset[] = { 0x20, 0x00, 0x01, 0x00 };	/* keep config */
	static const u8 core_init[] = { 0x20, 0x01, 0x00 };		/* NCI 1.0 */
	struct sec_nfc_seq_ev ev[SEC_NFC_SEQ_MAX];
	const char *stage = NULL;
	u8 r1[64] = { 0 }, r2[64] = { 0 };
	int n1 = 0, n2 = 0, seq, seq_at = 0;

	if (!sec_nfc_pins_usable(nfc) || nfc->rail == RAIL_OFF || nfc->rail == RAIL_UNKNOWN) {
		dev_err(nfc->dev, "hw5 selftest: nfc FAIL unavailable (pins %s, rail %d)\n",
			sec_nfc_pins_usable(nfc) ? "ok" : "unusable", nfc->rail);
		return;
	}
	mutex_lock(&nfc->mutex);
	nfc->seq = ev;
	nfc->seq_n = 0;
	nfc->seq_overflow = false;
	nfc->seq_t0 = ktime_get();
	if (sec_nfc_set_mode(nfc, SEC_NFC_MODE_FIRMWARE)) {
		stage = "power on (normal mode)";
		goto off;
	}
	/* HAL device_wakeup(): ioctl SEC_NFC_WAKEUP, OSI_delay(WAKEUP_DELAY) */
	if (nfc_firm(nfc, FIRM_HIGH)) {
		stage = "wake (FIRM high)";
		goto off;
	}
	msleep(SEC_NFC_SEQ_WAKE_MS);
	n1 = st_xfer_wait(nfc, core_reset, sizeof(core_reset), r1, sizeof(r1));
	if (n1 < 4 || r1[0] != 0x40 || r1[1] != 0x00 || r1[3] != 0x00) {
		stage = "CORE_RESET";
		goto sleep;
	}
	n2 = st_xfer_wait(nfc, core_init, sizeof(core_init), r2, sizeof(r2));
	if (n2 < 4 || r2[0] != 0x40 || r2[1] != 0x01 || r2[3] != 0x00)
		stage = "CORE_INIT";
sleep:
	/* HAL device_sleep(): ioctl SEC_NFC_SLEEP */
	nfc_firm(nfc, FIRM_LOW);
off:
	/* every path: VEN off, FIRM low, validated (else retried by the next power off) */
	if (sec_nfc_set_mode(nfc, SEC_NFC_MODE_OFF) && !stage)
		stage = "power off not confirmed";
	seq = nfc->seq_overflow ? SEC_NFC_SEQ_E_ORDER : sec_nfc_seq_check(ev, nfc->seq_n, &seq_at);
	if (!stage && seq)
		stage = "sequence";
	nfc->seq = NULL;
	mutex_unlock(&nfc->mutex);
	sec_nfc_st_report(nfc, stage, n1, r1, n2, r2, seq, seq_at);
}

/* ---- probe ---- */

static void sec_nfc_ws_unregister(void *ws)
{
	wakeup_source_unregister(ws);
}

static int sec_nfc_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct sec_nfc *nfc;
	int ret;

	nfc = devm_kzalloc(dev, sizeof(*nfc), GFP_KERNEL);
	if (!nfc)
		return -ENOMEM;
	nfc->dev = dev;
	nfc->client = client;
	nfc->mode = SEC_NFC_MODE_OFF;
	mutex_init(&nfc->mutex);
	mutex_init(&nfc->read_mutex);
	mutex_init(&nfc->clk_lock);
	init_waitqueue_head(&nfc->read_wait);
	nfc->buf = devm_kzalloc(dev, SEC_NFC_MAX_BUFFER_SIZE, GFP_KERNEL);
	if (!nfc->buf)
		return -ENOMEM;
	nfc->fw_armed = of_property_read_bool(dev->of_node, "samsung,g-nfc-fw-armed");
	nfc->bl_armed = of_property_read_bool(dev->of_node, "samsung,g-nfc-bl-armed");
	INIT_DELAYED_WORK(&nfc->bl_work, sec_nfc_bl_timeout);

	if (exynos_acpm_mfd_nfc_rail_policy() == -EAGAIN)
		return -EPROBE_DEFER;	/* the S2MPS18 node seals the policy */

	nfc->exp = devm_crownlte_exp_get(dev, "samsung,nfc-expander");
	if (IS_ERR(nfc->exp))
		return dev_err_probe(dev, PTR_ERR(nfc->exp), "expander owner\n");
	if (of_property_read_u32(dev->of_node, "samsung,ven-pin", &nfc->pin_ven) ||
	    of_property_read_u32(dev->of_node, "samsung,firm-pin", &nfc->pin_firm))
		return dev_err_probe(dev, -EINVAL, "samsung,ven-pin / samsung,firm-pin\n");
	ret = crownlte_exp_claim(nfc->exp, nfc->pin_ven, "NFC_VEN (sec-nfc)");
	if (!ret)
		ret = crownlte_exp_claim(nfc->exp, nfc->pin_firm, "NFC_FIRM (sec-nfc)");
	if (ret)
		return dev_err_probe(dev, ret, "claim VEN/FIRM\n");

	nfc->irq_gpio = devm_gpiod_get(dev, "irq", GPIOD_IN);
	if (IS_ERR(nfc->irq_gpio))
		return dev_err_probe(dev, PTR_ERR(nfc->irq_gpio), "irq gpio\n");
	nfc->clk = devm_clk_get(dev, "oscclk_nfc");
	if (IS_ERR(nfc->clk))
		return dev_err_probe(dev, PTR_ERR(nfc->clk), "OSC_NFC clock\n");
	nfc->clk_req = devm_gpiod_get(dev, "clk-req", GPIOD_IN);
	if (IS_ERR(nfc->clk_req))
		return dev_err_probe(dev, PTR_ERR(nfc->clk_req), "CLK_REQ gpio\n");
	nfc->clk_irq = gpiod_to_irq(nfc->clk_req);
	if (nfc->clk_irq <= 0)
		return dev_err_probe(dev, nfc->clk_irq ?: -ENXIO, "CLK_REQ irq\n");
	ret = devm_request_threaded_irq(dev, nfc->clk_irq, NULL, sec_nfc_clk_irq_thread,
					IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING |
					IRQF_ONESHOT | IRQF_NO_AUTOEN,
					"sec-nfc-clk-req", nfc);
	if (ret)
		return dev_err_probe(dev, ret, "CLK_REQ irq\n");

	nfc->ws = wakeup_source_register(dev, "nfc_wake_lock");
	if (!nfc->ws)
		return -ENOMEM;
	ret = devm_add_action_or_reset(dev, sec_nfc_ws_unregister, nfc->ws);
	if (ret)
		return ret;
	ret = devm_request_threaded_irq(dev, client->irq, NULL, sec_nfc_irq_thread_fn,
					IRQF_TRIGGER_RISING | IRQF_ONESHOT,
					SEC_NFC_DRIVER_NAME, nfc);
	if (ret)
		return dev_err_probe(dev, ret, "data irq %d\n", client->irq);
	i2c_set_clientdata(client, nfc);

	/* the rail last: nothing after this point defers the probe */
	ret = sec_nfc_rail(nfc);
	if (ret)
		return ret;

	/*
	 * 4.9 probe: VEN output off, FIRM output low. The power state at
	 * boot is unknown until a VEN off is validated; a failure here is
	 * not permanent (r1 S3): the next power off or power on retries.
	 */
	mutex_lock(&nfc->mutex);
	nfc->ven_unknown = true;
	nfc->firm_unknown = true;
	if (sec_nfc_set_mode(nfc, SEC_NFC_MODE_OFF))
		dev_err(dev, "VEN off / FIRM low at probe not confirmed: retried by the next request\n");
	mutex_unlock(&nfc->mutex);

	/*
	 * integration-13: the trial DTB's timed tests run one at a time
	 * (crownlte-trial.h). This one runs here, at probe, before the device
	 * node exists and long before the first token trial (90 s); if the
	 * token is held anyway it is skipped (a report, no NFC function).
	 */
	if (of_property_read_bool(dev->of_node, "samsung,nfc-selftest")) {
		if (crownlte_trial_claim(sec_nfc_trial_who)) {
			sec_nfc_selftest(nfc);
			crownlte_trial_release(sec_nfc_trial_who);
		} else {
			dev_err(dev, "hw5 selftest: nfc SKIPPED: the %s trial holds the token\n",
				crownlte_trial_holder() ?: "other");
		}
	}

	nfc->misc.minor = MISC_DYNAMIC_MINOR;
	nfc->misc.name = SEC_NFC_DRIVER_NAME;
	nfc->misc.fops = &sec_nfc_fops;
	nfc->misc.parent = dev;
	ret = misc_register(&nfc->misc);
	if (ret)
		return dev_err_probe(dev, ret, "misc_register\n");
	nfc->registered = true;
	dev_info(dev, "/dev/sec-nfc: VEN P%u_%u, FIRM P%u_%u (%s%s), rail %s, gate G-NFC-FW %s, G-NFC-BL %s, G-NFC-PWR %s\n",
		 nfc->pin_ven / 8, nfc->pin_ven % 8, nfc->pin_firm / 8, nfc->pin_firm % 8,
		 sec_nfc_pins_usable(nfc) ? "ok" : "UNUSABLE",
		 sec_nfc_off_unconfirmed(nfc) ? ", power state unknown" : "",
		 nfc->rail == RAIL_ON ? "on (no write)" : nfc->rail == RAIL_ON_OURS ?
		 "switched on (G-NFC-PWR)" : nfc->rail == RAIL_OFF ? "OFF" : "unknown",
		 nfc->fw_armed ? "OPEN (firmware update possible)" : "closed",
		 nfc->fw_armed ? "superseded by G-NFC-FW" : nfc->bl_armed ?
		 "on (bootloader mode: command 1 only)" : "closed (bootloader mode refused)",
		 exynos_acpm_mfd_nfc_rail_policy() == 1 ? "OPEN" : "closed");
	return 0;
}

static void sec_nfc_remove(struct i2c_client *client)
{
	struct sec_nfc *nfc = i2c_get_clientdata(client);

	if (nfc->registered)
		misc_deregister(&nfc->misc);
	mutex_lock(&nfc->mutex);
	sec_nfc_set_mode(nfc, SEC_NFC_MODE_OFF);	/* retries an unconfirmed VEN off */
	sec_nfc_ws(nfc, false);
	/*
	 * r1 S6: the rail stays on once on, as 4.9 (it is shared: the HRM
	 * sensor's I2C pull-up); NFC never switches LDO38 off.
	 */
	mutex_unlock(&nfc->mutex);
	/* the session ended above: a timeout run finds nothing to do */
	cancel_delayed_work_sync(&nfc->bl_work);
}

static void sec_nfc_shutdown(struct i2c_client *client)
{
	struct sec_nfc *nfc = i2c_get_clientdata(client);

	mutex_lock(&nfc->mutex);
	sec_nfc_set_mode(nfc, SEC_NFC_MODE_OFF);
	mutex_unlock(&nfc->mutex);
	cancel_delayed_work_sync(&nfc->bl_work);
}

static int sec_nfc_suspend(struct device *dev)
{
	struct sec_nfc *nfc = dev_get_drvdata(dev);
	int ret = 0;

	mutex_lock(&nfc->mutex);
	if (nfc->mode == SEC_NFC_MODE_BOOTLOADER)
		ret = -EPERM;	/* 4.9: no suspend during a firmware update */
	mutex_unlock(&nfc->mutex);
	return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(sec_nfc_pm_ops, sec_nfc_suspend, NULL);

static const struct of_device_id sec_nfc_of_match[] = {
	{ .compatible = "samsung,crownlte-sec-nfc" },
	{ }
};
MODULE_DEVICE_TABLE(of, sec_nfc_of_match);

static struct i2c_driver sec_nfc_driver = {
	.driver = {
		.name = SEC_NFC_DRIVER_NAME,
		.of_match_table = sec_nfc_of_match,
		.pm = pm_sleep_ptr(&sec_nfc_pm_ops),
		.suppress_bind_attrs = true,
	},
	.probe = sec_nfc_probe,
	.remove = sec_nfc_remove,
	.shutdown = sec_nfc_shutdown,
};
module_i2c_driver(sec_nfc_driver);

MODULE_DESCRIPTION("crownlte Samsung S.LSI NFC (/dev/sec-nfc, 4.9 ABI)");
MODULE_LICENSE("GPL");
