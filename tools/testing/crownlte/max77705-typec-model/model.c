/*
 * Host model of the crownlte hw4 USB-C role / VBUS / latch state machine:
 * the real drivers/soc/samsung/exynos9810-max77705-muic.c compiled against
 * kshim.h, driven by a simulated MAX77705 (MCU 0x25, top 0x66, charger
 * 0x69), dwc3 role switch, cpufreq QoS and wakeup source.
 */
#include "kshim.h"
#include <assert.h>

unsigned long jiffies = 100000;
int model_verbose;
static struct workqueue_struct wq0;
struct workqueue_struct *system_freezable_power_efficient_wq = &wq0;
struct workqueue_struct *system_wq = &wq0;
static int ctrl1_fail;		/* eff-2: next N CONTROL1 terminator writes fail */
static long ctrl1_writes;	/* CONTROL1 opcode writes that succeeded */
static int mcu_ctrl1;		/* eff-2 r1: the MCU holds the D+/D- switch to the AP */

/* int15 hook: MODEL_DRIVER compiles another driver revision (the trace check) */
#ifdef MODEL_DRIVER
#include MODEL_DRIVER
#else
#include "../../../../drivers/soc/samsung/exynos9810-max77705-muic.c"
#endif
#include <stdarg.h>

struct task_struct model_task;
int model_sysfs_files;	/* s4: otg_boost_state created */
void spin_lock(spinlock_t *l) { assert(!l->locked); l->locked = 1; }
void spin_unlock(spinlock_t *l) { assert(l->locked); l->locked = 0; }

/*
 * int15 hook: a trace of every I2C transfer (address, direction, register,
 * data), every poll (which work, when) and every driver log line, hashed;
 * MODEL_TRACE=1 prints it so that two driver revisions can be compared.
 */
static unsigned long long trace_h = 1469598103934665603ULL;
static long trace_xfers, poll_xfers, poll_win;
/* s4: CNFG_00 retry attempts (1: reads, 2: writes; one per jiffy) and summary lines */
static int att_mode, att_n, unres_n;
static unsigned long att_t[512], unres_t[64];
/* per-poll record (hook_trace): when, and transfers other than the hook window */
#define REC_MAX 4096
static int rec_on, rec_n;
static unsigned long rec_t0;	/* times relative to the script start */
static unsigned long rec_j[REC_MAX];
static long rec_x[REC_MAX];
static int trace_closed;	/* s4: hash G-OTG-closed instances only */
static unsigned long inst_t0;	/* s4: poll times are hashed relative to the instance start */
static struct device_node np;	/* (tentative: defined with the DT shim below) */
/*
 * s4: each driver instance (hw_reset() to hw_reset()) is hashed on its own
 * and folded into trace_h at its end. MODEL_TRACE_CLOSED=1 hashes only
 * G-OTG-closed instances, MODEL_TRACE_NOFAULT=1 leaves out the instances in
 * which a CNFG_00 access failed (where the s4 backoff changes the timing).
 */
static int trace_nofault, inst_faulted;
static unsigned long long inst_h = 1469598103934665603ULL;
static void tr(unsigned long long x)
{
	if (trace_closed && np.armed_otg)
		return;
	inst_h = (inst_h ^ x) * 1099511628211ULL;
}

static void tr_fold(void)
{
	if (!(trace_nofault && inst_faulted))
		trace_h = (trace_h ^ inst_h) * 1099511628211ULL;
	inst_h = 1469598103934665603ULL;
	inst_faulted = 0;
}

/* int15: every driver log line; the trial self-test result is captured */
static int st_pass, st_fail, st_blocked, st_closed_found, st_given_up;
static int gate_at_dt = 99;	/* s3: the gate state while tc_probe() reads the DT */
static char st_line[600];

void model_log(const char *lvl, const char *fmt, ...)
{
	char buf[600];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	{
		const char *p;

		for (p = buf; *p; p++)
			tr((unsigned char)*p);
	}
	if (strstr(buf, "int15 selftest: otg PASS"))
		st_pass++;
	if (strstr(buf, "VBUS boost state unresolved") && unres_n < 64)
		unres_t[unres_n++] = jiffies;
	if (strstr(buf, "could not be ruled out: ownership given up"))
		st_given_up++;
	if (strstr(buf, "with G-OTG closed: left as found"))
		st_closed_found++;
	if (strstr(buf, "blocked for this boot")) {
		st_blocked++;
	} else {
		if (strstr(buf, "int15 selftest: otg FAIL"))
			st_fail++;
		if (strstr(buf, "int15 selftest: otg"))
			snprintf(st_line, sizeof(st_line), "%s", buf);
	}
	if (model_verbose)
		printf("  [%s] %s", lvl, buf);
}

/* ---------------- simulated hardware ---------------- */
enum { A_USBC, A_TOP, A_CHG, A_N };
static u8 reg[A_N][256];
static u8 init_chg[256], init_top[256], init_usbc[256];
static int fail_rd[A_N];		/* next N reads fail */
static int dead_rd[A_N];		/* all reads fail */
static int fail_wr[A_N][256];		/* next N writes to reg fail */
static long wr_count[A_N];
static int disc_seen[3];		/* per latch: observed disconnect since set */
static int hold_cancel_ok;		/* since the hold was set: CCStat 0 read or PR_Swap to source */
static int hold_sink_seen;		/* sink observed while the hold existed or right before it (source edge possible) */
static int last_usb_cc;			/* last CCStat 0/1/2 read successfully */
static int write_faults;		/* charger write failures injected (mismatch allowed) */
/*
 * s2 (Sol R2-S6): OTG|BOOST already set at boot (pre_probe boost_at_boot);
 * CNFG_00 reads (any reader); MODEL_TRACE_S2=1: the trace leaves out the one
 * CNFG_00 read s2 adds at the first poll of a G-OTG-open instance (the only
 * difference to the earlier drivers with no boost found on).
 */
static int boot_boost, trace_s2, c00_first_seen;
static long rd_c00;
static struct device_node np;	/* (tentative: defined with the DT shim below) */
/*
 * int15: the battery monitor's G-CHG-RESTART CNFG_00 RMW (CHG bit 0), as
 * requested in int15-notes/requests-otg.md: atomic under the shared CNFG_00
 * lock; it writes only when CNFG_00 has no OTG|BOOST (its probe value or that
 * with CHG cleared). bat_pending fires at the next CNFG_00 read (inside a
 * driver RMW: after the driver's unlock). MODEL_BAT_NOLOCK=1 (mutant: the
 * battery driver as it is, without the lock) interposes it inside the RMW.
 */
static int bat_pending, bat_nolock, bat_chg, bat_deferred;
static long bat_writes, bat_skipped;
static long rd_cc1, rd_cc1_probe;	/* CC_STATUS1 reads (water) */
static int glitch_ccm;			/* the MCU changes CC_INT_M after the setup */
static int fail_wr_pending_ccm;		/* s1: CC_INT_M writes failing after the setup */
static void (*pre_probe)(void);
static int next_selftest, late_owner_start;
/* int15 hook: the MCU command channel and the consumer bookkeeping */
static long wr_reg[A_N][256];		/* writes per register */
static int fail_blk;			/* next N AP_DATAIN block reads fail */
static long cmds_issued;		/* MCU commands completed (APCmdResI latched) */
static u8 consumed_win[2];		/* AP_DATAIN0/1 when APCmdResI was read */
static int consumed_pd;			/* PD_STATUS0 when PDMsgI was read */
#if defined(MODEL_NO_HOOK)
static int model_hook_on(void) { return 0; }
#elif defined(MODEL_OLD_S1)
/* s1: the dd8a5c3d4 driver (no generation, no self-test block) */
static int model_hook_on(void) { return s9p_hook_on; }
#define M_STALE_CMD(t)	0
#define M_STALE_PD(t)	0
#define M_ST_FAILED(t)	0
#else
static int model_hook_on(void) { return s9p_hook_gen & 1; }
#define M_STALE_CMD(t)	((t)->hk_stale_cmd)
#define M_STALE_PD(t)	((t)->hk_stale_pd)
#define M_ST_FAILED(t)	((t)->st_failed)
#endif
/* s2: the d465f5e35 driver (MODEL_OLD_S2) and older have no stray-boost tracking */
#if defined(MODEL_NO_HOOK) || defined(MODEL_OLD_S1) || defined(MODEL_OLD_S2)
#define M_STRAY(t)	0
#define M_HAS_STRAY	0
#else
#define M_STRAY(t)	((t)->stray)
#define M_HAS_STRAY	1
#endif
/* s3: the pending stray check (f2da6dae3 has it, unprotected); the gate state API */
#if M_HAS_STRAY
#define M_PENDING(t)	((t)->stray_check)
#else
#define M_PENDING(t)	0
#endif
#if M_HAS_STRAY && !defined(MODEL_OLD_S3)
#define M_HAS_GATE	1
#else
#define M_HAS_GATE	0
#endif
/* s4: backoff, summary line and otg_boost_state (not in cce0f78d9: MODEL_OLD_S4) */
#if M_HAS_GATE && !defined(MODEL_OLD_S4)
#define M_HAS_S4	1
#define M_BO_FAILS(t)	((t)->bo_fails)
#else
#define M_HAS_S4	0
#define M_BO_FAILS(t)	0
#endif
/* s1: the model's own registration generation, and per result/PD code the
 * generation it was read under (a later consumer must never get it) */
static unsigned long model_gen, gen_of[65536], pd_gen_of[256];
static int inj_mode;	/* s1: 1 replace, 2 second poll queued, 3 unregister: at the poll's unlock */
#ifndef MODEL_NO_HOOK
static void inj_run(int mode);
#endif

/* the MCU finished a command: result window, APCmdResI latched */
static void mcu_cmd_done(u8 op, u8 b1)
{
	int i;

	reg[0][0x51] = op;
	reg[0][0x52] = b1;
	for (i = 2; i < 32; i++)
		reg[0][0x51 + i] = op ^ (u8)(i * 7);
	reg[0][0x02] |= 0x80;
	cmds_issued++;
}

/*
 * s1b (chg-49 R2-S7): the charger side's CNFG_02 RMW (CHG_CC bits 5:0) under
 * the shared CHG_CNFG lock. cc_pending fires at the cc_at-th CNFG_02 read
 * from now: right there if the lock is free (or MODEL_CC_NOLOCK=1: the
 * charger side without the lock), else at the driver's unlock. cc_want is
 * what the charger side last wrote: CNFG_02 5:0 must always read so.
 */
static int cc_pending, cc_at, cc_nolock;
static u8 cc_val = 0x11, cc_want;
static long cc_writes;
static int s1b_cases;		/* interleavings run by s1b_cnfg02 */

static void cc_rmw(void)
{
	u8 v = reg[A_CHG][0xb9];

	cc_pending = 0;
	cc_at = 0;
	reg[A_CHG][0xb9] = (v & 0xc0) | (cc_val & 0x3f);
	cc_want = cc_val & 0x3f;
	cc_val = (cc_val + 0x0b) & 0x3f;
	cc_writes++;
}

static void bat_rmw(void)
{
	u8 v = reg[A_CHG][0xb7];

	bat_deferred = 0;
	bat_pending = 0;
	if (v & 0x0a) {			/* not its probe value: not touched */
		bat_skipped++;
		return;
	}
	reg[A_CHG][0xb7] = v ^ 1;
	bat_chg = !(v & 1);
	bat_writes++;
}

static int aidx(u16 addr)
{
	return addr == 0x25 ? A_USBC : addr == 0x66 ? A_TOP : addr == 0x69 ? A_CHG : -1;
}

static void hw_reset(void)
{
	memset(reg, 0, sizeof(reg));
	memset(fail_rd, 0, sizeof(fail_rd));
	memset(dead_rd, 0, sizeof(dead_rd));
	memset(fail_wr, 0, sizeof(fail_wr));
	memset(wr_count, 0, sizeof(wr_count));
	memset(wr_reg, 0, sizeof(wr_reg));
	fail_blk = 0;
	write_faults = 0;
	reg[A_USBC][0x00] = 0x02; reg[A_USBC][0x01] = 0x24;
	reg[A_USBC][0x0e] = 0xff; reg[A_USBC][0x0f] = 0xff; reg[A_USBC][0x10] = 0xff; reg[A_USBC][0x11] = 0xff;
	reg[A_TOP][0x01] = 0x03; reg[A_TOP][0x23] = 0xff;
	reg[A_CHG][0xb7] = 0x05;	/* charger + buck */
	reg[A_CHG][0xb9] = 0x80;	/* OTG_ILIM 1200 mA: differs from the OTG value */
	reg[A_CHG][0xbd] = 0x0c;	/* CHGPROT unlocked */
	reg[A_CHG][0xbf] = 0x02;	/* FSW 1.5 MHz */
	reg[A_CHG][0xc3] = 0x00;	/* auto skip */
	memcpy(init_chg, reg[A_CHG], 256);
	memcpy(init_top, reg[A_TOP], 256);
	memcpy(init_usbc, reg[A_USBC], 256);
	disc_seen[0] = disc_seen[1] = disc_seen[2] = 1;
	bat_pending = 0;
	bat_chg = reg[A_CHG][0xb7] & 1;
	bat_deferred = 0;
	cc_pending = cc_at = 0;
	cc_want = reg[A_CHG][0xb9] & 0x3f;
	glitch_ccm = 0;
	boot_boost = 0;
	c00_first_seen = 0;
	tr_fold();	/* s4: a new instance */
	inst_t0 = jiffies;
	rd_c00 = 0;
}

static struct s9p_typec *T;
static int polls;
static void check(void);
static int vbus_hw(void);

/* G-USBC-IRQ open: the MCU raises its line on a latched, unmasked event */
static void hw_irq(void)
{
	if (T && T->irq_on && !T->stopping) {
		tc_irq(50, T);
		polls++;
		check();
	}
}

static void hw_cc(int cc, int dfp)
{
	if ((reg[A_USBC][0x0a] & 7) != cc)
		reg[A_USBC][0x03] |= 1;		/* CCStatI */
	reg[A_USBC][0x0a] = cc;
	reg[A_USBC][0x0d] = dfp ? 0x80 : 0;
	hw_irq();
}

static void hw_pdmsg(u8 m)
{
	reg[A_USBC][0x0c] = m;
	reg[A_USBC][0x04] |= 0x80;
	hw_irq();
}

/* int15 hook: a command completes; the line rises only if APCmdResI is unmasked */
static void hw_cmd(u8 op, u8 b1)
{
	mcu_cmd_done(op, b1);
	if (!(reg[A_USBC][0x0e] & 0x80))
		hw_irq();
}

/* the consumer side (counters global: checked after every poll) */
static long ev_delivered, ev_cmd_delivered, ev_pd_delivered;
/* s1: per driver instance (its discard counters start at 0) */
static long b_cmd_del, b_cmd_con, b_pd_del, b_pd_con;
static long hook_cmd_consumed, hook_pd_consumed;
static void inst_bases(void)
{
	b_cmd_del = ev_cmd_delivered;
	b_cmd_con = hook_cmd_consumed;
	b_pd_del = ev_pd_delivered;
	b_pd_con = hook_pd_consumed;
}
static int ever_cmd_irq;

