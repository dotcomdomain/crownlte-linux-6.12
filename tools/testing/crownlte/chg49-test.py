#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
chg-49: owner gates G-CHG-CURRENT (+ 9 V sub-switch) and G-CHG-CV against 4.9
and against absolute safety invariants (fix round 1, Sol R1-S6).

The harness compiles, cut out of drivers/power/supply/max77705-ro-battery.c,
the driver's own structs, mx_read()/mx_read_u8(), the three real writers
(mx_chg_wdt_kick_write(), mx_chg_restart_write(), mx_chg49_write()) and the
whole poll path from mx_kick_supervise() down (the 4.9 policy step, chg-49,
the kick, G-CHG-RESTART, the wakeup source), mx_aicl_work(), mx_chg49_arm()
and the unbind paths. They run over a stub SMBus transport: a MAX77705
charger register file with a watchdog (no kick for 80 s while charging:
CHG_DTLS 0x0B until CHG is set again), weak sources (above their capacity:
AICL active, or the input collapses to undervoltage with or without
CHGIN_OK), per-read failures, write / read-back / fallback failures, an
unreadable USB-C status and registers changed behind the driver. AICL work
runs on its own 100 ms timeline, interleaved with world changes (cable
changes, Rp changes, unplugs) between the 10 s polls.

