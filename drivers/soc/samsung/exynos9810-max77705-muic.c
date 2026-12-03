// SPDX-License-Identifier: GPL-2.0
/*
 * MAX77705 USB-C/MUIC path switch for the Exynos9810 diagnostic board (Note9 wiring checked against live DT).
 *
 * The MAX77705 carries an embedded MCU ("USBC") that owns the Type-C CC
 * logic, BC1.2 charger detection and the D+/D- switches between the
 * connector and the AP. The AP talks to it over I2C at address 0x25 with an
 * opcode protocol: the opcode and its data go into AP_DATAOUT0.. (0x21..),
 * a write to AP_DATAOUT32 (0x41) terminates the command, the MCU answers in
 * AP_DATAIN0.. (0x51..).
 *
 * The switches are not set by the MCU itself. Samsung's MUIC driver sends
 * COMMAND_CONTROL1_WRITE (0x06) with COM_USB (D+ and D- to the AP) whenever
 * a USB host is attached, and its shutdown path resets the MCU
 * (max77705_reset_ic: register 0x80 = 0x0f), so a kernel entered from TWRP
 * finds the switches in their post-reset state and the host sees nothing on
 * D+/D- however well the SoC PHY is configured. This driver does the one
 * thing that is needed: it routes D+/D- to the AP, and repeats that whenever
 * VBUS reappears.
 *
 * crownlte hw4 adds, only with DT samsung,typec-roles, the USB-C role
 * handling (read-only role detection, the dwc3 role switch, the gated OTG
 * VBUS boost and the gated MCU interrupt), see the second half of the file.
 */
#include <linux/atomic.h>
#include <linux/cpufreq.h>
#include <linux/delay.h>
#include <linux/export.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/pm_qos.h>
#include <linux/pm_wakeup.h>
#include <linux/sched.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/soc/samsung/exynos9810-max77705-muic.h>
#include <linux/usb/role.h>
#include <linux/workqueue.h>
#include <soc/samsung/crownlte-max77705-pmic.h>
#include <soc/samsung/crownlte_loglimit.h>
#include <soc/samsung/exynos9810-sleep.h>
#include <soc/samsung/exynos9810-usb-host-hold.h>

#define REG_UIC_HW_REV		0x00
#define REG_UIC_FW_REV		0x01
#define REG_UIC_INT		0x02
#define REG_CC_INT		0x03
#define REG_PD_INT		0x04
#define REG_VDM_INT		0x05
#define REG_USBC_STATUS1	0x06
#define REG_USBC_STATUS2	0x07
#define REG_BC_STATUS		0x08
#define  BC_STATUS_VBUSDET		BIT(7)
#define  BC_STATUS_PRCHGTYP_MASK	(0x7 << 3)
#define  BC_STATUS_DCDTMO		BIT(2)	/* = E9810_BC_DCDTMO */
#define  BC_STATUS_CHGTYP_MASK		(0x3 << 0)
#define REG_CC_STATUS0		0x0a
#define REG_CC_STATUS1		0x0b
#define REG_PD_STATUS0		0x0c
#define REG_PD_STATUS1		0x0d
#define REG_UIC_INT_M		0x0e
#define REG_CC_INT_M		0x0f
#define REG_PD_INT_M		0x10
#define REG_VDM_INT_M		0x11
#define REG_AP_DATAOUT0		0x21	/* OPCODE_WRITE */
#define REG_AP_DATAOUT32	0x41	/* OPCODE_WRITE_END */
#define REG_AP_DATAIN0		0x51	/* OPCODE_READ */

#define OPCODE_BC_CTRL1_READ	0x01
#define OPCODE_BC_CTRL1_WRITE	0x02
#define OPCODE_CONTROL1_READ	0x05
#define OPCODE_CONTROL1_WRITE	0x06

/*
 * CONTROL1: NoBCComp[7] RCPS[6] COMP2SW(D+)[5:3] COMN1SW(D-)[2:0]
 * 001 = USB (AP), 011 = UART, 111 = open.
 */
#define COM_USB			0x09
#define COM_OPEN		0x3f

static int s9p_muic_path = COM_USB;
module_param_named(path, s9p_muic_path, int, 0644);
MODULE_PARM_DESC(path, "CONTROL1 switch value to apply (0x09 USB, 0x3f open, -1 none)");

static int s9p_muic_poll_ms = 2000;
static int muic_poll_ms_set(const char *val, const struct kernel_param *kp);
static const struct kernel_param_ops muic_poll_ms_ops = {
	.set = muic_poll_ms_set,
	.get = param_get_int,
};
module_param_cb(poll_ms, &muic_poll_ms_ops, &s9p_muic_poll_ms, 0644);

/*
 * Every I2C write this driver issues (the CONTROL1 opcode = one block write
 * to AP_DATAOUT0 plus one byte write to AP_DATAOUT32) is counted, so that the
 * read-only battery monitor can report all MAX77705 writes since boot.
 */
static atomic_t s9p_muic_writes = ATOMIC_INIT(0);

int exynos9810_max77705_muic_write_count(void)
{
	return atomic_read(&s9p_muic_writes);
}
EXPORT_SYMBOL_GPL(exynos9810_max77705_muic_write_count);

/*
 * int15: the shared CHG_CNFG lock (CNFG_00, CNFG_02); see
 * include/linux/soc/samsung/exynos9810-max77705-muic.h (the function names
 * keep "cnfg00" from a41ef37b3).
 */
static DEFINE_MUTEX(s9p_chg_cnfg00_lock);

void exynos9810_max77705_chg_cnfg00_lock(void)
{
	mutex_lock(&s9p_chg_cnfg00_lock);
}
EXPORT_SYMBOL_GPL(exynos9810_max77705_chg_cnfg00_lock);

void exynos9810_max77705_chg_cnfg00_unlock(void)
{
	mutex_unlock(&s9p_chg_cnfg00_lock);
}
EXPORT_SYMBOL_GPL(exynos9810_max77705_chg_cnfg00_unlock);

struct s9p_typec;

struct s9p_muic {
	struct i2c_client *client;
	struct s9p_typec *tc;	/* hw4, NULL without samsung,typec-roles */
	struct delayed_work work;	/* eff-2: deferrable poll */
	struct delayed_work backstop;	/* eff-2: normal-timer poll */
	/*
	 * int15 hook: the MCU command channel (AP_DATAOUT0..32 / AP_DATAIN0..).
	 * Held by muic_set_path() from the command write to its result read,
	 * and by the USB-C poll from its latch reads to the result-window read
	 * when a consumer is registered. A leaf lock (after poll_lock or the
	 * typec lock; nothing is taken inside it).
	 */
	struct mutex cmd_lock;
	struct mutex poll_lock;		/* the poll state below, both works */
	bool polls_stopped;		/* remove/shutdown: never re-armed */
	u8 edge_polls;			/* normal-timer polls left after a change */
	u8 set_tries;			/* CONTROL1 attempts for the owed apply */
	bool set_owed;			/* VBUS came back, CONTROL1 not applied */
	bool resume_check;		/* eff-2 r1: re-apply if VBUS is present after a sleep */
	u8 last_bc;
	bool applied;
	/*
	 * r10 (owner design, 4.9 dwc3-otg parity): the host-session hold,
	 * exynos9810-usb-host-hold.h, under s9p_host_lock. host_ws NULL with
	 * the trial switch samsung,trial-deep-on-usb-host or if registration
	 * failed.
	 */
	struct wakeup_source *host_ws;
	struct e9810_hold hold;
	bool host_poll_on;	/* poll_lock: what the machine was last told */
};

static int muic_read(struct s9p_muic *m, u8 reg)
{
	return i2c_smbus_read_byte_data(m->client, reg);
}

static void muic_log_status(struct s9p_muic *m, const char *when)
{
	u8 st[8];
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(st); i++) {
		ret = muic_read(m, REG_USBC_STATUS1 + i);
		st[i] = ret < 0 ? 0xee : ret;
	}
	dev_info(&m->client->dev,
		 "%s: usbc1=%02x usbc2=%02x bc=%02x(vbus=%d chgtyp=%d prchg=%d) cc0=%02x cc1=%02x pd0=%02x pd1=%02x int=%02x/%02x/%02x/%02x\n",
		 when, st[0], st[1], st[2], !!(st[2] & BC_STATUS_VBUSDET),
		 st[2] & BC_STATUS_CHGTYP_MASK,
		 (st[2] & BC_STATUS_PRCHGTYP_MASK) >> 3,
		 st[4], st[5], st[6], st[7],
		 muic_read(m, REG_UIC_INT), muic_read(m, REG_CC_INT),
		 muic_read(m, REG_PD_INT), muic_read(m, REG_VDM_INT));
}

/* max77705_i2c_opcode_write(): opcode + data, then the end marker */
static int muic_opcode_write(struct s9p_muic *m, u8 opcode, const u8 *data,
			     int len)
{
	u8 buf[33];
	int ret;

	if (len > 32)
		return -EMSGSIZE;
	buf[0] = opcode;
	if (len)
		memcpy(buf + 1, data, len);
	atomic_inc(&s9p_muic_writes);
	ret = i2c_smbus_write_i2c_block_data(m->client, REG_AP_DATAOUT0,
					     len + 1, buf);
	if (ret < 0)
		return ret;
	if (len < 32) {
		atomic_inc(&s9p_muic_writes);
		ret = i2c_smbus_write_byte_data(m->client, REG_AP_DATAOUT32, 0);
	}
	return ret < 0 ? ret : 0;
}

static int muic_opcode_result(struct s9p_muic *m, u8 *out, int len)
{
	return i2c_smbus_read_i2c_block_data(m->client, REG_AP_DATAIN0, len,
					     out);
}

/* eff-2 r1: every resume with a cable re-applies CONTROL1 (routine line) */
static struct crownlte_loglimit muic_apply_ll =
	CROWNLTE_LOGLIMIT_INIT("max77705 CONTROL1 applies", 32);

static int muic_set_path(struct s9p_muic *m, u8 val)
{
	u8 res[4] = {};
	int ret;

	mutex_lock(&m->cmd_lock);	/* int15: the command channel */
	ret = muic_opcode_write(m, OPCODE_CONTROL1_WRITE, &val, 1);
	if (ret) {
		mutex_unlock(&m->cmd_lock);
		dev_err(&m->client->dev, "CONTROL1 write failed: %d\n", ret);
		return ret;
	}
	msleep(20);
	muic_opcode_result(m, res, sizeof(res));
	mutex_unlock(&m->cmd_lock);
	if (crownlte_loglimit(&muic_apply_ll))
		dev_info(&m->client->dev,
			 "CONTROL1 <= %02x, MCU answered %02x %02x %02x %02x\n",
			 val, res[0], res[1], res[2], res[3]);
	m->applied = true;
	return 0;
}

/*
 * integration-13 (owner loglimit rule): the routine lines of a cable plug
 * (BC_STATUS change, USB-C attach/detach/role, PD events); failures, gated
 * writes and recoveries are never limited.
 */
static struct crownlte_loglimit muic_bc_ll =
	CROWNLTE_LOGLIMIT_INIT("max77705 BC_STATUS changes", 32);
static struct crownlte_loglimit tc_ll =
	CROWNLTE_LOGLIMIT_INIT("max77705 USB-C attach/role/PD lines", 64);
static struct crownlte_loglimit muic_host_ll =
	CROWNLTE_LOGLIMIT_INIT("max77705 USB host-session hold lines", 32);

/*
 * r10 (owner design, 4.9 dwc3-otg parity; exynos9810-usb-host-hold.h):
 * 4.9 holds "dwc3-otg" while its gadget is on (drivers/usb/dwc3/otg.c:369
 * take in dwc3_otg_start_gadget(on), :414 release), on from a USB host
 * attach to detach (usb_notifier.c:443-452, usb_typec_manager_notifier.c
 * cable_type_check()). Here the TAKE is driven by real host activity
 * (exynos9810_max77705_usb_host_activity(), from the gadget's control
 * requests) and the RELEASE by the gadget disconnect, the BC_STATUS poll
 * (no VBUS, a charger class, E9810_HOLD_FAIL_MAX failed reads in a row),
 * the poll turned off or stopped. s9p_host_lock (irq-safe) protects
 * m->hold and s9p_host_m (cleared first at remove).
 *
 * r11 (Sol R3-S15): every BC_STATUS read is tagged with the session
 * generation when it starts (muic_host_sample()); a result older than an
 * activity change is dropped and read again. A read the machine requests
 * (m->hold.kick: activity without a usable sample, the poll turned on, a
 * dropped result) runs at once, and every re-arm of the backstop keeps
 * it at zero delay while the request is open (muic_backstop_arm(), under
 * this lock like the activity's own kick).
 */
static DEFINE_SPINLOCK(s9p_host_lock);
static struct s9p_muic *s9p_host_m;

/* s9p_host_lock held; any context */
static void muic_host_apply(struct s9p_muic *m, int act, const char *why)
{
	if (act == E9810_HOLD_NONE)
		return;
	if (act == E9810_HOLD_TAKE)
		__pm_stay_awake(m->host_ws);
	else
		__pm_relax(m->host_ws);
	if (crownlte_loglimit(&muic_host_ll))
		printk_deferred(KERN_INFO "%s %s: USB host session (4.9 dwc3-otg hold): wakeup source max77705-usb-host %s: %s (BC_STATUS %02x%s)\n",
				dev_driver_string(&m->client->dev), dev_name(&m->client->dev),
				act == E9810_HOLD_TAKE ? "held" : "released", why, m->hold.bc,
				m->hold.bc_valid ? "" : ", not read");
}

void exynos9810_max77705_usb_host_activity(bool connected)
{
	struct s9p_muic *m;
	unsigned long flags;

	spin_lock_irqsave(&s9p_host_lock, flags);
	m = s9p_host_m;
	if (m) {
		int act = e9810_hold_activity(&m->hold, connected);

		muic_host_apply(m, act, connected ? "the host sent a control request" :
				"the gadget disconnected");
		/* activity without a usable sample: read BC_STATUS now */
		if (m->hold.kick)
			mod_delayed_work(system_wq, &m->backstop, 0);
	}
	spin_unlock_irqrestore(&s9p_host_lock, flags);
}
EXPORT_SYMBOL_GPL(exynos9810_max77705_usb_host_activity);

/* poll_lock held: a BC_STATUS read starts; its session generation */
static unsigned int muic_host_sample(struct s9p_muic *m)
{
	unsigned long flags;
	unsigned int gen;

	if (!m->host_ws)
		return 0;
	spin_lock_irqsave(&s9p_host_lock, flags);
	gen = e9810_hold_sample(&m->hold);
	spin_unlock_irqrestore(&s9p_host_lock, flags);
	return gen;
}