int i2c_smbus_xfer(struct i2c_adapter *a, u16 addr, unsigned short flags, char rw,
		   u8 cmd, int size, union i2c_smbus_data *d)
{
	int i = aidx(addr);

	assert(i >= 0 && size == I2C_SMBUS_BYTE_DATA);
	if (att_mode && i == A_CHG && cmd == 0xb7 &&
	    (att_mode == 1) == (rw == I2C_SMBUS_READ) &&
	    (!att_n || att_t[att_n - 1] != jiffies) && att_n < 512)
		att_t[att_n++] = jiffies;
	if (i == A_CHG && cmd == 0xb7 && rw == I2C_SMBUS_READ)
		rd_c00++;
	if (trace_s2 && M_HAS_STRAY && np.armed_otg && i == A_CHG && cmd == 0xb7 &&
	    rw == I2C_SMBUS_READ && !c00_first_seen) {
		c00_first_seen = 1;	/* s2: the stray check, left out of the trace */
	} else {
	trace_xfers++;
	poll_xfers++;
	tr(((unsigned long long)addr << 24) | ((unsigned long long)(u8)rw << 16) | ((unsigned long long)cmd << 8) | (rw == I2C_SMBUS_WRITE ? d->byte : 0));
	}
	if (rw == I2C_SMBUS_READ) {
		if (dead_rd[i] || fail_rd[i]) {
			if (!dead_rd[i])
				fail_rd[i]--;
			if (i == A_CHG && cmd == 0xb7)
				inst_faulted = 1;	/* s4 */
			return -EIO;
		}
		d->byte = reg[i][cmd];
		if (i == A_USBC && cmd == 0x02 && (d->byte & 0x80) && model_hook_on() &&
		    s9p_muic_global && s9p_muic_global->tc) {
			hook_cmd_consumed++;
			consumed_win[0] = reg[i][0x51];
			consumed_win[1] = reg[i][0x52];
			gen_of[(consumed_win[0] << 8) | consumed_win[1]] = model_gen;
		}
		if (i == A_USBC && cmd == 0x04 && (d->byte & 0x80) && model_hook_on() &&
		    s9p_muic_global && s9p_muic_global->tc) {
			hook_pd_consumed++;
			consumed_pd = reg[i][0x0c];
			pd_gen_of[consumed_pd & 0xff] = model_gen;
		}
		if (i == A_USBC && cmd >= 0x02 && cmd <= 0x05)
			reg[i][cmd] = 0;	/* clear on read */
		/* only CCStat 0 "no connection" is a disconnect (R2-S3) */
		if (i == A_USBC && cmd == 0x0a && (d->byte & 7) == 0) {
			disc_seen[0] = disc_seen[1] = disc_seen[2] = 1;
			hold_cancel_ok = 1;
		}
		if (i == A_USBC && cmd == 0x0a && (d->byte & 7) == 1)
			hold_sink_seen = 1;
		if (i == A_USBC && cmd == 0x0a && (d->byte & 7) <= 2)
			last_usb_cc = d->byte & 7;
		if (i == A_USBC && cmd == 0x0c && d->byte == 0x1d)
			hold_cancel_ok = 1;	/* PR_Swap to source */
		if (i == A_USBC && cmd == 0x0b)
			rd_cc1++;
		/* int15: the battery RMW lands here, or after the driver's unlock */
		if (i == A_CHG && cmd == 0xb7 && bat_pending) {
			if (bat_nolock || !s9p_chg_cnfg00_lock.locked)
				bat_rmw();
			else
				bat_deferred = 1;	/* waits for the lock */
		}
		/* s1b: the charger side's CNFG_02 RMW lands here, or after the unlock */
		if (i == A_CHG && cmd == 0xb9 && cc_pending) {
			if (cc_at > 1)
				cc_at--;
			else if (cc_nolock || !s9p_chg_cnfg00_lock.locked)
				cc_rmw();
			else
				cc_at = 0;	/* waits for the lock */
		}
		return 0;
	}
	if (fail_wr[i][cmd]) {
		fail_wr[i][cmd]--;
		if (i == A_CHG && cmd == 0xb7)
			inst_faulted = 1;	/* s4 */
		return -EIO;
	}
	wr_count[i]++;
	wr_reg[i][cmd]++;
	reg[i][cmd] = d->byte;
	return 0;
}

int i2c_smbus_read_byte_data(const struct i2c_client *c, u8 r)
{
	union i2c_smbus_data d;
	int ret = i2c_smbus_xfer(c->adapter, c->addr, 0, I2C_SMBUS_READ, r, I2C_SMBUS_BYTE_DATA, &d);

	return ret ? ret : d.byte;
}
/* the int10 CONTROL1 opcode path: not counted as a gated write */
int i2c_smbus_write_byte_data(const struct i2c_client *c, u8 r, u8 v)
{
	trace_xfers++;
	poll_xfers++;
	tr(0x25570000ULL | ((unsigned long long)r << 8) | v);
	if (c->addr == 0x25 && r == 0x41) {	/* AP_DATAOUT32: ends the opcode */
		if (ctrl1_fail > 0) {
			ctrl1_fail--;
			return -EIO;
		}
		ctrl1_writes++;
		mcu_ctrl1 = 1;
		/* int15 hook: the MCU answers in AP_DATAIN and latches APCmdResI */
		mcu_cmd_done(reg[A_USBC][0x21], reg[A_USBC][0x22]);
	}
	return 0;
}
int i2c_smbus_write_i2c_block_data(const struct i2c_client *c, u8 r, u8 l, const u8 *v)
{
	int i;

	trace_xfers++;
	poll_xfers++;
	tr(0x25420000ULL | ((unsigned long long)r << 8) | l);
	for (i = 0; i < l; i++) {
		tr(v[i]);
		reg[A_USBC][(u8)(r + i)] = v[i];	/* AP_DATAOUT0.. */
	}
	return 0;
}
/* int15 hook: AP_DATAIN0.. as the MCU left it */
int i2c_smbus_read_i2c_block_data(const struct i2c_client *c, u8 r, u8 l, u8 *v)
{
	trace_xfers++;
	poll_xfers++;
	tr(0x25520000ULL | ((unsigned long long)r << 8) | l);
	if (r == 0x51 && l == 32)
		poll_win++;	/* the hook window (the path switch reads 4) */
	if (dead_rd[A_USBC] || fail_blk) {
		if (fail_blk)
			fail_blk--;
		return -EIO;
	}
	memcpy(v, &reg[A_USBC][r], l);
	return l;
}

/* dwc3 role switch: the mode work runs 150 ms after a request */
struct usb_role_switch { enum usb_role actual, desired; long apply_at; int fail_host, fail_device; };
static struct usb_role_switch sw0;
static int sw_avail;

static void dwc3_tick(void)
{
	if (sw0.apply_at < 0 || (long)(jiffies - sw0.apply_at) < 0)
		return;
	sw0.apply_at = -1;
	if (sw0.desired == sw0.actual)
		return;
	if (sw0.desired == USB_ROLE_HOST)
		sw0.actual = sw0.fail_host ? (sw0.fail_device ? USB_ROLE_NONE : USB_ROLE_DEVICE) : USB_ROLE_HOST;
	else
		sw0.actual = sw0.fail_device ? USB_ROLE_NONE : USB_ROLE_DEVICE;
}
struct usb_role_switch *usb_role_switch_get(struct device *d) { return sw_avail ? &sw0 : ERR_PTR(-517); }
void usb_role_switch_put(struct usb_role_switch *s) { }
int usb_role_switch_set_role(struct usb_role_switch *s, enum usb_role r)
{
	s->desired = r;
	s->apply_at = jiffies + 150;
	return 0;
}
enum usb_role usb_role_switch_get_role(struct usb_role_switch *s) { return s->actual; }

/* cpufreq QoS, wakeup source, irq */
static struct cpufreq_policy pol0;
static int pol_avail = 1, qos_fail, qos_active;
struct cpufreq_policy *cpufreq_cpu_get(unsigned int cpu) { return pol_avail ? &pol0 : NULL; }
int freq_qos_add_request(struct freq_constraints *c, struct freq_qos_request *r, enum freq_qos_req_type t, int v)
{
	if (qos_fail)
		return -EINVAL;
	assert(!r->active);
	r->active = 1;
	qos_active++;
	return 1;
}
int freq_qos_remove_request(struct freq_qos_request *r)
{
	assert(r->active);
	r->active = 0;
	qos_active--;
	return 0;
}
static struct wakeup_source ws0;
struct wakeup_source *wakeup_source_register(struct device *d, const char *n) { memset(&ws0, 0, sizeof(ws0)); return &ws0; }
void __pm_stay_awake(struct wakeup_source *w) { w->active = 1; }
void __pm_relax(struct wakeup_source *w) { w->active = 0; }
int request_threaded_irq(unsigned int irq, irq_handler_t h, irq_handler_t t, unsigned long f, const char *n, void *d)
{
	if (glitch_ccm)
		reg[A_USBC][0x0f] ^= 0x02;	/* int15: a mask changed behind the driver */
	if (fail_wr_pending_ccm) {
		fail_wr[A_USBC][0x0f] = fail_wr_pending_ccm;
		fail_wr_pending_ccm = 0;
	}
	return 0;
}
void free_irq(unsigned int irq, void *d) { }
int enable_irq_wake(unsigned int irq) { return 0; }
int disable_irq_wake(unsigned int irq) { return 0; }
void disable_irq_nosync(unsigned int irq) { }

static struct device_node np;
bool of_property_read_bool(const struct device_node *n, const char *name)
{
	if (!strcmp(name, "samsung,typec-roles")) return n->typec;
#if M_HAS_GATE
	if (!strcmp(name, "samsung,g-otg-armed"))
		gate_at_dt = exynos9810_max77705_otg_gate_state();
#endif
	if (!strcmp(name, "samsung,g-otg-armed")) return n->armed_otg;
	if (!strcmp(name, "samsung,g-usbc-irq-armed")) return n->armed_irq;
	if (!strcmp(name, "samsung,otg-selftest")) return n->selftest;
	return false;
}
int of_property_read_u32(const struct device_node *n, const char *name, u32 *v)
{
	if (!strcmp(name, "samsung,otg-cpu-max-khz")) { *v = n->cpu_max; return 0; }
	return -EINVAL;
}
int of_irq_get(struct device_node *n, int i) { return 50; }

void mutex_lock(struct mutex *m) { assert(!m->locked); m->locked = 1; }
void mutex_unlock(struct mutex *m)
{
	assert(m->locked);
	m->locked = 0;
#ifndef MODEL_NO_HOOK
	if (inj_mode && T && m == &T->lock && T->hk_qn > 0) {
		int mode = inj_mode;

		inj_mode = 0;
		inj_run(mode);
	}
#endif
	if (m == &s9p_chg_cnfg00_lock && bat_pending && bat_deferred)
		bat_rmw();	/* int15: the battery waited for the lock */
	if (m == &s9p_chg_cnfg00_lock && cc_pending && cc_at == 0)
		cc_rmw();	/* s1b: the charger side waited for the lock */
}
void msleep(unsigned int ms) { jiffies += ms; }

bool mod_delayed_work(struct workqueue_struct *q, struct delayed_work *w, unsigned long d) { w->due = jiffies + d; return true; }
bool schedule_delayed_work(struct delayed_work *w, unsigned long d) { w->due = jiffies + d; return true; }
bool cancel_delayed_work(struct delayed_work *w) { w->due = -1; return true; }
bool cancel_delayed_work_sync(struct delayed_work *w) { w->due = -1; return true; }

/* ---------------- harness ---------------- */
static struct i2c_adapter adap0;
static struct i2c_client cl;
static struct s9p_muic *M;
static int prev_latch[3];
static int prev_hold;
static unsigned long prev_until;
static const char *scen;

#define CHECK(c) do { if (!(c)) { printf("FAIL [%s] poll %d t=%lu: %s (line %d)\n", scen, polls, jiffies, #c, __LINE__); exit(1); } } while (0)

static long cov_otg;
static long cov_uicm;	/* int15 hook: polls with APCmdResI unmasked */
static long cov_vbus, cov_ovc, cov_lost, cov_fault, cov_comm, cov_hostfail, cov_timed, cov_edge, cov_pending, cov_none;
static void check(void)
{
	int lat[3] = { T->ovc, T->lost, T->fault }, i;
	bool hw_on = (reg[A_CHG][0xb7] & 0x0a) == 0x0a;

	if (!np.armed_otg)
		CHECK(wr_count[A_CHG] == 0);
	if (!np.armed_irq)
		CHECK(wr_count[A_TOP] == 0 && wr_count[A_USBC] == 0);
	/*
	 * s2 (R2-S6), with no write_faults exemption: a boost on the charger
	 * without a session of the driver is one being switched off (G-OTG
	 * open: stray) or, with G-OTG closed, the one found at boot, untouched.
	 * Only a session whose boost a charger reset or an injected write
	 * failure took away may be on in the driver and off on the charger.
	 */
	if (hw_on && !T->vbus_on)
		CHECK(np.armed_otg ? (M_STRAY(T) || M_PENDING(T)) : boot_boost);
	if (!np.armed_otg)
		CHECK(!T->vbus_on && hw_on == boot_boost);
	/* s4: or its off failed and waits for the backoff (driver on, charger off: the safe side) */
	if (T->vbus_on && !write_faults && !M_BO_FAILS(T))
		CHECK(hw_on);
	if (T->vbus_on) {
		CHECK(ws0.active);
		if (np.cpu_max)
			CHECK(qos_active == 1);
	}
	if (T->vbus_on && !write_faults && !M_BO_FAILS(T))	/* s4: off backed off */
		CHECK(!T->ovc && !T->lost && !T->fault && T->hold == TC_HOLD_NONE &&
		      T->pr_src && !T->comm_lost && T->attached);
	if (!T->vbus_on && T->hold != TC_HOLD_TIMED && !M_STRAY(T) && !M_PENDING(T))
		CHECK(!ws0.active);
	/*
	 * s2/s3 (R2-S6, R3-S9): a boost found on, or not yet ruled out, holds
	 * the wakeup source, is VBUS for the arbiter and admits no session
	 */
	if (M_STRAY(T) || M_PENDING(T))
		CHECK(ws0.active && !T->vbus_on && exynos9810_max77705_otg_host_cached() == 1);
#if M_HAS_GATE
	CHECK(exynos9810_max77705_otg_gate_state() == (np.armed_otg ? 1 : 0));
#endif
#if M_HAS_S4
	CHECK(model_sysfs_files == (np.armed_otg ? 1 : 0));	/* s4: only with G-OTG armed */
#endif
	/*
	 * int15: the CNFG_00 lock is free between polls and no RMW loses the
	 * battery's CHG bit; no boost before the trial self-test, during a
	 * system sleep entry or while the port reports water; CC_STATUS1 is
	 * read by the USB-C part only with G-OTG open (or by the self-test).
	 */
	CHECK(!s9p_chg_cnfg00_lock.locked);
	CHECK((reg[A_CHG][0xb7] & 1) == bat_chg);
	/* s1b: CNFG_02 5:0 = the charger side's last write; 7:6 = what the OTG side wants */
	CHECK((reg[A_CHG][0xb9] & 0x3f) == cc_want);
	if (!T->wr_ilim)
		CHECK((reg[A_CHG][0xb9] & 0xc0) == (init_chg[0xb9] & 0xc0));
	if (T->vbus_on && !write_faults)
		CHECK((reg[A_CHG][0xb9] & 0xc0) == 0x40);
	if (T->st_pending || T->sleeping)
		CHECK(!T->vbus_on && !hw_on);
	if (T->water)
		CHECK(!T->vbus_on);
	if (!np.armed_otg && !np.selftest)
		CHECK(rd_cc1 == rd_cc1_probe);
	CHECK(qos_active == (T->qos_on ? 1 : 0));
	/*
	 * int13: the sleep arbiter's read (veto "otg-host"): host whenever
	 * VBUS is on, dwc3 host is requested or dwc3 reports host.
	 */
	{
		int oh = exynos9810_max77705_otg_host();

		CHECK(oh == 0 || oh == 1);
		if (T->vbus_on || T->role_req == USB_ROLE_HOST || sw0.actual == USB_ROLE_HOST)
			CHECK(oh == 1);
		/* r1 (Sol R1-S1): the syscore cache is the published state */
		CHECK(exynos9810_max77705_otg_host_cached() == tc_host_state(T));
		if (T->vbus_on || T->role_req == USB_ROLE_HOST)
			CHECK(exynos9810_max77705_otg_host_cached() == 1);
		cov_otg += oh;
	}
	cov_vbus += T->vbus_on; cov_ovc += T->ovc; cov_lost += T->lost; cov_fault += T->fault;
	cov_comm += T->comm_lost; cov_hostfail += T->host_failed; cov_timed += T->hold == TC_HOLD_TIMED;
	cov_edge += T->hold == TC_HOLD_EDGE; cov_pending += tc_otg_fields_pending(T); cov_none += sw0.actual == USB_ROLE_NONE;
	for (i = 0; i < 3; i++) {
		if (prev_latch[i] && !lat[i])
			CHECK(disc_seen[i]);	/* S3: only an observed disconnect clears */
		if (!prev_latch[i] && lat[i])
			disc_seen[i] = 0;
		prev_latch[i] = lat[i];
	}
	/*
	 * R2-S6: a PD hold ends only at a disconnect, at a PR_Swap to source,
	 * at a sink -> source edge (edge hold) or at its deadline (timed hold).
	 */
	if (prev_hold != TC_HOLD_NONE && T->hold == TC_HOLD_NONE) {
		if (prev_hold == TC_HOLD_EDGE)
			CHECK(hold_cancel_ok || hold_sink_seen);
		else
			CHECK(hold_cancel_ok || (long)(jiffies - prev_until) >= 0);
	}
	if (T->hold != TC_HOLD_NONE && (T->hold != prev_hold || T->hold_until != prev_until))
{
		/* a new hold: set while sink, the next SOURCE is an edge */
		hold_cancel_ok = 0;
		hold_sink_seen = last_usb_cc == 1;
	}
	prev_hold = T->hold;
	prev_until = T->hold_until;
#ifndef MODEL_NO_HOOK
	/*
	 * int15 hook: nothing held or queued between polls; every APCmdResI and
	 * PDMsgI read while a consumer was registered was delivered exactly once;
	 * UIC_INT_M is its boot value unless a restore is owed, APCmdResI
	 * unmasked only as requested, never written without a cmd_irq consumer
	 * and G-USBC-IRQ.
	 */
	cov_uicm += T->uicm_on;
	CHECK(!s9p_hook_lock.locked && !s9p_hook_task && !T->hk_qlock.locked && T->hk_qn == 0);
	/* s1: delivered + discarded (registration changed) == read under a consumer */
	CHECK(ev_cmd_delivered - b_cmd_del + (long)M_STALE_CMD(T) == hook_cmd_consumed - b_cmd_con &&
	      ev_pd_delivered - b_pd_del + (long)M_STALE_PD(T) == hook_pd_consumed - b_pd_con);
#ifndef MODEL_OLD_S1
	CHECK(s9p_hook_gen == model_gen);
	/* s1 (R1-S4): after a self-test FAIL no boost and no interrupt this boot */
	if (T->st_failed)
		CHECK(!T->vbus_on && (!vbus_hw() || M_STRAY(T) || M_PENDING(T) || !np.armed_otg) && !T->irq_on && !T->uicm_on && !T->irq_pending);
#endif
	if (!T->pend_uicm)
		CHECK(reg[A_USBC][0x0e] == init_usbc[0x0e] && !T->uicm_on);
	if (T->uicm_on)
		CHECK(!(reg[A_USBC][0x0e] & 0x80) &&
		      (reg[A_USBC][0x0e] | 0x80) == (T->sv_uic_int_m | 0x80));
	if (!ever_cmd_irq || !np.armed_irq)
		CHECK(wr_reg[A_USBC][0x0e] == 0);
#endif
}