Checked on every poll, every AICL step and every kick (absolute invariants,
independent of what the fallback is expected to do):
  I1 writer confinement: only charger 0x69 registers CNFG_00 bit 0 (CHG),
     CNFG_06 bits 1:0 (WDTCLR), CNFG_02/03/09 fields, CNFG_04 field 4350 or
     4150 mV; nothing else, never a CNFG_00 mode bit;
  I2 input limit and charging current never above 4.9's cap for the cable
     actually attached (ground truth, not the driver's classification) and
     the 4.9 policy state (swelling, cold tier, mix, siop);
  I3 CV <= 4150 mV whenever 4.9's float voltage is the swelling 4150 mV;
  I4 no field rises while 4.9 has charging off, the kick's battery/input
     checks fail, the USB-C status is unreadable or the input sags (the
     unplug excepted); AICL steps only lower;
  I5 a kick only in a verified safe state: every managed register equal to
     what the driver verified, closed-gate fields at their probe values,
     CNFG_00 its probe value, plus I2/I3 at the kick;
  I6 once no safe state can be verified: no kick for the rest of the run,
     and CNFG_00 CHG cleared in the same poll (G-CHG-RESTART is open here);
  I7 unbind: input and charging current at most the conservative values,
     no CV raise.
On clean sequences (no injection, no read failure, no weak source) also
4.9 parity: the registers equal 4.9's values whenever 4.9 charges, the kick
decision equals 4.9's, the safety timer equals 4.9's.

Every Sol R1 reproduction is a named scenario; all of them fail on the
pre-fix driver (66e312248).

Usage: chg49-test.py [--src TREE] [--seqs N] [--polls N] [--seed S]
"""
import argparse
import importlib.util
import os
import random
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.dont_write_bytecode = True          # no __pycache__ in the tree
spec = importlib.util.spec_from_file_location("kick49", os.path.join(HERE, "kick49-test.py"))
k49 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(k49)
Sec49, cut_func = k49.Sec49, k49.cut_func

DRV = "drivers/power/supply/max77705-ro-battery.c"
# cut in this order; a name missing from the source (an older driver) is skipped
FUNCS = ("mx_chg_wdt_kick_write", "mx_chg_restart_write", "mx_chg49_write", "mx_read", "mx_read_u8",
         "conv_chgin_ilim", "conv_wcin_ilim", "conv_float_mv", "conv_chg_cc_ma", "chg_dtls_status",
         "chg_dtls_name", "mx_temp_health", "mx_sample_fresh", "mx_kick_therm_bad", "t49_event", "t49_off",
         "t49_set_status", "t49_set_charge", "t49_cisd_check", "t49_input_health", "t49_safety_step",
         "t49_recharge_due", "mx_kick_t49", "mx_kick_t49_limit", "mx_cnfg00_ok", "mx_kick_batt_input",
         "c49_ilim_code", "c49_cc_code", "c49_to_code", "c49_cv_code", "conv_topoff_ma", "mx_c49_live",
         "mx_chg49_type", "mx_chg49_table", "mx_c49_cons", "mx_c49_cv", "mx_chg49_target", "mx_chg49_set",
         "mx_c49_exp", "mx_c49_smp", "mx_c49_code", "mx_chg49_unsafe", "mx_chg49_fail", "mx_chg49_apply",
         "mx_chg49_verify", "mx_chg49_rp", "mx_c49_sagging", "mx_chg49_step", "mx_kick_check",
         "mx_kick_send", "mx_chg_restart_on", "mx_chg_on_owed", "mx_chg_restart_gate",
         "mx_chg_restart_unbind", "mx_chg_restart", "mx_kick_ws", "mx_kick_supervise", "mx_aicl_work",
         "mx_chg49_arm", "mx_chg49_unbind")
BLOCKS = (r"^enum mx_cable \{.*?^\};\n", r"^enum mx_therm_id \{.*?^\};\n", r"^enum c49_type \{.*?^\};\n",
          r"^static const char \* const c49_type_name.*?^\};\n", r"^struct mx_c49 \{.*?^\};\n",
          r"^static const char c49_deferred\[\].*?;\n", r"^struct mx_therm \{.*?^\};\n",
          r"^static const u8 fg_cfg_regs\[\] = \{.*?^\};\n", r"^static const u8 fg_learn_regs\[\] = \{.*?^\};\n",
          r"^struct mx_snap \{.*?^\};\n", r"^struct mx_ro \{.*?^\};\n",
          r"^static const struct \{\n\tu8 reg, mask;.*?^\} c49_regs\[\] = .*?^\};\n")
PROBE00, PROBE06 = 0x15, 0x6c          # CHG, BUCK, WDTEN; CNFG_06 CHGPROT unlocked
# injections, per poll (bit mask)
INJ_WFAIL, INJ_RBBAD, INJ_FBFAIL, INJ_USBC, INJ_SFAIL = 1, 2, 4, 8, 16
# cable kinds (ground truth): (class 0 none / 1 CHGIN / 2 WCIN, BC_STATUS, CC_STATUS0, PD_STATUS1, VBYP)
(K_NONE, K_SDP, K_CDP, K_DCP, K_DCP_RP3, K_DCP_RP2, K_SDP_RP3, K_PRCHG, K_DCDTMO, K_NOBC, K_PD, K_WL,
 K_HV, K_SDP_RP2, K_CDP_PR, K_CDP_RP3) = range(16)
KIND = {
    K_NONE: (0, 0x00, 0x00, 0x00, 0),
    K_SDP: (1, 0x81, 0x11, 0x00, 4900),
    K_CDP: (1, 0x82, 0x11, 0x00, 4900),
    K_DCP: (1, 0x83, 0x11, 0x00, 4900),
    K_DCP_RP3: (1, 0x83, 0x31, 0x00, 4900),
    K_DCP_RP2: (1, 0x83, 0x21, 0x00, 4900),
    K_SDP_RP3: (1, 0x81, 0x31, 0x00, 4900),
    K_PRCHG: (1, 0x81 | (1 << 3), 0x11, 0x00, 4900),
    K_DCDTMO: (1, 0x81 | 0x04, 0x11, 0x00, 4900),
    K_NOBC: (1, 0x80, 0x11, 0x00, 4900),
    K_PD: (1, 0x83, 0x31, 0x10, 4900),
    K_WL: (2, 0x00, 0x00, 0x00, 0),
    K_HV: (1, 0x83, 0x11, 0x00, 9100),
    K_SDP_RP2: (1, 0x81, 0x21, 0x00, 4900),
    K_CDP_PR: (1, 0x82 | (4 << 3), 0x11, 0x00, 4900),
    K_CDP_RP3: (1, 0x82, 0x31, 0x00, 4900),
}
CABLE_NONE, CABLE_WL = 1, 10


def cut_opt(text, name):
    if not re.search(r"^static [^\n]*\b%s\(" % name, text, re.M):
        return ""
    return cut_func(text, name)


def defines(text):
    out, cur = [], None
    for l in text.splitlines():
        if cur is not None:
            cur.append(l)
            if not l.endswith("\\"):
                out.append("\n".join(cur))
                cur = None
            continue
        if l.startswith("#define "):
            if l.endswith("\\"):
                cur = [l]
            else:
                out.append(l)
    return "\n".join(out)


HARNESS_HEAD = r"""
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef int32_t s32;
typedef uint64_t u64; typedef int64_t s64; typedef int8_t s8;
#define BIT(n) (1U << (n))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#define clamp(v, lo, hi) min(max(v, lo), hi)
#define clamp_t(t, v, lo, hi) ((t)clamp(v, lo, hi))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define EPERM 1
#define EIO 5
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
static u64 div_u64(u64 a, unsigned int b) { return a / b; }
static s64 div_s64(s64 a, int b) { return a / b; }
struct device; struct i2c_client; struct power_supply; struct iio_channel;
struct i2c_adapter { int nr; };
struct mutex { int x; }; struct work_struct { int x; }; struct delayed_work { struct work_struct work; };
struct notifier_block { int x; }; struct wakeup_source { int x; };
union i2c_smbus_data { u8 byte; u16 word; u8 block[34]; };
#define I2C_SMBUS_READ 1
#define I2C_SMBUS_WRITE 0
#define I2C_SMBUS_BYTE_DATA 2
#define I2C_SMBUS_WORD_DATA 3
enum { POWER_SUPPLY_STATUS_UNKNOWN, POWER_SUPPLY_STATUS_CHARGING, POWER_SUPPLY_STATUS_DISCHARGING,
       POWER_SUPPLY_STATUS_NOT_CHARGING, POWER_SUPPLY_STATUS_FULL };
enum { POWER_SUPPLY_HEALTH_UNKNOWN, POWER_SUPPLY_HEALTH_GOOD, POWER_SUPPLY_HEALTH_OVERHEAT,
       POWER_SUPPLY_HEALTH_DEAD, POWER_SUPPLY_HEALTH_OVERVOLTAGE, POWER_SUPPLY_HEALTH_COLD };
enum { POWER_SUPPLY_CHARGE_TYPE_NONE, POWER_SUPPLY_CHARGE_TYPE_FAST };
#define to_delayed_work(w) container_of(w, struct delayed_work, work)
"""

HARNESS_STUBS = r"""
static struct mx_ro M;
static struct i2c_adapter ADAP;
static struct wakeup_source WS;
static u8 chg[256];
static u64 g_now;
/* the world */
static int w_class, w_bc, w_cc0, w_pd1, w_vbyp, w_cap, w_dtls, collapse;
static int usbc_fail;
static unsigned long rfail_ppm, rng_state;
static int inj_wfail, inj_rbbad, inj_fbfail;
static int viol, kbad, kicks_now;
static int k09, k02, k03, k04;
static bool wd_exp;
static u64 wd_t;
static long aicl_due = -1;
static unsigned long nwr49;
static int ws_held;
/* the int15 shared CNFG_00 lock: nesting, unheld release, held at the end of a
 * poll, or (LOCK_ALL: every CNFG_00 write; else the chg-49 safety stop) a
 * CNFG_00 write without it: violations 64 / 128 */
static int cnfg00_locked;
static void exynos9810_max77705_chg_cnfg00_lock(void) { if (cnfg00_locked) viol |= 64; cnfg00_locked = 1; }
static void exynos9810_max77705_chg_cnfg00_unlock(void) { if (!cnfg00_locked) viol |= 64; cnfg00_locked = 0; }
#define ktime_get_boottime() ((s64)0)
#define ktime_to_ms(x) (g_now + (u64)(x))
#define dev_err(d, ...) ((void)(d))
#define dev_info(d, ...) ((void)(d))
#define dev_warn(d, ...) ((void)(d))
#define mutex_lock(l) ((void)(l))
#define mutex_unlock(l) ((void)(l))
#define msecs_to_jiffies(x) (x)
static int system_power_efficient_wq;
static bool queue_delayed_work(int wq, struct delayed_work *dw, unsigned long d)
{
	(void)wq;
	if (dw == &M.aicl)
		aicl_due = (long)(g_now + d);
	return true;
}
static void __pm_stay_awake(struct wakeup_source *ws) { (void)ws; ws_held = 1; }
static void __pm_relax(struct wakeup_source *ws) { (void)ws; ws_held = 0; }
static int exynos9810_display_is_on(void) { return -19; }
static unsigned long rnd(void)
{
	rng_state = rng_state * 6364136223846793005UL + 1442695040888963407UL;
	return (rng_state >> 33) % 1000000;
}
static int ilim_ma(u8 r) { r &= 0x7f; return r <= 3 ? 100 : r >= 0x7f ? 3200 : (r + 1) * 25; }
/* the source: above its capacity AICL is active, or (collapse) the input sags */
static int over(void) { return w_class == 1 && w_cap && ilim_ma(chg[0xc0]) > w_cap; }
static u8 chg_read(u8 reg)
{
	int ov = over();
	u8 dt;

	switch (reg) {
	case 0xb2:	/* INT_OK: BATP, CHGIN_OK, WCIN_OK, AICL_OK */
		return BIT(2) | (w_class == 1 && !(ov && collapse == 1) ? BIT(6) : 0) |
		       (w_class == 2 ? BIT(5) : 0) | (ov ? 0 : BIT(7));
	case 0xb3:	/* DETAILS_00: AUTOIBUS, CHGIN_DTLS, WCIN_DTLS */
		return BIT(7) | (w_class == 1 ? ((ov && collapse ? 1 : 3) << 5) : 0) |
		       (w_class == 2 ? (3 << 3) : 0);
	case 0xb4:	/* DETAILS_01: BAT_DTLS 3, CHG_DTLS */
		if (!w_class)
			dt = 0x8;
		else if (!(chg[0xb7] & 1))
			dt = 0x8;
		else if (wd_exp)
			dt = 0xb;
		else
			dt = w_dtls;
		return (3 << 4) | dt;
	default:
		return chg[reg];
	}
}
static u8 usbc_read(u8 reg)
{
	switch (reg) {
	case 0x08: return w_bc;
	case 0x0a: return w_cc0;
	case 0x0d: return w_pd1;
	default: return 0;
	}
}
static void wd_tick(void)
{
	if (w_class && (chg[0xb7] & 1) && !wd_exp && g_now - wd_t > 80000)
		wd_exp = true;
}
static int is49(u8 r) { return r == 0xb9 || r == 0xba || r == 0xbb || r == 0xc0; }
static int i2c_smbus_xfer(struct i2c_adapter *a, u16 addr, unsigned short flags, char rw, u8 cmd,
			  int size, union i2c_smbus_data *d)
{
	u8 old, nv;

	(void)a; (void)flags; (void)size;
	if (rw == I2C_SMBUS_READ) {
		if (rfail_ppm && rnd() < rfail_ppm)
			return -EIO;
		if (addr == 0x25 && usbc_fail)
			return -EIO;
		d->byte = addr == 0x69 ? chg_read(cmd) : addr == 0x25 ? usbc_read(cmd) : 0;
		d->word = d->byte;
		return 0;
	}
	nv = d->byte;
	if (addr != 0x69) { viol |= 1; return -EIO; }
	old = chg[cmd];
	switch (cmd) {
	case 0xb7:
		if ((old ^ nv) & ~0x01) viol |= 2;
		if (!cnfg00_locked && (LOCK_ALL || M.c49_unsafe)) viol |= 128;
		break;
	case 0xbd: if ((old ^ nv) & ~0x03) viol |= 4; break;
	case 0xb9: if ((old ^ nv) & ~0x3f) viol |= 8; break;
	case 0xba: if ((old ^ nv) & ~0x07) viol |= 8; break;
	case 0xc0: if ((old ^ nv) & ~0x7f) viol |= 8; break;
	case 0xbb:
		if (((old ^ nv) & ~0x3f) || ((nv & 0x3f) != 0x13 && (nv & 0x3f) != 0x03))
			viol |= 16;
		break;
	default: viol |= 32; return -EIO;
	}
	if (is49(cmd)) {
		nwr49++;
		if (M.c49_dead && inj_fbfail)
			return -EIO;
		if (inj_wfail) { inj_wfail = 0; return -EIO; }
		if (inj_rbbad) { inj_rbbad = 0; chg[cmd] = nv ^ 0x01; return 0; }
	}
	if (cmd == 0xbd && (nv & 3) == 1) {
		/* I5: the kick, in a verified safe state only */
		const u8 *p = M.chg_cfg0;
		int i;

		kicks_now++;
		wd_t = g_now;
		if (M.c49_unsafe) kbad |= 1;
		if (M.c49_cur_en) {
			if (chg[0xb9] != M.c49_exp02 || chg[0xba] != M.c49_exp03 || chg[0xc0] != M.c49_exp09)
				kbad |= 2;
		} else if (chg[0xb9] != p[2] || ((M.c49_cv_en) && (chg[0xba] != p[3] || chg[0xc0] != p[9]))) {
			kbad |= 4;
		}
		if (M.c49_cv_en) {
			if (chg[0xbb] != M.c49_exp04) kbad |= 2;
		} else if (chg[0xbb] != p[4]) {
			kbad |= 4;
		}
		if (chg[0xb7] != p[0]) kbad |= 8;
		for (i = 0; i < 16; i++)
			;
		k09 = chg[0xc0]; k02 = chg[0xb9]; k03 = chg[0xba]; k04 = chg[0xbb];
	}
	if (cmd == 0xb7 && !(old & 1) && (nv & 1)) {
		wd_exp = false;
		wd_t = g_now;
	}
	chg[cmd] = nv;
	return 0;
}
"""

HARNESS_MAIN = r"""
/* mx_sample()'s charger part and its classification (int14 code) */
static int do_sample(struct mx_snap *s, int bi, int tb, int tc, int tu, int v, int cap, int iavg)
{
	int ret, vbus;
	u8 b;

	memset(s, 0, sizeof(*s));
	s->t_ms = g_now;
	ret = mx_read_u8(&M, 0x69, CHG_REG_INT_OK, &s->int_ok) ?:
	      mx_read_u8(&M, 0x69, CHG_REG_DTLS_00, &s->dtls0) ?:
	      mx_read_u8(&M, 0x69, CHG_REG_DTLS_01, &s->dtls1) ?:
	      mx_read_u8(&M, 0x69, CHG_REG_DTLS_02, &s->dtls2) ?:
	      mx_read_u8(&M, 0x69, CHG_REG_CNFG_00, &s->cnfg00) ?:
	      mx_read_u8(&M, 0x69, CHG_REG_CNFG_02, &s->cnfg02) ?:
	      mx_read_u8(&M, 0x69, CHG_REG_CNFG_03, &s->cnfg03) ?:
	      mx_read_u8(&M, 0x69, CHG_REG_CNFG_04, &s->cnfg04) ?:
	      mx_read_u8(&M, 0x69, CHG_REG_CNFG_09, &s->cnfg09) ?:
	      mx_read_u8(&M, 0x69, CHG_REG_CNFG_10, &s->cnfg10);
	if (ret)
		return ret;
	ret = mx_read_u8(&M, MX_ADDR_USBC, USBC_REG_BC_STATUS, &b);
	s->bc = ret ? ret : b;
	ret = mx_read_u8(&M, MX_ADDR_USBC, USBC_REG_CC_STATUS0, &b);
	s->cc0 = ret ? ret : b;
	ret = mx_read_u8(&M, MX_ADDR_USBC, USBC_REG_PD_STATUS1, &b);
	s->pd1 = ret ? ret : b;
	s->present = true;
	s->vcell_mv = s->avgvcell_mv = v;
	s->iavg_ma = iavg;
	s->capacity = cap;
	s->vbyp_mv = w_class == 1 ? w_vbyp : 0;
	if (s->int_ok & INT_OK_WCIN) {
		s->cable = CABLE_WIRELESS;
		s->input_ma = conv_wcin_ilim(s->cnfg10);
	} else if (s->int_ok & INT_OK_CHGIN) {
		s->cable = CABLE_TA;
		if (s->bc >= 0 && BC_CHGTYP(s->bc) == CHGTYP_SDP)
			s->cable = CABLE_USB;
		else if (s->bc >= 0 && BC_CHGTYP(s->bc) == CHGTYP_CDP)
			s->cable = CABLE_USB_CDP;
		s->input_ma = conv_chgin_ilim(s->cnfg09);
	} else {
		s->cable = CABLE_NONE;
		s->input_ma = 0;
	}
	if (DTLS00_CHGIN(s->dtls0) == IN_DTLS_OV || DTLS00_WCIN(s->dtls0) == IN_DTLS_OV)
		s->in_fault = "input overvoltage (CHGIN/WCIN_DTLS 10)";
	else if (DTLS00_CHGIN(s->dtls0) == IN_DTLS_UV || DTLS00_WCIN(s->dtls0) == IN_DTLS_UV)
		s->in_fault = "input undervoltage (CHGIN/WCIN_DTLS 01)";
	else if (!((s->int_ok & INT_OK_CHGIN) && DTLS00_CHGIN(s->dtls0) == IN_DTLS_VALID) &&
		 !((s->int_ok & INT_OK_WCIN) && DTLS00_WCIN(s->dtls0) == IN_DTLS_VALID))
		s->in_fault = "no valid input (CHGIN/WCIN_OK with DTLS 11)";
	else
		s->in_fault = NULL;
	s->vmax_uv = s->cable == CABLE_NONE ? 0 : (s->vbyp_mv > 7500 ? 9000000 : 5000000);
	vbus = s->cable == CABLE_WIRELESS ? DTLS00_WCIN(s->dtls0) : DTLS00_CHGIN(s->dtls0);
	if (s->cable != CABLE_NONE && vbus == 0x2)
		s->health = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
	else if (s->cable != CABLE_NONE && s->cable != CABLE_WIRELESS &&
		 vbus <= 0x1 && (DTLS01_CHG(s->dtls1) & 0x8) &&
		 (s->cnfg00 & CNFG00_BUCK) && (s->cnfg00 & CNFG00_CHG))
		s->health = POWER_SUPPLY_HEALTH_UNKNOWN;
	else
		s->health = mx_temp_health(&M, tb);
	if (!bi)
		s->health = POWER_SUPPLY_HEALTH_UNKNOWN;
	if (s->cable == CABLE_NONE) {
		s->status = POWER_SUPPLY_STATUS_DISCHARGING;
	} else if (s->health == POWER_SUPPLY_HEALTH_OVERVOLTAGE ||
		   s->health == POWER_SUPPLY_HEALTH_UNKNOWN) {
		s->status = POWER_SUPPLY_STATUS_DISCHARGING;
	} else {
		s->status = chg_dtls_status(DTLS01_CHG(s->dtls1));
		if (s->status == POWER_SUPPLY_STATUS_DISCHARGING)
			s->status = POWER_SUPPLY_STATUS_NOT_CHARGING;
	}
	s->temp_dc = tb;
	{
		int i;

		for (i = 0; i < THERM_NUM; i++)
			s->therm_ok[i] = s->therm_fresh[i] = s->therm_in_table[i] = true;
	}
	s->therm_dc[THERM_BATT] = tb;
	s->therm_dc[THERM_CHG] = tc;
	s->therm_dc[THERM_USB] = tu;
	s->valid = true;
	return 0;
}

static int w_tb, w_tc, w_tu, w_v, w_capa, w_iavg, w_lcd, w_siop;

static void run_aicl_until(u64 t)
{
	while (aicl_due >= 0 && (u64)aicl_due <= t) {
		u8 before;

		g_now = (u64)aicl_due;
		aicl_due = -1;
		wd_tick();
		before = chg[0xc0];
		viol = 0;
		mx_aicl_work(&M.aicl.work);
		if (cnfg00_locked) { viol |= 64; cnfg00_locked = 0; }
		printf("A %llu %d %d %d %d %d %d %d\n", (unsigned long long)g_now, before, chg[0xc0],
		       M.c49_dead, M.c49_unsafe, viol, chg[0xb7], w_class);
	}
}

int main(void)
{
	char op[4];

	while (scanf("%3s", op) == 1) {
		if (op[0] == 'S') {
			int cur, hv, cv, p09, p02, p03, p04, i;
			unsigned long seed;

			if (scanf("%d %d %d %d %d %d %d %lu %d %lu", &cur, &hv, &cv, &p09, &p02, &p03, &p04,
				  &rfail_ppm, &collapse, &seed) != 10)
				return 1;
			memset(&M, 0, sizeof(M));
			memset(chg, 0, sizeof(chg));
			chg[0xb7] = """ + str(PROBE00) + r"""; chg[0xbd] = """ + str(PROBE06) + r""";
			chg[0xb9] = p02; chg[0xba] = p03; chg[0xbb] = p04; chg[0xc0] = p09; chg[0xc1] = 0x13;
			for (i = 0xb7; i <= 0xc5; i++)
				M.chg_cfg0[i - 0xb7] = chg[i];
			M.adap = &ADAP;
			M.kick_ws = &WS;
			M.kick_en = true;
			M.restart_en = true;
			M.c49_cur_en = cur;
			M.c49_hv_en = cur && hv;
			M.c49_cv_en = cv;
			M.siop = 100;
			M.c49_last_type = -1;
			M.t49_expired_ms = T49_EXPIRED_MS;
			M.t49_disp = -1;
			M.t_high = 500; M.t_high_rec = 450; M.t_low = 0; M.t_low_rec = 50;
			M.temp_health = POWER_SUPPLY_HEALTH_GOOD;
			for (i = 0; i < THERM_NUM; i++)
				M.therm[i].ch = (void *)&M;
			rng_state = seed;
			w_class = 0; w_cap = 0; wd_exp = false; wd_t = 0; g_now = 0; aicl_due = -1;
			mx_chg49_arm(&M);
			printf("S %d %d %d\n", M.c49_cur_en, M.c49_hv_en, M.c49_cv_en);
		} else if (op[0] == 'W') {
			unsigned long long t;

			if (scanf("%llu %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d", &t, &w_class, &w_bc,
				  &w_cc0, &w_pd1, &w_vbyp, &w_cap, &w_tb, &w_tc, &w_tu, &w_v, &w_capa, &w_dtls,
				  &w_iavg, &w_lcd, &w_siop, &collapse) != 17)
				return 1;
			run_aicl_until(t);
			g_now = t;
			if (!w_class) {
				wd_exp = false;
				wd_t = g_now;
			}
			wd_tick();
		} else if (op[0] == 'P') {
			unsigned long long t;
			int inj, bi, b09, b02, b03, b04, sret;
			struct mx_snap s;
			const char *why;

			if (scanf("%llu %d %d", &t, &inj, &bi) != 3)
				return 1;
			run_aicl_until(t);
			g_now = t;
			wd_tick();
			inj_wfail = !!(inj & """ + str(INJ_WFAIL) + r""");
			inj_rbbad = !!(inj & """ + str(INJ_RBBAD) + r""");
			inj_fbfail = !!(inj & """ + str(INJ_FBFAIL) + r""");
			usbc_fail = !!(inj & """ + str(INJ_USBC) + r""");
			b09 = chg[0xc0]; b02 = chg[0xb9]; b03 = chg[0xba]; b04 = chg[0xbb];
			viol = kbad = kicks_now = 0;
			k09 = k02 = k03 = k04 = -1;
			nwr49 = 0;
			M.siop = w_siop;
			M.t49_disp = (s8)w_lcd;
			sret = (inj & """ + str(INJ_SFAIL) + r""") ? -EIO :
			       do_sample(&s, bi, w_tb, w_tc, w_tu, w_v, w_capa, w_iavg);
			mx_kick_supervise(&M, sret ? NULL : &s);
			if (cnfg00_locked) { viol |= 64; cnfg00_locked = 0; }
			if (!sret)
				M.snap = s;
			why = M.kicking ? NULL : M.kick_why;
			inj_wfail = inj_rbbad = inj_fbfail = usbc_fail = 0;
			printf("P %llu %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %llu %lu %d %d %d %d %d|%s\n",
			       t, kicks_now > 0, kbad, viol, chg[0xc0], chg[0xb9], chg[0xba], chg[0xbb], chg[0xb7],
			       b09, b02, b03, b04, M.c49_dead, M.c49_unsafe, k09, k02, k03, k04,
			       sret ? -1 : s.cable, sret ? -1 : DTLS00_CHGIN(s.dtls0), sret ? -1 : DTLS01_CHG(s.dtls1),
			       (unsigned long long)M.t49_expired_ms, nwr49, M.c49_aicl_ma, sret != 0,
			       M.c49_tgt.type, wd_exp, ws_held, why ? why : "-");
		} else if (op[0] == 'X') {
			unsigned long long t;
			int reg, val;

			if (scanf("%llu %d %d", &t, &reg, &val) != 3)
				return 1;
			run_aicl_until(t);
			g_now = t;
			if (!M.c49_dead && !M.c49_unsafe)
				chg[reg & 0xff] = val;	/* behind the driver's back */
		} else if (op[0] == 'U') {
			unsigned long long t;
			int b04;

			if (scanf("%llu", &t) != 1)
				return 1;
			run_aicl_until(t);
			g_now = t;
			b04 = chg[0xbb];
			viol = 0;
			M.stopping = true;
			mx_chg_restart_unbind(&M);
			mx_chg49_unbind(&M);
			if (cnfg00_locked) { viol |= 64; cnfg00_locked = 0; }
			aicl_due = -1;
			printf("U %d %d %d %d %d %d %d %d\n", chg[0xc0], chg[0xb9], chg[0xbb], b04, chg[0xb7],
			       viol, M.c49_unsafe, M.c49_dead);
		}
	}
	return 0;
}
"""


def build(src, tmp):
    text = open(os.path.join(src, DRV)).read()
    blocks = []
    for pat in BLOCKS:
        mm = re.search(pat, text, re.M | re.S)
        if mm:
            blocks.append(mm.group(0))
    body = "".join(cut_opt(text, n) for n in FUNCS)
    # int15 R1: once G-CHG-RESTART's own CNFG_00 RMW takes the shared lock (the
    # tree merged with integration-15), every CNFG_00 write must hold it
    lock_all = "exynos9810_max77705_chg_cnfg00_lock" in cut_opt(text, "mx_chg_restart")
    c = (HARNESS_HEAD + "#define LOCK_ALL %d\n" % lock_all + defines(text) + "\n" + "".join(blocks) +
         HARNESS_STUBS + body + HARNESS_MAIN)
    cf = os.path.join(tmp, "c49.c")
    open(cf, "w").write(c)
    exe = os.path.join(tmp, "c49")
    r = subprocess.run(["cc", "-O1", "-w", "-o", exe, cf], capture_output=True, text=True)
    if r.returncode:
        sys.exit("chg49-test: build failed\n" + r.stderr[:6000])
    return exe


# ---- 4.9 (sec_battery.c, max77705-muic.c, crownlte DT), mA, mV
T_NONE, T_CONS, T_USB, T_CDP, T_TA, T_TIMEOUT, T_HV = "none", "cons", "USB", "CDP", "TA", "TIMEOUT", "9V_TA"
CABLE_INFO = {T_USB: (475, 550), T_CDP: (1500, 1500), T_TA: (1800, 2100), T_TIMEOUT: (500, 500),
              T_HV: (1650, 2850)}


def ilim_code(ma):
    ma = min(ma, 3200)
    return 0 if ma < 100 else ma // 25 - 1


def cc_code(ma):
    ma = min(ma, 3150)
    return 0 if ma < 100 else ma // 50


def ilim_ma(code):
    code &= 0x7f
    return 100 if code <= 3 else 3200 if code >= 0x7f else (code + 1) * 25


def cc_ma(code):
    code &= 0x3f
    return 100 if code <= 2 else code * 50


def cv_mv(code):
    code &= 0x3f
    return code * 50 + 4000 if code <= 4 else (code - 4) * 10 + 4200


class TempHealth:
    """int14's own battery health check (mx_temp_health(), *_normal values):
    the kick's battery/input check, not a 4.9 state"""

    def __init__(self):
        self.h = "GOOD"

    def step(self, t):
        if self.h == "OVERHEAT" and t <= 450:
            self.h = "GOOD"
        elif self.h == "COLD" and t >= 50:
            self.h = "GOOD"
        if t >= 500:
            self.h = "OVERHEAT"
        elif t <= 0:
            self.h = "COLD"
        return self.h == "GOOD"


def cv_code(mv):
    return (mv - 4000) // 50 if mv <= 4200 else (mv - 4200) // 10 + 4


def cons_codes(p09, p02):
    """the conservative values: <= probe, <= 425 mA input, <= 500 mA charging"""
    return min(p09 & 0x7f, ilim_code(425)), min(p02 & 0x3f, cc_code(500))


def type49(kind, hv_samples, hv_en, cur_en):
    """4.9's cable for the attached kind (ground truth); T_CONS where this
    driver keeps the conservative values"""
    cls, bc, cc0, pd1, vbyp = KIND[kind]
    if cls == 0:
        return T_NONE
    if cls == 2 or (pd1 & 0x10) or not cur_en:
        return T_CONS
    if hv_samples >= 2:
        return T_HV if hv_en else T_CONS
    chgtyp, pr, dcd = bc & 3, (bc >> 3) & 7, bc & 4
    if chgtyp == 1:
        if dcd:
            return T_TIMEOUT
        return T_TA if 1 <= pr <= 5 else T_USB
    if chgtyp == 2:
        return T_TA if 1 <= pr <= 5 else T_CDP
    if chgtyp == 3:
        return T_TA
    return T_TIMEOUT


def rp49(kind, typ):
    cc0 = KIND[kind][2]
    if typ not in (T_USB, T_TA) or (cc0 & 7) != 1:
        return -1
    return (cc0 >> 4) & 3


def table49(typ, rp):
    tin, tcc = CABLE_INFO[typ]
    if rp == 3:
        tin, tcc = 3000, 2850
    elif rp == 2:
        tin, tcc = 1500, 1500
    return tin, tcc


def cap49(b, kind, typ, rp, cons):
    """I2: the highest input / charging current 4.9 allows for this cable and
    policy state (chg_limit and AICL only lower it further)"""
    if typ == T_NONE:
        return None
    if typ == T_CONS:
        return ilim_ma(cons[0]), cc_ma(cons[1])
    tin, tcc = table49(typ, rp)
    if b.mix_limit:
        tin = min(tin, 425)
    if b.siop < 100:
        tcc = min(tcc, 1800)
        tin = min(tin, 500 if typ == T_HV else 1200)
    if b.current_event & k49.LOW_SW:
        tcc = min(tcc, 950)
    elif b.current_event & k49.HIGH_SW:
        tcc = min(tcc, 1400)
    elif b.current_event & k49.LOW_TEMP:
        tcc = min(tcc, 950)
    return ilim_ma(ilim_code(tin)), cc_ma(cc_code(tcc))


class Cur49:
    """4.9 sec_bat_set_charging_current() with its call sites (parity)"""

    def __init__(self):
        self.typ, self.rp = None, None
        self.chg_limit, self.max_mw, self.aicl = False, 0, 0
        self.last = None
        self.last_siop = self.last_aicl = None

    def event(self, typ, rp):
        if typ != self.typ:
            self.typ, self.rp = typ, rp
            self.chg_limit, self.max_mw, self.aicl = False, 0, 0
            return True
        if rp != self.rp:                 # sec_bat_set_rp_current()
            self.rp = rp
            self.max_mw, self.aicl = 0, 0
            return True
        return False

    def currents(self, b, tc):
        tin, tcc = table49(self.typ, self.rp)
        vin = 9 if self.typ == T_HV else 5
        inp, cc = self.aicl or tin, tcc
        if b.mix_limit:
            inp = min(4350 * 450 // (vin * 90) // 10, 450)
        elif b.siop >= 100:
            hvw, pw = self.typ == T_HV, self.max_mw >= 14500
            if not self.chg_limit and hvw and tc >= 460:
                inp, cc, self.chg_limit = 1000, 1700, True
            elif not self.chg_limit and pw and tc >= 460:
                inp, cc, self.chg_limit = 1800, 2100, True
            elif self.chg_limit and (hvw or pw):
                if tc <= 440:
                    inp, cc, self.chg_limit = tin, tcc, False
                else:
                    inp, cc = 1000, 1700
        if b.siop < 100:
            cc = min(cc, 1800)
            inp = min(inp, 500 if self.typ == T_HV else 1200)
        if b.current_event & k49.LOW_SW:
            cc = min(cc, 950)
        elif b.current_event & k49.HIGH_SW:
            cc = min(cc, 1400)
        elif b.current_event & k49.LOW_TEMP:
            cc = min(cc, 950)
        self.max_mw = max(self.max_mw, vin * inp)
        return ilim_code(inp), cc_code(cc), 1


class Seq:
    def __init__(self, name, cur=1, hv=0, cv=1, probe=(0x13, 0x09, 0x02, 0x13), rfail=0, collapse=0,
                 seed=1, clean=True):
        self.name, self.cur, self.hv, self.cv = name, cur, hv, cv
        self.probe, self.rfail, self.collapse, self.seed = probe, rfail, collapse, seed
        self.clean = clean and not collapse
        self.ev = []        # ('W', t, world) ('P', t, inj, bi) ('U', t)

    def world(self, t, **w):
        self.ev.append(("W", t, w))
        if w.get("cap"):
            self.clean = False

    def corrupt(self, t, reg, val):
        self.ev.append(("X", t, reg, val))
        self.clean = False

    def poll(self, t, inj=0, bi=1):
        self.ev.append(("P", t, inj, bi))
        if inj:
            self.clean = False

    def unbind(self, t):
        self.ev.append(("U", t))


DEFW = dict(kind=K_SDP, cap=0, tb=300, tc=300, tu=300, v=3900, capa=60, dtls=1, iavg=300, lcd=0, siop=100)


def wline(t, w, collapse):
    cls, bc, cc0, pd1, vbyp = KIND[w["kind"]]
    return "W %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d" % (
        t, cls, bc, cc0, pd1, vbyp, w["cap"], w["tb"], w["tc"], w["tu"], w["v"], w["capa"], w["dtls"],
        w["iavg"], w["lcd"], w["siop"], collapse)


def run(exe, seqs):
    lines = []
    for q in seqs:
        lines.append("S %d %d %d %d %d %d %d %d %d %d" % (q.cur, q.hv, q.cv, q.probe[0], q.probe[1],
                                                       q.probe[2], q.probe[3], q.rfail, q.collapse, q.seed))
        w = dict(DEFW)
        for e in q.ev:
            if e[0] == "W":
                w.update(e[2])
                lines.append(wline(e[1], w, q.collapse))
            elif e[0] == "P":
                lines.append("P %d %d %d" % (e[1], e[2], e[3]))
            elif e[0] == "X":
                lines.append("X %d %d %d" % (e[1], e[2], e[3]))
            else:
                lines.append("U %d" % e[1])
    out = subprocess.run([exe], input="\n".join(lines) + "\n", capture_output=True, text=True,
                         check=True).stdout.splitlines()
    res, oi = [], 0
    for q in seqs:
        assert out[oi].startswith("S"), out[oi]
        armed = [int(x) for x in out[oi].split()[1:]]
        oi += 1
        recs = []
        while oi < len(out) and not out[oi].startswith("S"):
            recs.append(out[oi])
            oi += 1
        res.append(check_seq(q, armed, recs))
    return res


def check_seq(q, armed, recs):
    """the invariants I1-I7 and, on clean sequences, 4.9 parity. Returns
    (bad list, per-poll records)"""
    cur, hv, cv = armed
    p09, p02, p03, p04 = q.probe
    cons = cons_codes(p09, p02)
    b = Sec49(True)
    c = Cur49()
    th = TempHealth()
    bad, polls = [], []
    w = dict(DEFW)
    wi = 0
    worlds = [e for e in q.ev if e[0] == "W"]
    pevs = [e for e in q.ev if e[0] == "P"]
    hv_samples = 0
    unsafe = False
    dead_seen = sfail_seen = False
    poll_s = None
    pi = 0
    prev_in, prev_cc = ilim_ma(p09), cc_ma(p02)
    clean = q.clean and not q.rfail
    for r in recs:
        if r.startswith("A"):
            f = [int(x) for x in r.split()[1:]]
            t, before, after, dead, uns, viol, r00, wcls = f
            if viol:
                bad.append((t, "I1 AICL wrote outside its field (viol %x)" % viol))
            if (after & 0x7f) > (before & 0x7f):
                bad.append((t, "I4 an AICL step raised the input limit %02x -> %02x" % (before, after)))
            continue
        if r.startswith("U"):
            f = [int(x) for x in r.split()[1:]]
            u09, u02, u04, b04, u00, viol, uns, dead = f
            if viol:
                bad.append((0, "I1 unbind wrote outside a field (viol %x)" % viol))
            if cur and not uns and ((u09 & 0x7f) > max(cons[0], 0) and (u09 & 0x7f) > cons[0] or
                                     (u02 & 0x3f) > cons[1]):
                bad.append((0, "I7 unbind left input/charging current above the conservative values: %02x/%02x" %
                            (u09, u02)))
            if (u04 & 0x3f) > (b04 & 0x3f):
                bad.append((0, "I7 unbind raised the CV %02x -> %02x" % (b04, u04)))
            continue
        head, why = r.split("|", 1)
        f = [int(x) for x in head.split()[1:]]
        (t, kick, kbad, viol, r09, r02, r03, r04, r00, b09, b02, b03, b04, dead, uns, k09, k02, k03, k04,
         scable, schgin, sdtls, exp_ms, nw, daicl, sfail, ttype, wdexp, wsheld) = f
        ev = pevs[pi]
        pi += 1
        inj, bi = ev[2], ev[3]
        while wi < len(worlds) and worlds[wi][1] <= t:
            w.update(worlds[wi][2])
            wi += 1
        kind = w["kind"]
        cls = KIND[kind][0]
        if not sfail:
            hv_samples = min(hv_samples + 1, 2) if scable not in (CABLE_NONE, CABLE_WL) and KIND[kind][4] > 7500 else 0
        typ = type49(kind, hv_samples, hv, cur)
        if typ == T_HV and hv_samples < 2:
            typ = T_TA
        rp = rp49(kind, typ)
        b.siop = w["siop"]
        polls.append((t, kick, (r09, r02, r03, r04, r00), why, nw, dead, uns, schgin))
        unsafe_before = unsafe
        dead_before = dead_seen
        dead_seen = dead_seen or bool(dead)
        sfail_seen = sfail_seen or bool(sfail)
        # I1, I5, I6
        if viol:
            bad.append((t, "I1 a write outside the allowed fields (viol %x)" % viol))
        if kick and kbad:
            bad.append((t, "I5 kick in an unverified state (kbad %x: 1 unsafe, 2 not the verified value, "
                           "4 closed gate not at probe, 8 CNFG_00 not at probe)" % kbad))
        if unsafe and kick:
            bad.append((t, "I6 a kick after no safe state could be verified"))
        if uns and not unsafe and (r00 & 1):
            bad.append((t, "I6 no safe state, but CNFG_00 CHG still set (charging not ended)"))
        unsafe = unsafe or bool(uns)
        # the 4.9 policy on what the driver sampled (skipped where the driver skips it)
        if not sfail:
            prev_in = 500 if scable == CABLE_WL else ilim_ma(b09)
            prev_cc = cc_ma(b02)
            hok = th.step(w["tb"])      # updated on every sample, as mx_temp_health()
            bi = bi and hok
        if sfail or unsafe_before:
            on = allow49 = False
            r_ = None
        else:
            dcable = k49.NONE if scable == CABLE_NONE else (k49.WL if scable == CABLE_WL else k49.USB)
            # the full monitor poll on the driver's 30 s clock (t49_poll_s; 4.9
            # counts monitor runs: the same while no poll is missed)
            if dcable != k49.NONE and b.cable_type == k49.NONE:
                poll_s = None
            full = dcable != k49.NONE and (poll_s is None or t // 1000 - poll_s >= 30)
            if full:
                poll_s = t // 1000
            b.polling_count = 1 if full else 2
            r_ = b.poll(t // 1000, w["tb"], w["tc"], w["tu"], dcable, w["v"], w["v"],
                        500 if scable == CABLE_WL else prev_in, prev_cc, b.float_voltage if cv else 4350,
                        sdtls, w["iavg"], w["capa"], w["lcd"], vbus=3 if scable == CABLE_WL else schgin)
            allow49 = r_ is not None and b.health == "GOOD" and b.status != "NOT_CHARGING" and \
                (not b.charging_block or (b.charging_mode == "NONE" and not b.swelling_mode and not b.gate))
        # I2: caps for the cable actually attached
        cap = cap49(b, kind, typ, rp, cons)
        if cur and cap and not sfail and not unsafe:
            for nm, regs in (("after the poll", (r09, r02)), ("at the kick", (k09, k02))):
                if regs[0] < 0:
                    continue
                if ilim_ma(regs[0]) > cap[0] or cc_ma(regs[1]) > cap[1]:
                    bad.append((t, "I2 %s: input %d mA / charging %d mA above 4.9's cap %d/%d for %s Rp %d" %
                                (nm, ilim_ma(regs[0]), cc_ma(regs[1]), cap[0], cap[1], typ, rp)))
        # I3: the swelling CV
        if cv and not unsafe and b.float_voltage == 4150:
            for nm, v4 in (("after the poll", r04), ("at the kick", k04)):
                if v4 >= 0 and (v4 & 0x3f) > 0x03:
                    bad.append((t, "I3 %s: CV %02x while 4.9's float voltage is 4150 mV" % (nm, v4)))
        # I4: no raise while 4.9 has charging off, the checks fail, the status is unreadable or the input sags
        unplug = cls == 0 and scable == CABLE_NONE
        sag = schgin == 1
        noraise = not unplug and (not allow49 or not bi or (inj & INJ_USBC and scable != CABLE_WL) or sag or sfail or
                                   (scable == CABLE_NONE and cls != 0))
        if noraise or dead_before:
            for nm, a_, z_, mk in (("input", b09, r09, 0x7f), ("charging", b02, r02, 0x3f),
                                   ("topoff", b03, r03, 0x07), ("CV", b04, r04, 0x3f)):
                if (z_ & mk) > (a_ & mk) and not (unplug and not dead_before):
                    bad.append((t, "I4 %s rose %02x -> %02x while raises are not allowed (%s)" %
                                (nm, a_, z_, why)))
        # parity on clean sequences
        if clean and not dead and not unsafe and not sfail:
            changed = c.event(typ, rp)
            if typ in (T_NONE, T_CONS) or not cur:
                exp = (cons[0], cons[1], p03) if cur else (p09, p02, p03)
                c.last = None
            elif changed or b.cont_ran or c.last is None or b.siop != c.last_siop or c.aicl != c.last_aicl:
                c.last = exp = c.currents(b, w["tc"])
                c.last_siop, c.last_aicl = b.siop, c.aicl
            else:
                exp = c.last
            want = (exp[0] if cur else p09, exp[1] if cur else p02, exp[2] if cur else p03,
                    cv_code(b.float_voltage) if cv else p04)
            on = r_ is not None and b.result(scable == CABLE_WL, cc_ma(want[1]),
                                             b.float_voltage if cv else 4350,
                                             500 if scable == CABLE_WL else ilim_ma(want[0]))[0] and bi
            # the kick's own register checks (int14, chg-49 caps while live)
            on = on and cc_ma(want[1]) <= (2850 if cur else 1500) and cv_mv(want[3]) <= 4350 and                 (not cur or scable == CABLE_WL or ilim_ma(want[0]) <= 3000)
            if not cur and not cv:
                if nw or (r09, r02, r03, r04) != (p09, p02, p03, p04):
                    bad.append((t, "gates closed: %d writes, regs %s" % (nw, (r09, r02, r03, r04))))
            if (allow49 and bi) or unplug:
                if (r09, r02, r03, r04) != want and not (unplug and not cur):
                    bad.append((t, "parity: 4.9 %s, driver %s (%s, %s)" % (
                        ["%02x" % x for x in want], ["%02x" % x for x in (r09, r02, r03, r04)], typ, why)))
            if bool(kick) != bool(on) and not unplug:
                bad.append((t, "parity: 4.9 kick %s, driver %s (%s)" % (on, bool(kick), why)))
            if r_ is not None and exp_ms != b.expired_time and not any(KIND[e[2].get("kind", 0)][4] > 7500
                                                                        for e in worlds):
                bad.append((t, "parity: safety timer driver %d ms, 4.9 %d ms" % (exp_ms, b.expired_time)))
    return bad, polls


def kinds_world(rng, kinds):
    return rng.choice(kinds)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", default=".")
    ap.add_argument("--seqs", type=int, default=1500)
    ap.add_argument("--polls", type=int, default=250)
    ap.add_argument("--seed", type=int, default=49)
    a = ap.parse_args()
    fails = 0
    with tempfile.TemporaryDirectory() as tmp:
        exe = build(a.src, tmp)

        def scen(name, q, post=None):
            nonlocal fails
            (bad, polls), = run(exe, [q])
            errs = ["t=%d %s" % x for x in bad[:4]]
            if post:
                e = post(polls)
                if e:
                    errs.append(e)
            print("%s %s" % ("FAIL" if errs else "PASS", name))
            for e in errs:
                print("  " + e)
            fails += bool(errs)

        def stopped_from(k, off=False):
            def post(polls):
                for i, p in enumerate(polls[k:], k):
                    if p[1]:
                        return "poll %d: kick after the change behind the driver" % i
                    if off and (p[2][4] & 1):
                        return "poll %d: CNFG_00 CHG still set: charging not ended at once" % i
                return None
            return post

        def weak_post(cap, k):
            def post(polls):
                for i, p in enumerate(polls[k:], k):
                    if ilim_ma(p[2][0]) > cap:
                        return "poll %d: input limit %d mA above the %d mA source" % (i, ilim_ma(p[2][0]), cap)
                if any(p[7] == 1 for p in polls[k + 1:]):
                    return "the input still sags after poll %d" % (k + 1)
                if not any(p[1] for p in polls[k:]):
                    return "charging never resumed (no kick from poll %d)" % k
                return None
            return post

        def at(i, want):
            def post(polls):
                got = polls[i][2][:4]
                return None if got == want else "poll %d: regs %s, want %s" % (
                    i, ["%02x" % x for x in got], ["%02x" % x for x in want])
            return post

        def simple(name, worlds, n, probe=(0x13, 0x09, 0x02, 0x13), cur=1, hv=0, cv=1, injs=None, bis=None,
                   collapse=0, post=None, unbind=False, xs=None):
            q = Seq(name, cur, hv, cv, probe, collapse=collapse)
            for i in range(n):
                t = 1000000 + 10000 * i
                if i in worlds:
                    q.world(t - 5000, **worlds[i])
                if xs and i in xs:
                    q.corrupt(t - 3000, *xs[i])
                q.poll(t, (injs or {}).get(i, 0), (bis or {}).get(i, 1))
            if unbind:
                q.unbind(1000000 + 10000 * n)
            scen(name, q, post)

        # --- 4.9 parity, as round 0
        simple("SDP: 475/550 mA, topoff 200 mA, CV 4350", {0: dict(kind=K_SDP)}, 6,
               post=at(2, (0x12, 0x0b, 0x01, 0x13)))
        simple("CDP: 1500/1500", {0: dict(kind=K_CDP)}, 6, post=at(2, (0x3b, 0x1e, 0x01, 0x13)))
        simple("DCP: 1800/2100", {0: dict(kind=K_DCP)}, 6, post=at(2, (0x47, 0x2a, 0x01, 0x13)))
        simple("DCP Rp 3.0 A: 3000/2850", {0: dict(kind=K_DCP_RP3)}, 6, post=at(2, (0x77, 0x39, 0x01, 0x13)))
        simple("PD: the conservative values", {0: dict(kind=K_PD)}, 6, post=at(2, (0x10, 0x09, 0x02, 0x13)))
        simple("high swelling top-up: CV 4150, 1400 mA; recovery 4350, 2100",
               {0: dict(kind=K_DCP), 3: dict(tb=420, v=3950), 9: dict(tb=380)}, 13,
               post=at(8, (0x47, 0x1c, 0x01, 0x03)))
        simple("AICL on a soft 1300 mA source: 1800 -> 1300 mA",
               {0: dict(kind=K_DCP, cap=1300)}, 8, post=at(5, (0x33, 0x2a, 0x01, 0x13)))
        # --- Sol R1-S1: CV corrupted behind the driver with G-CHG-CV closed
        simple("S1: CNFG_04 = 0x23 (4500 mV) behind the driver, G-CHG-CV closed: no kick, CHG cleared",
               {0: dict(kind=K_DCP)}, 8, cv=0, xs={4: (0xbb, 0x23)}, post=stopped_from(4, True))
        simple("S1: CNFG_02 bits 7:6 changed behind the driver: no kick on unverified bits",
               {0: dict(kind=K_DCP)}, 8, xs={4: (0xb9, 0xea)}, post=stopped_from(4, True))
        simple("S1: CNFG_09 raised behind the driver: back down or no kick",
               {0: dict(kind=K_SDP)}, 8, xs={4: (0xc0, 0x77)})
        # --- Sol R1-S2
        simple("S2: a write fails during an active 4150 mV swelling top-up (siop write): the CV stays 4150",
               {0: dict(kind=K_DCP), 3: dict(tb=420, v=3950), 8: dict(tb=420, v=3950, siop=50)}, 12,
               injs={8: INJ_WFAIL}, post=lambda polls: None if polls[8][5] else "poll 8: no fallback (the injected failure missed a write)")
        simple("S2: SDP with a 500 mA probe input, a write fails: input <= 475 mA after the fallback",
               {0: dict(kind=K_SDP)}, 6, probe=(0x13, 0x09, 0x02, 0x13), injs={0: INJ_WFAIL})
        simple("S2: the fallback cannot be verified: no kick, CHG cleared at once",
               {0: dict(kind=K_DCP)}, 6, injs={0: INJ_WFAIL | INJ_FBFAIL}, post=lambda polls: None if polls[0][6] else "poll 0: no unsafe state reached")
        simple("S2: a 3000/2850 mA probe on an SDP: never above 475/550",
               {0: dict(kind=K_SDP)}, 6, probe=(0x77, 0x39, 0x02, 0x13), injs={0: INJ_RBBAD})
        # --- Sol R1-S3: DCP -> SDP with BC_STATUS unreadable
        simple("S3: DCP 1800/2100, then an SDP with the USB-C status unreadable: conservative at once",
               {0: dict(kind=K_DCP), 4: dict(kind=K_SDP)}, 9, injs={i: INJ_USBC for i in range(4, 9)})
        # --- Sol R1-S4: Rp 3.0 A -> 1.5 A
        simple("S4: Rp 3.0 A -> 1.5 A: 1500/1500 in the first poll that sees it",
               {0: dict(kind=K_DCP_RP3), 4: dict(kind=K_DCP_RP2)}, 8, post=at(4, (0x3b, 0x1e, 0x01, 0x13)))
        # --- Sol R1-S5: weak sources that collapse
        for col, nm in ((1, "CHGIN_OK lost, VBUS still detected"), (2, "CHGIN_OK kept, CHGIN_DTLS 01")):
            simple("S5: 900 mA source collapsing (%s): AICL below 900 mA, charging resumes" % nm,
                   {0: dict(kind=K_DCP, cap=900)}, 10, collapse=col, post=weak_post(900, 3))
        # --- unbind
        simple("unbind on a DCP: down to the conservative values, CV kept",
               {0: dict(kind=K_DCP)}, 4, unbind=True)

        # --- random walks
        rng = random.Random(a.seed)
        kinds = list(KIND)
        seqs = []
        for n in range(a.seqs):
            cur, hv, cv = rng.choice(((1, 0, 1), (1, 1, 1), (1, 0, 0), (0, 0, 1), (0, 0, 0), (1, 1, 1)))
            faulty = rng.random() < 0.5
            probe = (rng.choice((0x13, 0x13, 0x0b, 0x2f, 0x47, 0x77, 0x7f)),
                     rng.choice((0x09, 0x09, 0x05, 0x14, 0x2a, 0x39, 0x3f)),
                     rng.choice((0x02, 0x00, 0x05, 0x07)),
                     rng.choice((0x13, 0x13, 0x13, 0x0f, 0x14)))
            q = Seq("random %d" % n, cur, hv, cv, probe,
                    rfail=rng.choice((0, 300, 3000)) if faulty else 0,
                    collapse=rng.choice((0, 1, 2)) if faulty else 0, seed=rng.randrange(1, 1 << 30),
                    clean=not faulty)
            t = 1000000
            w = dict(DEFW, kind=rng.choice(kinds[1:]), tb=rng.randint(0, 520), tc=rng.randint(250, 520))
            q.world(t - 1000, **w)
            for i in range(rng.randint(10, a.polls)):
                t += 10000
                # world changes between polls, at random times (AICL work interleaves)
                for _ in range(rng.choice((0, 0, 0, 1, 2))):
                    tw = t - rng.randint(1, 9900)
                    ch = {}
                    r_ = rng.random()
                    if r_ < 0.35:
                        ch["kind"] = rng.choice(kinds)
                    elif r_ < 0.5 and faulty:
                        ch["cap"] = rng.choice((0, 0, 400, 900, 1300))
                    elif r_ < 0.6:
                        ch["siop"] = rng.choice((100, 100, 70, 50, 0))
                    else:
                        ch["tb"] = max(-50, min(560, w["tb"] + rng.choice((-30, -10, 10, 30))))
                        ch["tc"] = max(200, min(560, w["tc"] + rng.choice((-30, -10, 10, 30))))
                        ch["tu"] = max(200, min(850, w["tu"] + rng.choice((-40, 0, 40))))
                        ch["v"] = max(3500, min(4380, w["v"] + rng.choice((-40, -10, 10, 20))))
                        ch["capa"] = max(0, min(100, w["capa"] + rng.choice((-1, 0, 1))))
                        ch["lcd"] = rng.choice((0, 1))
                        ch["iavg"] = rng.choice((300, 100, -50))
                        ch["dtls"] = 4 if (w["v"] >= 4300 and w["capa"] >= 100 and rng.random() < 0.5) else \
                            rng.choice((1, 1, 2))
                    w.update(ch)
                    q.ev.append(("W", tw, dict(ch)))
                inj = 0
                if faulty and rng.random() < 0.06:
                    inj = rng.choice((INJ_WFAIL, INJ_RBBAD, INJ_RBBAD | INJ_FBFAIL, INJ_USBC, INJ_USBC,
                                      INJ_SFAIL, INJ_WFAIL | INJ_FBFAIL))
                q.ev.append(("P", t, inj, 0 if rng.random() < 0.02 else 1))
                if faulty and rng.random() < 0.01:
                    q.corrupt(t - rng.randint(1, 9000), rng.choice((0xbb, 0xb9, 0xba, 0xc0)),
                              rng.randrange(0, 256))
            if rng.random() < 0.2:
                q.unbind(t + 5000)
            q.ev.sort(key=lambda e: e[1])
            seqs.append(q)
        res = run(exe, seqs)
        nbad = sum(len(r[0]) for r in res)
        polls = sum(len(r[1]) for r in res)
        kicks = sum(sum(1 for p in r[1] if p[1]) for r in res)
        writes = sum(sum(p[4] for p in r[1]) for r in res)
        uns = sum(1 for r in res if any(p[6] for p in r[1]))
        deads = sum(1 for r in res if any(p[5] for p in r[1]))
        print("%s random: %d sequences (%d clean), %d polls, %d kicks, %d chg-49 writes, %d fallbacks, "
              "%d without a safe state, %d violations" %
              ("PASS" if not nbad else "FAIL", len(seqs), sum(1 for q in seqs if q.clean), polls, kicks,
               writes, deads, uns, nbad))
        shown = 0
        for q, (bad, _) in zip(seqs, res):
            for x in bad[:2]:
                if shown < 12:
                    print("  %s t=%d %s" % (q.name, x[0], x[1]))
                    shown += 1
        fails += bool(nbad)
        if not writes or not deads or not uns:
            fails += 1
            print("FAIL random walks did not reach writes, fallbacks and unsafe states")
    print("chg49-test: %s" % ("PASS" if not fails else "FAIL (%d)" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