/* poll_lock held: the result of the read started at @gen (< 0 failed) */
static void muic_host_poll(struct s9p_muic *m, unsigned int gen, int bc)
{
	unsigned long flags;
	int act;

	if (!m->host_ws)
		return;
	spin_lock_irqsave(&s9p_host_lock, flags);
	act = e9810_hold_poll(&m->hold, gen, bc);
	muic_host_apply(m, act, bc < 0 ? "BC_STATUS unreadable 5 times in a row" :
			!(bc & BC_STATUS_VBUSDET) ? "VBUS gone" :
			e9810_hold_charger((u8)bc) ? "a charger (DCP or a Samsung/Apple signature)" :
			e9810_hold_dcd_open((u8)bc) && m->hold.dcd_host ?
			"host session: setups on a DCD-timeout port (4.9 TIMEOUT_OPEN, enumerated)" :
			e9810_hold_dcd_open((u8)bc) ?
			"no data contact without setups (SDP with DCD timeout, 4.9 TIMEOUT_OPEN)" :
			"host session confirmed by BC_STATUS");
	spin_unlock_irqrestore(&s9p_host_lock, flags);
}

/* poll_lock held: (re)arm the backstop; a requested read keeps delay 0 */
static void muic_backstop_arm(struct s9p_muic *m, unsigned long delay)
{
	unsigned long flags;

	spin_lock_irqsave(&s9p_host_lock, flags);
	if (m->hold.kick)
		delay = 0;
	mod_delayed_work(system_wq, &m->backstop, delay);
	spin_unlock_irqrestore(&s9p_host_lock, flags);
}

/* poll_lock held: the poll turned on or off */
static void muic_host_poll_on(struct s9p_muic *m, bool on)
{
	unsigned long flags;
	int act;

	if (!m->host_ws || m->host_poll_on == on)
		return;
	m->host_poll_on = on;
	spin_lock_irqsave(&s9p_host_lock, flags);
	act = e9810_hold_poll_on(&m->hold, on);
	muic_host_apply(m, act, "the BC_STATUS poll is off (poll_ms 0 or stopped)");
	spin_unlock_irqrestore(&s9p_host_lock, flags);
}

/*
 * eff-2: the path-switch poll (4.9 re-applied CONTROL1 from the MUIC
 * interrupt; here that interrupt is gated, G-USBC-IRQ, and this poll is the
 * only way a VBUS return is seen; it must never depend on the USB-C part).
 *
 * eff-1 made it a whole-second normal timer: 0.5 wakeups/s of an idle CPU,
 * cable or not. Now:
 *  - steady state: a DEFERRABLE poll every poll_ms (2 s), which runs at the
 *    next tick of a busy CPU and never wakes an idle one, plus a NORMAL
 *    backstop poll MUIC_BACKSTOP_MS (5 s) out that every poll pushes back.
 *    While the CPU runs (screen on, or the 4 s per-CPU lockup-detector
 *    work) the deferrable poll keeps the backstop from firing; on a fully
 *    idle CPU the backstop bounds the wait: 0.2 wakeups/s at most.
 *  - a BC_STATUS change, or a CONTROL1 apply that is still owed: normal
 *    timer at poll_ms for MUIC_EDGE_POLLS polls (no deferral while a VBUS
 *    change is being settled).
 * So a VBUS return is seen within poll_ms (+ <= 1 s rounding) while the
 * system runs and within MUIC_BACKSTOP_MS (+ <= 1 s) when it is idle; the
 * switch is re-applied in the same poll (eff-1 consumed the edge even when
 * the write failed). A failed apply stays owed while VBUS is present:
 * MUIC_SET_TRIES attempts at poll_ms, then a backoff doubling from 2 *
 * poll_ms to MUIC_SET_BACKOFF_MAX_MS (r1, Sol R1-S2: never given up while
 * VBUS is present; VBUS going away cancels it).
 * In s2idle (eff-2: timekeeping suspended) and deep no poll runs. A resume
 * polls at once and, if VBUS is present then, owes an apply (r1, Sol
 * R1-S1): an unplug and replug entirely inside the sleep can leave
 * BC_STATUS at its old value while the MCU dropped CONTROL1.
 */
#define MUIC_BACKSTOP_MS	5000
#define MUIC_EDGE_POLLS		3
#define MUIC_SET_TRIES		5
#define MUIC_SET_BACKOFF_MAX_MS	60000

/*
 * poll_lock held: the delay to the next poll while an apply is owed. r2 (Sol
 * R2-S1): a pending resume check (its BC_STATUS read failed) polls at
 * poll_ms, not at a backoff left over from before the sleep; once resolved
 * with VBUS present it restarts the fast retries anyway.
 */
static int muic_owed_ms(struct s9p_muic *m, int ms)
{
	unsigned int shift;
	u64 d, cap = max(ms, MUIC_SET_BACKOFF_MAX_MS);

	if (!m->set_owed || m->set_tries < MUIC_SET_TRIES || m->resume_check)
		return ms;
	shift = min_t(unsigned int, m->set_tries - MUIC_SET_TRIES + 1, 16);
	d = min_t(u64, (u64)ms << shift, cap);
	return (int)d;
}

static unsigned long muic_delay(int ms)
{
	unsigned long d = msecs_to_jiffies(ms);

	return ms >= MSEC_PER_SEC ? round_jiffies_relative(d) : d;
}

/* poll_lock held */
static void muic_poll_arm_locked(struct s9p_muic *m)
{
	/* poll_ms is writable at runtime: one read decides */
	int ms = READ_ONCE(s9p_muic_poll_ms);

	lockdep_assert_held(&m->poll_lock);
	if (m->polls_stopped || ms <= 0) {
		/* r10 (Sol R2-S11): no stale hold; r11: before the cancel */
		muic_host_poll_on(m, false);
		cancel_delayed_work(&m->work);
		cancel_delayed_work(&m->backstop);
		return;
	}
	muic_host_poll_on(m, true);	/* r11: requests a read at once */
	if (m->edge_polls || m->set_owed || m->resume_check) {
		cancel_delayed_work(&m->work);
		muic_backstop_arm(m, muic_delay(muic_owed_ms(m, ms)));
		return;
	}
	mod_delayed_work(system_wq, &m->work, muic_delay(ms));
	muic_backstop_arm(m, muic_delay(max(ms, MUIC_BACKSTOP_MS)));
}

static void muic_poll_run(struct s9p_muic *m)
{
	int path = READ_ONCE(s9p_muic_path);
	unsigned int gen;
	int bc;

	mutex_lock(&m->poll_lock);
	if (m->polls_stopped) {
		mutex_unlock(&m->poll_lock);
		return;
	}
	gen = muic_host_sample(m);	/* r11 (Sol R3-S15): before the read */
	bc = muic_read(m, REG_BC_STATUS);
	muic_host_poll(m, gen, bc);	/* r10: release (or a deferred take) */
	if (bc >= 0 && (u8)bc != m->last_bc) {
		if (crownlte_loglimit(&muic_bc_ll))
			dev_info(&m->client->dev, "BC_STATUS %02x -> %02x\n",
				 m->last_bc, bc);
		/* VBUS came back: the MCU may have dropped the switch setting */
		if ((bc & BC_STATUS_VBUSDET) && !(m->last_bc & BC_STATUS_VBUSDET)) {
			m->set_owed = true;
			m->set_tries = 0;
		} else if (!(bc & BC_STATUS_VBUSDET)) {
			m->set_owed = false;	/* VBUS gone: nothing to apply */
		}
		m->last_bc = bc;
		m->edge_polls = MUIC_EDGE_POLLS;
	}
	/* r1 (Sol R1-S1): after a sleep, VBUS present = apply owed */
	if (m->resume_check && bc >= 0) {
		m->resume_check = false;
		if (bc & BC_STATUS_VBUSDET) {
			m->set_owed = true;
			m->set_tries = 0;
			m->edge_polls = MUIC_EDGE_POLLS;
		}
	}
	if (m->set_owed && path >= 0) {
		if (!muic_set_path(m, path)) {
			if (m->set_tries >= MUIC_SET_TRIES)
				dev_info(&m->client->dev, "CONTROL1 applied after %u failed attempts\n",
					 m->set_tries);
			m->set_owed = false;
			m->set_tries = 0;
		} else {
			if (m->set_tries < U8_MAX)
				m->set_tries++;
			/* r1 (Sol R1-S2): kept owed, slower, while VBUS is present */
			if (m->set_tries == MUIC_SET_TRIES)
				dev_err(&m->client->dev, "CONTROL1 not applied after %u attempts: retrying with backoff up to %u s while VBUS is present\n",
					m->set_tries, MUIC_SET_BACKOFF_MAX_MS / 1000);
		}
	} else if (path < 0) {
		m->set_owed = false;
	}
	if (m->edge_polls)
		m->edge_polls--;
	muic_poll_arm_locked(m);
	mutex_unlock(&m->poll_lock);
}

static void muic_poll(struct work_struct *work)
{
	muic_poll_run(container_of(work, struct s9p_muic, work.work));
}

static void muic_poll_backstop(struct work_struct *work)
{
	muic_poll_run(container_of(work, struct s9p_muic, backstop.work));
}

/*
 * remove/shutdown, first step (r11, Sol R3-S20): the hold off and no poll
 * re-armed from now on (a running poll returns or stops at its re-arm).
 */
static void muic_poll_halt(struct s9p_muic *m)
{
	mutex_lock(&m->poll_lock);
	m->polls_stopped = true;
	muic_host_poll_on(m, false);	/* releases the host-session hold */
	mutex_unlock(&m->poll_lock);
}

/* remove/shutdown, after muic_poll_halt(): no poll after this returns */
static void muic_poll_cancel(struct s9p_muic *m)
{
	cancel_delayed_work_sync(&m->work);
	cancel_delayed_work_sync(&m->backstop);
}

/*
 * The bound instance, for the sleep arbiter's reads
 * (exynos9810_max77705_bc_status(), exynos9810_max77705_otg_host()).
 * sleep-1 Sol R1-S5: the lookup and the whole read run under
 * s9p_muic_global_lock, and remove clears the pointer under it first, so a
 * read never outlives the instance.
 *
 * integration-13, one instance, one lock order: s9p_muic_global_lock ->
 * s9p_typec.lock. The USB-C poll, its interrupt thread and the teardown
 * take only the typec lock and never this one; the arbiter takes this one
 * and, for the host-role read, the typec lock inside it.
 */
static DEFINE_MUTEX(s9p_muic_global_lock);
static struct s9p_muic *s9p_muic_global;
/*
 * r11 (Sol R3-S20): the instance whose poll the poll_ms setter re-arms,
 * published under s9p_muic_global_lock in the same critical section as
 * the probe's first arm (so a write is either seen by that arm or finds
 * the instance), cleared under it first at remove and shutdown.
 */
static struct s9p_muic *s9p_muic_poll_m;

/*
 * r10 (Sol R2-S11): poll_ms written at run time re-arms the poll of the
 * bound instance at once (0 stops it and releases the host hold; a positive
 * value starts it again, and with it the hold's reads).
 */
static int muic_poll_ms_set(const char *val, const struct kernel_param *kp)
{
	struct s9p_muic *m;
	int ret = param_set_int(val, kp);

	if (ret)
		return ret;
	mutex_lock(&s9p_muic_global_lock);
	m = s9p_muic_poll_m;
	if (m) {
		mutex_lock(&m->poll_lock);
		muic_poll_arm_locked(m);
		if (!m->polls_stopped && READ_ONCE(s9p_muic_poll_ms) > 0)
			mod_delayed_work(system_wq, &m->backstop, 0);
		mutex_unlock(&m->poll_lock);
	}
	mutex_unlock(&s9p_muic_global_lock);
	return 0;
}

/*
 * s3: G-OTG as decided at probe, for the battery monitor's closed-gate
 * warning (include/linux/soc/samsung/exynos9810-max77705-muic.h): 1 armed
 * (the USB-C part owns the boost), 0 closed (no samsung,g-otg-armed, no
 * USB-C part, or its setup failed: the plain path switch never boosts),
 * -EAGAIN not decided (before the probe decided, after remove). Set once
 * per bind, read lock-free.
 */
static int s9p_otg_gate = -EAGAIN;

int exynos9810_max77705_otg_gate_state(void)
{
	return READ_ONCE(s9p_otg_gate);
}
EXPORT_SYMBOL_GPL(exynos9810_max77705_otg_gate_state);

/*
 * crownlte sleep-1 (include/soc/samsung/exynos9810-sleep.h): a fresh read of
 * BC_STATUS for the sleep arbiter. Read only; process context (I2C).
 */