static void run(unsigned long ms)
{
	unsigned long end = jiffies + ms;

	for (;;) {
		struct delayed_work *w = NULL;

		if (T->work.due >= 0)
			w = &T->work;
		if (T->idle.due >= 0 && (!w || T->idle.due < w->due))
			w = &T->idle;
		CHECK(w);	/* the poll is always scheduled */
		if (w->due > (long)end)
			break;
		if ((long)w->due > (long)jiffies)
			jiffies = w->due;
		dwc3_tick();
		w->due = -1;
		poll_xfers = poll_win = 0;
		tr(((unsigned long long)(w == &T->work ? 1 : 2) << 40) | (jiffies - inst_t0));
		w->work.fn(&w->work);
		polls++;
		if (rec_on && rec_n < REC_MAX) {
			rec_j[rec_n] = jiffies - rec_t0;
			rec_x[rec_n] = poll_xfers - poll_win;
			rec_n++;
		}
		check();
	}
	jiffies = end;
	dwc3_tick();
}

static void start(const char *name, int otg, int irq, u32 cpu_max)
{
	scen = name;
	hw_reset();
	memset(&sw0, 0, sizeof(sw0));
	sw0.actual = USB_ROLE_DEVICE;
	sw0.desired = USB_ROLE_DEVICE;
	sw0.apply_at = -1;
	sw_avail = 1;
	pol_avail = 1;
	qos_fail = 0;
	qos_active = 0;
	memset(&np, 0, sizeof(np));
	np.typec = 1;
	np.armed_otg = otg;
	np.armed_irq = irq;
	np.cpu_max = cpu_max;
	np.selftest = next_selftest;
	inj_mode = 0;
	next_selftest = 0;
	memset(&cl, 0, sizeof(cl));
	cl.addr = 0x25;
	cl.adapter = &adap0;
	cl.dev.of_node = &np;
	memset(prev_latch, 0, sizeof(prev_latch));
	prev_hold = TC_HOLD_NONE;
	prev_until = 0;
	hold_cancel_ok = hold_sink_seen = 0;
	last_usb_cc = 0;
	polls = 0;
	st_pass = st_fail = st_blocked = st_closed_found = st_given_up = 0;
	st_line[0] = 0;
	if (pre_probe) {
		pre_probe();
		pre_probe = NULL;
	}
	CHECK(s9p_muic_probe(&cl) == 0);
	rd_cc1_probe = rd_cc1;
	inst_bases();
	M = i2c_get_clientdata(&cl);
	T = M->tc;
	CHECK(T);
	if (irq && !glitch_ccm && !late_owner_start)
		CHECK(T->irq_on && reg[A_TOP][0x23] == 0xf7 && reg[A_USBC][0x0f] == 0xfe && reg[A_USBC][0x10] == 0x5f);
	late_owner_start = 0;
	run(50);
}

static void heal(void)
{
	memset(fail_rd, 0, sizeof(fail_rd));
	memset(dead_rd, 0, sizeof(dead_rd));
	memset(fail_wr, 0, sizeof(fail_wr));
	write_faults = 0;
	sw0.fail_host = sw0.fail_device = 0;
	pol_avail = 1;
	qos_fail = 0;
	reg[A_CHG][0xb5] = 0;
	fail_blk = 0;
}

static void settled(const char *why)
{
	CHECK((reg[A_CHG][0xb7] & 0x0a) == 0);
	CHECK((reg[A_CHG][0xb9] & 0xc0) == (init_chg[0xb9] & 0xc0) && (reg[A_CHG][0xb9] & 0x3f) == cc_want &&
	      reg[A_CHG][0xbf] == init_chg[0xbf] &&
	      reg[A_CHG][0xc3] == init_chg[0xc3]);
	CHECK(sw0.actual == USB_ROLE_DEVICE);
	CHECK(!T->vbus_on && !tc_otg_fields_pending(T) && !ws0.active && !qos_active);
}

static void teardown(void)
{
	s9p_muic_remove(&cl);
#if M_HAS_GATE
	CHECK(exynos9810_max77705_otg_gate_state() == -EAGAIN);	/* s3: unbound */
#endif
	CHECK(!ws0.active && !qos_active);
	free(T);
	free(M);
	T = NULL;
}

static int vbus_hw(void) { return (reg[A_CHG][0xb7] & 0x0a) == 0x0a; }

/* ---------------- scenarios ---------------- */
static void s_gate_closed(void)
{
	start("gate closed: host with a self-powered device", 0, 0, 1690000);
	hw_cc(2, 1); run(3000);
	CHECK(sw0.actual == USB_ROLE_HOST && !vbus_hw());
	hw_cc(0, 0); run(3000);
	settled("detach");
	hw_cc(1, 0); run(3000);
	CHECK(sw0.actual == USB_ROLE_DEVICE);
	hw_cc(0, 0); run(1000);
	teardown();
}

static void s_basic(void)
{
	start("G-OTG: session on/off, fields restored", 1, 0, 1690000);
	hw_cc(2, 1); run(3000);
	CHECK(vbus_hw() && sw0.actual == USB_ROLE_HOST);
	CHECK(reg[A_CHG][0xb9] == 0x40 && (reg[A_CHG][0xbf] & 3) == 0 && (reg[A_CHG][0xc3] & 1));
	CHECK(qos_active == 1 && ws0.active);
	hw_cc(0, 0); run(3000);
	settled("detach");
	teardown();
}

static void s_latches(void)
{
	start("S3: latches survive swaps, re-attach and comm loss", 1, 0, 1690000);
	hw_cc(2, 1); run(1000);
	CHECK(vbus_hw());
	reg[A_CHG][0xb5] = 1; run(300);		/* overcurrent */
	CHECK(!vbus_hw() && T->ovc);
	reg[A_CHG][0xb5] = 0;
	hw_pdmsg(0x1b); run(300); hw_pdmsg(0x1d); run(500);	/* swap to sink and back */
	CHECK(!vbus_hw() && T->ovc);
	hw_cc(1, 1); hw_cc(2, 1); run(500);	/* change and back between polls */
	CHECK(!vbus_hw() && T->ovc);
	dead_rd[A_USBC] = 1; run(1000);		/* communication loss */
	CHECK(T->comm_lost && sw0.actual == USB_ROLE_DEVICE && T->ovc);
	dead_rd[A_USBC] = 0; run(1000);
	CHECK(!vbus_hw() && T->ovc && !T->comm_lost);
	hw_cc(0, 0); run(600);			/* observed disconnect */
	CHECK(!T->ovc);
	hw_cc(2, 1); run(1000);
	CHECK(vbus_hw());
	hw_cc(0, 0); run(3000);
	settled("end");
	teardown();
}

static void s_pd(void)
{
	start("S6: hard reset / response timeout / Get_Vbus_turn_off", 1, 0, 1690000);
	hw_cc(2, 1); run(1000);
	CHECK(vbus_hw());
	hw_pdmsg(0x16); run(150);
	CHECK(!vbus_hw() && T->hold == TC_HOLD_TIMED && ws0.active);
	run(800);
	CHECK(vbus_hw() && T->hold == TC_HOLD_NONE);
	hw_pdmsg(0x19); run(150);
	CHECK(!vbus_hw());
	hw_cc(0, 0); run(1000);			/* detach during the hold */
	CHECK(!vbus_hw() && T->hold == TC_HOLD_NONE && !ws0.active);
	hw_cc(2, 1); run(1000);
	CHECK(vbus_hw());
	hw_pdmsg(0x06); run(150);
	CHECK(!vbus_hw());
	run(900);
	CHECK(vbus_hw());
	hw_pdmsg(0x18); run(2000);		/* Get_Vbus_turn_off */
	CHECK(!vbus_hw() && T->hold == TC_HOLD_EDGE);
	hw_cc(1, 1); run(300); hw_cc(2, 1); run(500);	/* next source edge */
	CHECK(vbus_hw());
	hw_pdmsg(0x16); run(150);
	reg[A_CHG][0xb5] = 1; run(1000);	/* hold expires, overcurrent at return */
	reg[A_CHG][0xb5] = 0;
	hw_cc(0, 0); run(3000);
	settled("end");
	teardown();
}

static void s_retry_off(void)
{
	start("S1: failed boost off retried (with the s4 backoff)", 1, 0, 1690000);
	hw_cc(2, 1); run(1000);
	CHECK(vbus_hw());
	write_faults = 1;
	fail_wr[A_CHG][0xb7] = 3 * 5;	/* five tc_xupdate attempts fail: 0, .5, 1.5, 3.5, 7.5 s */
	hw_cc(0, 0); run(1000);
#if M_HAS_S4
	CHECK(vbus_hw() && T->vbus_on && ws0.active);	/* s4: still backing off */
#endif
	run(20000);
	write_faults = 0;
	settled("after retries");
	teardown();
}

static void s_snapshot(void)
{
	start("S2: pending restore keeps the original snapshot", 1, 0, 1690000);
	hw_cc(2, 1); run(1000);
	write_faults = 1;
	fail_wr[A_CHG][0xbf] = 3 * 4;		/* FSW restore fails 4 times */
	hw_cc(0, 0); run(200);
	CHECK(T->wr_fsw);
	hw_cc(2, 1); run(200);			/* new session while pending */
	run(3000);
	write_faults = 0;
	CHECK(vbus_hw());
	hw_cc(0, 0); run(3000);
	settled("end");
	teardown();
}

static void s_dwc3(void)
{
	start("S4: dwc3 host init failure -> device, given up", 1, 0, 1690000);
	sw0.fail_host = 1;
	hw_cc(2, 1); run(12000);
	CHECK(T->host_failed && sw0.actual == USB_ROLE_DEVICE && sw0.desired == USB_ROLE_DEVICE);
	sw0.fail_host = 0;
	reg[A_USBC][0x0d] = 0; run(600);	/* data role UFP: host may be tried again */
	reg[A_USBC][0x0d] = 0x80; run(3000);
	CHECK(sw0.actual == USB_ROLE_HOST);
	sw0.fail_device = 1;
	hw_cc(0, 0); run(5000);
	CHECK(sw0.actual == USB_ROLE_NONE);	/* device keeps being re-requested */
	sw0.fail_device = 0; run(5000);
	settled("end");
	teardown();
}

static void s_monitor(void)
{
	start("S7: unreadable charger monitor -> latched off", 1, 0, 1690000);
	hw_cc(2, 1); run(1000);
	CHECK(vbus_hw());
	write_faults = 1;	/* the off path cannot read either */
	dead_rd[A_CHG] = 1; run(1000);
	CHECK(T->fault && T->vbus_on);
	dead_rd[A_CHG] = 0; run(5000);	/* s4: the next backed-off attempt */
	write_faults = 0;
	CHECK(!vbus_hw() && T->fault);
	hw_cc(0, 0); run(3000);
	settled("end");
	teardown();
}

static void s_qos(void)
{
	start("S9: no cpu cap -> boost deferred", 1, 0, 1690000);
	pol_avail = 0;
	hw_cc(2, 1); run(2000);
	CHECK(!vbus_hw() && !T->fault);
	pol_avail = 1; run(500);
	CHECK(vbus_hw() && qos_active == 1);
	hw_cc(0, 0); run(2000);
	settled("end");
	teardown();
}

static void s_teardown(void)
{
	start("S8: teardown restores masks and fields, bounded", 1, 1, 1690000);
	hw_cc(2, 1); run(1000);
	CHECK(vbus_hw());
	s9p_muic_remove(&cl);
	CHECK(!vbus_hw() && reg[A_TOP][0x23] == init_top[0x23] &&
	      reg[A_USBC][0x0f] == init_usbc[0x0f] && reg[A_USBC][0x10] == init_usbc[0x10]);
	CHECK((reg[A_CHG][0xb9] & 0xc0) == (init_chg[0xb9] & 0xc0) && (reg[A_CHG][0xb9] & 0x3f) == cc_want &&
	      !ws0.active && !qos_active);
	free(T); free(M);

	start("S8: teardown with a dead charger gives up after bounded tries", 1, 1, 1690000);
	hw_cc(2, 1); run(1000);
	write_faults = 1;
	dead_rd[A_CHG] = 1;
	fail_wr[A_TOP][0x23] = 1000;
	{
		unsigned long t0 = jiffies;

		s9p_muic_remove(&cl);
		CHECK(jiffies - t0 < 1000);
	}
	CHECK(!ws0.active && !qos_active && T->pend_intsrc && !T->pend_ccm);
	free(T); free(M);
}

/* ---------------- int15 hook: the consumer ---------------- */
#ifndef MODEL_NO_HOOK
struct mcons {
	struct exynos9810_max77705_usbc_consumer c;
	long n, cmd, pd;
	int last_pd, last_len;
	u8 last_res[2];
	int action;	/* 1 unregister self, 2 unregister self + register C2, 3 register again (-EBUSY) */
	unsigned long reg_gen;	/* s1: model_gen of its registration */
};
static struct mcons C1, C2;

/* s1: register/unregister, tracking the registration generation */
static int mreg(const struct exynos9810_max77705_usbc_consumer *c)
{
	int ret = exynos9810_max77705_usbc_register(c);

	if (!ret) {
		model_gen++;
		((struct mcons *)c->data)->reg_gen = model_gen;
	}
	return ret;
}

static void munreg(const struct exynos9810_max77705_usbc_consumer *c)
{
	int was = c && s9p_hook == c;

	exynos9810_max77705_usbc_unregister(c);
	if (was)
		model_gen++;
}

/* s1: what another thread does between a poll's unlock and its dispatch */
static void inj_run(int mode)
{
	if (mode == 1) {		/* the registered one replaced by the other */
		struct mcons *o = s9p_hook == &C2.c ? &C1 : &C2;

		munreg(o == &C1 ? &C2.c : &C1.c);
		CHECK(mreg(&o->c) == 0);
	} else if (mode == 3) {	/* C1 unregistered */
		munreg(&C1.c);
	} else if (mode == 2) {	/* a second poll (IRQ thread) queues behind */
		mcu_cmd_done(0x61, 0x02);
		tc_poll(T);
	}
}

static void mcb(const struct exynos9810_max77705_usbc_event *ev, void *data)
{
	struct mcons *k = data;

	/* process context, only the dispatch lock held, never an owner lock */
	CHECK(s9p_hook_lock.locked && s9p_hook_task == current && s9p_hook == &k->c);
	CHECK(!T->lock.locked && !M->cmd_lock.locked && !M->poll_lock.locked &&
	      !s9p_muic_global_lock.locked && !s9p_chg_cnfg00_lock.locked);
	CHECK(ev->uic_int | ev->cc_int | ev->pd_int | ev->vdm_int);
	k->n++;
	ev_delivered++;
	if (ev->uic_int & EXYNOS9810_MAX77705_UIC_APCMDRESI) {
		k->cmd++;
		ev_cmd_delivered++;
		k->last_len = ev->cmd_len;
		if (ev->cmd_len > 0) {
			int i;

			CHECK(ev->cmd_len == EXYNOS9810_MAX77705_CMD_RESULT_LEN);
			/* s1: read under this very registration (never an earlier one) */
			CHECK(gen_of[(ev->cmd_result[0] << 8) | ev->cmd_result[1]] == k->reg_gen);
			for (i = 2; i < 32; i++)
				CHECK(ev->cmd_result[i] == (u8)(ev->cmd_result[0] ^ (u8)(i * 7)));
			memcpy(k->last_res, ev->cmd_result, 2);
		} else {
			CHECK(ev->cmd_len < 0);
		}
	} else {
		CHECK(ev->cmd_len == 0);
	}
	if (ev->pd_int & EXYNOS9810_MAX77705_PD_PDMSGI) {
		k->pd++;
		ev_pd_delivered++;
		CHECK((ev->failed & 0x10) ? ev->pd_msg == -1 :
		      (ev->pd_msg >= 0 && pd_gen_of[ev->pd_msg & 0xff] == k->reg_gen));
		k->last_pd = ev->pd_msg;
	} else {
		CHECK(ev->pd_msg == -1);
	}
	switch (k->action) {
	case 1:
		k->action = 0;
		munreg(&k->c);
		CHECK(!s9p_hook && !model_hook_on());
		break;
	case 2:
		k->action = 0;
		munreg(&k->c);
		CHECK(mreg(&C2.c) == 0 && s9p_hook == &C2.c);
		break;
	case 3:
		k->action = 0;
		CHECK(mreg(&k->c) == -EBUSY);
		CHECK(mreg(&C2.c) == -EBUSY);
		break;
	}
}

static void cons_init(int cmd_irq)
{
	memset(&C1, 0, sizeof(C1));
	memset(&C2, 0, sizeof(C2));
	C1.c.event = C2.c.event = mcb;
	C1.c.data = &C1;
	C2.c.data = &C2;
	C1.c.cmd_irq = C2.c.cmd_irq = cmd_irq;
	if (cmd_irq)
		ever_cmd_irq = 1;
}

static void hook_off(void)
{
	munreg(&C1.c);
	munreg(&C2.c);
	CHECK(!s9p_hook && !model_hook_on() && !s9p_hook_cmd_irq);
}
#endif
static unsigned int rnd_state = 1;
static unsigned int rnd(unsigned int n)
{
	rnd_state = rnd_state * 1103515245u + 12345u;
	return (rnd_state >> 16) % n;
}

static void s_storm_ex(int seed, int hook)
{
	static char name[64];
	int i;

	rnd_state = seed;
	snprintf(name, sizeof(name), "%sstorm seed %d", hook ? "hook " : "", seed);
#ifndef MODEL_NO_HOOK
	if (hook)
		cons_init(0);
#endif
	start(name, rnd(4) != 0, rnd(2), rnd(3) ? 1690000 : 0);
	scen = name;
	for (i = 0; i < 400; i++) {
		switch (rnd(hook ? 24 : 16)) {
		case 0: hw_cc(2, 1); break;
		case 1: hw_cc(1, 0); break;
		case 2: hw_cc(1, 1); break;
		case 3: case 4: hw_cc(0, 0); break;
		case 5: { static const u8 m[] = { 0x06, 0x16, 0x18, 0x19, 0x1a, 0x1b, 0x1d, 0x01 };
			  hw_pdmsg(m[rnd(8)]); break; }
		case 6: reg[A_CHG][0xb5] = rnd(2); break;
		case 7: if (vbus_hw()) reg[A_CHG][0xb7] &= ~0x0a; break;	/* charger reset */
		case 8: fail_rd[A_USBC] = rnd(12); break;
		case 9: write_faults = 1; fail_rd[A_CHG] = rnd(9); break;
		case 10: write_faults = 1; fail_wr[A_CHG][0xb7 + 2 * rnd(7)] = rnd(9); break;
		case 11: sw0.fail_host = rnd(2); break;
		case 12: pol_avail = rnd(4) != 0; break;
		case 13: reg[A_USBC][0x0d] ^= 0x80; break;
		case 14: hw_cc(3 + rnd(5), rnd(2)); break;	/* accessory/error/disabled/RFU */
		case 15: bat_pending = 1; break;	/* int15: battery CNFG_00 RMW */
#ifndef MODEL_NO_HOOK
		/* int15 hook (hook storms only: the base storms keep their sequence) */
		case 16:
			if (!s9p_hook) {
				C1.c.cmd_irq = rnd(2);
				ever_cmd_irq |= C1.c.cmd_irq;
				CHECK(mreg(&C1.c) == 0);
			}
			break;
		case 17:
			munreg(rnd(2) ? &C1.c : &C2.c);
			break;
		case 18: hw_cmd(rnd(256), rnd(256)); break;
		case 19: C1.action = rnd(4); C2.action = rnd(2); break;
		case 20: fail_blk = rnd(3); break;
		case 21:	/* an interrupt storm */
			for (int k = 0; k < 102 && T->irq_on; k++)
				tc_irq(50, T);
			break;
		case 22: inj_mode = 1 + rnd(3); break;	/* s1: change at a poll's unlock */
		case 23: cc_pending = 1; cc_at = 1 + rnd(3); break;	/* s1b: charger CNFG_02 5:0 */
#endif
		default: break;
		}
		run(rnd(1500));
	}
	heal();
#ifndef MODEL_NO_HOOK
	if (hook) {
		C1.action = C2.action = 0;
		hook_off();
	}
#endif
	hw_cc(0, 0);
	run(70000);	/* s4: a backed-off retry may be up to 60 s out */
	settled("after storm");
	teardown();
}

static void s_storm(int seed)
{
	s_storm_ex(seed, 0);
}

static void s_nonusb(void)
{
	int st;

	start("R2-S3: accessory/error/disabled/RFU keep the latches", 1, 0, 1690000);
	hw_cc(2, 1); run(1000);
	CHECK(vbus_hw());
	reg[A_CHG][0xb5] = 1; run(300);		/* overcurrent */
	CHECK(!vbus_hw() && T->ovc);
	reg[A_CHG][0xb5] = 0;
	for (st = 3; st <= 7; st++) {
		hw_cc(st, 0); run(600);
		CHECK(!vbus_hw() && T->ovc && !T->attached && sw0.actual == USB_ROLE_DEVICE);
		hw_cc(2, 1); run(600);
		CHECK(!vbus_hw() && T->ovc);	/* fails on 4c5f786eb */
	}
	hw_cc(0, 0); run(600);			/* the only disconnect */
	CHECK(!T->ovc);
	hw_cc(2, 1); run(1000);
	CHECK(vbus_hw() && sw0.actual == USB_ROLE_HOST);
	hw_cc(5, 0); run(600);			/* error without a latch: safe state */
	CHECK(!vbus_hw() && sw0.actual == USB_ROLE_DEVICE);
	hw_cc(2, 1); run(600);
	CHECK(vbus_hw());
	hw_cc(0, 0); run(3000);
	settled("end");
	teardown();
}

static void s_comm_hold(void)
{
	unsigned long until;

	start("R2-S6: PD holds survive communication loss and non-USB states", 1, 0, 1690000);
	hw_cc(2, 1); run(1000);
	CHECK(vbus_hw());
	hw_pdmsg(0x18); run(300);		/* Get_Vbus_turn_off */
	CHECK(!vbus_hw() && T->hold == TC_HOLD_EDGE);
	dead_rd[A_USBC] = 1; run(1000);
	CHECK(T->comm_lost);
	dead_rd[A_USBC] = 0; run(1000);		/* recovery, SOURCE unchanged */
	CHECK(!T->comm_lost && !vbus_hw() && T->hold == TC_HOLD_EDGE);	/* fails on 4c5f786eb */
	hw_cc(5, 0); run(300); hw_cc(2, 1); run(600);	/* error and back: no edge */
	CHECK(!vbus_hw() && T->hold == TC_HOLD_EDGE);
	hw_cc(1, 1); run(300); hw_cc(2, 1); run(600);	/* sink -> source: the edge */
	CHECK(vbus_hw() && T->hold == TC_HOLD_NONE);

	hw_pdmsg(0x16); run(120);		/* timed hold across a comm loss */
	CHECK(T->hold == TC_HOLD_TIMED && !vbus_hw());
	until = T->hold_until;
	dead_rd[A_USBC] = 1; run(400);
	dead_rd[A_USBC] = 0;
	run(until - 100 - jiffies);
	CHECK(!vbus_hw() && T->hold == TC_HOLD_TIMED);	/* not ended early */
	run(300);
	CHECK(vbus_hw() && T->hold == TC_HOLD_NONE);

	hw_pdmsg(0x19); run(120);		/* timed hold ending in a non-USB state */
	CHECK(T->hold == TC_HOLD_TIMED && ws0.active);
	hw_cc(6, 0); run(1500);
	CHECK(T->hold == TC_HOLD_NONE && !ws0.active && !vbus_hw());
	hw_cc(2, 1); run(600);
	CHECK(vbus_hw());
	hw_pdmsg(0x16); run(120);		/* timed hold, MCU unreadable throughout */
	dead_rd[A_USBC] = 1; run(1500);
	CHECK(T->hold == TC_HOLD_NONE && !ws0.active && !vbus_hw());
	dead_rd[A_USBC] = 0; run(600);
	CHECK(vbus_hw());
	hw_pdmsg(0x18); run(300);		/* edge hold, swap to sink and to source */
	hw_pdmsg(0x1b); run(300);
	CHECK(T->hold == TC_HOLD_EDGE);
	hw_pdmsg(0x1d); run(300);
	CHECK(T->hold == TC_HOLD_NONE && vbus_hw());
	hw_pdmsg(0x18); run(300);		/* edge hold, then the disconnect */
	hw_cc(0, 0); run(600);
	CHECK(T->hold == TC_HOLD_NONE);
	run(3000);
	settled("end");
	teardown();
}

/*
 * int13-fix B1: the 0x66 owner (crownlte-max77705-pmic.c) on the simulated
 * bus. owner_mode 1: bound (int13 DT), 0: no owner node (the raw hw-4
 * path), 2: in the DT but not probed yet (-EPROBE_DEFER). Its write is
 * mx_update(): gate (G-USBC-IRQ seen on the USB-C node), read, write if
 * changed (3 tries), read back.
 */
static int owner_mode = 1;

bool crownlte_max77705_pmic_present(void)
{
	return owner_mode != 0;
}

int crownlte_max77705_pmic_id(u8 *id, u8 *rev)
{
	return owner_mode == 2 ? -EPROBE_DEFER : (*id = reg[A_TOP][0x00], *rev = reg[A_TOP][0x01], 0);
}

int crownlte_max77705_pmic_read(u8 r, u8 *val)
{
	union i2c_smbus_data d;
	int ret;

	if (owner_mode == 2)
		return -EPROBE_DEFER;
	ret = i2c_smbus_xfer(&adap0, 0x66, 0, I2C_SMBUS_READ, r, I2C_SMBUS_BYTE_DATA, &d);
	if (!ret)
		*val = d.byte;
	return ret;
}

int crownlte_max77705_pmic_usbc_irq_mask(u8 mask, u8 val, u8 *before, u8 *after)
{
	union i2c_smbus_data d;
	int ret, i;

	if (owner_mode == 2)
		return -EPROBE_DEFER;
	ret = crownlte_max77705_pmic_read(0x23, before);
	if (!ret && !np.armed_irq)
		ret = -EPERM;			/* the owner's gate */
	if (!ret && ((*before & ~mask) | (val & mask)) != *before) {
		d.byte = (*before & ~mask) | (val & mask);
		for (i = 0; i < 3; i++) {
			ret = i2c_smbus_xfer(&adap0, 0x66, 0, I2C_SMBUS_WRITE, 0x23,
					     I2C_SMBUS_BYTE_DATA, &d);
			if (!ret)
				break;
		}
	}
	i = crownlte_max77705_pmic_read(0x23, after);
	if (!ret && !i && (*after & mask) != (val & mask))
		ret = -EIO;
	return ret ?: i;
}