int exynos9810_max77705_bc_status(void)
{
	struct s9p_muic *m;
	int ret = -ENODEV;

	mutex_lock(&s9p_muic_global_lock);
	m = s9p_muic_global;
	if (m)
		ret = muic_read(m, REG_BC_STATUS);
	mutex_unlock(&s9p_muic_global_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(exynos9810_max77705_bc_status);

/*
 * ---------------------------------------------------------------------------
 * crownlte hw4: USB-C roles, OTG VBUS and the MCU interrupt
 * (Documentation/crownlte/hardware-4.md). Only with DT samsung,typec-roles on
 * this node; without it the driver is exactly the path switch above.
 *
 * Role detection reads the MCU status (4.9 drivers/ccic/max77705_cc.c and
 * max77705_pd.c), nothing is written to the MCU for it:
 *   CC_STATUS0 (0x0a) CCStat[2:0]: 0 no connection, 1 SINK (we sink, Rd),
 *     2 SOURCE (we source, Rp); 3..7 (audio/debug accessory, error,
 *     disabled, RFU) are not a USB attach.
 *   PD_STATUS1 (0x0d) bit 7 DataRole: 0 UFP, 1 DFP.
 *   PD_STATUS0 (0x0c) PDMsg, read when PD_INT (0x04) PDMsgI is latched: the
 *     source power transitions of 4.9 max77705_pd.c:440-553.
 *   UIC/CC/PD/VDM_INT (0x02..0x05) are clear-on-read latches; read every
 *     poll (after the status registers: race-free order) so a detach and
 *     re-attach between two polls (CCStatI with an unchanged CCStat) is seen,
 *     and so the interrupt line is released when G-USBC-IRQ is open.
 *     int15: once this part exists the poll is their only reader
 *     (muic_log_status() reads them only in probe, before tc_probe()); a
 *     consumer gets them through the hook, never by reading them.
 *
 * State rules (the host model in the hw4 doc checks them):
 *  - dwc3 host only while attached with DataRole DFP and host not given up
 *    for this connection; device otherwise. The requested role is confirmed
 *    through usb_role_switch_get_role() (dwc3 reports USB_ROLE_NONE when a
 *    transition failed and it has no role; host init failure falls back to
 *    device in dwc3 itself); host is given up after 3 unconfirmed attempts,
 *    device is re-requested until it is confirmed.
 *  - VBUS only as source, without a hold and without a protection latch.
 *  - Protection latches (overcurrent, lost boost, fault), PD holds and a
 *    given-up host are cleared only by a successfully read CCStat 0 "no
 *    connection" (tc_disconnect()): not by the other non-USB CC states
 *    (accessory, error, disabled, RFU: device mode and VBUS off, state kept),
 *    not by a PR_Swap, not by a change-and-back seen through CCStatI, not by
 *    a communication loss or its recovery.
 *  - PD holds end only at that disconnect, at their deadline (timed: in any
 *    state, also unreadable or unattached) or at a source edge (edge hold: CC
 *    SINK -> SOURCE, or PR_Swap to source).
 *  - Three unreadable polls in a row: communication fallback = device mode
 *    and VBUS off, retried every poll; latches, holds and the last CC state
 *    kept, and the recovery compares against that state (no edge if
 *    unchanged).
 *  - Every poll reconciles what is still pending: the role request, a
 *    failed boost off, the charger field restore.
 */

#define CCSTAT_MASK		0x07
#define CCSTAT_NONE		0
#define CCSTAT_SINK		1
#define CCSTAT_SOURCE		2
#define CCINT_CCSTATI		BIT(0)
#define PDINT_PDMSGI		BIT(7)
#define PDINT_DATAROLEI		BIT(5)
/*
 * int15 hook: UIC_INT bit 7 APCmdResI, the AP command result (4.9
 * include/linux/ccic/max77705.h:104 BIT_APCmdResI; mfd/max77705-irq.c:83
 * MAX77705_USBC_IRQ_APC_INT mask 1 << 7 in UIC_INT_M). The result window
 * 4.9 reads: max77705_i2c_opcode_read() (ccic/max77705_usbc.c:1534-1548)
 * reads length + OPCODE_SIZE bytes from OPCODE_READ 0x51 (max77705.h:
 * 466-472, at most OPCODE_MAX_LENGTH = 32 + 1) with
 * i2c_smbus_read_i2c_block_data() (mfd/max77705.c:100-107), which clamps
 * to I2C_SMBUS_BLOCK_MAX 32 (i2c-core-smbus.c): 0x51..0x70.
 */
#define UICINT_APCMDRESI	EXYNOS9810_MAX77705_UIC_APCMDRESI
#define TC_HOOK_QLEN		8
#define PD1_DATAROLE_DFP	BIT(7)
/*
 * int15: CC_STATUS1 (0x0b) bit 1 ConnStat, 1 = WATER, 0 = DRY: 4.9
 * max77705_cc.c:817-820 (probe) and :334-366 (VCONNSC interrupt) read
 * REG_CC_STATUS1 & BIT_ConnStat (include/linux/ccic/max77705.h:166,450-451).
 */
#define CC1_CONNSTAT_WATER	BIT(1)
/* enum max77705_pdmsg (4.9 include/linux/ccic/max77705.h:387-413) */
#define PDMSG_SRC_RESP_TIMEOUT	0x06	/* Source_PD_SenderResponseTimer_Timeout */
#define PDMSG_HARDRESET_RX	0x16	/* HARDRESET_RECEIVED */
#define PDMSG_VBUS_OFF		0x18	/* Get_Vbus_turn_off */
#define PDMSG_HARDRESET_TX	0x19	/* HARDRESET_SENT */
#define PDMSG_SRCTOSWAP		0x1a
#define PDMSG_SWAPTOSNK		0x1b
#define PDMSG_SWAPTOSRC		0x1d
#define BC_CHGTYP_DCP		3

#define TC_POLL_IDLE_MS		500	/* unattached or sink: deferrable */
#define TC_POLL_RETRY_MS	500	/* something pending: normal timer */
#define TC_POLL_SRC_MS		100	/* source: PD events, overcurrent */
#define TC_POLL_IRQ_IDLE_MS	2000	/* with the interrupt: backup only */
#define TC_FAIL_MAX		3	/* unreadable MCU polls -> fallback */
#define TC_MON_FAIL_MAX		3	/* unreadable charger monitor -> off */
#define TC_ROLE_SETTLE_MS	2000	/* dwc3 mode work incl. 100 ms reset */
#define TC_ROLE_HOST_TRIES	3
#define TC_HARDRESET_MS		760	/* 4.9 vbus_hard_reset_work */
#define TC_RESP_TIMEOUT_MS	800	/* 4.9 SenderResponseTimer case */
#define TC_STOP_TRIES		3
#define TC_SELFTEST_WAIT_MS	10000	/* int15: the 0x66 owner may probe late */
/*
 * s4 (owner policy on Sol R3-S9): the retries that keep the boost protection
 * (the unresolved first CNFG_00 check, a found boost that does not switch
 * off, our own boost whose off is not confirmed) back off: the first retry
 * after TC_BO_BASE_MS, doubling per failure, capped at TC_BO_MAX_MS; reset
 * on success. A summary line at most every TC_BO_LOG_MS.
 */
#define TC_BO_BASE_MS		500
#define TC_BO_MAX_MS		60000
#define TC_BO_LOG_MS		60000

/*
 * MAX77705 charger (I2C 0x69), 4.9 include/linux/mfd/max77705-private.h and
 * drivers/battery_v2/include/charger/max77705_charger.h.
 */
#define CHG_ADDR		0x69
#define CHG_DTLS_00		0xb3
#define  DTLS00_CHGIN(x)	(((x) >> 5) & 0x3)	/* MAX77705_CHGIN_DTLS 0x60 */
#define  DTLS00_WCIN(x)		(((x) >> 3) & 0x3)	/* MAX77705_WCIN_DTLS 0x18 */
#define  DTLS_INPUT_VALID	0x3
#define CHG_DTLS_02		0xb5
#define  DTLS02_BYP_OVC		BIT(0)	/* BYP_DTLS bit 0: bypass overcurrent */
#define CHG_CNFG_00		0xb7
#define  CNFG00_OTG_CTRL	0x0a	/* CHG_CNFG_00_OTG_CTRL = OTG[1] | BOOST[3] */
#define CHG_CNFG_02		0xb9
#define  CNFG02_OTG_ILIM_MASK	0xc0	/* CHG_CNFG_02_OTG_ILIM_MASK */
#define  CNFG02_OTG_ILIM_900	0x40	/* MAX77705_OTG_ILIM_900 << 6 */
#define CHG_CNFG_06		0xbd
#define  CNFG06_CHGPROT_MASK	0x0c	/* 0b11 = unlocked */
#define CHG_CNFG_08		0xbf
#define  CNFG08_FSW_MASK	0x03	/* CHG_CNFG_08_REG_FSW_MASK */
#define  CNFG08_FSW_3MHZ	0x00	/* MAX77705_CHG_FSW_3MHz */
#define CHG_CNFG_12		0xc3
#define  CNFG12_DISKIP		0x01	/* MAX77705_DISABLE_SKIP << 0 */

/* MAX77705 top level (I2C 0x66), for G-USBC-IRQ only */
#define TOP_ADDR		0x66
#define TOP_PMICREV		0x01
#define TOP_INTSRC		0x22
#define TOP_INTSRC_MASK		0x23
#define  INTSRC_CHG_TOP_FG	0x07
#define  INTSRC_USBC		0x08

#define XFER_TRIES		3

enum tc_hold {
	TC_HOLD_NONE,
	TC_HOLD_TIMED,		/* hard reset / response timeout: back at hold_until */
	TC_HOLD_EDGE,		/* Get_Vbus_turn_off: back at the next source edge */
};

struct s9p_typec {
	struct s9p_muic *m;
	struct device *dev;
	struct i2c_adapter *adap;
	struct mutex lock;
	struct delayed_work work;	/* normal timer */
	struct delayed_work idle;	/* deferrable */
	bool stopping;

	/* port, as last read successfully */
	bool attached;
	int cc;
	bool pr_src;
	bool dfp;
	int fails;
	bool comm_lost;			/* communication fallback active */

	/* protection latches: cleared only by an observed "no connection" */
	bool ovc, lost, fault;
	int mon_fails;			/* charger reads failed in a row */

	/* source power transitions */
	enum tc_hold hold;
	unsigned long hold_until;
	bool refused_logged, qos_logged;

	/* dwc3 role switch */
	struct usb_role_switch *sw;
	bool sw_logged;
	enum usb_role role_req;
	unsigned long role_req_t;
	unsigned int role_tries;
	bool host_failed;		/* given up for this connection */

	/* VBUS boost, gate G-OTG */
	bool otg_armed;
	bool vbus_on;
	u8 sv_ilim, sv_fsw, sv_skip;	/* snapshot, kept until restored */
	bool wr_ilim, wr_fsw, wr_skip;	/* field may differ from its snapshot */
	struct wakeup_source *ws;
	bool ws_held;
	u32 cpu, cpu_max_khz;
	struct freq_qos_request qos;
	bool qos_on;
	unsigned long otg_on_count, ovc_count;
	/*
	 * int15: water (CC_STATUS1 ConnStat), read only with G-OTG open while
	 * we are source: no boost while wet; not a latch (back when dry).
	 */
	bool water;
	/* int15: system sleep entered (.prepare to .complete): no boost on */
	bool sleeping;
	unsigned long hw4_writes;	/* MAX77705 writes of this part (self-test) */

	/* int15 trial self-test, DT samsung,otg-selftest (never in the daily DTB) */
	bool st_pending;
	bool st_failed;			/* s1 (R1-S4): FAIL: no boost, no interrupt this boot */
	/*
	 * s2 (Sol R2-S6), G-OTG open only: a VBUS boost this driver did not
	 * switch on (OTG|BOOST found set in CNFG_00 while vbus_on is false:
	 * left on at boot, by a previous kernel, or any lost bookkeeping). It
	 * is cleared like our own boost (only OTG|BOOST, under the shared
	 * CHG_CNFG lock, read back); until confirmed off it holds the wakeup
	 * source, refuses system sleep, keeps the poll at the retry period and
	 * blocks a new session; teardown tries too. stray_check: CNFG_00 not
	 * read yet for it (the first poll; retried while unreadable).
	 */
	bool stray, stray_check;
	/*
	 * s4: the backoff of the boost-protection retries (bo_*), the time the
	 * unresolved state began, the last summary line; given_up: teardown
	 * left the boost state unresolved; xu_quiet: no per-attempt
	 * tc_xupdate() lines after the first failure (the summary reports).
	 */
	unsigned int bo_fails;
	unsigned long bo_next, bo_since, bo_logged;
	bool bo_given_up, xu_quiet;
	unsigned long st_deadline;

	/* MCU interrupt, gate G-USBC-IRQ */
	bool irq_armed;
	/*
	 * int13-fix B1: 0x66 belongs to the PMIC block driver when its DT
	 * node exists (top_owned): the top-level reads and the INTSRC_MASK
	 * update go through it; an interrupt setup that found the owner not
	 * probed yet is retried by the poll (irq_pending).
	 */
	bool top_owned, irq_pending;
	int irq;
	bool irq_req, irq_wake;
	bool irq_on;			/* serving the port (not storm-disabled) */
	u8 sv_intsrc_mask, sv_cc_int_m, sv_pd_int_m;
	bool pend_intsrc, pend_ccm, pend_pdm;	/* mask may differ from saved */
	unsigned long storm_start;
	unsigned int storm_n;

	/*
	 * int15 hook (include/linux/soc/samsung/exynos9810-max77705-muic.h):
	 * the event this poll collects (under the lock), the queue it is
	 * dispatched from (after the unlock), and the consumer's optional
	 * UIC_INT_M APCmdResI unmask (saved before its first write).
	 */
	struct exynos9810_max77705_usbc_event hk_ev;
	unsigned long hk_gen;		/* s1: the registration it is collected for */
	bool hk_have, hk_pd_read;
	spinlock_t hk_qlock;
	struct tc_hk_qe {
		struct exynos9810_max77705_usbc_event ev;
		unsigned long gen;
	} hk_q[TC_HOOK_QLEN];
	unsigned int hk_qhead, hk_qn, hk_dropped;
	/* s1: events discarded at dispatch (registration changed), diagnostics */
	unsigned long hk_stale, hk_stale_cmd, hk_stale_pd;
	u8 sv_uic_int_m;
	bool pend_uicm, uicm_on;
};

static const char *const tc_role_name[] = {
	[USB_ROLE_NONE] = "none", [USB_ROLE_HOST] = "host",
	[USB_ROLE_DEVICE] = "device",
};

static int tc_xread(struct s9p_typec *t, u16 addr, u8 reg)
{
	union i2c_smbus_data d;
	int i, ret = -EIO;

	for (i = 0; i < XFER_TRIES; i++) {
		ret = i2c_smbus_xfer(t->adap, addr, 0, I2C_SMBUS_READ, reg,
				     I2C_SMBUS_BYTE_DATA, &d);
		if (!ret)
			return d.byte;
	}
	return ret;
}

/*
 * The only MAX77705 write path of the hw4 code: one register, the masked
 * field only, the register re-read right before and read back after (the
 * field must read as written, else -EIO). Callers checked their gate.
 */
static int __tc_xupdate(struct s9p_typec *t, u16 addr, u8 reg, u8 mask,
			u8 val, const char *gate)
{
	union i2c_smbus_data d;
	int i, old, rb, ret = -EIO;

	old = tc_xread(t, addr, reg);
	if (old < 0)
		return old;
	d.byte = (old & ~mask) | (val & mask);
	if (d.byte == old)
		return 0;
	for (i = 0; i < XFER_TRIES; i++) {
		atomic_inc(&s9p_muic_writes);
		t->hw4_writes++;
		ret = i2c_smbus_xfer(t->adap, addr, 0, I2C_SMBUS_WRITE, reg,
				     I2C_SMBUS_BYTE_DATA, &d);
		if (!ret)
			break;
	}
	if (ret) {
		if (!t->xu_quiet)	/* s4: the backoff summary reports retries */
			dev_err(t->dev, "%s: write %02x:%02x <= %02x failed: %d\n",
			gate, addr, reg, d.byte, ret);
		return ret;
	}
	rb = tc_xread(t, addr, reg);
	if (rb < 0 || (rb & mask) != (val & mask)) {
		if (!t->xu_quiet)
			dev_err(t->dev, "%s: %02x:%02x read back %02x, wanted %02x/%02x\n",
			gate, addr, reg, rb < 0 ? 0xee : rb, val & mask, mask);
		return rb < 0 ? rb : -EIO;
	}
	dev_info(t->dev, "%s: %02x:%02x %02x -> %02x\n", gate, addr, reg, old,
		 rb);
	return 0;
}

/*
 * int15: the shared CHG_CNFG lock (CNFG_00, CNFG_02). Charger CNFG_00 is
 * also read-modify-written by the battery monitor (G-CHG-RESTART, CHG bit
 * 0), and CNFG_02 by the charger side (chg-49: CHG_CC bits 5:0; this driver
 * owns OTG_ILIM bits 7:6 only), each through its own I2C transfers under its
 * own lock; the I2C adapter lock only serialises single transfers. Every
 * CNFG_00 and CNFG_02 RMW of this driver (read, write, read-back) runs under
 * the shared leaf lock exynos9810_max77705_chg_cnfg00_lock(), and the byte
 * written is computed from the read made under it (the field only, never a
 * cached byte), so neither side can write back a stale copy of the other's
 * bits. The other charger fields this driver writes (CNFG_08 FSW 1:0,
 * CNFG_12 DISKIP 0) are not shared and are written the same way, field only.
 * Lock order: t->lock -> the shared CHG_CNFG lock -> the I2C adapter.
 */
static bool tc_chg_shared(u16 addr, u8 reg)
{
	return addr == CHG_ADDR && (reg == CHG_CNFG_00 || reg == CHG_CNFG_02);
}

static int tc_xupdate(struct s9p_typec *t, u16 addr, u8 reg, u8 mask, u8 val,
		      const char *gate)
{
	int ret;

	if (!tc_chg_shared(addr, reg))
		return __tc_xupdate(t, addr, reg, mask, val, gate);
	exynos9810_max77705_chg_cnfg00_lock();
	ret = __tc_xupdate(t, addr, reg, mask, val, gate);
	exynos9810_max77705_chg_cnfg00_unlock();
	return ret;
}

/*
 * int13-fix B1: the MAX77705 top level (0x66). Through its owner when the
 * DT has one (-EPROBE_DEFER until it probed), else raw as hw-4 did.
 */
static int tc_top_read(struct s9p_typec *t, u8 reg)
{
	u8 v;
	int ret;

	if (!t->top_owned)
		return tc_xread(t, TOP_ADDR, reg);
	ret = crownlte_max77705_pmic_read(reg, &v);
	return ret ? ret : v;
}

/* the INTSRC_MASK writes of G-USBC-IRQ (setup and the exact restore) */
static int tc_top_update(struct s9p_typec *t, u8 reg, u8 mask, u8 val)
{
	u8 before = 0, after = 0;
	int ret;

	if (!t->top_owned)
		return tc_xupdate(t, TOP_ADDR, reg, mask, val, "G-USBC-IRQ");
	if (reg != TOP_INTSRC_MASK)
		return -EPERM;
	ret = crownlte_max77705_pmic_usbc_irq_mask(mask, val, &before, &after);
	if (before != after) {
		atomic_inc(&s9p_muic_writes);	/* the MAX77705 write count */
		t->hw4_writes++;
	}
	if (ret)
		dev_err(t->dev, "G-USBC-IRQ: %02x:%02x via the 0x66 owner: %02x -> %02x, wanted %02x/%02x: %d\n",
			TOP_ADDR, reg, before, after, val & mask, mask, ret);
	else if (before != after)
		dev_info(t->dev, "G-USBC-IRQ: %02x:%02x %02x -> %02x (via the 0x66 owner)\n",
			 TOP_ADDR, reg, before, after);
	return ret;
}

/* ---- VBUS boost (4.9 max77705_set_otg()), gate G-OTG ---- */

/*
 * The wakeup source is held while the boost is on (its overcurrent and
 * lost-boost watch is a poll on a freezable workqueue, and the charger
 * interrupt is not used) and while a timed VBUS return is pending.
 */
/*
 * s3 (Sol R3-S9): the stray-boost obligation, G-OTG open only. A boost
 * found on (stray) and a boost not yet ruled out (stray_check: CNFG_00 not
 * read successfully since probe) are treated alike: unknown counts as on.
 * Until resolved: no new session, the wakeup source held, system sleep
 * refused, VBUS for the sleep arbiter; teardown tries once more.
 */
static bool tc_stray_owed(struct s9p_typec *t)
{
	return t->stray || t->stray_check;
}

/* s4: the delay after bo_fails failures: 500 ms, 1 s, 2 s, ... 60 s */
static unsigned int tc_bo_delay(struct s9p_typec *t)
{
	unsigned int shift = min_t(unsigned int, t->bo_fails ? t->bo_fails - 1 : 0, 16);

	return min_t(unsigned long, (unsigned long)TC_BO_BASE_MS << shift, TC_BO_MAX_MS);
}

/* s4: a boost-protection retry may run now (teardown never waits) */
static bool tc_bo_due(struct s9p_typec *t)
{
	return t->stopping || !t->bo_fails || time_after_eq(jiffies, t->bo_next);
}

/* s4: one more failed attempt: next delay, and the summary at most once a minute */
static void tc_bo_fail(struct s9p_typec *t, const char *what)
{
	if (!t->bo_fails++)
		t->bo_since = jiffies;
	t->bo_next = jiffies + msecs_to_jiffies(tc_bo_delay(t));
	if (t->bo_fails == 1 ||
	    time_after_eq(jiffies, t->bo_logged + msecs_to_jiffies(TC_BO_LOG_MS))) {
		t->bo_logged = jiffies;
		dev_err(t->dev, "VBUS boost state unresolved: %s: %u failed attempts in %u s, next in %u ms; wakeup source held, system sleep refused, deep vetoed\n",
			what, t->bo_fails, jiffies_to_msecs(jiffies - t->bo_since) / 1000,
			tc_bo_delay(t));
	}
}

/* s4: the boost state is resolved (confirmed off, or no boost) */
static void tc_bo_ok(struct s9p_typec *t)
{
	if (t->bo_fails)
		dev_info(t->dev, "VBUS boost state resolved after %u failed attempts in %u s\n",
			 t->bo_fails, jiffies_to_msecs(jiffies - t->bo_since) / 1000);
	t->bo_fails = 0;
	t->xu_quiet = false;
}

static void tc_ws_update(struct s9p_typec *t)
{
	bool want = t->vbus_on || t->hold == TC_HOLD_TIMED || tc_stray_owed(t);	/* s2, s3 */

	if (want == t->ws_held)
		return;
	if (want)
		__pm_stay_awake(t->ws);
	else
		__pm_relax(t->ws);
	t->ws_held = want;
}

/* 4.9 OTG_LIMIT step OTG_ON: big cluster cap; the boost waits for it */
static int tc_otg_qos(struct s9p_typec *t, bool on)
{
	struct cpufreq_policy *pol;
	int ret;

	if (!on) {
		if (t->qos_on)
			freq_qos_remove_request(&t->qos);
		t->qos_on = false;
		return 0;
	}
	if (!t->cpu_max_khz || t->qos_on)
		return 0;
	pol = cpufreq_cpu_get(t->cpu);
	if (!pol)
		return -ENODEV;
	ret = freq_qos_add_request(&pol->constraints, &t->qos, FREQ_QOS_MAX,
				   t->cpu_max_khz);
	cpufreq_cpu_put(pol);
	if (ret < 0)
		return ret;
	t->qos_on = true;
	return 0;
}

static bool tc_otg_fields_pending(struct s9p_typec *t)
{
	return t->wr_ilim || t->wr_fsw || t->wr_skip;
}

/* each field back to its snapshot; a field stays pending until it is */
static int tc_otg_restore_fields(struct s9p_typec *t)
{
	int ret = 0, r;

	if (t->wr_fsw) {
		r = tc_xupdate(t, CHG_ADDR, CHG_CNFG_08, CNFG08_FSW_MASK,
			       t->sv_fsw, "G-OTG");
		if (!r)
			t->wr_fsw = false;
		ret = ret ?: r;
	}
	if (t->wr_skip) {
		r = tc_xupdate(t, CHG_ADDR, CHG_CNFG_12, CNFG12_DISKIP,
			       t->sv_skip, "G-OTG");
		if (!r)
			t->wr_skip = false;
		ret = ret ?: r;
	}
	if (t->wr_ilim) {
		r = tc_xupdate(t, CHG_ADDR, CHG_CNFG_02, CNFG02_OTG_ILIM_MASK,
			       t->sv_ilim, "G-OTG");
		if (!r)
			t->wr_ilim = false;
		ret = ret ?: r;
	}
	return ret;
}

/*
 * Boost off and fields restored; lock held. Returns 0 only when the boost
 * is off and no field is pending; what failed stays pending and is retried
 * by the next poll (or the bounded teardown).
 */
static int tc_otg_off(struct s9p_typec *t, const char *why)
{
	int ret;

	if (t->vbus_on) {
		/* s4: after a failure the next attempt waits for the backoff */
		if (!tc_bo_due(t))
			return -EAGAIN;
		t->xu_quiet = t->bo_fails > 0;
		ret = tc_xupdate(t, CHG_ADDR, CHG_CNFG_00, CNFG00_OTG_CTRL, 0,
				 "G-OTG");
		if (ret) {
			if (!t->bo_fails)
				dev_err(t->dev, "VBUS off (%s): CNFG_00 write failed: %d, retrying\n",
					why, ret);
			tc_bo_fail(t, "our boost, off not confirmed");
			return ret;
		}
		msleep(50);	/* 4.9: 50 ms after the boost off */
		t->vbus_on = false;
		tc_bo_ok(t);
		dev_info(t->dev, "VBUS off (%s)\n", why);
	}
	tc_ws_update(t);
	ret = tc_otg_restore_fields(t);
	if (ret)
		dev_err(t->dev, "charger field restore pending (%d): retrying\n", ret);
	/*
	 * int15: the cap last, as 4.9 max77705_set_otg() (charger.c:951-962:
	 * FSW and skip mode back, then max77705_set_otg_limit(DEFAULT)); it
	 * does not wait for a failed restore (4.9 does not check either).
	 */
	tc_otg_qos(t, false);
	return ret;
}

/*
 * s2 (Sol R2-S6), G-OTG open, t->lock held, every poll while owed: look
 * once for a boost this driver did not switch on, and switch such a boost
 * off: OTG|BOOST only, under the shared CHG_CNFG lock, read back
 * (tc_xupdate()), then the 50 ms of 4.9's off path. Returns 0 when nothing
 * is owed any more.
 */
static int tc_otg_stray_off(struct s9p_typec *t, const char *why)
{
	int c00, ret;

	if (t->vbus_on || !tc_bo_due(t))	/* s4: backed off after a failure */
		return t->vbus_on ? 0 : -EAGAIN;
	if (t->stray_check) {
		c00 = tc_xread(t, CHG_ADDR, CHG_CNFG_00);
		if (c00 < 0) {
			tc_bo_fail(t, "state unknown, CNFG_00 unreadable");
			return c00;
		}
		t->stray_check = false;
		if (c00 & CNFG00_OTG_CTRL) {
			t->stray = true;
			dev_err(t->dev, "VBUS boost found on (CNFG_00 %02x) without a session of this driver: switching it off\n",
				c00);
		}
	}
	if (!t->stray) {
		tc_bo_ok(t);			/* s4: read, no boost */
		return 0;
	}
	t->xu_quiet = t->bo_fails > 0;
	ret = tc_xupdate(t, CHG_ADDR, CHG_CNFG_00, CNFG00_OTG_CTRL, 0, "G-OTG");
	if (ret) {
		tc_bo_fail(t, "found on, not switched off");
		return ret;
	}
	msleep(50);	/* 4.9: 50 ms after the boost off */
	t->stray = false;
	tc_bo_ok(t);
	tc_ws_update(t);
	dev_info(t->dev, "VBUS boost found on: switched off (%s)\n", why);
	return 0;
}

/*
 * The snapshot keeps the field only (@mask): the restore writes that field
 * back through tc_xupdate(), from a read made under the shared CHG_CNFG lock,
 * and never the other bits of the byte (s1b: CNFG_02 5:0 belong to the charger
 * side). So this read decides no write and needs no lock.
 */
static int tc_otg_save(struct s9p_typec *t, u8 reg, u8 mask, u8 *sv)
{
	int v = tc_xread(t, CHG_ADDR, reg);

	if (v < 0)
		return v;
	*sv = v & mask;
	return 0;
}

/* a charger read failed: bounded, then the fault latch (until detach) */
static void tc_otg_read_failed(struct s9p_typec *t, int err, const char *what)
{
	if (++t->mon_fails < TC_MON_FAIL_MAX)
		return;
	t->fault = true;
	dev_err(t->dev, "charger unreadable (%s: %d, %d times): VBUS off, latched until detach\n",
		what, err, t->mon_fails);
	tc_otg_off(t, "charger unreadable");
}

static int tc_otg_on(struct s9p_typec *t)
{
	int c06, d00, bc, ret;

	if (!t->otg_armed) {
		if (!t->refused_logged) {
			t->refused_logged = true;
			if (crownlte_loglimit(&tc_ll))
				dev_info(t->dev, "VBUS needed (we are source): gate G-OTG closed, not switched on; only a self-powered device or a powered hub works\n");
		}
		return -EPERM;
	}
	/*
	 * int15: no new session while a system sleep is being entered
	 * (.prepare to .complete: the interrupt thread still polls) or
	 * before the trial self-test has run; retried by the next poll.
	 */
	if (t->sleeping || t->st_pending)
		return -EAGAIN;
	/* s2: a boost found on is switched off first (tc_otg_stray_off()); s3: or ruled out */
	if (tc_stray_owed(t))
		return -EAGAIN;
	/* s1 (R1-S4): the trial self-test failed: no boost for this boot */
	if (t->st_failed) {
		if (!t->refused_logged) {
			t->refused_logged = true;
			dev_err(t->dev, "VBUS needed (we are source): refused, the int15 self-test failed this boot\n");
		}
		return -EPERM;
	}
	/* the previous session's snapshot is the baseline until restored */
	if (tc_otg_fields_pending(t) && tc_otg_restore_fields(t))
		return -EAGAIN;

	/* 4.9 check_charger_unlock_state() would unlock CNFG_06: refused instead */
	c06 = tc_xread(t, CHG_ADDR, CHG_CNFG_06);
	d00 = tc_xread(t, CHG_ADDR, CHG_DTLS_00);
	bc = muic_read(t->m, REG_BC_STATUS);
	if (c06 < 0 || d00 < 0 || bc < 0) {
		tc_otg_read_failed(t, c06 < 0 ? c06 : d00 < 0 ? d00 : bc, "checks");
		return -EIO;
	}
	if ((c06 & CNFG06_CHGPROT_MASK) != CNFG06_CHGPROT_MASK) {
		dev_err(t->dev, "VBUS refused: charger registers locked (CNFG_06 %02x)\n", c06);
		goto latch;
	}
	if (DTLS00_CHGIN(d00) == DTLS_INPUT_VALID) {
		dev_err(t->dev, "VBUS refused: external VBUS present (DTLS_00 %02x)\n", d00);
		goto latch;
	}
	if (DTLS00_WCIN(d00) == DTLS_INPUT_VALID) {
		dev_err(t->dev, "VBUS refused: wireless input present (DTLS_00 %02x; 4.9 first lowers the pad to 5 V)\n", d00);
		goto latch;
	}
	if ((bc & BC_STATUS_CHGTYP_MASK) == BC_CHGTYP_DCP) {
		dev_err(t->dev, "VBUS refused: a dedicated charger signature on a sink port (4.9 USB killer guard)\n");
		goto latch;
	}

	ret = tc_otg_qos(t, true);
	if (ret) {
		if (!t->qos_logged) {
			t->qos_logged = true;
			dev_err(t->dev, "VBUS deferred: cpu%u cap %u kHz not installed (%d), retrying\n",
				t->cpu, t->cpu_max_khz, ret);
		}
		return -EAGAIN;
	}
	t->qos_logged = false;

	ret = tc_otg_save(t, CHG_CNFG_02, CNFG02_OTG_ILIM_MASK, &t->sv_ilim);
	if (!ret)
		ret = tc_otg_save(t, CHG_CNFG_08, CNFG08_FSW_MASK, &t->sv_fsw);
	if (!ret)
		ret = tc_otg_save(t, CHG_CNFG_12, CNFG12_DISKIP, &t->sv_skip);
	if (ret) {
		tc_otg_qos(t, false);
		tc_otg_read_failed(t, ret, "snapshot");
		return ret;
	}

	t->wr_ilim = true;
	ret = tc_xupdate(t, CHG_ADDR, CHG_CNFG_02, CNFG02_OTG_ILIM_MASK,
			 CNFG02_OTG_ILIM_900, "G-OTG");
	if (!ret) {
		t->wr_fsw = true;
		ret = tc_xupdate(t, CHG_ADDR, CHG_CNFG_08, CNFG08_FSW_MASK,
				 CNFG08_FSW_3MHZ, "G-OTG");
	}
	if (!ret) {
		t->wr_skip = true;
		ret = tc_xupdate(t, CHG_ADDR, CHG_CNFG_12, CNFG12_DISKIP,
				 CNFG12_DISKIP, "G-OTG");
	}
	if (!ret) {
		t->vbus_on = true;	/* from here the off path clears CNFG_00 */
		tc_ws_update(t);
		ret = tc_xupdate(t, CHG_ADDR, CHG_CNFG_00, CNFG00_OTG_CTRL,
				 CNFG00_OTG_CTRL, "G-OTG");
	}
	if (ret) {
		dev_err(t->dev, "VBUS on failed (%d): undoing, latched until detach\n", ret);
		t->fault = true;
		tc_otg_off(t, "on failed");
		return ret;
	}
	t->mon_fails = 0;
	t->otg_on_count++;
	dev_info(t->dev, "VBUS on (boost, OTG_ILIM 900 mA, FSW 3 MHz, skip off)\n");
	return 0;

latch:
	t->fault = true;	/* no retry until detach */
	return -EPERM;
}

/* while the boost is on: 4.9 BYP_I overcurrent (polled) and a lost boost */
static void tc_otg_monitor(struct s9p_typec *t)
{
	int d02, c00;

	d02 = tc_xread(t, CHG_ADDR, CHG_DTLS_02);
	c00 = tc_xread(t, CHG_ADDR, CHG_CNFG_00);
	if (d02 < 0 || c00 < 0) {
		tc_otg_read_failed(t, d02 < 0 ? d02 : c00, "monitor");
		return;
	}
	t->mon_fails = 0;
	if (d02 & DTLS02_BYP_OVC) {
		t->ovc = true;
		t->ovc_count++;
		dev_err(t->dev, "VBUS overcurrent (DTLS_02 %02x): boost off, latched until detach\n", d02);
		tc_otg_off(t, "overcurrent");
		return;
	}
	if ((c00 & CNFG00_OTG_CTRL) != CNFG00_OTG_CTRL) {
		t->lost = true;
		dev_err(t->dev, "VBUS boost found off (CNFG_00 %02x): latched until detach\n", c00);
		tc_otg_off(t, "lost");
	}
}

/*
 * int15, G-OTG open, only while VBUS is wanted (we are source, no hold, no
 * latch): 4.9's water state, CC_STATUS1 ConnStat (max77705_cc.c:817-820,
 * :334-366). On WATER 4.9 blocks the host role at attach
 * (max77705_notify_dr_status(), :196-200), forces D+/D- open
 * (max77705-muic.c:1815-1822) and reports a detach to the battery
 * (sec_battery.c:5355-5366); it has no explicit boost refusal. Here no
 * boost is switched on, and a running one is switched off, while the MCU
 * reports WATER: not a latch, VBUS comes back once it reports DRY.
 * Returns true to block VBUS. An unreadable CC_STATUS1 blocks a new
 * session only (a running one is left to the MCU fallback and the charger
 * watch).
 */
static bool tc_water_block(struct s9p_typec *t)
{
	int cc1 = muic_read(t->m, REG_CC_STATUS1);
	bool wet;

	if (cc1 < 0)
		return !t->vbus_on;
	wet = !!(cc1 & CC1_CONNSTAT_WATER);
	if (wet != t->water && crownlte_loglimit(&tc_ll)) {
		if (wet)
			dev_err(t->dev, "water at the USB-C port (CC_STATUS1 %02x): no VBUS until dry\n",
				cc1);
		else
			dev_info(t->dev, "USB-C port dry (CC_STATUS1 %02x)\n", cc1);
	}
	t->water = wet;
	return wet;
}

/* ---- dwc3 role ---- */

/*
 * Request @want and confirm it. Returns true once dwc3 reports @want.
 * usb_role_switch_set_role() only queues the dwc3 mode work, so the result
 * is read back after TC_ROLE_SETTLE_MS: dwc3 reports the role it reached
 * (host init failure falls back to device, a failed init reports none).
 */
static bool tc_role_reconcile(struct s9p_typec *t, enum usb_role want)
{
	enum usb_role actual;
	int ret;

	if (!t->sw) {
		struct usb_role_switch *sw = usb_role_switch_get(t->dev);

		if (IS_ERR_OR_NULL(sw)) {
			if (!t->sw_logged) {
				t->sw_logged = true;
				dev_warn(t->dev, "dwc3 role switch %s: role %s pending\n",
					 sw ? "not registered yet" : "not described",
					 tc_role_name[want]);
			}
			/* dwc3 boots in device mode on its own */
			return want == USB_ROLE_DEVICE;
		}
		t->sw = sw;
		t->sw_logged = false;
	}
	actual = usb_role_switch_get_role(t->sw);
	if (want != t->role_req) {
		ret = usb_role_switch_set_role(t->sw, want);
		if (ret) {
			dev_err_ratelimited(t->dev, "dwc3 role %s request failed: %d (retrying)\n",
					    tc_role_name[want], ret);
			return false;
		}
		if (crownlte_loglimit(&tc_ll))
			dev_info(t->dev, "dwc3 role %s requested (was %s)\n",
				 tc_role_name[want], tc_role_name[actual]);
		t->role_req = want;
		t->role_req_t = jiffies;
		t->role_tries = 0;
		return false;
	}
	if (actual == want) {
		t->role_tries = 0;
		return true;
	}
	if (time_before(jiffies, t->role_req_t + msecs_to_jiffies(TC_ROLE_SETTLE_MS)))
		return false;	/* the dwc3 mode work may still be running */

	t->role_tries++;
	dev_err_ratelimited(t->dev, "dwc3 role %s not reached (dwc3 reports %s), attempt %u\n",
			    tc_role_name[want], tc_role_name[actual], t->role_tries);
	if (want == USB_ROLE_HOST && t->role_tries >= TC_ROLE_HOST_TRIES) {
		t->host_failed = true;
		dev_err(t->dev, "host mode given up for this connection: device mode\n");
		want = USB_ROLE_DEVICE;
		t->role_tries = 0;
	}
	ret = usb_role_switch_set_role(t->sw, want);
	t->role_req = ret ? USB_ROLE_NONE : want;	/* NONE: request again */
	t->role_req_t = jiffies;
	return false;
}

/* device mode, VBUS off, fields restored; every disconnected poll retries */
static void tc_safe_state(struct s9p_typec *t, const char *why)
{
	tc_role_reconcile(t, USB_ROLE_DEVICE);	/* 4.9: host off first */
	if (t->vbus_on || tc_otg_fields_pending(t))
		tc_otg_off(t, why);
}

/*
 * Not attached (for the role and VBUS) without an observed disconnect: the
 * last USB CC state (t->cc, t->pr_src), the PD holds, a given-up host and the
 * protection latches are kept, so a return to SOURCE is not a source edge.
 */
static void tc_port_forget(struct s9p_typec *t)
{
	t->attached = false;
	t->dfp = false;
	t->refused_logged = false;
}

/* CCStat 0 "no connection", read successfully: the only full reset */
static void tc_disconnect(struct s9p_typec *t)
{
	if (t->ovc || t->lost || t->fault)
		dev_info(t->dev, "protection latches cleared by the disconnect\n");
	if (t->hold != TC_HOLD_NONE)
		dev_info(t->dev, "PD hold cancelled by the disconnect\n");
	tc_port_forget(t);
	t->cc = CCSTAT_NONE;
	t->pr_src = false;
	t->hold = TC_HOLD_NONE;
	t->host_failed = false;
	t->ovc = t->lost = t->fault = false;
	t->mon_fails = 0;
}

/*
 * ---- int15 hook: one consumer of the MCU events ----
 * (include/linux/soc/samsung/exynos9810-max77705-muic.h). Without a consumer
 * none of this touches the bus: no read, no write, no log line, no poll.
 *
 * Locks: s9p_hook_lock guards the consumer pointer and serialises the
 * dispatch; the callback runs with it held and no other lock. A register or
 * unregister from inside the callback (s9p_hook_task == current) does not
 * take it again. The poll never takes s9p_hook_lock while it holds the typec
 * lock (collect under t->lock, queue under the hk_qlock spinlock, dispatch
 * after the unlock), so a callback can never wait for the poll that waits for
 * it. The UIC_INT_M change a consumer asks for is applied by the poll, which
 * register/unregister kick.
 *
 * s1 (Sol R1-S3): every register and every unregister advances the
 * registration generation s9p_hook_gen (odd = a consumer is registered),
 * written under s9p_hook_lock (or by the dispatching task). The poll reads
 * it once, before its latch reads, and stamps the event with it; the
 * dispatch hands an event only to the registration it was collected for
 * and discards it otherwise (a consumer that unregistered, or was replaced,
 * between collection and dispatch, also inside a callback with events
 * queued behind it). One read gives both "registered" and "which one".
 */
static DEFINE_MUTEX(s9p_hook_lock);
static const struct exynos9810_max77705_usbc_consumer *s9p_hook;
static struct task_struct *s9p_hook_task;	/* the task inside the callback */
static unsigned long s9p_hook_gen;		/* odd: registered (READ_ONCE) */
static bool s9p_hook_cmd_irq;			/* hint for the poll (READ_ONCE) */

/* register/unregister: let the poll apply the UIC_INT_M request now */
static void tc_hook_kick(void)
{
	struct s9p_muic *m;

	mutex_lock(&s9p_muic_global_lock);
	m = s9p_muic_global;
	if (m && m->tc)
		mod_delayed_work(system_freezable_power_efficient_wq,
				 &m->tc->work, 0);
	mutex_unlock(&s9p_muic_global_lock);
}

int exynos9810_max77705_usbc_register(const struct exynos9810_max77705_usbc_consumer *c)
{
	bool inside = READ_ONCE(s9p_hook_task) == current;
	int ret = 0;

	if (!c || !c->event)
		return -EINVAL;
	if (!inside)
		mutex_lock(&s9p_hook_lock);
	if (s9p_hook) {
		ret = -EBUSY;
	} else {
		s9p_hook = c;
		WRITE_ONCE(s9p_hook_cmd_irq, c->cmd_irq);
		WRITE_ONCE(s9p_hook_gen, s9p_hook_gen + 1);	/* odd */
	}
	if (!inside)
		mutex_unlock(&s9p_hook_lock);
	if (!ret)
		tc_hook_kick();
	return ret;
}
EXPORT_SYMBOL_GPL(exynos9810_max77705_usbc_register);

void exynos9810_max77705_usbc_unregister(const struct exynos9810_max77705_usbc_consumer *c)
{
	bool inside = READ_ONCE(s9p_hook_task) == current;
	bool was = false;

	if (!inside)
		mutex_lock(&s9p_hook_lock);	/* waits for a running callback */
	if (c && s9p_hook == c) {
		s9p_hook = NULL;
		WRITE_ONCE(s9p_hook_cmd_irq, false);
		WRITE_ONCE(s9p_hook_gen, s9p_hook_gen + 1);	/* even */
		was = true;
	}
	if (!inside)
		mutex_unlock(&s9p_hook_lock);
	if (was)
		tc_hook_kick();
}
EXPORT_SYMBOL_GPL(exynos9810_max77705_usbc_unregister);

/*
 * t->lock held, a consumer registered, right after the four latch reads
 * (the command lock still held): start this poll's event; the result window
 * when APCmdResI is latched.
 */
static void tc_hook_collect(struct s9p_typec *t, int uic, int cc, int pd,
			    int vdm)
{
	struct exynos9810_max77705_usbc_event *ev = &t->hk_ev;
	int v[4] = { uic, cc, pd, vdm }, i, ret;

	t->hk_have = false;
	t->hk_pd_read = false;
	memset(ev, 0, sizeof(*ev));
	ev->pd_msg = -1;
	for (i = 0; i < 4; i++)
		if (v[i] < 0)
			ev->failed |= BIT(i);
	ev->uic_int = uic < 0 ? 0 : uic;
	ev->cc_int = cc < 0 ? 0 : cc;
	ev->pd_int = pd < 0 ? 0 : pd;
	ev->vdm_int = vdm < 0 ? 0 : vdm;
	if (!(ev->uic_int | ev->cc_int | ev->pd_int | ev->vdm_int))
		return;
	t->hk_have = true;
	if (ev->uic_int & UICINT_APCMDRESI) {
		ret = muic_opcode_result(t->m, ev->cmd_result,
					 sizeof(ev->cmd_result));
		ev->cmd_len = ret == 0 ? -EIO : ret;
	}
}

/* t->lock held: the PD message (if the poll did not read it), then queue */
static void tc_hook_finish(struct s9p_typec *t)
{
	struct exynos9810_max77705_usbc_event *ev = &t->hk_ev;
	unsigned int tail;
	int msg;

	t->hk_have = false;
	if ((ev->pd_int & PDINT_PDMSGI) && !t->hk_pd_read) {
		msg = muic_read(t->m, REG_PD_STATUS0);
		if (msg < 0)
			ev->failed |= BIT(4);
		else
			ev->pd_msg = msg;
	}
	spin_lock(&t->hk_qlock);
	if (t->hk_qn == TC_HOOK_QLEN) {		/* drop the oldest */
		t->hk_qhead = (t->hk_qhead + 1) % TC_HOOK_QLEN;
		t->hk_qn--;
		t->hk_dropped++;
	}
	ev->dropped = t->hk_dropped;
	t->hk_dropped = 0;
	tail = (t->hk_qhead + t->hk_qn) % TC_HOOK_QLEN;
	t->hk_q[tail].ev = *ev;
	t->hk_q[tail].gen = t->hk_gen;
	t->hk_qn++;
	spin_unlock(&t->hk_qlock);
}

/* no lock held: hand the queued events to the consumer, in order */
static void tc_hook_dispatch(struct s9p_typec *t)
{
	struct tc_hk_qe qe;
	const struct exynos9810_max77705_usbc_consumer *c;
	bool got;

	mutex_lock(&s9p_hook_lock);
	s9p_hook_task = current;
	for (;;) {
		spin_lock(&t->hk_qlock);
		got = t->hk_qn > 0;
		if (got) {
			qe = t->hk_q[t->hk_qhead];
			t->hk_qhead = (t->hk_qhead + 1) % TC_HOOK_QLEN;
			t->hk_qn--;
		}
		spin_unlock(&t->hk_qlock);
		if (!got)
			break;
		/* re-read: the callback may unregister or hand over */
		c = s9p_hook;
		if (c && qe.gen == s9p_hook_gen) {
			c->event(&qe.ev, c->data);
		} else {
			/* s1 (R1-S3): collected for an earlier registration */
			t->hk_stale++;
			if (qe.ev.uic_int & UICINT_APCMDRESI)
				t->hk_stale_cmd++;
			if (qe.ev.pd_int & PDINT_PDMSGI)
				t->hk_stale_pd++;
		}
	}
	s9p_hook_task = NULL;
	mutex_unlock(&s9p_hook_lock);
}

/*
 * t->lock held, every poll: the consumer's UIC_INT_M APCmdResI request
 * (G-USBC-IRQ armed and serving only), with the discipline of the other
 * masks: saved before the first write, read back, pending until restored.
 * No consumer and nothing pending: no access at all.
 */
static void tc_hook_mask(struct s9p_typec *t)
{
	u16 a = t->m->client->addr;
	/* s1: never after a self-test FAIL (irq_on is false then anyway) */
	bool want = READ_ONCE(s9p_hook_cmd_irq) && t->irq_armed && t->irq_on &&
		    !t->st_failed &&
		    !t->stopping;
	int v;

	if (want && !t->uicm_on) {
		if (!t->pend_uicm) {
			v = tc_xread(t, a, REG_UIC_INT_M);
			if (v < 0)
				return;
			t->sv_uic_int_m = v;
			t->pend_uicm = true;
		}
		if (!tc_xupdate(t, a, REG_UIC_INT_M, UICINT_APCMDRESI, 0,
				"G-USBC-IRQ"))
			t->uicm_on = true;
	} else if (!want && t->pend_uicm) {
		if (!tc_xupdate(t, a, REG_UIC_INT_M, 0xff, t->sv_uic_int_m,
				"G-USBC-IRQ"))
			t->pend_uicm = t->uicm_on = false;
	}
}

static void tc_pd_message(struct s9p_typec *t)
{
	int msg = muic_read(t->m, REG_PD_STATUS0);

	if (t->hk_have) {		/* int15 hook: the same read, reported */
		t->hk_pd_read = true;
		if (msg < 0)
			t->hk_ev.failed |= BIT(4);
		else
			t->hk_ev.pd_msg = msg;
	}
	switch (msg) {
	case PDMSG_SRCTOSWAP:
	case PDMSG_SWAPTOSNK:
		if (crownlte_loglimit(&tc_ll))
			dev_info(t->dev, "PR_Swap %02x: now sink\n", msg);
		t->pr_src = false;
		/* holds kept: a swap to sink is not a source edge */
		break;
	case PDMSG_SWAPTOSRC:
		if (crownlte_loglimit(&tc_ll))
			dev_info(t->dev, "PR_Swap %02x: now source\n", msg);
		t->pr_src = true;		/* a source edge: holds end, latches kept */
		t->hold = TC_HOLD_NONE;
		break;
	case PDMSG_HARDRESET_RX:
	case PDMSG_HARDRESET_TX:
	case PDMSG_SRC_RESP_TIMEOUT:
		/* 4.9: only as source: VBUS off, back by vbus_hard_reset_work */
		if (!t->pr_src)
			break;
		t->hold = TC_HOLD_TIMED;
		t->hold_until = jiffies + msecs_to_jiffies(msg == PDMSG_SRC_RESP_TIMEOUT ?
							   TC_RESP_TIMEOUT_MS : TC_HARDRESET_MS);
		if (crownlte_loglimit(&tc_ll))
			dev_info(t->dev, "PD %02x as source: VBUS off for %u ms\n", msg,
				 msg == PDMSG_SRC_RESP_TIMEOUT ? TC_RESP_TIMEOUT_MS :
				 TC_HARDRESET_MS);
		break;
	case PDMSG_VBUS_OFF:
		/* 4.9 Get_Vbus_turn_off: off until the next source edge */
		t->hold = TC_HOLD_EDGE;
		if (crownlte_loglimit(&tc_ll))
			dev_info(t->dev, "PD Get_Vbus_turn_off: VBUS off until the next source edge\n");
		break;
	default:
		break;
	}
}

static unsigned int tc_poll_locked(struct s9p_typec *t)
{
	int cc0, pd1, uic, ccint, pdint, vdm, cc;
	bool now, want_vbus, role_ok, was_sink, wet;
	/* int15: a consumer is registered (odd), s1: and which registration */
	unsigned long gen = READ_ONCE(s9p_hook_gen);
	bool hook = gen & 1;

	/* a timed hold ends at its deadline in every state */
	if (t->hold == TC_HOLD_TIMED && time_after_eq(jiffies, t->hold_until)) {
		t->hold = TC_HOLD_NONE;
		if (crownlte_loglimit(&tc_ll))
			dev_info(t->dev, "VBUS hold over\n");
	}

	/*
	 * status first, then the latches: see the header. int15 hook: with a
	 * consumer, the command lock from the latch reads to the result
	 * window, so the window belongs to the command whose APCmdResI was
	 * read (the path switch cannot start another one in between).
	 */
	if (hook)
		mutex_lock(&t->m->cmd_lock);
	cc0 = muic_read(t->m, REG_CC_STATUS0);
	pd1 = muic_read(t->m, REG_PD_STATUS1);
	uic = muic_read(t->m, REG_UIC_INT);
	ccint = muic_read(t->m, REG_CC_INT);
	pdint = muic_read(t->m, REG_PD_INT);
	vdm = muic_read(t->m, REG_VDM_INT);
	t->hk_have = false;
	if (hook) {
		t->hk_gen = gen;
		tc_hook_collect(t, uic, ccint, pdint, vdm);
		mutex_unlock(&t->m->cmd_lock);
	}

	if (cc0 < 0 || pd1 < 0 || ccint < 0 || pdint < 0) {
		if (++t->fails >= TC_FAIL_MAX && !t->comm_lost) {
			t->comm_lost = true;
			dev_err(t->dev, "MCU status unreadable (%d polls): device mode, VBUS off; protection latches kept\n",
				t->fails);
		}
		if (t->comm_lost)
			tc_safe_state(t, "MCU unreadable");
		else if (t->vbus_on)
			tc_otg_monitor(t);	/* the charger watch does not wait for the MCU */
		goto next;
	}
	t->fails = 0;
	if (t->comm_lost) {
		/*
		 * Compared with the state before the loss: an unchanged CC
		 * state is no edge; latches and holds kept.
		 */
		t->comm_lost = false;
		dev_info(t->dev, "MCU status readable again\n");
	}

	cc = cc0 & CCSTAT_MASK;
	now = cc == CCSTAT_SINK || cc == CCSTAT_SOURCE;
	if (!now) {
		if (cc == CCSTAT_NONE) {
			if (t->attached && crownlte_loglimit(&tc_ll))
				dev_info(t->dev, "detach (CC_STATUS0 %02x)\n", cc0);
			tc_disconnect(t);
			tc_safe_state(t, "detach");
		} else {
			/* accessory, error, disabled, RFU: no USB, no reset */
			if (t->attached && crownlte_loglimit(&tc_ll))
				dev_info(t->dev, "CC_STATUS0 %02x is not a USB attach: device mode, VBUS off; latches and holds kept\n",
					 cc0);
			tc_port_forget(t);
			tc_safe_state(t, "not a USB attach");
		}
		goto next;
	}
	if (t->attached && (ccint & CCINT_CCSTATI) && cc == t->cc) {
		/* a change and back between two polls: start over, latches kept */
		if (crownlte_loglimit(&tc_ll))
			dev_info(t->dev, "CC changed and back between polls: re-attach\n");
		tc_port_forget(t);
		tc_safe_state(t, "re-attach");
	}
	if (!t->attached || cc != t->cc) {
		was_sink = t->cc == CCSTAT_SINK;	/* last USB state */
		t->pr_src = cc == CCSTAT_SOURCE;
		if (t->pr_src && was_sink && t->hold == TC_HOLD_EDGE) {
			t->hold = TC_HOLD_NONE;		/* a source edge */
			if (crownlte_loglimit(&tc_ll))
				dev_info(t->dev, "source edge: Get_Vbus_turn_off hold over\n");
		}
		if (crownlte_loglimit(&tc_ll))
			dev_info(t->dev, "%s: we are %s (CC_STATUS0 %02x), data role %s\n",
				 t->attached ? "power role change" : "attach",
				 t->pr_src ? "source" : "sink", cc0,
				 pd1 & PD1_DATAROLE_DFP ? "DFP" : "UFP");
		t->cc = cc;
		t->attached = true;
	}
	if (pdint & PDINT_PDMSGI)
		tc_pd_message(t);

	/* VBUS first (4.9: the cc interrupt before the data-role one) */
	want_vbus = t->pr_src && t->hold == TC_HOLD_NONE &&
		    !t->ovc && !t->lost && !t->fault;
	/* int15: G-OTG open only (closed: no read, as before) */
	wet = want_vbus && t->otg_armed && tc_water_block(t);
	if (wet)
		want_vbus = false;
	if (want_vbus && !t->vbus_on)
		tc_otg_on(t);
	else if (!want_vbus && (t->vbus_on || tc_otg_fields_pending(t)))
		tc_otg_off(t, !t->pr_src ? "now sink" :
			   t->hold != TC_HOLD_NONE ? "PD hold" :
			   wet ? "water" : "latched");
	if (t->vbus_on)
		tc_otg_monitor(t);

	t->dfp = !!(pd1 & PD1_DATAROLE_DFP);
	if (!t->dfp)
		t->host_failed = false;
next:
	tc_ws_update(t);	/* also after a detach or a fallback that ended a hold */
	role_ok = tc_role_reconcile(t, !t->comm_lost && t->attached && t->dfp &&
				    !t->host_failed ? USB_ROLE_HOST : USB_ROLE_DEVICE);
	/* a timed hold is ended on time in every state (wakeup source held) */
	if (t->hold == TC_HOLD_TIMED)
		return time_before(jiffies, t->hold_until) ?
		       clamp_t(unsigned int,
			       jiffies_to_msecs(t->hold_until - jiffies),
			       10, TC_POLL_SRC_MS) : 10;
	if (t->vbus_on || (t->attached && t->pr_src && !t->comm_lost))
		return TC_POLL_SRC_MS;
	if (t->fails || t->comm_lost || !role_ok || tc_otg_fields_pending(t) ||
	    t->stray || t->stray_check)	/* s2 */
		return TC_POLL_RETRY_MS;
	return 0;	/* idle: deferrable */
}

/*
 * int13: the phone is the USB host or about to be (dwc3 host requested,
 * attached as DFP with host not given up) or sources VBUS; t->lock held.
 * r1 (Sol R1-S1): published after every poll and at teardown in
 * s9p_otg_host_cache (-ENODEV: no USB-C part), lock-free for syscore.
 */
static int s9p_otg_host_cache = -ENODEV;

static int tc_irq_setup(struct s9p_typec *t);
static bool tc_selftest(struct s9p_typec *t);
static void tc_selftest_failed(struct s9p_typec *t);
static int tc_irq_restore_masks(struct s9p_typec *t);

static int tc_host_state(struct s9p_typec *t)
{
	return t->vbus_on || tc_stray_owed(t) || t->role_req == USB_ROLE_HOST ||	/* s2, s3 */
	       (!t->comm_lost && t->attached && t->dfp && !t->host_failed);
}

static void tc_poll(struct s9p_typec *t)
{
	unsigned int ms;
	bool queued;

	mutex_lock(&t->lock);
	if (t->stopping) {
		mutex_unlock(&t->lock);
		return;
	}
	/* int13-fix B1: the interrupt setup waited for the 0x66 owner */
	if (t->irq_pending) {
		int r = tc_irq_setup(t);

		if (r != -EPROBE_DEFER) {
			t->irq_pending = false;
			if (r)
				dev_err(t->dev, "G-USBC-IRQ: setup after the 0x66 owner failed: %d: polling\n", r);
		}
	}
	/*
	 * int15 trial self-test: once, before the port is looked at; it waits
	 * (bounded) for an interrupt setup that waits for the 0x66 owner. The
	 * port is polled meanwhile; only the boost waits for it.
	 */
	if (t->st_pending &&
	    (!t->irq_pending || time_after_eq(jiffies, t->st_deadline))) {
		if (!tc_selftest(t))
			tc_selftest_failed(t);
		t->st_pending = false;
	}
	/* s1 (R1-S4): after a FAIL the interrupt masks go back, retried every poll */
	if (t->st_failed &&
	    (t->pend_intsrc || t->pend_ccm || t->pend_pdm || t->pend_uicm))
		tc_irq_restore_masks(t);
	/* s2 (R2-S6): G-OTG open: a boost found on is switched off (also after a FAIL) */
	if (t->stray_check || t->stray)
		tc_otg_stray_off(t, "poll");
	tc_hook_mask(t);	/* int15: nothing without a consumer */
	ms = tc_poll_locked(t);
	queued = t->hk_have;
	if (queued)
		tc_hook_finish(t);
	WRITE_ONCE(s9p_otg_host_cache, tc_host_state(t));
	if (ms) {
		cancel_delayed_work(&t->idle);
		mod_delayed_work(system_freezable_power_efficient_wq, &t->work,
				 msecs_to_jiffies(ms));
	} else {
		cancel_delayed_work(&t->work);
		mod_delayed_work(system_freezable_power_efficient_wq, &t->idle,
				 msecs_to_jiffies(t->irq_on ? TC_POLL_IRQ_IDLE_MS :
						  TC_POLL_IDLE_MS));
	}
	mutex_unlock(&t->lock);
	/* int15 hook: to the consumer, no owner lock held */
	if (queued)
		tc_hook_dispatch(t);
}

static void tc_work(struct work_struct *work)
{
	tc_poll(container_of(to_delayed_work(work), struct s9p_typec, work));
}

static void tc_idle_work(struct work_struct *work)
{
	tc_poll(container_of(to_delayed_work(work), struct s9p_typec, idle));
}

/* ---- MCU interrupt, gate G-USBC-IRQ ---- */

static irqreturn_t tc_irq(int irq, void *data)
{
	struct s9p_typec *t = data;

	/* threaded + oneshot: never concurrent with itself */
	if (time_after(jiffies, t->storm_start + HZ)) {
		t->storm_start = jiffies;
		t->storm_n = 0;
	}
	if (++t->storm_n > 100) {
		disable_irq_nosync(irq);
		mutex_lock(&t->lock);
		t->irq_on = false;
		mutex_unlock(&t->lock);
		dev_err(t->dev, "G-USBC-IRQ: interrupt storm (INTSRC %02x): disabled, polling\n",
			tc_top_read(t, TOP_INTSRC));
		mod_delayed_work(system_freezable_power_efficient_wq, &t->work, 0);
		return IRQ_HANDLED;
	}
	tc_poll(t);	/* reads (and so clears) the four USB-C latches */
	return IRQ_HANDLED;
}

/* exact saved values, each kept pending until its write succeeded */
static int tc_irq_restore_masks(struct s9p_typec *t)
{
	u16 a = t->m->client->addr;
	int ret = 0, r;

	if (t->pend_intsrc) {	/* the top-level mask first */
		r = tc_top_update(t, TOP_INTSRC_MASK, 0xff, t->sv_intsrc_mask);
		if (!r)
			t->pend_intsrc = false;
		ret = ret ?: r;
	}
	if (t->pend_ccm) {
		r = tc_xupdate(t, a, REG_CC_INT_M, 0xff, t->sv_cc_int_m, "G-USBC-IRQ");
		if (!r)
			t->pend_ccm = false;
		ret = ret ?: r;
	}
	if (t->pend_pdm) {
		r = tc_xupdate(t, a, REG_PD_INT_M, 0xff, t->sv_pd_int_m, "G-USBC-IRQ");
		if (!r)
			t->pend_pdm = false;
		ret = ret ?: r;
	}
	if (t->pend_uicm) {	/* int15 hook: the consumer's APCmdResI unmask */
		r = tc_xupdate(t, a, REG_UIC_INT_M, 0xff, t->sv_uic_int_m, "G-USBC-IRQ");
		if (!r)
			t->pend_uicm = t->uicm_on = false;
		ret = ret ?: r;
	}
	return ret;
}

static int tc_irq_setup(struct s9p_typec *t)
{
	u16 a = t->m->client->addr;
	int rev, im, cm, pm, ret;

	rev = tc_top_read(t, TOP_PMICREV);
	if (rev < 0)
		return rev;	/* -EPROBE_DEFER: the 0x66 owner later (retried by the poll) */
	if ((rev & 0x7) < 2) {
		/* PASS1 needs the 4.9 dummy-read interrupt clear, not ported */
		dev_err(t->dev, "G-USBC-IRQ: PMIC revision %02x is PASS1: refused, polling\n", rev);
		return -ENODEV;
	}
	im = tc_top_read(t, TOP_INTSRC_MASK);
	cm = tc_xread(t, a, REG_CC_INT_M);
	pm = tc_xread(t, a, REG_PD_INT_M);
	if (im < 0 || cm < 0 || pm < 0)
		return im < 0 ? im : cm < 0 ? cm : pm;
	t->sv_intsrc_mask = im;
	t->sv_cc_int_m = cm;
	t->sv_pd_int_m = pm;
	/* USB-C sources: CCStatI, PDMsgI and DataRoleI unmasked (1 = masked) */
	t->pend_ccm = true;
	ret = tc_xupdate(t, a, REG_CC_INT_M, CCINT_CCSTATI, 0, "G-USBC-IRQ");
	if (!ret) {
		t->pend_pdm = true;
		ret = tc_xupdate(t, a, REG_PD_INT_M, PDINT_PDMSGI | PDINT_DATAROLEI,
				 0, "G-USBC-IRQ");
	}
	/* top level: only USBC (charger, top and fuel gauge masked: nobody here serves them) */
	if (!ret) {
		t->pend_intsrc = true;
		ret = tc_top_update(t, TOP_INTSRC_MASK,
				    INTSRC_CHG_TOP_FG | INTSRC_USBC, INTSRC_CHG_TOP_FG);
	}
	if (ret)
		goto restore;
	ret = request_threaded_irq(t->irq, NULL, tc_irq,
				   IRQF_TRIGGER_LOW | IRQF_ONESHOT,
				   "max77705-usbc", t);
	if (ret)
		goto restore;
	t->irq_req = true;
	t->irq_on = true;
	t->irq_wake = !enable_irq_wake(t->irq);
	return 0;
restore:
	dev_err(t->dev, "G-USBC-IRQ: setup failed: %d: masks restored, polling\n", ret);
	if (tc_irq_restore_masks(t))
		dev_err(t->dev, "G-USBC-IRQ: mask restore failed: retried at teardown\n");
	return ret;
}

/* ---- int15 trial self-test, DT samsung,otg-selftest ---- */

#define ST_B(x)		((x) < 0 ? 0xee : (x))	/* ee: unreadable */

/*
 * Once, from the first USB-C poll (t->lock held; process context), before
 * the port is looked at. It never switches the boost on (tc_otg_on() waits
 * until it has run) and writes nothing itself:
 *  - charger CNFG_00/02/08/12 read: CNFG_00 OTG|BOOST clear, and no boost
 *    state held (VBUS, a pending field, the wakeup source, the CPU cap);
 *  - the off/restore path run with the boost off: no MAX77705 write, and
 *    the four registers read back unchanged;
 *  - G-USBC-IRQ open: every mask register its setup wrote read back: the
 *    written bits as written, every other bit as saved before the setup;
 *    G-USBC-IRQ closed: no write of this part at all;
 *  - the sleep arbiter's cached OTG-host state equals the port state;
 *  - the water state (CC_STATUS1 ConnStat), reported.
 * One line "int15 selftest: otg PASS|FAIL ...".
 */
static bool tc_selftest(struct s9p_typec *t)
{
	static const u8 regs[4] = { CHG_CNFG_00, CHG_CNFG_02, CHG_CNFG_08,
				    CHG_CNFG_12 };
	u16 a = t->m->client->addr;
	int v[4], w[4], i, ret, cc1, cm = -1, pm = -1, im = -1;
	unsigned long w0 = t->hw4_writes;
	const char *why = NULL;
	char irq[112];

	for (i = 0; i < 4; i++) {
		v[i] = tc_xread(t, CHG_ADDR, regs[i]);
		if (v[i] < 0 && !why)
			why = "charger register unreadable";
	}
	if (!why && (v[0] & CNFG00_OTG_CTRL))
		why = "CNFG_00 OTG|BOOST set before any session";
	/* s2: with G-OTG open the poll switches it off right after this line */
	if ((v[0] >= 0) && (v[0] & CNFG00_OTG_CTRL) && !t->otg_armed)
		dev_err(t->dev, "VBUS boost found on (CNFG_00 %02x) with G-OTG closed: left as found (no charger write with the gate closed)\n",
			v[0]);
	if (!why && (t->vbus_on || tc_otg_fields_pending(t) || t->ws_held ||
		     t->qos_on))
		why = "boost state not idle";

	/* the off/restore path with nothing on: must not write */
	ret = tc_otg_off(t, "selftest");
	if (!why && (ret || t->hw4_writes != w0))
		why = "the off path wrote with the boost off";
	for (i = 0; i < 4; i++) {
		w[i] = tc_xread(t, CHG_ADDR, regs[i]);
		if (!why && w[i] != v[i])
			why = "charger register changed across the off path";
	}

	if (!t->irq_armed) {
		snprintf(irq, sizeof(irq), "closed (no mask written)");
		if (!why && t->hw4_writes)
			why = "MAX77705 written with G-USBC-IRQ and the boost off";
	} else if (!t->irq_on) {
		snprintf(irq, sizeof(irq), "armed, NOT serving (%s)",
			 t->irq_pending ? "0x66 owner not probed" :
			 t->irq <= 0 ? "no interrupt in DT" : "setup refused or failed");
		if (!why)
			why = "G-USBC-IRQ armed but its interrupt is not set up";
	} else {
		cm = tc_xread(t, a, REG_CC_INT_M);
		pm = tc_xread(t, a, REG_PD_INT_M);
		im = tc_top_read(t, TOP_INTSRC_MASK);
		snprintf(irq, sizeof(irq),
			 "OPEN CC_INT_M=%02x PD_INT_M=%02x INTSRC_MASK=%02x (saved %02x %02x %02x)",
			 ST_B(cm), ST_B(pm), ST_B(im), t->sv_cc_int_m,
			 t->sv_pd_int_m, t->sv_intsrc_mask);
		if (!why && (cm < 0 || pm < 0 || im < 0))
			why = "interrupt mask unreadable";
		else if (!why &&
			 (cm != (t->sv_cc_int_m & ~CCINT_CCSTATI) ||
			  pm != (t->sv_pd_int_m & ~(PDINT_PDMSGI | PDINT_DATAROLEI)) ||
			  im != ((t->sv_intsrc_mask & ~(INTSRC_CHG_TOP_FG | INTSRC_USBC)) |
				 INTSRC_CHG_TOP_FG)))
			why = "interrupt mask not as written";
	}
	if (!why && READ_ONCE(s9p_otg_host_cache) != tc_host_state(t))
		why = "sleep arbiter OTG-host state not the published one";

	cc1 = muic_read(t->m, REG_CC_STATUS1);
	if (why)
		dev_err(t->dev, "int15 selftest: otg FAIL %s: CNFG_00=%02x/%02x CNFG_02=%02x/%02x CNFG_08=%02x/%02x CNFG_12=%02x/%02x (before/after the off path, ee unreadable), off %d, hw4 writes %lu->%lu, G-OTG %s, G-USBC-IRQ %s, CC_STATUS1 %02x\n",
			why, ST_B(v[0]), ST_B(w[0]), ST_B(v[1]), ST_B(w[1]),
			ST_B(v[2]), ST_B(w[2]), ST_B(v[3]), ST_B(w[3]), ret,
			w0, t->hw4_writes, t->otg_armed ? "OPEN" : "closed", irq,
			ST_B(cc1));
	else
		dev_info(t->dev, "int15 selftest: otg PASS boost off (CNFG_00=%02x), CNFG_02=%02x CNFG_08=%02x CNFG_12=%02x read back unchanged after the off path (0 writes), G-OTG %s, G-USBC-IRQ %s, port %s, hw4 writes %lu\n",
			 v[0], v[1], v[2], v[3],
			 t->otg_armed ? "OPEN" : "closed", irq,
			 cc1 < 0 ? "water state unreadable" :
			 cc1 & CC1_CONNSTAT_WATER ? "WATER" : "dry", t->hw4_writes);
	return !why;
}

/*
 * s1 (Sol R1-S4): a FAIL blocks this part's normal activation for the rest of
 * the boot. Normal activation here = the two gated actions: the VBUS boost
 * (G-OTG: CNFG_02/08/12/00 writes) and the MCU interrupt with its mask
 * writes (G-USBC-IRQ: CC_INT_M, PD_INT_M, INTSRC_MASK and the hook's
 * UIC_INT_M). The boost is refused from here on (tc_otg_on()); the interrupt
 * is disabled if it serves, a setup still waiting for the 0x66 owner is
 * dropped, the masks written so far go back to their saved values (retried
 * by every poll and at teardown). What keeps working: the read-only role
 * detection, the dwc3 role switch, the safe state, the boost off path and
 * field restore, teardown, the hook's delivery by polling and the path
 * switch (adb). t->lock held.
 */
static void tc_selftest_failed(struct s9p_typec *t)
{
	int ret = 0;

	t->st_failed = true;
	t->irq_pending = false;
	if (t->irq_on) {
		disable_irq_nosync(t->irq);	/* as the storm fallback; freed at teardown */
		t->irq_on = false;
	}
	if (t->pend_intsrc || t->pend_ccm || t->pend_pdm || t->pend_uicm)
		ret = tc_irq_restore_masks(t);
	dev_err(t->dev, "int15 selftest: otg FAIL: VBUS boost and G-USBC-IRQ blocked for this boot (interrupt off, masks %s), USB roles and the path switch unaffected\n",
		ret ? "restore pending, retried" : "as saved");
}

/*
 * s4: /sys/bus/i2c/devices/<muic>/otg_boost_state, read only, created only
 * with G-OTG armed. One line:
 *   state=<off|session|found-on|unknown|off-unconfirmed|given-up>
 *   wakeup=<0|1> sleep_refused=<0|1> deep_veto=<0|1>
 *   failures=<n> since_s=<s> next_retry_ms=<ms>
 * state: off = no boost; session = our boost on; found-on = a boost this
 * driver did not switch on, being switched off; unknown = CNFG_00 not read
 * yet (unreadable); off-unconfirmed = our boost, its off not confirmed;
 * given-up = teardown left one of these unresolved. wakeup = the
 * max77705-otg wakeup source held; sleep_refused = .prepare refuses;
 * deep_veto = the sleep arbiter's otg-host state (also host mode).
 * failures/since_s/next_retry_ms: the backoff of the unresolved state (0
 * when resolved).
 */
static ssize_t otg_boost_state_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct s9p_muic *m = dev_get_drvdata(dev);
	struct s9p_typec *t = m ? m->tc : NULL;
	const char *st;
	unsigned int next = 0, since = 0;
	ssize_t n;

	if (!t)
		return -ENODEV;
	mutex_lock(&t->lock);
	st = t->bo_given_up ? "given-up" : t->stray_check ? "unknown" :
	     t->stray ? "found-on" : t->vbus_on && t->bo_fails ? "off-unconfirmed" :
	     t->vbus_on ? "session" : "off";
	if (t->bo_fails) {
		since = jiffies_to_msecs(jiffies - t->bo_since) / 1000;
		if (time_after(t->bo_next, jiffies))
			next = jiffies_to_msecs(t->bo_next - jiffies);
	}
	n = sysfs_emit(buf, "state=%s wakeup=%d sleep_refused=%d deep_veto=%d failures=%u since_s=%u next_retry_ms=%u\n",
		       st, t->ws_held, t->vbus_on || tc_stray_owed(t),
		       tc_host_state(t), t->bo_fails, since, next);
	mutex_unlock(&t->lock);
	return n;
}
static DEVICE_ATTR_RO(otg_boost_state);

/* ---- lifetime ---- */

/*
 * Teardown (remove, reboot/power off): device mode, boost off, charger
 * fields and interrupt masks restored, each retried a bounded number of
 * times; what still failed is reported and ownership is given up.
 */
static void tc_stop(struct s9p_typec *t, const char *why)
{
	int i, ret = 0;

	if (!t)
		return;
	mutex_lock(&t->lock);
	t->stopping = true;
	mutex_unlock(&t->lock);
	if (t->irq_req) {
		if (t->irq_wake)
			disable_irq_wake(t->irq);
		free_irq(t->irq, t);
		t->irq_req = t->irq_wake = false;
		t->irq_on = false;
	}
	cancel_delayed_work_sync(&t->work);
	cancel_delayed_work_sync(&t->idle);
	mutex_lock(&t->lock);
	if (t->sw && t->role_req != USB_ROLE_DEVICE &&
	    !usb_role_switch_set_role(t->sw, USB_ROLE_DEVICE))
		t->role_req = USB_ROLE_DEVICE;
	for (i = 0; i < TC_STOP_TRIES; i++) {
		ret = 0;
		if (t->vbus_on || tc_otg_fields_pending(t))
			ret = tc_otg_off(t, why);
		if ((t->stray || t->stray_check) && !t->vbus_on)	/* s2 */
			ret = tc_otg_stray_off(t, why) ?: ret;
		if (t->pend_intsrc || t->pend_ccm || t->pend_pdm || t->pend_uicm)
			ret = tc_irq_restore_masks(t) ?: ret;
		if (!ret)
			break;
		msleep(20);
	}
	if (ret)
		dev_err(t->dev, "%s: teardown incomplete after %d tries (VBUS %s, fields %d%d%d, masks %d%d%d): ownership given up\n",
			why, TC_STOP_TRIES, t->vbus_on ? "ON" : "off",
			t->wr_ilim, t->wr_fsw, t->wr_skip,
			t->pend_intsrc, t->pend_ccm, t->pend_pdm);
	/* s4: the boost state left unresolved (otg_boost_state: given-up) */
	t->bo_given_up = t->vbus_on || tc_stray_owed(t);
	if (t->stray)	/* s2: only ever set with G-OTG open */
		dev_err(t->dev, "%s: VBUS boost found on could not be switched off: ownership given up\n", why);
	else if (t->stray_check)	/* s3 */
		dev_err(t->dev, "%s: CNFG_00 unreadable, a boost left on could not be ruled out: ownership given up\n", why);
	if (t->pend_uicm)	/* int15 hook: only ever set with a consumer */
		dev_err(t->dev, "%s: UIC_INT_M not restored to %02x: ownership given up\n",
			why, t->sv_uic_int_m);
	tc_otg_qos(t, false);
	if (t->ws_held)
		__pm_relax(t->ws);
	t->ws_held = false;
	WRITE_ONCE(s9p_otg_host_cache, tc_host_state(t));	/* int13 r1 */
	mutex_unlock(&t->lock);
	if (t->sw) {
		usb_role_switch_put(t->sw);
		t->sw = NULL;
	}
}

static struct s9p_typec *tc_probe(struct s9p_muic *m)
{
	struct device *dev = &m->client->dev;
	struct device_node *np = dev->of_node;
	struct s9p_typec *t;
	int cc0, pd1;

	if (!of_property_read_bool(np, "samsung,typec-roles"))
		return NULL;
	t = devm_kzalloc(dev, sizeof(*t), GFP_KERNEL);
	if (!t)
		return ERR_PTR(-ENOMEM);
	t->m = m;
	t->dev = dev;
	t->adap = m->client->adapter;
	/* dwc3 role-switch-default-mode: device, confirmed at the first poll */
	t->role_req = USB_ROLE_DEVICE;
	t->role_req_t = jiffies;
	mutex_init(&t->lock);
	spin_lock_init(&t->hk_qlock);	/* int15 hook */
	INIT_DELAYED_WORK(&t->work, tc_work);
	INIT_DEFERRABLE_WORK(&t->idle, tc_idle_work);
	t->otg_armed = of_property_read_bool(np, "samsung,g-otg-armed");
	t->stray_check = t->otg_armed;	/* s2: G-OTG open: look for a boost left on */
	t->irq_armed = of_property_read_bool(np, "samsung,g-usbc-irq-armed");
	/* int15 trial self-test (trial DTBs only): set before anything polls */
	t->st_pending = of_property_read_bool(np, "samsung,otg-selftest");
	t->st_deadline = jiffies + msecs_to_jiffies(TC_SELFTEST_WAIT_MS);
	t->cpu = 4;
	of_property_read_u32(np, "samsung,otg-cpu", &t->cpu);
	of_property_read_u32(np, "samsung,otg-cpu-max-khz", &t->cpu_max_khz);
	t->ws = wakeup_source_register(dev, "max77705-otg");
	if (!t->ws)
		return ERR_PTR(-ENOMEM);

	t->top_owned = crownlte_max77705_pmic_present();
	if (t->irq_armed) {
		t->irq = of_irq_get(np, 0);
		if (t->irq > 0 && tc_irq_setup(t) == -EPROBE_DEFER) {
			t->irq_pending = true;
			dev_info(dev, "G-USBC-IRQ: waiting for the 0x66 owner, polling until then\n");
		} else if (t->irq <= 0)
			dev_err(dev, "G-USBC-IRQ: no interrupt in DT (%d): polling\n", t->irq);
	}

	cc0 = muic_read(m, REG_CC_STATUS0);
	pd1 = muic_read(m, REG_PD_STATUS1);
	if (cc0 < 0 || pd1 < 0)
		dev_err(dev, "hw4 selftest: typec FAIL unavailable: CC_STATUS0 %d PD_STATUS1 %d, gates G-OTG %s G-USBC-IRQ %s\n",
			cc0, pd1, t->otg_armed ? "OPEN" : "closed",
			t->irq_on ? "OPEN" : "closed");
	else
		dev_info(dev, "hw4 selftest: typec PASS CC_STATUS0=%02x PD_STATUS1=%02x, G-OTG %s, G-USBC-IRQ %s (%s), cpu%u cap %u kHz while VBUS on\n",
			 cc0, pd1, t->otg_armed ? "OPEN" : "closed (read only)",
			 t->irq_on ? "OPEN" : "closed",
			 t->irq_on ? "interrupt" : "polling 500/100 ms",
			 t->cpu, t->cpu_max_khz);
	/* s4: the boost status, G-OTG armed only (closed: no sysfs change) */
	if (t->otg_armed && device_create_file(dev, &dev_attr_otg_boost_state))
		dev_err(dev, "G-OTG: otg_boost_state not created\n");
	WRITE_ONCE(s9p_otg_host_cache, tc_host_state(t));	/* int13 r1: device at probe */
	mod_delayed_work(system_freezable_power_efficient_wq, &t->work, 0);
	return t;
}

/*
 * integration-13, for the sleep arbiter (include/soc/samsung/
 * exynos9810-sleep.h, veto "otg-host"): 1 while the phone is the USB host
 * or about to be (dwc3 host requested, reported or still held, attached as
 * DFP and host not given up) or sources VBUS; 0 not; -ENODEV without the USB-C part. With
 * the boost on the wakeup source "max77705-otg" already keeps the system
 * awake; this also covers host mode without it (self-powered device, G-OTG
 * closed), which deep sleep must not cut. Lock order: see
 * s9p_muic_global_lock. Process context.
 */
int exynos9810_max77705_otg_host(void)
{
	struct s9p_typec *t;
	int ret = -ENODEV;

	mutex_lock(&s9p_muic_global_lock);
	t = s9p_muic_global ? s9p_muic_global->tc : NULL;
	if (t) {
		mutex_lock(&t->lock);
		/* dwc3 may still be host right after a detach: its role counts too */
		ret = tc_host_state(t) ||
		      (t->sw && usb_role_switch_get_role(t->sw) == USB_ROLE_HOST);
		mutex_unlock(&t->lock);
	}
	mutex_unlock(&s9p_muic_global_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(exynos9810_max77705_otg_host);

/* int13 r1 (Sol R1-S1): lock-free, for the sleep driver's syscore check */
int exynos9810_max77705_otg_host_cached(void)
{
	return READ_ONCE(s9p_otg_host_cache);
}
EXPORT_SYMBOL_GPL(exynos9810_max77705_otg_host_cached);

/* ---- the driver ---- */

static int s9p_muic_probe(struct i2c_client *client)
{
	struct s9p_muic *m;
	int hw, fw, bc, ret;

	m = devm_kzalloc(&client->dev, sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;
	m->client = client;
	mutex_init(&m->cmd_lock);
	i2c_set_clientdata(client, m);

	hw = muic_read(m, REG_UIC_HW_REV);
	fw = muic_read(m, REG_UIC_FW_REV);
	if (hw < 0 || fw < 0)
		return dev_err_probe(&client->dev, hw < 0 ? hw : fw,
				     "MAX77705 USBC does not answer\n");
	dev_info(&client->dev, "MAX77705 USBC: HW rev %02x, FW rev %02x\n",
		 hw, fw);
	muic_log_status(m, "at probe");

	bc = muic_read(m, REG_BC_STATUS);
	m->last_bc = bc < 0 ? 0 : bc;

	if (s9p_muic_path >= 0) {
		ret = muic_set_path(m, s9p_muic_path);
		if (ret)
			return ret;
		muic_log_status(m, "after switch");
	}

	mutex_init(&m->poll_lock);
	INIT_DEFERRABLE_WORK(&m->work, muic_poll);
	INIT_DELAYED_WORK(&m->backstop, muic_poll_backstop);
	/* r9: the 4.9 dwc3-otg hold, unless the sleep trial lifts it */
	{
		struct device_node *sn = of_find_node_by_path("/exynos9810-sleep");
		bool trial = sn && of_property_read_bool(sn, "samsung,trial-deep-on-usb-host");

		of_node_put(sn);
		if (trial)
			dev_warn(&client->dev, "TRIAL ONLY (samsung,trial-deep-on-usb-host): no USB host-session wakeup hold (4.9 dwc3-otg); the system may sleep with a USB host attached\n");
		else if (!(m->host_ws = wakeup_source_register(&client->dev, "max77705-usb-host")))
			dev_err(&client->dev, "USB host-session wakeup source not registered: the system may sleep during a USB session\n");
	}
	/*
	 * r11 (Sol R3-S20): the first arm and the publication for the poll_ms
	 * setter in one s9p_muic_global_lock section. The hold's first read
	 * is requested by the arm (poll on) and runs at once; the probe's own
	 * read above is not used for it (no generation).
	 */
	mutex_lock(&s9p_muic_global_lock);
	mutex_lock(&m->poll_lock);
	muic_poll_arm_locked(m);
	mutex_unlock(&m->poll_lock);
	if (m->host_ws) {
		spin_lock_irq(&s9p_host_lock);
		s9p_host_m = m;		/* r10: host activity may take the hold from now */
		spin_unlock_irq(&s9p_host_lock);
	}
	s9p_muic_poll_m = m;
	mutex_unlock(&s9p_muic_global_lock);

	/* hw4: a failure here never takes the path switch (adb) down */
	m->tc = tc_probe(m);
	if (IS_ERR(m->tc)) {
		dev_err(&client->dev, "hw4 selftest: typec FAIL setup: %ld (device mode only)\n",
			PTR_ERR(m->tc));
		m->tc = NULL;
	}
	/* s3: decided: the USB-C part with G-OTG armed, or not */
	WRITE_ONCE(s9p_otg_gate, m->tc && m->tc->otg_armed ? 1 : 0);
	/* sleep-1: published once complete (int13: with m->tc for the host read) */
	mutex_lock(&s9p_muic_global_lock);
	s9p_muic_global = m;
	mutex_unlock(&s9p_muic_global_lock);
	return 0;
}

static void s9p_muic_remove(struct i2c_client *client)
{
	struct s9p_muic *m = i2c_get_clientdata(client);

	/* sleep-1 R1-S5: no arbiter read after this (before the teardown) */
	mutex_lock(&s9p_muic_global_lock);
	s9p_muic_global = NULL;
	s9p_muic_poll_m = NULL;		/* r11: no poll_ms re-arm after this */
	mutex_unlock(&s9p_muic_global_lock);
	spin_lock_irq(&s9p_host_lock);
	s9p_host_m = NULL;	/* r10: no take from host activity after this */
	spin_unlock_irq(&s9p_host_lock);
	muic_poll_halt(m);	/* r11 (Sol R3-S20): the hold off before the rest */
	if (m->tc && m->tc->otg_armed)	/* s4: waits for a running read */
		device_remove_file(&client->dev, &dev_attr_otg_boost_state);
	WRITE_ONCE(s9p_otg_gate, -EAGAIN);	/* s3: unbound */
	tc_stop(m->tc, "remove");
	WRITE_ONCE(s9p_otg_host_cache, -ENODEV);	/* int13 r1: unbound */
	if (m->tc)
		wakeup_source_unregister(m->tc->ws);
	muic_poll_cancel(m);
	if (m->host_ws) {
		__pm_relax(m->host_ws);	/* released at the halt already */
		wakeup_source_unregister(m->host_ws);
		m->host_ws = NULL;
	}
}

/* reboot/power off: dwc3 back to device, the boost off, the masks restored */
static void s9p_muic_shutdown(struct i2c_client *client)
{
	struct s9p_muic *m = i2c_get_clientdata(client);

	mutex_lock(&s9p_muic_global_lock);
	s9p_muic_poll_m = NULL;		/* r11: no poll_ms re-arm after this */
	mutex_unlock(&s9p_muic_global_lock);
	spin_lock_irq(&s9p_host_lock);
	s9p_host_m = NULL;	/* r10 */
	spin_unlock_irq(&s9p_host_lock);
	muic_poll_halt(m);	/* r11 (Sol R3-S20): the hold off first */
	tc_stop(m->tc, "shutdown");
	muic_poll_cancel(m);
}

static int s9p_muic_resume(struct device *dev)
{
	struct s9p_muic *m = dev_get_drvdata(dev);

	/* no interrupt while suspended with G-USBC-IRQ closed: look now */
	if (m->tc)
		mod_delayed_work(system_freezable_power_efficient_wq,
				 &m->tc->work, 0);
	/*
	 * eff-2: a cable plugged during the sleep: the path poll at once.
	 * r1: and an apply owed if VBUS is present then (the poll decides).
	 */
	mutex_lock(&m->poll_lock);
	if (!m->polls_stopped) {
		m->resume_check = true;
		if (READ_ONCE(s9p_muic_poll_ms) > 0)
			mod_delayed_work(system_wq, &m->backstop, 0);
	}
	mutex_unlock(&m->poll_lock);
	return 0;
}

/*
 * int15, G-OTG open only (closed: nothing to do, behaviour as before): no
 * system sleep of any kind (s2idle or deep) with the boost on. The wakeup
 * source "max77705-otg" stops autosleep and wakeup_count suspends, but a
 * plain "echo mem > /sys/power/state" does not check it, and the arbiter's
 * otg-host veto only turns deep into s2idle; in either the freezable USB-C
 * poll (overcurrent, lost boost, unplug) stops while the boost would run on.
 * (4.9 did suspend with the boost on, woken by its BYP_I interrupt, which is
 * not used here; hardware-4.md S5.) From .prepare to .complete no session
 * is started (the interrupt thread still runs until the IRQs are
 * suspended); .complete polls at once.
 */
static int s9p_muic_prepare(struct device *dev)
{
	struct s9p_muic *m = dev_get_drvdata(dev);
	struct s9p_typec *t = m->tc;
	int ret = 0;

	if (!t || !t->otg_armed)
		return 0;
	mutex_lock(&t->lock);
	if (t->vbus_on || tc_stray_owed(t)) {	/* s2, s3: a boost found on or not ruled out */
		ret = -EBUSY;
		dev_err_ratelimited(t->dev, "system sleep refused: VBUS boost on (%s; the charger watch does not run in a sleep)\n",
				    t->vbus_on ? "G-OTG session" :
				    t->stray ? "found on, not yet switched off" :
				    "not yet ruled out, CNFG_00 unreadable");
	} else {
		t->sleeping = true;
	}
	mutex_unlock(&t->lock);
	return ret;
}

static void s9p_muic_complete(struct device *dev)
{
	struct s9p_muic *m = dev_get_drvdata(dev);
	struct s9p_typec *t = m->tc;

	if (!t || !t->otg_armed)
		return;
	mutex_lock(&t->lock);
	t->sleeping = false;
	mutex_unlock(&t->lock);
	mod_delayed_work(system_freezable_power_efficient_wq, &t->work, 0);
}

static const struct dev_pm_ops s9p_muic_pm __maybe_unused = {
	.prepare = pm_sleep_ptr(s9p_muic_prepare),
	.complete = pm_sleep_ptr(s9p_muic_complete),
	SYSTEM_SLEEP_PM_OPS(NULL, s9p_muic_resume)
};

static const struct of_device_id s9p_muic_of_match[] = {
	{ .compatible = "samsung,exynos9810-max77705-muic" },
	{ }
};
MODULE_DEVICE_TABLE(of, s9p_muic_of_match);

static struct i2c_driver s9p_muic_driver = {
	.driver = {
		.name		= "exynos9810-max77705-muic",
		.of_match_table	= s9p_muic_of_match,
		.pm		= pm_sleep_ptr(&s9p_muic_pm),
	},
	.probe	= s9p_muic_probe,
	.remove	= s9p_muic_remove,
	.shutdown = s9p_muic_shutdown,
};
module_i2c_driver(s9p_muic_driver);

MODULE_DESCRIPTION("MAX77705 USB-C D+/D- path switch (Exynos9810 diagnostic)");
MODULE_LICENSE("GPL");