/* the owner probes after the USB-C driver: interrupt setup waits, then arms */
static void s_owner_late(void)
{
	int saved = owner_mode;

	owner_mode = 2;
	scen = "owner_late";
	hw_reset();
	memset(&sw0, 0, sizeof(sw0));
	sw0.actual = USB_ROLE_DEVICE;
	sw0.desired = USB_ROLE_DEVICE;
	sw0.apply_at = -1;
	sw_avail = 1;
	pol_avail = 1;
	qos_fail = 0;
	qos_active = 0;
	memset(&np, 0, sizeof(np));
	np.typec = 1;
	np.armed_irq = 1;
	memset(&cl, 0, sizeof(cl));
	cl.addr = 0x25;
	cl.adapter = &adap0;
	cl.dev.of_node = &np;
	polls = 0;
	CHECK(s9p_muic_probe(&cl) == 0);
	rd_cc1_probe = rd_cc1;
	inst_bases();
	M = i2c_get_clientdata(&cl);
	T = M->tc;
	CHECK(T && T->irq_pending && !T->irq_on && !T->irq_req);
	CHECK(wr_count[A_TOP] == 0 && reg[A_TOP][0x23] == 0xff);
	run(2000);
	CHECK(T->irq_pending && !T->irq_on);	/* still waiting, polling */
	owner_mode = 1;
	run(2000);
	CHECK(!T->irq_pending && T->irq_on && reg[A_TOP][0x23] == 0xf7 &&
	      reg[A_USBC][0x0f] == 0xfe && reg[A_USBC][0x10] == 0x5f);
	s9p_muic_remove(&cl);
	CHECK(reg[A_TOP][0x23] == 0xff && reg[A_USBC][0x0f] == init_usbc[0x0f]);
	free(T);
	free(M);
	owner_mode = saved;
}

/* ---------------- eff-2: the path-switch poll ---------------- */
static int path_polls;

static void path_inv(void)
{
	if (M->polls_stopped || s9p_muic_poll_ms <= 0) {
		CHECK(M->work.due < 0 && M->backstop.due < 0);
		return;
	}
	CHECK(M->work.deferrable && !M->backstop.deferrable);
	if (M->edge_polls || M->set_owed || M->resume_check) {
		/* a VBUS change being settled / an owed apply: no deferral */
		long want = s9p_muic_poll_ms;

		if (M->set_owed && M->set_tries >= MUIC_SET_TRIES && !M->resume_check) {
			int sh = M->set_tries - MUIC_SET_TRIES + 1;

			want = (long)s9p_muic_poll_ms << (sh > 16 ? 16 : sh);
			if (want > MUIC_SET_BACKOFF_MAX_MS)
				want = MUIC_SET_BACKOFF_MAX_MS;
		}
		CHECK(M->work.due < 0);
		CHECK(M->backstop.due == (long)jiffies + want);
		/* VBUS present per the last read and an apply owed: never dropped */
	} else {
		CHECK(M->work.due == (long)jiffies + s9p_muic_poll_ms);
		CHECK(M->backstop.due == (long)jiffies + max(s9p_muic_poll_ms, MUIC_BACKSTOP_MS));
	}
}

/* a busy system: the earlier of the two polls runs */
static void path_step(void)
{
	struct delayed_work *w = NULL;

	if (M->work.due >= 0)
		w = &M->work;
	if (M->backstop.due >= 0 && (!w || M->backstop.due < w->due))
		w = &M->backstop;
	CHECK(w);
	if (w->due > (long)jiffies)
		jiffies = w->due;
	w->due = -1;
	w->work.fn(&w->work);
	path_polls++;
	path_inv();
}

/* an idle CPU: the deferrable poll never runs, only the backstop wakes it */
static void path_idle_step(void)
{
	CHECK(M->backstop.due >= 0);
	if (M->backstop.due > (long)jiffies)
		jiffies = M->backstop.due;
	M->backstop.due = -1;
	M->backstop.work.fn(&M->backstop.work);
	path_polls++;
	path_inv();
}

static void s_path_poll(void)
{
	unsigned long t;
	long w0;
	int i;

	ctrl1_fail = 0;
	start("eff-2: path poll: deferrable, backstop, edge window, retries", 0, 0, 1690000);
	reg[A_USBC][0x08] = 0;
	M->last_bc = 0;
	path_step();				/* steady state from here */
	CHECK(!M->edge_polls && !M->set_owed);

	/* idle, no cable: at most one wakeup per backstop period */
	for (i = 0; i < 4; i++) {
		t = jiffies;
		path_idle_step();
		CHECK(jiffies - t == MUIC_BACKSTOP_MS);
	}

	/* VBUS returns on an idle CPU: seen and applied by the backstop poll */
	w0 = ctrl1_writes;
	t = jiffies;
	reg[A_USBC][0x08] = 0x80;
	path_idle_step();
	/* seen at the backstop poll; the apply itself sleeps 20 ms (muic_set_path) */
	CHECK(jiffies - t <= MUIC_BACKSTOP_MS + 20 && ctrl1_writes == w0 + 1);
	CHECK(!M->set_owed && M->edge_polls == MUIC_EDGE_POLLS - 1);
	/* the change window: normal timer at poll_ms, then back to deferrable */
	for (i = 0; i < MUIC_EDGE_POLLS - 1; i++) {
		t = jiffies;
		path_idle_step();
		CHECK(jiffies - t == (unsigned long)s9p_muic_poll_ms);
	}
	CHECK(!M->edge_polls && M->work.due >= 0);
	CHECK(ctrl1_writes == w0 + 1);		/* applied once per return */

	/* busy system: the deferrable poll runs every poll_ms, the backstop never */
	for (i = 0; i < 5; i++) {
		t = jiffies;
		path_step();
		CHECK(jiffies - t == (unsigned long)s9p_muic_poll_ms);
	}

	/* VBUS gone, then back with two failed CONTROL1 writes: retried */
	reg[A_USBC][0x08] = 0;
	path_step();
	CHECK(!M->set_owed);
	while (M->edge_polls)
		path_step();
	w0 = ctrl1_writes;
	ctrl1_fail = 2;
	reg[A_USBC][0x08] = 0x80;
	path_step();
	CHECK(M->set_owed && M->set_tries == 1);
	path_step();
	CHECK(M->set_owed && M->set_tries == 2);
	path_step();
	CHECK(!M->set_owed && ctrl1_writes == w0 + 1);

	/*
	 * r1 (Sol R1-S2): five fast attempts fail, the apply stays owed with a
	 * backoff (4, 8, 16, 32, 60, 60 s) and succeeds once I2C recovers, VBUS
	 * still present, no replug.
	 */
	reg[A_USBC][0x08] = 0;
	path_step();
	while (M->edge_polls)
		path_step();
	w0 = ctrl1_writes;
	ctrl1_fail = MUIC_SET_TRIES + 4;
	reg[A_USBC][0x08] = 0x80;
	for (i = 0; i < MUIC_SET_TRIES; i++) {
		t = jiffies;
		path_step();
		if (i)
			CHECK(jiffies - t == (unsigned long)s9p_muic_poll_ms);
	}
	CHECK(M->set_owed && M->set_tries == MUIC_SET_TRIES && ctrl1_writes == w0);
	{
		static const unsigned long gaps[] = { 4000, 8000, 16000, 32000, 60000 };

		for (i = 0; i < 5; i++) {
			t = jiffies;
			path_step();
			/* the last one succeeds: + the apply's own 20 ms (muic_set_path) */
			CHECK(jiffies - t == gaps[i] + (i == 4 ? 20 : 0));
		}
	}
	CHECK(!M->set_owed && M->set_tries == 0 && ctrl1_writes == w0 + 1 && ctrl1_fail == 0);
	path_step();				/* back to the deferrable steady state */
	while (M->edge_polls)
		path_step();
	CHECK(M->work.due >= 0);

	/* a dead MCU: never given up while VBUS is present, capped at 60 s */
	w0 = ctrl1_writes;
	ctrl1_fail = 1000;
	reg[A_USBC][0x08] = 0;
	path_step();
	reg[A_USBC][0x08] = 0x80;
	for (i = 0; i < 300; i++) {
		t = jiffies;
		path_step();
		CHECK(M->set_owed && jiffies - t <= MUIC_SET_BACKOFF_MAX_MS);
	}
	CHECK(M->set_tries == U8_MAX && ctrl1_writes == w0);
	/* VBUS gone: the owed apply is dropped, back to steady */
	reg[A_USBC][0x08] = 0;
	path_step();
	CHECK(!M->set_owed);
	while (M->edge_polls)
		path_step();
	CHECK(M->work.due >= 0);
	ctrl1_fail = 0;

	/* poll_ms 0 stops both polls; the resume poll restarts them */
	s9p_muic_poll_ms = 0;
	path_step();
	CHECK(M->work.due < 0 && M->backstop.due < 0);
	s9p_muic_poll_ms = 2000;
	CHECK(s9p_muic_resume(&cl.dev) == 0);
	CHECK(M->backstop.due == (long)jiffies);
	path_step();

	/* teardown: no poll after remove */
	s9p_muic_remove(&cl);
	CHECK(M->polls_stopped && M->work.due < 0 && M->backstop.due < 0);
	CHECK(!ws0.active && !qos_active);
	CHECK(path_polls > 30);
	free(T);
	free(M);
	T = NULL;
}

/*
 * r1 (Sol R1-S1): an unplug and replug entirely inside a sleep (no poll
 * runs), BC_STATUS back at its old value, the MCU dropped CONTROL1.
 */
static void s_path_sleep(void)
{
	unsigned long t;
	long w0;
	int i;

	ctrl1_fail = 0;
	start("eff-2 r1: path poll: unplug+replug during a sleep", 0, 0, 1690000);
	M->last_bc = 0;
	reg[A_USBC][0x08] = 0x80;
	path_step();				/* plugged before the sleep: applied */
	CHECK(mcu_ctrl1 && !M->set_owed);
	while (M->edge_polls)
		path_step();

	/* the sleep: nothing runs; unplug (MCU drops CONTROL1), replug */
	jiffies += 600000;
	reg[A_USBC][0x08] = 0;
	mcu_ctrl1 = 0;
	reg[A_USBC][0x08] = 0x80;
	w0 = ctrl1_writes;
	CHECK(s9p_muic_resume(&cl.dev) == 0);
	CHECK(M->resume_check && M->backstop.due == (long)jiffies);
	path_step();
	CHECK(!M->resume_check && mcu_ctrl1 && ctrl1_writes == w0 + 1 && !M->set_owed);
	while (M->edge_polls)
		path_step();

	/* the same with the BC_STATUS read failing at the resume poll */
	jiffies += 600000;
	mcu_ctrl1 = 0;
	w0 = ctrl1_writes;
	fail_rd[A_USBC] = 1;
	CHECK(s9p_muic_resume(&cl.dev) == 0);
	path_step();
	CHECK(M->resume_check && ctrl1_writes == w0);	/* pending, normal timer */
	path_step();
	CHECK(!M->resume_check && mcu_ctrl1 && ctrl1_writes == w0 + 1);
	while (M->edge_polls)
		path_step();

	/* the same with the first two writes failing: the retry rules apply */
	jiffies += 600000;
	mcu_ctrl1 = 0;
	w0 = ctrl1_writes;
	ctrl1_fail = 2;
	CHECK(s9p_muic_resume(&cl.dev) == 0);
	path_step();
	path_step();
	CHECK(M->set_owed && !mcu_ctrl1);
	path_step();
	CHECK(!M->set_owed && mcu_ctrl1 && ctrl1_writes == w0 + 1);
	while (M->edge_polls)
		path_step();

	/*
	 * r2 (Sol R2-S1): the apply was in backoff before the sleep; at the
	 * resume poll both the BC_STATUS read and the CONTROL1 write fail. The
	 * pending check polls at poll_ms (not the 16-60 s backoff), resolves
	 * with VBUS present, restarts the fast retries and applies.
	 */
	jiffies += 600000;
	mcu_ctrl1 = 0;
	w0 = ctrl1_writes;
	ctrl1_fail = 1000;
	CHECK(s9p_muic_resume(&cl.dev) == 0);
	for (i = 0; i < MUIC_SET_TRIES + 2; i++)
		path_step();
	CHECK(M->set_owed && M->set_tries == MUIC_SET_TRIES + 2 && !M->resume_check);
	CHECK(M->backstop.due == (long)jiffies + 16000);	/* in backoff */
	jiffies += 600000;				/* the sleep: no poll */
	CHECK(s9p_muic_resume(&cl.dev) == 0);
	fail_rd[A_USBC] = 1;
	path_step();					/* read fails, write fails */
	CHECK(M->resume_check && M->set_owed && M->set_tries == MUIC_SET_TRIES + 3);
	CHECK(M->backstop.due == (long)jiffies + s9p_muic_poll_ms);
	t = jiffies;
	path_step();					/* read ok: resolved, fast again */
	CHECK(jiffies - t == (unsigned long)s9p_muic_poll_ms);
	CHECK(!M->resume_check && M->set_owed && M->set_tries == 1 && !mcu_ctrl1);
	CHECK(M->backstop.due == (long)jiffies + s9p_muic_poll_ms);
	ctrl1_fail = 0;
	t = jiffies;
	path_step();
	CHECK(jiffies - t == (unsigned long)s9p_muic_poll_ms + 20);	/* + the apply */
	CHECK(!M->set_owed && mcu_ctrl1 && ctrl1_writes == w0 + 1);
	while (M->edge_polls)
		path_step();

	/* unplugged during the sleep and still out: nothing to apply */
	jiffies += 600000;
	reg[A_USBC][0x08] = 0;
	w0 = ctrl1_writes;
	CHECK(s9p_muic_resume(&cl.dev) == 0);
	path_step();
	CHECK(!M->set_owed && !M->resume_check && ctrl1_writes == w0);
	while (M->edge_polls)
		path_step();

	/* no cable before or after: nothing to apply */
	jiffies += 600000;
	CHECK(s9p_muic_resume(&cl.dev) == 0);
	path_step();
	CHECK(!M->set_owed && ctrl1_writes == w0);

	s9p_muic_remove(&cl);
	CHECK(M->polls_stopped && M->work.due < 0 && M->backstop.due < 0);
	free(T);
	free(M);
	T = NULL;
}


/* ---------------- int15 (G-OTG + G-USBC-IRQ audit) ---------------- */
static void src_at_boot(void) { reg[A_USBC][0x0a] = 2; reg[A_USBC][0x0d] = 0x80; }
static void wet_src_at_boot(void) { src_at_boot(); reg[A_USBC][0x0b] = 0x02; }
/* s2: OTG|BOOST already set at boot (no write_faults exemption) */
static void boost_at_boot(void) { reg[A_CHG][0xb7] |= 0x0a; boot_boost = 1; }
/* and switching it off fails four times (3 tries each) */
static void boost_at_boot_stuck(void) { boost_at_boot(); fail_wr[A_CHG][0xb7] = 12; }
/* s4: and switching it off fails for a long time */
static void boost_at_boot_stuck_long(void) { boost_at_boot(); fail_wr[A_CHG][0xb7] = 1000000; }
/* and the first attempt fails (the teardown's attempt succeeds) */
static void boost_at_boot_once(void) { boost_at_boot(); fail_wr[A_CHG][0xb7] = 3; }
static void ccm_glitch(void) { glitch_ccm = 1; }
static void chg_dead(void) { dead_rd[A_CHG] = 1; }
/* s3: OTG|BOOST at boot and the charger unreadable */
static void chg_dead_boost(void) { reg[A_CHG][0xb7] |= 0x0a; boot_boost = 1; dead_rd[A_CHG] = 1; }
/* the trial self-test: PASS paths, then each FAIL it must catch */
static void s_selftest(void)
{
	int saved = owner_mode, never;

	next_selftest = 1;
	start("int15 selftest: gates closed", 0, 0, 1690000);
	CHECK(st_pass == 1 && !st_fail && !T->st_pending);
	CHECK(wr_count[A_CHG] == 0 && wr_count[A_TOP] == 0 && wr_count[A_USBC] == 0);
	CHECK(strstr(st_line, "G-OTG closed") && strstr(st_line, "port dry"));
	teardown();

	next_selftest = 1;
	start("int15 selftest: G-OTG + G-USBC-IRQ open", 1, 1, 1690000);
	CHECK(st_pass == 1 && !st_fail && wr_count[A_CHG] == 0);
	CHECK(strstr(st_line, "G-USBC-IRQ OPEN CC_INT_M=fe PD_INT_M=5f INTSRC_MASK=f7"));
	hw_cc(2, 1); run(1000);			/* a normal session afterwards */
	CHECK(vbus_hw());
	hw_cc(0, 0); run(3000);
	settled("end");
	teardown();

	/* a source attached at boot: the boost waits for the self-test */
	next_selftest = 1;
	pre_probe = src_at_boot;
	start("int15 selftest: source attached at boot", 1, 0, 1690000);
	CHECK(st_pass == 1 && !st_fail);
	run(1000);
	CHECK(vbus_hw());
	hw_cc(0, 0); run(3000);
	settled("end");
	teardown();

	/* water at boot: reported, not a failure; no boost until dry */
	next_selftest = 1;
	pre_probe = wet_src_at_boot;
	start("int15 selftest: water at boot", 1, 0, 1690000);
	CHECK(st_pass == 1 && strstr(st_line, "port WATER"));
	run(1000);
	CHECK(!vbus_hw() && T->water);
	reg[A_USBC][0x0b] = 0; run(500);
	CHECK(vbus_hw());
	hw_cc(0, 0); run(3000);
	settled("end");
	teardown();

	/* FAIL: the boost found on before any session (not ours: no write) */
	next_selftest = 1;
	pre_probe = boost_at_boot;
	start("int15 selftest: boost on at boot", 0, 0, 1690000);
	CHECK(st_fail == 1 && strstr(st_line, "OTG|BOOST set before any session"));
	CHECK(wr_count[A_CHG] == 0);
	teardown();

	/* FAIL: a mask not as written */
	next_selftest = 1;
	pre_probe = ccm_glitch;
	start("int15 selftest: mask read back differs", 1, 1, 1690000);
	CHECK(st_fail == 1 && strstr(st_line, "interrupt mask not as written"));
	teardown();

	/* FAIL: charger unreadable */
	next_selftest = 1;
	pre_probe = chg_dead;
	start("int15 selftest: charger unreadable", 1, 0, 1690000);
	CHECK(st_fail == 1 && strstr(st_line, "charger register unreadable") &&
	      strstr(st_line, "CNFG_00=ee/ee"));
	heal();
	teardown();

	/* the 0x66 owner late: the self-test waits, then passes; never: FAIL */
	for (never = 0; never <= 1; never++) {
		owner_mode = 2;
		next_selftest = 1;
		late_owner_start = 1;
		start(never ? "int15 selftest: 0x66 owner never" :
		      "int15 selftest: 0x66 owner late", 1, 1, 1690000);
		CHECK(T->irq_pending && T->st_pending && !st_pass && !st_fail);
		hw_cc(2, 1);
		run(3000);
		CHECK(T->st_pending && !vbus_hw() && !st_pass && !st_fail);
		if (!never)
			owner_mode = 1;
		run(8000);
		CHECK(!T->st_pending);
		if (never)
			CHECK(st_fail == 1 && strstr(st_line, "0x66 owner not probed"));
		else
			CHECK(st_pass == 1 && T->irq_on);
		if (never) {
			/* s1 (R1-S4): FAIL: no boost, the late owner never arms the interrupt */
			CHECK(!vbus_hw() && wr_count[A_CHG] == 0);
			CHECK(st_blocked == 1);
			owner_mode = 1;
			run(2000);
			CHECK(!T->irq_on && !T->irq_req && wr_count[A_TOP] == 0 && wr_count[A_USBC] == 0);
		} else {
			CHECK(vbus_hw());	/* the session starts once it ran */
		}
		hw_cc(0, 0); run(3000);
		settled("end");
		owner_mode = 1;
		teardown();
	}
	owner_mode = saved;
}

/* water (CC_STATUS1 ConnStat): no boost while wet, not a latch */
static void s_water(void)
{
	start("int15 water: no boost while the port is wet", 1, 0, 1690000);
	reg[A_USBC][0x0b] = 0x02;
	hw_cc(2, 1); run(1000);
	CHECK(!vbus_hw() && T->water && !T->fault && !T->ovc && wr_count[A_CHG] == 0);
	CHECK(sw0.actual == USB_ROLE_HOST);	/* host role as before */
	reg[A_USBC][0x0b] = 0; run(300);
	CHECK(vbus_hw() && !T->water);
	reg[A_USBC][0x0b] = 0x02; run(300);	/* wet while on: off */
	CHECK(!vbus_hw() && !T->vbus_on && !tc_otg_fields_pending(T) && !ws0.active && !qos_active);
	reg[A_USBC][0x0b] = 0; run(300);	/* dry: back on (no latch) */
	CHECK(vbus_hw());
	fail_rd[A_USBC] = 0;
	hw_cc(0, 0); run(3000);
	settled("end");
	teardown();

	start("int15 water: gate closed never reads it", 0, 0, 1690000);
	reg[A_USBC][0x0b] = 0x02;
	hw_cc(2, 1); run(3000);
	CHECK(rd_cc1 == rd_cc1_probe && !T->water && sw0.actual == USB_ROLE_HOST);
	hw_cc(0, 0); run(3000);
	teardown();
}

/* system sleep: refused with the boost on, no session from .prepare to .complete */
static void s_sleep(void)
{
	long due;

	start("int15 sleep: no suspend with the boost on", 1, 1, 1690000);
	hw_cc(2, 1); run(1000);
	CHECK(vbus_hw());
	CHECK(s9p_muic_prepare(&cl.dev) == -EBUSY && !T->sleeping && vbus_hw());
	hw_cc(0, 0); run(1000);
	CHECK(!vbus_hw());
	CHECK(s9p_muic_prepare(&cl.dev) == 0 && T->sleeping);
	hw_cc(2, 1);				/* attach during the entry: the IRQ thread polls */
	CHECK(!vbus_hw() && T->attached && T->pr_src);
	CHECK(s9p_muic_resume(&cl.dev) == 0);
	s9p_muic_complete(&cl.dev);
	CHECK(!T->sleeping && T->work.due == (long)jiffies);
	run(300);
	CHECK(vbus_hw());
	hw_cc(0, 0); run(3000);
	settled("end");
	teardown();

	start("int15 sleep: gate closed unchanged", 0, 0, 1690000);
	hw_cc(2, 1); run(1000);
	due = T->work.due;
	CHECK(s9p_muic_prepare(&cl.dev) == 0 && !T->sleeping);
	s9p_muic_complete(&cl.dev);
	CHECK(T->work.due == due);		/* no extra poll */
	hw_cc(0, 0); run(1000);
	teardown();
}

/* the battery monitor's CNFG_00 RMW under the shared lock: no lost bit */
static void s_cnfg00(void)
{
	long sk;

	start("int15 CNFG_00: battery RMW inside the boost on/off RMW", 1, 0, 1690000);
	hw_cc(2, 1);
	/* fire at the boost-on CNFG_00 read: deferred to the unlock, sees OTG */
	sk = bat_skipped;
	bat_pending = 1;
	run(1000);
	CHECK(vbus_hw() && bat_skipped == sk + 1 && (reg[A_CHG][0xb7] & 1) == bat_chg);
	/* fire at the boost-off CNFG_00 read: lands after the off write */
	hw_cc(0, 0);
	bat_pending = 1;
	run(3000);
	CHECK(!vbus_hw() && !bat_pending && bat_writes >= 1);
	/* the next session with CHG cleared by the battery keeps it cleared */
	hw_cc(2, 1); run(1000);
	CHECK(vbus_hw() && (reg[A_CHG][0xb7] & 1) == bat_chg);
	hw_cc(0, 0); run(3000);
	settled("end");
	teardown();
}

/* ---------------- int15 hook scenarios ---------------- */
#ifndef MODEL_NO_HOOK
/* results by polling: commands, PD messages (attached and not), errors, comm loss */
static void s_hook_poll(void)
{
	long c0, n0;

	cons_init(0);
	CHECK(mreg(&C1.c) == 0);	/* before the probe */
	CHECK(mreg(&C2.c) == -EBUSY);
	start("hook: delivery by polling", 1, 0, 1690000);
	CHECK(wr_reg[A_USBC][0x0e] == 0);
	c0 = C1.cmd;
	hw_cmd(0x54, 0x02); run(600);			/* a command result */
	CHECK(C1.cmd == c0 + 1 && C1.last_len == 32 && C1.last_res[0] == 0x54 && C1.last_res[1] == 0x02);
	run(2000);
	CHECK(C1.cmd == c0 + 1);			/* exactly once */
	hw_cc(2, 1); run(300);
	hw_pdmsg(0x1d); run(300);			/* attached: the poll's own PD_STATUS0 read */
	CHECK(C1.pd == 1 && C1.last_pd == 0x1d);
	hw_cc(0, 0); run(1000);
	hw_pdmsg(0x05); run(600);			/* not attached: the hook reads PD_STATUS0 */
	CHECK(C1.pd == 2 && C1.last_pd == 0x05);
	fail_blk = 1;
	hw_cmd(0x30, 0x01); run(600);			/* window unreadable */
	CHECK(C1.cmd == c0 + 2 && C1.last_len < 0);
	n0 = C1.n;
	dead_rd[A_USBC] = 1;
	hw_cmd(0x31, 0x02); run(2000);			/* comm loss: nothing read, nothing sent */
	CHECK(C1.n == n0);
	dead_rd[A_USBC] = 0; run(1500);			/* the latch is still there */
	CHECK(C1.cmd == c0 + 3 && C1.last_res[0] == 0x31);
	/* the owner's own CONTROL1 (path switch) is reported too, opcode echo 0x06 */
	reg[A_USBC][0x08] = 0x80;
	muic_poll_run(M);
	run(600);
	CHECK(C1.cmd == c0 + 4 && C1.last_res[0] == 0x06 && C1.last_res[1] == 0x09);
	teardown();
	hook_off();
}

/* register/unregister from inside the callback; unregister waits (lock held) */
static void s_hook_reentry(void)
{
	cons_init(0);
	start("hook: register/unregister from the callback", 1, 0, 1690000);
	CHECK(mreg(&C1.c) == 0);
	run(50);
	C1.action = 3;
	hw_cmd(0x50, 1); run(600);
	CHECK(C1.cmd == 1 && s9p_hook == &C1.c);
	C1.action = 1;					/* unregister during dispatch */
	hw_cmd(0x50, 2); run(600);
	CHECK(C1.cmd == 2 && !s9p_hook);
	hw_cmd(0x50, 3); run(600);			/* nobody: not read */
	CHECK(C1.cmd == 2 && C2.cmd == 0);
	CHECK(mreg(&C1.c) == 0);
	C1.action = 2;					/* hand over to C2 */
	hw_cmd(0x50, 4); run(600);
	CHECK(C1.cmd == 3 && s9p_hook == &C2.c);
	hw_cmd(0x50, 5); run(600);
	CHECK(C1.cmd == 3 && C2.cmd == 1 && C2.last_res[1] == 5);
	CHECK(mreg(NULL) == -EINVAL);
	teardown();
	hook_off();
}

/* no consumer = the same I2C transfers and poll times; with one: plus the window only */
static void hook_script(void)
{
	rec_t0 = jiffies;
	start("hook: trace", 1, 0, 1690000);
	hw_cmd(0x54, 2); run(700);
	hw_cc(2, 1); run(1000);
	hw_pdmsg(0x1d); run(300);
	hw_cmd(0x55, 3); run(300);
	reg[A_CHG][0xb5] = 1; run(300);
	reg[A_CHG][0xb5] = 0;
	hw_cc(0, 0); run(2000);
	hw_cmd(0x56, 4); run(700);
	teardown();
}

static void s_hook_trace(void)
{
	static unsigned long j0[REC_MAX];
	static long x0[REC_MAX];
	long w0;
	int n0, i;

	rec_on = 1; rec_n = 0;
	hook_script();					/* no consumer */
	n0 = rec_n;
	memcpy(j0, rec_j, sizeof(j0));
	memcpy(x0, rec_x, sizeof(x0));
	cons_init(0);
	CHECK(mreg(&C1.c) == 0);
	rec_n = 0;
	w0 = C1.cmd;
	hook_script();					/* registered before the probe */
	rec_on = 0;
	CHECK(rec_n == n0);
	for (i = 0; i < n0; i++)
		if (rec_j[i] != j0[i] || rec_x[i] != x0[i])
			printf("  poll %d: t %lu/%lu xfers %ld/%ld\n", i, j0[i], rec_j[i], x0[i], rec_x[i]);
	for (i = 0; i < n0; i++)
		CHECK(rec_j[i] == j0[i] && rec_x[i] == x0[i]);
	CHECK(C1.cmd - w0 == 3 && C1.pd == 1);
	hook_off();
}

/* cmd_irq: unmask, delivery by interrupt, restore at unregister/remove/storm; never without the IRQ */
static void pass1_pmic(void) { reg[A_TOP][0x01] = 0x01; }

static void s_hook_irq(void)
{
	long c0;
	int i;

	cons_init(1);
	start("hook: cmd_irq unmask and restore", 1, 1, 1690000);
	CHECK(mreg(&C1.c) == 0);
	CHECK(T->work.due == (long)jiffies);		/* kicked */
	run(10);
	CHECK(T->uicm_on && reg[A_USBC][0x0e] == 0x7f && wr_reg[A_USBC][0x0e] == 1);
	c0 = C1.cmd;
	hw_cmd(0x54, 2);				/* the interrupt delivers at once */
	CHECK(C1.cmd == c0 + 1);
	munreg(&C1.c);
	run(10);
	CHECK(!T->pend_uicm && reg[A_USBC][0x0e] == 0xff);
	hw_cmd(0x54, 3);				/* masked again: no interrupt */
	CHECK(C1.cmd == c0 + 1);
	run(2500);
	CHECK(C1.cmd == c0 + 1);			/* no consumer: the latch is just cleared */
	CHECK(mreg(&C1.c) == 0);
	run(10);
	CHECK(reg[A_USBC][0x0e] == 0x7f);
	/* storm: the interrupt stops serving -> restored, results by polling */
	for (i = 0; i < 102; i++)
		tc_irq(50, T);
	CHECK(!T->irq_on);
	run(10);
	CHECK(!T->pend_uicm && reg[A_USBC][0x0e] == 0xff);
	c0 = C1.cmd;
	hw_cmd(0x57, 1); run(2500);
	CHECK(C1.cmd == c0 + 1);
	teardown();
	hook_off();

	/* remove with the consumer still registered: restored */
	cons_init(1);
	CHECK(mreg(&C1.c) == 0);
	start("hook: cmd_irq restored at remove", 1, 1, 1690000);
	run(10);
	CHECK(reg[A_USBC][0x0e] == 0x7f);
	teardown();
	CHECK(reg[A_USBC][0x0e] == 0xff);
	hook_off();

	/* shutdown likewise; a restore write that keeps failing is reported, bounded */
	cons_init(1);
	CHECK(mreg(&C1.c) == 0);
	start("hook: cmd_irq restore failing at shutdown", 1, 1, 1690000);
	run(10);
	fail_wr[A_USBC][0x0e] = 1000;
	{
		unsigned long t0 = jiffies;

		s9p_muic_shutdown(&cl);
		CHECK(jiffies - t0 < 1000 && T->pend_uicm);
	}
	fail_wr[A_USBC][0x0e] = 0;
	s9p_muic_remove(&cl);
	free(T); free(M); T = NULL;
	hook_off();

	/* setup refused (PASS1) or gate closed: never a UIC_INT_M write */
	cons_init(1);
	CHECK(mreg(&C1.c) == 0);
	pre_probe = pass1_pmic;
	late_owner_start = 1;	/* start(): no interrupt expected */
	start("hook: cmd_irq with the IRQ setup refused", 1, 1, 1690000);
	run(1000);
	CHECK(!T->irq_on && wr_reg[A_USBC][0x0e] == 0);
	hw_cmd(0x54, 2); run(2500);
	CHECK(C1.cmd == 1);
	teardown();
	start("hook: cmd_irq with G-USBC-IRQ closed", 1, 0, 1690000);
	run(1000);
	CHECK(wr_reg[A_USBC][0x0e] == 0 && wr_count[A_USBC] == 0);
	teardown();
	hook_off();

	/* the 0x66 owner late: unmasked once the interrupt is set up */
	{
		int saved = owner_mode;

		cons_init(1);
		CHECK(mreg(&C1.c) == 0);
		owner_mode = 2;
		late_owner_start = 1;
		start("hook: cmd_irq with the 0x66 owner late", 1, 1, 1690000);
		run(1000);
		CHECK(T->irq_pending && wr_reg[A_USBC][0x0e] == 0);
		owner_mode = 1;
		run(1000);
		CHECK(T->irq_on && reg[A_USBC][0x0e] == 0x7f);
		teardown();
		CHECK(reg[A_USBC][0x0e] == 0xff);
		hook_off();
		owner_mode = saved;
	}
}
#endif

/* ---------------- s1 (Sol R1) regression scenarios ---------------- */
#ifndef MODEL_NO_HOOK
/*
 * R1-S3: an event collected for one registration never reaches another:
 * replaced or unregistered between a poll's collection and its dispatch
 * (another thread, injected at the poll's unlock), and handed over inside a
 * callback with a second poll's event queued behind it. FAILs on dd8a5c3d4.
 */
static void s_s1_hook_gen(void)
{
	long c2;

	cons_init(0);
	start("s1 R1-S3: consumer replaced between collection and dispatch", 1, 0, 1690000);
	CHECK(mreg(&C1.c) == 0);
	run(50);
	inj_mode = 1;
	hw_cmd(0x60, 1); run(600);
	CHECK(!inj_mode && s9p_hook == &C2.c);
	CHECK(C1.cmd == 0 && C2.cmd == 0);	/* collected for C1: discarded */
	hw_cmd(0x60, 2); run(600);
	CHECK(C2.cmd == 1 && C2.last_res[0] == 0x60 && C2.last_res[1] == 2);
	munreg(&C2.c);

	CHECK(mreg(&C1.c) == 0);		/* unregistered only */
	inj_mode = 3;
	hw_cmd(0x60, 3); run(600);
	CHECK(!inj_mode && C1.cmd == 0 && !s9p_hook);

	c2 = C2.cmd;
	CHECK(mreg(&C1.c) == 0);		/* handover inside the callback ... */
	C1.action = 2;
	inj_mode = 2;				/* ... with a second event queued */
	hw_cmd(0x60, 4); run(600);
	CHECK(!inj_mode && s9p_hook == &C2.c);
	CHECK(C1.cmd == 1 && C1.last_res[1] == 4);
	CHECK(C2.cmd == c2);			/* 61/02 was collected for C1 */
	hw_cmd(0x60, 5); run(600);
	CHECK(C2.cmd == c2 + 1 && C2.last_res[1] == 5);
	teardown();
	hook_off();
}

/*
 * R1-S4: after "int15 selftest: otg FAIL" no boost and no G-USBC-IRQ for
 * the boot (the interrupt set up before the self-test is switched off and
 * its masks restored); roles, the hook's polling, the path switch and the
 * teardown keep working. FAILs on dd8a5c3d4.
 */
static void s_s1_selftest_fail(void)
{
	long w, c;

	cons_init(1);				/* a cmd_irq consumer: no UIC_INT_M write either */
	CHECK(mreg(&C1.c) == 0);
	next_selftest = 1;
	pre_probe = chg_dead;
	start("s1 R1-S4: self-test FAIL, then a source attach and teardown", 1, 1, 1690000);
	CHECK(st_fail == 1 && strstr(st_line, "charger register unreadable"));
	CHECK(!T->irq_on);					/* the interrupt stopped */
	CHECK(reg[A_TOP][0x23] == init_top[0x23] && reg[A_USBC][0x0f] == init_usbc[0x0f] &&
	      reg[A_USBC][0x10] == init_usbc[0x10] && reg[A_USBC][0x0e] == init_usbc[0x0e]);
	heal();
	w = wr_count[A_USBC] + wr_count[A_TOP];
	hw_cc(2, 1); run(3000);
	CHECK(!vbus_hw() && wr_count[A_CHG] == 0);		/* no boost */
	CHECK(sw0.actual == USB_ROLE_HOST);			/* roles as before */
	CHECK(wr_count[A_USBC] + wr_count[A_TOP] == w);	/* no mask write */
	CHECK(st_blocked == 1);				/* the s1 line */
	hw_cmd(0x54, 1); run(600);				/* the hook by polling */
	CHECK(C1.cmd == 1);
	c = ctrl1_writes;					/* the path switch (adb) */
	reg[A_USBC][0x08] = 0x80;
	muic_poll_run(M);
	CHECK(ctrl1_writes == c + 1);
	hw_cc(0, 0); run(2000);
	settled("detach");
	teardown();
	CHECK(reg[A_TOP][0x23] == init_top[0x23] && reg[A_USBC][0x0f] == init_usbc[0x0f] &&
	      reg[A_USBC][0x10] == init_usbc[0x10] && reg[A_USBC][0x0e] == init_usbc[0x0e]);
	hook_off();

	/* the mask restore after the FAIL fails at first: retried by the next polls */
	next_selftest = 1;
	pre_probe = chg_dead;
	fail_wr_pending_ccm = 9;		/* three tc_xupdate() attempts fail */
	start("s1 R1-S4: FAIL with a mask restore failing first", 1, 1, 1690000);
	CHECK(st_fail == 1 && !T->irq_on);
	heal();
	run(2000);
	CHECK(reg[A_USBC][0x0f] == init_usbc[0x0f] && reg[A_USBC][0x10] == init_usbc[0x10] &&
	      reg[A_TOP][0x23] == init_top[0x23]);
	hw_cc(2, 1); run(2000);
	CHECK(!vbus_hw() && wr_count[A_CHG] == 0);
	hw_cc(0, 0); run(2000);
	teardown();
}
#endif

/* ---------------- s1b: CNFG_02 shared with the charger side ---------------- */
#ifndef MODEL_NO_HOOK
enum { OP_ON, OP_OFF, OP_TEARDOWN, OP_UNDO, OP_RETRY, OP_N };
static const char *const op_name[OP_N] = {
	"OTG on", "OTG off/restore", "teardown", "error undo", "pending-restore retry",
};

/* 5:0 is the charger side's last write, 7:6 what the OTG side wants now */
static void cc_chk(int on)
{
	CHECK((reg[A_CHG][0xb9] & 0x3f) == cc_want);
	CHECK((reg[A_CHG][0xb9] & 0xc0) == (on ? 0x40 : (init_chg[0xb9] & 0xc0)));
}

/*
 * One OTG step against one charger-side RMW of CNFG_02 5:0: before the step
 * (pos -1), at the k-th CNFG_02 read of the step (pos k >= 1: inside an RMW
 * the driver holds the lock, so it runs after the driver's unlock; the
 * unlocked mutants interpose it), or after it (pos 0). Returns 0 when the
 * step has fewer than k CNFG_02 reads (all positions done).
 */
static int cc_case(int op, int pos)
{
	static char name[96];
	int on = op == OP_ON, used;

	if (pos > 0)
		snprintf(name, sizeof(name), "s1b CNFG_02: %s, charger RMW at read %d", op_name[op], pos);
	else
		snprintf(name, sizeof(name), "s1b CNFG_02: %s, charger RMW %s", op_name[op],
			 pos < 0 ? "before" : "after");
	start(name, 1, 0, 1690000);
	scen = name;
	if (op == OP_OFF || op == OP_TEARDOWN || op == OP_RETRY) {
		hw_cc(2, 1); run(1000);
		CHECK(vbus_hw());
	}
	if (pos < 0)
		cc_rmw();
	if (pos > 0) {
		cc_pending = 1;
		cc_at = pos;
	}
	switch (op) {
	case OP_ON:
		hw_cc(2, 1); run(1000);
		break;
	case OP_OFF:
		hw_cc(0, 0); run(1000);
		break;
	case OP_TEARDOWN:
		s9p_muic_remove(&cl);
		break;
	case OP_UNDO:			/* "on 4" (CNFG_00) fails: CNFG_02/08/12 undone */
		fail_wr[A_CHG][0xb7] = 3;
		hw_cc(2, 1); run(1000);
		CHECK(T->fault && !T->vbus_on);
		break;
	case OP_RETRY:			/* the CNFG_02 restore fails once: retried */
		fail_wr[A_CHG][0xb9] = 3;
		hw_cc(0, 0); run(2000);
		CHECK(!T->wr_ilim);
		break;
	}
	used = !(pos > 0 && cc_pending);	/* the step had a k-th read */
	cc_pending = 0;
	if (used) {
		cc_chk(on);
		cc_rmw();			/* and a charger RMW after the step */
		cc_chk(on);
	}
	if (op == OP_TEARDOWN) {
		free(T); free(M); T = NULL;
	} else {
		hw_cc(0, 0); run(3000);
		settled("end");
		teardown();
	}
	return used;
}

static void s_s1b_cnfg02(void)
{
	int op, pos, cases = 0;
	const char *only_pos = getenv("MODEL_S1B_POS");	/* one position: -1 before, 0 after, k read */

	if (only_pos) {
		for (op = 0; op < OP_N; op++)
			cases += cc_case(op, atoi(only_pos));
		printf("s1b CNFG_02: %d interleavings at position %s PASS\n", cases, only_pos);
		return;
	}

	for (op = 0; op < OP_N; op++) {
		cases += cc_case(op, -1);
		cases += cc_case(op, 0);
		for (pos = 1; cc_case(op, pos); pos++)
			cases++;
		CHECK(pos > 1);		/* every step reads CNFG_02 at least once */
	}
	s1b_cases = cases;
	printf("s1b CNFG_02: %d interleavings PASS\n", cases);
}
#endif

/* ---------------- s2 (Sol R2-S6): a boost found on ---------------- */
#ifndef MODEL_NO_HOOK
static void s_s2_stray(void)
{
	/* Sol's reproduction: both gates open, the self-test switch, OTG|BOOST at boot */
	next_selftest = 1;
	pre_probe = boost_at_boot;
	start("s2 R2-S6: boost found on at boot, both gates open, self-test", 1, 1, 1690000);
	CHECK(st_fail == 1 && strstr(st_line, "OTG|BOOST set before any session") && st_blocked == 1);
	CHECK(!vbus_hw() && !M_STRAY(T) && wr_reg[A_CHG][0xb7] == 1);	/* off, one write */
	CHECK(!ws0.active && (reg[A_CHG][0xb7] & ~0x0a) == (init_chg[0xb7] & ~0x0a));
	hw_cc(2, 1); run(2000);
	CHECK(!vbus_hw());				/* the FAIL blocks a session */
	hw_cc(0, 0); run(1000);
	s9p_muic_shutdown(&cl);
	CHECK(!vbus_hw());
	s9p_muic_remove(&cl);
	free(T); free(M); T = NULL;

	/* no self-test: switched off at the first poll, then sessions work */
	pre_probe = boost_at_boot;
	start("s2 R2-S6: boost found on at boot, G-OTG open", 1, 0, 1690000);
	CHECK(!vbus_hw() && !M_STRAY(T) && !ws0.active);
	hw_cc(2, 1); run(1000);
	CHECK(vbus_hw() && T->vbus_on);
	hw_cc(0, 0); run(3000);
	settled("end");
	teardown();

	/* switching it off fails for a while: retried; wakeup source, sleep refused, no session */
	pre_probe = boost_at_boot_stuck;
	start("s2 R2-S6: switching the found boost off fails at first", 1, 0, 1690000);
	CHECK(vbus_hw() && M_STRAY(T) && ws0.active);
	CHECK(s9p_muic_prepare(&cl.dev) == -EBUSY && !T->sleeping);
	CHECK(exynos9810_max77705_otg_host_cached() == 1);	/* deep vetoed too */
	hw_cc(2, 1); run(300);
	CHECK(!T->vbus_on && M_STRAY(T));		/* no session while owed */
	run(10000);	/* s4: 4 failures: 0, .5, 1.5, 3.5 s; off at 7.5 s */
	CHECK(!M_STRAY(T) && T->vbus_on && vbus_hw());	/* off, then our session */
	hw_cc(0, 0); run(3000);
	settled("end");
	CHECK(s9p_muic_prepare(&cl.dev) == 0);
	s9p_muic_complete(&cl.dev);
	teardown();

	/* still owed at remove: the teardown switches it off */
	pre_probe = boost_at_boot_once;
	start("s2 R2-S6: found boost still owed at remove", 1, 0, 1690000);
	CHECK(vbus_hw() && M_STRAY(T));
	s9p_muic_remove(&cl);
	CHECK(!vbus_hw() && !ws0.active);
	free(T); free(M); T = NULL;

	/* G-OTG closed: never written; with the switch: FAIL and the closed-gate line */
	next_selftest = 1;
	pre_probe = boost_at_boot;
	start("s2: boost found on at boot, G-OTG closed, self-test", 0, 0, 1690000);
	CHECK(st_fail == 1 && strstr(st_line, "OTG|BOOST set before any session") && st_closed_found == 1);
	run(2000);
	CHECK(vbus_hw() && wr_count[A_CHG] == 0 && !ws0.active);
	teardown();
	CHECK(vbus_hw() && wr_count[A_CHG] == 0);
	/* the daily (G-OTG closed, no switch): as before, CNFG_00 not even read */
	pre_probe = boost_at_boot;
	start("s2: boost found on at boot, G-OTG closed, daily", 0, 0, 1690000);
	hw_cc(2, 1); run(2000); hw_cc(0, 0); run(2000);
	CHECK(vbus_hw() && wr_count[A_CHG] == 0 && rd_c00 == 0 && !st_closed_found);
	teardown();
}
#endif

/* ---------------- s3 (Sol R3-S9): the stray check unresolved ---------------- */
#ifndef MODEL_NO_HOOK
static void s_s3_pending(void)
{
	/* Sol's reproduction: boost on, CNFG_00 unreadable, self-test FAIL, a suspend */
	next_selftest = 1;
	pre_probe = chg_dead_boost;
	start("s3 R3-S9: boost on, CNFG_00 unreadable, self-test FAIL, suspend", 1, 1, 1690000);
	CHECK(st_fail == 1 && strstr(st_line, "charger register unreadable"));
	CHECK(vbus_hw() && M_PENDING(T) && !M_STRAY(T) && !T->vbus_on);
	CHECK(ws0.active);					/* wakeup source held */
	CHECK(exynos9810_max77705_otg_host_cached() == 1 && exynos9810_max77705_otg_host() == 1);
	CHECK(s9p_muic_prepare(&cl.dev) == -EBUSY && !T->sleeping);	/* suspend refused */
	hw_cc(2, 1); run(1500);
	CHECK(!T->vbus_on && M_PENDING(T) && ws0.active);	/* no session */
	dead_rd[A_CHG] = 0; run(5000);				/* reads recover (s4: next backed-off try) */
	CHECK(!vbus_hw() && !M_PENDING(T) && !M_STRAY(T) && !ws0.active && !T->vbus_on);
	CHECK(s9p_muic_prepare(&cl.dev) == 0);
	s9p_muic_complete(&cl.dev);
	hw_cc(0, 0); run(2000);
	teardown();

	/* no self-test: no session until resolved, then one */
	pre_probe = chg_dead_boost;
	start("s3 R3-S9: boost on, CNFG_00 unreadable, no self-test", 1, 0, 1690000);
	CHECK(M_PENDING(T) && ws0.active && s9p_muic_prepare(&cl.dev) == -EBUSY);
	hw_cc(2, 1); run(1500);
	CHECK(!T->vbus_on && vbus_hw());
	dead_rd[A_CHG] = 0; run(5000);
	CHECK(!M_PENDING(T) && !M_STRAY(T) && T->vbus_on && vbus_hw());
	hw_cc(0, 0); run(3000);
	settled("end");
	teardown();

	/* no boost: unreadable, then readable: released without a write */
	pre_probe = chg_dead;
	start("s3 R3-S9: CNFG_00 unreadable, no boost", 1, 0, 1690000);
	CHECK(M_PENDING(T) && ws0.active);
	dead_rd[A_CHG] = 0; run(2000);
	CHECK(!M_PENDING(T) && !ws0.active && wr_count[A_CHG] == 0);
	teardown();

	/* teardown while pending: tries once more, then gives ownership up */
	pre_probe = chg_dead_boost;
	start("s3 R3-S9: teardown while the check is pending", 1, 0, 1690000);
	s9p_muic_remove(&cl);
	CHECK(st_given_up == 1 && !ws0.active && vbus_hw());
	free(T); free(M); T = NULL;

	/* teardown while pending, the charger readable again: cleared there */
	pre_probe = chg_dead_boost;
	start("s3 R3-S9: teardown while pending, reads back", 1, 0, 1690000);
	dead_rd[A_CHG] = 0;
	s9p_muic_remove(&cl);
	CHECK(!vbus_hw() && !ws0.active && !st_given_up);
	free(T); free(M); T = NULL;
}

/* s3: exynos9810_max77705_otg_gate_state() at each stage */
static void s_s3_gate(void)
{
#if M_HAS_GATE
	CHECK(exynos9810_max77705_otg_gate_state() == -EAGAIN);	/* nothing bound */
	gate_at_dt = 99;
	start("s3 gate: G-OTG armed", 1, 0, 1690000);
	CHECK(gate_at_dt == -EAGAIN);					/* during the probe */
	CHECK(exynos9810_max77705_otg_gate_state() == 1);
	teardown();							/* checks -EAGAIN */
	start("s3 gate: G-OTG closed", 0, 1, 1690000);
	CHECK(exynos9810_max77705_otg_gate_state() == 0);
	teardown();

	/* no USB-C part on the node: the plain path switch, closed */
	scen = "s3 gate: no USB-C part";
	hw_reset();
	memset(&np, 0, sizeof(np));
	np.armed_otg = 1;		/* ignored without samsung,typec-roles */
	memset(&cl, 0, sizeof(cl));
	cl.addr = 0x25; cl.adapter = &adap0; cl.dev.of_node = &np;
	CHECK(s9p_muic_probe(&cl) == 0);
	M = i2c_get_clientdata(&cl);
	CHECK(!M->tc && exynos9810_max77705_otg_gate_state() == 0);
	s9p_muic_remove(&cl);
	CHECK(exynos9810_max77705_otg_gate_state() == -EAGAIN);
	free(M);

	/* the MCU does not answer: the probe fails, nothing decided */
	scen = "s3 gate: probe fails";
	hw_reset();
	memset(&np, 0, sizeof(np));
	np.typec = 1; np.armed_otg = 1;
	dead_rd[A_USBC] = 1;
	memset(&cl, 0, sizeof(cl));
	cl.addr = 0x25; cl.adapter = &adap0; cl.dev.of_node = &np;
	CHECK(s9p_muic_probe(&cl) != 0);
	CHECK(exynos9810_max77705_otg_gate_state() == -EAGAIN);
	free(i2c_get_clientdata(&cl));
	dead_rd[A_USBC] = 0;
	M = NULL;
#endif
}
#endif

/* ---------------- s4: backoff, summary line, otg_boost_state ---------------- */
#ifndef MODEL_NO_HOOK
/* failure i (1..) is followed by min(500 ms << (i - 1), 60 s), up to a poll late */
static void bo_check_intervals(unsigned int slack)
{
	int i;

	CHECK(att_n >= 12);
	for (i = 1; i < att_n; i++) {
		unsigned long dt = att_t[i] - att_t[i - 1];
		unsigned long want = 500UL << (i - 1 < 16 ? i - 1 : 16);

		if (want > 60000)
			want = 60000;
		CHECK(dt >= want && dt <= want + slack);
	}
}

#if M_HAS_S4
static void bo_sysfs(const char *state, int w, int s, int d, unsigned long t0)
{
	char buf[256], st[32];
	int ww, ss, dd;
	unsigned int f, since, next;

	CHECK(otg_boost_state_show(&cl.dev, NULL, buf) > 0);
	CHECK(sscanf(buf, "state=%31s wakeup=%d sleep_refused=%d deep_veto=%d failures=%u since_s=%u next_retry_ms=%u",
		     st, &ww, &ss, &dd, &f, &since, &next) == 7);
	if (model_verbose)
		printf("  [sysfs] %s", buf);
	CHECK(!strcmp(st, state));
	CHECK((w < 0 || ww == w) && (s < 0 || ss == s) && (d < 0 || dd == d));
	CHECK(next <= 60000);
	if (t0 == 1) {			/* given up: not checked */
	} else if (t0) {		/* unresolved since t0 */
		unsigned long el = (jiffies - t0) / 1000;

		CHECK(f >= 1 && since + 1 >= el && since <= el + 1);
		CHECK(f == (unsigned int)att_n || !att_mode);
	} else {
		CHECK(f == 0 && since == 0 && next == 0);
	}
}
#endif

/* kind 0: CNFG_00 unreadable with a boost on; 1: a found boost that does not
 * switch off; 2: our own boost whose off fails */
static void bo_outage(int kind)
{
	static const char *const what[] = { "CNFG_00 unreadable, boost on",
					     "found boost not switching off",
					     "our boost, off failing" };
	static const char *const st[] = { "unknown", "found-on", "off-unconfirmed" };
	static char name[96];
	unsigned long t0;
	long p0;
	int min;

	(void)t0;

	snprintf(name, sizeof(name), "s4 backoff: %s, 10 min", what[kind]);
	att_n = unres_n = 0;
	att_mode = kind == 0 ? 1 : 2;
	if (kind == 0)
		pre_probe = chg_dead_boost;
	else if (kind == 1)
		pre_probe = boost_at_boot_stuck_long;
	else
		att_mode = 0;
	start(name, 1, 0, 1690000);
	scen = name;
	if (kind == 2) {
		hw_cc(2, 1); run(1000);
		CHECK(T->vbus_on && vbus_hw());
		write_faults = 1;	/* driver on, the off never confirmed */
		fail_wr[A_CHG][0xb7] = 1000000;
		att_mode = 2;
		hw_cc(0, 0);
		t0 = jiffies;
		run(50);
	} else {
		t0 = att_t[0];
	}
	p0 = polls;
	for (min = 1; min <= 10; min++) {
		run(60000);
		/* the protections all along */
		CHECK(vbus_hw() && ws0.active && exynos9810_max77705_otg_host_cached() == 1);
		CHECK(s9p_muic_prepare(&cl.dev) == -EBUSY);
#if M_HAS_S4
		bo_sysfs(st[kind], 1, 1, 1, t0);
#endif
	}
	/* the other polling is not slowed down: 500 ms (100 ms as a source) */
	CHECK(polls - p0 >= 600000 / 500 - 10);
	if (kind != 2) {
		hw_cc(1, 0); run(600);		/* an attach is still seen at once */
		CHECK(T->attached && !T->pr_src);
		hw_cc(0, 0); run(600);
	}
	att_mode = 0;
	bo_check_intervals(kind == 2 ? 150 : 600);
	/* a summary line at most once a minute, the first at the first failure */
	CHECK(unres_n >= 10 && unres_n <= 11);
	for (min = 1; min < unres_n; min++)
		CHECK(unres_t[min] - unres_t[min - 1] >= 60000);
	/* recovery: released only with the confirmed off, the backoff reset */
	if (kind == 0)
		dead_rd[A_CHG] = 0;
	else
		fail_wr[A_CHG][0xb7] = 0;
	run(61000);
	CHECK(!vbus_hw() && !T->vbus_on && !M_STRAY(T) && !M_PENDING(T) && !ws0.active);
	CHECK(s9p_muic_prepare(&cl.dev) == 0);
	s9p_muic_complete(&cl.dev);
#if M_HAS_S4
	CHECK(T->bo_fails == 0);
	bo_sysfs("off", 0, 0, 0, 0);
#endif
	write_faults = 0;
	settled("recovered");
	teardown();
}

static void s_s4_backoff(void)
{
	int kind;

	for (kind = 0; kind < 3; kind++)
		bo_outage(kind);

	/* shutdown during an outage: given up, reported */
	pre_probe = chg_dead_boost;
	start("s4: shutdown during an outage", 1, 0, 1690000);
	run(120000);
	s9p_muic_shutdown(&cl);
	CHECK(st_given_up == 1 && !ws0.active);
#if M_HAS_S4
	bo_sysfs("given-up", 0, 1, 1, 1);
#endif
	s9p_muic_remove(&cl);
	free(T); free(M); T = NULL;

	/* a session with no fault: state session, no backoff */
	start("s4: otg_boost_state in a normal session", 1, 0, 1690000);
#if M_HAS_S4
	bo_sysfs("off", 0, 0, 0, 0);
	hw_cc(2, 1); run(1000);
	bo_sysfs("session", 1, 1, 1, 0);
	hw_cc(0, 0); run(3000);
	bo_sysfs("off", 0, 0, 0, 0);
#endif
	teardown();
}
#endif

static const struct { const char *name; void (*fn)(void); } scens[] = {
	{ "gate_closed", s_gate_closed }, { "basic", s_basic }, { "latches", s_latches },
	{ "pd", s_pd }, { "retry_off", s_retry_off }, { "snapshot", s_snapshot },
	{ "dwc3", s_dwc3 }, { "monitor", s_monitor }, { "qos", s_qos },
	{ "teardown", s_teardown }, { "nonusb", s_nonusb }, { "comm_hold", s_comm_hold },
	{ "owner_late", s_owner_late },
	{ "path_poll", s_path_poll }, { "path_sleep", s_path_sleep },
	{ "selftest", s_selftest }, { "water", s_water }, { "sleep", s_sleep },
	{ "cnfg00", s_cnfg00 },
};

#ifndef MODEL_NO_HOOK
/* int15 hook scenarios (not in MODEL_TRACE: a consumer changes the trace) */
static const struct { const char *name; void (*fn)(void); } hscens[] = {
	{ "hook_poll", s_hook_poll }, { "hook_reentry", s_hook_reentry },
	{ "hook_trace", s_hook_trace }, { "hook_irq", s_hook_irq },
	{ "s1_hook_gen", s_s1_hook_gen }, { "s1_selftest_fail", s_s1_selftest_fail },
	{ "s1b_cnfg02", s_s1b_cnfg02 },
	{ "s2_stray", s_s2_stray },
	{ "s3_pending", s_s3_pending }, { "s3_gate", s_s3_gate },
	{ "s4_backoff", s_s4_backoff },
};
#endif

int main(int argc, char **argv)
{
	int i, n = argc > 1 ? atoi(argv[1]) : 300;
	int nh = 0, trace;
	const char *only = getenv("MODEL_SCEN");

	model_verbose = getenv("MODEL_VERBOSE") != NULL;
	/* int13-fix B1: MODEL_OWNER=0 runs the raw 0x66 path of hw-4 */
	if (getenv("MODEL_OWNER"))
		owner_mode = atoi(getenv("MODEL_OWNER")) ? 1 : 0;
	/* int15 mutant: the battery CNFG_00 RMW without the shared lock (must FAIL) */
	bat_nolock = getenv("MODEL_BAT_NOLOCK") && atoi(getenv("MODEL_BAT_NOLOCK"));
	/* s1b mutant: the charger side's CNFG_02 RMW without the shared lock (must FAIL) */
	cc_nolock = getenv("MODEL_CC_NOLOCK") && atoi(getenv("MODEL_CC_NOLOCK"));
	/* int15 hook: MODEL_TRACE=1: no consumer, print the trace hash */
	trace = getenv("MODEL_TRACE") && atoi(getenv("MODEL_TRACE"));
	trace_s2 = getenv("MODEL_TRACE_S2") && atoi(getenv("MODEL_TRACE_S2"));
	trace_closed = getenv("MODEL_TRACE_CLOSED") && atoi(getenv("MODEL_TRACE_CLOSED"));
	trace_nofault = getenv("MODEL_TRACE_NOFAULT") && atoi(getenv("MODEL_TRACE_NOFAULT"));
	for (i = 0; i < (int)ARRAY_SIZE(scens); i++)
		if (!only || !strcmp(only, scens[i].name)) {
			if (trace && !strcmp(scens[i].name, "selftest"))
				continue;	/* s1: FAIL paths changed by design (R1-S4) */
			scens[i].fn();
		}
	if (only)
		n = 0;
	if (getenv("MODEL_SEED"))
		s_storm(atoi(getenv("MODEL_SEED")));
	else
		for (i = 1; i <= n; i++)
			s_storm(i);
#ifndef MODEL_NO_HOOK
	if (!trace) {
		for (i = 0; i < (int)ARRAY_SIZE(hscens); i++)
			if (!only || !strcmp(only, hscens[i].name)) {
				hscens[i].fn();
				nh++;
			}
		if (getenv("MODEL_HOOK_SEED"))
			s_storm_ex(atoi(getenv("MODEL_HOOK_SEED")), 1);
		else
			for (i = 1; i <= n; i++)
				s_storm_ex(i, 1);
		printf("int15 hook: %d hook scenarios + %d hook storms PASS; events %ld (command results %ld, PD messages %ld), commands %ld, polls with APCmdResI unmasked %ld, discarded (registration changed) %ld command results, %ld PD messages\n",
		       nh, n, ev_delivered, ev_cmd_delivered, ev_pd_delivered, cmds_issued, cov_uicm,
		       hook_cmd_consumed - ev_cmd_delivered, hook_pd_consumed - ev_pd_delivered);
	}
#endif
	if (trace) {
		tr_fold();
		printf("trace %016llx transfers %ld\n", trace_h, trace_xfers);
	}
	printf("coverage (polls in state): vbus_on %ld ovc %ld lost %ld fault %ld comm_lost %ld host_failed %ld hold_timed %ld hold_edge %ld fields_pending %ld dwc3_none %ld otg_host %ld\n",
	       cov_vbus, cov_ovc, cov_lost, cov_fault, cov_comm, cov_hostfail, cov_timed, cov_edge, cov_pending, cov_none, cov_otg);
	printf("int15: battery CNFG_00 RMWs %ld written, %ld skipped (OTG|BOOST set), charger CNFG_02 RMWs %ld\n",
	       bat_writes, bat_skipped, cc_writes);
	printf("model: %d scenarios + %d storms PASS (%d polls in the last run)\n",
	       only ? 1 : (int)ARRAY_SIZE(scens), n, polls);
	return 0;
}
